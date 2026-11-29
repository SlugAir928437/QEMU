#!/bin/sh
# Refresh the vendored engine copy from the reference tree.
#
#   ./sync-from-upstream.sh            copy upstream, re-apply local-edits.patch
#   ./sync-from-upstream.sh --check    verify only, exit 1 on any drift
#
# The reference tree is read-only by policy (see VENDORED-FROM): nine rounds of
# measurements were taken against it, so it is the ground truth, not a working
# copy.  Everything QEMU-specific lives outside engine/, in ../.
#
# Why the patch is applied here rather than left to the reader: the copy is not
# upstream, it is upstream plus local-edits.patch.  A refresh that silently
# dropped the local edits would compile (the seams default to off) and then
# behave as a plain host-less engine -- no ID registers, no PSCI, no clock
# alignment -- which is a working binary with three quarter of the port missing.
# So a refresh without a cleanly-applying patch is a hard failure.
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
UP=${HENGE_UPSTREAM:-/data/用户/项目/qemu-acce/src/WindowsiOS}
PORT=${HENGE_PORT:-/data/用户/项目/qemu-acce/port-android}
PATCH=local-edits.patch

[ -d "$UP/core" ] || { echo "sync: no engine at $UP (set HENGE_UPSTREAM)" >&2; exit 1; }
[ -f "$HERE/$PATCH" ] || { echo "sync: missing $PATCH" >&2; exit 1; }

check=0
[ "$1" = "--check" ] && check=1

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

mkdir -p "$stage/core" "$stage/compat/mach" "$stage/compat/libkern" "$stage/host"
cp "$UP"/core/*.c "$UP"/core/*.h            "$stage/core/"
cp "$PORT"/compat/TargetConditionals.h \
   "$PORT"/compat/hv_posix_compat.h \
   "$PORT"/compat/plat_linux.c               "$stage/compat/"
cp "$PORT"/compat/mach/*.h                   "$stage/compat/mach/"
cp "$PORT"/compat/libkern/*.h                "$stage/compat/libkern/"
cp "$UP"/host/jit_region.h                   "$stage/host/"
cp "$PORT"/jit_region_linux.c                "$stage/host/"
# enter.S carries Mach-O underscore prefixes (_hv_enter); ELF wants none.  The
# upstream file is never edited -- the stripped copy is generated here.
sed -e 's/\b_hv_/hv_/g' "$UP"/host/enter.S > "$stage/host/enter_elf.S"

# Apply the local edits to the staged copy: that is the target state.
( cd "$stage" && patch -p1 --forward --silent < "$HERE/$PATCH" ) || {
    echo "sync: $PATCH does not apply to upstream $(git -C "$UP" rev-parse --short HEAD 2>/dev/null) --" >&2
    echo "sync: upstream changed under it.  Rebase the patch, do not drop it." >&2
    exit 1
}

if [ $check -eq 1 ]; then
    if diff -r -q "$stage" "$HERE" \
        --exclude=VENDORED-FROM --exclude=sync-from-upstream.sh --exclude="$PATCH"; then
        echo "sync: clean"
        exit 0
    fi
    echo "sync: drift, run without --check to copy" >&2
    exit 1
fi

for d in core compat host; do
    if ! diff -r -q "$stage/$d" "$HERE/$d" >/dev/null 2>&1; then
        echo "sync: updating $d/"
        cp -a "$stage/$d/." "$HERE/$d/"
    fi
done
echo "sync: done (upstream $(git -C "$UP" rev-parse --short HEAD 2>/dev/null || echo '?'), $PATCH applied)"
