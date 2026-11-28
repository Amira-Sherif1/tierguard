/*
 * tierguard_esp.ino  -  Wi-Fi / MQTT bridge for the Tier Guard node (NodeMCU ESP8266)
 *
 * Board      : NodeMCU 1.0 (ESP-12E Module)
 * Libraries  : "MQTT" by Joel Gaehwiler (256dpi), "ArduinoJson" by Benoit Blanchon (v7)
 * Wiring     : D5 (GPIO14) = RX  <- STM32 PA9 (through 1 kOhm)
 *              D6 (GPIO12) = TX  -> STM32 PA10
 *              GND         = common ground with the STM32F401
 *
 * Job: STM32 lines  ->  MQTT topics      and      MQTT commands  ->  STM32 lines
 *   $T,...  -> publish tg/<dev>/telemetry (QoS 1); after PUBACK send $A,seq,epoch to the STM32
 *   $K,...  -> publish tg/<dev>/ack
 *   tg/<dev>/cmd (QoS 1, persistent session) -> $C,id,op,val
 *   tg/<dev>/status retained {"online":true}, Last Will {"online":false}
 */
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <SoftwareSerial.h>
#include <MQTT.h>
#include <ArduinoJson.h>
#include <time.h>
#include "secrets.h"

#define FW_VERSION "0.4.0"

SoftwareSerial link(14, 12);              // RX = D5, TX = D6
BearSSL::WiFiClientSecure net;
BearSSL::X509List caCert(ROOT_CA);
MQTTClient mqtt(1024);

String tTelemetry = String("tg/") + DEVICE_ID + "/telemetry";
String tStatus    = String("tg/") + DEVICE_ID + "/status";
String tCmd       = String("tg/") + DEVICE_ID + "/cmd";
String tAck       = String("tg/") + DEVICE_ID + "/ack";

String rxLine;
String pendingCmd[8]; uint8_t cmdHead = 0, cmdTail = 0;
unsigned long lastTimeSync = 0, lastConnTry = 0;

// ---------- CRC-16/CCITT-FALSE, identical to the STM32 side ----------
uint16_t crc16(const char *s, size_t n) {
  uint16_t crc = 0xFFFF;
  while (n--) { crc ^= (uint16_t)(*s++) << 8; for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1; }
  return crc;
}
void linkSend(const String &body) {
  char crc[6]; snprintf(crc, sizeof(crc), "%04X", crc16(body.c_str(), body.length()));
  link.print("$"); link.print(body); link.print("*"); link.print(crc); link.print("\n");
  Serial.println("-> STM32 $" + body);
}
uint32_t epochNow() { time_t t = time(nullptr); return t > 1700000000 ? (uint32_t)t : 0; }

// ---------- MQTT ----------
void onMessage(String &topic, String &payload) {        // do not publish from inside this callback
  Serial.println("MQTT cmd: " + payload);
  JsonDocument d;
  if (deserializeJson(d, payload)) return;
  long id = d["id"] | 0; String op = d["op"] | "";
  String line;
  if (op == "report_now")            line = "C," + String(id) + ",R,0";
  else if (op == "test")             line = "C," + String(id) + ",X," + String((long)(d["n"] | 0));
  else if (op == "set" && d["c"].is<int>())     line = "C," + String(id) + ",C," + String((int)d["c"]);
  else if (op == "set" && d["int_s"].is<int>()) line = "C," + String(id) + ",I," + String((int)d["int_s"]);
  else return;
  pendingCmd[cmdHead] = line; cmdHead = (cmdHead + 1) % 8;
}

bool mqttConnect() {
  if (mqtt.connected()) return true;
  if (millis() - lastConnTry < 5000 && lastConnTry) return false;
  lastConnTry = millis();
  Serial.print("MQTT connecting... ");
  String clientId = String(DEVICE_ID) + "-node";       // fixed id -> broker keeps our session
  if (!mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    Serial.printf("failed, err=%d rc=%d\n", mqtt.lastError(), mqtt.returnCode());
    return false;
  }
  Serial.println("ok");
  mqtt.subscribe(tCmd, 1);
  String st = String("{\"online\":true,\"fw\":\"") + FW_VERSION + "\"}";
  mqtt.publish(tStatus, st, true, 1);
  return true;
}

// ---------- lines from the STM32 ----------
void handleLine(String s) {
  int star = s.indexOf('*');
  if (!s.startsWith("$") || star < 0) return;
  String body = s.substring(1, star);
  uint16_t got = strtoul(s.substring(star + 1).c_str(), nullptr, 16);
  if (crc16(body.c_str(), body.length()) != got) { Serial.println("bad CRC: " + s); return; }
  Serial.println("<- STM32 $" + body);

  // split by comma
  String f[10]; int n = 0, from = 0;
  while (n < 10) { int c = body.indexOf(',', from); f[n++] = body.substring(from, c < 0 ? body.length() : c); if (c < 0) break; from = c + 1; }

  if (f[0] == "T" && n >= 9) {
    if (!mqtt.connected()) return;          // no ack -> the STM32 keeps the record and retries
    JsonDocument d;
    d["v"] = 1; d["dev"] = DEVICE_ID;
    d["seq"] = strtoul(f[1].c_str(), nullptr, 10);
    d["ts"]  = strtoul(f[2].c_str(), nullptr, 10);
    d["cnt"] = strtoul(f[3].c_str(), nullptr, 10);
    d["c"] = f[4].toInt(); d["p_avg"] = f[5].toInt(); d["p_inst"] = f[6].toInt();
    d["bat_mv"] = f[7].toInt(); d["flags"] = f[8].toInt();
    d["rssi"] = WiFi.RSSI();
    String out; serializeJson(d, out);
    if (mqtt.publish(tTelemetry, out, false, 1)) {     // returns true only after PUBACK
      linkSend("A," + f[1] + "," + String(epochNow()));
    }
  } else if (f[0] == "K" && n >= 3) {
    String out = "{\"id\":" + f[1] + ",\"ok\":" + (f[2] == "1" ? "true" : "false") + "}";
    if (mqtt.connected()) mqtt.publish(tAck, out, false, 1);
  }
}

void setup() {
  Serial.begin(115200);                     // debug output on the USB cable
  link.begin(9600);
  Serial.println("\nTier Guard ESP bridge " FW_VERSION);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println(" connected, IP " + WiFi.localIP().toString());

  configTime(0, 0, "pool.ntp.org", "time.google.com");   // UTC; the backend converts to Cairo time
  Serial.print("SNTP");
  while (!epochNow()) { delay(500); Serial.print("."); }
  Serial.printf(" time %lu\n", (unsigned long)epochNow());

  net.setTrustAnchors(&caCert);             // TLS with certificate check (needs correct time)
  // net.setInsecure();                     // ONLY for a first test if the certificate is not pasted yet
  mqtt.begin(MQTT_HOST, MQTT_PORT, net);
  mqtt.setCleanSession(false);              // persistent session: commands wait while we are offline
  mqtt.setKeepAlive(30);
  mqtt.setTimeout(3000);
  mqtt.setWill(tStatus.c_str(), "{\"online\":false}", true, 1);
  mqtt.onMessage(onMessage);
  mqttConnect();
  linkSend("A,0," + String(epochNow()));    // give the STM32 the time
  lastTimeSync = millis();
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) { mqttConnect(); mqtt.loop(); }

  while (link.available()) {
    char ch = link.read();
    if (ch == '\n') { handleLine(rxLine); rxLine = ""; }
    else if (ch != '\r' && rxLine.length() < 120) rxLine += ch;
  }

  while (cmdTail != cmdHead) { linkSend(pendingCmd[cmdTail]); cmdTail = (cmdTail + 1) % 8; delay(50); }

  if (millis() - lastTimeSync > 3600000UL) { linkSend("A,0," + String(epochNow())); lastTimeSync = millis(); }
  delay(5);
}
