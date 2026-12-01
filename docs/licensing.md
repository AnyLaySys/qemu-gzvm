<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](licensing.md) | [简体中文](zh-CN/licensing.md)

# Licensing

qemu-gzvm is derived from QEMU. QEMU is released under GPLv2; some files
carry other compatible licenses. New GZVM and Android code is
Copyright (c) 2026 AnyLaySys and GPL-2.0-or-later unless a file says
otherwise.

## License files

- `LICENSE` — QEMU's license statement, including the trademark note.
- `COPYING` — GNU GPL version 2.
- `COPYING.LIB` — GNU LGPL version 2.1.
- `NOTICE` — provenance and copyright for this fork.

QEMU is a trademark of Fabrice Bellard. This project is not upstream
QEMU.

## File headers

New source files use this form:

```c
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: guest memory slots and memory listener.
 *
 * Copyright (c) 2026 AnyLaySys
 */
```

The SPDX line is the machine-readable license. Keep it on the first line
where the format allows. Shell and Meson files use `#`; linker scripts
use `/* */`.

Use the year the file was created. Do not update it for every edit.
`GPL-2.0-only` and `GPL-2.0-or-later` are different licenses; keep the
identifier already in the file.

## QEMU-derived files

Files inherited from QEMU keep their original copyright and license
notices. Do not replace those notices with the project header, and do
not remove them when moving code.

Many files lost their comment headers when this tree was trimmed. Those
headers were restored from the QEMU v10.1.0 sources. If QEMU has no
header for a file either, the default in `LICENSE` applies: GPL version
2 or later.

The GZVM accelerator follows QEMU's KVM accelerator structure. The GICv3
backend follows `hw/intc/arm_gicv3_kvm.c`. The main counterparts are:

| qemu-gzvm | QEMU |
| --- | --- |
| `accel/gzvm/` | `accel/kvm/` |
| `target/arm/gzvm.c` | `target/arm/kvm.c` |
| `hw/intc/arm_gicv3_gzvm.c` | `hw/intc/arm_gicv3_kvm.c` |
| `hw/arm/virt-gzvm.c` | `hw/arm/virt.c` |

These files are not drop-in copies. Where code is derived from QEMU, the
QEMU copyright is kept in the header. Changes made for qemu-gzvm are
Copyright (c) 2026 AnyLaySys.

## Kernel headers

`linux-headers/linux/gzvm.h` is a copy of the GZVM kernel UAPI header:

```c
/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
```

The `Linux-syscall-note` exception lets user-space programs use the
header without inheriting the kernel's GPL obligations. Keep the
identifier when updating the header.

## Third-party libraries

`build.sh` fetches glib, pixman, libffi, pcre2, liburing, libepoxy,
libucontext and virglrenderer. They are not vendored here; each source
tree carries its own license. A redistributed APK includes their shared
libraries, so check the license files under `build/src/` before shipping.

`patch/virglrenderer_android.patch` modifies virglrenderer and is
distributed under the same license as the patched code.

## Adding code

New code should be GPL-2.0-or-later. Add the SPDX line and the AnyLaySys
copyright line. If you copy code from another project, keep that
project's copyright and license, and check that it is compatible with
GPLv2.

`COPYING`, `NOTICE` and the file headers are the authoritative terms.
