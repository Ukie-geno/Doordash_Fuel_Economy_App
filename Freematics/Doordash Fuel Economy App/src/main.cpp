#include <Arduino.h>
#include <FreematicsPlus.h>   // FreematicsESP32 (board + STM32 link) and COBD (OBD-II)

#define LED_PIN         4     // on-board LED (verify), or 26 for an external LED
#define LED_ACTIVE_HIGH 1

FreematicsESP32 sys;          // talks to the STM32 co-processor over UART
COBD obd;                     // sends OBD requests through that link

static inline void ledWrite(bool on) {
  digitalWrite(LED_PIN, (on == (bool)LED_ACTIVE_HIGH) ? HIGH : LOW);
}

// Task 1: status LED, 1 Hz
void blinkTask(void *pv) {
  pinMode(LED_PIN, OUTPUT);
  for (;;) {
    ledWrite(true);
    vTaskDelay(pdMS_TO_TICKS(500));
    ledWrite(false);
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// Task 2: connect to the vehicle, then read fuel level every 2 seconds
void obdTask(void *pv) {
  Serial.println("Connecting to vehicle via OBD-II...");
  while (!obd.init()) 
  {
    Serial.println("OBD init failed. Is the ignition on (or emulator powered)? Retrying in 3 s");
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  Serial.println("OBD connected");
  Serial.printf("Fuel level PID (0x2F) reported supported by vehicle: %s\n",
                obd.isValidPID(PID_FUEL_LEVEL) ? "yes" : "no");

  int failures = 0;
  for (;;) 
  {
    int fuel = 0;
    if (obd.readPID(PID_FUEL_LEVEL, fuel)) 
    {
      failures = 0;
      Serial.printf("Fuel level: %d%%\n", fuel);
    } 
    else 
    {
      failures++;
      Serial.printf("Fuel level: no response (%d in a row)\n", failures);
      if (failures >= 5) 
      {
        Serial.println("Re-initializing OBD connection...");
        obd.init();
        failures = 0;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("Freematics ONE+ OBD fuel level reader starting");

  xTaskCreatePinnedToCore(blinkTask, "blink", 2048, NULL, 1, NULL, 0);

  // Call sys.begin() exactly once. Calling it repeatedly in a loop can trigger
  // "uart: UART Driver already installed" errors.
  if (!sys.begin()) {
    Serial.println("ERROR: STM32 co-processor not found / board init failed");
    return;   // blink task keeps running; loop() below deletes itself
  }
  Serial.println("Board initialized, co-processor link is up");

  obd.begin(sys.link);

  xTaskCreatePinnedToCore(obdTask, "obd", 6144, NULL, 1, NULL, 1);
}

void loop() {
  vTaskDelete(NULL);
}