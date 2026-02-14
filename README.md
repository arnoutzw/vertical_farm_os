# GrowOS — DWC Vertical Farm Controller

PWA dashboard for a 60×60cm Deep Water Culture vertical farm powered by Raspberry Pi 4B + ESP32.

## Architecture

```
┌─────────────────┐     Serial/JSON      ┌──────────────┐
│   ESP32-WROOM   │ ◄──────────────────► │ Raspberry Pi │
│  (Sensors +     │     115200 baud      │ (Flask +     │
│   Actuators)    │                      │  WebSocket)  │
└─────────────────┘                      └──────┬───────┘
                                                │
                                         HTTP + WS
                                                │
                                    ┌───────────▼──────────┐
                                    │    PWA Dashboard     │
                                    │  (Phone / Tablet /   │
                                    │   Desktop Browser)   │
                                    └──────────────────────┘
```

## Quick Start

### Raspberry Pi

```bash
cd vertical-farm-os
pip install -r requirements.txt
python3 server.py
```

Open `http://<pi-ip>:5000` in your browser.

### ESP32

1. Open `esp32/growos_esp32.ino` in Arduino IDE or PlatformIO
2. Install libraries: DHT, DallasTemperature, BH1750, ArduinoJson
3. Flash to ESP32
4. Connect to Pi via USB serial

## Sensors

| Sensor | Measures | Pin |
|--------|----------|-----|
| DHT22 | Air temp + humidity | GPIO 4 |
| DS18B20 | Water temperature | GPIO 5 |
| SEN0161 | pH level | GPIO 32 (ADC) |
| DFRobot EC | Electrical conductivity | GPIO 33 (ADC) |
| HC-SR04 | Water level | GPIO 34/35 |
| BH1750 | Light intensity | I2C (21/22) |
| MH-Z19B | CO2 concentration | UART (16/17) |

## Actuators

| Device | Relay Pin |
|--------|-----------|
| Grow lights | GPIO 25 |
| Exhaust fan | GPIO 26 |
| Air pump | GPIO 27 |
| CO2 solenoid | GPIO 14 |
| pH Down pump | GPIO 12 |
| pH Up pump | GPIO 13 |
| Nutrient A pump | GPIO 15 |
| Nutrient B pump | GPIO 2 |
| Top-off pump | GPIO 18 |
| Circulation pump | GPIO 19 |
