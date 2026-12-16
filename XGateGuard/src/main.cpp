#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Load private credentials from git-ignored header (copy secrets.example.h -> secrets.h)
#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #warning "secrets.h not found! Falling back to secrets.example.h placeholders."
  #include "secrets.example.h"
#endif

// ============================================================================
// Project: XGateGuard (xgg) - Radiology Room Interlock & Audit Controller
// Hardware: KinCony KC868-A6 (ESP32 + Dual PCF8574 + SSD1306 OLED)
// ============================================================================
//
// CONTROLLED X-RAY UNITS & HARDWARE INTERFACE NOTES:
//
// 1. Unit 1: Vatech Green X (Model: PHT-75CHS)
//    - Type: 4-in-1 Extraoral Dental X-Ray System (CBCT 3D, Pano, Ceph, 3D Scan).
//    - Scan Duration: Typically 1.9 s (Ceph) up to 14-18 s (Pano / CBCT Endo).
//    - Exposure Operation Mode: Mandatory "Dead-Man Switch" (IEC 60601-2-63).
//      The operator must press and hold the exposure switch continuously for
//      the entire scan duration and audible/visual signal. Releasing the switch
//      early immediately terminates X-ray generation and gantry motion.
//    - Hardware Ports Used:
//        * Door Lock Port: Connected to KC868-A6 Relay 1 (Safety 1). Opening
//          this circuit immediately aborts radiation.
//        * Exposure Switch Port: Connected to KC868-A6 Relay 3 (Exposure 1).
//
// 2. Unit 2: Vatech EzRay Air W (Model: VEX-S300W)
//    - Type: Wall-Mounted Intraoral X-Ray Unit.
//    - Exposure Duration: Short intraoral exposures (typically 0.05 - 0.5 s).
//    - Exposure Operation Mode: Mandatory "Dead-Man Switch". The operator must
//      keep the exposure button pressed until the audible beep stops. Early
//      release aborts exposure immediately and triggers a unit error.
//    - Hardware Ports Used:
//        * Door Interlock Port (PowerBox Assembly): Connected to KC868-A6
//          Relay 2 (Safety 2). Opening this circuit immediately cuts X-rays.
//        * Exposure Switch Port: Connected to KC868-A6 Relay 4 (Exposure 2).
//
// 3. Safety & Watchdog Protections:
//    - Master Door Interlock: Opening the room door (DI1 HIGH) cuts all safety
//      interlocks (R1, R2), exposure triggers (R3, R4), and hallway lamp (R5)
//      within one polling cycle (~20 ms).
//    - Mutual Exclusion: Activating one unit immediately disarms the other
//      unit's safety interlock. Simultaneous button presses block both units.
//    - Stuck-Button Watchdog Timeout: If an exposure trigger remains held longer
//      than XGG_MAX_EXPOSURE_MS (default 25,000 ms), the controller forces a
//      safety cutoff, logs STUCK_BUTTON_FAULT, and requires releasing all
//      buttons before re-arming.
// ============================================================================

// Romania Timezone (EET/EEST with automatic DST)
const char* XGG_NTP_SERVER     = "pool.ntp.org";
const char* XGG_TZ_INFO        = "EET-2EEST,M3.5.0/3,M10.5.0/4";

// --- Hardware Pins & I2C Addresses on KC868-A6 ---
#define XGG_I2C_SDA            4
#define XGG_I2C_SCL            15
#define XGG_OLED_ADDR          0x3C
#define XGG_OLED_WIDTH         128
#define XGG_OLED_HEIGHT        64

#define XGG_INPUT_I2C_ADDR     0x22  // Digital Inputs DI1 - DI6
#define XGG_RELAY_I2C_ADDR     0x24  // Relays R1 - R6

// Input Bit Mapping (Active LOW when shorted to GND)
#define XGG_BIT_DI1_DOOR       0     // Magnetic door contact
#define XGG_BIT_DI2_BTN1       1     // Exposure trigger - Unit 1 (Vatech Green X)
#define XGG_BIT_DI3_BTN2       2     // Exposure trigger - Unit 2 (EzRay Air W)

// Relay Bit Mapping (Active LOW: 0 = Relay ON, 1 = Relay OFF)
#define XGG_BIT_R1_SAFETY1     0     // Door Lock Port - Unit 1 (Vatech Green X)
#define XGG_BIT_R2_SAFETY2     1     // Door Interlock - Unit 2 (EzRay Air W)
#define XGG_BIT_R3_EXP1        2     // Real exposure trigger - Unit 1
#define XGG_BIT_R4_EXP2        3     // Real exposure trigger - Unit 2
#define XGG_BIT_R5_LAMP        4     // Hallway X-Ray warning lamp (230V AC)

// --- Timing & Storage Constants ---
#define XGG_ARMING_DELAY_MS    50      // Delay before closing exposure trigger
#define XGG_MAX_EXPOSURE_MS    25000   // 25s Watchdog timeout (max Green X scan ~18s)
#define XGG_AUDIT_FILE         "/xgg_audit.jsonl"
#define XGG_MAX_AUDIT_BYTES    512000  // 500 KB safety cap for local Flash
#define XGG_SYNC_INTERVAL_MS   5000    // Check pending logs every 5 seconds

Adafruit_SSD1306 xgg_display(XGG_OLED_WIDTH, XGG_OLED_HEIGHT, &Wire, -1);

uint8_t xgg_relayState = 0xFF;
String xgg_lastStateCode = "";
uint32_t xgg_pendingLogs = 0;
unsigned long xgg_lastSyncAttempt = 0;
unsigned long xgg_exposureStartTime = 0;
bool xgg_watchdogTripped = false;
bool xgg_fsReady = false;
bool xgg_oledReady = false;

// ============================================================================
// Timestamp & Local Storage (LittleFS) Functions
// ============================================================================

String xgg_getTimestamp() {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 10)) {
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &timeinfo);
    return String(buf);
  }
  return "UPTIME_" + String(millis() / 1000) + "s";
}

uint32_t xgg_countStoredLogs() {
  if (!xgg_fsReady || !LittleFS.exists(XGG_AUDIT_FILE)) return 0;
  File f = LittleFS.open(XGG_AUDIT_FILE, "r");
  if (!f) return 0;
  uint32_t count = 0;
  while (f.available()) {
    if (f.read() == '\n') count++;
  }
  f.close();
  return count;
}

void xgg_appendAuditLog(const String& eventType, const String& details) {
  String ts = xgg_getTimestamp();
  String jsonLine = "{\"device\":\"" + String(XGG_DEVICE_ID) +
                    "\",\"ts\":\"" + ts +
                    "\",\"event\":\"" + eventType +
                    "\",\"details\":\"" + details + "\"}";

  Serial.println("[AUDIT] " + jsonLine);

  if (!xgg_fsReady) return;

  if (LittleFS.exists(XGG_AUDIT_FILE)) {
    File checkFile = LittleFS.open(XGG_AUDIT_FILE, "r");
    if (checkFile && checkFile.size() > XGG_MAX_AUDIT_BYTES) {
      checkFile.close();
      Serial.println("[WARN] Local audit file reached max size limit!");
      return;
    }
    if (checkFile) checkFile.close();
  }

  File file = LittleFS.open(XGG_AUDIT_FILE, "a");
  if (file) {
    file.println(jsonLine);
    file.close();
    xgg_pendingLogs++;
  } else {
    Serial.println("[ERR] Failed to write audit log to LittleFS!");
  }
}

void xgg_syncAuditLogs() {
  if (!xgg_fsReady || xgg_pendingLogs == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!LittleFS.exists(XGG_AUDIT_FILE)) {
    xgg_pendingLogs = 0;
    return;
  }

  File file = LittleFS.open(XGG_AUDIT_FILE, "r");
  if (!file || file.size() == 0) {
    if (file) file.close();
    xgg_pendingLogs = 0;
    return;
  }

  String payload = "[";
  bool first = true;
  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      if (!first) payload += ",";
      payload += line;
      first = false;
    }
  }
  payload += "]";
  file.close();

  if (first) {
    LittleFS.remove(XGG_AUDIT_FILE);
    xgg_pendingLogs = 0;
    return;
  }

  HTTPClient http;
  http.begin(XGG_SERVER_URL);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(3000);

  int httpResponseCode = http.POST(payload);
  http.end();

  if (httpResponseCode >= 200 && httpResponseCode < 300) {
    LittleFS.remove(XGG_AUDIT_FILE);
    xgg_pendingLogs = 0;
    Serial.printf("[SYNC] Successfully uploaded logs (HTTP %d). Local storage cleared.\n", httpResponseCode);
  } else {
    Serial.printf("[SYNC] Upload failed (HTTP %d). Keeping %lu logs locally.\n", httpResponseCode, xgg_pendingLogs);
  }
}

// ============================================================================
// OLED Display Function
// ============================================================================

void xgg_updateOLED(bool isDoorClosed, const String& statusTitle, const String& statusSub) {
  if (!xgg_oledReady) return;

  xgg_display.clearDisplay();
  xgg_display.setTextColor(SSD1306_WHITE);

  // Header bar: Project name + Wi-Fi status
  xgg_display.setTextSize(1);
  xgg_display.setCursor(0, 0);
  xgg_display.print("XGateGuard (xgg)");

  xgg_display.setCursor(98, 0);
  xgg_display.print(WiFi.status() == WL_CONNECTED ? "WiFi" : "OFFL");
  xgg_display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  // Door state
  xgg_display.setCursor(0, 14);
  xgg_display.print("DOOR: ");
  xgg_display.print(isDoorClosed ? "CLOSED [OK]" : "OPEN [LOCKED]");

  // Main active status (Large text)
  xgg_display.setTextSize(2);
  xgg_display.setCursor(0, 27);
  xgg_display.print(statusTitle);

  // Sub-status & Pending Logs footer
  xgg_display.setTextSize(1);
  xgg_display.setCursor(0, 46);
  xgg_display.print(statusSub);

  xgg_display.setCursor(0, 56);
  xgg_display.print("Queue: ");
  xgg_display.print(xgg_pendingLogs);
  xgg_display.print(" | ");
  String ts = xgg_getTimestamp();
  if (ts.length() >= 19) {
    xgg_display.print(ts.substring(11, 19));
  } else {
    xgg_display.print(ts);
  }

  xgg_display.display();
}

// ============================================================================
// PCF8574 I2C Hardware Control
// ============================================================================

uint8_t xgg_readInputs() {
  Wire.beginTransmission(XGG_INPUT_I2C_ADDR);
  Wire.write(0xFF);
  Wire.endTransmission();

  Wire.requestFrom((uint8_t)XGG_INPUT_I2C_ADDR, (uint8_t)1);
  if (Wire.available()) {
    return Wire.read();
  }
  return 0xFF;
}

void xgg_setRelayBit(uint8_t bitIndex, bool active) {
  if (active) {
    xgg_relayState &= ~(1 << bitIndex);
  } else {
    xgg_relayState |= (1 << bitIndex);
  }
}

void xgg_applyRelays() {
  Wire.beginTransmission(XGG_RELAY_I2C_ADDR);
  Wire.write(xgg_relayState);
  Wire.endTransmission();
}

// ============================================================================
// Setup & Main Control Loop
// ============================================================================

void setup() {
  Serial.begin(115200);
  delay(300);

  Wire.begin(XGG_I2C_SDA, XGG_I2C_SCL);

  // Fail-safe startup: ensure all relays are OFF
  xgg_relayState = 0xFF;
  xgg_applyRelays();

  // Initialize OLED SSD1306
  if (xgg_display.begin(SSD1306_SWITCHCAPVCC, XGG_OLED_ADDR)) {
    xgg_oledReady = true;
    xgg_display.clearDisplay();
    xgg_display.setTextSize(1);
    xgg_display.setTextColor(SSD1306_WHITE);
    xgg_display.setCursor(10, 25);
    xgg_display.println("XGateGuard Starting...");
    xgg_display.display();
  } else {
    Serial.println("[WARN] SSD1306 OLED not found at 0x3C");
  }

  // Initialize Local Flash Storage (LittleFS)
  if (LittleFS.begin(true)) {
    xgg_fsReady = true;
    xgg_pendingLogs = xgg_countStoredLogs();
    Serial.printf("[FS] LittleFS mounted. Pending audit logs: %lu\n", xgg_pendingLogs);
  } else {
    Serial.println("[ERR] LittleFS mount failed!");
  }

  // Non-blocking Wi-Fi start + NTP setup
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(XGG_WIFI_SSID, XGG_WIFI_PASS);
  configTzTime(XGG_TZ_INFO, XGG_NTP_SERVER);

  xgg_appendAuditLog("SYSTEM_BOOT", "XGateGuard controller initialized");
}

void loop() {
  uint8_t rawInputs = xgg_readInputs();

  bool isDoorClosed  = !(rawInputs & (1 << XGG_BIT_DI1_DOOR));
  bool isBtn1Pressed = !(rawInputs & (1 << XGG_BIT_DI2_BTN1));
  bool isBtn2Pressed = !(rawInputs & (1 << XGG_BIT_DI3_BTN2));

  // Clear watchdog latch only when both trigger buttons are released
  if (!isBtn1Pressed && !isBtn2Pressed && xgg_watchdogTripped) {
    xgg_watchdogTripped = false;
    xgg_appendAuditLog("WATCHDOG_RESET", "Stuck button released - system cleared for standby");
  }

  String currentStateCode = "";
  String oledTitle = "";
  String oledSub = "";

  // 1. MASTER DOOR SAFETY INTERLOCK (Highest Priority)
  if (!isDoorClosed) {
    xgg_setRelayBit(XGG_BIT_R1_SAFETY1, false);
    xgg_setRelayBit(XGG_BIT_R2_SAFETY2, false);
    xgg_setRelayBit(XGG_BIT_R3_EXP1,    false);
    xgg_setRelayBit(XGG_BIT_R4_EXP2,    false);
    xgg_setRelayBit(XGG_BIT_R5_LAMP,    false);
    xgg_applyRelays();
    xgg_exposureStartTime = 0;

    currentStateCode = "DOOR_OPEN";
    oledTitle = "UNSAFE";
    oledSub   = "All units disarmed";

    if (currentStateCode != xgg_lastStateCode) {
      if (xgg_lastStateCode == "EXP_UNIT1" || xgg_lastStateCode == "EXP_UNIT2") {
        xgg_appendAuditLog("EMERGENCY_ABORT", "Door opened during active exposure! Power cut.");
      } else {
        xgg_appendAuditLog("DOOR_OPENED", "Room door opened - system locked");
      }
    }
  }
  // 2. WATCHDOG FAULT LATCH STATE
  else if (xgg_watchdogTripped) {
    xgg_setRelayBit(XGG_BIT_R1_SAFETY1, false);
    xgg_setRelayBit(XGG_BIT_R2_SAFETY2, false);
    xgg_setRelayBit(XGG_BIT_R3_EXP1,    false);
    xgg_setRelayBit(XGG_BIT_R4_EXP2,    false);
    xgg_setRelayBit(XGG_BIT_R5_LAMP,    false);
    xgg_applyRelays();

    currentStateCode = "WATCHDOG_FAULT";
    oledTitle = "WD FAULT!";
    oledSub   = "Release stuck button";
  }
  else {
    // 3. CLOSED DOOR NORMAL OPERATION MODES

    // Scenario A: Unit 1 (Vatech Green X) Exposure
    if (isBtn1Pressed && !isBtn2Pressed) {
      bool isExp1Active = !(xgg_relayState & (1 << XGG_BIT_R3_EXP1));
      if (!isExp1Active) {
        xgg_exposureStartTime = millis();
        xgg_setRelayBit(XGG_BIT_R1_SAFETY1, true);
        xgg_setRelayBit(XGG_BIT_R2_SAFETY2, false);
        xgg_setRelayBit(XGG_BIT_R4_EXP2,    false);
        xgg_setRelayBit(XGG_BIT_R5_LAMP,    true);
        xgg_applyRelays();
        delay(XGG_ARMING_DELAY_MS);
      }

      // Check Watchdog Timeout
      if (millis() - xgg_exposureStartTime > XGG_MAX_EXPOSURE_MS) {
        xgg_watchdogTripped = true;
        xgg_setRelayBit(XGG_BIT_R1_SAFETY1, false);
        xgg_setRelayBit(XGG_BIT_R3_EXP1,    false);
        xgg_setRelayBit(XGG_BIT_R5_LAMP,    false);
        xgg_applyRelays();

        currentStateCode = "WATCHDOG_FAULT";
        oledTitle = "WD FAULT!";
        oledSub   = "U1 timeout (>25s)";
        xgg_appendAuditLog("STUCK_BUTTON_FAULT", "Unit 1 exposure exceeded 25s max timeout - forced cutoff");
      } else {
        xgg_setRelayBit(XGG_BIT_R3_EXP1, true);
        xgg_applyRelays();

        unsigned long elapsedSec = (millis() - xgg_exposureStartTime) / 1000;
        currentStateCode = "EXP_UNIT1";
        oledTitle = "VATECH ON";
        oledSub   = "Exp: " + String(elapsedSec) + "s | EzRay LOCK";

        if (currentStateCode != xgg_lastStateCode) {
          xgg_appendAuditLog("EXPOSURE_START_U1", "Unit 1 (Vatech Green X) exposure started, Lamp ON");
        }
      }
    }
    // Scenario B: Unit 2 (EzRay Air W) Exposure
    else if (isBtn2Pressed && !isBtn1Pressed) {
      bool isExp2Active = !(xgg_relayState & (1 << XGG_BIT_R4_EXP2));
      if (!isExp2Active) {
        xgg_exposureStartTime = millis();
        xgg_setRelayBit(XGG_BIT_R1_SAFETY1, false);
        xgg_setRelayBit(XGG_BIT_R2_SAFETY2, true);
        xgg_setRelayBit(XGG_BIT_R3_EXP1,    false);
        xgg_setRelayBit(XGG_BIT_R5_LAMP,    true);
        xgg_applyRelays();
        delay(XGG_ARMING_DELAY_MS);
      }

      // Check Watchdog Timeout
      if (millis() - xgg_exposureStartTime > XGG_MAX_EXPOSURE_MS) {
        xgg_watchdogTripped = true;
        xgg_setRelayBit(XGG_BIT_R2_SAFETY2, false);
        xgg_setRelayBit(XGG_BIT_R4_EXP2,    false);
        xgg_setRelayBit(XGG_BIT_R5_LAMP,    false);
        xgg_applyRelays();

        currentStateCode = "WATCHDOG_FAULT";
        oledTitle = "WD FAULT!";
        oledSub   = "U2 timeout (>25s)";
        xgg_appendAuditLog("STUCK_BUTTON_FAULT", "Unit 2 exposure exceeded 25s max timeout - forced cutoff");
      } else {
        xgg_setRelayBit(XGG_BIT_R4_EXP2, true);
        xgg_applyRelays();

        unsigned long elapsedSec = (millis() - xgg_exposureStartTime) / 1000;
        currentStateCode = "EXP_UNIT2";
        oledTitle = "EZRAY ON";
        oledSub   = "Exp: " + String(elapsedSec) + "s | Vatech LOCK";

        if (currentStateCode != xgg_lastStateCode) {
          xgg_appendAuditLog("EXPOSURE_START_U2", "Unit 2 (EzRay Air W) exposure started, Lamp ON");
        }
      }
    }
    // Scenario C: Standby OR Simultaneous Trigger Fault
    else {
      xgg_exposureStartTime = 0;
      xgg_setRelayBit(XGG_BIT_R1_SAFETY1, true);
      xgg_setRelayBit(XGG_BIT_R2_SAFETY2, true);
      xgg_setRelayBit(XGG_BIT_R3_EXP1,    false);
      xgg_setRelayBit(XGG_BIT_R4_EXP2,    false);
      xgg_setRelayBit(XGG_BIT_R5_LAMP,    false);
      xgg_applyRelays();

      if (isBtn1Pressed && isBtn2Pressed) {
        currentStateCode = "FAULT_DUAL_BTN";
        oledTitle = "FAULT!";
        oledSub   = "Dual trigger blocked";

        if (currentStateCode != xgg_lastStateCode) {
          xgg_appendAuditLog("FAULT_DUAL_TRIGGER", "Both exposure buttons pressed simultaneously");
        }
      } else {
        currentStateCode = "STANDBY";
        oledTitle = "READY";
        oledSub   = "U1 & U2 Armed | Lamp OFF";

        if (currentStateCode != xgg_lastStateCode) {
          if (xgg_lastStateCode == "EXP_UNIT1") {
            xgg_appendAuditLog("EXPOSURE_END_U1", "Unit 1 (Vatech Green X) exposure completed");
          } else if (xgg_lastStateCode == "EXP_UNIT2") {
            xgg_appendAuditLog("EXPOSURE_END_U2", "Unit 2 (EzRay Air W) exposure completed");
          } else if (xgg_lastStateCode == "DOOR_OPEN") {
            xgg_appendAuditLog("DOOR_CLOSED", "Room door closed - units armed");
          }
        }
      }
    }
  }

  xgg_lastStateCode = currentStateCode;
  xgg_updateOLED(isDoorClosed, oledTitle, oledSub);

  // Sync logs ONLY when in safe/idle state
  if (currentStateCode == "STANDBY" || currentStateCode == "DOOR_OPEN" || currentStateCode == "WATCHDOG_FAULT") {
    if (millis() - xgg_lastSyncAttempt > XGG_SYNC_INTERVAL_MS) {
      xgg_lastSyncAttempt = millis();
      xgg_syncAuditLogs();
    }
  }

  delay(20);
}
