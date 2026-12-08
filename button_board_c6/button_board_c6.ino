/*
  Button board, XIAO ESP32-C6 version: XIAO ESP32-C6 + DRV2605L (haptic)
  + MAX17048 (fuel gauge, optional) + button. Uses the EXTERNAL antenna (U.FL connector).
  Same wiring and behavior as the ESP32-S3 version in /button_board.

  Wiring (same physical pins as the S3 version; both breakouts on the same I2C bus)
    XIAO D4 (GPIO22) -> SDA  (DRV2605L, MAX17048)
    XIAO D5 (GPIO23) -> SCL  (DRV2605L, MAX17048)
    XIAO 3V3        -> VIN/VCC of both
    XIAO GND        -> GND of both
    Button          -> between D1 and D0 (D0 is driven LOW as the button's ground)
    Motor           -> DRV2605L OUT+/OUT-

  Libraries: Adafruit DRV2605, Adafruit MAX1704X, ArduinoJson (v7), "WebSockets" by Markus Sattler
  Board: "XIAO_ESP32C6"  (esp32 board package 3.0.0 or newer)

  Antenna: the C6 has an RF switch. GPIO3 LOW turns the switch on; GPIO14 HIGH selects the
  external antenna (LOW = built-in ceramic). Plug the antenna in BEFORE powering the board.
  To go back to the built-in antenna, set USE_EXTERNAL_ANTENNA to false.

  Battery saving:
    - Stays connected to the server over one WebSocket. A press goes up it and the result is
      pushed back down it the moment it's ready (no repeated secure connections, no polling).
      If that connection is down, it falls back to the old HTTP request + polling.
    - CPU at 80 MHz (plenty for this board), Wi-Fi in max power-save while idle.
    - User LED blinks briefly once every 10 s while on battery.

  Haptic patterns
    Press accepted      : 1 sharp tick
    Answer              : N strong clicks (A=1 ... E=5), played twice
    Select-all answer   : 1 medium buzz, then each letter's clicks with a pause between
                          letters (e.g. A,C = 1 click ... 3 clicks), played twice
    Retake              : 2 long (750 ms) buzzes
    Busy (job running)  : 1 very long (1 s) buzz
    Error / timeout     : 4 rapid short buzzes
    Low battery         : 3 pulses (after a result, and on boot)
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_DRV2605.h>
#include <Adafruit_MAX1704X.h>
#include <ArduinoJson.h>
#include <WebSocketsClient.h>

// ------------------------------------------------------------ config
// Wi-Fi networks in priority order: the first one in range wins. Add or remove lines freely.
struct WifiNet { const char* ssid; const char* pass; };
WifiNet WIFI_NETWORKS[] = {
  {"your-ssid",         "your-password"},   // 1st choice
  {"your-phone-hotspot", "hotspot-password"}, // 2nd choice
};
const int WIFI_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
const char* SERVER      = "https://your-service.onrender.com";  // no trailing slash
const char* DEVICE_KEY  = "change-me";                          // must match server

#define BUTTON_PIN D1
#define BUTTON_GND_PIN D0         // other side of the button; held LOW so it acts as ground
#define MOTOR_IS_LRA false        // true for an LRA (linear) motor, false for ERM (coin/eccentric)
#define USE_EXTERNAL_ANTENNA true // false = built-in ceramic antenna

// XIAO ESP32-C6 antenna switch pins (named in board package 3.x; numbers as fallback)
#ifndef WIFI_ENABLE
#define WIFI_ENABLE 3
#endif
#ifndef WIFI_ANT_CONFIG
#define WIFI_ANT_CONFIG 14
#endif

const uint32_t RESULT_TIMEOUT_MS = 100000;  // a bit longer than server JOB_TIMEOUT_S
const uint32_t POLL_MS           = 500;     // only used by the HTTP fallback
const uint32_t ACCEPT_TIMEOUT_MS = 6000;    // wait this long for the server to accept a press
const uint32_t CPU_MHZ           = 80;      // lowest speed Wi-Fi supports; saves a lot of power
const uint32_t LED_BLINK_EVERY_MS = 10000;  // battery LED: one short blink this often
const uint32_t LED_BLINK_ON_MS    = 50;
const int      ANSWER_REPEATS    = 2;
const float    LOW_BATT_PCT      = 15.0;
const uint32_t BATT_PRINT_MS     = 60000;  // battery status line in the Serial Monitor
const float    CHARGE_RATE_MIN   = 0.5;    // %/hour; above +this = charging, below -this = draining

#define BATT_LED_PIN LED_BUILTIN   // XIAO ESP32-C6 user LED (GPIO15): on when LOW

// ------------------------------------------------------------ globals
Adafruit_DRV2605  drv;
Adafruit_MAX17048 gauge;
bool haveGauge = false;
bool haveHaptic = false;
WiFiClientSecure tls;          // HTTP fallback only
WebSocketsClient bws;          // the always-open connection to the server
String wsEvent;                // last event received ("accepted", "busy", "result", ...)
String wsPayload;              // its full JSON

// ------------------------------------------------------------ haptics
// Every pattern is driven directly at full strength (real-time mode),
// same as the hold-to-buzz test. Lower VIB_STRENGTH (0..0x7F) to soften everything.
const uint8_t VIB_STRENGTH = 0x7F;   // 0x7F = max

// One buzz of `onMs` at full strength.
void pulse(int onMs) {
  if (!haveHaptic) { delay(onMs); return; }
  drv.setRealtimeValue(VIB_STRENGTH);
  delay(onMs);
  drv.setRealtimeValue(0);
}

// `n` buzzes of `onMs`, with `gapMs` of stillness between them.
void pulses(int n, int onMs, int gapMs) {
  for (int i = 0; i < n; i++) {
    pulse(onMs);
    if (i < n - 1) delay(gapMs);
  }
}

// Every pattern is also printed, so the board works with nothing wired to it
void hapticAck()     { Serial.println("[haptic] tick (accepted/ready)");      pulse(80); }
void hapticRetake()  { Serial.println("[haptic] RETAKE (2 long buzzes)");     pulses(2, 750, 300); }
void hapticBusy()    { Serial.println("[haptic] BUSY (1 very long buzz)");    pulse(1000); }
void hapticError()   { Serial.println("[haptic] ERROR (4 rapid buzzes)");     pulses(4, 100, 120); }
void hapticLowBatt() { Serial.println("[haptic] LOW BATTERY (3 pulses)");     pulses(3, 250, 200); }

void hapticAnswer(int index) {                       // 1-based
  Serial.printf("[haptic] ANSWER %c (%d clicks)\n", 'A' + index - 1, index);
  delay(800);  // gap so the ack tick isn't counted as a click
  for (int r = 0; r < ANSWER_REPEATS; r++) {
    pulses(index, 150, 350);                         // one clear click per letter
    if (r < ANSWER_REPEATS - 1) delay(2000);
  }
}

// Select-all answer: 1 medium buzz (= "several letters coming"), then each letter's clicks
// with a longer pause between letters. The whole sequence plays twice.
void hapticAnswerMulti(const int* idx, int n) {
  Serial.print("[haptic] SELECT ALL:");
  for (int i = 0; i < n; i++) Serial.printf(" %c(%d)", 'A' + idx[i] - 1, idx[i]);
  Serial.println();
  delay(800);  // gap so the ack tick isn't counted
  for (int r = 0; r < ANSWER_REPEATS; r++) {
    pulse(400);                                      // intro buzz: multiple answers
    delay(800);
    for (int i = 0; i < n; i++) {
      pulses(idx[i], 150, 350);                      // clicks for this letter
      if (i < n - 1) delay(1200);                    // pause between letters
    }
    if (r < ANSWER_REPEATS - 1) delay(2500);
  }
}

// ------------------------------------------------------------ network
bool tryNetwork(const WifiNet& n, uint32_t timeoutMs) {
  Serial.printf("Wi-Fi: trying \"%s\"...\n", n.ssid);
  WiFi.disconnect();
  WiFi.begin(n.ssid, n.pass);
  uint32_t t = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t < timeoutMs) delay(100);
  if (WiFi.status() != WL_CONNECTED) return false;
  Serial.printf("Wi-Fi: connected to \"%s\", IP %s\n", n.ssid, WiFi.localIP().toString().c_str());
  return true;
}

// Connects to the highest-priority network that's in range.
bool ensureWifi(uint32_t timeoutMs = 10000) {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.disconnect();
  int found = WiFi.scanNetworks();
  bool visible[WIFI_COUNT] = {};
  for (int j = 0; j < found; j++)
    for (int i = 0; i < WIFI_COUNT; i++)
      if (WiFi.SSID(j) == WIFI_NETWORKS[i].ssid) visible[i] = true;
  WiFi.scanDelete();

  for (int i = 0; i < WIFI_COUNT; i++)             // in range, in priority order
    if (visible[i] && tryNetwork(WIFI_NETWORKS[i], timeoutMs)) return true;
  for (int i = 0; i < WIFI_COUNT; i++)             // hidden networks don't show in scans
    if (!visible[i] && tryNetwork(WIFI_NETWORKS[i], timeoutMs)) return true;
  Serial.println("Wi-Fi: no listed network could be joined");
  return false;
}

int httpRequest(const char* method, const String& path, const String& body, String& out) {
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(tls, String(SERVER) + path)) return -1;
  http.addHeader("X-Device-Key", DEVICE_KEY);
  int code;
  if (body.length()) {
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(method, body);
  } else {
    code = http.sendRequest(method);
  }
  out = code > 0 ? http.getString() : "";
  http.end();
  return code;
}

// ------------------------------------------------------------ server connection
void onWsEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      Serial.println("connected to server");
      break;
    case WStype_DISCONNECTED:
      Serial.println("server connection lost, reconnecting...");
      break;
    case WStype_TEXT: {
      JsonDocument d;
      if (deserializeJson(d, payload, length)) break;
      wsPayload = String((const char*)payload, length);
      wsEvent = String((const char*)(d["event"] | ""));
      break;
    }
    default:
      break;
  }
}

// Waits (while servicing the connection) for event a, b or c (b/c may be nullptr). "" on timeout.
String waitForEvent(const char* a, const char* b, const char* c, uint32_t timeoutMs) {
  uint32_t t = millis();
  while (millis() - t < timeoutMs) {
    bws.loop();
    if (wsEvent.length()) {
      if (wsEvent == a || (b && wsEvent == b) || (c && wsEvent == c)) return wsEvent;
      wsEvent = "";               // something else; ignore it
    }
    if (!bws.isConnected()) return "";
    delay(5);
  }
  return "";
}

// ------------------------------------------------------------ main action
void playResult(JsonDocument& d) {
  const char* outcome = d["outcome"] | "error";
  int index = d["index"] | 0;
  JsonArray list = d["indices"].as<JsonArray>();
  int idx[8], n = 0;
  for (JsonVariant v : list) if (n < 8) { int x = v | 0; if (x >= 1) idx[n++] = x; }

  if (strcmp(outcome, "answer") == 0 && n > 1)      hapticAnswerMulti(idx, n);   // select-all
  else if (strcmp(outcome, "answer") == 0 && index >= 1) hapticAnswer(index);
  else if (strcmp(outcome, "retake") == 0)          hapticRetake();
  else                                              hapticError();
  if (haveGauge && gauge.cellPercent() < LOW_BATT_PCT) { delay(1000); hapticLowBatt(); }
}

// HTTP fallback: poll GET /job/<id> until done.
void pollForResult(const String& id, uint32_t start) {
  String resp;
  while (millis() - start < RESULT_TIMEOUT_MS) {
    delay(POLL_MS);
    int code = httpRequest("GET", "/job/" + id, "", resp);
    if (code == 404) { hapticError(); return; }   // job expired / vanished
    if (code != 200) continue;                    // transient network error: keep polling
    JsonDocument d;
    if (deserializeJson(d, resp)) continue;
    if (strcmp(d["status"] | "", "done") != 0) continue;
    Serial.printf("result: %s\n", resp.c_str());
    playResult(d);
    return;
  }
  hapticError();  // local timeout
}

// Old path, used only when the WebSocket is down.
void handlePressHttp(const String& body) {
  Serial.println("(using HTTP fallback)");
  String resp;
  int code = httpRequest("POST", "/button", body, resp);
  Serial.printf("POST /button -> %d %s\n", code, resp.c_str());
  if (code == 409) { hapticBusy(); return; }
  if (code != 200) { hapticError(); return; }
  JsonDocument doc;
  if (deserializeJson(doc, resp)) { hapticError(); return; }
  String id = doc["job_id"] | "";
  if (!id.length()) { hapticError(); return; }
  hapticAck();
  pollForResult(id, millis());
}

void handlePress() {
  digitalWrite(BATT_LED_PIN, HIGH);   // LED off during a press
  if (!ensureWifi()) { hapticError(); return; }
  WiFi.setSleep(WIFI_PS_MIN_MODEM);    // quicker radio while waiting for the answer

  float pct = haveGauge ? gauge.cellPercent() : -1;
  String body = "{\"event\":\"press\",\"battery_pct\":" + String(pct, 1) + "}";

  if (!bws.isConnected()) {
    handlePressHttp(body);
  } else {
    uint32_t start = millis();
    wsEvent = "";
    bws.sendTXT(body);
    String ev = waitForEvent("accepted", "busy", "camera_offline", ACCEPT_TIMEOUT_MS);
    Serial.printf("press -> %s (%lu ms)\n", ev.length() ? ev.c_str() : "no reply",
                  (unsigned long)(millis() - start));

    if (ev == "busy") {
      hapticBusy();
    } else if (ev == "camera_offline") {
      Serial.println("camera board is not connected to the server");
      hapticError();
    } else if (ev != "accepted") {
      hapticError();
    } else {
      JsonDocument acc;
      deserializeJson(acc, wsPayload);
      String id = acc["job_id"] | "";
      wsEvent = "";
      hapticAck();
      String r = waitForEvent("result", nullptr, nullptr, RESULT_TIMEOUT_MS - (millis() - start));
      if (r == "result") {
        Serial.printf("result: %s (%lu ms after press)\n", wsPayload.c_str(),
                      (unsigned long)(millis() - start));
        JsonDocument d;
        deserializeJson(d, wsPayload);
        playResult(d);
      } else if (!bws.isConnected() && id.length()) {
        Serial.println("connection dropped while waiting; checking over HTTP");
        pollForResult(id, start);
      } else {
        hapticError();  // timed out
      }
    }
    wsEvent = "";
  }
  WiFi.setSleep(WIFI_PS_MAX_MODEM);    // back to deepest Wi-Fi power save
}

// ------------------------------------------------------------ battery status
// The MAX17048 reports how fast the charge % is changing. Rising = charging.
// It needs ~1 minute after power-up (or after plugging/unplugging USB) to settle.
const char* chargeState(float pct, float rate) {
  if (rate > CHARGE_RATE_MIN)  return "CHARGING";
  if (pct >= 99.0 && rate > -CHARGE_RATE_MIN) return "FULL / on USB";
  if (rate < -CHARGE_RATE_MIN) return "on battery (draining)";
  return "idle (settling)";
}

// Without a fuel gauge, the XIAO can only tell whether a USB host is connected.
// (It can't see the charger chip, so "on USB" means charging OR already full.)
bool usbPlugged() {
#if ARDUINO_USB_MODE
  return Serial.isPlugged();   // USB-Serial-JTAG: true when a USB host is attached
#else
  return (bool)Serial;         // TinyUSB CDC: true when the Serial Monitor is open
#endif
}

// User LED: one short blink every LED_BLINK_EVERY_MS while on battery (no USB host),
// off on USB.
void updateBatteryLed() {
  static uint32_t lastBlink = 0;
  static bool on = false;
  if (usbPlugged()) {
    if (on) { digitalWrite(BATT_LED_PIN, HIGH); on = false; }
    return;
  }
  if (on && millis() - lastBlink >= LED_BLINK_ON_MS) {
    digitalWrite(BATT_LED_PIN, HIGH);   // off
    on = false;
  } else if (!on && millis() - lastBlink >= LED_BLINK_EVERY_MS) {
    digitalWrite(BATT_LED_PIN, LOW);    // on
    on = true;
    lastBlink = millis();
  }
}

void printUsbPower() {
  Serial.printf("power: %s\n", usbPlugged() ? "on USB (charging or full)" : "on battery");
}

void printBattery() {
  if (!haveGauge) { printUsbPower(); return; }
  float pct = gauge.cellPercent(), v = gauge.cellVoltage(), rate = gauge.chargeRate();
  Serial.printf("battery: %.1f%%, %.2f V, %+.1f %%/hr -> %s\n", pct, v, rate, chargeState(pct, rate));
}

// Prints a line when the state changes, plus a regular line every BATT_PRINT_MS.
void checkBattery() {
  static uint32_t lastCheck = 0, lastPrint = 0;
  static String lastState = "";
  if (lastCheck && millis() - lastCheck < (haveGauge ? 5000 : 1000)) return;
  lastCheck = millis();

  if (!haveGauge) {                       // no gauge: report USB plug / unplug
    static int lastUsb = -1;
    int usb = usbPlugged();
    if (usb != lastUsb) { lastUsb = usb; printUsbPower(); }
    return;
  }
  String st = chargeState(gauge.cellPercent(), gauge.chargeRate());
  if (st != lastState || millis() - lastPrint >= BATT_PRINT_MS) {
    lastState = st;
    lastPrint = millis();
    printBattery();
  }
}

// ------------------------------------------------------------ setup / loop
// Selects the antenna. Must run before Wi-Fi starts.
void setupAntenna() {
  pinMode(WIFI_ENABLE, OUTPUT);
  digitalWrite(WIFI_ENABLE, LOW);        // turn on the RF switch control
  delay(100);
  pinMode(WIFI_ANT_CONFIG, OUTPUT);
  digitalWrite(WIFI_ANT_CONFIG, USE_EXTERNAL_ANTENNA ? HIGH : LOW);
}

void setup() {
  Serial.begin(115200);
  setupAntenna();
  Serial.printf("antenna: %s\n", USE_EXTERNAL_ANTENNA ? "EXTERNAL (U.FL)" : "built-in");
  pinMode(BUTTON_GND_PIN, OUTPUT);
  digitalWrite(BUTTON_GND_PIN, LOW);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(BATT_LED_PIN, OUTPUT);
  digitalWrite(BATT_LED_PIN, HIGH);   // off until the first check
  Wire.begin();  // XIAO default SDA=D4, SCL=D5

  haveHaptic = drv.begin();
  if (haveHaptic) {
    if (MOTOR_IS_LRA) { drv.useLRA(); drv.selectLibrary(6); }
    else              { drv.useERM(); drv.selectLibrary(1); }
    drv.setMode(DRV2605_MODE_REALTIME);   // direct strength control, used by pulse()
    drv.setRealtimeValue(0);              // motor off
  } else {
    Serial.println("DRV2605L not found");
  }

  haveGauge = gauge.begin();
  if (!haveGauge) Serial.println("MAX17048 not found");

  setCpuFrequencyMhz(CPU_MHZ);   // this board does very little computing
  tls.setInsecure();  // proof of concept: skips certificate check (see README)
  WiFi.mode(WIFI_STA);
  ensureWifi(15000);
  WiFi.setSleep(WIFI_PS_MAX_MODEM);   // deepest Wi-Fi power save while idle
  Serial.printf("WiFi %s, CPU %lu MHz, battery %.1f%%\n",
                WiFi.status() == WL_CONNECTED ? "up" : "DOWN",
                (unsigned long)getCpuFrequencyMhz(),
                haveGauge ? gauge.cellPercent() : -1.0f);

  // Always-open connection to the server (results are pushed down it)
  String host = String(SERVER);
  host.replace("https://", "");
  host.replace("/", "");
  bws.beginSSL(host.c_str(), 443, "/button/ws");   // proof of concept: no certificate check
  bws.setExtraHeaders((String("X-Device-Key: ") + DEVICE_KEY).c_str());
  bws.onEvent(onWsEvent);
  bws.setReconnectInterval(3000);
  bws.enableHeartbeat(20000, 5000, 2);   // ping every 20 s; reconnect if 2 pongs are missed

  if (haveGauge && gauge.cellPercent() < LOW_BATT_PCT) hapticLowBatt();
  else hapticAck();  // "ready"
  Serial.println("Ready. Press the button, or type B + Enter here to simulate a press.");
  Serial.println("Type S for battery / power status.");
}

void loop() {
  static int last = HIGH;
  static uint32_t lastChange = 0, lastWifiTry = 0;

  // Reconnect Wi-Fi if it dropped (at most every 5 s, so a dead network doesn't hog the board)
  if (WiFi.status() != WL_CONNECTED && millis() - lastWifiTry > 5000) {
    lastWifiTry = millis();
    if (ensureWifi()) WiFi.setSleep(WIFI_PS_MAX_MODEM);
  }
  bws.loop();

  int s = digitalRead(BUTTON_PIN);
  if (s != last && millis() - lastChange > 50) {   // 50 ms debounce
    lastChange = millis();
    last = s;
    if (s == LOW) handlePress();  // blocks until result: presses meanwhile are ignored
  }

  // Simulated press: type B (or b) in the Serial Monitor and hit Enter
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'B' || c == 'b') {
      Serial.println("--- simulated button press ---");
      handlePress();
      while (Serial.available()) Serial.read();  // ignore anything typed while busy
    } else if (c == 'S' || c == 's') {
      printBattery();
    }
  }
  checkBattery();
  updateBatteryLed();
  delay(10);   // let the CPU idle between checks
}
