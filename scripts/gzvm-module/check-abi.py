#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare a GZVM module against the device's stock module, read only."""
import argparse
import subprocess
from pathlib import Path


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def versions(path):
    rows = run("modprobe", "--show-modversions", path).splitlines()
    result = {name: int(crc, 16) for crc, name in (r.split() for r in rows)}
    if not result.get("module_layout") or len(rows) != len(result):
        raise SystemExit("Incomplete version table")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("release", help="uname -r from the target device")
    args = parser.parse_args()
    ref, new = args.stock.resolve(), args.candidate.resolve()
    ver = versions(ref)
    magic = run("modinfo", "-F", "vermagic", ref)
    if magic.split()[0] != args.release:
        raise SystemExit("Stock module does not match target release")
    print("Reference:", magic, len(ver), "versions")
    if new.suffix == ".o":
        imports = {row.split()[-1] for row in run("nm", "-u", new).splitlines()}
        imports.discard("__this_module")
        print("Extra imports:", sorted(imports - ver.keys()))
        print("Absent imports:", sorted(ver.keys() - imports - {"module_layout"}))
        raise SystemExit("Object only: no module ABI verdict")
    if new.suffix != ".ko":
        raise SystemExit("Use a real .ko from the target kernel output")
    for key in ("name", "vermagic", "depends"):
        if run("modinfo", "-F", key, ref) != run("modinfo", "-F", key, new):
            raise SystemExit("Mismatch: " + key)
    other = versions(new)
    differences = [k for k in sorted(ver.keys() | other.keys())
                   if ver.get(k) != other.get(k)]
    if differences:
        raise SystemExit("Missing, additional or changed CRCs: " + str(differences))
    print("Version checks passed. Signing, loader policy and runtime remain untested.")


if __name__ == "__main__":
    main()
