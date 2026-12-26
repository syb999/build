#!/bin/sh
# ZTE W600E5G: install the running USB/TF Armbian rootfs and a prepared
# Android boot image into eMMC.  Runs on the USB/TF system (root required).
#
# ONLY touches /dev/mmcblk0p20 (userdata) and /dev/mmcblk0p11 (boot_a).
# Vendor U-Boot/trust/vbmeta/boot_b/GPT and p19 super are never modified.
#
# Usage:
#   sudo /path/to/emmc_install.sh /root/recovery/boot_a_armbian.img
#
# Prerequisites:
#   - booted from the validated USB/TF system, root filesystem NOT on eMMC
#   - /etc/fstab has no /boot line (remove the TF/USB bootfs entry first)
#   - boot_a_armbian.img is a 160MiB padded Android boot v2 image built with
#     root=/dev/mmcblk0p20 and a RAW gzip initrd (not the uInitrd wrapper)
#   - current boot_a is backed up to /root/recovery/bk_boot_a_prev.img
set -u

BOOTIMG="${1:-/root/recovery/boot_a_armbian.img}"
SRC=$(findmnt -no SOURCE /)
DST=/dev/disk/by-partlabel/userdata
BOOT=/dev/disk/by-partlabel/boot_a
BK=/root/recovery/bk_boot_a_prev.img
LOG=/run/emmc_install.log
mkdir -p /run /root/recovery

{
	echo "=== start $(date -u) ==="
	fail() {
		echo "FAIL: $*"
		echo "FAIL: $*" > /run/emmc_install.failed
		exit 1
	}

	case "$SRC" in
		/dev/mmcblk*) fail "root is on eMMC ($SRC); boot from USB/TF first" ;;
		/dev/sd*|/dev/mmcblk*) ;;
		*) fail "unexpected root source: $SRC" ;;
	esac
	[ -b "$SRC" ] || fail "root source is not a block device: $SRC"
	[ "$(readlink -f "$DST")" = "/dev/mmcblk0p20" ] || fail "userdata is not mmcblk0p20"
	[ "$(readlink -f "$BOOT")" = "/dev/mmcblk0p11" ] || fail "boot_a is not mmcblk0p11"
	if findmnt -rn "$DST" >/dev/null 2>&1; then fail "userdata is mounted"; fi
	if findmnt -rn "$BOOT" >/dev/null 2>&1; then fail "boot_a is mounted"; fi
	if grep -qE '[[:space:]]/boot([[:space:]]|$)' /etc/fstab; then
		fail "/etc/fstab still has a /boot entry; remove it before installing (it points to the USB/TF bootfs)"
	fi
	[ -f "$BOOTIMG" ] || fail "boot image not found: $BOOTIMG"
	[ "$(stat -c%s "$BOOTIMG")" = "167772160" ] || fail "boot image must be padded to 167772160 bytes (160MiB)"
	[ -b "$SRC" ] && [ "$(stat -c%s "$DST")" -ge "$(stat -c%s "$SRC")" ] \
		|| fail "eMMC userdata partition is smaller than the running rootfs"

	echo "root=$SRC -> $DST ; boot image $BOOTIMG -> $BOOT"
	echo "backing up current boot_a -> $BK"
	dd if="$BOOT" of="$BK" bs=4M conv=fsync status=progress || fail "boot_a backup failed"
	BK_SHA=$(sha256sum "$BK" | awk '{print $1}')
	echo "boot_a backup sha256: $BK_SHA"
	dd if="$BOOTIMG" of=/dev/null bs=4M 2>/dev/null || fail "cannot read boot image"

	echo "--- freeze / and copy rootfs ---"
	sync
	# The TF test bootargs/sysctl set hung_task_panic=1 for crash diagnostics.
	# fsfreeze -f / deliberately blocks systemd-journal/other writers for the
	# whole 10-25 min copy, so khungtaskd would panic after 30 s and abort the
	# install. Disable hung/lockup panic detectors only for this frozen window;
	# the system reboots right after a successful install.
	echo 0 > /proc/sys/kernel/hung_task_panic 2>/dev/null || true
	echo 0 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null || true
	echo 0 > /proc/sys/kernel/softlockup_panic 2>/dev/null || true
	echo 0 > /proc/sys/kernel/hardlockup_panic 2>/dev/null || true
	fsfreeze -f / || fail "fsfreeze / failed"
	echo "rootfs frozen; copying $(date -u)"
	dd if="$SRC" of="$DST" bs=4M conv=fsync status=progress || {
		fsfreeze -u / >/dev/null 2>&1 || true
		fail "rootfs block copy failed"
	}
	fsfreeze -u / || fail "fsfreeze -u / failed (rootfs may remain frozen; reboot)"
	sync
	echo "--- rootfs copy complete $(date -u); fsck + resize ---"

	rc=0
	e2fsck -f -y "$DST" || rc=$?
	[ "$rc" -le 1 ] || fail "e2fsck failed rc=$rc"
	resize2fs "$DST" || fail "resize2fs failed"
	rc=0
	e2fsck -f -y "$DST" || rc=$?
	[ "$rc" -le 1 ] || fail "post-resize e2fsck failed rc=$rc"
	echo "after resize: $(dumpe2fs -h "$DST" 2>/dev/null | grep -E 'Block count|Block size' | tr '\n' ' ')"

	echo "--- write boot_a ---"
	dd if="$BOOTIMG" of="$BOOT" bs=4M conv=fsync status=progress || fail "boot_a write failed"
	sync
	ACTUAL=$(sha256sum "$BOOT" | awk '{print $1}')
	WANT=$(sha256sum "$BOOTIMG" | awk '{print $1}')
	echo "boot_a readback sha256: $ACTUAL"
	[ "$ACTUAL" = "$WANT" ] || fail "boot_a readback checksum mismatch"
	echo "boot_a backup kept at $BK ($BK_SHA)"
	echo "OK $(date -u)" > /run/emmc_install.ok
	echo "=== done $(date -u) ==="
} >> "$LOG" 2>&1

cat "$LOG"
