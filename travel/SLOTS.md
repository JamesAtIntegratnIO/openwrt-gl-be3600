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
   minutes for: ubus answering, LAN up, dropbear, uhttpd, rpcd, plus any
   executable in `/etc/fwslot.d/` (each must exit 0). When they pass it swaps
   the two kernel names in one atomic `ubirename`: the new slot is the default.
4. If the checks do not pass it reboots. If the kernel panics it reboots
   (panic=3), if it hangs the hardware watchdog resets it (30 s once the
   kernel has started it; before that, pull the power). Every one of those
   resets is a plain `bootipq` of the old slot, with its own overlay.

`fwslot` shows and controls this: `fwslot status`, `fwslot commit` (keep a
trial by hand), `fwslot try` (boot the other slot once), `fwslot cancel`.
`/etc/fwslot.last` records the last outcome.

A second `sysupgrade` is refused while a firmware is on trial, because the
slot it would overwrite is the only known-good one.

## Getting there from the current single-slot install

1. Flash a build with this change the usual way. The firmware doing that
   flash is the old one, so this is one last classic in-place upgrade into
   slot A (ids 0/1/2, exactly where things are now).
2. The next `sysupgrade` runs the new code. It finds the overlay filling the
   flash, replaces it with a slot-sized one holding the config backup, writes
   slot B and arms the trial. From here on every upgrade alternates.

During step 2 the old slot's overlay is rebuilt from the config backup, so
files outside the backup set (`/etc/sysupgrade.conf`, `keep.d`) are gone from
the fallback as well, the same as after any sysupgrade. With `sysupgrade -n`
the fallback slot comes up unconfigured.

`factory.bin` (U-Boot web recovery) rewrites the whole UBI: back to one slot
with factory settings; the U-Boot environment keeps the boot script, which is
inert without `slot_try`.

## Not yet proven on hardware

Nothing here has run on the router. In order of how much rides on it:

1. **The U-Boot script.** `nand device 0`, the load address (`${loadaddr}`,
   0x50000000) and `bootm …#config@mi04.1-c2` are taken from strings in the
   U-Boot binary, not from a console session. Each step is chained with `&&`
   in front of `bootipq`, so a wrong guess boots the old slot; `fwslot
   status` then shows `last=failed`. A kernel that starts and hangs before
   the watchdog driver loads needs a power cycle, after which the old slot
   boots because `slot_try` was already cleared.
2. `saveenv` from U-Boot and `fw_setenv` from Linux agreeing on the
   environment format (the size and CRC were verified read-only).
3. Slot B's kernel finding its root through `ubi.block=0,4`.
4. The preinit overlay rename, and config restore into a slot overlay.

Worst case for all of these is the state before the change: U-Boot web
recovery with `factory.bin` over a cable. Back up `0:APPSBLENV` first
(`scripts/gl-be3600/backup-mtd.sh` already covers it).

## Undo

`fwslot cancel`, then from Linux
`fw_setenv -c /tmp/gl-be3600-fw_env.config bootcmd bootipq` returns the
environment to stock behaviour. Flashing an image without `kernel-b` wipes
both slots and installs single-slot.
