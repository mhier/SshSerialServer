# ESP32SerialConsole

An ESP32-WROOM-32 board and firmware that provide

* a **remote serial console** for a Raspberry Pi: the Pi's UART is bridged to the
  network over SSH (Wi-Fi), so the Pi console is reachable from anywhere on the
  LAN, independent of the Pi's own network state;
* **power control** of the Pi: remote power button and boot-select lines, used
  by the `restart`, `recovery` and `bootsel` commands;
* **fan control**: a 12 V buck converter drives a 3-wire PC case fan; the
  firmware regulates the RPM in closed loop using the fan's tacho signal.

> **AI disclosure:** I wrote this firmware with the help of AI, using locally
> running open-weights models. I have not reviewed the code line by line;
> instead I had several AI reviewers go over it, and they found many defects I
> would never have found on my own. I am a professional software developer and
> use AI tools daily at work; the result is not perfect, but in my judgement it
> is better than what I would have produced without AI in the same time. Based
> on how I have built similar projects in the past, a hand-written version would
> have been a lot simpler: I would not have spent the time on automated tests
> and would have tested by hand instead, and the firmware would have carried far
> more security flaws. The project has been tested in real-world operation and
> is in production use.

## Hardware

KiCad project: `ESP32SerialConsole.kicad_sch` and `ESP32SerialConsole.kicad_pcb`
(76.2 x 50.8 mm, 2-layer). Fabrication files (Gerbers and drill) are in `fab/`.

### Connectors

| Ref | Value | Type | Purpose |
| --- | --- | --- | --- |
| J1 | `PROG` | 1x06 pin header | ESP32 programming: 1=GND, 2=EN, 3=NC, 4=TX0, 5=RX0, 6=IO0. Use a 3.3 V adapter with EN on RTS and IO0 on DTR; the board is powered from J2. |
| J2 | `POWER_IN` | JST-XH 1x04 | Board supply: 1=+5 V, 2=GND, 3=GND, 4=+12 V. The +5 V rail runs the logic; the +12 V rail only feeds the fan. |
| J3 | `FAN` | Molex KK 1x03 | 3-wire PC fan: 1=GND, 2=switched +12 V, 3=tacho. |
| J4 | `RESET` | 1x02 pin header | Manual reset (DNP). |
| J6 | `RPI_IFACE` | JST-PH 1x05 (2.0 mm) | All Raspberry Pi connections in one connector: 1=power-button output (open collector), 2=BOOT_SEL (330 R series), 3=RPI_TX, 4=GND, 5=RPI_RX. See the wiring below. |
| J9 | `EXT` | 1x06 pin header | Four ESP32 GPIOs (DNP, not fitted). |

### Wiring to the Raspberry Pi

J6 `RPI_IFACE` carries everything to the Pi (console UART 115200 8N1, power
button, boot select):

* Pins 3/4/5: console UART, taken from the Pi 5's dedicated 3-pin JST-SH debug
  connector between the two micro-HDMI ports (target-side pinout per the
  Raspberry Pi debug connector specification: 1=RX, 2=GND, 3=TX). Debug pin 1
  (RX) to J6 pin 3 (RPI_TX), debug pin 3 (TX) to J6 pin 5 (RPI_RX), debug
  pin 2 (GND) to J6 pin 4. Enable the serial console on the Pi if it is not
  enabled yet (raspi-config: Interface Options, Serial Port).
* Pin 1: open-collector power-button output; the Pi side supplies the
  pull-up. Connect to the Pi 5's external power-button connector.
* Pin 2: BOOT_SEL, driven through a 330 R series resistor; driving the line
  low asserts BOOT_SEL (used by the `recovery` and `bootsel` commands).
  Connect to the Pi's GPIO2.

### Mounting

The 3D-printable fixture `fixture.FCStd` (FreeCAD) attaches the PCB physically
to the 12 V Molex 4-pin connector of a Radxa Penta SATA HAT. Screw the PCB onto
the fixture with M3 thread inlays; the PCB has four M3 clearance holes.

## Firmware

ESP-IDF 5.x firmware (C++20) in `firmware/`. It provides

* an SSH server (wolfSSH/wolfSSL, public-key authentication only) reachable
  over Wi-Fi;
* a transparent bridge to the Raspberry Pi serial console (UART2, 115200 8N1);
* Pi power control: power-cycle (`restart`), power-cycle into recovery
  (`recovery`), manual BOOT_SEL (`bootsel`);
* fan control of the 3-wire case fan through the board's buck converter:
  25 kHz PWM, open loop (fixed duty) or closed-loop PI on the tacho RPM; the
  setting is persisted across reboots;
* field updates over `scp` with image validation and automatic rollback.

### Build

Prerequisites: Linux or macOS, CMake 3.16 or newer, GNU make, git, Python 3
with the `venv` module. The first configure of a build directory fetches
ESP-IDF, its tools and the wolfSSH submodule if they are not found on the
system (network access needed once); no ESP-IDF environment has to be sourced.

```sh
cmake -B firmware/build
cmake --build firmware/build
cd firmware/build && make test                  # host unit + script + QEMU tests
```

Local settings (Wi-Fi SSID and PSK, hostname, the bootstrap `authorized_keys`
seed, fan defaults, GPIO pins) live in the ESP32SerialConsole application menu:

```sh
cd firmware/build && make menuconfig
```

The active `sdkconfig` contains the Wi-Fi PSK. Keep it outside every
synchronised folder with ESP-IDF's `SDKCONFIG` override:

```sh
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/ESP32SerialConsole"
install -d -m 700 "$CONFIG_DIR"
install -m 600 firmware/sdkconfig "$CONFIG_DIR/sdkconfig"   # or sdkconfig.defaults for a fresh setup
cmake -B firmware/build -DSDKCONFIG="$CONFIG_DIR/sdkconfig"
cmake --build firmware/build
```

Useful build targets (run in `firmware/build/`): `make`, `make test`,
`make host-tests`, `make qemu-tests`, `make size`, `make flash ESPPORT=<port>`,
`make monitor ESPPORT=<port>`, `make ota`, `make help`.

### Flash and first boot

Program the board over the J1 programming header (pin order in the connector
table above; EN is driven by RTS, IO0 by DTR, 3.3 V levels):

```sh
cd firmware/build && make flash ESPPORT=/dev/ttyUSB0
make monitor ESPPORT=/dev/ttyUSB0            # ESP32 log output
```

On first boot the device joins the configured Wi-Fi network as a station and
logs its IP address on UART0. There is no mDNS: give it a DHCP reservation
plus a DNS record on your local DNS server, or use the logged IP directly.
The fan runs open loop at the configured default duty (50 %) until a fan
setting is stored.

### Usage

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

Each source IP is limited to two simultaneous pre-authentication handshakes and
four newly accepted connections per one-second window; a successful handshake
resets the rate window. These limits reduce single-source connection floods but
do not replace management-network filtering for distributed floods.

#### Console bridge

`ssh console@<device>` opens the Pi console in a raw terminal (no local echo,
Ctrl+C forwarded to the Pi). End the bridge with `Ctrl-]`, by closing the
session, or with `console kill` from a parallel command session. Recent Pi
output is replayed on entry.

#### Keys

Authentication is public-key only. The Kconfig bootstrap seed is imported into
the NVS keyring only when the keyring is empty; it is the way back in after an
NVS erase. Use a dedicated Ed25519 keypair as the bootstrap seed (passphrase-
protected, kept offline), never a personal identity key, and manage day-to-day
keys with `key add`/`key remove` over SSH. The executing session cannot remove
its own key (lockout protection).

#### Field update

Transfer the image over SSH to the fixed destination `/firmware.bin`; it is
validated and booted, and rolls back automatically if unhealthy:

```sh
scp -O firmware/build/esp32serialconsole.bin console@<device>:/firmware.bin
```

`-O` is required with OpenSSH 9.0 and later (the firmware has no SFTP). The
convenience target `cd firmware/build && make ota` runs the same upload.

### Tests

`make test` runs the Catch2 host unit tests (platform-independent cores), the
pytest regression tests for the helper scripts and the pytest QEMU smoke
tests (firmware over emulated Ethernet and SSH). `make host-tests` and
`make qemu-tests` run one layer separately; individual QEMU cases can be
selected with `ctest -R <name>`.

### Source layout

Paths are relative to `firmware/`:

| Path | Contents |
| --- | --- |
| `src/`, `header/` | application sources and public headers (component `src`) |
| `components/wolfssl/`, `components/wolfssh/`, `external/wolfssh/` | vendored wolfSSL, wolfSSH adapter and submodule |
| `test/host/`, `test/scripts/`, `test/qemu/` | host unit tests, helper-script tests, QEMU pytest harness |
| `cmake/` | build bootstrap and test automation |
| `doc/` | requirements (`doc/requirements/`) and specifications (`doc/specifications/`) |

## License

### Firmware license

The firmware, its tests and scripts, and the firmware documentation in
`firmware/` are licensed under GPLv3 (see [`LICENSE`](LICENSE)). The firmware
links wolfSSL/wolfSSH (GPLv3-or-commercial) and is therefore distributed under
GPLv3.

### Hardware license

The hardware design files and the corresponding hardware documentation,
including `ESP32SerialConsole.kicad_pcb`, `ESP32SerialConsole.kicad_pro`,
`ESP32SerialConsole.kicad_prl`, `ESP32SerialConsole.kicad_sch`,
`ESP32SerialConsole.step`, `fixture.FCStd` and the hardware sections of this
README, are licensed under the CERN Open Hardware Licence Version 2 - Strongly
Reciprocal (`CERN-OHL-S-2.0`). See
[`LICENSE-CERN-OHL-S-2.0.txt`](LICENSE-CERN-OHL-S-2.0.txt).

Copyright (C) 2026 Martin Hierholzer <martin.hierholzer@desy.de>.
