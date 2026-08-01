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

// Retry Configuration
const int MAX_RETRIES     = 3;      
const int RETRY_DELAY_MS  = 1000;   

volatile unsigned long pulseCount = 0;

bool waterFlowing = false;
unsigned long lastCheck = 0;

// Session Tracking Variables
unsigned long sessionTotalPulses = 0;
unsigned long sessionStartTime = 0;

const int MIN_PULSES = 5;
const int REQUIRED_FLOW_SECONDS = 10;
const int REQUIRED_NO_FLOW_SECONDS = 5;

int flowDetectedCount = 0;
int noFlowCount = 0;

void IRAM_ATTR pulseISR() {
  pulseCount++;
}

// Generic HTTP POST helper with retry logic
bool postWithRetry(const char* url, const String& payload, const Header headers[], size_t headerCount) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected!");
    return false;
  }

  int attempt = 0;
  bool success = false;

  while (attempt < MAX_RETRIES && !success) {
    attempt++;
    if (attempt > 1) {
      Serial.printf("Retrying request (%d/%d)...\n", attempt, MAX_RETRIES);
      delay(RETRY_DELAY_MS);
    }

    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient http;
    if (!http.begin(client, url)) {
      Serial.println("Failed to initialize connection.");
      continue;
    }

    for (size_t i = 0; i < headerCount; i++) {
      http.addHeader(headers[i].key, headers[i].value);
    }

    int httpCode = http.POST(payload);
    Serial.printf("POST to %s | Attempt %d | Code: %d\n", url, attempt, httpCode);

    if (httpCode >= 200 && httpCode < 300) {
      Serial.println("Response: " + http.getString());
      success = true;
    } else {
      Serial.print("HTTP Error: ");
      Serial.println(httpCode > 0 ? String(httpCode) : http.errorToString(httpCode));
    }

    http.end();
  }

  return success;
}

void sendDebugNotification(const String& message) {
  Header headers[] = {
    {"Title", "Water Debug"},
    {"Priority", "default"},
    {"Tags", "bug"}
  };
  postWithRetry(DEBUG_NTFY_URL, message, headers, 3);
}

void debugLog(const String& message) {
  Serial.println(message);
  sendDebugNotification(message);
}

void sendNtfyNotification(const String& message) {
  Header headers[] = {
    {"Title", "Water Supply"},
    {"Priority", "high"},
    {"Tags", "droplet"}
  };

  if (!postWithRetry(NTFY_URL, message, headers, 3)) {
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
  debugLog("Sending API request (Water Started)...");

  if (!postWithRetry(API_URL, body, headers, 1)) {
    debugLog("API failure on water_started event after retries");
  }
}

void sendWaterStopEvent(float totalLiters, unsigned long durationSeconds) {
  Header headers[] = {
    {"Content-Type", "application/json"}
  };

  // Includes total volume (Liters) and session duration in the payload
  String body = "{\n"
                "  \"event\": \"water_stopped\",\n"
                "  \"password\": \"***REMOVED***\",\n"
                "  \"total_liters\": " + String(totalLiters, 2) + ",\n"
                "  \"duration_seconds\": " + String(durationSeconds) + "\n"
                "}";

  Serial.println("Sending API request (Water Stopped)...");
  debugLog("Sending API request (Water Stopped)...");

  if (!postWithRetry(API_URL, body, headers, 1)) {
    debugLog("API failure on water_stopped event after retries");
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(FLOW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), pulseISR, FALLING);

  Serial.println("ESP32 booting...");
  Serial.print("Connecting to WiFi");

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("==================================");
  Serial.println("WiFi Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.println("==================================");

  debugLog("WiFi connected!");
  debugLog("IP Address: " + WiFi.localIP().toString());

  sendNtfyNotification(
    "🟢 ESP32 Water Monitor Online\nIP: " + WiFi.localIP().toString()
  );
}

void loop() {
  if (millis() - lastCheck >= 1000) {
    lastCheck = millis();

    noInterrupts();
    unsigned long pulses = pulseCount;
    pulseCount = 0;
    interrupts();

    Serial.print("Pulses/sec: ");
    Serial.println(pulses);

    // Accumulate total session pulses when water is actively flowing
    if (waterFlowing) {
      sessionTotalPulses += pulses;
    }

    if (pulses >= MIN_PULSES) {
      flowDetectedCount++;
      noFlowCount = 0;

      if (!waterFlowing) {
        if (flowDetectedCount % 5 == 0 && flowDetectedCount < REQUIRED_FLOW_SECONDS) {
          debugLog("Flow candidate detected (" + String(flowDetectedCount) + "/" + String(REQUIRED_FLOW_SECONDS) + ")");
        }
      }
    } else {
      noFlowCount++;
      flowDetectedCount = 0;

      if (waterFlowing) {
        if (noFlowCount % 5 == 0 && noFlowCount < REQUIRED_NO_FLOW_SECONDS) {
          debugLog("Stop candidate detected (" + String(noFlowCount) + "/" + String(REQUIRED_NO_FLOW_SECONDS) + ")");
        }
      }
    }

    // --- WATER START EVENT ---
    if (!waterFlowing && flowDetectedCount >= REQUIRED_FLOW_SECONDS) {
      waterFlowing = true;
      sessionStartTime = millis();
      
      // Account for initial pulses accumulated during verification window
      sessionTotalPulses = flowDetectedCount * MIN_PULSES;

      Serial.println("==================================");
      Serial.println("Water started!");
      Serial.println("==================================");

      debugLog("Flow confirmed");
      debugLog("Water started!");

      sendWaterStartEvent();
      sendNtfyNotification("🚰 Water supply has started");

    // --- WATER STOP EVENT ---
    } else if (waterFlowing && noFlowCount >= REQUIRED_NO_FLOW_SECONDS) {
      waterFlowing = false;

      // Calculate session metrics
      unsigned long durationSeconds = (millis() - sessionStartTime) / 1000;
      float totalLiters = sessionTotalPulses / PULSES_PER_LITER;
      float avgLpm = durationSeconds > 0 ? (totalLiters / durationSeconds) * 60.0 : 0.0;

      Serial.println("==================================");
      Serial.println("Water stopped!");
      Serial.printf("Duration: %lu sec | Total Volume: %.2f L | Avg Rate: %.2f L/min\n", durationSeconds, totalLiters, avgLpm);
      Serial.println("==================================");

      debugLog("Stop confirmed");
      debugLog("Water stopped!");

      // Send API event with session volume data
      sendWaterStopEvent(totalLiters, durationSeconds);

      // Build notification summary string
      String summaryMsg = "🚱 Water supply has stopped\n"
                          "⏱️ Duration: " + String(durationSeconds) + " sec\n"
                          "💧 Total Volume: " + String(totalLiters, 2) + " L\n"
                          "📊 Avg Rate: " + String(avgLpm, 1) + " L/min";

      sendNtfyNotification(summaryMsg);
    }
  }
}