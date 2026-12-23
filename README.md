# TYZB1 Smart Gateway open firmware

> **About this fork:** this fork targets a different carrier board
> than upstream. Upstream was developed and hardware-validated on the
> TYZB1 PCB silkscreened `JZZWG-TY2.0`; **this fork is for the
> `FL-S211-V1.1` PCB** pictured below, which carries the same Tuya
> WBRG1 (RTL8721CSM) Wi-Fi module and ZS3L (EFR32MG21) Zigbee module
> but may wire the ZS3L reset/boot lines, button and LEDs to
> different WBRG1 pins. Board adaptation, pin-verification status
> and procedure live in
> [hardware/fl-s211-v1.1.md](hardware/fl-s211-v1.1.md) on the
> `fl-s211-v1.1` branch. **Do not flash the FL-S211-V1.1 with
> upstream pin defaults until that verification is complete.**
>
> ![FL-S211-V1.1 front: WBRG1 and ZS3L modules, USB-C, K1 button](hardware/images/fl-s211-v1.1-front.jpg)
>
> ![FL-S211-V1.1 back: labelled test pads](hardware/images/fl-s211-v1.1-back.jpg)


Turn a Tuya-based Smart Gateway into a local Wi-Fi Zigbee coordinator for Home Assistant or Zigbee2MQTT. Firmware `tyzb1-v1.0` runs on the WBRG1 Wi-Fi module, provisions Wi-Fi through a captive portal, and exposes the ZS3L Zigbee radio over TCP.

| Item | Details |
| --- | --- |
| Product | Smart Gateway |
| Model | TYZB1 |
| PCB marking | See the [hardware guide](hardware/README.md) for the silkscreen |
| Wi-Fi module | Tuya WBRG1, Realtek RTL8721CSM (AmebaD) |
| Zigbee module | Tuya ZS3L, Silicon Labs EFR32MG21 |
| Power input | 5 V ⎓ 1 A |
| Sold on | AliExpress |

## Features

- ✅ **Wi-Fi setup portal**. A WPA2 setup AP opens when no Wi-Fi is configured, or after five minutes offline. The captive portal scans 2.4 GHz networks and labels the band from the channel. The gateway retries the saved network automatically and runs the setup AP on the station's channel when connected.
- ✅ **Button**. Release after 60–1,200 ms to toggle the setup AP. The no-credentials AP stays open, and a join in progress queues the toggle. Release after 4–6 s to request OTA if Wi-Fi is connected and a button OTA host was configured at build time. Release after 10 s or more to erase saved Wi-Fi and reboot. Holding for 3 s within the first 5 s after boot forces the setup AP and consumes the short-press and OTA actions for that hold.
- ✅ **Status LEDs**. Red is steady at boot and flashes quickly on error. Blue blinks while joining, flashes briefly every 3 s when online without a bridge client, and stays on with a client. Red and blue alternate in setup or quickly during OTA. Both blink in offline fallback; with the setup AP open online, red blinks alongside the normal blue indication. A candidate Wi-Fi join uses fast blue, a failed join gives three fast red flashes, and a saved configuration shows steady blue. Both LEDs light together when a hold is ready to erase Wi-Fi.
- ✅ **LAN OTA with recovery**. Dual image slots, confirmation after 90 s of stable connected operation, automatic rollback, a 30 s watchdog, and rejection of corrupted or truncated transfers. The underlying firmware was exercised on hardware with USB power cuts during an update, during trial boot and just before a rollback boot, and with resets after each rollback step.
- ✅ **Zigbee coordinator bridge**. TCP port 80 carries the ZS3L UART stream for ZHA (`socket://<gateway-ip>:80`) or Zigbee2MQTT (`tcp://<gateway-ip>:80`). mDNS publishes `smart-gateway.local` and `_zigbee-coordinator._tcp` on the local link.
- ✅ **Zigbee radio upgrade over Wi-Fi, no soldering**. `POST /zigbee/reset?boot=0&flow=0` enters the Gecko bootloader. The supplied tool uploads an application-only GBL by XMODEM with an allow-list that excludes bootloader and Secure Element updates. Hardware validation upgraded EmberZNet 6.5.5 (EZSP 7) to 8.2.2.0 build 436 (EZSP 18).
- ✅ **Zigbee2MQTT `ember` in Home Assistant**. The upgraded radio meets the driver's EZSP 13 minimum. Hardware validation covered network formation, restart and reboot recovery, permit join, and a Tuya TS0041 button reporting single, double and hold actions and battery level. See the [current EmberZNet adapter documentation](https://www.zigbee2mqtt.io/guide/adapters/emberznet.html).
- ✅ **HTTP control API**. Station port 8080 serves the following routes.

| Method and route | Purpose |
| --- | --- |
| `GET /`, `GET /version` | Board, firmware version, OTA slot and confirmation |
| `GET /boot`, `GET /wifi`, `GET /ota/status` | Boot state, Wi-Fi and AP state, OTA progress |
| `GET` or `POST /ota?host=<ota-host>[&port=8000]` | Pull `OTA_All.bin` from an explicit IPv4 address |
| `GET` or `POST /reboot` | Restart the gateway |
| `POST /zigbee/reset?boot=B&flow=F` | Reset radio with boot pin and hardware flow control each set to 0 or 1 |
| `POST /ap/open`, `POST /ap/close`, `POST /wifi/drop-test` | **Test only**. Exercise setup AP and Wi-Fi recovery |
| `POST /boot/rollback-test`, `POST /boot/watchdog-test` | **Test only**. Arm a trial rollback or stop watchdog feeding |
| `GET` or `POST /ota?host=<ota-host>&rollback_test=1[&cut=K]` | **Test only**. Install a never-confirming image and optionally reset after rollback step 1–5 |

## Hardware and pinout

| Signal from WBRG1 | Pin and mode |
| --- | --- |
| ZS3L reset | PA28, active low |
| ZS3L boot select | PB4, low for bootloader, high for NCP |
| ZS3L UART0 | TX PA18, RX PA19, RTS PA16, CTS PA17. 115200 baud, 8N1 |
| User button | PB23, active low |
| Firmware LED assignments | Red PA25, blue PB22, active high |

The external LOG UART is on P4. See the [hardware guide](hardware/README.md) for serial wiring and the [flash map](documentation/hardware-delta.md) for write boundaries.

## Building

Use Linux with Git, GNU Make, Python 3, GNU coreutils, user and mount namespaces, and the 32-bit runtime for the pinned ASDK compiler. Follow the [build guide](fw/README.md#1-build) to fetch the public AmebaD SDK revision and its bridge integration. Run `fw/tools/build.sh` twice in the same checkout and compare the two `images/sha256.txt` manifests. The build pins the input revisions, toolchain and timestamp and applies the [SDK patches](fw/patches/README.md) in order.

The setup AP is `SmartGateway-XXXX`, where `XXXX` is the device suffix. Its default password is `smartgateway`. To override it, set `GW_AP_PASSWORD` in the build environment or define the quoted C macro `GW_PROV_AP_PASSWORD`. While connected to the setup AP, open [the setup portal](http://192.168.43.1/) if the phone does not open it automatically.

## Flashing the first time

1. Confirm the model and modules. Use a regulated 5 V supply and verify the LOG UART logic level before attaching a serial adapter. Use the [serial wiring guide](hardware/README.md).
2. Prepare `pyserial` and the [pinned serial tools](fw/README.md#2-serial-tools). Enter the WBRG1 ROM's documented UART download mode and verify it with `rtl_readonly.py probe`.
3. Capture two independent full 8 MiB reads. Compare them byte-for-byte, check the per-chunk verification metadata, and keep both dumps and the recorded SHA-256 offline.
4. Generate the guarded plan from the build's `images/` directory using `fw/tools/make-plan.py`. Run `rtl_flash.py flash` with the backup and its recorded checksum as a dry run. Verify the plan and the preflight against the connected chip before adding `--confirm WRITE`.
5. Restart into normal boot, open the setup portal and configure Wi-Fi. Keep the backup for [guarded restoration](fw/README.md#4-restore).

Copyable commands are in the [serial flashing procedure](fw/README.md#3-plan-and-flash).

## OTA updating

Serve the build's `OTA_All.bin` over plain HTTP, then request the update with the server's IPv4 address. Replace both documentation addresses with addresses on your LAN.

```sh
# In the images directory, on the host that will serve the build
python3 -m http.server 8000 --bind 192.0.2.10

# In another terminal
curl -fsS 'http://192.0.2.20:8080/ota?host=192.0.2.10'
curl -fsS 'http://192.0.2.20:8080/ota/status'
curl -fsS 'http://192.0.2.20:8080/boot'
```

Wait for the other slot to report `confirmed=1`. The button's optional OTA source is empty by default. To enable it, build with `GW_OTA_HOST` set to the serving host's IPv4 address. See [OTA mechanics and recovery](fw/README.md#5-runtime-lan-ota).

## Upgrading the Zigbee radio

1. Stop ZHA or Zigbee2MQTT so the flasher can take the single TCP bridge connection.
2. Download `zs3l_zigbee_ncp_8.2.2.0_115200.gbl` from the [community project](https://github.com/dzerik/zs3l-ncp-flash-over-network/blob/master/config/zs3l_zigbee_ncp_8.2.2.0_115200.gbl). Verify its size is **213,968 bytes** and its SHA-256 is `d8909832ad9f1200aad6a09555fe116c14da2a220e54da9accd1514e8e295333`.
3. Replace the documentation address with your gateway address. Check the Gecko menu, then upload and confirm the bootloader reports completion.

```sh
gateway_ip=192.0.2.20
python3 scripts/zs3l_flash.py --host "$gateway_ip" menu --boot 0
python3 scripts/zs3l_flash.py --host "$gateway_ip" upload --boot 0 --gbl zs3l_zigbee_ncp_8.2.2.0_115200.gbl
```

Upload requests a normal NCP restart on success. To return to normal NCP mode after a menu-only probe, run `python3 scripts/zs3l_flash.py --host "$gateway_ip" run`. Start the coordinator client again and check that it reports the expected EZSP version. Upgrading replaces the stock radio application. The WBRG1 backup only covers its own flash.

## Home Assistant and Zigbee2MQTT

Use one coordinator client at a time. In ZHA, choose EZSP and enter `socket://<gateway-ip>:80` manually if discovery is unavailable. For Zigbee2MQTT with the upgraded ZS3L, use the following configuration.

```yaml
serial:
  adapter: ember
  port: tcp://<gateway-ip>:80
  baudrate: 115200
```

This is the configuration validated on hardware. The gateway handles RTS/CTS on its physical UART itself, so no `rtscts` option is needed. The TCP connection carries the UART data stream. A stable local Wi-Fi link matters for a serial-over-TCP coordinator. See the [Zigbee2MQTT remote adapter guidance](https://www.zigbee2mqtt.io/advanced/remote-adapter/connect_to_a_remote_adapter.html).

## Testing

```sh
bash fw/tests/gw_prov/run.sh all
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests
python3 -I fw/tests/gw_prov/check_printf.py fw/component/common/example/gw_prov fw/patches
```

The Python tests use the serial dependencies in the [firmware guide](fw/README.md#2-serial-tools) and a simulated chip. See the [provisioning test guide](fw/tests/gw_prov/README.md) for the ARM compiler option.

## Limitations

- Wi-Fi is 2.4 GHz only.
- The Tuya cloud and Tuya app are unsupported.
- The original Tuya ZS3L application cannot be restored by this project once replaced. The Gecko bootloader remains in place.
- Closing the setup AP can briefly interrupt the station link. The firmware detects stalled reception and rejoins.
- The mDNS advertisement is link-local. Use a manual coordinator address across networks.

## Safety

Use the tools only on your own TYZB1 and keep the original WBRG1 backups. Serial writes are range-checked and verified by read-back. The control API, Zigbee bridge and HTTP OTA operate without authentication. Keep these ports on a trusted LAN. OTA validates image structure, board identity and transfer consistency, and assumes a trusted firmware source.

## Credits and license

TYZB1 Smart Gateway open firmware contributors. Thanks to Realtek and the bridge integration contributors for the AmebaD build inputs, pvvx for the serial transport, and dzerik for the ZS3L upgrade work. Project-owned code is released under the [MIT License](LICENSE). See [third-party notices](NOTICE.md).
