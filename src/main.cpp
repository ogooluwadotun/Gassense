#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

const char* WIFI_SSID = "TECNO SPARK 10 5G";
const char* WIFI_PASS = "99999999";
const char* DB_BASE   = "https://gassense-b67e3-default-rtdb.firebaseio.com";

String targetId   = "g1";
String targetName = "Main Kitchen";

const int PIN_TX = 17; /*Unconnected*/
const int PIN_RX = 16; /*Connected to the sensor TX*/
const int BUZZER   = 21;
const int LED_LINK = 2;  
const int LED_WIFI = 4;

float TANK_EMPTY_DIST_CM = 0;
float TANK_FULL_DIST_CM  = 34.0;

enum PacketType { MSG_HEARTBEAT, MSG_REQ_SNAPSHOT, MSG_RESP_SNAPSHOT };

// Strictly 30 bytes on both ESP32 and ESP8266
typedef struct __attribute__((packed)) {
  uint8_t type;
  uint8_t wifi_channel;
  float distance_cm;
  float level_pct;
  uint8_t wifi_connected;
  char cyl_name[20];
} Packet;

Packet outPacket;
Packet inPacket;

uint8_t broadcastMac[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t remoteMac[6]   = {0};
bool hasRemoteMac      = false;

volatile unsigned long lastLinkSeen = 0;
volatile bool snapshotRequested = false;
unsigned long lastBeaconTime = 0;
unsigned long lastCloudPoll = 0;
unsigned long lastSnapshotDone = 0;

String extractJsonString(const String& json, const String& key) {
  String search = "\"" + key + "\":\"";
  int start = json.indexOf(search);
  if (start == -1) return "";
  start += search.length();
  int end = json.indexOf("\"", start);
  if (end == -1) return "";
  return json.substring(start, end);
}
 
float extractJsonFloat(const String& json, const String& key) {
  String search = "\"" + key + "\":";
  int start = json.indexOf(search);
  if (start == -1) return -1.0;
  start += search.length();
  int end = start;
  while (end < json.length() && (isDigit(json[end]) || json[end] == '.')) end++;
  return json.substring(start, end).toFloat();
}

float getDistanceCM() {
  // Clear old buffered bytes so we get a fresh reading
  while (Serial2.available()) Serial2.read();

  unsigned long start = millis();
  uint8_t buf[4];

  while (millis() - start < 2500) {
    if (Serial2.available() >= 4) {
      if (Serial2.read() == 0xFF) {
        buf[0] = 0xFF;
        buf[1] = Serial2.read(); // DATA_H
        buf[2] = Serial2.read(); // DATA_L
        buf[3] = Serial2.read(); // CHECKSUM

        if (((buf[0] + buf[1] + buf[2]) & 0xFF) == buf[3]) {
          int height_mm = (buf[1] << 8) | buf[2];
          return height_mm / 10.0; // Liquid height in cm
        }
      }
    }
  }
  return -1.0; // Timeout / no valid echo
}

void beep(int ms) {
  digitalWrite(BUZZER, HIGH);
  delay(ms);
  digitalWrite(BUZZER, LOW);
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *esp_now_info, const uint8_t *incomingData, int len) {
  const uint8_t *mac = esp_now_info->src_addr;
#else
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
#endif
  if (len != sizeof(inPacket)) return;
  memcpy(&inPacket, incomingData, sizeof(inPacket));
  memcpy(remoteMac, mac, 6);
  hasRemoteMac = true;
  lastLinkSeen = millis();

  if (inPacket.type == MSG_REQ_SNAPSHOT) {
    // Ignore duplicate retry packets if we just took a snapshot within the last 1.5s
    if (millis() - lastSnapshotDone > 1500) {
      snapshotRequested = true;
    }
  }
}

void sendToRemote(uint8_t msgType, float dist, float pct) {
  outPacket.type = msgType;
  outPacket.wifi_channel = (WiFi.status() == WL_CONNECTED) ? WiFi.channel() : 1;
  outPacket.distance_cm = dist;
  outPacket.level_pct = pct;
  outPacket.wifi_connected = (WiFi.status() == WL_CONNECTED) ? 1 : 0;
  memset(outPacket.cyl_name, 0, sizeof(outPacket.cyl_name));
  strncpy(outPacket.cyl_name, targetName.c_str(), sizeof(outPacket.cyl_name) - 1);

  // Pure Broadcast ONLY - fast, non-blocking, never fails on Hotspot BSSID
  esp_now_send(broadcastMac, (uint8_t *)&outPacket, sizeof(outPacket));
}

void processSnapshot() {
  lastSnapshotDone = millis();
  Serial.println("\n[SENSOR] Taking Ultrasonic Snapshot...");
  beep(120);

float d = getDistanceCM(); // Now represents liquid height from bottom
float pct = (d > 0)
    ? constrain((d / TANK_FULL_DIST_CM) * 100.0, 0.0, 100.0)
    : 0.0;

  // Send 4 rapid replies so the ESP8266 catches it immediately
  for (int i = 0; i < 4; i++) {
    sendToRemote(MSG_RESP_SNAPSHOT, d, pct);
    delay(20);
  }
  Serial.printf("[ESP-NOW] Snapshot sent to Remote (Dist: %.1fcm, Level: %.1f%%)\n", d, pct);

  // Push to Firebase
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setHandshakeTimeout(3);
    HTTPClient http;

    String payload = "{\"level\":" + String(pct, 1) +
                     ",\"distance_cm\":" + String(d, 1) +
                     ",\"timestamp\":{\".sv\":\"timestamp\"}}";

    Serial.printf("[FIREBASE] Uploading to /cylinders/%s ...\n", targetId.c_str());

    http.begin(client, String(DB_BASE) + "/cylinders/" + targetId + "/current.json");
    http.addHeader("Content-Type", "application/json");
    int c1 = http.PATCH(payload);
    http.end();

    http.begin(client, String(DB_BASE) + "/cylinders/" + targetId + "/history.json");
    http.addHeader("Content-Type", "application/json");
    int c2 = http.POST(payload);
    http.end();

    Serial.printf("[FIREBASE] Done (Current: %d, History: %d)\n", c1, c2);
  }
}

void pollFirebaseCommands() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(3);
  HTTPClient http;
  http.setTimeout(2500);

  http.begin(client, String(DB_BASE) + "/commands.json");
  int httpCode = http.GET();

  if (httpCode == 200) {
    String body = http.getString();
    http.end();

    String newId = extractJsonString(body, "id");
    String newName = extractJsonString(body, "name");
    float newEmpty = extractJsonFloat(body, "empty_cm");
    float newFull  = extractJsonFloat(body, "full_cm");
    if (newEmpty > 10.0) TANK_EMPTY_DIST_CM = newEmpty;
    if (newFull >= 10.0 && newFull != TANK_FULL_DIST_CM) {
      TANK_FULL_DIST_CM = newFull;
      Serial.printf("[CLOUD] Reference Full Height updated to: %.1f cm\n", TANK_FULL_DIST_CM);
    }
    String targetGasOverride = extractJsonString(body, "target_gas");

    if (targetGasOverride.length() > 0) newId = targetGasOverride;
    if (newId.length() > 0 && newId != targetId) {
      targetId = newId;
      Serial.println("[CLOUD] Target ID switched to: " + targetId);
    }
    if (newName.length() > 0 && newName != targetName) {
      targetName = newName;
      Serial.println("[CLOUD] Target Name switched to: " + targetName);
    }

    if (body.indexOf("\"trigger\":true") != -1 || body.indexOf("\"trigger\":\"true\"") != -1) {
      Serial.println("[CLOUD] Web trigger detected!");
      HTTPClient clearHttp;
      clearHttp.begin(client, String(DB_BASE) + "/commands/trigger.json");
      clearHttp.PUT("false");
      clearHttp.end();

      snapshotRequested = true;
    }
  } else {
    http.end();
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, PIN_RX, PIN_TX); // RX = GPIO 16 (connect DS1603L TX here)
  pinMode(BUZZER, OUTPUT);
  pinMode(LED_LINK, OUTPUT);
  pinMode(LED_WIFI, OUTPUT);
  digitalWrite(BUZZER, LOW);

  WiFi.mode(WIFI_STA);
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G);
  esp_wifi_set_ps(WIFI_PS_NONE);

  Serial.printf("[WIFI] Connecting to %s", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 10000) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WIFI] Online! Hotspot Channel: %d\n", WiFi.channel());
  } else {
    Serial.println("\n[WIFI] Offline Mode (Channel 1)");
    WiFi.disconnect();
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
  }

  Serial.print("Tank STA MAC Address: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);

    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, broadcastMac, 6);
    peerInfo.channel = 0;
    peerInfo.encrypt = false;
    peerInfo.ifidx = WIFI_IF_STA;
    esp_now_add_peer(&peerInfo);

    Serial.println("[ESP-NOW] Ready.");
  }
  beep(50);
}

void loop() {
  bool linkActive = (lastLinkSeen > 0) && (millis() - lastLinkSeen < 5000);
  bool wifiActive = (WiFi.status() == WL_CONNECTED);

  digitalWrite(LED_LINK, linkActive ? HIGH : (millis() / 250) % 2);
  digitalWrite(LED_WIFI, wifiActive ? HIGH : LOW);

  if (snapshotRequested) {
    snapshotRequested = false;
    processSnapshot();
  }

  if (millis() - lastBeaconTime > 1200) {
    lastBeaconTime = millis();
    sendToRemote(MSG_HEARTBEAT, 0, 0);
  }

  // Only poll Firebase when we aren't actively handling a snapshot
  if (millis() - lastCloudPoll > 10000 && !snapshotRequested) {
    lastCloudPoll = millis();
    pollFirebaseCommands();
  }
}