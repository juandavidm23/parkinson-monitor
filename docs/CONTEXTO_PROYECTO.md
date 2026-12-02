# NeuroTrack — Contexto del proyecto, mediciones y trabajo pendiente con el EMG

> Documento de traspaso. Resume qué hace el sistema, cómo está montado, qué se midió, qué dicen los datos y qué falta por hacer, sobre todo con la señal muscular (EMG).
> Actualizado: 1 de diciembre de 2026.

---

## 1. Enlaces y archivos

| Qué | Dónde |
|---|---|
| Repositorio (servidor + panel + firmware + este documento) | https://github.com/juandavidm23/parkinson-monitor |
| Dataset del piloto | [`data/piloto_features.csv`](../data/piloto_features.csv): 35.957 ventanas, 4,6 MB. Sin nombres ni datos personales; los participantes solo se distinguen por la hora (ver §4 y §5). |
| Script que genera el dataset desde InfluxDB | [`scripts/exportar_piloto.py`](../scripts/exportar_piloto.py) |
| Firmware del ESP32 (versión del 11/09/2026) | [`firmware/MPU_ECG_MQTT_FINAL/MPU_ECG_MQTT_FINAL.ino`](../firmware/MPU_ECG_MQTT_FINAL/MPU_ECG_MQTT_FINAL.ino). Hay que poner el SSID y la clave de la red. |
| Documento extenso (RED COMPA) | `Documento_IoT_Parkinson_formato_COMPA.docx` / `.pdf` |
| Figuras de resultados | `Figura7_registro_P1.png` (registro de P1) y `Figura8_aporte_EMG.png` (aporte del EMG) |

---

## 2. Qué es el proyecto

Es un sistema IoT académico que **cuantifica el temblor parkinsoniano** del antebrazo combinando dos señales:

- **Movimiento** (sensor inercial): da la **frecuencia** de la oscilación.
- **Actividad muscular** (EMG de superficie): indica si la oscilación la **produce el músculo** o si es un movimiento pasivo o voluntario.

Una ventana se marca como temblor solo si **las dos** condiciones se cumplen. El EMG es el aporte central del trabajo: filtra las oscilaciones que un sistema basado solo en el movimiento contaría como temblor.

El alcance es de **viabilidad técnica, no de validación clínica**: no hubo valoración de un especialista en paralelo.

---

## 3. Arquitectura

```
ESP32 (MPU6500 + AD8232)  ──MQTT/WiFi, 50 Hz──►  Raspberry Pi (servidor de borde, sin internet)
                                                   ├─ Mosquitto      broker MQTT, puerto 1883
                                                   ├─ processor.py   ventanas, FFT, RMS, detección
                                                   ├─ InfluxDB v1    base "parkinson", measurement "features"
                                                   └─ Flask+SocketIO panel web, puerto 5000
```

### Hardware real

| Elemento | Detalle |
|---|---|
| Microcontrolador | ESP32 |
| Sensor inercial | El módulo dice "MPU6050", pero el chip es un **MPU6500** (WHO_AM_I = 0x70). Se lee directo por I2C con `Wire.h`, sin librería. SDA = GPIO21, SCL = GPIO22. ±2 g, ±250 °/s, DLPF de 20 Hz. |
| Sensor muscular | **AD8232** (clon genérico), en sustitución del **MyoWare**, que se dañó y no se repuso por costo. En el documento, el MyoWare figura como el sensor seleccionado en la Metodología y el AD8232 como el sustituto usado en el Desarrollo. **Todos los datos y umbrales son del AD8232.** |
| Conexión del AD8232 | SIG → GPIO34 (ADC de 12 bits, atenuación 11 dB, 0–3.300 mV). +VS → 3V3, GND y −VS → GND. Funciona a 3,3 V, sin divisor. En reposo, la salida se ubica cerca de VCC/2 (~1.650 mV). |
| Montaje en el brazo | El nodo va en un brazalete en el bíceps y el IMU en un guante en la muñeca. EMG: dos electrodos sobre el **antebrazo posterior (extensores)** y el de referencia en el **codo**. |

### Firmware (`MPU_ECG_MQTT_FINAL.ino`)

- Muestrea el IMU y el AD8232 a **50 Hz**. Publica un JSON por muestra en `parkinson/patient_01/data`.
- Calibra el giroscopio al arrancar con 500 muestras en reposo, durante 5 s **quieto**. Calcula roll y pitch con un filtro complementario (α = 0,96).
- Calcula en el nodo un **RMS-AC del AD8232 sobre 1 s** (50 muestras, sin la media) y un **estado preliminar** (`REPOSO`/`TEMBLOR`): movimiento (|a − 9,81| > 0,5 m/s² o giro > 8 °/s) **y** RMS > 30 mV. Este estado es solo indicativo; la detección oficial la hace el servidor.
- `session_id` = MAC + epoch (o `millis()` si no hay NTP). **`PATIENT_ID` está fijo en `patient_01`.**

JSON de cada muestra:
```json
{"device_id":"esp32_01","patient_id":"patient_01","session_id":"760FF0A4_1789135065","ts":1789135065123,
 "estado":"REPOSO","ecg":{"mv":1620.4,"rms_mv":58.3},
 "accel":{"x":0.01,"y":-0.02,"z":0.99,"ms2":9.72},"gyro":{"x":0.4,"y":-0.1,"z":0.2,"degs":0.5},
 "orientation":{"roll":1.2,"pitch":-0.8}}
```
> En el código, la señal muscular se llama `ecg` porque el AD8232 es un chip de ECG. En el dataset también: `ecg_rms` = **RMS de la señal muscular**.

### Procesamiento en la Raspberry Pi (`processor.py`)

- Buffer de **150 muestras (3 s)**. Se recalcula cada **25 muestras (0,5 s)**: dos ventanas por segundo.
- **Frecuencia dominante** `f_acc`: FFT con ventana de Hanning sobre la magnitud de la aceleración (m/s²), sin la media y sin DC. Con 150 muestras a 50 Hz, la resolución es de 0,33 Hz.
- **Nivel muscular** `ecg_rms`: RMS-AC de la señal del AD8232 (mV) en la ventana.
- **Detección**: `tremor = 1` si 3 Hz ≤ f_acc ≤ 7 Hz **y** ecg_rms > θ.
- Guarda en InfluxDB (`features`: tags `device_id`, `patient_id`, `session_id`; campos `tremor`, `freq_acc`, `ecg_rms`, `acc_mag`) y emite por WebSocket.

### ⚠️ Historia del umbral θ (importante)

| Periodo | θ en el servidor |
|---|---|
| Desarrollo hasta el 26/05/2026, 13:49 (incluye P1) | **400 mV** |
| Desde el 26/05/2026, 13:52 (P2 y P3–P6) y **lo que hay hoy en el repo** | **30 mV** |

Se bajó a 30 mV porque "casi no detectaba temblor". El análisis posterior mostró que **30 mV está por debajo del nivel basal del AD8232**: con ese valor, el músculo sale activo en el 74–94 % de las ventanas y el EMG deja de filtrar (§5). Por eso, en el análisis **la detección se recalculó para todos con los dos umbrales**. Ninguno de los dos está validado clínicamente.

---

## 4. El dataset (`data/piloto_features.csv`)

Se exportó de InfluxDB con `scripts/exportar_piloto.py` el 12/10/2026. Cada fila es **una ventana de 3 s**, registrada cada 0,5 s.

| Columna | Unidad | Significado |
|---|---|---|
| `hora_colombia` | ISO 8601, UTC−5 | Hora de llegada al servidor |
| `epoch_ms` | ms | La misma hora en epoch |
| `device_id` | — | Siempre `esp32_01` |
| `patient_id` | — | **Siempre `patient_01`**. No identifica al participante (ver abajo). |
| `session_id` | — | Código de sesión del firmware |
| `tremor` | 0/1 | Detección **con el θ vigente en ese momento** (400 o 30 mV) |
| `freq_acc` | Hz | Frecuencia dominante del movimiento |
| `ecg_rms` | mV | RMS-AC de la señal muscular (AD8232) |
| `acc_mag` | m/s² (g en las sesiones viejas) | Media de la magnitud de la aceleración en la ventana |

### Problemas conocidos de los datos

1. **El participante se identifica por la hora, no por `patient_id`.** El firmware nunca cambió el código. La asignación es la de la tabla de §5.
2. **Ventanas en cero** (freq, rms y acc = 0): el sensor estaba desconectado. Se excluyen.
3. **Saturación del AD8232**: RMS ≥ 1.500 mV (el máximo teórico es ~1.650 mV). En P1, el 11,4 % de las ventanas (936). Se excluyen. El corte se fijó después de ver los datos; hay ~250 ventanas de P1 entre 1.400 y 1.500 mV que también podrían ser saturación.
4. **Sesiones de desarrollo** (24/04, 04/05, 05/05, 13/05, 18/05, madrugada del 11/09): son pruebas, no piloto. Las de abril y mayo usan firmware viejo (`acc_mag` en g, sin EMG).
5. **Ráfagas**: a veces los mensajes llegan en ráfagas y hay ventanas separadas por menos de 0,5 s. La continuidad se mide como **cobertura de tiempo**, no como conteo de ventanas.
6. **Tareas sin marcar**: el protocolo tiene 4 tareas (reposo, postura y acción de la MDS-UPDRS, más una funcional), pero su inicio y su fin no se registraron. **No se puede analizar por tarea**, solo por paciente.
7. **No hay voluntarios sanos** en los datos.

---

## 5. Mediciones y resultados (datos reales)

### Quién es quién

| Paciente | Fecha | Horario (UTC−5) | Sesiones |
|---|---|---|---|
| P1 | 26/05/2026 | 12:15–13:29 | `760FF0A4_7815`, `760FF0A4_7864` |
| P2 | 26/05/2026 | 13:52–16:28 | `760FF0A4_7872` |
| P3 | 11/09/2026 | 08:57–09:08 | `760FF0A4_1789135065` (tramo) |
| P4 | 11/09/2026 | 09:08–09:20 | ídem |
| P5 | 11/09/2026 | 09:21–09:25 | ídem |
| P6 | 11/09/2026 | 09:30–10:05 | ídem |

Cada paciente tuvo **una sesión**. P3–P6 se registraron en 4–36 min, menos que la hora prevista en el protocolo.

### Variables por paciente

Sin ventanas en cero ni saturadas. Las medianas van con el rango intercuartílico (RIC) entre paréntesis.

| Variable | P1 | P2 | P3 | P4 | P5 | P6 |
|---|---|---|---|---|---|---|
| Ventanas analizadas | 7.295 | 16.164 | 1.143 | 632 | 301 | 3.815 |
| Frecuencia dominante [Hz] | 5,67 (3,00–9,00) | 5,67 (2,33–10,67) | 3,67 (1,67–9,33) | 2,67 (1,67–4,00) | 8,33 (2,00–16,00) | 4,00 (2,00–8,33) |
| Frecuencia en banda, mediana [Hz] | 4,67 | 4,33 | 4,17 | 4,00 | 3,67 | 4,33 |
| Nivel muscular RMS [mV] | 60,5 (29,1–148,5) | 116,4 (42,8–306,1) | 88,3 (55,0–174,6) | 65,3 (29,1–192,1) | 18,5 (12,9–35,8) | 23,2 (11,5–92,2) |
| Ventanas en banda, P_B (%) | 36,4 | 26,1 | 26,1 | 41,8 | 12,6 | 36,0 |
| Músculo activo, θ = 400 mV (%) | 14,6 | 16,7 | 8,1 | 7,3 | 2,0 | 6,1 |
| **Temblor, θ = 400 mV, P_T (%)** | **4,9** | **4,6** | **1,2** | **3,3** | **0,3** | **1,7** |
| Músculo activo, θ = 30 mV (%) | 73,8 | 84,5 | 93,5 | 73,3 | 30,6 | 44,0 |
| Temblor, θ = 30 mV, P_T (%) | 27,5 | 22,1 | 24,8 | 29,6 | 3,7 | 13,1 |
| **Oscilaciones en banda descartadas por el EMG (θ = 400)** | **86 %** | **82 %** | **95 %** | **92 %** | **97 %** | **95 %** |

> P3 y P4 comparten el minuto 09:08. Según a quién se asigne ese minuto, cambian unas pocas ventanas (por ejemplo, 1.143 frente a 1.150), sin efecto en los porcentajes.

Funcionamiento técnico: la cobertura del registro fue del 98,4 % en P1 y del 91,5 % en P2. En **P4 fue del 47,6 %**: se perdió más de la mitad del tiempo, probablemente por el WiFi.

### Lo que dicen los datos

1. **La frecuencia en banda es coherente con el temblor parkinsoniano**: medianas de 3,7 a 4,7 Hz en los seis pacientes (la literatura reporta 4–6 Hz).
2. **El aporte del EMG es consistente**: con θ = 400 mV, descarta entre el **82 % y el 97 %** de las oscilaciones que un sistema basado solo en el movimiento contaría como temblor. Es la evidencia principal del trabajo.
3. **θ = 30 mV no discrimina**: queda por debajo del basal de la señal (medianas de 18 a 116 mV), así que el resultado casi iguala al del movimiento solo.
4. **El nivel basal cambia mucho entre personas** (de 18 a 116 mV de mediana). **Un umbral fijo en mV no sirve para todos**: hay que calibrarlo para cada persona.
5. **La saturación del AD8232 es real** (11,4 % de P1) e inflaba las detecciones: la mitad de las de P1 con 400 mV se debían a ella.

---

## 6. Qué hay que hacer con el EMG

En orden de prioridad.

### 6.1 Calibrar el umbral para cada participante (lo más importante)
No usar un θ fijo. Al inicio de cada sesión:
1. Registrar **~10 s con el brazo relajado** → nivel basal `RMS_reposo` (mediana).
2. Registrar **~3–5 s con el puño apretado** (contracción voluntaria máxima) → `RMS_max`.
3. Fijar θ relativo, por ejemplo `θ = RMS_reposo + k · (RMS_max − RMS_reposo)` con k ≈ 0,1–0,2, o `θ = RMS_reposo + 3·DE_reposo`. Guardar θ y las dos referencias **con la sesión**.
4. Para comparar entre personas, reportar el RMS **normalizado** (% de la contracción máxima).

Esto también se puede probar **ya, sobre el dataset**, tomando el percentil bajo de cada paciente como basal. Si se hace, hay que declararlo como análisis posterior.

### 6.2 Subir la frecuencia de muestreo del EMG
Hoy el AD8232 se muestrea a **50 Hz**. La energía del EMG de superficie está entre ~20 y 450 Hz, así que a 50 Hz la señal queda **submuestreada (aliasing)**: lo que se mide es una aproximación de la envolvente, no el EMG. Propuesta:
- Muestrear el EMG a **≥ 1 kHz** en el ESP32 (con un timer o una tarea aparte del loop de 50 Hz).
- Calcular en el nodo el RMS o la envolvente (rectificar más un pasa-bajas de ~5–10 Hz) y **enviar solo eso a 50 Hz**. El MQTT y el servidor no cambian.
- Con el **MyoWare 2.0**, si se compra, usar su salida **ENV** (envolvente), que ya viene lista para muestrear lento.

### 6.3 Detectar electrodos sueltos y saturación en el nodo
- Conectar **LO+ y LO−** del AD8232 a dos GPIO y enviar un flag `lead_off` en el JSON. Descartar esas ventanas en el servidor.
- Enviar un flag `saturado` cuando la señal cruda pegue en 0 o 4.095 del ADC (o RMS ≥ 1.500 mV), en vez de filtrarlo después.

### 6.4 Coherencia de frecuencia EMG–movimiento
El temblor parkinsoniano produce **ráfagas musculares rítmicas a la misma frecuencia** que la oscilación. Con la envolvente del EMG (6.2) se puede calcular su frecuencia dominante (`f_emg`) y exigir `|f_emg − f_acc| < 1 Hz`. Una versión antigua del procesador ya calculaba `f_ecg`; se quitó porque, a 50 Hz y sin envolvente, daba basura. Con 6.2 vuelve a tener sentido. Es un criterio más fuerte que un simple umbral de amplitud.

### 6.5 Antes de la próxima toma de datos
- Poner un **`patient_id` distinto por participante**: desde el panel o por MQTT, no fijo en el firmware.
- **Marcar el inicio y el fin de cada tarea** (un botón en el panel que escriba un evento en InfluxDB) para poder analizar por tarea: reposo, postura, acción y funcional.
- Registrar **voluntarios sanos** como grupo de control.
- Si es posible, valoración de un especialista (ítems **3.17 y 3.18 de la MDS-UPDRS**) en la misma sesión, para validar P_T.
- Hacer la **verificación en banco** que falta: 30 s quieto y 30 s oscilando, ×3, anotando la hora. No hay registros de ella en la base.

### 6.6 Panel web
El porcentaje de "tiempo con temblor" del panel sigue el **estado preliminar del nodo** (umbral de 30 mV y reglas de movimiento), **no** la detección del servidor. Hay que hacer que el panel use el `tremor` del servidor y que la intensidad y el semáforo sean un promedio de la sesión, no el último instante.

---

## 7. Cómo correrlo

**Servidor (Raspberry Pi, `/home/pi/parkinson-monitor`):**
```bash
ssh pi@<ip-raspberry>
cd ~/parkinson-monitor
source venv/bin/activate
python app.py            # panel en http://<ip-raspberry>:5000
bash update.sh           # reinicia el servidor (no hace git pull)
```
El umbral está en `processor.py`, en la función `calcular_features` (`muscle_active = rms > 30.0`).

**Exportar el dataset de nuevo:**
```bash
cd ~/parkinson-monitor
./venv/bin/python scripts/exportar_piloto.py --db parkinson                       # todo
./venv/bin/python scripts/exportar_piloto.py --db parkinson --desde 2026-09-01    # desde una fecha
# luego, desde el PC:
scp pi@<ip-raspberry>:~/parkinson-monitor/piloto_features.csv .
```
> Dentro de `scripts/`, el script no encuentra `config.py` por sí solo; por eso se le pasa `--db parkinson`. También se puede copiar junto a `config.py` y correrlo sin ese argumento.

**Firmware:** abrir `firmware/MPU_ECG_MQTT_FINAL/MPU_ECG_MQTT_FINAL.ino` en Arduino IDE (placa ESP32, librería PubSubClient), poner `SSID`, `PASS` y `MQTT_HOST` (la IP de la RPi), y cargar. Al arrancar, dejar el sensor **quieto 5 s** para la calibración.

---

## 8. Reglas del trabajo

- **Los datos no se modifican.** Todo lo que se reporte sale del CSV. Si un resultado no gusta, se explica en la discusión; no se ajusta el dato.
- Cualquier umbral o criterio decidido después de ver los datos se declara como tal.
- Se reportan ambos umbrales (400 y 30 mV) hasta que exista la calibración por persona.
