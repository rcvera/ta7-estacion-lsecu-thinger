/*
  Trabajo autónomo 7 - Estación de práctica de Lengua de Señas (proyecto PIENSA / LSECU)
  Grupo 3 - Thinger.io + ESP32 (38 pines)
*/

#define THINGER_SERIAL_DEBUG   // muestra la conexión con Thinger en el monitor (se puede comentar al final)
#include <ThingerESP32.h>
#include <DHT.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include "secrets.h"

// ---------- Pines ----------
#define PIN_DHT       4
#define PIN_LDR       34
#define PIN_TRIG      26
#define PIN_ECHO      27
#define PIN_LED_ROJO  25
#define PIN_LED_VERDE 33
#define PIN_SERVO     13
#define PIN_SDA       21
#define PIN_SCL       22

// ---------- Tiempos ----------
#define DHT_MS     2000
#define RAPIDO_MS  500
#define LOGICA_MS  1000
#define CONFIG_REINTENTO_MS 5000

// ---------- Histéresis ----------
const float HIST_TEMP = 1.0;   // °C
const int   HIST_LUZ  = 10;    // %

const int PERSIANA_ABIERTA = 90;
const int PERSIANA_CERRADA = 0;

ThingerESP32 thing(THINGER_USER, THINGER_DEVICE, THINGER_CREDENTIAL);
DHT dht(PIN_DHT, DHT11);
LiquidCrystal_I2C lcd(0x27, 16, 2);   // si la pantalla no muestra nada, probar 0x3F
Servo servo;

// ---------- Configuración (propiedad "config" del dispositivo) ----------
struct Config {
  float tempMax = 28.0;   // °C, sobre esto hace demasiado calor
  int   luzMin  = 40;     // %, bajo esto la cámara no ve bien las manos
  int   distMin = 40;     // cm, más cerca no entran las manos en el encuadre
  int   distMax = 90;     // cm, más lejos la cámara no distingue los dedos
} cfg;
bool configLeida = false;

// ---------- Lecturas ----------
float temperatura = NAN, humedad = NAN;
int luz = 0;              // %
float distancia = -1;     // cm, -1 = nadie frente a la estación
String posicion = "Sin usuario";

// ---------- Estado ----------
bool modoAuto = true;
bool ledRojo = false, ledVerde = false, persiana = false;
bool alertaTemp = false, alertaLuz = false;
bool avisoTempPendiente = false, avisoLuzPendiente = false;
int anguloActual = -1;

unsigned long tDht = 0, tRapido = 0, tLogica = 0, tConfig = 0, tAviso = 0;
#define AVISO_REINTENTO_MS 10000   // si el endpoint falla, reintentar cada 10 s

// ---------------------------------------------------------------
void guardarConfig() {
  pson p;
  p["temp_max"] = cfg.tempMax;
  p["luz_min"]  = cfg.luzMin;
  p["dist_min"] = cfg.distMin;
  p["dist_max"] = cfg.distMax;
  thing.set_property("config", p);
  Serial.printf("[CONFIG] Guardada: Tmax %.1f C, luz min %d %%, distancia %d-%d cm\n",
                cfg.tempMax, cfg.luzMin, cfg.distMin, cfg.distMax);
}

void leerConfig() {
  pson p;
  if (!thing.get_property("config", p)) return;   // aún sin conexión: se reintenta
  configLeida = true;
  if (p.is_empty()) {                              // primera vez: crear la propiedad
    Serial.println("[CONFIG] La propiedad no existe, se crea con los valores por defecto");
    guardarConfig();
    return;
  }
  if (!p["temp_max"].is_empty()) cfg.tempMax = p["temp_max"];
  if (!p["luz_min"].is_empty())  cfg.luzMin  = p["luz_min"];
  if (!p["dist_min"].is_empty()) cfg.distMin = p["dist_min"];
  if (!p["dist_max"].is_empty()) cfg.distMax = p["dist_max"];
  Serial.printf("[CONFIG] Leída de Thinger: Tmax %.1f C, luz min %d %%, distancia %d-%d cm\n",
                cfg.tempMax, cfg.luzMin, cfg.distMin, cfg.distMax);
}

// Un actuador tocado desde el dashboard pasa el sistema a manual
void pasarAManual(const char *quien) {
  if (modoAuto) {
    modoAuto = false;
    Serial.printf("[MODO] MANUAL (cambió %s desde el dashboard)\n", quien);
  }
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  pinMode(PIN_LED_ROJO, OUTPUT);
  pinMode(PIN_LED_VERDE, OUTPUT);
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  digitalWrite(PIN_TRIG, LOW);

  analogSetPinAttenuation(PIN_LDR, ADC_11db);   // rango completo 0-3.3 V
  dht.begin();

  servo.setPeriodHertz(50);
  servo.attach(PIN_SERVO, 500, 2400);

  Wire.begin(PIN_SDA, PIN_SCL);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("Estacion LSECU");
  lcd.setCursor(0, 1); lcd.print("Conectando...");

  thing.add_wifi(WIFI_SSID, WIFI_PASS);

  // ----- Salida: todas las lecturas -----
  thing["lecturas"] >> [](pson &out) {
    out["temperatura"]    = temperatura;
    out["humedad"]        = humedad;
    out["luz"]            = luz;
    out["distancia"]      = distancia;
    out["posicion"]       = posicion.c_str();
    out["alerta"]         = alertaTemp || alertaLuz;
    out["condiciones_ok"] = ledVerde;
    out["modo_auto"]      = modoAuto;
  };

  // ----- Entradas: modo y actuadores -----
  thing["modo_auto"] << [](pson &in) {
    if (in.is_empty()) { in = modoAuto; return; }
    modoAuto = in;
    Serial.printf("[MODO] %s desde el dashboard\n", modoAuto ? "AUTO" : "MANUAL");
  };
  thing["led_rojo"] << [](pson &in) {
    if (in.is_empty()) { in = ledRojo; return; }
    pasarAManual("el LED rojo");
    ledRojo = in;
  };
  thing["led_verde"] << [](pson &in) {
    if (in.is_empty()) { in = ledVerde; return; }
    pasarAManual("el LED verde");
    ledVerde = in;
  };
  thing["persiana"] << [](pson &in) {
    if (in.is_empty()) { in = persiana; return; }
    pasarAManual("la persiana");
    persiana = in;
  };

  // ----- Entradas: configuración (sliders del dashboard) -----
  thing["temp_max"] << [](pson &in) {
    if (in.is_empty()) { in = cfg.tempMax; return; }
    cfg.tempMax = in; guardarConfig();
  };
  thing["luz_min"] << [](pson &in) {
    if (in.is_empty()) { in = cfg.luzMin; return; }
    cfg.luzMin = in; guardarConfig();
  };
  thing["dist_min"] << [](pson &in) {
    if (in.is_empty()) { in = cfg.distMin; return; }
    cfg.distMin = in; guardarConfig();
  };
  thing["dist_max"] << [](pson &in) {
    if (in.is_empty()) { in = cfg.distMax; return; }
    cfg.distMax = in; guardarConfig();
  };
}

void loop() {
  thing.handle();   // mantiene la conexión y atiende al dashboard: nada de delay()

  unsigned long ahora = millis();
  if (!configLeida && ahora - tConfig >= CONFIG_REINTENTO_MS) { tConfig = ahora; leerConfig(); }
  if (ahora - tDht >= DHT_MS)       { tDht = ahora;    leerDHT(); }
  if (ahora - tRapido >= RAPIDO_MS) { tRapido = ahora; leerLuz(); leerDistancia(); }
  if (ahora - tLogica >= LOGICA_MS) {
    tLogica = ahora;
    evaluarAlertas();
    if (modoAuto) controlAutomatico();
    aplicarSalidas();
    enviarAvisosPendientes();
    actualizarLCD();
  }
}

// ---------------------------------------------------------------
void leerDHT() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h)) {
    Serial.println("[DHT11] Error de lectura, se mantiene el último valor");
    return;
  }
  temperatura = t;
  humedad = h;
}

void leerLuz() {
  long suma = 0;
  for (int i = 0; i < 8; i++) suma += analogRead(PIN_LDR);   // promedio contra el ruido
  luz = map(suma / 8, 0, 4095, 0, 100);   // más luz = menos resistencia del LDR = más voltaje
}

void leerDistancia() {
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  unsigned long us = pulseIn(PIN_ECHO, HIGH, 25000);   // 25 ms = unos 4 m
  distancia = (us == 0) ? -1 : us * 0.0343 / 2.0;

  if (distancia < 0 || distancia > 200)   posicion = "Sin usuario";
  else if (distancia < cfg.distMin)        posicion = "Alejate";
  else if (distancia > cfg.distMax)        posicion = "Acercate";
  else                                     posicion = "Posicion OK";
}

// Alertas con histéresis: entran al pasar el límite y salen con un margen
void evaluarAlertas() {
  if (!isnan(temperatura)) {
    if (!alertaTemp && temperatura > cfg.tempMax) {
      alertaTemp = true;  avisoTempPendiente = true;
    } else if (alertaTemp && temperatura <= cfg.tempMax - HIST_TEMP) {
      alertaTemp = false; avisoTempPendiente = true;
    }
  }
  if (!alertaLuz && luz < cfg.luzMin) {
    alertaLuz = true;  avisoLuzPendiente = true;
  } else if (alertaLuz && luz >= cfg.luzMin + HIST_LUZ) {
    alertaLuz = false; avisoLuzPendiente = true;
  }
}

void controlAutomatico() {
  bool usuarioBienUbicado = (posicion == "Posicion OK");
  ledRojo  = alertaTemp || alertaLuz;
  ledVerde = !ledRojo && usuarioBienUbicado;
  persiana = alertaLuz;   // con poca luz se abre la persiana
}

void aplicarSalidas() {
  digitalWrite(PIN_LED_ROJO,  ledRojo  ? HIGH : LOW);
  digitalWrite(PIN_LED_VERDE, ledVerde ? HIGH : LOW);
  int angulo = persiana ? PERSIANA_ABIERTA : PERSIANA_CERRADA;
  if (angulo != anguloActual) {     // escribir solo si cambia, evita temblores del servo
    servo.write(angulo);
    anguloActual = angulo;
  }
}

// Un mensaje por cambio de estado. Si no hay conexión se reintenta en el siguiente ciclo.
void enviarAvisosPendientes() {
  if (!avisoTempPendiente && !avisoLuzPendiente) return;
  if (millis() - tAviso < AVISO_REINTENTO_MS) return;
  tAviso = millis();
  if (avisoTempPendiente) {
    char texto[160];
    if (alertaTemp)
      snprintf(texto, sizeof(texto), "ALERTA estacion LSECU: la temperatura llego a %.1f C (maximo %.1f C). Ventilar el aula.",
               temperatura, cfg.tempMax);
    else
      snprintf(texto, sizeof(texto), "Estacion LSECU: temperatura normal otra vez, %.1f C.", temperatura);
    if (enviarTelegram(texto)) avisoTempPendiente = false;
  }
  if (avisoLuzPendiente) {
    char texto[160];
    if (alertaLuz)
      snprintf(texto, sizeof(texto), "ALERTA estacion LSECU: luz insuficiente, %d %% (minimo %d %%). La camara no distingue bien las manos.",
               luz, cfg.luzMin);
    else
      snprintf(texto, sizeof(texto), "Estacion LSECU: la iluminacion se normalizo, %d %%.", luz);
    if (enviarTelegram(texto)) avisoLuzPendiente = false;
  }
}

bool enviarTelegram(const char *texto) {
  pson data;
  data["texto"] = texto;
  bool ok = thing.call_endpoint("alerta_telegram", data);
  Serial.printf("[TELEGRAM] %s -> %s\n", texto, ok ? "enviado" : "fallo, se reintenta");
  return ok;
}

void actualizarLCD() {
  char l1[17], l2[17];
  if (isnan(temperatura))
    snprintf(l1, sizeof(l1), "T--.- H--%% L%3d%%", luz);
  else
    snprintf(l1, sizeof(l1), "T%4.1f H%2.0f%% L%3d%%", temperatura, humedad, luz);

  if (alertaTemp)                 snprintf(l2, sizeof(l2), "Mucho calor %c   ", modoAuto ? 'A' : 'M');
  else if (alertaLuz)             snprintf(l2, sizeof(l2), "Poca luz    %c   ", modoAuto ? 'A' : 'M');
  else if (distancia < 0 || distancia > 200)
                                  snprintf(l2, sizeof(l2), "Sin usuario %c   ", modoAuto ? 'A' : 'M');
  else                            snprintf(l2, sizeof(l2), "%-11s%4.0f ", posicion.c_str(), distancia);

  lcd.setCursor(0, 0); lcd.print(l1);
  lcd.setCursor(0, 1); lcd.print(l2);
}
