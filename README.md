# TemperaSure (CS244P Fall 2026, Team 10)

A temperature monitor for a medicine storage box kept at room temperature (68–77 °F, which is 20–25 °C). A BMP280 inside the box
measures the air temperature. The ESP32 outside the box warns the person at the box with LEDs, a
buzzer and the OLED, and sends each reading to a dashboard a caregiver can check from anywhere.
The alarm runs on the ESP32, so it still works when the network is down.

```
BMP280 (in box) --I2C--> ESP32 --Wi-Fi/TLS/MQTT:8883--> EMQX broker --> Node-RED dashboard --> caregiver
                           |
                           +--> green/yellow/red LED, buzzer, OLED --> person at the box
```

This code started from our Lab 5 solution. See [Where each piece comes from](#where-each-piece-comes-from)
for what is done and what still has to be merged or built.

## Build and run
1. Open this folder in VS Code with PlatformIO and build once to download the libraries.
2. Upload and open the Serial Monitor (115200). A board provisioned in Lab 5 keeps its Wi-Fi and
   broker credentials (same NVS namespace). Otherwise type them when asked. They are stored in
   the board's NVS flash, never in this repository.
3. Node-RED: import `nodered/flows.json`, Deploy, open http://localhost:1880/dashboard/temperasure
   - **Same Node-RED as Lab 5:** Node-RED lists 4 nodes that already exist (EMQX broker, TLS,
     dashboard base, theme). Leave them unticked and click *Import selected*. The new tab then
     uses the broker you already set up.
   - **Fresh Node-RED:** set the broker address, username and password in the *EMQX Serverless*
     config node (see the comment node in the flow).

Serial commands at startup: `PROVISION` / `FORGET` (3 s window, press EN to reboot).
While running: `HELP`, `STATUS`, `PUB`, `PROVISION`, `FORGET`.

**Bench build** (`pio run -e esp32dev-bench -t upload`) adds `SIM`, which toggles the knob in as a
stand-in for the sensor (59 to 86 °F), so every status can be shown on the bench. Readings
sent in SIM mode carry `"sim":true`. The normal build has no SIM command, so nothing can feed fake
temperatures into the alarm. Never use the bench build for the 72-hour run or the final demo.

Near either limit (below 69.8 °F or above 75.2 °F) the box is in `warn`, so the normal build beeps every 30 s on a warm or cool bench.

## Wiring (team kit, nothing extra)
| Part | Pins |
|---|---|
| BMP280 | I2C SDA 21, SCL 22, address 0x76 |
| LEDs | red GPIO 2, yellow GPIO 4, green GPIO 15 |
| Buzzer (passive) | GPIO 27 |
| Potentiometer (bench build only) | wiper on GPIO 34 |
| SPI OLED 128x64 | CS 5, DC 16, RES 17 (SCK 18, MOSI 23) |
| ATECC608A (not used yet) | I2C 0x60 |

## Units
People see **Fahrenheit**: the OLED, Serial output, dashboard and alerts. Inside the firmware and
in the messages everything stays **Celsius**, the sensor's own unit and the unit in the Progress
Report schema (`temp_c`, `limits_c`). The dashboard converts.

## Decision logic
| Temperature | Status | LED | Buzzer |
|---|---|---|---|
| 69.8–75.2 °F (21–24 °C) | `ok` | green | off |
| 68–69.8 °F or 75.2–77 °F (20–21 °C or 24–25 °C) | `warn` | yellow | short beep every 30 s |
| below 68 °F or above 77 °F (below 20 °C or above 25 °C) | `alarm` | red | short beep every 2 s |
| no believable reading | `fault` | red | short beep every 2 s |

The status gets worse at once but only gets better once the reading is 0.2 °C (0.36 °F) inside
the better band, so a reading sitting on a boundary doesn't flip the status every few seconds.
Limits, warning margin and the calibration offset (`TEMP_OFFSET_C`, set after the ice-water test)
are constants in °C at the top of `src/main.cpp`.

## Messages
The ESP32 checks the temperature every 10 s. It sends a reading every 10 s (like Lab 5, so the dashboard chart moves live), right away on
any status change, and right after every (re)connect.

| Topic | Payload |
|---|---|
| `iot/T10/ts-01/telemetry` | JSON reading, QoS 0, not retained |
| `iot/T10/ts-01/status` | `online` / `offline`, retained. `offline` is the Last Will. |

```json
{"device_id":"ts-01","seq":12,"ts":"2026-11-16T18:04:00Z","temp_c":22.40,"status":"ok",
 "limits_c":[20.0,25.0],"buffered":false,"sim":false,"rssi":-61,"uptime_s":420}
```

`ts` comes from NTP and is `null` until the clock is set; `temp_c` is `null` when the status is
`fault`. Compared with the Progress Report schema: `sig` is missing (signing is not merged yet),
and `sim`, `rssi` and the `fault` status are new.

## Where each piece comes from
| Piece | Source | State |
|---|---|---|
| Credentials in NVS, typed over Serial | Lab 5 | done |
| Wi-Fi + MQTT over TLS, reconnect with backoff, Last Will | Lab 5 | done |
| `seq` / `uptime_s` for gaps and resets, Node-RED dashboard + offline alert | Lab 5 | done |
| 20–25 °C (68–77 °F) decision, LEDs, buzzer, large-digit OLED in °F, alarm notification | project | done |
| `ts` (NTP), status-change messages | project | done |
| Broker certificate verification (`setCACert`) instead of `setInsecure()` | Lab 6 Part A | **to merge** |
| ATECC608A signing (`sig`), replay check on the server side | Lab 6 Part C, Activity 8 | **to merge** |
| Deep sleep between readings, OLED only on button/warning | project | to build |
| 1-hour offline buffer (up to 60 readings, `buffered:true`) | project | to build |
| Watchdog timer | project | to build |
| Alarm history view, viewer/admin roles on the dashboard | project | to build |

## Open issues
1. **Deep sleep vs. Last Will.** The offline signal today is the MQTT Last Will (15 s keepalive).
   Once the ESP32 sleeps between readings it will drop the connection every cycle, and the
   dashboard would show it offline all the time. The Progress Report's "offline after 5 minutes
   without data" has to become a no-data timer on the dashboard/server side.
2. **`setInsecure()`** is still in `configureMqtt()`. Another team reviews this repository for
   security (due Mon Nov 23); merge Lab 6 Part A before then.
3. **Reporting interval.** The architecture and data-schema sections say every 10 minutes; the
   power budget and cloud-cost sections assume a 60 s cycle. The code now uses 10 s
   (`PUBLISH_PERIOD_MS`), like Lab 5, so the chart updates live. Update the report's numbers to match.

**Never commit passwords.** `.gitignore` is included. Type `FORGET` before you return the kit.
