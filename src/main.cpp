#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>
#include <math.h>
#include <Adafruit_BMP280.h>
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"

// TemperaSure (CS244P Fall 2026, Team 10): a storage-box temperature monitor.
//
// A BMP280 inside the box measures the air temperature. The ESP32 outside the box compares it
// with the limits for the stored item (20-25 C = 68-77 F), warns the person at the box with
// LEDs, a buzzer and the OLED, and sends each reading to the cloud for the caregiver's dashboard.
// The alarm runs on the ESP32, so it still works when the network is down.
//
//   BMP280 --I2C--> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> EMQX broker --> Node-RED dashboard
//                     |
//                     +--> green/yellow/red LED, buzzer, OLED (local alarm)
//
// Started from our Lab 5 code (Wi-Fi + MQTT over TLS, credentials in NVS, Last Will, reconnect
// with backoff). Not done yet, see README.md: ATECC608A signing and CA verification (Lab 6),
// deep sleep, the 1-hour offline buffer, a watchdog.
//
// Topics:
//   iot/T10/ts-01/telemetry  JSON reading (see publishTelemetry), QoS 0, not retained
//   iot/T10/ts-01/status     "online" / "offline", retained. "offline" is the Last Will.
//
// Serial commands at startup:  PROVISION (re-enter credentials), FORGET (erase them)
// Serial commands while running: HELP, STATUS, PUB, PROVISION, FORGET
//   (+ SIM in the bench build: pio run -e esp32dev-bench)

// ---------------- Device settings (not secret) ----------------
#define TEAM_ID   "T10"
#define DEVICE_ID "ts-01"

// Units: everything inside the firmware and in the messages is Celsius (the sensor's unit and
// the Progress Report schema). People see Fahrenheit: the OLED, Serial output and dashboard.
//
// Limits for the stored item: 20-25 C = 68-77 F.
constexpr float LIMIT_LOW_C   = 20.0f;  // below this (68 F): alarm
constexpr float LIMIT_HIGH_C  = 25.0f;  // above this (77 F): alarm
constexpr float WARN_MARGIN_C = 1.0f;   // within 1 C = 1.8 F of a limit (below 69.8 F or above 75.2 F): warn
// The status only gets BETTER once the reading is this far inside the better band, so a
// reading sitting on a boundary doesn't flip the status (and send a message) every few seconds.
constexpr float HYSTERESIS_C  = 0.2f;
// BMP280 is +-1 C. Set this after the ice-water check against a reference thermometer:
// TEMP_OFFSET_C = reference - BMP280 reading.
constexpr float TEMP_OFFSET_C = 0.0f;

// Timing. The Progress Report says "every 10 minutes and immediately on any status change".
// We check the temperature much more often than we send, so the local alarm and the
// "immediately on change" message react within SENSE_PERIOD_MS.
constexpr uint32_t SENSE_PERIOD_MS    = 10000;     // read + decide every 10 s
constexpr uint32_t PUBLISH_PERIOD_MS  = 600000;    // routine reading every 10 min
constexpr uint32_t MIN_PUBLISH_GAP_MS = 2000;      // never send status-change messages faster

// Network (same values and reasoning as Lab 5)
constexpr uint16_t MQTT_PORT        = 8883;    // MQTT over TLS
constexpr uint16_t MQTT_KEEPALIVE_S = 15;      // broker declares us dead after ~1.5 x this
constexpr uint32_t WIFI_RETRY_MS    = 20000;   // call WiFi.begin() again if still down
constexpr uint32_t BACKOFF_START_MS = 1000;    // first MQTT retry after 1 s ...
constexpr uint32_t BACKOFF_MAX_MS   = 30000;   // ... doubling up to 30 s

// ---------------- Globals ----------------
struct Credentials {
  String wifiSsid, wifiPass;   // network
  String mqttHost;             // broker host name (no "mqtts://", no port)
  String mqttUser, mqttPass;   // broker credential
};
Credentials creds;

Preferences prefs;
// Same NVS namespace as Lab 5 on purpose: a board provisioned in Lab 5 keeps its credentials,
// and flashing Lab 5 back for a demo still works.
constexpr const char* NVS_NAMESPACE = "iot-lab5";   // max 15 characters

WiFiClientSecure net;          // TLS socket
PubSubClient mqtt(net);        // MQTT client running on top of the TLS socket

const String TOPIC_BASE      = String("iot/") + TEAM_ID + "/" + DEVICE_ID;
const String TOPIC_TELEMETRY = TOPIC_BASE + "/telemetry";
const String TOPIC_STATUS    = TOPIC_BASE + "/status";
String clientId;               // "ts-T10-<chip id>", unique per board

Adafruit_BMP280 bmp(&Wire);
bool bmpOk = false;

// Ordered from best to worst, so "<" means "better than".
enum class TempStatus : uint8_t { Ok, Warn, Alarm, Fault };
TempStatus curStatus = TempStatus::Ok;
float lastTempC = NAN;         // last reading (after offset), NAN if there is none
bool simMode = false;          // SIM command (bench build only): the knob stands in for the sensor
bool publishPending = false;   // status changed, or we just connected: send a reading now

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;      // message counter: gaps in seq = lost messages
uint32_t pubOk = 0, pubFail = 0, reconnects = 0;

// ============================================================================================
// Credentials in NVS (Preferences), from Lab 5
// ============================================================================================

// Load credentials from NVS into `creds`. Returns true if the required ones are present.
bool loadCredentials() {
  prefs.begin(NVS_NAMESPACE, true);
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();

  return creds.wifiSsid.length() > 0 &&
         creds.mqttHost.length() > 0 &&
         creds.mqttUser.length() > 0;
}

// Write `creds` to NVS.
void saveCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("wifi_ssid", creds.wifiSsid);
  prefs.putString("wifi_pass", creds.wifiPass);
  prefs.putString("mqtt_host", creds.mqttHost);
  prefs.putString("mqtt_user", creds.mqttUser);
  prefs.putString("mqtt_pass", creds.mqttPass);
  prefs.end();
}

// Erase every key in our namespace (FORGET command).
void forgetCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  creds = Credentials();
  Serial.println("Credentials erased from NVS.");
}

void printCredentials() {
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));
}

// Ask for every value over Serial and save it. Blocking on purpose (setup / on request).
void runProvisioning() {
  Serial.println();
  Serial.println("=== Provisioning ===");
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");
  Serial.println("Type each value and press Enter.");
  do {
    creds.wifiSsid = iotAsk("Wi-Fi SSID:");
  } while (creds.wifiSsid.length() == 0);
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");
  do {
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (broker address, e.g. abc123.emqxsl.com):"));
  } while (creds.mqttHost.length() == 0);
  do {
    creds.mqttUser = iotAsk("MQTT username:");
  } while (creds.mqttUser.length() == 0);
  creds.mqttPass = iotAsk("MQTT password:");

  saveCredentials();
  Serial.println("Saved to NVS:");
  printCredentials();
  Serial.println("Tip: type FORGET at startup to erase them (do this before you return the kit).");
}

// ============================================================================================
// Sense and decide (TemperaSure)
// ============================================================================================

inline float cToF(float c) { return c * 9.0f / 5.0f + 32.0f; }

const char* statusName(TempStatus s) {
  switch (s) {
    case TempStatus::Ok:    return "ok";
    case TempStatus::Warn:  return "warn";
    case TempStatus::Alarm: return "alarm";
    default:                return "fault";
  }
}

// Status for a temperature, with no hysteresis.
TempStatus bandFor(float t) {
  if (t < LIMIT_LOW_C || t > LIMIT_HIGH_C) return TempStatus::Alarm;
  if (t < LIMIT_LOW_C + WARN_MARGIN_C || t > LIMIT_HIGH_C - WARN_MARGIN_C) return TempStatus::Warn;
  return TempStatus::Ok;
}

// Getting worse takes effect at once. Getting better needs HYSTERESIS_C of margin.
TempStatus classify(float t, TempStatus prev) {
  const TempStatus now = bandFor(t);
  if (now < prev) {
    const TempStatus lo = bandFor(t - HYSTERESIS_C), hi = bandFor(t + HYSTERESIS_C);
    const TempStatus worstNearby = (lo < hi) ? hi : lo;
    return (worstNearby < prev) ? worstNearby : prev;
  }
  return now;
}

// Temperature in C after the calibration offset, or NAN if there is no believable reading.
float readTemperatureC() {
#ifdef TS_BENCH_SIM
  if (simMode) {
    // Knob from 15 C to 30 C (59-86 F), so every status can be shown on the bench.
    return 15.0f + 15.0f * analogRead(IoTPins::POT_ADC) / 4095.0f;
  }
#endif
  if (!bmpOk) return NAN;
  const float t = bmp.readTemperature();
  // An unplugged sensor reads back as nonsense rather than failing, so check the range
  // (BMP280 operating range is -40 to 85 C).
  if (isnan(t) || t < -40.0f || t > 85.0f) return NAN;
  return t + TEMP_OFFSET_C;
}

void driveLeds(TempStatus s) {
  digitalWrite(IoTPins::LED_3, s == TempStatus::Ok   ? HIGH : LOW);   // green
  digitalWrite(IoTPins::LED_2, s == TempStatus::Warn ? HIGH : LOW);   // yellow
  digitalWrite(IoTPins::LED_1, s >= TempStatus::Alarm ? HIGH : LOW);  // red (alarm or fault)
}

// Short beeps, more often the worse it gets. tone() with a duration does not block.
uint32_t lastBeep = 0;
void driveBuzzer(TempStatus s) {
  uint32_t every;
  switch (s) {
    case TempStatus::Warn:  every = 30000; break;
    case TempStatus::Alarm:
    case TempStatus::Fault: every = 2000;  break;
    default: return;                       // ok: silent
  }
  if (lastBeep == 0 || millis() - lastBeep >= every) {
    lastBeep = millis();
    tone(IoTPins::BUZZER, s == TempStatus::Warn ? 1500 : 2500, 150);
  }
}

void senseAndDecide() {
  lastTempC = readTemperatureC();
  const TempStatus s = isnan(lastTempC) ? TempStatus::Fault : classify(lastTempC, curStatus);
  if (s != curStatus) {
    Serial.printf("STATUS %s -> %s (%.1f F)\n", statusName(curStatus), statusName(s), cToF(lastTempC));
    curStatus = s;
    publishPending = true;   // "immediately on any status change"
    lastBeep = 0;            // beep right away for the new status
  }
  driveLeds(curStatus);
}

// "2026-11-12T18:04:00Z", or false if NTP hasn't set the clock yet.
bool formatUtcNow(char* out, size_t len) {
  const time_t now = time(nullptr);
  if (now < 1700000000) return false;   // still 1970: no NTP answer yet
  struct tm utc;
  gmtime_r(&now, &utc);
  return strftime(out, len, "%Y-%m-%dT%H:%M:%SZ", &utc) > 0;
}

// ============================================================================================
// MQTT over TLS, from Lab 5
// ============================================================================================

void configureMqtt() {
  // !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
  // !! WARNING: setInsecure() = ENCRYPTED, BUT THE BROKER IS NOT VERIFIED.                    !!
  // !! The TLS link is encrypted, so nobody on the Wi-Fi can read our traffic. But we do NOT  !!
  // !! check the broker's certificate, so a fake hotspot (or spoofed DNS) could pretend to be !!
  // !! our broker and collect our MQTT username and password from the CONNECT packet.        !!
  // !! TODO (Lab 6 Part A): verify the broker's CA with setCACert() before the final demo.    !!
  // !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
  net.setInsecure();

  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);
}

const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: host name? Wi-Fi blocks 8883?)";
    case MQTT_DISCONNECTED:            return "-1 DISCONNECTED";
    case MQTT_CONNECTED:               return "0 CONNECTED";
    case MQTT_CONNECT_BAD_PROTOCOL:    return "1 BAD_PROTOCOL";
    case MQTT_CONNECT_BAD_CLIENT_ID:   return "2 BAD_CLIENT_ID";
    case MQTT_CONNECT_UNAVAILABLE:     return "3 UNAVAILABLE (broker busy)";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "4 BAD_CREDENTIALS (username/password)";
    case MQTT_CONNECT_UNAUTHORIZED:    return "5 UNAUTHORIZED (credential lacks permission)";
    default:                           return "unknown";
  }
}

// One connection attempt. Returns true when connected and "online" was published.
bool mqttConnect() {
  Serial.print("MQTT: connecting to ");
  Serial.print(creds.mqttHost);
  Serial.print(":");
  Serial.print(MQTT_PORT);
  Serial.print(" as ");
  Serial.println(clientId);

  // Last Will: if we vanish without a clean DISCONNECT, the broker publishes "offline" for us.
  const bool ok = mqtt.connect(clientId.c_str(),
                               creds.mqttUser.c_str(),
                               creds.mqttPass.c_str(),
                               TOPIC_STATUS.c_str(),
                               1,
                               true,
                               "offline");
  if (!ok) return false;

  if (!mqtt.publish(TOPIC_STATUS.c_str(), "online", true)) {
    Serial.println("MQTT: connected, but publishing \"online\" failed");
    return false;
  }
  Serial.println("MQTT: connected, published \"online\" (retained)");
  return true;
}

volatile uint8_t wifiFailReason = 0;
volatile bool wifiFailNew = false;

void onWiFiDisconnected(arduino_event_id_t, arduino_event_info_t info) {
  wifiFailReason = info.wifi_sta_disconnected.reason;
  wifiFailNew = true;
}

const char* wifiFailHint(uint8_t reason) {
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
      return "network not found. Check the SSID spelling and capitals, use 2.4 GHz "
             "(iPhone: Maximize Compatibility), keep the hotspot screen open";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "wrong Wi-Fi password. Type PROVISION to re-enter it";
    case WIFI_REASON_AUTH_EXPIRE:
      return "authentication timed out. Usually a wrong password or a weak signal";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
      return "the access point refused the board (network full or weak signal)";
    case WIFI_REASON_BEACON_TIMEOUT:
      return "signal lost. Move the board closer to the hotspot/router";
    default:
      return nullptr;
  }
}

// Called every pass of loop(). Never blocks for long, except inside one connect attempt.
void maintainWiFi() {
  static uint32_t lastBegin = 0;
  static bool started = false, wasUp = false, ntpStarted = false;
  static uint8_t lastShownReason = 0;
  static uint32_t lastShownMs = 0;
  const bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !wasUp) {
    Serial.print("Wi-Fi: connected, IP ");
    Serial.println(WiFi.localIP());
    if (!ntpStarted) {
      // UTC clock for the "ts" field. Runs in the background; ts is null until it answers.
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      ntpStarted = true;
    }
  }
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");
  wasUp = up;

  if (up) {
    wifiFailNew = false;
    lastShownReason = 0;
  } else if (wifiFailNew) {
    wifiFailNew = false;
    const uint8_t r = wifiFailReason;
    if (r != WIFI_REASON_ASSOC_LEAVE &&
        (r != lastShownReason || millis() - lastShownMs >= WIFI_RETRY_MS)) {
      lastShownReason = r;
      lastShownMs = millis();
      Serial.printf("Wi-Fi: failed, reason %u (%s)", r,
                    WiFi.disconnectReasonName((wifi_err_reason_t)r));
      const char* hint = wifiFailHint(r);
      if (hint) { Serial.print(": "); Serial.print(hint); }
      Serial.println();
    }
  }
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.print("Wi-Fi: connecting to ");
    Serial.println(creds.wifiSsid);
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;

  const uint32_t now = millis();
  if (now - lastMqttTry < backoffMs) return;
  lastMqttTry = now;

  if (mqttConnect()) {
    backoffMs = BACKOFF_START_MS;
    reconnects++;
    publishPending = true;   // send the current reading right after every (re)connect
  } else {
    Serial.print("MQTT: connect failed, state ");
    Serial.println(mqttStateText(mqtt.state()));
    backoffMs = min(backoffMs * 2, BACKOFF_MAX_MS) + (millis() % 500);
    Serial.print("MQTT: next try in ");
    Serial.print(backoffMs);
    Serial.println(" ms");
  }
}

// Build one reading and publish it. Returns true if PubSubClient accepted it.
// Schema from the Progress Report, minus "sig" (ATECC608A signing comes with Lab 6):
//   {"device_id":"ts-01","seq":1842,"ts":"2026-11-12T18:04:00Z","temp_c":22.40,"status":"ok",
//    "limits_c":[20.0,25.0],"buffered":false,"sim":false,"rssi":-61,"uptime_s":86400}
// temp_c is null when there is no reading (status "fault"); ts is null until NTP answers;
// sim is true while the knob stands in for the sensor, so test data can't pass as real data.
bool publishTelemetry() {
  if (!mqtt.connected()) return false;

  char temp[16] = "null";
  if (!isnan(lastTempC)) snprintf(temp, sizeof temp, "%.2f", lastTempC);

  char ts[32] = "null", iso[24];
  if (formatUtcNow(iso, sizeof iso)) snprintf(ts, sizeof ts, "\"%s\"", iso);

  char buf[320];
  const int n = snprintf(buf, sizeof buf,
                         "{\"device_id\":\"%s\",\"seq\":%lu,\"ts\":%s,\"temp_c\":%s,"
                         "\"status\":\"%s\",\"limits_c\":[%.1f,%.1f],\"buffered\":false,"
                         "\"sim\":%s,\"rssi\":%d,\"uptime_s\":%lu}",
                         DEVICE_ID, (unsigned long)(++seqNo), ts, temp,
                         statusName(curStatus), LIMIT_LOW_C, LIMIT_HIGH_C,
                         simMode ? "true" : "false", (int)WiFi.RSSI(),
                         (unsigned long)(millis() / 1000));
  if (n < 0 || n >= (int)sizeof buf) {
    Serial.println("ERR telemetry JSON did not fit in buf");
    return false;
  }

  const bool ok = mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
  Serial.print(ok ? "PUB " : "PUB FAILED ");
  Serial.println(TOPIC_TELEMETRY);
  Serial.println(buf);
  return ok;
}

// Routine reading every PUBLISH_PERIOD_MS; status changes and reconnects right away.
void maybePublish() {
  static uint32_t lastPub = 0;   // last attempt
  if (!mqtt.connected()) return;
  const uint32_t since = millis() - lastPub;
  const bool routine = since >= PUBLISH_PERIOD_MS;
  const bool urgent  = publishPending && since >= MIN_PUBLISH_GAP_MS;
  if (!routine && !urgent) return;
  lastPub = millis();
  if (publishTelemetry()) { pubOk++; publishPending = false; } else pubFail++;
}

// ============================================================================================
// OLED: temperature in large digits and a status word
// ============================================================================================

void drawScreen() {
  auto& d = iotDisplay();
  d.clearDisplay();

  d.setTextSize(1);
  d.setCursor(0, 0);
  d.print("TemperaSure " DEVICE_ID);
  if (simMode) d.print(" SIM");

  d.setTextSize(3);
  d.setCursor(0, 11);
  if (isnan(lastTempC)) {
    d.print("--.-");
  } else {
    d.print(cToF(lastTempC), 1);
    d.setTextSize(2);
    d.print("F");
  }

  d.setTextSize(2);
  d.setCursor(0, 37);
  switch (curStatus) {
    case TempStatus::Ok:    d.print("OK");        break;
    case TempStatus::Warn:  d.print("WARN");      break;
    case TempStatus::Alarm: d.print("ALARM");     break;
    default:                d.print("NO SENSOR"); break;
  }

  d.setTextSize(1);
  d.setCursor(0, 56);
  if (WiFi.status() != WL_CONNECTED) d.print("WiFi down");
  else if (!mqtt.connected())        d.print("Cloud: retrying");
  else { d.print("Cloud ok  sent "); d.print((unsigned long)pubOk); }

  d.display();
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() {
#ifdef TS_BENCH_SIM
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | SIM (knob = temperature, toggle) | "
                 "PROVISION | FORGET");
#else
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PROVISION | FORGET");
#endif
}

void printStatus() {
  Serial.print("TemperaSure "); Serial.print(DEVICE_ID);
  Serial.print("  team "); Serial.print(TEAM_ID);
  Serial.print("  client id "); Serial.println(clientId);
  Serial.printf("  temperature: %.1f F (%.2f C)  status: %s%s\n", cToF(lastTempC), lastTempC,
                statusName(curStatus), simMode ? "  (SIM: knob, not the sensor)" : "");
  Serial.printf("  limits: %.1f-%.1f F, warn within %.1f F, offset %.2f C\n",
                cToF(LIMIT_LOW_C), cToF(LIMIT_HIGH_C), WARN_MARGIN_C * 9.0f / 5.0f, TEMP_OFFSET_C);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  reconnects: "); Serial.println(reconnects);
  Serial.printf("  sense every %lu s, publish every %lu s and on status change\n",
                (unsigned long)(SENSE_PERIOD_MS / 1000), (unsigned long)(PUBLISH_PERIOD_MS / 1000));
}

// A clean DISCONNECT tells the broker "I left on purpose", so it does NOT send the Last Will.
// That is why we publish "offline" ourselves before a planned disconnect.
void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}

void handleCommand(String line) {
  line.trim();
  line.toUpperCase();
  if (line.length() == 0) return;
  if (line == "HELP")   { printHelp(); return; }
  if (line == "STATUS") { printStatus(); return; }
  if (line == "PUB") {
    if (!mqtt.connected()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
#ifdef TS_BENCH_SIM
  // Bench build only (pio run -e esp32dev-bench). The normal build has no command that can
  // feed fake temperatures into the alarm logic.
  if (line == "SIM") {
    simMode = !simMode;
    Serial.println(simMode ? "SIM on: the knob is the temperature (59 to 86 F), messages say sim:true"
                           : "SIM off: back to the BMP280");
    senseAndDecide();
    return;
  }
#endif
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning(); Serial.println("Rebooting..."); ESP.restart(); return; }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() {
  iotStartSerial("TemperaSure (Team 10 project)");
  iotInitI2C();
  iotInitSPI();
  iotInitDisplay();
  pinMode(IoTPins::POT_ADC, INPUT);
  pinMode(IoTPins::LED_1, OUTPUT);
  pinMode(IoTPins::LED_2, OUTPUT);
  pinMode(IoTPins::LED_3, OUTPUT);
  pinMode(IoTPins::BUZZER, OUTPUT);
  digitalWrite(IoTPins::BUZZER, LOW);

  bmpOk = bmp.begin(IoTPins::BMP280_ADDR);
  Serial.println(bmpOk ? "BMP280 OK at 0x76" : "BMP280 not found (status will be fault)");

  uint64_t chip = ESP.getEfuseMac();
  char idbuf[32];
  snprintf(idbuf, sizeof idbuf, "ts-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  // First reading before anything network-related, so the LEDs show the status right away.
  senseAndDecide();

  // Startup window: 3 s to type PROVISION or FORGET.
  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");
  iotDisplayLines("TemperaSure", "PROVISION/FORGET?", "(3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") forgetCredentials();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("TemperaSure", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    Serial.println("Credentials loaded from NVS:");
    printCredentials();
  }

  WiFi.onEvent(onWiFiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();   // EVERY pass: sends keepalive pings, reads incoming packets

  static uint32_t lastSense = millis();
  // In SIM mode check every second, so turning the knob shows up at once on the bench.
  if (iotEvery(simMode ? 1000 : SENSE_PERIOD_MS, lastSense)) senseAndDecide();
  driveBuzzer(curStatus);
  maybePublish();

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) drawScreen();
}
