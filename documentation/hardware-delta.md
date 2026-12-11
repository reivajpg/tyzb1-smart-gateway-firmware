# TYZB1 flash map

The tested WBRG1 has an 8 MiB flash. The stock application uses a different
slot layout from the pinned AmebaD SDK. The stock alternate image header was
at `0x286000`. The open firmware uses the SDK's two slots below `0x200000`.

All offsets here are flash-relative. End addresses are exclusive.

| Range | Use |
| --- | --- |
| `0x000000–0x002000` | KM0 boot image window |
| `0x002000–0x004000` | SDK reserve, skipped by the guarded plan |
| `0x004000–0x006000` | KM4 boot image window |
| `0x006000–0x0FC000` | Open firmware OTA1 |
| `0x0FC000–0x107000` | SDK settings and OTA2 header sector cleared by the initial plan |
| `0x106000–0x1FC000` | Open firmware OTA2 |
| `0x260000–0x262000` | Two alternating Wi-Fi record sectors, erased in stock reads |
| `0x282000–0x285000` | Stock Realtek FTL |
| `0x286000–0x4D6920` | Observed stock alternate image and PSRAM payload |
| `0x500000–0x7D7000` | Stock Tuya data stores |
| `0x7D7000–0x800000` | Protected Tuya key and configuration region |

The initial serial plan writes the two boot windows and the OTA1 payload,
then clears the SDK settings span. A serial restore can put the saved bytes
back across all windows used by the open firmware. Runtime LAN OTA writes
only to the SDK slots, including their reserved rollback sectors.

UART, button and LED pins are listed in the [hardware guide](../hardware/README.md).
The radio reset and boot lines are driven by WBRG1 GPIOs. They do not appear in
the WBRG1 flash map.
