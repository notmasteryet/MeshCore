# Loop Sensor: 4-20 mA transmitter on a Heltec V3

A MeshCore sensor node that reads a 2-wire 4-20 mA transmitter. Readings are
pulled by a client (telemetry request); the node pushes only alerts, to a hashtag
channel. The reference build reads a 0-100 psi pressure transmitter and sends
alerts to `#mysens`:

```
Loop Sensor: ALERT high (> 80 psi): 83.1 psi (17.30 mA) OK
Loop Sensor: normal: 77.4 psi (16.38 mA) OK
```

It is built on `examples/simple_sensor` (`SensorMesh`), so admin login, the remote
CLI, telemetry and battery alerts work as in the stock sensor firmware.

## Behaviour

- **Telemetry (pull)** (app "Telemetry"): the request powers the loop, takes a fresh
  reading (about 1 s, `LOOP_SETTLE_MS`) and replies with LPP channel 2 = loop current
  in mA (analog), 3 = engineering units, e.g. psi (analog), 4 = alert state (digital:
  0 normal, 1 low, 2 high, 3 fault), 5 = raw shunt voltage (voltage, V).
- **Background sample every 60 s** (`LOOP_SAMPLE_INTERVAL_SECS`, 0 = off): no TX by itself;
  feeds the history and the alert check.
- **Alerts (push)**: a reading below `alert lo` or above `alert hi` (engineering units),
  or a loop fault (NAMUR NE43: below 3.6 mA or above 21 mA, `open loop` below 1 mA),
  sends one message. `alert.to` picks the destination: the hashtag channel (flood, no ACK),
  the contacts (stock sensor alert DMs: ACKed and retried, sent to every contact with
  alert permission; admins get it by default, change it with `setperm`), or both. A second one (`normal: ...`) is posted when it comes
  back, after `LOOP_ALERT_HYST` (2 units) of hysteresis. Limits are off by default.
- **PRG button (GPIO0)**: takes a reading, shown on serial only.
- **Min/max/average history**: 24 h of battery voltage and loop current (pulled by the app).
- **Power saving**: light sleep between events. The radio stays in RX and wakes
  the MCU on a packet; the timer and the button wake it too. The OLED and its
  Vext rail are off. The board stays awake for 60 s after reset so the serial
  CLI is usable (opening the CP2102 port resets the board).

Channel alerts are floods without ACK. All floods use the default region scope (stock region commands). Battery alerts still go as DMs to contacts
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
| `LOOP_SAMPLE_INTERVAL_SECS` | 60 | background reading for history and alerts |
| `LOOP_ALERT_LO` / `_HI` | NAN (off) | default limits; the CLI values persist and override them |
| `LOOP_ALERT_HYST` | 2.0 | units back inside the limit before `normal` |
| `LOOP_ALERT_TO` | 3 | 1 channel, 2 contacts, 3 both, 0 off |

All `LOOP_*` values except pins and sample count are only defaults: the CLI values
are saved to `/loop_cfg` and win. `loop defaults` restores the build values.
| `LOOP_SETTLE_MS` | 1000 | transmitter warm-up |
| `LOOP_CAL_GAIN` / `LOOP_CAL_OFFSET_MA` | 1.0 / 0.0 | trim against a meter |
| `LOOP_POWERSAVE` | 1 | light sleep between events |
| `ADMIN_PASSWORD` | `"password"` | change it |

The radio settings are stored in prefs after first boot. Check them with
`get radio`, and change them with `set radio 910.525,62.5,7,5` followed by a reboot.

## CLI (serial or remote admin)

| Command | |
|---|---|
| `loop` | last reading, e.g. `52.3 psi (12.37 mA, adc 1484 mV) OK` |
| `loop read` | fresh reading (nothing is posted) |
| `loop config` | all settings as `key=value` tokens, every key settable with `loop set` |
| `loop set <key> <value>` | change a setting, saved to flash |
| `loop defaults` | back to the build-flag defaults |
| `alert` | show limits and state |
| `alert lo <v>` / `alert hi <v>` | shortcut for `loop set alert.lo/alert.hi`; `off` disables it |

The same settings are also stock sensor custom vars, listed after the board's own vars:
`sensor list [start]`, `sensor get <var>`, `sensor set <var> <value>` (reply `ok` or `bad value`).
Vars: `loop.lo loop.hi loop.units loop.shunt loop.gain loop.offset loop.settle loop.interval
alert.lo alert.hi alert.hyst alert.channel alert.to` (limits read back as `off` when unset).

`telemetry` takes a fresh reading and replies `> <hex>`: the same Cayenne LPP bytes a
telemetry request returns (for USB tools such as MeshSyd).

`loop set` keys:

| Key | Value |
|---|---|
| `lo`, `hi` | value at 4 mA and at 20 mA |
| `units` | up to 7 chars, no spaces, e.g. `psi` |
| `shunt` | ohms |
| `gain`, `offset` | calibration: mA = mV / shunt × gain + offset |
| `settle` | transmitter warm-up, ms |
| `interval` | background sample, s (0 = off) |
| `alert.lo`, `alert.hi` | limits in units, or `off` |
| `hyst` | units back inside a limit before `normal` |
| `channel` | hashtag channel for alerts, e.g. `#mysens` |
| `alert.to` | `channel`, `contacts`, `both` or `off` |

## Files

- `LoopReader.h/.cpp`: non-blocking power-up, settle, sample and power-down state machine, plus scaling and fault detection.
- `main.cpp`: sampling timer, button, alert check and posting, telemetry and light sleep.
- `../simple_sensor/SensorMesh.*`: adds the `addCustomTelemetry()` and `onTelemetryRequest()` hooks, `sendFloodDefaultScope()` and `hasPendingWork()`.
