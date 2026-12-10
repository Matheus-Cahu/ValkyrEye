# Arquitetura e Guia de Construção

Este documento complementa o [README principal](../README.md) com os detalhes de
arquitetura do **ValkyrEye**, decisões de engenharia, contratos internos,
roteiro de construção e análise crítica das limitações e evoluções recomendadas.

## Fluxo de dados

```text
 ┌──────────────────────┐   LoRa 915 MHz    ┌──────────────────────────┐
 │ Radar (ScannerLoRa)  │ ─────────────────▶│ Central (receptor.ino)   │
 │ Heltec V3 + HC-SR04  │  DETECT,2,85.4    │ Heltec V3                │
 │ + servo              │                   └───┬──────────────▲───────┘
 └──────────────────────┘                       │ HTTP/JSON     │ BLE
                                                │ (Wi-Fi)       │ missão + vídeo
             ESP32 com Wi-Fi (opcional)         ▼               ▼
             ── MQTT ──▶ ┌──────────────┐  ┌──────────┐  ┌──────────────────────┐
                         │ mqtt         │─▶│ api      │  │ Base (ControleDrone) │
                         │ Mosquitto    │  │ Express 5│  │ ESP32                │
                         └──────────────┘  └────┬─────┘  └──────────┬───────────┘
                                                │ SQL               │ Wi-Fi (SDK UDP)
                         ┌──────────────┐  ┌────▼─────┐  ┌──────────▼───────────┐
     Google Earth  ◀──── │ painel React │─▶│ db       │  │ DJI Tello            │
     Engine (satélite)   │ valkyreye    │  │ Postgres │  │ vídeo H.264 :11111   │
                         └──────────────┘  └──────────┘  └──────────────────────┘
```

### Perfil atual: ESP32 + BLE

Na implementação principal em operação:

1. O nó sensor ([`Radar/ScannerLoRa.ino`](../Radar/ScannerLoRa.ino)) varre 7
   setores (0° a 180°, passo de 30°), compara com a referência medida no boot e
   emite `DETECT,<setor>,<distancia_cm>` via LoRa (915 MHz).
2. A central ([`Radar/receptor/receptor.ino`](../Radar/receptor/receptor.ino))
   recebe o pacote em uma tarefa FreeRTOS dedicada, coloca em uma fila de 32
   posições em RAM e publica `POST /ocorrencias` na API.
3. Com o sistema armado (`A` no Monitor Serial) e o drone ocioso, a central lê
   a posição polar do radar (`GET /radares/:id`) e anuncia a missão por BLE.
4. O controlador na base ([`Drone/ControleDrone.ino`](../Drone/ControleDrone.ino))
   aceita a missão, desliga o BLE para liberar o rádio para o Wi-Fi, conecta-se
   ao DJI Tello, decola, gira até o azimute do radar, voa a distância cadastrada
   (em passos de até 300 cm), captura 1 s de H.264 bruto da porta `11111` (a
   partir do primeiro NAL SPS), retorna de ré, pousa e desliga o Wi-Fi.
5. O controlador religa o BLE e envia o clipe (até 150 kB) para a central, que
   faz `PUT /ocorrencias/:id/video?fps=15`. A API converte para MP4 (`ffmpeg`) e
   grava no PostgreSQL para reprodução no painel React.

### Perfil alternativo (preliminar): Raspberry Pi + USB/serial

O coordenador em [`Drone/coordinator.py`](../Drone/coordinator.py) implementa
uma alternativa baseada em Raspberry Pi conectado por USB/serial à central:

- Lê alertas JSON por linha, valida o setor calibrado, deduplica em SQLite e
  controla o Tello via `djitellopy`, salvando fotos JPEG e metadados em
  `outbox/`.
- Como o Pi usa Wi-Fi para o Tello, o upload para a nuvem exige uma segunda
  interface de rede ou envio após o pouso (ainda não integrado à API REST).
- Esse perfil continua útil caso o projeto evolua para vídeos mais longos, maior
  resolução ou visão computacional local na borda.

### Condições de voo do Tello comum

O Tello comum não oferece GPS nem câmera em gimbal. O voo depende de uma base
fixa com orientação inicial conhecida (`TELLO_HEADING_DEG`) e do posicionamento
óptico inferior (VPS), que acumula erro com a distância e requer chão iluminado
e texturizado. Recursos de *mission pads* pertencem ao Tello EDU e não são
pressupostos aqui.

---

## Como construir um projeto semelhante

### 1. Hardware e eletrônica do módulo Radar

- **Controlador e rádio:** Heltec WiFi LoRa 32 V3 / V3.1 (ESP32-S3 + SX1262,
  915 MHz, BW 125 kHz, SF7, CR 4/5, *sync word* privado, preâmbulo 8, TCXO
  1,8 V).
- **Sensoriamento:** HC-SR04 (5 V) + servo motor (ex.: SG90, 5 V).
- **Proteção de nível lógico (obrigatória):** o pino `ECHO` do HC-SR04 opera em
  5 V e o ESP32-S3 aceita no máximo 3,3 V. Use um divisor resistivo no `ECHO`
  (na revisão de PCI da branch `Radar`: `1 kΩ` em série + `1 kΩ + 820 Ω` para
  GND, resultando em ~3,23 V).
- **Alimentação:** forneça 5 V dedicados capazes de absorver picos de corrente do
  servo sem causar *brownout* na Heltec.
- **Pinagem oficial (`Radar/ScannerLoRa.ino`):** `TRIG=GPIO19`, `ECHO=GPIO20`,
  `SERVO=GPIO21` (e LoRa interno `NSS=8`, `SCK=9`, `MOSI=10`, `MISO=11`,
  `RESET=12`, `BUSY=13`, `DIO1=14`).
  > **Nota:** `Cloud/ScannerLoRa.ino` é um arquivo legado com pinagem antiga
  > (`5, 6, 4`); use sempre `Radar/ScannerLoRa.ino`. Além disso, `GPIO21` na
  > Heltec V3 coincide com `OLED_RST` — se o display OLED for usado em revisões
  > futuras, mova o sinal do servo para outro GPIO livre.
- **Encapsulamento e PCI:** modelos 3D estão em [`modelagem 3d/`](../modelagem%203d/README.md)
  e o projeto KiCad completo está em desenvolvimento na branch `Radar`
  (`Radar/PCI-Encapsulamento/`).

### 2. Cadastro do radar e contrato de protocolo

Cada radar cadastrado na tabela `radares` possui:

| Campo | Tipo / Regra | Uso |
| --- | --- | --- |
| `id` | `TEXT` (`^[A-Za-z0-9_-]{1,64}$`) | Identificador do sensor (ex.: `radar-01`) |
| `distancia` | `DOUBLE PRECISION` (> 0) | Distância em metros até a central/base |
| `direcao` | `DOUBLE PRECISION` ([0, 360)) | Azimute em graus a partir do norte, sentido horário (90 = leste) |

#### Protocolo BLE (Central ↔ Controlador do Drone)

- **Service UUID:** `4fafc201-1fb5-459e-8fcc-c5c9c331914b` (MTU 247 B).
- **Característica de Missão (`c3b5f3a4-8f43-4c55-9d7e-3b8f2a6d1e90`):**
  `IDLE` -> `MISSION,<id>,<direcao°>,<distancia_m>` -> `ACK,<id>` ->
  `WAIT,<id>` -> `RECEIVED,<id>` (ou `FAIL,<id>,<motivo>` / `ERROR,<id>,<motivo>`).
- **Característica de Vídeo (`beb5483e-36e1-4688-b7f5-ea07361b26a8`):** escrita
  com resposta iniciando por um cabeçalho binário de **8 bytes** (`uint32`
  `ocorrencia_id` + `uint32` `tamanho_bytes`, little-endian), seguido dos blocos
  de até `min(MTU - 3, 240)` bytes. Timeouts: 60 s para `ACK` e 5 min para
  entrega do vídeo.

### 3. Infraestrutura Cloud e validação incremental

Suba a stack Docker (`db` PostgreSQL 17, `mqtt` Mosquitto 2.0 e `api` Express 5 +
`ffmpeg`) e o painel React em [`Cloud/`](../Cloud/README.md). Para validar um
build novo com segurança, teste em 4 camadas:

1. **Cloud isolada:** cadastrar `radar-01` e testar `POST /ocorrencias` e
   `PUT /ocorrencias/:id/video` com `curl` + `ffmpeg`.
2. **LoRa -> API (sistema desarmado):** rodar `ScannerLoRa.ino` +
   `receptor.ino` e confirmar HTTP `201` e renderização dos arcos no painel.
3. **BLE -> Tello isolado:** usar
   [`Radar/ReceptorLoRa_drone/ReceptorLoRa_drone.ino`](../Radar/ReceptorLoRa_drone/ReceptorLoRa_drone.ino)
   + [`Drone/ControleDrone.ino`](../Drone/ControleDrone.ino) (comando `M`) em
   área livre de pelo menos 2 m de raio.
4. **Integração ponta a ponta:** voltar ao `receptor.ino`, calibrar a posição
   do radar e `TELLO_HEADING_DEG`, armar com `A` e testar o fluxo completo.

---

## Contrato lógico do alerta (versão 1)

Atualmente o rádio LoRa trafega apenas `DETECT,<setor>,<distancia_cm>` (o que
limita a central a um único transmissor e não garante entrega). A especificação
alvo para suportar múltiplos radares, deduplicação e confirmação no rádio é:

```json
{
  "version": 1,
  "sensor_id": "radar-01",
  "sequence": 42,
  "servo_angle_deg": 73,
  "distance_cm": 185,
  "baseline_cm": 310,
  "battery_mv": 4050
}
```

- A chave `(sensor_id, sequence)` identifica cada alerta para deduplicação na
  central e na API.
- O empacotamento físico em LoRa pode ser binário ou compacto sem alterar o
  significado dos campos.
- A central confirma o recebimento ao sensor; em caso de perda, o sensor
  retransmite mantendo o mesmo `sequence`.
- A central acrescenta o horário de recebimento caso o nó de campo não tenha
  relógio sincronizado.

---

## Condições para operação em campo

- O sistema sempre inicia **desarmado**; o operador habilita voos no local após
  conferir bateria do Tello (recomendado > 50–60% para evitar queda de tensão na
  decolagem), temperatura do drone, iluminação/textura do piso, vento e área
  livre de obstáculos.
- Ocorrências durante um voo ativo são registradas na API sem disparar uma
  segunda decolagem simultânea.
- Qualquer falha no deslocamento de ida ou volta deve comandar pouso imediato
  onde o drone estiver; `emergency` (corte dos motores) só é aceitável se o
  pouso não for possível.
- O envio do vídeo à nuvem acontece após o pouso e não pode impedir o retorno
  seguro do drone.

---

## Análise crítica e evoluções recomendadas

Pontos de atenção identificados no protótipo atual que devem ser endereçados em
versões futuras ou projetos derivados:

| Camada | Limitação / Risco atual | Evolução recomendada |
| --- | --- | --- |
| **Sensoriamento (HC-SR04)** | Calibração com 1 única leitura no boot, `delta = 3 cm` suscetível a ruído, feixe estreito com zonas cegas entre passos de 30° e alcance ~4 m. | Filtrar com mediana de múltiplas leituras, exigir confirmações consecutivas ou substituir por PIR, ToF/LiDAR ou radar mmWave. |
| **Mecânica e PCI** | Montar o HC-SR04 fixo na PCI dentro da caixa exige girar todo o conjunto ou torce cabos; `GPIO21` compartilha pino com `OLED_RST`. | Acoplar apenas o sensor no eixo do servo com chicote flexível e liberar `GPIO21` em nova revisão da PCI. |
| **Protocolo LoRa e Central** | Payload sem `sensor_id`, `sequence` ou ACK; credenciais Wi-Fi, IP do servidor e estado armado em RAM (perdidos ao reiniciar). | Implementar contrato v1 no LoRa e persistir configurações em NVS (`Preferences`) com portal cativo ou botão físico de arme. |
| **Biblioteca do Drone (`TelloESP32 1.0.1`)** | Comandos de vídeo do SDK 3.0 (`setresolution`/`setfps`/`setbitrate`) falham em Tello comum; timeout de estado de 1 s trava `connected = false`; `takeoff` tem timeout de 10 s; `land()` é ignorado se `is_flying` for `false`; `streamoff()` tem risco de falha de tarefa FreeRTOS. | Enviar comandos UDP do Tello diretamente (ou corrigir a biblioteca) com timeout >= 20 s no `takeoff`, `.trim()` nas respostas, `sendCommand("land")` no failsafe e verificação de versão de SDK. |
| **Aeronave** | Tello não tem GPS, depende do sensor óptico e superaquece parado aguardando missão na base. | Manter o Tello apenas para prototipagem/ambientes controlados; migrar para plataforma com GPS/RTK e controle de alimentação em operação externa. |
| **Armazenamento e Escala** | Vídeos MP4 salvos como `BYTEA` no PostgreSQL inflam backups; Sentinel-2 (10 m/px) fica borrado em escalas de poucos metros. | Mover objetos de vídeo para S3/MinIO guardando apenas a referência no banco; suportar mapa local/planta para áreas curtas. |
| **Segurança e IA** | API sem autenticação/CORS, HTTP/MQTT sem TLS e classificação (`pessoa`, `animal`, `outro`, `inconclusivo`) ainda manual. | Adicionar autenticação e TLS via proxy reverso e integrar worker assíncrono de visão computacional (ex.: YOLO) na Cloud. |

---

## Referências

- [Documentação oficial do Tello SDK 1.3](https://dl-cdn.ryzerobotics.com/downloads/tello/20180910/Tello%20SDK%20Documentation%20EN_1.3.pdf)
- [Tello SDK 3.0 (RoboMaster TT)](https://dl.djicdn.com/downloads/RoboMaster+TT/Tello_SDK_3.0_User_Guide_en.pdf)
- [Manual oficial do Tello](https://dl-cdn.ryzerobotics.com/downloads/Tello/20180404/Tello_User_Manual_V1.2_EN.pdf)
- [DJITelloPy](https://github.com/damiafuentes/DJITelloPy)