#!/usr/bin/env bash
# Pull security fixes from official OpenWrt into this fork.
#
# What it does:
#   1. merges openwrt/openwrt main into the current branch;
#   2. keeps the port's own versions of the directories it patches heavily
#      (PINNED below: the Wi-Fi stack). Those cannot follow upstream until
#      upstream supports this board, so their fixes do NOT come through;
#   3. everything else follows upstream: kernel point releases, dnsmasq,
#      dropbear, TLS libraries, firewall, busybox, build system;
#   4. keeps upstream's CI workflows deleted, and drops the upstream kernel
#      patches listed in DROP_UPSTREAM (the port has its own version);
#   5. moves the package feeds (tailscale, travelmate, luci, ...) to their
#      current heads.
# It stops with exit 3 if a conflict remains outside the pinned paths, so a
# human (or Claude) resolves it instead of shipping a guess.
#
# Usage: scripts/travel/sync-upstream.sh   (clean tree, full history needed)
set -euo pipefail

UPSTREAM_URL=${UPSTREAM_URL:-https://github.com/openwrt/openwrt.git}
UPSTREAM_BRANCH=${UPSTREAM_BRANCH:-main}

# Directories kept exactly as the port has them.
PINNED=(
	package/kernel/mac80211
	package/network/services/hostapd
	package/network/config/wifi-scripts
	package/firmware/ipq-wifi
	package/firmware/ath12k-firmware
	package/network/utils/iwinfo
)
# Files where the port's side wins on conflict (non-conflicting upstream
# changes are still taken).
OURS_ON_CONFLICT=(
	target/linux/qualcommbe/config-6.18
	README.md
	.gitignore
)

# Upstream patches the port already carries in its own (tested) form. Taking
# both makes the second one fail to apply.
#   0362 rx dma direction        = port 0420 + 0421
#   0368 spread Rx ring irqs     = port 0379
#   0370 wake completed Tx queue = port 0372
#   generic 830-01..05 (TME-L header, secure WCSS PIL driver that boots the
#   Wi-Fi firmware) = port 2007 + 2010
DROP_UPSTREAM=(
	target/linux/generic/pending-6.18/830-01-mailbox-qcom-share-TME-L-QMP-client-header.patch
	target/linux/generic/pending-6.18/830-02-dt-bindings-remoteproc-qcom-document-hexagon-based-wcss-secure-pil.patch
	target/linux/generic/pending-6.18/830-03-remoteproc-qcom-add-hexagon-based-wcss-secure-pil-driver.patch
	target/linux/generic/pending-6.18/830-04-remoteproc-qcom-wcss-sec-add-split-firmware-support.patch
	target/linux/generic/pending-6.18/830-05-dt-bindings-remoteproc-wcss-sec-describe-split-firmware.patch
	target/linux/qualcommbe/patches-6.18/0362-net-ethernet-qualcomm-ppe-fix-rx-dma-mapping-direction.patch
	target/linux/qualcommbe/patches-6.18/0368-net-ethernet-qualcomm-edma-spread-Rx-ring-interrupts-over-cores.patch
	target/linux/qualcommbe/patches-6.18/0370-net-ethernet-qualcomm-edma-wake-the-Tx-queue-of-the-completed-ring.patch
)

cd "$(git rev-parse --show-toplevel)"
[ -z "$(git status --porcelain --untracked-files=no)" ] || { echo "tree not clean" >&2; exit 1; }

git fetch --no-tags "$UPSTREAM_URL" "$UPSTREAM_BRANCH"
UP=$(git rev-parse FETCH_HEAD)
BEFORE=$(git rev-parse HEAD)

if git merge-base --is-ancestor "$UP" HEAD; then
	echo "already contains upstream $UP"
else
	git merge --no-commit --no-ff "$UP" >/tmp/sync-merge.log 2>&1 || true

	for d in "${PINNED[@]}"; do
		git rm -r -q --cached --ignore-unmatch -- "$d" >/dev/null
		rm -rf -- "$d"
		git checkout -q "$BEFORE" -- "$d"
	done

	for f in "${DROP_UPSTREAM[@]}"; do
		git rm -q -f --ignore-unmatch -- "$f" >/dev/null
	done

	# upstream's own CI stays out of this fork
	for f in $(git ls-tree -r --name-only "$UP" -- .github/); do
		git cat-file -e "$BEFORE:$f" 2>/dev/null && continue
		git rm -q -f --cached --ignore-unmatch -- "$f" >/dev/null; rm -f -- "$f"
	done

	for f in "${OURS_ON_CONFLICT[@]}"; do
		if git ls-files -u -- "$f" | grep -q .; then
			git checkout -q --ours -- "$f" 2>/dev/null || git checkout -q "$BEFORE" -- "$f"
			git add -- "$f"
		fi
	done

	LEFT=$(git diff --name-only --diff-filter=U)
	if [ -n "$LEFT" ]; then
		echo "Unresolved conflicts outside the pinned paths:" >&2
		echo "$LEFT" >&2
		exit 3
	fi
	git commit -q -m "sync: merge openwrt/openwrt ${UPSTREAM_BRANCH} $(git rev-parse --short "$UP")

Wi-Fi stack directories stay pinned to the port's versions:
$(printf '  %s\n' "${PINNED[@]}")"
fi

# feeds: move every pinned feed to the current head of its default branch
changed=0
while read -r type name url; do
	[ "$type" = src-git ] || continue
	base=${url%%^*}; base=${base%%;*}
	head=$(git ls-remote "$base" HEAD 2>/dev/null | cut -f1) || true
	# git.openwrt.org unreachable: the GitHub mirrors carry the same commits
	[ -n "$head" ] || head=$(git ls-remote "https://github.com/openwrt/$(basename "$base")" HEAD | cut -f1)
	[ -n "$head" ] || { echo "cannot resolve $base" >&2; exit 1; }
	if [ "$url" != "$base^$head" ]; then
		sed -i "s|^src-git $name .*|src-git $name $base^$head|" feeds.conf.default
		changed=1
	fi
done < <(grep -E '^src-git ' feeds.conf.default)
if [ "$changed" = 1 ]; then
	git commit -q -m "sync: bump package feeds to current heads" feeds.conf.default
fi

echo "kernel: $(grep -h 'LINUX_VERSION-' target/linux/generic/kernel-6.18 | tr -d ' ')"
git log --oneline "$BEFORE"..HEAD | cat
