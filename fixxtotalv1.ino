#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <AccelStepper.h>
#include <time.h>
#include <FirebaseESP32.h>
#include <addons/TokenHelper.h>
#include <addons/RTDBHelper.h>

// WiFi Credentials
#define WIFI_SSID "DENDY"
#define WIFI_PASSWORD "123456789"

// Firebase Credentials
#define DATABASE_URL "medecine-box-default-rtdb.asia-southeast1.firebasedatabase.app"

// Pin setup
const int ledPin = 4;
const int buzzerPin = 5;
const int buttonStopPin = 16;
const int buttonManualPin = 17;

#define motorPin1 26
#define motorPin2 25
#define motorPin3 33
#define motorPin4 32

// Stepper motor and LCD initialization
AccelStepper stepper(AccelStepper::HALF4WIRE, motorPin1, motorPin3, motorPin2, motorPin4);
LiquidCrystal_I2C lcd(0x27, 16, 2);

// NTP Configuration (GMT+8)
const char* ntpServer = "pool.ntp.org";
const long gmtOffset_sec = 8 * 3600;
const int daylightOffset_sec = 0;

// Firebase objects
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

// Task scheduling for async operations
unsigned long lastButtonCheckTime = 0;
unsigned long lastTimeCheckTime = 0;
unsigned long lastFirebaseSyncTime = 0;
const long buttonCheckInterval = 50;    // Check buttons every 50ms
const long timeCheckInterval = 1000;    // Check time every 1 second
const long firebaseSyncInterval = 30000; // Sync with Firebase every 30 seconds

// Alarm state management
bool alarmTriggered = false;
int lastTriggeredHour = -1;
int lastTriggeredMinute = -1;
String deviceID = "med_dispenser_01"; // Unique identifier for this device
bool motorMoving = false; // Flag to track if motor is currently moving

// Firebase paths
String schedulePathBase = "/devices/" + deviceID + "/schedules/";
String historyPathBase = "/devices/" + deviceID + "/history/";
String settingsPath = "/devices/" + deviceID + "/settings/";

// Schedule struct to store alarm times from Firebase
struct Schedule {
  int hour;
  int minute;
  bool enabled;
  String name;
};

#define MAX_SCHEDULES 5
Schedule schedules[MAX_SCHEDULES];
int scheduleCount = 0;

// Function prototypes
void checkTime();
void checkButtons();
void syncWithFirebase();
void triggerAlarm(int scheduleIndex);
void stopAlarm(bool recordStop);
void moveToNextSlot();
void loadSchedulesFromFirebase();
void recordAlarmHistory(int scheduleIndex, const char* action);
String getCurrentTimeString();
String getCurrentDateString();
String getCurrentDateTimeString();
String* splitDateTimeForPath(String dateTime);

void setup() {
  Serial.begin(115200);
  Serial.println("Starting Medicine Dispenser with Firebase");
  
  // Initialize pins
  pinMode(ledPin, OUTPUT);
  pinMode(buzzerPin, OUTPUT);
  pinMode(buttonStopPin, INPUT_PULLUP);
  pinMode(buttonManualPin, INPUT_PULLUP);

  // Initialize LCD
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Menyiapkan..");

  // Connect to WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lcd.setCursor(0, 1);
  lcd.print("Menghubungkan..");
  
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  
  Serial.println("\nWiFi Connected!");
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("WiFi Terhubung!");
  lcd.setCursor(0, 1);
  lcd.print(WiFi.localIP().toString());
  delay(2000);

  // Configure time
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  Serial.println("Getting time from NTP...");
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("waktu singkron");
  
  // Wait until we get a valid time
  struct tm timeinfo;
  int retries = 0;
  while (!getLocalTime(&timeinfo) && retries < 10) {
    delay(1000);
    retries++;
  }
  
  if (retries >= 10) {
    Serial.println("Failed to get time after multiple attempts");
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Waktu Error");
    delay(2000);
  }

  // Configure stepper motor
  stepper.setMaxSpeed(500);
  stepper.setAcceleration(100);
  stepper.setCurrentPosition(0);

  // Initialize Firebase
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Menghubungkan Ke");
  lcd.setCursor(0, 1);
  lcd.print("Firebase...");

  // Configure Firebase
  // config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  config.signer.test_mode = true;
  // config.token_status_callback = tokenStatusCallback;
  fbdo.setBSSLBufferSize(4096 /* Rx buffer size in bytes from 512 - 16384 */, 1024 /* Tx buffer size in bytes from 512 - 16384 */);

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

  // Set database read timeout to 1 minute
  Firebase.setReadTimeout(fbdo, 1000 * 60);
  // Size and its write timeout e.g. tiny (1s), small (10s), medium (30s) and large (60s).
  Firebase.setwriteSizeLimit(fbdo, "tiny");

  // Load schedules from Firebase
  loadSchedulesFromFirebase();

  // Initialization complete
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Alat Siap");
  
  // Record device startup in history with new date/time hierarchical format
  FirebaseJson json;
  json.set("action", "device_started");
  json.set("timestamp", getCurrentTimeString());
  
  String* dateTimeParts = splitDateTimeForPath(getCurrentDateTimeString());
  String historyPath = historyPathBase + "startup/" + dateTimeParts[0] + "/" + dateTimeParts[1];
  Firebase.setJSON(fbdo, historyPath, json);
}

void loop() {
  unsigned long currentMillis = millis();

  // Non-blocking button checks
  if (currentMillis - lastButtonCheckTime >= buttonCheckInterval) {
    lastButtonCheckTime = currentMillis;
    checkButtons();
  }

  // Non-blocking time checks
  if (currentMillis - lastTimeCheckTime >= timeCheckInterval) {
    lastTimeCheckTime = currentMillis;
    checkTime();
  }

  // Non-blocking Firebase sync
  if (currentMillis - lastFirebaseSyncTime >= firebaseSyncInterval) {
    lastFirebaseSyncTime = currentMillis;
    syncWithFirebase();
  }

  // Handle stepper motor movement (non-blocking)
  if (stepper.distanceToGo() != 0) {
    stepper.run();
    motorMoving = true;
  } else if (motorMoving) {
    // Motor has just finished moving
    motorMoving = false;
  }
}

void checkButtons() {
  // Check stop button - only works when motor is NOT moving
  if (digitalRead(buttonStopPin) == LOW && alarmTriggered && !motorMoving) {
    stopAlarm(true); // Record the stop action in Firebase
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Alarm Berhenti");
    lcd.setCursor(0, 1);
    lcd.print(getCurrentTimeString());
    delay(2000);
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Alat Siap");
  }

  // Check manual dispense button
  if (digitalRead(buttonManualPin) == LOW && !motorMoving) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Rotasi Manual");
    moveToNextSlot();
    
    // Record manual dispense in Firebase with new date/time hierarchical format
    FirebaseJson json;
    json.set("action", "manual_dispense");
    json.set("timestamp", getCurrentTimeString());
    
    String* dateTimeParts = splitDateTimeForPath(getCurrentDateTimeString());
    String historyPath = historyPathBase + "manual/" + dateTimeParts[0] + "/" + dateTimeParts[1];
    Firebase.setJSON(fbdo, historyPath, json);
    
    delay(500); // Debounce
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Alat Siap");
  }
}

void checkTime() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    Serial.println("Failed to get time");
    return;
  }

  int currentHour = timeinfo.tm_hour;
  int currentMinute = timeinfo.tm_min;

  // Display current time on LCD's second line
  lcd.setCursor(0, 1);
  lcd.printf("%02d:%02d", currentHour, currentMinute);

  // Check all schedules
  for (int i = 0; i < scheduleCount; i++) {
    if (schedules[i].enabled && 
        currentHour == schedules[i].hour && 
        currentMinute == schedules[i].minute && 
        !(lastTriggeredHour == currentHour && lastTriggeredMinute == currentMinute)) {
      
      triggerAlarm(i);
      lastTriggeredHour = currentHour;
      lastTriggeredMinute = currentMinute;
      break;
    }
  }
}

void syncWithFirebase() {
  // Only sync if connected to WiFi
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi disconnected, attempting to reconnect...");
    WiFi.reconnect();
    return;
  }

  if (!Firebase.ready()) {
    Serial.println("Firebase not ready, attempting to reconnect...");
    Firebase.reconnectWiFi(&fbdo);
    return;
  }

  // Reload schedules
  loadSchedulesFromFirebase();

  // Update device status
  FirebaseJson statusJson;
  statusJson.set("last_sync", getCurrentTimeString());
  statusJson.set("ip", WiFi.localIP().toString());
  statusJson.set("rssi", WiFi.RSSI());
  statusJson.set("uptime_seconds", millis() / 1000);
  
  Firebase.updateNode(fbdo, "/devices/" + deviceID + "/status", statusJson);
}

void loadSchedulesFromFirebase() {
  if (!Firebase.ready()) {
    Serial.println("Firebase not ready in loadSchedules");
    return;
  }
  
  // Clear existing schedules
  scheduleCount = 0;
  
  // First try to load schedule1
  if (Firebase.getJSON(fbdo, schedulePathBase + "schedule1")) {
    FirebaseJson &scheduleJson = fbdo.jsonObject();
    FirebaseJsonData hourData;
    FirebaseJsonData minuteData;
    FirebaseJsonData enabledData;
    FirebaseJsonData nameData;
    
    scheduleJson.get(hourData, "hour");
    scheduleJson.get(minuteData, "minute");
    scheduleJson.get(enabledData, "enabled");
    scheduleJson.get(nameData, "name");
    
    if (hourData.success && minuteData.success) {
      schedules[scheduleCount].hour = hourData.intValue;
      schedules[scheduleCount].minute = minuteData.intValue;
      schedules[scheduleCount].enabled = enabledData.success ? enabledData.boolValue : true;
      
      if (nameData.success) {
        schedules[scheduleCount].name = nameData.stringValue;
      } else {
        schedules[scheduleCount].name = "Morning";
      }
      
      Serial.printf("Loaded schedule1: %02d:%02d - %s (Enabled: %s)\n", 
                    schedules[scheduleCount].hour,
                    schedules[scheduleCount].minute,
                    schedules[scheduleCount].name.c_str(),
                    schedules[scheduleCount].enabled ? "Yes" : "No");
      
      scheduleCount++;
    }
  } else {
    Serial.printf("Failed loading schedule1: %s\n", fbdo.errorReason().c_str());
  }
  
  // Then try to load schedule2
  if (Firebase.getJSON(fbdo, schedulePathBase + "schedule2")) {
    FirebaseJson &scheduleJson = fbdo.jsonObject();
    FirebaseJsonData hourData;
    FirebaseJsonData minuteData;
    FirebaseJsonData enabledData;
    FirebaseJsonData nameData;
    
    scheduleJson.get(hourData, "hour");
    scheduleJson.get(minuteData, "minute");
    scheduleJson.get(enabledData, "enabled");
    scheduleJson.get(nameData, "name");
    
    if (hourData.success && minuteData.success) {
      schedules[scheduleCount].hour = hourData.intValue;
      schedules[scheduleCount].minute = minuteData.intValue;
      schedules[scheduleCount].enabled = enabledData.success ? enabledData.boolValue : true;
      
      if (nameData.success) {
        schedules[scheduleCount].name = nameData.stringValue;
      } else {
        schedules[scheduleCount].name = "Evening";
      }
      
      Serial.printf("Loaded schedule2: %02d:%02d - %s (Enabled: %s)\n", 
                    schedules[scheduleCount].hour,
                    schedules[scheduleCount].minute,
                    schedules[scheduleCount].name.c_str(),
                    schedules[scheduleCount].enabled ? "Yes" : "No");
      
      scheduleCount++;
    }
  } else {
    Serial.printf("Failed loading schedule2: %s\n", fbdo.errorReason().c_str());
  }
  
  // Try to load additional schedules (schedule3, schedule4, schedule5)
  for (int i = 3; i <= 5 && scheduleCount < MAX_SCHEDULES; i++) {
    String scheduleName = "schedule" + String(i);
    
    if (Firebase.getJSON(fbdo, schedulePathBase + scheduleName)) {
      FirebaseJson &scheduleJson = fbdo.jsonObject();
      FirebaseJsonData hourData;
      FirebaseJsonData minuteData;
      FirebaseJsonData enabledData;
      FirebaseJsonData nameData;
      
      scheduleJson.get(hourData, "hour");
      scheduleJson.get(minuteData, "minute");
      scheduleJson.get(enabledData, "enabled");
      scheduleJson.get(nameData, "name");
      
      if (hourData.success && minuteData.success) {
        schedules[scheduleCount].hour = hourData.intValue;
        schedules[scheduleCount].minute = minuteData.intValue;
        schedules[scheduleCount].enabled = enabledData.success ? enabledData.boolValue : true;
        
        if (nameData.success) {
          schedules[scheduleCount].name = nameData.stringValue;
        } else {
          schedules[scheduleCount].name = "Schedule " + String(i);
        }
        
        Serial.printf("Loaded %s: %02d:%02d - %s (Enabled: %s)\n", 
                      scheduleName.c_str(),
                      schedules[scheduleCount].hour,
                      schedules[scheduleCount].minute,
                      schedules[scheduleCount].name.c_str(),
                      schedules[scheduleCount].enabled ? "Yes" : "No");
        
        scheduleCount++;
      }
    }
  }
  
  Serial.printf("Total schedules loaded: %d\n", scheduleCount);
  
  // If no schedules were loaded, create default ones
  if (scheduleCount == 0) {
    // Create default schedules in Firebase
    FirebaseJson schedule1;
    schedule1.set("hour", 7);
    schedule1.set("minute", 0);
    schedule1.set("enabled", true);
    schedule1.set("name", "Morning");
    Firebase.setJSON(fbdo, schedulePathBase + "schedule1", schedule1);
    
    FirebaseJson schedule2;
    schedule2.set("hour", 17);
    schedule2.set("minute", 0);
    schedule2.set("enabled", true);
    schedule2.set("name", "Evening");
    Firebase.setJSON(fbdo, schedulePathBase + "schedule2", schedule2);
    
    // Add to local schedule array
    schedules[0] = {7, 0, true, "Morning"};
    schedules[1] = {17, 0, true, "Evening"};
    scheduleCount = 2;
    
    Serial.println("Created default schedules");
  }
}

void triggerAlarm(int scheduleIndex) {
  alarmTriggered = true;
  digitalWrite(ledPin, HIGH);
  digitalWrite(buzzerPin, HIGH);

  lcd.clear();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Jadwal Sekarang!");
  

  // Record alarm trigger in Firebase
  recordAlarmHistory(scheduleIndex, "triggered");
  
  // Dispense medication
  moveToNextSlot();
}

void stopAlarm(bool recordStop) {
  digitalWrite(ledPin, LOW);
  digitalWrite(buzzerPin, LOW);
  alarmTriggered = false;
  
  if (recordStop) {
    // Record alarm stop in Firebase with new date/time hierarchical format
    FirebaseJson json;
    json.set("action", "alarm_stopped");
    json.set("timestamp", getCurrentTimeString());
    
    String* dateTimeParts = splitDateTimeForPath(getCurrentDateTimeString());
    String historyPath = historyPathBase + "alarms/" + dateTimeParts[0] + "/" + dateTimeParts[1];
    Firebase.setJSON(fbdo, historyPath, json);
  }
}

void moveToNextSlot() {
  stepper.move(-2048); // Move to next slot (adjust steps as needed)
  motorMoving = true; // Set the flag to indicate motor is moving
  // The actual movement happens in the main loop
}

void recordAlarmHistory(int scheduleIndex, const char* action) {
  if (!Firebase.ready()) return;
  
  FirebaseJson json;
  json.set("action", action);
  json.set("timestamp", getCurrentTimeString());
  
  if (scheduleIndex >= 0 && scheduleIndex < scheduleCount) {
    json.set("schedule_name", schedules[scheduleIndex].name);
    json.set("hour", schedules[scheduleIndex].hour);
    json.set("minute", schedules[scheduleIndex].minute);
  }
  
  String* dateTimeParts = splitDateTimeForPath(getCurrentDateTimeString());
  String historyPath = historyPathBase + "alarms/" + dateTimeParts[0] + "/" + dateTimeParts[1];
  Firebase.setJSON(fbdo, historyPath, json);
}

// Get time in HH:MM:SS format
String getCurrentTimeString() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    return "Unknown";
  }
  char timeString[9];
  sprintf(timeString, "%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
  return String(timeString);
}

// Get date in YYYY-MM-DD format
String getCurrentDateString() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    return "Unknown";
  }
  char dateString[11];
  sprintf(dateString, "%04d-%02d-%02d", 
          timeinfo.tm_year + 1900, 
          timeinfo.tm_mon + 1, 
          timeinfo.tm_mday);
  return String(dateString);
}

// Get date and time combined as YYYY-MM-DD/HH:MM:SS
String getCurrentDateTimeString() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    return "Unknown";
  }
  char dateTimeString[20];
  sprintf(dateTimeString, "%04d-%02d-%02d/%02d:%02d:%02d", 
          timeinfo.tm_year + 1900, 
          timeinfo.tm_mon + 1, 
          timeinfo.tm_mday,
          timeinfo.tm_hour,
          timeinfo.tm_min,
          timeinfo.tm_sec);
  return String(dateTimeString);
}

// Split date and time for Firebase path (returns date as outer path, time as inner path)
// Returns an array where [0] is date and [1] is time
String* splitDateTimeForPath(String dateTime) {
  static String result[2];
  int separatorPos = dateTime.indexOf('/');
  
  if (separatorPos != -1) {
    result[0] = dateTime.substring(0, separatorPos); // Date part
    result[1] = dateTime.substring(separatorPos + 1); // Time part
  } else {
    result[0] = "Unknown-Date";
    result[1] = "Unknown-Time";
  }
  
  return result;
}