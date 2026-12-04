#include <Arduino.h>
#include "config.h"
#include "connection.h"

// ---------------- TODO 0: Enumerări, structuri, mutex, coadă, taskuri ----------------

enum Phase {
  CAR_GREEN = 0,
  CAR_YELLOW,
  ALL_RED,
  PED_GREEN
};

enum Light {
  RED = 0,
  YELLOW,
  GREEN
};

static const char* const PHASE_NAMES[] = {
  "CAR_GREEN",
  "CAR_YELLOW",
  "ALL_RED",
  "PED_GREEN"
};

static const char* const LIGHT_NAMES[] = {
  "RED",
  "YELLOW",
  "GREEN"
};

struct TrafficState {
  Phase phase;
  uint32_t phaseStartMs;
  bool pedWaiting;
};

struct ButtonEvent {
  uint32_t pressMs;
};

static TrafficState g_state = {
  CAR_GREEN,
  0,
  false
};

static SemaphoreHandle_t g_stateMutex = nullptr;
static QueueHandle_t g_buttonQueue = nullptr;

// Rate Monotonic: control (100 ms) are perioadă mai mică -> prioritate mai mare decât output (500 ms)
static constexpr UBaseType_t PRIO_CONTROL = 5;
static constexpr UBaseType_t PRIO_BUTTON  = 4;
static constexpr UBaseType_t PRIO_OUTPUT  = 3;

static constexpr uint32_t TASK_STACK_BYTES = 4096;

// ---------------- ISR & Comandă MQTT ----------------

void IRAM_ATTR button_isr(void) {
  ButtonEvent ev;
  ev.pressMs = (uint32_t)(xTaskGetTickCountFromISR() * portTICK_PERIOD_MS);

  BaseType_t higherPriorityWoken = pdFALSE;
  xQueueSendFromISR(g_buttonQueue, &ev, &higherPriorityWoken);
  portYIELD_FROM_ISR(higherPriorityWoken);
}

// Adaptează tipul parametrului (ex. const char* sau String) dacă scheletul îl definește altfel
void command_received(const char* text) {
  if (text == nullptr || g_buttonQueue == nullptr) {
    return;
  }
  if (strcmp(text, "BUTTON") == 0) {
    ButtonEvent ev;
    ev.pressMs = millis();
    // Fără blocare (timeout 0)
    xQueueSend(g_buttonQueue, &ev, 0);
  }
}

// ---------------- TODO 3: Task sporadic (cererea pietonului) ----------------

void buttonTask(void* pvParameters) {
  (void)pvParameters;
  ButtonEvent ev;
  bool hasAccepted = false;
  uint32_t lastAcceptedMs = 0;

  for (;;) {
    if (xQueueReceive(g_buttonQueue, &ev, portMAX_DELAY) == pdTRUE) {
      uint32_t nowMs = ev.pressMs;

      if (hasAccepted && (uint32_t)(nowMs - lastAcceptedMs) < MIN_INTERARRIVAL_MS) {
        Serial.printf("[BUTTON] Respins (prea rapid: %lu ms)\n",
                      (unsigned long)(nowMs - lastAcceptedMs));
        continue;
      }

      hasAccepted = true;
      lastAcceptedMs = nowMs;

      if (xSemaphoreTake(g_stateMutex, portMAX_DELAY) == pdTRUE) {
        g_state.pedWaiting = true;
        xSemaphoreGive(g_stateMutex);
      }

      Serial.printf("[BUTTON] Cerere inregistrata la %lu ms\n", (unsigned long)nowMs);
    }
  }
}

// ---------------- TODO 1: Task periodic de control (100 ms) ----------------

void controlTask(void* pvParameters) {
  (void)pvParameters;
  TickType_t lastWakeTime = xTaskGetTickCount();
  const TickType_t periodTicks = pdMS_TO_TICKS(CONTROL_PERIOD_MS);

  for (;;) {
    vTaskDelayUntil(&lastWakeTime, periodTicks);

    uint32_t nowMs = millis();
    bool changed = false;
    Phase newPhase = CAR_GREEN;

    if (xSemaphoreTake(g_stateMutex, portMAX_DELAY) == pdTRUE) {
      uint32_t elapsedMs = nowMs - g_state.phaseStartMs;

      switch (g_state.phase) {
        case CAR_GREEN:
          if (elapsedMs >= CAR_GREEN_MIN_MS && g_state.pedWaiting) {
            g_state.phase = CAR_YELLOW;
            g_state.phaseStartMs = nowMs;
            changed = true;
          }
          break;

        case CAR_YELLOW:
          if (elapsedMs >= CAR_YELLOW_MS) {
            g_state.phase = ALL_RED;
            g_state.phaseStartMs = nowMs;
            changed = true;
          }
          break;

        case ALL_RED:
          if (elapsedMs >= ALL_RED_MS) {
            g_state.phase = PED_GREEN;
            g_state.phaseStartMs = nowMs;
            g_state.pedWaiting = false; // cererea se șterge la intrarea în PED_GREEN
            changed = true;
          }
          break;

        case PED_GREEN:
          if (elapsedMs >= PED_GREEN_MS) {
            g_state.phase = CAR_GREEN;
            g_state.phaseStartMs = nowMs;
            changed = true;
          }
          break;
      }

      newPhase = g_state.phase;
      xSemaphoreGive(g_stateMutex);
    }

    if (changed) {
      Serial.printf("[CTRL] Faza noua: %s (t=%lu ms)\n",
                    PHASE_NAMES[newPhase], (unsigned long)nowMs);
    }
  }
}

// ---------------- TODO 2: Task periodic de ieșire (500 ms) ----------------

void outputTask(void* pvParameters) {
  (void)pvParameters;
  TickType_t lastWakeTime = xTaskGetTickCount();
  const TickType_t periodTicks = pdMS_TO_TICKS(OUTPUT_PERIOD_MS);

  for (;;) {
    vTaskDelayUntil(&lastWakeTime, periodTicks);

    uint32_t nowMs = millis();
    TrafficState localCopy;

    if (xSemaphoreTake(g_stateMutex, portMAX_DELAY) == pdTRUE) {
      localCopy = g_state;
      xSemaphoreGive(g_stateMutex);
    } else {
      continue;
    }

    Light carLight = RED;
    Light pedLight = RED;
    int countdownSec = 0;

    switch (localCopy.phase) {
      case CAR_GREEN:
        carLight = GREEN;
        pedLight = RED;
        countdownSec = 0;
        break;

      case CAR_YELLOW:
        carLight = YELLOW;
        pedLight = RED;
        countdownSec = 0;
        break;

      case ALL_RED:
        carLight = RED;
        pedLight = RED;
        countdownSec = 0;
        break;

      case PED_GREEN: {
        carLight = RED;
        pedLight = GREEN;
        uint32_t elapsed = nowMs - localCopy.phaseStartMs;
        uint32_t remainingMs = (elapsed < PED_GREEN_MS) ? (PED_GREEN_MS - elapsed) : 0;
        countdownSec = (remainingMs == 0) ? 0 : (int)((remainingMs + 999) / 1000);
        break;
      }
    }

    // LED-ul plăcii reflectă starea lămpii AȘTEPTAȚI
#ifdef LED_BUILTIN
    digitalWrite(LED_BUILTIN, localCopy.pedWaiting ? HIGH : LOW);
#endif

    // Format: <deviceId>;<timestamp>;<faza>;<masini>;<pietoni>;<asteptati>;<secunde>
    char payload[160];
    snprintf(
      payload,
      sizeof(payload),
      "%s;%llu;%s;%s;%s;%d;%d",
      DEVICE_ID, // înlocuiește cu variabila/macro-ul deviceId definit în schelet/config.h
      (unsigned long long)epoch_ms(),
      PHASE_NAMES[localCopy.phase],
      LIGHT_NAMES[carLight],
      LIGHT_NAMES[pedLight],
      localCopy.pedWaiting ? 1 : 0,
      countdownSec
    );

    mqtt_publish("lights", payload);
  }
}

// ---------------- setup() și loop() ----------------

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  pinMode(BUTTON_PIN, INPUT_PULLUP);
#ifdef LED_BUILTIN
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
#endif

  g_stateMutex = xSemaphoreCreateMutex();
  g_buttonQueue = xQueueCreate(16, sizeof(ButtonEvent));

  if (xSemaphoreTake(g_stateMutex, portMAX_DELAY) == pdTRUE) {
    g_state.phase = CAR_GREEN;
    g_state.phaseStartMs = millis();
    g_state.pedWaiting = false;
    xSemaphoreGive(g_stateMutex);
  }

  wifi_connect();
  time_sync();
  mqtt_start();

  xTaskCreate(controlTask, "ControlTask", TASK_STACK_BYTES, nullptr, PRIO_CONTROL, nullptr);
  xTaskCreate(buttonTask,  "ButtonTask",  TASK_STACK_BYTES, nullptr, PRIO_BUTTON,  nullptr);
  xTaskCreate(outputTask,  "OutputTask",  TASK_STACK_BYTES, nullptr, PRIO_OUTPUT,  nullptr);

  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), button_isr, FALLING);
}

void loop() {
  vTaskDelay(portMAX_DELAY);
}