# Receptor de teste do drone (`ReceptorLoRa_drone.ino`)

Cópia de [receptor.ino](../receptor/README.md) **sem LoRa**, para testar o
[ControleDrone](../../Drone/README.md) sem radar. Mesma placa (Heltec WiFi LoRa
32 V3), mesmas bibliotecas e mesma configuração de Wi-Fi e servidor pelo
Monitor Serial.

Envie `M` no Monitor Serial para disparar uma missão:

1. O receptor cria na API uma ocorrência de teste para `RADAR_ID`, com
   assinatura `[[0, 0]]` (sem eco), só para ter onde gravar o vídeo. O radar
   precisa estar cadastrado.
2. Ele publica por BLE `MISSION,<id>,<direção>,<distância>`, com direção
   aleatória entre 0 e 359,9° e distância aleatória entre 1 e 2 m
   (`TEST_MIN_DISTANCE_M`/`TEST_MAX_DISTANCE_M`).
3. O resto é igual ao receptor normal: o drone aceita, gira, voa, grava 1 s,
   volta, pousa e devolve o vídeo por BLE. O receptor envia o vídeo para
   `PUT /ocorrencias/<id>/video`, e ele aparece na janela do radar no painel.

Um `M` com uma missão em andamento é ignorado. Envie `R` para reconfigurar o
Wi-Fi e o servidor. A direção é relativa ao norte, e o drone a converte usando
`TELLO_HEADING_DEG`. Teste em área livre de pelo menos 2 m de raio ao redor da base.

As ocorrências de teste ficam pendentes no painel. Marque-as como analisadas
ou remova-as com `DELETE /ocorrencias/<id>`, que também apaga o vídeo.

Compilação conferida para `esp32:esp32:heltec_wifi_lora_32_V3` (ESP32 3.3.11,
NimBLE-Arduino 2.6.0): 1114476 bytes de programa (33%) e 52432 bytes de memória
global (16%).
