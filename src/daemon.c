/*
** Copyright 2021, Corellium, LLC
** Copyright 2010, Adam Shanks (@ChainsDD)
** Copyright 2008, Zinx Verituse (@zinxv)
**
** Licensed under the Apache License, Version 2.0 (the "License");
** you may not use this file except in compliance with the License.
** You may obtain a copy of the License at
**
**     http://www.apache.org/licenses/LICENSE-2.0
**
** Unless required by applicable law or agreed to in writing, software
** distributed under the License is distributed on an "AS IS" BASIS,
** WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
** See the License for the specific language governing permissions and
** limitations under the License.
*/

#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <stddef.h>
#include <unistd.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>

#include "su.h"
#include "pts.h"

int is_daemon = 0;
int daemon_from_uid = 0;
int daemon_from_pid = 0;

#define ATTY_IN  1
#define ATTY_OUT 2
#define ATTY_ERR 4
#define DAEMON_PROTOCOL 2
#define DAEMON_MAGIC 0x53554432
#define MAX_REQUEST_SIZE (2 * 1024 * 1024)
#ifndef SU_SOCKET_NAME
#define SU_SOCKET_NAME "SUPERUSER"
#endif

extern char **environ;

/* SOCK_STREAM has no message boundaries, even for an integer. */
static int read_full(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n == 0) errno = ECONNRESET;
            return -1;
        }
        p += n;
        size -= n;
    }
    return 0;
}

static int write_full(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n == 0) errno = EIO;
            return -1;
        }
        p += n;
        size -= n;
    }
    return 0;
}

static int read_int(int fd) {
    int value;
    if (read_full(fd, &value, sizeof(value)) < 0) {
        PLOGE("read protocol integer");
        exit(EXIT_FAILURE);
    }
    return value;
}

static void write_int(int fd, int value) {
    if (write_full(fd, &value, sizeof(value)) < 0) {
        PLOGE("write protocol integer");
        exit(EXIT_FAILURE);
    }
}

static char *read_string(int fd, size_t *budget) {
    int size = read_int(fd);
    if (size < 0 || size > 128 * 1024 || (size_t)size > *budget) {
        LOGE("invalid request string length: %d", size);
        exit(EXIT_FAILURE);
    }
    *budget -= size;
    char *value = malloc((size_t)size + 1);
    if (!value || read_full(fd, value, size) < 0) {
        PLOGE("read protocol string");
        exit(EXIT_FAILURE);
    }
    value[size] = '\0';
    return value;
}

static void write_string(int fd, const char *value) {
    size_t size = strlen(value);
    if (size > 128 * 1024) {
        LOGE("request string too long");
        exit(EXIT_FAILURE);
    }
    write_int(fd, size);
    if (write_full(fd, value, size) < 0) {
        PLOGE("write protocol string");
        exit(EXIT_FAILURE);
    }
}

static int recv_fd(int socketfd) {
    char byte;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)
    };
    ssize_t n;
    do {
        n = recvmsg(socketfd, &msg, MSG_WAITALL | MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n != 1 || (msg.msg_flags & MSG_CTRUNC))
        goto fail;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg)
        return -1; /* This stream uses the PTY. */
    if (cmsg->cmsg_len != CMSG_LEN(sizeof(int)) ||
        cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
        goto fail;
    int fd;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
    return fd;
fail:
    LOGE("unable to receive fd");
    exit(EXIT_FAILURE);
}

static void send_fd(int socketfd, int fd) {
    char byte = 0;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (fd >= 0) {
        memset(&control, 0, sizeof(control));
        msg.msg_control = control.bytes;
        msg.msg_controllen = sizeof(control.bytes);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
    }
    ssize_t n;
    do {
        n = sendmsg(socketfd, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
        PLOGE("send fd");
        exit(EXIT_FAILURE);
    }
}

static socklen_t daemon_address(struct sockaddr_un *address) {
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    memcpy(address->sun_path + 1, SU_SOCKET_NAME, sizeof(SU_SOCKET_NAME) - 1);
    return offsetof(struct sockaddr_un, sun_path) + sizeof(SU_SOCKET_NAME);
}

static void close_streams(int streams[3]) {
    for (int i = 0; i < 3; ++i) {
        if (streams[i] > STDERR_FILENO) {
            int fd = streams[i];
            close(fd);
            for (int j = i; j < 3; ++j)
                if (streams[j] == fd) streams[j] = -1;
        }
    }
}

static void signal_session(pid_t child, int sig) {
    /* Before setsid() succeeds the process group may not exist yet. */
    if (kill(-child, sig) < 0 && errno == ESRCH)
        kill(child, sig);
}

static int monitor_child(int fd, pid_t child) {
    int connected = 1, status;
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SIGCHLD);
    int masked = sigprocmask(SIG_BLOCK, &signals, &previous) == 0;
    int signal_fd = masked ? signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK) : -1;
    for (;;) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child)
            break;
        if (result < 0 && errno != EINTR) {
            status = -1;
            break;
        }
        struct pollfd fds[] = {
            { .fd = connected ? fd : -1, .events = POLLIN },
            { .fd = signal_fd, .events = POLLIN }
        };
        int ret = poll(fds, 2, signal_fd < 0 ? 100 : -1);
        if (ret < 0) {
            if (errno == EINTR) continue;
            signal_session(child, SIGHUP);
            connected = 0;
            continue;
        }
        if (fds[1].revents & POLLIN) {
            struct signalfd_siginfo info;
            while (read(signal_fd, &info, sizeof(info)) == sizeof(info)) {}
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            int sig;
            if (read_full(fd, &sig, sizeof(sig)) < 0) {
                signal_session(child, SIGHUP);
                connected = 0;
            } else if (sig > 0 && sig < NSIG && sig != SIGCHLD) {
                signal_session(child, sig);
            }
        }
    }
    if (signal_fd >= 0) close(signal_fd);
    if (masked) sigprocmask(SIG_SETMASK, &previous, NULL);
    int code = status < 0 ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) :
               WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    if (connected)
        write_full(fd, &code, sizeof(code));
    return code;
}

static int daemon_accept(int fd) {
    if (read_int(fd) != DAEMON_PROTOCOL || read_int(fd) != DAEMON_MAGIC) {
        LOGE("incompatible su client; restart daemon with the matching binary");
        return -1;
    }
    is_daemon = 1;
    size_t budget = MAX_REQUEST_SIZE;
    char *slave_name = read_string(fd, &budget);
    daemon_from_uid = read_int(fd);
    daemon_from_pid = read_int(fd);
    /* Credentials identify the initiator; there is still no authorization policy. */
    struct ucred credentials;
    socklen_t size = sizeof(credentials);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0) {
        PLOGE("SO_PEERCRED");
        exit(EXIT_FAILURE);
    }
    daemon_from_uid = credentials.uid;

    int argc = read_int(fd);
    if (argc < 1 || argc > 512) exit(EXIT_FAILURE);
    char **argv = calloc((size_t)argc + 1, sizeof(*argv));
    if (!argv) exit(EXIT_FAILURE);
    for (int i = 0; i < argc; ++i) argv[i] = read_string(fd, &budget);

    char *cwd = read_string(fd, &budget);
    mode_t mask = read_int(fd) & 0777;
    int envc = read_int(fd);
    if (envc < 0 || envc > 4096) exit(EXIT_FAILURE);
    char **env = calloc((size_t)envc + 1, sizeof(*env));
    if (!env) exit(EXIT_FAILURE);
    for (int i = 0; i < envc; ++i) env[i] = read_string(fd, &budget);

    int streams[3];
    for (int i = 0; i < 3; ++i) streams[i] = recv_fd(fd);
    pid_t child = fork();
    if (child < 0) {
        PLOGE("fork command");
        write_int(fd, -1);
        exit(EXIT_FAILURE);
    }
    if (child != 0) {
        /* Do not keep pipe readers/writers alive while waiting for the command. */
        close_streams(streams);
        free(slave_name);
        free(cwd);
        for (int i = 0; i < argc; ++i) free(argv[i]);
        free(argv);
        for (int i = 0; i < envc; ++i) free(env[i]);
        free(env);
        int code = monitor_child(fd, child);
        close(fd);
        return code;
    }

    if (setsid() < 0) {
        PLOGE("setsid");
        exit(EXIT_FAILURE);
    }
    int slave = -1;
    if (*slave_name) {
        slave = open(slave_name, O_RDWR | O_CLOEXEC);
        if (slave < 0) {
            PLOGE("open PTY slave");
            exit(EXIT_FAILURE);
        }
    }
    free(slave_name);
    for (int i = 0; i < 3; ++i) {
        int source = streams[i] < 0 ? slave : streams[i];
        if (source < 0 || dup2(source, i) < 0) {
            PLOGE("dup2 standard stream");
            exit(EXIT_FAILURE);
        }
    }
    close_streams(streams);
    if (slave > STDERR_FILENO) close(slave);

    if (chdir(cwd) < 0) {
        PLOGE("restore client cwd");
        exit(EXIT_FAILURE);
    }
    free(cwd);
    clearenv();
    for (int i = 0; i < envc; ++i) {
        if (putenv(env[i]) < 0) exit(EXIT_FAILURE);
    }
    free(env); /* putenv owns no copies; the strings must live until exec. */
    umask(mask);

    /* Slave is open: the client can now read the master without startup EIO. */
    write_int(fd, 0);
    close(fd);
    sigset_t signals;
    sigemptyset(&signals);
    sigprocmask(SIG_SETMASK, &signals, NULL);
    return su_main(argc, argv, 0);
}

int run_daemon(void) {
    if (getuid() != 0 || getgid() != 0) {
        LOGE("daemon requires root");
        return -1;
    }
    signal(SIGCHLD, SIG_DFL);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un address;
    socklen_t size = daemon_address(&address);
    if (bind(fd, (struct sockaddr *)&address, size) < 0 || listen(fd, 10) < 0) {
        PLOGE("daemon socket");
        close(fd);
        return -1;
    }
    for (;;) {
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) continue;
            PLOGE("accept");
            close(fd);
            return -1;
        }
        int pid = fork_zero_fucks();
        if (pid == 0) {
            close(fd);
            return daemon_accept(client);
        }
        close(client);
    }
}

static struct tty_state active_tty = {
    .master = -1, .terminal = -1, .input = -1, .output = -1, .signal_fd = -1
};
static void client_cleanup(void) {
    tty_cleanup(&active_tty);
}

static int same_terminal(int a, int b) {
    unsigned int xdev, ydev;
    if (ioctl(a, TIOCGDEV, &xdev) == 0 && ioctl(b, TIOCGDEV, &ydev) == 0)
        return xdev == ydev; /* Also handles /dev/tty aliases. */
    struct stat x, y;
    return isatty(a) && isatty(b) && fstat(a, &x) == 0 && fstat(b, &y) == 0 &&
           x.st_dev == y.st_dev && x.st_rdev == y.st_rdev;
}

int connect_daemon(int argc, char *argv[], int ppid, int use_pty) {
    struct sockaddr_un address;
    int socketfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    socklen_t size = daemon_address(&address);
    if (socketfd < 0 ||
        connect(socketfd, (struct sockaddr *)&address, size) < 0) {
        PLOGE("connect daemon");
        exit(EXIT_FAILURE);
    }

    int atty = 0, terminal = -1;
    char slave_name[PATH_MAX] = "";
    if (use_pty && !getenv("SUPERUSER_SEND_TTY")) {
        for (int i = 0; i < 3; ++i)
            if (isatty(i)) { terminal = i; break; }
        if (terminal >= 0) {
            /* Different terminals keep their own direct FD and output route. */
            for (int i = 0; i < 3; ++i)
                if (same_terminal(terminal, i)) atty |= 1 << i;
        }
    }
    atexit(client_cleanup);
    if (atty) {
        int master = pts_open(slave_name, sizeof(slave_name), terminal, atty & ATTY_IN);
        if (master < 0) {
            PLOGE("initialize PTY");
            exit(EXIT_FAILURE);
        }
        int output = atty & ATTY_OUT ? STDOUT_FILENO :
                     atty & ATTY_ERR ? STDERR_FILENO : -1;
        if (tty_prepare(&active_tty, master, terminal, atty & ATTY_IN, output) < 0) {
            PLOGE("prepare terminal");
            exit(EXIT_FAILURE);
        }
    } else if (tty_prepare(&active_tty, -1, -1, 0, -1) < 0) {
        PLOGE("prepare signal forwarding");
        exit(EXIT_FAILURE);
    }

    /* Old daemons interpret the second integer as an invalid string length. */
    write_int(socketfd, DAEMON_PROTOCOL);
    write_int(socketfd, DAEMON_MAGIC);
    write_string(socketfd, slave_name);
    write_int(socketfd, getuid());
    write_int(socketfd, ppid);
    write_int(socketfd, argc);
    for (int i = 0; i < argc; ++i) write_string(socketfd, argv[i]);

    char *cwd = getcwd(NULL, 0);
    if (!cwd) {
        PLOGE("getcwd");
        exit(EXIT_FAILURE);
    }
    write_string(socketfd, cwd);
    free(cwd);
    mode_t mask = umask(0);
    umask(mask);
    write_int(socketfd, mask);
    int envc = 0;
    while (environ[envc]) ++envc;
    write_int(socketfd, envc);
    for (int i = 0; i < envc; ++i) write_string(socketfd, environ[i]);
    for (int i = 0; i < 3; ++i)
        send_fd(socketfd, atty & (1 << i) ? -1 : i);
    /* Only the command should keep pipe/file endpoints alive. */
    for (int i = 0; i < 3; ++i)
        if (!(atty & (1 << i)) && !isatty(i)) close(i);

    if (read_int(socketfd) != 0) {
        client_cleanup();
        close(socketfd);
        return EXIT_FAILURE;
    }
    /* Initial size, termios and local raw mode preceded the entire request. */
    int sig = tty_pump(&active_tty, socketfd);
    if (sig != 0) {
        int cancel = sig > 0 ? sig : SIGHUP;
        write_full(socketfd, &cancel, sizeof(cancel));
        client_cleanup();
        close(socketfd);
        return sig > 0 ? 128 + sig : EXIT_FAILURE;
    }
    client_cleanup();

    int code = read_int(socketfd);
    close(socketfd);
    return code;
}
