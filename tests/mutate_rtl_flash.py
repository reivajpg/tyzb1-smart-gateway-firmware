#!/usr/bin/env python3
"""Mutation check for `rtl_flash.py flash --over-tyzb1` (no hardware).

Each mutation is applied to a private copy of scripts/rtl_flash.py and tests/test_rtl_flash.py
is run against it; a mutation must make the suite fail ("killed"). The real files are never
modified. Run from the repository root:

  PYTHONPATH=build/test-deps python3 -I tests/mutate_rtl_flash.py
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = "scripts/rtl_flash.py"

MUTATIONS = [
    ("F1", "TYZB1_CREDENTIALS = (0x260000, 0x262000)", "TYZB1_CREDENTIALS = (0x260000, 0x263000)",
     "credential exclusion widened"),
    ("F2", "ranges = [(FLASH_WINDOWS[\"erase-sdk-settings\"][1], RUNTIME_OTA_END), TYZB1_CREDENTIALS]",
     "ranges = [(FLASH_WINDOWS[\"erase-sdk-settings\"][1], 0x200000), TYZB1_CREDENTIALS]",
     "OTA2 exclusion reaches past the runtime OTA end"),
    ("F3", "        ranges.insert(0, (ends[0], FLASH_WINDOWS[\"image2\"][1]))\n", "",
     "slot A tail behind the new image2 compared"),
    ("F4", "    if name in (\"km0_boot\", \"km4_boot\"):\n        return current == expected",
     "    if name in (\"km0_boot\", \"km4_boot\"):\n        return True", "any bootloader accepted"),
    ("F5", "        return (current[:8] in (IMAGE2_SIG, b\"\\0\\0\\0\\0\" + IMAGE2_SIG[4:]) and",
     "        return (current[:8] in (IMAGE2_SIG, current[:8]) and", "any image2 signature accepted"),
    ("F6", "                BOARD_ID.encode(\"ascii\") in current)", "                True)",
     "image2 without the board identity accepted"),
    ("F7", "b\"\\0\\0\\0\\0\" + IMAGE2_SIG[4:]) and", "IMAGE2_SIG) and",
     "OTA1 cleared by a runtime slot switch refused"),
    ("F8", "        if over_tyzb1:\n            expected", "        if False:\n            expected",
     "over mode ignored in the window preflight"),
    ("F9", "    if over_tyzb1 and op != \"flash\":", "    if False:", "over mode allowed for restore"),
    ("F10", "            verify_rest(rtl, original if reference is None else reference, ranges, flash_size, skip=skip)",
     "            verify_rest(rtl, original if reference is None else reference, ranges, flash_size)",
     "post-write verify ignores the runtime areas"),
    ("F11", "    verify_rest(rtl, reference, ranges, flash_size, skip=skip)\n",
     "    verify_rest(rtl, reference, ranges, flash_size, skip=skip if confirm else ())\n",
     "dry run compares the runtime areas"),
    ("F12", "over_tyzb1=getattr(args, \"over_tyzb1\", False))", "over_tyzb1=False)", "CLI option dropped"),
    ("F13", "    return name == \"erase-sdk-settings\"", "    return name == \"erase-sdk-settings\" and "
     "current.strip(b\"\\xff\") == b\"\"", "settings window must be erased"),
]


def run_suite(tmp):
    return subprocess.run([sys.executable, "-m", "unittest", "-f", "tests.test_rtl_flash"], cwd=tmp,
                          capture_output=True, text=True,
                          env={"PATH": "/usr/bin:/bin", "PYTHONDONTWRITEBYTECODE": "1",
                               "PYTHONPATH": os.path.join(ROOT, "build", "test-deps")})


def main():
    with open(os.path.join(ROOT, TARGET)) as fh:
        pristine = fh.read()
    killed = 0
    with tempfile.TemporaryDirectory(prefix="rtl_flash_mut.") as tmp:
        shutil.copytree(os.path.join(ROOT, "scripts"), os.path.join(tmp, "scripts"),
                        ignore=shutil.ignore_patterns("__pycache__"))
        os.mkdir(os.path.join(tmp, "tests"))
        for name in ("__init__.py", "test_rtl_flash.py", "test_rtl_readonly.py"):
            src = os.path.join(ROOT, "tests", name)
            if os.path.exists(src):
                shutil.copy2(src, os.path.join(tmp, "tests", name))
        # Read-only: the firmware bound header and the vendored loader module the tests import.
        os.symlink(os.path.join(ROOT, "fw"), os.path.join(tmp, "fw"))
        os.symlink(os.path.join(ROOT, "tools"), os.path.join(tmp, "tools"))
        base = run_suite(tmp)
        if base.returncode:
            sys.exit("unmutated suite fails:\n" + base.stderr[-2000:])
        for ident, old, new, intent in MUTATIONS:
            if pristine.count(old) != 1:
                sys.exit("%s: pattern occurs %d times" % (ident, pristine.count(old)))
            with open(os.path.join(tmp, TARGET), "w") as fh:
                fh.write(pristine.replace(old, new))
            result = run_suite(tmp)
            status = "killed" if result.returncode else "SURVIVED"
            killed += bool(result.returncode)
            print("| %s | %s | %s |" % (ident, intent, status), flush=True)
        with open(os.path.join(tmp, TARGET), "w") as fh:
            fh.write(pristine)
    with open(os.path.join(ROOT, TARGET)) as fh:
        unchanged = fh.read() == pristine
    print("%d/%d killed; unmutated baseline passes; %s unchanged: %s" % (
        killed, len(MUTATIONS), TARGET, unchanged))
    sys.exit(0 if killed == len(MUTATIONS) and unchanged else 1)


if __name__ == "__main__":
    main()
