#include <Arduino.h>
#include <FreematicsPlus.h>   // FreematicsESP32 (board + STM32 link) and COBD (OBD-II)
#include <BLEDevice.h>        // Bluetooth Low Energy, part of the ESP32 Arduino framework
#include <BLE2902.h>          // descriptor the phone writes to turn notifications on

// These must match MainActivity.java in the Android app EXACTLY
#define BLE_DEVICE_NAME     "FuelEfficiencyPi"
#define SERVICE_UUID        "12345678-1234-5678-1234-56789abcdef0"
#define CHARACTERISTIC_UUID "12345678-1234-5678-1234-56789abcdef1"

// How often obdTask asks the car for MAF. Don't slow this down much: with 2000 ms
// between requests, the OBD chip went silent after 3 to 5 readings.
#define POLL_MS 200
// How often a good reading is sent to the phone
#define POST_MS 2000

FreematicsESP32 sys;          // talks to the STM32 co-processor over UART
COBD obd;                     // sends OBD requests through that link

// What the phone receives: the MAF value, then a short text.
//   maf valid, info empty   normal reading
//   maf NAN,   info set     failed; info = what came back from the car
//   maf NAN,   info "*..."  not reading yet; info = what the board is doing
// 4 + 16 = 20 bytes, the most one notification holds at the default BLE size.
#define INFO_LEN 16
struct Reading
{
  float maf;                  // g/s
  char info[INFO_LEN + 1];    // +1 for the string terminator, which isn't sent
};

// Carries the latest Reading from obdTask (core 1) to bleTask (core 0).
// It holds one item, and a new reading overwrites the old one.
QueueHandle_t mafQueue;

void postReading(float maf, const char *info)
{
  Reading r = {};
  r.maf = maf;
  strlcpy(r.info, info, sizeof(r.info));
  xQueueOverwrite(mafQueue, &r);   // never blocks
}

// Advertising stops when a phone connects, so restart it when the phone leaves
class ServerCallbacks : public BLEServerCallbacks
{
  void onDisconnect(BLEServer *server) override
  {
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

  Reading r = {NAN, ""};
  mafChar->setValue(r.maf);   // 4-byte little-endian float, same as struct.pack('<f')
  service->start();

  // Put the name in the main advertising packet; the app finds us by name
  BLEDevice::getAdvertising()->setScanResponse(false);
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising as " BLE_DEVICE_NAME);

  for (;;)
  {
    // Blocked here, using no CPU, until obdTask posts a reading
    xQueueReceive(mafQueue, &r, portMAX_DELAY);
    mafChar->setValue((uint8_t *)&r, sizeof(r.maf) + strlen(r.info));
    mafChar->notify();        // pushed to the phone if it has subscribed
  }
}

// Turns a raw reply into one short line: control characters become spaces.
// Returns "" if nothing readable came back.
const char *cleanReply(char *buf)
{
  for (char *c = buf; *c; c++) if (*c < ' ' || *c > '~') *c = ' ';
  while (*buf == ' ') buf++;
  return buf;
}

enum MafResult { MAF_OK, MAF_ERROR, MAF_SILENT };

// Asks the car for MAF once. Same request as obd.readPID(), but on failure it
// keeps the reply so we can see what went wrong.
//   MAF_OK      maf was read
//   MAF_ERROR   something answered, but not with a MAF value; see info
//   MAF_SILENT  nothing came back at all; info says how long we waited
MafResult readMaf(float &maf, char *info, size_t infoSize)
{
  char buf[64] = "";
  while (sys.link->read() >= 0) {}   // drop any late reply to an earlier request

  uint32_t start = millis();
  sys.link->sendCommand("0110\r", buf, sizeof(buf), 1000);
  unsigned took = millis() - start;

  unsigned int a, b;
  const char *p = strstr(buf, "41 10 ");
  if (p && !strstr(buf, "ERROR") && sscanf(p + 6, "%2x %2x", &a, &b) == 2)
  {
    maf = (a * 256 + b) / 100.0f;
    info[0] = 0;
    return MAF_OK;
  }

  const char *text = cleanReply(buf);
  if (*text)
  {
    strlcpy(info, text, infoSize);
    Serial.printf("MAF failed after %u ms, reply: \"%s\"\n", took, text);
    return MAF_ERROR;
  }
  snprintf(info, infoSize, "no reply %ums", took);
  Serial.printf("MAF failed: %s\n", info);
  return MAF_SILENT;
}

// Keeps trying until the car answers
void connectToCar()
{
  Serial.println("Connecting to vehicle via OBD-II...");
  postReading(NAN, "*Connecting car");
  while (!obd.init())
  {
    Serial.println("OBD init failed. Is the ignition on (or emulator powered)? Retrying in 3 s");
    postReading(NAN, "*Car not found");
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  Serial.println("OBD connected");
}

// Task 2: connect to the vehicle, then read MAF flow every POLL_MS
void obdTask(void *pv)
{
  connectToCar();

  uint32_t lastPost = 0;
  int failures = 0;
  float fuel_total = 0;
  for (;;)
  {
    float maf = NAN;            // stays NAN if the read fails
    char error[INFO_LEN + 1];
    MafResult result = readMaf(maf, error, sizeof(error));

    if (result == MAF_OK)
    {
      failures = 0;
      if (millis() - lastPost >= POST_MS)
      {
        lastPost = millis();
        Serial.printf("MAF flow: %.2f g/s\n", maf);
        postReading(maf, "");
      }
    }
    else
    {
      failures++;
      postReading(NAN, error);
      vTaskDelay(pdMS_TO_TICKS(100));   // let bleTask send it before the next post

      // Silence means the OBD chip has stopped, and only a reconnect revives it.
      // Other errors may pass, so give those five tries.
      if (result == MAF_SILENT || failures >= 5)
      {
        connectToCar();
        failures = 0;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));
  }
}

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("Freematics ONE+ OBD MAF flow reader starting");

  mafQueue = xQueueCreate(1, sizeof(Reading));   // must exist before either task runs

  xTaskCreatePinnedToCore(bleTask, "ble", 6144, NULL, 1, NULL, 0);

  // Retry until the STM32 co-processor answers. The first call also sets up the
  // cellular UART; retries pass useCellular = false so that isn't installed twice.
  bool ready = sys.begin();
  while (!ready)
  {
    Serial.println("ERROR: STM32 co-processor not found. Retrying in 2 s");
    postReading(NAN, "*No OBD chip");
    vTaskDelay(pdMS_TO_TICKS(2000));
    ready = sys.begin(true, false);
  }
  Serial.println("Board initialized, co-processor link is up");

  obd.begin(sys.link);

  xTaskCreatePinnedToCore(obdTask, "obd", 6144, NULL, 1, NULL, 1);
}

void loop()
{
  vTaskDelete(NULL);
}