<img width="300" height="300" alt="Y1S2_BADGE_Valkyrie_L" src="https://github.com/user-attachments/assets/3b061180-3577-4f25-87f1-a3dd105119d9" />

# ValkyrEye

Sistema experimental de monitoramento de perímetro. Os pontos de detecção usam
ultrassom e LoRa, a central registra as ocorrências numa plataforma web e um
drone DJI Tello vai até o radar que disparou para gravar um vídeo do local.

> **Estado do projeto:** protótipo acadêmico. O fluxo de captação dos dados e
> envio até a plataforma (radar → LoRa → central → Wi-Fi → API → painel) já está
> validado nas placas. Falta validar a parte do drone (BLE → ControleDrone →
> Tello). A classificação automática das imagens ainda não foi implementada.

## Sumário

- [Como funciona](#como-funciona)
- [Arquitetura](#arquitetura)
- [Componentes](#componentes)
- [Hardware](#hardware)
- [Organização do repositório](#organização-do-repositório)
- [Início rápido](#início-rápido)
- [Protocolos e contratos](#protocolos-e-contratos)
- [Painel web](#painel-web)
- [Limitações conhecidas](#limitações-conhecidas)
- [Segurança](#segurança)
- [Documentação detalhada](#documentação-detalhada)

## Como funciona

1. **Detecção:** cada radar é um ESP32 LoRa (Heltec WiFi LoRa 32 V3) com um
   sensor ultrassônico HC-SR04 montado em um servo. Ele varre 7 setores (0° a
   180°, de 30° em 30°), compara cada leitura com a distância calibrada e,
   quando algo aparece mais perto que o esperado, transmite `DETECT,<setor>,<cm>`
   por LoRa.
2. **Central:** um segundo Heltec recebe o alerta, converte o setor em ângulo e
   registra a ocorrência na API por Wi-Fi/HTTP (`POST /ocorrencias`).
3. **Missão:** se o sistema estiver armado, a central lê a direção e a distância
   do radar cadastrado e publica uma missão por BLE.
4. **Voo:** um ESP32 na base do drone aceita a missão, conecta-se ao Wi-Fi do
   Tello, decola, gira até a direção do radar, voa a distância cadastrada, grava
   1 s de vídeo, volta pelo mesmo caminho e pousa.
5. **Vídeo:** o ESP32 devolve o vídeo H.264 à central por BLE, e a central o
   envia à API (`PUT /ocorrencias/:id/video`), que o converte em MP4.
6. **Painel:** o operador vê os radares num mapa sobre imagem de satélite. Um
   radar com ocorrência pendente pisca em vermelho; a janela dele mostra a
   assinatura da detecção e o vídeo do drone. O operador marca a ocorrência
   como analisada.

O HC-SR04 mede só a distância na direção para onde aponta. Ele não dá a posição
exata nem o tipo do objeto: por isso a confirmação é feita pela câmera do drone.

## Arquitetura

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

Há dois caminhos para registrar ocorrências na API:

- **HTTP**, usado pela central LoRa (`Radar/receptor`). É o caminho principal.
- **MQTT**, para radares que tenham Wi-Fi próprio: publicam no Mosquitto e a
  API grava a mensagem no banco.

## Componentes

| Componente | Pasta | Tecnologia | Função |
| --- | --- | --- | --- |
| Radar | [Radar/ScannerLoRa.ino](Radar/ScannerLoRa.ino) | Arduino, RadioLib, ESP32Servo | Varre os setores com o HC-SR04 e transmite as detecções por LoRa |
| Central | [Radar/receptor](Radar/receptor/README.md) | Arduino, RadioLib, NimBLE, FreeRTOS | Recebe LoRa, registra na API, publica a missão por BLE e repassa o vídeo |
| Central de teste do drone | [Radar/ReceptorLoRa_drone](Radar/ReceptorLoRa_drone/README.md) | Arduino, NimBLE | Igual à central, sem LoRa: dispara missões de teste pelo Monitor Serial |
| Teste de Wi-Fi | [Radar/Conexoes/WiFi](Radar/Conexoes/WiFi/README.md) | Arduino | Conecta ao Wi-Fi e envia ocorrências simuladas à API |
| Controle do drone | [Drone/ControleDrone.ino](Drone/README.md) | Arduino, TelloESP32, NimBLE | Executa a missão no Tello e devolve o vídeo |
| Banco | [Cloud/db](Cloud/db/init.sql) | PostgreSQL 17 | Radares, ocorrências e vídeos |
| Broker | [Cloud/mosquitto](Cloud/mosquitto/) | Mosquitto 2.0 | Recebe ocorrências por MQTT, com senha e ACL |
| API | [Cloud/api](Cloud/README.md#api) | Node.js 20+, Express 5, pg, ffmpeg | REST de radares e ocorrências, vídeo e imagem de satélite |
| Painel | [Cloud/valkyreye](Cloud/README.md#front-end) | React | Mapa dos radares, ocorrências, vídeos e reposicionamento |
| Encapsulamento | [modelagem 3d](modelagem%203d/) | STL | Caixa impressa em 3D para o radar |

`Cloud/ScannerLoRa.ino` e `Cloud/ReceptorLoRa.ino` são versões antigas e
simplificadas (o receptor só imprime na serial). Use as da pasta `Radar/`.

## Hardware

| Item | Qtd. | Uso |
| --- | --- | --- |
| Heltec WiFi LoRa 32 V3 (ESP32-S3 + SX1262) | 1 por radar + 1 central | Radar e central |
| Sensor ultrassônico HC-SR04 | 1 por radar | Medição de distância (até ~4 m) |
| Servo motor (ex.: SG90) | 1 por radar | Varredura dos setores |
| Divisor de tensão para o ECHO | 1 por radar | O ECHO do HC-SR04 sai em 5 V; o ESP32 aceita 3,3 V |
| ESP32 (ou outro Heltec V3) | 1 | Controle do drone na base |
| DJI Tello | 1 | Voo e vídeo |
| Computador ou servidor com Docker | 1 | API, banco, broker e painel |

Ligações do radar (Heltec V3):

| Função | GPIO |
| --- | --- |
| HC-SR04 TRIG | 19 |
| HC-SR04 ECHO (via divisor) | 20 |
| Servo (sinal) | 21 |
| LoRa NSS / SCK / MOSI / MISO | 8 / 9 / 10 / 11 |
| LoRa RESET / BUSY / DIO1 | 12 / 13 / 14 |

O rádio usa 915 MHz, BW 125 kHz, SF7, CR 4/5, sync word privado, preâmbulo 8 e
TCXO 1,8 V. Confira se a frequência é permitida na sua região e se corresponde
ao hardware das placas.

## Organização do repositório

```text
ValkyrEye/
├── Radar/
│   ├── ScannerLoRa.ino             firmware do radar
│   ├── receptor/                   central LoRa → API → BLE (usar esta)
│   ├── ReceptorLoRa_drone/         central de teste do drone, sem LoRa
│   └── Conexoes/WiFi/              teste de Wi-Fi com dados simulados
├── Drone/
│   └── ControleDrone.ino           ESP32 da base: missão BLE → Tello
├── Cloud/
│   ├── docker-compose.yml          db + mqtt + api
│   ├── .env.example                modelo de configuração
│   ├── db/                         schema SQL (fonte da verdade)
│   ├── mosquitto/                  configuração, ACL e senhas do broker
│   ├── secrets/                    chave do Google Earth Engine (fora do git)
│   ├── api/                        API REST (Express)
│   └── valkyreye/                  painel web (React)
├── docs/ARQUITETURA.md             fluxo, contrato do alerta e decisões
└── modelagem 3d/Encapsulamento.stl caixa do radar
```

## Início rápido

### 1. Plataforma (Cloud)

Pré-requisitos: Docker com Compose v2 e Node.js 20+.

```bash
cd Cloud
cp .env.example .env          # troque POSTGRES_PASSWORD e as senhas MQTT
docker compose up -d --build  # sobe db, mqtt e api
curl localhost:8080/health    # {"status":"ok","mqtt":"conectado"}
```

Cadastre um radar com a distância (m) e a direção (graus a partir do norte,
sentido horário) em relação à central:

```bash
curl -X POST localhost:8080/radares -H 'Content-Type: application/json' \
  -d '{"id": "radar-01", "distancia": 120, "direcao": 45}'
```

Abra o painel:

```bash
cd valkyreye
npm install
npm start                     # http://localhost:3000
```

A imagem de satélite já vem configurada: o `Cloud/.env` define
`GEE_PROJECT=velkyreye` e a chave da conta de serviço do Google Earth Engine
fica em `Cloud/secrets/gee-service-account.json`. Para usar outra conta, veja
[Cloud/README.md](Cloud/README.md#imagem-de-satélite). Sem a chave o painel
funciona, só sem o fundo de satélite.

### 2. Radar

1. Na IDE do Arduino, instale o suporte às placas ESP32 e as bibliotecas
   **RadioLib 7.4.0** e **ESP32Servo**.
2. Coloque `ScannerLoRa.ino` numa pasta `ScannerLoRa/`, selecione **Heltec WiFi
   LoRa 32 V3** e carregue.
3. Ao ligar, o radar mede cada setor para calibrar a distância de referência.
   Deixe a área livre nesse momento.

### 3. Central

1. Instale **RadioLib 7.4.0** e **NimBLE-Arduino 2.x**.
2. Carregue [Radar/receptor/receptor.ino](Radar/receptor/README.md) no segundo
   Heltec V3.
3. No Monitor Serial (115200 baud, **Nova linha**), escolha a rede Wi-Fi,
   informe a senha e o endereço da API (`IP:8080`).
4. Envie `A` para armar o drone. O sistema começa **desarmado**: as ocorrências
   são registradas, mas nenhum voo é disparado. Envie `R` para reconfigurar a
   rede.

`RADAR_ID` no sketch precisa ser igual ao id cadastrado na API (`radar-01`).

### 4. Drone

1. Instale **TelloESP32 1.0.1** e **NimBLE-Arduino 2.x**.
2. Ajuste as constantes no topo de [Drone/ControleDrone.ino](Drone/README.md),
   principalmente `TELLO_HEADING_DEG` (para onde o nariz do Tello aponta na
   base) e `MAX_FLIGHT_CM`, e carregue no ESP32 da base.
3. Posicione o Tello na base, junto à central, sempre com a mesma orientação.

Para testar o drone sem radar, use
[Radar/ReceptorLoRa_drone](Radar/ReceptorLoRa_drone/README.md) e envie `M` no
Monitor Serial: ele cria uma ocorrência de teste e manda o drone voar 1 a 2 m
numa direção aleatória. Faça isso numa área livre de pelo menos 2 m de raio.

### Testes sem hardware

```bash
# Ocorrência pelo HTTP
curl -X POST localhost:8080/ocorrencias -H 'Content-Type: application/json' \
  -d '{"radar": "radar-01", "assinatura": [[0, 300], [45, 120], [90, 310]]}'

# Ocorrência pelo MQTT
docker compose exec mqtt mosquitto_pub -h localhost -u radar -P '<MQTT_RADAR_PASSWORD>' -q 1 \
  -t valkyreye/radares/radar-01/ocorrencias -m '{"assinatura": [[0, 300], [45, 120]]}'

# Vídeo de teste para a ocorrência 1
ffmpeg -f lavfi -i testsrc=size=640x480:rate=15 -t 1 -c:v libx264 -f h264 teste.h264
curl -X PUT localhost:8080/ocorrencias/1/video \
  -H 'Content-Type: application/octet-stream' --data-binary @teste.h264
```

Testes do painel: `cd Cloud/valkyreye && npm test`.

## Protocolos e contratos

### LoRa (radar → central)

Texto `DETECT,<setor>,<distância_cm>`, por exemplo `DETECT,2,85.4`. O setor vai
de 0 a 6 e vira ângulo multiplicado por 30 (setor 2 = 60°). A mensagem ainda não
leva o id do radar nem número de sequência, então a central assume **um único
radar**. O contrato completo planejado (com `sensor_id`, `sequence` e
confirmação) está em [docs/ARQUITETURA.md](docs/ARQUITETURA.md#contrato-lógico-do-alerta-versão-1).

### API REST

Base `http://<servidor>:8080`, corpo JSON, erros `{"erro": "..."}`.

| Método | Rota | Descrição |
| --- | --- | --- |
| `GET` | `/health` | Estado da API, do banco e do MQTT |
| `GET` `POST` | `/radares` | Lista ou cria radares (`id`, `distancia`, `direcao`) |
| `GET` `PATCH` `DELETE` | `/radares/:id` | Consulta, altera ou remove um radar |
| `GET` `POST` | `/ocorrencias` | Lista (filtros `radar`, `analisada`, `limit`, `offset`) ou cria (`radar`, `assinatura`) |
| `GET` `PATCH` `DELETE` | `/ocorrencias/:id` | Consulta, altera (ex.: `analisada`) ou remove |
| `PUT` `GET` `DELETE` | `/ocorrencias/:id/video` | Recebe H.264 bruto (até 1 MB) e converte em MP4, serve o MP4 ou remove |
| `GET` | `/satelite?lat=&lon=&raio=` | PNG Sentinel-2 em torno de um ponto |

A `assinatura` é uma lista de pares `[ângulo_graus, distância_cm]`; distância
`0` significa "sem eco". Detalhes, códigos de status e o modelo de dados estão
em [Cloud/README.md](Cloud/README.md#api).

### MQTT

| Item | Valor |
| --- | --- |
| Broker | `mqtt://<servidor>:1883`, sem TLS |
| Usuário | `radar` / `MQTT_RADAR_PASSWORD` |
| Tópico | `valkyreye/radares/<id>/ocorrencias` |
| Corpo | `{"assinatura": [[ângulo, cm], ...]}`, `timestamp` opcional |
| QoS | 1 (a API só confirma depois de gravar) |

### BLE (central ↔ base do drone)

A central anuncia um serviço com duas características: **Missão** (texto) e
**Vídeo** (cabeçalho de 8 bytes com id e tamanho, seguido dos blocos).

```text
central: IDLE → MISSION,<id>,<direção°>,<distância m>
drone:   ACK,<id>                      (ou FAIL,<id>,<motivo>)
drone:   envia o vídeo pela característica Vídeo
central: RECEIVED,<id>                 (ou ERROR,<id>,<motivo>)
```

Sem `ACK` em 60 s a missão é cancelada; sem vídeo em 5 min ela é encerrada. Os
UUIDs e os detalhes estão em [Radar/receptor](Radar/receptor/README.md#missão-do-drone-ble).

## Painel web

- Mapa centrado na central, norte para cima, com cada radar posicionado por
  `distancia` e `direcao`.
- Fundo de satélite Sentinel-2 (10 m/pixel) obtido pelo Google Earth Engine a
  partir da localização do navegador.
- Mover com arrastar, setas ou toque; zoom com roda, pinça ou `+`/`-`; botão
  para reenquadrar todos os radares.
- Radar com ocorrência pendente fica vermelho e pulsando. A janela mostra a
  assinatura em fatias ao redor do radar e o vídeo do drone, quando houver.
- **Marcar como analisada** encerra todas as pendentes do radar.
- **Reposicionar** permite arrastar o radar para o local correto e gravar a nova
  posição, com opção de desfazer por 15 s.
- Atualiza radares e ocorrências a cada 10 s.

## Limitações conhecidas

- **Sem confirmação no rádio:** pacotes LoRa perdidos não são reenviados, e
  retransmissões HTTP ou MQTT podem gerar ocorrências duplicadas.
- **Fila em RAM:** a central guarda até 32 detecções e um vídeo de até 150 kB;
  reiniciar a placa perde tudo.
- **Uma missão por vez:** ocorrências durante um voo ficam sem vídeo.
- **Navegação do Tello:** não há GPS. O voo usa posicionamento visual, que
  acumula erro com a distância e precisa de chão texturizado e bem iluminado.
  Valide em distâncias curtas e em área sem obstáculos.
- **A base precisa ficar junto à central**, porque direção e distância dos
  radares são medidas a partir dela.
- **Classificação** das imagens (`pessoa`, `animal`, `outro`, `inconclusivo`)
  ainda não implementada.

## Segurança

- A API **não tem autenticação**. Não a exponha fora de uma rede confiável.
- O broker MQTT exige usuário e senha e restringe tópicos por ACL, mas não usa
  TLS: senhas e dados trafegam em texto puro.
- O PostgreSQL só é publicado em `127.0.0.1`.
- `.env` e `Cloud/secrets/` estão no `.gitignore`. Não versione senhas nem a
  chave do Google Cloud.
- O drone decola sozinho quando o sistema está armado. Arme só com a área de voo
  livre e com alguém no local capaz de interromper a operação.

## Documentação detalhada

| Documento | Conteúdo |
| --- | --- |
| [docs/ARQUITETURA.md](docs/ARQUITETURA.md) | Fluxo de dados, perfis de voo, contrato do alerta, condições de operação e decisões pendentes |
| [Cloud/README.md](Cloud/README.md) | Modelo de dados, API, MQTT, painel, satélite, backup e alteração do schema |
| [Radar/README.md](Radar/README.md) | Visão geral dos firmwares de radar |
| [Radar/receptor/README.md](Radar/receptor/README.md) | Central: configuração, BLE, fila e limites |
| [Radar/ReceptorLoRa_drone/README.md](Radar/ReceptorLoRa_drone/README.md) | Teste do drone sem radar |
| [Radar/Conexoes/WiFi/README.md](Radar/Conexoes/WiFi/README.md) | Teste de Wi-Fi e dados simulados |
| [Drone/README.md](Drone/README.md) | ControleDrone |
| [modelagem 3d/README.md](modelagem%203d/README.md) | Arquivos de impressão 3D |
