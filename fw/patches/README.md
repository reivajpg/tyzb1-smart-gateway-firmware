# SDK patches

The build applies the pinned gateway integration patch first, then copies the
project's `fw/component/` tree into `component/` and removes the old portal
entry from the KM4 Makefile. It applies the
`fw/patches/*.patch` stack in filename order after the copy. Use numeric prefixes
to make dependencies explicit. Generate patches relative to the SDK root, with
`a/` and `b/` paths, against the tree produced by all preceding steps.

The board configuration plugs in at
`fw/component/common/example/gw_prov/gw_prov_config.h`. Keep the WBRG1
GPIO assignments, button polarity, UART configuration and flash capacity in that
header. The gateway glue and the SDK integration patches can include it from
`component/common/example/gw_prov/`. Any remaining edits to SDK sources or
Makefiles belong in this numbered patch stack. Refer to the
[TYZB1 flash map](../../documentation/hardware-delta.md) for the
evidence behind the board configuration.

## Stack

| Patch | File | Change |
|---|---|---|
| 0001 | `project_hp/asdk/make/utilities_example/Makefile` | Build `gw_prov/*.c` (incl. `gw_prov_ota.c`, `gw_prov_ota_writer.c`, `gw_ota.c`, `gw_prov_boot.c`, `gw_boot.c`, `gw_mdns.c`); exclude both the superseded portal and the SDK HTTP OTA example |
| 0002 | `component/common/example/example_entry.c` | `gw_prov_install_hooks()` after the fast-connect setup (no read or write of `FAST_RECONNECT_DATA` 0x105000); `gw_prov_start()` before the bridge |
| 0003 | `component/common/api/network/src/wlan_network.c` | SDK auto-reconnect disabled; the manager reconnects |
| 0004 | `component/common/example/socket_tcp_trx/example_socket_tcp_trx_1.c` | Radio sequence via `gw_zigbee_open()`; listener follows `gw_prov_sta_ip()` and rebinds on change; LEDs via `gw_led` |
| 0005 | `project/.../inc/inc_hp/platform_opts.h` | Set `CONFIG_EXAMPLE_OTA_HTTP` to 0: the SDK example's own button task never starts. LAN OTA is `gw_prov/gw_ota.c` |
| 0006 | `component/common/example/socket_tcp_trx/gateway_diag.c` | Banner ends with `board=TYZB1 fw=... host=smart-gateway` |
| 0007 | `component/common/api/at_cmd/atcmd_wifi.c` | Masks `ATW1`/`ATW4` passphrase echoes and clears the optional `ATW?` password response |
| 0008 | `component/common/api/wifi/wifi_conf.c` | Masks station and concurrent AP passwords printed by `wifi_show_setting()` |
| 0009 | `component/common/api/wifi/wifi_simple_config.c`, `wifi_wps_config.c` | Masks passwords and password lengths printed by SimpleConfig/WPS helpers |
| 0011 | `component/common/example/socket_tcp_trx/gateway_diag.[ch]` | OTA progress events `ota_start` ... `ota_failed` and `reboot_request` for the `:81` stream (`fw/README.md` section 5). Adds lines only |
| 0012 | `component/common/example/socket_tcp_trx/gateway_diag.[ch]` | Boot confirmation, rollback, watchdog and mDNS events `boot_unmanaged` ... `mdns_error` (`tyzb1-v1.0`, `fw/README.md` section 5). Adds lines only |
| 0013 | `component/common/network/mDNS/mDNSPlatform.c` | `mDNSPlatformHostname()` returns `gw_mdns_hostname()` (`smart-gateway`) instead of `ameba` |
| 0014 | `component/common/example/socket_tcp_trx/gateway_diag.[ch]` | Wi-Fi test hook and OTA evidence events `ap_open` ... `ota_rx_nopbuf` (`tyzb1-v1.0`, `fw/README.md` sections 5 and 9). Adds lines only |
| 0015 | `component/common/network/lwip/lwip_v2.0.2/port/realtek/freertos/ethernetif.c` | Counts Wi-Fi RX frames dropped for lack of a `PBUF_POOL` buffer (`gw_eth_rx_nopbuf`, before the existing "Cannot allocate pbuf" print) for `/ota/status`. Adds lines only; lwIP pool sizes unchanged |
| 0016 | `component/common/network/lwip/lwip_v2.0.2/port/realtek/freertos/ethernetif.c` | Counts frames the driver hands up on the STA interface (`gw_eth_rx_sta_frames`, `xnetif[0]` only) for the STA receive watch after a STA <-> STA+AP switch (`tyzb1-v1.0`, `fw/README.md` section 9). Adds lines only |
| 0017 | `component/common/example/socket_tcp_trx/example_socket_tcp_trx_1.c`, `gateway_diag.[ch]` | `SO_REUSEADDR` before `bind()` on the :80 bridge and :81 diagnostics listeners, so a rebind after a STA rejoin does not wait 2*`TCP_MSL` (120 s) for `TIME_WAIT` connections (`lwipopts.h` has `SO_REUSE 1`); event `sta_rx_stall` (`tyzb1-v1.0`). Adds lines only (one comma) |

The custom build does not compile or call the SDK HTTP OTA example or
`http_update_ota()`. Runtime LAN OTA uses the project's own
writer (`gw_prov/gw_prov_ota_writer.c`, `gw_prov/gw_ota.c`) on the flash_api.
Patch number 0010 is unused. The `OTA_HOST`
substitution exists only for the pinned `--baseline` reference build. Files with
CRLF line endings (0002, 0003, 0005, 0007, 0008, 0009, 0013, 0015, 0016) keep CRLF in the
patch bytes.
