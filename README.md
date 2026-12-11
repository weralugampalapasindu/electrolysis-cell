# Electrolysis Cell

A brief one- or two-sentence description of what this Embedded systems project does.

## Hardware Required
- ESP32 S3 N16R8 board (e.g., Arduino Uno / Nano / ESP32)
- Sensors or modules used (e.g., DHT11, ultrasonic sensor, OLED display)
- Breadboard and jumper wires

## Pin Connections
| Component | Arduino Pin |
| :--- | :--- |
| Sensor VCC | 5V |
| Sensor GND | GND |
| Sensor Signal | D2 |

## Libraries Required
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Keypad.h>
#include <OneWire.h>
- #include <DallasTemperature.h>

## How to Run
1. Download the `.ino` (and any `.cpp` / `.h`) files from this repository into a folder with the same name as the `.ino` file.
2. Open the `.ino` file in **Arduino IDE**.
3. Select your board and port under **Tools**.
4. Click **Upload** to flash the code to your board.
