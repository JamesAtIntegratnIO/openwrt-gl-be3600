# What makes this a travel router: every customization, and how to port it

This fork turns a GL.iNet GL-BE3600 (Slate 7) into a travel router that runs
plain OpenWrt built from source, with no GL.iNet userspace at all. This page
lists every change on top of the community port, why it exists, where the code
is, and how much of it carries over to a different GL.iNet model.

Repo: <https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600> (default branch `gl-be3600`).
Links below point at files on the default branch, at commits, or at the pull
request that brought them in. PRs 7, 8 and 9 were still open when this was
written, so their links go to the PR and its branch.

**Legend.** 🔧 = specific to the BE3600 hardware. 📦 = portable to any
OpenWrt device (some need a small edit, noted under each item).

## Contents

1. [The base: OpenWrt port and kernel sync](#1-the-base-openwrt-port-and-kernel-sync)
2. [The image: packages and first-boot config](#2-the-image-packages-and-first-boot-config)
3. [Hardening for public networks](#3-hardening-for-public-networks)
4. [Blocking: banIP, adblock, the allow list](#4-blocking-banip-adblock-the-allow-list)
5. [Uplinks and hotel sign-in pages](#5-uplinks-and-hotel-sign-in-pages)
6. [Tailscale: home tunnel and portal mode](#6-tailscale-home-tunnel-and-portal-mode)
7. [Web UI: start page, Travel page, LuCI pages](#7-web-ui-start-page-travel-page-luci-pages)
8. [Side screen (slate-panel)](#8-side-screen-slate-panel)
9. [CI: builds, releases, fast repack, weekly security sync](#9-ci-builds-releases-fast-repack-weekly-security-sync)
10. [Signed self-update (PR 7)](#10-signed-self-update-pr-7)
11. [Two firmware slots with automatic fallback (PR 8)](#11-two-firmware-slots-with-automatic-fallback-pr-8)
12. [Kill switch, private DNS, failover, guest Wi-Fi, SQM, address cloning](#12-kill-switch-private-dns-failover-guest-wi-fi-sqm-address-cloning)
13. [Porting to another GL.iNet device](#13-porting-to-another-glinet-device)

---

## 1. The base: OpenWrt port and kernel sync

| | What | Why | Code |
|---|---|---|---|
| 🔧 | **Community port of the BE3600** (IPQ5332 SoC + QCN6432 radio). Device tree, image recipe, board files, Wi-Fi driver patches, Qualcomm radio firmware. The fork starts from fivefold3's port. | The board is not in official OpenWrt. The IPQ5332 family is still in review upstream, and the BE3600 isn't part of it. | DTS [`ipq5332-gl-be3600.dts`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/target/linux/qualcommbe/dts/ipq5332-gl-be3600.dts), image [`ipq53xx.mk`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/target/linux/qualcommbe/image/ipq53xx.mk) (`Device/glinet_gl-be3600`), board files [`ipq53xx/base-files/`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/tree/gl-be3600/target/linux/qualcommbe/ipq53xx/base-files) (network layout, ART calibration hotplug, country, `platform.sh`), port commit [`5159929`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/515992997b) |
| 🔧 | **Kernel patches for this board**: ST7789P3 screen driver (fbtft), USB3 bring-up on IPQ5332, Wi-Fi secure-PIL and TME-L mailbox, ath12k reads its MAC from the device tree, iwinfo knows the radio. | Hardware support that mainline Linux doesn't have yet. | [`patches-6.18/20xx`, `29xx`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/tree/gl-be3600/target/linux/qualcommbe/patches-6.18), [`mac80211/patches/ath12k/3xx`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/tree/gl-be3600/package/kernel/mac80211/patches/ath12k), [`iwinfo/patches/200-…`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/network/utils/iwinfo/patches/200-devices-ipq5332-qcn6432.patch) |
| 🔧 | **Radio firmware blobs**, taken from GL's stock `wifi_fw` volume (Qualcomm WLAN.WBE.1.4). | ath12k needs the exact firmware the board-data was made for. These are Qualcomm's, not GL's userspace. | [`files/lib/firmware/ath12k/`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/tree/gl-be3600/files/lib/firmware/ath12k) |
| 🔧 | **Kernel patch reconciliation.** Official OpenWrt keeps landing its own copies of fixes the port carries, so each sync drops one copy. A table records every decision. | Without it, the weekly sync breaks on patch apply. | Table in [`travel/README.md`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/travel/README.md#kernel-patches-reconciled-by-hand-first-sync-61839-to-61866), `DROP_UPSTREAM` in [`sync-upstream.sh`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/sync-upstream.sh), first-step check [`check-kernel-patches.sh`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/check-kernel-patches.sh). First sync: [PR 2](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/2) (Linux 6.18.39 to 6.18.66) |
| 🔧 | **Pinned Wi-Fi stack.** `mac80211`, `hostapd`, `wifi-scripts`, `ipq-wifi`, `ath12k-firmware` and `iwinfo` stay on the port's versions. Everything else follows official OpenWrt. | Those directories carry the port's out-of-tree Wi-Fi patches. | [`travel/README.md`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/travel/README.md#what-the-sync-covers-and-what-it-cannot), pin list in [`sync-upstream.sh`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/sync-upstream.sh) |
| 🔧 | **Boot chain set to read-only** (in PR 8). Linux exposed all 16 flash partitions as writable, including U-Boot, the partition table and ART (the Wi-Fi calibration and MAC addresses). The SMEM partition parser ignored the device tree's `read-only`. | One stray `mtd write` could brick the unit or erase its calibration. | [`2996-mtd-parsers-qcomsmem-honour-read-only…`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/patches-6.18/2996-mtd-parsers-qcomsmem-honour-read-only-from-the-device-tree.patch) + DTS in [PR 8](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/8) |

**Before flashing any GL board with a community build, back up every
partition, ART above all.** ART cannot be rebuilt. GL's U-Boot web recovery
(hold reset at power-on, PC at 192.168.1.2, browse to 192.168.1.1) gets you
back to stock. Never run GL's optional U-Boot upgrade.

## 2. The image: packages and first-boot config

| | What | Why | Code |
|---|---|---|---|
| 📦 | **Package set** on top of the port's extended config: Tailscale, WireGuard, travelmate, full `wpad-mbedtls` (WPA3), curl, ip-full, banIP, adblock and their LuCI apps. Samba, wsdd2 and avahi are explicitly removed. | Everything is built from source from the standard OpenWrt feeds. Nothing is downloaded from GL. | [`travel/travel.config`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/travel/travel.config) |
| 📦 | **All settings live in one uci-defaults script**, so a reflash re-applies everything: LAN subnet, travelmate uplink interface, Tailscale zone, admin surfaces on LAN only, hardening, banIP, adblock, allow list, cron jobs. It holds no secrets. | A reflash or a factory reset should give the same router, with no hand-tuning to remember. | [`files/etc/uci-defaults/99-travelandchill`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/uci-defaults/99-travelandchill) |
| 📦 | **`travel-firstboot`**, run once over SSH: root password, SSH key (password login off), private Wi-Fi key (12 characters minimum, SAE-mixed + PMF), screen PIN, Tailscale login. | Secrets never go into a public image. | [`files/usr/bin/travel-firstboot`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/bin/travel-firstboot) (busybox has no `stty`, hence `read -rs`: [`1b6333f`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/1b6333faab)) |
| 📦 | **Kept across upgrades**: tunnel state and config, screen PIN, Tailscale state, MAC seed, block-list backups, allow lists. | `sysupgrade -c` would otherwise drop files outside `/etc/config`. | [`files/lib/upgrade/keep.d/travel`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/lib/upgrade/keep.d/travel) |

Introduced in [PR 1](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/1) and extended in [PR 3](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/3).

## 3. Hardening for public networks

All in [`99-travelandchill`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/uci-defaults/99-travelandchill) and [`90-travel-hardening.conf`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/sysctl.d/90-travel-hardening.conf). Commit [`0deb7dc`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/0deb7dc597). Everything here is 📦.

- WAN zone input **DROP** (silent, not reject), `drop_invalid`, and the default Allow-Ping/IPSec/ISAKMP rules off. Probes from the upstream network time out.
- A USB tether (`usb0`, phone or modem) is its own uplink interface in the WAN zone.
- No DHCP hostname sent to the hotel (`hostname='*'` on every uplink).
- dnsmasq, SSH (dropbear) and the web server (uhttpd) answer on the travel LAN only. HTTP redirects to HTTPS.
- The serial console asks for the root password.
- sysctl: strict reverse-path filtering, no ICMP redirects, no source routing, SYN cookies.
- Samba, wsdd2 and avahi removed from the image. Nothing advertises itself on a hotel network.
- **Per-network private MAC on uplinks**: each uplink gets a stable MAC derived from `sha256(seed|SSID)`, so hotels can't link your stays. A hand-typed MAC still wins, for hotels that tie access to a device that already signed in. Code in [`slate-panel-uplink`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel-uplink).
- Tailscale gets its own firewall zone: LAN to tailnet allowed, **nothing from the tailnet in** (input/forward REJECT), with logging upload off.
- The private Wi-Fi offers WPA3-only or WPA2/WPA3 mixed (Travel page, System tab).

## 4. Blocking: banIP, adblock, the allow list

| | What | Why | Code |
|---|---|---|---|
| 📦 | **banIP** (nftables IP sets, in and out): feeds cinsscore, debl, dshield, feodo, firehol1, greensnow, hagezi, myip, proxy, spamhaus, threat, tor, uceprotect1 (about 227k addresses). The uplink subnet is allowed automatically, so private hotel networks keep working. urlhaus/threatfox are left out because abuse.ch needs a personal key, which can't go in a public image. | Known-bad addresses blocked even for devices with no protection of their own. | banIP block of [`99-travelandchill`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/uci-defaults/99-travelandchill), [`bd3265f`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/bd3265f3c4) |
| 📦 | **adblock** (DNS, via dnsmasq): HaGeZi Pro + Threat Intelligence medium (selected by path through `adb_hag_feed`), AdGuard tracking, CERT.pl, Phishing Army (about 615k names). Captive-portal check hosts and Tailscale login are pre-allowed. | Ads, trackers and malware domains, for every client. | same file, [`bd3265f`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/bd3265f3c4) |
| 📦 | **Lists saved on flash, refreshed only when the internet really works.** `travel-lists` runs from cron every 15 minutes and refreshes at most once a day, only when the Firefox portal check passes. `travel-lists now` forces a refresh. | A travel router is often off or stuck behind a sign-in page; a fixed-time job would mostly miss. | [`files/usr/libexec/travel-lists`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/libexec/travel-lists) |
| 📦 | **travel-lists-boot**: loads adblock's saved lists at boot even with no uplink. adblock alone skips its boot start when a trigger interface is set. | Otherwise the router answers ad and malware names until the first uplink. | [`files/etc/init.d/travel-lists-boot`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/init.d/travel-lists-boot), [`bbbebcf`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/bbbebcf788) |
| 📦 | **"Always allow" list** on the Travel page's Security tab. One list (`/etc/travel-allow.list`) is mirrored into both adblock's and banIP's allow lists; restarts are serialized with a lock and a dirty flag, and banIP's resolved addresses are removed on delete. | Block lists break the odd site; fixing it shouldn't need SSH. | `allow_*` methods in [`rpcd/travel`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/libexec/rpcd/travel), [`2670913`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/2670913947), [`af0bebb`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/af0bebb788) |

Note: LuCI's adblock "Edit Blocklist" and banIP "Custom Feed Editor" are empty
by design. The counts are on each Overview tab. Don't press "Fill" in the feed
editor.

## 5. Uplinks and hotel sign-in pages

| | What | Why | Code |
|---|---|---|---|
| 📦 | **travelmate** manages Wi-Fi uplinks on interface `trm_wwan`. Its own net check is off (`trm_netcheck=0`), because it counted "sign-in page not done" as a failure and disabled the uplink. | Hotel networks need to stay joined while you sign in. | uci-defaults, [`485dacc`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/485daccb71) |
| 📦 | **Own captive-portal detector**: an HTTP probe that does not follow redirects. When it finds a portal, it adds the portal host to dnsmasq's `rebind_domain` so the sign-in page resolves. It runs on uplink up/down via a hotplug hook. | So the page and screen can say "sign in needed", and the tunnel can step aside. | [`slate-panel-portal`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel-portal), [`90-slate-portal`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/etc/hotplug.d/iface/90-slate-portal) |
| 📦 | **Uplink helper** shared by the screen and the web page: scan, join, save (with optional MAC), forget. Join does nothing when you're already on that network, because every join makes netifd rebuild the radio and drop the station. | Repeated Join presses were what broke uplinks. | [`slate-panel-uplink`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel-uplink), [`68aeeb5`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/68aeeb5dcd) |
| 🔧 | **DFS / radar-channel avoidance.** On this ath12k build the AP can't do radar checks (CAC), and the AP shares its channel with the uplink, so joining a DFS network would kill that radio. The helper prefers solid non-radar 5 GHz, then 2.4 GHz, then weak 5 GHz, then DFS, and pins the uplink to a non-radar access point. | Without it, a hotel on channel 100 takes your private Wi-Fi down. | [`ca6c5b6`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/ca6c5b6efb), [`8bb8079`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/8bb8079a0e) |
| 🔧 | **5 GHz scan workaround**: the QCN6432 can't scan from its AP interface ("Resource busy"), so the helper scans through a temporary station interface, with retries, and remembers which radios need it. | Otherwise 5 GHz networks never show up. | [`a1a8308`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/a1a830849e), [`c954ab9`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/c954ab9912) |

## 6. Tailscale: home tunnel and portal mode

[`files/usr/bin/home-tunnel`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/bin/home-tunnel), one tap on the screen or the web page. 📦

- **`on` (home mode)**: all traffic leaves through a Tailscale exit node at home, and DNS goes to the home resolver.
- **`off` (hotel / portal mode)**: internet goes straight out the local uplink with the uplink's DNS, while home subnets stay reachable through Tailscale subnet routes.
- **`guard`** (cron, every minute, and on uplink hotplug): if the hotel's subnet overlaps a home route, it stops accepting home routes until it no longer overlaps. While a sign-in page is pending, it pauses the exit node and restores it once the internet works ([`ca70d87`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/ca70d8766b)).
- Tailscale over DERP rides on port 443, so it survives hotels that block UDP and WireGuard.
- Settings live in `/etc/home-tunnel.conf` (kept across upgrades; `travel-firstboot` step 6 writes it). The image has no defaults for anyone's home: `EXIT_NODE` empty uses the tailnet's only exit node, `HOME_DNS` empty uses public resolvers reached through the tunnel (so the hotel never sees lookups), `HOME_ROUTES` empty uses the subnet routes the tailnet's peers advertise.

## 7. Web UI: start page, Travel page, LuCI pages

| | What | Why | Code |
|---|---|---|---|
| 📦 | **Start page at the router's address**: tiles for Travel, netui (shown only if installed) and LuCI, plus a status summary visible without signing in, the same as the locked side screen. A dedicated `unauthenticated` ACL exposes only the `summary` method. | One friendly front door; LuCI stays there for advanced use. | [`files/www/index.html`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/www/index.html), [`acl.d/travel-public.json`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/share/rpcd/acl.d/travel-public.json), [PR 4](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/4), [`17dcf70`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/17dcf70864) |
| 📦 | **Travel page** (`/travel/`), a GL.iNet-style single page with no build step. It signs in with the root password through rpcd's session. Tabs: **Internet** (scan, join, saved networks, sign-in state, per-network MAC), **Wireless** (SSID, key, WPA3-only, radios on/off, join QR), **Security** (tunnel, Tailscale, firewall posture, banIP and adblock switches, update lists, always-allow), **Clients**, **System** (screen brightness, timeout and PIN, reboot; firmware update and slots from PRs 7 and 8). | Everyday travel tasks in one place, from a phone. | [`files/www/travel/index.html`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/www/travel/index.html), [PR 3](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/3), [`b95f83a`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/b95f83a0bb) |
| 📦 | **rpcd backend `travel`** (shell, ubus methods): `summary status scan qr join forget tunnel wifi_set screen_set protect_set lists_update allow_list allow_add allow_del reboot`, plus `update_status/check/install/set` (PR 7) and `slot_status`/`slot_action` (PR 8). The ACL splits read and write. | The page is plain HTML + JS calling ubus over `/ubus`; no LuCI framework needed. | [`files/usr/libexec/rpcd/travel`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/libexec/rpcd/travel), [`acl.d/travel.json`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/files/usr/share/rpcd/acl.d/travel.json) |
| 📦 | **Night Shift Ledger restyle**: one token block (ground/panel/raise/line, text levels, ok/warn/bad with surface and border), light and dark, system fonts, addresses and counts in monospace. Rule: verdict colour only on a judgement next to its word, at most one per view; on/selected states stay neutral; no colour literal outside the token block. | Calm, readable, and colour that means something. | `:root` block in both pages, [`45cc54f`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/45cc54f51f), palette fix [`fdc0de0`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/fdc0de0d6a), mono [`e429539`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/e429539900), [`63bec53`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/63bec53a6f) |
| 📦 | **LuCI System > Firmware slots** page (PR 8): a LuCI JS view plus menu entry. | Slot status and control without SSH. | [`menu.d/luci-app-travel-slots.json`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/files/usr/share/luci/menu.d/luci-app-travel-slots.json), [`view/travel/slots.js`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/files/www/luci-static/resources/view/travel/slots.js), [`5f19c27`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/5f19c278f3) |
| 📦 | **netui (optional, not in the image).** [msjonker/netui](https://github.com/msjonker/netui) (MIT) can be installed by hand as a general settings UI; the start page shows its tile only if it's there. | Nicer general settings than LuCI. | Caution: netui's own Tailscale setup creates a second firewall zone named `tailscale` with input ACCEPT, which clashes with the locked-down zone above. Don't use netui's VPN page without reconciling. |

## 8. Side screen (slate-panel)

🔧 for the drawing and touch code; the shell helpers it ships are 📦 and the web page depends on them.

- **What it does**: a row of cards you swipe through sideways (dots at the bottom show where you are): **Overview** (clock, download and upload speed, CPU, memory, and which links are up: cable, Wi-Fi repeater, phone, home tunnel), **Home tunnel** (state and on/off), **Internet** (the uplink in use; tap for nearby networks), **Connect** (cable / repeater / phone picker), **Wi-Fi** (one card per private SSID: QR code, name, key), **Ad blocking** and **Threat blocking** (list sizes, on/off; only if adblock / banIP are installed), **Devices**, **System** (CPU, memory, temperature, uptime, firmware slot), **Firmware** (release running, upgrade state; tap to check, or with the PIN and a confirm, upgrade). The overview date says `UTC` when no time zone is set (LuCI > System > System > Timezone). Swipe down for brightness, Lock and Restart; swipe up to close. Looking is free; anything that changes the router, shows the Wi-Fi key or names devices asks for the PIN (4 to 8 digits) first. Five wrong PINs lock the pad for 30 s, doubling up to 15 minutes. It re-locks after 30 s idle and turns the backlight fully off after a configurable timeout (default 60 s; first touch only wakes it; a tunnel change wakes it on the Tunnel card).
- **Side switch** (GPIO35, `BTN_0` switch event, handler [`/etc/rc.button/BTN_0`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel.button)): `uci slate-panel.main.switch` = `tunnel` (default), `adblock`, `touch` (pocket mode: the screen ignores touches) or `none`; `switch_on` = `back` (default) or `front`. The position the driver reports at boot is recorded but does not flip the tunnel or ad blocking. The screen shows what the switch did.
- **Boot splash**: U-Boot draws GL.iNet's logo itself (its `st7789va init display` code lives in the APPSBL partition, which we never write: that is the one hard-brick path). The earliest our code can draw is preinit, right after the kernel's panel driver resets the screen: [`05_slate_panel_splash`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel.preinit) shows the OpenWrt and IntegratnIO logos until the panel starts. Shutdown leaves "Restarting" on the screen, sysupgrade leaves "Updating firmware, keep the power on". Logos are generated by [`gen-panel-logo.py`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/gen-panel-logo.py) from `include/logo.png` and the IntegratnIO mark.
- **Why**: the GL screen ran GL's software; this replaces it with something useful on the road. The PIN keeps a passer-by from reading the Wi-Fi key or switching the tunnel off. It is not protection against someone who takes the router: the flash is not encrypted.
- **Code**: C program [`slate-panel.c`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/src/slate-panel.c) (direct to `/dev/fb0`, 284×76 RGB565, CST816S touch through evdev), own QR encoder [`qr.h`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/src/qr.h), bitmap fonts generated by [`gen-panel-font.py`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/gen-panel-font.py), config [`slate-panel.config`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/package/utils/slate-panel/files/slate-panel.config) (brightness 0 to 11, dark or light theme, timeout). Commits [`ef960bb`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/ef960bb73d), dark theme [`4834245`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/4834245f0b), timeout [`8554f5a`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/8554f5a4bb).
- **Look**: Night Shift Ledger tokens only (one table at the top of the file, dark and light). Own line icons drawn with antialiased vectors, no artwork from GL. Verdict colour only on a verdict word ("Connected", "Down", "Sign-in needed"); on states are neutral (a filled light button, a raised chip).
- **Hardware quirk**: under the port's fbtft driver the panel lifts dark colours (black shows blue), so every dark card also has a 1 px outline.
- **Preview without hardware**: build `slate-panel.c` on a PC and run `slate-panel -t out` to get one PPM image per screen; `slate-panel -q` prints the Wi-Fi QR as rows of 0/1 (the web page uses this too); `slate-panel -S boot` draws the splash once.

## 9. CI: builds, releases, fast repack, weekly security sync

All 📦 in idea; the sync script's drop and pin lists are 🔧.

| What | Why | Code |
|---|---|---|
| **Build on every PR and every push** to the default branch on GitHub Actions (about 75 minutes for a full build). The upstream OpenWrt workflows were removed from the fork. | No local build box needed. | [`travel-build.yml`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/.github/workflows/travel-build.yml), [PR 1](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/1) |
| **Releases**: every default-branch build is published as release `travel-<date>-<sha>` (latest). PR and sync builds stay as run artifacts. | A stable URL to download from, and what self-update checks. | [PR 5](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/5), [`02694be`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/02694bec3a) |
| **Fast path**: a full build also saves an OpenWrt ImageBuilder (standalone) keyed on a hash of the tree minus `files/`, docs and `.github/`. A commit that only changes `files/` or docs repacks the image with `make image` in under a minute instead of rebuilding. The package list must equal the full build's. ccache for full builds (needs `CONFIG_DEVEL`). `/etc/travel-release` records `full` or `fast`. Force a full build from "Run workflow". | Page and script changes ship in a minute instead of 75. | [PR 6](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/6), [`e4bd9ac`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/e4bd9ac742), [`aa87973`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/aa87973a94), [`362fa5e`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/362fa5ebd2), [`48b297c`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/48b297c0ef) |
| **Weekly security sync** (Mondays 09:17 UTC): merges official OpenWrt `main`, bumps feeds, re-drops duplicated kernel patches, builds, and opens a PR only if the build passes. Needs "Allow GitHub Actions to create and approve pull requests" in repo settings. A green build is not a tested image: flash, check radios, uplink and tunnel, then merge. | Kernel, dnsmasq, dropbear, mbedtls, busybox and other security fixes keep flowing even though the board isn't official. | [`travel-sync.yml`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/.github/workflows/travel-sync.yml), [`sync-upstream.sh`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/scripts/travel/sync-upstream.sh). Latest: [PR 9](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/9) |

## 10. Signed self-update (PR 7)

📦 except the board check. [PR 7](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/7), branch `self-update`, commits [`062d92a`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/062d92ac48), [`4dbbde2`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/commit/4dbbde256b).

- [`travel-update`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/self-update/files/usr/libexec/travel-update) `check | fetch | install | auto | health | status` against the fork's GitHub releases.
- **Trust chain**: CI signs `sha256sums.txt` with a usign key kept only in an Actions secret. The public half ships in the image at [`/etc/travel/update.pub`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/self-update/files/etc/travel/update.pub). Nothing is flashed unless the signature verifies, the image checksum is in the signed list, the release is newer than the running one, and `sysupgrade -T` accepts it for this board.
- **Auto-install** (`travel.update.auto` = `off` or `home`) happens only on an uplink marked as home and with no Wi-Fi clients. A cron job checks hourly; an init script runs a health check after the update.
- Travel page System tab gets a Firmware card (check, install, auto setting).
- **Only real upgrades**: build time alone is not enough (a default-branch build made after a PR test build can lack that PR). Each release also ships a signed `travel-commits.txt` (90 days of commit hashes), and the image records its own `commit` and, for a PR merge build, its `parents` in `/etc/travel-release`. A release that is newer but does not contain the running build shows as "not an upgrade" (phase `other`) and `fetch` refuses it. The page and the side screen's Firmware card say "Upgrade" with from/to.
- To replicate: generate your own usign key pair (`usign -G`), put the secret half in an Actions secret, bake the public half into `files/etc/travel/`. A lost key means a new pair and one manual flash.

## 11. Two firmware slots with automatic fallback (PR 8)

🔧 in implementation, 📦 in design. [PR 8](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/pull/8), full write-up in [`travel/SLOTS.md`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/travel/SLOTS.md).

- **Finding**: GL's stock firmware was single-slot as well. U-Boot 2016.01 has no bootcount or altbootcmd, but it does have a hush shell, `ubi read`, `bootm` and `saveenv`.
- **Layout**: both slots live inside the one UBI partition. Slot A = volumes 0/1/2 (kernel, squashfs, overlay), slot B = 3/4/5. The image ships `kernel` (A's device tree) and `kernel-b` (device tree with root on volume 4, [`ipq5332-gl-be3600-slotb.dts`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/dts/ipq5332-gl-be3600-slotb.dts)).
- **Try once, then commit**: sysupgrade writes the slot that isn't running and sets `slot_try=1`. `bootcmd=run slot_boot; bootipq` boots the new slot once. [`/etc/init.d/fwslot`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/ipq53xx/base-files/etc/init.d/fwslot) health-checks it (ubus, LAN, dropbear, uhttpd, rpcd, radios, plus hooks in `/etc/fwslot.d/`) and commits with one atomic `ubirename`. A failed check, panic or watchdog reset falls back to the old slot by itself.
- **Code**: [`gl-be3600-slot.sh`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/ipq53xx/base-files/lib/upgrade/gl-be3600-slot.sh), CLI [`fwslot`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/ipq53xx/base-files/usr/sbin/fwslot) (`status | probe | commit | try | cancel`), preinit overlay rename [`79_gl_be3600_slot`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/target/linux/qualcommbe/ipq53xx/base-files/lib/preinit/79_gl_be3600_slot), env access in [`uboot-envtools`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/claude/project-thread-0wsg6e/package/boot/uboot-tools/uboot-envtools/files/qualcommbe_ipq53xx).
- **Writes only** the rootfs partition and the U-Boot environment block. Never U-Boot, the partition table or ART.
- **Proven on the unit**: A→B and B→A trial and commit, and automatic fallback after a failed health check. A power pull during a trial was not tested.

---

## 12. Kill switch, private DNS, failover, guest Wi-Fi, SQM, address cloning

Added after a comparison with GL.iNet's 4.8/4.9 firmware, the UniFi Travel
Router and travel-router guides (2026-12-09). All 📦. None of it is tested on
hardware yet.

| What | Why | Code |
|---|---|---|
| **Kill switch** (default on). While the home tunnel is on, an nftables table `inet travel` rejects anything from the LAN that would leave other than through `tailscale0`. It is in place from boot (init `travel-net`, START=19), before Tailscale is up. The one exception is a pending hotel sign-in page. With it on, "no internet" no longer makes the guard go direct. | Before this, a stopped `tailscaled` or the guard's "home unreachable, go direct" fallback sent devices out the hotel's network without saying so. | [`travel-net`](../files/usr/libexec/travel-net), [`home-tunnel`](../files/usr/bin/home-tunnel) `portal_guard`, `uci travel.tunnel.killswitch` |
| **Per-device tunnel bypass.** Devices listed by hardware address get a firewall mark; ip rule 5200 (ahead of Tailscale's 5210-5270) routes them by the main table, so they go out the local uplink. The kill switch lets marked traffic through. | A work laptop with its own VPN shouldn't be double-tunnelled. Such devices don't reach home addresses. | `travel-net`, `uci travel.tunnel.bypass`, Travel page Clients tab |
| **Encrypted DNS** (default on): `https-dns-proxy` to Cloudflare and Quad9 on 127.0.0.1:5053/5054. `home-tunnel`'s `dns_apply` picks one of three modes: `home` (tunnel carries DNS), `doh`, or `uplink` (only while a sign-in page is pending, before NTP has set the clock, or for 30 minutes on a network where a test lookup through DoH fails). dnsmasq reloads only when the mode changes. The package is told not to touch dnsmasq, run heartbeats or answer canary domains. | With the tunnel off, the hotel saw and could rewrite every lookup. | `home-tunnel`, https-dns-proxy block in [`99-travelandchill`](../files/etc/uci-defaults/99-travelandchill), `uci travel.dns.encrypted` |
| **All DNS answered by the router**: port 53 from the LAN and guest network is redirected to dnsmasq. | Devices with their own DNS server set skipped the ad blocker, and leaked lookups in plain text. | `firewall.travel_dns_*` in uci-defaults |
| **Sign-in pages on any uplink.** `slate-panel-portal` now checks the uplink that carries the default route (cable and phone too, not only hotel Wi-Fi). When names don't resolve, it asks 1.1.1.1 directly: a redirect means a portal, an answer means our DNS is down. Silence while DNS goes through the tunnel counts as "offline", so it can't lift the kill switch. | Hotel rooms with a wired port have portals too, and the old "no DNS = portal" rule would have opened the kill switch exactly when the tunnel failed. | [`slate-panel-portal`](../package/utils/slate-panel/files/slate-panel-portal), [`90-slate-portal`](../files/etc/hotplug.d/iface/90-slate-portal) |
| **Uplink failover by health**, not only metric. With two or more uplinks connected, `travel-uplinks` (cron, every minute, and on uplink changes) probes each through its own device. Two failures mark it bad, two passes mark it good again. When the preferred one is bad and another is good, a metric-1 default route (protocol 211) points at the good one. | A dead hotel cable or a phone with no signal used to keep the default route. | [`travel-uplinks`](../files/usr/libexec/travel-uplinks) |
| **iPhone tethering.** A hotplug script points the `tether` uplink at whatever USB network device a phone creates (ipheth for iPhone is `ethN`, Android is usually `usb0`). | `tether` was hard-wired to `usb0`. | [`30-travel-tether`](../files/etc/hotplug.d/net/30-travel-tether) |
| **Phone data awareness.** The daily block-list refresh skips a USB-tethered phone (`travel-lists now` still forces it). The page shows the data used since the phone was plugged in. | Don't spend phone data in the background. | [`travel-lists`](../files/usr/libexec/travel-lists), rpcd `status.tether` |
| **SQM (cake), measured per network.** "Measure" speed-tests the uplink in use (about 35 MB via speed.cloudflare.com, bound to the uplink device, shaping off while testing), stores 85 % per network (Wi-Fi name, phone, or cable gateway) in `/etc/travel-sqm.rates`, and shapes that device. On every uplink change, the queue moves to the new uplink, or turns off if it hasn't been measured. | Video calls over busy hotel and phone links. cake needs a rate, and every network differs. | [`travel-sqm`](../files/usr/libexec/travel-sqm), `uci travel.sqm.enabled` |
| **Guest Wi-Fi**: `br-guest`, 192.168.112.0/24, zone `guest` (DHCP and DNS to the router, forward to wan only), one isolated access point per radio (`guest_radioN`), created when first switched on. ip rule 5200 keeps guests off the tunnel. | TV sticks and other people's devices: internet only, no tunnel, no LAN, no tailnet. | uci-defaults, rpcd `guest_set`; `wifi_set` and the radio list now skip guest access points |
| **Address cloning made usable.** The join dialog's address choice is always shown: private for this network (default), copy a connected device, or type one, with where to find a phone's per-network address on iPhone, Android, macOS and Windows. Saved networks show the address they see, and "Address" changes it without re-entering the password (rejoins at once if connected). | Hotels that cap devices per room or tie a paid sign-in to one device. Phones use a different private address per network, so a plain "clone this device" button would copy the wrong one. | `slate-panel-uplink mac` / `saved`, rpcd `uplink_mac`, Travel page |

New rpcd methods: `uplink_mac killswitch_set bypass_set dns_set guest_set sqm_set sqm_measure`; `status` gained `saved[]` objects, `repeater_mac`, `tether`, `health`, `killswitch`, `ks_blocking`, `dns`, `guest`, `sqm`. New packages: `https-dns-proxy`, `sqm-scripts`.

## 13. Porting to another GL.iNet device

### Step 0: does your model have official OpenWrt?

Check the [OpenWrt Table of Hardware](https://openwrt.org/toh/start). Several
GL.iNet models are officially supported. If yours is, **don't fork a port.** Use
an official stable release and its ImageBuilder:

- Feed `travel/travel.config`'s package list to ImageBuilder's `PACKAGES=` and this repo's `files/` to `FILES=`. That replaces sections 1 and 9's kernel and sync work entirely.
- Security fixes then come from official point releases. The weekly-sync machinery isn't needed; a scheduled ImageBuilder rebuild against the latest point release does the job.
- The fast-path CI (section 9) becomes the *only* path: every build is an ImageBuilder repack.

### If your model is another IPQ5332 GL.iNet (GL-BE6500, GL-BE9300 Flint 3)

This same tree already has `Device/glinet_gl-be6500` and `Device/glinet_gl-be9300`
in [`ipq53xx.mk`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/target/linux/qualcommbe/image/ipq53xx.mk).
Change `CONFIG_TARGET_qualcommbe_ipq53xx_DEVICE_…` in the build config (see
[`configs/be3600-extra.config`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/blob/gl-be3600/configs/be3600-extra.config)
and the "Configure" step of `travel-build.yml`), drop `slate-panel`, and keep
the rest. The pinned Wi-Fi list and kernel reconciliation apply as-is.

### What carries over unchanged (📦)

- `files/` overlay: uci-defaults, `travel-firstboot`, `home-tunnel`, `travel-lists`, `travel-lists-boot`, sysctl hardening, keep.d, rpcd plugin and ACLs, start page, Travel page.
- `travel/travel.config` package list.
- banIP / adblock / allow-list setup.
- CI workflows (change the device line, the artifact file names, and the release asset glob).
- Self-update (new key pair, your repo name in `/etc/travel-release`).

### What needs adapting

1. **The shell helpers live in the screen package.** `slate-panel-status`, `slate-panel-uplink` and `slate-panel-portal` (in [`package/utils/slate-panel/files/`](https://github.com/JamesAtIntegratnIO/openwrt-gl-be3600/tree/gl-be3600/package/utils/slate-panel/files)) are used by the Travel page and `home-tunnel`. On a device with no screen, copy them into `files/usr/libexec/` instead of building the package. The Wi-Fi QR on the page comes from `slate-panel -q`; without the binary, generate the QR in the browser (a small JS QR library) or with `qrencode`.
2. **Screen settings on the page** (brightness, timeout, PIN) read `uci slate-panel.*`. Hide that card when the package isn't there.
3. **Radio names.** `travel-firstboot` names AP sections `default_radioN` and sets every radio to the same SSID. Check `uci show wireless` on your device after `wifi config`.
4. **Radar/DFS and 5 GHz scan workarounds** in `slate-panel-uplink` exist for ath12k on this board. On MediaTek (most other GL travel routers) the AP can usually do CAC and scan from the AP interface; the preference order still does no harm, but test it.
5. **Country code** is set in firstboot and in the port's `96-gl-be3600-country`. Set your own.
6. **LAN subnet** 192.168.111.0/24 is set in uci-defaults and in uhttpd's listen addresses. Pick one that won't collide with your home or common hotel ranges.
7. **`home-tunnel` settings** (exit node, home DNS, home routes) go in `/etc/home-tunnel.conf`; `travel-firstboot` asks for them, and empty values fall back to what the tailnet offers.
8. **Hostname and SSID** are set in uci-defaults and `travel-firstboot`. Rename both.
9. **Two firmware slots** depend on this board's U-Boot, flash layout and FIT config names. Many GL models (MediaTek ones especially) already ship dual boot or a recovery page with their own semantics. Read your device's U-Boot env (`fw_printenv`) and partition table before copying any of it. The design (try once, health check, atomic commit, read-only boot partitions) transfers; the script doesn't.
10. **Read-only boot partitions.** Check `/sys/class/mtd/mtd*/flags` on your device. If U-Boot, ART or the partition table show writable, fix that before anything else.

### Before you flash anything

- Dump every MTD partition to a PC (`cat /proc/mtd`, then `dd` each `/dev/mtdN`), ART first.
- Learn your model's U-Boot recovery (on most GL models: hold reset while powering on, PC on 192.168.1.2, browse to 192.168.1.1).
- Set secrets only through `travel-firstboot`, never in `files/`.
- A green CI build is not a tested image.
