#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline modpost input from the Android source tree's published KMI."""
import re
import sys
from pathlib import Path

if len(sys.argv) != 2:
    raise SystemExit("usage: reference-kmi.py android/abi_gki_aarch64.stg")
symbols = {}
for body in re.findall(r"^elf_symbol \{([^{}]+)\}", Path(sys.argv[1]).read_text(), re.M):
    fields = dict(re.findall(r'^  (\w+): (.+)$', body, re.M))
    if fields.get("is_defined") != "true" or "crc" not in fields:
        continue
    name = fields["name"].strip('"')
    ns = fields.get("namespace", "").strip('"')
    crc = int(fields["crc"], 16)
    if name in symbols and symbols[name] != (crc, ns):
        raise SystemExit("Conflicting KMI entries: " + name)
    symbols[name] = crc, ns
if "module_layout" not in symbols:
    raise SystemExit("Missing module_layout")
# STG omits export licensing. Conservatively require GPL for every import.
for name, (crc, ns) in sorted(symbols.items()):
    print(f"0x{crc:08x}\t{name}\tvmlinux\tEXPORT_SYMBOL_GPL\t{ns}")
