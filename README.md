# sud(aemon)

## What is this?

`sud` is a simplistic `su` daemon for Corellium, and maybe other, Android devices. It is older [Superuser](https://github.com/koush/Superuser) code, slightly refactored and heavily stripped down to the pure basics. Simply put, it will allow anyone who requests for `su` to be granted it. This is *not* something you should run on your personal device, this is a huge security issue. However if you want to test things or allow anything to run with `root` privledges, this is for you. This binary could also be easily modified to log all incoming `su` requests for such things as simplistic "taint" trace or watching what binaries use it for.

### Build

Building should be rather simple, simply create a `Makefile.local` file to properly point to you compiled of choice (`CC`) and system root (`SYSROOT`). These are located inside your Android NDK (`ANDROID_NDK`) directory for most people. You can check the `Makefile.local.sample` in this repository as an example. Once this is done, simply run `make`.

```
diff@larry:../sud/ $ make
~/Android/Sdk/ndk/20.0.5594570/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang -o src/daemon.o src/daemon.c -c -O2 -Wall -Wextra -I./include/ 
~/Android/Sdk/ndk/20.0.5594570/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang -o src/pts.o src/pts.c -c -O2 -Wall -Wextra -I./include/ 
~/Android/Sdk/ndk/20.0.5594570/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang -o src/su.o src/su.c -c -O2 -Wall -Wextra -I./include/ 
~/Android/Sdk/ndk/20.0.5594570/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang -o bin/su src/daemon.o src/pts.o src/su.o -llog 
diff@larry:../sud/ $ ls -l bin 
total 44
-rwxrwxr-x 1 diff diff 41416 Jan 21 13:31 su
```

Alternatively, check the releases tab for a precompiled `su` binary.

`make su-compat` builds `bin/su-compat`, a variant where `-c` automatically
proxies terminal streams through a PTY. It does not accept or advertise `-i` or
`--interactive`. Pipes and files are still passed directly; a PTY is only used
for streams attached to a terminal, and `SUPERUSER_SEND_TTY` still bypasses it.
Install this binary as `su` when that behavior is required. `make` / `make su`
continues to build the default variant as `bin/su`. The variants use separate
object files and can be built together with `make su su-compat` without cleaning.

### CMake build

Use the Android NDK CMake toolchain; `Makefile.local` is not used by CMake.
For example, in PowerShell (with CMake and Ninja on PATH):

```powershell
$ndk = 'H:/AndroidSDK/ndk/27.0.12077973'
cmake -S . -B build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release
cmake --build build --target su su-compat
```

Outputs are `build/bin/su` and `build/bin/su-compat`. The targets have the same
behavior as their Make counterparts and can also be built individually.

`SUD_STATIC` defaults to `OFF` (dynamic Android libc/liblog). For fully static
executables, configure a separate build directory:

```powershell
cmake -S . -B build-static -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release -DSUD_STATIC=ON
cmake --build build-static --target su su-compat
```

Static outputs are under `build-static/bin`. Since the public NDK does not ship
`liblog.a`, static builds write error logs to stderr and omit debug/verbose logs;
dynamic builds retain logcat logging. Static linking does not remove the runtime
need for Android's shell, `/proc`, `/dev/pts` and the required kernel features.

### Terminal and pipe behavior

`su` opens an interactive root shell using a PTY for standard streams attached to
the same terminal. The initial terminal size and attributes are copied before the
command starts; subsequent window changes are forwarded. Terminal settings are
restored when the session ends, including catchable termination signals.

In the default build, `su -c 'command'` passes the original standard streams directly, like MagiskSU.
Use `su -i -c 'command'` (or `--interactive`) when the command needs a proxied
terminal. Only streams already attached to a terminal use the PTY: files and pipes
remain direct descriptors. In particular, `su -i -c 'command' | consumer` keeps
terminal stderr separate from the stdout pipe. If stdout and stderr both refer to
the same terminal, their PTY output is naturally combined on that terminal.
Descriptors pointing to a different terminal are passed directly.

The PTY pump uses `poll` and `signalfd`, bounded input/output buffers, and
nonblocking writes. It also follows window changes when stdin is a pipe and only
an output stream is a terminal. `SUPERUSER_SEND_TTY` still bypasses PTY proxying.

Commands inherit the client's working directory, umask and sanitized environment,
including `TERM`. Unless `-p`/`-m` is given, the existing target-user environment
adjustments still apply. Closed standard descriptors are replaced with
`/dev/null`. Pipe endpoints are closed in waiting processes so EOF and EPIPE do
not depend on the command exiting. Signal termination is reported as `128 + signal`.

**Update the client and restart `su --daemon` together.** The request protocol and
abstract socket address encoding have changed; an old daemon is not compatible.

### Groups and SELinux execution context

Both build variants accept `-g`/`--group` once and `-G`/`--supp-group`
repeatedly. Each value may be a decimal GID or a group name recognized by Android.
`-g` selects the primary group regardless of option order. Without `-g`, the first
`-G` selects the primary group and remains in the supplementary list. Without
either option the primary group defaults to the target UID. Supplementary groups
replace the daemon's inherited groups; an omitted `-G` means an empty list.
Group-setting failures abort execution.

`-Z`/`--context` accepts one nonempty SELinux execution context. The child attempts
to write it to `/proc/self/attr/exec` before executing the command. A write failure
is reported to stderr and execution continues in the existing context; no policy
is installed or modified. If the kernel rejects the subsequent exec transition,
the command fails normally. This option does not guarantee a successful transition.

```sh
su -g shell -G log -G 3003 -c 'id'
su -G 1000 -G shell -c 'id'  # primary GID 1000
su -Z u:r:su:s0 -c 'id -Z'
```

### Regression tests

See [tests/README.md](tests/README.md) for the native Android integration suite.
It uses an isolated socket and temporary binaries and does not replace the device's
installed `su`.

### Installing on Corellium Android Devices

Build the binaries in this repository following the directions in the `Build` section. Then on
the local machines connect to the device via `adb` and push the following files;

```
adb push init.sud.rc /data/local/tmp/
adb push bin/su /data/local/tmp/
```

Then get a `shell`, via `adb` and run the following commands;

```
su
/system/bin/mount -orw,remount /system
/vendor/bin/cp /data/local/tmp/su /system/xbin/su
/vendor/bin/chown root /system/xbin/su
/system/bin/chcon u:object_r:su_exec:s0 /system/xbin/su
/vendor/bin/chmod 06755 /system/xbin/su

/vendor/bin/cp /data/local/tmp/init.sud.rc /system/etc/init/init.sud.rc
/vendor/bin/chown root /system/etc/init/init.sud.rc
/system/bin/chcon u:object_r:system_file:s0 /system/etc/init/init.sud.rc
/vendor/bin/chmod 644 /system/etc/init/init.sud.rc

/system/bin/reboot
```

Note for Android 12 - there is no `/system` mount, so you will need to remount the root mount `/` instead. So replace the above mount with `/system/bin/mount -orw,remount /`

## License

These files are a mash-up and refactor from a number of sources. We've retained both the
licensing from all those files and added ourselves to any files modified. If we've somehow
missed anyone from the files in the transition, please submit a pull request and we will
fix it as soon as possible!

```
   Copyright 2020, Corellium, LLC
   Copyright 2013, Tan Chee Eng (@tan-ce)
   Copyright 2010, Adam Shanks (@ChainsDD)
   Copyright 2008, Zinx Verituse (@zinxv)
  
   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at
  
       http://www.apache.org/licenses/LICENSE-2.0
  
   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
```
