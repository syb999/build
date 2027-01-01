#!/bin/sh
# Injected by zte-w600e5g-flasher; runs ONLY on the prepared USB/TF card.
FLAG=/root/recovery/zte_agent_active
BOOTIMG=/root/recovery/boot_a_armbian.img
LOG=/run/zte_agent.log
DST=/dev/mmcblk0p20
BOOT=/dev/mmcblk0p11
LOGO=/root/recovery/logo_custom.bmp
LOGODEV=/dev/mmcblk0p17
BKLOGO=/root/recovery/bk_logo_prev.img
say() { printf '%s\n' "$*"; printf '%s\n' "$*" >> "$LOG" 2>/dev/null; }
SRC=$(findmnt -no SOURCE / 2>/dev/null)
if [ "$SRC" != "/dev/sda2" ]; then
    say "ZTE_AGENT_SKIP root=$SRC"
    rm -f "$FLAG"
    exit 0
fi
[ -f "$FLAG" ] || { say "ZTE_AGENT_SKIP no-flag"; exit 0; }
# Windows-prepared cards cannot inject boot_a into ext4 offline; build it on
# the card from the FAT boot partition files (byte-identical to host builder).
if [ ! -f "$BOOTIMG" ] && [ -f /usr/local/bin/zte-mkbootimg.py ]; then
    if [ ! -f /boot/Image ] && [ -b /dev/sda1 ]; then
        mkdir -p /boot
        mount -o ro /dev/sda1 /boot 2>/dev/null || true
    fi
    # Custom logo is stored in a raw reserved area at (disk end - 256 MiB),
    # not in the FAT bootfs (Windows never modifies the image's FAT at all).
    # Config header: disk_end - 524288 sectors; logo at logo_lba/logo_size.
    DISK=$(lsblk -no PKNAME "$SRC" 2>/dev/null | head -1)
    [ -n "$DISK" ] && DISK="/dev/$DISK" || DISK="${SRC%[0-9]*}"
    RAW_SECT=$(blockdev --getsz "$DISK" 2>/dev/null)
    if [ -n "$RAW_SECT" ] && [ "$RAW_SECT" -gt 524288 ]; then
        CFG_SECT=$((RAW_SECT - 524288))
        dd if="$DISK" bs=512 skip=$CFG_SECT count=1 2>/dev/null | tr -d '\000' > /tmp/zte_raw.cfg
        if grep -q '^ZTEW6CFG1' /tmp/zte_raw.cfg 2>/dev/null; then
            LOGO_LBA=$(sed -n 's/^logo_lba=//p' /tmp/zte_raw.cfg | head -1)
            LOGO_SIZE=$(sed -n 's/^logo_size=//p' /tmp/zte_raw.cfg | head -1)
            if [ -n "$LOGO_LBA" ] && [ "${LOGO_SIZE:-0}" -gt 0 ]; then
                dd if="$DISK" of="$LOGO" bs=512 skip="$LOGO_LBA" \
                   count=$(( (LOGO_SIZE + 511) / 512 )) 2>/dev/null
                truncate -s "$LOGO_SIZE" "$LOGO" 2>/dev/null || true
                chmod 600 "$LOGO" 2>/dev/null
            fi
        fi
    fi
    if [ -f /boot/Image ]; then
        say "ZTE_AGENT_BUILD_BOOTIMG start"
        mkdir -p /root/recovery
        if python3 /usr/local/bin/zte-mkbootimg.py /boot "$BOOTIMG" "$LOGO" >> "$LOG" 2>&1; then
            say "ZTE_AGENT_BUILD_BOOTIMG ok size=$(stat -c%s "$BOOTIMG" 2>/dev/null)"
        else
            say "ZTE_AGENT_BUILD_BOOTIMG fail"
            exit 1
        fi
    fi
fi
[ -f "$BOOTIMG" ] || { say "ZTE_AGENT_ERROR missing-bootimg"; exit 1; }
precheck() {
    case "$SRC" in
      /dev/mmcblk*) echo "root-on-emmc"; return 1;;
      /dev/sd*) ;;
      *) echo "root-not-usb:$SRC"; return 1;;
    esac
    [ -f "$FLAG" ] || { echo "no-agent-flag"; return 1; }
    [ -f "$BOOTIMG" ] || { echo "missing-bootimg"; return 1; }
    [ "$(stat -c%s "$BOOTIMG" 2>/dev/null)" = "167772160" ] || { echo "bad-bootimg-size"; return 1; }
    [ -b "$DST" ] || { echo "missing-$DST"; return 1; }
    [ -b "$BOOT" ] || { echo "missing-$BOOT"; return 1; }
    [ "$(cat /sys/class/block/mmcblk0p20/partition 2>/dev/null)" = "20" ] || { echo "unexpected-p20"; return 1; }
    [ "$(cat /sys/class/block/mmcblk0p11/partition 2>/dev/null)" = "11" ] || { echo "unexpected-p11"; return 1; }
    findmnt -rn "$DST" >/dev/null 2>&1 && { echo "$DST-mounted"; return 1; }
    findmnt -rn "$BOOT" >/dev/null 2>&1 && { echo "$BOOT-mounted"; return 1; }
    SRC_SZ=$(blockdev --getsize64 "$SRC" 2>/dev/null)
    DST_SZ=$(blockdev --getsize64 "$DST" 2>/dev/null)
    P11_SZ=$(blockdev --getsize64 "$BOOT" 2>/dev/null)
    [ -n "$SRC_SZ" ] && [ -n "$DST_SZ" ] && [ -n "$P11_SZ" ] || { echo "blockdev-failed"; return 1; }
    [ "$P11_SZ" -ge 167772160 ] || { echo "boot-a-partition-too-small"; return 1; }
    if [ "$MERGE" != 1 ]; then [ "$DST_SZ" -ge "$SRC_SZ" ] || { echo "p20-smaller-than-rootfs"; return 1; }; fi
    FREE_KB=$(df -Pk / 2>/dev/null | awk 'NR==2{print $4}')
    [ -n "$FREE_KB" ] || { echo "not-enough-free-space-for-backup"; return 1; }
    [ "$FREE_KB" -ge 307200 ] || { echo "not-enough-free-space-for-backup"; return 1; }
    if [ -f "$LOGO" ]; then
        [ -b "$LOGODEV" ] || { echo "missing-$LOGODEV"; return 1; }
        [ "$(cat /sys/class/block/mmcblk0p17/partition 2>/dev/null)" = "17" ] || { echo "unexpected-p17"; return 1; }
        findmnt -rn "$LOGODEV" >/dev/null 2>&1 && { echo "$LOGODEV-mounted"; return 1; }
        LOGO_SZ=$(stat -c%s "$LOGO" 2>/dev/null)
        [ -n "$LOGO_SZ" ] && [ "$LOGO_SZ" -gt 54 ] && [ "$LOGO_SZ" -le 8388608 ] || { echo "bad-logo-size"; return 1; }
        LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))
        P17_SZ=$(blockdev --getsize64 "$LOGODEV" 2>/dev/null)
        [ -n "$P17_SZ" ] && [ "$P17_SZ" -ge $((LOGO_SECS * 1024)) ] || { echo "logo-partition-too-small"; return 1; }
        [ "$FREE_KB" -ge 339968 ] || { echo "not-enough-free-space-for-logo-backup"; return 1; }
    fi
    for c in dd sha256sum e2fsck resize2fs fsfreeze findmnt blockdev stat df head; do command -v "$c" >/dev/null 2>&1 || { echo "missing-tool-$c"; return 1; }; done
    echo "OK root=$SRC bootimg=167772160 p11=$P11_SZ p20=$DST_SZ rootfs=$SRC_SZ free_kb=$FREE_KB logo=$([ -f "$LOGO" ] && echo yes || echo no)"
    return 0
}
say "ZTE_AGENT_READY root=$SRC size=$(stat -c%s "$BOOTIMG" 2>/dev/null) ver=2"
while IFS= read -r line; do
    case "$line" in
      *ZTE_AGENT_PING*) say "ZTE_AGENT_PONG"; ;;
      *ZTE_AGENT_CHECK*)
        R=$(precheck 2>/dev/null)
        if [ "${R%% *}" = "OK" ]; then say "ZTE_AGENT_CHECK_OK $R"; else say "ZTE_AGENT_CHECK_FAIL reason=${R:-unknown}"; fi
        ;;
      *ZTE_LOGO_ONLY_NOW*)
        R=$(precheck 2>/dev/null)
        if [ "${R%% *}" != "OK" ]; then say "ZTE_LOGO_ONLY_FAIL precheck-${R:-unknown}"; exit 1; fi
        if [ ! -f "$LOGO" ]; then say "ZTE_LOGO_ONLY_FAIL no-custom-logo"; exit 1; fi
        say "ZTE_AGENT_ACK mode=logo"
        say "ZTE_EMMC_INSTALL_STEP backup_logo"
        dd if="$LOGODEV" of="$BKLOGO" bs=4M conv=fsync status=progress >>"$LOG" 2>&1 || { say "ZTE_LOGO_ONLY_FAIL logo-backup-failed"; exit 1; }
        say "ZTE_EMMC_INSTALL_STEP write_logo"
        LOGO_SZ=$(stat -c%s "$LOGO")
        LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))
        dd if="$LOGO" of="$LOGODEV" bs=512 seek=0 conv=notrunc,fsync >>"$LOG" 2>&1 || { say "ZTE_LOGO_ONLY_FAIL logo-write-failed"; exit 1; }
        dd if="$LOGO" of="$LOGODEV" bs=512 seek=$LOGO_SECS conv=notrunc,fsync >>"$LOG" 2>&1 || { say "ZTE_LOGO_ONLY_FAIL logo-write-failed"; exit 1; }
        sync
        WANT_LOGO=$(sha256sum "$LOGO" | awk '{print $1}')
        GOT1=$(dd if="$LOGODEV" bs=512 count=$LOGO_SECS 2>/dev/null | head -c "$LOGO_SZ" | sha256sum | awk '{print $1}')
        GOT2=$(dd if="$LOGODEV" bs=512 skip=$LOGO_SECS count=$LOGO_SECS 2>/dev/null | head -c "$LOGO_SZ" | sha256sum | awk '{print $1}')
        [ "$GOT1" = "$WANT_LOGO" ] && [ "$GOT2" = "$WANT_LOGO" ] || { say "ZTE_LOGO_ONLY_FAIL logo-checksum-mismatch"; exit 1; }
        say "ZTE_LOGO_ONLY_OK logo=$WANT_LOGO"
        sync
        ;;
      *ZTE_FLASH_EMMC_NOW*|*ZTE_MERGE_EMMC_NOW*)
        MERGE=1
        R=$(precheck 2>/dev/null)
        if [ "${R%% *}" != "OK" ]; then say "ZTE_EMMC_INSTALL_FAIL precheck-${R:-unknown}"; exit 1; fi
        say "ZTE_AGENT_ACK bootimg=$BOOTIMG precheck=$R"
        if [ "$MERGE" = 1 ]; then
            DST_NOW=$(blockdev --getsize64 "$DST" 2>/dev/null)
            if [ "$DST_NOW" = 28564226048 ]; then
                say "ZTE_EMMC_INSTALL_STEP merge_gpt_already"
            elif [ -b /dev/mmcblk0p19 ]; then
                P19_START=$(cat /sys/class/block/mmcblk0p19/start 2>/dev/null)
                P19_SECT=$(cat /sys/class/block/mmcblk0p19/size 2>/dev/null)
                P20_START=$(cat /sys/class/block/mmcblk0p20/start 2>/dev/null)
                P20_SECT=$(cat /sys/class/block/mmcblk0p20/size 2>/dev/null)
                if [ "$P19_START" != 4831232 ] || [ "$P19_SECT" != 10493952 ] || [ "$P20_START" != 15325184 ] || [ "$P20_SECT" != 45295552 ]; then say "ZTE_EMMC_INSTALL_FAIL merge-layout-mismatch"; exit 1; fi
                if findmnt -rn /dev/mmcblk0p19 >/dev/null 2>&1 || findmnt -rn /dev/mmcblk0p20 >/dev/null 2>&1; then say "ZTE_EMMC_INSTALL_FAIL merge-partition-mounted"; exit 1; fi
                command -v sgdisk >/dev/null 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL merge-missing-sgdisk"; exit 1; }
                say "ZTE_EMMC_INSTALL_STEP backup_gpt"
                sgdisk --backup=/root/recovery/emmc_gpt_before_merge.bin /dev/mmcblk0 >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL merge-backup-failed"; exit 1; }
                [ -s /root/recovery/emmc_gpt_before_merge.bin ] || { say "ZTE_EMMC_INSTALL_FAIL merge-backup-failed"; exit 1; }
                sgdisk --print /dev/mmcblk0 > /root/recovery/emmc_gpt_before_merge.txt 2>>"$LOG" || true
                say "ZTE_EMMC_INSTALL_STEP merge_gpt"
                sgdisk --delete=19 --delete=20 --new=20:4831232:60620735 --typecode=20:8300 --change-name=20:userdata --partition-guid=20:365f0000-0000-424e-8000-347f00002ef2 /dev/mmcblk0 >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL merge-sgdisk-failed"; exit 1; }
                sync
                blockdev --rereadpt /dev/mmcblk0 >>"$LOG" 2>&1 || true
                command -v partprobe >/dev/null 2>&1 && partprobe /dev/mmcblk0 >>"$LOG" 2>&1 || true
                i=0
                while [ "$i" -lt 10 ]; do
                    DST_NOW=$(blockdev --getsize64 "$DST" 2>/dev/null)
                    [ "$DST_NOW" = 28564226048 ] && break
                    sleep 1; i=$((i+1))
                done
                [ "$DST_NOW" = 28564226048 ] || { say "ZTE_EMMC_INSTALL_FAIL merge-reread-failed"; exit 1; }
            else
                say "ZTE_EMMC_INSTALL_FAIL merge-layout-mismatch"; exit 1
            fi
            R=$(precheck 2>/dev/null)
            [ "${R%% *}" = "OK" ] || { say "ZTE_EMMC_INSTALL_FAIL post-merge-${R:-unknown}"; exit 1; }
        fi
        say "ZTE_AUTO_INSTALL: start root=$SRC"
        rm -f /etc/systemd/system/serial-getty@ttyS2.service
        rm -f /etc/systemd/system/multi-user.target.wants/zte-serial-agent.service
        rm -f /etc/systemd/system/zte-serial-agent.service
        rm -f "$FLAG"
        sed -i '/[[:space:]]\/boot[[:space:]]/d' /etc/fstab 2>/dev/null || true
        mkdir -p /root/recovery
        say "ZTE_EMMC_INSTALL_STEP backup_boot_a"
        dd if="$BOOT" of=/root/recovery/bk_boot_a_prev.img bs=4M conv=fsync status=progress >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL boot-a-backup-failed"; exit 1; }
        if [ -f "$LOGO" ]; then
            say "ZTE_EMMC_INSTALL_STEP backup_logo"
            dd if="$LOGODEV" of="$BKLOGO" bs=4M conv=fsync status=progress >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL logo-backup-failed"; exit 1; }
        fi
        say "ZTE_EMMC_INSTALL_STEP copy_rootfs"
        sync
        # fsfreeze blocks journald/rootfs writers for the whole copy; the TF
        # boot has hung_task_panic=1 (30 s), which would panic mid-install.
        echo 0 > /proc/sys/kernel/hung_task_panic 2>/dev/null || true
        echo 0 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null || true
        echo 0 > /proc/sys/kernel/softlockup_panic 2>/dev/null || true
        echo 0 > /proc/sys/kernel/hardlockup_panic 2>/dev/null || true
        fsfreeze -f / || { say "ZTE_EMMC_INSTALL_FAIL fsfreeze-failed"; exit 1; }
        dd if="$SRC" of="$DST" bs=4M conv=fsync status=progress >>"$LOG" 2>&1
        rc=$?
        fsfreeze -u / >/dev/null 2>&1 || true
        [ "$rc" -eq 0 ] || { say "ZTE_EMMC_INSTALL_FAIL rootfs-copy-failed-rc=$rc"; exit 1; }
        sync
        say "ZTE_EMMC_INSTALL_STEP resize"
        rc=0
        e2fsck -f -y "$DST" >>"$LOG" 2>&1 || rc=$?
        [ "$rc" -le 1 ] || { say "ZTE_EMMC_INSTALL_FAIL e2fsck-rc=$rc"; exit 1; }
        resize2fs "$DST" >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL resize2fs-failed"; exit 1; }
        rc=0
        e2fsck -f -y "$DST" >>"$LOG" 2>&1 || rc=$?
        [ "$rc" -le 1 ] || { say "ZTE_EMMC_INSTALL_FAIL post-resize-e2fsck-rc=$rc"; exit 1; }
        say "ZTE_EMMC_INSTALL_STEP write_boot_a"
        dd if="$BOOTIMG" of="$BOOT" bs=4M conv=fsync status=progress >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL boot-a-write-failed"; exit 1; }
        sync
        WANT=$(sha256sum "$BOOTIMG" | awk '{print $1}')
        ACTUAL=$(sha256sum "$BOOT" | awk '{print $1}')
        [ "$ACTUAL" = "$WANT" ] || { say "ZTE_EMMC_INSTALL_FAIL boot-a-checksum-mismatch"; exit 1; }
        say "ZTE_EMMC_INSTALL_STEP write_logo"
        if [ -f "$LOGO" ]; then
            LOGO_SZ=$(stat -c%s "$LOGO")
            LOGO_SECS=$(( (LOGO_SZ + 511) / 512 ))
            dd if="$LOGO" of="$LOGODEV" bs=512 seek=0 conv=notrunc,fsync >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL logo-write-failed"; exit 1; }
            dd if="$LOGO" of="$LOGODEV" bs=512 seek=$LOGO_SECS conv=notrunc,fsync >>"$LOG" 2>&1 || { say "ZTE_EMMC_INSTALL_FAIL logo-write-failed"; exit 1; }
            sync
            WANT_LOGO=$(sha256sum "$LOGO" | awk '{print $1}')
            GOT1=$(dd if="$LOGODEV" bs=512 count=$LOGO_SECS 2>/dev/null | head -c "$LOGO_SZ" | sha256sum | awk '{print $1}')
            GOT2=$(dd if="$LOGODEV" bs=512 skip=$LOGO_SECS count=$LOGO_SECS 2>/dev/null | head -c "$LOGO_SZ" | sha256sum | awk '{print $1}')
            [ "$GOT1" = "$WANT_LOGO" ] && [ "$GOT2" = "$WANT_LOGO" ] || { say "ZTE_EMMC_INSTALL_FAIL logo-checksum-mismatch"; exit 1; }
        fi
        say "ZTE_EMMC_INSTALL_OK boot_a=$ACTUAL logo=$([ -f "$LOGO" ] && echo updated || echo untouched)"
        sync
        sleep 1
        echo b > /proc/sysrq-trigger 2>/dev/null || /usr/sbin/reboot -f 2>/dev/null || /sbin/reboot -f 2>/dev/null || reboot
        exit 0
        ;;
    esac
done
