#!/system/bin/sh
# Unprivileged argument checks; no daemon or root access is required.
set -eu
binary=$1
expect_invalid() {
    status=0
    "$binary" "$@" >/dev/null 2>&1 || status=$?
    if [ "$status" -ne 2 ]; then
        echo "FAIL: expected exit 2, got $status: $*"
        exit 1
    fi
    echo "PASS: rejected $*"
}
expect_invalid -g 0 --group root -c 'exit 0'
expect_invalid -G sud_nonexistent_group -c 'exit 0'
expect_invalid -g -1 -c 'exit 0'
expect_invalid -g 4294967296 -c 'exit 0'
expect_invalid -G 4294967295 -c 'exit 0'
expect_invalid -Z u:r:su:s0 --context u:r:su:s0 -c 'exit 0'
expect_invalid -Z '' -c 'exit 0'
expect_invalid -g
expect_invalid -G
expect_invalid -Z
