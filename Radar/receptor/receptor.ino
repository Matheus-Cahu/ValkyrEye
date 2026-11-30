#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <NimBLEDevice.h>
#include <cmath>
#include <cstdlib>

// Receptor da central: recebe deteccoes LoRa de Radar/ScannerLoRa.ino e envia
// cada leitura a API por Wi-Fi/HTTP. Mesmo hardware e parametros do scanner.
// Cada ocorrencia registrada vira uma missao para Drone/ControleDrone.ino via
// BLE (direcao e distancia do radar); o video devolvido segue para a API.
const float frequenciaLoRa = 915.0f;
SX1262 radio = new Module(8, 14, 12, 13);
const char* RADAR_ID = "radar-01";  // Cadastre este ID na plataforma.
const unsigned long SEND_INTERVAL_MS = 10000;
const UBaseType_t QUEUE_SIZE = 32;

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

struct Detection {
  int sector;
  float distance;
  unsigned long receivedMs;
};

struct RadarInfo {
  double direcao;    // graus a partir do norte, sentido horario, vista da central
  double distancia;  // metros ate a central
};

QueueHandle_t detectionQueue;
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
// Missoes so sao enviadas ao drone depois de armadas pelo operador (comando A).
volatile bool droneArmed = false;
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


// Apenas esta tarefa acessa o radio. HTTP e entrada serial rodam no loop().
void receiveLoRaTask(void*) {
  while (true) {
    String message;
    int status = radio.receive(message);
    if (status == RADIOLIB_ERR_NONE) {
      message.trim();
      Detection detection;
      char extra;
      if (message.length() <= 64 &&
          sscanf(message.c_str(), "DETECT,%d,%f%c",
                 &detection.sector, &detection.distance, &extra) == 2 &&
          detection.sector >= 0 && detection.sector <= 6 &&
          std::isfinite(detection.distance) && detection.distance > 0) {
        detection.receivedMs = millis();
        Serial.printf("LoRa | Setor %d (%d graus) | Distancia %.1f cm\n",
          detection.sector, detection.sector * 30, detection.distance);
        if (xQueueSend(detectionQueue, &detection, 0) != pdPASS) {
          Serial.println("FILA CHEIA: leitura nova descartada.");
        }
      } else {
        Serial.print("Mensagem LoRa invalida: ");
        Serial.println(message);
      }
    } else if (status != RADIOLIB_ERR_RX_TIMEOUT) {
      Serial.printf("Erro na recepcao LoRa: %d\n", status);
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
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

bool fetchRadar(RadarInfo& radar) {
  String body;
  int status = apiRequest("GET", String("/radares/") + RADAR_ID, "", &body);
  if (status == 404) {
    Serial.printf("Cadastre o radar %s na plataforma com distancia/direcao reais.\n", RADAR_ID);
  }
  if (status != 200) return false;
  if (!jsonNumber(body, "direcao", radar.direcao) ||
      !jsonNumber(body, "distancia", radar.distancia)) {
    Serial.println("Resposta do radar sem direcao/distancia validas.");
    return false;
  }
  return true;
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

void sendQueuedDetection() {
  Detection detection;
  if (xQueuePeek(detectionQueue, &detection, 0) != pdPASS) return;
  RadarInfo radar;
  if (!fetchRadar(radar)) return;

  // Uma ocorrencia por deteccao; nao preenche setores sem leituras recebidas.
  String payload = String("{\"radar\":\"") + RADAR_ID +
    "\",\"analisada\":false,\"assinatura\":[[" +
    String(detection.sector * 30) + "," + String(detection.distance, 1) + "]]}";
  Serial.printf("Fila: %u | Idade da leitura: %lu ms\n",
    (unsigned int)uxQueueMessagesWaiting(detectionQueue),
    millis() - detection.receivedMs);
  String response;
  int status = apiRequest("POST", "/ocorrencias", payload, &response);
  if (status == 201) {
    xQueueReceive(detectionQueue, &detection, 0);
    Serial.println("Deteccao LoRa salva na plataforma.");
    double id;
    if (!droneArmed) {
      Serial.println("Drone desarmado: missao nao enviada (comando A arma).");
    } else if (jsonNumber(response, "id", id) && id >= 1 && id <= UINT32_MAX) {
      startMission((uint32_t)id, radar);
    } else {
      Serial.println("Resposta sem id da ocorrencia; missao nao enviada.");
    }
  } else if (status >= 400 && status < 500 && status != 408 && status != 429) {
    // Erros permanentes nao devem bloquear toda a fila.
    xQueueReceive(detectionQueue, &detection, 0);
    Serial.println("Leitura descartada apos rejeicao HTTP. Confira a resposta.");
  } else {
    Serial.println("Leitura mantida na fila; nova tentativa em 10 s.");
  }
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
  Serial.println("ValkyrEye | Receptor LoRa -> API HTTP");
  detectionQueue = xQueueCreate(QUEUE_SIZE, sizeof(Detection));
  if (detectionQueue == nullptr) {
    Serial.println("Falha ao criar fila.");
    while (true) delay(1000);
  }

  missionMutex = xSemaphoreCreateMutex();
  if (missionMutex == nullptr) {
    Serial.println("Falha ao criar mutex da missao.");
    while (true) delay(1000);
  }

  SPI.begin(9, 11, 10, 8);
  int status = radio.begin(frequenciaLoRa, 125.0, 7, 5,
    RADIOLIB_SX126X_SYNC_WORD_PRIVATE, 10, 8, 1.8);
  if (status != RADIOLIB_ERR_NONE) {
    Serial.printf("Erro ao iniciar LoRa: %d\n", status);
    while (true) delay(1000);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setMinSecurity(WIFI_AUTH_OPEN);
  // Wi-Fi e BLE dividem o radio: o modem sleep padrao do Wi-Fi e obrigatorio.
  startBle();
}

// A recepcao LoRa so comeca depois da primeira conexao Wi-Fi e da configuracao
// do servidor. Depois disso a tarefa segue ativa, mesmo se o Wi-Fi cair.
bool loraStarted = false;

void startLoRaReception() {
  if (loraStarted) return;
  if (xTaskCreate(receiveLoRaTask, "LoRaRX", 8192, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("Falha ao criar tarefa LoRa.");
    while (true) delay(1000);
  }
  loraStarted = true;
  Serial.println("Recepcao LoRa iniciada. Aguardando deteccoes...");
}

void loop() {
  if (!connectToSelectedNetwork()) return;
  requestServerAddress();
  startLoRaReception();
  unsigned long lastSend = millis() - SEND_INTERVAL_MS;
  Serial.println("Digite R e Enviar para reconfigurar Wi-Fi e servidor.");
  Serial.printf("Digite A e Enviar para armar/desarmar o drone (agora: %s).\n",
    droneArmed ? "ARMADO" : "desarmado");
  while (WiFi.status() == WL_CONNECTED) {
    if (Serial.available()) {
      String command = readSerialLine();
      command.trim();
      if (command.equalsIgnoreCase("R")) {
        WiFi.disconnect();
        return;
      }
      if (command.equalsIgnoreCase("A")) {
        droneArmed = !droneArmed;
        Serial.println(droneArmed ?
          "Drone ARMADO: ocorrencias novas disparam voo automatico." :
          "Drone desarmado: ocorrencias nao disparam voo.");
      }
    }
    serviceMission();
    if (millis() - lastSend >= SEND_INTERVAL_MS) {
      if (uxQueueMessagesWaiting(detectionQueue) > 0) sendQueuedDetection();
      lastSend = millis();
    }
    delay(20);
  }
  Serial.println("Wi-Fi desconectado. Leituras LoRa continuam entrando na fila.");
}
