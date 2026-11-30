// SmartVehicle v0.5 — firmware ESP32
//
// Baseado na v0.4 (motores TB6612FNG + segurança HC-SR04) e acrescenta:
//   - Wi-Fi (Access Point próprio por omissão, ou ligação a uma rede existente);
//   - API REST usada pelo dashboard:
//       GET  /api/status   -> estado do veículo em JSON
//       POST /api/control  -> {"throttle":-1|0|1,"steering":-1|0|1}
//       GET  /api/control?throttle=1&steering=0  (útil para testar no browser)
//   - comandos com validade limitada (sem comandos novos, o carro pára);
//   - estado em JSON pela porta série (comando '?'), para a ponte USB do servidor;
//   - encoders LM393 opcionais (desligados até estarem montados e calibrados).
//
// A segurança continua local: o avanço é bloqueado pelo HC-SR04 mesmo sem Wi-Fi.

#include <WiFi.h>
#include <WebServer.h>

// ---------------------------------------------------------------- Wi-Fi
// true  -> o ESP32 cria a rede "SmartVehicle-G2" (IP fixo 192.168.4.1).
//          Recomendado para a demonstração: não depende da rede da universidade
//          (o eduroam usa WPA2-Enterprise e não serve para isto).
// false -> liga-se à rede abaixo; se falhar em 10 s, cria o Access Point.
const bool  WIFI_MODO_AP   = true;
const char* AP_SSID        = "SmartVehicle-G2";
const char* AP_PASSWORD    = "smartvehicle";   // mínimo 8 caracteres
const char* STA_SSID       = "A_MINHA_REDE";
const char* STA_PASSWORD   = "A_MINHA_PASSWORD";

// ---------------------------------------------------------------- Pinos
const int AIN1 = 25;
const int AIN2 = 26;
const int PWMA = 27;

const int BIN1 = 32;
const int BIN2 = 33;
const int PWMB = 14;

const int TRIG = 21;
const int ECHO = 19;

// Encoders LM393 (saída digital DO). Pinos 34/35 são só de entrada — ideais aqui.
const bool ENCODERS_ATIVOS = false;   // mudar para true quando estiverem ligados
const int  ENC_DIREITO  = 34;         // roda do motor A
const int  ENC_ESQUERDO = 35;         // roda do motor B
const int  FUROS_DISCO  = 20;         // ranhuras do disco encoder (confirmar)
const float DIAMETRO_RODA_CM = 6.5;   // medir a roda real

// ---------------------------------------------------------------- Parâmetros
const int VELOCIDADE = 110;           // PWM 0–255

// Validade de um comando. O dashboard repete o comando a cada 150 ms enquanto
// a tecla estiver premida; se deixar de chegar, o carro pára sozinho.
const unsigned long DURACAO_MOVIMENTO = 400;
const unsigned long INTERVALO_MEDICAO = 100;
const unsigned long INTERVALO_VELOCIDADE = 250;

const float DISTANCIA_BLOQUEIO   = 20.0;  // cm — bloqueia avanço
const float DISTANCIA_LIBERTACAO = 25.0;  // cm — liberta avanço (histerese)
const float DISTANCIA_AVISO      = 40.0;  // cm — aviso de obstáculo no dashboard

// ---------------------------------------------------------------- Estado
bool movimentoAtivo = false;
bool movimentoParaFrente = false;
bool bloqueioFrontal = true;

int dirA = 0;   // direção atual do motor A (direito): -1, 0, 1
int dirB = 0;   // direção atual do motor B (esquerdo)

float distanciaCm = -1;   // -1 = leitura inválida
float velocidadeKmh = 0;

unsigned long inicioMovimento = 0;
unsigned long ultimaMedicao = 0;
unsigned long ultimaVelocidade = 0;
unsigned long ultimoComandoRemoto = 0;

volatile unsigned long pulsosDireito = 0;
volatile unsigned long pulsosEsquerdo = 0;

WebServer server(80);
String modoRede = "";

portMUX_TYPE muxEncoders = portMUX_INITIALIZER_UNLOCKED;

void IRAM_ATTR isrDireito() {
  portENTER_CRITICAL_ISR(&muxEncoders);
  pulsosDireito++;
  portEXIT_CRITICAL_ISR(&muxEncoders);
}

void IRAM_ATTR isrEsquerdo() {
  portENTER_CRITICAL_ISR(&muxEncoders);
  pulsosEsquerdo++;
  portEXIT_CRITICAL_ISR(&muxEncoders);
}

// ---------------------------------------------------------------- Motores
// Motor A: direito
void moverMotorA(int direcao) {
  analogWrite(PWMA, 0);
  digitalWrite(AIN1, direcao == -1 ? HIGH : LOW);
  digitalWrite(AIN2, direcao == 1 ? HIGH : LOW);
  if (direcao != 0) analogWrite(PWMA, VELOCIDADE);
}

// Motor B: esquerdo
void moverMotorB(int direcao) {
  analogWrite(PWMB, 0);
  digitalWrite(BIN1, direcao == 1 ? HIGH : LOW);
  digitalWrite(BIN2, direcao == -1 ? HIGH : LOW);
  if (direcao != 0) analogWrite(PWMB, VELOCIDADE);
}

void pararMotores() {
  moverMotorA(0);
  moverMotorB(0);
  dirA = 0;
  dirB = 0;
  movimentoAtivo = false;
  movimentoParaFrente = false;
}

// Devolve false se o movimento foi recusado pelo bloqueio frontal.
bool executarMovimento(int direcaoA, int direcaoB) {
  if (direcaoA == 0 && direcaoB == 0) {
    pararMotores();
    return true;
  }

  // Existe movimento frontal se alguma roda avançar
  bool paraFrente = (direcaoA == 1 || direcaoB == 1);
  if (paraFrente && bloqueioFrontal) {
    pararMotores();
    return false;
  }

  // Mesmo comando repetido: apenas renova a validade (sem "soluços" nos motores)
  if (!(movimentoAtivo && direcaoA == dirA && direcaoB == dirB)) {
    pararMotores();
    moverMotorA(direcaoA);
    moverMotorB(direcaoB);
    dirA = direcaoA;
    dirB = direcaoB;
  }

  inicioMovimento = millis();
  movimentoAtivo = true;
  movimentoParaFrente = paraFrente;
  return true;
}

// Converte o comando do dashboard (throttle/steering) em direções dos motores.
// As curvas são feitas parando uma roda, como na v0.4 (E = só motor A).
bool aplicarComando(int throttle, int steering) {
  throttle = constrain(throttle, -1, 1);
  steering = constrain(steering, -1, 1);

  if (throttle == 0 && steering == 0) { pararMotores(); return true; }
  if (throttle >= 0) {
    if (steering < 0) return executarMovimento(1, 0);   // esquerda / avanço à esquerda
    if (steering > 0) return executarMovimento(0, 1);   // direita / avanço à direita
    return executarMovimento(1, 1);                     // frente
  }
  if (steering < 0) return executarMovimento(-1, 0);    // recuo à esquerda
  if (steering > 0) return executarMovimento(0, -1);    // recuo à direita
  return executarMovimento(-1, -1);                     // recuar
}

const char* nomeMovimento() {
  if (!movimentoAtivo) return "stopped";
  if (dirA == 1 && dirB == 1)   return "forward";
  if (dirA == -1 && dirB == -1) return "reverse";
  if (dirA == 1 && dirB == 0)   return "left";
  if (dirA == 0 && dirB == 1)   return "right";
  if (dirA == -1 && dirB == 0)  return "reverse-left";
  if (dirA == 0 && dirB == -1)  return "reverse-right";
  return "stopped";
}

// ---------------------------------------------------------------- Sensores
void atualizarSensor() {
  unsigned long agora = millis();
  if (agora - ultimaMedicao < INTERVALO_MEDICAO) return;
  ultimaMedicao = agora;

  digitalWrite(TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG, LOW);

  unsigned long duracao = pulseIn(ECHO, HIGH, 30000);
  bool bloqueioAnterior = bloqueioFrontal;

  if (duracao == 0) {
    // Sem resposta: bloquear por segurança
    distanciaCm = -1;
    bloqueioFrontal = true;
  }
  else {
    float distancia = duracao / 58.0;
    if (distancia < 2.0 || distancia > 400.0) {
      distanciaCm = -1;
      bloqueioFrontal = true;
    }
    else {
      distanciaCm = distancia;
      if (distancia <= DISTANCIA_BLOQUEIO) bloqueioFrontal = true;
      else if (distancia >= DISTANCIA_LIBERTACAO) bloqueioFrontal = false;
    }
  }

  // Parar se surgir um obstáculo durante o movimento
  if (bloqueioFrontal && movimentoParaFrente) {
    pararMotores();
    Serial.println("SEGURANCA: MOVIMENTO INTERROMPIDO");
  }

  if (bloqueioFrontal != bloqueioAnterior) {
    Serial.println(bloqueioFrontal ? "SEGURANCA: AVANCO BLOQUEADO" : "SEGURANCA: AVANCO PERMITIDO");
  }
}

void atualizarVelocidade() {
  if (!ENCODERS_ATIVOS) return;
  unsigned long agora = millis();
  unsigned long dt = agora - ultimaVelocidade;
  if (dt < INTERVALO_VELOCIDADE) return;
  ultimaVelocidade = agora;

  portENTER_CRITICAL(&muxEncoders);
  unsigned long d = pulsosDireito, e = pulsosEsquerdo;
  pulsosDireito = 0;
  pulsosEsquerdo = 0;
  portEXIT_CRITICAL(&muxEncoders);

  // Média das duas rodas -> voltas por segundo -> km/h
  float voltas = ((d + e) / 2.0) / FUROS_DISCO;
  float cmPorSegundo = voltas * PI * DIAMETRO_RODA_CM * (1000.0 / dt);
  velocidadeKmh = cmPorSegundo * 0.036;
}

// ---------------------------------------------------------------- JSON / API
String estadoJson() {
  String j = "{";
  j += "\"movement\":\"";  j += nomeMovimento(); j += "\",";
  j += "\"distance_cm\":"; j += (distanciaCm < 0 ? String("null") : String(distanciaCm, 1)); j += ",";
  j += "\"speed_kmh\":";   j += (ENCODERS_ATIVOS ? String(velocidadeKmh, 2) : String("null")); j += ",";
  j += "\"obstacle\":";    j += (bloqueioFrontal || (distanciaCm >= 0 && distanciaCm < DISTANCIA_AVISO)) ? "true" : "false"; j += ",";
  j += "\"blocked\":";     j += bloqueioFrontal ? "true" : "false"; j += ",";
  j += "\"sensor_ok\":";   j += distanciaCm >= 0 ? "true" : "false"; j += ",";
  j += "\"brake\":";       j += movimentoAtivo ? "false" : "true"; j += ",";
  j += "\"lights\":false,\"left\":false,\"right\":false,";
  j += "\"pwm\":";         j += movimentoAtivo ? VELOCIDADE : 0; j += ",";
  j += "\"block_cm\":";    j += String(DISTANCIA_BLOQUEIO, 0); j += ",";
  j += "\"rssi\":";        j += (WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0); j += ",";
  j += "\"uptime_ms\":";   j += millis();
  j += "}";
  return j;
}

void cabecalhosCors() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Cache-Control", "no-store");
}

// Lê um inteiro de um JSON simples, ex.: {"throttle":1,"steering":-1}
int lerCampo(const String& corpo, const char* campo) {
  String chave = String("\"") + campo + "\"";
  int i = corpo.indexOf(chave);
  if (i < 0) return 0;
  i = corpo.indexOf(':', i);
  if (i < 0) return 0;
  return corpo.substring(i + 1).toInt();   // toInt ignora espaços e lê o sinal
}

void handleStatus() {
  cabecalhosCors();
  server.send(200, "application/json", estadoJson());
}

void handleControl() {
  int throttle, steering;
  if (server.hasArg("plain") && server.arg("plain").length() > 0) {
    String corpo = server.arg("plain");
    throttle = lerCampo(corpo, "throttle");
    steering = lerCampo(corpo, "steering");
  }
  else {
    throttle = server.arg("throttle").toInt();
    steering = server.arg("steering").toInt();
  }
  ultimoComandoRemoto = millis();
  bool aceite = aplicarComando(throttle, steering);
  cabecalhosCors();
  server.send(aceite ? 200 : 409, "application/json", estadoJson());
}

void handleOptions() {
  cabecalhosCors();
  server.send(204);
}

void handleRoot() {
  cabecalhosCors();
  server.send(200, "text/plain",
    "SmartVehicle v0.5\n"
    "GET  /api/status\n"
    "POST /api/control {\"throttle\":1,\"steering\":0}\n"
    "GET  /api/control?throttle=1&steering=0\n");
}

void iniciarWifi() {
  bool ligado = false;
  if (!WIFI_MODO_AP) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(STA_SSID, STA_PASSWORD);
    Serial.print("A ligar a "); Serial.print(STA_SSID);
    unsigned long inicio = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - inicio < 10000) {
      delay(250);
      Serial.print(".");
    }
    Serial.println();
    ligado = WiFi.status() == WL_CONNECTED;
  }

  if (ligado) {
    WiFi.setSleep(false);   // menos latência nos comandos
    modoRede = "STA";
    Serial.print("Wi-Fi ligado. IP: ");
    Serial.println(WiFi.localIP());
  }
  else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    modoRede = "AP";
    Serial.print("Access Point: "); Serial.print(AP_SSID);
    Serial.print("  password: "); Serial.println(AP_PASSWORD);
    Serial.print("IP: "); Serial.println(WiFi.softAPIP());
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/control", HTTP_POST, handleControl);
  server.on("/api/control", HTTP_GET, handleControl);
  server.on("/api/status", HTTP_OPTIONS, handleOptions);
  server.on("/api/control", HTTP_OPTIONS, handleOptions);
  server.onNotFound([]() { cabecalhosCors(); server.send(404, "text/plain", "Not found"); });
  server.begin();
  Serial.println("API REST pronta na porta 80");
}

// ---------------------------------------------------------------- Série
// Mantém os comandos da v0.4 e acrescenta '?' (estado em JSON).
void lerSerie() {
  if (Serial.available() <= 0) return;
  char comando = Serial.read();
  if (comando == '\n' || comando == '\r' || comando == ' ') return;
  if (comando >= 'a' && comando <= 'z') comando -= 32;

  switch (comando) {
    case 'F': Serial.println(aplicarComando(1, 0)  ? "AVANCAR"  : "AVANCO BLOQUEADO: OBSTACULO OU SENSOR"); break;
    case 'R': aplicarComando(-1, 0); Serial.println("RECUAR"); break;
    case 'E': Serial.println(aplicarComando(0, -1) ? "ESQUERDA" : "ESQUERDA BLOQUEADA"); break;
    case 'D': Serial.println(aplicarComando(0, 1)  ? "DIREITA"  : "DIREITA BLOQUEADA"); break;
    case 'P': pararMotores(); Serial.println("PARAR"); break;
    case '?': Serial.print("STATUS "); Serial.println(estadoJson()); break;
    default:  pararMotores(); Serial.println("COMANDO INVALIDO"); break;
  }
}

// ---------------------------------------------------------------- Setup / loop
void setup() {
  Serial.begin(115200);

  pinMode(AIN1, OUTPUT);
  pinMode(AIN2, OUTPUT);
  pinMode(PWMA, OUTPUT);
  pinMode(BIN1, OUTPUT);
  pinMode(BIN2, OUTPUT);
  pinMode(PWMB, OUTPUT);
  pinMode(TRIG, OUTPUT);
  pinMode(ECHO, INPUT);
  digitalWrite(TRIG, LOW);
  pararMotores();

  if (ENCODERS_ATIVOS) {
    pinMode(ENC_DIREITO, INPUT);
    pinMode(ENC_ESQUERDO, INPUT);
    attachInterrupt(digitalPinToInterrupt(ENC_DIREITO), isrDireito, RISING);
    attachInterrupt(digitalPinToInterrupt(ENC_ESQUERDO), isrEsquerdo, RISING);
  }

  Serial.println("SmartVehicle v0.5");
  Serial.println("Serie: F=Frente R=Recuar E=Esquerda D=Direita P=Parar ?=Estado");
  Serial.println("Seguranca HC-SR04 ativa");
  iniciarWifi();
}

void loop() {
  // Segurança local primeiro: medir distância e bloquear se necessário
  atualizarSensor();
  atualizarVelocidade();

  // Comando expirado (perda de ligação ou tecla libertada): parar
  if (movimentoAtivo && millis() - inicioMovimento >= DURACAO_MOVIMENTO) {
    pararMotores();
    Serial.println("PARAGEM AUTOMATICA");
  }

  server.handleClient();
  lerSerie();
}
