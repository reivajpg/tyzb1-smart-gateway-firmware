# TYZB1 hardware and wiring

The Smart Gateway TYZB1 is labelled **5 V ⎓ 1 A**. Its PCB silkscreen reads **JZZWG-TY2.0**. The board contains a Tuya WBRG1 (Realtek RTL8721CSM) and a Tuya ZS3L (Silicon Labs EFR32MG21). Two full flash reads established an 8 MiB WBRG1 flash map on the tested board.

## WBRG1 to ZS3L

| Function | WBRG1 pin |
| --- | --- |
| UART0 TX / RX | PA18 / PA19 |
| UART0 RTS / CTS | PA16 / PA17 |
| Radio reset | PA28, active low, 100 ms pulse |
| Radio boot select | PB4. Low during reset selects Gecko bootloader, high starts the NCP |
| Button | PB23, active low, internal pull-up in custom firmware |
| Firmware LED assignments | PA25 red and PB22 blue, active high. Physical color and polarity are inferred from the board configuration |

UART0 runs at 115200 baud, 8 data bits, no parity, one stop bit. The running NCP uses RTS/CTS. The Gecko bootloader transfer runs with hardware flow control off.

## WBRG1 serial console

| Serial adapter | Gateway P4 |
| --- | --- |
| Ground | GND |
| TX | LOG_RX |
| RX | LOG_TX |

Use a 3.3 V logic adapter after verifying the signal level. Power the gateway from its own USB supply and leave VCC and CHIP_EN disconnected. For a Raspberry Pi with the serial console disabled, physical pins 6, 8 and 10 are ground, TX and RX respectively.

P4 is marked `VCC, GND, RX, TX, LOG_TX, LOG_RX, CHIP_EN`. Confirm the orientation on your board before connecting. P3 is marked `TXD, RXD, M-RST, 433SWCLK, 433SWDIO, Z-SWCLK, Z-SWDIO`. The procedures here use P4 and the wired internal radio controls.

For UART download mode on the tested board, connect LOG_TX to ground through a resistor at power-up, then remove that strap before starting UART communication. A 1 kΩ resistor is used in the referenced AmebaD procedure. Confirm the ROM's repeated `0x15` bytes at 115200 with `scripts/rtl_readonly.py probe`. See the [firmware guide](../fw/README.md#3-plan-and-flash).
