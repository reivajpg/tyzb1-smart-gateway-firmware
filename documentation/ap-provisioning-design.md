# Wi-Fi provisioning

The provisioning manager owns station association and the setup access point.
The SDK fast-connect record is bypassed. The gateway starts the protected
setup AP when credentials are absent and uses a retry schedule to rejoin a
saved network after link loss. After five minutes offline it opens a fallback
AP. When both interfaces are active, the AP follows the station channel.

The setup AP runs captive DNS and HTTP. The portal scans for nearby networks,
labels bands from the channel and accepts either a listed or manually entered
SSID. A candidate is tested before it replaces the saved credentials. A
failed join returns to setup with the previous record intact. An accepted
candidate is written to the alternate flash record sector and verified
before it becomes active on reboot.

Associated setup clients and recent portal activity suppress background
rejoins that could interrupt setup. An idle button or fallback AP can close
automatically. The no-credentials AP stays available for provisioning.

The pure state machine is in `gw_prov_fsm.c`. SDK operations, the captive portal,
and credential persistence have separate modules. See the [firmware guide](../fw/README.md)
and [provisioning checks](../fw/tests/gw_prov/README.md).
