# ESP32SerialConsole

ESP32-WROOM-32 board that provides a **remote serial console** for a single-board
computer (Raspberry-Pi style header) and controls/monitors a **3-pin (3-wire) PC case
fan** through a small buck converter with tachometer (RPM) feedback.

Single schematic sheet: `ESP32SerialConsole.kicad_sch` (rev 1.0, 2026-11-06).
PCB: `ESP32SerialConsole.kicad_pcb` — 76.2 × 50.8 mm, 2-layer, DRC-clean (see *PCB
layout* below). Schematic and layout are **in sync**: both carry the same **36 parts**
(0 schematic-parity issues, 0 unconnected pads).

## Status

* ERC (KiCad 10.0.7, `--severity-all`, re-verified **2026-11-06** after the connector
  revision — J5 removed, J2 turned into a 4-pin `POWER_IN`, JST-XH / Molex-KK housings,
  `R10–R13` dropped): **0 errors / 0 warnings / 0 exclusions**, and `erc_exclusions` is
  empty in `.kicad_pro`.
  Caveat: `.kicad_pro` carries KiCad's defaults for three checks that are *off* —
  `footprint_filter`, `four_way_junction` and `simulation_model_issue` — so ERC will
  **not** flag a value↔footprint mismatch (e.g. a SOT-23 part on a DO-41 footprint).
  Setting `footprint_filter` to `warning` would catch that class of error.
* Netlist checks clean: 36 parts (73 placed symbols including 37 power symbols), 27 named
  nets, 21 deliberate `no_connect` (20 unused ESP32 module pins plus D1 pin 2) and no
  other unconnected pins, no dangling wire ends, no floating wires, all junctions valid,
  no duplicate references. Three nets are still auto-named (`Net-(J7-Pin_1)`,
  `Net-(J8-Pin_1)`, `Net-(Q3-B)`) — cosmetic only, see *Known TODOs*.
* Open housekeeping items: see *Known TODOs* below.

## Blocks

| Block | Parts |
|---|---|
| Power input | J2 `POWER_IN` (1×04: +5 V, GND, GND, +12 V), C11/C12 (5 V), C13 (12 V) |
| 5 V → 3.3 V | U2 `LD1117V33`, C1, C2 |
| Fan buck (high-side PNP switch) | Q1 `BD136` (PNP high side), Q2 `BC548` (driver), R1 10k, R2 2.7k, **R6 1 kΩ**, D1 `BAT54C` freewheel (one diode used, pin 2 N/C), L1 1 mH / 3.4 Ω DCR, C3 220 µF, J3 `FAN` |
| MCU | U1 `ESP32-WROOM-32` (14 signal pins used — 13 I/O + EN, 20 explicit no-connects), C5/C6 decoupling |
| Serial interface | J6 `RPI_CONSOLE` (3-pin: GND, TX, RX) |
| Raspberry-Pi expansion | J7 `RPI_PWR_BTN` (Q3 `BC548` open-collector, R8 2.7k), J8 `RPI_BOOT_SEL` (R9 2.7k), J9 1×06 `EXT` → `EXT1–EXT4` **direct, no series resistors** (DNP) |
| Program / Reset | J1 `PROG` (6-pin), J4 `RESET`, R4/R5 10k pull-ups, C9 1 µ |
| Tacho conditioning | R3 1k (series), **R7 1k (pull-up to +3.3 V, on `TACHO_RAW`)**, C4 1n, D2/D3 `BAT41` clamps → U1.16 / IO13 |

## Connectors

| Ref | Value | Type | Notes |
|---|---|---|---|
| J1 | `PROG` | 1×06 pin header | programming header, see pin order below |
| J2 | `POWER_IN` | JST XH 1×04 (`B4B-XH-A`, 2.5 mm) | 1=+5 V, 2=GND, 3=GND, 4=+12 V — **board supply and fan path in one connector** |
| J3 | `FAN` | Molex KK 1×03 (`AE-6410-03A`, 2.54 mm) | GND / switched +12 V / tacho |
| J4 | `RESET` | 1×02 pin header | manual reset (EN to GND) — **DNP** |
| J6 | `RPI_CONSOLE` | JST XH 1×03 (`B3B-XH-A`, 2.5 mm) | 1=`RPI_TX`→IO16, 2=GND, 3=`RPI_RX`→IO17 |
| J7 | `RPI_PWR_BTN` | Molex KK 1×02 (`AE-6410-02A`, 2.54 mm) | open-collector power-button output (Q3 collector) / GND |
| J8 | `RPI_BOOT_SEL` | JST XH 1×02 (`B2B-XH-A`, 2.5 mm) | boot-select strap: IO27 via R9 2.7k / GND |
| J9 | `EXT` | 1×06 pin header | 1=+3.3 V, 2–5=`EXT1–EXT4` (IO32/33/25/23, **direct**), 6=GND — **DNP**, fitted on the **front** side |

### J1 programming header pin order

```
1 = +3.3V   2 = GND
3 = TX0     4 = RX0
5 = IO0 (DTR)   6 = EN (RTS)
```

Use this pin order for the adapter cable.

## Power

* `+5 V` (J2.1) supplies the board; U2 makes `+3.3 V` for the ESP32.
* `+12 V` (J2.4) feeds **only** the fan path (Q1 high side). It is not required for the
  logic to run.
* Both rails arrive on the single 4-pin `POWER_IN` connector J2 (1=+5 V, 2=GND, 3=GND,
  4=+12 V) — the fan cannot be powered while the logic supply is missing.
* `+5V`, `+12V` and `GND` each carry a `PWR_FLAG` (`#FLG03` / `#FLG02` / `#FLG01`);
  `+3.3V` is driven by U2 `VO`.

## Serial interface (RPI console)

J6 is a 3-pin header to the single-board computer: 1=`RPI_TX`, 2=GND, 3=`RPI_RX`.

**Naming convention:** the `RPI_*` labels name the *Raspberry Pi's* pin function, so
`RPI_TX` is the RPi's TX **output** and `RPI_RX` is the RPi's RX **input**. That forces
the direction at the ESP:

| net | J6 | ESP32 pin | ESP32 function |
|---|---|---|---|
| `RPI_TX` | 1 | U1.27 (IO16) | RXD2 — ESP receive |
| `RPI_RX` | 3 | U1.28 (IO17) | TXD2 — ESP transmit |

This matches the ESP32 UART2 defaults (RXD2 = GPIO16, TXD2 = GPIO17), so the console
works with the default `Serial2` pin mapping. Note the ESP-side labels `TX0`/`RX0`
(U1.35/U1.34) use the opposite convention — they are only used on the J1 programming
header.

## Raspberry-Pi expansion interface

Beyond the console UART the board exposes three headers (J7/J8/J9) that let the ESP32
interact with, or stand in for, the single-board computer's control signals. J7 and J8
are series-protected (R8 / R9 2.7 kΩ); **J9 `EXT` is not** — its
four GPIOs run straight from the connector to IO32/33/25/23 (see the risk note below).

| Ref | Value | Pins | Function |
|---|---|---|---|
| J7 | `RPI_PWR_BTN` | 1 = Q3 collector, 2 = GND | open-collector “power button” to the SBC. Q3 `BC548` base ← R8 2.7k ← `RPI_PWR` (IO26); the SBC side supplies the pull-up. |
| J8 | `RPI_BOOT_SEL` | 1 = R9 2.7k → `RPI_BOOT_SEL` (IO27), 2 = GND | boot-select strap/jumper; fitting the jumper pulls IO27 low. |
| J9 | `EXT` | 1 = +3.3 V, 2–5 = `EXT1…EXT4`, 6 = GND | four GPIOs wired **directly** — no series resistor. **DNP** (not fitted). |

`EXT1–EXT4` map to U1 pins 8/9/10/37 = **IO32 / IO33 / IO25 / IO23** (all bidirectional;
IO32/IO33 are ADC1 + touch, IO25 is DAC1).

**Accepted risk — `EXT1…EXT4` are unprotected.** `R10–R13` were removed deliberately, so
nothing limits the current into IO32/33/25/23 any more. Anything above 3.3 V, or ESD, on this
header reaches the module directly: the ESP32's own clamp diodes have to absorb it.
Consequences: only 3.3 V logic
on J9, no 5 V signals, no long unshielded cables, and use a ground-referenced supply. If
the protection is wanted back, R10–R13 (2.7 kΩ, 1206) must be re-added to **both** the
schematic and the layout. `J9` itself is **DNP** — it is not fitted by default.

## Fan control (buck + tacho)

* PWM (`FAN_PWM`, IO21) → R2 → Q2 `BC548` (net `Q2_BASE`) → `Q2_COL` → R6 → Q1
  `BD136` base (net `Q1_BASE`) → switch node `FAN_SW` → LC filter
  (L1 1 mH, C3 220 µF) → `FAN_V` → J3.2.
* **25 kHz PWM is intended.**
* **Filter as fitted** — fan rated ≈200 mA, L1 = 1 mH (DCR 3.4 Ω), C3 = 220 µF,
f_sw = 25 kHz, V_in = 12 V:

  | quantity | value | note |
  |---|---|---|
  | ripple ΔI_L @ 6 V out | 0.12 A p-p | CCM holds above ≈60 mA load |
  | peak I_L @ 200 mA | ≈ 260 mA | choke I_sat should be ≥ ≈300 mA |
  | DC drop / loss @ 200 mA | 0.68 V / ≈0.14 W | RPM loop compensates the droop |
  | damping ζ (fan ≈ 60 Ω) | ≈ 0.8 (Q ≈ 0.6) | the 3.4 Ω DCR damps the LC — no ringing |
  | LC corner 1/(2π√LC) | 339 Hz (~4.7 ms settling) | 73× below f_sw |
  | 25 kHz ripple at the fan | ≈ 27 mV p-p (−70 dB) | |

  The 3.4 Ω DCR is harmless at this current and conveniently doubles as the
damping resistance; it only costs headroom (command a slightly higher duty to
compensate). A 1 mH choke's self-resonance is far above 25 kHz, so there are no
parasitic-resonance concerns.
* **Q1 base drive** (`Q2_COL` → R6 → `Q1_BASE`). R1 10k pulls `Q2_COL` to **+12 V**, so
  while Q2 is on the base current is referenced to the 12 V rail, *not* to 5 V:

  `Ib = (12 − Vbe(Q1) − Vce(sat,Q2)) / R6 ≈ 11 V / R6`  (Vbe ≈ 0.85 V, Vce(sat) ≈ 0.2 V)

  | R6 | Ib (Q1 on) | forced β @200 mA | P_R6 while on | P_R6 avg @ D=0.9 | Vce(sat,Q1) | P_Q1 |
  |---|---|---|---|---|---|---|
  | 470 Ω (earlier) | 23.3 mA | 8.6 | 0.26 W | 0.23 W (92 % of a 1206) | ≈0.2 V | 40 mW |
  | **1 kΩ (as fitted)** | **11.0 mA** | **18.2** | **0.12 W** | **0.11 W (45 %)** | ≈0.3 V | 60 mW |

  * Saturation is still fine: BD136 hFE_min is 40 @ 150 mA and 25 @ 500 mA (≈ 35 @ 200 mA),
    so the worst-case device needs only Ib ≈ 5.7 mA — **1 kΩ leaves ≈ 2× margin**.
    Forced β 18 is only a little past the datasheet's spec'd point (Vce(sat) ≤ 0.5 V is
    quoted at IC/Ib = 10), hence Vce(sat) ≈ 0.3 V instead of ≈ 0.2 V; the extra 20 mW in
    Q1 is nothing against a TO-126 rated 1.25 W at Ta = 25 °C.
  * R6 = 470 Ω was at ≈ 92 % of a 1206's 0.25 W rating at D_max; 1 kΩ brings that to
    ≈ 45 %, which is why the value was raised. The extra Vce drop only costs a little
    more commanded duty (same as the L1 DCR droop).
  * Turn-off is **not** set by R6: when Q2 turns off, Q1's base discharges through
    R6 + R1 (10 kΩ) into +12 V, so R1 dominates. Choose R6 on dissipation vs. drive
    margin alone; changing it barely moves the storage/turn-off time.
  * If a ~1 A-class fan is fitted later (Intel spec: 1.0 A continuous, 2.2 A for 1 s),
    Q1 needs Ib ≈ 40 mA ⇒ R6 ≈ 220 Ω, which at 12 V drive is ≈ 50 mA and therefore
    **P_R6 ≈ 0.55 W — a power-rated body, not a 1206**. Q2's collector current then
    rises to ≈ 51 mA (still inside the BC548's 100 mA). See *Known TODOs*.
* **D1 `BAT54C`** is fitted as the freewheel diode, using **one of its two diodes**
  (pin 1 = anode → GND, pin 3 = common cathode → `FAN_SW`, pin 2 no-connect).
  That is electrically a `BAT54`: in the BAT54 family the single and `C` parts share the
  same SOT-23 footprint and the same **pin 1 = anode / pin 3 = cathode**, so either a
  plain `BAT54` (pin 2 genuinely N/C) or a `BAT54C` (second diode unused, its anode
  floating — no current path, only a few pF added to `FAN_SW`) can be fitted here.
  `BAT54A`/`BAT54S` are **not** drop-in (different pinouts).
  Per-diode ratings 200 mA avg / 600 mA peak are adequate for a 200 mA fan: ≈100 mA
  average and ≈260 mA peak at D = 0.5. **It is nevertheless the closest thing to a limit
  on the fan path** — there is no margin beyond the rated 200 mA fan — and it becomes the
  weak link with a ~1 A fan (use an `SS14` / `BAT46`-class part then). Accepted as-is.
* Fan start surge: a 200 mA fan's inrush is bounded by its own winding + the 3.4 Ω
  DCR to ≈0.4 A (12 V / (≈27 Ω + 3.4 Ω)), not the 2.2 A of a 1 A-class fan.
* Feedback is **closed on the tacho (RPM) signal**, not on the PWM duty.
  J3 is 3-pin, so the fan is voltage-controlled through the buck.
  *Tacho maths:* 2 pulses/rev ⇒ `RPM = (pulse_freq / 2) · 60`.
  Expect 0 RPM at stall — the control loop must handle the fan's nonlinear
  RPM/voltage curve and its stall region.

### Tacho input

PC-fan tachometer output is **open-collector, 2 pulses per revolution** (per the
Intel *4-Wire PWM Controlled Fans* spec, rev 1.3: "Motherboard will have a pull up
to 12 V, maximum 12.6 V"). The host must therefore supply the pull-up:

* **R7 1 k to +3.3 V** pulls the fan-side node `TACHO_RAW` (J3 -> R3 pin 1) high
  (3.3 mA sink, within the fan's 5 mA limit).
* R3 1 k in series between `TACHO_RAW` and the conditioned node `TACHO`
  (R3 pin 2 -> IO13); D2/D3 `BAT41` clamps to +3.3 V / GND and C4 1 nF (DNP)
  low-pass (tau = 1 k x 1 nF = **1 us**) sit on `TACHO`.
* **The pull-up must be on the fan side of R3.** With R7 on `TACHO` (the ESP side)
  R3 and R7 form a 1:1 divider while the fan's open-collector pulls low, leaving only
  about 1.7 V at IO13. That is between V_IL,max = 0.825 V and V_IH,min = 2.475 V,
  inside the ESP32 input undefined region, so the PCNT sees no edges. With R7 on
  `TACHO_RAW`, IO13 swings to about 0.2 V (V_CE,sat) at low and 3.3 V at high.
* **D2/D3 = `BAT41`** (DO-35 through-hole: 100 V / 100 mA per diode, 2 pF, VRRM 100 V;
  the SMD equivalent `BAT41Z` in SOD-123 is 200 mA / 3 pF). The clamp only ever carries
  µA–mA (≈ 0.9 mA even with a 10 kΩ fan-internal pull-up to 12 V), so either variant is
  far inside its rating — and the 100 V VRRM is more robust than the `BAT54`'s 30 V if a
  fan with a weak 12 V pull-up is ever fitted.
* With a fan that has an internal (weak) pull-up, the clamp current is bounded by
  that resistor: ~83 µA at 100 kΩ, ~0.76 mA at 10 kΩ — harmless.
* Do **not** combine a large filter cap with only the ESP32 internal ~45 kΩ
  pull-up (τ would become tens of ms); 1 kΩ + 1 nF is the intended combination.

## Firmware requirements (control loop)

* **Soft-start is mandatory, not optional.** Ramp the duty from 0 to the operating
  point over ≈0.5–2 s. With the 1 mH choke the inductor current would otherwise ramp
  at ≈6 A/ms (V/L) and over-drive the choke (rated only a few hundred mA) during fan
  spin-up. Never command a step from 0 to the operating duty; the fan's own start
  surge is only bounded to ≈0.4 A *because* the applied voltage rises slowly.
* **Duty-cycle limits are recommended:** clamp D to ≈ **0.05 … 0.90**.
  - `D_max ≈ 0.9` keeps the fan at/below its 12 V rating, leaves the freewheel
    interval intact, and stops the RPM loop from winding up towards D → 1 when the
    fan stalls or the tacho fails. Note the duty needed for a given fan voltage is
    higher than the naive V/12 because of the 3.4 Ω DCR droop.
  - `D_min` avoids commanding the fan below its start threshold (deep-DCM chatter,
    no rotation, no tacho pulses).
  - Apply **anti-windup**, so the PID cannot accumulate error while clamped.
* Loop design: RPM crossover ≲ 30 Hz (the LC pole is at 339 Hz, ~10× higher), duty
  updates at the 25 kHz PWM rate, tacho integrated as 2 pulses/rev
  (`RPM = pulse_freq / 2 · 60`).
* Stall handling: expect 0 RPM at stall — detect it and hold `D_max` with a retry or
  report an error instead of integrating forever.

## Programming / reset interface

* J1.5 (`IO0`) ← **DTR** and J1.6 (`EN`) ← **RTS** wired **directly**
  (AC-coupling caps C8/C10 were removed in a later revision).
* This matches esptool's EN←RTS / GPIO0←DTR convention; the 1 µF (C9) on EN gives
  the delayed EN rise the module expects.
* With the adapter unplugged, R4/R5 hold IO0 and EN idle-high → normal boot.
* R4 10k pull-up on IO0, R5 10k pull-up on EN, C9 1 µ on EN. The 100 n `C7` was
  **removed** — it was redundant next to C9, which alone sets the EN delay.

* Host-side monitor/reset helper: `firmware/scripts/esp32_monitor.py` (needs
  pyserial) drives EN/IO0 over the same FTDI port and streams the console;
  keys `r` reset, `b` bootloader, `q` quit.

## Thermal design of U2 (`LD1117V33`, SOT-223)

U2 is the only real heat source: it burns the full 5 V → 3.3 V drop as heat.

| | |
|---|---|
| Dropout (5 V rail → 3.3 V) | 1.7 V |
| ESP32-WROOM-32 WiFi TX current | ≈ 0.24 A average, ≈ 0.5 A peak |
| P average | 1.7 × 0.24 ≈ **0.41 W** |
| P peak | 1.7 × 0.50 ≈ **0.85 W** |

Target: `Tj = Ta + P·θJA` with Ta = 40 °C (closed case, no airflow) and Tj ≤ 100 °C:

* at 0.85 W peak: **θJA ≤ 70 °C/W** → needs a real pour;
* at 0.41 W average: θJA ≤ 146 °C/W → almost any pour is fine.

So the pour is sized by the **peak/duty envelope**, not by the average. If TX is only
bursty, average the loss properly (`P = 1.7 V · I_rms`) and the requirement drops.

**Indicative θJA vs. tab copper** (1 oz, still air — app-note rules of thumb for
layout guidance, *not* datasheet figures; confirm against the ST `LD1117` thermal data):

| Tab copper | θJA | Tj @ 0.85 W, Ta 40 °C |
|---|---|---|
| minimum footprint (~50 mm²) | ~120 °C/W | ~142 °C — too hot |
| ~300 mm² | ~80 °C/W | ~108 °C — marginal |
| ~650 mm² (1 in²) | ~60 °C/W | ~91 °C — good |
| 650 mm² + vias to a 2nd 1 oz layer | ~45 °C/W | ~78 °C — best |

**Why the pour size is what it is — surface, not conductivity.** In still air the limit
is heat transfer from copper to air, not conduction inside the copper: free convection
h ≈ 10 W/m²K plus radiation h_r ≈ 9 W/m²K at ε ≈ 0.9 (solder mask), i.e. h ≈ 19 W/m²K.
Over 650 mm² that is ≈ 154 K/W for one side and ≈ 77 K/W for both — which is where the
60–80 °C/W figures below come from. So area (and airflow) is what buys θJA; thicker or
better-conducting copper barely moves it.

**Airflow — this board sits in the fan's airstream.** That is the single biggest win:
forced convection is h ≈ 25–100 W/m²K (1–3 m/s), so combined with radiation θJA drops
very roughly to the 35–45 °C/W range and Tj @ 0.85 W, Ta 40 °C lands around 70–80 °C —
comfortable margin, and even a ~300 mm² pour becomes acceptable. Two caveats:

* The fan is **under firmware control and can be stopped or stalled**. Size the pour so
  it is still safe at **zero airflow** (the 0.85 W/70 °C/W target above), or make sure the
  control loop keeps a minimum duty when it needs cooling. Do not let the thermal design
  depend on a fan speed the firmware is allowed to command to 0.
* Position U2 **downstream** of the fan, not in a shadowed pocket behind tall parts, and
  remember the air is a few K warmer if the board sits on the exhaust side.

**Layout rules**

* **The tab is pin 2 = VOUT, so the copper must be on the 3.3 V net — not GND.** A GND
  pour under a SOT-223 LDO does nothing for it. This is the easy mistake to make.
* Pour directly under the package and extend ~15 mm in each direction
  (≈25 × 25 mm ≈ 625 mm²), with C1/C2 pads folded into the pour.
* If the bottom layer is a GND plane, do **not** stitch the tab pour down to it (that is
  a short). Vias are only useful if the part gets a dedicated 3.3 V island on the second
  layer; then a 3 × 3 array of 0.3 mm thermal vias under the tab roughly halves θJA.
* Count only *contiguous* copper: θJA degrades if the pour is chopped up by other nets.
* Alternatives to 1 in² where space is tight: a slightly lower 5 V rail set point, or
  relying on the fan airflow (see above) — **not** 2 oz copper, which is not available for
  this board.

### Solder coating as a heat spreader (alternative to 2 oz copper)

Thick solder is **not** a substitute for 2 oz copper in the usual sense, but as a lateral
spreader it can match it, because you can deposit far more thickness than 70 µm. The
right metric is sheet conductance `k·t` (W/K per square):

| Layer | k (W/m·K) | Thickness | Sheet conductance | ≈ equivalent |
|---|---|---|---|---|
| 1 oz copper | 385 | 35 µm | 0.014 | — |
| 2 oz copper | 385 | 70 µm | 0.028 | — |
| Sn63Pb37 solder | ~50 | 0.25 mm | 0.013 | ≈ 1 oz Cu |
| Sn63Pb37 solder | ~50 | 0.5 mm | 0.025 | ≈ 2 oz Cu |
| Sn63Pb37 solder | ~50 | 1 mm | 0.050 | ≈ 3.5 oz Cu |
| SAC305 solder | ~58 | 0.5 mm | 0.029 | ≈ 2 oz Cu |

A deliberate 0.5–1 mm solder layer over the pour therefore does work as a spreader, and
adds thermal mass (≈ 0.5 mm over 625 mm² ≈ 2.3 g ≈ 0.45 J/K, i.e. some seconds of
headroom on TX bursts). **But there are two real caveats:**

* **Emissivity.** Bare shiny solder is ε ≈ 0.05–0.1, while solder mask is ε ≈ 0.9;
  the radiative term alone is ≈ 9 W/m²K. Tinning the *whole* pour can drop total h from
  ≈ 19 to ≈ 10 W/m²K and **nearly double θJA — worse than doing nothing.** Solder also
  does not wet solder mask, so the mask must be opened to tin anything, and bare copper
  then corrodes and can be shorted by stray wires.
* It is uncontrolled: uneven blobs, solder balls, wicking under the part, cracked joints
  from thermal cycling, and harder rework.

**If it is done anyway, do it as: tab pad + a small patch around it only** (open the mask
just there), keeping the rest of the pour under mask so it keeps radiating. Laying solder
braid/wick over the copper and tacking it down is a more controlled way to get the same
spreading effect. Given that the board sits in the fan airflow, the measured benefit is
going to be small — treat this as optional, and **measure** (case thermocouple + θjc
≈ 10–20 °C/W) before and after rather than trusting any of these estimates.

**Antenna keep-out conflict:** the pour may **not** extend into the ESP32 module's
antenna keep-out zone — see the next section.

## Layout notes: antenna keep-out vs. the U2 pour

The 1 in² VOUT pour and the module's antenna keep-out are **mutually exclusive** — the
pour may *not* be routed through the keep-out to reach the far side of the board.

Per Espressif's *ESP32 Hardware Design Guidelines* (PCB Layout Design) and the
ESP32-WROOM-32 datasheet §10, the keep-out rules are:

* **No copper on any layer** under or beside the module's antenna — this includes
  ground pours, **power planes**, copper fills and traces. The 3.3 V pour counts as
  copper, exactly like a GND pour would.
* **No components and no vias** inside the keep-out.
* Keep **≥ 15 mm clearance in all directions**, including between the antenna and any
  metal part of the enclosure.
* Recommended placement: module at the **board edge with the antenna overhanging** the
  outline. If that is impossible, cut the base board away beside and below the antenna
  (a real cut-out) to remove the FR4 dielectric loading. Placing the module in the middle
  with a clearance hole on all four sides is explicitly **not** recommended.
* Copper *outside* the keep-out is good: put plenty of ground copper plus dense stitching
  vias on the base board next to the antenna.

**What this means for U2:** keep the pour in the third of the board away from the antenna,
extend it around the module's *shielded* body (a pour under the shielded part is fine and
also picks up the module's own heat — Espressif even suggests soldering the module EPAD to
the base-board ground to improve thermal performance), or lengthen it along the board
edges. A ~300 mm² pour placed clear of the keep-out still gives ~80 °C/W (≈108 °C
junction in still air), which the fan airflow plus a slightly lower 5 V set point brings
back into comfortable territory — check both requirements (θJA and keep-out) against the
same draft placement.

## PCB layout (implemented)

76.2 × 50.8 mm, 2-layer, 1.6 mm FR4, 1 oz (35 µm) copper on both sides. Mixed assembly:
all SMD parts are on the **top** (F.Cu); all THT parts are on the **bottom** (B.Cu)
**except the `J9` `EXT` pin header, which sits on the front** (F.Cu).

* **Routing:** 336 track segments — 0.61 mm (24 mil) on all power / fan nets
  (+12 V, +5 V, +3.3 V, GND, FAN_V, FAN_SW), 0.30 mm (12 mil) on signals. 15 vias
  (1.22 mm pad / 0.61 mm drill, tented): 3 × GND, 4 × `EXT1–EXT4`, 4 × `RPI_TX`/`RPI_RX`,
  4 × `RX0`/`TX0`.
* **Zones (3 pours):** GND on F.Cu (L-shaped, skirting the U2 quadrant so
  it does not fight the 3.3 V pour) and on B.Cu; **+3.3 V on F.Cu filling the top-left
  25.4 × 25.4 mm (1 in²) quadrant** under the SOT-223 tab — the U2 heat spreader (outline
  645 mm², ≈537 mm² of actual copper after clearances). Plus the antenna keep-out, which
  is bundled in the ESP32 module's own footprint and lies entirely off the top edge.
* **Assembly:** all reference designators sit on silkscreen (F.SilkS / B.SilkS), none
  hidden.
* **Mounting holes:** four Ø 3.3 mm (M3 clearance) holes, drawn as `gr_circle`s on
  `Edge.Cuts` at (30.48, 55.88), (96.39, 56.13), (40.77, 89.15) and (68.58, 92.33) mm.
  Being Edge.Cuts cutouts they are **milled, not drilled** — they do not appear in the
  drill file. All four sit clear of the ESP32 antenna keep-out (which is off the top edge).
* **DRC (KiCad 10.0.7, `--severity-all --schematic-parity`, 2026-11-06):** **0 errors,
  0 unconnected pads, 0 footprint errors, 0 schematic-parity issues.** Three violations:
  the two well-known `silk_edge_clearance` warnings where the ESP32 module's silkscreen
  runs over the top board edge — a direct consequence of the antenna overhanging the
  outline (the recommended placement) — both **deliberately excluded** in `.kicad_pro`,
  plus **one non-excluded `silk_over_copper` warning**: the new `B.Mask` version text
  `${PROJECTNAME}/${REVISION}/${ISSUE_DATE}` at (47.24, 53.59) overlaps C11's B.Silkscreen
  circle. Purely cosmetic, not fixed on purpose — see *Known TODOs*.
* **DFM caveat:** the default net-class clearance is **0.10 mm (4 mil)**, below the
  0.127 mm (5 mil) minimum of some low-cost fabs. Bump it if the board is ordered there.

## Design decisions & accepted risks

These are **deliberate** choices, not oversight:

1. **No input protection on J2** (+5 V / +12 V) — no fuse/polyfuse, reverse-polarity
   diode or TVS. Considered unnecessary and too complicated. Note that both rails now
   share one 4-pin connector, so a mis-wired plug can put 12 V where 5 V belongs.
2. **Tacho clamp current** is acceptable as designed (see above); the D2/D3 clamp is
   a safety extra in case of a weak 12 V signal at the tacho pin.
3. The board **needs the 5 V source (J2.1)** to run; +12 V (J2.4) only feeds the fan path.
4. **DTR/RTS drive IO0/EN directly** — the programmer **must be 3.3 V level**.
   Accepted risk.
5. The programming interface is only used while **everything else is disconnected**.
6. **No BOOT (IO0→GND) button/header** is provided — either the programmer is
   attached or the board runs normally.
7. **25 kHz PWM** operation is intended and fan feedback is closed on the tacho
   (RPM) signal.
8. The board **sits inside the fan's airflow**, which is why the U2 pour is not pushed
   to the largest possible area. The pour is still sized to be safe at **zero airflow**
   (fan off/stalled) — cooling is a bonus, not a design assumption.
9. **1 oz copper** (2 oz is not available for this board). An optional thick solder
   coating on the U2 tab is *not* required and is documented only as an alternative —
   see the solder-coating note above for why tinning the whole pour can backfire.
10. **Raspberry-Pi expansion is only partly series-protected.** J7/J8 (IO26, IO27) sit
    behind 2.7 kΩ (R8 / R9) and the open-collector power-button output (Q3 on J7) relies
    on the SBC's pull-up. **J9 `EXT1–EXT4` (IO32/33/25/23) are unprotected**: `R10–R13` were
    removed on purpose — see the accepted-risk note in the expansion section.
11. **`J9` (`EXT`) is mounted on the front side** while every other through-hole part is
    on the back: it stays clear of the bottom-side assembly and is easy to probe.
12. **`J4` (`RESET`), `C4` (1 n tacho filter) and `J9` (`EXT`) are DNP** — no part is
    soldered, but all three are placed and fully routed (pads and copper stay on the PCB).

## Known TODOs / next steps

* **Cosmetic open items (known, deliberately not fixed):** one `silk_over_copper` DRC
  warning — the `B.Mask` version text overlaps C11's bottom silkscreen (fix by moving the
  text or the silk); and three nets are still auto-named in the schematic
  (`Net-(J7-Pin_1)`, `Net-(J8-Pin_1)`, `Net-(Q3-B)`).
* **Schematic and layout are in sync** (36 parts, 0 parity issues, 0 unconnected pads), so
  re-importing the netlist is only needed after further schematic edits.
* **Footprints are assigned on all parts** (verified via netlist export: no component
  has an empty footprint field); the connector revision (J2 → 4-pin `POWER_IN`, J5
  dropped, JST-XH / Molex-KK housings, J9 → 1×06 pin header, `R10–R13` dropped) is already
  in the PCB.
* **Layout done and DRC-clean** (`ESP32SerialConsole.kicad_pcb`): 36 footprints, 336
  track segments, 15 vias, 3 pours (GND F.Cu + B.Cu, +3.3 V F.Cu) and the antenna
  keep-out. DRC: 0 errors / 0 unconnected / 0 parity issues; the only violations are the
  three silk warnings described in *PCB layout*. The *U2 pour* (1 in² 3.3 V quadrant
  under the tab) and *antenna keep-out* are both **verified in place**.
* L1 value is the fitted **1 mH** part (done).
* **R6 = 1 kΩ** is sized for the 200 mA fan (Ib ≈ 11 mA, forced β ≈ 18, ≈ 0.12 W). Only
  re-check it if the fan changes — a ~1 A-class fan needs R6 ≈ 220 Ω **in a power-rated
  body** (≈ 0.55 W); see the fan section.
* D1 is a `BAT54C` used as a single diode; a plain `BAT54` may be fitted instead (same
  SOT-23 footprint, same pinout) if that is what is in stock.
* U2 `LD1117V33` copper area is **verified**: the 1 in² / 537 mm² filled `+3.3V` pour in
  the top-left quadrant, clear of the module's antenna zone — see *Thermal design of U2*
  and the *antenna keep-out* rules above. Still measure the real case temperature after
  the first build (next bullet).
* After the board is built: **measure** U2's case temperature at worst-case WiFi TX
  (add θjc ≈ 10–20 °C/W to estimate Tj, target < 100 °C) with the fan **off** as well as
  on — the still-air case is the binding one.
