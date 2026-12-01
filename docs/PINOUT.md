# Smart Prayer Web V1 — wiring checklist

## Known pins from the supplied wiring

| Connection | ESP32 pin |
|---|---:|
| R503 Yellow (sensor TX) → ESP32 RX | GPIO 16 |
| R503 Brown (sensor RX) → ESP32 TX | GPIO 17 |
| TFT SCK + SD SCK | GPIO 18 |
| TFT MOSI + SD MOSI | GPIO 23 |
| SD MISO | GPIO 19 |
| SD CS | GPIO 5 |
| Passive buzzer signal | GPIO 25 |

## Additional pins required by the firmware

These were not listed in the initial wiring, so V1 assigns them as defaults:

| Connection | ESP32 pin | Firmware constant |
|---|---:|---|
| TFT CS | GPIO 27 | `TFT_CS_PIN` |
| TFT DC / A0 | GPIO 26 | `TFT_DC_PIN` |
| TFT RST / RES | GPIO 33 | `TFT_RST_PIN` |
| DS3231 SDA | GPIO 21 | `RTC_SDA_PIN` |
| DS3231 SCL | GPIO 22 | `RTC_SCL_PIN` |

The display backlight pin, if present, should be connected according to the display module's own rating. It is not controlled by this V1 firmware.

## R503 power and optional wires

- Red → clean regulated 3.3 V.
- Black → common GND.
- Yellow → GPIO 16 (ESP32 RX).
- Brown → GPIO 17 (ESP32 TX).
- Green and white are not used by this V1 sketch. Insulate them separately until the exact connector pinout is confirmed for the particular cable.

Do not hot-plug the R503 connector while powered. Do not apply 5 V to the R503 UART pins or ESP32 GPIO inputs.

## Shared SPI notes

TFT and SD share GPIO 18/19/23. Their CS pins must be separate and only one device should be selected at a time. V1 uses SD CS GPIO 5 and TFT CS GPIO 27.
