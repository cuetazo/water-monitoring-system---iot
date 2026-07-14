#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsServer.h>     // libreria "WebSockets" de Markus Sattler (Links2004)
#include <ESPmDNS.h>
#include "secrets.h"
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <esp_task_wdt.h>          // Watchdog por tarea (self-healing)

// ============================================================================
// CONFIGURACION GENERAL
// ============================================================================
#define AWS_IOT_PUBLISH_TOPIC     "iotswtest/pub"          // topic de datos (Timestream)
#define AWS_IOT_ALERT_TOPIC       "iotswtest/alert"         // topic de alertas (equivalente SNS)
#define MDNS_HOSTNAME              "esp32-water"            // ws://esp32-water.local:81
#define WS_PORT                    81
#define DEVICE_ID                  THINGNAME                // trazabilidad (mitigacion Repudiation)

// ----- Pines de sensores -----
#define ONE_WIRE_PIN                23   // DS18B20 (1-Wire), pull-up 4.7k confirmado
#define PH_SENSOR_PIN               34   // SEN0161 - modulo pH (ADC1_CH6, solo lectura analogica)
#define TURBIDITY_SENSOR_PIN        35   // SEN0189 - sensor de turbidez (ADC1_CH7)

// ----- Rangos de validacion fisica (STRIDE: Tampering / Information Disclosure) -----
// Tal como se documenta en el informe: se descartan lecturas fuera de estos
// rangos ANTES de transmitir, evitando propagar datos corruptos o manipulados.
#define TEMP_MIN_VALID     -10.0f
#define TEMP_MAX_VALID      85.0f
#define PH_MIN_VALID          0.0f
#define PH_MAX_VALID         14.0f
#define TURBIDITY_MIN_VALID   0.0f
#define TURBIDITY_MAX_VALID 3000.0f   // NTU, limite fisico razonable del sensor

// ----- Umbrales operativos / criticos (replica local del "Rules Engine" de AWS) -----
#define PH_SAFE_MIN           6.5f
#define PH_SAFE_MAX           8.5f
#define TURBIDITY_ALERT_NTU   5.0f
#define TEMP_OPERATIONAL_MIN   0.0f
#define TEMP_OPERATIONAL_MAX  40.0f

// ----- Intervalos de muestreo (auto-optimizacion / self-optimizing) -----
#define SAMPLE_INTERVAL_NORMAL_MS   5000   // condiciones estables
#define SAMPLE_INTERVAL_FAST_MS     1000   // cerca de umbral critico -> mayor resolucion temporal
#define PUBLISH_INTERVAL_MS         8000   // frecuencia de publicacion a AWS (rate limiting local)

// ----- Recuperacion ante fallos (self-healing) -----
#define MAX_CONSECUTIVE_FAILURES     5     // reintentos antes de reinicializar un sensor
#define WIFI_RECONNECT_MAX_BACKOFF_MS 30000
#define MQTT_RECONNECT_MAX_BACKOFF_MS 30000
#define WDT_TIMEOUT_S                 10   // watchdog por tarea

// ============================================================================
// OBJETOS GLOBALES
// ============================================================================
WiFiClientSecure net;
PubSubClient client(net);
OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature ds18b20(&oneWire);
WebSocketsServer webSocket(WS_PORT);   // SOLO LECTURA: unicamente hace broadcast, no acepta comandos

// ----------------------------------------------------------------------------
// Estado compartido de sensores (protegido por mutex -> lectura asincrona segura)
// ----------------------------------------------------------------------------
struct SensorReading {
  float value = NAN;
  bool  valid = false;
  unsigned long lastUpdateMs = 0;
  uint8_t consecutiveFailures = 0;
  uint32_t sampleIntervalMs = SAMPLE_INTERVAL_NORMAL_MS;  // adaptativo (self-optimizing)
};

struct SensorState {
  SensorReading temperature;
  SensorReading turbidity;
  SensorReading ph;
} g_sensors;

SemaphoreHandle_t g_sensorMutex;   // protege g_sensors entre tareas (Core0) y loop() (Core1)

// ============================================================================
// UTILIDADES DE LOGGING (mitigacion STRIDE: Repudiation)
// ============================================================================
// Cada log incluye timestamp (millis), ID de dispositivo y tipo de evento,
// analogo a lo que en la nube resuelve AWS CloudWatch / CloudTrail.
void logEvent(const String &category, const String &message) {
  Serial.printf("[%lu][%s][%s] %s\n", millis(), DEVICE_ID, category.c_str(), message.c_str());
}

// ============================================================================
// VALIDACION LOCAL DE DATOS (STRIDE: Tampering / Information Disclosure)
// ============================================================================
// Ninguna lectura sale del dispositivo sin pasar por este chequeo de rango
// fisico. Esto evita transmitir (y por lo tanto almacenar/alertar sobre)
// datos corruptos, fuera de rango o manipulados por una falla de hardware.
bool isPhysicallyValid(float value, float minValid, float maxValid) {
  if (isnan(value)) return false;
  return (value >= minValid && value <= maxValid);
}

// ============================================================================
// CONVERSION DE LECTURAS ANALOGICAS -> UNIDADES FISICAS
// Los coeficientes son de referencia (SEN0161 / SEN0189); se recomienda
// recalibrar en campo con soluciones buffer de pH (4.0 / 7.0 / 10.0) y con
// muestras de turbidez conocida (0 NTU, agua destilada, etc.).
// ============================================================================
float readPhVoltage() {
  int raw = analogRead(PH_SENSOR_PIN);
  return raw * (3.3f / 4095.0f);
}

float voltageToPh(float voltage) {
  // Curva lineal tipica de calibracion del modulo SEN0161: pH = m*V + b
  const float PH_CAL_SLOPE  = -5.70f;
  const float PH_CAL_OFFSET = 21.34f;
  return PH_CAL_SLOPE * voltage + PH_CAL_OFFSET;
}

float readTurbidityVoltage() {
  int raw = analogRead(TURBIDITY_SENSOR_PIN);
  return raw * (3.3f / 4095.0f);
}

float voltageToNTU(float voltage) {
  // Curva cuadratica de referencia para sensores de turbidez analogicos
  // tipo SEN0189 (a recalibrar con patrones NTU conocidos).
  float ntu = -1120.4f * voltage * voltage + 5742.3f * voltage - 4352.9f;
  if (ntu < 0) ntu = 0;
  return ntu;
}

// ============================================================================
// TAREA FreeRTOS: TEMPERATURA (DS18B20) - Core 0
// ============================================================================
// Self-healing: si el sensor falla N veces seguidas, se reinicializa el bus
// 1-Wire (ds18b20.begin()) sin afectar a los demas sensores.
void taskReadTemperature(void *pvParameters) {
  esp_task_wdt_add(NULL);
  for (;;) {
    esp_task_wdt_reset();

    ds18b20.requestTemperatures();
    float t = ds18b20.getTempCByIndex(0);
    bool valid = isPhysicallyValid(t, TEMP_MIN_VALID, TEMP_MAX_VALID) && (t != DEVICE_DISCONNECTED_C);

    if (xSemaphoreTake(g_sensorMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (valid) {
        g_sensors.temperature.value = t;
        g_sensors.temperature.valid = true;
        g_sensors.temperature.consecutiveFailures = 0;
        // Auto-optimizacion: si esta cerca del rango operativo critico, muestrea mas rapido
        bool nearThreshold = (t < TEMP_OPERATIONAL_MIN + 3.0f) || (t > TEMP_OPERATIONAL_MAX - 3.0f);
        g_sensors.temperature.sampleIntervalMs = nearThreshold ? SAMPLE_INTERVAL_FAST_MS : SAMPLE_INTERVAL_NORMAL_MS;
      } else {
        g_sensors.temperature.consecutiveFailures++;
        g_sensors.temperature.valid = false;
        logEvent("SELF-HEALING", "Lectura de temperatura invalida (fallo #" +
                  String(g_sensors.temperature.consecutiveFailures) + ")");
        if (g_sensors.temperature.consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
          logEvent("SELF-HEALING", "Reinicializando bus 1-Wire / DS18B20");
          ds18b20.begin();
          g_sensors.temperature.consecutiveFailures = 0;
        }
      }
      g_sensors.temperature.lastUpdateMs = millis();
      uint32_t interval = g_sensors.temperature.sampleIntervalMs;
      xSemaphoreGive(g_sensorMutex);
      vTaskDelay(pdMS_TO_TICKS(interval));
    } else {
      vTaskDelay(pdMS_TO_TICKS(SAMPLE_INTERVAL_NORMAL_MS));
    }
  }
}

// ============================================================================
// TAREA FreeRTOS: TURBIDEZ (SEN0189) - Core 0
// ============================================================================
void taskReadTurbidity(void *pvParameters) {
  esp_task_wdt_add(NULL);
  for (;;) {
    esp_task_wdt_reset();

    float v = readTurbidityVoltage();
    float ntu = voltageToNTU(v);
    bool valid = isPhysicallyValid(ntu, TURBIDITY_MIN_VALID, TURBIDITY_MAX_VALID);

    if (xSemaphoreTake(g_sensorMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (valid) {
        g_sensors.turbidity.value = ntu;
        g_sensors.turbidity.valid = true;
        g_sensors.turbidity.consecutiveFailures = 0;
        bool nearThreshold = ntu > (TURBIDITY_ALERT_NTU * 0.8f);
        g_sensors.turbidity.sampleIntervalMs = nearThreshold ? SAMPLE_INTERVAL_FAST_MS : SAMPLE_INTERVAL_NORMAL_MS;
      } else {
        g_sensors.turbidity.consecutiveFailures++;
        g_sensors.turbidity.valid = false;
        logEvent("SELF-HEALING", "Lectura de turbidez invalida (fallo #" +
                  String(g_sensors.turbidity.consecutiveFailures) + ")");
        if (g_sensors.turbidity.consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
          // No hay "reinit" de hardware para un sensor analogico pasivo;
          // se documenta el evento para mantenimiento predictivo (CloudWatch-like).
          logEvent("SELF-HEALING", "Turbidez con fallos persistentes; revisar sensor SEN0189");
          g_sensors.turbidity.consecutiveFailures = 0;
        }
      }
      g_sensors.turbidity.lastUpdateMs = millis();
      uint32_t interval = g_sensors.turbidity.sampleIntervalMs;
      xSemaphoreGive(g_sensorMutex);
      vTaskDelay(pdMS_TO_TICKS(interval));
    } else {
      vTaskDelay(pdMS_TO_TICKS(SAMPLE_INTERVAL_NORMAL_MS));
    }
  }
}

// ============================================================================
// TAREA FreeRTOS: pH (SEN0161) - Core 0
// ============================================================================
void taskReadPh(void *pvParameters) {
  esp_task_wdt_add(NULL);
  for (;;) {
    esp_task_wdt_reset();

    float v = readPhVoltage();
    float ph = voltageToPh(v);
    bool valid = isPhysicallyValid(ph, PH_MIN_VALID, PH_MAX_VALID);

    if (xSemaphoreTake(g_sensorMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (valid) {
        g_sensors.ph.value = ph;
        g_sensors.ph.valid = true;
        g_sensors.ph.consecutiveFailures = 0;
        bool nearThreshold = (ph < PH_SAFE_MIN + 0.3f) || (ph > PH_SAFE_MAX - 0.3f);
        g_sensors.ph.sampleIntervalMs = nearThreshold ? SAMPLE_INTERVAL_FAST_MS : SAMPLE_INTERVAL_NORMAL_MS;
      } else {
        g_sensors.ph.consecutiveFailures++;
        g_sensors.ph.valid = false;
        logEvent("SELF-HEALING", "Lectura de pH invalida (fallo #" +
                  String(g_sensors.ph.consecutiveFailures) + ")");
        if (g_sensors.ph.consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
          logEvent("SELF-HEALING", "pH con fallos persistentes; revisar calibracion SEN0161");
          g_sensors.ph.consecutiveFailures = 0;
        }
      }
      g_sensors.ph.lastUpdateMs = millis();
      uint32_t interval = g_sensors.ph.sampleIntervalMs;
      xSemaphoreGive(g_sensorMutex);
      vTaskDelay(pdMS_TO_TICKS(interval));
    } else {
      vTaskDelay(pdMS_TO_TICKS(SAMPLE_INTERVAL_NORMAL_MS));
    }
  }
}

// ============================================================================
// WEBSOCKET - SOLO LECTURA (app React Native como visualizador, no controlador)
// ============================================================================
// STRIDE (Tampering / Elevation of Privilege): ya no se procesa NINGUN
// mensaje entrante del cliente. Solo se registra conexion/desconexion.
void onWsEvent(uint8_t clientId, WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED: {
      IPAddress ip = webSocket.remoteIP(clientId);
      logEvent("WS", "App conectada (id " + String(clientId) + ") desde " + ip.toString());
      break;
    }
    case WStype_DISCONNECTED:
      logEvent("WS", "App desconectada (id " + String(clientId) + ")");
      break;
    default:
      // Cualquier otro tipo de mensaje (incluyendo texto con comandos) se
      // ignora deliberadamente: el dispositivo no acepta escritura remota.
      break;
  }
}

void broadcastToApp(float temperature, bool tOk, float turbidity, bool turbOk, float ph, bool phOk) {
  StaticJsonDocument<256> doc;
  doc["temperature"] = tOk ? temperature : (float)NAN;
  doc["turbidity"]   = turbOk ? turbidity : (float)NAN;
  doc["ph"]          = phOk ? ph : (float)NAN;
  doc["temp_valid"]  = tOk;
  doc["turb_valid"]  = turbOk;
  doc["ph_valid"]    = phOk;

  char jsonBuffer[220];
  serializeJson(doc, jsonBuffer);
  webSocket.broadcastTXT(jsonBuffer);
}

// ============================================================================
// WIFI - reconexion con backoff exponencial (self-healing)
// ============================================================================
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  logEvent("NET", "Conectando a WiFi...");

  uint32_t backoff = 500;
  while (WiFi.status() != WL_CONNECTED) {
    delay(backoff);
    Serial.print(".");
    backoff = min(backoff * 2, (uint32_t)WIFI_RECONNECT_MAX_BACKOFF_MS);
  }
  Serial.println();
  logEvent("NET", "WiFi conectado, IP local: " + WiFi.localIP().toString());
}

// ============================================================================
// AWS IoT Core - conexion mTLS con backoff exponencial (self-healing)
// STRIDE (Spoofing): autenticacion mutua TLS con certificados X.509.
// ============================================================================
void connectAWS() {
  net.setCACert(AWS_CERT_CA);
  net.setCertificate(AWS_CERT_CRT);
  net.setPrivateKey(AWS_CERT_PRIVATE);
  client.setServer(AWS_IOT_ENDPOINT, 8883);

  logEvent("NET", "Conectando a AWS IoT Core...");
  uint32_t backoff = 500;
  while (!client.connect(DEVICE_ID)) {
    Serial.print(".");
    delay(backoff);
    backoff = min(backoff * 2, (uint32_t)MQTT_RECONNECT_MAX_BACKOFF_MS);
  }
  logEvent("NET", "AWS IoT Core conectado");
}

// ============================================================================
// PUBLICACION A AWS (Timestream = almacenamiento; alert topic = SNS)
// STRIDE (Denial of Service): la frecuencia de publicacion esta limitada
// por PUBLISH_INTERVAL_MS, evitando saturar el broker/servicio en la nube.
// STRIDE (Spoofing/Elevation of Privilege): el dispositivo solo publica en
// sus propios topics (AWS_IOT_PUBLISH_TOPIC / AWS_IOT_ALERT_TOPIC), tal como
// restringen las policies IAM/IoT documentadas en el informe.
// ============================================================================
void publishReading(float temperature, bool tOk, float turbidity, bool turbOk, float ph, bool phOk) {
  StaticJsonDocument<256> doc;
  doc["device"]      = DEVICE_ID;
  doc["temperature"] = tOk ? temperature : (float)NAN;
  doc["turbidity"]   = turbOk ? turbidity : (float)NAN;
  doc["ph"]          = phOk ? ph : (float)NAN;
  doc["simulated"]   = false;   // los 3 parametros ahora provienen de hardware real

  char jsonBuffer[256];
  serializeJson(doc, jsonBuffer);
  client.publish(AWS_IOT_PUBLISH_TOPIC, jsonBuffer);
  logEvent("AWS-OUT", String(jsonBuffer));

  // Replica local del "Rules Engine": evalua anomalias antes de alertar.
  bool anomaly = false;
  String reason = "";
  if (phOk && (ph < PH_SAFE_MIN || ph > PH_SAFE_MAX)) { anomaly = true; reason += "pH fuera de rango seguro; "; }
  if (turbOk && turbidity > TURBIDITY_ALERT_NTU)        { anomaly = true; reason += "Turbidez elevada; "; }
  if (tOk && (temperature < TEMP_OPERATIONAL_MIN || temperature > TEMP_OPERATIONAL_MAX)) {
    anomaly = true; reason += "Temperatura fuera de rango operativo; ";
  }

  if (anomaly) {
    StaticJsonDocument<256> alertDoc;
    alertDoc["device"] = DEVICE_ID;
    alertDoc["reason"] = reason;
    alertDoc["temperature"] = tOk ? temperature : (float)NAN;
    alertDoc["turbidity"]   = turbOk ? turbidity : (float)NAN;
    alertDoc["ph"]          = phOk ? ph : (float)NAN;
    char alertBuffer[256];
    serializeJson(alertDoc, alertBuffer);
    client.publish(AWS_IOT_ALERT_TOPIC, alertBuffer);
    logEvent("ALERTA", reason);
  }
}

// ============================================================================
// SETUP
// ============================================================================
void setup() {
  Serial.begin(115200);
  analogReadResolution(12);  // ADC de 12 bits del ESP32

  // ----- Watchdog global (self-healing a nivel de sistema) -----
  esp_task_wdt_init(WDT_TIMEOUT_S, true);

  // ----- Mutex para lectura asincrona segura -----
  g_sensorMutex = xSemaphoreCreateMutex();

  // ----- Auto-organizacion (self-organizing): descubrimiento de sensores al arrancar -----
  ds18b20.begin();
  if (ds18b20.getDeviceCount() == 0) {
    logEvent("SELF-ORGANIZING", "ADVERTENCIA: no se detecta DS18B20 (revisar pull-up 4.7k / cableado 1-Wire)");
  } else {
    logEvent("SELF-ORGANIZING", "DS18B20 detectado correctamente");
  }
  // Sanity check inicial de los canales analogicos (deteccion temprana de mala conexion)
  int phRaw = analogRead(PH_SENSOR_PIN);
  int turbRaw = analogRead(TURBIDITY_SENSOR_PIN);
  logEvent("SELF-ORGANIZING", "Lectura inicial ADC -> pH_raw=" + String(phRaw) + " turb_raw=" + String(turbRaw));

  // ----- Conectividad -----
  connectWiFi();

  if (MDNS.begin(MDNS_HOSTNAME)) {
    logEvent("NET", "mDNS activo: ws://" + String(MDNS_HOSTNAME) + ".local:81");
  }

  webSocket.begin();
  webSocket.onEvent(onWsEvent);
  logEvent("NET", "WebSocket (solo lectura) escuchando en puerto 81");

  connectAWS();

  // ----- Lanzar tareas de lectura asincrona en Core 0 -----
  // El Core 1 queda libre para WiFi/MQTT/WebSocket (loop principal), logrando
  // verdadera concurrencia entre adquisicion de datos y comunicaciones.
  xTaskCreatePinnedToCore(taskReadTemperature, "TaskTemp",  4096, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(taskReadTurbidity,   "TaskTurb",  4096, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(taskReadPh,          "TaskPh",    4096, NULL, 1, NULL, 0);

  logEvent("SETUP", "Setup completo, arrancando loop() en Core 1");
}

// ============================================================================
// LOOP (Core 1) - comunicaciones: WebSocket, WiFi, MQTT/AWS, publicacion periodica
// ============================================================================
void loop() {
  webSocket.loop();

  // ----- Self-healing de red -----
  if (WiFi.status() != WL_CONNECTED) {
    logEvent("SELF-HEALING", "WiFi desconectado, reintentando con backoff exponencial");
    connectWiFi();
  }
  if (!client.connected()) {
    logEvent("SELF-HEALING", "MQTT/AWS desconectado, reintentando con backoff exponencial");
    connectAWS();
  }
  client.loop();

  static unsigned long lastPublish = 0;
  static unsigned long lastBroadcast = 0;
  unsigned long now = millis();

  // Broadcast a la app cada 2s (solo visualizacion, sin control)
  if (now - lastBroadcast > 2000) {
    lastBroadcast = now;
    SensorReading t, tu, p;
    if (xSemaphoreTake(g_sensorMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      t = g_sensors.temperature;
      tu = g_sensors.turbidity;
      p = g_sensors.ph;
      xSemaphoreGive(g_sensorMutex);

      broadcastToApp(t.value, t.valid, tu.value, tu.valid, p.value, p.valid);

      logEvent("LECTURA",
        "Temp=" + (t.valid ? String(t.value, 2) : String("INVALIDA")) +
        "C Turb=" + (tu.valid ? String(tu.value, 2) : String("INVALIDA")) +
        "NTU pH=" + (p.valid ? String(p.value, 2) : String("INVALIDA")));
    }
  }

  // Publicacion a AWS cada PUBLISH_INTERVAL_MS (rate limiting -> mitigacion DoS)
  if (now - lastPublish > PUBLISH_INTERVAL_MS) {
    lastPublish = now;
    SensorReading t, tu, p;
    if (xSemaphoreTake(g_sensorMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      t = g_sensors.temperature;
      tu = g_sensors.turbidity;
      p = g_sensors.ph;
      xSemaphoreGive(g_sensorMutex);

      // Solo se publica si al menos un parametro es valido (evita ruido en la nube)
      if (t.valid || tu.valid || p.valid) {
        publishReading(t.value, t.valid, tu.value, tu.valid, p.value, p.valid);
      } else {
        logEvent("SELF-HEALING", "Ningun sensor valido en este ciclo; se omite publicacion");
      }
    }
  }
}