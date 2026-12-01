# Smart Prayer Attendance — Web Edition V1

A new ESP32-first project for local fingerprint attendance. The ESP32 creates its own Wi-Fi network and serves a webpage embedded directly in firmware flash. Fingerprint templates stay inside the R503 Pro sensor; student information and attendance CSV logs are saved to the microSD card. **You do not need to copy or update webpage files on the SD card after firmware builds.**

**This is not an Android APK and does not use Railway, cloud sync, or an internet server.**

## V1 features

- Local webpage served by the ESP32 at `http://192.168.4.1`.
- ESP32 access point: `SmartPrayer-Device`.
- Student registration from the webpage using a student ID/index number and name.
- R503 Pro native automatic enrolment command (`0x31`), which performs six fingerprint image captures for one template.
- Automatic fingerprint identification (`0x32`) after enrolment using security level 5 (the lowest false-accept rate setting; genuine fingers may need another attempt).
- Attendance saved to `/attendance.csv` on the SD card with RTC timestamp, student ID, student name, sensor slot, match score, and result.
- Student-to-fingerprint-slot mapping saved to `/students.csv`.
- Webpage shows device health, recent attendance, registered students, and CSV export.
- Browser-to-RTC clock synchronization for the school's local time.
- The TFT result screen stays visible for two seconds. The firmware waits for the finger to be removed before starting another scan, preventing repeat marks from one long touch. A registration request pauses the continuous attendance scan, waits for a clear sensor, then starts the next enrolment. Finger-clear probes retry if an R503 response is lost.
- A documented R503 soft-reset command is sent after a scan timeout as a recovery attempt.

## Important V1 hardware limit

The R503 Pro manual describes the six-image automatic enrolment and automatic identification commands with a template-address range of **0–199**. This V1 uses those documented commands and therefore exposes 200 slots. It does not claim support for 750 or 1,500 slots. The sensor may report a larger flash capacity on some variants, but that is not the same as proof that these one-byte automatic commands can address the larger range.

## Hardware and wiring

Use the supplied connection list as the starting point. The two missing groups in the supplied list (TFT control pins and RTC I2C pins) are assigned defaults below. Either wire to those defaults or edit the constants at the top of `firmware/SmartPrayerV1/src/main.cpp`.

| Device | Signal / wire | ESP32 DevKit V1 |
|---|---|---:|
| R503 Pro | Yellow — sensor TX | GPIO 16 (ESP32 RX) |
| R503 Pro | Brown — sensor RX | GPIO 17 (ESP32 TX) |
| R503 Pro | Red — power | Regulated 3.3 V |
| R503 Pro | Black — GND | GND |
| R503 Pro | Green / white control wires | Leave isolated for V1 until the exact harness pin functions are confirmed; UART fingerprint operation does not use them |
| TFT ST7735 | SCK / CLK | GPIO 18 |
| TFT ST7735 | MOSI / SDA | GPIO 23 |
| TFT ST7735 | CS | GPIO 27 (V1 default) |
| TFT ST7735 | DC / A0 | GPIO 26 (V1 default) |
| TFT ST7735 | RST / RES | GPIO 33 (V1 default) |
| TFT ST7735 | VCC / GND | According to the display breakout's rated supply; common GND |
| MicroSD module | SCK / CLK | GPIO 18 |
| MicroSD module | MOSI / DI | GPIO 23 |
| MicroSD module | MISO / DO | GPIO 19 |
| MicroSD module | CS | GPIO 5 |
| RTC (DS3231) | SDA | GPIO 21 (V1 default) |
| RTC (DS3231) | SCL | GPIO 22 (V1 default) |
| RTC (DS3231) | VCC / GND | According to the RTC breakout's rated supply; common GND |
| Passive buzzer | Signal | GPIO 25 |
| Passive buzzer | Other terminal | GND (use a transistor driver if the buzzer current exceeds a safe GPIO load) |

### Power and logic precautions

- The R503 manual specifies **3.3 V power and 3.3 V TTL UART**, and recommends a low-ripple supply. Do not feed 5 V directly into the R503 power pin or ESP32 GPIO pins.
- Use a stable 3.3 V rail for the R503, with a common ground between the sensor and ESP32. The R503 manual recommends ripple below 50 mV peak-to-peak.
- The ESP32 and the SD/TFT SPI signals are 3.3 V logic. A 74HC125 is not automatically required for this wiring. Do not power a buffer at 5 V and feed its 5 V output into ESP32 inputs.
- The AMS1117 may be used as part of a correctly designed 3.3 V supply, but check its thermal and current limits. Do not assume the ESP32 board's 3V3 pin can power every module plus the sensor without measuring the rail under load.
- The SD card and TFT share SCK/MOSI/MISO. They must have separate chip-select lines: SD CS GPIO 5 and TFT CS GPIO 27. Keep the inactive device's CS high. The firmware mounts the SD card before initializing the TFT on the shared SPI bus.
- The supplied R503 green/white wire names are not enough to safely identify their electrical functions across cable batches. Leave both unconnected and insulated for this V1 build. The optional wake/touch feature can be added after verifying the exact 6-pin connector order from your sensor's own label/manual.
- Check the ST7735 tab/initialization type if the display colours or offsets are wrong. The sketch starts with `INITR_BLACKTAB`.

See [`docs/PINOUT.md`](docs/PINOUT.md) for the compact wiring checklist.

## Build and upload

### PlatformIO (recommended)

1. Install Visual Studio Code and the PlatformIO IDE extension.
2. Open the folder `firmware/SmartPrayerV1` as the PlatformIO project.
3. Connect the ESP32 with USB and select the ESP32 Dev Module / `esp32dev` environment.
4. Build, then upload.
5. Open the serial monitor at **115200 baud** if you need startup diagnostics.

PlatformIO installs the listed libraries automatically from `platformio.ini`.

PlatformIO is the supported build workflow for this source package. The firmware is organized as a PlatformIO project (`src/main.cpp` plus `platformio.ini`), not as a standalone Arduino `.ino` sketch.

## Prepare the SD card

1. Format the 8 GB card as FAT32.
2. Insert the card before powering the ESP32. No `www` folder or webpage copy is required; the dashboard is embedded in the firmware image.

After first boot, the firmware creates these files:

- `/students.csv` — student ID, name, R503 slot, registration time.
- `/attendance.csv` — time, student ID, name, R503 slot, match score, result.

Do not remove the SD card while attendance is being written.

## Connect and use

1. Power the ESP32.
2. On a phone or laptop, connect to Wi-Fi `SmartPrayer-Device`.
3. The V1 source has the temporary AP password `ChangeThis26`. Change `AP_PASSWORD` near the top of the sketch before deployment.
4. Open `http://192.168.4.1` in a browser.
5. Press **Sync device clock** once after connecting. The webpage sends the browser's local clock to the DS3231.
6. Register one student using the student ID and name. Place the chosen finger on the R503 and lift it when the sensor asks. The sensor captures six images and stores one template.
7. After successful registration, the firmware automatically returns to attendance scanning. A matching finger creates one SD-card log entry. The next scan begins after the finger is removed.
8. Use **Export CSV** to download attendance history through the browser.

## SD card and fingerprint data relationship

Fingerprint templates are held in the R503's internal flash. The microSD card stores the mapping between a student and the R503 template number, plus attendance history. Keep the same sensor and SD card together. If you replace or format the SD card, the fingerprint templates will still exist in the sensor, but the ESP32 will no longer know which student belongs to each template unless you restore `students.csv`.

The firmware does not automatically clear existing R503 templates. If your sensor already contains older templates, they are not deleted. Any template without a matching row in `students.csv` is displayed/logged as **UNMAPPED**, never silently assigned to a student.

## Known V1 scope and limitations

- Single ESP32 device and one browser connected to its Wi-Fi access point.
- 200 documented automatic-command template addresses (0–199).
- One fingerprint per student in this first build. Secondary-finger support is not included yet.
- No timetable, prayer schedule, late marking, multi-device sync, cloud backup, APK, CSV student import, or user accounts in V1.
- `WebServer` is a local HTTP server, not an internet-facing service. The AP password is the access barrier; use a strong private password.
- This source package has not yet been physically tested on your exact wiring and sensor firmware. Verify the TFT/RTC pins and test with a small number of students before real attendance use.

## Project layout

```text
SmartPrayer-Web-V1/
├── README.md
├── docs/
│   └── PINOUT.md
├── firmware/
│   └── SmartPrayerV1/
│       ├── platformio.ini
│       ├── embed_web.py
│       └── src/
│           └── main.cpp
└── web/
    └── index.html
```

## R503 documentation reference

The firmware uses the R503/R503-M22 User Manual V1.4 automatic enrolment (`0x31`) and automatic identification (`0x32`) commands. The manual documents six image captures per automatic template and gives the automatic command's template address range as 0–199.

- R503/R503-M22 User Manual V1.4: https://robu-prod-media.s3.ap-south-1.amazonaws.com/uploads/2024/08/R503-fingerprint-module-user-manual.pdf
- ESP32 Arduino SD library: https://github.com/espressif/arduino-esp32/tree/master/libraries/SD

## Build a single flash-ready `.bin` with GitHub Actions

This repository includes `.github/workflows/build-firmware.yml`. After the project is pushed to GitHub, the workflow automatically compiles the ESP32 firmware when firmware files or the webpage change. It also supports manual runs from **Actions → Build ESP32 firmware → Run workflow**.

When the workflow succeeds, open the run and download the artifact named `SmartPrayer-Web-V1-flash-ready`. It contains `SmartPrayer-Web-V1-merged.bin`, a merged ESP32 image with bootloader, partition table, Arduino `boot_app0`, and application at their standard ESP32 flash offsets. It is intended to be flashed from address `0x0` with a compatible ESP32 web flasher. Use the firmware for the ESP32 DevKit V1 / `esp32dev` target only.

Every firmware build runs `embed_web.py`, which reads the repository's `web/index.html` and generates a flash-resident C++ header before compilation. Changes to `web/index.html` automatically trigger the GitHub Actions build and are included in the next merged `.bin`. The SD card is used only for student mappings and attendance CSV data; leave those files in place when updating firmware.