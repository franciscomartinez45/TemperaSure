#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>
#include <math.h>
#include <esp_system.h>     // esp_reset_reason()
#include <esp_task_wdt.h>   // task watchdog
#include <Adafruit_BMP280.h>
#include <SparkFun_ATECCX08a_Arduino_Library.h>
#include <mbedtls/md.h>      // SHA-256 of the exact message bytes before the chip signs them
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"
#include "broker_ca.h"

// TemperaSure (CS244P Fall 2026, Team 10): a storage-box temperature monitor.
//
// A BMP280 inside the box measures the air temperature. The ESP32 outside the box compares it
// with the limits for the stored item (68-80 F), warns the person at the box with
// LEDs, a buzzer and the OLED, and sends each reading to the cloud for the caregiver's dashboard.
// The alarm runs on the ESP32, so it still works when the network is down.
//
//   BMP280 --I2C--> ESP32 --(Wi-Fi, TLS, MQTT, port 8883)--> EMQX broker --> Node-RED dashboard
//                     |
//                     +--> green/yellow/red LED, buzzer, OLED (local alarm)
//
// Started from our Lab 5 code (Wi-Fi + MQTT over TLS, credentials in NVS, Last Will, reconnect
// with backoff). A task watchdog resets the board if loop() hangs (see startWatchdog).
// Every reading is signed with the ATECC608A slot 0 key, as in Lab 6 (see signPayload), and
// Node-RED checks the signature against the public key recorded at setup.
//
// Topics:
//   iot/T10/ts-01/telemetry  JSON reading (see sendQueueHead), QoS 0, not retained. The last
//                            field is "sig": ECDSA P-256 over the bytes before it (see README.md).
//   iot/T10/ts-01/status     "online" / "offline", retained. "offline" is the Last Will.
//   iot/T10/ts-01/ack        Node-RED confirms SQLite insert with {boot_id,seq}.
//
// Serial commands at startup:  PROVISION (re-enter credentials), FORGET (erase them)
// Serial commands while running: HELP, STATUS, PUB, PUBKEY, PROVISION, FORGET
//   (+ SIM in the bench build: pio run -e esp32dev-bench)

// ---------------- Device settings (not secret) ----------------
#define TEAM_ID   "T10"
#define DEVICE_ID "ts-01"

// Units: everything inside the firmware and in the messages is Celsius (the sensor's unit and
// the Progress Report schema). People see Fahrenheit: the OLED, Serial output and dashboard.
//
// Limits default to 68-80 F. The user edits them in 0.5 F steps; convert for comparison.
constexpr int16_t DEFAULT_LOW_X2 = 136;   // 68 F
constexpr int16_t DEFAULT_HIGH_X2 = 160;  // 80 F
constexpr int16_t MIN_LIMIT_X2 = 120;     // 60 F
constexpr int16_t MAX_LIMIT_X2 = 180;     // 90 F
constexpr int16_t MIN_GAP_X2 = 8;        // 4 F
constexpr float WARN_LOW_MARGIN_C = 1.0f;      // 1.8 F above the lower alarm limit
constexpr float WARN_HIGH_MARGIN_C = 5.0f / 9; // 1 F below the upper alarm limit
int16_t limitLowX2 = DEFAULT_LOW_X2, limitHighX2 = DEFAULT_HIGH_X2;
// The status only gets BETTER once the reading is this far inside the better band, so a
// reading sitting on a boundary doesn't flip the status (and send a message) every few seconds.
constexpr float HYSTERESIS_C  = 0.2f;
// BMP280 is +-1 C. Set this after the ice-water check against a reference thermometer:
// TEMP_OFFSET_C = reference - BMP280 reading.
constexpr float TEMP_OFFSET_C = 0.0f;

// Check and routinely report every 10 s, matching main. Status changes still queue a
// reading immediately; SQLite and the dashboard retain the full history.
constexpr uint32_t SENSE_PERIOD_MS    = 10000;     // read + decide every 10 s
constexpr uint32_t PUBLISH_PERIOD_MS  = 10000;     // routine reading every 10 s

// Network (same values and reasoning as Lab 5)
constexpr uint16_t MQTT_PORT        = 8883;    // MQTT over TLS
constexpr uint16_t MQTT_KEEPALIVE_S = 15;      // broker declares us dead after ~1.5 x this
constexpr uint32_t WIFI_RETRY_MS    = 20000;   // call WiFi.begin() again if still down
constexpr uint32_t BACKOFF_START_MS = 1000;    // first MQTT retry after 1 s ...
constexpr uint32_t BACKOFF_MAX_MS   = 30000;   // ... doubling up to 30 s
constexpr uint32_t ACK_RETRY_MS     = 5000;
constexpr uint16_t QUEUE_CAPACITY  = 384;

// Watchdog: if loop() stops coming round (a library call that never returns, a deadlock), the
// ESP32 resets itself and recovers on its own: boot, local alarm, Wi-Fi, MQTT. The longest normal
// pass of loop() is one MQTT reconnect: DNS (up to 15 s, fixed in the core) + TCP connect
// (NET_TIMEOUT_S) + TLS handshake (TLS_HANDSHAKE_TIMEOUT_S) + CONNACK (5 s) + a few TLS writes
// (NET_TIMEOUT_S each), about 100 s at worst. The watchdog allows more than that, so it only
// fires on a real hang. Shorten the network timeouts first if you shorten the watchdog.
constexpr uint32_t NET_TIMEOUT_S           = 10;    // TCP connect and each TLS write (core default 30 s)
constexpr uint32_t TLS_HANDSHAKE_TIMEOUT_S = 30;    // core default 120 s
constexpr uint32_t WATCHDOG_TIMEOUT_S      = 120;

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
constexpr const char* LIMITS_NAMESPACE = "ts-limits";
constexpr const char* BOOT_NAMESPACE = "ts-boot";

WiFiClientSecure net;          // TLS socket
PubSubClient mqtt(net);        // MQTT client running on top of the TLS socket

const String TOPIC_BASE      = String("iot/") + TEAM_ID + "/" + DEVICE_ID;
const String TOPIC_TELEMETRY = TOPIC_BASE + "/telemetry";
const String TOPIC_STATUS    = TOPIC_BASE + "/status";
const String TOPIC_ACK       = TOPIC_BASE + "/ack";
String clientId;               // "ts-T10-<chip id>", unique per board
char bootId[17];

Adafruit_BMP280 bmp(&Wire);
bool bmpOk = false;

ATECCX08A atecc;
bool eccSigning = false;       // true only if the chip is locked (provisioned) and we read the key
uint8_t devicePubKey[64];      // X||Y of the slot 0 key
uint32_t sigOk = 0, sigFail = 0;

// Ordered from best to worst, so "<" means "better than".
enum class TempStatus : uint8_t { Ok, Warn, Alarm, Fault };
TempStatus curStatus = TempStatus::Ok;
float lastTempC = NAN;         // last reading (after offset), NAN if there is none
bool simMode = false;          // SIM command (bench build only): the knob stands in for the sensor
bool publishPending = false;   // status changed, or we just connected: send a reading now

struct Reading {
  uint32_t seq, uptimeS, queuedMs;
  char ts[25];                 // empty when NTP has not answered
  float tempC, lowC, highC;
  int16_t rssi;
  TempStatus status;
  bool sim, buffered;
};
Reading queue[QUEUE_CAPACITY];
uint16_t queueHead = 0, queueCount = 0;
uint32_t dropped = 0, lastSendMs = 0;

enum class EditField : uint8_t { None, Low, High };
EditField editField = EditField::None;
int16_t draftLowX2 = DEFAULT_LOW_X2, draftHighX2 = DEFAULT_HIGH_X2;
bool potPickedUp = false;
uint32_t editActivityMs = 0;

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;      // per-boot message counter; boot_id + seq is the DB key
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
inline float halfFToC(int16_t halfF) { return (halfF * 0.5f - 32.0f) * 5.0f / 9.0f; }
inline float lowLimitC() { return halfFToC(limitLowX2); }
inline float highLimitC() { return halfFToC(limitHighX2); }

bool validLimits(int16_t low, int16_t high) {
  return low >= MIN_LIMIT_X2 && high <= MAX_LIMIT_X2 && high - low >= MIN_GAP_X2;
}

void loadLimits() {
  if (!prefs.begin(LIMITS_NAMESPACE, true)) return;
  const uint32_t packed = prefs.getUInt("range", (uint32_t(DEFAULT_HIGH_X2) << 16) | DEFAULT_LOW_X2);
  prefs.end();
  const int16_t low = packed & 0xFFFF;
  const int16_t high = packed >> 16;
  if (validLimits(low, high)) {
    limitLowX2 = low;
    limitHighX2 = high;
  } else {
    Serial.println("Invalid saved limits; using 68-80 F defaults");
  }
}

bool saveLimits(int16_t low, int16_t high) {
  if (!validLimits(low, high) || !prefs.begin(LIMITS_NAMESPACE, false)) return false;
  const uint32_t packed = (uint32_t(uint16_t(high)) << 16) | uint16_t(low);
  const bool ok = prefs.putUInt("range", packed) == sizeof(uint32_t);
  prefs.end();
  if (!ok) return false;
  limitLowX2 = low;
  limitHighX2 = high;
  return true;
}

void createBootId() {
  uint32_t bootCount = 0;
  if (prefs.begin(BOOT_NAMESPACE, false)) {
    bootCount = prefs.getUInt("count", 0) + 1;
    if (prefs.putUInt("count", bootCount) != sizeof(uint32_t))
      Serial.println("WARN boot counter did not persist");
    prefs.end();
  } else Serial.println("WARN boot counter unavailable");
  snprintf(bootId, sizeof bootId, "%08lX%08lX", (unsigned long)bootCount,
           (unsigned long)esp_random());
}

// ============================================================================================
// Device key on the ATECC608A (from Lab 6: read-only use, never lock anything)
// ============================================================================================

void toHex(const uint8_t* data, size_t len, char* out) {
  static const char* digits = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[2 * i]     = digits[data[i] >> 4];
    out[2 * i + 1] = digits[data[i] & 0x0F];
  }
  out[2 * len] = '\0';
}

void printPublicKey() {
  char hex[129];
  toHex(devicePubKey, sizeof devicePubKey, hex);
  Serial.println("Device public key (P-256, X||Y, slot 0). Put it in .env as TS_DEVICE_PUBKEY:");
  Serial.println(hex);
}

void initSecureElement() {
  if (!atecc.begin(IoTPins::ATECC608A_ADDR, Wire, Serial)) {
    Serial.println("ATECC608A not found at 0x60 (check the Qwiic cable). Readings go out unsigned.");
    return;
  }

  // Read-only. NEVER call writeConfigSparkFun(), lockConfig(), lockDataAndOTP(),
  // lockDataSlot0(), lock() or createNewKeyPair(): locking is permanent and the kit is reused.
  atecc.readConfigZone(false);

  char sn[2 * SERIAL_NUMBER_SIZE + 1];
  toHex(atecc.serialNumber, SERIAL_NUMBER_SIZE, sn);
  Serial.print("ATECC608A serial "); Serial.println(sn);
  Serial.print("  config zone locked: "); Serial.println(atecc.configLockStatus  ? "yes" : "no");
  Serial.print("  data/OTP locked   : "); Serial.println(atecc.dataOTPLockStatus ? "yes" : "no");
  Serial.print("  slot 0 locked     : "); Serial.println(atecc.slot0LockStatus   ? "yes" : "no");

  if (!atecc.configLockStatus || !atecc.dataOTPLockStatus) {
    Serial.println("ATECC608A NOT PROVISIONED: ask a TA (do not lock it yourself). Readings go out unsigned.");
    return;
  }

  // Computes the public half of the slot 0 key; the private key never leaves the chip.
  if (!atecc.generatePublicKey(0, false)) {
    Serial.println("ATECC608A: could not read the slot 0 public key. Readings go out unsigned.");
    return;
  }
  memcpy(devicePubKey, atecc.publicKey64Bytes, sizeof devicePubKey);
  printPublicKey();
  eccSigning = true;
}

// Sign the exact payload bytes: SHA-256 here, ECDSA inside the chip with the slot 0 key.
// sigHex needs 129 chars (64 bytes r||s as hex). Returns false on any error.
bool signPayload(const char* payload, size_t len, char* sigHex) {
  uint8_t digest[32];
  if (mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                 (const unsigned char*)payload, len, digest) != 0) {
    return false;
  }
  if (!atecc.createSignature(digest, 0)) return false;
  toHex(atecc.signature, sizeof atecc.signature, sigHex);
  return true;
}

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
  if (t < lowLimitC() || t >= highLimitC()) return TempStatus::Alarm;
  if (t < lowLimitC() + WARN_LOW_MARGIN_C ||
      t >= highLimitC() - WARN_HIGH_MARGIN_C) return TempStatus::Warn;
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

void enqueueReading() {
  if (queueCount == QUEUE_CAPACITY) {
    queueHead = (queueHead + 1) % QUEUE_CAPACITY;
    --queueCount;
    ++dropped;
    lastSendMs = 0; // The message being retried may have been discarded.
  }
  Reading& r = queue[(queueHead + queueCount) % QUEUE_CAPACITY];
  r.seq = ++seqNo;
  r.uptimeS = millis() / 1000;
  r.queuedMs = millis();
  r.ts[0] = '\0';
  formatUtcNow(r.ts, sizeof r.ts);
  r.tempC = lastTempC;
  r.lowC = lowLimitC();
  r.highC = highLimitC();
  r.rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -127;
  r.status = curStatus;
  r.sim = simMode;
  r.buffered = !mqtt.connected();
  ++queueCount;
  Serial.printf("QUEUED seq %lu, pending %u, dropped %lu\n",
                (unsigned long)r.seq, queueCount, (unsigned long)dropped);
}

void onMqttMessage(char* topic, byte* payload, unsigned int len) {
  if (TOPIC_ACK != topic || len >= 96 || queueCount == 0) return;
  char body[96];
  memcpy(body, payload, len);
  body[len] = '\0';
  const char* key = strstr(body, "\"boot_id\":\"");
  const char* seqKey = strstr(body, "\"seq\":");
  if (!key || !seqKey) return;
  key += strlen("\"boot_id\":\"");
  const char* end = strchr(key, '"');
  if (!end || end - key != 16 || strncmp(key, bootId, 16) != 0) return;
  const unsigned long ackSeq = strtoul(seqKey + strlen("\"seq\":"), nullptr, 10);
  if (ackSeq != queue[queueHead].seq) return;
  Serial.printf("ACK seq %lu\n", ackSeq);
  queueHead = (queueHead + 1) % QUEUE_CAPACITY;
  --queueCount;
  ++pubOk;
  lastSendMs = 0;
}

// ============================================================================================
// MQTT over TLS, from Lab 5
// ============================================================================================

void configureMqtt() {
  net.setCACert(BROKER_CA_PEM);
  // Bound every blocking network step so a reconnect always fits inside the watchdog timeout.
  // In this core (Arduino-ESP32 2.0.x) WiFiClientSecure::setTimeout takes SECONDS.
  net.setTimeout(NET_TIMEOUT_S);
  net.setHandshakeTimeout(TLS_HANDSHAKE_TIMEOUT_S);

  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(768);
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
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
    return false;
  }
  if (!mqtt.subscribe(TOPIC_ACK.c_str(), 1)) {
    Serial.println("MQTT: ACK subscription failed");
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
    return false;
  }
  lastSendMs = 0;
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
  if (time(nullptr) < 1700000000) {
    static uint32_t lastClockLog = 0;
    if (lastClockLog == 0 || millis() - lastClockLog >= 10000) {
      Serial.println("MQTT: waiting for NTP before certificate verification");
      lastClockLog = millis();
    }
    return;
  }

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

// Send the oldest snapshot. It remains in RAM until Node-RED confirms its SQLite commit.
bool sendQueueHead() {
  if (!mqtt.connected() || queueCount == 0) return false;
  const Reading& r = queue[queueHead];
  char temp[16] = "null";
  if (!isnan(r.tempC)) snprintf(temp, sizeof temp, "%.2f", r.tempC);
  char ts[32] = "null";
  if (r.ts[0]) snprintf(ts, sizeof ts, "\"%s\"", r.ts);
  char buf[480];
  const int n = snprintf(buf, sizeof buf,
                         "{\"device_id\":\"%s\",\"boot_id\":\"%s\",\"seq\":%lu,"
                         "\"ts\":%s,\"temp_c\":%s,\"status\":\"%s\","
                         "\"limits_c\":[%.4f,%.4f],\"buffered\":%s,\"sim\":%s,"
                         "\"rssi\":%d,\"uptime_s\":%lu,\"dropped\":%lu}",
                         DEVICE_ID, bootId, (unsigned long)r.seq, ts, temp,
                         statusName(r.status), r.lowC, r.highC,
                         (r.buffered || millis() - r.queuedMs > 30000) ? "true" : "false",
                         r.sim ? "true" : "false",
                         (int)r.rssi, (unsigned long)r.uptimeS, (unsigned long)dropped);
  if (n < 0 || n >= (int)sizeof buf) {
    Serial.println("ERR telemetry JSON did not fit in buf");
    return false;
  }
  // Sign the JSON exactly as built above, then put the signature in as the last field:
  // ...,"dropped":0} becomes ...,"dropped":0,"sig":"<r||s>"}. Node-RED takes ,"sig":"..." out
  // again and checks the signature over the bytes that are left. Signed at send time because
  // "buffered" can change between resends.
  if (eccSigning) {
    char sigHex[129];
    if (signPayload(buf, n, sigHex)) {
      const size_t room = sizeof buf - (n - 1);
      const int m = snprintf(buf + n - 1, room, ",\"sig\":\"%s\"}", sigHex);   // replaces the '}'
      if (m < 0 || m >= (int)room) {
        Serial.println("ERR signed telemetry did not fit in buf");
        return false;
      }
      ++sigOk;
    } else {
      ++sigFail;
      Serial.println("SIG FAILED (ATECC608A did not sign); sending unsigned");
    }
  }
  const bool ok = mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
  if (ok) Serial.printf("PUB seq %lu (waiting for DB ACK)\n", (unsigned long)r.seq);
  else Serial.printf("PUB FAILED seq %lu\n", (unsigned long)r.seq);
  return ok;
}

void maybeEnqueue() {
  static uint32_t lastRoutine = millis();
  if (simMode && editField != EditField::None) return;
  const bool routine = millis() - lastRoutine >= PUBLISH_PERIOD_MS;
  if (!routine && !publishPending) return;
  if (routine) lastRoutine = millis();
  publishPending = false;
  enqueueReading();
}

void maybeSendQueue() {
  if (!mqtt.connected() || queueCount == 0) return;
  if (lastSendMs != 0 && millis() - lastSendMs < ACK_RETRY_MS) return;
  lastSendMs = millis();
  if (!sendQueueHead()) ++pubFail;
}

void finishEdit(bool save) {
  if (save) {
    if (!saveLimits(draftLowX2, draftHighX2)) {
      Serial.println("ERR could not save temperature limits");
      return;
    }
    Serial.printf("Limits saved: %.1f-%.1f F\n", limitLowX2 * 0.5f, limitHighX2 * 0.5f);
  } else Serial.println("Limit edit cancelled");
  editField = EditField::None;
  potPickedUp = false;
  if (save) {
    senseAndDecide();
    publishPending = true; // Save must be visible even if the status stayed the same.
  }
#ifdef TS_BENCH_SIM
  else if (simMode) senseAndDecide();
#endif
}

void startEdit() {
  draftLowX2 = limitLowX2;
  draftHighX2 = limitHighX2;
  editField = EditField::Low;
  potPickedUp = false;
  editActivityMs = millis();
  Serial.println("Set limits: button 1 switches low/high, button 2 saves, hold button 2 cancels");
}

void onButton(uint8_t index, bool held) {
  if (index == 0) {
    if (held && editField == EditField::None) startEdit();
    else if (!held && editField != EditField::None) {
      editField = editField == EditField::Low ? EditField::High : EditField::Low;
      potPickedUp = false;
      editActivityMs = millis();
    }
  } else if (editField != EditField::None) {
    if (held) finishEdit(false);
    else finishEdit(true);
  }
}

void pollButtons() {
  struct Button {
    bool raw = false, stable = false, longHandled = false;
    uint32_t changedMs = 0, pressedMs = 0;
  };
  static Button buttons[2];
  const uint8_t pins[2] = {IoTPins::BUTTON_1, IoTPins::BUTTON_2};
  const uint32_t now = millis();
  for (uint8_t i = 0; i < 2; ++i) {
    Button& b = buttons[i];
    const bool raw = digitalRead(pins[i]) == LOW;
    if (raw != b.raw) { b.raw = raw; b.changedMs = now; }
    if (raw != b.stable && now - b.changedMs >= 30) {
      b.stable = raw;
      if (raw) { b.pressedMs = now; b.longHandled = false; }
      else if (!b.longHandled) onButton(i, false);
    }
    if (b.stable && !b.longHandled && now - b.pressedMs >= 800) {
      b.longHandled = true;
      onButton(i, true);
    }
  }
}

void pollPot() {
  if (editField == EditField::None) return;
  static int16_t previous = -1;
  uint32_t sum = 0;
  for (uint8_t i = 0; i < 8; ++i) sum += analogRead(IoTPins::POT_ADC);
  const int16_t position = MIN_LIMIT_X2 + (sum * (MAX_LIMIT_X2 - MIN_LIMIT_X2) + 16380) / 32760;
  const int16_t current = editField == EditField::Low ? draftLowX2 : draftHighX2;
  if (previous < 0 || abs(position - previous) >= 2) {
    previous = position;
    editActivityMs = millis();
  }
  if (!potPickedUp && abs(position - current) <= 1) {
    potPickedUp = true;
    editActivityMs = millis();
  }
  if (millis() - editActivityMs >= 30000) { finishEdit(false); return; }
  if (!potPickedUp) return;
  if (editField == EditField::Low && position <= draftHighX2 - MIN_GAP_X2)
    draftLowX2 = position;
  else if (editField == EditField::High && position >= draftLowX2 + MIN_GAP_X2)
    draftHighX2 = position;
  if ((editField == EditField::Low ? draftLowX2 : draftHighX2) != current)
    editActivityMs = millis();
}

// ============================================================================================
// OLED: temperature in large digits and a status word
// ============================================================================================

void drawScreen() {
  auto& d = iotDisplay();
  d.clearDisplay();

  if (editField != EditField::None) {
    d.setTextSize(1);
    d.setCursor(0, 0); d.print("SET LIMITS (F)");
    d.setTextSize(2);
    d.setCursor(0, 16); d.print(editField == EditField::Low ? ">" : " ");
    d.print("Low "); d.print(draftLowX2 * 0.5f, 1);
    d.setCursor(0, 36); d.print(editField == EditField::High ? ">" : " ");
    d.print("High "); d.print(draftHighX2 * 0.5f, 1);
    d.setTextSize(1);
    d.setCursor(0, 56); d.print(potPickedUp ? "B1 next B2 save" : "Turn knob to value");
    d.display();
    return;
  }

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
  else { d.print("Cloud ok ack "); d.print((unsigned long)pubOk); }

  d.display();
}

// Why the board last started. Printed at boot and in STATUS, so every reboot in the
// reliability run has a cause in the Serial log (a reboot shows up in SQLite as a new boot_id).
const char* resetReasonText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_EXT:      return "reset pin";
    case ESP_RST_SW:       return "software restart (PROVISION/FORGET)";
    case ESP_RST_PANIC:    return "crash (exception or abort)";
    case ESP_RST_INT_WDT:  return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog: loop() hung";
    case ESP_RST_WDT:      return "other watchdog";
    case ESP_RST_BROWNOUT: return "brownout (supply voltage dropped)";
    case ESP_RST_DEEPSLEEP:return "wake from deep sleep";
    default:               return "unknown";
  }
}

// The core already runs the task watchdog, but only on the idle task and with 5 s. Lengthen it
// to WATCHDOG_TIMEOUT_S and add loop(): the core then feeds it after every pass of loop().
// Called at the END of setup(), so the blocking Serial prompts in setup() are not watched.
void startWatchdog() {
  if (esp_task_wdt_init(WATCHDOG_TIMEOUT_S, true) != ESP_OK)
    Serial.println("WARN watchdog timeout could not be set");
  enableLoopWDT();
  Serial.printf("Watchdog: the board resets if loop() stalls for %lu s\n",
                (unsigned long)WATCHDOG_TIMEOUT_S);
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() {
#ifdef TS_BENCH_SIM
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PUBKEY | SIM (knob = temperature, toggle) | "
                 "HANG (test the watchdog) | PROVISION | FORGET");
#else
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PUBKEY | PROVISION | FORGET");
#endif
}

void printStatus() {
  Serial.print("TemperaSure "); Serial.print(DEVICE_ID);
  Serial.print("  team "); Serial.print(TEAM_ID);
  Serial.print("  client id "); Serial.println(clientId);
  Serial.printf("  temperature: %.1f F (%.2f C)  status: %s%s\n", cToF(lastTempC), lastTempC,
                statusName(curStatus), simMode ? "  (SIM: knob, not the sensor)" : "");
  Serial.printf("  limits: %.1f-%.1f F, warn below %.1f F or at/above %.1f F, offset %.2f C\n",
                limitLowX2 * 0.5f, limitHighX2 * 0.5f,
                cToF(lowLimitC() + WARN_LOW_MARGIN_C),
                cToF(highLimitC() - WARN_HIGH_MARGIN_C), TEMP_OFFSET_C);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  queue/dropped: "); Serial.print(queueCount); Serial.print("/"); Serial.println(dropped);
  Serial.print("  reconnects: "); Serial.println(reconnects);
  Serial.printf("  signing: %s, signed ok/failed: %lu/%lu\n",
                eccSigning ? "ATECC608A slot 0" : "off (readings go out unsigned)",
                (unsigned long)sigOk, (unsigned long)sigFail);
  Serial.printf("  last reset: %s, up %lu s, watchdog %lu s\n", resetReasonText(esp_reset_reason()),
                (unsigned long)(millis() / 1000), (unsigned long)WATCHDOG_TIMEOUT_S);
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
    enqueueReading();
    return;
  }
  if (line == "PUBKEY") {
    if (!eccSigning) { Serial.println("ERR no device key (chip missing or not provisioned)"); return; }
    printPublicKey();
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
  // Watchdog test: stop loop() on purpose. The board should reset within WATCHDOG_TIMEOUT_S and
  // print "Reset reason: task watchdog" when it starts again.
  if (line == "HANG") {
    Serial.printf("HANG: loop() stops now; the watchdog should reset the board within %lu s\n",
                  (unsigned long)WATCHDOG_TIMEOUT_S);
    for (;;) delay(1000);   // other tasks still run; only loop() stops feeding the watchdog
  }
#endif
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") {
    goOfflineCleanly();
    disableLoopWDT();        // the prompts wait for typing as long as it takes
    runProvisioning();
    Serial.println("Rebooting...");
    ESP.restart();
    return;
  }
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
  Serial.printf("Reset reason: %s\n", resetReasonText(esp_reset_reason()));
  loadLimits();
  iotInitI2C();
  iotInitSPI();
  iotInitDisplay();
  pinMode(IoTPins::POT_ADC, INPUT);
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);
  pinMode(IoTPins::BUTTON_2, INPUT_PULLUP);
  pinMode(IoTPins::LED_1, OUTPUT);
  pinMode(IoTPins::LED_2, OUTPUT);
  pinMode(IoTPins::LED_3, OUTPUT);
  pinMode(IoTPins::BUZZER, OUTPUT);
  digitalWrite(IoTPins::BUZZER, LOW);

  bmpOk = bmp.begin(IoTPins::BMP280_ADDR);
  Serial.println(bmpOk ? "BMP280 OK at 0x76" : "BMP280 not found (status will be fault)");
  initSecureElement();   // same I2C bus; keep it at the default 100 kHz for the chip's wake-up pulse

  uint64_t chip = ESP.getEfuseMac();
  char idbuf[32];
  snprintf(idbuf, sizeof idbuf, "ts-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;
  createBootId();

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
  startWatchdog();
}

void loop() {
  pollConsole();
  pollButtons();
  pollPot();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();   // EVERY pass: sends keepalive pings, reads incoming packets

  static uint32_t lastSense = millis();
  // In SIM mode check every second, so turning the knob shows up at once on the bench.
  if (!(simMode && editField != EditField::None) &&
      iotEvery(simMode ? 1000 : SENSE_PERIOD_MS, lastSense)) senseAndDecide();
  driveBuzzer(curStatus);
  maybeEnqueue();
  maybeSendQueue();

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) drawScreen();
}
