/*
** Copyright 2021, Corellium, LLC
 * Copyright 2013, Tan Chee Eng (@tan-ce)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "pts.h"

static int sync_winsize(int terminal, int master) {
    struct winsize size;
    if (ioctl(terminal, TIOCGWINSZ, &size) < 0)
        return -1;
    return ioctl(master, TIOCSWINSZ, &size);
}

int pts_open(char *slave_name, size_t size, int terminal, int pump_input) {
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
    int slave = -1;
    if (master < 0)
        return -1;
    if (grantpt(master) < 0 || unlockpt(master) < 0)
        goto fail;
    char *name = ptsname(master);
    if (!name || strlen(name) >= size) {
        if (name) errno = ENAMETOOLONG;
        goto fail;
    }
    strcpy(slave_name, name);
    slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave < 0)
        goto fail;

    struct termios term;
    if (tcgetattr(terminal, &term) < 0)
        goto fail;
    /* Without raw local input, local output still performs OPOST. */
    if (!pump_input)
        term.c_oflag = 0;
    if (tcsetattr(slave, TCSANOW, &term) < 0 ||
        sync_winsize(terminal, slave) < 0)
        goto fail;
    close(slave);
    return master;
fail: {
    int error = errno;
    if (slave >= 0) close(slave);
    close(master);
    errno = error;
    return -1;
}}

void tty_cleanup(struct tty_state *tty) {
    int error = errno;
    if (tty->raw) {
        /* Retain a terminal FD even if standard I/O was closed. */
        while (tcsetattr(tty->terminal, TCSANOW, &tty->saved_term) < 0 &&
               errno == EINTR) {}
        tty->raw = 0;
    }
    if (tty->signal_fd >= 0) close(tty->signal_fd);
    if (tty->output >= 0) close(tty->output);
    if (tty->terminal >= 0) close(tty->terminal);
    if (tty->master >= 0) close(tty->master);
    tty->signal_fd = tty->output = tty->terminal = tty->master = -1;
    if (tty->mask_saved) {
        sigprocmask(SIG_SETMASK, &tty->saved_mask, NULL);
        tty->mask_saved = 0;
    }
    errno = error;
}

int tty_prepare(struct tty_state *tty, int master, int terminal,
                int pump_input, int output) {
    memset(tty, 0, sizeof(*tty));
    tty->master = master;
    tty->terminal = tty->output = tty->signal_fd = -1;
    tty->input = pump_input ? STDIN_FILENO : -1;
    if (terminal >= 0) {
        tty->terminal = fcntl(terminal, F_DUPFD_CLOEXEC, 3);
        if (tty->terminal < 0)
            goto fail;
    }
    if (output >= 0) {
        /* Reopen independently: do not change the caller's O_NONBLOCK flag. */
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", output);
        tty->output = open(path, O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        if (tty->output < 0)
            goto fail;
    }
    sigset_t signals;
    sigemptyset(&signals);
    const int watched[] = {
        SIGWINCH, SIGALRM, SIGABRT, SIGHUP, SIGPIPE, SIGQUIT, SIGTERM, SIGINT
    };
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i)
        sigaddset(&signals, watched[i]);
    if (sigprocmask(SIG_BLOCK, &signals, &tty->saved_mask) < 0)
        goto fail;
    tty->mask_saved = 1;
    tty->signal_fd = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
    if (tty->signal_fd < 0)
        goto fail;
    if (master >= 0) {
        if (sync_winsize(terminal, master) < 0)
            goto fail;
        int flags = fcntl(master, F_GETFL);
        if (flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK) < 0)
            goto fail;
    }
    if (pump_input) {
        if (tcgetattr(tty->terminal, &tty->saved_term) < 0)
            goto fail;
        struct termios raw = tty->saved_term;
        cfmakeraw(&raw);
        /* Preserve input typed while the connection was being established. */
        if (tcsetattr(tty->terminal, TCSANOW, &raw) < 0)
            goto fail;
        tty->raw = 1;
    }
    return 0;
fail:
    tty_cleanup(tty);
    return -1;
}

struct buffer {
    char data[16384];
    size_t size;
};

static int flush_buffer(int fd, struct buffer *buffer) {
    ssize_t n = write(fd, buffer->data, buffer->size);
    if (n < 0)
        return (errno == EINTR || errno == EAGAIN) ? 0 : -1;
    if (n == 0) {
        errno = EIO;
        return -1;
    }
    buffer->size -= n;
    memmove(buffer->data, buffer->data + n, buffer->size);
    return 0;
}

static int forward_signal(int socketfd, int signal_number) {
    const char *data = (const char *)&signal_number;
    size_t left = sizeof(signal_number);
    while (left) {
        ssize_t n = send(socketfd, data, left, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        data += n;
        left -= n;
    }
    return 0;
}

int tty_pump(struct tty_state *tty, int socketfd) {
    struct buffer input = { .size = 0 }, output = { .size = 0 };
    int master_done = tty->master < 0, command_done = 0;
    for (;;) {
        if (master_done && !output.size && command_done)
            return 0;
        struct pollfd fds[] = {
            { .fd = master_done ? -1 : tty->master,
              .events = (output.size < sizeof(output.data) ? POLLIN : 0) |
                        (input.size && !command_done ? POLLOUT : 0) },
            { .fd = command_done || master_done ? -1 : tty->input,
              .events = input.size < sizeof(input.data) ? POLLIN : 0 },
            { .fd = output.size ? tty->output : -1, .events = POLLOUT },
            { .fd = tty->signal_fd, .events = POLLIN },
            { .fd = command_done ? -1 : socketfd, .events = POLLIN }
        };
        int draining = command_done && !master_done && output.size < sizeof(output.data);
        int ret = poll(fds, 5, draining ? 0 : -1);
        if (ret < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (fds[4].revents & (POLLIN | POLLHUP | POLLERR)) {
            /* Leave the exit code for the caller; drain queued PTY output. */
            command_done = 1;
            input.size = 0;
        }
        if (fds[3].revents & POLLIN) {
            struct signalfd_siginfo sig;
            while (read(tty->signal_fd, &sig, sizeof(sig)) == sizeof(sig)) {
                if (sig.ssi_signo == SIGWINCH) {
                    if (command_done) continue;
                    if (tty->master >= 0) {
                        sync_winsize(tty->terminal, tty->master);
                    } else if (forward_signal(socketfd, SIGWINCH) < 0)
                        return -1;
                } else
                    return sig.ssi_signo;
            }
        }
        if (output.size && (fds[2].revents & (POLLOUT | POLLHUP | POLLERR))) {
            if (flush_buffer(tty->output, &output) < 0)
                return -1;
        }
        if (!master_done && output.size < sizeof(output.data) &&
            (command_done || (fds[0].revents & (POLLIN | POLLHUP | POLLERR)))) {
            ssize_t n = read(tty->master, output.data + output.size,
                             sizeof(output.data) - output.size);
            if (n > 0) {
                if (tty->output >= 0) output.size += n;
            } else if (n == 0 || (n < 0 && errno == EIO)) {
                /* Linux reports slave closure as EIO on the PTY master. */
                master_done = 1;
            } else if (errno != EINTR && errno != EAGAIN) {
                return -1;
            } else if (errno == EAGAIN && command_done) {
                master_done = 1;
            }
        }
        if (!master_done && !command_done && input.size &&
            (fds[0].revents & POLLOUT)) {
            if (flush_buffer(tty->master, &input) < 0) {
                if (errno == EIO) master_done = 1;
                else return -1;
            }
        }
        if (!master_done && !command_done && tty->input >= 0 &&
            input.size < sizeof(input.data) &&
            (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(tty->input, input.data + input.size,
                             sizeof(input.data) - input.size);
            if (n > 0) input.size += n;
            else if (n == 0) return SIGHUP;
            else if (errno != EINTR && errno != EAGAIN) return -1;
        }
    }
}
