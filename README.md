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
| J1 | `PROG` | 1x06 pin header | ESP32 programming: 1=+3.3 V, 2=GND, 3=TX0, 4=RX0, 5=IO0 (DTR), 6=EN (RTS). Use a 3.3 V adapter. |
| J2 | `POWER_IN` | JST-XH 1x04 | Board supply: 1=+5 V, 2=GND, 3=GND, 4=+12 V. The +5 V rail runs the logic; the +12 V rail only feeds the fan. |
| J3 | `FAN` | Molex KK 1x03 | 3-wire PC fan: GND, switched +12 V, tacho. |
| J4 | `RESET` | 1x02 pin header | Manual reset (DNP). |
| J6 | `RPI_CONSOLE` | JST-XH 1x03 | Pi UART: 1=Pi TX, 2=GND, 3=Pi RX (115200 8N1). |
| J7 | `RPI_PWR_BTN` | Molex KK 1x02 | Open-collector power-button output (1) and GND (2). |
| J8 | `RPI_BOOT_SEL` | JST-XH 1x02 | Boot-select strap (1) and GND (2); pulling the strap low asserts BOOT_SEL. |
| J9 | `EXT` | 1x06 pin header | Four ESP32 GPIOs (DNP, not fitted). |

### Wiring to the Raspberry Pi

* J6: Pi TX (GPIO 14) to pin 1, GND to pin 2, Pi RX (GPIO 15) to pin 3. Enable
  the serial console on the Pi.
* J7: across the Pi's power-button input (on a Raspberry Pi 5: the J2 pads,
  electrically parallel to the onboard button). The Pi side supplies the
  pull-up.
* J8: across the Pi's BOOT_SEL pin and GND.

### Mounting

The 3D-printable fixture `fixture.FCStd` (FreeCAD) attaches the PCB physically
to the 12 V Molex 4-pin connector of a Radxa Penta SATA HAT. Screw the PCB onto
the fixture with M3 thread inlays; the PCB has four M3 clearance holes.

## Firmware

See [`firmware/README.md`](firmware/README.md) for building, flashing and
using the firmware (SSH access, console bridge, commands, fan control, field
update).
