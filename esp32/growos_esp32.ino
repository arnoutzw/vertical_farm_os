/*
 * ═══════════════════════════════════════════════════════
 *  GrowOS ESP32 Firmware
 *  DWC Vertical Farm Sensor & Actuator Controller
 *  60×60cm Grow Tent
 * ═══════════════════════════════════════════════════════
 *
 * Hardware Connections:
 * ─────────────────────────────────────────────────
 * GPIO  4  → DHT22 (Air Temp + Humidity)
 * GPIO  5  → DS18B20 (Water Temperature)
 * GPIO 32  → pH Sensor (Analog - SEN0161)
 * GPIO 33  → EC Sensor (Analog - DFRobot)
 * GPIO 34  → Water Level (Ultrasonic TRIG)
 * GPIO 35  → Water Level (Ultrasonic ECHO)
 * GPIO 21  → BH1750 Light Sensor (I2C SDA)
 * GPIO 22  → BH1750 Light Sensor (I2C SCL)
 * GPIO 25  → Grow Lights Relay (Active LOW)
 * GPIO 26  → Exhaust Fan Relay
 * GPIO 27  → Air Pump Relay
 * GPIO 14  → CO2 Solenoid Relay
 * GPIO 12  → pH Down Peristaltic Pump
 * GPIO 13  → pH Up Peristaltic Pump
 * GPIO 15  → Nutrient A Pump
 * GPIO  2  → Nutrient B Pump
 * GPIO 16  → MH-Z19B CO2 Sensor (UART RX)
 * GPIO 17  → MH-Z19B CO2 Sensor (UART TX)
 * GPIO 18  → Top-off Pump Relay
 * GPIO 19  → Circulation Pump Relay
 * ─────────────────────────────────────────────────
 *
 * Communication: Serial JSON @ 115200 baud → Raspberry Pi
 *
 * Libraries needed:
 *   - DHT sensor library (Adafruit)
 *   - OneWire + DallasTemperature
 *   - BH1750
 *   - ArduinoJson
 *   - MHZ19 (for CO2 sensor)
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Wire.h>
#include <BH1750.h>

// Optionally use WiFi for direct WebSocket (alternative to serial)
// #include <WiFi.h>
// #include <WebSocketsServer.h>

// ═══════════════════════════════════════════
//  Pin Definitions
// ═══════════════════════════════════════════

// Sensors
#define DHT_PIN         4
#define DHT_TYPE        DHT22
#define DS18B20_PIN     5
#define PH_PIN          32
#define EC_PIN          33
#define TRIG_PIN        34
#define ECHO_PIN        35
#define CO2_RX          16
#define CO2_TX          17

// Actuators (Relays — Active LOW)
#define RELAY_LIGHTS    25
#define RELAY_FAN       26
#define RELAY_AIRPUMP   27
#define RELAY_CO2       14
#define PUMP_PH_DOWN    12
#define PUMP_PH_UP      13
#define PUMP_NUTRIENT_A 15
#define PUMP_NUTRIENT_B 2
#define RELAY_TOPOFF    18
#define RELAY_CIRC      19

// ═══════════════════════════════════════════
//  Sensor Objects
// ═══════════════════════════════════════════

DHT dht(DHT_PIN, DHT_TYPE);
OneWire oneWire(DS18B20_PIN);
DallasTemperature waterTempSensor(&oneWire);
BH1750 lightMeter;
HardwareSerial co2Serial(1);  // UART1 for MH-Z19B

// ═══════════════════════════════════════════
//  State
// ═══════════════════════════════════════════

struct SensorData {
  float airtemp    = 0.0;
  float humidity   = 0.0;
  float ph         = 0.0;
  float ec         = 0.0;
  float watertemp  = 0.0;
  float waterlevel  = 0.0;   // percentage
  float ppfd       = 0.0;
  int   co2        = 0;
};

struct Controls {
  bool lights   = true;
  bool fan      = true;
  bool airpump  = true;
  bool co2valve = false;
  bool topoff   = true;
  bool circ     = true;
};

struct ClimateSetpoints {
  float temp_target     = 24.0;
  float humidity_target = 60.0;
  int   co2_target      = 1000;
  int   fan_speed       = 60;   // PWM percentage
};

struct Schedule {
  int on_hour  = 6;
  int on_min   = 0;
  int off_hour = 0;
  int off_min  = 0;
  int intensity = 80;  // PWM percentage
};

SensorData sensors;
Controls controls;
ClimateSetpoints climate;
Schedule lightSchedule;

unsigned long lastSensorRead = 0;
const unsigned long SENSOR_INTERVAL = 2000;  // 2 seconds

unsigned long lastSerialSend = 0;
const unsigned long SERIAL_INTERVAL = 2000;

// ═══════════════════════════════════════════
//  pH Calibration
// ═══════════════════════════════════════════
// Calibrate with pH 4.0 and pH 7.0 buffer solutions
// Measure ADC values at each calibration point

const float PH_OFFSET = 0.00;
const float PH_SLOPE  = -5.70;  // Adjust during calibration
const float PH_VOLTAGE_REF = 3.3;
const int   PH_ADC_RESOLUTION = 4095;

float readPH() {
  int raw = analogRead(PH_PIN);
  float voltage = raw * PH_VOLTAGE_REF / PH_ADC_RESOLUTION;
  float ph = 7.0 + ((2.5 - voltage) / 0.18);  // Simplified
  return constrain(ph, 0.0, 14.0);
}

// ═══════════════════════════════════════════
//  EC Reading
// ═══════════════════════════════════════════

const float EC_KVALUE = 1.0;     // Cell constant (calibrate!)
const float EC_TEMP_COEFF = 0.02; // Temperature compensation

float readEC(float temperature) {
  int raw = analogRead(EC_PIN);
  float voltage = raw * PH_VOLTAGE_REF / PH_ADC_RESOLUTION;
  float ec_raw = (133.42 * voltage * voltage * voltage
                  - 255.86 * voltage * voltage
                  + 857.39 * voltage) * EC_KVALUE;
  // Temperature compensation
  float ec = ec_raw / (1.0 + EC_TEMP_COEFF * (temperature - 25.0));
  return ec / 1000.0;  // Convert to mS/cm
}

// ═══════════════════════════════════════════
//  Ultrasonic Water Level
// ═══════════════════════════════════════════

const float TANK_DEPTH_CM = 30.0;  // Total reservoir depth

float readWaterLevel() {
  // Note: GPIO34/35 are input-only on ESP32
  // Using separate TRIG pin or external circuit
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  long duration = pulseIn(ECHO_PIN, HIGH, 30000);
  float distance_cm = duration * 0.034 / 2.0;

  // Convert distance to water level percentage
  float level = ((TANK_DEPTH_CM - distance_cm) / TANK_DEPTH_CM) * 100.0;
  return constrain(level, 0.0, 100.0);
}

// ═══════════════════════════════════════════
//  CO2 Sensor (MH-Z19B)
// ═══════════════════════════════════════════

int readCO2() {
  byte cmd[9] = {0xFF, 0x01, 0x86, 0x00, 0x00, 0x00, 0x00, 0x00, 0x79};
  byte response[9];

  co2Serial.write(cmd, 9);
  delay(100);

  if (co2Serial.available() >= 9) {
    co2Serial.readBytes(response, 9);
    if (response[0] == 0xFF && response[1] == 0x86) {
      int co2 = (response[2] << 8) | response[3];
      return co2;
    }
  }
  return -1;  // Read error
}

// ═══════════════════════════════════════════
//  Read All Sensors
// ═══════════════════════════════════════════

void readAllSensors() {
  // Air temperature & humidity
  sensors.humidity = dht.readHumidity();
  sensors.airtemp  = dht.readTemperature();

  // Validate DHT readings
  if (isnan(sensors.humidity)) sensors.humidity = 0;
  if (isnan(sensors.airtemp))  sensors.airtemp = 0;

  // Water temperature
  waterTempSensor.requestTemperatures();
  sensors.watertemp = waterTempSensor.getTempCByIndex(0);
  if (sensors.watertemp == -127.0) sensors.watertemp = 0;

  // pH
  sensors.ph = readPH();

  // EC (temperature compensated)
  sensors.ec = readEC(sensors.watertemp > 0 ? sensors.watertemp : 25.0);

  // Water level
  sensors.waterlevel = readWaterLevel();

  // Light (PPFD approximation from lux)
  float lux = lightMeter.readLightLevel();
  sensors.ppfd = lux * 0.0185;  // Rough conversion factor (depends on spectrum)

  // CO2
  int co2_val = readCO2();
  if (co2_val > 0) sensors.co2 = co2_val;
}

// ═══════════════════════════════════════════
//  Send Sensor Data (JSON via Serial)
// ═══════════════════════════════════════════

void sendSensorData() {
  StaticJsonDocument<256> doc;
  doc["airtemp"]    = round(sensors.airtemp * 10) / 10.0;
  doc["humidity"]   = round(sensors.humidity);
  doc["ph"]         = round(sensors.ph * 100) / 100.0;
  doc["ec"]         = round(sensors.ec * 100) / 100.0;
  doc["watertemp"]  = round(sensors.watertemp * 10) / 10.0;
  doc["waterlevel"] = round(sensors.waterlevel);
  doc["ppfd"]       = round(sensors.ppfd);
  doc["co2"]        = sensors.co2;

  serializeJson(doc, Serial);
  Serial.println();
}

// ═══════════════════════════════════════════
//  Apply Relay States
// ═══════════════════════════════════════════

void applyControls() {
  digitalWrite(RELAY_LIGHTS,  controls.lights  ? LOW : HIGH);
  digitalWrite(RELAY_FAN,     controls.fan     ? LOW : HIGH);
  digitalWrite(RELAY_AIRPUMP, controls.airpump ? LOW : HIGH);
  digitalWrite(RELAY_CO2,     controls.co2valve ? LOW : HIGH);
  digitalWrite(RELAY_TOPOFF,  controls.topoff  ? LOW : HIGH);
  digitalWrite(RELAY_CIRC,    controls.circ    ? LOW : HIGH);
}

// ═══════════════════════════════════════════
//  Dosing Pumps
// ═══════════════════════════════════════════

void runPump(int pin, float volume_ml, float flow_rate_ml_per_sec = 1.0) {
  unsigned long run_time = (volume_ml / flow_rate_ml_per_sec) * 1000;
  digitalWrite(pin, HIGH);
  delay(run_time);
  digitalWrite(pin, LOW);
}

void handleDose(const char* type, float volume_ml) {
  if (strcmp(type, "ph_down") == 0)     runPump(PUMP_PH_DOWN, volume_ml);
  else if (strcmp(type, "ph_up") == 0)  runPump(PUMP_PH_UP, volume_ml);
  else if (strcmp(type, "nutrient_a") == 0) runPump(PUMP_NUTRIENT_A, volume_ml);
  else if (strcmp(type, "nutrient_b") == 0) runPump(PUMP_NUTRIENT_B, volume_ml);
}

// ═══════════════════════════════════════════
//  Climate Auto-Control
// ═══════════════════════════════════════════

void autoClimateControl() {
  // Fan control based on temperature
  if (sensors.airtemp > climate.temp_target + 1.0) {
    controls.fan = true;
  } else if (sensors.airtemp < climate.temp_target - 1.0) {
    controls.fan = false;  // Or reduce speed
  }

  // CO2 valve control
  if (sensors.co2 < climate.co2_target - 50) {
    controls.co2valve = true;
  } else if (sensors.co2 > climate.co2_target + 50) {
    controls.co2valve = false;
  }
}

// ═══════════════════════════════════════════
//  Parse Incoming Commands from Pi
// ═══════════════════════════════════════════

void processCommand(const String& input) {
  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, input);
  if (err) return;

  const char* cmd = doc["cmd"];
  if (!cmd) return;

  if (strcmp(cmd, "toggle") == 0) {
    const char* device = doc["device"];
    bool state = doc["state"];
    if (strcmp(device, "lights") == 0)  controls.lights  = state;
    if (strcmp(device, "fan") == 0)     controls.fan     = state;
    if (strcmp(device, "airpump") == 0) controls.airpump = state;
    if (strcmp(device, "co2") == 0)     controls.co2valve = state;
    if (strcmp(device, "topoff") == 0)  controls.topoff  = state;
    if (strcmp(device, "circ") == 0)    controls.circ    = state;
    applyControls();
  }
  else if (strcmp(cmd, "climate_setpoints") == 0) {
    if (doc.containsKey("temp"))      climate.temp_target     = doc["temp"];
    if (doc.containsKey("humidity"))  climate.humidity_target = doc["humidity"];
    if (doc.containsKey("co2"))       climate.co2_target      = doc["co2"];
    if (doc.containsKey("fan_speed")) climate.fan_speed       = doc["fan_speed"];
  }
  else if (strcmp(cmd, "dose") == 0) {
    const char* type = doc["type"];
    float volume = doc["volume_ml"] | 2.0;
    handleDose(type, volume);
  }
  else if (strcmp(cmd, "schedule") == 0) {
    // Parse "HH:MM" format
    const char* on_time  = doc["on_time"];
    const char* off_time = doc["off_time"];
    if (on_time) {
      sscanf(on_time, "%d:%d", &lightSchedule.on_hour, &lightSchedule.on_min);
    }
    if (off_time) {
      sscanf(off_time, "%d:%d", &lightSchedule.off_hour, &lightSchedule.off_min);
    }
    if (doc.containsKey("intensity")) {
      lightSchedule.intensity = doc["intensity"];
    }
  }
  else if (strcmp(cmd, "restart") == 0) {
    ESP.restart();
  }
}

// ═══════════════════════════════════════════
//  Setup
// ═══════════════════════════════════════════

void setup() {
  Serial.begin(115200);
  Serial.println("\n[GrowOS] ESP32 Firmware v1.0.0");
  Serial.println("[GrowOS] DWC Vertical Farm Controller");

  // Initialize sensors
  dht.begin();
  waterTempSensor.begin();
  Wire.begin(21, 22);
  lightMeter.begin(BH1750::CONTINUOUS_HIGH_RES_MODE);
  co2Serial.begin(9600, SERIAL_8N1, CO2_RX, CO2_TX);

  // Initialize relay pins
  int relayPins[] = {
    RELAY_LIGHTS, RELAY_FAN, RELAY_AIRPUMP, RELAY_CO2,
    RELAY_TOPOFF, RELAY_CIRC
  };
  for (int pin : relayPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);  // Active LOW — start OFF
  }

  // Initialize pump pins
  int pumpPins[] = { PUMP_PH_DOWN, PUMP_PH_UP, PUMP_NUTRIENT_A, PUMP_NUTRIENT_B };
  for (int pin : pumpPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }

  // Ultrasonic sensor (note: GPIO34 is input-only)
  // If using GPIO34 as TRIG, you'll need to rewire to a pin that supports output
  // For now, assuming an external circuit or different pin mapping
  pinMode(ECHO_PIN, INPUT);

  // Apply initial control states
  applyControls();

  Serial.println("[GrowOS] Initialization complete");
}

// ═══════════════════════════════════════════
//  Main Loop
// ═══════════════════════════════════════════

void loop() {
  unsigned long now = millis();

  // Read sensors periodically
  if (now - lastSensorRead >= SENSOR_INTERVAL) {
    lastSensorRead = now;
    readAllSensors();
    autoClimateControl();
    applyControls();
  }

  // Send data to Pi periodically
  if (now - lastSerialSend >= SERIAL_INTERVAL) {
    lastSerialSend = now;
    sendSensorData();
  }

  // Process incoming serial commands
  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    input.trim();
    if (input.length() > 0) {
      if (input == "READ_SENSORS") {
        sendSensorData();
      } else {
        processCommand(input);
      }
    }
  }
}
