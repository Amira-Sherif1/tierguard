/*
 * tierguard_link_test.ino  -  Sensor -> STM32 -> NodeMCU link test (no Wi-Fi, no MQTT)
 *
 * Board  : NodeMCU 1.0 (ESP-12E Module)        No extra libraries needed.
 * Wiring : D5 (GPIO14) = RX  <- STM32 PA9 (through 1 kOhm)
 *          D6 (GPIO12) = TX  -> STM32 PA10
 *          GND         = common ground with the STM32 board
 *
 * What it does
 *  - receives every report line ($T,...) from the STM32, checks its CRC,
 *    prints it decoded in the Serial Monitor and acknowledges it ($A,seq,0)
 *  - lets you type commands in the Serial Monitor (115200 baud, "Newline"):
 *      now        ask the STM32 for a report immediately
 *      test 200   make the STM32's red LED give 200 test flashes
 *      int 60     set the STM32 report interval to 60 s (60..3600)
 *      c 1000     set the meter constant (pulses per kWh)
 *      stats      link statistics
 *      help       this list
 *  - measures how long each command takes to come back from the STM32
 */
#include <ESP8266WiFi.h>
#include <SoftwareSerial.h>

SoftwareSerial link(14, 12);             // RX = D5, TX = D6, 9600 baud

String rxLine, cmdLine;
uint16_t nextId;                          // command id (random start so the STM32 never sees an old id)
unsigned long cmdSentMs = 0;  uint16_t cmdWaitId = 0;
unsigned long nowSentMs = 0;
uint32_t reports = 0, missing = 0, badCrc = 0, lastSeq = 0;
uint32_t firstCnt = 0, lastCnt = 0;  bool haveFirst = false;
unsigned long lastReportMs = 0;

// CRC-16/CCITT-FALSE, the same as the STM32 firmware
uint16_t crc16(const char *s, size_t n) {
  uint16_t crc = 0xFFFF;
  while (n--) { crc ^= (uint16_t)(*s++) << 8; for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1; }
  return crc;
}

void sendToStm(const String &body) {
  char crc[6]; snprintf(crc, sizeof(crc), "%04X", crc16(body.c_str(), body.length()));
  link.print("$"); link.print(body); link.print("*"); link.print(crc); link.print("\n");
  Serial.println("  -> STM32  $" + body);
}

String flagText(int f) {
  String t;
  if (f & 0x01) t += " ON_BATTERY";
  if (f & 0x02) t += " BOOT";
  if (f & 0x04) t += " WATCHDOG_RESET";
  if (f & 0x08) t += " BUFFER_OVERFLOW";
  if (f & 0x10) t += " TEST_RUNNING";
  if (f & 0x20) t += " RESTORED_FROM_FLASH";
  if (f & 0x40) t += " NO_TIME";
  return t.length() ? t : " none";
}

void handleStmLine(const String &s) {
  int star = s.indexOf('*');
  if (!s.startsWith("$") || star < 0) return;
  String body = s.substring(1, star);
  uint16_t got = strtoul(s.substring(star + 1).c_str(), nullptr, 16);
  if (crc16(body.c_str(), body.length()) != got) { badCrc++; Serial.println("  !! bad CRC: " + s); return; }

  String f[10]; int n = 0, from = 0;
  while (n < 10) { int c = body.indexOf(',', from); f[n++] = body.substring(from, c < 0 ? body.length() : c); if (c < 0) break; from = c + 1; }

  if (f[0] == "T" && n >= 9) {
    uint32_t seq = strtoul(f[1].c_str(), nullptr, 10);
    uint32_t cnt = strtoul(f[3].c_str(), nullptr, 10);
    int c = f[4].toInt(); if (c <= 0) c = 1000;
    if (lastSeq && seq > lastSeq + 1) missing += seq - lastSeq - 1;
    if (seq > lastSeq) { reports++; lastSeq = seq; }
    if (!haveFirst) { firstCnt = cnt; haveFirst = true; }
    long delta = (long)cnt - (long)lastCnt;
    unsigned long gapS = lastReportMs ? (millis() - lastReportMs) / 1000 : 0;

    Serial.println();
    Serial.printf("<- STM32 report #%lu   (raw: $%s)\n", (unsigned long)seq, body.c_str());
    Serial.printf("   pulses total : %lu   (+%ld since last report, %lu s ago)\n",
                  (unsigned long)cnt, lastCnt ? delta : 0L, gapS);
    Serial.printf("   energy       : %.3f kWh  (meter constant %d pulses/kWh)\n", cnt / (float)c, c);
    Serial.printf("   power        : average %s W, instant %s W\n", f[5].c_str(), f[6].c_str());
    Serial.printf("   battery      : %s mV    flags:%s\n", f[7].c_str(), flagText(f[8].toInt()).c_str());
    if (nowSentMs) { Serial.printf("   'now' answered in %lu ms\n", millis() - nowSentMs); nowSentMs = 0; }
    lastCnt = cnt; lastReportMs = millis();
    sendToStm("A," + f[1] + ",0");        // acknowledge: the STM32 drops it from its buffer
  } else if (f[0] == "K" && n >= 3) {
    unsigned long dt = millis() - cmdSentMs;
    Serial.printf("<- STM32 command %s %s  (round trip %lu ms)\n", f[1].c_str(), f[2] == "1" ? "OK" : "REJECTED", dt);
  }
}

void printHelp() {
  Serial.println("Commands: now | test 200 | int 60 | c 1000 | stats | help   (Serial Monitor line ending: Newline)");
}

void handleUserLine(String s) {
  s.trim(); if (!s.length()) return;
  String cmd = s, arg = "0"; int sp = s.indexOf(' ');
  if (sp > 0) { cmd = s.substring(0, sp); arg = s.substring(sp + 1); arg.trim(); }
  cmd.toLowerCase();
  String op;
  if (cmd == "now")       { op = "R"; nowSentMs = millis(); }
  else if (cmd == "test") op = "X";
  else if (cmd == "int")  op = "I";
  else if (cmd == "c")    op = "C";
  else if (cmd == "stats") {
    Serial.printf("\nreports received: %lu, missing: %lu, bad CRC: %lu\n", (unsigned long)reports, (unsigned long)missing, (unsigned long)badCrc);
    Serial.printf("pulses since this test started: %lu\n\n", haveFirst ? (unsigned long)(lastCnt - firstCnt) : 0UL);
    return;
  }
  else { printHelp(); return; }
  cmdWaitId = nextId++; cmdSentMs = millis();
  sendToStm("C," + String(cmdWaitId) + "," + op + "," + arg);
}

void setup() {
  Serial.begin(115200);
  link.begin(9600);
  WiFi.mode(WIFI_OFF);                    // this test does not use Wi-Fi
  randomSeed(ESP.random());
  nextId = random(1000, 60000);
  delay(200);
  Serial.println("\n\nTier Guard link test: sensor -> STM32 -> NodeMCU (no Wi-Fi)");
  printHelp();
  Serial.println("Waiting for reports from the STM32 (first one about 15 s after it starts)...");
}

void loop() {
  while (link.available()) {
    char ch = link.read();
    if (ch == '\n') { handleStmLine(rxLine); rxLine = ""; }
    else if (ch != '\r' && rxLine.length() < 120) rxLine += ch;
  }
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') { handleUserLine(cmdLine); cmdLine = ""; }
    else if (cmdLine.length() < 40) cmdLine += ch;
  }
  delay(2);
}
