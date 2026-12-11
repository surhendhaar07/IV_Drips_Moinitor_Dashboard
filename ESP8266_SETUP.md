# IV Drips Monitor & Telemetry Platform - Hardware & Firebase Integration

## 1. System Overview
This web application is a Hospital Management & Telemetry Dashboard for IV Drip Monitoring, paired directly with the ESP8266 firmware located at:
📁 **[`esp8266/IV_Drips_Monitor_ESP8266.ino`](./esp8266/IV_Drips_Monitor_ESP8266.ino)**

---

## 2. Hardware Pinout & Architecture (ESP8266)

| Component | ESP8266 Pin | Pin Type | Function / Status |
| :--- | :--- | :--- | :--- |
| **Non-Contact Liquid Sensor (7.5V via XL6009)** | `D5` (GPIO 14) | Digital Input | **PENDING INTERFACE VERIFICATION**: Measured `7.2V` (liquid) / `0V` (empty). Proposed `33kΩ/10kΩ` divider yields `1.67V` (unreliable HIGH). Do **not** connect `7.2V` directly or set `SENSOR_INTERFACE_VERIFIED true` until 3.3V interface is verified. |
| **Active 5V Buzzer** | `D6` (GPIO 12) | Digital Output | Hardware timer (`Ticker`) pulses at 200ms beep / 250ms gap independently of Wi-Fi |
| **Actuator (Stepper Motor)** | *Pending* | Digital/Driver | Transitioned from previous SG90 servo (`D4`). Stepper pins marked **PENDING** until hardware wiring is confirmed (`ACTUATOR_CONFIG_VERIFIED false`). |
| **SSD1306 0.96" OLED Display** | `D1` (SDA), `D2` (SCL) | I2C (0x3C) | Displays Battery %, Connectivity (`ONLINE`/`OFFLINE`/`FB_ERR`), Sensor State, and Actuator State |
| **2S LiPo Pack (7.4V–8.4V) + 2S BMS** | `A0` (ADC0) | Analog Input | Requires verified voltage divider scaling 8.4V down to `<= 3.2V` at `A0` |
| **MP1584EN Buck (5V) + Caps** | `VIN` / `GND` | Power Rail | Supplies regulated 5V to NodeMCU VIN (with parallel `10µF 25V` electrolytic + `100nF` ceramic caps) |
| **XL6009 Boost (7.5V)** | Sensor Supply | Power Rail | Regulated 7.5V output dedicated to non-contact liquid level sensor |

> ⚠️ **Charging Safety**: Do **NOT** connect a 1S charging module to the 2S LiPo pack. Use a proper 2S `8.4V` CC/CV charger with the 2S balancing BMS retained.

---

## 3. Firebase Realtime Database Synchronization Schema

The dashboard connects directly to your Firebase Realtime Database at:
`https://YOUR_PROJECT_ID-default-rtdb.firebaseio.com/`

### Path: `/devices/{deviceId}`
The Firebase Realtime Database strictly stores **only the 6 IoT telemetry & control variables** synchronized between the physical ESP8266 node and the Web Dashboard:

```json
{
  "battery": 94,
  "flowStatus": "offline",
  "lastSeen": 0,
  "level": 100,
  "servoCommand": "OPEN",
  "status": "offline"
}
```

| Key | Type | Description |
| :--- | :--- | :--- |
| `battery` | `int` | Battery capacity (0–100%) |
| `flowStatus` | `String` | Flow status: `"open"`, `"clamped"`, or `"offline"` |
| `lastSeen` | `long` | ESP8266 uptime heartbeat (`millis()`) or `0` when offline |
| `level` | `int` | Liquid level: `100` (liquid detected) or `0` (not detected / error) |
| `servoCommand` | `String` | Remote dashboard command: `"OPEN"` or `"CLAMP"` |
| `status` | `String` | Device health status: `"normal"`, `"low"`, `"empty"`, `"sensor_error"`, or `"offline"` |

> 🔒 **Clinical Data Separation**: All patient admission data, doctor/nurse duty rosters, prescriptions, and room/bed allocations are stored in the browser's client-side **SQLite database** (`sqliteService.js`), keeping Firebase RTDB ultra-lightweight and focused strictly on live IoT telemetry.

### Path: `/alerts/{timestamp}`
Logged automatically **once per confirmed `LIQUID_NOT_DETECTED` event** (never for `SENSOR_ERROR` or `Offline`):
```json
{
  "type": "empty",
  "deviceId": "IV-DEVICE-001",
  "level": 0,
  "battery": 0,
  "timestamp": 1792135716625,
  "acknowledged": false
}
```

---

## 4. Offline Resilience & 20-Second Heartbeat Indicator
- Local sensor reading, buzzer alerting (`Ticker` interrupt), and OLED updates run **100% independently of Wi-Fi and Firebase**.
- When Wi-Fi drops, the ESP8266 avoids blocking or restarting, buffers state changes in a chronological offline ring buffer, and reconnects automatically every 15s.
- The web dashboard monitors `lastSeen` / `last_updated` and Firebase `.info/connected`. If no heartbeat arrives for **more than 20 seconds**, the device connectivity status transitions to **`Device Offline`** without misclassifying it as an empty IV bag.

---

## 5. Required Arduino Libraries
Install the following via the Arduino Library Manager:
1. **Firebase ESP8266 Client** (by Mobizt)
2. **Blynk** (by Volodymyr Shymanskyy)
3. **Adafruit SSD1306** (by Adafruit)
4. **Adafruit GFX Library** (by Adafruit)
5. **Ticker** (ESP8266 built-in)
