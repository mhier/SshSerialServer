# ESP32SerialConsole

An ESP32-WROOM-32 board and firmware that provide

* a **remote serial console** for a Raspberry Pi: the Pi's UART is bridged to the
  network over SSH (Wi-Fi), so the Pi console is reachable from anywhere on the
  LAN, independent of the Pi's own network state;
* **power control** of the Pi: remote power button and boot-select lines, used
  by the `restart`, `recovery` and `bootsel` commands;
* **fan control**: a 12 V buck converter drives a 3-wire PC case fan; the
  firmware regulates the RPM in closed loop using the fan's tacho signal.

Hardware and firmware have been tested in real world operation.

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

* Pins 3/4/5: console UART. RPI_TX (pin 3) to the Pi TX (GPIO 14), RPI_RX
  (pin 5) to the Pi RX (GPIO 15), GND (pin 4) to Pi GND. Enable the serial
  console on the Pi.
* Pin 1: open-collector power-button output; the Pi side supplies the
  pull-up. Connect across the Pi's power-button input; on a Raspberry Pi 5
  that is the J2 pads, electrically parallel to the onboard button.
* Pin 2: BOOT_SEL, driven through a 330 R series resistor; driving the line
  low asserts BOOT_SEL (used by the `recovery` and `bootsel` commands).

### Mounting

The 3D-printable fixture `fixture.FCStd` (FreeCAD) attaches the PCB physically
to the 12 V Molex 4-pin connector of a Radxa Penta SATA HAT. Screw the PCB onto
the fixture with M3 thread inlays; the PCB has four M3 clearance holes.

## Firmware

See [`firmware/README.md`](firmware/README.md) for building, flashing and
using the firmware (SSH access, console bridge, commands, fan control, field
update).
