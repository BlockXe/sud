# Terminal and pipe regression tests

The native test runner requires an Android development device with a root ADB
shell. It starts and stops its own daemon. The test client must be built with the
isolated socket name below; do not point the runner at an installed production `su`.

Using an Android NDK compiler for the device's ABI (the example commands use a
POSIX host shell):

```sh
mkdir -p bin
printf '#define SU_SOCKET_NAME "SUD_TTY_REGRESSION"\n' > bin/test_socket.h
"$CC" -O2 -Wall -Wextra -Werror -Iinclude -include bin/test_socket.h \
    src/daemon.c src/pts.c src/su.c -llog -o bin/su-test
"$CC" -O2 -Wall -Wextra -Werror tests/tty_regression.c -o bin/tty-regression
adb shell mkdir -p /data/local/tmp/sud-tty-regression
adb push bin/su-test bin/tty-regression /data/local/tmp/sud-tty-regression/
adb shell 'chmod 755 /data/local/tmp/sud-tty-regression/su-test /data/local/tmp/sud-tty-regression/tty-regression'
adb shell 'cd /data/local/tmp/sud-tty-regression && ./tty-regression /data/local/tmp/sud-tty-regression/su-test'
```

The runner creates PTYs and pipes itself, so `adb shell -t` is not needed. Each
case has a timeout. It covers:

- All eight TTY/pipe combinations of stdin, stdout and stderr.
- An interactive shell and direct `-c` execution.
- Initial size and termios, `/dev/tty` aliases, environment and umask.
- Window changes with TTY stdin and with pipe stdin.
- Binary pipe transfers, file redirection, stderr-only PTYs and separated output.
- Multi-megabyte output, output drainage at exit and simultaneous backpressure.
- Early EOF and EPIPE, ordinary/signal exit status, terminal interrupts and SIGTERM.
- Terminal restoration and closed standard descriptors.
- Primary/supplementary GIDs and group names, ordering and inherited-group clearing.
- Duplicate, missing and invalid group/context arguments.

Argument rejection can also be checked without root or a running daemon:

```sh
adb push tests/identity_parser.sh /data/local/tmp/sud-tty-regression/
adb shell 'sh /data/local/tmp/sud-tty-regression/identity_parser.sh /data/local/tmp/sud-tty-regression/su-test'
```

Test binaries stay in `/data/local/tmp/sud-tty-regression` for inspection. The test
daemon is stopped on normal completion. No system `su`, init service, mount or
SELinux configuration is changed.

To test the `make su-compat` behavior, add `-DSU_COMPAT_PTY=1` to the isolated
client's compilation command, then append `compat` when invoking the runner:

```sh
adb shell 'cd /data/local/tmp/sud-tty-regression && ./tty-regression /data/local/tmp/sud-tty-regression/su-test compat'
```

In this mode the runner uses `-c` without `-i`, verifies that it gets a new PTY,
and checks that both `-i` and `--interactive` are rejected and absent from help.
