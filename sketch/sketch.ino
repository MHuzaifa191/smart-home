#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_system.h>
#include <ArduinoOTA.h>
#include "secrets.h"  // WIFI_SSID, WIFI_PASSWORD, API_URL, API_PASSWORD, NTFY_URL, DEBUG_NTFY_URL, OTA_PASSWORD

// Types declared at the top to avoid Arduino pre-compiler prototype errors
struct Header {
  const char* key;
  const char* value;
};

enum MsgKind : uint8_t { MSG_API, MSG_NTFY, MSG_ALERT, MSG_DEBUG };
enum SendResult : uint8_t { SEND_OK, SEND_RETRY, SEND_DROP };

struct OutMsg {
  MsgKind  kind;
  String   body;
  uint16_t attempts;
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
const char* FW_VERSION   = "1.2.3";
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
// The core's auto-reconnect doesn't always bring the link back, so nudge it
// ourselves. Long enough not to cut off a connect attempt in progress.
const unsigned long WIFI_RETRY_INTERVAL_MS = 10000;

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
// First disconnect reason since the last connect (set from the Wi-Fi event task)
volatile uint8_t wifiDropReason   = 0;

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

// ------------------------------------------------------------
// HTTP (single attempt; retries are handled by the outbox)
// ------------------------------------------------------------

SendResult sendOnce(MsgKind kind, const String& body) {
  const char* url;
  Header headers[3];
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
      break;
    case MSG_ALERT:
      url = NTFY_URL;
      headers[n++] = {"Title", "Water Supply Alert"};
      headers[n++] = {"Priority", "urgent"};
      headers[n++] = {"Tags", "warning"};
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

  int code = http.POST(body);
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
    debugLog(failedKind == MSG_API ? "API message dropped after retries"
                                   : "ntfy message dropped after retries");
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

void beginWiFi() {
  WiFi.onEvent(onWiFiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWiFiAttemptTime = millis();
  Console.println("[WiFi] Connecting...");
}

void checkWiFiConnection() {
  bool connected = (WiFi.status() == WL_CONNECTED);
  unsigned long now = millis();

  if (connected) {
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      uint8_t dropReason = wifiDropReason;
      wifiDropReason = 0;
      String ip = WiFi.localIP().toString();
      Console.println("[WiFi] Connected. IP: " + ip);

      if (!otaStarted) setupOTA();
      if (!telnetStarted) setupTelnet();

      if (!bootAnnounced) {
        bootAnnounced = true;
        enqueueImportant(MSG_NTFY,
          "🟢 ESP32 Water Monitor Online\n"
          "IP: " + ip + "\n"
          "Firmware: v" + String(FW_VERSION) + "\n"
          "Reset reason: " + String(resetReasonText()));
      } else {
        debugLog("WiFi back after " + formatDuration((now - wifiLostTime) / 1000) +
                 " (dropped: " + String(dropReason) + " " +
                 WiFi.disconnectReasonName((wifi_err_reason_t)dropReason) + ")");
      }
    }
    return;
  }

  if (wifiWasConnected) {
    wifiWasConnected = false;
    wifiLostTime = now;
    lastWiFiAttemptTime = now;
    Console.println("[WiFi] Connection lost. Auto-reconnect running...");
    return;
  }

  if (now - lastWiFiAttemptTime >= WIFI_RETRY_INTERVAL_MS) {
    lastWiFiAttemptTime = now;
    Console.println("[WiFi] Still disconnected. Nudging reconnect...");
    WiFi.reconnect();
  }
}

// ------------------------------------------------------------
// Events
// ------------------------------------------------------------

void sendWaterStartEvent() {
  String body = String("{\"event\":\"water_started\",\"password\":\"") +
                API_PASSWORD + "\"}";
  enqueueImportant(MSG_API, body);
}

void sendWaterStopEvent(float totalLiters, unsigned long durationSeconds) {
  String body = String("{\"event\":\"water_stopped\",\"password\":\"") + API_PASSWORD + "\"" +
                ",\"total_liters\":"     + String(totalLiters, 2) +
                ",\"duration_seconds\":" + String(durationSeconds) +
                ",\"paused_seconds\":"   + String(pausedSeconds) +
                ",\"pause_count\":"      + String(pauseCount) + "}";
  enqueueImportant(MSG_API, body);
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

  sendWaterStartEvent();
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
  handleTelnet();

  // Only accept updates while idle, so a flash + reboot never cuts a
  // session in half. While water flows, the IDE upload just fails to connect.
  if (otaStarted && !waterFlowing) {
    ArduinoOTA.handle();
  }
}
