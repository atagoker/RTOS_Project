#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <SPI.h>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/event_groups.h>

// Display pins
#define TFT_CS   6
#define TFT_DC   7
#define TFT_RST  10
#define TFT_MOSI 11
#define TFT_SCLK 12

// Hardware pins
#define CALIBRATE_BTN 4
#define BUZZER_PIN    5

const int BUZZ_ON = LOW;
const int BUZZ_OFF = HIGH;

const float CRITICAL_PITCH = 45.0f;
const float CRITICAL_ROLL = 60.0f;
const int MPU_ADDR = 0x68;

const TickType_t SENSOR_PERIOD = pdMS_TO_TICKS(10);   // 100 Hz
const TickType_t DISPLAY_PERIOD = pdMS_TO_TICKS(33); // About 30 FPS
const TickType_t INPUT_PERIOD = pdMS_TO_TICKS(20);   // 50 Hz

const EventBits_t EVENT_CALIBRATING = BIT0;
const EventBits_t EVENT_SENSOR_ERROR = BIT1;
const EventBits_t EVENT_WARNING = BIT2;
const EventBits_t EVENT_SYSTEM_READY = BIT3;
const EventBits_t EVENT_TASK_ERROR = BIT4;

Adafruit_ST7735 tft = Adafruit_ST7735(
  TFT_CS, TFT_DC, TFT_MOSI, TFT_SCLK, TFT_RST
);
GFXcanvas16 canvas(160, 128);

struct AttitudeSample {
  float pitch;
  float roll;
  uint32_t timestampMs;
  bool valid;
};

enum SensorCommand : uint8_t {
  COMMAND_CALIBRATE
};

QueueHandle_t attitudeQueue;
QueueHandle_t sensorCommandQueue;
EventGroupHandle_t systemEvents;
TaskHandle_t alarmTaskHandle = nullptr;

// Only SensorTask accesses these sensor and filter values.
int16_t ax, ay, az, gx, gy, gz;
float gyroBiasX = 0.0f;
float gyroBiasY = 0.0f;
float pitchOffset = 0.0f;
float rollOffset = 0.0f;
float filteredPitch = 0.0f;
float filteredRoll = 0.0f;

bool readMPU() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom(MPU_ADDR, 14, true) != 14) {
    while (Wire.available()) {
      Wire.read();
    }
    return false;
  }

  ax = (Wire.read() << 8) | Wire.read();
  ay = (Wire.read() << 8) | Wire.read();
  az = (Wire.read() << 8) | Wire.read();
  Wire.read();
  Wire.read(); // Temperature is not used.
  gx = (Wire.read() << 8) | Wire.read();
  gy = (Wire.read() << 8) | Wire.read();
  gz = (Wire.read() << 8) | Wire.read();
  return true;
}

void publishAlarmState(bool warning) {
  static bool previousWarning = false;

  if (warning) {
    xEventGroupSetBits(systemEvents, EVENT_WARNING);
  } else {
    xEventGroupClearBits(systemEvents, EVENT_WARNING);
  }

  if (warning != previousWarning && alarmTaskHandle != nullptr) {
    xTaskNotify(alarmTaskHandle, warning ? 1U : 0U, eSetValueWithOverwrite);
    previousWarning = warning;
  }
}

bool calibrateSensors() {
  Serial.println("[SensorTask] Calibration started");
  xEventGroupSetBits(systemEvents, EVENT_CALIBRATING);
  publishAlarmState(false);

  // Give the user time to release the button and place the device flat.
  vTaskDelay(pdMS_TO_TICKS(1000));

  int64_t sumGX = 0;
  int64_t sumGY = 0;
  float sumPitchAcc = 0.0f;
  float sumRollAcc = 0.0f;
  int validSamples = 0;

  for (int i = 0; i < 100; ++i) {
    if (readMPU()) {
      sumGX += gx;
      sumGY += gy;
      sumPitchAcc += atan2f(-ax, sqrtf((float)ay * ay + (float)az * az)) * 180.0f / PI;
      sumRollAcc += atan2f(ay, az) * 180.0f / PI;
      ++validSamples;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  if (validSamples < 80) {
    Serial.printf("[SensorTask] Calibration failed: %d/100 valid samples\n", validSamples);
    xEventGroupSetBits(systemEvents, EVENT_SENSOR_ERROR);
    xEventGroupClearBits(systemEvents, EVENT_CALIBRATING);
    return false;
  }

  gyroBiasX = (float)sumGX / validSamples;
  gyroBiasY = (float)sumGY / validSamples;
  pitchOffset = sumPitchAcc / validSamples;
  rollOffset = sumRollAcc / validSamples;
  filteredPitch = 0.0f;
  filteredRoll = 0.0f;

  xEventGroupClearBits(systemEvents, EVENT_CALIBRATING | EVENT_SENSOR_ERROR);
  Serial.printf(
    "[SensorTask] Calibration complete: gyroBiasX=%.2f, gyroBiasY=%.2f\n",
    gyroBiasX, gyroBiasY
  );
  return true;
}

void sensorTask(void *parameter) {
  xEventGroupWaitBits(
    systemEvents, EVENT_SYSTEM_READY, pdFALSE, pdTRUE, portMAX_DELAY
  );
  calibrateSensors();

  TickType_t lastWakeTime = xTaskGetTickCount();
  uint32_t previousSampleUs = micros();
  SensorCommand command;

  for (;;) {
    if (xQueueReceive(sensorCommandQueue, &command, 0) == pdTRUE &&
        command == COMMAND_CALIBRATE) {
      calibrateSensors();
      previousSampleUs = micros();
      lastWakeTime = xTaskGetTickCount();
    }

    if (!readMPU()) {
      xEventGroupSetBits(systemEvents, EVENT_SENSOR_ERROR);
      publishAlarmState(false);
      vTaskDelayUntil(&lastWakeTime, SENSOR_PERIOD);
      continue;
    }

    xEventGroupClearBits(systemEvents, EVENT_SENSOR_ERROR);

    uint32_t currentUs = micros();
    float dt = (currentUs - previousSampleUs) / 1000000.0f;
    previousSampleUs = currentUs;
    dt = constrain(dt, 0.001f, 0.1f);

    float pitchAcc = atan2f(-ax, sqrtf((float)ay * ay + (float)az * az)) * 180.0f / PI - pitchOffset;
    float rollAcc = atan2f(ay, az) * 180.0f / PI - rollOffset;
    float gyroPitchRate = (gy - gyroBiasY) / 131.0f;
    float gyroRollRate = (gx - gyroBiasX) / 131.0f;

    filteredPitch = 0.98f * (filteredPitch + gyroPitchRate * dt) + 0.02f * pitchAcc;
    filteredRoll = 0.98f * (filteredRoll + gyroRollRate * dt) + 0.02f * rollAcc;

    bool warning = fabsf(filteredPitch) > CRITICAL_PITCH ||
                   fabsf(filteredRoll) > CRITICAL_ROLL;
    publishAlarmState(warning);

    AttitudeSample sample = {
      filteredPitch,
      filteredRoll,
      millis(),
      true
    };
    xQueueOverwrite(attitudeQueue, &sample);

    vTaskDelayUntil(&lastWakeTime, SENSOR_PERIOD);
  }
}

void alarmTask(void *parameter) {
  bool warning = false;
  bool buzzerOn = false;
  uint32_t notificationValue;

  xEventGroupWaitBits(
    systemEvents, EVENT_SYSTEM_READY, pdFALSE, pdTRUE, portMAX_DELAY
  );
  digitalWrite(BUZZER_PIN, BUZZ_OFF);

  for (;;) {
    TickType_t waitTime = warning ? pdMS_TO_TICKS(150) : portMAX_DELAY;
    BaseType_t received = xTaskNotifyWait(
      0, ULONG_MAX, &notificationValue, waitTime
    );

    if (received == pdTRUE) {
      warning = notificationValue != 0;
      buzzerOn = warning;
    } else if (warning) {
      buzzerOn = !buzzerOn;
    }

    if (!warning) {
      buzzerOn = false;
    }
    digitalWrite(BUZZER_PIN, buzzerOn ? BUZZ_ON : BUZZ_OFF);
  }
}

void inputTask(void *parameter) {
  xEventGroupWaitBits(
    systemEvents, EVENT_SYSTEM_READY, pdFALSE, pdTRUE, portMAX_DELAY
  );
  bool lastReading = digitalRead(CALIBRATE_BTN);
  bool stableState = lastReading;
  uint32_t lastChangeMs = millis();

  for (;;) {
    bool reading = digitalRead(CALIBRATE_BTN);

    if (reading != lastReading) {
      lastReading = reading;
      lastChangeMs = millis();
    }

    if ((millis() - lastChangeMs) >= 50 && reading != stableState) {
      stableState = reading;

      // Send one command on the press edge; holding the button cannot repeat it.
      if (stableState == LOW) {
        SensorCommand command = COMMAND_CALIBRATE;
        if (xQueueSend(sensorCommandQueue, &command, 0) == pdTRUE) {
          Serial.println("[InputTask] Calibration command queued");
        }
      }
    }

    vTaskDelay(INPUT_PERIOD);
  }
}

void drawStatusScreen(const char *line1, const char *line2, uint16_t color) {
  canvas.fillScreen(ST77XX_BLACK);
  canvas.setTextColor(color);
  canvas.setTextSize(1);
  canvas.setCursor(20, 50);
  canvas.print(line1);
  canvas.setCursor(20, 65);
  canvas.print(line2);
  tft.drawRGBBitmap(0, 0, canvas.getBuffer(), 160, 128);
}

void drawAttitude(const AttitudeSample &sample, bool warning, bool sensorError) {
  float pitch = sample.pitch;
  float roll = sample.roll;
  float pitchScale = 1.2f;
  int centerY = 64 - (int)(pitch * pitchScale);

  float angleRad = roll * PI / 180.0f;
  float cosR = cosf(angleRad);
  float sinR = sinf(angleRad);
  int edgeOffset = (int)(tanf(constrain(roll, -85.0f, 85.0f) * PI / 180.0f) * 80.0f);
  int yLeft = centerY - edgeOffset;
  int yRight = centerY + edgeOffset;

  canvas.fillScreen(0xA145);
  canvas.fillTriangle(0, 0, 160, 0, 160, yRight, ST77XX_BLUE);
  canvas.fillTriangle(0, 0, 160, yRight, 0, yLeft, ST77XX_BLUE);

  uint16_t horizonColor = warning ? ST77XX_RED : ST77XX_WHITE;
  canvas.drawLine(0, yLeft, 159, yRight, horizonColor);
  canvas.setTextSize(1);
  canvas.setTextColor(ST77XX_WHITE);

  for (int p = -90; p <= 90; p += 30) {
    if (p == 0) {
      continue;
    }

    int lineY = 64 - (int)((pitch - p) * pitchScale);
    if (lineY > -20 && lineY < 148) {
      int halfWidth = abs(p) == 90 ? 30 : 15;
      int x1 = 80 - (int)(halfWidth * cosR);
      int y1 = lineY + (int)(halfWidth * sinR);
      int x2 = 80 + (int)(halfWidth * cosR);
      int y2 = lineY - (int)(halfWidth * sinR);

      canvas.drawLine(x1, y1, x2, y2, ST77XX_WHITE);
      canvas.setCursor(x1 - (p < 0 ? 20 : 14), y1 - 3);
      canvas.print(p);
    }
  }

  canvas.drawLine(60, 64, 75, 64, ST77XX_YELLOW);
  canvas.drawLine(85, 64, 100, 64, ST77XX_YELLOW);
  canvas.drawCircle(80, 64, 3, ST77XX_YELLOW);

  canvas.setTextColor(horizonColor);
  canvas.setCursor(2, 2);
  canvas.print("P:");
  canvas.print((int)pitch);
  canvas.setCursor(2, 12);
  canvas.print("R:");
  canvas.print((int)roll);

  if (warning) {
    canvas.setTextColor(ST77XX_RED);
    canvas.setTextSize(2);
    canvas.setCursor(35, 20);
    canvas.print("WARNING!");
  }

  if (sensorError) {
    canvas.fillRect(20, 95, 120, 16, ST77XX_BLACK);
    canvas.setTextColor(ST77XX_RED);
    canvas.setTextSize(1);
    canvas.setCursor(34, 100);
    canvas.print("SENSOR ERROR");
  }

  tft.drawRGBBitmap(0, 0, canvas.getBuffer(), 160, 128);
}

void displayTask(void *parameter) {
  AttitudeSample latestSample = {0.0f, 0.0f, 0, false};
  TickType_t lastWakeTime = xTaskGetTickCount();

  xEventGroupWaitBits(
    systemEvents, EVENT_SYSTEM_READY, pdFALSE, pdTRUE, portMAX_DELAY
  );

  for (;;) {
    AttitudeSample receivedSample;
    if (xQueueReceive(attitudeQueue, &receivedSample, 0) == pdTRUE) {
      latestSample = receivedSample;
    }

    EventBits_t events = xEventGroupGetBits(systemEvents);
    if (events & EVENT_TASK_ERROR) {
      drawStatusScreen("RTOS task error", "Check Serial log", ST77XX_RED);
    } else if (events & EVENT_CALIBRATING) {
      drawStatusScreen("Calibrating...", "Leave it flat!", ST77XX_WHITE);
    } else if ((events & EVENT_SENSOR_ERROR) && !latestSample.valid) {
      drawStatusScreen("MPU6050 ERROR", "Check I2C wiring", ST77XX_RED);
    } else if (!latestSample.valid) {
      drawStatusScreen("Waiting for", "sensor data...", ST77XX_WHITE);
    } else {
      drawAttitude(
        latestSample,
        events & EVENT_WARNING,
        events & EVENT_SENSOR_ERROR
      );
    }

    vTaskDelayUntil(&lastWakeTime, DISPLAY_PERIOD);
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(CALIBRATE_BTN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, BUZZ_OFF);

  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(10, 10);
  tft.print("Starting FreeRTOS...");

  Wire.begin(8, 9);
  Wire.setClock(400000);
  Wire.setTimeOut(150);

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0);
  uint8_t wakeResult = Wire.endTransmission(true);

  // Preserve the original power-on audible check before RTOS tasks take ownership.
  digitalWrite(BUZZER_PIN, BUZZ_ON);
  delay(150);
  digitalWrite(BUZZER_PIN, BUZZ_OFF);

  attitudeQueue = xQueueCreate(1, sizeof(AttitudeSample));
  sensorCommandQueue = xQueueCreate(4, sizeof(SensorCommand));
  systemEvents = xEventGroupCreate();

  if (attitudeQueue == nullptr || sensorCommandQueue == nullptr || systemEvents == nullptr) {
    drawStatusScreen("RTOS allocation", "failed!", ST77XX_RED);
    while (true) {
      delay(1000);
    }
  }

  Serial.printf("[Setup] MPU6050 wake result: %u\n", wakeResult);
  Serial.println("[Setup] Creating FreeRTOS application tasks");

  // Every task waits on EVENT_SYSTEM_READY, so setup can create all tasks first.
  BaseType_t alarmCreated = xTaskCreatePinnedToCore(
    alarmTask, "AlarmTask", 2048, nullptr, 3, &alarmTaskHandle, 0
  );
  BaseType_t inputCreated = xTaskCreatePinnedToCore(
    inputTask, "InputTask", 2048, nullptr, 3, nullptr, 0
  );
  BaseType_t displayCreated = xTaskCreatePinnedToCore(
    displayTask, "DisplayTask", 6144, nullptr, 2, nullptr, 1
  );
  BaseType_t sensorCreated = xTaskCreatePinnedToCore(
    sensorTask, "SensorTask", 4096, nullptr, 4, nullptr, 0
  );

  if (alarmCreated != pdPASS || inputCreated != pdPASS ||
      displayCreated != pdPASS || sensorCreated != pdPASS) {
    Serial.println("[Setup] ERROR: one or more tasks could not be created");
    xEventGroupSetBits(systemEvents, EVENT_TASK_ERROR);
  } else {
    Serial.println("[Setup] AlarmTask, InputTask, DisplayTask and SensorTask created");
  }

  // Release all successfully created tasks only after initialization is complete.
  xEventGroupSetBits(systemEvents, EVENT_SYSTEM_READY);
}

void loop() {
  // Arduino's loop task is unused; application work runs in explicit RTOS tasks.
  vTaskDelay(pdMS_TO_TICKS(1000));
}
