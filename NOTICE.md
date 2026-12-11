# Third-party notices

## Realtek AmebaD SDK and bridge integration

The MIT license in this repository covers project-owned code. The files under `fw/patches/` include context from the Realtek SDK and the gateway bridge integration. Existing upstream copyright and license terms continue to apply to that material. The SDK checkout, ASDK toolchain, binaries and integration checkout are separate inputs governed by their own notices. Use the pinned revisions in [base.lock](fw/tools/base.lock) and consult the notices supplied with those inputs. The official SDK is available from [Realtek AmebaD](https://github.com/Ameba-AIoT/ameba-rtos-d). The tested snapshots are the [SDK fork](https://api.github.com/repositories/835943224) and the [bridge integration](https://api.github.com/repositories/1395271798).

The code under `fw/component/` uses SDK interfaces and the SDK mDNS library. The SDK source and library are obtained separately at build time.

## Serial tools

The serial scripts use pvvx's `rtltool.py` and Realtek's `imgtool_flashloader_amebad.bin`, fetched separately and checked against [vendor.sha256](tools/vendor.sha256). Credit to [pvvx](https://github.com/pvvx) and Realtek.

## ZS3L radio upgrade

The XMODEM sender in `scripts/zs3l_flash.py` follows code from dzerik's [zs3l-ncp-flash-over-network](https://github.com/dzerik/zs3l-ncp-flash-over-network), copyright (c) 2026 dzerik, under the [upstream MIT license](https://github.com/dzerik/zs3l-ncp-flash-over-network/blob/master/LICENSE). The MIT permission and warranty text in [LICENSE](LICENSE) applies to that contribution with the preceding copyright notice.

The separately downloaded `zs3l_zigbee_ncp_8.2.2.0_115200.gbl` contains Silicon Labs EmberZNet firmware. The project includes no copy of that image. Consult the community project's notices and Silicon Labs' terms for firmware redistribution.

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| `zs3l_zigbee_ncp_8.2.2.0_115200.gbl` | 213968 | `d8909832ad9f1200aad6a09555fe116c14da2a220e54da9accd1514e8e295333` |
