#include <Arduino.h>
#include <Wire.h>
#include <HX711.h>
#include <LiquidCrystal_I2C.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>
#include <stdlib.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

// ================= SETTINGS =================
// Board package: esp32 by Espressif Systems >= 3.3.12.
// Libraries: HX711 (Bogdan Necula), LiquidCrystal I2C, ArduinoJson 7.
// Use only inert test weights; this is NOT a certified LPG detector.
const bool ENABLE_FIREBASE = true;
const bool ENABLE_TELEGRAM = true;
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* FIREBASE_API_KEY = "YOUR_FIREBASE_WEB_API_KEY";
const char* FIREBASE_DB_URL = "https://YOUR_PROJECT-default-rtdb.firebaseio.com";
const char* FIREBASE_EMAIL = "YOUR_DEVICE_EMAIL";
const char* FIREBASE_PASSWORD = "YOUR_DEVICE_PASSWORD";
const char* TELEGRAM_BOT_TOKEN = "YOUR_BOT_TOKEN";
const char* TELEGRAM_CHAT_ID = "YOUR_CHAT_ID";
const char* DEVICE_ID = "lpg01";

// DEMONSTRATION cylinder: adjust to your inert test setup.
const float EMPTY_CYLINDER_KG = 2.0f;
const float FULL_GAS_KG = 5.0f;
const float MAX_WEIGHT_KG = 20.0f;
const float LOW_GAS_PERCENT = 20.0f;
const float CRITICAL_GAS_PERCENT = 10.0f;
// Prototype ADC threshold, NOT ppm or a validated safety limit.
const int MQ2_HIGH_ADC = 2200;
const int MQ2_CLEAR_ADC = 2000;
// This is a startup delay only, not the manufacturer's initial conditioning.
const uint32_t MQ2_STARTUP_MS = 120000;
const bool PASSIVE_BUZZER = false;  // true if your buzzer needs a tone

constexpr int HX_DT = 32, HX_SCK = 33;
constexpr int LCD_SDA = 21, LCD_SCL = 22;
constexpr int MQ2_PIN = 34, BUZZER_PIN = 25;
constexpr uint32_t SAMPLE_MS = 1000;
constexpr uint32_t LIVE_MS = 10000, HISTORY_MS = 60000;
constexpr uint32_t RETRY_MS = 15000;

HX711 scale;
Preferences prefs;
LiquidCrystal_I2C lcd27(0x27, 16, 2), lcd3F(0x3F, 16, 2);
LiquidCrystal_I2C* lcd = nullptr;

struct Reading {
  uint32_t seq, uptime;
  uint32_t sampledEpoch;
  long raw;
  float weight, remaining, consumed, percent;
  int mq;
  bool hxReady, calibrated, weightValid, cylinder, mqReady, gasWarning, testGas;
};
enum EventType : uint8_t { GAS_HIGH, REFILL_LOW, REFILL_CRITICAL, TEST_GAS };
struct Event {
  uint32_t id;
  EventType type;
  Reading reading;
};
// Explicit declarations for Arduino's sketch preprocessor.
const char* eventName(EventType type);
const char* readingStatus(const Reading& s);
void publishEvent(EventType type, const Reading& s);
void fillReading(JsonObject obj, const Reading& s);
bool sendReading(const Reading& s, bool keepHistory);
bool saveEvent(const Event& e);
bool telegramSend(const Event& e);

QueueHandle_t latestQueue = nullptr, firebaseEvents = nullptr, telegramEvents = nullptr;
Reading current{};
uint32_t bootId = 0, eventSeq = 0, startedAt = 0, lastSample = 0;
long zeroOffset = 0;
float factor = 1.0f;
bool calibrated = false, tareDone = false, prefsReady = false;
bool lowLatched = false, criticalLatched = false;
bool gasLatched = false, testGas = false, beepTest = false;
uint8_t gasHighCount = 0, gasClearCount = 0;
uint32_t testStarted = 0, beepStarted = 0;
bool buzzerOn = false;
String inputLine;

bool elapsed(uint32_t now, uint32_t start, uint32_t interval) {
  return (uint32_t)(now - start) >= interval;
}

const char* eventName(EventType type) {
  switch (type) {
    case GAS_HIGH: return "HIGH GAS RESPONSE";
    case REFILL_LOW: return "REFILL REQUIRED";
    case REFILL_CRITICAL: return "REFILL URGENT";
    default: return "DEMO GAS WARNING";
  }
}

const char* readingStatus(const Reading& s) {
  if (s.gasWarning) return "GAS WARNING";
  if (s.testGas) return "DEMO GAS WARN";
  if (!s.hxReady) return "HX711 ERROR";
  if (!s.calibrated) return "CALIBRATE";
  if (!s.weightValid) return "WEIGHT ERROR";
  if (s.cylinder && s.percent <= CRITICAL_GAS_PERCENT) return "REFILL URGENT";
  if (s.cylinder && s.percent <= LOW_GAS_PERCENT) return "LOW GAS";
  if (!s.mqReady) return "MQ2 WARMUP";
  if (!s.cylinder) return "NO CYLINDER";
  return "MONITORING";
}

// ================= LCD AND BUZZER =================
bool i2cFound(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}
void lcdLine(uint8_t row, String value) {
  if (!lcd) return;
  while (value.length() < 16) value += ' ';
  lcd->setCursor(0, row);
  lcd->print(value.substring(0, 16));
}
void initLCD() {
  Wire.begin(LCD_SDA, LCD_SCL);
  Wire.setClock(100000);
  if (i2cFound(0x27)) { lcd = &lcd27; Serial.println("LCD FOUND 0x27"); }
  else if (i2cFound(0x3F)) { lcd = &lcd3F; Serial.println("LCD FOUND 0x3F"); }
  else { Serial.println("LCD NOT DETECTED"); return; }
  lcd->init();
  lcd->backlight();
  lcdLine(0, "SMART LPG SYSTEM");
  lcdLine(1, "Starting...");
}
void setBuzzer(bool on) {
  if (on == buzzerOn) return;
  buzzerOn = on;
  if (PASSIVE_BUZZER) {
    if (on) tone(BUZZER_PIN, 2000); else noTone(BUZZER_PIN);
  } else digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
}
void updateBuzzer() {
  uint32_t now = millis();
  if (beepTest && elapsed(now, beepStarted, 1000)) beepTest = false;
  if (gasLatched || testGas || beepTest) { setBuzzer(true); return; }
  if (current.weightValid && current.cylinder) {
    if (current.percent <= CRITICAL_GAS_PERCENT) { setBuzzer(now % 1000 < 500); return; }
    if (current.percent <= LOW_GAS_PERCENT) { setBuzzer(now % 3000 < 300); return; }
  }
  setBuzzer(false);
}
void updateLCD() {
  const Reading& s = current;
  if (s.gasWarning || s.testGas) {
    lcdLine(0, readingStatus(s));
    lcdLine(1, "MQ2:" + String(s.mq) + (s.testGas ? " TEST" : " HIGH"));
  } else if (!s.weightValid) {
    lcdLine(0, readingStatus(s));
    lcdLine(1, "MQ2:" + String(s.mq) + (s.mqReady ? " RAW" : " WARM"));
  } else if (!s.cylinder) {
    lcdLine(0, "Weight:" + String(s.weight, 2) + "kg");
    lcdLine(1, s.mqReady ? "NO CYLINDER" : "MQ2 WARMUP");
  } else {
    // Every three seconds, rotate the readout. Warnings stay visible.
    switch ((millis() / 3000) % 3) {
      case 0: lcdLine(0, "W:" + String(s.weight, 2) + "kg G:" + String(s.remaining, 1)); break;
      case 1: lcdLine(0, "Level:" + String(s.percent, 1) + "%"); break;
      default: lcdLine(0, "Used:" + String(s.consumed, 2) + "kg"); break;
    }
    lcdLine(1, readingStatus(s));
  }
}

// ================= SENSOR AND CALIBRATION =================
// Short timeouts prevent a disconnected HX711 from hanging the main loop.
bool readRaw(long& result, int samples) {
  int64_t sum = 0;
  for (int i = 0; i < samples; ++i) {
    if (!scale.wait_ready_timeout(250)) return false;
    long r = scale.read();
    if (r >= 8388607L || r <= -8388608L) return false;
    sum += r;
    // Keep the active buzzer pattern running even while averaging.
    updateBuzzer();
  }
  result = (long)(sum / samples);
  return true;
}

void publishEvent(EventType type, const Reading& s) {
  Event e{};
  e.id = ++eventSeq; e.type = type; e.reading = s;
  Serial.printf("EVENT: %s\n", eventName(type));
  if (firebaseEvents && xQueueSend(firebaseEvents, &e, 0) != pdTRUE) Serial.println("Firebase event queue full");
  if (telegramEvents && xQueueSend(telegramEvents, &e, 0) != pdTRUE) Serial.println("Telegram event queue full");
}

void sampleSensors() {
  Reading s{};
  s.seq = current.seq + 1;
  s.uptime = millis();
  time_t t = time(nullptr);
  s.sampledEpoch = t > 1700000000 ? (uint32_t)t : 0;
  s.calibrated = calibrated;
  // MQ2 is sampled regardless of HX711/calibration status.
  uint32_t sum = 0;
  for (int i = 0; i < 10; ++i) { sum += analogRead(MQ2_PIN); delay(2); }
  s.mq = sum / 10;
  s.mqReady = elapsed(millis(), startedAt, MQ2_STARTUP_MS);
  bool gasBefore = gasLatched;
  if (s.mqReady) {
    if (s.mq >= MQ2_HIGH_ADC) {
      if (gasHighCount < 3) ++gasHighCount;
      gasClearCount = 0;
      if (gasHighCount >= 3) gasLatched = true;
    } else if (s.mq <= MQ2_CLEAR_ADC) {
      if (gasClearCount < 3) ++gasClearCount;
      gasHighCount = 0;
      if (gasClearCount >= 3) gasLatched = false;
    } else { gasHighCount = 0; gasClearCount = 0; }
  }
  s.gasWarning = gasLatched;
  bool oldTest = current.testGas;
  if (testGas && elapsed(millis(), testStarted, 10000)) testGas = false;
  s.testGas = testGas;
  // Sound an MQ2 warning before attempting any load-cell reading.
  updateBuzzer();
  s.hxReady = readRaw(s.raw, 3);
  if (s.hxReady && calibrated && isfinite(factor) && fabsf(factor) > 0.001f) {
    float w = ((float)s.raw - (float)zeroOffset) / factor;
    if (isfinite(w) && w >= -0.2f && w <= MAX_WEIGHT_KG) {
      s.weightValid = true;
      s.weight = w < 0.03f ? 0.0f : w;
      s.cylinder = s.weight >= EMPTY_CYLINDER_KG - 0.1f;
      if (s.cylinder) {
        s.remaining = constrain(s.weight - EMPTY_CYLINDER_KG, 0.0f, FULL_GAS_KG);
        s.percent = 100.0f * s.remaining / FULL_GAS_KG;
        s.consumed = FULL_GAS_KG - s.remaining;
      }
    }
  }
  current = s;
  updateBuzzer();
  if (s.gasWarning && !gasBefore) publishEvent(GAS_HIGH, s);
  if (s.testGas && !oldTest) publishEvent(TEST_GAS, s);
  // Do not create refill alarms on uncalibrated weight or absent cylinder.
  if (s.weightValid && s.cylinder) {
    if (s.percent > 25) lowLatched = false;
    if (s.percent > 15) criticalLatched = false;
    if (s.percent <= CRITICAL_GAS_PERCENT && !criticalLatched) {
      criticalLatched = true; lowLatched = true;
      publishEvent(REFILL_CRITICAL, s);
    } else if (s.percent <= LOW_GAS_PERCENT && !lowLatched) {
      lowLatched = true;
      publishEvent(REFILL_LOW, s);
    }
  }
  if (latestQueue) xQueueOverwrite(latestQueue, &current);
  updateLCD();
  Serial.println("------------------------------");
  Serial.printf("HX711: %s | Raw: %ld\n", s.hxReady ? "CONNECTED" : "ERROR", s.raw);
  if (s.weightValid) {
    Serial.printf("Weight: %.3f kg\n", s.weight);
    if (s.cylinder) Serial.printf("Remaining: %.3f kg | Level: %.1f %% | Used: %.3f kg\n", s.remaining, s.percent, s.consumed);
  } else Serial.println("Weight: NOT AVAILABLE");
  Serial.printf("MQ2 ADC: %d | %s\n", s.mq, s.mqReady ? (s.gasWarning ? "HIGH RESPONSE" : "BELOW THRESHOLD") : "WARMING UP");
  Serial.printf("Status: %s | Buzzer: %s\n", readingStatus(s), buzzerOn ? "ON" : "OFF");
}

void handleCommand(String cmd) {
  cmd.trim();
  if (cmd == "" ) return;
  if (cmd == "help") { Serial.println("tare | cal 1.0 | raw | buzzer | testgas | help"); return; }
  if (cmd == "buzzer") { beepTest = true; beepStarted = millis(); return; }
  if (cmd == "testgas") {
    if (!testGas) { testGas = true; testStarted = millis(); Serial.println("Simulated gas warning for 10 seconds"); }
    return;
  }
  if (cmd == "raw") { Serial.printf("Last HX711 RAW: %ld | %s\n", current.raw, current.hxReady ? "READY" : "ERROR"); return; }
  if (cmd == "tare") {
    long r;
    if (!readRaw(r, 10)) { Serial.println("TARE FAILED: check HX711"); return; }
    zeroOffset = r; tareDone = true; calibrated = false; current.weightValid = false;
    if (prefsReady) { prefs.putBool("valid", false); prefs.putLong("offset", zeroOffset); prefs.putBool("tareDone", true); }
    Serial.printf("TARE SUCCESS | Offset: %ld\nPlace known weight, e.g. cal 1.0\n", zeroOffset);
    return;
  }
  if (cmd.startsWith("cal ")) {
    if (!tareDone) { Serial.println("Enter tare first"); return; }
    String argument = cmd.substring(4); argument.trim();
    char* end = nullptr;
    float known = strtof(argument.c_str(), &end);
    if (!end || *end != '\0' || !isfinite(known) || known <= 0 || known > MAX_WEIGHT_KG) { Serial.println("Invalid known weight"); return; }
    long r;
    if (!readRaw(r, 10)) { Serial.println("CAL FAILED: check HX711"); return; }
    float diff = (float)r - (float)zeroOffset;
    if (fabsf(diff) < 100) { Serial.println("CAL FAILED: raw value not changing enough"); return; }
    factor = diff / known; calibrated = true;
    if (prefsReady) { prefs.putBool("valid", false); prefs.putFloat("factor", factor); prefs.putBool("valid", true); }
    lowLatched = false; criticalLatched = false;
    Serial.printf("CALIBRATION SUCCESS | Factor: %.4f\n", factor);
    if (!prefsReady) Serial.println("WARNING: calibration not saved to flash");
    return;
  }
  Serial.println("Unknown command. Enter help");
}
void readSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (inputLine.length()) { handleCommand(inputLine); inputLine = ""; } }
    else if (inputLine.length() < 80) inputLine += c;
  }
}

// ================= CLOUD TASK (independent of sensors) =================
String idToken, firebaseUid;
uint32_t tokenAt = 0;

int httpsJson(const String& url, const char* method, const String& payload, String& response) {
  if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) return -1;
  WiFiClientSecure client;
  // Verified TLS. Never use setInsecure() for real credentials.
  client.useBuiltinCACertBundle();
  client.setHandshakeTimeout(8);
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  if (!http.begin(client, url)) return -2;
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, payload);
  response = code > 0 ? http.getString() : "";
  http.end();
  return code;
}

bool firebaseLogin() {
  JsonDocument body;
  body["email"] = FIREBASE_EMAIL;
  body["password"] = FIREBASE_PASSWORD;
  body["returnSecureToken"] = true;
  String payload, response;
  serializeJson(body, payload);
  int code = httpsJson(String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FIREBASE_API_KEY,
                       "POST", payload, response);
  Serial.printf("Firebase Auth HTTP: %d\n", code);
  if (code != 200) return false;
  JsonDocument result;
  if (deserializeJson(result, response)) return false;
  const char* token = result["idToken"] | "";
  const char* uid = result["localId"] | "";
  if (!*token || !*uid) return false;
  idToken = token; firebaseUid = uid; tokenAt = millis();
  Serial.println("Firebase authenticated");
  return true;
}

String firebaseBase() {
  String base = FIREBASE_DB_URL;
  while (base.endsWith("/")) base.remove(base.length() - 1);
  return base + "/devices/" + firebaseUid + "/" + DEVICE_ID;
}
String recordKey(uint32_t id) {
  char key[32];
  snprintf(key, sizeof(key), "%08lX-%lu", (unsigned long)bootId, (unsigned long)id);
  return String(key);
}

void fillReading(JsonObject obj, const Reading& s) {
  obj["boot_id"] = recordKey(0);
  obj["sequence"] = s.seq;
  obj["uptime_ms"] = s.uptime;
  if (s.sampledEpoch) obj["sampled_epoch_s"] = s.sampledEpoch;
  obj["uploaded_at"][".sv"] = "timestamp";
  obj["hx711_ready"] = s.hxReady;
  if (s.hxReady) obj["hx711_raw"] = s.raw;
  obj["calibrated"] = s.calibrated;
  obj["weight_valid"] = s.weightValid;
  obj["cylinder_present"] = s.cylinder;
  if (s.weightValid) obj["weight_kg"] = s.weight;
  if (s.weightValid && s.cylinder) {
    obj["remaining_gas_kg"] = s.remaining;
    obj["consumed_gas_kg"] = s.consumed;
    obj["gas_percentage"] = s.percent;
  }
  obj["mq2_adc"] = s.mq;
  obj["mq2_ready"] = s.mqReady;
  obj["gas_warning"] = s.gasWarning;
  obj["demo_test"] = s.testGas;
  obj["low_gas"] = s.weightValid && s.cylinder && s.percent <= LOW_GAS_PERCENT;
  obj["refill_urgent"] = s.weightValid && s.cylinder && s.percent <= CRITICAL_GAS_PERCENT;
  obj["status"] = readingStatus(s);
}

bool firebaseWrite(const String& path, const char* method, JsonDocument& data, const char* label) {
  if (!idToken.length()) return false;
  String payload, response;
  serializeJson(data, payload);
  int code = httpsJson(firebaseBase() + path + ".json?auth=" + idToken + "&print=silent", method, payload, response);
  Serial.printf("Firebase %s HTTP: %d\n", label, code);
  if (code == 401) idToken = ""; // retry authentication, check rules if repeated
  return code == 200 || code == 204;
}

bool sendReading(const Reading& s, bool keepHistory) {
  JsonDocument patch;
  fillReading(patch["latest"].to<JsonObject>(), s);
  if (keepHistory) {
    String key = String("history/") + recordKey(s.seq);
    fillReading(patch[key].to<JsonObject>(), s);
  }
  return firebaseWrite("", "PATCH", patch, "READING");
}

bool saveEvent(const Event& e) {
  JsonDocument doc;
  JsonObject obj = doc.to<JsonObject>();
  fillReading(obj, e.reading);
  obj["event"] = eventName(e.type);
  obj["simulated_event"] = e.type == TEST_GAS;
  return firebaseWrite(String("/events/") + recordKey(e.id), "PUT", doc, "EVENT");
}

bool telegramSend(const Event& e) {
  String text = String("Smart LPG Monitor: ") + eventName(e.type);
  if (e.type == TEST_GAS) text += "\nThis is a simulated classroom test, not a gas leak.";
  else if (e.type == GAS_HIGH) text += "\nHigh MQ2 response; not a certified gas measurement.";
  else text += "\nRefill reminder (no supplier booking made).";
  text += "\nMQ2 raw ADC: " + String(e.reading.mq);
  if (e.reading.weightValid && e.reading.cylinder) {
    text += "\nRemaining: " + String(e.reading.remaining, 2) + " kg";
    text += "\nLevel: " + String(e.reading.percent, 1) + "%";
  } else text += "\nGas weight unavailable.";
  JsonDocument body;
  body["chat_id"] = TELEGRAM_CHAT_ID;
  body["text"] = text;
  String payload, response;
  serializeJson(body, payload);
  int code = httpsJson(String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/sendMessage", "POST", payload, response);
  Serial.printf("Telegram HTTP: %d\n", code);
  if (code != 200) return false;
  JsonDocument result;
  return !deserializeJson(result, response) && (result["ok"] | false);
}

void cloudTask(void* parameter) {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  uint32_t wifiAt = millis(), authAt = 0, liveAt = 0, historyAt = 0, fbEventAt = 0, tgEventAt = 0;
  bool authAttempted = false, sentLive = false, storedHistory = false, fbAttempted = false, tgAttempted = false;
  bool onlineBefore = false;
  for (;;) {
    uint32_t now = millis();
    bool online = WiFi.status() == WL_CONNECTED;
    if (!online) {
      if (onlineBefore) Serial.println("WiFi disconnected; local monitoring continues");
      onlineBefore = false;
      if (elapsed(now, wifiAt, RETRY_MS)) { wifiAt = now; WiFi.reconnect(); }
    } else {
      if (!onlineBefore) {
        Serial.print("WiFi connected: "); Serial.println(WiFi.localIP());
        onlineBefore = true;
      }
      if (time(nullptr) > 1700000000) {
        // Process Telegram before Firebase so a login failure does not block it.
        Event e;
        if (telegramEvents && (!tgAttempted || elapsed(now, tgEventAt, RETRY_MS)) && xQueuePeek(telegramEvents, &e, 0) == pdTRUE) {
          tgAttempted = true; tgEventAt = now;
          if (telegramSend(e)) { xQueueReceive(telegramEvents, &e, 0); tgAttempted = false; }
        }
        now = millis();
        if (ENABLE_FIREBASE && (!idToken.length() || elapsed(now, tokenAt, 3000000UL)) &&
            (!authAttempted || elapsed(now, authAt, 30000))) {
          authAttempted = true; authAt = now;
          if (elapsed(now, tokenAt, 3000000UL)) idToken = "";
          firebaseLogin();
        }
        if (ENABLE_FIREBASE && idToken.length()) {
          now = millis();
          if (firebaseEvents && (!fbAttempted || elapsed(now, fbEventAt, RETRY_MS)) && xQueuePeek(firebaseEvents, &e, 0) == pdTRUE) {
            fbAttempted = true; fbEventAt = now;
            if (saveEvent(e)) { xQueueReceive(firebaseEvents, &e, 0); fbAttempted = false; }
          }
          now = millis();
          Reading s;
          if (idToken.length() && latestQueue && (!sentLive || elapsed(now, liveAt, LIVE_MS)) &&
              xQueuePeek(latestQueue, &s, 0) == pdTRUE) {
            // Also rate-limit failed attempts; only advance history on success.
            sentLive = true; liveAt = now;
            bool keep = !storedHistory || elapsed(now, historyAt, HISTORY_MS);
            if (sendReading(s, keep) && keep) { storedHistory = true; historyAt = millis(); }
          }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

// ================= SETUP AND LOOP =================
void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  pinMode(MQ2_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(MQ2_PIN, ADC_11db);
  startedAt = millis();
  bootId = esp_random();
  scale.begin(HX_DT, HX_SCK);
  initLCD();
  prefsReady = prefs.begin("lpg-scale", false);
  if (prefsReady) {
    zeroOffset = prefs.getLong("offset", 0);
    factor = prefs.getFloat("factor", 1.0f);
    calibrated = prefs.getBool("valid", false) && isfinite(factor) && fabsf(factor) > 0.001f;
    tareDone = prefs.getBool("tareDone", calibrated);
  }
  if (ENABLE_FIREBASE || ENABLE_TELEGRAM) {
    latestQueue = xQueueCreate(1, sizeof(Reading));
    if (ENABLE_FIREBASE) firebaseEvents = xQueueCreate(16, sizeof(Event));
    if (ENABLE_TELEGRAM) telegramEvents = xQueueCreate(16, sizeof(Event));
    if (!latestQueue || (ENABLE_FIREBASE && !firebaseEvents) || (ENABLE_TELEGRAM && !telegramEvents)) {
      Serial.println("WARNING: cloud queue allocation failed");
    } else if (xTaskCreate(cloudTask, "LPGCloud", 16384, nullptr, 1, nullptr) != pdPASS) {
      Serial.println("WARNING: cloud task could not start");
    }
  }
  Serial.println("SMART LPG MONITOR READY");
  Serial.println(calibrated ? "Saved calibration loaded" : "Remove weights, enter tare, then place known weight and enter cal 1.0");
  Serial.println("Commands: tare | cal 1.0 | raw | buzzer | testgas | help");
  beepTest = true; beepStarted = millis();
  lastSample = millis() - SAMPLE_MS;
}
void loop() {
  readSerial();
  updateBuzzer();
  if (elapsed(millis(), lastSample, SAMPLE_MS)) {
    lastSample = millis();
    sampleSensors();
  }
  delay(10);
}
