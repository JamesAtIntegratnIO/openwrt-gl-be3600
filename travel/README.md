# Travel-router build of the GL-BE3600 port

This fork adds three things to fivefold3's OpenWrt port for the Slate 7:

1. **A travel image**: the port's extended config plus `travel/travel.config`
   (Tailscale, WireGuard, travelmate, LuCI custom commands, full wpad) and the
   first-boot files under `files/`.
2. **A weekly security sync** (`.github/workflows/travel-sync.yml`,
   `scripts/travel/sync-upstream.sh`): merges official OpenWrt, bumps the
   package feeds, builds, and opens a PR only when the build passes.
3. **CI builds** (`.github/workflows/travel-build.yml`) for every PR. The image
   is the `travel-image` artifact of the run.

## What the sync covers and what it cannot

| Follows official OpenWrt | Pinned to the port |
|---|---|
| Linux 6.18.x point releases | `package/kernel/mac80211` (ath12k, cfg80211) |
| dnsmasq, dropbear, uhttpd, odhcpd, firewall4, nftables | `package/network/services/hostapd` |
| mbedtls, openssl, wolfssl, busybox, musl, toolchain | `package/network/config/wifi-scripts` |
| Feeds: tailscale, travelmate, luci, everything else | `package/firmware/ipq-wifi`, `ath12k-firmware`, `iwinfo` |

The pinned directories carry the port's out-of-tree Wi-Fi patches. Fixes to
them arrive only when the port's author rebases, or once official OpenWrt
supports this board. Qualcomm's radio firmware blobs are never updated.

A build that passes is not a tested image. After each sync PR, flash the
sysupgrade image, check both radios, the uplink and the tunnel, then merge.
U-Boot web recovery (hold reset at power-on, PC at 192.168.1.2, browse to
192.168.1.1) always gets you back.

## First boot

LAN is 192.168.111.1. No secrets are in the image.

```sh
ssh root@192.168.111.1
travel-firstboot     # root password, SSH key, Wi-Fi key, Tailscale login
```

Then LuCI > Services > Travelmate to add an uplink, and LuCI > System >
Custom Commands for "Home tunnel ON" / "Portal mode".

`/usr/bin/home-tunnel on|off|status|guard`: `on` sends all traffic through the
home exit node (`EXIT_NODE` in `/etc/home-tunnel.conf`); `off` uses the local
uplink directly while home subnets stay reachable; `guard` (cron, every
minute) pauses home routes while the uplink's subnet overlaps them.

## One-time repository settings

- Actions tab: enable workflows (GitHub disables them on new forks).
- Settings > Actions > General: tick "Allow GitHub Actions to create and
  approve pull requests" so the weekly sync can open its PR.
