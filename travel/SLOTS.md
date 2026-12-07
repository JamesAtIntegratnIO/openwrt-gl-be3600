# Two firmware slots with automatic fallback (GL-BE3600)

## What the hardware gives us

Checked on the unit and on the stock partition backup (2026-12-07):

- The flash partition table (MIBIB) has **one** firmware partition, `rootfs`
  (492 MiB UBI). There is no `rootfs_1`. GL's stock firmware was single-slot
  too; `0:BOOTCONFIG` exists but every entry points at slot 0.
- U-Boot is GL's 2016.01 build. `bootcmd=bootipq`, which hard-codes
  `ubi read <addr> kernel`. No `bootcount`, `bootlimit` or `altbootcmd`.
  It does have a hush shell, `ubi part/read`, `bootm` and `saveenv`.
- The U-Boot environment is one copy (0x40000 at `0:APPSBLENV`). The default
  environment compiled into U-Boot is identical to what is on flash, so a
  blank or corrupt environment still boots `bootipq`.

So there is nothing to restore. The slots are built inside the one UBI, and
nothing outside the `rootfs` partition and the environment block is written:
not U-Boot, not the partition table, not `0:ART`.

## Layout

| | kernel (FIT) | squashfs | overlay |
|---|---|---|---|
| slot A | volume id 0 | id 1, `rootfs` | id 2 |
| slot B | volume id 3 | id 4, `rootfs_b` | id 5 |

- Ids are fixed per slot. Each slot's kernel carries a device tree whose
  `root=` names its own squashfs (`sysupgrade.bin` ships `kernel` for A and
  `kernel-b` for B), so a kernel never mounts the other slot's root.
- The default slot's kernel volume is **named** `kernel`; the other one is
  `kernel_alt`. Plain `bootipq` therefore always boots the default slot.
- Each slot has its own overlay (124 MiB). A preinit hook renames the running
  slot's overlay to `rootfs_data` before it is mounted.

## Upgrade flow

1. `sysupgrade image.bin` writes the slot that is **not** running, puts the
   config backup into that slot's fresh overlay, and sets `slot_try=1` in the
   U-Boot environment. The running slot is not touched.
2. U-Boot: `bootcmd=run slot_boot; bootipq`. `slot_boot` sees `slot_try=1`,
   clears it, saves, and boots `kernel_alt` once.
3. The new firmware comes up on trial. `/etc/init.d/fwslot` waits up to 5
   minutes for: ubus answering, LAN up, dropbear, uhttpd, rpcd, every radio
   that is not switched off, plus any executable in `/etc/fwslot.d/` (each must exit 0). When they pass it swaps
   the two kernel names in one atomic `ubirename`: the new slot is the default.
4. If the checks do not pass it reboots. If the kernel panics it reboots
   (panic=3), if it hangs the hardware watchdog resets it (30 s once the
   kernel has started it; before that, pull the power). Every one of those
   resets is a plain `bootipq` of the old slot, with its own overlay.

`fwslot` shows and controls this: `fwslot status`, `fwslot probe`, `fwslot commit` (keep a
trial by hand), `fwslot try` (boot the other slot once), `fwslot cancel`.
`/etc/fwslot.last` records the last outcome.

A second `sysupgrade` is refused while a firmware is on trial, because the
slot it would overwrite is the only known-good one.

## How this compares with devices that already do it

| Device (where) | Slots | Who picks the slot | How a bad image is caught |
|---|---|---|---|
| GL-AR300M / AR750S NAND (`ath79/nand`, `glinet.sh`) | NAND firmware + NOR firmware | GL's U-Boot, `bootcount` in the env | U-Boot counts boots and goes to NOR after 3; OpenWrt runs `fw_setenv bootcount 0` at the end of every good boot |
| Linksys MX4200/MX4300/MX5300 (`qualcommax`) | two kernel + two UBI partitions | U-Boot env script on `boot_part`, `auto_recovery=yes` | U-Boot counts boots in `s_env`, flips after 3; OpenWrt resets the counter at init 99 |
| Realtek RTL9607C boards (`realtek`, `upgrade_dualboot_rtl9607c.sh`) | `ubi_k0/r0`, `ubi_k1/r1` | env `sw_tryactive` (try once), `sw_commit` | bootloader clears the try flag before booting; the image commits itself after a good boot |
| TP-Link, Xiaomi, Edgecore, Netgear on IPQ (`qualcommax`) | `rootfs` + `rootfs_1` partitions | env flag (`tp_boot_idx`, `flag_boot_rootfs`, `active`) | sysupgrade writes the other partition and flips the flag; some add `bootcount`/`upgrade_available` |
| Asus (stock) | `linux` + `linux2` volumes in **one** UBI | vendor U-Boot | checksum, falls back to the second volume |
| Mender / SWUpdate (Yocto) | A/B, may be UBI volumes | U-Boot `bootlimit=1` + `altbootcmd`; SWUpdate `ubiswap` renames volumes atomically | one attempt, userspace confirms |

What this port shares with all of them: the running slot is never written,
the switch is armed last, a failed attempt lands on the old slot without any
help from Linux, and Linux marks the new one good. The try-once flag is the
Realtek/Mender shape, the atomic rename is SWUpdate's, slots inside one UBI
is what Asus ships.

Closest relatives are the open `qualcommbe` pull requests upstream, which
face the same stock U-Boot (`bootcmd=bootipq`, not replaceable): Ubiquiti UCG
Fiber (openwrt/openwrt#26119, slots chosen purely through the env, trial boot,
self-confirm) and Alta Labs Route10 (#25322, `bootcmd` rewritten with
`fw_setenv` to a hand-made read + `bootm 0x50000000`). Three habits are
copied from the UCG tooling: every env write is read back and must match,
the env is only written while GL's stock variables still hold their stock
values, and a trial is only armed when the slot's kernel volume starts with
the FIT magic.

What is different, and therefore the part to distrust: on every device above
the fallback logic is compiled into the vendor's U-Boot or shipped in the
vendor's environment. GL's U-Boot for this board has none, so here it is a
script this fork puts into the environment. That is why there is a probe
step (below) and why slot installs stay off until it has passed.

Compared with the GL NAND/NOR scheme this writes the environment only on an
upgrade, not on every boot. The price: there is no counter watching a slot
after it was committed. If a committed slot later stops booting (flash
damage), recovery is the cable.

## What can and cannot break

Cannot be reached by this code: `0:SBL1`, `0:MIBIB`, `0:BOOTCONFIG`,
`0:QSEE`, `0:DEVCFG`, `0:TME`, `0:CDT`, `0:APPSBL`, `0:ETHPHYFW`,
`0:TRAINING`, `0:ART`, `0:LICENSE`. Until this change Linux exposed all of
them as writable (checked on the unit: the `read-only` on `0:art` in the
device tree was ignored by the SMEM partition parser). Kernel patch 2996
makes the parser honour it and the device tree now marks all twelve
read-only, so a stray `mtd write` from any tool is refused by the kernel.
Check after flashing: `cat /sys/class/mtd/mtd8/flags` must print `0x0`.

Written: the `rootfs` UBI (as every sysupgrade does) and `0:APPSBLENV`.
A damaged environment fails its CRC and U-Boot uses its compiled-in default,
which is `bootcmd=bootipq` (strings in the U-Boot binary; the default block
is identical to what is on flash).

Recovery of last resort is unchanged: hold reset at power-on, follow the
prompt on the screen, browse to 192.168.1.1 from 192.168.1.2, upload
`factory.bin`. In GL's U-Boot the button check sits in board code next to
`httpd 192.168.1.1`, not in an environment variable, so a changed `bootcmd`
should not affect it. "Should": that ordering is read from the binary, and
the probe step is where it gets confirmed before anything depends on it.

Soft failures that would need that recovery:

- The UBI itself becoming unreadable. Both slots live in it. Same exposure
  as the single-slot layout today.
- A newly committed slot that boots through the trial path but not through
  `bootipq`. The trial passes exactly the command line `bootipq` passes and
  loads the same FIT configuration, so the two paths differ only inside
  U-Boot, where `bootipq` already boots this FIT format every day. The first
  run below still checks it with the same image in both slots.
- Power loss while the very first slot-wise upgrade is rebuilding the old
  slot's overlay: the old slot then boots with factory settings.

## Getting there, in steps that each prove the next

0. Build with this change, flash it the usual way. The firmware doing the
   flash is the old one: one last classic in-place upgrade, into slot A.
   Check `cat /sys/class/mtd/mtd8/flags` is `0x0`.
1. **Probe.** `fwslot probe`, reboot. This only writes the environment. The
   boot itself is the normal `bootipq`; U-Boot merely has to see the flag,
   clear it and `saveenv`. `fwslot status` must then show `probed=1`. That
   proves: `fw_setenv` writes what U-Boot reads, U-Boot runs the script,
   `saveenv` works and Linux reads the result. If it shows `probed=0` the
   script is not running; nothing else has changed and slot installs stay
   off (sysupgrade keeps doing classic in-place installs).
   Before moving on, enter U-Boot web recovery once (do not upload) to see
   that the reset button still gets there with the new `bootcmd`.
2. `sysupgrade` the **same** image again. Now it shrinks the overlay, writes
   slot B and arms the trial. Expect `booted=b state=committed` a few minutes
   later. If the U-Boot trial line is wrong you get `booted=a last=failed`.
3. Reboot: slot B through stock `bootipq`.
4. `fwslot try`, reboot: slot A through the trial path, commits, reboot again.
5. Arm another `fwslot try`, reboot and pull the power during boot: it must
   come back on the committed slot.

With the same image in both slots no step can leave you on a worse firmware.

During step 2 the old slot's overlay is rebuilt from the config backup, so
files outside the backup set are gone from the fallback as well, the same as
after any sysupgrade. With `sysupgrade -n` the fallback comes up unconfigured.

`factory.bin` (U-Boot web recovery) rewrites the whole UBI: back to one slot
with factory settings. The boot script stays in the environment and is inert
without `slot_try`.

## Proven on hardware (2026-12-07, build r0-6ceb170, same image in both slots)

| Step | Result |
|---|---|
| Classic flash of the first slot-aware build | Back in 96 s, settings kept. All twelve boot-chain/factory partitions report flags `0x0`; `0:appsblenv`, `cfg`, `log`, `rootfs` stay `0x400`. Calibration and MACs load with `0:art` read-only |
| `fwslot probe` + reboot | `probed=1`. U-Boot ran `slot_boot`, cleared the flag and `saveenv`'d an environment Linux reads with a good CRC. Normal boot unchanged |
| sysupgrade, same image | Overlay shrunk to 1024 LEBs, slot B written, trial armed. U-Boot booted `kernel_alt` (`nand device 0`, `ubi read`, `bootm …#config@mi04.1-c2` all work). Health check passed, slot B committed |
| Plain reboot | Slot B through stock `bootipq`, same command line as on trial |
| `fwslot try` + reboot, then plain reboot | Slot A through the trial path, committed, then through `bootipq` |
| Trial with a failing `/etc/fwslot.d` hook | 300 s of failed checks, reboot, back on slot A by itself; no volume renamed, flags cleared, `last=failed` |

| Upgrade to a different build (r0-6ceb170 to r0-10c0f5e), A to B, then B to A | Each slot written, tried and committed by the normal path, about 100 s each; second run used the image's own upgrade code with no hand patch |

U-Boot, MIBIB, BOOTCONFIG and ART still hash equal to the stock backup.

## In the web UI

LuCI: System > Firmware slots. Travel page: System tab, Firmware card. Both
show the running slot and version, the other slot and its version (read from
its squashfs), the state, the last result, and offer "try the other slot",
"keep this firmware" during a trial and "cancel the trial". Backend: ubus
`travel slot_status` and `travel slot_action` (try, commit, cancel).

Known small things: the first status call after a boot can show an empty
version for the other slot (the next call fills it in); the router has no
clock battery, so "last result" times taken before NTP syncs read early; a
unit upgraded with settings kept has no `/etc/fw_env.config` (plain
`fw_printenv` fails, `fwslot` uses its own config file).

Found on the way:

- The first attempt at the slot-wise upgrade aborted after 2 s without
  writing: the size check read `usable_eb_size` from the UBI device (it only
  exists per volume) and divided by zero. Fixed; the geometry is validated
  before the arithmetic. It failed before the first write, into the old slot.
- The old firmware's sysupgrade leaves a 2-LEB `provisioning` volume (id 127).
  The slot code ignores it.
- U-Boot's first `saveenv` also stores its runtime variables (`machid`,
  `fdt_high`, `ethaddr`, `stdin/stdout/stderr`, …). They are what U-Boot sets
  on every boot anyway; `slot_env_sane` only insists on GL's stock values for
  `bootargs`, `bootdelay`, `loadaddr`, `baudrate` and on `bootcmd`.
- A trial boot is back on ssh in about 70 to 100 s; a failed one takes about
  7.5 min in total before the old slot is up again.

Not exercised: pulling the power during a trial boot (same code path as the
failed-health reboot: the flag is already cleared), a kernel that hangs before
the watchdog starts, and the reset-button recovery page with the new
`bootcmd` in place.

## Undo

`fwslot cancel`, then
`fw_setenv -c /tmp/gl-be3600-fw_env.config bootcmd bootipq` returns the
environment to stock behaviour. Flashing an image without `kernel-b` wipes
both slots and installs single-slot.
