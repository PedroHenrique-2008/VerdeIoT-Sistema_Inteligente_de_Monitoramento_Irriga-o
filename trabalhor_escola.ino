
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <DHT.h>
#include <math.h>

// =====================================================
// VERDEIOT - ESP32-C6
// Mapa: Leaflet + OpenStreetMap
// Localizacao: IPWho.is
// Clima: Open-Meteo
// Irrigacao: automatica e manual
// =====================================================

// ---------------- WIFI ----------------

const char* WIFI_SSID = "U.E. MALAQUIAS RIBEIRO DAMASCENO";
const char* WIFI_PASSWORD = "M@laquias2026";

const char* AP_SSID = "VerdeIoT-Config";
const char* AP_PASSWORD = "pedrohenrique";

// ---------------- PINOS ----------------

#define PIN_SOIL 0
#define PIN_RAIN 1
#define PIN_DHT 2
#define PIN_SOIL_DO 3
#define PIN_RAIN_DO 4

#define PIN_RELAY 5

#define DHT_TYPE DHT22

// Rele normalmente ativo em LOW
#define RELAY_ACTIVE_LOW true

// Direcao inicial do sensor
// false: ADC menor significa mais umidade
const bool SOIL_WET_IS_HIGH = false;
const bool RAIN_WET_IS_HIGH = false;

// ---------------- IRRIGACAO ----------------

// Limites relativos do aprendizado adaptativo
const float SOIL_START_WATERING = 30.0;
const float SOIL_STOP_WATERING = 55.0;

// Tempo maximo de bomba ligada automaticamente
const unsigned long AUTO_MAX_RUN_MS = 20000;

// Intervalo entre ciclos automaticos
const unsigned long AUTO_COOLDOWN_MS = 120000;

// Limite de acionamento manual
const unsigned long MANUAL_MAX_RUN_MS = 30000;

// ---------------- INTERVALOS ----------------

const unsigned long ADC_INTERVAL = 250;
const unsigned long DHT_INTERVAL = 2500;
const unsigned long SERIAL_INTERVAL = 2000;
const unsigned long WIFI_RETRY_INTERVAL = 15000;
const unsigned long SAVE_INTERVAL = 60000;

const uint8_t FILTER_SIZE = 8;
const int MIN_ADAPTIVE_SPAN = 100;

// ---------------- OBJETOS ----------------

DHT dht(PIN_DHT, DHT_TYPE);
WebServer server(80);
Preferences preferences;

// =====================================================
// VARIAVEIS
// =====================================================

int soilRaw = 0;
int rainRaw = 0;

int soilDigital = -1;
int rainDigital = -1;

int soilMin = -1;
int soilMax = -1;

int rainMin = -1;
int rainMax = -1;

float soilPercent = NAN;
float rainPercent = NAN;

float temperature = NAN;
float airHumidity = NAN;

bool soilReady = false;
bool rainReady = false;
bool dhtOK = false;

bool pumpOn = false;
bool automaticMode = false; // inicia em modo manual por seguranca
bool adaptiveChanged = false;
bool apStarted = false;
bool wifiWasConnected = false;

String pumpMessage = "Bomba desligada";

unsigned long pumpStartedAt = 0;
unsigned long lastAutoCycle = 0;

unsigned long lastADC = 0;
unsigned long lastDHT = 0;
unsigned long lastSerial = 0;
unsigned long lastWiFiAttempt = 0;
unsigned long lastSave = 0;

// =====================================================
// FILTRO DE MEDIA MOVEL
// =====================================================

struct MovingAverage {
  int values[FILTER_SIZE] = {};
  uint8_t index = 0;
  uint8_t count = 0;
  long sum = 0;

  int update(int value) {
    if (count == FILTER_SIZE) {
      sum -= values[index];
    } else {
      count++;
    }

    values[index] = value;
    sum += value;

    index = (index + 1) % FILTER_SIZE;

    return sum / count;
  }
};

MovingAverage soilFilter;
MovingAverage rainFilter;

// =====================================================
// APRENDIZADO ADAPTATIVO
// =====================================================

void learnRange(int value, int &minimum, int &maximum) {
  if (minimum < 0 || maximum < 0) {
    minimum = value;
    maximum = value;
    adaptiveChanged = true;
    return;
  }

  if (value < minimum) {
    minimum = value;
    adaptiveChanged = true;
  }

  if (value > maximum) {
    maximum = value;
    adaptiveChanged = true;
  }
}

float calculatePercent(
  int value,
  int minimum,
  int maximum,
  bool wetIsHigh
) {
  if (
    minimum < 0 ||
    maximum < 0 ||
    maximum - minimum < MIN_ADAPTIVE_SPAN
  ) {
    return NAN;
  }

  float result =
    ((float)(value - minimum) * 100.0f) /
    (float)(maximum - minimum);

  result = constrain(result, 0.0f, 100.0f);

  if (!wetIsHigh) {
    result = 100.0f - result;
  }

  return result;
}

void updateAdaptive() {
  learnRange(soilRaw, soilMin, soilMax);

  soilPercent = calculatePercent(
    soilRaw,
    soilMin,
    soilMax,
    SOIL_WET_IS_HIGH
  );

  soilReady = !isnan(soilPercent);

  learnRange(rainRaw, rainMin, rainMax);

  rainPercent = calculatePercent(
    rainRaw,
    rainMin,
    rainMax,
    RAIN_WET_IS_HIGH
  );

  rainReady = !isnan(rainPercent);
}

// =====================================================
// ESTADOS DOS SENSORES
// =====================================================

String soilState() {
  if (!soilReady) return "Aprendendo faixa ADC";

  if (soilPercent < 20) return "Muito seco";
  if (soilPercent < 40) return "Seco";
  if (soilPercent < 60) return "Umidade moderada";
  if (soilPercent < 80) return "Umido";

  return "Muito umido";
}

String rainState() {
  if (!rainReady) return "Aprendendo faixa ADC";

  if (rainPercent < 10) return "Sem agua detectada";
  if (rainPercent < 30) return "Pouca agua";
  if (rainPercent < 60) return "Superficie molhada";

  return "Agua detectada";
}

// =====================================================
// MEMORIA
// =====================================================

void loadAdaptive() {
  preferences.begin("verdeiot", false);

  soilMin = preferences.getInt("soilmin", -1);
  soilMax = preferences.getInt("soilmax", -1);

  rainMin = preferences.getInt("rainmin", -1);
  rainMax = preferences.getInt("rainmax", -1);

  preferences.end();

  Serial.println("[MEMORIA] Aprendizado carregado");
}

void saveAdaptive() {
  preferences.begin("verdeiot", false);

  preferences.putInt("soilmin", soilMin);
  preferences.putInt("soilmax", soilMax);

  preferences.putInt("rainmin", rainMin);
  preferences.putInt("rainmax", rainMax);

  preferences.end();

  adaptiveChanged = false;
}

// =====================================================
// LEITURA DOS SENSORES
// =====================================================

void readAnalogSensors() {
  soilRaw = soilFilter.update(analogRead(PIN_SOIL));
  rainRaw = rainFilter.update(analogRead(PIN_RAIN));

  soilDigital = digitalRead(PIN_SOIL_DO);
  rainDigital = digitalRead(PIN_RAIN_DO);

  updateAdaptive();
}

void readDHT() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();

  if (isnan(h) || isnan(t)) {
    dhtOK = false;
    return;
  }

  temperature = t;
  airHumidity = h;
  dhtOK = true;
}

// =====================================================
// RELE E BOMBA
// =====================================================

void setRelay(bool on) {
  pumpOn = on;

  if (RELAY_ACTIVE_LOW) {
    digitalWrite(PIN_RELAY, on ? LOW : HIGH);
  } else {
    digitalWrite(PIN_RELAY, on ? HIGH : LOW);
  }

  pumpStartedAt = on ? millis() : 0;

  pumpMessage = on
    ? "Bomba ligada"
    : "Bomba desligada";
}

void irrigationControl() {
  unsigned long now = millis();

  // MODO MANUAL
  if (!automaticMode) {
    if (
      pumpOn &&
      now - pumpStartedAt >= MANUAL_MAX_RUN_MS
    ) {
      setRelay(false);
      pumpMessage = "Limite de tempo manual atingido";
    }

    return;
  }

  // Sem leitura confiavel, nao irrigar
  if (!soilReady) {
    if (pumpOn) setRelay(false);

    pumpMessage = "Aguardando leitura confiavel";
    return;
  }

  // Bomba ligada
  if (pumpOn) {
    if (
      soilPercent >= SOIL_STOP_WATERING ||
      now - pumpStartedAt >= AUTO_MAX_RUN_MS
    ) {
      setRelay(false);

      lastAutoCycle = now;
      pumpMessage = "Ciclo automatico finalizado";
    }

    return;
  }

  // Intervalo de seguranca
  if (
    lastAutoCycle != 0 &&
    now - lastAutoCycle < AUTO_COOLDOWN_MS
  ) {
    pumpMessage = "Aguardando proximo ciclo";
    return;
  }

  // Solo seco
  if (soilPercent <= SOIL_START_WATERING) {
    setRelay(true);
    pumpMessage = "Irrigacao automatica";
  } else {
    pumpMessage = "Solo sem necessidade de irrigacao";
  }
}

// =====================================================
// WIFI E PONTO DE ACESSO
// =====================================================

void startAP() {
  if (apStarted) return;

  bool result = WiFi.softAP(AP_SSID, AP_PASSWORD);

  if (result) {
    apStarted = true;

    Serial.println("[AP] Rede iniciada");
    Serial.println(AP_SSID);

    Serial.print("[AP] IP: ");
    Serial.println(WiFi.softAPIP());
  }
}

void setupWiFi() {
  // AP + STA: o painel local continua acessivel mesmo sem roteador.
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);

  startAP();

  Serial.println("[WIFI] Iniciando uma unica tentativa de conexao ao roteador");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWiFiAttempt = millis();

  // Espera inicial limitada; nao chama WiFi.begin repetidamente.
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 12000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wifiWasConnected = true;
    Serial.println("[WIFI] Conectado ao roteador");
    Serial.print("[WIFI] IP: ");
    Serial.println(WiFi.localIP());
  } else {
    wifiWasConnected = false;
    Serial.println("[WIFI] Roteador indisponivel; AP local permanece ativo");
    Serial.print("[AP] Acesse: http://");
    Serial.println(WiFi.softAPIP());
  }
}

void maintainWiFi() {
  // O auto-reconnect do core ESP32 cuida das reconexoes.
  // Nao chamar WiFi.begin()/WiFi.config() enquanto a STA conecta:
  // isso evita o erro "sta is connecting, cannot set config".
  bool connectedNow = (WiFi.status() == WL_CONNECTED);

  if (connectedNow && !wifiWasConnected) {
    Serial.println("[WIFI] Conexao com roteador restabelecida");
    Serial.print("[WIFI] IP: ");
    Serial.println(WiFi.localIP());
  } else if (!connectedNow && wifiWasConnected) {
    Serial.println("[WIFI] Roteador desconectado; tentando reconectar automaticamente");
  }

  wifiWasConnected = connectedNow;
}

// =====================================================
// DASHBOARD
// =====================================================

const char INDEX_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html lang="pt-BR">

<head>

<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">

<title>VerdeIoT • Smart Garden</title>

<!-- Leaflet CSS & JS -->
<link rel="stylesheet" href="https://unpkg.com/leaflet@1.9.4/dist/leaflet.css" />
<script src="https://unpkg.com/leaflet@1.9.4/dist/leaflet.js"></script>

<style>

:root {
  color-scheme: dark;
  --sky: #171717;
  --sky-deep: #292929;
  --glass: rgba(28, 28, 28, .82);
  --glass-strong: rgba(38, 38, 38, .94);
  --line: rgba(255, 153, 0, .28);
  --ink: #f5f5f5;
  --muted: #b7b7b7;
  --green: #ff9900;
  --green-dark: #d87900;
  --blue: #ffad33;
  --blue-dark: #e88700;
  --shadow: 0 14px 35px rgba(0, 0, 0, .42);

  /* Variaveis complementares para refinamento UI/UX */
  --bg-deep: #0e0e0e;
  --surface-card: rgba(26, 26, 26, 0.85);
  --surface-card-hover: rgba(34, 34, 34, 0.95);
  --surface-inner: rgba(18, 18, 18, 0.7);
  --accent-glow: rgba(255, 153, 0, 0.22);
  --accent-subtle: rgba(255, 153, 0, 0.08);
  --accent-border: rgba(255, 153, 0, 0.24);
  --accent-border-hover: rgba(255, 153, 0, 0.55);
  --amber-light: #ffc266;
  --amber-bright: #ffad33;
  --amber-base: #ff9900;
  --radius-lg: 24px;
  --radius-md: 16px;
  --radius-sm: 10px;
  --radius-pill: 9999px;
  --transition-fast: 0.18s ease;
  --transition-normal: 0.28s cubic-bezier(0.2, 0.8, 0.2, 1);
}

* {
  box-sizing: border-box;
  margin: 0;
  padding: 0;
}

html {
  min-height: 100%;
  scroll-behavior: smooth;
}

body {
  min-height: 100vh;
  margin: 0;
  padding: 24px 16px 56px;
  color: var(--ink);
  font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "Helvetica Neue", Arial, sans-serif;
  background-color: var(--bg-deep);
  background-image:
    radial-gradient(ellipse at 10% 5%, rgba(255, 153, 0, 0.12) 0%, transparent 35%),
    radial-gradient(ellipse at 90% 12%, rgba(255, 173, 51, 0.09) 0%, transparent 30%),
    radial-gradient(ellipse at 80% 85%, rgba(255, 121, 0, 0.08) 0%, transparent 35%),
    radial-gradient(ellipse at 20% 90%, rgba(255, 153, 0, 0.06) 0%, transparent 30%),
    linear-gradient(160deg, #0a0a0a 0%, #151515 45%, #1e1913 100%);
  background-attachment: fixed;
  line-height: 1.5;
  -webkit-font-smoothing: antialiased;
}

/* Efeito de luz ambiente de fundo */
body::before,
body::after {
  content: "";
  position: fixed;
  z-index: -1;
  pointer-events: none;
  border-radius: 50%;
  filter: blur(80px);
}

body::before {
  width: 420px;
  height: 420px;
  top: 10%;
  right: -120px;
  background: radial-gradient(circle, rgba(255, 153, 0, 0.15) 0%, rgba(255, 153, 0, 0.02) 70%, transparent 80%);
}

body::after {
  width: 360px;
  height: 360px;
  bottom: 5%;
  left: -100px;
  background: radial-gradient(circle, rgba(255, 173, 51, 0.12) 0%, rgba(216, 121, 0, 0.02) 70%, transparent 80%);
}

.container {
  width: min(1140px, 100%);
  margin: 0 auto;
}

/* =====================================================
   CABEÇALHO PRINCIPAL
   ===================================================== */
header.app-header {
  position: relative;
  padding: 26px 30px;
  margin-bottom: 24px;
  border: 1px solid var(--line);
  border-radius: var(--radius-lg);
  background: linear-gradient(135deg, rgba(38, 38, 38, 0.95), rgba(20, 20, 20, 0.88));
  box-shadow: var(--shadow), inset 0 1px 0 rgba(255, 255, 255, 0.07);
  backdrop-filter: blur(20px);
  -webkit-backdrop-filter: blur(20px);
  overflow: hidden;
}

header.app-header::after {
  content: "";
  position: absolute;
  top: 0;
  left: 0;
  right: 0;
  height: 2px;
  background: linear-gradient(90deg, transparent 0%, var(--green) 30%, var(--blue) 70%, transparent 100%);
  opacity: 0.8;
}

.header-top {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 16px;
}

.brand-wrapper {
  display: flex;
  align-items: center;
  gap: 16px;
}

.brand-icon-box {
  width: 52px;
  height: 52px;
  border-radius: 16px;
  background: linear-gradient(135deg, rgba(255, 153, 0, 0.25), rgba(255, 173, 51, 0.08));
  border: 1px solid rgba(255, 153, 0, 0.35);
  display: flex;
  align-items: center;
  justify-content: center;
  box-shadow: 0 4px 18px rgba(255, 153, 0, 0.2);
  flex-shrink: 0;
}

.brand-icon-box svg {
  width: 30px;
  height: 30px;
  fill: none;
  stroke: var(--amber-light);
  stroke-width: 2;
  stroke-linecap: round;
  stroke-linejoin: round;
}

.brand-text h1.logo {
  color: var(--ink);
  font-size: clamp(24px, 4.5vw, 34px);
  font-weight: 800;
  letter-spacing: -0.8px;
  line-height: 1.15;
  display: flex;
  align-items: center;
  gap: 8px;
}

.brand-text h1.logo span.highlight {
  color: var(--green);
  background: linear-gradient(90deg, #ffb347, #ff9900);
  -webkit-background-clip: text;
  -webkit-text-fill-color: transparent;
}

.brand-text p.subtitle {
  color: var(--muted);
  font-size: 13px;
  font-weight: 500;
  letter-spacing: 0.2px;
  margin-top: 4px;
}

.header-telemetry {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 10px;
}

.telemetry-chip {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  padding: 7px 13px;
  border-radius: var(--radius-pill);
  border: 1px solid rgba(255, 153, 0, 0.22);
  background: rgba(255, 153, 0, 0.07);
  color: var(--amber-light);
  font-size: 12px;
  font-weight: 600;
  letter-spacing: 0.3px;
  box-shadow: inset 0 1px 0 rgba(255, 255, 255, 0.04);
}

.telemetry-chip svg {
  width: 14px;
  height: 14px;
  stroke: currentColor;
  stroke-width: 2;
  fill: none;
  flex-shrink: 0;
}

#connection {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  padding: 8px 15px;
  border: 1px solid rgba(255, 153, 0, 0.4);
  border-radius: var(--radius-pill);
  background: linear-gradient(135deg, rgba(255, 153, 0, 0.16), rgba(255, 128, 0, 0.06));
  color: #ffc266;
  font-size: 13px;
  font-weight: 700;
  letter-spacing: 0.2px;
  box-shadow: 0 0 16px rgba(255, 153, 0, 0.15), inset 0 1px 0 rgba(255, 255, 255, 0.06);
}

.status-dot {
  width: 8px;
  height: 8px;
  border-radius: 50%;
  background: var(--green);
  box-shadow: 0 0 10px var(--green);
  animation: pulseDot 2s infinite ease-in-out;
}

@keyframes pulseDot {
  0%, 100% { opacity: 1; transform: scale(1); }
  50% { opacity: 0.45; transform: scale(0.85); }
}

/* =====================================================
   TÍTULOS DE SEÇÃO
   ===================================================== */
.section-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin: 32px 4px 16px;
}

h2.section-title {
  display: flex;
  align-items: center;
  gap: 12px;
  color: var(--ink);
  font-size: 18px;
  font-weight: 800;
  letter-spacing: -0.3px;
  text-transform: uppercase;
  font-size: 15px;
}

h2.section-title::before {
  content: "";
  width: 5px;
  height: 18px;
  border-radius: var(--radius-pill);
  background: linear-gradient(180deg, var(--amber-light), var(--green-dark));
  box-shadow: 0 0 10px rgba(255, 153, 0, 0.45);
}

.section-desc {
  color: var(--muted);
  font-size: 12px;
  font-weight: 500;
}

/* =====================================================
   RESUMO GERAL (KPI CARDS)
   ===================================================== */
.kpi-grid {
  display: grid;
  grid-template-columns: repeat(6, minmax(0, 1fr));
  gap: 12px;
  margin-bottom: 24px;
}

.kpi-card {
  position: relative;
  padding: 16px 14px;
  border-radius: var(--radius-md);
  border: 1px solid rgba(255, 153, 0, 0.18);
  background: linear-gradient(145deg, rgba(32, 32, 32, 0.88), rgba(20, 20, 20, 0.85));
  backdrop-filter: blur(14px);
  -webkit-backdrop-filter: blur(14px);
  box-shadow: 0 8px 22px rgba(0, 0, 0, 0.35);
  display: flex;
  flex-direction: column;
  justify-content: space-between;
  transition: transform var(--transition-fast), border-color var(--transition-fast);
  overflow: hidden;
}

.kpi-card:hover {
  transform: translateY(-2px);
  border-color: rgba(255, 153, 0, 0.4);
}

.kpi-card::before {
  content: "";
  position: absolute;
  top: 0;
  left: 0;
  right: 0;
  height: 2px;
  background: linear-gradient(90deg, transparent, rgba(255, 153, 0, 0.3), transparent);
}

.kpi-top {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 8px;
}

.kpi-label {
  color: var(--muted);
  font-size: 11px;
  font-weight: 700;
  text-transform: uppercase;
  letter-spacing: 0.5px;
}

.kpi-icon {
  width: 28px;
  height: 28px;
  border-radius: 8px;
  background: rgba(255, 153, 0, 0.1);
  display: flex;
  align-items: center;
  justify-content: center;
  color: var(--amber-light);
  flex-shrink: 0;
}

.kpi-icon svg {
  width: 15px;
  height: 15px;
  stroke: currentColor;
  stroke-width: 2;
  fill: none;
}

.kpi-value {
  color: var(--ink);
  font-size: 22px;
  font-weight: 800;
  letter-spacing: -0.6px;
  line-height: 1.2;
}

.kpi-value.highlight {
  color: var(--amber-bright);
}

.kpi-sub {
  margin-top: 5px;
  color: var(--muted);
  font-size: 11px;
  font-weight: 500;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

/* =====================================================
   CARDS DE MONITORAMENTO DOS SENSORES
   ===================================================== */
.sensors-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 18px;
  margin-bottom: 24px;
}

.card {
  position: relative;
  border-radius: var(--radius-lg);
  border: 1px solid var(--accent-border);
  background: linear-gradient(145deg, rgba(34, 34, 34, 0.94), rgba(20, 20, 20, 0.92));
  backdrop-filter: blur(18px);
  -webkit-backdrop-filter: blur(18px);
  box-shadow: var(--shadow), inset 0 1px 0 rgba(255, 255, 255, 0.05);
  padding: 24px;
  overflow: hidden;
  transition: transform var(--transition-normal), box-shadow var(--transition-normal), border-color var(--transition-normal);
}

.card:hover {
  transform: translateY(-3px);
  border-color: var(--accent-border-hover);
  box-shadow: 0 18px 40px rgba(0, 0, 0, 0.5), 0 0 25px rgba(255, 153, 0, 0.12);
}

.card-header-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 18px;
  padding-bottom: 12px;
  border-bottom: 1px solid rgba(255, 255, 255, 0.05);
}

.card-title-group {
  display: flex;
  align-items: center;
  gap: 10px;
}

.card-icon-badge {
  width: 36px;
  height: 36px;
  border-radius: 10px;
  background: rgba(255, 153, 0, 0.12);
  border: 1px solid rgba(255, 153, 0, 0.25);
  display: flex;
  align-items: center;
  justify-content: center;
  color: var(--amber-light);
}

.card-icon-badge svg {
  width: 18px;
  height: 18px;
  stroke: currentColor;
  stroke-width: 2;
  fill: none;
}

.card-heading {
  color: var(--ink);
  font-size: 15px;
  font-weight: 700;
  letter-spacing: -0.2px;
}

.card-tag {
  display: inline-flex;
  align-items: center;
  padding: 4px 10px;
  border-radius: var(--radius-pill);
  font-size: 11px;
  font-weight: 700;
  text-transform: uppercase;
  letter-spacing: 0.5px;
  border: 1px solid rgba(255, 153, 0, 0.3);
  background: rgba(255, 153, 0, 0.08);
  color: var(--amber-light);
}

/* Gauge Circular e Valores */
.gauge-metric-container {
  display: flex;
  align-items: center;
  justify-content: space-around;
  gap: 20px;
  margin: 12px 0 18px;
}

.circular-gauge {
  position: relative;
  width: 130px;
  height: 130px;
  flex-shrink: 0;
}

.circular-gauge svg {
  transform: rotate(-90deg);
  width: 100%;
  height: 100%;
}

.circular-gauge circle.bg {
  fill: none;
  stroke: rgba(255, 255, 255, 0.06);
  stroke-width: 10;
}

.circular-gauge circle.progress {
  fill: none;
  stroke: url(#amberGrad);
  stroke-width: 10;
  stroke-linecap: round;
  stroke-dasharray: 264;
  stroke-dashoffset: 264;
  transition: stroke-dashoffset 0.6s cubic-bezier(0.2, 0.8, 0.2, 1);
  filter: drop-shadow(0 0 6px rgba(255, 153, 0, 0.45));
}

.circular-gauge-content {
  position: absolute;
  top: 0;
  left: 0;
  right: 0;
  bottom: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  text-align: center;
}

.gauge-val {
  font-size: 28px;
  font-weight: 900;
  color: var(--amber-bright);
  letter-spacing: -1px;
  line-height: 1;
}

.gauge-unit {
  font-size: 12px;
  color: var(--muted);
  font-weight: 600;
  margin-top: 2px;
}

.metric-details {
  flex-grow: 1;
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.state-badge-box {
  display: flex;
  flex-direction: column;
  gap: 4px;
}

.state-title {
  color: var(--muted);
  font-size: 11px;
  font-weight: 600;
  text-transform: uppercase;
  letter-spacing: 0.5px;
}

.state-pill {
  display: inline-block;
  padding: 6px 12px;
  border-radius: var(--radius-sm);
  background: rgba(255, 153, 0, 0.12);
  border: 1px solid rgba(255, 153, 0, 0.28);
  color: #ffd285;
  font-size: 13px;
  font-weight: 700;
}

/* Barra Linear */
.bar-wrap {
  margin: 14px 0 10px;
}

.bar-meta {
  display: flex;
  justify-content: space-between;
  font-size: 11px;
  color: var(--muted);
  font-weight: 600;
  margin-bottom: 6px;
}

.bar {
  height: 10px;
  padding: 2px;
  overflow: hidden;
  border: 1px solid rgba(255, 153, 0, 0.25);
  border-radius: var(--radius-pill);
  background: rgba(255, 255, 255, 0.06);
  box-shadow: inset 0 2px 4px rgba(0, 0, 0, 0.5);
}

.fill {
  width: 0%;
  height: 100%;
  border-radius: var(--radius-pill);
  background: linear-gradient(90deg, #ffc266, #ff9900 60%, #e67300);
  box-shadow: 0 0 12px rgba(255, 153, 0, 0.4);
  transition: width 0.5s cubic-bezier(0.2, 0.8, 0.2, 1);
}

/* Painel de telemetria técnica interna */
.tech-telemetry-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
  margin-top: 14px;
  padding-top: 12px;
  border-top: 1px solid rgba(255, 255, 255, 0.05);
}

.tech-chip {
  padding: 8px 10px;
  border-radius: var(--radius-sm);
  background: var(--surface-inner);
  border: 1px solid rgba(255, 255, 255, 0.05);
  display: flex;
  align-items: center;
  justify-content: space-between;
}

.tech-chip span.label {
  color: var(--muted);
  font-size: 11px;
  font-weight: 600;
}

.tech-chip span.val {
  color: var(--amber-light);
  font-size: 12px;
  font-weight: 700;
  font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
}

/* Cards Clima Interno (Temperatura e Umidade) */
.dht-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 18px;
}

.dht-card-body {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin: 10px 0 14px;
}

.dht-display-val {
  color: var(--ink);
  font-size: clamp(34px, 4vw, 42px);
  font-weight: 900;
  letter-spacing: -1.5px;
  line-height: 1;
}

.dht-display-val span.val-num {
  color: var(--amber-bright);
}

.dht-display-val span.unit {
  font-size: 20px;
  font-weight: 600;
  color: var(--muted);
  margin-left: 4px;
}

/* =====================================================
   SEÇÃO CONTROLE INTELIGENTE DA IRRIGAÇÃO
   ===================================================== */
.irrigation-hero-card {
  border: 1px solid rgba(255, 153, 0, 0.35);
  background: linear-gradient(145deg, rgba(38, 38, 38, 0.96), rgba(22, 22, 22, 0.94));
  box-shadow: 0 16px 42px rgba(0, 0, 0, 0.5), 0 0 28px rgba(255, 153, 0, 0.12);
  margin-bottom: 24px;
}

.pump-status-hero {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 16px;
  padding: 18px 22px;
  margin-bottom: 20px;
  border-radius: var(--radius-md);
  background: linear-gradient(135deg, rgba(255, 153, 0, 0.14), rgba(255, 128, 0, 0.05));
  border: 1px solid rgba(255, 153, 0, 0.3);
}

.pump-info-main {
  display: flex;
  align-items: center;
  gap: 16px;
}

.pump-indicator-bulb {
  width: 48px;
  height: 48px;
  border-radius: 14px;
  background: rgba(255, 255, 255, 0.05);
  border: 1px solid rgba(255, 153, 0, 0.25);
  display: flex;
  align-items: center;
  justify-content: center;
  color: var(--muted);
  transition: all var(--transition-normal);
}

.pump-indicator-bulb.active {
  background: linear-gradient(135deg, #ff9900, #ffb347);
  color: #1a0f00;
  box-shadow: 0 0 20px rgba(255, 153, 0, 0.6);
  border-color: #ffc266;
  animation: bulbGlow 1.8s infinite alternate;
}

@keyframes bulbGlow {
  0% { transform: scale(1); filter: brightness(1); }
  100% { transform: scale(1.05); filter: brightness(1.2); }
}

.pump-indicator-bulb svg {
  width: 24px;
  height: 24px;
  stroke: currentColor;
  stroke-width: 2;
  fill: none;
}

.pump-text-state {
  display: flex;
  flex-direction: column;
}

.pump-text-state span.title {
  color: var(--muted);
  font-size: 12px;
  font-weight: 700;
  text-transform: uppercase;
  letter-spacing: 0.6px;
}

.pump-text-state strong#pumpStatus {
  font-size: 24px;
  font-weight: 900;
  letter-spacing: -0.5px;
  color: var(--amber-light);
}

.pump-mode-chip {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  padding: 8px 16px;
  border-radius: var(--radius-pill);
  background: rgba(0, 0, 0, 0.35);
  border: 1px solid rgba(255, 153, 0, 0.25);
  color: var(--ink);
  font-size: 13px;
  font-weight: 600;
}

.pump-mode-chip strong#mode {
  color: var(--amber-bright);
}

/* Mensagem de Estado da Bomba */
.pump-message-alert {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 13px 18px;
  margin-bottom: 20px;
  border-radius: var(--radius-md);
  background: rgba(255, 153, 0, 0.08);
  border: 1px dashed rgba(255, 153, 0, 0.32);
}

.pump-message-alert svg {
  width: 20px;
  height: 20px;
  stroke: var(--amber-light);
  stroke-width: 2;
  fill: none;
  flex-shrink: 0;
}

.pump-message-alert p#pumpMessage {
  color: #ffd899;
  font-size: 13px;
  font-weight: 600;
}

/* Botões de Ação */
.control-buttons-row {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 14px;
  margin-bottom: 20px;
}

button.btn-ctrl {
  position: relative;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 15px 20px;
  border: 1px solid rgba(255, 255, 255, 0.15);
  border-radius: var(--radius-pill);
  font-family: inherit;
  font-size: 14px;
  font-weight: 800;
  letter-spacing: 0.3px;
  cursor: pointer;
  box-shadow: 0 6px 16px rgba(0, 0, 0, 0.35), inset 0 1px 0 rgba(255, 255, 255, 0.2);
  transition: transform 0.15s ease, filter 0.15s ease, box-shadow 0.15s ease;
  overflow: hidden;
}

button.btn-ctrl:hover {
  filter: brightness(1.1) saturate(1.1);
  transform: translateY(-2px);
  box-shadow: 0 10px 22px rgba(0, 0, 0, 0.45);
}

button.btn-ctrl:active {
  transform: translateY(1px);
  box-shadow: 0 3px 8px rgba(0, 0, 0, 0.35);
}

button.btn-ctrl:focus-visible {
  outline: 3px solid var(--amber-bright);
  outline-offset: 3px;
}

button.btn-ctrl svg {
  width: 18px;
  height: 18px;
  stroke: currentColor;
  stroke-width: 2.2;
  fill: none;
  flex-shrink: 0;
}

/* Estilos de Cores dos Botões */
button.btn-auto {
  background: linear-gradient(180deg, #ffb347, #ff9900);
  color: #1a0f00;
  border-color: rgba(255, 173, 51, 0.6);
  box-shadow: 0 6px 18px rgba(255, 153, 0, 0.35), inset 0 1px 0 rgba(255, 255, 255, 0.3);
}

button.btn-on {
  background: linear-gradient(180deg, #ffd180, #ffaa33);
  color: #1a0f00;
  border-color: rgba(255, 187, 85, 0.6);
}

button.btn-off {
  background: linear-gradient(180deg, #525252, #333333);
  color: #f5f5f5;
  border-color: rgba(255, 255, 255, 0.1);
}

button.btn-neutral {
  background: linear-gradient(180deg, #444, #262626);
  color: var(--amber-light);
  border: 1px solid rgba(255, 153, 0, 0.3);
}

button.btn-neutral:hover {
  border-color: rgba(255, 153, 0, 0.6);
}

/* Caixa de Avisos de Segurança */
.safety-rules-box {
  display: flex;
  align-items: flex-start;
  gap: 12px;
  padding: 14px 18px;
  border-radius: var(--radius-md);
  background: rgba(0, 0, 0, 0.3);
  border: 1px solid rgba(255, 255, 255, 0.05);
}

.safety-rules-box svg {
  width: 20px;
  height: 20px;
  stroke: var(--amber-light);
  stroke-width: 2;
  fill: none;
  flex-shrink: 0;
  margin-top: 2px;
}

.safety-text {
  color: var(--muted);
  font-size: 12px;
  line-height: 1.6;
}

.safety-text strong {
  color: var(--ink);
}

/* =====================================================
   SEÇÃO APRENDIZADO ADAPTATIVO
   ===================================================== */
.adaptive-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 16px;
  margin-top: 14px;
}

.adaptive-meter-box {
  padding: 16px 18px;
  border-radius: var(--radius-md);
  background: var(--surface-inner);
  border: 1px solid rgba(255, 153, 0, 0.15);
}

.adaptive-meter-title {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 10px;
  font-size: 12px;
  font-weight: 700;
  color: var(--amber-light);
  text-transform: uppercase;
  letter-spacing: 0.4px;
}

.adaptive-limits {
  display: flex;
  justify-content: space-between;
  margin-bottom: 6px;
  font-size: 12px;
  color: var(--muted);
}

.adaptive-limits span.limit-val {
  color: var(--ink);
  font-weight: 700;
  font-family: ui-monospace, SFMono-Regular, monospace;
}

.adaptive-range-bar {
  height: 8px;
  background: rgba(255, 255, 255, 0.06);
  border-radius: var(--radius-pill);
  overflow: hidden;
  position: relative;
  border: 1px solid rgba(255, 153, 0, 0.2);
}

.adaptive-range-bar-fill {
  position: absolute;
  left: 10%;
  right: 15%;
  height: 100%;
  background: linear-gradient(90deg, #ff9900, #ffc266);
  border-radius: var(--radius-pill);
}

/* =====================================================
   SEÇÃO METEOROLOGIA (OPEN-METEO)
   ===================================================== */
.weather-status-hero {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 15px 18px;
  margin-bottom: 16px;
  border-radius: var(--radius-md);
  background: rgba(255, 153, 0, 0.08);
  border: 1px solid rgba(255, 153, 0, 0.22);
}

.weather-status-hero svg {
  width: 24px;
  height: 24px;
  stroke: var(--amber-light);
  stroke-width: 2;
  fill: none;
  flex-shrink: 0;
}

#weatherStatus {
  color: #ffd899;
  font-size: 14px;
  font-weight: 700;
}

#weatherDays {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(180px, 1fr));
  gap: 12px;
  margin-bottom: 16px;
}

.weather-day {
  padding: 16px 14px;
  border: 1px solid rgba(255, 153, 0, 0.18);
  border-radius: var(--radius-md);
  background: var(--surface-inner);
  box-shadow: inset 0 1px 0 rgba(255, 255, 255, 0.04);
  display: flex;
  flex-direction: column;
  justify-content: space-between;
  gap: 8px;
  transition: transform var(--transition-fast), border-color var(--transition-fast);
}

.weather-day:hover {
  transform: translateY(-2px);
  border-color: rgba(255, 153, 0, 0.38);
}

.weather-day strong {
  color: var(--amber-light);
  font-size: 13px;
  font-weight: 800;
  display: block;
  border-bottom: 1px solid rgba(255, 255, 255, 0.05);
  padding-bottom: 6px;
}

.weather-day p {
  color: var(--muted);
  font-size: 12px;
  line-height: 1.4;
  margin: 2px 0;
}

.weather-day p.condition {
  color: var(--ink);
  font-weight: 600;
}

/* =====================================================
   SEÇÃO LOCALIZAÇÃO E MAPA (LEAFLET)
   ===================================================== */
.location-meta-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 12px;
  margin-bottom: 14px;
}

.location-chip {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 6px 12px;
  border-radius: var(--radius-pill);
  background: var(--surface-inner);
  border: 1px solid rgba(255, 153, 0, 0.18);
  font-size: 12px;
  color: var(--muted);
}

.location-chip strong {
  color: var(--amber-light);
}

#map {
  width: 100%;
  height: 360px;
  border: 2px solid rgba(255, 153, 0, 0.32);
  border-radius: var(--radius-md);
  background: #1f1f1f;
  box-shadow: 0 10px 28px rgba(0, 0, 0, 0.45), inset 0 1px 3px rgba(0, 0, 0, 0.6);
  z-index: 1;
  overflow: hidden;
}

.leaflet-container {
  font-family: inherit;
  background-color: #1a1a1a;
}

.leaflet-bar a {
  background-color: #262626 !important;
  color: #ffad33 !important;
  border-bottom: 1px solid #333 !important;
}

.leaflet-bar a:hover {
  background-color: #333 !important;
  color: #ffc266 !important;
}

.leaflet-popup-content-wrapper {
  background: #242424 !important;
  color: #f5f5f5 !important;
  border: 1px solid rgba(255, 153, 0, 0.3) !important;
  border-radius: 12px !important;
  box-shadow: 0 8px 24px rgba(0, 0, 0, 0.6) !important;
}

.leaflet-popup-tip {
  background: #242424 !important;
}

/* =====================================================
   ESTADO DO SISTEMA & HARDWARE
   ===================================================== */
.sys-info-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 12px;
  margin-top: 10px;
}

.sys-info-card {
  padding: 14px 16px;
  border-radius: var(--radius-md);
  background: var(--surface-inner);
  border: 1px solid rgba(255, 255, 255, 0.05);
  display: flex;
  flex-direction: column;
  gap: 4px;
}

.sys-info-card span.label {
  color: var(--muted);
  font-size: 11px;
  font-weight: 700;
  text-transform: uppercase;
  letter-spacing: 0.5px;
}

.sys-info-card strong {
  color: var(--amber-light);
  font-size: 14px;
  font-weight: 700;
  word-break: break-all;
}

/* =====================================================
   RODAPÉ
   ===================================================== */
footer.app-footer {
  margin-top: 48px;
  padding: 24px 10px;
  border-top: 1px solid rgba(255, 153, 0, 0.18);
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 16px;
}

.footer-brand {
  display: flex;
  align-items: center;
  gap: 10px;
}

.footer-brand span.logo-sub {
  color: var(--ink);
  font-size: 13px;
  font-weight: 700;
}

.footer-desc {
  color: var(--muted);
  font-size: 12px;
}

.footer-meta {
  display: flex;
  align-items: center;
  gap: 14px;
  color: var(--muted);
  font-size: 12px;
}

.footer-pill {
  padding: 4px 10px;
  border-radius: var(--radius-pill);
  background: rgba(255, 153, 0, 0.08);
  border: 1px solid rgba(255, 153, 0, 0.2);
  color: var(--amber-light);
  font-weight: 600;
  font-size: 11px;
}

/* =====================================================
   RESPONSIVIDADE (MOBILE & TABLETS)
   ===================================================== */
@media (max-width: 980px) {
  .kpi-grid {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
  .sys-info-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}

@media (max-width: 768px) {
  body {
    padding: 14px 10px 36px;
  }
  header.app-header {
    padding: 20px 18px;
    border-radius: 20px;
  }
  .header-top {
    flex-direction: column;
    align-items: flex-start;
  }
  .header-telemetry {
    width: 100%;
    justify-content: flex-start;
  }
  .sensors-grid,
  .dht-grid,
  .adaptive-grid {
    grid-template-columns: 1fr;
    gap: 14px;
  }
  .kpi-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 8px;
  }
  .control-buttons-row {
    grid-template-columns: 1fr;
  }
  .card {
    padding: 18px;
    border-radius: 20px;
  }
  #map {
    height: 290px;
  }
  .gauge-metric-container {
    flex-direction: column;
    align-items: center;
  }
}

@media (max-width: 480px) {
  .kpi-grid {
    grid-template-columns: 1fr;
  }
  .sys-info-grid {
    grid-template-columns: 1fr;
  }
  .brand-text h1.logo {
    font-size: 22px;
  }
}

@media (prefers-reduced-motion: reduce) {
  *, *::before, *::after {
    animation-duration: 0.01ms !important;
    animation-iteration-count: 1 !important;
    transition-duration: 0.01ms !important;
    scroll-behavior: auto !important;
  }
}

</style>

</head>

<body>

<!-- Definição de Gradientes SVG Reutilizáveis -->
<svg style="position: absolute; width: 0; height: 0; overflow: hidden;" aria-hidden="true">
  <defs>
    <linearGradient id="amberGrad" x1="0%" y1="0%" x2="100%" y2="100%">
      <stop offset="0%" stop-color="#ffc266" />
      <stop offset="60%" stop-color="#ff9900" />
      <stop offset="100%" stop-color="#e67300" />
    </linearGradient>
  </defs>
</svg>

<div class="container">

  <!-- A. CABEÇALHO PRINCIPAL -->
  <header class="app-header">
    <div class="header-top">
      <div class="brand-wrapper">
        <div class="brand-icon-box">
          <!-- Ícone SVG de Folha / Smart Garden -->
          <svg viewBox="0 0 24 24">
            <path d="M12 2a10 10 0 0 1 10 10c0 5.523-4.477 10-10 10S2 17.523 2 12A10 10 0 0 1 12 2z" stroke-opacity="0.2"/>
            <path d="M7 16c.5-3 2.5-7 8-9-1 4.5-4 7.5-8 9z"/>
            <path d="M10 13c1.5-1 3-2 5-3"/>
          </svg>
        </div>
        <div class="brand-text">
          <h1 class="logo">Verde<span class="highlight">IoT</span></h1>
          <p class="subtitle">Sistema Inteligente de Monitoramento e Irrigação</p>
        </div>
      </div>

      <div class="header-telemetry">
        <div class="telemetry-chip">
          <!-- Relógio Digital -->
          <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>
          <span id="liveClock">--:--:--</span>
        </div>

        <div class="telemetry-chip">
          <!-- IP do Dispositivo -->
          <svg viewBox="0 0 24 24"><rect x="2" y="2" width="20" height="8" rx="2"/><rect x="2" y="14" width="20" height="8" rx="2"/><line x1="6" y1="6" x2="6.01" y2="6"/><line x1="6" y1="18" x2="6.01" y2="18"/></svg>
          <span>IP: <strong id="ip">--</strong></span>
        </div>

        <div id="connection">
          <span class="status-dot"></span>
          <span>Conectando...</span>
        </div>
      </div>
    </div>
  </header>

  <main>

    <!-- B. RESUMO GERAL (INDICADORES RÁPIDOS KPI) -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Resumo Operacional</h2>
        <span class="section-desc">Visão panorâmica em tempo real</span>
      </div>

      <div class="kpi-grid">
        <!-- KPI 1: Solo -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Solo</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><path d="M12 2.69l5.66 5.66a8 8 0 1 1-11.31 0z"/></svg>
            </div>
          </div>
          <div class="kpi-value highlight"><span id="kpiSoil">--</span>%</div>
          <div class="kpi-sub" id="kpiSoilSub">Monitorando</div>
        </div>

        <!-- KPI 2: Chuva -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Chuva</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><path d="M20 16.58A5 5 0 0 0 18 7h-1.26A8 8 0 1 0 4 15.25"/><line x1="8" y1="19" x2="8" y2="21"/><line x1="12" y1="17" x2="12" y2="21"/><line x1="16" y1="19" x2="16" y2="21"/></svg>
            </div>
          </div>
          <div class="kpi-value"><span id="kpiRain">--</span>%</div>
          <div class="kpi-sub" id="kpiRainSub">Pluviometria</div>
        </div>

        <!-- KPI 3: Temperatura -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Temp.</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><path d="M14 14.76V3.5a2.5 2.5 0 0 0-5 0v11.26a4.5 4.5 0 1 0 5 0z"/></svg>
            </div>
          </div>
          <div class="kpi-value"><span id="kpiTemp">--</span>°C</div>
          <div class="kpi-sub" id="kpiTempSub">Ambiente</div>
        </div>

        <!-- KPI 4: Umidade Ar -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Umidade Ar</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><path d="M12 2v2"/><path d="M12 20v2"/><path d="M4.93 4.93l1.41 1.41"/><path d="M17.66 17.66l1.41 1.41"/><path d="M2 12h2"/><path d="M20 12h2"/><circle cx="12" cy="12" r="5"/></svg>
            </div>
          </div>
          <div class="kpi-value"><span id="kpiAir">--</span>%</div>
          <div class="kpi-sub">Higrometria</div>
        </div>

        <!-- KPI 5: Bomba -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Bomba</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="9"/><polygon points="10 8 16 12 10 16 10 8"/></svg>
            </div>
          </div>
          <div class="kpi-value" id="kpiPump">--</div>
          <div class="kpi-sub" id="kpiPumpSub">Status relé</div>
        </div>

        <!-- KPI 6: Modo -->
        <div class="kpi-card">
          <div class="kpi-top">
            <span class="kpi-label">Modo</span>
            <div class="kpi-icon">
              <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 0 1 0 2.83 2 2 0 0 1-2.83 0l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-2 2 2 2 0 0 1-2-2v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83 0 2 2 0 0 1 0-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1-2-2 2 2 0 0 1 2-2h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 0 1 0-2.83 2 2 0 0 1 2.83 0l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 2-2 2 2 0 0 1 2 2v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 0 2 2 0 0 1 0 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 2 2 2 2 0 0 1-2 2h-.09a1.65 1.65 0 0 0-1.51 1z"/></svg>
            </div>
          </div>
          <div class="kpi-value" id="kpiMode">--</div>
          <div class="kpi-sub">Automação</div>
        </div>
      </div>
    </section>

    <!-- C. MONITORAMENTO DOS SENSORES (TEMPO REAL) -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Monitoramento de Sensores</h2>
        <span class="section-desc">Telemetria analógica e digital em tempo real</span>
      </div>

      <!-- Linha 1: Solo e Chuva com Gauge Circular -->
      <div class="sensors-grid">

        <!-- Card Sensor 1: Umidade do Solo -->
        <article class="card">
          <div class="card-header-bar">
            <div class="card-title-group">
              <div class="card-icon-badge">
                <svg viewBox="0 0 24 24"><path d="M12 2.69l5.66 5.66a8 8 0 1 1-11.31 0z"/></svg>
              </div>
              <h3 class="card-heading">Umidade do Solo</h3>
            </div>
            <span class="card-tag">Capacitivo</span>
          </div>

          <div class="gauge-metric-container">
            <!-- Gauge Circular SVG -->
            <div class="circular-gauge">
              <svg viewBox="0 0 100 100">
                <circle class="bg" cx="50" cy="50" r="42" />
                <circle class="progress" id="soilCircle" cx="50" cy="50" r="42" />
              </svg>
              <div class="circular-gauge-content">
                <div class="gauge-val"><span id="soil">--</span>%</div>
                <div class="gauge-unit">Saturação</div>
              </div>
            </div>

            <!-- Detalhes do Estado -->
            <div class="metric-details">
              <div class="state-badge-box">
                <span class="state-title">Diagnóstico do Solo</span>
                <div class="state-pill" id="soilState">Aguardando...</div>
              </div>

              <div class="bar-wrap">
                <div class="bar-meta">
                  <span>0% (Seco)</span>
                  <span>100% (Saturado)</span>
                </div>
                <div class="bar">
                  <div class="fill" id="soilBar"></div>
                </div>
              </div>
            </div>
          </div>

          <!-- Telemetria Técnica -->
          <div class="tech-telemetry-grid">
            <div class="tech-chip">
              <span class="label">Sinal ADC</span>
              <span class="val" id="soilRaw">--</span>
            </div>
            <div class="tech-chip">
              <span class="label">Digital (DO)</span>
              <span class="val" id="soilDO">--</span>
            </div>
          </div>
        </article>

        <!-- Card Sensor 2: Detecção de Chuva -->
        <article class="card">
          <div class="card-header-bar">
            <div class="card-title-group">
              <div class="card-icon-badge">
                <svg viewBox="0 0 24 24"><path d="M20 16.58A5 5 0 0 0 18 7h-1.26A8 8 0 1 0 4 15.25"/><line x1="8" y1="19" x2="8" y2="21"/><line x1="12" y1="17" x2="12" y2="21"/><line x1="16" y1="19" x2="16" y2="21"/></svg>
              </div>
              <h3 class="card-heading">Sensor de Chuva</h3>
            </div>
            <span class="card-tag">Pluviométrico</span>
          </div>

          <div class="gauge-metric-container">
            <!-- Gauge Circular SVG -->
            <div class="circular-gauge">
              <svg viewBox="0 0 100 100">
                <circle class="bg" cx="50" cy="50" r="42" />
                <circle class="progress" id="rainCircle" cx="50" cy="50" r="42" />
              </svg>
              <div class="circular-gauge-content">
                <div class="gauge-val"><span id="rain">--</span>%</div>
                <div class="gauge-unit">Água detectada</div>
              </div>
            </div>

            <!-- Detalhes do Estado -->
            <div class="metric-details">
              <div class="state-badge-box">
                <span class="state-title">Condição Pluviométrica</span>
                <div class="state-pill" id="rainState">Aguardando...</div>
              </div>

              <div class="bar-wrap">
                <div class="bar-meta">
                  <span>Seco</span>
                  <span>Superfície Molhada</span>
                </div>
                <div class="bar">
                  <div class="fill" id="rainBar"></div>
                </div>
              </div>
            </div>
          </div>

          <!-- Telemetria Técnica -->
          <div class="tech-telemetry-grid">
            <div class="tech-chip">
              <span class="label">Sinal ADC</span>
              <span class="val" id="rainRaw">--</span>
            </div>
            <div class="tech-chip">
              <span class="label">Digital (DO)</span>
              <span class="val" id="rainDO">--</span>
            </div>
          </div>
        </article>

      </div>

      <!-- Linha 2: Temperatura e Umidade do Ar (DHT22) -->
      <div class="dht-grid">

        <!-- Card 3: Temperatura -->
        <article class="card">
          <div class="card-header-bar">
            <div class="card-title-group">
              <div class="card-icon-badge">
                <svg viewBox="0 0 24 24"><path d="M14 14.76V3.5a2.5 2.5 0 0 0-5 0v11.26a4.5 4.5 0 1 0 5 0z"/></svg>
              </div>
              <h3 class="card-heading">Temperatura Ambiente</h3>
            </div>
            <span class="card-tag">DHT22</span>
          </div>

          <div class="dht-card-body">
            <div class="dht-display-val">
              <span class="val-num" id="temperature">--</span><span class="unit">°C</span>
            </div>
            <div class="state-badge-box">
              <span class="state-title">Status do Módulo</span>
              <div class="state-pill" id="dhtStatus">Aguardando...</div>
            </div>
          </div>

          <div class="tech-telemetry-grid">
            <div class="tech-chip">
              <span class="label">Calibração</span>
              <span class="val">Precisão ±0.5°C</span>
            </div>
            <div class="tech-chip">
              <span class="label">Escala</span>
              <span class="val">Celsius (-40° ~ 80°)</span>
            </div>
          </div>
        </article>

        <!-- Card 4: Umidade do Ar -->
        <article class="card">
          <div class="card-header-bar">
            <div class="card-title-group">
              <div class="card-icon-badge">
                <svg viewBox="0 0 24 24"><path d="M12 2v2"/><path d="M12 20v2"/><path d="M4.93 4.93l1.41 1.41"/><path d="M17.66 17.66l1.41 1.41"/><path d="M2 12h2"/><path d="M20 12h2"/><circle cx="12" cy="12" r="5"/></svg>
              </div>
              <h3 class="card-heading">Umidade Relativa do Ar</h3>
            </div>
            <span class="card-tag">DHT22</span>
          </div>

          <div class="dht-card-body">
            <div class="dht-display-val">
              <span class="val-num" id="airHumidity">--</span><span class="unit">%</span>
            </div>
            <div class="state-badge-box">
              <span class="state-title">Qualidade Ambiental</span>
              <div class="state-pill">Higrometria Estufa</div>
            </div>
          </div>

          <div class="tech-telemetry-grid">
            <div class="tech-chip">
              <span class="label">Resolução</span>
              <span class="val">0.1% RH</span>
            </div>
            <div class="tech-chip">
              <span class="label">Faixa Ideal</span>
              <span class="val">50% - 75% RH</span>
            </div>
          </div>
        </article>

      </div>
    </section>

    <!-- D. CONTROLE INTELIGENTE DA IRRIGAÇÃO -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Controle da Irrigação</h2>
        <span class="section-desc">Atuação de acionamento autônomo e manual com proteção</span>
      </div>

      <div class="card irrigation-hero-card">
        <!-- Indicador Hero de Bomba -->
        <div class="pump-status-hero">
          <div class="pump-info-main">
            <div class="pump-indicator-bulb" id="pumpBulb">
              <!-- Ícone de motor/bomba de água -->
              <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="9"/><path d="M12 7v5l3 3"/></svg>
            </div>
            <div class="pump-text-state">
              <span class="title">Estado da Bomba de Irrigação</span>
              <strong id="pumpStatus">DESLIGADA</strong>
            </div>
          </div>

          <div class="pump-mode-chip">
            <span>Modo Operacional:</span>
            <strong id="mode">Automatico</strong>
          </div>
        </div>

        <!-- Mensagem de Funcionamento -->
        <div class="pump-message-alert">
          <svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="10"/><line x1="12" y1="8" x2="12" y2="12"/><line x1="12" y1="16" x2="12.01" y2="16"/></svg>
          <p id="pumpMessage">Aguardando telemetria do sistema...</p>
        </div>

        <!-- Botões de Ação Ergonômicos -->
        <div class="control-buttons-row">
          <button class="btn-ctrl btn-auto" onclick="pumpCommand('auto')">
            <svg viewBox="0 0 24 24"><path d="M21.5 2v6h-6M21.34 15.57a10 10 0 1 1-.57-8.38l5.67-5.67"/></svg>
            Modo Automático
          </button>

          <button class="btn-ctrl btn-on" onclick="pumpCommand('on')">
            <svg viewBox="0 0 24 24"><polygon points="5 3 19 12 5 21 5 3"/></svg>
            Ligar Manualmente
          </button>

          <button class="btn-ctrl btn-off" onclick="pumpCommand('off')">
            <svg viewBox="0 0 24 24"><rect x="6" y="6" width="12" height="12" rx="2"/></svg>
            Desligar Bomba
          </button>
        </div>

        <!-- Alertas de Segurança e Regras -->
        <div class="safety-rules-box">
          <svg viewBox="0 0 24 24"><path d="M12 22s8-4 8-10V5l-8-3-8 3v7c0 6 8 10 8 10z"/></svg>
          <div class="safety-text">
            <strong>Proteção Ativa do Sistema:</strong> Acionamento manual limitado a <strong>30 segundos</strong> de funcionamento ininterrupto. No modo automático, o ciclo de rega tem teto seguro de <strong>20 segundos</strong> com intervalo de segurança (cooldown) de <strong>120 segundos</strong> entre ciclos para evitar encharcamento e superaquecimento do relé.
          </div>
        </div>
      </div>
    </section>

    <!-- E. APRENDIZADO ADAPTATIVO -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Aprendizado Adaptativo</h2>
        <span class="section-desc">Auto-calibração dinâmica com limites persistentes em flash NVS</span>
      </div>

      <div class="card">
        <p class="section-desc" style="margin-bottom: 14px;">
          O algoritmo monitora continuamente as leituras mínimas e máximas dos sensores, calibrando automaticamente o cálculo percentual de acordo com o solo e clima local.
        </p>

        <div class="adaptive-grid">
          <!-- Calibração Solo -->
          <div class="adaptive-meter-box">
            <div class="adaptive-meter-title">
              <span>Faixa Sensor Solo</span>
              <span class="card-tag">ADC 12-bit</span>
            </div>
            <div class="adaptive-limits">
              <span>Mínimo Calibrado: <span class="limit-val" id="soilMin">--</span></span>
              <span>Máximo Calibrado: <span class="limit-val" id="soilMax">--</span></span>
            </div>
            <div class="adaptive-range-bar">
              <div class="adaptive-range-bar-fill"></div>
            </div>
          </div>

          <!-- Calibração Chuva -->
          <div class="adaptive-meter-box">
            <div class="adaptive-meter-title">
              <span>Faixa Sensor Chuva</span>
              <span class="card-tag">ADC 12-bit</span>
            </div>
            <div class="adaptive-limits">
              <span>Mínimo Calibrado: <span class="limit-val" id="rainMin">--</span></span>
              <span>Máximo Calibrado: <span class="limit-val" id="rainMax">--</span></span>
            </div>
            <div class="adaptive-range-bar">
              <div class="adaptive-range-bar-fill"></div>
            </div>
          </div>
        </div>
      </div>
    </section>

    <!-- F. INFORMAÇÕES METEOROLÓGICAS (OPEN-METEO) -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Previsão Meteorológica</h2>
        <span class="section-desc">Dados climáticos em tempo real e previsão de 5 dias</span>
      </div>

      <div class="card">
        <div class="weather-status-hero">
          <svg viewBox="0 0 24 24"><path d="M17.5 19H9a7 7 0 1 1 6.71-9h1.79a4.5 4.5 0 1 1 0 9Z"/></svg>
          <div id="weatherStatus">Aguardando previsão meteorológica...</div>
        </div>

        <div id="weatherDays"></div>

        <div style="display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 10px; margin-top: 14px;">
          <button class="btn-ctrl btn-neutral" onclick="loadLocationAndWeather()">
            <svg viewBox="0 0 24 24"><path d="M21.5 2v6h-6M21.34 15.57a10 10 0 1 1-.57-8.38l5.67-5.67"/></svg>
            Atualizar Clima
          </button>
          <span class="section-desc">Fonte meteorológica: Open-Meteo High-Resolution Forecast</span>
        </div>
      </div>
    </section>

    <!-- G. LOCALIZAÇÃO GEOGRÁFICA (LEAFLET) -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Localização da Instalação</h2>
        <span class="section-desc">Georreferenciamento da estação com mapa interativo</span>
      </div>

      <div class="card">
        <div class="location-meta-row">
          <div class="location-chip">
            <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M21 10c0 7-9 13-9 13s-9-6-9-13a9 9 0 0 1 18 0z"/><circle cx="12" cy="10" r="3"/></svg>
            <span>Cidade: <strong id="city">--</strong></span>
          </div>

          <div class="location-chip">
            <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="10"/><polygon points="16.24 7.76 14.12 14.12 7.76 16.24 9.88 9.88 16.24 7.76"/></svg>
            <span>Coordenadas: <strong id="coordinates">--</strong></span>
          </div>

          <div class="location-chip">
            <span id="locationStatus">Obtendo localização aproximada...</span>
          </div>
        </div>

        <!-- Contêiner do Mapa Leaflet -->
        <div id="map"></div>

        <p class="section-desc" style="margin-top: 10px;">
          Mapa © OpenStreetMap contributors. Localização aproximada detectada via gateway IP.
        </p>
      </div>
    </section>

    <!-- H. ESTADO DO SISTEMA & DIAGNÓSTICO DE REDE -->
    <section>
      <div class="section-header">
        <h2 class="section-title">Estado do Sistema</h2>
        <span class="section-desc">Infraestrutura de rede, Wi-Fi e portas de hardware</span>
      </div>

      <div class="card">
        <div class="sys-info-grid">
          <div class="sys-info-card">
            <span class="label">Conexão Wi-Fi</span>
            <strong id="wifi">--</strong>
          </div>

          <div class="sys-info-card">
            <span class="label">Endereço IP Local</span>
            <strong id="ipDisplay">--</strong>
          </div>

          <div class="sys-info-card">
            <span class="label">Solo Digital (DO)</span>
            <strong id="soilDO2">--</strong>
          </div>

          <div class="sys-info-card">
            <span class="label">Chuva Digital (DO)</span>
            <strong id="rainDO2">--</strong>
          </div>
        </div>
      </div>
    </section>

  </main>

  <!-- RODAPÉ -->
  <footer class="app-footer">
    <div class="footer-brand">
      <div class="brand-icon-box" style="width: 32px; height: 32px; border-radius: 8px;">
        <svg viewBox="0 0 24 24" style="width: 18px; height: 18px;"><path d="M7 16c.5-3 2.5-7 8-9-1 4.5-4 7.5-8 9z"/></svg>
      </div>
      <div>
        <span class="logo-sub">VerdeIoT – Smart Garden</span>
        <p class="footer-desc">Sistema Inteligente de Monitoramento e Irrigação Autônoma</p>
      </div>
    </div>

    <div class="footer-meta">
      <span class="footer-pill">ESP32-C6 Firmware v2.4</span>
      <span class="footer-pill">Sincronização 3s</span>
    </div>
  </footer>

</div>

<script>

// ==================================================
// VARIAVEIS DE LOCALIZACAO E MAPA
// ==================================================
let latitude = null;
let longitude = null;
let map = null;
let marker = null;
let locationLoaded = false;

// ==================================================
// RELÓGIO EM TEMPO REAL
// ==================================================
function updateClock() {
  const now = new Date();
  const day = String(now.getDate()).padStart(2, '0');
  const month = String(now.getMonth() + 1).padStart(2, '0');
  const year = now.getFullYear();
  const hours = String(now.getHours()).padStart(2, '0');
  const minutes = String(now.getMinutes()).padStart(2, '0');
  const seconds = String(now.getSeconds()).padStart(2, '0');
  
  const el = document.getElementById('liveClock');
  if (el) {
    el.innerText = `${day}/${month}/${year} • ${hours}:${minutes}:${seconds}`;
  }
}
setInterval(updateClock, 1000);
updateClock();

// ==================================================
// FUNCOES DE INTERFACE (ORIGINAIS PRESERVADAS)
// ==================================================

function show(id, value) {
  const el = document.getElementById(id);
  if (el) {
    el.innerText = (value === null || value === undefined) ? '--' : value;
  }
}

function numberValue(value, decimals = 1) {
  if (
    value === null ||
    value === undefined ||
    !Number.isFinite(Number(value))
  ) {
    return '--';
  }
  return Number(value).toFixed(decimals);
}

function updateBar(id, value) {
  const el = document.getElementById(id);
  if (el) {
    el.style.width = Number.isFinite(Number(value))
      ? Math.max(0, Math.min(100, Number(value))) + '%'
      : '0%';
  }
}

// Atualização de Medidores Circulares SVG
function updateCircle(id, value) {
  const el = document.getElementById(id);
  if (!el) return;
  const num = Number(value);
  const percent = Number.isFinite(num) ? Math.max(0, Math.min(100, num)) : 0;
  // Circunferência para raio 42 = 2 * PI * 42 ~= 263.89
  const circumference = 264;
  const offset = circumference - (percent / 100) * circumference;
  el.style.strokeDashoffset = offset;
}

// ==================================================
// LEITURA DO ESP32 (PRESERVANDO CONTRATO ORIGINAL)
// ==================================================

async function updateDashboard() {
  try {
    const response = await fetch('/api/data', { cache: 'no-store' });

    if (!response.ok) {
      throw new Error('Falha HTTP');
    }

    const d = await response.json();

    // Indicador de Conexão
    const connEl = document.getElementById('connection');
    if (connEl) {
      connEl.innerHTML = '<span class="status-dot"></span><span>ESP32 conectado</span>';
    }

    // 1. Umidade do Solo
    const soilVal = numberValue(d.soilPercent);
    show('soil', soilVal);
    show('soilRaw', d.soilRaw);
    show('soilState', d.soilState);
    updateBar('soilBar', d.soilPercent);
    updateCircle('soilCircle', d.soilPercent);
    
    // Espelho KPI Solo
    show('kpiSoil', soilVal);
    show('kpiSoilSub', d.soilState || 'Monitorando');

    // 2. Sensor de Chuva
    const rainVal = numberValue(d.rainPercent);
    show('rain', rainVal);
    show('rainRaw', d.rainRaw);
    show('rainState', d.rainState);
    const rainDOText = d.rainDigital === 1 ? 'HIGH' : 'LOW';
    show('rainDO', rainDOText);
    show('rainDO2', rainDOText);
    updateBar('rainBar', d.rainPercent);
    updateCircle('rainCircle', d.rainPercent);

    // Espelho KPI Chuva
    show('kpiRain', rainVal);
    show('kpiRainSub', d.rainState || 'Pluviometria');

    // 3. Temperatura e Umidade (DHT22)
    const tempVal = numberValue(d.temperature);
    const humVal = numberValue(d.airHumidity);
    show('temperature', tempVal);
    show('airHumidity', humVal);
    show('dhtStatus', d.dhtOK ? 'Operacional' : 'Verificar sensor');

    // Espelho KPIs Clima
    show('kpiTemp', tempVal);
    show('kpiAir', humVal);

    // 4. Bomba e Irrigação
    const pumpText = d.pumpOn ? 'LIGADA' : 'DESLIGADA';
    show('pumpStatus', pumpText);
    show('pumpMessage', d.pumpMessage);
    show('kpiPump', pumpText);
    show('kpiPumpSub', d.pumpMessage || 'Status relé');

    // Efeito visual no bulbo indicador da bomba
    const bulb = document.getElementById('pumpBulb');
    if (bulb) {
      if (d.pumpOn) {
        bulb.classList.add('active');
      } else {
        bulb.classList.remove('active');
      }
    }

    // Modo Operacional
    const modeText = d.automatic ? 'Automático' : 'Manual';
    show('mode', modeText);
    show('kpiMode', modeText);

    // 5. Conectividade e Hardware
    show('wifi', d.wifiConnected ? 'Roteador Conectado' : 'AP Local Ativo / Roteador Desconectado');
    show('ip', d.localIP);
    show('ipDisplay', d.localIP);

    const soilDOText = d.soilDigital === 1 ? 'HIGH' : 'LOW';
    show('soilDO', soilDOText);
    show('soilDO2', soilDOText);

    // 6. Faixas de Aprendizado Adaptativo
    show('soilMin', d.soilMin);
    show('soilMax', d.soilMax);
    show('rainMin', d.rainMin);
    show('rainMax', d.rainMax);

  } catch (error) {
    const connEl = document.getElementById('connection');
    if (connEl) {
      connEl.innerHTML = '<span class="status-dot" style="background:#ff4444;box-shadow:0 0 10px #ff4444;"></span><span>Conexão perdida</span>';
    }
  }
}

// ==================================================
// CONTROLE MANUAL E AUTOMATICO (PRESERVADO)
// ==================================================

async function pumpCommand(command) {
  try {
    const response = await fetch('/api/pump?command=' + encodeURIComponent(command));
    const data = await response.json();

    if (!data.ok) {
      alert(data.message || 'Comando recusado');
    }

    updateDashboard();
  } catch (error) {
    alert('Não foi possível comunicar com o ESP32');
  }
}

// ==================================================
// LOCALIZACAO IP (IPWho.is)
// ==================================================

async function loadLocationAndWeather() {
  show('locationStatus', 'Consultando localização...');

  try {
    const response = await fetch('https://ipwho.is/', { cache: 'no-store' });

    if (!response.ok) {
      throw new Error('Serviço de localização indisponível');
    }

    const data = await response.json();

    if (!data.success) {
      throw new Error('Localização não encontrada');
    }

    latitude = Number(data.latitude);
    longitude = Number(data.longitude);

    locationLoaded = Number.isFinite(latitude) && Number.isFinite(longitude);

    if (!locationLoaded) {
      throw new Error('Coordenadas inválidas');
    }

    const cityName = [data.city, data.region, data.country].filter(Boolean).join(', ');
    show('city', cityName);
    show('coordinates', latitude.toFixed(5) + ', ' + longitude.toFixed(5));
    show('locationStatus', 'Localização identificada');

    updateMap();
    await loadWeather();

  } catch (error) {
    show('locationStatus', error.message);
    show('weatherStatus', 'Localização necessária para previsão');
  }
}

// ==================================================
// MAPA LEAFLET / OPENSTREETMAP (PRESERVADO)
// ==================================================

function updateMap() {
  if (!locationLoaded || typeof L === 'undefined') {
    return;
  }

  const position = [latitude, longitude];

  if (!map) {
    map = L.map('map').setView(position, 15);

    L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
      maxZoom: 19,
      attribution: '&copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a>'
    }).addTo(map);

    marker = L.marker(position).addTo(map);
    marker.bindPopup('<b>VerdeIoT – Smart Garden</b><br>Estação de Monitoramento Ativa');
  } else {
    map.setView(position, 15);
    marker.setLatLng(position);
  }
}

// ==================================================
// CODIGOS DE CLIMA E ICONES
// ==================================================

function weatherDescription(code) {
  const descriptions = {
    0: 'Céu limpo',
    1: 'Predominantemente limpo',
    2: 'Parcialmente nublado',
    3: 'Nublado',
    45: 'Nevoeiro',
    48: 'Nevoeiro com geada',
    51: 'Garoa fraca',
    53: 'Garoa moderada',
    55: 'Garoa intensa',
    61: 'Chuva fraca',
    63: 'Chuva moderada',
    65: 'Chuva forte',
    71: 'Neve fraca',
    73: 'Neve moderada',
    75: 'Neve forte',
    80: 'Pancadas de chuva fracas',
    81: 'Pancadas de chuva moderadas',
    82: 'Pancadas de chuva fortes',
    95: 'Trovoadas',
    96: 'Trovoadas com granizo',
    99: 'Trovoadas fortes com granizo'
  };
  return descriptions[code] || 'Condição variável';
}

// ==================================================
// OPEN-METEO (PREVISÃO DO TEMPO)
// ==================================================

async function loadWeather() {
  if (!locationLoaded) {
    show('weatherStatus', 'Localização ainda não encontrada');
    return;
  }

  show('weatherStatus', 'Atualizando dados meteorológicos...');

  try {
    const url = 'https://api.open-meteo.com/v1/forecast' +
      '?latitude=' + latitude +
      '&longitude=' + longitude +
      '&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,weather_code' +
      '&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max' +
      '&timezone=auto' +
      '&forecast_days=5';

    const response = await fetch(url);

    if (!response.ok) {
      throw new Error('Erro ao consultar Open-Meteo');
    }

    const data = await response.json();
    const current = data.current;

    show(
      'weatherStatus',
      'Agora: ' + weatherDescription(current.weather_code) +
      ' • Temp: ' + numberValue(current.temperature_2m) + ' °C' +
      ' • Umidade: ' + numberValue(current.relative_humidity_2m, 0) + '%' +
      ' • Sensação: ' + numberValue(current.apparent_temperature) + ' °C'
    );

    const container = document.getElementById('weatherDays');
    if (!container) return;
    container.innerHTML = '';

    const daily = data.daily;

    for (let i = 0; i < daily.time.length; i++) {
      const card = document.createElement('div');
      card.className = 'weather-day';

      const dateStr = daily.time[i];
      const dateParts = dateStr.split('-');
      const formattedDate = dateParts.length === 3 ? `${dateParts[2]}/${dateParts[1]}` : dateStr;

      const title = document.createElement('strong');
      title.innerText = formattedDate;

      const condition = document.createElement('p');
      condition.className = 'condition';
      condition.innerText = weatherDescription(daily.weather_code[i]);

      const temperatures = document.createElement('p');
      temperatures.innerHTML =
        'Min: <span style="color:#ffc266;font-weight:700;">' + numberValue(daily.temperature_2m_min[i]) + ' °C</span>' +
        ' | Max: <span style="color:#ff9900;font-weight:700;">' + numberValue(daily.temperature_2m_max[i]) + ' °C</span>';

      const rain = document.createElement('p');
      rain.innerText = 'Chuva: ' + numberValue(daily.precipitation_probability_max[i], 0) + '%';

      card.append(title, condition, temperatures, rain);
      container.appendChild(card);
    }

  } catch (error) {
    show('weatherStatus', error.message);
  }
}

// ==================================================
// INICIALIZACAO DO DASHBOARD
// ==================================================
updateDashboard();
loadLocationAndWeather();

// Atualização de telemetria a cada 3 segundos
setInterval(updateDashboard, 3000);

// Atualização de clima e geolocalização a cada 30 minutos
setInterval(loadLocationAndWeather, 1800000);

</script>

</body>
</html>
)HTML";

// =====================================================
// PAGINA PRINCIPAL
// =====================================================

void handleRoot() {
  server.sendHeader("Cache-Control","no-store");

  server.send_P(
    200,
    "text/html; charset=utf-8",
    INDEX_HTML
  );
}

// =====================================================
// API DE DADOS
// =====================================================

void handleData() {
  String json;
  json.reserve(1400);

  json = "{";

  json += "\"soilRaw\":" + String(soilRaw);
  json += ",\"rainRaw\":" + String(rainRaw);

  json += ",\"soilDigital\":" + String(soilDigital);
  json += ",\"rainDigital\":" + String(rainDigital);

  json += ",\"soilPercent\":";

  json += soilReady
    ? String(soilPercent,1)
    : "null";

  json += ",\"rainPercent\":";

  json += rainReady
    ? String(rainPercent,1)
    : "null";

  json += ",\"soilMin\":" + String(soilMin);
  json += ",\"soilMax\":" + String(soilMax);

  json += ",\"rainMin\":" + String(rainMin);
  json += ",\"rainMax\":" + String(rainMax);

  json += ",\"soilState\":\"" + soilState() + "\"";
  json += ",\"rainState\":\"" + rainState() + "\"";

  json += ",\"temperature\":";

  json += dhtOK
    ? String(temperature,1)
    : "null";

  json += ",\"airHumidity\":";

  json += dhtOK
    ? String(airHumidity,1)
    : "null";

  json += ",\"dhtOK\":";
  json += dhtOK ? "true" : "false";

  json += ",\"pumpOn\":";
  json += pumpOn ? "true" : "false";

  json += ",\"automatic\":";
  json += automaticMode ? "true" : "false";

  json += ",\"pumpMessage\":\"" + pumpMessage + "\"";

  json += ",\"wifiConnected\":";
  json += WiFi.status() == WL_CONNECTED
    ? "true"
    : "false";

  json += ",\"localIP\":\"";

  json += WiFi.status() == WL_CONNECTED
    ? WiFi.localIP().toString()
    : WiFi.softAPIP().toString();

  json += "\"";

  json += "}";

  server.sendHeader("Cache-Control","no-store");

  server.send(
    200,
    "application/json",
    json
  );
}

// =====================================================
// API DA BOMBA
// =====================================================

void handlePump() {
  if (!server.hasArg("command")) {
    server.send(
      400,
      "application/json",
      "{\"ok\":false,\"message\":\"Comando ausente\"}"
    );

    return;
  }

  String command = server.arg("command");

  if (command == "auto") {

    setRelay(false);

    automaticMode = true;

    pumpMessage = "Modo automatico ativado";

  } else if (command == "on") {

    automaticMode = false;

    setRelay(true);

    pumpMessage = "Acionamento manual";

  } else if (command == "off") {

    automaticMode = false;

    setRelay(false);

    pumpMessage = "Bomba desligada manualmente";

  } else {

    server.send(
      400,
      "application/json",
      "{\"ok\":false,\"message\":\"Comando invalido\"}"
    );

    return;
  }

  server.send(
    200,
    "application/json",
    "{\"ok\":true}"
  );
}

// =====================================================
// SERVIDOR
// =====================================================

void setupServer() {
  server.on("/",HTTP_GET,handleRoot);

  server.on("/api/data",HTTP_GET,handleData);

  server.on("/api/pump",HTTP_GET,handlePump);

  server.onNotFound([]() {
    server.send(404,"text/plain","Pagina nao encontrada");
  });

  server.begin();

  Serial.println("[HTTP] Servidor iniciado");
}

// =====================================================
// SETUP
// =====================================================

void setup() {
  Serial.begin(115200);

  delay(1500);

  Serial.println();
  Serial.println("================================");
  Serial.println("           VERDEIOT");
  Serial.println("          ESP32-C6");
  Serial.println("================================");

  // ADC
  analogReadResolution(12);

  analogSetPinAttenuation(PIN_SOIL,ADC_11db);
  analogSetPinAttenuation(PIN_RAIN,ADC_11db);

  pinMode(PIN_SOIL,INPUT);
  pinMode(PIN_RAIN,INPUT);

  pinMode(PIN_SOIL_DO,INPUT);
  pinMode(PIN_RAIN_DO,INPUT);

  // RELE: inicia desligado
  pinMode(PIN_RELAY,OUTPUT);

  if (RELAY_ACTIVE_LOW) {
    digitalWrite(PIN_RELAY,HIGH);
  } else {
    digitalWrite(PIN_RELAY,LOW);
  }

  pumpOn = false;
  automaticMode = false; // exige ativacao manual do modo automatico no dashboard
  pumpMessage = "Bomba desligada na inicializacao";

  // DHT
  dht.begin();

  // Memoria
  loadAdaptive();

  // Wi-Fi
  setupWiFi();

  // Leituras iniciais
  for (int i=0;i<FILTER_SIZE;i++) {

    soilRaw = soilFilter.update(analogRead(PIN_SOIL));

    rainRaw = rainFilter.update(analogRead(PIN_RAIN));

    soilDigital = digitalRead(PIN_SOIL_DO);

    rainDigital = digitalRead(PIN_RAIN_DO);

    delay(15);
  }

  updateAdaptive();

  readDHT();

  // Servidor
  setupServer();

  lastADC = millis();
  lastDHT = millis();
  lastSerial = millis();
  lastWiFiAttempt = millis();
  lastSave = millis();

  Serial.println();
  Serial.println("[OK] VERDEIOT INICIADO");

  Serial.print("[AP] Acesse: http://");
  Serial.println(WiFi.softAPIP());

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WIFI] Acesse: http://");
    Serial.println(WiFi.localIP());
  }
}

// =====================================================
// LOOP
// =====================================================

void loop() {
  server.handleClient();

  unsigned long now = millis();

  // Sensores analogicos
  if (now-lastADC >= ADC_INTERVAL) {
    lastADC = now;
    readAnalogSensors();
  }

  // DHT
  if (now-lastDHT >= DHT_INTERVAL) {
    lastDHT = now;
    readDHT();
  }

  // Controle da bomba
  irrigationControl();

  // Monitor serial
  if (now-lastSerial >= SERIAL_INTERVAL) {
    lastSerial = now;

    Serial.print("[SOLO] ADC: ");
    Serial.print(soilRaw);

    Serial.print(" | Umidade relativa: ");

    if (soilReady) {
      Serial.print(soilPercent);
      Serial.print("%");
    } else {
      Serial.print("Aprendendo");
    }

    Serial.print(" | [CHUVA] ADC: ");
    Serial.print(rainRaw);

    Serial.print(" | DO: ");
    Serial.print(rainDigital == HIGH ? "HIGH" : "LOW");

    Serial.print(" | [BOMBA] ");
    Serial.print(pumpOn ? "LIGADA" : "DESLIGADA");

    Serial.print(" | [DHT] ");
    Serial.print(temperature);

    Serial.print(" C / ");

    Serial.print(airHumidity);

    Serial.println("%");
  }

  // Salvar aprendizado
  if (
    adaptiveChanged &&
    now-lastSave >= SAVE_INTERVAL
  ) {
    lastSave = now;
    saveAdaptive();
  }

  // Wi-Fi
  maintainWiFi();
}
