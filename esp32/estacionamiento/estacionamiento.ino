/*
 *  Lo que ESCRIBE en Firebase (es el único dueño de estos campos):
 *    /parking/spots/01..10/sensor      true/false  (¿hay un coche físicamente?)
 *    /parking/status/latido            hora del servidor, cada 1 s
 *    /parking/status/plumillas         {entrada:bool, salida:bool}
 *    /parking/stats                    {entradasHoy:n, dia:"AAAA-MM-DD"}
 *    /parking/commands/gate_/resultado  "ok" | "lleno" | "abierta"
 *
 *  Lo que LEE de Firebase (lo escribe el dashboard):
 *    /parking/spots/01..10/manual      "libre" | "ocupado" | "mantenimiento" (opcional)
 *    /parking/commands/gate_entrada    {trigger:true, timestamp:...}
 *    /parking/commands/gate_salida     {trigger:true, timestamp:...}
 *
 *  Dos "trabajadores" (núcleos del ESP32):
 *    Núcleo 1 -> loop():          sensores, LEDs, botones, servos (no se puede frenar)
 *    Núcleo 0 -> tareas de telemetría, comandos y tickets con conexiones separadas
 *  Así los LEDs no parpadean mientras se espera a Firebase.
 *
 *  Estructura del archivo:
 *   1. LIBRERÍAS
 *   2. CONFIGURACIÓN            <- lo único que se edita
 *   3. ESTADO GLOBAL
 *   4. HARDWARE (mux, sensores, LEDs)
 *   5. LÓGICA DEL ESTACIONAMIENTO
 *   6. FIREBASE (núcleo 0)
 *   7. setup()
 *   8. loop() (núcleo 1)
 *
 *  Librerías a instalar: ESP32Servo y ArduinoJson (versión 7).
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>  
#include <HTTPClient.h>
#include <ArduinoJson.h>       
#include <ESP32Servo.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <time.h>
#include <esp_random.h>
#include "firebase-ca.h"
#if __has_include("firebase-secrets.h")
#include "firebase-secrets.h"
#else
#include "firebase-secrets.example.h"
#endif


// --- 2.1 Red y base de datos ---
const char* DB_URL = "https://park10-iot-31384-default-rtdb.firebaseio.com";
const char* FIREBASE_API_KEY = "AIzaSyDd_rPGpKggWBjgFsJFJsc9SrjQY0Dt_6c";

// --- 2.2 MUX 1 (LEDs de los lugares 3 a 10) ---
//                          S0  S1  S2  S3
const int MUX1_S[4]    = { 18, 19, 22, 23 };
const int MUX1_SIG     = 32;

// --- 2.3 MUX 2 (LEDs 1 y 2, sensores de cajones y de presencia) ---
//                          S0  S1  S2  S3
const int MUX2_S[4]    = { 13, 12, 14, 27 };
const int MUX2_SIG     = 26;

// --- 2.4 Botones y servos ---
const int PIN_BOTON_ENTRADA = 25;
const int PIN_SERVO_ENTRADA = 33;
const int PIN_BOTON_SALIDA  = 16;
const int PIN_SERVO_SALIDA  = 17;

// --- 2.5 Lugares ---
// El MUX 2 conecta cajones a C4-C13 y presencia de entrada/salida a C14/C15.
const int TOTAL_LUGARES = 10;
const int PRIMER_CANAL_SENSOR = 4;
const int CANAL_IR_ENTRADA = 14;
const int CANAL_IR_SALIDA = 15;
const int I2C_SDA = 21;
const int I2C_SCL = 4;
#ifdef PARK10_C14_EN_ZONA_DE_PASO
constexpr bool C14_EN_ZONA_DE_PASO = PARK10_C14_EN_ZONA_DE_PASO;
#else
constexpr bool C14_EN_ZONA_DE_PASO = false;
#endif
#ifdef PARK10_PIN_PASO_ENTRADA
const int PIN_PASO_ENTRADA = PARK10_PIN_PASO_ENTRADA;
#else
const int PIN_PASO_ENTRADA = -1;
#endif
static_assert(!C14_EN_ZONA_DE_PASO || PIN_PASO_ENTRADA < 0,
              "Selecciona C14 o un GPIO independiente para el detector de paso");

// --- 2.6 Umbrales y tiempos ---
const unsigned long TIEMPO_SALIDA = 3500;
const unsigned long PRESENCIA_ESTABLE_MS = 250;
const unsigned long PASO_LIBRE_MS = 900;
const unsigned long DURACION_AVISO_LCD = 2500;
const unsigned long PERIODO_DATOS = 1000;
const unsigned long PERIODO_COMANDOS  = 1000;     // ms entre revisiones de órdenes
const unsigned long PERIODO_MANUAL    = 2000;     // ms entre revisiones de estados manuales
const int ANG_ABIERTA = 90;
const int ANG_CERRADA = 0;
const int FRAMES_LED  = 15;

// --- 2.7 Zona horaria (CDMX = UTC-6, sin horario de verano) ---
const long ZONA_HORARIA_SEG = -6 * 3600;
const time_t HORA_MINIMA = 1700000000;

// ============================================================
// 3. ESTADO GLOBAL
// ============================================================
// "volatile" = lo leen/escriben dos núcleos a la vez; avisa al compilador que no lo "memorice".
enum EstadoLugar : uint8_t { LIBRE = 0, OCUPADO = 1, MANTENIMIENTO = 2 };
const char* NOMBRE_ESTADO[3] = { "libre", "ocupado", "mantenimiento" };

volatile uint16_t estadoSensores = 0;                             // un bit por sensor
volatile bool sensoresLeidos = false;
bool autoEnEntrada = false;
bool autoEnSalida = false;
LiquidCrystal_I2C* lcd = nullptr;
int estadoLCD = -1;
int libresLCD = -1;
int ocupadosLCD = -1;
unsigned long inicioAvisoLCD = 0;
volatile int8_t estadoManual[TOTAL_LUGARES];                       // -1 = automático, 0/1/2 forzado (núcleo 0 escribe)

volatile bool ordenPendiente[2]    = { false, false };             // [0]=entrada [1]=salida (núcleo 0 -> 1)
volatile int8_t resultadoOrden[2]  = { -1, -1 };                   // -1 sin resultado, 0 ok, 1 lleno, 2 abierta (núcleo 1 -> 0)

struct Plumilla {
  Servo servo;
  volatile bool abierta = false;
  unsigned long tApertura = 0;
  bool botonAntes = false;
};
Plumilla plumaEntrada, plumaSalida;
enum PasoEntrada { ESPERAR_SENSOR_LIBRE, ESPERAR_VEHICULO, ESPERAR_FIN_DEL_PASO };
PasoEntrada pasoEntrada = ESPERAR_SENSOR_LIBRE;
unsigned long cambioZonaPaso = 0;
bool zonaPasoOcupada = false;
bool cambioZonaIniciado = false;

volatile int entradasHoy = 0;
struct TicketEntrada {
  uint64_t numero;
  int lugar;
  time_t hora;
  unsigned long encolado;
};
QueueHandle_t colaTickets = nullptr;
SemaphoreHandle_t candadoToken = nullptr;
String diaContador = "";                 // día al que pertenece entradasHoy
unsigned long ultimoSerial = 0;

// ============================================================
// 4. HARDWARE
// ============================================================
void setMuxCanal(int mux, int canal) {
  const int* pines = (mux == 1) ? MUX1_S : MUX2_S;
  for (int bit = 0; bit < 4; bit++) digitalWrite(pines[bit], (canal >> bit) & 0x01);
}

bool detectarAuto(int canal) {
  setMuxCanal(2, canal);
  delayMicroseconds(30);
  return digitalRead(MUX2_SIG) == LOW;
}

void leerSensores() {
  pinMode(MUX2_SIG, INPUT);
  uint16_t muestra = 0;
  for (int i = 0; i < TOTAL_LUGARES; i++) {
    if (detectarAuto(PRIMER_CANAL_SENSOR + i)) muestra |= 1U << i;
  }
  autoEnEntrada = detectarAuto(CANAL_IR_ENTRADA);
  autoEnSalida = detectarAuto(CANAL_IR_SALIDA);
  estadoSensores = muestra;
  sensoresLeidos = true;
}

// Canal par = LED verde, impar = LED rojo. Lugares 0-1 en MUX2; 2..9 en MUX1.
void encenderLed(int lugar, bool rojo) {
  int mux  = (lugar < 2) ? 2 : 1;
  int base = ((lugar < 2) ? lugar : lugar - 2) * 2;
  int sig  = (mux == 1) ? MUX1_SIG : MUX2_SIG;
  setMuxCanal(mux, base + (rojo ? 1 : 0));
  digitalWrite(sig, HIGH);
  delayMicroseconds(1000);
  digitalWrite(sig, LOW);
}

// ============================================================
// 5. LÓGICA DEL ESTACIONAMIENTO
// ============================================================

// Si el dashboard forzó un estado manda ese; si no, el sensor.
EstadoLugar estadoLugar(int i) {
  if (estadoManual[i] >= 0) return (EstadoLugar)estadoManual[i];
  return (estadoSensores & (1U << i)) ? OCUPADO : LIBRE;
}

int contarLibres() {
  int n = 0;
  for (int i = 0; i < TOTAL_LUGARES; i++) if (estadoLugar(i) == LIBRE) n++;
  return n;
}

void escribirLCD(const char* linea1, const char* linea2) {
  if (!lcd) return;
  lcd->clear();
  lcd->setCursor(0, 0);
  lcd->print(linea1);
  lcd->setCursor(0, 1);
  lcd->print(linea2);
}

void iniciarLCD() {
  Wire.begin(I2C_SDA, I2C_SCL);
  for (uint8_t direccion = 8; direccion < 120; direccion++) {
    Wire.beginTransmission(direccion);
    if (Wire.endTransmission() != 0) continue;
    lcd = new LiquidCrystal_I2C(direccion, 16, 2);
    lcd->init();
    lcd->backlight();
    escribirLCD("Iniciando...", "");
    Serial.printf("LCD I2C detectada en 0x%02X\n", direccion);
    return;
  }
  Serial.println("LCD I2C no detectada (SDA GPIO21, SCL GPIO4)");
}

void avisarLCD(const char* linea1, const char* linea2) {
  escribirLCD(linea1, linea2);
  estadoLCD = 4;
  inicioAvisoLCD = millis();
}

void actualizarLCD() {
  if (!lcd || (estadoLCD == 4 && millis() - inicioAvisoLCD < DURACION_AVISO_LCD)) return;
  const int libres = contarLibres();
  int ocupados = 0;
  for (int i = 0; i < TOTAL_LUGARES; i++) if (estadoLugar(i) == OCUPADO) ocupados++;
  int siguiente = 0;
  if (autoEnEntrada && !plumaEntrada.abierta) siguiente = libres > 0 ? 1 : 2;
  else if (autoEnSalida && !plumaSalida.abierta) siguiente = 3;
  if (siguiente == estadoLCD && (siguiente != 0 || (libres == libresLCD && ocupados == ocupadosLCD))) return;
  estadoLCD = siguiente;
  libresLCD = libres;
  ocupadosLCD = ocupados;
  switch (siguiente) {
    case 1: escribirLCD("AUTO EN ENTRADA", "Pulse boton"); break;
    case 2: escribirLCD("ESTACIONAMIENTO", "LLENO - 0 Libres"); break;
    case 3: escribirLCD("AUTO EN SALIDA", "Pulse boton"); break;
    default:
      char datos[17];
      snprintf(datos, sizeof(datos), "  %-9d%d", libres, ocupados);
      escribirLCD("Libres  Ocupados", datos);
      break;
  }
}

// Devuelve: 0 = abierta, 1 = lleno, 2 = ya abierta, 3 = ticket no encolado.
int abrirPlumilla(bool esEntrada, const char* origen, bool emitirTicket) {
  Plumilla& p = esEntrada ? plumaEntrada : plumaSalida;
  if (p.abierta) return 2;

  if (esEntrada) {
    int lugar = 0;
    while (lugar < TOTAL_LUGARES && estadoLugar(lugar) != LIBRE) lugar++;
    if (lugar == TOTAL_LUGARES) {
      Serial.printf("[ENTRADA] DENEGADA (%s): lleno\n", origen);
      avisarLCD("ACCESO DENEGADO", "Sin lugares");
      return 1;
    }
    if (emitirTicket) {
      const TicketEntrada ticket = {
        (uint64_t(esp_random()) << 32) | esp_random(), lugar, time(nullptr), millis()
      };
      if (!colaTickets || xQueueSend(colaTickets, &ticket, 0) != pdTRUE) {
        Serial.println("No se pudo poner el ticket en la cola");
        avisarLCD("TICKET NO LISTO", "Intente de nuevo");
        return 3;
      }
    }
    entradasHoy++;
    Serial.printf("[ENTRADA] Turno #%d (%s)\n", (int)entradasHoy, origen);
    char turno[17];
    snprintf(turno, sizeof(turno), "Turno #%d Pase", (int)entradasHoy);
    avisarLCD("BIENVENIDO!", turno);
    pasoEntrada = C14_EN_ZONA_DE_PASO && autoEnEntrada
      ? ESPERAR_FIN_DEL_PASO
      : ESPERAR_SENSOR_LIBRE;
    cambioZonaIniciado = false;
  } else {
    Serial.printf("[SALIDA] Abierta (%s)\n", origen);
    avisarLCD("BUEN VIAJE!", "Abriendo salida");
  }
  p.abierta = true;
  p.tApertura = millis();
  p.servo.write(ANG_ABIERTA);
  return 0;
}

void cerrarPlumilla(Plumilla& pluma, const char* nombre) {
  pluma.abierta = false;
  pluma.servo.write(ANG_CERRADA);
  Serial.printf("[%s] Plumilla cerrada\n", nombre);
}

void revisarPasoEntrada() {
  if (!plumaEntrada.abierta || (!C14_EN_ZONA_DE_PASO && PIN_PASO_ENTRADA < 0)) return;
  const bool ocupado = C14_EN_ZONA_DE_PASO ? autoEnEntrada : digitalRead(PIN_PASO_ENTRADA) == LOW;
  const unsigned long ahora = millis();
  if (!cambioZonaIniciado || ocupado != zonaPasoOcupada) {
    zonaPasoOcupada = ocupado;
    cambioZonaPaso = ahora;
    cambioZonaIniciado = true;
  }
  const unsigned long estable = ahora - cambioZonaPaso;
  switch (pasoEntrada) {
    case ESPERAR_SENSOR_LIBRE:
      if (!ocupado && estable >= PRESENCIA_ESTABLE_MS) pasoEntrada = ESPERAR_VEHICULO;
      break;
    case ESPERAR_VEHICULO:
      if (ocupado && estable >= PRESENCIA_ESTABLE_MS) pasoEntrada = ESPERAR_FIN_DEL_PASO;
      break;
    case ESPERAR_FIN_DEL_PASO:
      if (!ocupado && !autoEnEntrada && estable >= PASO_LIBRE_MS) {
        cerrarPlumilla(plumaEntrada, "ENTRADA");
      }
      break;
  }
}

void revisarBoton(int pin, Plumilla& p, bool esEntrada) {
  bool actual = (digitalRead(pin) == LOW);
  if (actual && !p.botonAntes) {
    if (esEntrada ? autoEnEntrada : autoEnSalida) {
      abrirPlumilla(esEntrada, "boton", esEntrada);
    } else {
      Serial.printf("Boton %s: sin auto en C%d\n", esEntrada ? "entrada" : "salida",
                    esEntrada ? CANAL_IR_ENTRADA : CANAL_IR_SALIDA);
    }
  }
  p.botonAntes = actual;
}

// Órdenes que dejó el núcleo 0 (vienen del dashboard)
void revisarOrdenes() {
  for (int k = 0; k < 2; k++) {
    if (ordenPendiente[k]) {
      ordenPendiente[k] = false;
      resultadoOrden[k] = abrirPlumilla(k == 0, "dashboard", false);
    }
  }
}

// "AAAA-MM-DD" de hoy, o "" si todavía no hay hora de internet
String diaHoy() {
  struct tm t;
  if (!getLocalTime(&t, 0)) return "";
  char buf[11];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &t);
  return String(buf);
}

// Si cambió el día, el contador vuelve a 0
void revisarNuevoDia() {
  String hoy = diaHoy();
  if (hoy == "") return;
  if (diaContador == "") diaContador = hoy;
  else if (hoy != diaContador) { diaContador = hoy; entradasHoy = 0; }
}

// ============================================================
// 6. FIREBASE (corre en el núcleo 0)
// ============================================================
WiFiClientSecure clienteTLS;
String tokenFirebase;
unsigned long inicioToken = 0;

void guardarTokenFirebase(const String& token) {
  if (candadoToken) xSemaphoreTake(candadoToken, portMAX_DELAY);
  tokenFirebase = token;
  if (candadoToken) xSemaphoreGive(candadoToken);
}

String copiarTokenFirebase() {
  xSemaphoreTake(candadoToken, portMAX_DELAY);
  String token = tokenFirebase;
  xSemaphoreGive(candadoToken);
  return token;
}

void registrarErrorHTTP(const char* operacion, int codigo) {
  if (codigo < 0) {
    char errorTLS[120] = "";
    clienteTLS.lastError(errorTLS, sizeof(errorTLS));
    Serial.printf("Firebase %s: %s (%d), TLS: %s\n", operacion,
                  HTTPClient::errorToString(codigo).c_str(), codigo, errorTLS);
  } else {
    Serial.printf("Firebase %s: HTTP %d\n", operacion, codigo);
  }
}

void iniciarSincronizacionHora() {
  configTime(ZONA_HORARIA_SEG, 0, "time.google.com", "time.cloudflare.com", "pool.ntp.org");
}

bool autenticarFirebase() {
  if (!tokenFirebase.isEmpty() && millis() - inicioToken < 55UL * 60 * 1000) return true;
  if (!FIREBASE_EMAIL[0] || !FIREBASE_PASSWORD[0]) return false;

  const String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FIREBASE_API_KEY;
  HTTPClient http;
  http.setReuse(false);
  http.setConnectTimeout(10000);
  if (!http.begin(clienteTLS, url)) return false;
  http.setTimeout(15000);
  http.addHeader("Content-Type", "application/json");
  JsonDocument solicitud;
  solicitud["email"] = FIREBASE_EMAIL;
  solicitud["password"] = FIREBASE_PASSWORD;
  solicitud["returnSecureToken"] = true;
  String cuerpo;
  serializeJson(solicitud, cuerpo);
  const int codigo = http.POST(cuerpo);
  JsonDocument respuesta;
  if (codigo == 200 && !deserializeJson(respuesta, http.getString())) {
    guardarTokenFirebase(respuesta["idToken"] | "");
    inicioToken = millis();
    if (!tokenFirebase.isEmpty()) Serial.println("Firebase: sesion del ESP32 lista");
  } else {
    guardarTokenFirebase("");
    registrarErrorHTTP("Auth", codigo);
  }
  http.end();
  clienteTLS.stop();
  return !tokenFirebase.isEmpty();
}

// Una petición a Firebase. Devuelve el código HTTP (200 = bien). Si pasas "respuesta", la llena.
int enviarFirebase(WiFiClientSecure& cliente, const String& token, const char* metodo,
                   const String& ruta, const String& cuerpo, String* respuesta,
                   HTTPClient* conexion = nullptr) {
  if (token.isEmpty()) return 401;
  HTTPClient temporal;
  HTTPClient& http = conexion ? *conexion : temporal;
  http.setReuse(conexion != nullptr);
  http.setConnectTimeout(8000);
  http.setTimeout(10000);
  if (!http.begin(cliente, String(DB_URL) + ruta + ".json?auth=" + token)) return -1;
  http.addHeader("Content-Type", "application/json");
  int codigo = (strcmp(metodo, "GET") == 0) ? http.GET() : http.sendRequest(metodo, cuerpo);
  if (codigo == 200 && (respuesta || conexion)) {
    String datos = http.getString();
    if (respuesta) *respuesta = datos;
  }
  http.end();
  if (!conexion || codigo != 200) cliente.stop();
  return codigo;
}

int firebase(const char* metodo, const String& ruta, const String& cuerpo = "", String* respuesta = nullptr) {
  const int codigo = enviarFirebase(clienteTLS, tokenFirebase, metodo, ruta, cuerpo, respuesta);
  if (codigo == 401) guardarTokenFirebase("");
  return codigo;
}

String clave2(int i) { char b[3]; snprintf(b, sizeof(b), "%02d", i + 1); return String(b); }  // 0 -> "01"

bool publicarTicket(const TicketEntrada& ticket, WiFiClientSecure& cliente, const String& token) {
  char folio[24];
  snprintf(folio, sizeof(folio), "ET-%llu", (unsigned long long)ticket.numero);
  JsonDocument datos;
  JsonObject registro = datos[String("tickets/") + folio].to<JsonObject>();
  registro["id"] = String("#") + folio;
  registro["spot"] = clave2(ticket.lugar);
  registro["status"] = "UNPAID";
  registro["hourlyRate"] = 20;
  registro["createdFrom"] = "esp32_entry";
  if (ticket.hora >= HORA_MINIMA) {
    registro["entryTime"] = int64_t(ticket.hora) * 1000;
  } else {
    registro["entryTime"].to<JsonObject>()[".sv"] = "timestamp";
  }
  JsonObject orden = datos[String("print_jobs/") + folio].to<JsonObject>();
  orden["state"] = "pending";
  orden["ticket"] = registro;
  String cuerpo;
  serializeJson(datos, cuerpo);
  bool publicado = enviarFirebase(cliente, token, "PATCH", "/parking", cuerpo, nullptr) == 200;
  if (!publicado) {
    String respuesta;
    publicado = enviarFirebase(cliente, token, "GET", String("/parking/print_jobs/") + folio,
                               "", &respuesta) == 200 && respuesta != "null";
  }
  if (publicado) {
    Serial.printf("Ticket %s publicado en %lu ms\n", folio, millis() - ticket.encolado);
  }
  return publicado;
}

void tareaTickets(void*) {
  WiFiClientSecure cliente;
  cliente.setCACert(FIREBASE_CA_CERTIFICATES);
  cliente.setHandshakeTimeout(12);
  TicketEntrada ticket;
  for (;;) {
    if (xQueuePeek(colaTickets, &ticket, portMAX_DELAY) != pdTRUE) continue;
    const String token = copiarTokenFirebase();
    if (WiFi.status() != WL_CONNECTED || token.isEmpty()) {
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    if (publicarTicket(ticket, cliente, token)) {
      xQueueReceive(colaTickets, &ticket, 0);
    } else {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }
}

void tareaDatos(void*) {
  WiFiClientSecure cliente;
  cliente.setCACert(FIREBASE_CA_CERTIFICATES);
  cliente.setHandshakeTimeout(12);
  HTTPClient conexion;
  int ultimoCodigo = 200;
  for (;;) {
    const unsigned long inicio = millis();
    const String token = copiarTokenFirebase();
    if (WiFi.status() == WL_CONNECTED && !token.isEmpty() && sensoresLeidos) {
      const uint16_t muestra = estadoSensores;
      JsonDocument datos;
      for (int i = 0; i < TOTAL_LUGARES; i++) {
        datos[String("spots/") + clave2(i) + "/sensor"] = (muestra & (1U << i)) != 0;
      }
      datos["status/plumillas/entrada"] = plumaEntrada.abierta;
      datos["status/plumillas/salida"] = plumaSalida.abierta;
      datos["status/latido"].to<JsonObject>()[".sv"] = "timestamp";
      String cuerpo;
      serializeJson(datos, cuerpo);
      const int codigo = enviarFirebase(cliente, token, "PATCH", "/parking", cuerpo, nullptr, &conexion);
      if (codigo != ultimoCodigo && codigo != 200) Serial.printf("Firebase datos: HTTP %d\n", codigo);
      ultimoCodigo = codigo;
    } else {
      cliente.stop();
    }
    const unsigned long transcurrido = millis() - inicio;
    vTaskDelay(pdMS_TO_TICKS(transcurrido < PERIODO_DATOS ? PERIODO_DATOS - transcurrido : 100));
  }
}

void tareaFirebase(void*) {
  clienteTLS.setCACert(FIREBASE_CA_CERTIFICATES);
  clienteTLS.setHandshakeTimeout(12);
  if (!FIREBASE_EMAIL[0] || !FIREBASE_PASSWORD[0]) {
    Serial.println("Firebase: configura la cuenta del ESP32 en firebase-secrets.h");
  }

  int  entradasEnv = -1;
  bool contadorRestaurado = false;
  unsigned long tComandos = 0, tManual = 0, tHora = 0;
  bool redConectada = false;
  bool horaAnunciada = false;

  for (;;) {
    // --- Sin WiFi: reintentar y esperar ---
    if (WiFi.status() != WL_CONNECTED) {
      redConectada = false;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!redConectada) {
      redConectada = true;
      tHora = millis();
      iniciarSincronizacionHora();
      Serial.println("WiFi conectado; sincronizando hora para Firebase");
    }
    if (time(nullptr) < HORA_MINIMA) {
      if (millis() - tHora >= 30000) {
        Serial.println("Firebase: esperando respuesta de los servidores de hora");
        tHora = millis();
        iniciarSincronizacionHora();
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!horaAnunciada) {
      Serial.println("Firebase: reloj sincronizado");
      horaAnunciada = true;
    }
    if (!autenticarFirebase()) { vTaskDelay(pdMS_TO_TICKS(5000)); continue; }
    unsigned long ahora = millis();

    // --- D. Contador del día: restaurarlo tras un reinicio, y subirlo cuando cambia ---
    String hoy = diaHoy();
    if (hoy != "") {
      if (!contadorRestaurado) {
        String r;
        if (firebase("GET", "/parking/stats", "", &r) == 200) {
          JsonDocument d;
          if (!deserializeJson(d, r) && d["dia"] == hoy) entradasHoy = d["entradasHoy"] | 0;
          contadorRestaurado = true;
        }
      } else if (entradasEnv != entradasHoy) {
        int n = entradasHoy;
        String j = "{\"entradasHoy\":" + String(n) + ",\"dia\":\"" + diaContador + "\"}";
        if (firebase("PATCH", "/parking/stats", j) == 200) entradasEnv = n;
      }
    }

    // --- E. Leer órdenes de plumilla del dashboard ---
    if (ahora - tComandos >= PERIODO_COMANDOS) {
      tComandos = ahora;
      String r;
      if (firebase("GET", "/parking/commands", "", &r) == 200) {
        JsonDocument d;
        if (!deserializeJson(d, r)) {
          const char* nombres[2] = { "gate_entrada", "gate_salida" };
          for (int k = 0; k < 2; k++) {
            if (d[nombres[k]]["trigger"] == true && !ordenPendiente[k]) {
              const int64_t timestamp = d[nombres[k]]["timestamp"] | int64_t(0);
              const int64_t antiguedad = int64_t(time(nullptr)) * 1000 - timestamp;
              const int codigo = firebase("PATCH", String("/parking/commands/") + nombres[k], "{\"trigger\":false}");
              if (codigo == 200 && antiguedad >= -5000 && antiguedad <= 15000) ordenPendiente[k] = true;
            }
          }
        }
      }
    }

    // --- F. Devolver el resultado de una orden ya ejecutada ---
    for (int k = 0; k < 2; k++) {
      if (resultadoOrden[k] >= 0) {
        const char* txt[3] = { "ok", "lleno", "abierta" };
        String j = String("{\"resultado\":\"") + txt[resultadoOrden[k]] + "\"}";
        if (firebase("PATCH", String("/parking/commands/") + (k == 0 ? "gate_entrada" : "gate_salida"), j) == 200)
          resultadoOrden[k] = -1;
      }
    }

    // --- G. Leer estados manuales de los lugares (mantenimiento, etc.) ---
    if (ahora - tManual >= PERIODO_MANUAL) {
      tManual = ahora;
      String r;
      if (firebase("GET", "/parking/spots", "", &r) == 200) {
        JsonDocument d;
        if (!deserializeJson(d, r)) {
          for (int i = 0; i < TOTAL_LUGARES; i++) {
            const char* m = d[clave2(i)]["manual"] | "";
            int8_t nuevo = -1;
            for (int k = 0; k < 3; k++) if (strcmp(m, NOMBRE_ESTADO[k]) == 0) nuevo = k;
            estadoManual[i] = nuevo;
          }
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ============================================================
// 7. SETUP
// ============================================================
void conectarWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println("Conectando a WiFi en segundo plano");
}

void setup() {
  Serial.begin(115200);
  iniciarLCD();

  for (int b = 0; b < 4; b++) { pinMode(MUX1_S[b], OUTPUT); pinMode(MUX2_S[b], OUTPUT); }
  pinMode(MUX1_SIG, OUTPUT);
  pinMode(PIN_BOTON_ENTRADA, INPUT_PULLUP);
  pinMode(PIN_BOTON_SALIDA,  INPUT_PULLUP);
  if (PIN_PASO_ENTRADA >= 0) pinMode(PIN_PASO_ENTRADA, INPUT_PULLUP);
  if (C14_EN_ZONA_DE_PASO) Serial.println("[ENTRADA] Detector de paso en C14");
  else if (PIN_PASO_ENTRADA < 0) Serial.println("[ENTRADA] Detector de paso sin configurar");

  for (int i = 0; i < TOTAL_LUGARES; i++) estadoManual[i] = -1;

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  plumaEntrada.servo.setPeriodHertz(50);
  plumaSalida.servo.setPeriodHertz(50);
  plumaEntrada.servo.attach(PIN_SERVO_ENTRADA, 500, 2400);
  plumaSalida.servo.attach(PIN_SERVO_SALIDA, 500, 2400);
  // Al reiniciar, conserva el paso libre si el detector ya ve un vehículo.
  const bool pasoOcupado = C14_EN_ZONA_DE_PASO ? detectarAuto(CANAL_IR_ENTRADA)
    : (PIN_PASO_ENTRADA >= 0 && digitalRead(PIN_PASO_ENTRADA) == LOW);
  if (pasoOcupado) {
    plumaEntrada.abierta = true;
    if (C14_EN_ZONA_DE_PASO) pasoEntrada = ESPERAR_FIN_DEL_PASO;
    plumaEntrada.servo.write(ANG_ABIERTA);
  } else {
    plumaEntrada.servo.write(ANG_CERRADA);
  }
  plumaSalida.servo.write(ANG_CERRADA);

  conectarWiFi();
  colaTickets = xQueueCreate(32, sizeof(TicketEntrada));
  candadoToken = xSemaphoreCreateMutex();

  // Lanza el "segundo trabajador" en el núcleo 0 (loop() ya corre en el núcleo 1)
  xTaskCreatePinnedToCore(tareaFirebase, "firebase", 16384, NULL, 1, nullptr, 0);
  if (!candadoToken ||
      xTaskCreatePinnedToCore(tareaDatos, "datos", 12288, nullptr, 1, nullptr, 0) != pdPASS) {
    Serial.println("No se pudo iniciar el envío periódico de datos");
  }
  if (!colaTickets || !candadoToken ||
      xTaskCreatePinnedToCore(tareaTickets, "tickets", 12288, nullptr, 2, nullptr, 0) != pdPASS) {
    if (colaTickets) vQueueDelete(colaTickets);
    colaTickets = nullptr;
    Serial.println("No se pudo inicializar la cola de tickets");
  }

  Serial.println("=== ESTACIONAMIENTO LISTO ===");
}

// ============================================================
// 8. LOOP (núcleo 1): nunca espera a internet
// ============================================================
void loop() {
  leerSensores();
  revisarBoton(PIN_BOTON_ENTRADA, plumaEntrada, true);
  revisarBoton(PIN_BOTON_SALIDA,  plumaSalida,  false);
  revisarOrdenes();                                   // órdenes del dashboard
  revisarPasoEntrada();
  if (plumaSalida.abierta && millis() - plumaSalida.tApertura >= TIEMPO_SALIDA) {
    cerrarPlumilla(plumaSalida, "SALIDA");
  }
  revisarNuevoDia();
  actualizarLCD();

  if (millis() - ultimoSerial >= 2500) {
    ultimoSerial = millis();
    Serial.print("C4-C13 (0=Libre 1=Ocupado 2=Mant): ");
    for (int i = 0; i < TOTAL_LUGARES; i++) { Serial.print((int)estadoLugar(i)); Serial.print(" "); }
    Serial.printf("| Libres: %d | C14 entrada: %d | C15 salida: %d | LCD: %s | WiFi: %s\n",
                  contarLibres(), autoEnEntrada, autoEnSalida, lcd ? "detectada" : "sin detectar",
                  WiFi.status() == WL_CONNECTED ? "ok" : "caido");
  }

  // Barrido de LEDs (persistencia de visión): rojo si ocupado o en mantenimiento
  setMuxCanal(2, 0);
  pinMode(MUX2_SIG, OUTPUT);
  for (int frame = 0; frame < FRAMES_LED; frame++) {
    for (int i = 0; i < TOTAL_LUGARES; i++) encenderLed(i, estadoLugar(i) != LIBRE);
  }
}
