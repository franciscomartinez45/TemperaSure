# TemperaSure (CS244P Fall 2026, Team 10)

A room-temperature medicine-box monitor. A BMP280 in the box feeds an ESP32, which drives the LEDs, buzzer and OLED locally and publishes readings over Wi-Fi, TLS and MQTT to EMQX. Node-RED stores readings in SQLite, displays history, and sends email on alarm, sensor-fault and Last Will transitions. Local alarms and threshold editing work without Wi-Fi.

## Build and run the ESP32

1. Build the normal firmware with PlatformIO (`pio run -e esp32dev`) and upload it. The normal build uses the BMP280; it never substitutes the knob for the sensor.
2. Open Serial Monitor at 115200. A board provisioned with Lab 5 keeps its Wi-Fi and MQTT credentials in the `iot-lab5` NVS namespace. Otherwise enter them when prompted. `PROVISION` changes them; `FORGET` erases credentials but leaves temperature limits intact.
3. The board needs a correct NTP clock to verify the EMQX Serverless certificate. The trusted DigiCert Global Root CA is in `include/broker_ca.h`; check the deployment's current CA before a production demonstration. MQTT will wait for NTP rather than connect without certificate verification.

The ESP32 senses and queues a routine reading every **10 seconds**, matching `main`; it also queues a reading immediately on a status change, limit save, or MQTT reconnect. Node-RED saves readings in SQLite, and the dashboard can show the full history. The buzzer warns every 30 seconds in `warn` and every 2 seconds in `alarm` or `fault`. An MQTT Last Will publishes retained `offline` on an unexpected disconnect. Deep sleep is intentionally disabled because it would break the persistent MQTT connection and Last Will behavior.

### Set the alarm range on the box

The default alarm range is **68–80°F**. Hold button 1 (GPIO 32) for about 0.8 seconds to edit. Press button 1 to switch between the lower and upper limits. Turn the potentiometer (GPIO 34) to select 60–90°F in 0.5°F steps. When switching fields, turn the knob near the displayed value before it takes control; this prevents an accidental jump. Press button 2 (GPIO 33) to save, or hold it to cancel. The editor also cancels after 30 seconds without input. The upper limit must be at least 4°F above the lower limit.

Below the lower limit or at/above the upper limit is `alarm`. The yellow `warn` band starts 1.8°F above the lower limit and 1°F below the upper limit. The OLED shows the draft range while editing. Only saving writes to the separate `ts-limits` NVS namespace; a bad saved range falls back to 68–80°F. A save rechecks the sensor and publishes the range even if the alarm state did not change.

**Bench build:** `pio run -e esp32dev-bench -t upload` adds Serial command `SIM` to use the knob as a fake sensor (59–86°F). Simulated readings carry `"sim":true`. Editing limits temporarily pauses the simulator, then resumes it. It also adds `HANG`, which stops `loop()` on purpose to test the watchdog. Do not use this build for the 72-hour run or final demo.

### Watchdog and reset reasons

A task watchdog resets the ESP32 if `loop()` stops running for **120 seconds**. After the reset, the board recovers by itself: local alarm, Wi-Fi, MQTT, then the queued readings. 120 seconds is longer than the slowest normal pass of `loop()`, a full MQTT reconnect. The TCP connect and TLS write timeouts are capped at 10 seconds and the TLS handshake at 30 seconds, so that reconnect takes about 100 seconds at worst. The Serial prompts at startup and during `PROVISION` are not watched, because they wait for typing.

Every boot prints `Reset reason: ...`, for example power on, task watchdog, brownout or crash. `STATUS` shows the last reset reason too. In SQLite, a reboot shows up as a new `boot_id`. Keep the Serial log during the 72-hour run so each new `boot_id` can be matched to its cause.

### Wiring

| Part | Pins |
|---|---|
| BMP280 | I2C SDA 21, SCL 22, address 0x76 |
| LEDs | red GPIO 2, yellow GPIO 4, green GPIO 15 |
| Buzzer | GPIO 27 |
| Button 1 / Button 2 | GPIO 32 / 33, wired to GND, internal pull-ups |
| Potentiometer | wiper GPIO 34 (ADC1), ends at 3.3 V and GND |
| SPI OLED 128×64 | CS 5, DC 16, RES 17, SCK 18, MOSI 23 |

## MQTT and delivery

| Topic | Payload |
|---|---|
| `iot/T10/ts-01/telemetry` | JSON reading signed by the ATECC608A (`sig` is the last field), QoS 0, not retained |
| `iot/T10/ts-01/status` | retained `online` / Last Will `offline` |
| `iot/T10/ts-01/ack` | Node-RED JSON `{boot_id,seq}` after SQLite commit |

Each queued reading is a snapshot of temperature, status, limits, UTC sample time (or `null` before NTP), uptime, RSSI and simulation flag. It has a new `boot_id` per startup and a `seq` allocated when queued. Its `buffered` field is true when it was queued offline or waits more than 30 seconds to be delivered. Node-RED deduplicates by `(device_id,boot_id,seq)` and ACKs both new and already-saved records. The ESP32 removes only a matching ACK from the queue head, retrying after 5 seconds otherwise.

The **384-record RAM ring** continues to queue readings without Wi-Fi or Node-RED. On overflow, it drops the oldest record and increments `dropped`, included in telemetry and Serial `STATUS`. **Power loss or flashing loses all unacknowledged records.** If the Mac sleeps or is off, database writes, ACKs, the dashboard and email pause; the ESP32 keeps its local alarm and RAM queue while powered.

### Signed readings (ATECC608A)

This is the Lab 6 signing, carried into the project. At boot the firmware reads the ATECC608A (I2C 0x60) and prints the public key of its slot 0 key as 128 hex characters (X‖Y). Type `PUBKEY` to print it again. The firmware only reads the chip and never locks or configures it. Each time a reading is sent, the firmware takes the SHA-256 of the exact JSON, the chip signs it with the slot 0 key, and the signature (r‖s, 128 hex) is added as the last field: `...,"dropped":0,"sig":"<128 hex>"}`. The private key never leaves the chip. If the chip is missing or not provisioned, `STATUS` says `signing: off` and readings go out unsigned.

Node-RED's MQTT node passes the raw bytes to `Validate telemetry`. When `TS_DEVICE_PUBKEY` is set in `.env`, that node removes `,"sig":"..."`, checks the signature over the remaining bytes with the recorded key, and drops unsigned or invalid readings with a warning in the debug sidebar. Nothing is saved or ACKed for them, so a real reading that fails keeps being resent. Take the key from Serial, not from the broker. If `TS_DEVICE_PUBKEY` is empty, readings are saved without a signature check and Node-RED warns once. Only set the key when the board in use has a provisioned chip.

Within one `boot_id` the queue sends readings strictly in order, so `Route new or duplicate reading` drops a reading that is not saved yet but has a lower `seq` than the newest saved one. A replayed reading that is already saved was already harmless: it is a duplicate, so it is ACKed and not shown again. Not covered: replaying readings from an older boot that never reached SQLite, and the `status` and `ack` topics, which are not signed. Separate EMQX logins with topic permissions would close the second gap.

## Node-RED and Docker

The flow is `nodered/flows.json`. It expects `@flowfuse/node-red-dashboard`, `node-red-node-sqlite` and `node-red-node-email`; the Dockerfile installs all three. SQLite lives at `/data/temperasure.sqlite` inside the `node_red_data` volume. On a new volume, the image supplies the committed flow and startup restores `nodered/data/temperasure-history.sql` into SQLite. The committed snapshot has **1,227 readings and 14 completed events**, captured on November 29, 2026; live connection state and credentials are excluded. An existing database and flow are never replaced by this seed. The flow initializes `nodered/schema.sql` on deploy, writes new readings with a prepared statement, and ACKs only after SQLite returns successfully. Database triggers track alarm and fault starts, ends, peak temperatures and durations; Last Will transitions create offline events. The dashboard reloads its snapshot and recent events from SQLite when opened. Its overview distinguishes connected with a reading from the last five minutes, connected with stale data, disconnected, and unknown. If the device clock is unset, an unbuffered recent reading can use its server receive time; buffered data is not treated as fresh solely because it just arrived. Simulated readings are marked and do not create real alarm history or email.

The dashboard's °F/°C control applies to the current reading, configured limits, trend, summary and event peaks. The 24-hour, 72-hour, 7-day and all-data periods reload the chart and statistics without changing saved data. Summary statistics use all real readings with temperatures in the selected period; the within-range percentage compares each reading against the limits saved with that reading. The plot retains each time bucket's first, last, minimum and maximum reading, at most about 1,200 points. It connects readings at their local sampling cadence (including older 10-minute readings), breaks at longer outages, and draws an individual point when a segment has only one reading. Its time axis fits the readings available within the selected period, with the actual start and end times labeled, so a short run is not squeezed into a mostly empty 24-hour plot. Hover over the chart for dashed time and temperature guides with a local time label. Left-click the chart to zoom in at that time; right-click to zoom out at that time. +/− zoom around the center for touch or keyboard use, the position slider pans, and Fit shows all readings in the selected period. Statistics remain scoped to the period rather than the zoomed view. Events show the latest 100 alarm, fault and offline records with a separate filter. The EN/ES language control is saved independently in each browser. Unit and period remain shared Node-RED selections; unit resets to Fahrenheit on restart. Temperatures and thresholds remain stored and evaluated in Celsius, and email alerts continue to use Fahrenheit.

The page template lives in `nodered/dashboard/temperasure.html`. After editing it or its flow wiring, run `python3 scripts/build_dashboard.py --write` to regenerate `nodered/flows.json`; CI runs `--check` to ensure they match. The builder's `--preview --output /path/to/flows.json` mode keeps the existing page at `/dashboard/temperasure` and places the new page at `/dashboard/temperasure-preview` for local review. The committed flow serves the new page at `/dashboard/temperasure`; the former page is hidden at `/dashboard/temperasure-legacy`.

To run with or without a board:

1. Start Docker Desktop. Stop the old `lab5-nodered` container if it owns port 1880; **do not delete its volume**. Compose creates `node_red_data` when absent and reuses it when present.
2. On a fresh machine, copy `nodered/env.example` to `.env`, generate a bcrypt hash with `htpasswd -nB admin`, and replace `NODE_RED_ADMIN_HASH` with the part after `admin:`. Leave `ALERT_RECIPIENTS` empty for a history-only demo. On this Mac, `.env` and `.admin-password` already exist locally with mode 0600 and are ignored by Git. The Compose settings wrapper loads the volume's existing `/data/settings.js`, then requires the admin login for the editor and Admin API.
3. Run `docker compose up -d --build`. A fresh volume loads the committed flow and history automatically. On this Mac, the existing volume and its Lab 5 nodes remain intact. A new host needs broker credentials only for live board data; historical browsing works without a board.
4. For signed readings, flash the board, type `PUBKEY` in the Serial Monitor and put the 128 hex characters in `.env` as `TS_DEVICE_PUBKEY`, then run `docker compose up -d` again. An existing volume keeps its own `/data/flows.json`, so import the updated `nodered/flows.json` in the editor (Menu, Import, replace the TemperaSure nodes) and deploy. Do not delete the volume's flow file.
5. For live email alerts, open the `Gmail alerts` e-mail node. Set the team Gmail address and its app password in Node-RED's credential fields; use `smtp.gmail.com`, port 465 and secure TLS. Recipient addresses come from `ALERT_RECIPIENTS` in `.env`. Credentials stay in the Docker volume, not Git. Historical browsing needs no email setup.
6. Open `http://localhost:1880/dashboard/temperasure` and choose **All saved data** to explore the committed history. With no board, the connection indicator is unknown or offline and the last-reading time stays at the snapshot date. Compose binds port 1880 only to `127.0.0.1`, so each person can run the dashboard locally; it is not remotely reachable from this Mac.

To migrate a live deployment, move the `node_red_data` volume and this repository to the new host. The committed SQL is a fixed sample; new live readings remain in the Docker volume. Do not commit `.env`, Node-RED credential files or a live database copy.

## Verification and remaining work

Build both PlatformIO environments. On the physical board, test limit editing, cancel, timeout, reboot persistence, both alarm boundaries, offline operation, reconnect/ACK and queue overflow. Test the watchdog on the bench build: type `HANG`. The board should reset within 120 seconds and print `Reset reason: task watchdog: loop() hung`. Then it should reconnect without anyone touching it. Check signing: boot output shows the ATECC608A locks and the public key, `STATUS` counts signed readings, and with `TS_DEVICE_PUBKEY` set the readings are saved. Then set a wrong key: every reading is rejected and none is ACKed. In Node-RED, verify duplicate telemetry produces one database row, no ACK is emitted after a failed write, history survives restart, and alarm/fault/offline/recovery each send one email per live transition. Confirm the editor requires the admin password while the local dashboard opens. The 72-hour reliability run is a team-operated validation.

Topic permissions for the `status` and `ack` topics and any power-saving design are separate future work. Offline history and email continue to rely on MQTT Last Will; the dashboard banner separately marks readings older than five minutes as stale.

**Never commit passwords.** `PROVISION` and `FORGET` change only the board's stored network credentials.
