# Travel-router build of the GL-BE3600 port

Full list of every customization, with code links and notes for porting to
another GL.iNet model: [CUSTOMIZATIONS.md](CUSTOMIZATIONS.md).

This fork adds three things to fivefold3's OpenWrt port for the Slate 7:

1. **A travel image**: the port's extended config plus `travel/travel.config`
   (Tailscale, WireGuard, travelmate, LuCI custom commands, full wpad) and the
   first-boot files under `files/`.
2. **A weekly security sync** (`.github/workflows/travel-sync.yml`,
   `scripts/travel/sync-upstream.sh`): merges official OpenWrt, bumps the
   package feeds, builds, and opens a PR only when the build passes.
3. **CI builds** (`.github/workflows/travel-build.yml`) for every PR and every
   push to the default branch. A default-branch build is published under
   [Releases](../../../releases/latest) (tag `travel-<date>-<commit>`); a PR or
   sync build is only the `travel-image` artifact of its run.
   A full build (about 75 min) also caches an ImageBuilder with every package
   it compiled. A later commit that differs only under `files/` or in docs
   reuses it and just repacks the image (minutes, nothing compiled); anything
   else, including the weekly sync, builds in full. `/etc/travel-release` in
   the image names the commit and the path (`full` or `fast`). To force a
   full build: Actions, Travel image build, Run workflow, tick `full`.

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

## Kernel patches reconciled by hand (first sync, 6.18.39 to 6.18.66)

Where official OpenWrt and the port both carried a change, one copy had to go.

| Dropped | Kept | Why |
|---|---|---|
| upstream `0362`, `0368`, `0370` (PPE/EDMA fixes) | port `0420`/`0421`, `0379`, `0372` | same fixes; port's set is the tested one |
| upstream generic `830-01..05` (TME-L header, secure WCSS PIL) | port `2007`, `2010` | this is what boots the Wi-Fi firmware; port's is tested |
| port `2014`, `2028` | Linux 6.18.66 itself | merged in the stable kernel |
| port `2996` (touch controller) | upstream generic `880-01..05` | same change, now maintained upstream |
| port `2013` (IPQ9574 Q6 nodes) | upstream | another SoC, not this board |

`scripts/travel/sync-upstream.sh` re-drops the upstream ones on every run
(`DROP_UPSTREAM`). `scripts/travel/check-kernel-patches.sh` is the first CI
step and names any patch that stops applying.

## First boot

LAN is 192.168.111.1. No secrets are in the image.

```sh
ssh root@192.168.111.1
travel-firstboot     # root password, SSH key, Wi-Fi key, screen PIN, Tailscale login
```

Then LuCI > Services > Travelmate to add an uplink, and LuCI > System >
Custom Commands for "Home tunnel ON" / "Portal mode".

`/usr/bin/home-tunnel on|off|status|guard`: `on` sends all traffic through the
home exit node (`/etc/home-tunnel.conf`, written by `travel-firstboot`; empty values fall back to the tailnet's only exit node, its advertised routes and public DNS through the tunnel); `off` uses the local
uplink directly while home subnets stay reachable; `guard` (cron, every
minute) pauses home routes while the uplink's subnet overlaps them.

## Side screen (`package/utils/slate-panel`)

Replaces the port's demo spinner. Locked, it shows tunnel state, uplink and
client count. A tap asks for the PIN (`/etc/slate-panel.pin`, set by
`travel-firstboot`); after it: tunnel on/off, a QR code to join the private
Wi-Fi, and Lock. Five wrong PINs lock the pad for 30 s, doubling up to 15 min.
It locks itself after 30 s idle and dims after 60 s.

The PIN keeps a passer-by from reading your Wi-Fi key or switching the tunnel
off. It is not protection against someone who takes the router: the flash is
not encrypted.

Preview without hardware: build `src/slate-panel.c` on a PC and run
`slate-panel -t out` to get one PPM per screen. The QR encoder was checked
module for module against the python `qrcode` library.

## One-time repository settings

- Actions tab: enable workflows (GitHub disables them on new forks).
- Settings > Actions > General: tick "Allow GitHub Actions to create and
  approve pull requests" so the weekly sync can open its PR.

## Self-update

`/usr/libexec/travel-update` (travel page, System, Firmware). Once a day, with
real internet, the router reads `travel-release.txt` of the latest release and
compares its `built` time with `/etc/travel-release`. Installing is one tap; by
itself it installs only if `travel.update.auto` is `home`, the uplink is one of
`travel.update.home`, and no Wi-Fi client is connected.

Nothing is flashed unless all of these hold: `sha256sums.txt` verifies against
`/etc/travel/update.pub` (CI signs with the `TRAVEL_SIGN_KEY` Actions secret,
the only copy of the private key), the image's checksum is in that signed
list, the signed release is newer than the running one, and `sysupgrade -T`
accepts it. After the restart `/etc/init.d/travel-update-health` records
whether LAN, Wi-Fi, DNS, firewall, Tailscale and the page service came back.

The router has one firmware slot. A release that does not boot is recovered
from the U-Boot page with a cable, which is why it never installs by itself
away from home. If the signing key is lost: make a new pair, replace
`files/etc/travel/update.pub`, and flash that release once by hand.
