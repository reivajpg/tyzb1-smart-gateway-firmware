#!/usr/bin/env bash
# Check AP station accounting using a dedicated Linux Wi-Fi interface and NetworkManager.
set -euo pipefail
export LC_ALL=C

if (( $# != 3 )); then
    echo "Usage: $0 GATEWAY_IP TEST_WIFI_INTERFACE SETUP_SSID" >&2
    exit 2
fi
gateway=http://$1:8080
test_interface=$2
ssid=$3
password=${GW_AP_PASSWORD:-smartgateway}
profile=tyzb1-station-test-$$
ap_open=0
test_link_down=0

if [[ $(nmcli -g GENERAL.STATE device show "$test_interface") != '30 (disconnected)' ]]; then
    echo "Use a dedicated, disconnected NetworkManager Wi-Fi interface" >&2
    exit 2
fi

control() { curl -fsS --max-time 10 -X POST "$gateway/$1"; }
cleanup() {
    sudo nmcli con delete "$profile" >/dev/null 2>&1 || true
    if (( test_link_down )); then
        sudo ip link set dev "$test_interface" up || true
    fi
    if (( ap_open )); then
        control ap/close >/dev/null || true
    fi
}
trap cleanup EXIT

wait_for_count() {
    local expected=$1 status attempt
    for attempt in {1..40}; do
        status=$(curl -fsS --max-time 4 "$gateway/wifi" 2>/dev/null || true)
        if [[ " $status " == *" stations=$expected "* ]]; then
            printf '%s\n' "$status"
            return 0
        fi
        sleep 2
    done
    echo "Timed out waiting for $expected AP station(s)" >&2
    return 1
}

control ap/open
ap_open=1
wait_for_count 0
sudo nmcli con add type wifi ifname "$test_interface" con-name "$profile" ssid "$ssid" \
    wifi-sec.key-mgmt wpa-psk wifi-sec.psk "$password" ipv4.never-default yes \
    ipv4.ignore-auto-dns yes ipv6.method disabled connection.autoconnect no >/dev/null

sudo nmcli -w 40 con up "$profile" >/dev/null
wait_for_count 1
curl -fsS --max-time 8 --interface "$test_interface" http://192.168.43.1/ >/dev/null
sudo nmcli con down "$profile" >/dev/null
wait_for_count 0

sudo nmcli -w 40 con up "$profile" >/dev/null
wait_for_count 1
sudo ip link set dev "$test_interface" down
test_link_down=1
wait_for_count 0
