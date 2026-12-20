#!/usr/bin/env bash
# Inject kdx built-in driver unconditionally into a WildKernels build.
set -euo pipefail

: "${COMMON_KERNEL_FOLDER:?COMMON_KERNEL_FOLDER is not set}"
: "${XMON_SRC_DIR:?XMON_SRC_DIR is not set}"

DEST="$COMMON_KERNEL_FOLDER/drivers/misc"
[ -d "$DEST" ] || { echo "kdx: $DEST not found (kernel source not synced?)" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/kdx.c" ] || { echo "kdx: $XMON_SRC_DIR/kdx.c missing" >&2; exit 1; }
[ -f "$XMON_SRC_DIR/kdx.h" ] || { echo "kdx: $XMON_SRC_DIR/kdx.h missing" >&2; exit 1; }

cp -f "$XMON_SRC_DIR/kdx.c" "$DEST/kdx.c"
cp -f "$XMON_SRC_DIR/kdx.h" "$DEST/kdx.h"

# Present the stock release/version strings through uname() and /proc/version.
# The patch script ships next to this file; fall back to a tree-local copy.
if [ -f "$XMON_SRC_DIR/patch_kernel_version_banner.py" ]; then
    BANNER_PATCH="$XMON_SRC_DIR/patch_kernel_version_banner.py"
else
    BANNER_PATCH=""
fi
if [ -n "$BANNER_PATCH" ]; then
    python3 "$BANNER_PATCH" "$COMMON_KERNEL_FOLDER"
fi

if ! grep -q 'kdx.o' "$DEST/Makefile"; then
    echo 'obj-y += kdx.o' >> "$DEST/Makefile"
fi
echo "kdx: built-in object registered in $DEST/Makefile"
