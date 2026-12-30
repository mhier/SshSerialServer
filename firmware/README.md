# ESP32SerialConsole - firmware

Native ESP-IDF 5.x firmware for the `ESP32SerialConsole` board
(ESP32-WROOM-32): a headless SSH-reachable serial-console front end for a
Raspberry Pi plus a closed/open-loop 3-wire fan controller.

Written in modern C++ (`.cpp`/`.hpp`, C++20, RAII, no heap allocations in
project code) - see `doc/specifications/SPEC-000-coding-standard.md`.

## Status

Implemented and covered by automated tests: boot and logging, Ethernet with
static and DHCP addressing, Ed25519 host key in LittleFS, SSH server with
keyring-based user authentication and two concurrent session slots (console
bridge and commands), the console command set, Raspberry Pi control, serial
bridge, fan control and OTA update over SCP.

Verification has two layers, both driven by CTest (see *Build and test*):
Catch2 host unit tests for the platform-independent cores and the pytest
QEMU smoke tests, which exercise the firmware over emulated Ethernet and SSH.

Outstanding: operation on the real board (hardware bring-up).

## Repository layout

| Path | Contents |
| --- | --- |
| `CMakeLists.txt` | the project file (no source lists) |
| `cmake/` | build bootstrap and test automation |
| `src/` | the firmware component: all application sources (component name `src`) |
| `header/` | the component's public headers |
| `components/wolfssl/` | vendored wolfSSL 5.9.4 ESP-IDF component with the shared `user_settings.h` |
| `components/wolfssh/` | ESP-IDF adapter registering the wolfSSH submodule as a component |
| `external/wolfssh/` | wolfSSH v1.6.0-stable git submodule (upstream sources) |
| `test/host/` | Catch2 host unit tests (standalone build, no ESP-IDF) |
| `test/qemu/` | pytest QEMU harness, its test images and SSH keys |
| `scripts/check_no_heap.py` | build-time check that project code allocates no heap |
| `doc/` | requirements and specifications |

## Prerequisites

- Linux or macOS, CMake (at least 3.16), GNU make, `git`, and a Python 3 with
  the `venv` module.
- Network access for the first configure of a build directory: it fetches
  whatever is missing (see *Where the dependencies live*).
- No ESP-IDF environment is needed: `export.sh` does not have to be sourced.
  A set `IDF_PATH`/`IDF_TOOLS_PATH` is only the first lookup candidate.

The generator must be `Unix Makefiles`; the build-time environment is provided
by the build directory itself.

## Get the sources

```sh
git clone --recurse-submodules <url>
```

The configure step fetches the wolfSSH submodule itself when it is missing, so
a plain clone works as well.

## Build and test

Everything runs through a single CMake build directory:

```sh
cmake -B build                                  # once per build directory
cmake --build build                             # or: cd build && make
cd build && make test                           # host unit tests + QEMU tests
cd build && make flash ESPPORT=/dev/ttyUSB0     # program the board
cd build && make monitor ESPPORT=/dev/ttyUSB0   # UART0
```

### Local credentials and Nextcloud

The active `sdkconfig` contains local credentials, including the Wi-Fi PSK. Keep
it in a private directory outside every synchronised folder by passing ESP-IDF's
native `SDKCONFIG` override at configure time. From `firmware/`, an existing
operator configuration can be migrated without printing it:

```sh
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/ESP32SerialConsole"
install -d -m 700 "$CONFIG_DIR"
install -m 600 sdkconfig "$CONFIG_DIR/sdkconfig"
cmake -B build -DSDKCONFIG="$CONFIG_DIR/sdkconfig"
cmake --build build
```

For a fresh setup, copy `sdkconfig.defaults` instead of `sdkconfig` in the third
line, then fill in the required local Kconfig settings before configuring. Set
`CONFIG_DIR` again in a new shell, or pass its absolute path directly. Later
`cmake --build build` and `make menuconfig` commands reuse the cached external
path. ESP-IDF handles the override directly; no wrapper or source-tree copy is
needed.

The repository's top-level `.sync-exclude.lst` also excludes the in-tree
`sdkconfig`, its backup, generated firmware and test build trees, their logs,
and the ephemeral QEMU run directory. Its paths are deliberately explicit:
tracked files such as `sdkconfig.defaults`, `sdkconfig.defaults.qemu` and the
QEMU test sources remain synchronised. This protects future synchronisation but
does not remove existing local, server-side or history copies and does not
rotate an exposed PSK; those remain separate operator actions. Keep the build
trees excluded because they necessarily contain generated copies of the active
configuration even when `SDKCONFIG` is external.

#### Dedicated bootstrap key migration

A personal identity key must not be reused as the bootstrap recovery seed. A
compromise of that private key would otherwise recover every device with the
same seed. Prefer one dedicated Ed25519 keypair per device, or per deliberately
bounded recovery group, and keep its passphrase-protected private half offline.
The public seed is not secret, and empty-keyring re-import is the intended
recovery behaviour (REQ-004-01/02); selecting and protecting the corresponding
private key is an operator responsibility that firmware cannot infer.

All commands in this subsection are manual operator actions. Run them
interactively and check each result before continuing; none of them is part of
the build or documentation process.

**1. Create and fingerprint the dedicated keypair.** On a trusted administration
system, choose a directory on encrypted removable storage outside all source and
synchronised trees. Replace the example path accordingly:

```sh
KEY_DIR=/path/to/private/offline/keyring
install -d -m 700 "$KEY_DIR"
umask 077
ssh-keygen -t ed25519 -a 100 \
  -f "$KEY_DIR/bootstrap_ed25519" \
  -C "esp32serialconsole-bootstrap"
ssh-keygen -y -f "$KEY_DIR/bootstrap_ed25519" \
  > "$KEY_DIR/bootstrap_ed25519.pub"
ssh-keygen -lf "$KEY_DIR/bootstrap_ed25519.pub"
```

Enter a new, unique passphrase when prompted and do not leave it empty. Do not
put the private key or passphrase in Kconfig, on a command line or in any source
or synchronised tree. After provisioning, unmount the removable storage and
keep it offline; only its public-key line enters the firmware seed and device
keyring.

**2. Replace the external recovery seed.** With the out-of-tree `SDKCONFIG`
configuration described above, from `firmware/` run:

```sh
cd build && make menuconfig
```

Under `ESP32SerialConsole application`, set `Bootstrap authorized_keys seed` to
only the single public-key line from `$KEY_DIR/bootstrap_ed25519.pub`, replacing
the old personal seed. Never use the private-key file. Save to the cached
external configuration, not an in-tree `sdkconfig`, then run `make` in that same
build directory and install the image by the normal flash or field-update
procedure. The changed seed becomes the recovery path only in the installed
image. Merely changing it does not change an already populated NVS keyring.

**3. Migrate an existing device without self-lockout.** Substitute the device
and existing private-key path, then use the old key only to add and inspect the
new public key:

```sh
DEVICE=console@<device>
OLD_KEY=/path/to/existing/personal_ed25519
NEW_KEY="$KEY_DIR/bootstrap_ed25519"
ssh -p 22 -i "$OLD_KEY" -o IdentitiesOnly=yes "$DEVICE" "key list"
ssh -p 22 -i "$OLD_KEY" -o IdentitiesOnly=yes "$DEVICE" \
  "key add $(cat "$NEW_KEY.pub")"
ssh -p 22 -i "$OLD_KEY" -o IdentitiesOnly=yes "$DEVICE" "key list"
ssh-keygen -lf "$NEW_KEY.pub"
```

Check that the device's new entry has the fingerprint printed by `ssh-keygen`.
Now authenticate in a separate command session with the new key:

```sh
ssh -p 22 -i "$NEW_KEY" -o IdentitiesOnly=yes "$DEVICE" "key list"
```

Do not continue unless this command succeeds and lists the new key. If it fails,
stop and resolve the problem while the old key is still authorised. After a
successful new-key login, record the old fingerprint from `key list` and remove
that old key by fingerprint, which avoids index renumbering:

```sh
OLD_FP='SHA256:replace-with-the-old-key-fingerprint'
ssh -p 22 -i "$NEW_KEY" -o IdentitiesOnly=yes "$DEVICE" \
  "key remove $OLD_FP"
ssh -p 22 -i "$NEW_KEY" -o IdentitiesOnly=yes "$DEVICE" "key list"
ssh -p 22 -i "$OLD_KEY" -o IdentitiesOnly=yes "$DEVICE" status
```

The last command must be rejected; the preceding command must show the new key
and no old fingerprint. Removing the old key from a session authenticated by
that same key would be refused by the lockout protection, which is why the
successful separate new-key session is mandatory. Do not use `key clear yes` or
erase NVS for this migration: either would remove other runtime keys, and an
NVS erase also discards the existing keyring before the seed can be imported.
The seed is imported only when the keyring is empty, for recovery after an NVS
erase; it is not a privileged key during normal operation.

The configure step resolves ESP-IDF and its tools, installs what is missing
under `build/deps/`, fetches the wolfSSH submodule and creates the Python
environment for the QEMU tests. It reports what it found:

```text
-- FW: using ESP-IDF v5.5.6 at /home/user/software/sources/esp-idf
-- FW: using ESP-IDF tools at /home/user/software/tools/espressif
-- FW: compiler /home/user/software/tools/espressif/tools/xtensa-esp-elf/.../xtensa-esp32-elf-gcc
-- FW: using pytest 9.2.0 (build/deps/pyvenv/bin/pytest)
```

The targets of the build directory:

| Command | Effect |
| --- | --- |
| `make` | build the firmware |
| `make test` | host unit tests and all QEMU smoke tests (one CTest entry per case) |
| `make host-tests` | host unit tests only (fast gate) |
| `make qemu-tests` | QEMU smoke tests only |
| `make check` | same as `make test` |
| `make size` | built image sizes |
| `make flash ESPPORT=<port>` | program the board (default port detection when unset) |
| `make monitor ESPPORT=<port>` | UART0 monitor, with backtrace decoding |
| `make ota` | upload the built image to `pvecon:/firmware.bin` over scp (default SSH key; `-O`) |
| `make help` | all targets |

The QEMU suite builds its own images under `test/qemu/build/` with the same
build system. The setup test `qemu-images` builds the shared images, key and
base flash image once; each test case is a separate CTest test (`qemu-01-boot-smoke`,
`qemu-07-rollback`, ...) that depends on it. They can therefore be selected and
rerun individually, for example `ctest -R qemu-07-rollback`, and run in
parallel with `ctest -j$(nproc)`. The port is chosen at flash time with
`ESPPORT`; without it esptool detects the board itself. `ESPBAUD` sets the baud
rate.

## Serial console

Log in without a command. OpenSSH requests a PTY automatically for an
interactive login, which keeps the local terminal in raw mode: no local echo,
password prompts stay hidden, and Ctrl+C is forwarded to the Pi instead of
terminating the local `ssh` client:

```sh
ssh -p 22 console@<device>
```

The `console` exec command (`ssh -p 22 console@<device> console`) gives the
same bridge for scripts; when used interactively it needs `-t` for the raw
terminal behaviour. The bridge ends with `Ctrl-]`, when the SSH channel
closes, or when a parallel command session runs `console kill`.

Two SSH sessions are served concurrently: one console bridge session and one
command session. The console slot is exclusive, so a second `console` request
while a bridge is active is refused with an error naming `console kill` and a
non-zero exit status; the active bridge is unaffected. `console kill` ends the
active bridge session and frees the console slot (with no active bridge it
reports that none was active); both cases exit 0.

Commands (`status`, `fan`, `restart`, `recovery`, `bootsel`, `scp` and the key
and host-key commands) run in parallel to an active bridge session: their
output goes only to their own SSH channel and never into the bridged Pi
stream. Further command requests wait for the command slot and run when the
running command finishes; they are never refused.

`reboot` and a committed `scp` update end all sessions (the console bridge and
every waiting command) and restart the device.

## Commands

Every action is one `ssh -p <port> <user>@<device> "<command>"` invocation;
`ssh` without a command prints the same list and opens the console when a PTY
is allocated (`REQ-005`, `SPEC-007`):

| Command | Effect |
| --- | --- |
| `console` | bridge the Raspberry Pi console (alias `serial`) |
| `console kill` | terminate the active console bridge session and free the console slot |
| `restart` | power-cycle the Raspberry Pi |
| `recovery` | power-cycle the Raspberry Pi into recovery |
| `bootsel recovery` | assert BOOT_SEL without a power pulse |
| `bootsel normal` | release BOOT_SEL without a power pulse |
| `bootsel` | report the BOOT_SEL level |
| `status` | status lines, one `key: value` per line |
| `fan` | fan mode and live state |
| `fan <rpm>` | closed-loop setpoint (persisted) |
| `fan duty <pct>` | open-loop fixed duty (persisted) |
| `fan on` / `fan off` | enable from the stored setting / stop the drive |
| `key list` | list the authorized keys |
| `key add <line>` | add an authorized_keys line |
| `key remove <index or SHA256:fp>` | remove one key |
| `key clear yes` | remove all keys except the session's own |
| `hostkey fp` | print the host-key fingerprint |
| `hostkey regen` | rotate the host key |
| `reboot` | reboot the device |
| `exit` / `quit` | close the session |
| `help` | print the help text |

`status` reports `sessions` (number of occupied session slots, 1 or 2 because
`status` itself runs in the command slot; waiting connections are not
sessions) and `console_session` (`active` while the console bridge slot is
occupied, otherwise `none`), next to the version, network, fan, key, OTA and
post-mortem fields.

## Limitations

- One console bridge session at a time: a second `console` request is refused
  as described above, and `console kill` from a parallel command session ends
  a forgotten one.
- One command at a time: further command requests wait for the command slot
  for as long as the running command takes (seconds for `restart`/`recovery`,
  the whole upload for `scp`). At most four connections are held at once
  (console session, running command, waiting connections); a connection beyond
  that bound is refused.
- `reboot` and a committed `scp` update end every other session.
- The key lockout protects only the executing session's own key: a key that
  authenticated a parallel console session is not protected from `key remove`
  or `key clear yes`.
- Replayed console history is byte-exact but unlabelled: the client cannot
  tell replayed Pi output from live output.
- `restart` and `recovery` cut the Pi's power without a clean shutdown
  (`shutdown -r now` on the Pi console is the graceful alternative).

## Field update

An image is transferred over SSH with `scp` to the fixed destination
`/firmware.bin` and then validated and booted (see `REQ-006-firmware-update.md`):

```sh
scp -O build/esp32serialconsole.bin console@<device>:/firmware.bin
```

The convenience target `make ota` runs exactly this for the host `pvecon`
(using the configured SSH user, port and the default SSH identity):

```sh
cd build && make ota
```

`-O` is required with OpenSSH 9.0 and later: those clients use the SFTP
protocol by default, while the wolfSSH server in the firmware has no SFTP
subsystem and rejects the subsystem request. The `-O` flag selects the legacy
SCP protocol.

## Where the dependencies live

Everything the build installs is kept in the build directory and reused on
every later configure, so only the first configure of a build directory needs
network access:

```text
build/
├── deps/
│   ├── esp-idf/   ESP-IDF checkout, created only when none was found
│   ├── tools/     toolchain, QEMU, IDF Python environment
│   └── pyvenv/    Python virtual environment with the pinned pytest
├── fw-make.sh     make program that provides the build-time environment
└── GNUmakefile    same for a make typed in the build directory
```

An existing ESP-IDF and tools installation is reused when it is found: the
build probes `FW_IDF_PATH` and `$IDF_PATH`, then `build/deps/esp-idf`, then
`~/software/sources/esp-idf`, `~/esp/esp-idf`, `~/esp-idf` and
`/opt/esp-idf`; for the tools it probes `FW_IDF_TOOLS_PATH` and
`$IDF_TOOLS_PATH`, then `build/deps/tools`, then `~/.espressif` and
`~/software/tools/espressif`. A candidate is only used when it really works,
and the result is cached, so a second configure repeats neither the probe nor
any download. `cmake -U 'FW_*'` starts the resolution over.

The cache variables below override the resolution:

| Variable | Meaning |
| --- | --- |
| `FW_DEPS_DIR` | root of everything the build installs (default `build/deps`) |
| `FW_IDF_PATH` | ESP-IDF checkout to use |
| `FW_IDF_TOOLS_PATH` | tools directory to use |
| `FW_IDF_VERSION` | ESP-IDF release tag downloaded when none is found (default `v5.5.6`) |
| `FW_PYTEST_VENV` | environment with the pytest for the QEMU suite |
| `FW_PYTEST_EXECUTABLE` | pytest to run instead of the managed one |

## Accepted exceptions in the source tree

Four things can live in the source tree at their tools' default locations; all
are generated and none is committed:

| Path | Owner |
| --- | --- |
| `managed_components/` | the IDF component manager, which has no override for its location |
| `external/wolfssh/` | git, which materialises submodules only at their recorded path |
| `sdkconfig`, `sdkconfig.old` | ESP-IDF when `SDKCONFIG` is not set; use the external location described above |
| `test/qemu/build/`, `test/qemu/run/` | the test harness: per-image builds and the ephemeral client key |

## Documentation

| Location | Contents |
| --- | --- |
| `doc/requirements/` | What the firmware must do (IDs `REQ-...` and `NFR-000-...`, MoSCoW priority) |
| `doc/requirements/README.md` | Requirements index and ID/traceability conventions |
| `doc/specifications/` | How it is built (IDs `SPEC-...`), each implementing one or more requirements |
| `doc/specifications/README.md` | Specification index |

Start with `doc/requirements/README.md`.

## License

GPLv3 (see the top-level `LICENSE`). The firmware links wolfSSL/wolfSSH
(GPLv3-or-commercial) and therefore is distributed under GPLv3 (`NFR-000-12`).

Copyright (C) 2026 Martin Hierholzer <martin.hierholzer@desy.de>.
