# Doordash Fuel Economy App: project summary

_Last updated 2026-12-07_

## Goal
Show live fuel and economy data from the car on an Android phone while driving deliveries.
Data path: car OBD-II port → Freematics ONE+ (ESP32) → BLE → Android phone app.

## Working style
I build the code myself. Claude explains concepts and gives small generic examples rather than writing my project's code, unless I explicitly ask.

## Where things live
| What | Path |
|---|---|
| Freematics repo clone (upstream firmware + libraries) | `C:\Users\ukran\git-sandbox\Freematics` |
| My ESP32 firmware (PlatformIO) | `Freematics\Doordash Fuel Economy App\` (`src/main.cpp`, `platformio.ini`) |
| My Android phone app (Java, Android Studio) | `C:\Users\ukran\AndroidStudioProjects\Fuel_Efficiency_Display` |
| Android Auto experiment (abandoned, untracked, can be deleted) | `Freematics\FuelEconomyAuto\` |

Test devices: Samsung SM-S948U (adb serial `R3GL40L94ZM`) and a Pixel 4 emulator (Google Play image).
Toolchain: AGP 9.4.0, Gradle 9.6.0, compileSdk/targetSdk 37, JDK 21 toolchain.

## Firmware: what it does today
`main.cpp` runs two FreeRTOS tasks on the ESP32 (Arduino core):
- **`blinkTask`**: core 0, prio 1, 2 KB stack. Blinks the LED on GPIO4 at 1 Hz as a heartbeat. It's started first so it runs even if board init fails.
- **`obdTask`**: core 1, prio 1, 6 KB stack. Calls `obd.init()` (retrying every 3 s), then every 2 s calls `readPID(PID_FUEL_LEVEL)` (0x2F) and prints the fuel % over USB serial. After 5 failures in a row it calls `obd.init()` again.
- `setup()` runs in Arduino's `loopTask`. It calls `sys.begin()` once (installs the UART driver and probes the STM32 with `ATI`), then `obd.begin(sys.link)`, then creates `obdTask`. `loop()` deletes `loopTask`.

### How an OBD read works (library: `libraries/FreematicsPlus/FreematicsOBD.cpp`)
- The ESP32 doesn't speak CAN itself. It sends ELM327-style ASCII commands over UART (115200 8N1, 256 B RX ring) to an STM32 co-processor, which talks to the car's ECU.
- `readPID` sends `"012F\r"`, calls `delay(5)` (the `idleTasks()` hook), then `CLink_UART::receive` polls `uart_read_bytes` with a 1-tick timeout until it sees the `"\r>"` prompt (1 s timeout, +10 s on `SEARCHING...`).
- The reply `41 2F XX` is scaled in `COBD::getPercentageValue()` (around line 452): `(uint16_t)A * 100 / 255`. Integer division rounds down, so the result is a whole percent in steps of about 0.4%.
- `COBD::init()` sends `ATZ` (×3), `ATE0`, `ATH0`, `010D` (×2), then loads the supported-PID bitmap `0100`…`01E0`, with a 10 s timeout each. It can block for a long time.

### Known issues and notes
- Fuel level alone is too coarse for MPG. For real economy, add speed (0x0D) plus MAF (0x10) or fuel rate (0x5E). Fuel flow from MAF ≈ MAF ÷ (14.7 × 737 g/L).
- `COBD` and `CLink_UART` are **not thread-safe**. Keep one owner task for the OBD link and feed other tasks (e.g. BLE) through a queue, or protect every send+receive pair with a mutex.
- Library bug: `receive()` checks for `"\r>"` only in the newest chunk. If the prompt is split across two reads, that sample costs an extra 1 s.
- `sys.begin()` sets the task watchdog to 600 s and no task subscribes to it, so a hung link won't reset the board.
- The re-init after 5 failures ignores `obd.init()`'s return value.

## Android: decisions so far
- **Tried Android Auto, then dropped it (2026-12-06).** I built a Car App Library test app (`MessageTemplate` showing "TEST"). It compiled, but Android Auto in the car rejected it. The log showed `Finsky: app owners empty` and `CAR.VALIDATOR: Package DENIED`: Android Auto checks with the Play Store that Play installed the app. The "Unknown sources" toggle doesn't apply to Car App Library apps, and `adb install -i com.android.vending` didn't get past the check. The only real-car route is Play internal testing (needs a developer account, and a non-`com.example` applicationId). I decided a dash-mounted phone app is simpler.
- **Direction now:** a phone-only app, building on `Fuel_Efficiency_Display`.

## Android phone app: what it does today
- `MainActivity.java` and `activity_main.xml`: a status `TextView`, a value `TextView` and a **Scan** button.
- On Scan: checks the runtime permissions (`BLUETOOTH_SCAN`, `BLUETOOTH_CONNECT`, `ACCESS_FINE_LOCATION`), scans for 10 s for a device named **`FuelEfficiencyPi`**, connects with GATT, discovers services, finds service `12345678-1234-5678-1234-56789abcdef0` and characteristic `...def1`, and **reads it once**. It decodes 4 bytes as a little-endian float and shows `Fuel Efficiency = X.X`.
- BLE callbacks run on a binder thread. UI updates go through `runOnUiThread` (≈ a Qt queued `invokeMethod`).

### Android project files ↔ Qt
- `MainActivity.java` ≈ `mainwindow.cpp`. `activity_main.xml` ≈ the `.ui` file. `setContentView` ≈ `setupUi`, and `findViewById(R.id.x)` ≈ `ui->x` (`R` is generated, like `ui_*.h`).
- `AndroidManifest.xml`: permissions, plus which Activity launches.
- Gradle files ≈ CMake. `res/values` ≈ strings and styles. `mipmap`/`drawable` ≈ `.qrc` icons.
- Test folders, backup rules, `rules.keep`, `.idea/`, `.gradle/` and `build/` are boilerplate or generated.

## Next steps
1. **Firmware:** add a BLE GATT server on the ESP32. Advertise as `FuelEfficiencyPi` (or rename both sides), use the same service and characteristic UUIDs, and send a little-endian `float` (a plain `memcpy` on the ESP32). Notify every 2 s from the task that owns the OBD data, or pass the data to the BLE task through a queue.
2. **Phone app:** switch from a single `readCharacteristic` to enabling notifications (`setCharacteristicNotification` + writing the CCCD descriptor), so the value updates live.
3. **Phone app:** set `android:keepScreenOn="true"` on the root layout for dash use.
4. Later: read speed + MAF/fuel rate, compute MPG, and track per-trip totals.
5. Cleanup: delete the `Freematics\FuelEconomyAuto\` folder if it's no longer wanted.
