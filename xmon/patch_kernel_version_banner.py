#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Patch a synced kernel tree so /proc/version and uname report the stock banner.

Run inside the build job (inject_xmon.sh) before compilation. Idempotent via marker.
"""
import pathlib
import sys

MARK = "KDX_UTS_SPOOF"
STOCK_BANNER = (
    "Linux version 6.6.89-android15-8-g096cdb6ecefc-ab14358676-4k (kleaf@build-host) "
    "(Android (11368308, +pgo, +bolt, +lto, +mlgo, based on r510928) clang version 18.0.0 "
    "(https://android.googlesource.com/toolchain/llvm-project "
    "477610d4d0d988e69dbc3fae4fe86bff3f07f2b5), LLD 18.0.0) "
    "#1 SMP PREEMPT Tue Oct 28 09:04:21 UTC 2025"
)
STOCK_RELEASE = "6.6.89-android15-8-g096cdb6ecefc-ab14358676-4k"
STOCK_VERSION = "#1 SMP PREEMPT Tue Oct 28 09:04:21 UTC 2025"


def main():
    if len(sys.argv) != 2:
        print("usage: patch_kernel_version_banner.py <common_kernel_dir>", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1])
    vc = root / "init" / "version.c"
    if not vc.is_file():
        print(f"version banner: {vc} not found", file=sys.stderr)
        return 1
    s = vc.read_text(encoding="utf-8", errors="strict")
    if MARK in s:
        print("version banner: already patched")
        return 0

    # Replace the linux_proc_banner format string with a fixed stock line.
    start = s.index("const char linux_proc_banner[] =")
    end = s.index(";", s.index("\n", start))  # definition has no embedded ';'
    # Find the terminating ';' of the whole declaration (may span lines).
    end = s.index(";", start) + 1
    esc = STOCK_BANNER.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    new_banner = (
        "/* " + MARK + ": procfs banner matches stock build */\n"
        "const char linux_proc_banner[] = \"" + esc + "\\n\";"
    )
    s = s[:start] + new_banner + s[end:]

    if "#include <linux/string.h>" not in s:
        s = s.replace("#include <linux/printk.h>",
                      "#include <linux/printk.h>\n#include <linux/string.h>", 1)

    footer = (
        "\n/* " + MARK + ": present stock release/version to uname() and /proc/version */\n"
        "static int __init kdx_uts_spoof_init(void)\n"
        "{\n"
        "\tstrscpy(init_uts_ns.name.release, \"" + STOCK_RELEASE + "\",\n"
        "\t\tsizeof(init_uts_ns.name.release));\n"
        "\tstrscpy(init_uts_ns.name.version, \"" + STOCK_VERSION + "\",\n"
        "\t\tsizeof(init_uts_ns.name.version));\n"
        "\treturn 0;\n"
        "}\n"
        "early_initcall(kdx_uts_spoof_init);\n"
    )
    s = s.rstrip() + "\n" + footer
    vc.write_text(s, encoding="utf-8", newline="\n")
    print(f"version banner: patched {vc} ({len(s)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
