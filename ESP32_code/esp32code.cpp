#include <SPI.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include "time.h"
 #include <FS.h>
 #include <SPIFFS.h>

// ---- Pins and Config ----
#define RST_PIN 22
#define SS_PIN 21

const char* ssid = "OPPO";
const char* password = "123456789";

// WebSocket MQTT connection (matches your backend)
const char* websocketHost = "10.215.241.188"; // Local backend IP
const int   websocketPort = 3000; // Local backend HTTP port
const char* websocketPath = "/mqtt";

const char* roomNumber  = "202";
const char* building    = "main";
const char* floorNumber = "3"; // This maps to hotelId in your backend

// ---- NTP Config ----
const char* ntpServer1       = "pool.ntp.org";
const char* ntpServer2       = "time.nist.gov";
const char* ntpServer3       = "time.google.com";
const long  gmtOffset_sec    = 19800; // IST +5:30
const int   daylightOffset_sec = 0;
unsigned long lastSyncAttempt    = 0;
const unsigned long SYNC_INTERVAL = 3600000UL; // 1 hour
const int CURRENT_SENSOR_PIN = 34;
const unsigned long POWER_SAMPLE_INTERVAL = 15000;
unsigned long lastPowerSample = 0;
const float CURRENT_CALIBRATION = 30.0f;

// ---- RFID/WebSocket objects ----
MFRC522 mfrc522(SS_PIN, RST_PIN);
WebSocketsClient webSocket;

// ---- UIDs and Roles ----
struct UserAuth {
  byte uid[4];
  const char* role;
};

UserAuth users[] = {
  {{0xAF, 0x4D, 0x99, 0x1F}, "Maintenance"},
  {{0xBF, 0xD1, 0x07, 0x1F}, "Manager"},
  {{0xB2, 0xF9, 0x7C, 0x00}, "Guest"}
};
const int numUsers = sizeof(users) / sizeof(users[0]);

// ---- Presence Detection State ----
byte         presentCardUID[4] = {0};
int          presentUserIndex  = -1;
unsigned long checkedInTime    = 0;
bool         checkedIn         = false;
int          cardAbsentCount   = 0;
const int    CARD_ABSENT_THRESHOLD = 5;
bool         websocketConnected = false;

// ---- Offline Event Queue State ----
struct QueuedEvent {
  String type;
  String json;
};

const int   MAX_QUEUE_SIZE = 50;
QueuedEvent eventQueue[MAX_QUEUE_SIZE];
int         queueHead      = 0;
int         queueTail      = 0;
int         queueCount     = 0;
bool        storageReady   = false;
const char* QUEUE_FILE     = "/event_queue.txt";

// ---- Function prototypes ----
void setupSystem();
void connectWiFi();
bool syncTime();
String getTimestamp();
int  getUserIndex(byte *uid, byte length);
void cleanupRFID();
void connectWebSocket();
bool publishToMQTT(const char* type, const char* jsonData);
bool isCardPresent();
void webSocketEvent(WStype_t type, uint8_t * payload, size_t length);
void handleUnauthorizedAccess(const char* cardUID);
void initStorage();
void enqueueEvent(const char* type, const char* jsonData);
void processEventQueue();
float readCurrent();

void setup() {
  Serial.begin(115200);
  delay(100);
  SPI.begin();
  mfrc522.PCD_Init();
  initStorage();
  
  setupSystem();
}

void loop() {
  // Maintain connections
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  }

  // Process any queued events when online
  processEventQueue();

  unsigned long now = millis();
  if (now - lastPowerSample >= POWER_SAMPLE_INTERVAL) {
    lastPowerSample = now;
    float current = readCurrent();
    DynamicJsonDocument powerDoc(256);
    powerDoc["current"] = current;
    powerDoc["timestamp"] = getTimestamp();
    String powerJson;
    serializeJson(powerDoc, powerJson);
    enqueueEvent("power", powerJson.c_str());
  }

  // Periodic time sync
  if (millis() - lastSyncAttempt > SYNC_INTERVAL) {
    if (WiFi.status() == WL_CONNECTED && syncTime()) {
      lastSyncAttempt = millis();
    }
  }

  // ---- Continuous Card Presence Detection ----
  if (isCardPresent()) {
    cardAbsentCount = 0;

    if (!checkedIn) {
      int userIdx = getUserIndex(mfrc522.uid.uidByte, mfrc522.uid.size);
      
      char cardUID[9];
      snprintf(cardUID, sizeof(cardUID),
               "%02X%02X%02X%02X",
               mfrc522.uid.uidByte[0],
               mfrc522.uid.uidByte[1],
               mfrc522.uid.uidByte[2],
               mfrc522.uid.uidByte[3]);

      if (userIdx != -1) {
        // Authorized user - check in
        String role = users[userIdx].role;
        
        DynamicJsonDocument doc(512);
        doc["card_uid"] = cardUID;
        doc["role"] = role;
        doc["check_in"] = getTimestamp();
        doc["room"] = roomNumber;
        
        String jsonString;
        serializeJson(doc, jsonString);
        
        enqueueEvent("attendance", jsonString.c_str());
        Serial.printf("%s Checked IN at %s\n", role.c_str(), getTimestamp().c_str());

        memcpy(presentCardUID, mfrc522.uid.uidByte, 4);
        presentUserIndex = userIdx;
        checkedInTime = millis();
        checkedIn = true;
      } else {
        // Unauthorized access attempt
        handleUnauthorizedAccess(cardUID);
      }
    }
  } else {
    cardAbsentCount++;

    if (checkedIn && cardAbsentCount >= CARD_ABSENT_THRESHOLD) {
      if (presentUserIndex != -1) {
        String role = users[presentUserIndex].role;
        unsigned long duration = (millis() - checkedInTime) / 1000;
        
        char cardUID[9];
        snprintf(cardUID, sizeof(cardUID),
                 "%02X%02X%02X%02X",
                 presentCardUID[0],
                 presentCardUID[1],
                 presentCardUID[2],
                 presentCardUID[3]);

        DynamicJsonDocument doc(512);
        doc["card_uid"] = cardUID;
        doc["role"] = role;
        doc["check_out"] = getTimestamp();
        doc["duration"] = duration;
        doc["room"] = roomNumber;
        
        String jsonString;
        serializeJson(doc, jsonString);
        
        enqueueEvent("attendance", jsonString.c_str());
        Serial.printf("%s Checked OUT at %s (duration: %lu seconds)\n",
                      role.c_str(), getTimestamp().c_str(), duration);
      }

      // Reset state
      checkedIn = false;
      presentUserIndex = -1;
      checkedInTime = 0;
      memset(presentCardUID, 0, sizeof(presentCardUID));
      cardAbsentCount = 0;
    }
  }

  delay(100);
}

void handleUnauthorizedAccess(const char* cardUID) {
  DynamicJsonDocument doc(512);
  doc["card_uid"] = cardUID;
  doc["role"] = "Unknown";
  doc["denial_reason"] = "Unauthorized card";
  doc["attempted_at"] = getTimestamp();
  doc["room"] = roomNumber;
  
  String jsonString;
  serializeJson(doc, jsonString);
  
  enqueueEvent("denied_access", jsonString.c_str());
  Serial.printf("DENIED ACCESS: Unknown card %s at %s\n", cardUID, getTimestamp().c_str());
  
  // Also send security alert
  DynamicJsonDocument alertDoc(512);
  alertDoc["card_uid"] = cardUID;
  alertDoc["role"] = "Security";
  alertDoc["alert_message"] = "Unauthorized access attempt detected";
  alertDoc["triggered_at"] = getTimestamp();
  alertDoc["room"] = roomNumber;
  
  String alertString;
  serializeJson(alertDoc, alertString);
  
  enqueueEvent("alerts", alertString.c_str());
}

bool isCardPresent() {
  byte bufferATQA[2];
  byte bufferSize = sizeof(bufferATQA);

  MFRC522::StatusCode result = mfrc522.PICC_REQA_or_WUPA(
    MFRC522::PICC_CMD_WUPA, bufferATQA, &bufferSize);

  if (result == MFRC522::STATUS_OK) {
    if (mfrc522.PICC_ReadCardSerial()) {
      return true;
    }
  }

  mfrc522.PICC_HaltA();
  return false;
}

void setupSystem() {
  Serial.println();
  connectWiFi();
  
  while (!syncTime()) {
    Serial.println("NTP sync failed, retrying in 5s...");
    delay(5000);
    if (WiFi.status() != WL_CONNECTED) connectWiFi();
  }
  
  lastSyncAttempt = millis();
  Serial.println("\n====================");
  Serial.printf("Room %s Access Control System\n", roomNumber);
  Serial.printf("Hotel ID: %s\n", floorNumber);
  Serial.printf("Backend API: http://%s:%d/api/mqtt-data\n", websocketHost, websocketPort);
  Serial.println("====================\n");
  Serial.println("Ready to read cards...");
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  
  Serial.printf("Connecting to WiFi: %s\n", ssid);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500);
    Serial.print(".");
  }
  
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi Connected! IP: " + WiFi.localIP().toString());
  } else {
    Serial.println("WiFi Connection Failed");
  }
}

bool syncTime() {
  if (WiFi.status() != WL_CONNECTED) return false;
  
  configTime(gmtOffset_sec, daylightOffset_sec,
             ntpServer1, ntpServer2, ntpServer3);
  
  Serial.print("Syncing NTP time");
  time_t now = time(nullptr);
  int attempts = 0;
  
  while (now < 8 * 3600 * 2 && attempts < 20) {
    delay(500);
    Serial.print(".");
    now = time(nullptr);
    attempts++;
  }
  
  Serial.println();
  if (attempts >= 20) return false;
  
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return false;
  
  char buf[20];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
  Serial.printf("Current Time: %s\n", buf);
  return true;
}

String getTimestamp() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return "1970-01-01 00:00:00";
  
  char buf[20];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
  return String(buf);
}

int getUserIndex(byte *uid, byte length) {
  if (length != 4) return -1;
  
  for (int i = 0; i < numUsers; i++) {
    if (memcmp(uid, users[i].uid, 4) == 0) return i;
  }
  return -1;
}

void cleanupRFID() {
  mfrc522.PICC_HaltA();
  mfrc522.PCD_StopCrypto1();
}

void connectWebSocket() {
  if (websocketConnected) return;
  
  Serial.printf("Connecting to WebSocket: ws://%s:%d%s\n", 
                websocketHost, websocketPort, websocketPath);
  
  // Use non-SSL WebSocket for local backend connection
  webSocket.begin(websocketHost, websocketPort, websocketPath);
  
  // Set reconnect interval
  webSocket.setReconnectInterval(5000);
  
  // Enable heartbeat
  webSocket.enableHeartbeat(15000, 3000, 2);
}

void webSocketEvent(WStype_t type, uint8_t * payload, size_t length) {
  switch(type) {
    case WStype_DISCONNECTED:
      Serial.println("WebSocket Disconnected");
      websocketConnected = false;
      break;
      
    case WStype_CONNECTED:
      Serial.printf("WebSocket Connected to: %s\n", payload);
      websocketConnected = true;
      break;
      
    case WStype_TEXT:
      Serial.printf("Received: %s\n", payload);
      break;
      
    case WStype_ERROR:
      Serial.printf("WebSocket Error: %s\n", payload);
      websocketConnected = false;
      break;
      
    case WStype_PONG:
      Serial.println("WebSocket Pong received");
      break;
      
    default:
      break;
  }
}

float readCurrent() {
  const int NUM_SAMPLES = 200;
  uint32_t sum = 0;

  for (int i = 0; i < NUM_SAMPLES; i++) {
    int adc = analogRead(CURRENT_SENSOR_PIN);
    int centered = adc - 2048;  // Center around mid-scale (12-bit ADC)
    sum += (uint32_t)(centered * centered);
    delayMicroseconds(200);
  }

  float mean = sum / (float)NUM_SAMPLES;
  float rms = sqrtf(mean);
  float voltage_rms = (rms / 4095.0f) * 3.3f;
  float current = voltage_rms * CURRENT_CALIBRATION;
  return current;
}

// ---- Persistent Offline Queue Helpers ----

void saveQueueToFile() {
  if (!storageReady) return;

  File f = SPIFFS.open(QUEUE_FILE, "w");
  if (!f) {
    Serial.println("Failed to open queue file for writing");
    return;
  }

  int idx = queueHead;
  for (int i = 0; i < queueCount; i++) {
    const QueuedEvent &ev = eventQueue[idx];
    String line = ev.type + "|" + ev.json + "\n";
    f.print(line);
    idx = (idx + 1) % MAX_QUEUE_SIZE;
  }

  f.close();
}

void loadQueueFromFile() {
  if (!storageReady) return;

  File f = SPIFFS.open(QUEUE_FILE, "r");
  if (!f) {
    Serial.println("No existing queue file, starting fresh");
    return;
  }

  queueHead = 0;
  queueTail = 0;
  queueCount = 0;

  while (f.available() && queueCount < MAX_QUEUE_SIZE) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    int sep = line.indexOf('|');
    if (sep == -1) continue;

    String type = line.substring(0, sep);
    String json = line.substring(sep + 1);

    eventQueue[queueTail].type = type;
    eventQueue[queueTail].json = json;
    queueTail = (queueTail + 1) % MAX_QUEUE_SIZE;
    queueCount++;
  }

  f.close();
  Serial.printf("Loaded %d pending events from storage\n", queueCount);
}

void initStorage() {
  if (!SPIFFS.begin(true)) {
    Serial.println("Failed to mount SPIFFS, offline queue persistence disabled");
    storageReady = false;
    return;
  }

  storageReady = true;
  loadQueueFromFile();
}

void enqueueEvent(const char* type, const char* jsonData) {
  // If queue is full, drop the oldest event
  if (queueCount >= MAX_QUEUE_SIZE) {
    Serial.println("Event queue full, dropping oldest event");
    queueHead = (queueHead + 1) % MAX_QUEUE_SIZE;
    queueCount--;
  }

  eventQueue[queueTail].type = String(type);
  eventQueue[queueTail].json = String(jsonData);
  queueTail = (queueTail + 1) % MAX_QUEUE_SIZE;
  queueCount++;

  saveQueueToFile();
}

void processEventQueue() {
  if (queueCount == 0) return;

  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  int attempts = queueCount;
  while (queueCount > 0 && attempts > 0) {
    QueuedEvent &ev = eventQueue[queueHead];
    bool success = publishToMQTT(ev.type.c_str(), ev.json.c_str());
    if (!success) {
      // Stop processing if we fail to publish
      break;
    }

    queueHead = (queueHead + 1) % MAX_QUEUE_SIZE;
    queueCount--;
    attempts--;
  }

  saveQueueToFile();
}

bool publishToMQTT(const char* type, const char* jsonData) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cannot publish: WiFi disconnected");
    return false;
  }

  // Create MQTT-style topic that matches backend expectation
  char topic[128];
  snprintf(topic, sizeof(topic),
           "campus/room/%s/%s/%s/%s",
           building, floorNumber, roomNumber, type);

  // Build HTTP body: { "topic": "...", "data": { ...jsonData... } }
  DynamicJsonDocument root(1024);
  root["topic"] = topic;

  DynamicJsonDocument dataDoc(512);
  DeserializationError err = deserializeJson(dataDoc, jsonData);
  if (err) {
    Serial.print("Failed to parse JSON payload for HTTP publish: ");
    Serial.println(err.c_str());
    return false;
  }
  root["data"] = dataDoc;

  String body;
  serializeJson(root, body);

  HTTPClient http;
  String url = String("http://") + websocketHost + ":" + String(websocketPort) + "/api/mqtt-data";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");

  int httpCode = http.POST(body);
  if (httpCode > 0 && httpCode >= 200 && httpCode < 300) {
    Serial.printf("Published via HTTP to %s (status %d) topic=%s\n", url.c_str(), httpCode, topic);
    http.end();
    return true;
  } else {
    if (httpCode == -1) {
      Serial.printf("HTTP publish failed to %s (status -1: connection failed or backend offline)\n", url.c_str());
    } else {
      Serial.printf("HTTP publish failed to %s (status %d)\n", url.c_str(), httpCode);
    }
    http.end();
    return false;
  }
}