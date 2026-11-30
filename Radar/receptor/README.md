# Receptor LoRa com envio à API (`receptor.ino`)

Sketch integrado da central **Heltec WiFi LoRa 32 V3 (SX1262)**. Recebe as
mensagens de `Radar/ScannerLoRa.ino`, imprime setor/ângulo/distância no Monitor
Serial e envia as leituras reais por HTTP à plataforma. Cada ocorrência
registrada vira uma missão por BLE para o [ControleDrone](../../Drone/README.md),
e o vídeo devolvido pelo drone segue para a API.

## Preparação na IDE do Arduino

1. Instale as bibliotecas **RadioLib 7.4.0** e **NimBLE-Arduino 2.x** (testado
   com 2.6.0) no Gerenciador de Bibliotecas. Essa versão da RadioLib usa a
   assinatura de `radio.begin(...)` adotada pelo scanner atual.
2. Selecione **Heltec WiFi LoRa 32 V3** e a porta da placa receptora.
3. Abra **receptor.ino**, nesta pasta de mesmo nome, compile e carregue.
4. Abra o Monitor Serial em **115200 baud**, com final de linha **Nova linha**.
5. Escolha a rede pelo número e informe a senha quando solicitada. Use uma
   rede aberta ou com senha pessoal; redes empresariais exigem outra configuração.
6. Informe somente `IP:porta`, por exemplo `10.56.119.91:3000`. O sketch monta
   o prefixo `http://` e acrescenta as rotas automaticamente.
7. Cadastre na plataforma o radar **radar-01**, com sua distância e direção
   reais. Ajuste `RADAR_ID` no sketch caso o cadastro use outro identificador.
   O receptor verifica esse cadastro antes de enviar ocorrências.
8. Ligue a placa transmissora com o sketch ScannerLoRa e provoque uma detecção.
   Confira a mensagem LoRa na serial e HTTP **201** após o envio à plataforma.

Envie `R` no Monitor Serial para escolher outra rede e informar novamente o
servidor. SSID, senha e endereço são solicitados novamente após reiniciar.

## Missão do drone (BLE)

O receptor anuncia um serviço BLE (`4fafc201-…-c9c331914b`). O ControleDrone
se conecta, consulta a missão e devolve o vídeo. **O sistema inicia
desarmado**: envie `A` no Monitor Serial para armar ou desarmar. Desarmado, as
ocorrências são registradas normalmente, sem voo.

Quando `POST /ocorrencias` responde 201 com o drone armado e livre, o receptor
usa a direção e a distância do radar (lidas em `GET /radares/<id>` logo antes)
para publicar a missão. Uma missão por vez: ocorrências durante um voo ficam
sem vídeo.

| Característica | UUID | Uso |
| --- | --- | --- |
| Missão | `c3b5f3a4-8f43-4c55-9d7e-3b8f2a6d1e90` | Leitura/escrita de texto (abaixo) |
| Vídeo | `beb5483e-36e1-4688-b7f5-ea07361b26a8` | Escrita: cabeçalho de 8 bytes (`uint32` id da ocorrência + `uint32` tamanho, little-endian), depois os blocos |

| Valor da missão | Quem escreve | Significado |
| --- | --- | --- |
| `IDLE` | receptor | Nada a fazer |
| `MISSION,<id>,<direção °>,<distância m>` | receptor | Missão pendente; direção a partir do norte, sentido horário, vista da central |
| `ACK,<id>` | drone | Aceita a missão; o receptor passa a `WAIT,<id>` |
| `FAIL,<id>,<motivo>` | drone | Missão abortada sem vídeo |
| `RECEIVED,<id>` | receptor | Vídeo completo recebido |
| `ERROR,<id>,<motivo>` | receptor | Cabeçalho de vídeo recusado (missão, tamanho, memória) |

Prazos: sem `ACK` em 60 s, a missão é cancelada; sem vídeo completo em 5 min
após o `ACK`, ela é encerrada. Uma queda do BLE no meio do vídeo descarta o que
chegou, e o drone pode reenviar. O vídeo (até 150 kB, em RAM) é enviado com
`PUT /ocorrencias/<id>/video?fps=15`; falhas de rede, 408, 429 e 5xx são
repetidas a cada 10 s, outros 4xx descartam o vídeo. Reiniciar a placa perde
a missão e o vídeo em memória.

Wi-Fi e BLE compartilham o rádio da placa. O modo de economia do Wi-Fi
(padrão) é exigido pelo ESP-IDF com os dois ativos; não o desative.

## Mensagens e conversão

O rádio usa os mesmos parâmetros do scanner: 915 MHz, largura de banda 125 kHz,
SF7, CR 4/5, sync word privado, preâmbulo 8, TCXO 1,8 V. Confirme que a frequência
corresponde ao hardware de ambas as placas. Pinos da V3:

| Função | GPIO |
| --- | --- |
| NSS | 8 |
| SCK | 9 |
| MOSI | 10 |
| MISO | 11 |
| RESET | 12 |
| BUSY | 13 |
| DIO1 | 14 |

Exemplo recebido: `DETECT,2,85.4`. O setor 2 corresponde a 60 graus e a distância
é medida em centímetros. Mensagens fora do formato, setores fora de 0–6 ou
distâncias não finitas/não positivas são descartados. Para cada detecção válida:

```http
POST /ocorrencias
Content-Type: application/json
```

```json
{"radar":"radar-01","analisada":false,"assinatura":[[60,85.4]]}
```

Cada ocorrência contém somente o setor detectado. Os demais setores não são
inventados nem preenchidos com leituras antigas. O timestamp é atribuído pelo
servidor no momento da gravação, não no momento de recepção pelo rádio.

## Fila e limites

- Uma tarefa FreeRTOS recebe LoRa enquanto o loop principal trata Wi-Fi,
  configuração serial e HTTP. Não há requisições de rede dentro de interrupções.
- A recepção LoRa só começa depois da primeira conexão Wi-Fi e da configuração
  do servidor; mensagens enviadas antes disso são perdidas. Se o Wi-Fi cair
  depois, a recepção continua e as leituras aguardam na fila.
- A fila armazena até **32 detecções em RAM**. Quando cheia, descarta leituras
  novas e registra `FILA CHEIA` na serial. Reiniciar a placa perde a fila.
- Envia uma detecção por ciclo, com intervalo de **10 segundos após a tentativa**.
  Se o transmissor gerar alertas mais rápido, a fila pode lotar. O parâmetro
  `SEND_INTERVAL_MS` controla essa espera.
- Cadastro indisponível mantém a leitura na fila. Falhas de transporte, HTTP
  408/429 e erros de servidor também mantêm a leitura para nova tentativa.
  Outros erros HTTP 4xx descartam a leitura rejeitada, com aviso na serial.
- Uma resposta perdida após gravação pode causar duplicata ao reenviar. A API
  e a mensagem LoRa atuais não têm identificador de evento para deduplicação.
- A mensagem LoRa atual não informa a origem: **este sketch pressupõe um único
  transmissor**, associado a `RADAR_ID`. Vários sensores exigirão incluir o ID
  no protocolo. Não há confirmação/retransmissão no protocolo de rádio atual.
- Pacotes de rádio podem se perder por interferência ou pelos intervalos de
  processamento; a tarefa separada não garante entrega.

O IP informado precisa estar acessível pela rede Wi-Fi da placa. No Docker do
projeto, a porta externa padrão da API é 8080; para usar 3000, ajuste
`API_PORT=3000` no `.env` do servidor e recrie o serviço da API.

Prefira apontar o receptor direto para a API (porta 8080). A porta 3000 costuma
ser o servidor de desenvolvimento do React, que só repassa GET à API quando a
requisição tem cabeçalho `Accept`; o sketch envia `Accept: application/json`
por isso, mas sem ele o `GET /radares/radar-01` responde 404 nessa porta.

## Validação

O contrato foi conferido com o código local da API e os parâmetros de rádio
com o scanner. Com a missão BLE, a compilação passou para
`esp32:esp32:heltec_wifi_lora_32_V3`, com o pacote ESP32 3.3.11, RadioLib 7.4.0
e NimBLE-Arduino 2.6.0: 1160403 bytes de programa (34%) e 53948 bytes de
memória global (16%). As bibliotecas usadas na checagem foram instaladas
em uma pasta temporária; instale-as também na IDE para carregar o sketch.

O fluxo físico LoRa → Wi-Fi → API e a troca BLE com o drone ainda precisam ser
validados nas placas.
Não houve gravação de firmware nem envio de ocorrências ao servidor nesta checagem.
