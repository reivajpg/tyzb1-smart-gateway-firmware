#!/bin/sh
# Rollback interruption test on hardware: for K=1..5 install the never-confirming test image with
# a reset after rollback step K, and wait until the previous confirmed image runs again with
# rolled_back=1. Then a normal OTA to the other slot, confirm, and the same in the other direction.
if [ "$#" -ne 2 ]; then
  echo "Usage: $0 GATEWAY_IP OTA_HOST" >&2
  exit 2
fi
G=http://$1:8080
ota_host=$2
log() { echo "$(date +%T) $*"; }
wait_for() { # pattern timeout_s
  end=$(( $(date +%s) + $2 )); prev=""
  while [ $(date +%s) -lt $end ]; do
    v=$(curl -s -m3 $G/boot)
    [ -n "$v" ] && [ "$v" != "$prev" ] && { log "  $v"; prev="$v"; }
    case "$v" in $1) return 0;; esac
    sleep 4
  done
  return 1
}
slot() { curl -s -m3 $G/boot | sed -n 's/.*boot=confirmed slot=\(OTA[12]\).*/\1/p'; }
run_dir() {
  s=$(slot); [ -n "$s" ] || { log "FAIL: not confirmed"; exit 1; }
  for K in $1; do
    log "cut K=$K from confirmed $s"
    r=$(curl -fsS -m10 "$G/ota?host=$ota_host&rollback_test=1&cut=$K") || exit 1; log "  $r"
    sleep 20
    if wait_for "*boot=confirmed*slot=$s*rolled_back=1*" 420; then log "PASS K=$K back on $s"; else log "FAIL K=$K"; exit 1; fi
    sleep 5
  done
}
run_dir "${KS1:-1 2 3 4 5}"
log "normal OTA to the other slot"
s=$(slot); curl -fsS -m10 "$G/ota?host=$ota_host" >/dev/null || exit 1; sleep 20
wait_for "*boot=confirmed*rolled_back=0*" 300 || { log "FAIL normal OTA"; exit 1; }
[ "$(slot)" != "$s" ] || { log "FAIL slot unchanged"; exit 1; }
run_dir "${KS2:-1 2 3 4 5}"
log "ALL CUT TESTS PASSED"
