# Firmware ESP32 — Monitor de Calidad de Agua

Firmware para el nodo de sensado del proyecto **Monitor de Calidad de Agua** (Grupo 6,
UNMSM, curso Internet de las Cosas). Lee de forma asíncrona 3 sensores reales, publica
a AWS IoT Core y transmite en vivo a una app React Native **solo para visualización**.

> **Cambio importante respecto a la versión anterior:** se eliminó por completo la
> lógica de "override" que permitía a la app forzar humedad/turbidez/pH vía WebSocket.
> Ya no existe simulación de ningún parámetro: los 3 valores (temperatura, turbidez, pH)
> se leen de hardware real. El WebSocket quedó como **canal de solo lectura** (la app
> puede ver los datos, pero ya no puede escribirlos).

---

## 1. Sensores utilizados

| Sensor | Parámetro | Interfaz | Pin | Rango físico válido | Umbral de alerta |
|---|---|---|---|---|---|
| DS18B20 waterproof | Temperatura | 1-Wire | GPIO23 | -10 a 85 °C | fuera de 0–40 °C (rango operativo) |
| SEN0189 | Turbidez | Analógico (ADC1) | GPIO35 | 0–3000 NTU | > 5 NTU |
| SEN0161 | pH | Analógico (ADC1) | GPIO34 | 0–14 | fuera de 6.5–8.5 |

Los coeficientes de conversión voltaje→pH y voltaje→NTU incluidos en el código son
valores de referencia para estos módulos y **deben recalibrarse en campo**:
- **pH**: usar soluciones buffer 4.0 / 7.0 / 10.0 y ajustar `PH_CAL_SLOPE`/`PH_CAL_OFFSET`.
- **Turbidez**: usar agua destilada (0 NTU) y patrones NTU conocidos para ajustar la curva.

---

## 2. Librerías

| Librería | Uso |
|---|---|
| `WiFi.h` | Conexión WiFi del ESP32 (802.11 b/g/n) |
| `WebSocketsServer.h` (Links2004) | Servidor WS de solo lectura hacia la app |
| `ESPmDNS.h` | Resolución `esp32-water.local` en la red local |
| `WiFiClientSecure.h` | Cliente TLS para MQTT sobre TLS (mTLS con AWS) |
| `PubSubClient.h` | Cliente MQTT hacia AWS IoT Core |
| `ArduinoJson.h` | Serialización/deserialización JSON |
| `OneWire.h` / `DallasTemperature.h` | Lectura del DS18B20 |
| `esp_task_wdt.h` | Watchdog por tarea (recuperación ante cuelgues) |
| `secrets.h` (no incluido) | Credenciales WiFi, endpoint AWS y certificados X.509 |

---

## 3. Arquitectura de ejecución (FreeRTOS, dual-core)

```
                Core 0                              Core 1
        ┌───────────────────────┐         ┌──────────────────────────────┐
        │ taskReadTemperature   │         │ loop()                       │
        │ taskReadTurbidity     │  mutex  │  - webSocket.loop()          │
        │ taskReadPh            │◄───────►│  - WiFi/MQTT self-healing    │
        │ (lectura asíncrona,   │ g_sensors│  - broadcast app (2s)       │
        │  intervalo adaptativo)│         │  - publish AWS (8s)          │
        └───────────────────────┘         └──────────────────────────────┘
```

- Cada sensor corre en **su propia tarea FreeRTOS**, fijada al Core 0, con su propio
  intervalo de muestreo. Esto es la "lectura asíncrona" real: ningún sensor bloquea a
  otro, ni bloquea las comunicaciones (Core 1).
- El estado compartido (`g_sensors`) está protegido por un **mutex** (`g_sensorMutex`)
  para evitar condiciones de carrera entre las tareas de lectura y el `loop()`.
- El `loop()` en el Core 1 se dedica exclusivamente a: WebSocket, reconexión WiFi/MQTT,
  broadcast a la app y publicación periódica a AWS.

### Flujo de datos

```
Sensor físico → tarea FreeRTOS (Core 0) → valida rango → g_sensors (mutex)
                                                              │
                                                              ▼
                                  loop() (Core 1) cada 8s: publishReading()
                                       ├─ MQTT publish → AWS_IOT_PUBLISH_TOPIC (almacenamiento)
                                       └─ si hay anomalía → AWS_IOT_ALERT_TOPIC (alerta)
                                  loop() (Core 1) cada 2s: broadcastToApp()
                                       └─ WebSocket → app (solo lectura)
```

---

## 4. Funciones principales

| Función | Rol |
|---|---|
| `taskReadTemperature/Turbidity/Ph` | Tareas FreeRTOS que leen su sensor, validan el rango físico, actualizan `g_sensors` bajo mutex y ajustan su propio intervalo de muestreo. |
| `isPhysicallyValid()` | Descarta lecturas fuera de rango físico antes de que se usen o transmitan. |
| `readPhVoltage/voltageToPh` , `readTurbidityVoltage/voltageToNTU` | Adquisición analógica y conversión a unidades físicas. |
| `connectWiFi()` | Conexión/reconexión WiFi con **backoff exponencial**. |
| `connectAWS()` | Conexión mTLS a AWS IoT Core con backoff exponencial y certificados X.509. |
| `publishReading()` | Publica la lectura a AWS; evalúa anomalías (réplica local del Rules Engine) y publica alerta si corresponde. |
| `broadcastToApp()` | Envía el estado actual (valores + flags de validez) a todas las apps conectadas por WebSocket. Sin lógica de recepción de comandos. |
| `onWsEvent()` | Solo registra conexión/desconexión de clientes WS; ignora cualquier payload entrante. |
| `logEvent()` | Logging estructurado con timestamp, ID de dispositivo y categoría del evento. |

---

## 5. Recuperación ante fallos (Self-Healing)

- **Reintentos de sensor**: si una lectura es inválida `MAX_CONSECUTIVE_FAILURES` veces
  seguidas, el DS18B20 se reinicializa (`ds18b20.begin()`); turbidez y pH registran el
  evento para mantenimiento (no requieren reinit de hardware, son pasivos).
- **Backoff exponencial** en reconexión WiFi y MQTT/AWS (evita "tormentas" de reintentos).
- **Watchdog por tarea** (`esp_task_wdt`): si una tarea de lectura se cuelga, el
  watchdog puede reiniciar el sistema en vez de dejarlo en un estado no responsivo.
- **Omisión segura de publicación**: si ningún sensor tiene datos válidos en un ciclo,
  no se publica (evita registrar "ceros" o `NaN` como si fueran lecturas reales).

---

## 6. Principios de IoT Autonómico (SASO)

| Principio | Implementación en este firmware |
|---|---|
| **Self-organizing** | Al arrancar: `ds18b20.begin()` detecta el sensor de temperatura y se verifica una lectura ADC inicial de pH/turbidez para detectar cableado defectuoso desde el primer boot. |
| **Self-healing** | Reinicialización de sensores tras fallos repetidos, reconexión WiFi/MQTT con backoff exponencial, watchdog por tarea. |
| **Self-optimizing** | Intervalo de muestreo **adaptativo por sensor**: se reduce (muestrea más rápido) cuando la lectura se acerca a un umbral crítico, y vuelve a la normalidad en condiciones estables. |
| **Self-protecting** | Validación local de rango físico antes de transmitir, autenticación mTLS con AWS IoT Core, WebSocket de solo lectura (sin comandos de control remoto), tasa de publicación limitada. |

---

## 7. Mitigaciones STRIDE aplicadas en el firmware

| Amenaza | Mitigación en este código |
|---|---|
| **S — Spoofing** | Autenticación mutua TLS (certificados X.509) entre el ESP32 y AWS IoT Core (`connectAWS()`). |
| **T — Tampering** | Validación de rango físico (`isPhysicallyValid`) antes de usar/transmitir cualquier lectura; el WebSocket ya no acepta comandos de escritura desde la app. |
| **R — Repudiation** | `logEvent()` registra cada evento con timestamp, ID de dispositivo y categoría (equivalente local a CloudWatch/CloudTrail). |
| **I — Information Disclosure** | Toda comunicación con AWS viaja por TLS; el dispositivo solo publica en sus propios topics (`AWS_IOT_PUBLISH_TOPIC`, `AWS_IOT_ALERT_TOPIC`). |
| **D — Denial of Service** | Publicación a AWS limitada a un intervalo fijo (`PUBLISH_INTERVAL_MS`), evitando saturar el broker/servicio en la nube. |
| **E — Elevation of Privilege** | El dispositivo nunca acepta comandos externos que alteren su comportamiento (se eliminó el canal de "override"); solo transmite lo que mide. |

---

## 8. Configuración pendiente antes de compilar

1. Crear `secrets.h` con: `WIFI_SSID`, `WIFI_PASSWORD`, `THINGNAME`, `AWS_IOT_ENDPOINT`,
   `AWS_CERT_CA`, `AWS_CERT_CRT`, `AWS_CERT_PRIVATE`.
2. Verificar el pull-up de 4.7kΩ del DS18B20 en GPIO23.
3. Recalibrar las curvas de pH y turbidez con los sensores físicos reales.
4. Ajustar `PH_SAFE_MIN/MAX`, `TURBIDITY_ALERT_NTU` y `TEMP_OPERATIONAL_MIN/MAX` según
   los umbrales configurados en el Rules Engine de AWS IoT Core, para que ambas capas
   (dispositivo y nube) evalúen las mismas condiciones de anomalía.
