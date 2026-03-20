# Smart Mining Safety — RTOS & IoT Real-Time Safety Monitor

> **ESP32 | FreeRTOS | IoT | ThingSpeak**  
> 5-task preemptive RTOS application for real-time underground mining hazard detection, alert, and cloud monitoring.

---

## Overview

This project upgrades a mining safety monitor from bare-metal ESP8266 to a **FreeRTOS-based ESP32 application** — moving from a sequential `loop()` to a proper OS-scheduled, priority-driven, dual-core task architecture.

Sensors inside the mining area continuously monitor gas concentration, temperature, humidity, and flame presence. If any reading crosses a safety threshold, the highest-priority RTOS task immediately fires a buzzer and LED alert — independent of WiFi state, LCD updates, or any other activity. All readings are transmitted to a **ThingSpeak IoT dashboard** for remote supervision by a surface-level operator.

---

## Why ESP32 + FreeRTOS over ESP8266 bare-metal

| | ESP8266 bare-metal | ESP32 + FreeRTOS |
|---|---|---|
| **Execution model** | Single `loop()` — sequential | 5 concurrent tasks — preemptive |
| **Alert latency** | Delayed by WiFi/display code | Deterministic — sub-millisecond |
| **CPU cores** | 1 core @ 80 MHz | 2 cores @ 240 MHz |
| **WiFi isolation** | Shares same thread as sensors | Pinned to Core 0, separate from sensor pipeline |
| **Crash isolation** | One bug kills everything | Per-task stack — faults are contained |
| **Watchdog** | Hardware WDT only | Per-task TWDT via `esp_task_wdt_add()` |

---

## Hardware

| Component | Role | Pin |
|---|---|---|
| ESP32 DevKit | MCU + WiFi | — |
| DHT11 | Temperature & Humidity | GPIO 4 |
| MQ-series Gas Sensor | Methane / LPG / CO concentration | GPIO 34 (ADC1) |
| Flame Sensor (KY-026) | Flame / IR detection | GPIO 27 |
| Buzzer (active) | Audible hazard alert | GPIO 25 |
| Red LED | Visual hazard alert | GPIO 26 |
| 16×2 I2C LCD | Live readings display (in-mine) | SDA=21, SCL=22 |

> **Note:** Gas sensor uses ADC1 (GPIO 32–39). ADC2 is unusable when WiFi is active on ESP32.

---

## RTOS Architecture

```
Core 1 (Safety pipeline)          Core 0 (Network)
─────────────────────────         ──────────────────
SensorTask     [Priority 3]       CommTask  [Priority 2]
    │  xQueue (SensorData)              │
    ▼                                   │ ThingSpeak HTTP GET
ProcessingTask [Priority 4]             │ (15s rate limit)
    │                                   │
    ├─── alertQueue ──► AlertTask  [Priority 5]  ← HIGHEST
    │                       │
    │                   Buzzer + LED (3-beep pattern)
    │
    ├─── commQueue ──────────────────────────────────────►
    │
    └─── displayQueue ──► DisplayTask [Priority 1]  ← LOWEST
                              │
                          16×2 I2C LCD
```

### Task breakdown

| Task | Core | Priority | Stack | Blocked on |
|---|---|---|---|---|
| `SensorTask` | 1 | 3 | 4096 B | `vTaskDelayUntil` (2s period) |
| `ProcessingTask` | 1 | 4 | 2048 B | `sensorQueue` empty |
| `AlertTask` | 1 | **5** | 2048 B | `alertQueue` empty |
| `DisplayTask` | 1 | 1 | 2048 B | `displayQueue` empty |
| `CommTask` | 0 | 2 | 8192 B | `commQueue` + 15s delay |

**Key design decisions:**
- `AlertTask` at Priority 5 preempts everything the moment a hazard is detected — buzzer fires in microseconds, regardless of WiFi or LCD state.
- `CommTask` is pinned to Core 0 alongside the ESP32 WiFi stack — HTTP calls never stall the sensor pipeline on Core 1.
- `xQueue` is used for all inter-task communication — no shared globals, no race conditions.
- `vTaskDelayUntil` in `SensorTask` gives a drift-free 2-second sample period regardless of task execution time.
- `xSemaphoreCreateMutex()` protects the I2C bus shared between `DisplayTask` and any future I2C peripherals.

---

## Alert Logic

| Sensor | Normal | Warning threshold | Action |
|---|---|---|---|
| Gas (MQ) | < 400 ADC | ≥ 400 ADC | Buzzer + LED + ThingSpeak |
| Temperature | < 50 °C | ≥ 50 °C | Buzzer + LED + ThingSpeak |
| Flame | Not detected (HIGH) | Detected (LOW) | Buzzer + LED + ThingSpeak |

Alert pattern: **3 rapid beeps** (300ms ON / 200ms OFF) — then system resets for next detection cycle.

---

## ThingSpeak Cloud Dashboard

Remote supervisor (outside mine) monitors all 4 fields in real time:

| ThingSpeak Field | Data |
|---|---|
| Field 1 | Temperature (°C) |
| Field 2 | Humidity (%) |
| Field 3 | Gas Level (ADC raw 0–4095) |
| Field 4 | Flame status (0 = detected, 1 = clear) |

Update interval: 15 seconds (ThingSpeak free tier limit).

---

## LCD Display (16×2 I2C)

```
Line 0:  T:28.4C  H:62%
Line 1:  Gas:380   OK
```

During alert:
```
Line 0:  T:54.1C  H:71%
Line 1:  Gas:820  ALERT!
```

During flame detection:
```
Line 0:  T:31.2C  H:68%
Line 1:  Gas:410  FLAME!
```

---

## Setup & Flash

### 1. Install Arduino IDE libraries

| Library | Install via Library Manager |
|---|---|
| `DHT sensor library` | Adafruit |
| `LiquidCrystal I2C` | Frank de Brabander |
| `WiFi`, `HTTPClient` | Included with ESP32 board package |

### 2. Add ESP32 board support
In Arduino IDE → Preferences → Additional Board URLs:
```
https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json
```

### 3. Configure credentials
Open `src/smart_mining_safety_esp32.ino` and set:
```cpp
const char* ssid     = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
const char* apiKey   = "YOUR_THINGSPEAK_WRITE_API_KEY";
```

### 4. Verify your LCD I2C address
Run the I2C scanner sketch first:
```cpp
#include <Wire.h>
void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0)
      Serial.printf("Found: 0x%02X\n", addr);
  }
}
void loop() {}
```
If address is `0x3F`, change line 24 in the main sketch from `lcd(0x27, ...)` to `lcd(0x3F, ...)`.

### 5. Select board & upload
- Board: `ESP32 Dev Module`
- Upload Speed: `115200`
- Flash Frequency: `80MHz`
- Open Serial Monitor at `115200` baud to see task logs

---

## Project Structure

```
SmartMiningSafety/
├── src/
│   └── smart_mining_safety_esp32.ino   ← Main application
├── docs/
│   └── (circuit diagram, pinout — add yours here)
├── assets/
│   └── (photos, ThingSpeak screenshots — add yours here)
└── README.md
```
## Output & Results

Live ThingSpeak dashboard screenshots and hardware output images are available here:

[View Project Output (Google Drive)](https://drive.google.com/drive/folders/1_HKHZfujhIYiiWZ_4N24l-scz4oI36Z3)

Includes:
- ThingSpeak Field 1 — Temperature chart (live data)
- ThingSpeak Field 2 — Humidity chart (live data)
- ThingSpeak Field 3 — Gas level chart (live data)
- Hardware setup photo
---

## Skills Demonstrated

- **FreeRTOS** — task creation, priority scheduling, `xQueue`, `xSemaphore`, `vTaskDelayUntil`, core pinning
- **ESP32 dual-core** — safety pipeline (Core 1) isolated from network I/O (Core 0)
- **IoT / Cloud** — WiFi HTTP GET to ThingSpeak REST API
- **Sensor interfacing** — DHT11 (I2C), MQ analog gas sensor (ADC1), flame sensor (digital)
- **Embedded C++** — structs for typed queue messages, `const char*`, `snprintf` (no heap String)
- **Defensive programming** — NaN validation, queue timeouts, direct GPIO fallback if queue full

---

## Author

**Ved Anand**  
Embedded Software Engineer  
[github.com/vedanand010102GitHub](https://github.com/vedanand010102GitHub) | vedanand010102@gmail.com
