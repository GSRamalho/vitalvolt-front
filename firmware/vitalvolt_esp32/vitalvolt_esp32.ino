/*
 * VitalVolt — firmware de exemplo para o ESP32 da caixa térmica
 *
 * Envia a cada 5 s: temperatura/umidade (SHT31), aceleração e inclinação (MPU-6050),
 * posição (NEO-6M), bateria e estado da tampa. Consulta o servidor a cada cartão RFID (RC522)
 * e só destrava a tampa se o servidor autorizar. Sem internet, guarda as leituras e decide
 * o acesso pela lista de cartões recebida na última sincronização.
 *
 * Bibliotecas (Gerenciador de Bibliotecas da Arduino IDE):
 *   ArduinoJson (v7) · Adafruit SHT31 · Adafruit MPU6050 · TinyGPSPlus · MFRC522
 * Placa: "ESP32 Dev Module" (pacote esp32 da Espressif)
 *
 * Ligações (ajuste se a sua placa for diferente):
 *   I2C  SDA 21 · SCL 22        -> SHT31 (0x44) e MPU-6050 (0x68)
 *   GPS  RX2 16 · TX2 17        -> TX e RX do NEO-6M (9600 baud)
 *   RC522 SS 5 · RST 27 · SCK 18 · MISO 19 · MOSI 23
 *   Reed switch da tampa        -> GPIO 4 (com pull-up interno; fechado = LOW)
 *   Trava solenoide (via relé/MOSFET) -> GPIO 26 (HIGH = destrava)
 *   Bateria (divisor 100k/100k) -> GPIO 34
 *
 * Este exemplo usa Wi-Fi. Em trânsito, troque por um modem LTE (ex.: SIM7080G com TinyGSM).
 * Em produção, use HTTPS (WiFiClientSecure) e não deixe a chave no código-fonte público.
 */
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <SPI.h>
#include <time.h>
#include <Adafruit_SHT31.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <TinyGPSPlus.h>
#include <MFRC522.h>

/* ---------- configure aqui ---------- */
const char* WIFI_SSID   = "SUA_REDE";
const char* WIFI_PASS   = "SUA_SENHA";
const char* SERVER      = "http://192.168.0.10:3000";   // IP do computador rodando o servidor
const char* DEVICE_KEY  = "vv07-chave-de-teste";         // igual ao DEVICE_KEY do .env
const char* FIRMWARE    = "1.4.2";

/* ---------- pinos ---------- */
const int PIN_REED = 4, PIN_LOCK = 26, PIN_BATT = 34;
const int PIN_RC522_SS = 5, PIN_RC522_RST = 27;
const int PIN_GPS_RX = 16, PIN_GPS_TX = 17;

Adafruit_SHT31 sht;
Adafruit_MPU6050 mpu;
TinyGPSPlus gps;
MFRC522 rfid(PIN_RC522_SS, PIN_RC522_RST);

/* ---------- estado ---------- */
uint32_t sendIntervalMs = 5000, lastSend = 0, lastConfig = 0, lastMpu = 0, unlockUntil = 0, unlockMs = 5000;
float accPeak = 0, ax = 0, ay = 0, az = 1, tilt = 0;
bool lidOpen = false, mpuOk = false, shtOk = false;
uint32_t reedChangedAt = 0;
uint64_t configVersion = 0;
String authorizedUids[64]; int authorizedCount = 0;

// Leituras guardadas sem internet (enviadas depois em lote)
struct Reading { uint64_t ts; float temp, hum, lat, lng, speed, accPeak, tilt, battV; bool lidOpen; };
const int BUF_MAX = 180;   // 15 min a cada 5 s
Reading buf[BUF_MAX]; int bufCount = 0;

/* ---------- utilidades ---------- */
uint64_t epochMs() {
  time_t now; time(&now);
  return now > 1700000000 ? (uint64_t)now * 1000ULL : 0;   // 0 = sem hora válida; o servidor usa a dele
}
float batteryVolts() { return analogReadMilliVolts(PIN_BATT) * 2.0f / 1000.0f; }

String uidToString(const MFRC522::Uid& u) {
  String s;
  for (byte i = 0; i < u.size; i++) { if (i) s += ':'; if (u.uidByte[i] < 0x10) s += '0'; s += String(u.uidByte[i], HEX); }
  s.toUpperCase();
  return s;
}

int httpJson(const char* method, const String& path, const String& body, JsonDocument* out) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  HTTPClient http;
  http.setTimeout(4000);
  http.begin(String(SERVER) + path);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Key", DEVICE_KEY);
  int code = strcmp(method, "GET") == 0 ? http.GET() : http.POST(body);
  if (code > 0 && out) deserializeJson(*out, http.getString());
  http.end();
  return code;
}

/* ---------- configuração vinda do servidor ---------- */
void fetchConfig() {
  JsonDocument doc;
  if (httpJson("GET", "/api/device/config", "", &doc) != 200) return;
  sendIntervalMs = (doc["sendIntervalS"] | 5) * 1000UL;
  unlockMs = doc["unlockMs"] | 5000;
  configVersion = doc["configVersion"] | 0ULL;
  authorizedCount = 0;
  for (JsonVariant v : doc["authorizedUids"].as<JsonArray>()) if (authorizedCount < 64) authorizedUids[authorizedCount++] = v.as<String>();
  Serial.printf("Config: faixa %.1f a %.1f °C, %d cartões\n", (float)(doc["tempMin"] | 2.0), (float)(doc["tempMax"] | 8.0), authorizedCount);
  lastConfig = millis();
}

/* ---------- trava ---------- */
void unlock(uint32_t ms) { digitalWrite(PIN_LOCK, HIGH); unlockUntil = millis() + ms; }
void lockIfDue() { if (unlockUntil && millis() > unlockUntil) { digitalWrite(PIN_LOCK, LOW); unlockUntil = 0; } }

void handleCard(const String& uid) {
  JsonDocument res; JsonDocument req; req["uid"] = uid;
  String body; serializeJson(req, body);
  int code = httpJson("POST", "/api/device/rfid", body, &res);
  if (code == 200) {
    if (res["allowed"] | false) { Serial.printf("Cartão %s liberado (%s)\n", uid.c_str(), (const char*)(res["name"] | "")); unlock(res["unlockMs"] | unlockMs); }
    else Serial.printf("Cartão %s recusado: %s\n", uid.c_str(), (const char*)(res["reason"] | ""));
    return;
  }
  // Sem servidor: decide pela lista da última sincronização
  for (int i = 0; i < authorizedCount; i++) if (authorizedUids[i] == uid) { Serial.println("Sem conexão: liberado pela lista local"); unlock(unlockMs); return; }
  Serial.println("Sem conexão: cartão fora da lista local");
}

void postLid(bool open) {
  JsonDocument req; req["state"] = open ? "open" : "closed";
  String body; serializeJson(req, body);
  httpJson("POST", "/api/device/lid", body, nullptr);
}

/* ---------- telemetria ---------- */
void fillReading(JsonObject o, const Reading& r) {
  if (r.ts) o["ts"] = r.ts;
  if (!isnan(r.temp)) o["temp"] = r.temp;
  if (!isnan(r.hum)) o["hum"] = r.hum;
  if (!isnan(r.lat)) { o["lat"] = r.lat; o["lng"] = r.lng; o["speed"] = r.speed; }
  o["accPeak"] = r.accPeak; o["tilt"] = r.tilt; o["battV"] = r.battV; o["lidOpen"] = r.lidOpen;
}

void sendTelemetry() {
  Reading r;
  r.ts = epochMs();
  r.temp = shtOk ? sht.readTemperature() : NAN;
  r.hum = shtOk ? sht.readHumidity() : NAN;
  bool fix = gps.location.isValid() && gps.location.age() < 10000;
  r.lat = fix ? gps.location.lat() : NAN;
  r.lng = fix ? gps.location.lng() : NAN;
  r.speed = gps.speed.isValid() ? gps.speed.kmph() : 0;
  r.accPeak = mpuOk ? accPeak : NAN;
  r.tilt = tilt; r.battV = batteryVolts(); r.lidOpen = lidOpen;
  accPeak = 0;

  JsonDocument doc;
  JsonObject o = doc.to<JsonObject>();
  fillReading(o, r);
  o["ax"] = ax; o["ay"] = ay; o["az"] = az;
  o["locked"] = unlockUntil == 0;
  o["rssi"] = WiFi.RSSI();
  o["sats"] = gps.satellites.isValid() ? gps.satellites.value() : 0;
  if (gps.hdop.isValid()) o["hdop"] = gps.hdop.hdop();
  if (gps.altitude.isValid()) o["alt"] = gps.altitude.meters();
  o["firmware"] = FIRMWARE; o["network"] = "Wi-Fi";
  String body; serializeJson(doc, body);

  JsonDocument res;
  int code = httpJson("POST", "/api/device/telemetry", body, &res);
  if (code == 200) {
    uint64_t v = res["configVersion"] | 0ULL;
    if (v && v != configVersion) fetchConfig();
    flushBuffer();
  } else if (r.ts) {
    // Sem conexão: guarda para enviar depois (só se tiver hora válida)
    if (bufCount == BUF_MAX) { memmove(buf, buf + 1, sizeof(Reading) * (BUF_MAX - 1)); bufCount--; }
    buf[bufCount++] = r;
    Serial.printf("Sem conexão, leitura guardada (%d)\n", bufCount);
  }
}

void flushBuffer() {
  if (!bufCount) return;
  JsonDocument doc;
  JsonArray arr = doc["readings"].to<JsonArray>();
  for (int i = 0; i < bufCount; i++) fillReading(arr.add<JsonObject>(), buf[i]);
  String body; serializeJson(doc, body);
  if (httpJson("POST", "/api/device/telemetry/batch", body, nullptr) == 200) { Serial.printf("%d leituras guardadas enviadas\n", bufCount); bufCount = 0; }
}

/* ---------- setup / loop ---------- */
void setup() {
  Serial.begin(115200);
  pinMode(PIN_REED, INPUT_PULLUP);
  pinMode(PIN_LOCK, OUTPUT); digitalWrite(PIN_LOCK, LOW);
  lidOpen = digitalRead(PIN_REED) == HIGH;

  Wire.begin(21, 22);
  shtOk = sht.begin(0x44);
  mpuOk = mpu.begin();
  if (mpuOk) mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
  Serial2.begin(9600, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
  SPI.begin();
  rfid.PCD_Init();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(250);
  configTime(-3 * 3600, 0, "pool.ntp.org", "a.st1.ntp.br");
  Serial.printf("SHT31 %s · MPU-6050 %s · Wi-Fi %s\n", shtOk ? "ok" : "falhou", mpuOk ? "ok" : "falhou", WiFi.status() == WL_CONNECTED ? "ok" : "sem conexão");
  fetchConfig();
}

void loop() {
  while (Serial2.available()) gps.encode(Serial2.read());

  // Acelerômetro a 50 Hz: guarda o maior pico entre um envio e outro
  if (mpuOk && millis() - lastMpu >= 20) {
    lastMpu = millis();
    sensors_event_t a, g, t;
    mpu.getEvent(&a, &g, &t);
    ax = a.acceleration.x / 9.80665f; ay = a.acceleration.y / 9.80665f; az = a.acceleration.z / 9.80665f;
    float mag = sqrtf(ax * ax + ay * ay + az * az);
    if (mag > accPeak) accPeak = mag;
    if (mag > 0.2f) tilt = acosf(constrain(az / mag, -1.0f, 1.0f)) * 57.2958f;
  }

  // Cartão RFID
  if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
    handleCard(uidToString(rfid.uid));
    rfid.PICC_HaltA();
  }

  // Tampa (com 50 ms de debounce)
  bool open = digitalRead(PIN_REED) == HIGH;
  if (open != lidOpen && millis() - reedChangedAt > 50) { lidOpen = open; reedChangedAt = millis(); postLid(open); }

  lockIfDue();

  if (millis() - lastSend >= sendIntervalMs) { lastSend = millis(); sendTelemetry(); }
  if (millis() - lastConfig >= 60000) fetchConfig();
  if (WiFi.status() != WL_CONNECTED && millis() % 10000 < 20) WiFi.reconnect();
}
