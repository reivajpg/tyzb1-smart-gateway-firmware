# Firmware design decisions

- **Provisioning** uses a WPA2 setup AP with a build-time password. Open emergency mode is disabled by default. Saved Wi-Fi settings use two verified records so interruption of a write leaves the prior record available.
- **LAN OTA** pulls a single image over HTTP from an explicit IPv4 address. It assumes a trusted LAN and uses the inactive SDK slot, boot confirmation and rollback. The default build has no button OTA source.
- **First install and recovery** use the documented serial download mode, a guarded writer and an independently verified original backup from the target gateway. The protected stock key and configuration area is outside the write plan.
- **Zigbee upgrades** use the existing Gecko bootloader and an application-only GBL. Bootloader, Secure Element and debug settings are outside this update procedure.
