# Command reference

Replace the example IPv4 addresses with your gateway and image server
addresses. Use the [firmware guide](../fw/README.md) for building, serial
backups and guarded restoration.

```sh
gateway_ip=192.0.2.20
ota_host=192.0.2.10
curl -fsS "http://$gateway_ip:8080/version"
curl -fsS "http://$gateway_ip:8080/wifi"
curl -fsS "http://$gateway_ip:8080/boot"
curl -fsS "http://$gateway_ip:8080/ota/status"
nc "$gateway_ip" 81
```

To serve an image and wait for confirmation in the other slot:

```sh
scripts/lan-ota-install.sh "$gateway_ip" "$ota_host" build/runs/run.XXXXXXXX/images tyzb1-v1.0
```

`scripts/ota-rollback-cut-tests.sh GATEWAY_IP OTA_HOST` is a hardware test.
It needs an image server already running and exercises recovery by installing
never-confirming images in each slot.

`scripts/s7-station-test.sh GATEWAY_IP TEST_WIFI_INTERFACE SETUP_SSID` tests
setup AP station counts using an otherwise disconnected NetworkManager
interface. Use a separate interface for the route to the gateway.
