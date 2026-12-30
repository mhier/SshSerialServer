# ESP32SerialConsole firmware

ESP-IDF 5.x firmware (C++20) for the `ESP32SerialConsole` board
(ESP32-WROOM-32). It provides

* an SSH server (wolfSSH/wolfSSL, public-key authentication only) reachable
  over Wi-Fi;
* a transparent bridge to the Raspberry Pi serial console (UART2, 115200 8N1);
* Pi power control: power-cycle (`restart`), power-cycle into recovery
  (`recovery`), manual BOOT_SEL (`bootsel`);
* fan control of the 3-wire case fan through the board's buck converter:
  25 kHz PWM, open loop (fixed duty) or closed-loop PI on the tacho RPM; the
  setting is persisted across reboots;
* field updates over `scp` with image validation and automatic rollback.

The firmware has been tested in real world operation.

## Build

Prerequisites: Linux or macOS, CMake 3.16 or newer, GNU make, git, Python 3
with the `venv` module. The first configure of a build directory fetches
ESP-IDF, its tools and the wolfSSH submodule if they are not found on the
system (network access needed once); no ESP-IDF environment has to be sourced.

```sh
cmake -B build
cmake --build build
cd build && make test                           # host unit + QEMU tests
```

Local settings (Wi-Fi SSID and PSK, hostname, the bootstrap `authorized_keys`
seed, fan defaults, GPIO pins) live in the ESP32SerialConsole application menu:

```sh
cd build && make menuconfig
```

The active `sdkconfig` contains the Wi-Fi PSK. Keep it outside every
synchronised folder with ESP-IDF's `SDKCONFIG` override:

```sh
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/ESP32SerialConsole"
install -d -m 700 "$CONFIG_DIR"
install -m 600 sdkconfig "$CONFIG_DIR/sdkconfig"   # or sdkconfig.defaults for a fresh setup
cmake -B build -DSDKCONFIG="$CONFIG_DIR/sdkconfig"
cmake --build build
```

Useful build targets (run in `build/`): `make`, `make test`, `make
host-tests`, `make qemu-tests`, `make size`, `make flash ESPPORT=<port>`,
`make monitor ESPPORT=<port>`, `make ota`, `make help`.

## Flash and first boot

Program the board over the J1 programming header (pin order in the top-level
README; EN is driven by RTS, IO0 by DTR, 3.3 V levels):

```sh
cd build && make flash ESPPORT=/dev/ttyUSB0
make monitor ESPPORT=/dev/ttyUSB0            # ESP32 log output
```

On first boot the device joins the configured Wi-Fi network as a station and
logs its IP address on UART0. There is no mDNS: give it a DHCP reservation
plus a DNS record on your local DNS server, or use the logged IP directly.
The fan runs open loop at the configured default duty (50 %) until a fan
setting is stored.

## Usage

Every action is one SSH command; a bare `ssh` prints the same list:

```sh
ssh console@<device>                 # help, or the console bridge with a PTY
ssh console@<device> status          # one "key: value" line per field
ssh console@<device> "fan 1200"      # closed-loop setpoint, persisted
```

| Command | Effect |
| --- | --- |
| `console` | bridge the Raspberry Pi console (alias `serial`) |
| `console kill` | terminate the active console bridge session |
| `restart` | power-cycle the Raspberry Pi |
| `recovery` | power-cycle the Raspberry Pi into recovery |
| `bootsel recovery` / `bootsel normal` | assert / release BOOT_SEL |
| `bootsel` | report the BOOT_SEL level |
| `status` | status lines (version, network, fan, keys, OTA, post-mortem) |
| `fan` | fan mode and live state |
| `fan <rpm>` | closed-loop setpoint (persisted) |
| `fan duty <pct>` | open-loop fixed duty (persisted) |
| `fan on` / `fan off` | enable from the stored setting / stop the drive |
| `key list` / `key add <line>` / `key remove <index or SHA256:fp>` / `key clear yes` | keyring management |
| `hostkey fp` / `hostkey regen` | host-key fingerprint / rotation |
| `reboot` | reboot the device |
| `exit` / `quit` / `help` | session control |

Two SSH sessions are served concurrently: one exclusive console bridge and one
command session (further commands queue). `restart`/`recovery` cut the Pi's
power without a clean shutdown; use `shutdown -r now` on the Pi for a graceful
reboot.

### Console bridge

`ssh console@<device>` opens the Pi console in a raw terminal (no local echo,
Ctrl+C forwarded to the Pi). End the bridge with `Ctrl-]`, by closing the
session, or with `console kill` from a parallel command session. Recent Pi
output is replayed on entry.

### Keys

Authentication is public-key only. The Kconfig bootstrap seed is imported into
the NVS keyring only when the keyring is empty; it is the way back in after an
NVS erase. Use a dedicated Ed25519 keypair as the bootstrap seed (passphrase-
protected, kept offline), never a personal identity key, and manage day-to-day
keys with `key add`/`key remove` over SSH. The executing session cannot remove
its own key (lockout protection).

### Field update

Transfer the image over SSH to the fixed destination `/firmware.bin`; it is
validated and booted, and rolls back automatically if unhealthy:

```sh
scp -O build/esp32serialconsole.bin console@<device>:/firmware.bin
```

`-O` is required with OpenSSH 9.0 and later (the firmware has no SFTP). The
convenience target `cd build && make ota` runs the same upload.

## Tests

`make test` runs the Catch2 host unit tests (platform-independent cores) and
the pytest QEMU smoke tests (firmware over emulated Ethernet and SSH).
`make host-tests` and `make qemu-tests` run the two layers separately;
individual QEMU cases can be selected with `ctest -R <name>`.

## Source layout

| Path | Contents |
| --- | --- |
| `src/`, `header/` | application sources and public headers (component `src`) |
| `components/wolfssl/`, `components/wolfssh/`, `external/wolfssh/` | vendored wolfSSL, wolfSSH adapter and submodule |
| `test/host/`, `test/qemu/` | host unit tests, QEMU pytest harness |
| `cmake/` | build bootstrap and test automation |
| `doc/` | requirements (`doc/requirements/`) and specifications (`doc/specifications/`) |

## License

GPLv3 (see the top-level `LICENSE`). The firmware links wolfSSL/wolfSSH
(GPLv3-or-commercial) and is therefore distributed under GPLv3.

Copyright (C) 2026 Martin Hierholzer <martin.hierholzer@desy.de>.
