#!/usr/bin/env bash
# Host and ARM checks for the pure provisioning modules (no SDK, no hardware).
#   run.sh [all|sanitized|optimized|arm|hygiene] [suite]
# "all" = hygiene + host sanitized + host optimized + ARM (when the pinned
# Realtek toolchain exists under build/baseline/toolchain; otherwise it says so).
# GW_PROV_SRC overrides the module directory (used by mutate.sh).
set -euo pipefail
ulimit -c 0

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
src="${GW_PROV_SRC:-$root/fw/component/common/example/gw_prov}"
work="$(mktemp -d "${TMPDIR:-/tmp}/gw_prov_check.XXXXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mode="${1:-all}"
suite="${2:-all}"
cc="${CC:-gcc}"
arm="${GW_PROV_ARM_GCC:-$root/build/baseline/toolchain/linux/asdk-6.4.1/linux/newlib/bin/arm-none-eabi-gcc}"
suites=(record dns http fsm button save secure config ota ota_writer boot)
modules=(record dns http fsm button save ota ota_writer boot)
warn=(-std=c99 -Wall -Wextra -Werror -Wpedantic)

case "$mode" in
    all|optimized|sanitized|arm|hygiene) ;;
    *) printf 'Usage: %s [all|sanitized|optimized|arm|hygiene] [suite]\n' "$0" >&2; exit 2 ;;
esac
case "$suite" in
    all|record|dns|http|fsm|button|save|secure|config|ota|ota_writer|boot|glue) ;;
    *) printf 'Unknown suite: %s\n' "$suite" >&2; exit 2 ;;
esac

build_run() {
    local name="$1" out="$2"
    shift 2
    local linked=()

    if [[ -f "$src/gw_prov_$name.c" ]]; then
        linked=("$src/gw_prov_$name.c")
    fi
    # The writer and the boot module use the image checks of gw_prov_ota.c.
    if [[ "$name" == ota_writer || "$name" == boot ]]; then
        linked+=("$src/gw_prov_ota.c")
    fi
    "$cc" "${warn[@]}" "$@" -I "$src" "$here/test_$name.c" "${linked[@]}" -o "$work/$out"
    "$work/$out"
}

run_host() {
    local configuration="$1"
    shift
    local name

    printf 'Host %s\n' "$configuration"
    for name in "${suites[@]}"; do
        [[ "$suite" == all || "$suite" == "$name" ]] || continue
        build_run "$name" "$name" "$@"
    done
    # The emergency open AP is disabled by decision; keep its code path tested.
    for name in button fsm; do
        [[ "$suite" == all || "$suite" == "$name" ]] || continue
        build_run "$name" "$name-emergency" -DGW_PROV_EMERGENCY_ENABLED=1 "$@"
    done
}

# Pure C99 only: standard headers and our own, no heap, no logging, no secret.
hygiene() {
    local f inc bad=0

    printf 'Hygiene\n'
    # Only the pure modules; the SDK glue in the same directory is exempt.
    for f in "$src"/gw_prov_{config,record,dns,http,fsm,button,save,ota,ota_writer,boot}.h \
             "$src"/gw_prov_{record,dns,http,fsm,button,save,ota,ota_writer,boot}.c "$src"/gw_secure.h; do
        while IFS= read -r inc; do
            case "$inc" in
                '<stddef.h>'|'<stdint.h>'|'<string.h>') ;;
                '"gw_prov_'*'.h"'|'"gw_secure.h"') ;;
                *) printf '%s: disallowed include %s\n' "${f##*/}" "$inc" >&2; bad=1 ;;
            esac
        done < <(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*\([<"][^>"]*[>"]\).*/\1/p' "$f")
        if grep -nE '\b(malloc|calloc|realloc|free|alloca|printf|puts|sprintf|snprintf|vsnprintf)[[:space:]]*\(' "$f"; then
            printf '%s: heap or logging call\n' "${f##*/}" >&2
            bad=1
        fi
    done
    if grep -n 'GW_PROV_AP_PASSWORD\|GW_AP_PASSWORD' "$src"/gw_prov_{http,fsm,button,dns,record,ota,ota_writer,boot}.[ch]; then
        printf 'the AP password must only be used by the SDK glue\n' >&2
        bad=1
    fi
    [[ "$bad" == 0 ]] || exit 1
    printf '%s\n' 'includes, heap, logging and password references: clean'
    # The SDK printf (_rtl_printf) has no %u/%lu/%zu: glue and patch lines only.
    python3 -I "$here/check_printf.py" "$src" "$root/fw/patches"
}

run_arm() {
    local name su max frame

    "$arm" --version | sed -n '1p'
    for name in "${modules[@]}"; do
        "$arm" -mcpu=cortex-m4 -mthumb "${warn[@]}" -Os -fstack-usage \
            -c "$src/gw_prov_$name.c" -o "$work/$name.o"
    done
    "$arm" -mcpu=cortex-m4 -mthumb "${warn[@]}" -Os -DGW_PROV_EMERGENCY_ENABLED=1 \
        -c "$src/gw_prov_fsm.c" -o "$work/fsm-emergency.o"
    if "$arm" -mcpu=cortex-m4 -mthumb -std=c99 -DGW_BOARD_FLASH_MB=2 \
        -c "$src/gw_prov_record.c" -o "$work/invalid.o" 2>"$work/invalid.log"; then
        printf '%s\n' '2 MiB flash incorrectly compiled' >&2
        exit 1
    fi
    if ! grep -q 'require at least 8 MiB board flash' "$work/invalid.log"; then
        cat "$work/invalid.log" >&2
        exit 1
    fi
    if "$arm" -mcpu=cortex-m4 -mthumb -std=c99 -DGW_PROV_AP_PASSWORD='"1234"' \
        -c "$src/gw_prov_record.c" -o "$work/invalid.o" 2>"$work/invalid.log"; then
        printf '%s\n' 'a 4-character WPA2 password incorrectly compiled' >&2
        exit 1
    fi
    if ! grep -q 'gw_prov_ap_password_is_wpa2' "$work/invalid.log"; then
        cat "$work/invalid.log" >&2
        exit 1
    fi
    nm="${arm%gcc}nm"
    if "$nm" -u "$work"/{record,dns,http,fsm,button,save,ota,ota_writer,boot}.o | grep -E '\b(malloc|calloc|realloc|free|_sbrk|printf)\b'; then
        printf '%s\n' 'ARM objects reference the heap or printf' >&2
        exit 1
    fi
    # Bounded stack: every frame static and at most 512 bytes.
    max=0
    for su in "$work"/*.su; do
        if grep -v 'static$' "$su"; then
            printf '%s: non-static stack frame\n' "${su##*/}" >&2
            exit 1
        fi
        while read -r frame; do
            (( frame > max )) && max=$frame
        done < <(awk '{print $(NF-1)}' "$su")
    done
    (( max <= 512 )) || { printf 'largest stack frame %d B > 512 B\n' "$max" >&2; exit 1; }
    printf 'ARM: 9 modules + emergency variant compiled; 2 MiB board and 4-char password rejected;\n'
    printf 'no heap/printf symbols; largest stack frame %d B (all static)\n' "$max"
    printf '%s\n' 'Object SHA-256:'
    (cd "$work" && sha256sum record.o dns.o http.o fsm.o button.o save.o ota.o ota_writer.o boot.o)
}

if [[ "$mode" == all || "$mode" == hygiene ]]; then
    hygiene
fi
if [[ "$mode" == all || "$mode" == sanitized ]]; then
    run_host sanitized -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-pie -no-pie
fi
if [[ "$mode" == all || "$mode" == optimized ]]; then
    run_host optimized -O2
fi
if [[ ( "$mode" == all || "$mode" == optimized || "$mode" == sanitized ) && \
      ( "$suite" == all || "$suite" == glue ) ]]; then
    python3 -I "$root/tests/test_prov_glue.py"
fi
if [[ "$mode" == arm ]]; then
    run_arm
elif [[ "$mode" == all ]]; then
    if [[ -x "$arm" ]]; then
        run_arm
    else
        printf 'ARM toolchain not found at %s: ARM compile mode skipped\n' "$arm"
    fi
fi
printf '%s\n' "gw_prov checks passed ($mode)"
