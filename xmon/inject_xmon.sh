#!/usr/bin/env bash
# Inject the xmon built-in driver into a WildKernels/OnePlus_KernelSU_SUSFS build.
# Run AFTER the kernel source is synced (and SUSFS patches applied) and BEFORE
# the "Build Kernel" step runs `make ... gki_defconfig`.
#
# Required env:
#   COMMON_KERNEL_FOLDER : <workspace>/kernel_platform/common   (set by action.yml)
#   XMON_SRC_DIR         : directory containing xmon.c + xmon_uapi.h
set -euo pipefail

: "${COMMON_KERNEL_FOLDER:?COMMON_KERNEL_FOLDER is not set}"
: "${XMON_SRC_DIR:?XMON_SRC_DIR is not set}"

DEST="$COMMON_KERNEL_FOLDER/drivers/misc"
DEFCFG="$COMMON_KERNEL_FOLDER/arch/arm64/configs/gki_defconfig"

[ -d "$DEST" ] || { echo "xmon: $DEST not found (kernel source not synced?)" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/xmon.c" ] || { echo "xmon: $XMON_SRC_DIR/xmon.c missing" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/xmon_uapi.h" ] || { echo "xmon: $XMON_SRC_DIR/xmon_uapi.h missing" >&2; exit 1; }

cp -f "$XMON_SRC_DIR/xmon.c"       "$DEST/xmon.c"
cp -f "$XMON_SRC_DIR/xmon_uapi.h"  "$DEST/xmon_uapi.h"

# --- Kconfig entry ---------------------------------------------------------
if ! grep -q '^config XMON_READER' "$DEST/Kconfig"; then
    cat >> "$DEST/Kconfig" <<'EOF'

config XMON_READER
	bool "xmon internal UE4 reader"
	default y
	help
	  Built-in read-only reader for the xmon userspace overlay.
	  Exposes /dev/hwtrace; no kernel module is loaded.
EOF
fi

# --- Makefile ---------------------------------------------------------------
if ! grep -q 'CONFIG_XMON_READER' "$DEST/Makefile"; then
    echo 'obj-$(CONFIG_XMON_READER) += xmon.o' >> "$DEST/Makefile"
fi

# --- defconfig --------------------------------------------------------------
if ! grep -q '^CONFIG_XMON_READER=y' "$DEFCFG"; then
    echo 'CONFIG_XMON_READER=y' >> "$DEFCFG"
fi

# Optional: enable touch injection at boot with kernel cmdline xmon.enable_touch=1
# (default is OFF, ESP-only mode registers no input device).
echo "xmon: injected into $DEST (CONFIG_XMON_READER=y -> $DEFCFG)"
