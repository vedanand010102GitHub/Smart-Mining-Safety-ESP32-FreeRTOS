#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <DHT.h>
#include <LiquidCrystal_I2C.h>

// ───────────────────────────────────────────────
//  WiFi Credentials
// ───────────────────────────────────────────────
const char* ssid     = "IOT";
const char* password = "5678";

// ───────────────────────────────────────────────
//  ThingSpeak
//  IMPORTANT: Never commit your real API key to
//  GitHub. Replace with actual key before upload.
// ───────────────────────────────────────────────
const char* apiKey = "YOUR_THINGSPEAK_WRITE_API_KEY";

// ───────────────────────────────────────────────
//  Pin Definitions
// ───────────────────────────────────────────────
#define DHTPIN       4
#define DHTTYPE      DHT11
#define GAS_PIN      34    // Analog ADC1 — must use ADC1 when WiFi active
#define FLAME_PIN    27    // Digital — active LOW, INPUT_PULLUP required
#define BUZZER_PIN   25
#define LED_PIN      26

// I2C LCD — ESP32 default: SDA=21, SCL=22
// Run I2C scanner if LCD blank — address may be 0x3F on some modules
LiquidCrystal_I2C lcd(0x27, 16, 2);
DHT dht(DHTPIN, DHTTYPE);

// I2C mutex — protects shared I2C bus from concurrent task access
SemaphoreHandle_t i2cMutex;

// ───────────────────────────────────────────────
//  Thresholds
// ───────────────────────────────────────────────
#define GAS_THRESHOLD   400
#define TEMP_THRESHOLD  50.0f

// ───────────────────────────────────────────────
//  Data Structures
// ───────────────────────────────────────────────
typedef struct {
  float temperature;
  float humidity;
  int   gasLevel;
  int   flameDetected;  // LOW (0) = flame present
  bool  valid;          // false if DHT read returned NaN
} SensorData;

typedef struct {
  bool  gasAlert;
  bool  tempAlert;
  bool  flameAlert;
  SensorData data;
} AlertData;

// ───────────────────────────────────────────────
//  RTOS Queues
// ───────────────────────────────────────────────
QueueHandle_t sensorQueue;   // sensorTask     → processingTask
QueueHandle_t alertQueue;    // processingTask → alertTask
QueueHandle_t commQueue;     // processingTask → commTask
QueueHandle_t displayQueue;  // processingTask → displayTask

// ───────────────────────────────────────────────
//  WiFi — non-blocking reconnect helper
//  Called only from commTask (Core 0).
//  Uses vTaskDelay so scheduler keeps running.
// ───────────────────────────────────────────────
bool ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;

  Serial.println("[WiFi] Reconnecting...");
  WiFi.disconnect();
  WiFi.begin(ssid, password);

  for (int i = 0; i < 20; i++) {
    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("[WiFi] Reconnected.");
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  Serial.println("[WiFi] Reconnect failed.");
  return false;
}

// ───────────────────────────────────────────────
//  ThingSpeak send — called only from commTask
//  Uses HTTPS (port 443, encrypted).
//  snprintf into stack buffer — no heap String.
// ───────────────────────────────────────────────
void sendToThingSpeak(const SensorData &data) {
  if (!ensureWiFi()) return;

  HTTPClient http;
  char url[256];
  snprintf(url, sizeof(url),
    "https://api.thingspeak.com/update?api_key=%s"
    "&field1=%.2f&field2=%.2f&field3=%d&field4=%d",
    apiKey,
    data.temperature,
    data.humidity,
    data.gasLevel,
    data.flameDetected
  );

  http.begin(url);
  int httpCode = http.GET();
  Serial.printf("[ThingSpeak] HTTP %d\n", httpCode);
  http.end();
}

// ───────────────────────────────────────────────
//  TASK 1 — Sensor Task
//  Core 1 | Priority 3 | Stack 4096
//  Reads all sensors every 2s, validates DHT,
//  posts SensorData to sensorQueue.
// ───────────────────────────────────────────────
void sensorTask(void *pvParameters) {
  SensorData data;
  TickType_t xLastWakeTime = xTaskGetTickCount();

  while (1) {
    data.temperature   = dht.readTemperature();
    data.humidity      = dht.readHumidity();
    data.gasLevel      = analogRead(GAS_PIN);
    data.flameDetected = digitalRead(FLAME_PIN);

    // Validate DHT — returns NaN on wiring fault or checksum error
    data.valid = !(isnan(data.temperature) || isnan(data.humidity));

    if (!data.valid) {
      Serial.println("[Sensor Task] DHT read failed — NaN returned");
    } else {
      Serial.printf("[Sensor Task] T=%.1fC H=%.1f%% Gas=%d Flame=%d\n",
                    data.temperature, data.humidity,
                    data.gasLevel, data.flameDetected);
    }

    // Always send — display/comm handle error state via data.valid flag
    xQueueSend(sensorQueue, &data, pdMS_TO_TICKS(100));

    // vTaskDelayUntil: precise 2s period regardless of task execution time
    vTaskDelayUntil(&xLastWakeTime, pdMS_TO_TICKS(2000));
  }
}

// ───────────────────────────────────────────────
//  TASK 2 — Processing Task
//  Core 1 | Priority 4 | Stack 2048
//  Receives from sensorQueue, checks thresholds,
//  fans out to alertQueue, commQueue, displayQueue.
// ───────────────────────────────────────────────
void processingTask(void *pvParameters) {
  SensorData data;

  while (1) {
    if (xQueueReceive(sensorQueue, &data, portMAX_DELAY)) {

      if (!data.valid) {
        // Forward invalid reading so LCD shows SENSOR ERR
        xQueueSend(displayQueue, &data, pdMS_TO_TICKS(50));
        xQueueSend(commQueue,    &data, pdMS_TO_TICKS(50));
        continue;
      }

      Serial.println("[Processing Task] Evaluating thresholds");

      bool gasAlert   = (data.gasLevel    > GAS_THRESHOLD);
      bool tempAlert  = (data.temperature > TEMP_THRESHOLD);
      bool flameAlert = (data.flameDetected == LOW);

      // Alert — use timeout, NEVER silently drop a hazard
      if (gasAlert || tempAlert || flameAlert) {
        AlertData alert = { gasAlert, tempAlert, flameAlert, data };
        if (xQueueSend(alertQueue, &alert, pdMS_TO_TICKS(200)) != pdTRUE) {
          // Queue full fallback — drive outputs directly
          digitalWrite(BUZZER_PIN, HIGH);
          digitalWrite(LED_PIN,    HIGH);
          Serial.println("[Processing Task] alertQueue full — direct GPIO trigger!");
        }
      }

      // Comm and display — non-blocking, drop if full (non-critical paths)
      xQueueSend(commQueue,    &data, pdMS_TO_TICKS(50));
      xQueueSend(displayQueue, &data, pdMS_TO_TICKS(50));
    }
  }
}

// ───────────────────────────────────────────────
//  TASK 3 — Alert Task
//  Core 1 | Priority 5 | Stack 2048
//  HIGHEST PRIORITY — preempts everything.
//  Fires buzzer + LED the moment alert received.
// ───────────────────────────────────────────────
void alertTask(void *pvParameters) {
  AlertData alert;

  while (1) {
    if (xQueueReceive(alertQueue, &alert, portMAX_DELAY)) {

      Serial.println("[ALERT TASK] *** HAZARD DETECTED ***");
      if (alert.gasAlert)
        Serial.printf("  Gas:   %d ADC (threshold %d)\n",
                      alert.data.gasLevel, GAS_THRESHOLD);
      if (alert.tempAlert)
        Serial.printf("  Temp:  %.1fC (threshold %.0fC)\n",
                      alert.data.temperature, TEMP_THRESHOLD);
      if (alert.flameAlert)
        Serial.println("  Flame: detected (GPIO27 = LOW)");

      // 3 rapid beeps: 300ms ON / 200ms OFF
      for (int i = 0; i < 3; i++) {
        digitalWrite(BUZZER_PIN, HIGH);
        digitalWrite(LED_PIN,    HIGH);
        vTaskDelay(pdMS_TO_TICKS(300));
        digitalWrite(BUZZER_PIN, LOW);
        digitalWrite(LED_PIN,    LOW);
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
  }
}

// ───────────────────────────────────────────────
//  TASK 4 — Communication Task
//  Core 0 | Priority 2 | Stack 8192
//  Pinned to Core 0 alongside ESP32 WiFi stack.
//  Large stack — HTTPClient + TLS needs ~6KB.
// ───────────────────────────────────────────────
void commTask(void *pvParameters) {
  SensorData data;

  while (1) {
    if (xQueueReceive(commQueue, &data, portMAX_DELAY)) {
      sendToThingSpeak(data);
    }
    // ThingSpeak free tier: 1 update per 15 seconds minimum
    vTaskDelay(pdMS_TO_TICKS(15000));
  }
}

// ───────────────────────────────────────────────
//  TASK 5 — Display Task
//  Core 1 | Priority 1 | Stack 2048
//  Lowest priority — LCD update can wait.
//  Always acquires i2cMutex before writing.
// ───────────────────────────────────────────────
void displayTask(void *pvParameters) {
  SensorData data;

  while (1) {
    if (xQueueReceive(displayQueue, &data, portMAX_DELAY)) {

      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

        lcd.clear();

        if (!data.valid) {
          lcd.setCursor(0, 0);
          lcd.print("SENSOR ERR      ");
          lcd.setCursor(0, 1);
          lcd.print("Check DHT11     ");

        } else {
          bool hazard = (data.gasLevel    > GAS_THRESHOLD) ||
                        (data.temperature > TEMP_THRESHOLD) ||
                        (data.flameDetected == LOW);

          // Row 0: Temperature and Humidity
          char line0[17];
          snprintf(line0, sizeof(line0), "T:%.1fC H:%.0f%%   ",
                   data.temperature, data.humidity);
          lcd.setCursor(0, 0);
          lcd.print(line0);

          // Row 1: Gas level + status word
          char line1[17];
          if (data.flameDetected == LOW) {
            snprintf(line1, sizeof(line1), "Gas:%-4d FLAME! ", data.gasLevel);
          } else if (hazard) {
            snprintf(line1, sizeof(line1), "Gas:%-4d ALERT! ", data.gasLevel);
          } else {
            snprintf(line1, sizeof(line1), "Gas:%-4d  OK    ", data.gasLevel);
          }
          lcd.setCursor(0, 1);
          lcd.print(line1);
        }

        xSemaphoreGive(i2cMutex);
      }
    }
  }
}

// ───────────────────────────────────────────────
//  SETUP
// ───────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(500);  // Let serial settle — vTaskDelay not valid before scheduler starts

  // ── Pin modes ──
  pinMode(GAS_PIN,    INPUT);
  pinMode(FLAME_PIN,  INPUT_PULLUP);  // KY-026 active LOW — pull-up mandatory
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_PIN,    OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_PIN,    LOW);

  // ── LCD boot screen 1 — project title (centered) ──
  // "   IOT BASED    " = 3 spaces + 9 chars + 4 spaces = 16 chars
  // "COAL MINE SAFETY" = exactly 16 chars
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("   IOT BASED    ");
  lcd.setCursor(0, 1);
  lcd.print("COAL MINE SAFETY");
  delay(2000);

  // ── LCD boot screen 2 — connecting ──
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Mine Safety Sys ");
  lcd.setCursor(0, 1);
  lcd.print("Connecting WiFi ");

  // ── DHT init ──
  dht.begin();

  // ── I2C mutex ──
  i2cMutex = xSemaphoreCreateMutex();

  // ── WiFi — blocking here is fine, scheduler not started yet ──
  Serial.print("[Setup] Connecting to WiFi");
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\n[Setup] WiFi Connected: " + WiFi.localIP().toString());

  // ── LCD boot screen 3 — WiFi confirmed ──
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("WiFi Connected! ");
  lcd.setCursor(0, 1);
  lcd.print(WiFi.localIP().toString().c_str());  // explicit cast — avoids ambiguity
  delay(1500);

  // ── LCD boot screen 4 — system armed ──
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("System  Ready!  ");
  lcd.setCursor(0, 1);
  lcd.print("Tasks: 5 ACTIVE ");
  delay(1500);

  // ── Queues ──
  sensorQueue  = xQueueCreate(10, sizeof(SensorData));
  alertQueue   = xQueueCreate(5,  sizeof(AlertData));
  commQueue    = xQueueCreate(10, sizeof(SensorData));
  displayQueue = xQueueCreate(5,  sizeof(SensorData));

  // ── Tasks ──
  // Core 0: commTask lives with the WiFi stack
  // Core 1: all safety-critical tasks isolated from network I/O
  xTaskCreatePinnedToCore(sensorTask,     "SensorTask",     4096, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(processingTask, "ProcessingTask", 2048, NULL, 4, NULL, 1);
  xTaskCreatePinnedToCore(alertTask,      "AlertTask",      2048, NULL, 5, NULL, 1);
  xTaskCreatePinnedToCore(displayTask,    "DisplayTask",    2048, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(commTask,       "CommTask",       8192, NULL, 2, NULL, 0);

  Serial.println("[Setup] All tasks created. RTOS scheduler running.");
}

// ───────────────────────────────────────────────
//  LOOP — intentionally empty
//  Arduino loop() is a FreeRTOS task at Priority 1.
//  Suspending it permanently returns CPU to scheduler.
// ───────────────────────────────────────────────
void loop() {
  vTaskDelay(portMAX_DELAY);
}
