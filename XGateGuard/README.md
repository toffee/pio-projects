# XGateGuard (`xgg`) — Radiology Room Interlock & Audit Controller

**XGateGuard (`xgg`)** is an autonomous hardware interlock, safety controller, and local-first audit logger built on the **KinCony KC868-A6 (ESP32)** industrial relay board. It coordinates a shared radiology room housing two X-ray systems, ensuring door safety interlocks, mutual exclusion between units, automatic hallway warning lamp control, and persistent exposure logging.

---

## 1. System Specifications

* **Controller Board:** KinCony KC868-A6 (ESP32-WROOM-32E, 6 opto-isolated digital inputs, 6 dry-contact 10A relays, I2C bus, built-in/external SSD1306 OLED support).
* **Power Supply:** 12V DC stabilized (recommended 12.0V–12.8V, min. 2A; e.g., Mean Well SCP-35-12 with battery backup option).
* **I/O Expanders:**
  * Digital Inputs (`DI1`–`DI6`): **PCF8574** at I2C address `0x22` (`SDA = GPIO4`, `SCL = GPIO15`), active LOW (triggered when shorted to `GND`).
  * Relays (`R1`–`R6`): **PCF8574** at I2C address `0x24`, active LOW logic (`0` = energized/closed, `1` = de-energized/open).
* **Local Display:** 0.96" OLED **SSD1306** (128x64) at I2C address `0x3C`.
* **Audit Storage & Sync:**
  * Non-volatile **LittleFS** flash storage (`/xgg_audit.jsonl`) with a 500 KB safety cap.
  * Store-and-forward HTTP `POST` synchronization (JSON array payload) triggered only during safe/idle states (`STANDBY`, `DOOR_OPEN`, `WATCHDOG_FAULT`), automatically purging local storage upon HTTP `2xx` confirmation.
  * Hybrid timestamping: NTP (`pool.ntp.org`, Romania timezone `EET-2EEST`) with automatic fallback to relative uptime (`UPTIME_xxxxs`) when offline.
* **Safety Watchdog:** Configurable maximum continuous exposure timer (`XGG_MAX_EXPOSURE_MS = 25000` ms) to detect and cut off mechanically stuck exposure buttons.

---

## 2. Controlled X-Ray Equipment Overview

Both controlled units comply with IEC 60601-2-63 and operate exclusively in **Dead-Man Switch** mode (the exposure switch must be held continuously throughout radiation emission; releasing it early immediately aborts X-ray generation).

| Parameter | Unit 1: Vatech Green X (`PHT-75CHS`) | Unit 2: Vatech EzRay Air W (`VEX-S300W`) |
| :--- | :--- | :--- |
| **System Type** | 4-in-1 Extraoral (CBCT 3D, Panoramic, Cephalometric, 3D Scan) | Wall-mounted Intraoral X-Ray Unit |
| **Typical Exposure Time** | `1.9 s` (Ceph) up to `14–18 s` (Pano / CBCT Endo) | `0.05 s` – `0.5 s` |
| **Trigger Mode** | Dead-Man Switch (continuous hold until scan completes) | Dead-Man Switch (continuous hold until beep ends) |
| **Safety Port** | **Door Lock Port** (Main controller board) | **Door Interlock Port** (PowerBox Assembly) |
| **Trigger Port** | **Exposure Switch Port** | **Exposure Switch Port** |

---

## 3. Wiring & Pin Mapping

### Power & I2C

* **`+12V` / `GND`:** 12V DC regulated power input (note: the USB-C port on KC868-A6 is opto-isolated and requires 12V power to enumerate the CH340 USB-Serial chip).
* **OLED Display:** Connected to the dedicated 4-pin I2C header (`VCC`, `GND`, `SDA = GPIO4`, `SCL = GPIO15`).

### Digital Inputs (`PCF8574 @ 0x22`)

All inputs are dry-contact loops wired between the input terminal and the input bank **`GND`**:

| KC868-A6 Terminal | Signal Name | Connected Device | Active State |
| :--- | :--- | :--- | :--- |
| **`DI1` + `GND`** | `DOOR_CLOSED` | Magnetic door reed switch | Closed (`LOW`) when room door is shut |
| **`DI2` + `GND`** | `BTN_UNIT1` | Operator exposure hand-switch for **Vatech Green X** | Closed (`LOW`) while operator holds button |
| **`DI3` + `GND`** | `BTN_UNIT2` | Operator exposure hand-switch for **EzRay Air W** | Closed (`LOW`) while operator holds button |

### Relay Outputs (`PCF8574 @ 0x24`)

Relays `R1`–`R4` operate as isolated **dry contacts** (`COM` + `NO`). Relay `R5` switches the 230V AC hallway warning lamp:

| KC868-A6 Relay | Contacts Used | Connected Circuit | Function |
| :--- | :--- | :--- | :--- |
| **Relay 1 (`R1`)** | `COM1` – `NO1` | **Vatech Green X** — *Door Lock Port* | Closed when safe to arm Unit 1; opens on door open or Unit 2 exposure |
| **Relay 2 (`R2`)** | `COM2` – `NO2` | **EzRay Air W** — *Door Interlock Port* | Closed when safe to arm Unit 2; opens on door open or Unit 1 exposure |
| **Relay 3 (`R3`)** | `COM3` – `NO3` | **Vatech Green X** — *Exposure Switch Port* | Closes 50 ms after `R1` arming to trigger radiation |
| **Relay 4 (`R4`)** | `COM4` – `NO4` | **EzRay Air W** — *Exposure Switch Port* | Closes 50 ms after `R2` arming to trigger radiation |
| **Relay 5 (`R5`)** | `COM5` – `NO5` | **Hallway Warning Lamp** (`230V AC Live`) | Energizes the external X-Ray warning sign during active exposure |

> **Clinical Safety Note:** Verify with Vatech installation documentation whether the specific firmware revision of each unit expects a Normally Open (`NO`) or Normally Closed (`NC`) dry contact on its Door Interlock port, and ensure compliance with local radiological authority (e.g., CNCAN) hardware double-interlock requirements.

---

## 4. Operating Modes & State Machine

1. **Master Door Interlock (`DOOR_OPEN` -> OLED: `UNSAFE`)**
   * **Condition:** `DI1` is open (door is ajar or open).
   * **Action:** Relays `R1`, `R2`, `R3`, `R4`, and `R5` are immediately de-energized. Neither X-ray unit can be armed or triggered, and the hallway lamp remains OFF.
   * **Audit Event:** Logs `DOOR_OPENED` (or `EMERGENCY_ABORT` if opened while an exposure was active).

2. **Standby Mode (`STANDBY` -> OLED: `READY`)**
   * **Condition:** `DI1` is closed (door shut) and neither trigger button (`DI2`, `DI3`) is pressed.
   * **Action:** `R1` (Safety 1) and `R2` (Safety 2) are energized so both units remain armed and ready on their control consoles. Exposure relays (`R3`, `R4`) and the hallway lamp (`R5`) are OFF.

3. **Unit 1 Active Exposure (`EXP_UNIT1` -> OLED: `VATECH ON`)**
   * **Condition:** `DI1` closed, `DI2` pressed, `DI3` released.
   * **Action:** `R2` (EzRay Safety) opens immediately to lock out Unit 2; `R1` (Vatech Safety) is confirmed closed; `R5` (Hallway Lamp) turns ON; after a `50 ms` stabilization delay, `R3` closes to initiate Vatech Green X exposure. Releasing `DI2` immediately drops `R3` and `R5` and returns to `STANDBY`.

4. **Unit 2 Active Exposure (`EXP_UNIT2` -> OLED: `EZRAY ON`)**
   * **Condition:** `DI1` closed, `DI3` pressed, `DI2` released.
   * **Action:** `R1` (Vatech Safety) opens immediately to lock out Unit 1; `R2` (EzRay Safety) is confirmed closed; `R5` (Hallway Lamp) turns ON; after `50 ms`, `R4` closes to initiate EzRay Air W exposure.

5. **Simultaneous Trigger Fault (`FAULT_DUAL_BTN` -> OLED: `FAULT!`)**
   * **Condition:** Both `DI2` and `DI3` are pressed at the same time.
   * **Action:** Both exposure relays (`R3`, `R4`) and the lamp (`R5`) remain OFF, and `FAULT_DUAL_TRIGGER` is logged.

6. **Stuck-Button Watchdog Fault (`WATCHDOG_FAULT` -> OLED: `WD FAULT!`)**
   * **Condition:** Either `DI2` or `DI3` remains continuously held for more than **25 seconds** (`XGG_MAX_EXPOSURE_MS`).
   * **Action:** All relays (`R1`–`R5`) drop immediately, `STUCK_BUTTON_FAULT` is logged, and the system latches in fault state until both trigger buttons are physically released (`WATCHDOG_RESET`).

---

## 5. Bench Test Simulation Setup & Test Cases

### Laboratory Bench Simulation (12V DC Only)

To test all states safely on a workbench without X-ray machines or 230V AC:

* **Inputs:** Wire a magnetic reed switch across `DI1`–`GND` (door) and two momentary push-buttons (or jumper wires) across `DI2`–`GND` and `DI3`–`GND`.
* **Outputs:** Connect `+12V` in parallel to `COM1`–`COM5`. Wire each `NO1`–`NO5` terminal through a **`1 kΩ` (0.25W) current-limiting resistor** to the anode (`+`) of a 5 mm LED, with all LED cathodes (`-`) tied to `GND`:
  * `R1` (`NO1`) -> Green LED 1 (*Vatech Armed*)
  * `R2` (`NO2`) -> Green LED 2 (*EzRay Armed*)
  * `R3` (`NO3`) -> Red LED 1 (*Vatech Exposing*)
  * `R4` (`NO4`) -> Red LED 2 (*EzRay Exposing*)
  * `R5` (`NO5`) -> Yellow/Blue LED (*Hallway Lamp*)

### Verification Test Matrix

| Test ID | Scenario | Input Action | Expected Relay / LED Behavior | Expected OLED & Audit Log |
| :--- | :--- | :--- | :--- | :--- |
| **TC-01** | Power-On with Door Open | Apply 12V with `DI1` open | All LEDs OFF (`R1`–`R5` open) | OLED: `UNSAFE` / Log: `SYSTEM_BOOT`, `DOOR_OPENED` |
| **TC-02** | Trigger Attempt While Door Open | Press `DI2` or `DI3` with `DI1` open | All LEDs remain OFF; triggers ignored | OLED: `UNSAFE` / No exposure logged |
| **TC-03** | Close Room Door | Close `DI1` (`GND`) | Green LED 1 & 2 ON; Red & Lamp LEDs OFF | OLED: `READY` / Log: `DOOR_CLOSED` |
| **TC-04** | Unit 1 Exposure & Mutual Exclusion | Hold `DI2` (keep `DI1` closed) | Green LED 2 turns OFF; Lamp & Red LED 1 turn ON | OLED: `VATECH ON` / Log: `EXPOSURE_START_U1` -> `EXPOSURE_END_U1` on release |
| **TC-05** | Unit 2 Exposure & Mutual Exclusion | Hold `DI3` (keep `DI1` closed) | Green LED 1 turns OFF; Lamp & Red LED 2 turn ON | OLED: `EZRAY ON` / Log: `EXPOSURE_START_U2` -> `EXPOSURE_END_U2` on release |
| **TC-06** | Simultaneous Button Press | Press `DI2` and `DI3` together | Red LEDs & Lamp OFF; Green LEDs ON | OLED: `FAULT!` / Log: `FAULT_DUAL_TRIGGER` |
| **TC-07** | Emergency Door Open Mid-Exposure | Hold `DI2`, then open `DI1` | All LEDs (`R1`–`R5`) turn OFF instantaneously | OLED: `UNSAFE` / Log: `EMERGENCY_ABORT` |
| **TC-08** | Stuck-Button Watchdog (>25s) | Hold `DI2` continuously for >25 s | All LEDs cut off at 25.0 s; stays latched until `DI2` is released | OLED: `WD FAULT!` / Log: `STUCK_BUTTON_FAULT` -> `WATCHDOG_RESET` |
| **TC-09** | Offline Audit & Bulk Sync | Trigger events with Wi-Fi OFF, then restore Wi-Fi | `Queue` increments on OLED while offline; resets to `0` upon HTTP `200` sync | Serial: `[SYNC] Successfully uploaded logs...` |

---
*This is for informational purposes only. For medical advice or diagnosis, consult a professional. AI responses may include mistakes.*
