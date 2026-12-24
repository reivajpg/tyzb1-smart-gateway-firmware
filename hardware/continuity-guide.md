# Guía de continuidad — FL-S211-V1.1

Objetivo: cerrar el mapa de pines real de esta PCB antes de adaptar el
firmware. Todo se mide **sin alimentación** (USB-C desconectado),
multímetro en continuidad/Ω. Apunta cada resultado en las tablas; con
eso se rellena `gw_board_fl_s211.h`.

Datasheets en [`datasheets/`](datasheets/):
[WBRG1](datasheets/WBRG1-Module-Datasheet.pdf) ·
[ZS3L](datasheets/ZS3L-Module-Datasheet.pdf).
Ojo: en el datasheet del WBRG1, los «Pin NN» de la tabla son pines del
chip RTL8721CSM, no posiciones del módulo; las posiciones físicas se
identifican con la figura *Bottom View* (sección 2.1). En el ZS3L los
números 1–22 sí son pines del módulo.

## Diagrama lógico esperado

De los pads serigrafiados en el reverso y de las tablas *gateway* de
ambos datasheets, el cableado lógico debería ser:

```text
USB-C 5V ── U3 (regulador) ── 3V3 ──┬── WBRG1 (U1)
                                     └── ZS3L  (U2, pin 8)

WBRG1 TX0  PA18 ────────────────► ZS3L PD01 pin 10  (UART_RX)
WBRG1 RX0  PA19 ◄──────────────── ZS3L PD00 pin 11  (UART_TX)
WBRG1 RTS0 PA16 ────────────────► ZS3L PA03 pin 6   (UART_CTS)
WBRG1 CTS0 PA17 ◄──────────────── ZS3L PA04 pin 7   (UART_RTS)
WBRG1 GPIO ?    ────────────────► ZS3L RST  pin 1   (reset, activo bajo)
WBRG1 GPIO ?    ────────────────► ZS3L ADC_PC01 pin 2 (bootload:
                                  bajo en reset = Gecko bootloader)
Coexistencia BT/Zigbee (PTA, puede o no estar cableada):
WBRG1 PRI PB1 / REQ PA26 / GNT PA27 ◄─► ZS3L PB00/PC00/PB01
                                  (pines 13/4/14, pull-down 1,5 kΩ)

Pads del reverso (hipótesis a confirmar):
  LOG_TX / LOG_RX ── WBRG1 LogTx PA7 / LogRx PA8 (UART de log/flasheo)
  TX1 / RX1       ── WBRG1 TX1 PA12 / RX1 PA13 (UART1)
  TX / RX         ── ZS3L TXD pin 16 / RXD pin 15 (UART alterno)
  Z_DIO / Z_CLK   ── ZS3L DIO pin 18 / CLK pin 19 (SWD)
  CHIP_EN         ── WBRG1 EN
  RST             ── ¿ZS3L RST pin 1 o WBRG1?
  433DIO / 433CLK ── módulo 433 MHz no poblado (ignorar)
  GND / 3V3       ── alimentación
K1 ── WBRG1 GPIO ? (botón)      D1/D8 ── WBRG1 GPIO ? (LED)
```

En el TYZB1 upstream el reset es PA28 y el boot PB4; en otro gateway
WBRG1+ZS3L el reset va a PB13. No des por hecho ninguno: se mide.

## Preparación

- Placa sin alimentar, fuera de la carcasa, sobre superficie aislante.
- Puntas finas; los castellados del WBRG1 van a 1,5 mm y los del
  ZS3L a 2 mm. Si puedes, foto cenital impresa para anotar posiciones.
- Referencia de orientación en las fotos del repo: frontal con USB-C
  arriba, antena WBRG1 a la izquierda, antena ZS3L a la derecha,
  K1/D1/D8 abajo.
- Continuidad «directa» = < 2 Ω. Si mides ~10–100 Ω puede haber
  resistencia serie; si mides kΩ a GND/3V3 es pull-down/pull-up:
  anótalo, también es información.

## Paso 1 — Alimentación y masas

| Medida | Esperado | Resultado |
| --- | --- | --- |
| Pad GND ↔ carcasa USB-C | ~0 Ω | |
| Pad 3V3 ↔ ZS3L pin 8 | ~0 Ω | |
| Pad 3V3 ↔ GND | kΩ o abierto (no corto) | |

## Paso 2 — Pads del reverso contra módulos

Para cada pad, busca continuidad contra los castellados de U1/U2 y
anota a qué pin de módulo llega. Empieza por los fáciles (SWD y log),
que además confirman la orientación de cada módulo.

| Pad | Hipótesis | Pin encontrado | Ω |
| --- | --- | --- | --- |
| Z_DIO | ZS3L 18 (DIO) | | |
| Z_CLK | ZS3L 19 (CLK) | | |
| LOG_TX | WBRG1 LogTx (PA7) | | |
| LOG_RX | WBRG1 LogRx (PA8) | | |
| TX1 | WBRG1 TX1 (PA12) | | |
| RX1 | WBRG1 RX1 (PA13) | | |
| TX | ZS3L 16 (TXD) | | |
| RX | ZS3L 15 (RXD) | | |
| CHIP_EN | WBRG1 EN | | |
| RST | ¿ZS3L 1? | | |

## Paso 3 — Enlace WBRG1 ↔ ZS3L (el crítico)

Desde cada pin del ZS3L, barre los castellados del WBRG1 hasta
encontrar continuidad. Identifica el pin del WBRG1 con la figura
*Bottom View* del datasheet (ten en cuenta que el módulo está girado
en la PCB: antena a la izquierda).

| ZS3L | Función gateway | WBRG1 encontrado | ¿Coincide con TYZB1? |
| --- | --- | --- | --- |
| 10 PD01 | UART_RX | (esperado TX0/PA18) | |
| 11 PD00 | UART_TX | (esperado RX0/PA19) | |
| 6 PA03 | UART_CTS | (esperado RTS0/PA16) | |
| 7 PA04 | UART_RTS | (esperado CTS0/PA17) | |
| 1 RST | reset | (TYZB1: PA28) | |
| 2 ADC_PC01 | bootload | (TYZB1: PB4) | |
| 4 PC00 | REQUEST (PTA) | | |
| 13 PB00 | PRIORITY (PTA) | | |
| 14 PB01 | GRANT (PTA) | | |
| 5 PA00 | RX_ACT | | |
| 12 PC02 | Shared_REQ | | |

Extra: mide resistencia de ZS3L pin 2 y pines PTA (4/12/13) a GND;
el datasheet pide pull-down de 1,5 kΩ. Anota el valor.

## Paso 4 — Botón y LED

| Elemento | Medida | Resultado |
| --- | --- | --- |
| K1 (cada terminal) | continuidad a GND y a castellados WBRG1, en reposo y pulsado | |
| D1 ánodo/cátodo | pin WBRG1 y si el otro lado va a GND o 3V3 (con R serie) | |
| D8 ánodo/cátodo | idem | |

En TYZB1: botón PB23 activo bajo, LED rojo PA25 y azul PB22 activos
altos. Aquí D1/D8 pueden ser otros colores/pines: el color se confirma
luego alimentando con la placa de serie, no hace falta ahora.

## Paso 5 — Cierre

Con las tablas rellenas se actualizan `gw_board_fl_s211.h` y la tabla
de `fl-s211-v1.1.md`, y recién entonces tiene sentido compilar y
preparar el plan de flasheo con backup previo (dump completo del
WBRG1 por LOG UART y backup SWD del ZS3L por Z_DIO/Z_CLK).
