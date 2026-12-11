#!/usr/bin/env bash
# Copy build/flash-plan/ (from fw/tools/make-plan.py), or the plan directory under build/ given
# as the optional second argument, to an explicit SSH target at
# ~/tyzb1-smart-gateway-firmware/flash-plan. COPY ONLY: this script never runs
# rtl_flash.py, never opens the serial port and never talks to the chip. It prints the
# commands the operator runs on the Pi afterwards (dry run first, then --confirm WRITE).
set +x
set -euo pipefail
export LC_ALL=C

if (( $# < 1 || $# > 2 )); then
    echo "Usage: $0 SSH_TARGET [build/PLAN_DIR]" >&2
    exit 2
fi
pi=$1
shift
[[ $pi != -* ]] || exit 2
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)
plan_dir=$root/build/flash-plan
if (($#)); then
    plan_dir=$(realpath -e -- "$1") || exit 1
    [[ $plan_dir == "$root/build/"* && -d $plan_dir ]] || {
        echo "flash-on-pi: the plan directory must be under $root/build/" >&2
        exit 1
    }
fi
remote=tyzb1-smart-gateway-firmware/flash-plan

[[ -f $plan_dir/plan.json && ! -L $plan_dir ]] || {
    echo "flash-on-pi: $plan_dir/plan.json missing; run fw/tools/make-plan.py first" >&2
    exit 1
}

# Re-check every file against plan.json with the same loader the Pi will use, and build the
# checksum list (file names come from the verified plan only).
sums=$(python3 -I - "$root" "$plan_dir/plan.json" <<'PY'
import hashlib, importlib.util, json, os, sys
root, plan = sys.argv[1], sys.argv[2]
spec = importlib.util.spec_from_file_location("make_plan", os.path.join(root, "fw", "tools", "make-plan.py"))
mp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mp)
rf = mp.import_rtl_flash()
images = rf.load_plan(plan, flash_size=mp.FLASH_SIZE)
doc = json.load(open(plan))
names = {item["file"] for item in doc["images"]}
if sorted(n for n, _, _ in images) != sorted(i["name"] for i in doc["images"]) or \
        any("/" in n or n.startswith(".") for n in names):
    sys.exit("plan file names are not plain names")
for f in sorted(names) + ["plan.json"]:
    print("%s  %s" % (hashlib.sha256(open(os.path.join(os.path.dirname(plan), f), "rb").read()).hexdigest(), f))
PY
)
files=$(awk '{print $2}' <<<"$sums")
echo "Plan verified locally:"
echo "$sums"

ssh -o BatchMode=yes "${pi}" "rm -rf ~/$remote.new && mkdir -p ~/$remote.new && chmod 700 ~/tyzb1-smart-gateway-firmware ~/$remote.new"
(cd -- "$plan_dir" && scp -q -o BatchMode=yes -- $files "${pi}:$remote.new/")
# Verify on the Pi, then swap the directory in place of any previous plan.
ssh -o BatchMode=yes "${pi}" "cd ~/$remote.new && sha256sum -c --quiet - && cd .. &&
    rm -rf flash-plan.old && { [ ! -e flash-plan ] || mv flash-plan flash-plan.old; } &&
    mv flash-plan.new flash-plan && rm -rf flash-plan.old && echo 'Pi copy verified: ~/$remote'" <<<"$sums"

cat <<'EOF'

From ~/tyzb1-smart-gateway-firmware on the serial host, follow the guarded
flashing steps in README.md with flash-plan/plan.json as the plan.
EOF
