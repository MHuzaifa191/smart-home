#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_system.h>
#include <ArduinoOTA.h>
#include "secrets.h"  // WIFI_NETWORKS, API_URL, API_PASSWORD, NTFY_URL, DEBUG_NTFY_URL, NTFY_CMD_URL, OTA_PASSWORD

// Types declared at the top to avoid Arduino pre-compiler prototype errors
struct Header {
  const char* key;
  const char* value;
};

enum MsgKind : uint8_t { MSG_API, MSG_NTFY, MSG_ALERT, MSG_STATUS, MSG_DEBUG };
enum SendResult : uint8_t { SEND_OK, SEND_RETRY, SEND_DROP };

struct OutMsg {
  MsgKind  kind;
  String   body;
  uint16_t attempts;
};

struct LogEntry {
  const char*   type;  // boot, wifi, pause, alert, command, error
  String        text;
  unsigned long atS;   // uptime in seconds when it happened
};

// ------------------------------------------------------------
// Live logs: everything printed goes to USB Serial AND to a
// connected Telnet client (port 23) on the local network.
// ------------------------------------------------------------

const uint16_t TELNET_PORT = 23;
WiFiServer telnetServer(TELNET_PORT);
WiFiClient telnetClient;

class ConsoleOut : public Print {
public:
  size_t write(uint8_t c) override {
    return write(&c, 1);
  }
  size_t write(const uint8_t* buf, size_t len) override {
    Serial.write(buf, len);
    if (!(telnetClient && telnetClient.connected())) return len;

    // Telnet clients expect \r\n line endings; add \r where missing
    uint8_t out[128];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
      if (buf[i] == '\n' && lastByte != '\r') out[n++] = '\r';
      out[n++] = buf[i];
      lastByte = buf[i];
      if (n >= sizeof(out) - 2) { telnetClient.write(out, n); n = 0; }
    }
    if (n) telnetClient.write(out, n);
    return len;
  }
private:
  uint8_t lastByte = 0;
};
ConsoleOut Console;

// ------------------------------------------------------------
// Configuration
// ------------------------------------------------------------

// Bump this on every release so the boot message confirms the update
const char* FW_VERSION   = "1.3.0";
const char* OTA_HOSTNAME = "water-monitor";  // shows as a network port in the IDE

#define FLOW_PIN 4

// YF-S201 calibration (nominal). Calibrate with a bucket for accuracy.
const float PULSES_PER_LITER = 450.0;

// Ignore pulses closer than this (electrical noise). Max real rate for a
// YF-S201 is ~225 Hz (~4.4 ms apart), so 1 ms is safe.
const unsigned long MIN_PULSE_GAP_US = 1000;

// --- Flow detection thresholds (pulses per second) ---
const int MIN_PULSES_START   = 10;   // ~1.3 L/min needed to confirm a start
const int MIN_PULSES_SUSTAIN = 3;    // ~0.4 L/min counts as "still flowing"

const int REQUIRED_FLOW_SECONDS    = 60;   // flow needed to confirm start
const int REQUIRED_NO_FLOW_SECONDS = 300;  // 5 min of no flow to confirm stop

// Flow must continue this long after a pause before the pause is "over".
// Short blips during a pause just hold the stop counter; they don't reset it.
const int RESUME_CONFIRM_SECONDS = 5;

// Pauses shorter than this aren't reported in the summary
const unsigned long MIN_PAUSE_REPORT_SECONDS = 15;

// How fast the start counter "leaks" back down on a contrary reading
const int LEAK_RATE = 2;

// Alert once if a single session runs this long (tank overflow / leak).
// Set to 0 to disable.
const unsigned long LONG_FLOW_ALERT_SECONDS = 3600;

// Debug progress logging interval (seconds of counter progress)
const int START_LOG_EVERY_N = 10;
const int STOP_LOG_EVERY_N  = 60;

// --- Networking ---
const unsigned long HTTP_TIMEOUT_MS        = 5000;
// Give a connect attempt this long before scanning for another known
// network. Long enough not to cut off a connect attempt in progress.
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_SCAN_TIMEOUT_MS    = 10000;
// While on a fallback network, look for a more preferred one this often,
// and switch only if it's at least this strong
const unsigned long WIFI_PREFERRED_CHECK_MS = 300000;
const int           WIFI_SWITCH_MIN_RSSI    = -80;

// Important messages (API + main ntfy) wait in an outbox until sent, so
// events aren't lost during a Wi-Fi outage and the loop is never blocked
// by a long chain of retries.
const int           OUTBOX_SIZE         = 12;
const uint16_t      OUTBOX_MAX_ATTEMPTS = 30;
const unsigned long OUTBOX_RETRY_MIN_MS = 2000;
const unsigned long OUTBOX_RETRY_MAX_MS = 60000;

// Debug messages: best effort, single attempt, rate-limited
const int           DEBUG_QUEUE_SIZE       = 10;
const unsigned long DEBUG_SEND_INTERVAL_MS = 3000;

// Heartbeat for the backend's status page. Sent directly, never queued:
// an old heartbeat is worthless.
const unsigned long HEARTBEAT_INTERVAL_MS = 60000;
// Activity log entries waiting to ride along with the next heartbeat
const int           ACTIVITY_LOG_SIZE     = 20;

// ntfy command topic. ntfy sends a keepalive about every 45 s, so silence
// for longer than this means the connection is dead.
const unsigned long CMD_KEEPALIVE_TIMEOUT_MS = 120000;
const unsigned long CMD_RECONNECT_MS         = 30000;
// Commands sent while we were offline are older than this and ignored
const unsigned long CMD_MAX_AGE_SECONDS      = 120;
const unsigned int  CMD_MAX_LINE             = 1024;

// ------------------------------------------------------------
// State
// ------------------------------------------------------------

volatile unsigned long pulseCount  = 0;
volatile unsigned long lastPulseUs = 0;

unsigned long lastCheck = 0;

// Wi-Fi
bool wifiWasConnected = false;
bool bootAnnounced    = false;
bool otaStarted       = false;
bool telnetStarted    = false;
unsigned long lastWiFiAttemptTime = 0;
unsigned long wifiLostTime        = 0;
// Index into WIFI_NETWORKS (secrets.h) of the network joined or being tried
const int WIFI_NETWORK_COUNT = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
int  wifiIndex     = 0;
bool wifiScanning  = false;
bool wifiSwitching = false;  // leaving a fallback on purpose, not a drop
unsigned long lastPreferredCheck = 0;
// First disconnect reason since the last connect (set from the Wi-Fi event task)
volatile uint8_t wifiDropReason   = 0;
// Drop history for heartbeats and status replies
uint32_t      wifiDropCount  = 0;
uint8_t       lastDropReason = 0;
unsigned long lastDropTime   = 0;

// Heartbeat
bool heartbeatSent = false;
unsigned long lastHeartbeat = 0;

// Activity log for the status page. Entries stay until a heartbeat
// carrying them is delivered.
LogEntry activityLog[ACTIVITY_LOG_SIZE];
int logHead  = 0;
int logCount = 0;

// Unique per boot, so the backend can tell a retried event from a new one
String   bootId;
uint32_t eventCounter = 0;

// ntfy command listener
WiFiClientSecure cmdClient;
String cmdHost;
String cmdPath;
bool   cmdConnected = false;
bool   cmdInBody    = false;  // past the HTTP response headers
String cmdLine;
String cmdLastId;             // resume after this message on reconnect
unsigned long cmdLastActivity = 0;
unsigned long cmdNextConnect  = 0;
unsigned long cmdServerTime   = 0;  // ntfy's clock (unix seconds) when we connected

// ntfy action button: tapping "Status" posts "status" to the command topic
String statusAction;

// Outbox
OutMsg outbox[OUTBOX_SIZE];
int outHead  = 0;
int outCount = 0;
unsigned long nextOutboxAttempt = 0;
unsigned long outboxBackoffMs   = OUTBOX_RETRY_MIN_MS;

// Debug queue
String debugQueue[DEBUG_QUEUE_SIZE];
int debugHead  = 0;
int debugCount = 0;
unsigned long lastDebugSend = 0;

// Session
bool waterFlowing = false;
unsigned long sessionTotalPulses = 0;
unsigned long sessionStartTime   = 0;
unsigned long lastFlowTime       = 0;
bool longFlowAlerted = false;

// Pause tracking within a session
unsigned long pauseStartTime  = 0;
unsigned long resumeStartTime = 0;
int resumeFlowSeconds = 0;
int pauseCount = 0;
unsigned long pausedSeconds = 0;

// Start candidate
unsigned long pendingPulses      = 0;
unsigned long candidateStartTime = 0;

int flowDetectedCount = 0;
int noFlowCount       = 0;

bool startHalfLogged = false;
bool stopHalfLogged  = false;
int  startMilestone  = 0;
int  stopMilestone   = 0;

void IRAM_ATTR pulseISR() {
  unsigned long t = micros();
  if (t - lastPulseUs >= MIN_PULSE_GAP_US) {
    pulseCount = pulseCount + 1;  // ++ on a volatile is deprecated in C++20
    lastPulseUs = t;
  }
}

// ------------------------------------------------------------
// Helpers
// ------------------------------------------------------------

// 45 -> "45s", 1446 -> "24m 06s", 4000 -> "1h 06m"
String formatDuration(unsigned long totalSeconds) {
  unsigned long h = totalSeconds / 3600;
  unsigned long m = (totalSeconds % 3600) / 60;
  unsigned long s = totalSeconds % 60;
  char buf[24];
  if (h > 0)      snprintf(buf, sizeof(buf), "%luh %02lum", h, m);
  else if (m > 0) snprintf(buf, sizeof(buf), "%lum %02lus", m, s);
  else            snprintf(buf, sizeof(buf), "%lus", s);
  return String(buf);
}

const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "Power on";
    case ESP_RST_EXT:       return "External reset";
    case ESP_RST_SW:        return "Software restart";
    case ESP_RST_PANIC:     return "Crash (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "Watchdog";
    case ESP_RST_BROWNOUT:  return "Brownout (power dip)";
    case ESP_RST_DEEPSLEEP: return "Wake from deep sleep";
    default:                return "Unknown";
  }
}

// 201 -> "201 NO_AP_FOUND"
String dropReasonText(uint8_t reason) {
  return String(reason) + " " + WiFi.disconnectReasonName((wifi_err_reason_t)reason);
}

const char* signalQuality(int rssi) {
  if (rssi >= -60) return "excellent";
  if (rssi >= -70) return "good";
  if (rssi >= -80) return "fair";
  return "weak";
}

String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (c == '\n')        out += "\\n";
    else if ((uint8_t)c >= 0x20) out += c;  // drop other control chars
  }
  return out;
}

// Records a notable event for the status page's activity log
void logActivity(const char* type, const String& text) {
  if (logCount == ACTIVITY_LOG_SIZE) {
    logHead = (logHead + 1) % ACTIVITY_LOG_SIZE;  // drop oldest
    logCount--;
  }
  int tail = (logHead + logCount) % ACTIVITY_LOG_SIZE;
  activityLog[tail] = {type, text, millis() / 1000};
  logCount++;
}

// Fields every water event carries: an id for de-duplicating retries and
// when it happened, in uptime seconds
String eventMeta() {
  return ",\"event_id\":\"" + bootId + "-" + String(++eventCounter) + "\"" +
         ",\"at_uptime_s\":" + String(millis() / 1000);
}

// Minimal JSON readers for ntfy's flat, one-object-per-line stream
String jsonString(const String& json, const char* key) {
  String pattern = String("\"") + key + "\":\"";
  int i = json.indexOf(pattern);
  if (i < 0) return "";
  String out;
  for (i += pattern.length(); i < (int)json.length() && json[i] != '"'; i++) {
    if (json[i] == '\\' && i + 1 < (int)json.length()) i++;  // keep the escaped char
    out += json[i];
  }
  return out;
}

unsigned long jsonNumber(const String& json, const char* key) {
  String pattern = String("\"") + key + "\":";
  int i = json.indexOf(pattern);
  if (i < 0) return 0;
  return strtoul(json.c_str() + i + pattern.length(), nullptr, 10);
}

// ------------------------------------------------------------
// HTTP (single attempt; retries are handled by the outbox)
// ------------------------------------------------------------

SendResult sendOnce(MsgKind kind, const String& body) {
  const char* url;
  Header headers[4];
  size_t n = 0;

  switch (kind) {
    case MSG_API:
      url = API_URL;
      headers[n++] = {"Content-Type", "application/json"};
      break;
    case MSG_NTFY:
      url = NTFY_URL;
      headers[n++] = {"Title", "Water Supply"};
      headers[n++] = {"Priority", "high"};
      headers[n++] = {"Tags", "droplet"};
      headers[n++] = {"Actions", statusAction.c_str()};
      break;
    case MSG_ALERT:
      url = NTFY_URL;
      headers[n++] = {"Title", "Water Supply Alert"};
      headers[n++] = {"Priority", "urgent"};
      headers[n++] = {"Tags", "warning"};
      headers[n++] = {"Actions", statusAction.c_str()};
      break;
    case MSG_STATUS:
      url = NTFY_URL;
      headers[n++] = {"Title", "Water Monitor Status"};
      headers[n++] = {"Priority", "low"};
      headers[n++] = {"Tags", "satellite"};
      headers[n++] = {"Actions", statusAction.c_str()};
      break;
    default:
      url = DEBUG_NTFY_URL;
      headers[n++] = {"Title", "Water Debug"};
      headers[n++] = {"Priority", "default"};
      headers[n++] = {"Tags", "bug"};
      break;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);

  if (!http.begin(client, url)) {
    Console.println("[HTTP] Failed to initialize connection.");
    return SEND_RETRY;
  }

  for (size_t i = 0; i < n; i++) {
    http.addHeader(headers[i].key, headers[i].value);
  }

  // Add our clock at send time, so the backend can date events that
  // waited in the outbox
  String payload = body;
  if (kind == MSG_API && payload.endsWith("}")) {
    payload.remove(payload.length() - 1);
    payload += ",\"now_uptime_s\":" + String(millis() / 1000) + "}";
  }

  int code = http.POST(payload);
  Console.printf("[HTTP] POST %s | Code: %d\n", url, code);

  if (code > 0) {
    Console.println(http.getString());
  } else {
    Console.print("[HTTP] Network error: ");
    Console.println(http.errorToString(code));
  }
  http.end();

  if (code >= 200 && code < 300) return SEND_OK;

  // Don't retry permanent client errors
  if (code >= 400 && code < 500 && code != 408 && code != 429) {
    Console.println("[HTTP] Permanent client error. Not retrying.");
    return SEND_DROP;
  }
  return SEND_RETRY;
}

// ------------------------------------------------------------
// Debug logging (queued, rate-limited, best effort)
// ------------------------------------------------------------

void enqueueDebug(const String& message) {
  if (debugCount == DEBUG_QUEUE_SIZE) {
    debugHead = (debugHead + 1) % DEBUG_QUEUE_SIZE;  // drop oldest
    debugCount--;
  }
  int tail = (debugHead + debugCount) % DEBUG_QUEUE_SIZE;
  debugQueue[tail] = message;
  debugCount++;
}

void debugLog(const String& message) {
  Console.println(message);
  enqueueDebug(message);
}

void processDebugQueue() {
  if (debugCount == 0) return;
  if (outCount > 0) return;  // important messages go first
  if (WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastDebugSend < DEBUG_SEND_INTERVAL_MS) return;

  String message = debugQueue[debugHead];
  debugQueue[debugHead] = "";
  debugHead = (debugHead + 1) % DEBUG_QUEUE_SIZE;
  debugCount--;
  lastDebugSend = millis();

  if (sendOnce(MSG_DEBUG, message) != SEND_OK) {
    Console.println("[Debug] Failed to send debug notification (dropped).");
  }
}

// Logs debounce progress once at halfway and once per new milestone.
// Won't repeat a log if the counter drops and climbs back up.
void logProgress(const char* label, int count, int required, int step,
                 bool& halfLogged, int& lastMilestone) {
  if (count >= required) return;

  int milestone = (count / step) * step;
  String progress = " (" + String(count) + "/" + String(required) + "s)";

  if (!halfLogged && count >= required / 2) {
    halfLogged = true;
    if (milestone > lastMilestone) lastMilestone = milestone;
    debugLog(String(label) + " halfway" + progress);
  } else if (milestone > 0 && milestone > lastMilestone) {
    lastMilestone = milestone;
    debugLog(String(label) + progress);
  }
}

// ------------------------------------------------------------
// Outbox (important messages, retried until delivered)
// ------------------------------------------------------------

void enqueueImportant(MsgKind kind, const String& body) {
  if (outCount == OUTBOX_SIZE) {
    Console.println("[Outbox] Full, dropping oldest message.");
    outbox[outHead].body = "";
    outHead = (outHead + 1) % OUTBOX_SIZE;
    outCount--;
  }
  int tail = (outHead + outCount) % OUTBOX_SIZE;
  outbox[tail].kind     = kind;
  outbox[tail].body     = body;
  outbox[tail].attempts = 0;
  outCount++;
}

// Sends at most one message per call so the loop keeps sampling
void processOutbox() {
  if (outCount == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;  // wait; attempts aren't used up
  if ((long)(millis() - nextOutboxAttempt) < 0) return;

  OutMsg& msg = outbox[outHead];
  msg.attempts++;
  SendResult result = sendOnce(msg.kind, msg.body);

  if (result == SEND_RETRY && msg.attempts < OUTBOX_MAX_ATTEMPTS) {
    Console.printf("[Outbox] Attempt %u failed, retrying in %lu ms\n",
                  msg.attempts, outboxBackoffMs);
    nextOutboxAttempt = millis() + outboxBackoffMs;
    outboxBackoffMs = (outboxBackoffMs * 2 > OUTBOX_RETRY_MAX_MS)
                        ? OUTBOX_RETRY_MAX_MS : outboxBackoffMs * 2;
    return;
  }

  bool failed = (result != SEND_OK);
  MsgKind failedKind = msg.kind;

  msg.body = "";
  outHead = (outHead + 1) % OUTBOX_SIZE;
  outCount--;
  outboxBackoffMs   = OUTBOX_RETRY_MIN_MS;
  nextOutboxAttempt = millis();

  if (failed) {
    String what = failedKind == MSG_API ? "API message dropped after retries"
                                        : "ntfy message dropped after retries";
    debugLog(what);
    logActivity("error", what);
  }
}

// ------------------------------------------------------------
// Telnet log server
// ------------------------------------------------------------

void setupTelnet() {
  telnetServer.begin();
  telnetServer.setNoDelay(true);
  telnetStarted = true;
  Console.printf("[Telnet] Live logs on port %u\n", TELNET_PORT);
}

void handleTelnet() {
  if (!telnetStarted) return;

  // Accept a new client (only one at a time; a new one replaces the old)
  if (telnetServer.hasClient()) {
    if (telnetClient && telnetClient.connected()) {
      telnetClient.println("[Telnet] Another client connected. Bye.");
      telnetClient.stop();
    }
    telnetClient = telnetServer.accept();
    telnetClient.printf("=== Water Monitor v%s | uptime %s | %s ===\n",
                        FW_VERSION,
                        formatDuration(millis() / 1000).c_str(),
                        waterFlowing ? "WATER FLOWING" : "idle");
  }

  // Discard anything the client sends (telnet negotiation bytes, keypresses)
  while (telnetClient && telnetClient.available()) {
    telnetClient.read();
  }
}

// ------------------------------------------------------------
// OTA (local network, from Arduino IDE / PlatformIO)
// ------------------------------------------------------------

void setupOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    Console.println("[OTA] Update starting...");
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    Console.printf("[OTA] %u%%\r", done * 100 / total);
  });
  ArduinoOTA.onEnd([]() {
    Console.println("\n[OTA] Update complete, rebooting.");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Console.printf("[OTA] Error %u\n", error);
    debugLog("OTA update failed (error " + String(error) + ")");
    logActivity("error", "OTA update failed (error " + String(error) + ")");
  });

  ArduinoOTA.begin();
  otaStarted = true;
  Console.printf("[OTA] Ready as %s.local\n", OTA_HOSTNAME);
}

// ------------------------------------------------------------
// Wi-Fi (non-blocking; monitoring runs even while offline)
// ------------------------------------------------------------

// Later events are reconnect attempts failing, so keep only the first
void onWiFiDisconnected(arduino_event_id_t event, arduino_event_info_t info) {
  if (wifiDropReason == 0) wifiDropReason = info.wifi_sta_disconnected.reason;
}

void connectToNetwork(int index) {
  wifiIndex = index;
  lastWiFiAttemptTime = millis();
  Console.printf("[WiFi] Connecting to %s...\n", WIFI_NETWORKS[index][0]);
  WiFi.begin(WIFI_NETWORKS[index][0], WIFI_NETWORKS[index][1]);
}

void beginWiFi() {
  WiFi.onEvent(onWiFiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  connectToNetwork(0);
}

// e.g. "Backup-WiFi (fallback 1)" for anything but the first network
String networkLabel() {
  String label = WiFi.SSID();
  if (wifiIndex > 0) label += " (fallback " + String(wifiIndex) + ")";
  return label;
}

// The most preferred known network above `limit` in the finished scan that
// is at least minRssi strong, or -1
int preferredNetworkInScan(int found, int limit, int minRssi) {
  for (int i = 0; i < limit; i++) {
    for (int j = 0; j < found; j++) {
      if (WiFi.SSID(j) == WIFI_NETWORKS[i][0] && WiFi.RSSI(j) >= minRssi) return i;
    }
  }
  return -1;
}

// Starts a background scan. Returns false if the radio refused.
bool startWiFiScan() {
  wifiScanning = (WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING);
  return wifiScanning;
}

// Returns the number of networks found, WIFI_SCAN_RUNNING while scanning,
// or WIFI_SCAN_FAILED. Call scanDelete() after reading the results.
int16_t wifiScanResult(unsigned long startedAt) {
  int16_t found = WiFi.scanComplete();
  if (found == WIFI_SCAN_RUNNING && millis() - startedAt < WIFI_SCAN_TIMEOUT_MS) {
    return WIFI_SCAN_RUNNING;
  }
  wifiScanning = false;
  return found < 0 ? WIFI_SCAN_FAILED : found;
}

void onWiFiConnected(unsigned long now) {
  wifiWasConnected = true;
  lastPreferredCheck = now;
  uint8_t dropReason = wifiDropReason;
  wifiDropReason = 0;
  String ip = WiFi.localIP().toString();
  Console.println("[WiFi] Connected to " + networkLabel() + ". IP: " + ip);

  if (!otaStarted) setupOTA();
  if (!telnetStarted) setupTelnet();

  if (!bootAnnounced) {
    bootAnnounced = true;
    enqueueImportant(MSG_NTFY,
      "🟢 ESP32 Water Monitor Online\n"
      "Wi-Fi: " + networkLabel() + " (" + String(WiFi.RSSI()) + " dBm)\n"
      "IP: " + ip + "\n"
      "Firmware: v" + String(FW_VERSION) + "\n"
      "Reset reason: " + String(resetReasonText()));
    logActivity("wifi", "Connected to " + networkLabel());
  } else if (wifiSwitching) {
    wifiSwitching = false;
    debugLog("Switched Wi-Fi to " + networkLabel());
    logActivity("wifi", "Switched to " + networkLabel());
  } else {
    wifiDropCount++;
    lastDropReason = dropReason;
    lastDropTime   = wifiLostTime;
    String back = "Wi-Fi back on " + networkLabel() + " after " +
                  formatDuration((now - wifiLostTime) / 1000) +
                  " (dropped: " + dropReasonText(dropReason) + ")";
    debugLog(back);
    logActivity("wifi", back);
  }
}

// On a fallback network, look for a more preferred one now and then
void checkPreferredNetwork(unsigned long now) {
  if (wifiIndex == 0) return;

  if (wifiScanning) {
    int16_t found = wifiScanResult(lastPreferredCheck);
    if (found == WIFI_SCAN_RUNNING) return;
    int better = found > 0 ? preferredNetworkInScan(found, wifiIndex, WIFI_SWITCH_MIN_RSSI) : -1;
    WiFi.scanDelete();
    if (better >= 0) {
      Console.printf("[WiFi] %s is back, switching to it\n", WIFI_NETWORKS[better][0]);
      wifiSwitching = true;
      WiFi.disconnect();
      connectToNetwork(better);
    }
    return;
  }

  if (now - lastPreferredCheck >= WIFI_PREFERRED_CHECK_MS) {
    lastPreferredCheck = now;
    startWiFiScan();
  }
}

void checkWiFiConnection() {
  bool connected = (WiFi.status() == WL_CONNECTED);
  unsigned long now = millis();

  if (connected) {
    if (!wifiWasConnected) onWiFiConnected(now);
    checkPreferredNetwork(now);
    return;
  }

  if (wifiWasConnected) {
    wifiWasConnected = false;
    wifiLostTime = now;
    lastWiFiAttemptTime = now;
    if (wifiScanning) {  // a preferred-network scan was running
      WiFi.scanDelete();
      wifiScanning = false;
    }
    Console.println("[WiFi] Connection lost. Auto-reconnect running...");
    return;
  }

  // The current network didn't come back in time: scan and join the most
  // preferred known network in range, or try the next one blind
  if (wifiScanning) {
    int16_t found = wifiScanResult(lastWiFiAttemptTime);
    if (found == WIFI_SCAN_RUNNING) return;
    int best = found > 0 ? preferredNetworkInScan(found, WIFI_NETWORK_COUNT, -127) : -1;
    WiFi.scanDelete();
    if (best < 0) {
      best = (wifiIndex + 1) % WIFI_NETWORK_COUNT;
      Console.println("[WiFi] No known network in range. Trying the next one anyway.");
    }
    connectToNetwork(best);
    return;
  }

  if (now - lastWiFiAttemptTime >= WIFI_CONNECT_TIMEOUT_MS) {
    Console.println("[WiFi] Still disconnected. Scanning for known networks...");
    WiFi.disconnect();  // stop the current attempt so the scan can run
    lastWiFiAttemptTime = now;
    if (!startWiFiScan()) connectToNetwork((wifiIndex + 1) % WIFI_NETWORK_COUNT);
  }
}

// ------------------------------------------------------------
// Events
// ------------------------------------------------------------

void sendWaterStartEvent(float startLpm) {
  String body = String("{\"event\":\"water_started\",\"password\":\"") + API_PASSWORD + "\"" +
                ",\"start_uptime_s\":" + String(sessionStartTime / 1000) +
                ",\"start_lpm\":"      + String(startLpm, 1) +
                eventMeta() + "}";
  enqueueImportant(MSG_API, body);
}

void sendWaterStopEvent(float totalLiters, unsigned long durationSeconds) {
  String body = String("{\"event\":\"water_stopped\",\"password\":\"") + API_PASSWORD + "\"" +
                ",\"total_liters\":"     + String(totalLiters, 2) +
                ",\"duration_seconds\":" + String(durationSeconds) +
                ",\"paused_seconds\":"   + String(pausedSeconds) +
                ",\"pause_count\":"      + String(pauseCount) +
                ",\"start_uptime_s\":"   + String(sessionStartTime / 1000) +
                ",\"end_uptime_s\":"     + String(lastFlowTime / 1000) +
                eventMeta() + "}";
  enqueueImportant(MSG_API, body);
}

// ------------------------------------------------------------
// Status: heartbeat to the backend, replies to ntfy commands
// ------------------------------------------------------------

void sendHeartbeat() {
  unsigned long now = millis();
  unsigned long dropAgo   = wifiDropCount ? (now - lastDropTime) / 1000 : 0;
  unsigned long sessionS  = waterFlowing ? (now - sessionStartTime) / 1000 : 0;
  float sessionLiters     = waterFlowing ? sessionTotalPulses / PULSES_PER_LITER : 0.0f;

  String body = String("{\"event\":\"heartbeat\",\"password\":\"") + API_PASSWORD + "\"" +
                ",\"fw\":\""              + FW_VERSION + "\"" +
                ",\"uptime_s\":"          + String(now / 1000) +
                ",\"rssi\":"              + String(WiFi.RSSI()) +
                ",\"ssid\":\""            + jsonEscape(WiFi.SSID()) + "\"" +
                ",\"channel\":"           + String(WiFi.channel()) +
                ",\"wifi_rank\":"         + String(wifiIndex + 1) +
                ",\"wifi_networks\":"     + String(WIFI_NETWORK_COUNT) +
                ",\"ip\":\""              + WiFi.localIP().toString() + "\"" +
                ",\"wifi_drops\":"        + String(wifiDropCount) +
                ",\"last_drop_reason\":\"" + (wifiDropCount ? dropReasonText(lastDropReason) : String("")) + "\"" +
                ",\"last_drop_ago_s\":"   + String(dropAgo) +
                ",\"flowing\":"           + (waterFlowing ? "true" : "false") +
                ",\"session_s\":"         + String(sessionS) +
                ",\"session_liters\":"    + String(sessionLiters, 2) +
                ",\"outbox\":"            + String(outCount) +
                ",\"free_heap\":"         + String(ESP.getFreeHeap()) +
                ",\"min_free_heap\":"     + String(ESP.getMinFreeHeap()) +
                ",\"reset_reason\":\""    + resetReasonText() + "\"" +
                ",\"cmd_listener\":"      + (cmdConnected ? "true" : "false");

  // Activity log entries since the last delivered heartbeat
  int sent = logCount;
  body += ",\"events\":[";
  for (int i = 0; i < sent; i++) {
    const LogEntry& e = activityLog[(logHead + i) % ACTIVITY_LOG_SIZE];
    if (i) body += ",";
    body += String("{\"type\":\"") + e.type + "\",\"at_uptime_s\":" + String(e.atS) +
            ",\"text\":\"" + jsonEscape(e.text) + "\"}";
  }
  body += "]}";

  if (sendOnce(MSG_API, body) != SEND_OK) {
    Console.println("[Heartbeat] Failed (not retried; activity log kept).");
    return;
  }

  for (int i = 0; i < sent; i++) {
    activityLog[logHead].text = "";
    logHead = (logHead + 1) % ACTIVITY_LOG_SIZE;
  }
  logCount -= sent;
}

void handleHeartbeat() {
  if (WiFi.status() != WL_CONNECTED) return;
  unsigned long now = millis();
  if (heartbeatSent && now - lastHeartbeat < HEARTBEAT_INTERVAL_MS) return;
  heartbeatSent = true;
  lastHeartbeat = now;
  sendHeartbeat();
}

String statusText() {
  unsigned long now = millis();
  int rssi = WiFi.RSSI();

  String text = "📶 Water Monitor v" + String(FW_VERSION) + " — online\n"
                "Wi-Fi: " + networkLabel() + " · ch " + String(WiFi.channel()) + "\n"
                "Signal: " + String(rssi) + " dBm (" + signalQuality(rssi) + ")"
                " · IP " + WiFi.localIP().toString() + "\n"
                "Uptime: " + formatDuration(now / 1000) +
                " · Wi-Fi drops: " + String(wifiDropCount);
  if (wifiDropCount > 0) {
    text += " (last: " + dropReasonText(lastDropReason) + ", " +
            formatDuration((now - lastDropTime) / 1000) + " ago)";
  }

  text += "\nWater: ";
  if (waterFlowing) {
    text += "flowing " + formatDuration((now - sessionStartTime) / 1000) + ", " +
            String(sessionTotalPulses / PULSES_PER_LITER, 1) + " L";
  } else {
    text += "idle";
  }
  text += " · Outbox: " + String(outCount) +
          " · Free heap: " + String(ESP.getFreeHeap() / 1024) + " KB";
  return text;
}

// "https://ntfy.sh/topic" -> host "ntfy.sh", path "/topic"
void parseCmdUrl() {
  String url = NTFY_CMD_URL;
  int start = url.indexOf("://");
  start = (start < 0) ? 0 : start + 3;
  int slash = url.indexOf('/', start);
  cmdHost = url.substring(start, slash);
  cmdPath = url.substring(slash);
}

void closeCmd(const String& reason) {
  cmdClient.stop();
  cmdConnected   = false;
  cmdNextConnect = millis() + CMD_RECONNECT_MS;
  Console.println("[Cmd] Disconnected: " + reason);
}

void connectCmd() {
  cmdClient.setInsecure();
  if (!cmdClient.connect(cmdHost.c_str(), 443, HTTP_TIMEOUT_MS)) {
    cmdNextConnect = millis() + CMD_RECONNECT_MS;
    Console.println("[Cmd] Connect failed.");
    return;
  }

  String path = cmdPath + "/json";
  if (cmdLastId.length()) path += "?since=" + cmdLastId;

  // HTTP/1.0 so the stream isn't chunked: just one JSON object per line
  cmdClient.print("GET " + path + " HTTP/1.0\r\n"
                  "Host: " + cmdHost + "\r\n"
                  "User-Agent: water-monitor\r\n\r\n");

  cmdConnected    = true;
  cmdInBody       = false;
  cmdLine         = "";
  cmdLastActivity = millis();
  Console.println("[Cmd] Listening for commands.");
}

void runCommand(const String& command) {
  Console.println("[Cmd] Received: " + command);
  logActivity("command", "\"" + command + "\" command received");

  if (command == "status") {
    sendOnce(MSG_STATUS, statusText());
  } else if (command == "ping") {
    sendOnce(MSG_STATUS, "🏓 Pong · uptime " + formatDuration(millis() / 1000));
  } else {
    Console.println("[Cmd] Unknown command, ignored.");
  }
}

void handleCmdLine(const String& line) {
  if (!cmdInBody) {
    if (line.startsWith("HTTP/") && line.indexOf(" 200") < 0) {
      closeCmd(line);
    } else if (line.length() == 0) {
      cmdInBody = true;
    }
    return;
  }

  String event = jsonString(line, "event");
  if (event == "open") {
    cmdServerTime = jsonNumber(line, "time");
    return;
  }
  if (event != "message") return;  // keepalive

  String id = jsonString(line, "id");
  if (id.length()) cmdLastId = id;

  // On reconnect ntfy replays messages we missed; skip stale ones
  unsigned long sentAt = jsonNumber(line, "time");
  if (cmdServerTime && sentAt + CMD_MAX_AGE_SECONDS < cmdServerTime) {
    Console.println("[Cmd] Skipping old command.");
    return;
  }

  String command = jsonString(line, "message");
  command.trim();
  command.toLowerCase();
  runCommand(command);
}

// Reads whatever has arrived without waiting, so flow sampling never stalls
void handleCommands() {
  if (WiFi.status() != WL_CONNECTED) {
    if (cmdConnected) closeCmd("Wi-Fi down");
    return;
  }

  unsigned long now = millis();
  if (!cmdConnected) {
    if ((long)(now - cmdNextConnect) >= 0) connectCmd();
    return;
  }

  if (!cmdClient.connected() && !cmdClient.available()) {
    closeCmd("closed by server");
    return;
  }
  if (now - cmdLastActivity > CMD_KEEPALIVE_TIMEOUT_MS) {
    closeCmd("no keepalive");
    return;
  }

  while (cmdConnected && cmdClient.available()) {
    char c = cmdClient.read();
    cmdLastActivity = now;
    if (c == '\n') {
      handleCmdLine(cmdLine);
      cmdLine = "";
    } else if (c != '\r' && cmdLine.length() < CMD_MAX_LINE) {
      cmdLine += c;
    }
  }
}

// ------------------------------------------------------------
// Flow state machine
// ------------------------------------------------------------

void resetStartCandidate() {
  flowDetectedCount  = 0;
  pendingPulses      = 0;
  candidateStartTime = 0;
  startHalfLogged    = false;
  startMilestone     = 0;
}

void resetStopCandidate() {
  noFlowCount       = 0;
  resumeFlowSeconds = 0;
  stopHalfLogged    = false;
  stopMilestone     = 0;
}

void startSession(unsigned long now) {
  waterFlowing = true;

  // Session starts at the first candidate sample and includes the pulses
  // counted during the confirmation window.
  sessionStartTime   = candidateStartTime ? candidateStartTime : now;
  sessionTotalPulses = pendingPulses;
  lastFlowTime       = now;

  float windowMin = (now - sessionStartTime) / 60000.0f;
  float startLpm  = windowMin > 0 ? (pendingPulses / PULSES_PER_LITER) / windowMin : 0;

  pauseCount      = 0;
  pausedSeconds   = 0;
  longFlowAlerted = false;

  resetStartCandidate();
  resetStopCandidate();

  Console.println("==================================");
  Console.println("Water started!");
  Console.println("==================================");

  debugLog("Flow confirmed - Water started!");

  sendWaterStartEvent(startLpm);
  enqueueImportant(MSG_NTFY,
    "🚰 Water supply has started\n"
    "📊 Flow: " + String(startLpm, 1) + " L/min");
}

void endSession() {
  waterFlowing = false;

  // Duration runs from first candidate sample to the last sample with flow,
  // so the no-flow confirmation tail isn't counted.
  unsigned long durationSeconds = (lastFlowTime - sessionStartTime) / 1000;
  unsigned long activeSeconds = durationSeconds > pausedSeconds
                                  ? durationSeconds - pausedSeconds
                                  : durationSeconds;
  float totalLiters = sessionTotalPulses / PULSES_PER_LITER;
  // Average over time water was actually flowing (pauses excluded)
  float avgLpm = activeSeconds > 0 ? (totalLiters / activeSeconds) * 60.0f : 0.0f;

  Console.println("==================================");
  Console.println("Water stopped!");
  Console.printf("Duration: %lu sec | Paused: %lu sec (%d) | Volume: %.2f L | Avg: %.2f L/min\n",
                durationSeconds, pausedSeconds, pauseCount, totalLiters, avgLpm);
  Console.println("==================================");

  debugLog("Stop confirmed - Water stopped!");

  sendWaterStopEvent(totalLiters, durationSeconds);

  String summary = "🚱 Water supply has stopped\n"
                   "⏱️ Duration: " + formatDuration(durationSeconds) + "\n"
                   "💧 Total Volume: " + String(totalLiters, 1) + " L\n"
                   "📊 Avg Rate: " + String(avgLpm, 1) + " L/min";
  if (pauseCount > 0) {
    summary += "\n⏸️ Pauses: " + String(pauseCount) +
               " (" + formatDuration(pausedSeconds) + " total)";
  }
  enqueueImportant(MSG_NTFY, summary);

  resetStartCandidate();
  resetStopCandidate();
  sessionTotalPulses = 0;
}

// While idle: waiting to confirm a start
void handleIdleSample(unsigned long pulses, float rate, int secs,
                      unsigned long elapsed, unsigned long now) {
  if (rate >= MIN_PULSES_START) {
    if (flowDetectedCount == 0) {
      candidateStartTime = now - elapsed;  // beginning of this sample window
      pendingPulses = 0;
    }
    flowDetectedCount += secs;
    pendingPulses += pulses;

    logProgress("Flow candidate", flowDetectedCount, REQUIRED_FLOW_SECONDS,
                START_LOG_EVERY_N, startHalfLogged, startMilestone);
  } else {
    flowDetectedCount = max(0, flowDetectedCount - LEAK_RATE * secs);

    if (flowDetectedCount > 0) {
      pendingPulses += pulses;  // keep any trickle during an active candidate
    } else {
      resetStartCandidate();
    }
  }

  if (flowDetectedCount >= REQUIRED_FLOW_SECONDS) {
    startSession(now);
  }
}

// While flowing: waiting to confirm a stop
void handleFlowingSample(unsigned long pulses, float rate, int secs,
                         unsigned long elapsed, unsigned long now) {
  sessionTotalPulses += pulses;

  if (rate >= MIN_PULSES_SUSTAIN) {
    lastFlowTime = now;

    if (noFlowCount > 0) {
      // We're in a pause. Require sustained flow before calling it resumed;
      // a brief blip just holds the stop counter where it is.
      if (resumeFlowSeconds == 0) resumeStartTime = now - elapsed;
      resumeFlowSeconds += secs;

      if (resumeFlowSeconds >= RESUME_CONFIRM_SECONDS) {
        unsigned long pauseSecs = (resumeStartTime - pauseStartTime) / 1000;
        if (pauseSecs >= MIN_PAUSE_REPORT_SECONDS) {
          pauseCount++;
          pausedSeconds += pauseSecs;
          debugLog("Flow resumed after " + formatDuration(pauseSecs) + " pause");
          logActivity("pause", "Flow resumed after " + formatDuration(pauseSecs) + " pause");
        }
        resetStopCandidate();
      }
    }
  } else {
    if (noFlowCount == 0) pauseStartTime = lastFlowTime;
    resumeFlowSeconds = 0;
    noFlowCount += secs;

    logProgress("Flow paused, confirming stop", noFlowCount, REQUIRED_NO_FLOW_SECONDS,
                STOP_LOG_EVERY_N, stopHalfLogged, stopMilestone);
  }

  if (LONG_FLOW_ALERT_SECONDS > 0 && !longFlowAlerted &&
      (now - sessionStartTime) / 1000 >= LONG_FLOW_ALERT_SECONDS) {
    longFlowAlerted = true;
    float litersSoFar = sessionTotalPulses / PULSES_PER_LITER;
    logActivity("alert", "Water running for " + formatDuration(LONG_FLOW_ALERT_SECONDS) +
                         ", " + String(litersSoFar, 1) + " L so far");
    enqueueImportant(MSG_ALERT,
      "⚠️ Water has been running for " + formatDuration(LONG_FLOW_ALERT_SECONDS) +
      "\n💧 " + String(litersSoFar, 1) + " L so far. Check for overflow or a leak.");
  }

  if (noFlowCount >= REQUIRED_NO_FLOW_SECONDS) {
    endSession();
  }
}

// ------------------------------------------------------------
// Setup / Loop
// ------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  Console.println("ESP32 booting...");
  Console.printf("Reset reason: %s\n", resetReasonText());

  statusAction = String("http, Status, ") + NTFY_CMD_URL + ", body=status";
  parseCmdUrl();

  bootId = String(esp_random(), HEX);
  logActivity("boot", "Booted v" + String(FW_VERSION) + " · reset: " + resetReasonText());

  pinMode(FLOW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), pulseISR, FALLING);

  // Non-blocking: flow monitoring starts right away, and notifications
  // wait in the outbox until Wi-Fi is up.
  beginWiFi();

  noInterrupts();
  pulseCount = 0;
  interrupts();
  lastCheck = millis();
}

void loop() {
  checkWiFiConnection();

  unsigned long now = millis();
  unsigned long elapsed = now - lastCheck;

  if (elapsed >= 1000) {
    // Advance by whole seconds so leftover milliseconds carry over
    int secs = elapsed / 1000;
    lastCheck += (unsigned long)secs * 1000UL;

    noInterrupts();
    unsigned long pulses = pulseCount;
    pulseCount = 0;
    interrupts();

    // Normalize to pulses/second so a delayed sample (e.g. after an HTTP
    // call) is judged by its real rate and counts for the time it covers.
    float rate = pulses * 1000.0f / elapsed;

    Console.printf("Pulses: %lu in %lu ms (%.1f/sec)\n", pulses, elapsed, rate);

    if (waterFlowing) {
      handleFlowingSample(pulses, rate, secs, elapsed, now);
    } else {
      handleIdleSample(pulses, rate, secs, elapsed, now);
    }
  }

  processOutbox();
  processDebugQueue();
  handleHeartbeat();
  handleCommands();
  handleTelnet();

  // Only accept updates while idle, so a flash + reboot never cuts a
  // session in half. While water flows, the IDE upload just fails to connect.
  if (otaStarted && !waterFlowing) {
    ArduinoOTA.handle();
  }
}
