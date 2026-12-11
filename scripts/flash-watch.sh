#!/bin/sh
# Pi-side one-shot: listen (receive only, Pi TX pin released) until the RTL8721D ROM announces UART
# download mode, then run the guarded flash of flash-plan with --confirm WRITE.
# rtl_flash.py reads the whole chip and compares it with the original dump BEFORE the first erase,
# so a stall in that phase is retried safely (up to 6 times); once "erasing" has been logged the
# script never retries: it stops and leaves the recovery decision (restore) to the operator.
# Env: PLAN=<plan.json> (default flash-plan/plan.json), SNAPSHOT=<later full read> (see rtl_flash.py
# --snapshot), PREFLIGHT_END=0x262000 (with OVER=1: shorter preflight), SKIP_WAIT=1 when the chip is already known to be in download mode, OVER=1 to flash
# over an earlier TYZB1 flash (rtl_flash.py flash --over-tyzb1; keeps the Wi-Fi credentials).
cd "$(dirname "$0")/.." || exit 1
: "${ORIGINAL_SHA256:?set the checksum recorded when the two original backups matched}"
mkdir -p logs
umask 077
export PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
LOG=logs/flash-$(date +%Y%m%d-%H%M%S).log
trap "sudo pinctrl set 14 a0 pn" EXIT
[ -n "$SKIP_WAIT" ] || python3 - <<PY || { echo "no download mode seen" | tee -a "$LOG"; exit 1; }
import serial, subprocess, sys, time
port = serial.Serial("/dev/serial0", 115200, timeout=0.2, exclusive=True)
subprocess.run(["sudo", "pinctrl", "set", "14", "ip", "pd"], check=True)
data, end = b"", time.time() + 3600
while time.time() < end:
    data = (data + port.read(256))[-4096:]
    if data.endswith(b"\x15" * 5):
        print("UART DOWNLOAD MODE", flush=True)
        sys.exit(0)
sys.exit(1)
PY
echo "download mode seen (SKIP_WAIT=${SKIP_WAIT:-0}) $(date +%T)" >> "$LOG"
sudo pinctrl set 14 a0 pn
sleep 1
i=0
while [ $i -lt 6 ]; do
  i=$((i+1))
  echo "=== attempt $i $(date +%T)" >> "$LOG"
  python3 scripts/rtl_flash.py --original "${ORIGINAL:-dumps/original/original-1.bin}" --original-sha256 "$ORIGINAL_SHA256" ${SNAPSHOT:+--snapshot "$SNAPSHOT"} --confirm WRITE flash ${OVER:+--over-tyzb1} ${PREFLIGHT_END:+--preflight-end "$PREFLIGHT_END"} ${ANY_BOOT:+--any-boot-window} "${PLAN:-flash-plan/plan.json}" >> "$LOG" 2>&1
  rc=$?
  if [ $rc -eq 0 ]; then echo "FLASH OK $(date +%T)" >> "$LOG"; exit 0; fi
  if grep -q "erasing" "$LOG"; then echo "FAILED AFTER ERASE STARTED: do not retry blindly; restore from the dump" >> "$LOG"; exit 3; fi
  sleep 3
done
echo "FAILED BEFORE ANY WRITE (preflight kept failing)" >> "$LOG"
exit 2
