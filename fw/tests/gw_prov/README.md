# Provisioning and OTA host checks

From the repository root, run `bash fw/tests/gw_prov/run.sh all` for source
hygiene, sanitized and optimized C99 host suites, and ARM compiler checks if the
ASDK compiler is available. Set `GW_PROV_ARM_GCC` to its executable to enable ARM
checks with a non-default toolchain location. No serial hardware is used.

| Suite | Coverage |
| --- | --- |
| `record`, `save` | Credential records, interruption recovery and save requests |
| `dns`, `http` | Captive DNS and portal parsing/rendering, including malformed inputs |
| `fsm`, `button` | Wi-Fi recovery and setup, button timing, forced AP and station counting |
| `config`, `secure` | Board identity, timer bounds, flash windows, credentials and memory wiping |
| `ota`, `ota_writer`, `boot` | Required OTA source, image boundaries, writes, slot switching and rollback |

Run `python3 -I fw/tests/gw_prov/check_printf.py fw/component/common/example/gw_prov fw/patches`
to check format specifiers accepted by the SDK console. The separate
`bash fw/tests/glue-host/run.sh` exercises LED patterns and flash-guard logic.
