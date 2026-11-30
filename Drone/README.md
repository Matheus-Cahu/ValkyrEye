# Drone

## ControleDrone (ESP32 + Tello)

[ControleDrone.ino](ControleDrone.ino) roda em um ESP32 junto à base do Tello e
executa as missões publicadas pelo [receptor da central](../Radar/receptor/README.md):

1. Conecta por BLE ao receptor e consulta a missão a cada segundo. Ao receber
   `MISSION,<ocorrência>,<direção>,<distância>`, confirma com `ACK`.
2. Desliga o BLE, entra no Wi-Fi do Tello, confere a bateria e decola.
3. Gira da orientação inicial (`TELLO_HEADING_DEG`) até a direção do radar,
   voa a distância cadastrada em comandos de até 3 m, grava 1 s de vídeo,
   volta de ré pelo mesmo caminho, desfaz o giro e pousa.
4. Desliga o Wi-Fi e entrega o vídeo ao receptor por BLE (até 5 tentativas),
   ou `FAIL,<ocorrência>,<motivo>` se não houver vídeo.

A gravação começa no primeiro SPS do fluxo H.264, para o clipe conter
SPS/PPS e um quadro-chave; sem eles a API não consegue montar o MP4. Se nenhum
SPS chegar em 3 s, grava assim mesmo e a conversão pode falhar.

Ajustes no topo do sketch:

| Constante | Padrão | Uso |
| --- | --- | --- |
| `TELLO_HEADING_DEG` | `0` | Para onde o nariz do Tello aponta na base (graus a partir do norte). Posicione o drone sempre assim |
| `MAX_FLIGHT_CM` | `3000` | Missões mais distantes são recusadas (`FAIL`) |
| `STOP_BEFORE_CM` | `0` | Para antes do radar, por exemplo para enquadrá-lo |
| `FLIGHT_SPEED_CM_S` | `60` | Velocidade dos deslocamentos |
| `MIN_BATTERY_PERCENT` | `30` | Bateria mínima para decolar |

Bibliotecas: **TelloESP32 1.0.1** e **NimBLE-Arduino 2.x** (testado com 2.6.0).
O sketch compila para `esp32:esp32:esp32` e `esp32:esp32:heltec_wifi_lora_32_V3`.

Limites:

- A base precisa estar junto à central: direção e distância do radar são
  medidas a partir dela.
- O Tello não tem GPS. O deslocamento usa o posicionamento visual, que
  acumula erro com a distância e depende de chão texturizado e iluminado.
  Valide com distâncias curtas e área livre de obstáculos.
- Uma falha no caminho de ida ou de volta pousa o drone onde ele estiver.
- O alcance do Wi-Fi do Tello limita a distância entre o ESP32 e o drone.

## Coordenador no Raspberry Pi (alternativa)

Coordenador no Raspberry Pi para receber alertas da central por USB/serial,
consultar o cadastro de sensores e comandar o DJI Tello por Wi-Fi. O primeiro
perfil de missão é decolar de uma base fixa, girar para um setor calibrado,
capturar imagens da câmera frontal e pousar automaticamente.

O Tello comum não fornece navegação por GPS para ir até a posição de um sensor.
O cadastro precisa guardar a rotação relativa a uma orientação de partida
reproduzível. Captura e upload acontecem no Pi; o envio à nuvem pode usar uma
segunda conexão de rede ou ocorrer após o pouso.

## Primeiro serviço do Pi

O arquivo [coordinator.py](coordinator.py) lê uma linha JSON por alerta da
central serial. Ele valida o sensor, elimina duplicatas em SQLite e calcula a
rotação do Tello a partir do ângulo do servo. Em voo, guarda fotos JPEG e um
arquivo JSON de metadados na pasta `outbox/`. O upload ainda depende da escolha
do serviço de nuvem.

No Raspberry Pi, instale as dependências de [requirements.txt](requirements.txt)
e copie [config.example.json](config.example.json) para `config.json`. Ajuste a
porta serial, cadastre cada sensor e calibre a orientação inicial da base.
`yaw_at_servo_zero_deg` é a rotação do Tello a partir dessa orientação quando
o servo está em `servo_zero_deg`; `servo_direction` vale `1` ou `-1` conforme o
sentido da montagem. Confirme também que o setor está visível pela câmera.

```bash
python -m pip install -r requirements.txt
cp config.example.json config.json
python coordinator.py --config config.json
```

Sem `--arm`, o serviço apenas simula e registra os alertas. Para habilitar
decolagens automáticas, defina `flight_area_ready: true` e `calibrated: true`
para os sensores verificados, conecte o Pi ao Wi-Fi do Tello e inicie:

```bash
python coordinator.py --config config.json --arm
```

Um alerta recebido em simulação fica registrado como simulado e não decola ao
ser retransmitido com o mesmo número de sequência. Para uma nova missão, o
sensor deve emitir um novo alerta. A central deve emitir uma linha UTF-8 JSON
por alerta, terminada em `\n`, com o [contrato definido aqui](../docs/ARQUITETURA.md).
O programa também aceita `--stdin` para simulação sem porta serial.

O fluxo e as condições de operação estão em [Arquitetura](../docs/ARQUITETURA.md).
