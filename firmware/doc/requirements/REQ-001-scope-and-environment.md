# REQ-001 — Scope, Target Hardware and Operating Environment

**Category:** Scope / system context
**Status:** Changed (2026-12-29)

> **Changed (2026-12-29):** added the parallel-access usage scenario
> (`REQ-003-05`).

---

## REQ-001-01 — Deliverable is a pure ESP-IDF project in modern C++ (Must)

The firmware is a native **ESP-IDF 5.x CMake project** living in `firmware/`,
written in **modern C++** (`.cpp`/`.hpp`, see `NFR-000-13`) with the ESP-IDF C
APIs used natively (`esp_wifi`, `esp_eth`, `esp_netif`, `esp_ota`,
`esp_partition`, `nvs_flash`, LEDC, GPIO interrupts, UART, LittleFS). No Arduino core,
no Arduino-ESP32 component, no `main/` directory, no hand-rolled C-style code.

**Traceability:** project `README.md`; `NFR-000-13` / `SPEC-000` (language
rules); `SPEC-001` (build configuration).

## REQ-001-02 — Target board and module (Must)

- MCU: **ESP32-WROOM-32** (no PSRAM), 4 MB external NOR flash, 1.6 mm FR4,
  1 oz copper.
- The board is the existing `ESP32SerialConsole` PCB (76.2 × 50.8 mm), a
  12 V/5 V fan controller with an ESP32 serial-console front end.
- The board sits inside the fan airflow; the fan is firmware-controlled.

## REQ-001-03 — Board interfaces owned by the firmware (Must)

| Function | Signal | Pin | Electrical convention |
|---|---|---|---|
| Fan PWM | `FAN_PWM` | IO21 | LEDC @ 25 kHz, **high duty = fan on** (Q2/Q1 high-side PNP chain is non-inverting) |
| Fan tacho | `TACHO` | IO13 | PCNT hardware edge count on both edges, polled with microsecond timestamps, R7 1 k pull-up to 3.3 V, D2/D3 clamps, 2 pulses/rev |
| RPi console TX/RX | `RPI_TX`/`RPI_RX` | IO16 / IO17 | UART2, 115200 8N1, module has no PSRAM so these pins are free |
| RPi power button | `RPI_PWR` | IO26 | Q3 BC548 open collector; **drive high = button pressed**, board supplies the pull-up |
| RPi BOOT_SEL | `RPI_BOOT_SEL` | IO27 | 2.7 k series; **drive low = BOOT_SEL asserted** |
| ESP32 debug console | UART0 | IO1/IO3 | IDF log console, kept free of console-bridge traffic |
| Programming | `PROG` header | IO0/EN/TX0/RX0 | 3.3 V adapter, EN←RTS, IO0←DTR |

The pin numbers are Kconfig options with the above defaults.

**Traceability:** board schematic `ESP32SerialConsole.kicad_sch` (net/pin
assignments); `REQ-007`, `REQ-009`.

## REQ-001-04 — Untouched board facilities (Will not implement)

`EXT1–4` (IO32/IO33/IO25/IO23 on the DNP `J9`) are not implemented and remain unused.
`J4` (reset), `C4` (tacho filter, DNP) are not driven by firmware. No KiCad
changes are part of this deliverable.

## REQ-001-05 — Deployment context (Must)

- The device is installed in a 5 V/12 V appliance (JST XH `POWER_IN`), with a
  Raspberry Pi attached via `RPI_CONSOLE`, `RPI_PWR_BTN` and `RPI_BOOT_SEL`.
- Normal operation is headless: the ESP32 is reached over the network via SSH
  (hostname resolved through the local DNS server - a DHCP reservation plus an
  A record - or its raw IP, which is logged at boot; no mDNS, see
  `REQ-002-08`).
- The Raspberry Pi's own serial console is the payload of the `console`
  command; the ESP32 is transparent in that path. The `RPI_PWR_BTN` connector
  attaches, on the Pi side, across the Pi's power-button input (Raspberry Pi 5:
  the J2 pads, electrically parallel to the onboard button).

## REQ-001-06 — Roles and usage scenarios (Must)

1. **Human operator**: `ssh console@<device>` → help text with the command list
   -> `ssh -t console@<device> console` to bridge to the RPi console, `restart`,
   `recovery`, `status`, `fan …`.
2. **Automation/CI**: `ssh console@<device> <command>` with a scripted exec
   command; exit status and stdout are usable from a shell.
3. **Field update**: `scp firmware.bin console@<device>:/firmware.bin` →
   validated, booted, rolled back automatically if unhealthy.
4. **Key administration**: adding/removing teammate keys over SSH without
   reflashing, with all keys treated equally; the Kconfig seed key set is the
   way back in after an NVS erase.
5. **Parallel access**: while one connection bridges the Raspberry Pi console,
   a second connection controls the fan, reports `status` or triggers
   `restart`/`recovery`/`bootsel` (`REQ-003-05`).

## REQ-001-07 — Assumptions to verify on hardware (Should)

These are taken from the schematic/README and are electrically plausible but
not yet confirmed on a live board; if they turn out wrong, the Kconfig
tunables/they must be corrected:

- RPi 5-ish button semantics: short press = clean shutdown, long press = hard
  power off; recovery requires BOOT_SEL asserted **while** the power button is
  pressed.
- Press hold time ~400 ms (Kconfig-tunable).
- Open-collector Q3 polarity (high = pressed) and BOOT_SEL active-low.
- The 200 mA-class fan and the R6 = 1 k base resistor match the fan actually
  fitted (a ~1 A fan would need R6 ≈ 220 Ω).

**Traceability:** board schematic `ESP32SerialConsole.kicad_sch` (unverified
assumptions); `REQ-007`, `REQ-009`.
