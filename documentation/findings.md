# Hardware validation findings

- The RTL8721CSM board reported 2.4 GHz-only capability. Channel-based band labels were checked against actual scans.
- The captive portal counted a real station on association and returned to zero after normal and abrupt departure.
- Opening setup during a connected station session put both interfaces on the same channel. Closing the AP can leave the SDK station receive path stalled. The firmware detects the stall, then rejoins and rebinds the LAN listeners.
- OTA was exercised in both slot directions. Truncated and corrupted images were rejected, the watchdog and rollback behaved as expected, and resets after each rollback step recovered in both directions. Physical USB power cuts exercised the update write, trial and rollback recovery paths.
- A stable 5 V supply is important during flash erase. A weak supply caused resets during this operation.
- The ZS3L was upgraded over the TCP UART bridge. Zigbee2MQTT formed and resumed a network, accepted joins, and received TS0041 button actions and a battery report. ZHA discovery and probing were also exercised.
