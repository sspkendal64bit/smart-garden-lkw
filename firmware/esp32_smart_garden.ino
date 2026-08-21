/*
  SMART GARDEN AUTONOM - ESP32
  Pot Lee Kuan Yew - solar/baterai powered, jauh dari rumah

  Sensor:
    - Soil moisture (capacitive)  -> kelembapan tanah
    - DHT11                       -> suhu & kelembapan udara
    - DS18B20 (waterproof probe)  -> suhu tanah
    - Float switch                -> level air reservoir
    - Pembagi tegangan            -> level baterai

  Aktuator:
    - Pompa DC via relay/MOSFET

  Alur kerja tiap siklus bangun:
    1. Baca semua sensor
    2. Konek WiFi + MQTT (timeout singkat, hemat baterai kalau gagal)
    3. Publish data sensor (JSON) ke MQTT
    4. Cek command manual dari Node-RED (retained message)
    5. Putuskan siram atau tidak (otomatis dari threshold ATAU perintah manual)
    6. Publish status setelah siram
    7. Deep sleep sampai siklus berikutnya

  Library yang perlu di-install (Arduino IDE Library Manager):
    - PubSubClient (Nick O'Leary)
    - OneWire (Paul Stoffregen)
    - DallasTemperature (Miles Burton)
    - DHT sensor library (Adafruit) + Adafruit Unified Sensor
    - ArduinoJson (Benoit Blanchon)
*/

#include <WiFi.h>
#include <PubSubClient.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <DHT.h>
#include <ArduinoJson.h>

// ================== KONFIGURASI - SESUAIKAN DENGAN SETUP KAMU ==================

// --- WiFi ---
const char* WIFI_SSID     = "NAMA_WIFI_RUMAH";
const char* WIFI_PASSWORD = "PASSWORD_WIFI";
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000; // kalau gagal konek 15 detik, lewati & tetap siram otomatis offline

// --- MQTT ---
const char* MQTT_BROKER = "192.168.1.100"; // IP broker Mosquitto di rumah
const int   MQTT_PORT   = 1883;
const char* MQTT_USER   = "";  // kosongkan kalau broker tanpa auth
const char* MQTT_PASS   = "";
const char* MQTT_CLIENT_ID = "esp32-pot1";

const char* TOPIC_DATA        = "kebun/pot1/data";       // publish JSON semua sensor
const char* TOPIC_PUMP_CMD    = "kebun/pot1/pump/cmd";   // subscribe: "ON" untuk siram manual (retained)
const char* TOPIC_PUMP_STATUS = "kebun/pot1/pump/status";// publish setelah siram

// --- Pin ---
const int PIN_SOIL_MOISTURE = 34; // ADC input only
const int PIN_DHT           = 4;
const int PIN_DS18B20       = 15;
const int PIN_PUMP_RELAY    = 26;
const int PIN_FLOAT_SWITCH  = 27; // LOW = air cukup, HIGH = air habis (sesuaikan dgn jenis float switch)
const int PIN_BATTERY_ADC   = 35; // ADC input only, lewat pembagi tegangan

#define DHTTYPE DHT11

// --- Kalibrasi soil moisture (WAJIB disesuaikan setelah kalibrasi manual) ---
const int SOIL_RAW_DRY = 3000; // nilai ADC saat sensor di udara / tanah kering banget
const int SOIL_RAW_WET = 1200; // nilai ADC saat sensor dicelup air / tanah basah banget

// --- Kalibrasi baterai (voltage divider, sesuaikan resistor yang dipakai) ---
const float BATTERY_DIVIDER_RATIO = 2.0; // contoh: 2 resistor sama besar -> ratio 2.0
const float ADC_REF_VOLTAGE = 3.3;
const int   ADC_RESOLUTION  = 4095;

// --- Logika penyiraman ---
const int SOIL_MOISTURE_THRESHOLD_PERCENT = 35; // siram kalau di bawah ini (Lee Kuan Yew suka agak kering)
const unsigned long PUMP_DURATION_MS = 8000;    // lama pompa menyala saat siram (kalibrasi sesuai debit)
const unsigned long MQTT_LISTEN_WINDOW_MS = 4000; // waktu tunggu cek command manual sebelum lanjut

// --- Siklus tidur ---
const uint64_t SLEEP_INTERVAL_US = 4ULL * 60ULL * 60ULL * 1000000ULL; // 4 jam, dalam microseconds

// ================== GLOBAL OBJECT ==================

WiFiClient espClient;
PubSubClient mqttClient(espClient);
OneWire oneWire(PIN_DS18B20);
DallasTemperature soilTempSensor(&oneWire);
DHT dht(PIN_DHT, DHTTYPE);

RTC_DATA_ATTR int bootCount = 0;      // bertahan selama deep sleep
RTC_DATA_ATTR unsigned long lastWaterEpoch = 0; // opsional, kalau ada NTP

bool pumpCommandReceived = false;

// ================== SETUP ==================

void setup() {
  Serial.begin(115200);
  delay(200);
  bootCount++;
  Serial.printf("\n=== Bangun ke-%d ===\n", bootCount);

  pinMode(PIN_PUMP_RELAY, OUTPUT);
  digitalWrite(PIN_PUMP_RELAY, LOW); // pastikan pompa mati di awal
  pinMode(PIN_FLOAT_SWITCH, INPUT_PULLUP);

  dht.begin();
  soilTempSensor.begin();

  // 1. Baca semua sensor
  SensorData data = readAllSensors();
  printSensorData(data);

  // 2. Konek WiFi + MQTT
  bool connected = connectWiFi();
  if (connected) {
    connectMQTT();
  }

  // 3. Publish data sensor
  if (mqttClient.connected()) {
    publishSensorData(data);
    // 4. Dengarkan command manual sebentar
    listenForCommand();
  } else {
    Serial.println("Offline - lanjut dengan logika otomatis tanpa command manual");
  }

  // 5. Putuskan & jalankan penyiraman
  bool waterLevelOk = (digitalRead(PIN_FLOAT_SWITCH) == LOW); // sesuaikan logika sensor float kamu
  bool shouldWater = pumpCommandReceived ||
                      (data.soilMoisturePercent < SOIL_MOISTURE_THRESHOLD_PERCENT);

  if (shouldWater && waterLevelOk) {
    runPump();
  } else if (shouldWater && !waterLevelOk) {
    Serial.println("PERINGATAN: perlu siram tapi air di tangki habis!");
    if (mqttClient.connected()) {
      mqttClient.publish(TOPIC_PUMP_STATUS, "LOW_WATER_SKIPPED", true);
    }
  } else {
    Serial.println("Tanah masih cukup lembap, tidak perlu siram.");
  }

  // 6. Tutup koneksi rapi
  if (mqttClient.connected()) mqttClient.disconnect();
  WiFi.disconnect(true);

  // 7. Deep sleep
  Serial.printf("Tidur selama %.1f jam...\n", SLEEP_INTERVAL_US / 3600000000.0);
  esp_sleep_enable_timer_wakeup(SLEEP_INTERVAL_US);
  esp_deep_sleep_start();
}

void loop() {
  // tidak dipakai - semua logika di setup() karena pakai deep sleep
}

// ================== STRUCT DATA ==================

struct SensorData {
  int soilMoistureRaw;
  int soilMoisturePercent;
  float airTemp;
  float airHumidity;
  float soilTemp;
  float batteryVoltage;
  bool waterLevelOk;
};

// ================== BACA SENSOR ==================

SensorData readAllSensors() {
  SensorData d;

  // Soil moisture
  d.soilMoistureRaw = analogRead(PIN_SOIL_MOISTURE);
  d.soilMoisturePercent = constrain(
    map(d.soilMoistureRaw, SOIL_RAW_DRY, SOIL_RAW_WET, 0, 100), 0, 100
  );

  // DHT11 - suhu & kelembapan udara
  d.airTemp = dht.readTemperature();
  d.airHumidity = dht.readHumidity();
  if (isnan(d.airTemp) || isnan(d.airHumidity)) {
    Serial.println("Gagal baca DHT11, cek wiring");
    d.airTemp = -1;
    d.airHumidity = -1;
  }

  // DS18B20 - suhu tanah
  soilTempSensor.requestTemperatures();
  d.soilTemp = soilTempSensor.getTempCByIndex(0);
  if (d.soilTemp == DEVICE_DISCONNECTED_C) {
    Serial.println("Gagal baca DS18B20, cek wiring");
    d.soilTemp = -127;
  }

  // Baterai
  int rawBattery = analogRead(PIN_BATTERY_ADC);
  d.batteryVoltage = (rawBattery / (float)ADC_RESOLUTION) * ADC_REF_VOLTAGE * BATTERY_DIVIDER_RATIO;

  // Level air
  d.waterLevelOk = (digitalRead(PIN_FLOAT_SWITCH) == LOW);

  return d;
}

void printSensorData(const SensorData& d) {
  Serial.printf("Soil moisture : %d%% (raw %d)\n", d.soilMoisturePercent, d.soilMoistureRaw);
  Serial.printf("Suhu udara    : %.1f C\n", d.airTemp);
  Serial.printf("Kelembapan udara: %.1f%%\n", d.airHumidity);
  Serial.printf("Suhu tanah    : %.1f C\n", d.soilTemp);
  Serial.printf("Baterai       : %.2f V\n", d.batteryVoltage);
  Serial.printf("Level air OK  : %s\n", d.waterLevelOk ? "ya" : "tidak (habis)");
}

// ================== WIFI & MQTT ==================

bool connectWiFi() {
  Serial.printf("Konek ke WiFi %s ...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("WiFi konek, IP: %s, RSSI: %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
  }
  Serial.println("WiFi gagal konek (kemungkinan sinyal lemah/di luar jangkauan)");
  return false;
}

void connectMQTT() {
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);

  Serial.print("Konek ke MQTT broker...");
  if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS)) {
    Serial.println(" berhasil");
    mqttClient.subscribe(TOPIC_PUMP_CMD);
  } else {
    Serial.printf(" gagal, rc=%d\n", mqttClient.state());
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String message;
  for (unsigned int i = 0; i < length; i++) message += (char)payload[i];
  Serial.printf("Pesan masuk [%s]: %s\n", topic, message.c_str());

  if (String(topic) == TOPIC_PUMP_CMD && message == "ON") {
    pumpCommandReceived = true;
    // hapus retained message supaya tidak siram berulang tiap bangun
    mqttClient.publish(TOPIC_PUMP_CMD, "", true);
  }
}

void listenForCommand() {
  Serial.println("Dengarkan command manual...");
  unsigned long start = millis();
  while (millis() - start < MQTT_LISTEN_WINDOW_MS) {
    mqttClient.loop();
    delay(50);
  }
}

// ================== PUBLISH DATA ==================

void publishSensorData(const SensorData& d) {
  StaticJsonDocument<256> doc;
  doc["soil_moisture_pct"] = d.soilMoisturePercent;
  doc["air_temp_c"] = d.airTemp;
  doc["air_humidity_pct"] = d.airHumidity;
  doc["soil_temp_c"] = d.soilTemp;
  doc["battery_v"] = d.batteryVoltage;
  doc["water_level_ok"] = d.waterLevelOk;
  doc["boot_count"] = bootCount;

  char buffer[256];
  serializeJson(doc, buffer);

  mqttClient.publish(TOPIC_DATA, buffer);
  Serial.printf("Data terkirim: %s\n", buffer);
}

// ================== POMPA ==================

void runPump() {
  Serial.println("Menyalakan pompa...");
  digitalWrite(PIN_PUMP_RELAY, HIGH);
  delay(PUMP_DURATION_MS);
  digitalWrite(PIN_PUMP_RELAY, LOW);
  Serial.println("Pompa selesai menyiram.");

  if (mqttClient.connected()) {
    mqttClient.publish(TOPIC_PUMP_STATUS, "WATERED", true);
  }
}
