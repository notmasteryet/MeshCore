# Loop Sensor: 4-20 mA transmitter on a Heltec V3

A MeshCore sensor node that reads a 2-wire 4-20 mA transmitter and posts the
reading to a hashtag channel. The reference build reads a 0-100 psi pressure
transmitter and posts to `#mysens`:

```
Loop Sensor: 52.3 psi (12.37 mA) OK
```

It is built on `examples/simple_sensor` (`SensorMesh`), so admin login, the remote
CLI, telemetry and battery alerts work as in the stock sensor firmware.

## Behaviour

- **Every 60 s** (`LOOP_REPORT_INTERVAL_SECS`): power the loop, measure, and post to the channel.
- **PRG button (GPIO0)**: measure now and post with ` (button)` appended. Presses less than 5 s apart are ignored.
- **Loop fault** (NAMUR NE43: below 3.6 mA or above 21 mA, `open loop` below 1 mA):
  posted once, then periodic posts pause until the loop reads OK again.
- **Telemetry** (app "Telemetry"): LPP channel 2 = loop current in mA,
  channel 3 = engineering units (psi). The values are from the last reading;
  a telemetry request does not power up the loop.
- **Min/max/average history**: 24 h of battery voltage and loop current.
- **Power saving**: light sleep between events. The radio stays in RX and wakes
  the MCU on a packet; the timer and the button wake it too. The OLED and its
  Vext rail are off. The board stays awake for 60 s after reset so the serial
  CLI is usable (opening the CP2102 port resets the board).

Channel posts are floods without ACK. Battery alerts still go as DMs to contacts
logged in as admin.

### Measurement sequence

| Step | Time |
|---|---|
| `BOOST_EN` high, boost output rises | 10 ms (`LOOP_BOOST_SETTLE_MS`) |
| `LOOP_EN` high, transmitter settles | 1000 ms (`LOOP_SETTLE_MS`) |
| 64 calibrated ADC samples, averaged (`analogReadMilliVolts`) | ~3 ms |
| Both low | |

`LOOP_SETTLE_MS` is conservative. Many transmitters settle in 100-300 ms, and
shortening it saves most of the loop energy.

## Hardware

![Perfboard layout](docs/perfboard-layout.svg)

Schematic: [docs/schematic.pdf](docs/schematic.pdf) (KiCad source: `docs/heltec-4-20-loop.kicad_sch`).

```
 VBAT ──► MT3608 boost (set 24 V) ──► V_LOOP ──┬──────────── E
              ▲ EN (pin 4 lifted)              │             Q1 A1015 (PNP)
 GPIO5 ───────┴──[R1 100k]── GND             R2 47k          │
                                               │             B ──[R3 10k]──┐
                                               └─────────────┘             │
                                                             C             C
                                                             │       Q2 C1815 (NPN)
                                                         TX+ (J1.1)        │ B ──[R4 47k]── GPIO6
                                                   4-20 mA transmitter     │ └─[R7 100k]── GND
                                                         TX- (J1.2)        E
                                                             │             │
                                                             ├─[R6 1k]──► GPIO2 (C1 100n to GND, D1 opt)
                                                          R5 120R 0.1%     │
                                                             │             │
                                                            GND           GND
```

### Parts

| Ref | Part | Notes |
|---|---|---|
| Board | Heltec WiFi LoRa 32 V3 | ESP32-S3 + SX1262 |
| J3 | MT3608 boost module | Output set to about 24 V. EN pin 4 lifted from its pad and wired to GPIO5 |
| Q1 | A1015 PNP (2N3906 OK) | High-side loop switch, Vceo of at least 30 V |
| Q2 | C1815 NPN (2N3904 OK) | Drives the Q1 base |
| R1 | 100k | EN pull-down: boost off by default |
| R2 | 47k | Q1 base pull-up: loop off by default |
| R3 | 10k | Q1 base drive, about 2.3 mA |
| R4 | 47k | Q2 base from GPIO6 |
| R7 | 100k | Q2 base pull-down (GPIO6 floats during reset and sleep) |
| R5 | 120 Ω 0.1 % | Low-side shunt: 4 mA = 0.48 V, 20 mA = 2.40 V |
| R6, C1 | 1k, 100 nF | ADC input filter |
| D1 | 3.3 V zener / TVS | Optional ADC clamp |
| J1 | 2-pin screw terminal | Transmitter + / - |

Layout: 24×6-hole perfboard with no jumpers. The Heltec and the MT3608 connect by wires.

| Heltec V3 | Pad | MT3608 | Pad |
|---|---|---|---|
| VBAT (battery JST) | B2 | VIN | C3 |
| GND | A6 | GND | A4 |
| GPIO5 (BOOST_EN) | A1 | EN | C1 |
| GPIO6 (LOOP_EN) | A3 | VOUT | O3 |
| GPIO2 (ADC) | O5 | | |

GPIO numbers are the labels printed on the Heltec V3, not header positions.

### Design notes

- **Why two switches**: a disabled MT3608 still passes about VBAT - 0.4 V through its inductor
  and diode. EN only stops the converter switching (about 1 µA); Q1 is what actually cuts the loop.
- **Voltage budget**: V_LOOP must be at least the transmitter's minimum voltage + 20 mA × 120 Ω (2.4 V) + wire drop + about 0.2 V for Q1.
- **No VBAT header pin on the Heltec V3**: tap the battery at its JST connector. Use a protected cell.
- **No loop current limit**: a shorted field cable puts about 24 V across R5 (about 190 mA, 4.6 W) and
  pushes about 20 mA into GPIO2 through R6. Fit D1, or add a current limiter (LM334, a
  2-transistor limiter or a 50 mA PTC) for field use.
- **Boost load**: about 30 mA from the battery at 4 mA loop current and about 150 mA at 20 mA, only while measuring.

## Build and flash

```
pio run -e Heltec_v3_loop_sensor -t upload
```

Build flags (`variants/heltec_v3/platformio.ini`, env `Heltec_v3_loop_sensor`):

| Flag | Default | |
|---|---|---|
| `LORA_FREQ/BW/SF/CR` | 910.525 / 62.5 / 7 / 5 | US preset |
| `LOOP_PIN_ADC` / `_BOOST_EN` / `_LOOP_EN` | 2 / 5 / 6 | `LOOP_EN=-1`: one GPIO drives both |
| `LOOP_SHUNT_OHMS` | 120.0 | |
| `LOOP_RANGE_LO` / `_HI`, `LOOP_UNITS` | 0 / 100, `"psi"` | 4 mA to LO, 20 mA to HI |
| `LOOP_CHANNEL` | `"#mysens"` | key = sha256(name)[0..15], same as the app |
| `LOOP_REPORT_INTERVAL_SECS` | 60 | |
| `LOOP_SETTLE_MS` | 1000 | transmitter warm-up |
| `LOOP_CAL_GAIN` / `LOOP_CAL_OFFSET_MA` | 1.0 / 0.0 | trim against a meter |
| `LOOP_POWERSAVE` | 1 | light sleep between events |
| `ADMIN_PASSWORD` | `"password"` | change it |

The radio settings are stored in prefs after first boot. Check them with
`get radio`, and change them with `set radio 910.525,62.5,7,5` followed by a reboot.

## CLI (serial or remote admin)

| Command | |
|---|---|
| `loop` | last reading |
| `loop read` | fresh reading, printed on serial only (nothing is posted) |

## Files

- `LoopReader.h/.cpp`: non-blocking power-up, settle, sample and power-down state machine, plus scaling and fault detection.
- `main.cpp`: timer, button, channel posting, telemetry and light sleep.
- `../simple_sensor/SensorMesh.*`: adds the `addCustomTelemetry()` hook and `hasPendingWork()`.
