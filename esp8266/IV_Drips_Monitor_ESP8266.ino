// =========================================================================
// IV Drip Monitor Telemetry - ESP8266 Firmware (Offline-Resilient & Safe)
// =========================================================================
// Hardware Configuration (Updated):
// - MCU: NodeMCU ESP8266 (ESP-12E, CP2102, 3.3V GPIO logic)
// - Power: 2S LiPo (7.4V nominal / 8.4V full) with 2S BMS + balancing
//          -> MP1584EN Buck (5.0V to VIN/GND + 10uF 25V & 100nF caps)
//          -> XL6009 Boost (7.5V to Non-Contact Liquid Level Sensor)
// - Sensor: Output ~5.0V (liquid) / 0V (no liquid) via Option A divider
//           (20k [2x10k] top / 33k bottom -> ~3.11V at D5 / GPIO14).
// - Actuator: SG90 Servo Clamp on D4 / GPIO2 (90 deg = CLAMPED, 120 deg = OPEN)
//             with zero delay on empty liquid detection.
// =========================================================================

#define BLYNK_TEMPLATE_ID   "TMPL3cRFO-a6I"
#define BLYNK_TEMPLATE_NAME "IV Drips Monitor"
#define BLYNK_AUTH_TOKEN    "Og3k7JHKay-1w_Qhp3zPnEQ8KPPs0fkg"

// ===== Hardware Verification Gates =====
// 1. Sensor Interface (D5 / GPIO14):
//    Verified working on hardware (HIGH = Liquid Detected, LOW = No Liquid).
//    SAFETY REMINDER: Never feed 7.2V directly to GPIO; keep voltage <= 3.3V.
#define SENSOR_INTERFACE_VERIFIED true
#define SENSOR_ACTIVE_LEVEL       HIGH

// 2. Servo Clamp Actuator Configuration (D4 / GPIO2):
//    SG90 Servo on D4 (90 deg = CLAMPED, 120 deg = OPEN) with immediate 0ms reaction.
#define ACTUATOR_CONFIG_VERIFIED  true
const int SERVO_OPEN_ANGLE  = 120;
const int SERVO_CLAMP_ANGLE = 90;

// 3. 2S Battery Voltage Divider Verification:
//    Verified on hardware: 2S 7.4V -> 1.60V at A0 (~0.2162 divider ratio via 33k/10k).
//    Scaled for 2S LiPo range: 6.4V (0% -> ~1.38V -> raw 442) to 8.4V (100% -> ~1.82V -> raw 581).
//    7.4V (~1.60V -> raw ~511) reads ~50%. NEVER exceed 3.2V on NodeMCU A0!
#define BATTERY_DIVIDER_VERIFIED  true
const int BATTERY_RAW_EMPTY = 442; // 6.4V (0% for measured 7.4V -> 1.60V divider)
const int BATTERY_RAW_FULL  = 581; // 8.4V (100% for measured 7.4V -> 1.60V divider)

// ===== Libraries =====
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESP8266WiFi.h>
#include <BlynkSimpleEsp8266.h>
#include <Ticker.h>
#include <Servo.h>
#include <FirebaseESP8266.h>

// ===== Firebase Objects =====
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

// ===== OLED Setup =====
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// ===== Preserved NodeMCU Pin Configuration =====
const byte SensePin  = D5;   // GPIO14 - Non-contact Liquid Sensor (via verified 3.3V interface ONLY)
const byte BuzzerPin = D6;   // GPIO12 - Active 5V Buzzer
const byte ServoPin  = D4;   // GPIO2  - SG90 Micro Servo Clamp
const byte SDA_PIN   = D1;   // GPIO5  - OLED I2C SDA
const byte SCL_PIN   = D2;   // GPIO4  - OLED I2C SCL

Servo myServo;

// ===== Wi-Fi Credentials =====
char ssid[] = "LAPTOP-SIJFUAAV 3156";
char pass[] = "priiyaa3";

// ===== Firebase RTDB Credentials =====
#define DATABASE_URL    "https://iv-drips-monitor-8-e6682-default-rtdb.firebaseio.com"
#define DATABASE_SECRET "iRYSiGLJNU884wdLmOskwnNttTd36r8tp6rfFycb"

// ===== Device Identity =====
String deviceId = "IV-DEVICE-001";

// ===== Sensor Logical States =====
enum SensorState {
  STATE_LIQUID_DETECTED,
  STATE_LIQUID_NOT_DETECTED,
  STATE_SENSOR_ERROR
};

SensorState currentSensorState = STATE_SENSOR_ERROR;
SensorState lastSyncedSensorState = STATE_SENSOR_ERROR;
bool hasSyncedAtLeastOnce = false;
String sensorVoltageState = "INTERFACE_PENDING";

// ===== Immediate Sensing & Electrical Stability Filter =====
int lastRawReading = LOW;
int stableReading = LOW;
unsigned long lastDebounceTime = 0;
const unsigned long SENSE_DEBOUNCE_MS = 0; // Zero delay between no-liquid detection & servo clamp

// Detect severe erratic electrical noise (e.g., loose/floating wire)
unsigned long chatterWindowStart = 0;
int chatterTransitionCount = 0;
const unsigned long CHATTER_WINDOW_MS = 300;
const int CHATTER_ERROR_THRESHOLD = 12;
bool electricalInstabilityError = false;
unsigned long instabilityClearTime = 0;
const unsigned long INSTABILITY_HOLD_MS = 3000;

// ===== Actuator Logical State (Hardware-Safe Placeholder) =====
bool manualClamped = false;
bool autoClamped   = false;
String lastServoCmd = "";

// ===== Buzzer Hardware Timer Interrupt (Independent of Wi-Fi & Firebase) =====
const unsigned int BUZZER_BEEP_MS = 200;
const unsigned int BUZZER_GAP_MS  = 250;
#define BUZZER_TICK_MS 50
const int BEEP_TICKS  = BUZZER_BEEP_MS / BUZZER_TICK_MS;
const int GAP_TICKS   = BUZZER_GAP_MS / BUZZER_TICK_MS;
const int CYCLE_TICKS = BEEP_TICKS + GAP_TICKS;

Ticker buzzerTicker;
volatile bool isBuzzerAlertActive = false;
volatile int buzzerTickCount = 0;

void buzzerTimerCallback() {
  if (!isBuzzerAlertActive) {
    digitalWrite(BuzzerPin, LOW);
    buzzerTickCount = 0;
    return;
  }
  digitalWrite(BuzzerPin, (buzzerTickCount < BEEP_TICKS) ? HIGH : LOW);
  buzzerTickCount++;
  if (buzzerTickCount >= CYCLE_TICKS) {
    buzzerTickCount = 0;
  }
}

// ===== Connectivity & Sync State (Non-Blocking) =====
bool wifiConnected = false;
bool firebaseSyncOk = false;
bool blynkInitialized = false;
bool emptyAlertSentForCycle = false;

unsigned long lastWifiAttemptTime = 0;
const unsigned long WIFI_RECONNECT_INTERVAL_MS = 15000;

// Cloud Sync Timer (Old proven 2-second interval, or immediate on state change)
unsigned long lastSyncTime = 0;
const unsigned long SYNC_INTERVAL_MS = 2000;
bool forceImmediateSync = false;

unsigned long lastOledTime = 0;
const unsigned long OLED_INTERVAL_MS = 250;

unsigned long lastBlynkAlertTime = 0;
const unsigned long BLYNK_ALERT_INTERVAL_MS = 60000;

unsigned long lastPendingWarnTime = 0;

// ===== Offline Event Queue (Chronological Replay on Reconnect) =====
struct OfflineEvent {
  SensorState state;
  int battery;
  unsigned long uptimeMs;
  bool isEmptyAlert;
  bool valid;
};

#define EVENT_QUEUE_SIZE 16
OfflineEvent eventQueue[EVENT_QUEUE_SIZE];
int queueHead = 0;
int queueTail = 0;
int queueCount = 0;

void enqueueOfflineEvent(SensorState state, int battery, bool isEmptyAlert) {
  // Prevent flooding queue with identical consecutive events
  if (queueCount > 0) {
    int lastIdx = (queueTail - 1 + EVENT_QUEUE_SIZE) % EVENT_QUEUE_SIZE;
    if (eventQueue[lastIdx].valid && eventQueue[lastIdx].state == state) {
      return;
    }
  }
  eventQueue[queueTail].state = state;
  eventQueue[queueTail].battery = battery;
  eventQueue[queueTail].uptimeMs = millis();
  eventQueue[queueTail].isEmptyAlert = isEmptyAlert;
  eventQueue[queueTail].valid = true;
  queueTail = (queueTail + 1) % EVENT_QUEUE_SIZE;
  if (queueCount < EVENT_QUEUE_SIZE) {
    queueCount++;
  } else {
    queueHead = (queueHead + 1) % EVENT_QUEUE_SIZE; // Overwrite oldest if full
  }
  Serial.print("[OFFLINE BUFFER] Queued state event. Count=");
  Serial.println(queueCount);
}

// ===== Helper Functions =====
const char* sensorStateToString(SensorState s) {
  switch (s) {
    case STATE_LIQUID_DETECTED:     return "LIQUID_DETECTED";
    case STATE_LIQUID_NOT_DETECTED: return "LIQUID_NOT_DETECTED";
    default:                        return "SENSOR_ERROR";
  }
}

const char* sensorStateToLegacyStatus(SensorState s, int batteryPercent) {
  if (s == STATE_SENSOR_ERROR) {
    return "sensor_error";
  }
  if (s == STATE_LIQUID_NOT_DETECTED) {
    return "empty";
  }
  if (batteryPercent < 20) {
    return "low";
  }
  return "normal";
}

int readBatteryPercent() {
  static bool initialized = false;
  static unsigned long lastReadMs = 0;
  static int cachedPct = 0;

  unsigned long now = millis();
  if (!initialized || (now - lastReadMs >= 500)) {
    lastReadMs = now;
    initialized = true;

    long sum = 0;
    for (int i = 0; i < 8; i++) {
      sum += analogRead(A0);
    }
    int raw = (int)(sum / 8);

    if (!BATTERY_DIVIDER_VERIFIED && raw < 50) {
      cachedPct = 0;
    } else {
      int pct = map(raw, BATTERY_RAW_EMPTY, BATTERY_RAW_FULL, 0, 100);
      cachedPct = constrain(pct, 0, 100);
    }
  }
  return cachedPct;
}

void engageActuatorClamp(bool clamp) {
#if ACTUATOR_CONFIG_VERIFIED
  int targetAngle = clamp ? SERVO_CLAMP_ANGLE : SERVO_OPEN_ANGLE;
  myServo.attach(ServoPin);
  myServo.write(targetAngle);
  delay(300);       // Allow mechanical travel to complete
  myServo.detach(); // Detach to prevent jitter and Wi-Fi brownout spikes
  Serial.print(clamp ? ">>> [SERVO] Clamped immediately at " : ">>> [SERVO] Opened at ");
  Serial.print(targetAngle);
  Serial.println(" deg.");
#else
  (void)clamp;
#endif
}

// =========================================================================
// TASK 1: SENSOR MONITORING (Highest Priority, Runs Offline & Online)
// =========================================================================
void taskSensorMonitor() {
#if !SENSOR_INTERFACE_VERIFIED
  // Electrical safety lock: do NOT interpret unverified 1.67V divider as valid HIGH/LOW
  currentSensorState = STATE_SENSOR_ERROR;
  sensorVoltageState = "INTERFACE_PENDING";

  if (millis() - lastPendingWarnTime > 10000) {
    lastPendingWarnTime = millis();
    Serial.println("[PENDING] Sensor interface NOT verified (33k/10k divider yields ~1.67V). Reporting SENSOR_ERROR safely.");
  }
  return;
#else
  int raw = digitalRead(SensePin);
  unsigned long now = millis();

  if (raw != lastRawReading) {
    lastRawReading = raw;
    lastDebounceTime = now;

    // Track rapid transitions to catch floating/uncertain electrical signals
    if (now - chatterWindowStart > CHATTER_WINDOW_MS) {
      chatterWindowStart = now;
      chatterTransitionCount = 1;
    } else {
      chatterTransitionCount++;
      if (chatterTransitionCount >= CHATTER_ERROR_THRESHOLD) {
        electricalInstabilityError = true;
        instabilityClearTime = now + INSTABILITY_HOLD_MS;
      }
    }
  }

  if (electricalInstabilityError) {
    if (now < instabilityClearTime) {
      if (currentSensorState != STATE_SENSOR_ERROR) {
        currentSensorState = STATE_SENSOR_ERROR;
        sensorVoltageState = "UNSTABLE";
        forceImmediateSync = true;
        Serial.println("[SENSOR ERROR] Unstable electrical transitions detected on SensePin!");
      }
      return;
    } else {
      electricalInstabilityError = false;
      chatterTransitionCount = 0;
    }
  }

  if ((now - lastDebounceTime) >= SENSE_DEBOUNCE_MS) {
    stableReading = raw;
    SensorState nextState = (stableReading == SENSOR_ACTIVE_LEVEL)
                              ? STATE_LIQUID_DETECTED
                              : STATE_LIQUID_NOT_DETECTED;

    if (nextState != currentSensorState) {
      currentSensorState = nextState;
      sensorVoltageState = (nextState == STATE_LIQUID_DETECTED) ? "ACTIVE" : "LOW_0V";
      forceImmediateSync = true;

      if (nextState == STATE_LIQUID_NOT_DETECTED) {
        Serial.println(">>> [LOCAL EVENT] LIQUID_NOT_DETECTED! Clamping servo immediately. <<<");
        if (!autoClamped && !manualClamped) {
          autoClamped = true;
          engageActuatorClamp(true);
        }
        if (!wifiConnected || !firebaseSyncOk) {
          enqueueOfflineEvent(nextState, readBatteryPercent(), !emptyAlertSentForCycle);
        }
      } else {
        Serial.println(">>> [LOCAL EVENT] LIQUID_DETECTED! Normal condition restored. <<<");
        emptyAlertSentForCycle = false;
        if (autoClamped && !manualClamped) {
          autoClamped = false;
          engageActuatorClamp(false);
        }
        if (!wifiConnected || !firebaseSyncOk) {
          enqueueOfflineEvent(nextState, readBatteryPercent(), false);
        }
      }
    } else if (currentSensorState == STATE_LIQUID_NOT_DETECTED && !autoClamped && !manualClamped) {
      autoClamped = true;
      engageActuatorClamp(true);
      forceImmediateSync = true;
    }
  }
#endif
}

// =========================================================================
// TASK 2: LOCAL ALERTS & OLED DISPLAY (100% Independent of Wi-Fi/Firebase)
// =========================================================================
void taskLocalAlertsAndDisplay(int batteryPercent) {
  // Buzzer operates ONLY for confirmed LIQUID_NOT_DETECTED (never for SENSOR_ERROR)
  if (currentSensorState == STATE_LIQUID_NOT_DETECTED) {
    isBuzzerAlertActive = true;
    if (wifiConnected && Blynk.connected() && (millis() - lastBlynkAlertTime > BLYNK_ALERT_INTERVAL_MS)) {
      Blynk.logEvent("iv_drip_alert", "IV Bag EMPTY! Liquid not detected.");
      lastBlynkAlertTime = millis();
    }
  } else {
    isBuzzerAlertActive = false;
    digitalWrite(BuzzerPin, LOW);
  }

  // Throttled OLED rendering (every 250ms)
  if (millis() - lastOledTime >= OLED_INTERVAL_MS) {
    lastOledTime = millis();

    display.clearDisplay();
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print("Bat:");
    display.print(batteryPercent);
    display.print("%");

    // Top-right connectivity/actuator status
    display.setCursor(54, 0);
    if (!wifiConnected) {
      display.print("OFFLINE");
    } else if (!firebaseSyncOk) {
      display.print("FB_ERR");
    } else if (manualClamped || autoClamped) {
      display.print("CLAMPED");
    } else {
      display.print("ONLINE");
    }

    display.setTextSize(2);
    display.setCursor(0, 18);
    if (currentSensorState == STATE_LIQUID_DETECTED) {
      display.println("Liquid");
      display.setCursor(0, 38);
      display.println("Detected");
    } else if (currentSensorState == STATE_LIQUID_NOT_DETECTED) {
      display.println("No Liquid");
      display.setCursor(0, 38);
      display.println("Detected");
    } else {
      display.println("Sensor");
      display.setCursor(0, 38);
      display.println("Error/Pend");
    }

    display.setTextSize(1);
    display.setCursor(0, 56);
    if (ACTUATOR_CONFIG_VERIFIED) {
      display.print((manualClamped || autoClamped) ? "Valve: CLAMPED (90)" : "Valve: OPEN (120)");
    } else {
      display.print("Actuator: PENDING");
    }
    display.display();
  }
}

// =========================================================================
// TASK 3: NON-BLOCKING WI-FI & BLYNK CONNECTIVITY MANAGER
// =========================================================================
void taskConnectivity() {
  bool nowConnected = (WiFi.status() == WL_CONNECTED);

  if (nowConnected && !wifiConnected) {
    wifiConnected = true;
    forceImmediateSync = true;
    Serial.print("\n>>> [CONNECTIVITY] Wi-Fi Restored! IP: ");
    Serial.println(WiFi.localIP().toString());

    if (!blynkInitialized) {
      Blynk.config(BLYNK_AUTH_TOKEN);
      blynkInitialized = true;
    }
    Blynk.connect(1000);
  } else if (!nowConnected && wifiConnected) {
    wifiConnected = false;
    firebaseSyncOk = false;
    Serial.println("\n>>> [CONNECTIVITY] Wi-Fi Disconnected! Continuing standalone local monitoring... <<<");
  }

  if (wifiConnected && Blynk.connected()) {
    Blynk.run();
  }

  // Non-blocking reconnect attempt every 15s while offline (never restarts ESP)
  if (!nowConnected && (millis() - lastWifiAttemptTime >= WIFI_RECONNECT_INTERVAL_MS)) {
    lastWifiAttemptTime = millis();
    Serial.println("[WIFI] Non-blocking reconnect attempt...");
    WiFi.begin(ssid, pass);
  }
}

// =========================================================================
// TASK 4: FIREBASE SYNCHRONIZATION (Old Proven Flat Update Method)
// =========================================================================
void flushOfflineEvents() {
  while (queueCount > 0 && WiFi.status() == WL_CONNECTED && ESP.getFreeHeap() > 4000) {
    OfflineEvent ev = eventQueue[queueHead];

    // Push empty alert once if queued and not yet sent for this cycle
    if (ev.isEmptyAlert && ev.state == STATE_LIQUID_NOT_DETECTED && !emptyAlertSentForCycle) {
      String alertPath = "/alerts/" + String(millis());
      FirebaseJson alertJson;
      alertJson.set("type", "empty");
      alertJson.set("deviceId", deviceId);
      alertJson.set("level", 0);
      alertJson.set("battery", ev.battery);
      alertJson.set("timestamp", (double)millis());
      alertJson.set("acknowledged", false);

      if (Firebase.set(fbdo, alertPath, alertJson)) {
        emptyAlertSentForCycle = true;
        Serial.println("[OFFLINE FLUSH] Buffered empty alert uploaded to /alerts/.");
      } else {
        Serial.print("[OFFLINE FLUSH ERR] ");
        Serial.println(fbdo.errorReason());
        firebaseSyncOk = false;
        return; // Retry next sync cycle without dropping event
      }
    }

    eventQueue[queueHead].valid = false;
    queueHead = (queueHead + 1) % EVENT_QUEUE_SIZE;
    queueCount--;
    yield();
  }
}

void taskCloudSync(int batteryPercent) {
  // Run every 2 seconds (old proven method) or immediately on state change
  if (!forceImmediateSync && (millis() - lastSyncTime < SYNC_INTERVAL_MS)) {
    return;
  }

  lastSyncTime = millis();
  bool isEmergency = forceImmediateSync;
  forceImmediateSync = false;

  // Guard with WiFi check and free heap check to prevent crash
  if (WiFi.status() == WL_CONNECTED && ESP.getFreeHeap() > 4000) {
    bool isClamped = (manualClamped || autoClamped);
    bool liquidDetected = (currentSensorState == STATE_LIQUID_DETECTED);
    String flow = isClamped ? "clamped" : "open";
    String statusStr = sensorStateToLegacyStatus(currentSensorState, batteryPercent);

    // (a) Send Telemetry Update FIRST (strictly the 5 telemetry keys matching Firebase schema)
    FirebaseJson telemetry;
    telemetry.set("battery", batteryPercent);
    telemetry.set("flowStatus", flow);
    telemetry.set("lastSeen", (double)millis());
    telemetry.set("level", liquidDetected ? 100 : 0);
    telemetry.set("status", statusStr);

    if (Firebase.updateNode(fbdo, "/devices/" + deviceId, telemetry)) {
      firebaseSyncOk = true;
      hasSyncedAtLeastOnce = true;
      lastSyncedSensorState = currentSensorState;
      Serial.print(isEmergency ? "[INSTANT SYNC] " : "[HEARTBEAT] ");
      Serial.print("D5_raw=");
      Serial.print(digitalRead(SensePin));
      Serial.print(" | A0_raw=");
      Serial.print(analogRead(A0));
      Serial.print(" | batt=");
      Serial.print(batteryPercent);
      Serial.print("% | level=");
      Serial.print(liquidDetected ? 100 : 0);
      Serial.print(" | status=");
      Serial.print(statusStr);
      Serial.print(" | flow=");
      Serial.print(flow);
      Serial.print(" | heap=");
      Serial.println(ESP.getFreeHeap());
    } else {
      firebaseSyncOk = false;
      Serial.print("[FIREBASE ERROR] ");
      Serial.println(fbdo.errorReason());
    }
    yield();

    // (b) Check for Remote Commands from Web Dashboard (Doctor clicked Clamp/Open)
    if (Firebase.getString(fbdo, "/devices/" + deviceId + "/servoCommand")) {
      String cmd = fbdo.stringData();
      cmd.trim();
      if (cmd != lastServoCmd && cmd != "") {
        lastServoCmd = cmd;
        if (cmd == "CLAMP") {
          manualClamped = true;
          engageActuatorClamp(true);
          Serial.println(">>> [REMOTE] Dashboard commanded CLAMP! <<<");
        } else if (cmd == "OPEN") {
          manualClamped = false;
          if (currentSensorState == STATE_LIQUID_DETECTED) {
            autoClamped = false;
            engageActuatorClamp(false);
          }
          Serial.println(">>> [REMOTE] Dashboard commanded OPEN! <<<");
        }
      }
    }
    yield();

    // (c) Upload single deduplicated alert or flush buffered offline alerts
    if (queueCount > 0) {
      flushOfflineEvents();
    } else if (currentSensorState == STATE_LIQUID_NOT_DETECTED && !emptyAlertSentForCycle) {
      String alertPath = "/alerts/" + String(millis());
      FirebaseJson alertJson;
      alertJson.set("type", "empty");
      alertJson.set("deviceId", deviceId);
      alertJson.set("level", 0);
      alertJson.set("battery", batteryPercent);
      alertJson.set("timestamp", (double)millis());
      alertJson.set("acknowledged", false);

      if (Firebase.set(fbdo, alertPath, alertJson)) {
        emptyAlertSentForCycle = true;
        Serial.println(">>> [ALERT LOGGED] Confirmed LIQUID_NOT_DETECTED sent to /alerts/. <<<");
      }
    }
    yield();

    // (d) Blynk Virtual Pins
    if (Blynk.connected()) {
      Blynk.virtualWrite(V0, batteryPercent);
      Blynk.virtualWrite(V1, liquidDetected ? 1 : 0);
    }
  }
}

// =========================================================================
// SETUP
// =========================================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n\n========================================");
  Serial.println(">>> Booting IV Drip Monitor ESP8266");
  Serial.println("========================================");

  pinMode(SensePin, INPUT);
  pinMode(BuzzerPin, OUTPUT);
  digitalWrite(BuzzerPin, LOW);

#if SENSOR_INTERFACE_VERIFIED
  lastRawReading = digitalRead(SensePin);
  stableReading = lastRawReading;
  currentSensorState = (stableReading == SENSOR_ACTIVE_LEVEL)
                         ? STATE_LIQUID_DETECTED
                         : STATE_LIQUID_NOT_DETECTED;
  sensorVoltageState = (currentSensorState == STATE_LIQUID_DETECTED) ? "ACTIVE" : "LOW_0V";
  Serial.print(">>> Initial SensePin (D5) raw=");
  Serial.print(lastRawReading);
  Serial.print(" -> state=");
  Serial.println(sensorStateToString(currentSensorState));

  if (currentSensorState == STATE_LIQUID_NOT_DETECTED) {
    autoClamped = true;
    engageActuatorClamp(true);
  } else {
    autoClamped = false;
    engageActuatorClamp(false);
  }
#endif

  // Attach hardware timer buzzer immediately so local alerting works even before Wi-Fi
  buzzerTicker.attach_ms(BUZZER_TICK_MS, buzzerTimerCallback);

  // Initialize OLED
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    display.clearDisplay();
    display.setTextColor(WHITE);
    display.setTextSize(1);
    display.setCursor(0, 10);
    display.println("IV Drip Monitor");
    display.setCursor(0, 26);
    display.println("Local Monitor Active");
    display.display();
  }

  // Non-blocking Wi-Fi startup (never block indefinitely if Wi-Fi is unavailable)
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, pass);
  Serial.print(">>> Wi-Fi connecting in background to: ");
  Serial.println(ssid);

  int quickWait = 0;
  while (WiFi.status() != WL_CONNECTED && quickWait < 15) {
    delay(200);
    yield();
    quickWait++;
  }
  wifiConnected = (WiFi.status() == WL_CONNECTED);
  if (wifiConnected) {
    Serial.println(">>> Wi-Fi Connected! IP: " + WiFi.localIP().toString());
    Blynk.config(BLYNK_AUTH_TOKEN);
    Blynk.connect(1500);
    blynkInitialized = true;
  } else {
    Serial.println(">>> [STANDALONE] Wi-Fi not ready; continuing offline monitoring.");
  }

  // BearSSL heap optimization for ESP8266
  fbdo.setBSSLBufferSize(1024, 512);
  fbdo.setResponseSize(1024);

  config.database_url = DATABASE_URL;
  config.signer.tokens.legacy_token = DATABASE_SECRET;
  config.timeout.wifiReconnect = 5000;
  config.timeout.socketConnection = 5000;

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

#if !SENSOR_INTERFACE_VERIFIED
  Serial.println("!!! [ELECTRICAL WARNING] SENSOR_INTERFACE_VERIFIED is false !!!");
  Serial.println("!!! Existing 33k/10k divider yields 1.67V -> NOT reliable HIGH. !!!");
  Serial.println("!!! Reporting SENSOR_ERROR safely until interface is verified.   !!!");
#endif

#if !ACTUATOR_CONFIG_VERIFIED
  Serial.println("!!! [ACTUATOR PENDING] Stepper motor pins not yet confirmed.  !!!");
#endif

  Serial.print(">>> Free Heap: ");
  Serial.print(ESP.getFreeHeap());
  Serial.println(" bytes. Entering non-blocking loop.\n");
}

// =========================================================================
// MAIN LOOP (Non-Blocking, Standalone-Safe)
// =========================================================================
void loop() {
  // 1. Local Sensor Monitoring (Highest Priority)
  taskSensorMonitor();

  // 2. Read Battery
  int batteryPercent = readBatteryPercent();

  // 3. Local Alerts (Buzzer) & OLED Display (Independent of Wi-Fi/Firebase)
  taskLocalAlertsAndDisplay(batteryPercent);
  yield();

  // 4. Non-Blocking Connectivity Maintenance
  taskConnectivity();
  yield();

  // 5. Cloud Synchronization (Only when Wi-Fi is up)
  taskCloudSync(batteryPercent);

  yield();
}
