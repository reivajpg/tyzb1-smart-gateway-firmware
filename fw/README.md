# TYZB1 firmware guide

## 1. Build

The Realtek AmebaD SDK (`ambd_sdk`) and the bridge integration are separate,
public Git inputs. This build uses their exact revisions in [base.lock](tools/base.lock).
The current official SDK is linked in [NOTICE](../NOTICE.md). Its latest revision
may have different source layout, APIs or boot images from the build pin.

Run from the root of this checkout on Linux. Install Git, curl, Python 3, GNU
Make, GNU tar and coreutils, and the 32-bit glibc runtime (`libc6-i386` on
Debian/Ubuntu x86-64). Check that `unshare -rm true` succeeds.

```bash
set -euo pipefail

fetch_input() {
    local repo_id=$1 destination=$2 commit=$3 url
    url=$(curl -fsSL "https://api.github.com/repositories/$repo_id" |
        python3 -c 'import json,sys; print(json.load(sys.stdin)["clone_url"])')
    git init -q "$destination"
    git -C "$destination" fetch --no-tags --depth=1 "$url" "$commit"
}

mkdir -p build/deps
sdk_commit=$(awk '$1 == "BASE_COMMIT" {print $2}' fw/tools/base.lock)
integration_commit=$(awk '$1 == "INTEGRATION_COMMIT" {print $2}' fw/tools/base.lock)
fetch_input 835943224 build/deps/ambd_sdk "$sdk_commit"
fetch_input 1395271798 build/deps/gateway-integration "$integration_commit"

fw/tools/build.sh | tee build/build-first.log
fw/tools/build.sh | tee build/build-second.log
first=$(sed -n 's/^Images: //p' build/build-first.log)
second=$(sed -n 's/^Images: //p' build/build-second.log)
diff -u "$first/sha256.txt" "$second/sha256.txt"
```

Set `AMEBAD_SDK_REPO` and `GATEWAY_INTEGRATION_REPO` to use existing local Git
repositories containing the pinned objects. The script verifies their archives
and the extracted ASDK compiler against the lock. It applies the integration
patch, copies its sources and `fw/component/` into a fresh SDK tree, removes the
superseded portal entry, and checks and applies `fw/patches/*.patch` in order.
It verifies the bootloader hashes and the sector-rounded application size before
printing the image directory. `--prepare-only` checks SDK assembly without
compiling. `--baseline` builds the reference integration for SDK development.
Use the normal build to produce TYZB1 images.

Each run builds in its own mount namespace at the same path within the
checkout. The SDK compiler embeds some absolute source paths. Compare two
runs in the same checkout with the same options and `SOURCE_DATE_EPOCH`.
The default timestamp is pinned in the lock.

Compile-time configuration lives in
[`gw_prov_config.h`](component/common/example/gw_prov/gw_prov_config.h).
Set the build environment variable `GW_AP_PASSWORD` to override the default
`smartgateway`, or supply a quoted C string with
`-DGW_PROV_AP_PASSWORD='"your-setup-password"'` when invoking the compiler
directly. The header also accepts the `GW_AP_PASSWORD` C macro. A password
must contain 8–63 printable ASCII characters. Set `GW_OTA_HOST` in the build
environment to enable button-initiated OTA from that IPv4 address. The
default is empty. The HTTP API always takes an explicit host.

## 2. Serial tools

Install `pyserial` in a virtual environment. Download only the two runtime
dependencies from the pinned pvvx distribution and check their pinned
checksums before running the serial tools.

```sh
python3 -m venv .venv
. .venv/bin/activate
python3 -m pip install pyserial==3.5
mkdir -p build tools/vendor
curl -fsSL https://api.github.com/repos/pvvx/pvvx.github.io/git/blobs/09db4a1b1bd1f1b5501d1f61f8757486f8a57aaa |
    python3 -c 'import base64,json,sys; sys.stdout.buffer.write(base64.b64decode(json.load(sys.stdin)["content"]))' > build/serial-tools.zip
unzip -p build/serial-tools.zip wbrg1/rtltool.py > tools/vendor/rtltool.py
unzip -p build/serial-tools.zip wbrg1/imgtool_flashloader_amebad.bin > tools/vendor/imgtool_flashloader_amebad.bin
(cd tools/vendor && sha256sum -c ../vendor.sha256)
```

To use an existing verified dependency directory, set `RTL_VENDOR_DIR`.
Always enter the chip through the guarded wrappers below.

## 3. Plan and flash

Use the [LOG UART wiring](../hardware/README.md#wbrg1-serial-console) and UART
download mode. Stop any serial monitor that has the port open. The example
uses a USB-to-UART adapter at `/dev/ttyUSB0`. Set `serial_port=/dev/serial0`
for a Raspberry Pi's configured hardware UART.

```bash
set -e
serial_port=/dev/ttyUSB0
umask 077
mkdir -p dumps/original
python3 scripts/rtl_readonly.py --port "$serial_port" probe
python3 scripts/rtl_readonly.py --port "$serial_port" dump dumps/original/original-1.bin
# Re-enter ROM download mode for the independent second read.
python3 scripts/rtl_readonly.py --port "$serial_port" dump dumps/original/original-2.bin
cmp dumps/original/original-1.bin dumps/original/original-2.bin
sha256sum dumps/original/original-1.bin > dumps/original/original-1.sha256
```

Review both dump reports. Every chunk checksum must agree. Keep the two
identical backups and their recorded digest before making a write. If the
stock firmware runs again between backup and preflight, a later full read can
be supplied as `--snapshot`. It may differ only inside the stock runtime area
`0x500000–0x800000`.

With `first` set by the build commands above, generate the plan and run its
read-only preflight.

```bash
fw/tools/make-plan.py "$first"
original=dumps/original/original-1.bin
read -r original_sha256 _ < dumps/original/original-1.sha256
python3 scripts/rtl_flash.py --port "$serial_port" --original "$original" \
    --original-sha256 "$original_sha256" flash build/flash-plan/plan.json
```

Inspect the preflight before running the confirmed write in the same download
session.

```bash
python3 scripts/rtl_flash.py --port "$serial_port" --original "$original" \
    --original-sha256 "$original_sha256" --confirm WRITE flash build/flash-plan/plan.json
```

The guard checks flash windows independently of the manifest. Both boot
images are pinned. The writer verifies the programmed bytes against the
image and checks the device checksum. On an existing TYZB1 install, use
`flash --over-tyzb1` for the guarded reflash path with a preserved original
backup. Its preflight recognizes the current image's board marker and permits
runtime changes in the OTA and credential regions.

## 4. Restore

The plan generator prints the exact restore ranges for the image. Use
`restore --range START-END` for each of those ranges, with the original dump
and its recorded checksum. Run a dry run first, then add `--confirm WRITE`.
To also remove all changes made by later OTA and Wi-Fi provisioning, the
guarded restoration command accepts the complete set of affected windows:

```bash
python3 scripts/rtl_flash.py --port "$serial_port" --original "$original" \
    --original-sha256 "$original_sha256" restore \
    --range 0x000000-0x002000 --range 0x004000-0x1FC000 --range 0x260000-0x262000
```

This procedure restores the WBRG1. The separate radio flash lives on the ZS3L.

## 5. Runtime LAN OTA

The OTA listener is bound to the station IP on port 8080. `GET` and `POST
/ota?host=<ota-host>` pull `OTA_All.bin` from the supplied IPv4 address on
port 8000 by default. A request returns HTTP 202 when the worker is queued.
Query `/ota/status` for the operation's status. The boot control checks that
the running image has confirmed before accepting another update.

The writer uses an HTTP/1.0 download to probe the image and measure its length
and checksum. It closes the connection before erasing and opens a second
download to program the inactive slot. The writer checks length, headers,
board marker, checksum and flash read-back before publishing the new slot
signature. It caps the receive window and programs flash page by page.

| Slot | Erase window | Maximum image end | Reserved sectors |
| --- | --- | --- | --- |
| OTA1 | `0x006000–0x0FC000` | `0x0FA000` | `0x0FA000–0x0FC000` |
| OTA2 | `0x106000–0x1FC000` | `0x1FA000` | `0x1FA000–0x1FC000` |

## 6. Boot confirmation, rollback and watchdog

An update starts on trial. Once the device maintains a station connection
and a bound control listener for 90 s, the running image confirms. A trial
that fails to confirm within five minutes or repeatedly resets switches back
to the previous valid image. The reserved sectors store the rollback state and
the first-sector backup used to resume an interrupted rollback. The 30 s
watchdog covers a stalled firmware heartbeat. `GET /boot` displays the result.

The test-only routes are described in [section 9](#9-http-control-api).

## 7. Serial and TCP diagnostics

The external LOG UART runs at 115200 baud. The station diagnostics stream on
port 81 reports Wi-Fi, OTA, boot and bridge events. The Zigbee serial bridge
on port 80 is a separate single-client binary stream.

## 8. mDNS and Zigbee clients

The firmware advertises `smart-gateway.local` and
`_zigbee-coordinator._tcp.local` on port 80, with `radio_type=ezsp`.
Use the gateway station IP manually if the client and gateway are on
different links. Configure a single ZHA or Zigbee2MQTT client at a time.
See the [coordinator setup examples](../README.md#home-assistant-and-zigbee2mqtt).

## 9. HTTP control API

See the [route table](../README.md#features) for the full list and request
methods. The test-only AP routes exercise the production state machine and
return 409 when the current state refuses the transition. Wi-Fi drop tests
reply before simulating loss of the station link. Watchdog and rollback
routes intentionally interrupt operation and belong on a test device.

`POST /zigbee/reset?boot=0&flow=0` enters Gecko. Both query fields are
required. `boot=1&flow=1` returns the radio to NCP operation with RTS/CTS.
Neither operation writes the EFR32. The application upload uses the radio's
own bootloader and is described in the [upgrade procedure](../README.md#upgrading-the-zigbee-radio).

## Host checks

```sh
bash fw/tests/gw_prov/run.sh all
bash fw/tests/glue-host/run.sh
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests
python3 -I fw/tests/gw_prov/check_printf.py fw/component/common/example/gw_prov fw/patches
```

For ARM compile and stack checks, set `GW_PROV_ARM_GCC` to the ASDK compiler
under `build/runs/run.XXXXXXXX/toolchain/linux/asdk-6.4.1/linux/newlib/bin/`
from a completed build or another verified installation.
