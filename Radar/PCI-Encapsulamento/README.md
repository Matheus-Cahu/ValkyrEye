\# PCI e Encapsulamento do Radar (`ValkyrEye-Radar`)



Projeto de placa de circuito impresso (KiCad) e encapsulamento 3D para o nó

sensor do ValkyrEye, integrando a placa \*\*Heltec WiFi LoRa 32 V3.1\*\*, o sensor

ultrassônico \*\*HC-SR04\*\*, o conector do \*\*servo motor\*\*, a entrada de

alimentação \*\*5 V\*\* e o divisor resistivo de proteção do pino `ECHO`.



!\[Referência de montagem da PCI no encapsulamento](Montagem.png)



\## Especificações da PCI



| Parâmetro | Valor |

| --- | --- |

| \*\*Dimensões da placa\*\* | `115 × 76 mm` (para vão interno de `120 × 80 mm`) |

| \*\*Camadas de cobre\*\* | \*\*Face simples\*\* (cobre apenas em `B.Cu`, sem vias — adequada para confecção caseira/fresagem) |

| \*\*Largura das trilhas\*\* | `1,0 mm` (definida em `ValkyrEye-Radar.kicad\_dru`) |

| \*\*Fixação mecânica\*\* | 4 furos M3 (`H1`–`H4`, Ø 3,2 mm), espaçadores de `2,4 mm` entre o fundo da caixa e a face inferior da PCI |

| \*\*Aberturas da caixa\*\* | Frente: 2 aberturas de `17,2 mm` (`26 mm` entre centros) para o HC-SR04; traseira: recorte central de `26 mm` para USB-C e 5 V |



\## Lista de componentes (BOM)



| Referência | Componente / Valor | Footprint | Função |

| --- | --- | --- | --- |

| `U2` | Heltec WiFi LoRa 32 V3.1 | `Heltec\_WiFi\_LoRa\_32\_V3\_1` | Microcontrolador ESP32-S3 + rádio LoRa SX1262 |

| `U1` | Sensor ultrassônico HC-SR04 | `XCVR\_HC-SR04` | Medição de distância (5 V) |

| `J3` | Barra de pinos 1×3 (passo 2,54 mm) | `Servo\_1x03\_P2.54mm` | Conexão do servo motor (PWM, +5 V, GND) |

| `J4` | Borne 1×2 (passo 5,08 mm) | `Entrada\_1x02\_P5.08mm` | Entrada de alimentação externa 5 V |

| `R1` | Resistor `1 kΩ` axial | `Resistor\_Axial\_P7.62mm` | Divisor de tensão do `ECHO` (lado 5 V) |

| `R2` | Resistor `1 kΩ` axial | `Resistor\_Axial\_P7.62mm` | Divisor de tensão do `ECHO` (em série com `R3`) |

| `R3` | Resistor `820 Ω` axial | `Resistor\_Axial\_P7.62mm` | Divisor de tensão do `ECHO` (lado GND) |

| `H1`–`H4` | Furos M3 (Ø 3,2 mm) | `MountingHole\_3.2mm\_M3` | Fixação da placa no encapsulamento |



\## Conexões principais



| Sinal | Heltec V3.1 (`U2`) | Destino |

| --- | --- | --- |

| `/+5V` | `J2.2` (`5V`) | `J4.1` (Entrada 5 V), `U1.1` (HC-SR04 VCC), `J3.2` (Servo VCC) |

| `GND` | `J2.1` (`GND`) | `J4.2`, `U1.4`, `J3.3`, `R3.2` |

| `/TRIG` | `J2.18` (`GPIO19`) | `U1.2` (HC-SR04 `TRIG`) |

| `/ECHO\_3V3` | `J2.17` (`GPIO20`) | Ponto médio do divisor `R1` (`1 kΩ`) / `R2+R3` (`1,82 kΩ`) a partir de `U1.3` (`ECHO`) |

| `/SERVO\_PWM` | `J2.16` (`GPIO21`) | `J3.1` (Sinal PWM do servo) |



\### Proteção do sinal `ECHO` (5 V → 3,3 V)



O pino `ECHO` do HC-SR04 opera em 5 V, enquanto os GPIOs da ESP32-S3 toleram no

máximo 3,3 V. O divisor formado por `R1 = 1 kΩ` e `R2 + R3 = 1,82 kΩ` reduz o

sinal para aproximadamente \*\*3,23 V\*\* (`5 V × 1,82 / 2,82`), protegendo a entrada

`GPIO20`.



\### Notas de montagem e firmware



\- Esta pinagem (`TRIG=19`, `ECHO=20`, `SERVO=21`) corresponde exatamente ao

&#x20; firmware \[`Radar/ScannerLoRa.ino`](../ScannerLoRa.ino).

\- A entrada dedicada de 5 V (`J4`) alimenta o conjunto e ajuda a evitar quedas

&#x20; de tensão provocadas pelos picos de corrente do servo.

\- Na Heltec V3.1, o `GPIO21` é compartilhado com o pino `OLED\_RST` do display

&#x20; integrado; portanto, o OLED da placa não deve ser inicializado enquanto o

&#x20; servo estiver nesse pino.



\## Arquivos nesta pasta



\- `ValkyrEye-Radar.kicad\_pro` / `.kicad\_sch` / `.kicad\_pcb` / `.kicad\_dru`:

&#x20; projeto completo, esquemático, layout e regras de fabricação no KiCad.

\- `ValkyrEye.kicad\_sym`, `ValkyrEye.pretty/`, `sym-lib-table`, `fp-lib-table`:

&#x20; símbolos e footprints locais do projeto.

\- `Encapsulamento-HC-SR04.stl` e `HC-SR04.step`: caixa 3D para impressão e

&#x20; modelo 3D do sensor.

\- `Montagem.png`: guia visual de posicionamento e medidas de encaixe.

