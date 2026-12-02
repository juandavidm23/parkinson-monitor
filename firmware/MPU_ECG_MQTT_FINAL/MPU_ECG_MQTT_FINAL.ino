// ============================================================
//  Sistema de monitoreo Parkinson — ESP32
//  Sensores: MPU6500 (IMU, via Wire) + AD8232 (ECG/músculo)
//  Protocolo: MQTT sobre WiFi
// ============================================================

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <time.h>

// ===== CONFIGURACION =========================================
#define SSID        "TU_RED_WIFI"
#define PASS        "TU_CLAVE_WIFI"
#define MQTT_HOST   "192.168.0.100"
#define MQTT_PORT   1883

#define DEVICE_ID   "esp32_01"
#define PATIENT_ID  "patient_01"

#define PIN_ECG     34   // AD8232 señal analógica

// Frecuencias de muestreo:
//   ECG + IMU: 50 Hz — suficiente para temblor 3-7 Hz (Nyquist = 25 Hz)
//   MQTT: 50 Hz (mismo loop, cada 20 ms)
#define SAMPLE_INTERVAL_MS  20   // 50 Hz

// Escalas MPU6500
#define ACCEL_SCALE  16384.0f   // LSB/g  para rango ±2g
#define GYRO_SCALE     131.0f   // LSB/(°/s) para rango ±250°/s

// NTP
#define NTP_SERVER   "pool.ntp.org"
#define UTC_OFFSET   (-5 * 3600)   // Colombia UTC-5

// ===== MPU6500 ===============================================
#define MPU_ADDR        0x68
#define MUESTRAS_CALIB  500

static float gx_off = 0, gy_off = 0, gz_off = 0;
static float roll = 0.0f, pitch = 0.0f;
static const float ALPHA = 0.96f;
static unsigned long lastFilterUs = 0;

static float imu_ax = 0, imu_ay = 0, imu_az = 0;
static float imu_gx = 0, imu_gy = 0, imu_gz = 0;
static float imu_accel_ms2 = 0;
static float imu_gyro_degs = 0;

// ===== BUFFER CIRCULAR PARA ECG ==============================
// 50 muestras a 50 Hz = ventana de 1 segundo para RMS-AC
#define ECG_BUF_SIZE  50
static int     ecg_buf[ECG_BUF_SIZE];
static uint8_t ecg_idx = 0;

static float ecg_last_mv  = 0.0f;
static float ecg_rms_mv   = 0.0f;

// ===== ESTADO TEMBLOR ========================================
static const char* estado_actual = "REPOSO";

// ===== CONTROL DE TIEMPO =====================================
static unsigned long lastSampleMs = 0;

// ===== SESION ================================================
static char session_id[32];
static char topic_data[64];

// ===== OBJETOS ===============================================
WiFiClient   espClient;
PubSubClient mqtt(espClient);


// ─────────────────────────────────────────────────────────────
// MPU6500 — lectura directa por Wire (sin librería)
// ─────────────────────────────────────────────────────────────
static void mpu_escribir_reg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg); Wire.write(val);
  Wire.endTransmission();
}

static void mpu_leer_raw(float &ax, float &ay, float &az,
                          float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)14);
  ax = (int16_t)(Wire.read()<<8|Wire.read()) / ACCEL_SCALE;
  ay = (int16_t)(Wire.read()<<8|Wire.read()) / ACCEL_SCALE;
  az = (int16_t)(Wire.read()<<8|Wire.read()) / ACCEL_SCALE;
  Wire.read(); Wire.read();  // temperatura, ignorar
  gx = (int16_t)(Wire.read()<<8|Wire.read()) / GYRO_SCALE;
  gy = (int16_t)(Wire.read()<<8|Wire.read()) / GYRO_SCALE;
  gz = (int16_t)(Wire.read()<<8|Wire.read()) / GYRO_SCALE;
}

static void mpu_calibrar() {
  Serial.println("[CALIB] Mantener QUIETO 5 segundos...");
  float sx=0, sy=0, sz=0;
  float ax, ay, az, gx, gy, gz;
  for (int i=0; i<MUESTRAS_CALIB; i++) {
    mpu_leer_raw(ax, ay, az, gx, gy, gz);
    sx+=gx; sy+=gy; sz+=gz;
    delay(10);
  }
  gx_off = sx/MUESTRAS_CALIB;
  gy_off = sy/MUESTRAS_CALIB;
  gz_off = sz/MUESTRAS_CALIB;
  Serial.printf("[CALIB] Offsets — Gx:%.2f  Gy:%.2f  Gz:%.2f\n", gx_off, gy_off, gz_off);
  Serial.println("[CALIB] Listo.");
}

static void read_imu() {
  mpu_leer_raw(imu_ax, imu_ay, imu_az, imu_gx, imu_gy, imu_gz);
  imu_gx -= gx_off; imu_gy -= gy_off; imu_gz -= gz_off;

  float mag_g = sqrtf(imu_ax*imu_ax + imu_ay*imu_ay + imu_az*imu_az);
  imu_accel_ms2 = mag_g * 9.81f;
  imu_gyro_degs = sqrtf(imu_gx*imu_gx + imu_gy*imu_gy + imu_gz*imu_gz);

  // Filtro complementario para roll y pitch
  unsigned long now_us = micros();
  float dt = (now_us - lastFilterUs) / 1e6f;
  lastFilterUs = now_us;
  if (dt > 0.0f && dt < 0.5f) {
    float ra = atan2f(imu_ay, imu_az) * 180.0f / PI;
    float pa = atan2f(-imu_ax, sqrtf(imu_ay*imu_ay + imu_az*imu_az)) * 180.0f / PI;
    roll  = ALPHA*(roll  + imu_gx*dt) + (1.0f-ALPHA)*ra;
    pitch = ALPHA*(pitch + imu_gy*dt) + (1.0f-ALPHA)*pa;
  }
}

// ─────────────────────────────────────────────────────────────
// ECG — muestreo y cálculo de RMS-AC en mV
// ─────────────────────────────────────────────────────────────
static void sample_ecg() {
  int raw = analogRead(PIN_ECG);
  ecg_buf[ecg_idx] = raw;
  ecg_idx = (ecg_idx + 1) % ECG_BUF_SIZE;
  ecg_last_mv = raw * (3300.0f / 4095.0f);
}

static void compute_ecg_rms() {
  long suma = 0;
  for (int i = 0; i < ECG_BUF_SIZE; i++) suma += ecg_buf[i];
  int media = (int)(suma / ECG_BUF_SIZE);
  long sumCuad = 0;
  for (int i = 0; i < ECG_BUF_SIZE; i++) {
    long diff = ecg_buf[i] - media;
    sumCuad += diff * diff;
  }
  float rms_raw = sqrtf((float)sumCuad / ECG_BUF_SIZE);
  ecg_rms_mv = rms_raw * (3300.0f / 4095.0f);
}

// ─────────────────────────────────────────────────────────────
// Detección de estado
// ─────────────────────────────────────────────────────────────
static void detectar_estado() {
  float desv_accel = fabsf(imu_accel_ms2 - 9.81f);
  
  bool hay_movimiento = (desv_accel > 0.5f) || (imu_gyro_degs > 8.0f);
  bool hay_actividad_muscular = (ecg_rms_mv > 30.0f);   // mucho más realista
  
  if (hay_movimiento && hay_actividad_muscular) {
    estado_actual = "TEMBLOR";
  } else {
    estado_actual = "REPOSO";
  }
}

// ─────────────────────────────────────────────────────────────
// WiFi
// ─────────────────────────────────────────────────────────────
static void setup_wifi() {
  Serial.printf("[WiFi] Conectando a %s...\n", SSID);
  WiFi.begin(SSID, PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500); Serial.print(".");
  }
  if (WiFi.isConnected()) {
    Serial.printf("\n[WiFi] OK — IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WiFi] Timeout — continua sin red");
  }
}

// ─────────────────────────────────────────────────────────────
// MQTT
// ─────────────────────────────────────────────────────────────
static void try_reconnect_mqtt() {
  static unsigned long lastAttempt = 0;
  if (millis() - lastAttempt < 5000) return;
  lastAttempt = millis();
  char clientId[32];
  snprintf(clientId, sizeof(clientId), "ESP32-%08X", (uint32_t)(ESP.getEfuseMac()));
  if (mqtt.connect(clientId)) {
    Serial.println("[MQTT] Conectado");
  } else {
    Serial.printf("[MQTT] Fallo rc=%d — reintento en 5s\n", mqtt.state());
  }
}

// ─────────────────────────────────────────────────────────────
// Publicar JSON con todos los datos
// ─────────────────────────────────────────────────────────────
static void publish_data(unsigned long now_ms) {
  compute_ecg_rms();
  detectar_estado();

  time_t epoch = time(nullptr);
  unsigned long ts = (epoch > 1700000000UL)
                     ? (unsigned long)epoch * 1000UL + (now_ms % 1000UL)
                     : now_ms;

  char payload[700];
  int len = snprintf(payload, sizeof(payload),
    "{"
      "\"device_id\":\"%s\","
      "\"patient_id\":\"%s\","
      "\"session_id\":\"%s\","
      "\"ts\":%lu,"
      "\"estado\":\"%s\","
      "\"ecg\":{\"mv\":%.1f,\"rms_mv\":%.1f},"
      "\"accel\":{\"x\":%.4f,\"y\":%.4f,\"z\":%.4f,\"ms2\":%.2f},"
      "\"gyro\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"degs\":%.1f},"
      "\"orientation\":{\"roll\":%.2f,\"pitch\":%.2f}"
    "}",
    DEVICE_ID, PATIENT_ID, session_id,
    ts,
    estado_actual,
    ecg_last_mv, ecg_rms_mv,
    imu_ax, imu_ay, imu_az, imu_accel_ms2,
    imu_gx, imu_gy, imu_gz, imu_gyro_degs,
    roll, pitch
  );

  if (len >= (int)sizeof(payload)) {
    Serial.println("[JSON] ADVERTENCIA: payload truncado");
    return;
  }

  if (mqtt.connected()) {
    if (!mqtt.publish(topic_data, payload)) {
      Serial.println("[MQTT] Publish fallo");
    }
  }

  // Debug local
  Serial.printf("%.2f m/s2 | %.1f deg/s | %.0f mV | %.1f mV(rms) | %s\n",
    imu_accel_ms2, imu_gyro_degs, ecg_last_mv, ecg_rms_mv, estado_actual);
}


// ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(200);

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  setup_wifi();

  if (WiFi.isConnected()) {
    configTime(UTC_OFFSET, 0, NTP_SERVER);
    Serial.print("[NTP] Sincronizando");
    struct tm t;
    if (getLocalTime(&t, 6000)) {
      Serial.printf(" OK — %02d:%02d:%02d\n", t.tm_hour, t.tm_min, t.tm_sec);
    } else {
      Serial.println(" fallo — usando millis()");
    }
  }

  uint32_t mac_part = (uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFF);
  time_t epoch = time(nullptr);
  if (epoch > 1700000000UL) {
    snprintf(session_id, sizeof(session_id), "%08X_%lu", mac_part, (unsigned long)epoch);
  } else {
    snprintf(session_id, sizeof(session_id), "%08X_%lu", mac_part, millis());
  }
  snprintf(topic_data, sizeof(topic_data), "parkinson/%s/data", PATIENT_ID);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(720);

  Wire.begin(21, 22);
  delay(100);
  mpu_escribir_reg(0x6B, 0x00);   // wake up
  delay(100);
  mpu_escribir_reg(0x1A, 0x04);   // DLPF 20Hz
  delay(10);
  mpu_calibrar();

  lastFilterUs = micros();
  lastSampleMs = millis();

  Serial.printf("[Sistema] Listo | Sesion: %s\n", session_id);
  Serial.printf("[Sistema] Topic MQTT: %s\n", topic_data);
  Serial.println("Accel(m/s2) | Gyro(deg/s) | ECG(mV) | RMS(mV) | ESTADO");
}

// ─────────────────────────────────────────────────────────────
void loop() {
  unsigned long now_ms = millis();

  // Mantener conexiones
  if (WiFi.status() != WL_CONNECTED) {
    static unsigned long lastWifiRetry = 0;
    if (now_ms - lastWifiRetry > 10000) {
      lastWifiRetry = now_ms;
      WiFi.reconnect();
    }
  }
  if (!mqtt.connected() && WiFi.isConnected()) {
    try_reconnect_mqtt();
  }
  mqtt.loop();

  // Muestreo + publicación a 50 Hz
  if (now_ms - lastSampleMs >= SAMPLE_INTERVAL_MS) {
    lastSampleMs = now_ms;
    read_imu();
    sample_ecg();
    publish_data(now_ms);
  }
}
