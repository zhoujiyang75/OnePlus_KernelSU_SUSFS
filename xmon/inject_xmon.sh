#!/usr/bin/env bash
# Inject the neutral-named ext_diag driver unconditionally into a WildKernels build.
# No Kconfig symbol is added, so nothing new appears in /proc/config.gz.
set -euo pipefail

: "${COMMON_KERNEL_FOLDER:?COMMON_KERNEL_FOLDER is not set}"
: "${XMON_SRC_DIR:?XMON_SRC_DIR is not set}"

DEST="$COMMON_KERNEL_FOLDER/drivers/misc"
[ -d "$DEST" ] || { echo "ext_diag: $DEST not found (kernel source not synced?)" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/ext_diag.c" ] || { echo "ext_diag: $XMON_SRC_DIR/ext_diag.c missing" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/ext_diag.h" ] || { echo "ext_diag: $XMON_SRC_DIR/ext_diag.h missing" >&2; exit 1; }

cp -f "$XMON_SRC_DIR/ext_diag.c" "$DEST/ext_diag.c"
cp -f "$XMON_SRC_DIR/ext_diag.h" "$DEST/ext_diag.h"

if ! grep -q 'ext_diag.o' "$DEST/Makefile"; then
    echo 'obj-y += ext_diag.o' >> "$DEST/Makefile"
fi

echo "ext_diag: built-in object registered in $DEST/Makefile"
