#include "TelloESP32.h"
#include <WiFi.h>
#include <NimBLEDevice.h>
#include <cmath>

using namespace TelloControl;

// Controle do DJI Tello por um ESP32. Ciclo de cada missao:
//  1. BLE: conecta ao receptor (Radar/receptor/receptor.ino) e espera uma
//     missao "MISSION,<ocorrencia>,<direcao_graus>,<distancia_m>".
//  2. Wi-Fi do Tello: decola, gira para a direcao do radar, voa ate ele,
//     grava 1 s de video, volta pelo mesmo caminho, desfaz o giro e pousa.
//  3. BLE: entrega o video (H.264 bruto) ao receptor, que o envia a API.
// Wi-Fi e BLE nunca ficam ativos juntos: o radio fica inteiro para cada etapa.

// ---------- SETTINGS ----------
const char* TELLO_SSID     = "TELLO-56CC13";
const char* TELLO_PASSWORD = "";

// Direcao (graus a partir do norte, sentido horario) para a qual o nariz do
// Tello aponta na base antes da decolagem. A base fica junto a central, origem
// da direcao/distancia cadastradas para cada radar.
const float TELLO_HEADING_DEG = 0.0f;
const int   MAX_FLIGHT_CM = 3000;      // missoes mais longas sao recusadas
const int   STOP_BEFORE_CM = 0;        // para antes do radar (ex.: 150 para enquadra-lo)
const int   FLIGHT_SPEED_CM_S = 60;    // 10-100
const int   MAX_STEP_CM = 300;         // por comando (SDK: 20-500); cabe no timeout de 10 s
const int   MIN_BATTERY_PERCENT = 30;

const uint32_t RECORD_MS = 1000;         // 1 second of video
const uint32_t KEYFRAME_WAIT_MS = 3000;  // espera por SPS antes de gravar mesmo assim
const size_t VIDEO_BUF_SIZE = 120000;    // RAM reserved for the clip

#define SERVICE_UUID       "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define VIDEO_CHAR_UUID    "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define MISSION_CHAR_UUID  "c3b5f3a4-8f43-4c55-9d7e-3b8f2a6d1e90"
const int VIDEO_SEND_ATTEMPTS = 5;
// ------------------------------

struct Mission {
  uint32_t id;
  float direcao;     // graus a partir do norte
  float distancia;   // metros
};

TelloESP32 tello;
uint8_t* videoBuf = nullptr;
volatile size_t videoLen = 0;

// 0 parado, 1 aguardando quadro-chave, 2 gravando, 3 concluido
volatile int recState = 0;
volatile uint32_t recStartMs = 0;

// Posicao do NAL de SPS (00 00 01 67 / 00 00 00 01 67) no pacote, ou -1.
// O MP4 so pode ser montado a partir de SPS + PPS + quadro-chave.
int findSps(const uint8_t* data, size_t length) {
  for (size_t i = 0; i + 3 < length; i++) {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1F) == 7) {
      return (i > 0 && data[i - 1] == 0) ? i - 1 : i;
    }
  }
  return -1;
}

void appendVideo(const uint8_t* data, size_t length) {
  if (videoLen + length > VIDEO_BUF_SIZE) {   // buffer cheio: encerra o clipe
    recState = 3;
    return;
  }
  memcpy(videoBuf + videoLen, data, length);
  videoLen += length;
}

void onVideoData(const uint8_t* data, size_t length) {
  if (recState == 1) {
    int sps = findSps(data, length);
    if (sps < 0) return;
    videoLen = 0;
    recStartMs = millis();
    recState = 2;
    appendVideo(data + sps, length - sps);
  } else if (recState == 2) {
    if (millis() - recStartMs >= RECORD_MS) recState = 3;
    else appendVideo(data, length);
  }
}

// ---------- BLE ----------

NimBLEClient* connectReceptor(uint32_t scanMs = 5000) {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->getResults(scanMs, false);

  const NimBLEAdvertisedDevice* target = nullptr;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice* d = results.getDevice(i);
    if (d->isAdvertisingService(NimBLEUUID(SERVICE_UUID))) { target = d; break; }
  }
  if (!target) { Serial.println("Receptor not found"); return nullptr; }

  NimBLEClient* client = NimBLEDevice::createClient();
  if (!client->connect(target)) {
    Serial.println("BLE connect failed");
    NimBLEDevice::deleteClient(client);
    return nullptr;
  }
  return client;
}

void closeReceptor(NimBLEClient* client) {
  if (!client) return;
  client->disconnect();
  NimBLEDevice::deleteClient(client);
}

NimBLERemoteCharacteristic* getChar(NimBLEClient* client, const char* uuid) {
  NimBLERemoteService* svc = client->getService(SERVICE_UUID);
  return svc ? svc->getCharacteristic(uuid) : nullptr;
}

String readMissionValue(NimBLERemoteCharacteristic* ch) {
  return String(ch->readValue().c_str());
}

bool writeMissionValue(NimBLERemoteCharacteristic* ch, const String& value) {
  return ch->writeValue((const uint8_t*)value.c_str(), value.length(), true);
}

// Fica conectado ao receptor consultando a missao a cada segundo. Ao receber
// uma, confirma com ACK e so retorna quando o receptor responde WAIT.
Mission waitForMission() {
  NimBLEDevice::init("ValkyrEye-drone");
  NimBLEDevice::setMTU(247);
  Serial.println("Waiting for a mission from the receptor...");
  while (true) {
    NimBLEClient* client = connectReceptor();
    NimBLERemoteCharacteristic* ch = client ? getChar(client, MISSION_CHAR_UUID) : nullptr;
    if (client && !ch) Serial.println("Mission characteristic not found");

    while (ch && client->isConnected()) {
      String value = readMissionValue(ch);
      Mission m;
      unsigned long id;
      if (sscanf(value.c_str(), "MISSION,%lu,%f,%f", &id, &m.direcao, &m.distancia) == 3) {
        m.id = id;
        Serial.printf("Mission %lu: %.1f deg, %.2f m\n", id, m.direcao, m.distancia);
        if (writeMissionValue(ch, String("ACK,") + id) &&
            readMissionValue(ch) == String("WAIT,") + id) {
          closeReceptor(client);
          NimBLEDevice::deinit(true);
          return m;
        }
        Serial.println("Receptor did not confirm the mission");
      }
      delay(1000);
    }
    closeReceptor(client);
    delay(2000);
  }
}

// Envia ao receptor o resultado da missao: video ou falha.
bool reportToReceptor(const Mission& m, const char* failure) {
  NimBLEClient* client = connectReceptor();
  if (!client) return false;
  NimBLERemoteCharacteristic* missionCh = getChar(client, MISSION_CHAR_UUID);
  NimBLERemoteCharacteristic* videoCh = getChar(client, VIDEO_CHAR_UUID);
  if (!missionCh || !videoCh) {
    Serial.println("Characteristic not found");
    closeReceptor(client);
    return false;
  }

  bool good;
  if (failure) {
    good = writeMissionValue(missionCh, String("FAIL,") + m.id + "," + failure);
  } else {
    size_t chunk = client->getMTU() - 3;
    if (chunk > 240) chunk = 240;
    Serial.printf("Sending %u bytes, chunk %u\n", (unsigned)videoLen, (unsigned)chunk);

    uint32_t header[2] = { m.id, (uint32_t)videoLen };          // id + tamanho
    good = videoCh->writeValue((uint8_t*)header, sizeof(header), true);
    for (size_t off = 0; good && off < videoLen; off += chunk) {
      size_t n = min(chunk, (size_t)videoLen - off);
      good = videoCh->writeValue(videoBuf + off, n, true);      // with response = reliable
    }
    // O receptor confirma o video completo; ERROR,... indica recusa.
    String status = good ? readMissionValue(missionCh) : String();
    good = status == String("RECEIVED,") + m.id;
    if (!good) Serial.printf("Receptor status: %s\n", status.c_str());
  }
  closeReceptor(client);
  return good;
}

void deliverResult(const Mission& m, const char* failure) {
  NimBLEDevice::init("ValkyrEye-drone");
  NimBLEDevice::setMTU(247);
  for (int attempt = 1; attempt <= VIDEO_SEND_ATTEMPTS; attempt++) {
    if (reportToReceptor(m, failure)) {
      Serial.println(failure ? "Failure reported" : "Video delivered");
      break;
    }
    Serial.printf("Delivery attempt %d failed\n", attempt);
    delay(3000);
  }
  NimBLEDevice::deinit(true);
}

// ---------- Voo ----------

bool ok(TelloStatus status, const char* what) {
  if (status == TelloStatus::OK) return true;
  Serial.printf("%s failed: %s\n", what, tello.getLastErrorMessage().c_str());
  return false;
}

// Percorre a distancia em comandos de ate MAX_STEP_CM, todos com >= 20 cm.
bool moveDistance(bool forward, int totalCm) {
  int remaining = totalCm;
  while (remaining > 0) {
    int step = min(remaining, MAX_STEP_CM);
    if (remaining - step > 0 && remaining - step < 20) step = remaining - 20;
    TelloStatus status = forward ? tello.move_forward(step) : tello.move_back(step);
    if (!ok(status, forward ? "move_forward" : "move_back")) return false;
    remaining -= step;
  }
  return true;
}

bool rotate(int degrees) {
  if (degrees > 0) return ok(tello.rotate_clockwise(degrees), "rotate_clockwise");
  if (degrees < 0) return ok(tello.rotate_counter_clockwise(-degrees), "rotate_counter_clockwise");
  return true;
}

void recordClip() {
  videoLen = 0;
  recState = 1;
  if (!ok(tello.streamon(), "streamon")) { recState = 0; return; }
  uint32_t started = millis();
  while (recState == 1 && millis() - started < KEYFRAME_WAIT_MS) delay(10);
  if (recState == 1) {                       // sem SPS: grava assim mesmo
    Serial.println("No keyframe seen; recording anyway");
    recStartMs = millis();
    recState = 2;
  }
  while (recState == 2 && millis() - recStartMs < RECORD_MS + 500) delay(10);
  recState = 0;
  tello.streamoff();
  Serial.printf("Captured %u bytes\n", (unsigned)videoLen);
}

// Executa o voo. Devolve nullptr em sucesso ou o motivo da falha.
const char* flyMission(const Mission& m) {
  int distanceCm = (int)lroundf(m.distancia * 100.0f) - STOP_BEFORE_CM;
  if (distanceCm > MAX_FLIGHT_CM) return "distancia_acima_do_limite";
  if (distanceCm < 20) distanceCm = 0;       // perto demais para um comando
  float turnF = fmodf(m.direcao - TELLO_HEADING_DEG, 360.0f);
  if (turnF > 180.0f) turnF -= 360.0f;
  if (turnF < -180.0f) turnF += 360.0f;
  int turn = (int)lroundf(turnF);

  if (tello.connect(TELLO_SSID, TELLO_PASSWORD) != TelloStatus::OK) {
    Serial.println("Tello connection failed!");
    return "conexao_tello";
  }
  Serial.println("Connected to Tello");
  int battery = tello.query_battery();
  Serial.printf("Battery: %d%%\n", battery);
  const char* failure = nullptr;
  if (battery < MIN_BATTERY_PERCENT) failure = "bateria";

  // Settings to keep the clip small
  tello.set_video_resolution(VideoResolution::RESOLUTION_480P);
  tello.set_video_fps(VideoFPS::FPS_15);
  tello.set_video_bitrate(VideoBitrate::BITRATE_1MBPS);
  tello.setVideoDataCallback(onVideoData);

  // Depois de tentar decolar, sempre comanda o pouso: uma decolagem sem
  // resposta pode ter deixado o drone no ar.
  bool tookOff = false;
  if (!failure) {
    tookOff = true;
    if (!ok(tello.takeoff(), "takeoff")) failure = "decolagem";
  }
  if (!failure) {
    delay(2000);
    tello.set_speed(FLIGHT_SPEED_CM_S);
    Serial.printf("Turning %d deg, flying %d cm\n", turn, distanceCm);
    bool turned = rotate(turn);
    bool outbound = turned && moveDistance(true, distanceCm);
    if (outbound) {
      delay(1000);
      recordClip();
      if (videoLen == 0) failure = "sem_video";
      if (!moveDistance(false, distanceCm)) failure = "retorno";
      else rotate(-turn);
    } else {
      failure = turned ? "ida" : "giro";
      // Ida interrompida: posicao incerta, pousa onde estiver.
    }
  }

  if (tookOff) {
    bool landed = false;
    for (int i = 0; i < 3 && !landed; i++) landed = ok(tello.land(), "land");
    if (!landed) Serial.println("LANDING FAILED: operator must intervene!");
    delay(2000);
  }

  // Leave the Tello's Wi-Fi so BLE has the radio to itself
  tello.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(500);
  return failure;
}

void setup() {
  Serial.begin(115200);
  videoBuf = (uint8_t*)malloc(VIDEO_BUF_SIZE);   // allocate first, while the heap is unfragmented
  if (!videoBuf) {
    Serial.println("Not enough RAM");
    while (true) delay(1000);
  }
  WiFi.mode(WIFI_OFF);
}

void loop() {
  Mission m = waitForMission();
  videoLen = 0;
  const char* failure = flyMission(m);
  if (failure) Serial.printf("Mission %lu failed: %s\n", (unsigned long)m.id, failure);
  // Com video, entrega mesmo se o retorno falhou depois da gravacao.
  deliverResult(m, videoLen > 0 ? nullptr : (failure ? failure : "sem_video"));
  Serial.println("Done");
}
