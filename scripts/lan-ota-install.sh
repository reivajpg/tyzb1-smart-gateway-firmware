#!/usr/bin/env bash
# Serve one build on the specified LAN address and wait for confirmation.
set -euo pipefail

if (( $# != 4 )); then
    echo "Usage: $0 GATEWAY_IP OTA_HOST IMAGE_DIR EXPECTED_VERSION" >&2
    exit 2
fi
gateway=http://$1:8080
ota_host=$2
image_dir=$3
expected=$4
[[ -s $image_dir/OTA_All.bin ]] || { echo "Missing OTA_All.bin in image directory" >&2; exit 2; }

python3 -m http.server 8000 --bind "$ota_host" --directory "$image_dir" &
server_pid=$!
trap 'kill "$server_pid" 2>/dev/null || true' EXIT

for attempt in {1..30}; do
    kill -0 "$server_pid" 2>/dev/null || exit 1
    if curl -fsSI --max-time 2 "http://$ota_host:8000/OTA_All.bin" >/dev/null 2>&1; then
        break
    fi
    if (( attempt == 30 )); then
        echo "Image server did not become ready" >&2
        exit 1
    fi
    sleep 1
done

before=$(curl -fsS --max-time 3 "$gateway/version")
case "$before" in
    *" slot=OTA1 "*) target=OTA2 ;;
    *" slot=OTA2 "*) target=OTA1 ;;
    *) echo "Could not determine the current OTA slot" >&2; exit 1 ;;
esac
curl -fsS --max-time 10 "$gateway/ota?host=$ota_host"
previous=
for attempt in {1..75}; do
    version=$(curl -fsS --max-time 3 "$gateway/version" 2>/dev/null || true)
    if [[ -n $version && $version != "$previous" ]]; then
        printf '%s %s\n' "$(date +%T)" "$version"
        previous=$version
    fi
    case "$version" in
        *"fw=$expected slot=$target confirmed=1 "*)
            curl -fsS --max-time 3 "$gateway/boot"
            exit 0
            ;;
    esac
    sleep 4
done
echo "Update did not reach confirmed $expected in $target" >&2
exit 1
