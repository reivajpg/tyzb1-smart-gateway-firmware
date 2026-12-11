#ifndef GW_MDNS_H
#define GW_MDNS_H

/*
 * TYZB1 mDNS/zeroconf (SDK glue, tyzb1-v1.0). Advertises the
 * Zigbee bridge for Home Assistant ZHA discovery while the STA has an IP:
 *   host     GW_MDNS_HOSTNAME.local (patch 0013 makes the SDK's
 *            mDNSPlatformHostname() return gw_mdns_hostname())
 *   service  "<GW_MDNS_INSTANCE> <MAC tail>._zigbee-coordinator._tcp.local",
 *            port GW_BRIDGE_PORT (80)
 *   TXT      radio_type=ezsp serial_number=<MAC, 12 hex digits>
 *            board=TYZB1 fw=<version>
 * HA (homeassistant/components/zha manifest.json zeroconf entry
 * {"type": "_zigbee-coordinator._tcp.local.", "name": "*"}, config_flow
 * async_step_zeroconf) requires radio_type (a zigpy RadioType name) and
 * serial_number (the config entry unique id) and connects to
 * socket://<host>:<port>. Nothing here sends or logs credentials.
 */

/* From gw_prov_start(): starts the "gw_mdns" task (GW_MDNS_ENABLED). */
void gw_mdns_start(void);
/* Host label for the SDK's mDNSPlatform.c (patch 0013). */
char *gw_mdns_hostname(void);

#endif
