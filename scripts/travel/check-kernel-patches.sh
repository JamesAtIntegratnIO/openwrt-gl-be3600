#!/usr/bin/env bash
# Fast check (about a minute) that every kernel patch still applies, in the
# order OpenWrt's kernel prepare uses. Catches a broken upstream sync before
# the multi-hour image build does.
#
# Usage: scripts/travel/check-kernel-patches.sh [target] [kernel series]
set -euo pipefail

TARGET=${1:-qualcommbe}
SERIES=${2:-6.18}
TOP=$(git rev-parse --show-toplevel)
KFILE="$TOP/target/linux/generic/kernel-$SERIES"
PATCHVER=$(sed -n "s/^LINUX_VERSION-$SERIES = //p" "$KFILE")
VER="$SERIES$PATCHVER"
HASH=$(sed -n "s/^LINUX_KERNEL_HASH-$VER = //p" "$KFILE")

mkdir -p "$TOP/dl"
TARBALL="$TOP/dl/linux-$VER.tar.xz"
[ -s "$TARBALL" ] || curl -sSfL -o "$TARBALL" "https://cdn.kernel.org/pub/linux/kernel/v${SERIES%%.*}.x/linux-$VER.tar.xz"
echo "$HASH  $TARBALL" | sha256sum -c - >/dev/null

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
tar -xf "$TARBALL" -C "$WORK" --strip-components=1
cd "$WORK"

for d in generic/files "generic/files-$SERIES" "$TARGET/files" "$TARGET/files-$SERIES"; do
	[ -d "$TOP/target/linux/$d" ] && cp -a "$TOP/target/linux/$d/." .
done

failed=0
for d in "generic/backport-$SERIES" "generic/pending-$SERIES" "generic/hack-$SERIES" "$TARGET/patches-$SERIES"; do
	n=0
	for p in "$TOP/target/linux/$d"/*.patch; do
		if ! patch -f -p1 -s --no-backup-if-mismatch < "$p" > "$WORK/.patch.log" 2>&1; then
			echo "::error::kernel patch does not apply on $VER: $d/$(basename "$p")"
			cat "$WORK/.patch.log"
			find . -name '*.rej' -delete
			failed=$((failed + 1))
		fi
		n=$((n + 1))
	done
	echo "ok  $d ($n patches)"
done
[ "$failed" = 0 ] || { echo "$failed kernel patch(es) do not apply on linux $VER (later failures can be knock-on effects of the first)"; exit 1; }
echo "all kernel patches apply on linux $VER"
