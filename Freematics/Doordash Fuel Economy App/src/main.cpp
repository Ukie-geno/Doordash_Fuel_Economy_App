#include <Arduino.h>
#include <FreematicsPlus.h>   // FreematicsESP32 (board + STM32 link) and COBD (OBD-II)
#include <BLEDevice.h>        // Bluetooth Low Energy, part of the ESP32 Arduino framework
#include <BLE2902.h>          // descriptor the phone writes to turn notifications on

// These must match MainActivity.java in the Android app EXACTLY
#define BLE_DEVICE_NAME     "FuelEfficiencyPi"
#define SERVICE_UUID        "12345678-1234-5678-1234-56789abcdef0"
#define CHARACTERISTIC_UUID "12345678-1234-5678-1234-56789abcdef1"

FreematicsESP32 sys;          // talks to the STM32 co-processor over UART
COBD obd;                     // sends OBD requests through that link

// Carries the latest MAF reading (g/s) from obdTask (core 1) to bleTask (core 0).
// It holds one item, and a new reading overwrites the old one.
// NAN means "no valid reading".
QueueHandle_t mafQueue;

// Advertising stops when a phone connects, so restart it when the phone leaves
class ServerCallbacks : public BLEServerCallbacks {
  void onDisconnect(BLEServer *server) override {
    BLEDevice::startAdvertising();
  }
};

// Task 1: Bluetooth. Publishes each new MAF reading to the phone.
void bleTask(void *pv) 
{
  BLEDevice::init(BLE_DEVICE_NAME);
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());

  BLEService *service = server->createService(SERVICE_UUID);
  BLECharacteristic *mafChar = service->createCharacteristic(
      CHARACTERISTIC_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  mafChar->addDescriptor(new BLE2902());

  float maf = NAN;
  mafChar->setValue(maf);     // 4-byte little-endian float, same as struct.pack('<f')
  service->start();

  // Put the name in the main advertising packet; the app finds us by name
  BLEDevice::getAdvertising()->setScanResponse(false);
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising as " BLE_DEVICE_NAME);

  for (;;) {
    // Blocked here, using no CPU, until obdTask posts a reading
    xQueueReceive(mafQueue, &maf, portMAX_DELAY);
    mafChar->setValue(maf);   // returned when the phone does a read
    mafChar->notify();        // pushed to the phone if it has subscribed
  }
}

// Task 2: connect to the vehicle, then read MAF flow every 2 seconds
void obdTask(void *pv) {
  Serial.println("Connecting to vehicle via OBD-II...");
  while (!obd.init()) 
  {
    Serial.println("OBD init failed. Is the ignition on (or emulator powered)? Retrying in 3 s");
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  Serial.println("OBD connected");
  Serial.printf("MAF Flow PID (0x10) reported supported by vehicle: %s\n",
                obd.isValidPID(PID_MAF_FLOW) ? "yes" : "no");

  int failures = 0;
  for (;;) 
  {
    int maf_flow = 0;
    float maf = NAN;            // stays NAN if the read fails
    if (obd.readPID(PID_MAF_FLOW, maf_flow)) 
    {
      failures = 0;
      maf = maf_flow / 100.0f;
      Serial.printf("MAF flow: %.2f g/s\n", maf);
    } 
    else 
    {
      failures++;
      Serial.printf("MAF Flow: no response (%d in a row)\n", failures);
    }
    xQueueOverwrite(mafQueue, &maf);   // hand the reading to bleTask, never blocks

    if (failures >= 5) 
    {
      Serial.println("Re-initializing OBD connection...");
      obd.init();
      failures = 0;
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("Freematics ONE+ OBD MAF flow reader starting");

  mafQueue = xQueueCreate(1, sizeof(float));   // must exist before either task runs

  xTaskCreatePinnedToCore(bleTask, "ble", 6144, NULL, 1, NULL, 0);

  // Call sys.begin() exactly once. Calling it repeatedly in a loop can trigger
  // "uart: UART Driver already installed" errors.
  if (!sys.begin()) {
    Serial.println("ERROR: STM32 co-processor not found / board init failed");
    return;   // BLE task keeps running; loop() below deletes itself
  }
  Serial.println("Board initialized, co-processor link is up");

  obd.begin(sys.link);

  xTaskCreatePinnedToCore(obdTask, "obd", 6144, NULL, 1, NULL, 1);
}

void loop() {
  vTaskDelete(NULL);
}