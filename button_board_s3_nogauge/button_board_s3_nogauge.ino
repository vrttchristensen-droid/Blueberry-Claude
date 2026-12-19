/*
  Button board, NO fuel gauge version: XIAO ESP32-S3 + DRV2605L (haptic) + button
  + 0.96" SSD1306 OLED (128x64, I2C).

  Wiring (all I2C parts share the same two pins)
    XIAO D4 (GPIO5) -> SDA   (DRV2605L, OLED)
    XIAO D5 (GPIO6) -> SCL   (DRV2605L, OLED)
    XIAO 3V3        -> VIN of the DRV2605L, VCC of the OLED
    XIAO GND        -> GND of the DRV2605L, GND of the OLED
    Battery         -> XIAO BAT+ / BAT- pads (underside)
    Button          -> between D1 and D0 (D0 is driven LOW as the button's ground)
    Motor           -> DRV2605L OUT+/OUT-

  Libraries: Adafruit DRV2605, Adafruit SSD1306 (installs Adafruit GFX too), ArduinoJson (v7),
             "WebSockets" by Markus Sattler
  Board: "XIAO_ESP32S3"

  Button
    Tap (release before 3 s)        : ask a question (photo of the question)
    Hold 3 s ... release before 10 s: save this page to memory (3 fast ticks at 3 s = armed)
    Hold 10 s                       : clear all saved pages (happens at 10 s, no need to release)
  Serial Monitor: B = tap, P = save page, C = clear pages, S = power status

  Haptic patterns
    Board ready / question accepted : 1 short tick
    Answer                          : N clicks (A=1 ... H=8), break, N clicks again
    Retake / save failed            : 2 long
    Error / camera not connected    : 4 quick short
    Busy (job already running)      : 3 short
    No Wi-Fi                        : 1 long + 4 short
    Server unreachable              : 1 long + 6 short
    Save armed (3 s into a hold)    : 3 very fast ticks
    Page saved                      : short, long, short
    Saved pages cleared             : ramps weak -> strong, strong 2 s, ramps back to weak

  OLED screen: shows every answer ("Answer: C" + the AI's few-word reason), every error or
  status with what went wrong, and "Thinking..." while a request is running.

  Battery saving:
    - Stays connected to the server over one WebSocket. A press goes up it and the result is
      pushed back down it the moment it's ready (no repeated secure connections, no polling).
      If that connection is down, it falls back to HTTP.
    - CPU at 80 MHz (plenty for this board), Wi-Fi in max power-save while idle.
    - OLED is off except while showing something (turns off after SCREEN_ON_MS).
    - Orange LED blinks briefly once every 10 s while on battery.
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_DRV2605.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <WebSocketsClient.h>

// ------------------------------------------------------------ config
// Wi-Fi networks in priority order: the first one in range wins. Add or remove lines freely.
struct WifiNet { const char* ssid; const char* pass; };
WifiNet WIFI_NETWORKS[] = {
  {"your-ssid",         "your-password"},   // 1st choice
  {"your-phone-hotspot", "hotspot-password"}, // 2nd choice
  {"open-network-name",  ""},                 // 3rd choice: network with NO password (empty "")
};
const int WIFI_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
const char* SERVER      = "https://your-service.onrender.com";  // no trailing slash
const char* DEVICE_KEY  = "change-me";                          // must match server

#define BUTTON_PIN D1
#define BUTTON_GND_PIN D0         // other side of the button; held LOW so it acts as ground
#define MOTOR_IS_LRA false        // true for an LRA (linear) motor, false for ERM (coin/eccentric)
#define OLED_ADDR 0x3C            // most 0.96" SSD1306 boards; some use 0x3D

const uint32_t SAVE_HOLD_MS      = 3000;    // hold this long, then release = save page
const uint32_t CLEAR_HOLD_MS     = 10000;   // hold this long = clear saved pages
const uint32_t SCREEN_ON_MS      = 30000;   // OLED turns off this long after the last update
const uint32_t SCROLL_MS         = 2000;    // long text scrolls one line this often
const uint32_t RESULT_TIMEOUT_MS = 100000;  // a bit longer than server JOB_TIMEOUT_S
const uint32_t POLL_MS           = 500;     // only used by the HTTP fallback
const uint32_t ACCEPT_TIMEOUT_MS = 6000;    // wait this long for the server to accept a press
const uint32_t CPU_MHZ           = 80;      // lowest speed Wi-Fi supports; saves a lot of power
const uint32_t LED_BLINK_EVERY_MS = 10000;  // battery LED: one short blink this often
const uint32_t LED_BLINK_ON_MS    = 50;
const int      ANSWER_REPEATS    = 2;

#define BATT_LED_PIN LED_BUILTIN   // XIAO ESP32-S3 orange user LED: on when LOW

// ------------------------------------------------------------ globals
Adafruit_DRV2605  drv;
bool haveHaptic = false;
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
bool haveOled = false;
WiFiClientSecure tls;          // HTTP fallback only
WebSocketsClient bws;          // the always-open connection to the server
String wsEvent;                // last event received ("accepted", "busy", "result", ...)
String wsPayload;              // its full JSON

// ------------------------------------------------------------ haptics
// Every pattern is driven directly (real-time mode). VIB_STRENGTH (0..0x7F) sets the strength.
const uint8_t VIB_STRENGTH = 0x40;   // half strength (0x7F = max)

void motor(uint8_t level) { if (haveHaptic) drv.setRealtimeValue(level); }

// One buzz of `onMs`.
void pulse(int onMs) {
  motor(VIB_STRENGTH);
  delay(onMs);
  motor(0);
}

// `n` buzzes of `onMs`, with `gapMs` of stillness between them.
void pulses(int n, int onMs, int gapMs) {
  for (int i = 0; i < n; i++) {
    pulse(onMs);
    if (i < n - 1) delay(gapMs);
  }
}

// Every pattern is also printed, so the board works with nothing wired to it
void hapticAck()       { Serial.println("[haptic] 1 short (ready / accepted)");  pulse(80); }
void hapticRetake()    { Serial.println("[haptic] RETAKE (2 long)");             pulses(2, 750, 300); }
void hapticBusy()      { Serial.println("[haptic] BUSY (3 short)");              pulses(3, 120, 150); }
void hapticError()     { Serial.println("[haptic] ERROR (4 quick short)");       pulses(4, 100, 120); }
void hapticNoWifi()    { Serial.println("[haptic] NO WI-FI (1 long + 4 short)"); pulse(700); delay(300); pulses(4, 120, 150); }
void hapticNoServer()  { Serial.println("[haptic] SERVER UNREACHABLE (1 long + 6 short)"); pulse(700); delay(300); pulses(6, 120, 150); }
void hapticSaveArmed() { Serial.println("[haptic] SAVE ARMED (3 fast ticks)");   pulses(3, 30, 50); }
void hapticSaved()     { Serial.println("[haptic] PAGE SAVED (short, long, short)");
                         pulse(120); delay(150); pulse(500); delay(150); pulse(120); }

// Ramp weak -> strong over 1 s, hold strong 2 s, ramp back to weak over 1 s.
void hapticCleared() {
  Serial.println("[haptic] PAGES CLEARED (ramp up, hold, ramp down)");
  const uint8_t weak = max(8, VIB_STRENGTH / 5);
  for (int i = 0; i <= 50; i++) { motor(weak + (VIB_STRENGTH - weak) * i / 50); delay(20); }
  motor(VIB_STRENGTH);
  delay(2000);
  for (int i = 50; i >= 0; i--) { motor(weak + (VIB_STRENGTH - weak) * i / 50); delay(20); }
  motor(0);
}

void hapticAnswer(int index) {                       // 1-based
  Serial.printf("[haptic] ANSWER %c (%d clicks)\n", 'A' + index - 1, index);
  delay(800);  // gap so the ack tick isn't counted as a click
  for (int r = 0; r < ANSWER_REPEATS; r++) {
    pulses(index, 150, 350);                         // one clear click per letter
    if (r < ANSWER_REPEATS - 1) delay(2000);
  }
}

// ------------------------------------------------------------ OLED screen
// Top: a short title in large text (up to 10 characters, e.g. "Answer: C", "Retake").
// Below: the detail (the AI's reason, or what went wrong), wrapped to 21 characters per line;
// longer text scrolls. The screen turns off SCREEN_ON_MS after the last update.
const int TEXT_COLS = 21, TEXT_ROWS = 5, MAX_LINES = 24;
String screenTitle;
String textLines[MAX_LINES];
int textLineCount = 0, scrollTop = 0;
uint32_t screenOnAt = 0, lastScroll = 0;
bool screenOn = false;

void wrapText(const String& text) {
  textLineCount = 0;
  String line, word;
  String t = text + " ";
  for (unsigned i = 0; i < t.length() && textLineCount < MAX_LINES; i++) {
    char ch = t[i];
    if (ch != ' ') { word += ch; continue; }
    while (word.length() > (unsigned)TEXT_COLS) {                // very long word: split it
      if (line.length()) { textLines[textLineCount++] = line; line = ""; }
      if (textLineCount >= MAX_LINES) return;
      textLines[textLineCount++] = word.substring(0, TEXT_COLS);
      word = word.substring(TEXT_COLS);
    }
    if (!word.length()) continue;
    if (line.length() + 1 + word.length() > (unsigned)TEXT_COLS && line.length()) {
      textLines[textLineCount++] = line;
      line = "";
    }
    if (line.length()) line += " ";
    line += word;
    word = "";
  }
  if (line.length() && textLineCount < MAX_LINES) textLines[textLineCount++] = line;
}

void drawScreen() {
  if (!haveOled) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(2);
  oled.setCursor(0, 0);
  oled.print(screenTitle);
  oled.setTextSize(1);
  for (int r = 0; r < TEXT_ROWS && scrollTop + r < textLineCount; r++) {
    oled.setCursor(0, 20 + r * 9);
    oled.print(textLines[scrollTop + r]);
  }
  oled.display();
}

// Shows a title and a detail line on the screen (and in the Serial Monitor).
void showScreen(const String& title, const String& detail) {
  Serial.printf("[screen] %s | %s\n", title.c_str(), detail.c_str());
  if (!haveOled) return;
  screenTitle = title;
  wrapText(detail);
  scrollTop = 0;
  oled.ssd1306_command(SSD1306_DISPLAYON);
  drawScreen();
  screenOn = true;
  screenOnAt = lastScroll = millis();
}

void screenOff() {
  if (!haveOled) return;
  oled.clearDisplay();
  oled.display();
  oled.ssd1306_command(SSD1306_DISPLAYOFF);
  screenOn = false;
}

// Called from loop(): scrolls long text and turns the screen off after SCREEN_ON_MS.
void updateScreen() {
  if (!screenOn) return;
  if (millis() - screenOnAt >= SCREEN_ON_MS) { screenOff(); return; }
  if (textLineCount > TEXT_ROWS && millis() - lastScroll >= SCROLL_MS) {
    lastScroll = millis();
    scrollTop = (scrollTop + 1 > textLineCount - TEXT_ROWS) ? 0 : scrollTop + 1;
    drawScreen();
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

// ------------------------------------------------------------ main actions
void playResult(JsonDocument& d) {
  const char* outcome = d["outcome"] | "error";
  int index = d["index"] | 0;
  String reason = String((const char*)(d["reason"] | ""));
  if (strcmp(outcome, "answer") == 0 && index >= 1) {
    String title = String("Answer: ") + (const char*)(d["answer"] | "?");
    String why = String((const char*)(d["why"] | ""));
    if (d["used_pages"] | false) why += " (saved page)";
    showScreen(title, why);
    hapticAnswer(index);
  } else if (strcmp(outcome, "saved") == 0) {
    int n = d["pages"] | 0;
    showScreen("Saved", String(n) + (n == 1 ? " page" : " pages") + " in memory");
    hapticSaved();
  } else if (strcmp(outcome, "retake") == 0) {
    showScreen("Retake", reason.length() ? reason : String("try again"));
    hapticRetake();
  } else {
    showScreen("Error", reason.length() ? reason : String("something went wrong"));
    hapticError();
  }
}

// HTTP fallback: poll GET /job/<id> until done.
void pollForResult(const String& id, uint32_t start) {
  String resp;
  while (millis() - start < RESULT_TIMEOUT_MS) {
    delay(POLL_MS);
    int code = httpRequest("GET", "/job/" + id, "", resp);
    if (code == 404) { showScreen("Error", "job lost on server"); hapticError(); return; }
    if (code != 200) continue;                    // transient network error: keep polling
    JsonDocument d;
    if (deserializeJson(d, resp)) continue;
    if (strcmp(d["status"] | "", "done") != 0) continue;
    Serial.printf("result: %s\n", resp.c_str());
    playResult(d);
    return;
  }
  showScreen("Error", "timed out waiting for answer");
  hapticError();  // local timeout
}

// Fallback path, used only when the WebSocket is down.
void handleRequestHttp(const String& body) {
  Serial.println("(using HTTP fallback)");
  String resp;
  int code = httpRequest("POST", "/button", body, resp);
  Serial.printf("POST /button -> %d %s\n", code, resp.c_str());
  if (code < 0)    { showScreen("No server", "can't reach the server"); hapticNoServer(); return; }
  if (code == 409) { showScreen("Busy", "still working on the last one"); hapticBusy(); return; }
  if (code == 503) { showScreen("No camera", "camera board not connected"); hapticError(); return; }
  if (code != 200) { showScreen("Error", String("server said ") + code); hapticError(); return; }
  JsonDocument doc;
  if (deserializeJson(doc, resp)) { showScreen("Error", "bad server reply"); hapticError(); return; }
  String id = doc["job_id"] | "";
  if (!id.length()) { showScreen("Error", "bad server reply"); hapticError(); return; }
  showScreen("Thinking", "reading...");
  hapticAck();
  pollForResult(id, millis());
}

// mode: "question" (tap) or "save" (hold 3-10 s)
void handleRequest(const char* mode) {
  digitalWrite(BATT_LED_PIN, HIGH);   // LED off during a request
  Serial.printf("--- %s ---\n", strcmp(mode, "save") == 0 ? "save page" : "question");
  bool saving = strcmp(mode, "save") == 0;
  if (!ensureWifi()) { showScreen("No Wi-Fi", "can't join any listed network"); hapticNoWifi(); return; }
  WiFi.setSleep(WIFI_PS_MIN_MODEM);    // quicker radio while waiting for the answer

  String body = String("{\"event\":\"press\",\"mode\":\"") + mode + "\"}";

  if (!bws.isConnected()) {
    handleRequestHttp(body);
  } else {
    uint32_t start = millis();
    wsEvent = "";
    bws.sendTXT(body);
    String ev = waitForEvent("accepted", "busy", "camera_offline", ACCEPT_TIMEOUT_MS);
    Serial.printf("press -> %s (%lu ms)\n", ev.length() ? ev.c_str() : "no reply",
                  (unsigned long)(millis() - start));

    if (ev == "busy") {
      showScreen("Busy", "still working on the last one");
      hapticBusy();
    } else if (ev == "camera_offline") {
      showScreen("No camera", "camera board not connected");
      hapticError();
    } else if (ev != "accepted") {
      showScreen("No server", "server didn't answer");
      hapticNoServer();                 // connected, but the server didn't answer
    } else {
      JsonDocument acc;
      deserializeJson(acc, wsPayload);
      String id = acc["job_id"] | "";
      wsEvent = "";
      showScreen("Thinking", saving ? "saving this page..." : "reading the question...");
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
        showScreen("Error", "timed out waiting for answer");
        hapticError();  // timed out
      }
    }
    wsEvent = "";
  }
  WiFi.setSleep(WIFI_PS_MAX_MODEM);    // back to deepest Wi-Fi power save
}

// Hold 10 s: forget all saved pages on the server.
void handleClear() {
  digitalWrite(BATT_LED_PIN, HIGH);
  Serial.println("--- clear saved pages ---");
  if (!ensureWifi()) { showScreen("No Wi-Fi", "can't join any listed network"); hapticNoWifi(); return; }
  bool ok = false;
  if (bws.isConnected()) {
    wsEvent = "";
    bws.sendTXT("{\"event\":\"clear\"}");
    if (waitForEvent("cleared", nullptr, nullptr, ACCEPT_TIMEOUT_MS) == "cleared") {
      JsonDocument d;
      deserializeJson(d, wsPayload);
      Serial.printf("cleared %d saved page(s)\n", (int)(d["count"] | 0));
      ok = true;
    }
    wsEvent = "";
  } else {
    String resp;
    int code = httpRequest("POST", "/pages/clear", "{}", resp);
    Serial.printf("POST /pages/clear -> %d %s\n", code, resp.c_str());
    ok = (code == 200);
  }
  if (ok) { showScreen("Cleared", "saved pages erased"); hapticCleared(); }
  else    { showScreen("No server", "couldn't clear pages"); hapticNoServer(); }
}

// ------------------------------------------------------------ power status
// The XIAO can only tell whether a USB host (computer) is connected. It can't see the
// charger chip, so "on USB" means charging OR already full. A wall charger or power bank
// that only supplies power counts as "on battery".
bool usbPlugged() {
#if ARDUINO_USB_MODE
  return Serial.isPlugged();   // USB-Serial-JTAG: true when a USB host is attached
#else
  return (bool)Serial;         // TinyUSB CDC: true when the Serial Monitor is open
#endif
}

// Orange user LED: one short blink every LED_BLINK_EVERY_MS while on battery (no USB host),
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

// Prints a line whenever USB is plugged in or unplugged.
void checkPower() {
  static uint32_t lastCheck = 0;
  static int lastUsb = -1;
  if (lastCheck && millis() - lastCheck < 1000) return;
  lastCheck = millis();
  int usb = usbPlugged();
  if (usb != lastUsb) { lastUsb = usb; printUsbPower(); }
}

// ------------------------------------------------------------ button gestures
// Tap = question. Hold 3 s (3 fast ticks) then release = save page. Hold 10 s = clear.
void checkButton() {
  static int raw = HIGH, stable = HIGH;
  static uint32_t rawChangedAt = 0, downAt = 0;
  static bool armed = false, clearedThisHold = false;

  int s = digitalRead(BUTTON_PIN);
  if (s != raw) { raw = s; rawChangedAt = millis(); }
  if (raw != stable && millis() - rawChangedAt >= 30) {     // 30 ms debounce
    stable = raw;
    if (stable == LOW) {                                     // pressed
      downAt = millis();
      armed = false;
      clearedThisHold = false;
    } else {                                                 // released
      uint32_t held = millis() - downAt;
      if (!clearedThisHold) {
        if (held >= SAVE_HOLD_MS) handleRequest("save");
        else                      handleRequest("question");
      }
      raw = stable = digitalRead(BUTTON_PIN);                // resync after the blocking request
      rawChangedAt = millis();
    }
    return;
  }

  if (stable == LOW) {                                       // still holding
    uint32_t held = millis() - downAt;
    if (!armed && held >= SAVE_HOLD_MS) { armed = true; hapticSaveArmed(); }
    if (!clearedThisHold && held >= CLEAR_HOLD_MS) { clearedThisHold = true; handleClear(); }
  }
}

// ------------------------------------------------------------ setup / loop
void setup() {
  Serial.begin(115200);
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

  haveOled = oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR, true, false);  // I2C already started above
  if (haveOled) {
    Serial.println("OLED found");
    showScreen("Starting", "connecting to Wi-Fi...");
  } else {
    Serial.println("OLED not found (screen text will only print here)");
  }

  setCpuFrequencyMhz(CPU_MHZ);   // this board does very little computing
  tls.setInsecure();  // proof of concept: skips certificate check (see README)
  WiFi.mode(WIFI_STA);
  ensureWifi(15000);
  WiFi.setSleep(WIFI_PS_MAX_MODEM);   // deepest Wi-Fi power save while idle
  Serial.printf("WiFi %s, CPU %lu MHz\n",
                WiFi.status() == WL_CONNECTED ? "up" : "DOWN",
                (unsigned long)getCpuFrequencyMhz());

  // Always-open connection to the server (results are pushed down it)
  String host = String(SERVER);
  host.replace("https://", "");
  host.replace("/", "");
  bws.beginSSL(host.c_str(), 443, "/button/ws");   // proof of concept: no certificate check
  bws.setExtraHeaders((String("X-Device-Key: ") + DEVICE_KEY).c_str());
  bws.onEvent(onWsEvent);
  bws.setReconnectInterval(3000);
  bws.enableHeartbeat(20000, 5000, 2);   // ping every 20 s; reconnect if 2 pongs are missed

  showScreen("Ready", WiFi.status() == WL_CONNECTED ? "tap = question, hold 3 s = save page"
                                                     : "no Wi-Fi yet, still trying");
  hapticAck();  // "ready"
  Serial.println("Ready. Tap = question, hold 3-10 s = save page, hold 10 s = clear pages.");
  Serial.println("Serial Monitor: B = question, P = save page, C = clear pages, S = power status.");
}

void loop() {
  static uint32_t lastWifiTry = 0;

  // Reconnect Wi-Fi if it dropped (at most every 5 s, so a dead network doesn't hog the board)
  if (WiFi.status() != WL_CONNECTED && millis() - lastWifiTry > 5000) {
    lastWifiTry = millis();
    if (ensureWifi()) WiFi.setSleep(WIFI_PS_MAX_MODEM);
  }
  bws.loop();
  checkButton();

  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'B' || c == 'b')      handleRequest("question");
    else if (c == 'P' || c == 'p') handleRequest("save");
    else if (c == 'C' || c == 'c') handleClear();
    else if (c == 'S' || c == 's') printUsbPower();
    else continue;
    while (Serial.available()) Serial.read();  // ignore anything typed while busy
  }
  checkPower();
  updateBatteryLed();
  updateScreen();
  delay(10);   // let the CPU idle between checks
}
