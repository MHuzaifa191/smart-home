#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

// Declare struct at top to avoid Arduino pre-compiler errors
struct Header {
  const char* key;
  const char* value;
};

const char* WIFI_SSID     = "***REMOVED***";
const char* WIFI_PASSWORD = "***REMOVED***";

const char* API_URL       = "***REMOVED***";
const char* NTFY_URL      = "***REMOVED***";
const char* DEBUG_NTFY_URL= "***REMOVED***";

#define FLOW_PIN 4

// YF-S201 Sensor Calibration Constant
const float PULSES_PER_LITER = 450.0;

// Retry Configuration for important HTTP POST Requests (API + main ntfy)
const int MAX_RETRIES     = 5;
const int RETRY_DELAY_MS  = 1000;

// --- Debug notification queue ---
// Debug messages are queued and sent one at a time (single attempt, no
// retries) with a minimum gap, so logging never stalls flow detection for long
// and doesn't trip ntfy rate limits.
const int DEBUG_QUEUE_SIZE = 10;
const unsigned long DEBUG_SEND_INTERVAL_MS = 3000;
String debugQueue[DEBUG_QUEUE_SIZE];
int debugHead  = 0;
int debugCount = 0;
unsigned long lastDebugSend = 0;

volatile unsigned long pulseCount = 0;

bool waterFlowing = false;
unsigned long lastCheck = 0;

// Wi-Fi Reconnection Timing Variables
unsigned long lastWiFiAttemptTime = 0;
const unsigned long WIFI_RETRY_INTERVAL_MS = 300000; // 5 minutes
bool wifiWasConnected = false;

// Session Tracking Variables
unsigned long sessionTotalPulses = 0;
unsigned long sessionStartTime   = 0;
unsigned long lastFlowTime       = 0;

// Candidate (pre-confirmation) tracking
unsigned long pendingPulses      = 0;
unsigned long candidateStartTime = 0;

// --- Flow detection thresholds (pulses per second) ---
// Higher bar to CONFIRM flow has started (rules out brief taps/noise)
const int MIN_PULSES_START   = 10;
// Lower bar to consider water STILL flowing once it has started
const int MIN_PULSES_SUSTAIN = 3;

const int REQUIRED_FLOW_SECONDS    = 60;
const int REQUIRED_NO_FLOW_SECONDS = 30;

// How fast the debounce counters "leak" back down on a contrary reading.
const int LEAK_RATE = 2;

// Progress debug log every N seconds of counter progress (plus one halfway log)
const int DEBUG_LOG_EVERY_N = 10;

int flowDetectedCount = 0;
int noFlowCount = 0;

// Progress-logging state (prevents duplicate logs when counters leak and re-climb)
bool startHalfLogged = false;
bool stopHalfLogged  = false;
int  startMilestone  = 0;
int  stopMilestone   = 0;

void IRAM_ATTR pulseISR() {
  pulseCount++;
}

// ------------------------------------------------------------
// Wi-Fi
// ------------------------------------------------------------

// Non-blocking Wi-Fi check for loop(). Never waits; auto-reconnect does the
// work in the background, and we nudge it every 5 minutes if still down.
void checkWiFiConnection() {
  bool connected = (WiFi.status() == WL_CONNECTED);
  unsigned long now = millis();

  if (connected) {
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      Serial.println("[WiFi] Reconnected. IP: " + WiFi.localIP().toString());
    }
    return;
  }

  if (wifiWasConnected) {
    wifiWasConnected = false;
    Serial.println("[WiFi] Connection lost. Triggering reconnect...");
    WiFi.reconnect();
    lastWiFiAttemptTime = now;
    return;
  }

  if (now - lastWiFiAttemptTime >= WIFI_RETRY_INTERVAL_MS) {
    lastWiFiAttemptTime = now;
    Serial.println("[WiFi] Still disconnected. Triggering reconnect...");
    WiFi.reconnect();
  }
}

// Initial connection attempt loop during setup() - retries every 5 mins
void connectToWiFi() {
  int attempt = 0;

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  while (WiFi.status() != WL_CONNECTED) {
    attempt++;
    Serial.printf("\n[WiFi] Connecting to Wi-Fi (Attempt %d)...\n", attempt);

    WiFi.disconnect(true, true);
    delay(500);

    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    int timeout = 0;
    while (WiFi.status() != WL_CONNECTED && timeout < 20) { // up to 10s
      delay(500);
      Serial.print(".");
      timeout++;
    }

    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("\n[WiFi] Connection attempt failed. Waiting 5 minutes before retrying...");
      for (int i = 0; i < 300; i++) {
        delay(1000);
      }
    }
  }

  wifiWasConnected = true;

  Serial.println("\n==================================");
  Serial.println("WiFi Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.println("==================================");
}

// ------------------------------------------------------------
// HTTP
// ------------------------------------------------------------

bool postWithRetry(
  const char* url,
  const String& payload,
  const Header headers[],
  size_t headerCount,
  int maxRetries
) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[HTTP] WiFi not connected. Skipping request.");
    return false;
  }

  for (int attempt = 1; attempt <= maxRetries; attempt++) {

    if (attempt > 1) {
      Serial.printf("[HTTP] Retrying request (%d/%d)...\n", attempt, maxRetries);
      delay(RETRY_DELAY_MS);
    }

    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient http;

    if (!http.begin(client, url)) {
      Serial.println("[HTTP] Failed to initialize connection.");
      continue;
    }

    for (size_t i = 0; i < headerCount; i++) {
      http.addHeader(headers[i].key, headers[i].value);
    }

    int httpCode = http.POST(payload);

    Serial.printf("[HTTP] POST %s | Attempt %d/%d | Code: %d\n",
                  url, attempt, maxRetries, httpCode);

    if (httpCode > 0) {
      Serial.println("[HTTP] Response:");
      Serial.println(http.getString());
    } else {
      Serial.print("[HTTP] Network error: ");
      Serial.println(http.errorToString(httpCode));
    }

    if (httpCode >= 200 && httpCode < 300) {
      Serial.println("[HTTP] Request successful.");
      http.end();
      return true;
    }

    // Don't retry permanent client errors
    if (httpCode >= 400 && httpCode < 500 &&
        httpCode != 408 &&
        httpCode != 429) {
      Serial.println("[HTTP] Permanent client error. Not retrying.");
      http.end();
      return false;
    }

    Serial.println("[HTTP] Request failed. Will retry if attempts remain.");
    http.end();
  }

  Serial.println("[HTTP] All retry attempts failed.");
  return false;
}

// ------------------------------------------------------------
// Debug logging (queued, rate-limited, single attempt)
// ------------------------------------------------------------

void enqueueDebug(const String& message) {
  if (debugCount == DEBUG_QUEUE_SIZE) {
    // Queue full: drop the oldest message
    debugHead = (debugHead + 1) % DEBUG_QUEUE_SIZE;
    debugCount--;
  }
  int tail = (debugHead + debugCount) % DEBUG_QUEUE_SIZE;
  debugQueue[tail] = message;
  debugCount++;
}

// Sends at most one queued debug message per DEBUG_SEND_INTERVAL_MS
void processDebugQueue() {
  if (debugCount == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastDebugSend < DEBUG_SEND_INTERVAL_MS) return;

  String message = debugQueue[debugHead];
  debugQueue[debugHead] = "";
  debugHead = (debugHead + 1) % DEBUG_QUEUE_SIZE;
  debugCount--;
  lastDebugSend = millis();

  Header headers[] = {
    {"Title", "Water Debug"},
    {"Priority", "default"},
    {"Tags", "bug"}
  };

  if (!postWithRetry(DEBUG_NTFY_URL, message, headers, 3, 1)) {
    Serial.println("[Debug] Failed to send debug notification (dropped).");
  }
}

void debugLog(const String& message) {
  Serial.println(message);
  enqueueDebug(message);
}

// Logs debounce progress once at halfway and once per new N-second milestone.
// Won't repeat a log if the counter leaks down and climbs back up.
void logProgress(const char* label, int count, int required,
                 bool& halfLogged, int& lastMilestone) {
  if (count >= required) return;

  int milestone = (count / DEBUG_LOG_EVERY_N) * DEBUG_LOG_EVERY_N;
  String progress = " (" + String(count) + "/" + String(required) + ")";

  if (!halfLogged && count >= required / 2) {
    halfLogged = true;
    if (milestone > lastMilestone) lastMilestone = milestone;
    debugLog(String(label) + " halfway" + progress);
  } else if (milestone > 0 && milestone > lastMilestone) {
    lastMilestone = milestone;
    debugLog(String(label) + " detected" + progress);
  }
}

// ------------------------------------------------------------
// Notifications / API
// ------------------------------------------------------------

void sendNtfyNotification(const String& message) {
  Header headers[] = {
    {"Title", "Water Supply"},
    {"Priority", "high"},
    {"Tags", "droplet"}
  };

  if (!postWithRetry(NTFY_URL, message, headers, 3, MAX_RETRIES)) {
    debugLog("ntfy notification failed after retries");
  }
}

void sendWaterStartEvent() {
  Header headers[] = {
    {"Content-Type", "application/json"}
  };

  String body = R"({
    "event":"water_started",
    "password":"***REMOVED***"
  })";

  Serial.println("Sending API request (Water Started)...");

  if (!postWithRetry(API_URL, body, headers, 1, MAX_RETRIES)) {
    debugLog("API failure on water_started event after retries");
  }
}

void sendWaterStopEvent(float totalLiters, unsigned long durationSeconds) {
  Header headers[] = {
    {"Content-Type", "application/json"}
  };

  String body = "{\n"
                "  \"event\": \"water_stopped\",\n"
                "  \"password\": \"***REMOVED***\",\n"
                "  \"total_liters\": " + String(totalLiters, 2) + ",\n"
                "  \"duration_seconds\": " + String(durationSeconds) + "\n"
                "}";

  debugLog("Sending API request (Water Stopped)...");

  if (!postWithRetry(API_URL, body, headers, 1, MAX_RETRIES)) {
    debugLog("API failure on water_stopped event after retries");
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
  noFlowCount    = 0;
  stopHalfLogged = false;
  stopMilestone  = 0;
}

void startSession(unsigned long now) {
  waterFlowing = true;

  // Session starts at the first candidate sample, not at confirmation,
  // and includes the real pulses counted during the confirmation window.
  sessionStartTime   = candidateStartTime ? candidateStartTime : now;
  sessionTotalPulses = pendingPulses;
  lastFlowTime       = now;

  resetStartCandidate();
  resetStopCandidate();

  Serial.println("==================================");
  Serial.println("Water started!");
  Serial.println("==================================");

  debugLog("Flow confirmed - Water started!");

  sendWaterStartEvent();
  sendNtfyNotification("🚰 Water supply has started");
}

void endSession() {
  waterFlowing = false;

  // Duration runs from first candidate sample to the last sample with flow,
  // so the 30s no-flow confirmation tail isn't counted.
  unsigned long durationSeconds = (lastFlowTime - sessionStartTime) / 1000;
  float totalLiters = sessionTotalPulses / PULSES_PER_LITER;
  float avgLpm = durationSeconds > 0 ? (totalLiters / durationSeconds) * 60.0 : 0.0;

  Serial.println("==================================");
  Serial.println("Water stopped!");
  Serial.printf("Duration: %lu sec | Total Volume: %.2f L | Avg Rate: %.2f L/min\n",
                durationSeconds, totalLiters, avgLpm);
  Serial.println("==================================");

  debugLog("Stop confirmed - Water stopped!");

  sendWaterStopEvent(totalLiters, durationSeconds);

  String summaryMsg = "🚱 Water supply has stopped\n"
                      "⏱️ Duration: " + String(durationSeconds) + " sec\n"
                      "💧 Total Volume: " + String(totalLiters, 2) + " L\n"
                      "📊 Avg Rate: " + String(avgLpm, 1) + " L/min";

  sendNtfyNotification(summaryMsg);

  resetStartCandidate();
  resetStopCandidate();
  sessionTotalPulses = 0;
}

// Sample handling while idle (waiting to confirm a start)
void handleIdleSample(unsigned long pulses, float rate, int secs,
                      unsigned long elapsed, unsigned long now) {
  if (rate >= MIN_PULSES_START) {
    if (flowDetectedCount == 0) {
      candidateStartTime = now - elapsed; // beginning of this sample window
      pendingPulses = 0;
    }
    flowDetectedCount += secs;
    pendingPulses += pulses;

    logProgress("Flow candidate", flowDetectedCount, REQUIRED_FLOW_SECONDS,
                startHalfLogged, startMilestone);
  } else {
    flowDetectedCount = max(0, flowDetectedCount - LEAK_RATE * secs);

    if (flowDetectedCount > 0) {
      pendingPulses += pulses; // keep any trickle during an active candidate
    } else {
      resetStartCandidate();
    }
  }

  if (flowDetectedCount >= REQUIRED_FLOW_SECONDS) {
    startSession(now);
  }
}

// Sample handling while water is flowing (waiting to confirm a stop)
void handleFlowingSample(unsigned long pulses, float rate, int secs,
                         unsigned long now) {
  sessionTotalPulses += pulses;

  if (rate >= MIN_PULSES_SUSTAIN) {
    lastFlowTime = now;
    noFlowCount = max(0, noFlowCount - LEAK_RATE * secs);
    if (noFlowCount == 0) {
      stopHalfLogged = false;
      stopMilestone  = 0;
    }
  } else {
    noFlowCount += secs;
    logProgress("Stop candidate", noFlowCount, REQUIRED_NO_FLOW_SECONDS,
                stopHalfLogged, stopMilestone);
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

  pinMode(FLOW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), pulseISR, FALLING);

  Serial.println("ESP32 booting...");

  connectToWiFi();

  debugLog("WiFi connected! IP Address: " + WiFi.localIP().toString());

  sendNtfyNotification(
    "🟢 ESP32 Water Monitor Online\nIP: " + WiFi.localIP().toString()
  );

  // Discard pulses that piled up while connecting, and start sampling fresh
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
    // Advance by whole seconds so leftover milliseconds carry to the next sample
    int secs = elapsed / 1000;
    lastCheck += (unsigned long)secs * 1000UL;

    noInterrupts();
    unsigned long pulses = pulseCount;
    pulseCount = 0;
    interrupts();

    // Normalize to pulses/second so a delayed sample (e.g. after an HTTP call)
    // is judged by its real rate and counts for the real time it covers.
    float rate = pulses * 1000.0f / elapsed;

    Serial.printf("Pulses: %lu in %lu ms (%.1f/sec)\n", pulses, elapsed, rate);

    if (waterFlowing) {
      handleFlowingSample(pulses, rate, secs, now);
    } else {
      handleIdleSample(pulses, rate, secs, elapsed, now);
    }
  }

  processDebugQueue();
}
