/*
  Smart Prayer Attendance - Web Edition V1
  ESP32 DevKit V1 + R503 Pro + ST7735 TFT + SPI microSD + DS3231 RTC

  R503 native AutoEnroll (0x31) performs the sensor's six-image enrollment.
  R503 native AutoIdentify (0x32) performs fingerprint search.

  The ESP32 creates its own Wi-Fi access point. No APK, cloud server,
  Railway service, or internet connection is required.

  IMPORTANT:
  - Set the TFT and RTC pins below to match your actual wiring.
  - R503 AutoEnroll/AutoIdentify IDs are limited to 0..199 by the
    documented R503 command format. This V1 intentionally uses that range.
  - The sensor stores fingerprint templates internally. The SD card stores
    student-to-template mapping and attendance CSV logs.
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include <RTClib.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <ArduinoJson.h>
#include "web_page.h"  // generated from /web/index.html during every build
#include <vector>

// -----------------------------------------------------------------------------
// USER CONFIGURATION
// -----------------------------------------------------------------------------

// R503 UART: Sensor TX (yellow) -> ESP32 RX, sensor RX (brown) -> ESP32 TX
static constexpr int R503_RX_PIN = 16;
static constexpr int R503_TX_PIN = 17;
static constexpr uint32_t R503_BAUD = 57600;

// Shared SPI bus for ST7735 TFT and microSD
static constexpr int SPI_SCK_PIN  = 18;
static constexpr int SPI_MISO_PIN = 19;
static constexpr int SPI_MOSI_PIN = 23;
static constexpr int SD_CS_PIN    = 5;

// These TFT control pins were not included in the supplied wiring list.
// Wire the TFT to these pins, or change the values to match your wiring.
static constexpr int TFT_CS_PIN  = 27;
static constexpr int TFT_DC_PIN  = 26;
static constexpr int TFT_RST_PIN = 33;

// DS3231 RTC defaults (I2C). Change if your RTC is wired differently.
static constexpr int RTC_SDA_PIN = 21;
static constexpr int RTC_SCL_PIN = 22;

static constexpr int BUZZER_PIN = 25;

// Change this password before using the device in a public place.
static const char *AP_SSID = "SmartPrayer-Device";
static const char *AP_PASSWORD = "ChangeThis26";  // WPA2 password, minimum 8 characters

static constexpr uint8_t R503_AUTO_ASSIGN_ID = 0xC8;
static constexpr uint16_t R503_V1_MAX_ID = 199;
static constexpr uint32_t ENROLL_TIMEOUT_MS = 120000;
static constexpr uint32_t IDENTIFY_TIMEOUT_MS = 14000;
static constexpr uint8_t ENROLL_QUALITY_RETRY_LIMIT = 3;

// -----------------------------------------------------------------------------
// GLOBAL OBJECTS AND STATE
// -----------------------------------------------------------------------------

HardwareSerial FingerSerial(1);
WebServer server(80);
RTC_DS3231 rtc;
Adafruit_ST7735 tft(TFT_CS_PIN, TFT_DC_PIN, TFT_RST_PIN);

bool sdReady = false;
bool rtcReady = false;
bool sensorReady = false;
bool identifyActive = false;
bool waitForFingerRemoval = false;
bool removalProbePending = false;
bool enrollmentActive = false;
bool pendingEnrollment = false;
bool resultScreenActive = false;

uint32_t identifyStartedAt = 0;
uint32_t nextIdentifyAt = 0;
uint32_t nextRemovalProbeAt = 0;
uint32_t removalProbeSentAt = 0;
uint32_t lastSensorPacketAt = 0;
uint32_t enrollStartedAt = 0;
uint32_t resultScreenUntil = 0;
uint32_t lastUiRefreshAt = 0;

uint8_t enrollmentStep = 0;
uint16_t enrollmentSlot = 0xFFFF;
uint8_t enrollmentQualityRetries = 0;
uint8_t lastEnrollmentError = 0;
String enrollmentStudentId;
String enrollmentStudentName;
String enrollmentStatus = "idle";
String lastStorageError = "";
String lastEventText = "Ready";
String lastEventType = "info";
uint16_t lastMatchScore = 0;
uint16_t cachedStudentCount = 0;

struct R503Packet {
  uint8_t pid = 0;
  uint16_t length = 0;
  uint8_t payload[72];
  uint8_t payloadLength = 0;
};

struct StudentRecord {
  String studentId;
  String name;
  uint16_t slot = 0;
  String createdAt;
};

// -----------------------------------------------------------------------------
// GENERAL HELPERS
// -----------------------------------------------------------------------------

String jsonEscape(const String &input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if ((uint8_t)c >= 0x20) {
      out += c;
    }
  }
  return out;
}

String csvEscape(const String &value) {
  String out = "\"";
  for (size_t i = 0; i < value.length(); i++) {
    if (value[i] == '"') out += '"';
    out += value[i];
  }
  out += '"';
  return out;
}

std::vector<String> parseCsvLine(const String &line) {
  std::vector<String> fields;
  String field;
  bool quoted = false;
  for (size_t i = 0; i < line.length(); i++) {
    char c = line[i];
    if (c == '"') {
      if (quoted && i + 1 < line.length() && line[i + 1] == '"') {
        field += '"';
        i++;
      } else {
        quoted = !quoted;
      }
    } else if (c == ',' && !quoted) {
      fields.push_back(field);
      field = "";
    } else {
      field += c;
    }
  }
  fields.push_back(field);
  return fields;
}

String dateTimeString() {
  if (!rtcReady) return "RTC_NOT_SET";
  DateTime now = rtc.now();
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  return String(buf);
}

String dateString() {
  if (!rtcReady) return "";
  DateTime now = rtc.now();
  char buf[12];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", now.year(), now.month(), now.day());
  return String(buf);
}

String cleanText(String value, size_t maxLength) {
  value.trim();
  value.replace("\r", " ");
  value.replace("\n", " ");
  if (value.length() > maxLength) value = value.substring(0, maxLength);
  return value;
}

void beep(uint16_t frequency, uint16_t durationMs) {
  tone(BUZZER_PIN, frequency, durationMs);
}

void beepSuccess() {
  beep(1900, 90);
  delay(35);
  beep(2500, 110);
}

void beepError() {
  beep(500, 220);
}

void sendJson(int statusCode, JsonDocument &doc) {
  String body;
  serializeJson(doc, body);
  server.send(statusCode, "application/json; charset=utf-8", body);
}

// -----------------------------------------------------------------------------
// TFT DISPLAY
// -----------------------------------------------------------------------------

void drawHomeScreen() {
  if (resultScreenActive) return;
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(7, 7);
  tft.print("SMART PRAYER");
  tft.drawFastHLine(6, 30, 148, ST77XX_GREEN);

  tft.setTextSize(1);
  tft.setCursor(8, 40);
  tft.setTextColor(sensorReady ? ST77XX_GREEN : ST77XX_RED);
  tft.print("R503: "); tft.print(sensorReady ? "CONNECTED" : "NOT READY");

  tft.setCursor(8, 55);
  tft.setTextColor(sdReady ? ST77XX_GREEN : ST77XX_RED);
  tft.print("SD:   "); tft.print(sdReady ? "READY" : "ERROR");

  tft.setCursor(8, 70);
  tft.setTextColor(rtcReady ? ST77XX_GREEN : ST77XX_YELLOW);
  tft.print("RTC:  "); tft.print(rtcReady ? "READY" : "CHECK TIME");

  tft.setTextColor(ST77XX_CYAN);
  tft.setCursor(8, 87);
  tft.print("WiFi: "); tft.print(AP_SSID);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(8, 101);
  tft.print("Open: 192.168.4.1");
  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(8, 116);
  tft.print(lastEventText.substring(0, 23));
}

void drawResultScreen(bool success, const String &line1, const String &line2) {
  resultScreenActive = true;
  resultScreenUntil = millis() + 2000;
  tft.fillScreen(success ? ST77XX_GREEN : ST77XX_RED);
  tft.setTextWrap(false);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(10, 25);
  tft.print(success ? "ACCEPTED" : "NOT FOUND");
  tft.drawFastHLine(10, 52, 140, ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(10, 66);
  tft.print(line1.substring(0, 17));
  tft.setTextSize(1);
  tft.setCursor(10, 96);
  tft.print(line2.substring(0, 24));
}

void drawEnrollScreen() {
  resultScreenActive = false;
  tft.fillScreen(ST77XX_BLUE);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextWrap(false);
  tft.setTextSize(2);
  tft.setCursor(9, 15);
  tft.print("REGISTER");
  tft.drawFastHLine(8, 42, 144, ST77XX_WHITE);
  tft.setTextSize(1);
  tft.setCursor(9, 55);
  tft.print(enrollmentStudentId);
  tft.setCursor(9, 72);
  tft.print(enrollmentStudentName.substring(0, 23));
  tft.setTextSize(2);
  tft.setCursor(9, 99);
  tft.print("STEP ");
  tft.print(min((uint8_t)6, (uint8_t)((enrollmentStep + 1) / 2)));
  tft.print("/6");
  tft.setTextSize(1);
  tft.setCursor(9, 117);
  if (enrollmentStep == 0) {
    tft.print("PLACE FINGER");
  } else if (enrollmentStep <= 12 && (enrollmentStep % 2) == 1) {
    tft.print("KEEP STILL - CAPTURING");
  } else if (enrollmentStep <= 12) {
    tft.print("LIFT FINGER COMPLETELY");
  } else {
    tft.print("CHECKING TEMPLATE");
  }
}

// -----------------------------------------------------------------------------
// R503 PACKET PROTOCOL
// -----------------------------------------------------------------------------

void drainSensorUart() {
  while (FingerSerial.available()) FingerSerial.read();
}

bool sendR503Command(uint8_t instruction, const uint8_t *params, uint8_t paramCount) {
  const uint16_t packetLength = (uint16_t)paramCount + 3; // instruction + params + checksum
  uint8_t packet[32];
  if (paramCount > 24) return false;

  size_t pos = 0;
  packet[pos++] = 0xEF;
  packet[pos++] = 0x01;
  packet[pos++] = 0xFF;
  packet[pos++] = 0xFF;
  packet[pos++] = 0xFF;
  packet[pos++] = 0xFF;
  packet[pos++] = 0x01; // command packet
  packet[pos++] = (packetLength >> 8) & 0xFF;
  packet[pos++] = packetLength & 0xFF;
  packet[pos++] = instruction;

  uint16_t checksum = 0x01 + (packetLength >> 8) + (packetLength & 0xFF) + instruction;
  for (uint8_t i = 0; i < paramCount; i++) {
    packet[pos++] = params[i];
    checksum += params[i];
  }
  packet[pos++] = (checksum >> 8) & 0xFF;
  packet[pos++] = checksum & 0xFF;
  FingerSerial.write(packet, pos);
  FingerSerial.flush();
  return true;
}

bool sendR503Command(uint8_t instruction) {
  return sendR503Command(instruction, nullptr, 0);
}

bool pollR503Packet(R503Packet &out) {
  static uint8_t buffer[96];
  static size_t used = 0;
  static size_t totalNeeded = 0;
  static uint32_t lastByteAt = 0;

  if (used > 0 && millis() - lastByteAt > 900) {
    used = 0;
    totalNeeded = 0;
  }

  while (FingerSerial.available()) {
    uint8_t b = FingerSerial.read();
    lastByteAt = millis();

    if (used == 0) {
      if (b != 0xEF) continue;
      buffer[used++] = b;
      continue;
    }
    if (used == 1) {
      if (b != 0x01) {
        used = 0;
        continue;
      }
      buffer[used++] = b;
      continue;
    }

    if (used >= sizeof(buffer)) {
      used = 0;
      totalNeeded = 0;
      continue;
    }
    buffer[used++] = b;

    // Header(2) + address(4) + PID(1) + length(2) = 9 bytes.
    if (used == 9) {
      uint16_t packetLength = ((uint16_t)buffer[7] << 8) | buffer[8];
      if (packetLength < 2 || packetLength > 72) {
        used = 0;
        totalNeeded = 0;
        continue;
      }
      totalNeeded = 9 + packetLength;
    }

    if (totalNeeded > 0 && used >= totalNeeded) {
      uint16_t packetLength = ((uint16_t)buffer[7] << 8) | buffer[8];
      uint16_t calc = 0;
      for (size_t i = 6; i < totalNeeded - 2; i++) calc += buffer[i];
      uint16_t received = ((uint16_t)buffer[totalNeeded - 2] << 8) | buffer[totalNeeded - 1];

      out.pid = buffer[6];
      out.length = packetLength;
      out.payloadLength = packetLength - 2;
      if (out.payloadLength > sizeof(out.payload)) out.payloadLength = sizeof(out.payload);
      for (uint8_t i = 0; i < out.payloadLength; i++) out.payload[i] = buffer[9 + i];

      used = 0;
      totalNeeded = 0;
      if (calc != received) return false;
      return out.pid == 0x07;
    }
  }
  return false;
}

void startEnrollmentCommand() {
  // 0xC8 requests automatic allocation to the next free template location.
  // Config1=0: do not overwrite; Config2=0: reject duplicate fingers;
  // Config3=1: return progress for each of the six captures;
  // Config4=1: ask the person to lift the finger between captures.
  const uint8_t params[] = {R503_AUTO_ASSIGN_ID, 0, 0, 1, 1};
  drainSensorUart();
  sendR503Command(0x31, params, sizeof(params));
  enrollmentActive = true;
  enrollStartedAt = millis();
  enrollmentStep = 0;
  enrollmentSlot = 0xFFFF;
  enrollmentStatus = "waiting_for_finger";
  lastEnrollmentError = 0;
  lastSensorPacketAt = millis();
  drawEnrollScreen();
}

void startIdentifyCommand() {
  // Security level 5 (lowest FAR), start at template 0, search 200 slots,
  // return critical-step notifications, stop after one unsuccessful search.
  const uint8_t params[] = {5, 0, 200, 1, 1};
  drainSensorUart();
  sendR503Command(0x32, params, sizeof(params));
  identifyActive = true;
  identifyStartedAt = millis();
  lastSensorPacketAt = millis();
}

void beginFingerRemovalWait() {
  identifyActive = false;
  waitForFingerRemoval = true;
  removalProbePending = false;
  nextRemovalProbeAt = millis() + 180;
}

bool readTemplateIndexPage0(uint8_t table[32]) {
  const uint8_t page = 0;
  drainSensorUart();
  if (!sendR503Command(0x1F, &page, 1)) return false;
  uint32_t started = millis();
  while (millis() - started < 1800) {
    R503Packet packet;
    if (pollR503Packet(packet)) {
      if (packet.payloadLength >= 33 && packet.payload[0] == 0x00) {
        memcpy(table, &packet.payload[1], 32);
        return true;
      }
      if (packet.payloadLength >= 1 && packet.payload[0] != 0x00) return false;
    }
    delay(2);
  }
  return false;
}

bool templateSlotIsUsed(const uint8_t table[32], uint16_t slot) {
  if (slot > R503_V1_MAX_ID) return false;
  return (table[slot / 8] & (1U << (slot % 8))) != 0;
}

// -----------------------------------------------------------------------------
// SD CARD STUDENT AND ATTENDANCE STORAGE
// -----------------------------------------------------------------------------

bool ensureCsvHeaders() {
  if (!sdReady) return false;
  if (!SD.exists("/students.csv")) {
    File f = SD.open("/students.csv", FILE_WRITE);
    if (!f) return false;
    f.println("student_id,name,template_slot,created_at");
    f.close();
  }
  if (!SD.exists("/attendance.csv")) {
    File f = SD.open("/attendance.csv", FILE_WRITE);
    if (!f) return false;
    f.println("timestamp,student_id,name,template_slot,match_score,result");
    f.close();
  }
  return true;
}

int countStudents() {
  if (!sdReady || !SD.exists("/students.csv")) return 0;
  File f = SD.open("/students.csv", FILE_READ);
  if (!f) return 0;
  int count = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() && !line.startsWith("student_id,")) count++;
  }
  f.close();
  return count;
}

bool findStudentById(const String &studentId) {
  if (!sdReady || !SD.exists("/students.csv")) return false;
  File f = SD.open("/students.csv", FILE_READ);
  if (!f) return false;
  bool found = false;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (!line.length() || line.startsWith("student_id,")) continue;
    std::vector<String> row = parseCsvLine(line);
    if (row.size() >= 1 && row[0] == studentId) {
      found = true;
      break;
    }
  }
  f.close();
  return found;
}

bool findStudentByIdRecord(const String &studentId, StudentRecord &student) {
  if (!sdReady || !SD.exists("/students.csv")) return false;
  File f = SD.open("/students.csv", FILE_READ);
  if (!f) return false;
  bool found = false;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (!line.length() || line.startsWith("student_id,")) continue;
    std::vector<String> row = parseCsvLine(line);
    if (row.size() < 4 || row[0] != studentId) continue;
    student.studentId = row[0];
    student.name = row[1];
    student.slot = (uint16_t)row[2].toInt();
    student.createdAt = row[3];
    found = true;
    break;
  }
  f.close();
  return found;
}

bool findStudentBySlot(uint16_t slot, StudentRecord &student) {
  if (!sdReady || !SD.exists("/students.csv")) return false;
  File f = SD.open("/students.csv", FILE_READ);
  if (!f) return false;
  bool found = false;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (!line.length() || line.startsWith("student_id,")) continue;
    std::vector<String> row = parseCsvLine(line);
    if (row.size() < 4) continue;
    if ((uint16_t)row[2].toInt() == slot) {
      student.studentId = row[0];
      student.name = row[1];
      student.slot = slot;
      student.createdAt = row[3];
      found = true;
      break;
    }
  }
  f.close();
  return found;
}

bool rewriteStudentRow(const String &studentId, const String &name, uint16_t slot) {
  if (!SD.exists("/students.csv")) {
    lastStorageError = "students.csv is missing";
    return false;
  }

  SD.remove("/students.tmp");
  File source = SD.open("/students.csv", FILE_READ);
  if (!source) {
    lastStorageError = "Cannot read students.csv";
    return false;
  }
  File temp = SD.open("/students.tmp", FILE_WRITE);
  if (!temp) {
    source.close();
    lastStorageError = "Cannot create temporary student file on SD card";
    return false;
  }

  String newRow = csvEscape(studentId) + "," + csvEscape(name) + "," +
                  String(slot) + "," + csvEscape(dateTimeString());
  bool replaced = false;
  bool writeOk = true;
  while (source.available()) {
    String line = source.readStringUntil('\n');
    line.trim();
    if (!line.length()) continue;
    if (line.startsWith("student_id,")) {
      if (temp.println(line) < line.length()) writeOk = false;
      continue;
    }
    std::vector<String> fields = parseCsvLine(line);
    if (fields.size() >= 1 && fields[0] == studentId) {
      if (temp.println(newRow) < newRow.length()) writeOk = false;
      replaced = true;
    } else {
      if (temp.println(line) < line.length()) writeOk = false;
    }
  }
  if (!replaced && temp.println(newRow) < newRow.length()) writeOk = false;
  temp.flush();
  temp.close();
  source.close();

  if (!writeOk) {
    SD.remove("/students.tmp");
    lastStorageError = "SD card could not write the replacement student file";
    return false;
  }

  SD.remove("/students.bak");
  if (!SD.rename("/students.csv", "/students.bak")) {
    SD.remove("/students.tmp");
    lastStorageError = "Cannot protect the old students.csv before replacing it";
    return false;
  }
  if (!SD.rename("/students.tmp", "/students.csv")) {
    SD.rename("/students.bak", "/students.csv");
    lastStorageError = "Cannot install the updated students.csv; old file restored";
    return false;
  }

  StudentRecord verify;
  if (!findStudentBySlot(slot, verify) || verify.studentId != studentId) {
    SD.remove("/students.csv");
    SD.rename("/students.bak", "/students.csv");
    lastStorageError = "Updated student mapping did not verify; old file restored";
    return false;
  }

  SD.remove("/students.bak");
  cachedStudentCount = countStudents();
  return true;
}

bool appendStudent(const String &studentId, const String &name, uint16_t slot) {
  lastStorageError = "";
  if (!sdReady) {
    lastStorageError = "SD card is not mounted";
    return false;
  }
  if (!rtcReady) {
    lastStorageError = "RTC is not ready";
    return false;
  }

  StudentRecord slotOwner;
  bool slotTaken = findStudentBySlot(slot, slotOwner);
  if (slotTaken && slotOwner.studentId != studentId) {
    lastStorageError = "Sensor slot " + String(slot) +
      " already belongs to student " + slotOwner.studentId;
    return false;
  }

  StudentRecord oldStudent;
  bool studentExists = findStudentByIdRecord(studentId, oldStudent);
  if (studentExists && oldStudent.slot == slot) {
    cachedStudentCount = countStudents();
    return true;
  }
  if (studentExists) return rewriteStudentRow(studentId, name, slot);

  File f = SD.open("/students.csv", FILE_APPEND);
  if (!f) {
    lastStorageError = "Cannot open /students.csv for append";
    return false;
  }

  String row = csvEscape(studentId) + "," + csvEscape(name) + "," +
               String(slot) + "," + csvEscape(dateTimeString());
  size_t written = f.println(row);
  f.flush();
  f.close();
  if (written < row.length()) {
    lastStorageError = "SD card accepted only part of the student row";
    return false;
  }

  StudentRecord verify;
  if (!findStudentBySlot(slot, verify) || verify.studentId != studentId) {
    lastStorageError = "Student row could not be verified after writing";
    return false;
  }
  cachedStudentCount = countStudents();
  return true;
}
bool appendAttendance(const String &studentId, const String &name, uint16_t slot,
                      uint16_t score, const String &result) {
  if (!sdReady || !rtcReady) return false;
  File f = SD.open("/attendance.csv", FILE_APPEND);
  if (!f) return false;
  f.println(csvEscape(dateTimeString()) + "," + csvEscape(studentId) + "," +
            csvEscape(name) + "," + String(slot) + "," + String(score) + "," + csvEscape(result));
  f.flush();
  f.close();
  return true;
}


// -----------------------------------------------------------------------------
// SENSOR EVENT HANDLING
// -----------------------------------------------------------------------------

void setLastEvent(const String &message, const String &type) {
  lastEventText = message;
  lastEventType = type;
  lastUiRefreshAt = millis();
}

void handleEnrollmentPacket(const R503Packet &packet) {
  if (packet.payloadLength < 1) return;
  uint8_t confirmation = packet.payload[0];
  lastSensorPacketAt = millis();

  if (confirmation != 0x00) {
    enrollmentActive = false;
    lastEnrollmentError = confirmation;

    // R503 0x07 means too few usable fingerprint features were extracted.
    // The failed AutoEnroll session has ended, so wait for a full finger lift
    // and restart the six-sample sequence. This never accepts a weak template.
    if (confirmation == 0x07 && enrollmentQualityRetries < ENROLL_QUALITY_RETRY_LIMIT) {
      enrollmentQualityRetries++;
      enrollmentStep = 0;
      enrollmentSlot = 0xFFFF;
      pendingEnrollment = true;
      enrollmentStatus = "retry_wait_clear";
      setLastEvent("Weak fingerprint image - retry " +
                   String(enrollmentQualityRetries) + "/" +
                   String(ENROLL_QUALITY_RETRY_LIMIT), "warning");
      beep(700, 130);
      drawResultScreen(false, "LOW IMAGE QUALITY", "Lift, dry, reposition");
      beginFingerRemovalWait();
      return;
    }

    pendingEnrollment = false;
    enrollmentStatus = "failed";
    String reason = confirmation == 0x07
      ? "Too few fingerprint features"
      : "Enrollment failed";
    setLastEvent(reason + " (R503 0x" + String(confirmation, HEX) + ")", "error");
    beepError();
    drawResultScreen(false,
      confirmation == 0x07 ? "LOW IMAGE QUALITY" : "ENROLL FAILED",
      confirmation == 0x07 ? "Clean / dry / center" : "Check finger / sensor");
    beginFingerRemovalWait();
    return;
  }

  if (packet.payloadLength >= 4) {
    enrollmentStep = packet.payload[1];
    enrollmentSlot = ((uint16_t)packet.payload[2] << 8) | packet.payload[3];
    if (enrollmentStep >= 1 && enrollmentStep <= 12) {
      enrollmentStatus = "capturing";
      drawEnrollScreen();
      if ((enrollmentStep % 2) == 0) beep(1200, 55);
    }

    if (enrollmentStep == 0x0F) {
      enrollmentActive = false;
      uint16_t actualSlot = enrollmentSlot;
      if (actualSlot > R503_V1_MAX_ID) {
        enrollmentStatus = "failed";
        setLastEvent("Sensor returned unsupported template ID", "error");
        beepError();
        drawResultScreen(false, "BAD TEMPLATE ID", "Enrollment rejected");
        beginFingerRemovalWait();
        return;
      }

      if (appendStudent(enrollmentStudentId, enrollmentStudentName, actualSlot)) {
        enrollmentStatus = "complete";
        enrollmentQualityRetries = 0;
        lastEnrollmentError = 0;
        setLastEvent("Registered " + enrollmentStudentId, "success");
        beepSuccess();
        drawResultScreen(true, enrollmentStudentId, enrollmentStudentName);
        beginFingerRemovalWait();
      } else {
        // AutoEnroll has already stored this fingerprint in the R503. Preserve
        // it if SD writing fails; do not risk deleting another student's slot.
        enrollmentStatus = "storage_failed";
        setLastEvent("SD save failed: " + lastStorageError, "error");
        beepError();
        drawResultScreen(false, "SD SAVE FAILED", "Template kept in sensor");
        beginFingerRemovalWait();
      }
    }
  }
}
void handleIdentifyPacket(const R503Packet &packet) {
  if (packet.payloadLength < 1) return;
  uint8_t confirmation = packet.payload[0];
  lastSensorPacketAt = millis();

  // With Config1=1, steps 1 and 2 are progress events. Step 3 is the result.
  if (confirmation == 0x00 && packet.payloadLength >= 6) {
    uint8_t step = packet.payload[1];
    if (step != 3) return;
    uint16_t slot = ((uint16_t)packet.payload[2] << 8) | packet.payload[3];
    uint16_t score = ((uint16_t)packet.payload[4] << 8) | packet.payload[5];
    lastMatchScore = score;
    identifyActive = false;

    StudentRecord student;
    if (findStudentBySlot(slot, student)) {
      bool saved = appendAttendance(student.studentId, student.name, slot, score, "MATCHED");
      String title = student.studentId;
      String subtitle = student.name;
      setLastEvent(saved ? "Attendance saved: " + student.studentId : "SD attendance write failed", saved ? "success" : "error");
      if (saved) beepSuccess(); else beepError();
      drawResultScreen(saved, title, subtitle);
    } else {
      appendAttendance("UNMAPPED", "Unknown template", slot, score, "UNMAPPED");
      setLastEvent("Unmapped sensor template " + String(slot), "warning");
      beepError();
      drawResultScreen(false, "UNKNOWN SLOT " + String(slot), "No student record on SD");
    }
    beginFingerRemovalWait();
    return;
  }

  if (confirmation == 0x09) { // fingerprint not found
    identifyActive = false;
    setLastEvent("Fingerprint not registered", "warning");
    beepError();
    drawResultScreen(false, "NOT REGISTERED", "Please register first");
    beginFingerRemovalWait();
    return;
  }

  if (confirmation == 0x24 || confirmation == 0x22) { // empty library/template
    identifyActive = false;
    setLastEvent("No enrolled templates found in sensor", "warning");
    beginFingerRemovalWait();
    return;
  }

  if (confirmation == 0x26) { // sensor's own timeout
    identifyActive = false;
    nextIdentifyAt = millis() + 250;
    return;
  }

  if (confirmation != 0x00) {
    identifyActive = false;
    nextIdentifyAt = millis() + 900;
    setLastEvent("R503 identify error 0x" + String(confirmation, HEX), "error");
  }
}

void processSensor() {
  R503Packet packet;
  if (pollR503Packet(packet)) {
    if (enrollmentActive) {
      handleEnrollmentPacket(packet);
    } else if (identifyActive) {
      handleIdentifyPacket(packet);
    } else if (waitForFingerRemoval && removalProbePending) {
      removalProbePending = false;
      uint8_t code = packet.payloadLength ? packet.payload[0] : 0xFF;
      if (code == 0x02) { // 0x02 = no finger on the sensor
        waitForFingerRemoval = false;
        if (pendingEnrollment) {
          pendingEnrollment = false;
          setLastEvent("Scanner paused - starting registration", "info");
          startEnrollmentCommand();
        } else {
          nextIdentifyAt = millis() + 300;
          setLastEvent("Ready for next student", "info");
        }
      } else {
        nextRemovalProbeAt = millis() + 220;
      }
    }
  }

  if (enrollmentActive && millis() - enrollStartedAt > ENROLL_TIMEOUT_MS) {
    sendR503Command(0x30); // cancel
    enrollmentActive = false;
    enrollmentStatus = "timeout";
    setLastEvent("Enrollment timed out", "error");
    beepError();
    drawResultScreen(false, "TIME OUT", "Start enrollment again");
    beginFingerRemovalWait();
  }

  if (identifyActive && millis() - identifyStartedAt > IDENTIFY_TIMEOUT_MS) {
    identifyActive = false;
    sendR503Command(0x3D); // documented R503 soft-reset command
    nextIdentifyAt = millis() + 1200;
    setLastEvent("R503 timeout; soft reset sent", "warning");
    sensorReady = false;
  }

  // Never let one lost GetImg response lock the device permanently. Retry
  // the finger-clear probe if the sensor does not answer within 900 ms.
  if (waitForFingerRemoval && removalProbePending &&
      millis() - removalProbeSentAt > 900) {
    removalProbePending = false;
    nextRemovalProbeAt = millis() + 100;
    setLastEvent("Retrying sensor finger-clear check", "warning");
  }

  if (waitForFingerRemoval && !removalProbePending && millis() >= nextRemovalProbeAt) {
    drainSensorUart();
    if (sendR503Command(0x01)) { // GetImg: 0x02 means no finger is touching sensor
      removalProbePending = true;
      removalProbeSentAt = millis();
      nextRemovalProbeAt = millis() + 250;
    } else {
      nextRemovalProbeAt = millis() + 300;
    }
  }

  if (!enrollmentActive && !identifyActive && !waitForFingerRemoval && !resultScreenActive &&
      sensorReady && sdReady && rtcReady && millis() >= nextIdentifyAt) {
    if (cachedStudentCount > 0) startIdentifyCommand();
    else nextIdentifyAt = millis() + 1500;
  }
}

// -----------------------------------------------------------------------------
// WEB API
// -----------------------------------------------------------------------------

void handleRoot() {
  // The dashboard is compiled into flash from web/index.html by embed_web.py.
  // It is available even when the SD card only contains attendance data files.
  server.send_P(200, "text/html; charset=utf-8", WEB_PAGE, sizeof(WEB_PAGE) - 1);
}

void handleStatus() {
  JsonDocument doc;
  doc["ok"] = true;
  doc["device"] = "Smart Prayer Attendance Web V1";
  doc["ssid"] = AP_SSID;
  doc["ip"] = WiFi.softAPIP().toString();
  doc["sensorReady"] = sensorReady;
  doc["sdReady"] = sdReady;
  doc["rtcReady"] = rtcReady;
  doc["students"] = cachedStudentCount;
  doc["maxTemplates"] = R503_V1_MAX_ID + 1;
  doc["time"] = dateTimeString();
  doc["lastEvent"] = lastEventText;
  doc["lastEventType"] = lastEventType;
  doc["enrollmentActive"] = enrollmentActive || pendingEnrollment;
  doc["enrollmentStatus"] = enrollmentStatus;
  doc["enrollmentStep"] = enrollmentStep;
  doc["enrollmentRetryCount"] = enrollmentQualityRetries;
  doc["enrollmentErrorCode"] = lastEnrollmentError;
  doc["enrollmentSlot"] = enrollmentSlot == 0xFFFF ? -1 : enrollmentSlot;
  doc["matchScore"] = lastMatchScore;
  sendJson(200, doc);
}

void handleStudents() {
  JsonDocument doc;
  JsonArray rows = doc["students"].to<JsonArray>();
  if (sdReady && SD.exists("/students.csv")) {
    File f = SD.open("/students.csv", FILE_READ);
    if (f) {
      while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (!line.length() || line.startsWith("student_id,")) continue;
        std::vector<String> fields = parseCsvLine(line);
        if (fields.size() < 4) continue;
        JsonObject obj = rows.add<JsonObject>();
        obj["studentId"] = fields[0];
        obj["name"] = fields[1];
        obj["slot"] = fields[2].toInt();
        obj["createdAt"] = fields[3];
      }
      f.close();
    }
  }
  doc["ok"] = sdReady;
  sendJson(sdReady ? 200 : 503, doc);
}

void handleLogs() {
  JsonDocument doc;
  JsonArray rows = doc["logs"].to<JsonArray>();
  if (sdReady && SD.exists("/attendance.csv")) {
    File f = SD.open("/attendance.csv", FILE_READ);
    if (f) {
      std::vector<String> lines;
      while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() && !line.startsWith("timestamp,")) {
          if (lines.size() >= 100) lines.erase(lines.begin());
          lines.push_back(line);
        }
      }
      f.close();
      for (int i = (int)lines.size() - 1; i >= 0; i--) {
        std::vector<String> fields = parseCsvLine(lines[i]);
        if (fields.size() < 6) continue;
        JsonObject obj = rows.add<JsonObject>();
        obj["timestamp"] = fields[0];
        obj["studentId"] = fields[1];
        obj["name"] = fields[2];
        obj["slot"] = fields[3].toInt();
        obj["score"] = fields[4].toInt();
        obj["result"] = fields[5];
      }
    }
  }
  doc["ok"] = sdReady;
  sendJson(sdReady ? 200 : 503, doc);
}

void handleEnrollStart() {
  if (!sdReady || !sensorReady || !rtcReady) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "SD card, R503 sensor, and RTC must be ready before enrolment.";
    sendJson(503, doc);
    return;
  }
  if (enrollmentStatus == "storage_failed") {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "A completed fingerprint is waiting to be saved. Use Retry SD save first.";
    sendJson(409, doc);
    return;
  }
  if (enrollmentActive || pendingEnrollment) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "A fingerprint registration is already in progress.";
    sendJson(409, doc);
    return;
  }

  JsonDocument input;
  DeserializationError err = deserializeJson(input, server.arg("plain"));
  if (err) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Invalid JSON request.";
    sendJson(400, doc);
    return;
  }

  enrollmentStudentId = cleanText(String((const char *)(input["studentId"] | "")), 32);
  enrollmentStudentName = cleanText(String((const char *)(input["name"] | "")), 64);
  if (!enrollmentStudentId.length() || !enrollmentStudentName.length()) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Enter both student ID and student name.";
    sendJson(400, doc);
    return;
  }
  StudentRecord existingStudent;
  bool reRegistering = findStudentByIdRecord(enrollmentStudentId, existingStudent);
  if (cachedStudentCount >= (R503_V1_MAX_ID + 1) && !reRegistering) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "The documented R503 V1 auto-enrol range is full (200 templates).";
    sendJson(409, doc);
    return;
  }

  enrollmentQualityRetries = 0;
  lastEnrollmentError = 0;

  // Stop both the background identify scan and any finger-clear probe
  // before asking the R503 which template slots are actually occupied.
  if (identifyActive) {
    sendR503Command(0x30); // R503 Cancel instruction
    identifyActive = false;
    delay(80);
  }
  waitForFingerRemoval = false;
  removalProbePending = false;
  drainSensorUart();

  // AutoEnroll (0xC8) always chooses the first empty slot. Do not allow a new
  // student to occupy a slot that is still assigned to someone in students.csv.
  // This protects against stale SD mappings left by an earlier failed build.
  uint8_t templateTable[32];
  if (!readTemplateIndexPage0(templateTable)) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Cannot read R503 template index before registration. Check the sensor and retry.";
    sendJson(503, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }

  uint16_t nextFreeSlot = 0xFFFF;
  for (uint16_t slot = 0; slot <= R503_V1_MAX_ID; slot++) {
    if (!templateSlotIsUsed(templateTable, slot)) {
      nextFreeSlot = slot;
      break;
    }
  }
  if (nextFreeSlot == 0xFFFF) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "The R503 fingerprint library has no free slot in the supported 0–199 range.";
    sendJson(409, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }

  StudentRecord nextSlotOwner;
  if (findStudentBySlot(nextFreeSlot, nextSlotOwner) &&
      nextSlotOwner.studentId != enrollmentStudentId) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "The next empty sensor slot " + String(nextFreeSlot) +
      " is still assigned in students.csv to " + nextSlotOwner.studentId +
      ". Re-register that student with the same ID first, or use Recover stored fingerprints.";
    sendJson(409, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }

  pendingEnrollment = true;
  enrollmentStatus = "waiting_for_clear";
  if (!waitForFingerRemoval) {
    waitForFingerRemoval = true;
    removalProbePending = false;
    nextRemovalProbeAt = millis() + 180;
  }

  JsonDocument doc;
  doc["ok"] = true;
  doc["message"] = "Attendance scanning paused. Lift any finger from the sensor; registration will start automatically when the sensor is clear.";
  sendJson(202, doc);
}

void handleEnrollStatus() {
  JsonDocument doc;
  doc["ok"] = true;
  doc["active"] = enrollmentActive || pendingEnrollment;
  doc["status"] = enrollmentStatus;
  doc["step"] = enrollmentStep;
  doc["retryCount"] = enrollmentQualityRetries;
  doc["errorCode"] = lastEnrollmentError;
  doc["slot"] = enrollmentSlot == 0xFFFF ? -1 : enrollmentSlot;
  doc["studentId"] = enrollmentStudentId;
  doc["name"] = enrollmentStudentName;
  doc["error"] = lastStorageError;
  sendJson(200, doc);
}

void handleEnrollRetrySave() {
  if (enrollmentStatus != "storage_failed" || enrollmentSlot == 0xFFFF) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "There is no completed fingerprint waiting for an SD save.";
    sendJson(409, doc);
    return;
  }

  if (appendStudent(enrollmentStudentId, enrollmentStudentName, enrollmentSlot)) {
    enrollmentStatus = "complete";
    setLastEvent("Registered " + enrollmentStudentId + " in sensor slot " +
                 String(enrollmentSlot), "success");
    beepSuccess();
    drawResultScreen(true, enrollmentStudentId, enrollmentStudentName);
    beginFingerRemovalWait();
    JsonDocument doc;
    doc["ok"] = true;
    doc["slot"] = enrollmentSlot;
    sendJson(200, doc);
    return;
  }

  JsonDocument doc;
  doc["ok"] = false;
  doc["error"] = lastStorageError;
  sendJson(503, doc);
}

void handleUnmappedTemplates() {
  if (!sdReady || !sensorReady) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "SD card and R503 sensor must be ready.";
    sendJson(503, doc);
    return;
  }
  if (enrollmentActive || pendingEnrollment || waitForFingerRemoval) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Wait until the current fingerprint action is fully finished.";
    sendJson(409, doc);
    return;
  }
  if (identifyActive) {
    sendR503Command(0x30);
    identifyActive = false;
    delay(80);
    drainSensorUart();
  }

  uint8_t table[32];
  if (!readTemplateIndexPage0(table)) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Could not read the R503 template index. Check the sensor and try again.";
    sendJson(503, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }

  bool mappedSlots[R503_V1_MAX_ID + 1] = {};
  std::vector<StudentRecord> records;
  File f = SD.open("/students.csv", FILE_READ);
  if (!f) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Cannot read students.csv.";
    sendJson(503, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (!line.length() || line.startsWith("student_id,")) continue;
    std::vector<String> fields = parseCsvLine(line);
    if (fields.size() < 4) continue;
    StudentRecord record;
    record.studentId = fields[0];
    record.name = fields[1];
    record.slot = (uint16_t)fields[2].toInt();
    record.createdAt = fields[3];
    records.push_back(record);
    if (record.slot <= R503_V1_MAX_ID) mappedSlots[record.slot] = true;
  }
  f.close();

  JsonDocument doc;
  JsonArray unmapped = doc["unmappedTemplates"].to<JsonArray>();
  JsonArray missing = doc["missingMappings"].to<JsonArray>();
  uint16_t usedCount = 0;
  for (uint16_t slot = 0; slot <= R503_V1_MAX_ID; slot++) {
    bool used = templateSlotIsUsed(table, slot);
    if (used) {
      usedCount++;
      if (!mappedSlots[slot]) unmapped.add(slot);
    }
  }
  for (const StudentRecord &record : records) {
    bool sensorHasTemplate = record.slot <= R503_V1_MAX_ID &&
                             templateSlotIsUsed(table, record.slot);
    if (!sensorHasTemplate) {
      JsonObject item = missing.add<JsonObject>();
      item["studentId"] = record.studentId;
      item["name"] = record.name;
      item["slot"] = record.slot;
    }
  }
  doc["ok"] = true;
  doc["sensorTemplateCount"] = usedCount;
  doc["unmappedTemplates"] = unmapped;
  doc["missingMappings"] = missing;
  sendJson(200, doc);
  nextIdentifyAt = millis() + 500;
}

void handleLinkExistingTemplate() {
  if (!sdReady || !sensorReady || !rtcReady) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "SD card, R503 sensor, and RTC must be ready.";
    sendJson(503, doc);
    return;
  }
  if (enrollmentActive || pendingEnrollment || waitForFingerRemoval) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Wait until the current fingerprint action is fully finished.";
    sendJson(409, doc);
    return;
  }

  JsonDocument input;
  DeserializationError err = deserializeJson(input, server.arg("plain"));
  if (err) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Invalid recovery request.";
    sendJson(400, doc);
    return;
  }
  String studentId = cleanText(String((const char *)(input["studentId"] | "")), 32);
  String name = cleanText(String((const char *)(input["name"] | "")), 64);
  int slot = input["slot"] | -1;
  if (!studentId.length() || !name.length() || slot < 0 || slot > R503_V1_MAX_ID) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Enter a student ID, name, and valid sensor slot.";
    sendJson(400, doc);
    return;
  }

  if (identifyActive) {
    sendR503Command(0x30);
    identifyActive = false;
    delay(80);
    drainSensorUart();
  }
  uint8_t table[32];
  if (!readTemplateIndexPage0(table)) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "Could not read the R503 template index.";
    sendJson(503, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }
  if (!templateSlotIsUsed(table, (uint16_t)slot)) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "That sensor slot is empty. Refresh the available templates.";
    sendJson(404, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }
  if (!appendStudent(studentId, name, (uint16_t)slot)) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = lastStorageError;
    sendJson(409, doc);
    nextIdentifyAt = millis() + 500;
    return;
  }

  setLastEvent("Linked sensor slot " + String(slot) + " to " + studentId, "success");
  beepSuccess();
  beginFingerRemovalWait();
  JsonDocument doc;
  doc["ok"] = true;
  doc["slot"] = slot;
  sendJson(200, doc);
}

void handleEnrollCancel() {
  if (enrollmentActive || pendingEnrollment) {
    if (enrollmentActive) sendR503Command(0x30);
    enrollmentActive = false;
    pendingEnrollment = false;
    enrollmentStatus = "cancelled";
    setLastEvent("Enrollment cancelled", "warning");
    if (!waitForFingerRemoval) beginFingerRemovalWait();
  }
  JsonDocument doc;
  doc["ok"] = true;
  doc["status"] = enrollmentStatus;
  sendJson(200, doc);
}

void handleClockSet() {
  if (!rtcReady) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "RTC is not detected.";
    sendJson(503, doc);
    return;
  }
  JsonDocument input;
  DeserializationError err = deserializeJson(input, server.arg("plain"));
  int year = input["year"] | 0;
  int month = input["month"] | 0;
  int day = input["day"] | 0;
  int hour = input["hour"] | -1;
  int minute = input["minute"] | -1;
  int second = input["second"] | -1;
  if (err || year < 2024 || year > 2099 || month < 1 || month > 12 ||
      day < 1 || day > 31 || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59 || second < 0 || second > 59) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "A valid browser local date/time is required.";
    sendJson(400, doc);
    return;
  }
  // Save the connected browser's local wall-clock time. This keeps the RTC
  // display and CSV timestamps in the same timezone as the school.
  rtc.adjust(DateTime(year, month, day, hour, minute, second));
  JsonDocument doc;
  doc["ok"] = true;
  doc["time"] = dateTimeString();
  sendJson(200, doc);
  setLastEvent("RTC clock updated from browser", "success");
}

void handleExport() {
  if (!sdReady || !SD.exists("/attendance.csv")) {
    server.send(503, "text/plain", "Attendance CSV is not available.");
    return;
  }
  File f = SD.open("/attendance.csv", FILE_READ);
  if (!f) {
    server.send(500, "text/plain", "Could not open attendance CSV.");
    return;
  }
  server.sendHeader("Content-Disposition", "attachment; filename=attendance.csv");
  server.streamFile(f, "text/csv; charset=utf-8");
  f.close();
}

void setupWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/students", HTTP_GET, handleStudents);
  server.on("/api/logs", HTTP_GET, handleLogs);
  server.on("/api/enroll", HTTP_POST, handleEnrollStart);
  server.on("/api/enroll/status", HTTP_GET, handleEnrollStatus);
  server.on("/api/enroll/retry-save", HTTP_POST, handleEnrollRetrySave);
  server.on("/api/templates/unmapped", HTTP_GET, handleUnmappedTemplates);
  server.on("/api/students/link-template", HTTP_POST, handleLinkExistingTemplate);
  server.on("/api/enroll/cancel", HTTP_POST, handleEnrollCancel);
  server.on("/api/clock", HTTP_POST, handleClockSet);
  server.on("/api/export.csv", HTTP_GET, handleExport);
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

// -----------------------------------------------------------------------------
// INITIALIZATION
// -----------------------------------------------------------------------------

void prepareSharedChipSelects() {
  pinMode(TFT_CS_PIN, OUTPUT);
  pinMode(SD_CS_PIN, OUTPUT);
  digitalWrite(TFT_CS_PIN, HIGH);
  digitalWrite(SD_CS_PIN, HIGH);
}

void initializeDisplay() {
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(10, 28);
  tft.print("SMART PRAYER");
  tft.setTextSize(1);
  tft.setCursor(10, 58);
  tft.print("Starting device...");
}

void initializeStorage() {
  SPI.begin(SPI_SCK_PIN, SPI_MISO_PIN, SPI_MOSI_PIN, SD_CS_PIN);
  // Initialize SD first on a shared SPI bus, while TFT CS is held HIGH.
  sdReady = SD.begin(SD_CS_PIN, SPI, 8000000);
  if (sdReady) {
    sdReady = ensureCsvHeaders();
    if (sdReady) cachedStudentCount = countStudents();
  }
}

void initializeClock() {
  Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN);
  rtcReady = rtc.begin();
  if (rtcReady && rtc.lostPower()) {
    // Temporary fallback only. Use the webpage's Sync Clock button to set
    // the actual local time from the connected phone/computer.
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
  }
}

void initializeSensor() {
  FingerSerial.begin(R503_BAUD, SERIAL_8N1, R503_RX_PIN, R503_TX_PIN);
  delay(120);
  drainSensorUart();

  // CheckSensor (0x36) returns an acknowledgement when the module responds.
  for (uint8_t attempt = 0; attempt < 3 && !sensorReady; attempt++) {
    sendR503Command(0x36);
    uint32_t start = millis();
    while (millis() - start < 700) {
      R503Packet packet;
      if (pollR503Packet(packet) && packet.payloadLength >= 1) {
        sensorReady = packet.payload[0] == 0x00;
        break;
      }
      delay(2);
    }
    if (!sensorReady) delay(150);
  }
  if (!sensorReady) {
    // Some R503 firmware revisions omit CheckSensor; verify by sending
    // a harmless AutoIdentify only when there are registered students.
    setLastEvent("R503 not responding - check UART and 3.3V", "error");
  }
}

void initializeAccessPoint() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  delay(150);
}

void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  prepareSharedChipSelects();
  initializeStorage(); // SD is mounted before the TFT is initialized on shared SPI.
  initializeDisplay();
  initializeClock();
  initializeSensor();
  initializeAccessPoint();
  setupWebServer();

  nextIdentifyAt = millis() + 1000;
  if (!sdReady) setLastEvent("SD card error - check card and wiring", "error");
  else if (!sensorReady) setLastEvent("R503 sensor not detected", "error");
  else setLastEvent("Device ready - connect to WiFi", "success");
  drawHomeScreen();
  beep(1500, 80);
}

void loop() {
  server.handleClient();
  processSensor();

  if (resultScreenActive && millis() >= resultScreenUntil) {
    resultScreenActive = false;
    drawHomeScreen();
  }

  // A soft reset can restore some protocol stalls without pressing EN.
  // Re-check the sensor after an identify timeout.
  static uint32_t nextSensorCheckAt = 0;
  if (!sensorReady && !enrollmentActive && !identifyActive && millis() >= nextSensorCheckAt) {
    nextSensorCheckAt = millis() + 2500;
    drainSensorUart();
    sendR503Command(0x36);
    uint32_t started = millis();
    while (millis() - started < 350) {
      R503Packet packet;
      if (pollR503Packet(packet) && packet.payloadLength >= 1) {
        sensorReady = packet.payload[0] == 0x00;
        if (sensorReady) setLastEvent("R503 sensor reconnected", "success");
        break;
      }
      delay(2);
    }
    drawHomeScreen();
  }

  delay(2);
}