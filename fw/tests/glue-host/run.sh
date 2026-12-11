#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${GW_PROV_SRC:-$here/../../component/common/example/gw_prov}
gcc -std=c99 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DGW_LED_HOST_TEST -I "$src" "$here/test_glue.c" "$src/gw_led.c" -o "$here/test_glue"
"$here/test_glue"
