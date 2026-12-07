# GL-BE3600 (Slate 7): two firmware slots inside the one "rootfs" UBI, with a
# try-once boot of a freshly written slot and automatic fallback.
#
# The stock flash layout has ONE firmware partition and GL's U-Boot (2016.01)
# has no bootcount/altbootcmd. Its "bootipq" hard-codes "ubi read <addr>
# kernel". So:
#
#   slot A: kernel = vol id 0, squashfs = id 1 ("rootfs"),   overlay = id 2
#   slot B: kernel = vol id 3, squashfs = id 4 ("rootfs_b"), overlay = id 5
#
# - Volume ids are fixed per slot. Each slot's kernel FIT carries a DTB whose
#   root= names its own squashfs id (the tar ships "kernel" for A, "kernel-b"
#   for B), so a kernel can never mount the other slot's root.
# - The committed slot's kernel volume is NAMED "kernel": plain bootipq (also
#   what a blank/corrupt U-Boot env does) boots it. The other is "kernel_alt".
# - sysupgrade writes the slot that is not running, then sets slot_try=1 in
#   the U-Boot env. bootcmd = "run slot_boot; bootipq": slot_boot clears
#   slot_try, saves, and boots kernel_alt ONCE. Any reset after that is a
#   stock bootipq of the old, untouched slot.
# - A trial boot that passes the health check is committed with one atomic
#   ubirename (kernel <-> kernel_alt).
# - Each slot has its own overlay. fstools mounts the volume named
#   "rootfs_data", so a preinit hook renames the booted slot's overlay to
#   that name on every boot (the other becomes "rootfs_data_alt").
#
# Nothing outside the "rootfs" MTD and the U-Boot env sector is ever written.

SLOT_UBI_MTD="rootfs"
SLOT_DATA_LEBS=1024		# per-slot overlay, ~124 MiB
SLOT_ENV_MTD="0:appsblenv"
SLOT_ENV_CFG="/tmp/gl-be3600-fw_env.config"
SLOT_STATE="/etc/fwslot.last"

# U-Boot side. Address/size are the "rootfs" MTD from the SMEM table; bootipq
# builds the same mtdparts at runtime. Every step is chained with && and the
# caller falls through to bootipq, so a failure here boots the committed slot.
# That includes saveenv: if the cleared flag cannot be stored, no trial (a
# trial whose flag is still set would be retried on every power cycle).
# bootargs are exactly what bootipq passes, so the kernel command line of a
# trial boot is the one the slot gets once it is the default.
SLOT_BOOTCMD='run slot_boot; bootipq'
SLOT_BOOT='if test "${slot_try}" = "probe"; then setenv slot_try; setenv slot_tried probe; saveenv; fi; if test "${slot_try}" = "1"; then setenv slot_try; setenv slot_tried 1; saveenv && echo slot: trying kernel_alt && nand device 0 && setenv mtdids nand0=nand0 && setenv mtdparts mtdparts=nand0:0x1ec00000@0x1200000(fs) && ubi part fs && ubi read ${loadaddr} kernel_alt && setenv bootargs console=ttyMSM0,115200n8 ubi.mtd=rootfs root=mtd:ubi_rootfs rootfstype=squashfs rootwait && bootm ${loadaddr}#config@mi04.1-c2; fi'

slot_ids() {	# slot -> "kernel_id rootfs_id data_id"
	case "$1" in
	a) echo "0 1 2" ;;
	b) echo "3 4 5" ;;
	esac
}

slot_other() {
	case "$1" in
	a) echo b ;;
	b) echo a ;;
	esac
}

slot_rootfs_name() {
	case "$1" in
	a) echo rootfs ;;
	b) echo rootfs_b ;;
	esac
}

# Which slot is running: the last root=/dev/ubiblock0_N on the command line.
slot_current() {
	local arg id
	for arg in $(cat /proc/cmdline); do
		case "$arg" in
		root=/dev/ubiblock0_*) id="${arg#root=/dev/ubiblock0_}" ;;
		esac
	done
	case "$id" in
	1) echo a ;;
	4) echo b ;;
	*) return 1 ;;
	esac
}

slot_ubidev() {
	local d mtd
	mtd="$(find_mtd_index "$SLOT_UBI_MTD")"
	[ -n "$mtd" ] || return 1
	for d in /sys/class/ubi/ubi[0-9]*; do
		[ -e "$d/mtd_num" ] || continue
		[ "$(cat "$d/mtd_num")" = "$mtd" ] && { basename "$d"; return 0; }
	done
	return 1
}

slot_vol_name() { cat "/sys/class/ubi/${1}_${2}/name" 2>/dev/null; }
slot_vol_lebs() { cat "/sys/class/ubi/${1}_${2}/reserved_ebs" 2>/dev/null || echo 0; }

slot_mknod() {	# ubidev [volid]
	local dir="/sys/class/ubi/$1${2:+_$2}"
	local dev="/dev/$1${2:+_$2}"
	[ -e "$dev" ] && return 0
	local devid="$(cat "$dir/dev")"
	mknod "$dev" c "${devid%%:*}" "${devid##*:}"
}

# Make the volume named "rootfs_data" be the running slot's overlay.
# Called from preinit before mount_root, and harmless to call again.
slot_fix_data() {
	local cur ubidev mine theirs name
	cur="$(slot_current)" || return 0
	ubidev="$(slot_ubidev)" || return 0
	set -- $(slot_ids "$cur"); mine="$3"
	set -- $(slot_ids "$(slot_other "$cur")"); theirs="$3"

	name="$(slot_vol_name "$ubidev" "$mine")"
	[ -n "$name" ] || return 0		# no overlay of our own: leave alone
	[ "$name" = "rootfs_data" ] && return 0

	slot_mknod "$ubidev"
	if [ "$(slot_vol_name "$ubidev" "$theirs")" = "rootfs_data" ]; then
		ubirename "/dev/$ubidev" rootfs_data rootfs_data_alt "$name" rootfs_data
	else
		ubirename "/dev/$ubidev" "$name" rootfs_data
	fi
}

slot_env_cfg() {
	local mtd="$(find_mtd_index "$SLOT_ENV_MTD")"
	[ -n "$mtd" ] || return 1
	mkdir -p /var/lock	# fw_setenv's lock file; absent in the sysupgrade ramfs
	# single copy, 0x40000 env in two 128 KiB blocks (CRC verified on a
	# live unit); blank or corrupt env = U-Boot's built-in "bootcmd=bootipq"
	echo "/dev/mtd$mtd 0x0 0x40000 0x20000 2" > "$SLOT_ENV_CFG"
}

slot_env_get() {
	slot_env_cfg || return 1
	fw_printenv -c "$SLOT_ENV_CFG" -n "$1" 2>/dev/null
}

# One env write: install the boot script and set slot_try.
#   1     = boot kernel_alt once on the next boot
#   probe = boot normally, but have U-Boot clear the flag and saveenv, which
#           proves U-Boot runs the script and both sides agree on the env
#   0     = nothing pending
# $2 (optional) sets slot_ok, the "probe passed on this bootloader env" mark.
# $3 (optional) records which slot the trial is for.
slot_env_arm() {
	local want
	slot_env_cfg || return 1
	slot_env_sane || return 1
	case "$1" in
	1|probe) want="$1" ;;
	*) want="" ;;
	esac
	{
		echo "bootcmd $SLOT_BOOTCMD"
		echo "slot_boot $SLOT_BOOT"
		case "$1" in
		1|probe) echo "slot_try $1" ;;
		*) echo "slot_try" ;;
		esac
		echo "slot_tried"
		[ -n "$2" ] && echo "slot_ok $2"
		echo "slot_target${3:+ $3}"
	} | fw_setenv -c "$SLOT_ENV_CFG" -s - || return 1

	# Trust nothing: the write only counts if it reads back as intended.
	[ "$(slot_env_get bootcmd)" = "$SLOT_BOOTCMD" ] &&
	[ "$(slot_env_get slot_boot)" = "$SLOT_BOOT" ] &&
	[ "$(slot_env_get slot_try)" = "$want" ] || {
		echo "slot: U-Boot env did not read back as written"
		return 1
	}
}

# Refuse to touch an environment that is not the one this was designed
# against: GL's stock variables must still have their stock values and
# bootcmd must be stock or ours. Extra variables are fine.
slot_env_sane() {
	local k v
	slot_env_cfg || return 1
	v="$(fw_printenv -c "$SLOT_ENV_CFG" -n bootcmd 2>/dev/null)" || {
		echo "slot: cannot read the U-Boot env (bad CRC?); not writing it"
		return 1
	}
	case "$v" in
	bootipq|"$SLOT_BOOTCMD") ;;
	*) echo "slot: unexpected bootcmd '$v'; not writing the U-Boot env"; return 1 ;;
	esac
	while read -r k v; do
		[ "$(slot_env_get "$k")" = "$v" ] || {
			echo "slot: U-Boot env '$k' is not the stock value; not writing it"
			return 1
		}
	done <<-'EOT'
		bootargs console=ttyMSM0,115200n8
		bootdelay 2
		loadaddr 0x50000000
		baudrate 115200
	EOT
}

# A kernel volume must hold a FIT image before a trial of it is armed.
slot_is_fit() {	# ubidev volid
	slot_mknod "$1" "$2"
	[ "$(hexdump -v -n 4 -e '4/1 "%02x"' "/dev/${1}_$2" 2>/dev/null)" = "d00dfeed" ]
}

# Slot-wise installs are only allowed once the probe has passed: until then
# nothing has shown that this U-Boot runs the script.
slot_probed() {
	[ "$(slot_env_get slot_ok)" = 1 ] &&
	[ "$(slot_env_get bootcmd)" = "$SLOT_BOOTCMD" ] &&
	[ "$(slot_env_get slot_boot)" = "$SLOT_BOOT" ]
}

# running slot's state: single | committed | trial
slot_state() {
	local cur ubidev kname
	cur="$(slot_current)" || { echo single; return; }
	ubidev="$(slot_ubidev)" || { echo single; return; }
	set -- $(slot_ids "$cur")
	kname="$(slot_vol_name "$ubidev" "$1")"
	case "$kname" in
	kernel_alt) echo trial ;;
	kernel)
		set -- $(slot_ids "$(slot_other "$cur")")
		[ "$(slot_vol_name "$ubidev" "$1")" = "kernel_alt" ] && echo committed || echo single
		;;
	*) echo single ;;
	esac
}

# Make the running (trial) slot the one bootipq boots. Atomic.
slot_commit() {
	local ubidev
	[ "$(slot_state)" = trial ] || return 0
	ubidev="$(slot_ubidev)" || return 1
	slot_mknod "$ubidev"
	ubirename "/dev/$ubidev" kernel kernel_alt kernel_alt kernel
}

slot_tar_len() {	# file cmd member
	($2 < "$1" | tar xOf - "$3" | wc -c) 2>/dev/null
}

# 0 if this tar can be installed slot-wise (it ships both kernels)
slot_tar_is_dual() {	# file cmd board_dir
	[ "$(slot_tar_len "$1" "$2" "$3/kernel-b")" -gt 0 ] 2>/dev/null
}

# Refuse before stage2 when the upgrade could not be made safely.
slot_check() {
	local cur ubidev
	cur="$(slot_current)" || return 0	# pre-slot firmware layout
	ubidev="$(slot_ubidev)" || return 0
	if [ "$(slot_state)" = trial ]; then
		echo "This firmware is still on trial (not marked good yet)."
		echo "Run 'fwslot commit' to keep it, or reboot to go back, then upgrade."
		return 1
	fi
	return 0
}

slot_save_config() {	# ubidev volid keep(1=copy,0=move)
	local conf="/tmp/sysupgrade.tgz"
	[ -f "$conf" ] || return 0
	slot_mknod "$1" "$2"
	mkdir -p /tmp/new_root
	mount -t ubifs "/dev/${1}_$2" /tmp/new_root || { rmdir /tmp/new_root; return 1; }
	if [ "$3" = 1 ]; then
		cp "$conf" "/tmp/new_root/$BACKUP_FILE"
	else
		mv "$conf" "/tmp/new_root/$BACKUP_FILE"
	fi
	local rc=$?
	sync
	umount /tmp/new_root || rc=1
	rmdir /tmp/new_root
	return $rc
}

slot_rmvol() {	# ubidev volid
	[ -d "/sys/class/ubi/${1}_$2" ] || return 0
	nand_remove_ubiblock "${1}_$2" || return 1
	ubirmvol "/dev/$1" -n "$2"
}

# Old single-slot install (image without kernel-b, or no slot info): wipe
# every firmware volume so the classic code recreates ids 0/1/2.
slot_upgrade_single() {
	local ubidev id
	ubidev="$(slot_ubidev)"
	[ -n "$ubidev" ] && for id in 0 1 2 3 4 5; do
		slot_rmvol "$ubidev" "$id" || :
	done
	# leave the env alone unless a trial is pending
	[ -n "$(slot_env_get slot_try)" ] && slot_env_arm 0
	nand_do_upgrade "$1"
}

# sysupgrade entry point (stage2, running from RAM).
slot_do_upgrade() {
	local file="$1"
	local cmd="$(identify_if_gzip "$file")cat"
	local cur tgt ubidev board_dir kfile klen rlen leb need avail have id
	local ck cr cd tk tr td

	sync
	nand_verify_if_gzip_file "$file" "$cmd" || nand_do_upgrade_failed
	nand_verify_tar_file "$file" "$cmd" || nand_do_upgrade_failed

	board_dir="$($cmd < "$file" | tar tf - | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"

	cur="$(slot_current)"
	ubidev="$(slot_ubidev)"
	if [ -z "$cur" ] || [ -z "$ubidev" ] || ! slot_tar_is_dual "$file" "$cmd" "$board_dir" ||
	   ! slot_probed; then
		slot_probed || echo "slot: boot script not proven yet (run 'fwslot probe' and reboot)"
		echo "slot: single-slot install"
		slot_upgrade_single "$file"
		return
	fi

	tgt="$(slot_other "$cur")"
	set -- $(slot_ids "$cur"); ck="$1"; cr="$2"; cd="$3"
	set -- $(slot_ids "$tgt"); tk="$1"; tr="$2"; td="$3"
	[ "$tgt" = a ] && kfile=kernel || kfile=kernel-b

	klen="$(slot_tar_len "$file" "$cmd" "$board_dir/$kfile")"
	rlen="$(slot_tar_len "$file" "$cmd" "$board_dir/root")"
	[ "${klen:-0}" -gt 0 ] && [ "${rlen:-0}" -gt 0 ] || {
		echo "slot: image has no $kfile or root"
		nand_do_upgrade_failed
	}

	# Everything below must fit before anything is removed.
	# LEB size: "eraseblock_size" on the UBI device (usable_eb_size only
	# exists per volume). An empty value must not reach the arithmetic:
	# ash aborts the whole shell on a division by zero.
	leb="$(cat /sys/class/ubi/$ubidev/eraseblock_size 2>/dev/null)"
	avail="$(cat /sys/class/ubi/$ubidev/avail_eraseblocks 2>/dev/null)"
	have="$(slot_vol_lebs "$ubidev" "$cd")"
	case "$leb:$avail:$have" in
	*[!0-9:]*|:*|*::*|*:) leb=0 ;;
	esac
	[ "$leb" -gt 0 ] || {
		echo "slot: cannot read the UBI geometry; nothing changed"
		nand_do_upgrade_failed
	}
	need=$(( (klen + leb - 1) / leb + (rlen + leb - 1) / leb + SLOT_DATA_LEBS ))
	for id in $tk $tr $td; do
		avail=$(( avail + $(slot_vol_lebs "$ubidev" "$id") ))
	done
	[ "$have" -gt "$SLOT_DATA_LEBS" ] && avail=$(( avail + have - SLOT_DATA_LEBS ))
	if [ "$need" -gt "$avail" ]; then
		echo "slot: image needs $need blocks, only $avail free; nothing changed"
		nand_do_upgrade_failed
	fi

	slot_mknod "$ubidev"
	echo "slot: running $cur, writing $tgt"

	# First slot-wise upgrade on a single-slot layout: the running slot's
	# overlay fills the flash. Replace it with a slot-sized one holding the
	# config backup, so the old slot still comes up configured as fallback.
	if [ "$have" -gt "$SLOT_DATA_LEBS" ]; then
		echo "slot: shrinking the running slot's overlay to make room"
		slot_rmvol "$ubidev" "$cd" || nand_do_upgrade_failed
		ubimkvol "/dev/$ubidev" -n "$cd" -N rootfs_data -S "$SLOT_DATA_LEBS" || nand_do_upgrade_failed
		slot_save_config "$ubidev" "$cd" 1 || echo "slot: could not save config to the old slot"
	fi

	for id in $tk $tr $td; do
		slot_rmvol "$ubidev" "$id" || nand_do_upgrade_failed
	done

	ubimkvol "/dev/$ubidev" -n "$tk" -N kernel_alt -s "$klen" &&
	ubimkvol "/dev/$ubidev" -n "$tr" -N "$(slot_rootfs_name "$tgt")" -s "$rlen" &&
	ubimkvol "/dev/$ubidev" -n "$td" -N rootfs_data_alt -S "$SLOT_DATA_LEBS" ||
		nand_do_upgrade_failed

	slot_mknod "$ubidev" "$tk"; slot_mknod "$ubidev" "$tr"
	$cmd < "$file" | tar xOf - "$board_dir/root" |
		ubiupdatevol "/dev/${ubidev}_$tr" -s "$rlen" - || nand_do_upgrade_failed
	$cmd < "$file" | tar xOf - "$board_dir/$kfile" |
		ubiupdatevol "/dev/${ubidev}_$tk" -s "$klen" - || nand_do_upgrade_failed

	slot_save_config "$ubidev" "$td" 0 || nand_do_upgrade_failed

	# Arm last: until this write the next boot is the old slot.
	if ! slot_is_fit "$ubidev" "$tk"; then
		echo "slot: what was written to slot $tgt is not a kernel image; staying on $cur"
	elif slot_env_arm 1 "" "$tgt"; then
		echo "slot: $tgt written, will be tried on the next boot"
	else
		echo "slot: $tgt written but the trial could not be armed;"
		echo "slot: staying on $cur. Run 'fwslot try' to boot the new one."
	fi

	sync
	echo "sysupgrade successful"
	umount -a
	reboot -f
}
