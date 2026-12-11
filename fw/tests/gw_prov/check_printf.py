#!/usr/bin/env python3
"""Checks printf format strings of the TYZB1 glue against the SDK printf.

On the KM4, printf() is the ROM-backed _rtl_printf (rtl8721d_ram_libc.c). It
accepts only %s %x %X %p %P %d %c and %%, optionally with a decimal width
("%02x"). Anything else, such as %u, %lu, %zu, %ld, %i or a '-'/'.' flag,
prints "_rtl_printf: format not support!" and the conversion letter itself
on this SDK. This script scans every printf-family call
in the glue sources and in the lines our SDK patches add, and fails on any
unsupported conversion.

Usage: python3 -I check_printf.py <gw_prov dir> <patches dir>
"""
import pathlib
import re
import sys

CALL = re.compile(r"\b(printf|DiagPrintf|_rtl_printf|at_printf)\s*\(")
STRING = re.compile(r'"((?:[^"\\]|\\.)*)"')
SPEC = re.compile(r"%([^%]?)")
ALLOWED = re.compile(r"%(%|[0-9]*[sxXpPdc])")


def calls(text):
    """Yields (line number, call text up to the matching parenthesis)."""
    for match in CALL.finditer(text):
        depth, i, in_str = 0, match.end() - 1, False
        while i < len(text):
            c = text[i]
            if in_str:
                if c == "\\":
                    i += 1
                elif c == '"':
                    in_str = False
            elif c == '"':
                in_str = True
            elif c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        yield text.count("\n", 0, match.start()) + 1, text[match.start():i + 1]


def bad_specs(fmt):
    out, i = [], 0
    while True:
        i = fmt.find("%", i)
        if i < 0:
            return out
        m = ALLOWED.match(fmt, i)
        if m:
            i = m.end()
            continue
        out.append(fmt[i:i + 4])
        i += 1


def check(name, text):
    problems = []
    for line, call in calls(text):
        fmt = "".join(STRING.findall(call))
        for spec in bad_specs(fmt):
            problems.append(f"{name}:{line}: unsupported printf conversion {spec!r}")
    return problems


def added_lines(patch):
    return "\n".join(l[1:] for l in patch.splitlines()
                     if l.startswith("+") and not l.startswith("+++"))


def main(argv):
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    src, patches = pathlib.Path(argv[1]), pathlib.Path(argv[2])
    problems, scanned = [], 0
    for path in sorted(src.glob("*.c")):
        problems += check(path.name, path.read_text())
        scanned += 1
    for path in sorted(patches.glob("*.patch")):
        problems += check(path.name, added_lines(path.read_text(errors="replace")))
        scanned += 1
    for p in problems:
        print(p, file=sys.stderr)
    if problems:
        return 1
    print(f"printf formats: {scanned} files clean (only %s %x %X %p %P %d %c %% with width)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
