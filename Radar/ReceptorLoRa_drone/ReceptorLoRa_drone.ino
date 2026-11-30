#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <NimBLEDevice.h>
#include <cmath>
#include <cstdlib>

// TESTE do drone: copia de Radar/receptor/receptor.ino sem LoRa. A cada
// comando M no Monitor Serial, cria uma ocorrencia de teste na API e envia a
// Drone/ControleDrone.ino uma missao com direcao aleatoria (0-360 graus) e
// distancia aleatoria (1-2 m). O resto da rotina e a mesma: o drone grava,
// devolve o video por BLE e o receptor o envia a API.
const char* RADAR_ID = "radar-01";  // Cadastre este ID na plataforma.
const float TEST_MIN_DISTANCE_M = 1.0f;
const float TEST_MAX_DISTANCE_M = 2.0f;

// ---------- Missao do drone (BLE) ----------
// Mesmos UUIDs de Drone/ControleDrone.ino.
#define SERVICE_UUID       "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define VIDEO_CHAR_UUID    "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define MISSION_CHAR_UUID  "c3b5f3a4-8f43-4c55-9d7e-3b8f2a6d1e90"
const size_t MAX_VIDEO_BYTES = 150000;                // limite do clipe recebido
const unsigned long MISSION_ACK_TIMEOUT_MS = 60000;   // drone precisa aceitar em 1 min
const unsigned long MISSION_VIDEO_TIMEOUT_MS = 300000; // e devolver o video em 5 min
const unsigned long VIDEO_RETRY_MS = 10000;
const int VIDEO_FPS = 15;                             // igual ao configurado no drone

struct RadarInfo {
  double direcao;    // graus a partir do norte, sentido horario, vista da base
  double distancia;  // metros
};

String apiBaseUrl;

// IDLE: sem missao. PENDING: aguardando o drone aceitar. FLYING: drone aceitou,
// aguardando o video. RECEIVED: video completo, aguardando envio a API.
enum MissionState { MISSION_IDLE, MISSION_PENDING, MISSION_FLYING, MISSION_RECEIVED };

struct Mission {
  MissionState state = MISSION_IDLE;
  uint32_t id = 0;              // id da ocorrencia na API
  unsigned long changedMs = 0;  // inicio do estado atual
  uint8_t* video = nullptr;
  size_t videoLen = 0;          // tamanho anunciado pelo drone
  size_t videoReceived = 0;     // bytes ja recebidos (0 sem transferencia ativa)
  bool receiving = false;
};

Mission mission;
SemaphoreHandle_t missionMutex;
NimBLECharacteristic* missionChar = nullptr;
unsigned long lastVideoAttempt = 0;

int apiRequest(const char* method, const String& path, const String& payload = "",
               String* response = nullptr) {
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, apiBaseUrl + path)) {
    Serial.println("Falha ao iniciar HTTP.");
    return -1;
  }
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  http.addHeader("Content-Type", "application/json");
  // Sem Accept, o proxy do React (porta 3000) nao repassa GET para a API e responde 404.
  http.addHeader("Accept", "application/json");
  Serial.printf("%s %s%s\n", method, apiBaseUrl.c_str(), path.c_str());
  if (payload.length()) Serial.println(payload);
  int status = String(method) == "GET" ? http.GET() : http.POST(payload);
  Serial.printf("HTTP: %d\n", status);
  if (status > 0) {
    String body = http.getString();
    Serial.println(body.substring(0, 1000));
    if (response) *response = body;
  } else {
    Serial.println(HTTPClient::errorToString(status));
  }
  http.end();
  return status;
}


// Le um numero de um JSON simples e plano: "chave":123.4 ou "chave":"123".
bool jsonNumber(const String& body, const char* key, double& out) {
  String pattern = String("\"") + key + "\":";
  int index = body.indexOf(pattern);
  if (index < 0) return false;
  const char* start = body.c_str() + index + pattern.length();
  if (*start == '"') start++;
  char* end;
  out = strtod(start, &end);
  return end != start && std::isfinite(out);
}

// ---------- Missao do drone ----------
// Os callbacks BLE rodam na tarefa do NimBLE; o loop() faz o HTTP. O mutex
// protege a estrutura mission. O buffer de video so e lido pelo loop() no
// estado RECEIVED, quando os callbacks nao o alteram mais.

void setMissionValue(const String& value) {
  if (missionChar) missionChar->setValue(value.c_str());
  Serial.printf("Missao BLE: %s\n", value.c_str());
}

void freeVideoLocked() {
  free(mission.video);
  mission.video = nullptr;
  mission.videoLen = 0;
  mission.videoReceived = 0;
  mission.receiving = false;
}

void setMissionStateLocked(MissionState state) {
  mission.state = state;
  mission.changedMs = millis();
  if (state == MISSION_IDLE) {
    freeVideoLocked();
    setMissionValue("IDLE");
  }
}

void startMission(uint32_t ocorrenciaId, const RadarInfo& radar) {
  xSemaphoreTake(missionMutex, portMAX_DELAY);
  if (mission.state == MISSION_IDLE) {
    mission.id = ocorrenciaId;
    setMissionStateLocked(MISSION_PENDING);
    char value[64];
    snprintf(value, sizeof(value), "MISSION,%lu,%.1f,%.2f",
      (unsigned long)ocorrenciaId, radar.direcao, radar.distancia);
    setMissionValue(value);
  } else {
    Serial.println("Drone ocupado com outra missao; ocorrencia sem voo.");
  }
  xSemaphoreGive(missionMutex);
}

// Escritas do drone na caracteristica de missao:
//   ACK,<id>          aceita a missao pendente
//   FAIL,<id>,<motivo> missao abortada sem video
class MissionCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    String value = characteristic->getValue().c_str();
    unsigned long id = 0;
    xSemaphoreTake(missionMutex, portMAX_DELAY);
    if (sscanf(value.c_str(), "ACK,%lu", &id) == 1 &&
        mission.state == MISSION_PENDING && id == mission.id) {
      setMissionStateLocked(MISSION_FLYING);
      setMissionValue(String("WAIT,") + id);
    } else if (value.startsWith("FAIL,") && sscanf(value.c_str(), "FAIL,%lu", &id) == 1 &&
               mission.state == MISSION_FLYING && id == mission.id) {
      Serial.printf("Drone abortou a missao %lu: %s\n", id, value.c_str());
      setMissionStateLocked(MISSION_IDLE);
    } else {
      // Valor recusado: restaura o estado atual para o drone ler.
      Serial.printf("Escrita de missao ignorada: %s\n", value.c_str());
      if (mission.state == MISSION_IDLE) setMissionValue("IDLE");
      else if (mission.state == MISSION_FLYING) setMissionValue(String("WAIT,") + mission.id);
      else if (mission.state == MISSION_RECEIVED) setMissionValue(String("RECEIVED,") + mission.id);
    }
    xSemaphoreGive(missionMutex);
  }
};

// Video: primeira escrita = cabecalho de 8 bytes (id da ocorrencia e tamanho,
// uint32 little-endian); depois os blocos ate completar o tamanho.
class VideoCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    NimBLEAttValue value = characteristic->getValue();
    const uint8_t* data = value.data();
    size_t length = value.length();
    xSemaphoreTake(missionMutex, portMAX_DELAY);
    if (!mission.receiving) {
      uint32_t id = 0, total = 0;
      if (length == 8) {
        memcpy(&id, data, 4);
        memcpy(&total, data + 4, 4);
      }
      if (length != 8 || mission.state != MISSION_FLYING || id != mission.id) {
        Serial.println("Cabecalho de video inesperado; ignorado.");
        setMissionValue(String("ERROR,") + id + ",missao");
      } else if (total == 0 || total > MAX_VIDEO_BYTES) {
        setMissionValue(String("ERROR,") + id + ",tamanho");
      } else if ((mission.video = (uint8_t*)malloc(total)) == nullptr) {
        Serial.printf("Sem memoria para %lu bytes de video.\n", (unsigned long)total);
        setMissionValue(String("ERROR,") + id + ",memoria");
      } else {
        mission.videoLen = total;
        mission.videoReceived = 0;
        mission.receiving = true;
        setMissionValue(String("WAIT,") + id);
        Serial.printf("Recebendo video da missao %lu: %lu bytes\n",
          (unsigned long)id, (unsigned long)total);
      }
    } else if (mission.videoReceived + length > mission.videoLen) {
      Serial.println("Video maior que o anunciado; transferencia descartada.");
      freeVideoLocked();
      setMissionValue(String("ERROR,") + mission.id + ",excesso");
    } else {
      memcpy(mission.video + mission.videoReceived, data, length);
      mission.videoReceived += length;
      if (mission.videoReceived == mission.videoLen) {
        mission.receiving = false;
        setMissionStateLocked(MISSION_RECEIVED);
        setMissionValue(String("RECEIVED,") + mission.id);
        lastVideoAttempt = millis() - VIDEO_RETRY_MS;
      }
    }
    xSemaphoreGive(missionMutex);
  }
};

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    Serial.printf("Drone conectado por BLE: %s\n", info.getAddress().toString().c_str());
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int reason) override {
    xSemaphoreTake(missionMutex, portMAX_DELAY);
    if (mission.receiving) {
      // Transferencia interrompida: o drone pode reenviar com novo cabecalho.
      Serial.println("BLE caiu durante o video; aguardando reenvio.");
      freeVideoLocked();
      setMissionValue(String("WAIT,") + mission.id);
    }
    xSemaphoreGive(missionMutex);
    Serial.printf("Drone desconectado do BLE (motivo %d).\n", reason);
  }
};

void startBle() {
  NimBLEDevice::init("ValkyrEye-central");
  NimBLEDevice::setMTU(247);
  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  server->advertiseOnDisconnect(true);
  NimBLEService* service = server->createService(SERVICE_UUID);
  NimBLECharacteristic* video = service->createCharacteristic(
    VIDEO_CHAR_UUID, NIMBLE_PROPERTY::WRITE);
  video->setCallbacks(new VideoCallbacks());
  missionChar = service->createCharacteristic(
    MISSION_CHAR_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
  missionChar->setCallbacks(new MissionCallbacks());
  missionChar->setValue("IDLE");
  server->start();
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->start();
  Serial.println("BLE anunciando o servico de missoes do drone.");
}

// Chamado pelo loop(): expira missoes paradas e envia o video recebido.
void serviceMission() {
  xSemaphoreTake(missionMutex, portMAX_DELAY);
  MissionState state = mission.state;
  unsigned long age = millis() - mission.changedMs;
  if (state == MISSION_PENDING && age > MISSION_ACK_TIMEOUT_MS) {
    Serial.println("Drone nao aceitou a missao a tempo; missao cancelada.");
    setMissionStateLocked(MISSION_IDLE);
  } else if (state == MISSION_FLYING && !mission.receiving && age > MISSION_VIDEO_TIMEOUT_MS) {
    Serial.println("Video do drone nao chegou a tempo; missao encerrada.");
    setMissionStateLocked(MISSION_IDLE);
  }
  xSemaphoreGive(missionMutex);
  if (state != MISSION_RECEIVED || WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastVideoAttempt < VIDEO_RETRY_MS) return;
  lastVideoAttempt = millis();

  // Em RECEIVED os callbacks nao tocam no buffer; HTTP sem segurar o mutex.
  String path = String("/ocorrencias/") + mission.id + "/video?fps=" + VIDEO_FPS;
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, apiBaseUrl + path)) {
    Serial.println("Falha ao iniciar HTTP do video.");
    return;
  }
  http.setConnectTimeout(3000);
  http.setTimeout(30000);  // a API converte o video antes de responder
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("Accept", "application/json");
  Serial.printf("PUT %s%s (%u bytes)\n", apiBaseUrl.c_str(), path.c_str(),
    (unsigned int)mission.videoLen);
  int status = http.sendRequest("PUT", mission.video, mission.videoLen);
  Serial.printf("HTTP: %d\n", status);
  if (status > 0) Serial.println(http.getString().substring(0, 500));
  else Serial.println(HTTPClient::errorToString(status));
  http.end();

  bool permanent = status >= 400 && status < 500 && status != 408 && status != 429;
  if (status == 201 || permanent) {
    Serial.println(status == 201 ? "Video salvo na plataforma." :
      "Video rejeitado pela API e descartado. Confira a resposta.");
    xSemaphoreTake(missionMutex, portMAX_DELAY);
    setMissionStateLocked(MISSION_IDLE);
    xSemaphoreGive(missionMutex);
  } else {
    Serial.println("Video mantido; nova tentativa em 10 s.");
  }
}

// Ocorrencia de teste (assinatura [[0,0]] = sem eco) so para ter um id onde
// gravar o video, seguida de uma missao aleatoria.
void sendTestMission() {
  xSemaphoreTake(missionMutex, portMAX_DELAY);
  bool idle = mission.state == MISSION_IDLE;
  xSemaphoreGive(missionMutex);
  if (!idle) {
    Serial.println("Ja ha uma missao em andamento; aguarde terminar.");
    return;
  }

  String payload = String("{\"radar\":\"") + RADAR_ID +
    "\",\"analisada\":false,\"assinatura\":[[0,0]]}";
  String response;
  int status = apiRequest("POST", "/ocorrencias", payload, &response);
  double id;
  if (status != 201 || !jsonNumber(response, "id", id) || id < 1 || id > UINT32_MAX) {
    Serial.printf("Nao foi possivel criar a ocorrencia de teste. Cadastre %s na plataforma.\n",
      RADAR_ID);
    return;
  }

  RadarInfo target;
  target.direcao = (esp_random() % 3600) / 10.0;  // 0.0 a 359.9 graus
  target.distancia = TEST_MIN_DISTANCE_M +
    (TEST_MAX_DISTANCE_M - TEST_MIN_DISTANCE_M) * (esp_random() % 1001) / 1000.0;
  Serial.printf("Missao de teste: %.1f graus, %.2f m\n", target.direcao, target.distancia);
  startMission((uint32_t)id, target);
}

String readSerialLine() {
  String value;
  while (true) {
    if (Serial.available()) {
      char c = Serial.read();
      if (c == '\n') return value;
      if (c != '\r' && value.length() < 128) value += c;
    }
    delay(10);
  }
}

bool connectToSelectedNetwork() {
  WiFi.disconnect();
  delay(200);
  Serial.println("Procurando redes Wi-Fi...");
  int count = WiFi.scanNetworks();
  if (count <= 0) {
    Serial.println("Nenhuma rede encontrada ou erro na varredura.");
    WiFi.scanDelete();
    delay(5000);
    return false;
  }

  Serial.println("Numero | Rede | Sinal | Seguranca");
  for (int i = 0; i < count; i++) {
    Serial.printf("%d | %s | %d dBm | %s\n", i + 1,
      WiFi.SSID(i).c_str(), WiFi.RSSI(i),
      WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "Aberta" : "Protegida");
  }

  Serial.println("Digite o numero da rede e pressione Enviar:");
  String choice = readSerialLine();
  choice.trim();
  bool digitsOnly = choice.length() > 0;
  for (unsigned int i = 0; i < choice.length(); i++) {
    if (choice[i] < '0' || choice[i] > '9') digitsOnly = false;
  }
  long number = choice.toInt();
  if (!digitsOnly || number < 1 || number > count) {
    Serial.println("Escolha invalida.");
    WiFi.scanDelete();
    return false;
  }

  int index = number - 1;
  String ssid = WiFi.SSID(index);
  bool secured = WiFi.encryptionType(index) != WIFI_AUTH_OPEN;
  WiFi.scanDelete();
  String password;
  if (secured) {
    Serial.println("Digite a senha da rede e pressione Enviar:");
    password = readSerialLine();
  } else {
    Serial.println("Rede aberta; senha nao necessaria.");
  }

  Serial.printf("Conectando a %s...\n", ssid.c_str());
  if (secured) WiFi.begin(ssid.c_str(), password.c_str());
  else WiFi.begin(ssid.c_str());

  unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(500);
    Serial.print(".");
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nFalha na conexao. Confira a senha e o sinal.");
    delay(2000);
    return false;
  }

  Serial.println("\nConectado!");
  Serial.print("IP da placa: ");
  Serial.println(WiFi.localIP());
  Serial.print("Gateway: ");
  Serial.println(WiFi.gatewayIP());
  return true;
}

bool validNumber(const String& value, unsigned long maximum) {
  if (value.length() == 0 || value.length() > 5) return false;
  unsigned long number = 0;
  for (unsigned int i = 0; i < value.length(); i++) {
    if (value[i] < '0' || value[i] > '9') return false;
    number = number * 10 + (value[i] - '0');
    if (number > maximum) return false;
  }
  return true;
}

bool validServerAddress(const String& address) {
  int colon = address.indexOf(':');
  if (colon < 1 || address.indexOf(':', colon + 1) != -1) return false;
  String port = address.substring(colon + 1);
  if (!validNumber(port, 65535) || port.toInt() == 0) return false;
  String ip = address.substring(0, colon);
  int start = 0;
  for (int octet = 0; octet < 4; octet++) {
    int end = ip.indexOf('.', start);
    if (octet < 3 && end == -1) return false;
    if (octet == 3) {
      if (end != -1) return false;
      end = ip.length();
    }
    String part = ip.substring(start, end);
    if (part.length() > 3 || !validNumber(part, 255)) return false;
    start = end + 1;
  }
  return true;
}

void requestServerAddress() {
  while (true) {
    Serial.println("Digite somente IP:porta, por exemplo 10.56.119.91:3000:");
    String address = readSerialLine();
    address.trim();
    if (!validServerAddress(address)) {
      Serial.println("Endereco invalido. Use quatro numeros de 0 a 255 e porta de 1 a 65535.");
      continue;
    }
    apiBaseUrl = "http://" + address;
    Serial.print("Servidor configurado: ");
    Serial.println(apiBaseUrl);
    return;
  }
}


void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("ValkyrEye | TESTE do drone: missoes aleatorias via BLE");

  missionMutex = xSemaphoreCreateMutex();
  if (missionMutex == nullptr) {
    Serial.println("Falha ao criar mutex da missao.");
    while (true) delay(1000);
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setMinSecurity(WIFI_AUTH_OPEN);
  // Wi-Fi e BLE dividem o radio: o modem sleep padrao do Wi-Fi e obrigatorio.
  startBle();
}

void loop() {
  if (!connectToSelectedNetwork()) return;
  requestServerAddress();
  Serial.println("Digite R e Enviar para reconfigurar Wi-Fi e servidor.");
  Serial.println("Digite M e Enviar para mandar o drone em uma missao aleatoria.");
  while (WiFi.status() == WL_CONNECTED) {
    if (Serial.available()) {
      String command = readSerialLine();
      command.trim();
      if (command.equalsIgnoreCase("R")) {
        WiFi.disconnect();
        return;
      }
      if (command.equalsIgnoreCase("M")) sendTestMission();
    }
    serviceMission();
    delay(20);
  }
  Serial.println("Wi-Fi desconectado. Video recebido aguarda a reconexao.");
}
