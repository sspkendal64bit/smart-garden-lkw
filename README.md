# Smart Garden Autonom — Pot Lee Kuan Yew

Sistem penyiraman otomatis solar-powered dengan monitoring via MQTT + Node-RED.

## Struktur repo
```
smart-garden-lkw/
├── firmware/
│   └── esp32_smart_garden.ino   # kode utama ESP32 (4 sensor + pompa + deep sleep + MQTT)
├── node-red/
│   └── flow.json                # flow dashboard Node-RED siap import
└── docs/                        # taruh foto wiring/diagram tambahan di sini
```

## 1. Hardware

| Komponen | Fungsi | Pin ESP32 |
|---|---|---|
| Capacitive soil moisture v1.2 | Kelembapan tanah | GPIO34 (ADC) |
| DHT11 | Suhu & kelembapan udara | GPIO4 |
| DS18B20 (waterproof probe) | Suhu tanah | GPIO15 (+ pull-up 4.7kΩ) |
| Float switch | Level air reservoir | GPIO27 |
| Relay/MOSFET + pompa DC | Aktuator siram | GPIO26 |
| Voltage divider ke baterai | Monitor baterai | GPIO35 (ADC) |
| Solar panel + TP4056 + 18650 | Sumber daya | — |

Catatan: GPIO34 dan GPIO35 di ESP32 adalah **input-only ADC**, tidak bisa dipakai untuk output — sudah sesuai dengan fungsinya di atas.

## 2. Sebelum upload kode

Di bagian atas `esp32_smart_garden.ino`, sesuaikan:

1. `WIFI_SSID` / `WIFI_PASSWORD` — WiFi rumah
2. `MQTT_BROKER` — IP komputer/Raspberry Pi yang menjalankan Mosquitto (broker MQTT) dan Node-RED
3. `SOIL_RAW_DRY` / `SOIL_RAW_WET` — **wajib dikalibrasi manual**:
   - Upload kode dulu dengan nilai default, buka Serial Monitor
   - Catat nilai `soilMoistureRaw` saat sensor benar-benar kering (di udara)
   - Catat nilai saat sensor dicelup air
   - Masukkan kedua nilai ke konstanta tersebut
4. `SOIL_MOISTURE_THRESHOLD_PERCENT` — ambang batas siram (default 35%, sesuaikan setelah amati kondisi tanaman)
5. `PUMP_DURATION_MS` — lama pompa menyala, kalibrasi sesuai debit pompa & ukuran pot supaya tidak tergenang
6. `SLEEP_INTERVAL_US` — interval bangun (default 4 jam)

## 3. Library yang perlu di-install (Arduino IDE → Library Manager)

- PubSubClient (Nick O'Leary)
- OneWire (Paul Stoffregen)
- DallasTemperature (Miles Burton)
- DHT sensor library (Adafruit) + Adafruit Unified Sensor
- ArduinoJson (Benoit Blanchon)

## 4. Setup broker MQTT (kalau belum ada)

Kalau belum punya broker MQTT di rumah, cara paling gampang:
```bash
# di Raspberry Pi / PC Linux
sudo apt install mosquitto mosquitto-clients
sudo systemctl enable mosquitto
```
Broker jalan di port default 1883.

## 5. Import flow ke Node-RED

1. Buka Node-RED di browser
2. Menu (kanan atas) → Import → pilih file `node-red/flow.json`
3. Sebelum deploy, buka node **"Broker Rumah"** (mqtt-broker) dan pastikan IP-nya sesuai broker kamu
4. Klik Deploy
5. Buka dashboard di `http://<ip-noderede>:1880/ui` — akan muncul tab "Kebun - Pot 1" berisi gauge kelembapan tanah, suhu udara, kelembapan udara, suhu tanah, baterai, tombol siram manual, dan status terakhir

Node debug **"Alert"** saat ini cuma log ke sidebar Node-RED — ganti dengan node Telegram/WhatsApp kalau mau notifikasi langsung ke HP saat air tangki mau habis.

## 6. Topik MQTT yang dipakai

| Topik | Isi | Arah |
|---|---|---|
| `kebun/pot1/data` | JSON semua sensor | ESP32 → Node-RED |
| `kebun/pot1/pump/cmd` | `"ON"` untuk siram manual (retained) | Node-RED → ESP32 |
| `kebun/pot1/pump/status` | `"WATERED"` / `"LOW_WATER_SKIPPED"` | ESP32 → Node-RED |

## 7. Cara kerja siklus

ESP32 bangun dari deep sleep → baca semua sensor → konek WiFi+MQTT (timeout 15 detik, kalau gagal tetap lanjut offline) → publish data → dengarkan command manual 4 detik → putuskan siram (otomatis dari threshold ATAU perintah manual) → cek level air dulu sebelum pompa nyala → publish status → tidur lagi.

Karena pakai deep sleep, perintah "siram sekarang" dari dashboard baru dieksekusi saat ESP32 bangun berikutnya — bukan instan. Kalau mau lebih responsif, perpendek `SLEEP_INTERVAL_US`, dengan trade-off baterai lebih cepat habis.
