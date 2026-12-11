#!/usr/bin/env bash
# Assemble and compile a fresh, private SDK tree for the TYZB1 firmware from local,
# pinned Git objects (see fw/README.md). Every run gets its own directory under build/runs/,
# so concurrent runs never share writable state. The cached toolchain is only read.
set +x
set -eEuo pipefail
export LC_ALL=C TZ=UTC
umask 077

tools_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
fw_dir=$(dirname -- "$tools_dir")
root=$(dirname -- "$fw_dir")
build=$root/build
base_repo=${AMEBAD_SDK_REPO:-$build/deps/ambd_sdk}
overlay_repo=${GATEWAY_INTEGRATION_REPO:-$build/deps/gateway-integration}
gcc_rel=project/realtek_amebaD_va0_example/GCC-RELEASE
toolchain_rel=$gcc_rel/project_hp/toolchain/asdk
toolchain_name=asdk-6.4.1-linux-newlib-build-2773-i686.tar.bz2
toolchain_cache=$build/baseline/toolchain/linux
# The KM4 image embeds __FILE__ strings with the absolute SDK path (for example lwip_intf.c),
# and ASDK GCC 6.4 has no -fmacro-prefix-map. Reproducible runs in a checkout need
# the SDK at a stable path, so every run compiles its private tree bind-mounted here inside its own
# unprivileged user and mount namespace. Other processes, and other runs, never see the mount.
canonical_tree=$build/sdk
# Both cores' Makefiles write `date` output into build_info.h (RTL_FW_COMPILE_TIME, shown by
# ATS?), which ends up in km0_km4_image2.bin. A `date` shim pins it: BUILD_DATE_EPOCH from
# base.lock, printed in UTC, unless SOURCE_DATE_EPOCH is set in the environment.
source_date_epoch=${SOURCE_DATE_EPOCH:-}
integration_patchspec="patches/*-integration.patch"
ota_rel=component/common/example/ota_http/example_ota_http.c
default_ota_host=192.0.2.1
ota_host=${OTA_HOST:-$default_ota_host}
images=(project_lp/asdk/image/km0_boot_all.bin
        project_hp/asdk/image/km4_boot_all.bin
        project_hp/asdk/image/km0_km4_image2.bin
        project_hp/asdk/image/OTA_All.bin)

usage() {
    cat <<'EOF'
Usage: fw/tools/build.sh [--baseline] [--extra-patch BUILD_PATCH] [--prepare-only]
  --baseline      Pinned SDK and bridge integration only, without the TYZB1 overlay.
  --extra-patch   Apply one SDK-relative .patch file located under build/ after the stack.
  --prepare-only  Assemble and patch the SDK tree, then stop before compiling.
Environment:
  AMEBAD_SDK_REPO / GATEWAY_INTEGRATION_REPO override the dependency checkout paths.
  GW_AP_PASSWORD sets the setup AP password for a TYZB1 build.
  GW_OTA_HOST sets the optional button OTA IPv4 address for a TYZB1 build.
  OTA_HOST affects only --baseline (default 192.0.2.1, a documentation address).
Output: build/runs/run.XXXXXXXX/{sdk,logs,images}; the images directory is printed at the end.
EOF
}

fail() {
    printf 'build: %s\n' "$*" >&2
    exit 1
}

baseline=0
prepare_only=0
extra_patch=
while (($#)); do
    case $1 in
        --baseline) baseline=1; shift ;;
        --prepare-only) prepare_only=1; shift ;;
        --extra-patch)
            [[ $# -ge 2 && -n $2 && -z $extra_patch ]] || fail 'provide one path after --extra-patch'
            extra_patch=$2
            shift 2 ;;
        --help|-h) usage; exit 0 ;;
        *) fail "unknown argument $1 (see --help)" ;;
    esac
done

if ((baseline)); then
    [[ $ota_host =~ ^[a-zA-Z0-9][a-zA-Z0-9.-]{0,252}$ ]] ||
        fail 'OTA_HOST must be an IPv4 address or a hostname'
fi
[[ -z $source_date_epoch || $source_date_epoch =~ ^[0-9]{1,12}$ ]] || fail 'SOURCE_DATE_EPOCH must be an integer'
if [[ -n $extra_patch ]]; then
    extra_patch=$(realpath -e -- "$extra_patch") || fail 'extra patch does not exist'
    [[ $extra_patch == "$build/"*.patch && -f $extra_patch && ! -L $extra_patch ]] ||
        fail '--extra-patch requires a regular .patch file under build/'
fi

# Ignore repository discovery overrides inherited from callers such as Git hooks.
unset GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_CONFIG GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT \
      GIT_OBJECT_DIRECTORY GIT_DIR GIT_WORK_TREE GIT_IMPLICIT_WORK_TREE GIT_GRAFT_FILE \
      GIT_INDEX_FILE GIT_REPLACE_REF_BASE GIT_PREFIX GIT_SHALLOW_FILE GIT_COMMON_DIR
unset MAKEFLAGS MFLAGS MAKEOVERRIDES TAR_OPTIONS
# build/ is inside this project's Git worktree: stop discovery below it so that `git apply`
# in the scratch tree acts on the scratch tree (a bare apply there would silently do nothing).
export GIT_CEILING_DIRECTORIES=$build

[[ ! -L $build && ! -L $build/runs ]] || fail 'build/ and build/runs/ must be local directories'
if ((! prepare_only)); then
    unshare --user --map-root-user --mount -- true 2>/dev/null ||
        fail 'unprivileged user and mount namespaces (unshare -rm) are required to compile'
    mkdir -p -- "$canonical_tree"
    [[ ! -L $canonical_tree && -d $canonical_tree ]] || fail "$canonical_tree must be a directory"
fi
mkdir -p -- "$build/runs"
run=$(mktemp -d "$build/runs/run.XXXXXXXX")
tree=$run/sdk
log_dir=$run/logs
out_dir=$run/images
mkdir -- "$log_dir" "$run/tmp"
export TMPDIR=$run/tmp

lock_keys=(BASE_COMMIT BASE_ARCHIVE_SHA256 INTEGRATION_COMMIT INTEGRATION_ARCHIVE_SHA256
           TOOLCHAIN_ARCHIVE_SHA256 TOOLCHAIN_TREE_SHA256
           BASELINE_KM0_BOOT_SHA256 BASELINE_KM4_BOOT_SHA256 BUILD_DATE_EPOCH)

read_lock() {
    local key value rest
    unset "${lock_keys[@]}"
    while read -r key value rest; do
        [[ -z $key || $key == \#* ]] && continue
        [[ -z $rest ]] || fail "invalid lock entry: $key"
        case $key in
            BASE_COMMIT|INTEGRATION_COMMIT)
                [[ $value =~ ^[0-9a-f]{40}$ ]] || fail "invalid commit in lock: $key" ;;
            BUILD_DATE_EPOCH)
                [[ $value =~ ^[0-9]{1,12}$ ]] || fail "invalid epoch in lock: $key" ;;
            *_SHA256)
                [[ " ${lock_keys[*]} " == *" $key "* ]] || fail "unknown lock entry: $key"
                [[ $value =~ ^[0-9a-f]{64}$ ]] || fail "invalid digest in lock: $key" ;;
            *) fail "unknown lock entry: $key" ;;
        esac
        [[ ! -v $key ]] || fail "duplicate lock entry: $key"
        printf -v "$key" '%s' "$value"
    done < "$tools_dir/base.lock"
    for key in "${lock_keys[@]}"; do
        [[ -v $key ]] || fail "missing lock entry: $key"
    done
}

check_digest() {
    local expected=$1 actual=${2%% *} label=$3
    [[ $actual == "$expected" ]] || fail "$label SHA-256 differs from base.lock (expected $expected, got $actual)"
}

pinned_git() {
    git --no-replace-objects -c tar.umask=0022 "$@"
}

archive_inputs() {
    local resolved
    resolved=$(pinned_git -C "$base_repo" rev-parse --verify "$BASE_COMMIT^{commit}") ||
        fail 'pinned SDK commit is unavailable in the SDK repository (see fw/README.md)'
    [[ $resolved == "$BASE_COMMIT" ]] || fail 'SDK commit differs from base.lock'
    resolved=$(pinned_git -C "$overlay_repo" rev-parse --verify "$INTEGRATION_COMMIT^{commit}") ||
        fail 'pinned integration commit is unavailable in the integration repository (see fw/README.md)'
    [[ $resolved == "$INTEGRATION_COMMIT" ]] || fail 'integration commit differs from base.lock'

    echo "SDK $BASE_COMMIT, gateway integration $INTEGRATION_COMMIT"
    pinned_git -C "$base_repo" archive --format=tar "$BASE_COMMIT" -- . ":(exclude)$toolchain_rel" > "$run/base.tar"
    pinned_git -C "$overlay_repo" archive --format=tar "$INTEGRATION_COMMIT" -- \
        component "$integration_patchspec" > "$run/overlay.tar"
    check_digest "$BASE_ARCHIVE_SHA256" "$(sha256sum < "$run/base.tar")" 'SDK archive'
    check_digest "$INTEGRATION_ARCHIVE_SHA256" "$(sha256sum < "$run/overlay.tar")" 'integration archive'

    mkdir -- "$tree" "$run/integration"
    tar -xf "$run/base.tar" -C "$tree"
    tar -xf "$run/overlay.tar" -C "$run/integration"
    rm -- "$run/base.tar" "$run/overlay.tar"
}

apply_sdk_patch() {
    local patch=$1
    printf 'Applying %s\n' "$patch"
    (cd -- "$tree" &&
        git apply --whitespace=nowarn --check "$patch" &&
        git apply --whitespace=nowarn "$patch" &&
        git apply --whitespace=nowarn --reverse --check "$patch") ||
        fail "could not apply and verify $patch"
}

apply_overlays() {
    local patch unexpected
    local integration_patches=("$run/integration"/patches/*-integration.patch)
    (cd -- "$tree" && ! git rev-parse --git-dir >/dev/null 2>&1) ||
        fail 'SDK scratch directory unexpectedly resolves to a Git worktree'
    [[ ${#integration_patches[@]} -eq 1 && -f ${integration_patches[0]} ]] ||
        fail 'expected one pinned integration patch'
    apply_sdk_patch "${integration_patches[0]}"
    cp -a -- "$run/integration/component/." "$tree/component/"
    if ((baseline)); then
        python3 -I - "$tree/$ota_rel" "$ota_host" <<'PY'
import re
import sys
from pathlib import Path

path = Path(sys.argv[1])
replacement = f'#define HOST\t"{sys.argv[2]}" /* Configured by fw/tools/build.sh. */'.encode()
source, count = re.subn(rb'(?m)^#define HOST[ \t]+"[^"]*".*$', lambda match: replacement, path.read_bytes())
if count != 1:
    raise SystemExit("build: expected exactly one OTA HOST definition")
path.write_bytes(source)
PY
    fi

    if (( ! baseline )); then
        if [[ -d $fw_dir/component ]]; then
            unexpected=$(find "$fw_dir/component" ! -type d ! -type f -print -quit)
            [[ ! -L $fw_dir/component && -z $unexpected ]] ||
                fail 'fw/component may contain only directories and regular files'
            echo "Copying $fw_dir/component"
            cp -a -- "$fw_dir/component/." "$tree/component/"
        fi
        # The integration's legacy portal is superseded by the TYZB1 manager.
        # Remove its source entry before applying the TYZB1 Makefile patch.
        python3 -I - "$tree/$gcc_rel/project_hp/asdk/make/utilities_example/Makefile" \
            "$tree/component/common/example/gw_prov/gw_prov_config.h" <<'PYBUILD'
import ipaddress
import json
import os
import re
import sys
from pathlib import Path

makefile, config = map(Path, sys.argv[1:])
updated, count = re.subn(rb'(?m)^CSRC \+= \$\(DIR\)/ota_http/[a-z0-9_]+_portal\.c[ \t]*\r?\n',
                         b'', makefile.read_bytes())
if count != 1:
    raise SystemExit('build: expected one legacy portal source entry')
makefile.write_bytes(updated)

defines = []
password = os.environ.get('GW_AP_PASSWORD')
if password is not None:
    if not 8 <= len(password) <= 63 or any(not ' ' <= c <= '~' for c in password):
        raise SystemExit('build: GW_AP_PASSWORD must contain 8–63 printable ASCII characters')
    defines.append('#define GW_AP_PASSWORD ' + json.dumps(password).replace('?', r'\?'))
host = os.environ.get('GW_OTA_HOST', '')
if host:
    try:
        address = ipaddress.IPv4Address(host)
        if int(address) >> 24 in (0, 127) or int(address) >> 24 >= 224:
            raise ValueError
    except ValueError:
        raise SystemExit('build: GW_OTA_HOST must be a usable unicast IPv4 address') from None
    defines.append('#define GW_OTA_HOST ' + json.dumps(host))
if defines:
    config.write_text('\n'.join(defines) + '\n' + config.read_text())
PYBUILD
        shopt -s nullglob
        for patch in "$fw_dir"/patches/*.patch; do
            [[ -f $patch && ! -L $patch ]] || fail "not a regular project patch: $patch"
            apply_sdk_patch "$patch"
        done
        shopt -u nullglob
    fi

    if [[ -n $extra_patch ]]; then
        apply_sdk_patch "$extra_patch"
    fi

    unexpected=$(find "$tree" -type l -print -quit)
    [[ -z $unexpected ]] || fail "SDK input unexpectedly contains a symlink: $unexpected"
}

prepare_toolchain() {
    local tc part core toolchain_digest
    if [[ -d $toolchain_cache ]]; then
        tc=$toolchain_cache
    else
        local archive=$run/$toolchain_name
        echo 'Reassembling the pinned Realtek ASDK archive from local Git objects'
        for part in a b c; do
            pinned_git -C "$base_repo" cat-file blob "$BASE_COMMIT:$toolchain_rel/$toolchain_name$part"
        done > "$archive"
        check_digest "$TOOLCHAIN_ARCHIVE_SHA256" "$(sha256sum < "$archive")" 'ASDK archive'
        tc=$run/toolchain/linux
        mkdir -p -- "$tc"
        tar -xjf "$archive" -C "$tc"
        rm -- "$archive"
    fi
    [[ $(realpath -e -- "$tc") == "$build/"* ]] || fail 'the toolchain must be under build/'
    # Hash contents, names, symlink targets and executable bits. Normalize owner, mtime and
    # access bits so a fresh extraction can match the preserved cached tree.
    toolchain_digest=$(tar --sort=name --format=gnu --mtime=@0 --owner=0 --group=0 \
        --numeric-owner --mode='u=rX,go=' -cf - -C "$tc" . | sha256sum)
    check_digest "$TOOLCHAIN_TREE_SHA256" "$toolchain_digest" 'extracted ASDK'
    [[ -x $tc/asdk-6.4.1/linux/newlib/bin/arm-none-eabi-gcc ]] ||
        fail 'the pinned ASDK compiler is missing or not executable'
    [[ -x /lib/ld-linux.so.2 ]] || fail 'the ASDK i686 compiler requires /lib/ld-linux.so.2'
    for core in project_lp project_hp; do
        ln -s -- "$tc" "$tree/$gcc_rel/$core/toolchain/linux"
    done
}

prepare_date_shim() {
    local real_date
    real_date=$(PATH=/usr/bin:/bin command -v date) || fail 'date(1) not found'
    export BUILD_DATE_EPOCH=${source_date_epoch:-$BUILD_DATE_EPOCH}
    mkdir -- "$run/bin"
    printf '#!/bin/sh\nexec %s -u -d "@${BUILD_DATE_EPOCH:?}" "$@"\n' "$real_date" > "$run/bin/date"
    chmod 700 -- "$run/bin/date"
    echo "Embedded build time: $("$run/bin/date" '+%Y/%m/%d-%T') (epoch $BUILD_DATE_EPOCH)"
}

# Every build (tyzb1-v1.0): the boot images stay byte-identical to the
# pinned ones (the runtime never rewrites them), and image2, padded to whole
# sectors as the writer installs it, ends below the reserved backup and state
# sectors of its OTA slot (GW_OTA_MAX_IMAGE_LEN in gw_prov_ota.h: OTA1 image
# end <= 0x0FA000, OTA2 <= 0x1FA000).
check_image_limits() {
    local header=$tree/component/common/example/gw_prov/gw_prov_ota.h max size padded
    check_digest "$BASELINE_KM0_BOOT_SHA256" "$(sha256sum < "$out_dir/km0_boot_all.bin")" 'km0_boot_all.bin'
    check_digest "$BASELINE_KM4_BOOT_SHA256" "$(sha256sum < "$out_dir/km4_boot_all.bin")" 'km4_boot_all.bin'
    max=$(sed -nE 's/^#define GW_OTA_MAX_IMAGE_LEN (0x[0-9A-Fa-f]+)u$/\1/p' "$header")
    [[ $max =~ ^0x[0-9A-Fa-f]+$ ]] || fail "GW_OTA_MAX_IMAGE_LEN not found in $header"
    size=$(stat -c %s -- "$out_dir/km0_km4_image2.bin")
    padded=$(( (size + 4095) / 4096 * 4096 ))
    ((padded <= max)) ||
        fail "km0_km4_image2.bin is $size bytes ($padded padded), above GW_OTA_MAX_IMAGE_LEN $max"
    printf 'IMAGE LIMITS OK: boot images pinned; image2 %d bytes (%d padded) <= %d, OTA1 end 0x%06X, OTA2 end 0x%06X\n' \
        "$size" "$padded" "$((max))" "$((0x006000 + padded))" "$((0x106000 + padded))"
}

build_images() {
    trap 'printf "build: command failed at line %s (status %s)\n" "$LINENO" "$?" >&2' ERR
    echo "Run directory: $run"
    read_lock
    archive_inputs
    apply_overlays
    find "$tree/$gcc_rel/project_lp" "$tree/$gcc_rel/project_hp" \
        -type f \( -name '*.sh' -o -name checksum \) -exec chmod u+x {} +
    if ((prepare_only)); then
        echo "Prepared SDK tree (not compiled): $tree"
        return
    fi
    prepare_toolchain
    prepare_date_shim

    local core start image
    for core in project_lp project_hp; do
        start=$SECONDS
        printf 'make -C %s all  (private tree bind-mounted at %s)\n' "$tree/$gcc_rel/$core" "$canonical_tree"
        if ! PATH=$run/bin:$PATH unshare --user --map-root-user --mount -- /bin/bash -c \
                'set -eu; mount --bind "$1" "$2"; exec make -C "$2/$3" all' \
                build-ns "$tree" "$canonical_tree" "$gcc_rel/$core" > "$log_dir/$core.log" 2>&1 \
                < /dev/null; then
            fail "$core failed after $((SECONDS - start))s. Compiler log: $log_dir/$core.log"
        fi
        printf '%s built in %ss\n' "$core" "$((SECONDS - start))"
    done
    mkdir -- "$out_dir"
    for image in "${images[@]}"; do
        [[ -f $tree/$gcc_rel/$image && -s $tree/$gcc_rel/$image ]] || fail "missing output $image"
        cp -- "$tree/$gcc_rel/$image" "$out_dir/"
    done
    (cd -- "$out_dir" && sha256sum -- *.bin) | tee "$out_dir/sha256.txt"
    ((baseline)) || check_image_limits
    echo "Images: $out_dir"
}

# Parsed completely before running, so replacing this file mid-run cannot affect the run.
{
    build_images 2>&1 | tee "$log_dir/build.log"
    exit "${PIPESTATUS[0]}"
}
