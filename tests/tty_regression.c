/* Native Linux/Android integration tests. Run as root with an isolated daemon. */
#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define TEST_SOCKET_NAME "SUD_TTY_REGRESSION"
#define BULK (2 * 1024 * 1024)
static const char *su_binary;
static int compat_mode;
static const char *const *identity_options;
static char self_path[4096];
static volatile sig_atomic_t resized;
static void on_resize(int sig) { (void)sig; resized = 1; }
static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void write_all(int fd, const char *data, size_t size) {
    while (size) {
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(90);
        data += n;
        size -= n;
    }
}
static void print_size(void) {
    struct winsize w = {0};
    int fd = isatty(0) ? 0 : isatty(1) ? 1 : 2;
    ioctl(fd, TIOCGWINSZ, &w);
    printf("SIZE=%u,%u\n", w.ws_row, w.ws_col);
    fflush(stdout);
}
static int helper(int argc, char **argv) {
    if (!strcmp(argv[1], "--identity")) {
        gid_t groups[64];
        int count = getgroups(64, groups);
        printf("GID=%u GROUPS=", (unsigned)getgid());
        for (int i = 0; i < count; ++i)
            printf("%s%u", i ? "," : "", (unsigned)groups[i]);
        puts(";");
        return count < 0;
    }
    if (!strcmp(argv[1], "--probe")) {
        struct termios term = {0};
        tcgetattr(0, &term);
        mode_t mask = umask(0);
        char cwd[4096];
        printf("TTY=%d%d%d TERM=%s ENV=%s CWD=%s UMASK=%03o ECHO=%d VINTR=%d\n",
               isatty(0), isatty(1), isatty(2), getenv("TERM"), getenv("ASUD_TEST"),
               getcwd(cwd, sizeof(cwd)), mask, !!(term.c_lflag & ECHO), term.c_cc[VINTR]);
        print_size();
        printf("DEVICE=%s\n", isatty(0) ? ttyname(0) : "none");
        return 0;
    }
    if (!strcmp(argv[1], "--emit")) {
        char buf[4096];
        for (int fd = 1; fd <= 2; ++fd) {
            memset(buf, fd == 1 ? 'O' : 'E', sizeof(buf));
            for (size_t n = 0; n < BULK; n += sizeof(buf))
                write_all(fd, buf, sizeof(buf));
        }
        return 0;
    }
    if (!strcmp(argv[1], "--copy")) {
        char buf[4096];
        ssize_t n;
        while ((n = read(0, buf, sizeof(buf))) > 0)
            write_all(1, buf, n);
        return n < 0 ? 91 : 0;
    }
    if (!strcmp(argv[1], "--rawcopy")) {
        struct termios term;
        if (tcgetattr(0, &term)) return 99;
        cfmakeraw(&term);
        if (tcsetattr(0, TCSANOW, &term)) return 99;
        write_all(1, "READY\n", 6);
        char buf[4096];
        size_t left = BULK;
        while (left) {
            ssize_t n = read(0, buf, left < sizeof(buf) ? left : sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return 99;
            write_all(1, buf, n);
            left -= n;
        }
        return 0;
    }
    if (!strcmp(argv[1], "--resize")) {
        signal(SIGWINCH, on_resize);
        print_size();
        long long deadline = now_ms() + 5000;
        while (!resized && now_ms() < deadline) usleep(10000);
        print_size();
        return resized ? 0 : 92;
    }
    if (!strcmp(argv[1], "--wait")) {
        puts("READY"); fflush(stdout);
        sleep(20);
        return 93;
    }
    (void)argc;
    return 94;
}

struct result {
    int code, restored, early_stdout_eof, broken_input;
    size_t count[3], os[3], es[3];
    uint64_t hash[3];
    char text[3][8192]; /* stdout pipe, stderr pipe, terminal */
    char original_terminal[128];
};

static void capture(struct result *r, int stream, const char *data, size_t size) {
    size_t keep = r->count[stream] < sizeof(r->text[stream]) - 1 ?
        sizeof(r->text[stream]) - 1 - r->count[stream] : 0;
    if (keep > size) keep = size;
    if (keep) memcpy(r->text[stream] + r->count[stream], data, keep);
    r->count[stream] += size;
    for (size_t i = 0; i < size; ++i) {
        r->os[stream] += data[i] == 'O';
        r->es[stream] += data[i] == 'E';
        r->hash[stream] = (r->hash[stream] ^ (unsigned char)data[i]) * UINT64_C(1099511628211);
    }
}

static int term_equal(const struct termios *a, const struct termios *b) {
    return a->c_iflag == b->c_iflag && a->c_oflag == b->c_oflag &&
           a->c_cflag == b->c_cflag && a->c_lflag == b->c_lflag &&
           !memcmp(a->c_cc, b->c_cc, NCCS);
}

static struct result run_case(int tty_mask, int interactive, const char *command,
                             const char *input, size_t input_size, int action) {
    struct result result = { .code = -1, .restored = 1 };
    for (int i = 0; i < 3; ++i) result.hash[i] = UINT64_C(14695981039346656037);
    int file = -1;
    if (action == 6) {
        char path[] = "/data/local/tmp/sud-tty-file-XXXXXX";
        file = mkstemp(path);
        if (file < 0) abort();
        unlink(path);
    } else if (action == 7) {
        file = open(self_path, O_RDONLY | O_CLOEXEC);
        if (file < 0) abort();
    }
    int pipes[3][2];
    for (int i = 0; i < 3; ++i)
        if (pipe2(pipes[i], O_CLOEXEC)) abort();
    int master = -1, slave = -1;
    struct termios before = {0}, after = {0};
    if (tty_mask) {
        master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
        if (master < 0 || grantpt(master) || unlockpt(master)) abort();
        slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC);
        snprintf(result.original_terminal, sizeof(result.original_terminal), "%s", ptsname(master));
        if (slave < 0 || tcgetattr(slave, &before)) abort();
        before.c_lflag |= ECHO | ICANON | ISIG;
        before.c_cc[VINTR] = 29;
        if (tcsetattr(slave, TCSANOW, &before)) abort();
        struct winsize size = { .ws_row = 37, .ws_col = 101 };
        if (ioctl(slave, TIOCSWINSZ, &size)) abort();
    }
    pid_t child = fork();
    if (!child) {
        signal(SIGPIPE, SIG_DFL);
        if (slave >= 0) {
            setsid();
            ioctl(slave, TIOCSCTTY, 0);
        }
        for (int i = 0; i < 3; ++i) {
            int source = tty_mask & (1 << i) ? slave : pipes[i][i == 0 ? 0 : 1];
            if ((action == 6 && i == 1) || (action == 7 && i == 0)) source = file;
            if (dup2(source, i) < 0) _exit(95);
        }
        if (file >= 0) close(file);
        for (int i = 0; i < 3; ++i) {
            close(pipes[i][0]); close(pipes[i][1]);
        }
        if (master >= 0) close(master);
        if (slave >= 0) close(slave);
        if (action == 5) {
            int alias = open("/dev/tty", O_RDWR);
            if (alias < 0 || dup2(alias, 0) < 0) _exit(98);
            close(alias);
        }
        if (action == 3) close(0);
        if (action == 4) close(2);
        if (action == 10)
            execl(su_binary, su_binary, "-i", "-c", "exit 0", (char *)NULL);
        if (action == 11)
            execl(su_binary, su_binary, "--interactive", "-c", "exit 0", (char *)NULL);
        if (action == 12)
            execl(su_binary, su_binary, "--help", (char *)NULL);
        if (action == 13) {
            char *args[32] = {(char *)su_binary};
            int n = 1;
            for (int i = 0; identity_options[i]; ++i)
                args[n++] = (char *)identity_options[i];
            if (n == 1 || (strcmp(args[n - 1], "-g") && strcmp(args[n - 1], "-Z"))) {
                args[n++] = "-c";
                args[n++] = (char *)command;
            }
            args[n] = NULL;
            execv(su_binary, args);
            _exit(96);
        }
        if (interactive == 2)
            execl(su_binary, su_binary, "-p", (char *)NULL);
        else if (interactive && !compat_mode)
            execl(su_binary, su_binary, "-p", "-i", "-c", command, (char *)NULL);
        else
            execl(su_binary, su_binary, "-p", "-c", command, (char *)NULL);
        _exit(96);
    }
    if (child < 0) abort();
    close(pipes[0][0]); close(pipes[1][1]); close(pipes[2][1]);
    int writer = tty_mask & 1 ? master : pipes[0][1];
    if (tty_mask & 1) close(pipes[0][1]);
    else fcntl(writer, F_SETFL, O_NONBLOCK);
    int readers[3] = {pipes[1][0], pipes[2][0], master};
    for (int i = 0; i < 2; ++i) fcntl(readers[i], F_SETFL, O_NONBLOCK);
    size_t sent = 0;
    int exited = 0, status = 0, acted = 0;
    long long start = now_ms(), deadline = start + 15000;
    for (;;) {
        if (sent == input_size && !(tty_mask & 1) && writer >= 0) {
            close(writer); writer = -1;
        }
        struct pollfd fds[4];
        for (int i = 0; i < 3; ++i)
            fds[i] = (struct pollfd){ .fd = readers[i], .events = POLLIN };
        int input_ready = action != 8 || strstr(result.text[2], "READY");
        fds[3] = (struct pollfd){ .fd = sent < input_size && input_ready ? writer : -1, .events = POLLOUT };
        int events = poll(fds, 4, 20);
        if (events < 0 && errno == EINTR) continue;
        if (events < 0) abort();
        for (int i = 0; i < 3; ++i) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[4096];
            ssize_t n = read(readers[i], buf, sizeof(buf));
            if (n > 0) {
                capture(&result, i, buf, n);
            } else if (n == 0 || (n < 0 && errno == EIO)) {
                if (i == 0 && now_ms() - start < 500) result.early_stdout_eof = 1;
                if (readers[i] != master) close(readers[i]);
                readers[i] = -1;
            }
        }
        if (fds[3].revents & (POLLOUT | POLLHUP | POLLERR)) {
            size_t size = input_size - sent;
            if (size > 4096) size = 4096;
            ssize_t n = write(writer, input + sent, size);
            if (n > 0) sent += n;
            else if (n < 0 && errno == EPIPE) {
                result.broken_input = now_ms() - start < 500;
                if (writer != master) close(writer);
                writer = -1;
            }
        }
        if (!acted && (action == 1 || action == 2 || action == 9) &&
            (strstr(result.text[0], "SIZE=37,101") || strstr(result.text[2], "SIZE=37,101") ||
             strstr(result.text[0], "READY") || strstr(result.text[2], "READY"))) {
            if (action == 1) {
                struct winsize size = { .ws_row = 49, .ws_col = 131 };
                ioctl(slave, TIOCSWINSZ, &size);
            } else if (action == 9) {
                char intr = before.c_cc[VINTR];
                write_all(master, &intr, 1);
            } else kill(child, SIGTERM);
            acted = 1;
        }
        if (!exited && waitpid(child, &status, WNOHANG) == child) exited = 1;
        if (exited && !events) break;
        /* Pipes may already be closed; a retained PTY slave has no HUP. */
        if (exited && readers[0] < 0 && readers[1] < 0 && !fds[2].revents) break;
        if (now_ms() >= deadline) {
            fprintf(stderr, "TIMEOUT: mask=%d command=%s\n", tty_mask, command);
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            break;
        }
    }
    if (WIFEXITED(status)) result.code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) result.code = 128 + WTERMSIG(status);
    if (slave >= 0) {
        result.restored = !tcgetattr(slave, &after) && term_equal(&before, &after);
        close(slave);
    }
    if (writer >= 0 && writer != master) close(writer);
    for (int i = 0; i < 2; ++i) if (readers[i] >= 0) close(readers[i]);
    if (master >= 0) close(master);
    if (action == 6) {
        if (lseek(file, 0, SEEK_SET) < 0) abort();
        char buf[4096];
        ssize_t n;
        while ((n = read(file, buf, sizeof(buf))) > 0) capture(&result, 0, buf, n);
    }
    if (file >= 0) close(file);
    return result;
}

static int failures;
static void check(int condition, const char *name, const struct result *r) {
    printf("%s %s (exit=%d bytes=%zu/%zu/%zu restored=%d)\n",
           condition ? "PASS" : "FAIL", name, r->code,
           r->count[0], r->count[1], r->count[2], r->restored);
    if (!condition) {
        ++failures;
        printf("stdout: %.500s\nstderr: %.500s\nterminal: %.500s\n",
               r->text[0], r->text[1], r->text[2]);
    }
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strncmp(argv[1], "--", 2)) return helper(argc, argv);
    if ((argc != 2 && !(argc == 3 && !strcmp(argv[2], "compat"))) || getuid() != 0) {
        fprintf(stderr, "Usage (root): %s /absolute/path/to/isolated-su [compat]\n", argv[0]);
        return 2;
    }
    su_binary = argv[1];
    compat_mode = argc == 3;
    ssize_t n = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (n < 0) abort();
    self_path[n] = 0;
    setenv("TERM", "xterm-sud-test", 1);
    setenv("ASUD_TEST", "inherited", 1);
    umask(027);
    signal(SIGPIPE, SIG_IGN);
    pid_t daemon = fork();
    if (!daemon) {
        signal(SIGPIPE, SIG_DFL);
        int null = open("/dev/null", O_RDWR);
        for (int i = 0; i < 3; ++i) dup2(null, i);
        close(null);
        execl(su_binary, su_binary, "--daemon", (char *)NULL);
        _exit(97);
    }
    int ready = 0;
    for (int i = 0; i < 100 && !ready; ++i) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un address = { .sun_family = AF_UNIX };
        memcpy(address.sun_path + 1, TEST_SOCKET_NAME, sizeof(TEST_SOCKET_NAME) - 1);
        ready = !connect(fd, (struct sockaddr *)&address,
                         offsetof(struct sockaddr_un, sun_path) + sizeof(TEST_SOCKET_NAME));
        close(fd);
        if (!ready) usleep(20000);
    }
    if (!ready) { kill(daemon, SIGTERM); fprintf(stderr, "daemon not ready\n"); return 2; }
    char probe[8192], emit[8192], copy[8192], resize[8192], wait_cmd[8192];
    snprintf(probe, sizeof(probe), "%s --probe", self_path);
    snprintf(emit, sizeof(emit), "%s --emit", self_path);
    snprintf(copy, sizeof(copy), "%s --copy", self_path);
    snprintf(resize, sizeof(resize), "%s --resize", self_path);
    snprintf(wait_cmd, sizeof(wait_cmd), "%s --wait", self_path);
    char *payload = malloc(BULK);
    if (!payload) abort();
    uint64_t expected_hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < BULK; ++i) {
        payload[i] = (unsigned char)i;
        expected_hash = (expected_hash ^ (unsigned char)payload[i]) * UINT64_C(1099511628211);
    }
    struct result r = run_case(0, 0, copy, payload, BULK, 0);
    check(r.code == 0 && r.count[0] == BULK && r.hash[0] == expected_hash, "binary pipe and input EOF", &r);
    memset(payload, 'O', BULK);
    r = run_case(0, 0, "", NULL, 0, 10);
    check(r.code == (compat_mode ? 2 : 0), "short interactive option matches build mode", &r);
    r = run_case(0, 0, "", NULL, 0, 11);
    check(r.code == (compat_mode ? 2 : 0), "long interactive option matches build mode", &r);
    r = run_case(0, 0, "", NULL, 0, 12);
    check(r.code == 0 && !!strstr(r.text[0], "--interactive") == !compat_mode,
          "help matches build mode", &r);
    r = run_case(7, 0, probe, NULL, 0, 0);
    char expected_device[160];
    snprintf(expected_device, sizeof(expected_device), "DEVICE=%s\r\n", r.original_terminal);
    check(r.code == 0 && strstr(r.text[2], "TTY=111") && strstr(r.text[2], "SIZE=37,101") &&
          !!strstr(r.text[2], expected_device) == !compat_mode,
          compat_mode ? "-c automatically proxies terminal descriptors" :
                        "-c passes original terminal descriptors", &r);
    r = run_case(7, 1, probe, NULL, 0, 0);
    char expected_cwd[8192], current_cwd[4096];
    snprintf(expected_cwd, sizeof(expected_cwd), "CWD=%s", getcwd(current_cwd, sizeof(current_cwd)));
    check(r.code == 0 && strstr(r.text[2], "SIZE=37,101") &&
          strstr(r.text[2], "TERM=xterm-sud-test ENV=inherited") &&
          strstr(r.text[2], expected_cwd) &&
          strstr(r.text[2], "UMASK=027 ECHO=1 VINTR=29") && r.restored,
          "first PTY size, termios, environment, umask and restoration", &r);
    r = run_case(7, 1, probe, NULL, 0, 5);
    check(r.code == 0 && strstr(r.text[2], "SIZE=37,101") && r.restored,
          "/dev/tty aliases use the same PTY", &r);
    for (int mask = 0; mask < 8; ++mask) {
        r = run_case(mask, 1, probe, NULL, 0, 0);
        char expected[32], label[64];
        snprintf(expected, sizeof(expected), "TTY=%d%d%d", !!(mask & 1), !!(mask & 2), !!(mask & 4));
        snprintf(label, sizeof(label), "standard-stream TTY mask %d", mask);
        check(r.code == 0 && r.restored && strstr(r.text[mask & 2 ? 2 : 0], expected), label, &r);
    }
    for (int mask = 6; mask <= 7; ++mask) {
        r = run_case(mask, 1, "printf 'a\\nb\\n'", NULL, 0, 0);
        check(r.code == 0 && !strcmp(r.text[2], "a\r\nb\r\n"),
              mask == 6 ? "output-only PTY applies newline conversion once" :
                          "interactive PTY applies newline conversion once", &r);
    }
    r = run_case(5, 1, emit, NULL, 0, 0);
    check(r.code == 0 && r.os[0] == BULK && r.es[2] == BULK && !r.es[0] && r.restored,
          "stdout pipe and large terminal stderr stay separate", &r);
    r = run_case(4, 1, emit, NULL, 0, 0);
    check(r.code == 0 && r.os[0] == BULK && r.es[2] == BULK,
          "stderr-only PTY is drained", &r);
    r = run_case(5, 1, emit, NULL, 0, 6);
    check(r.code == 0 && r.os[0] == BULK && r.es[2] == BULK && r.restored,
          "regular stdout file and terminal stderr stay separate", &r);
    struct stat executable;
    if (stat(self_path, &executable)) abort();
    r = run_case(0, 0, copy, NULL, 0, 7);
    check(r.code == 0 && r.count[0] == (size_t)executable.st_size,
          "regular stdin file is passed directly", &r);
    r = run_case(6, 1, copy, payload, BULK, 0);
    check(r.code == 0 && r.os[2] == BULK && r.count[2] == BULK,
          "pipe stdin is never intercepted by the terminal pump", &r);
    r = run_case(7, 1, emit, NULL, 0, 0);
    check(r.code == 0 && r.os[2] == BULK && r.es[2] == BULK && r.restored,
          "large PTY output drains through exit", &r);
    r = run_case(7, 1, resize, NULL, 0, 1);
    check(r.code == 0 && strstr(r.text[2], "SIZE=49,131") && r.restored,
          "SIGWINCH propagation", &r);
    r = run_case(6, 1, resize, NULL, 0, 1);
    check(r.code == 0 && strstr(r.text[2], "SIZE=49,131"),
          "resize with non-TTY stdin", &r);
    r = run_case(7, 0, resize, NULL, 0, 1);
    check(r.code == 0 && strstr(r.text[2], "SIZE=49,131"),
          compat_mode ? "automatic PTY forwards SIGWINCH" : "direct mode forwards SIGWINCH", &r);
    r = run_case(7, 1, wait_cmd, NULL, 0, 2);
    check(r.code == 143 && r.restored, "SIGTERM restores the terminal", &r);
    r = run_case(0, 0, wait_cmd, NULL, 0, 2);
    check(r.code == 143, "non-TTY mode forwards termination signals", &r);
    r = run_case(7, 1, wait_cmd, NULL, 0, 9);
    check(r.code == 130 && r.restored, "terminal interrupt reaches remote foreground group", &r);
    char rawcopy[8192];
    snprintf(rawcopy, sizeof(rawcopy), "%s --rawcopy", self_path);
    r = run_case(7, 1, rawcopy, payload, BULK, 8);
    check(r.code == 0 && r.os[2] == BULK && r.count[2] == BULK + 6 && r.restored,
          "PTY input and output handle simultaneous backpressure", &r);
    r = run_case(1, 1, "read line; printf 'got:%s' \"$line\"", "hello\n", 6, 0);
    check(r.code == 0 && strstr(r.text[0], "got:hello") && r.restored,
          "input-only PTY restores terminal and drains echo", &r);
    r = run_case(0, 0, "exec 1>&-; sleep 1", NULL, 0, 0);
    check(r.code == 0 && r.early_stdout_eof, "stdout EOF does not wait for command exit", &r);
    r = run_case(0, 0, "exec 0<&-; sleep 1", payload, BULK, 0);
    check(r.code == 0 && r.broken_input, "closed command stdin gives upstream EPIPE", &r);
    r = run_case(0, 0, "kill -TERM $$", NULL, 0, 0);
    check(r.code == 143, "signal exit status", &r);
    r = run_case(0, 0, "exit 7", NULL, 0, 0);
    check(r.code == 7, "ordinary exit status", &r);
    r = run_case(0, 0, copy, NULL, 0, 3);
    check(r.code == 0, "closed stdin becomes /dev/null", &r);
    r = run_case(0, 0, "printf ok", NULL, 0, 4);
    check(r.code == 0 && !strcmp(r.text[0], "ok"), "closed stderr cannot alias protocol socket", &r);
    char script[8192];
    snprintf(script, sizeof(script), "%s --probe\nexit\n", self_path);
    r = run_case(7, 2, "interactive shell", script, strlen(script), 0);
    check(r.code == 0 && strstr(r.text[2], "SIZE=37,101") && r.restored,
          "default interactive shell", &r);
    char identity[8192];
    snprintf(identity, sizeof(identity), "%s --identity", self_path);
    const struct {
        const char *name;
        const char *args[12];
        int code;
        const char *expected;
    } identities[] = {
        {"default groups clear inherited supplements", {NULL}, 0, "GID=0 GROUPS=;"},
        {"numeric primary group", {"-g", "2000", NULL}, 0, "GID=2000 GROUPS=;"},
        {"named primary and mixed supplementary groups", {"--group", "shell", "-G", "log", "--supp-group", "3003", NULL}, 0, "GID=2000 GROUPS=1007,3003;"},
        {"first supplementary group selects primary", {"-G", "1000", "-G", "shell", NULL}, 0, "GID=1000 GROUPS=1000,2000;"},
        {"explicit primary overrides earlier supplementary group", {"-G", "1000", "-g", "shell", NULL}, 0, "GID=2000 GROUPS=1000;"},
        {"duplicate primary rejected", {"-g", "0", "--group", "root", NULL}, 2, NULL},
        {"unknown group rejected", {"-G", "sud_nonexistent_group", NULL}, 2, NULL},
        {"negative GID rejected", {"-g", "-1", NULL}, 2, NULL},
        {"overflow GID rejected", {"-g", "4294967296", NULL}, 2, NULL},
        {"reserved GID rejected", {"-G", "4294967295", NULL}, 2, NULL},
        {"duplicate context rejected", {"-Z", "u:r:su:s0", "--context", "u:r:su:s0", NULL}, 2, NULL},
        {"empty context rejected", {"-Z", "", NULL}, 2, NULL},
        {"missing group argument rejected", {"-g", NULL}, 2, NULL},
        {"missing context argument rejected", {"-Z", NULL}, 2, NULL}
    };
    for (size_t i = 0; i < sizeof(identities) / sizeof(identities[0]); ++i) {
        identity_options = identities[i].args;
        r = run_case(0, 0, identity, NULL, 0, 13);
        check(r.code == identities[i].code &&
              (!identities[i].expected || strstr(r.text[0], identities[i].expected)),
              identities[i].name, &r);
    }
    free(payload);
    kill(daemon, SIGTERM);
    waitpid(daemon, NULL, 0);
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
