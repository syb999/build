# ZTE W600E5G (RK3568 laptop) Armbian board support

Board: `zte-w600e5g` · Target: `BRANCH=vendor` (Rockchip BSP 6.1, has RK3568 eDP driver)

## Build

CLI minimal image (recommended first for TF-card validation):

```bash
./compile.sh BOARD=zte-w600e5g BRANCH=vendor RELEASE=jammy BUILD_MINIMAL=yes \
  KERNEL_CONFIGURE=no ARTIFACT_IGNORE_CACHE=yes
```

Desktop image (XFCE recommended for 2GB RAM, single Python 3.10):

```bash
./compile.sh BOARD=zte-w600e5g BRANCH=vendor RELEASE=jammy \
  BUILD_DESKTOP=yes DESKTOP_ENVIRONMENT=xfce \
  DESKTOP_ENVIRONMENT_CONFIG_NAME=config_base BUILD_MINIMAL=no \
  KERNEL_CONFIGURE=no ARTIFACT_IGNORE_CACHE=yes
```

Do not flash the produced image to the laptop eMMC until the kernel/dtb/desktop
have been validated from a TF card (vendor Android partition layout and a full
16-partition backup are preserved for recovery).

Output image contains:
- kernel 6.1 BSP (vendor) with `rk3568-zte-w600e5g.dtb` added from
  `patch/kernel/rk35xx-vendor-6.1/dt/rk3568-zte-w600e5g.dts`
- `/boot/armbianEnv.txt` with `serialcon=ttyS2`, `serialbaud=115200` (vendor U-Boot
  debug UART is 115200; 1.5M is not supported on this board)
- MT7663/MT7661 SDIO WiFi firmware under `/lib/firmware/mediatek/`
- `/boot/zte-logo.bmp.gz`: original 天翼云 boot splash (1920x1080 BMP, ~12 KB
  gzipped, extracted from the vendor boot_a resource). When the flasher builds
  `boot_a_armbian.img` it wraps this into a minimal 4-entry Rockchip RSCE
  image (rk-kernel.dtb + rk3568-w600e5g HW-ADC DTB + logo.bmp +
  logo_kernel.bmp) and writes it as the Android boot image **second** stage;
  the DTB entries are mandatory: vendor U-Boot's `resource_read_hwid_dtb()`
  always reads the kernel DTB from the RSCE resource when a second stage is
  present, and a logo-only resource fails with `Failed to load DTB, ret=-19`
  / `Failed to load android image` (boot loop). With the DTB entries vendor
  U-Boot shows the logo and boots normally.
- `blacklist-mt7663s.conf` + `mt7663s-late.service` (works around the shared
  ROM-patch semaphore between btmtksdio and mt7663s: WiFi loads 3s after BT)
- Rockchip accelerator userspace (copied from `config/boards/zte-w600e5g/rootfs`
  by `post_family_tweaks` in the board conf, with `ldconfig -r "${SDCARD}"`):
  board rootfs overlay includes `/opt/rknn`
  (librknnrt 2.5.0 + test_npu + bench/tiny models), `/opt/mpp`
  (librockchip_mpp + mpi_dec_test/mpi_enc_test/mpp_info_test + samples),
  `/opt/rga` (librga 1.10.6 + im2d headers + test_rga),
  `/etc/udev/rules.d/50-rockchip-accel.rules` (mpp_service/rga/rknpu/dma_heap
  0660 group video) and `/etc/ld.so.conf.d/rockchip-accel.conf`.

## Build, flash USB/TF, TTL USB boot, and install to eMMC

### 1. Build the desktop image

Run from the Armbian build tree (`/home/oem/myopenwrt/build` or `/home/oem/666/build`):

```bash
cd /home/oem/myopenwrt/build && ./compile.sh \
  BOARD=zte-w600e5g \
  BRANCH=vendor \
  RELEASE=jammy \
  BUILD_DESKTOP=yes \
  DESKTOP_ENVIRONMENT=xfce \
  DESKTOP_ENVIRONMENT_CONFIG_NAME=config_base \
  BUILD_MINIMAL=no \
  KERNEL_CONFIGURE=no \
  ARTIFACT_IGNORE_CACHE=yes
```

Output:

```text
output/images/Armbian-unofficial_25.05.0-trunk_Zte-w600e5g_jammy_vendor_6.1.99_xfce_desktop.img
```

Do **not** write this whole image to the laptop eMMC: it would overwrite the
vendor GPT/U-Boot/trust/vbmeta and does not fit `super` (p19).  Validate it from
USB/TF first, then install only `boot_a` + `userdata` (p20).

### 2. Write the image to a USB stick / TF card

Find the correct device with `lsblk -o NAME,SIZE,MODEL,TRAN` (in this example a
16G USB reader/TF card is `/dev/sdX`):

```bash
DEV=/dev/sdX          # replace with the USB/TF device, NEVER /dev/mmcblk0
sudo umount "${DEV}"?* 2>/dev/null || true
sudo dd if=output/images/Armbian-unofficial_25.05.0-trunk_Zte-w600e5g_jammy_vendor_6.1.99_xfce_desktop.img \
        of="$DEV" bs=4M conv=fsync status=progress
sync
```

A ready helper for the 16G TF card is `/home/oem/rk3568-w600e5g/write_image_card.sh`
(it refuses to write eMMC and checks the card size).

### 3. Boot from USB/TF via TTL U-Boot

This board has no exposed recovery button and vendor U-Boot has `bootdelay=0`
(`bootcmd=boot_android`), so the only way to boot the USB/TF image without
changing eMMC is to interrupt U-Boot over the debug UART with a USB-TTL adapter.

#### 3.1 Hardware connection

- Use a **3.3V** USB-TTL adapter (CH340/CH341, FT232, CP2102, etc.). Do **not**
  connect the adapter's VCC/5V pin; power the laptop from its own power button.
- Connect only three wires to the laptop's debug UART header/pads:
  - adapter **GND** ↔ laptop **GND**
  - adapter **TX** ↔ laptop **RX**
  - adapter **RX** ↔ laptop **TX**
- Serial setting: **115200 baud, 8 data bits, no parity, 1 stop bit, no flow
  control (115200 8N1), 3.3V TTL**.
- On the host the adapter appears as `/dev/ttyUSB0` (or `/dev/ttyUSB1`; check
  `dmesg | tail` after plugging it in). The user must be in the `dialout` group
  (`sudo usermod -aG dialout "$USER"`, then log out/in).

#### 3.2 Open the serial console on the host

Use one of these (all are 115200 8N1):

```bash
# picocom (quit: Ctrl+A then Ctrl+X)
picocom -b 115200 /dev/ttyUSB0

# or screen (quit: Ctrl+A then K)
screen /dev/ttyUSB0 115200

# or minicom (quit: Ctrl+A then X)
minicom -D /dev/ttyUSB0 -b 115200
```

If you need a raw non-interactive capture, Python can open the port with
`termios`. On CH340/CH341 adapters that produce no bytes after re-plugging,
assert DTR and RTS (`TIOCMBIS` with bits `0x002|0x004`) before reading.

#### 3.3 Interrupt U-Boot and enter the `=>` prompt

`bootdelay=0` means the autoboot countdown is effectively zero. Start the
serial terminal **first**, then:

1. Put the USB/TF reader with the Armbian image into a working USB-A port
   (keep it plugged in; re-plugging after U-Boot is up often does not
   enumerate it).
2. In the serial terminal, press and **hold Ctrl+C** (so the host continuously
   sends `0x03` bytes) and, while holding it, press the laptop power button.
3. Keep sending Ctrl+C for 1–2 seconds.  When U-Boot prints its banner and
   `Hit key to stop autoboot('CTRL+C')`, release Ctrl+C.  You should get the
   `=>` prompt.
4. If the laptop starts booting eMMC/Android instead, force power off with a
   ~12 s power-button hold, wait 2 s, and repeat from step 2 with Ctrl+C sent
   before power-on.  If the terminal shows nothing, check TX/RX/GND wiring,
   3.3V adapter, `/dev/ttyUSB0` selection and that baud is 115200.

At the `=>` prompt run:

```text
usb reset
usb storage
usb tree
```

Expected: `usb storage` reports `1 Storage Device(s) found` (or the reader in
`usb tree`/`usb info`); `usb tree` shows the USB card reader/USB stick.

#### 3.4 Load the Armbian image and boot it

```text
fatload usb 0:1 0x280000 Image
fatload usb 0:1 0xa200000 uInitrd
fatload usb 0:1 0xa100000 dtb/rockchip/rk3568-zte-w600e5g.dtb
setenv bootargs "root=/dev/sda2 rootwait rootfstype=ext4 console=ttyS2,115200 earlycon consoleblank=0 loglevel=7 cma=256M"
booti 0x280000 0xa200000 0xa100000
```

Each `fatload` must report the bytes read (for example `48... bytes read`).
`root=/dev/sda2` assumes the USB/TF reader is the first USB disk; if the root
partition enumerates as `/dev/sdb2`, adjust `root=` accordingly.

#### 3.5 Verify and troubleshoot

- To inspect the bootfs before loading:
  ```text
  fatls usb 0:1 /
  fatls usb 0:1 /dtb/rockchip
  ```
  The Armbian 25.05 image stores `Image` and `uInitrd` at the FAT root and the
  DTB at `dtb/rockchip/rk3568-zte-w600e5g.dtb` (there is no `boot/` prefix).
- If `usb storage` prints `0 Storage Device(s) found`, power-cycle with the
  reader firmly in the **working USB-A port** (try the other USB-A port if
  needed) and re-enter U-Boot; re-plugging while the prompt is already open
  usually does not help.
- If a `fatload` says `File not found`, check the exact path with `fatls`; if
  it says no partition, verify `usb reset; usb storage` succeeded first.
- `booti` in this TF/USB path strips the 64-byte legacy header from `uInitrd`
  correctly. Do not use `uInitrd` inside eMMC `boot_a` (see step 4); eMMC
  `boot_a` needs the raw gzip initrd.
- This TF/USB boot is per power-on only: vendor U-Boot cannot `saveenv`, and
  eMMC `boot_a` is untouched until step 4. After booting, verify
  `findmnt -no SOURCE /` is `/dev/sda2` (USB/TF) before running the eMMC
  installer.

### 4. Install the validated USB/TF system to eMMC

Do this only after the new image has booted from USB/TF and all hardware has
been checked.  All commands below run **on the USB/TF system**, never on eMMC,
and only touch `/dev/mmcblk0p20` (`userdata`) and `/dev/mmcblk0p11` (`boot_a`).

1. Make sure the root filesystem is the USB/TF root partition (`/dev/sda2`) and
   that the copied rootfs will not try to mount the USB/TF bootfs:

   ```bash
   findmnt -no SOURCE /
   # Must print /dev/sda2 (or your USB device), never /dev/mmcblk0*
   sudo cp /etc/fstab /root/recovery/fstab.usb.orig
   sudo sed -i '/[[:space:]]\/boot[[:space:]]/d' /etc/fstab
   ```

2. Prepare the eMMC Android boot image (`boot_a_armbian.img`) on the host from
   the USB/TF `/boot` files: `Image`, a **raw gzip** initrd, and the new DTB.
   `uInitrd` must be stripped of its 64-byte U-Boot legacy header; verify the
   first bytes are `1f 8b` (`gzip -t`):

   The flasher GUI builds this automatically when preparing a card.  On the
   command line the same code is available (it also embeds the 天翼云 boot logo
   as the Rockchip RSCE "second" stage from `/boot/zte-logo.bmp.gz`, which
   U-Boot needs to display the splash):

   ```bash
   cd config/boards/zte-w600e5g/host
   ./build.sh
   ./zte-w600e5g-flasher --build-bootimg /path/from-usb/boot /tmp/boot_a_armbian.img
   ```

   Legacy manual `mkbootimg` equivalent (no logo unless you also pass
   `--second <RSCE resource>`):

   ```bash
   # run on host; adjust paths to where you copied the USB/TF /boot files
   K=/home/oem/myopenwrt/build/cache/sources/linux-kernel-worktree/6.1__rk35xx__arm64
   IMAGE=/path/from-usb/Image
   INITRD=/path/from-usb/initrd.img-6.1.99-vendor-rk35xx   # raw gzip; or strip uInitrd:
   # dd if=/path/from-usb/uInitrd bs=64 skip=1 of=initrd_raw.img; gzip -t initrd_raw.img
   DTB=/path/from-usb/rk3568-zte-w600e5g.dtb
   python3 "$K/scripts/mkbootimg" \
     --kernel "$IMAGE" --ramdisk "$INITRD" --dtb "$DTB" \
     --cmdline "root=/dev/mmcblk0p20 rootwait rootfstype=ext4 console=ttyS2,115200 earlycon consoleblank=0 loglevel=7 cma=256M" \
     --base 0x10000000 --kernel_offset 0x00008000 --ramdisk_offset 0x01000000 \
     --second_offset 0x00f00000 --tags_offset 0x00000100 --dtb_offset 0x01f00000 \
     --pagesize 2048 --header_version 2 --os_version 11.0.0 --os_patch_level 2021-07 \
     -o boot_a_armbian.img
   truncate -s 167772160 boot_a_armbian.img
   sha256sum boot_a_armbian.img
   ```

3. Copy `boot_a_armbian.img` and this repo's `scripts/emmc_install.sh` to the
   USB/TF system (`/root/recovery/`), then run:

   ```bash
   # on the USB/TF system
   sudo /path/to/emmc_install.sh /root/recovery/boot_a_armbian.img
   ```

   The script checks that root is not eMMC, that `/etc/fstab` has no `/boot`
   line, backs up current `boot_a` to `/root/recovery/bk_boot_a_prev.img`,
   freezes `/`, copies the USB/TF rootfs to `p20`, runs `e2fsck` + `resize2fs`,
   writes only `boot_a`, and verifies the readback SHA-256.  Progress is logged
   to `/run/emmc_install.log`; success marker `/run/emmc_install.ok`, failure
   `/run/emmc_install.failed`.

4. Shut down, remove the USB reader/TF card, keep TTL attached, power on.  Verify
   on the eMMC boot: `findmnt -no SOURCE /` must be `/dev/mmcblk0p20`,
   `lsusb` must show ITE `048d:8910`, and `boot_a` sha256 must match the image
   written.  If boot fails, boot USB/TF again and restore
   `/root/recovery/bk_boot_a_prev.img` to `/dev/disk/by-partlabel/boot_a`
   (`dd bs=4M conv=fsync`); vendor U-Boot/trust/GPT were never modified.  Do not
   touch `uboot_a/b`, `trust_a/b`, `vbmeta_a/b`, `boot_b`, GPT, or p19.

## Host-side split-step GUI flasher (pure C / X11, dynamic build)

`host/zte-w600e5g-flasher` is a pure C + Xlib/Xft Linux desktop GUI (resizable,
minimum 780×560, defaults to the current screen size) that separates flashing
into explicit safe steps:

1. `写入并准备 U 盘/TF 卡` (write image + inject) or `仅准备已刷好的卡` (inject
   into an already-written card without rewriting): builds the eMMC `boot_a`
   (Android boot v2, raw gzip initrd + DTB, byte-identical to
   `scripts/mkbootimg`), injects a card-only serial agent and removes any old
   auto-install artifacts.  Does not touch eMMC.
2. `一键引导到 U 盘启动`: TTL `Ctrl+C` -> U-Boot `=>` -> `usb reset/storage/
   fatload/booti`; only boots the card and waits for the agent's
   `ZTE_AGENT_READY`.  Does not write card or eMMC.
3. `写入笔记本 eMMC`: separate button with its own confirmation; sends a magic
   token over TTL to the running card agent.  The agent backs up eMMC `boot_a`,
   copies rootfs to `/dev/mmcblk0p20`, resizes, writes/verifies
   `/dev/mmcblk0p11`, cleans its own service/mask before copying, and reboots
   to eMMC.  GUI watches serial for `root=/dev/mmcblk0p20`.

Build (no static linking; compile on the target distro for compatibility):

```bash
cd config/boards/zte-w600e5g/host
./build.sh
sudo ./zte-w600e5g-flasher
```

`build.sh` checks `gcc`/`make`/`pkg-config` and the X11/Xft/fontconfig
development packages, installs missing dependencies via apt (Mint 20/21/22,
Deepin 20.x, Ubuntu/Debian), dnf/yum or pacman, checks Chinese fonts, and
builds dynamically; `./build.sh --check` only checks dependencies.  See
`host/README.md` for details, safety checks and the serial-agent note (agent
owns ttyS2 on the prepared card so do first-boot setup on the laptop screen;
the agent never flashes eMMC until the button is clicked).

## Hardware notes (from vendor device tree + board probing)

- SoC RK3568, 2GB LPDDR4, 32GB eMMC (GPT, Android A/B layout; 16 partitions backed up)
- PMIC RK809-5 @i2c0 0x20; CPU buck TCS4525/FAN53555 @i2c0 0x1c
- eDP panel BOE NV140WUM-N44 1920x1200 (clock 164.81 MHz): power `vcc3v3_lcd_edp`
  GPIO2_PD5, panel enable GPIO2_PD4, backlight PWM2 + enable GPIO2_PD3; eDP on VP1
- WiFi/BT MediaTek MT7661 SDIO on sdmmc1 (fe2c0000), reset/enable GPIO0_PB5,
  RK809 clkout2 as ext_clock; BT on SDIO function 2 (btmtksdio). SDIO is limited to
  50 MHz high-speed (no SDR104): with SDR104 the mainline mt76 driver gets CMD52
  timeouts and probe fails with -110; at 50 MHz mt7663s loads firmware and wlan0 works.
- HDMI output present (product dtb `route-hdmi` okay on VP0, `hdmi_sound` okay;
  eDP stays on VP1). DTS must keep `&hdmi`/`&hdmi_in_vp0`/`&route_hdmi` enabled;
  HDMI-A-1 connector appears under /sys/class/drm/.
  The VOP IOMMU (`iommu@fe043e00`) shares `RK3568_PD_VO` and must carry
  `power-domains = <&power RK3568_PD_VO>;` in the DTS (upstream rk356x
  fix); without it a late `panel_simple` module load from a USB rootfs can
  make `rk_iommu: FORCE_RESET command timed out` and leave eDP black.
  On this board HDMI HPD is not asserted (`HDMI_PHY_STAT0` HPD=0 and DDC bus
  i2c-7 has no EDID at 0x50 even with a live sink), so the dts uses
  `force-output` with fixed 1920x1080p60 timings (`force_timing`).
  `rootfs/usr/local/bin/zte-hdmi-modes.sh` (run from lightdm
  `display-setup-script` + XDG autostart) registers HDMI modes up to 1920x1080
  (1080p60/50, 1600x900, 1440x900, 1366x768, 1280x1024, 1280x720, 1024x768,
  800x600 — higher resolutions like 2K/4K are intentionally not added for this
  low-spec machine) and applies the saved per-user display preference from
  `~/.config/zte-display.conf`.
  `rootfs/usr/local/bin/zte-display-settings` (menu entry "屏幕分辨率" in
  Settings) is a small GTK3 dialog to switch:
    - internal eDP logical resolution via `xrandr --scale`: 1920x1200 native,
      1680x1050, 1600x1000, 1440x900, 1280x800 (panel timing always stays
      1920x1200, so it never loses sync; HDMI is positioned right of the
      logical eDP width),
    - HDMI resolution among the registered modes (max 1920x1080); an HDMI
      change auto-reverts after 10s unless confirmed (safe for unknown TVs).
  Downside: no EDID/native mode negotiation/hotplug; HDMI connector is always
  reported connected.  Directly setting a lower *physical* mode on the eDP
  panel (e.g. 1280x800) black-screens — only the scaling method works on eDP.
- Audio: RK817/RK809 codec (card0, `rockchip,card-name = "ZTE-SPEAKER"`) with
  external speaker amplifier on GPIO3_PC3. DTS must keep `use-ext-amplifier`,
  `spk-ctl-gpios = <&gpio3 RK_PC3 GPIO_ACTIVE_HIGH>`, `hp-volume = <10>`,
  `spk-volume = <3>`. The EVB1 `hp-det-gpio` (GPIO3_PC2) is NOT wired as a
  headphone jack on this laptop and idles low; it made ASoC report
  `Headphone Jack=on` permanently, so PulseAudio marked `analog-output-speaker`
  as "not available" (and active port Headphones) and even refused
  `set-default-sink` to the internal card. `&rk809_sound` therefore deletes
  `hp-det-gpio`/pinctrl (like the product vendor DTS); both Speaker and
  Headphones ports are then selectable and Speakers is the default port.
  `rootfs/etc/udev/rules.d/91-zte-sound-names.rules` overrides
  `SOUND_FORM_FACTOR` (after 78-sound-card.rules) while matching the stable
  parent `rk809-sound`/`hdmi-sound` platform names, so PulseAudio shows
  `ZTE-SPEAKER` and `ZTE-HDMI-TV` instead of identical "Built-in Audio Stereo"
  entries (card-name on `&hdmi_sound` is `"ZTE-HDMI-TV"`); the unconnected
  `spdif-sound` node is disabled to remove the stray SPDIF sink.
  `rootfs/usr/local/bin/zte-audio-config.sh` (XDG autostart) sets ALSA
  Playback Path=SPK, Speaker Switch on, Headphone Switch off, DAC Playback
  Volume=250,250 (max writable; 255 returns EINVAL), HP Output Gain=3 (+9 dB,
  drives the external amp in SPK path), selects the Speaker port, and chooses
  the internal sink on first boot (honoring a saved HDMI choice afterwards).
  `rootfs/usr/local/bin/zte-audio-toggle.sh` + menu entry "切换音频输出"
  toggles between HDMI and internal speaker in one click.
  HDMI audio auto-switch: `rootfs/usr/local/bin/zte-hdmi-audio-autoswitch`
  (XDG autostart) detects a plugged-in TV via raw PHY HPD exposed by kernel
  patch `004-zte-hdmi-hpd-sysfs.patch` as
  `/sys/devices/platform/<platform>.hdmi/hpd_raw`, and/or via an HDMI-CEC poll
  from the unregistered logical address to TV(0) on `/dev/cec0` (CDC_ONLY
  config; CEC spec allows unregistered->TV poll even when HPD/EDID is absent).
  On presence transitions it switches PulseAudio's default sink and moves
  sink-inputs between `ZTE-HDMI-TV` and `ZTE-SPEAKER`; at startup it only
  auto-selects HDMI when presence is detected so the saved/manual choice is
  preserved when absent. If the TV has CEC disabled and the board HPD is not
  wired, both detectors stay negative and the daemon remains passive; the
  manual toggle menu entry still works. Test with
  `zte-hdmi-audio-autoswitch --once` (prints hpd_raw/cec/default sink; log
  `/tmp/zte-hdmi-audio-autoswitch.log`).
  Verified with 440Hz tone and playback of a microphone recording through the
  internal speakers; DAC 220->250 and HP Output Gain 0->3 gave the needed
  loudness (user confirmed).
- Built-in microphone: PDM mic array, not the RK817 analog input. DTS enables
  `&pdm`, `&pdmics`, `&pdm_mic_array`, with
  `&pdm { pinctrl-0 = <&pdmm0_clk &pdmm0_clk1 &pdmm0_sdi1>;
  rockchip,path-map = <1 2 3 0>; status = "okay"; }` (the default sdi0-3
  pinctrl conflicts with i2s1m0_sdi0 on GPIO1_PB3) and a `dmic_pwr_hog` under
  `&gpio2` holding RK_PD6 (GPIO2_PD6) high (line name dmic-enable). The mainline
  `rockchip,dummy-codec` driver ignores the vendor `dmicen-gpios`, so without
  the hog PDM captures all zeros. Capture card is card1
  (`rockchip,pdm-mic-array`, `arecord -D plughw:1,0 -f S16_LE -r 48000 -c 2`);
  PulseAudio default source is `alsa_input.platform-pdm-mic-array.stereo-fallback`.
  Recorded voice confirmed (peak/rms rose from ambient ~93 to ~256/2945 during
  speech) and played back correctly. If `arecord` reports the PDM PCM busy,
  PulseAudio currently holds it; use `parecord` or stop the PA stream.
- Camera: built-in webcam is a USB UVC `Luxvisions Innotech HD WebCam`
  (30c9:003d), not the MIPI GC8034/OS04A10 nodes in the vendor dtb. Its power
  enable is GPIO3_PA2 (gpio98, active high, vendor `gpio-cameraen`/camera-pwr).
  It is exposed as gpio-led `camera_power` (default off) under `&leds` with
  pinctrl `zte_camera_pwr` instead of a permanent gpio-hog.  The udev rule also
  forces `brightness=0` on every LED add so the camera is off by default on
  every boot. Userspace control:
  `/usr/local/bin/zte-camera-power on|off|toggle|status` (writes
  `/sys/class/leds/camera_power/brightness`; udev rule 99-zte-camera-power.rules
  gives the video group write access). Desktop GUI: GTK3
  `/usr/local/bin/zte-camera-switch` with a switch, power/USB status labels and
  2 s auto refresh; application entry
  `/usr/share/applications/zte-camera-switch.desktop` and desktop launcher in
  `/etc/skel/Desktop` (board hook also copies it to existing users' 桌面/Desktop).
  With camera power on, /dev/video0 and /dev/video1 appear and
  `gst-launch-1.0 v4l2src` captures JPEG. When off, the USB camera should
  disappear/re-enumerate on power on. csi2/rkisp/i2c4 disabled is fine for this
  UVC webcam.
- Default web browser: rootfs overlay `/etc/xdg/xfce4/helpers.rc` sets
  `WebBrowser=firefox` (the distro default `debian-sensible-browser` resolves
  to the Ubuntu chromium snap stub, which fails because the snap is absent);
  board hooks also run `update-alternatives --set x-www-browser /usr/bin/firefox`.
- Timezone/first-login: rootfs overlay presets `/etc/timezone` and
  `/etc/localtime` to Asia/Shanghai; `scripts/fix_firstlogin_timezone.py`
  patches `/usr/lib/armbian/armbian-firstlogin` so it uses `Asia/Shanghai`
  instead of calling `tzselect` (which asks Beijing Time vs Xinjiang Time for
  China and previously left the timezone unset on error).
- Swap: the board hook writes `ZRAM_PERCENTAGE=100` into
  `/etc/default/armbian-zram-config` (Armbian default 50%), making zram0 swap
  ~1.9GiB on the 2GB board instead of ~1GiB.  No disk swap file is used;
  reboot required for the new size to take effect.
- Power / power key: final behavior is long-press-only shutdown.
  `rootfs/etc/systemd/logind.conf.d/60-zte-powerkey.conf` sets
  `HandlePowerKey=ignore`; `rootfs/usr/local/bin/zte-powerkey-longpress.py`
  (`etc/systemd/system/zte-powerkey-longpress.service`, enabled in board conf)
  watches rk805 pwrkey (/dev/input/event8) and triggers `systemctl poweroff`
  after a 5 s hold; a short press does nothing. RK809 register 0xF7 is
  configured at boot by `zte-pmic-config.sh`/`zte-pmic-config.service`
  (PWRON_LP_ACT=power off, LP time=12 s; readback 0xb6). `i2cget/i2cset` need
  `-f` because the rk809 driver claims 0x20 (otherwise EBUSY is reported).
  Verified: 5 s hold started shutdown, `Finished System Power Off` →
  `reboot: Power down`, network went down, and the machine stayed off (no
  reboot into Android); serial capture ended at Power down. The stock 6 s
  hardware long-press would otherwise cut power mid-shutdown and look like an
  auto-restart.
- Keyboard + touchpad: ITE IT8910 USB HID (048d:8910) on USB host1 (xhci-hcd.1
  / fd000000.usb). The keyboard's hardware default is "media-first": F2..F12
  alone emit media/consumer codes and Fn+F2..F12 emit plain KEY_F2..KEY_F12
  (verified: F2=KEY_MUTE(113), F3=VOLUMEDOWN(114), F4=VOLUMEUP(115),
  F5=KEY_F5(63, same in both modes), F6=GRAPHICSEDITOR(424), F7=BRIGHTNESSDOWN(224),
  F8=BRIGHTNESSUP(225), F9=PRESENTATION(425), F10=JOURNAL(578), F11=VOICEMAIL(428),
  F12=SYSRQ(99); two keys right of F12: left=579, right=577). Fn+Esc toggles
  Fn-lock (F2 alone becomes KEY_F2, Fn+F2 becomes KEY_MUTE) but the setting is
  volatile and reverts after reboot/power cycle.
  REQUIRED DEFAULT: F2..F12 alone = ordinary function keys; Fn+F2..F12 =
  special functions (no Fn+Esc needed). Implemented in
  `rootfs/usr/local/bin/zte-hotkeys.py` (XDG autostart): finds ITE Keyboard +
  Consumer Control by /sys/class/input name (event numbers change after reboot
  or USB rebind), EVIOCGRABs both, creates a uinput virtual keyboard
  (/dev/uinput needs udev rule `KERNEL=="uinput", MODE="0660", GROUP="input"`),
  forwards all normal typing through it, translates direct media codes to
  ordinary F2..F12 (DIRECT_TO_FKEY; F5 stays F5), and consumes raw
  KEY_F2..KEY_F12 + 579/577 as special actions without forwarding them. Actions:
  volume/mute via pactl (F2 mute/F3 down/F4 up; clamp 0-100% in 5% steps;
  volume-up unmutes; OSD uses notify-send with `int:value` and
  `x-canonical-private-synchronous`; jammy libnotify 0.7.9 has no `-r`),
  F7/F8 brightness via `/sys/class/backlight/backlight/brightness` (udev rule
  chowns/chmods brightness + bl_power to root:video 0660), F6 opens
  `xfce4-appfinder --collapsed`, F9 battery notification from sbs-0-000b,
  F10 calls `zte-hdmi-toggle.sh` (extend vs mirror; state in
  ~/.cache/zte-hotkeys/display-mode), F11 xfce4-settings-manager, F12
  `zte-screenshot.sh` (saves into the user's XDG pictures directory, preferring
  an existing localized `~/图片` on Chinese systems then `~/Pictures`, as
  Screenshot_*.png + notification), 579
  `zte-screen-toggle.sh` (full internal eDP off/on, keeps HDMI: off writes
  bl_power=4 and `xrandr --output eDP-1 --off`; on restores the saved
  mirror/extend layout via `zte-hdmi-modes.sh`, clears a stuck `fb_blank` via
  `/sys/class/graphics/fb0/blank` 1->0 and rewrites brightness so pwm-backlight
  re-enables PWM + GPIO2_PD3; also self-heals when eDP was left disabled by a
  fullscreen game), 577 PulseAudio source
  mute toggle. Verified live: direct F2 reaches apps as F2 (file rename),
  Fn+F2 logs `fn F2/mute raw=60` and mutes, typing/touchpad unaffected; uinput
  device appears as `ZTE W600E5G Remapped Keyboard`. Recovery note: a warm
  reboot once made xhci-hcd.1.auto die (`xHCI host controller not responding ...
  HC died`, `usb 4-1: USB disconnect`), removing keyboard and touchpad from
  lsusb; without rebooting, rebind the controller:
  `echo fd000000.usb > /sys/bus/platform/drivers/dwc3/unbind; sleep 1; echo
  fd000000.usb > /sys/bus/platform/drivers/dwc3/bind` (devices re-enumerate,
  event numbers change, daemon rediscovers by name).
  `rootfs/etc/systemd/system/zte-usb-recover.service` (enabled) performs that
  check/rebind automatically at boot before display-manager if the ITE keyboard
  is missing.
- Suspend / DPMS safety: this board's vendor suspend cannot wake from power key
  (`rockchip-suspend not set wakeup-config for mem-lite`) and eDP DPMS can
  black-screen without waking, so sleep.target/suspend.target/hibernate.target/
  hybrid-sleep.target are masked via `/etc/systemd/system/*.target -> /dev/null`,
  logind has IdleAction=ignore/HandleLidSwitch=ignore/HandleSuspendKey=ignore,
  and `zte-session-tweaks.sh` (XDG autostart) runs `xset s off -dpms` and
  disables xfce4-power-manager dpms-enabled/blank timeouts. Do **not** disable
  xfwm4 compositing on this board: CloudEye / TYEyeClient's live-view QML
  window is translucent and its native video windows sit underneath, so with
  compositing off every camera pane looks black (decode/snapshot still fine).
  `zte-session-tweaks.sh` forces `/general/use_compositing=true`.
- USB-A: one port on USB3 OTG0 (fcc00000, needs `dr_mode = "host"`), one on host1
- Serial console: UART2 0xfe660000, 115200 8N1 (fiq-debugger disabled in dts)
- Charger bq25703 @i2c0 0x6b, smart battery bq40z50 @i2c0 0x0b (wired in dts):
  charger uses `ti,bq25703` + CONFIG_CHARGER_BQ25700; battery uses mainline
  `sbs,sbs-battery` (SBS register map: SOC 0x0d, voltage 0x09, current 0x0a,
  capacity 0x0f/0x10, status 0x16) with CONFIG_BATTERY_SBS=y (already enabled
  in the BSP config; no custom driver needed). Verified live: sbs battery
  `sbs-0-000b` reports NB0247-26A589, 3300 mAh design, 96-97 %, 8.3-8.6 V,
  Charging +0.63 A when adapter plugged and Discharging -0.85 A when unplugged;
  charger `bq25700-charger` status follows plug/unplug. Known BSP driver quirks
  (harmless for actual charging): `online` stays 1 even unplugged, `bq25700_irq`
  fires at ~1 kHz (AC_STAT/byte-order issue in the BSP bq25700 driver), and
  probe logs missing extcon dev1/regulators/automode warnings. Use the sbs
  battery status/current as the source of truth. Vendor Android uses a custom
  `zte,smart_battery` driver and rk817_battery smart_battery_mode=1, neither of
  which exists in the mainline/BSP 6.1 tree.
- Accelerators (kernel side all enabled in `linux-rk35xx-vendor.config`):
  - NPU: `CONFIG_ROCKCHIP_RKNPU=y`, rknpu 0.9.8 loaded on fde40000.npu,
    `/sys/kernel/debug/rknpu/version` = `RKNPU driver: v0.9.8`, devfreq
    200-900 MHz (default 900 MHz), DRM card0/renderD128. Probe warnings
    (`can't request region` EBUSY fallback to devm_ioremap, `IRQ npu_irq not
    found` by-name fallback to index 0) are benign. Verified on hardware with
    librknnrt 2.5.0 (aarch64) + a C test program using the rknn_api.h API:
    SDK api 2.5.0 / driver 0.9.8; a 5-layer 224x224 3->32->64->64->128->128
    CNN fp16 RKNN model (450M MACs) ran 9.52 ms/inference = 105 FPS on NPU at
    900 MHz (debugfs `NPU load: 40%`, temp 46C), tiny 8x8 model 0.096 ms/call.
    Userspace aarch64 `librknnrt.so` 2.5.0 + `test_npu` + bench/tiny models are
    installed in `/opt/rknn` (added to `/etc/ld.so.conf.d/rockchip-accel.conf`),
    run e.g. `/opt/rknn/test_npu /opt/rknn/bench_rk3568.rknn 100`. Model/runtime
    versions must match (2.3.2 runtime rejects 2.5.0 models).
  - CPU: Cortex-A55 x4, cpufreq OPPs 408/600/816/1104/1416/1608/1800/1992 MHz,
    governor ondemand. Stress test `openssl speed -multi 4 -seconds 10 -evp
    sha256`: all 4 cores held 1992 MHz, load >1, SoC temp rose 43.8C -> 62.2C
    with no throttling. CPU reaches full 1.992 GHz as expected.
  - MPP: `CONFIG_ROCKCHIP_MPP_SERVICE=y` plus RKVDEC2/RKVENC/VDPU2/VEPU2/IEP2/
    JPGDEC/JPGENC/AV1DEC/VDPP; `/dev/mpp_service` exists, all subdrivers probe
    (rkvdec2 `shared_niu_a/h not found` and leakage warnings are benign) and
    devfreq nodes `fdf40000.rkvenc` / `fdf80200.rkvdec` exist. Userspace
    librockchip_mpp built from rockchip-linux/mpp and installed in `/opt/mpp`
    (lib + mpi_dec_test/mpi_enc_test/mpp_info_test + samples/README). Verified
    on board: H.264 1280x720 decode ~503 FPS (178 ms/90 frames) and 1920x1080
    ~226 FPS (398 ms/90 frames) without YUV output; with `-o out.yuv` the
    microSD write limits it to ~40 FPS (124 MB/90 frames). HEVC 720p ~39 FPS
    with YUV dump. PITFALL: MPP needs `/dev/dma_heap/{system,system-uncached}`
    (root-only by default -> udev rule below; otherwise `mpp_dma_heap ... open
    dma heap type 0 system failed`, `hal_impl_init mpp_buffer_group_get_internal
    failed`).
  - RGA: `CONFIG_ROCKCHIP_MULTI_RGA=y` + `CONFIG_VIDEO_ROCKCHIP_RGA=y`,
    `/dev/rga` exists, dmesg `rga: Module initialized. v1.3.7`. Userspace
    prebuilt librga.so 1.10.6_[3] + im2d headers + test_rga installed in
    `/opt/rga`. Verified on board: RGBA 1920x1080 -> 1280x720 resize 5.62 ms
    (178 FPS); NV12 1920x1080 -> RGBA 1280x720 color convert+scale 4.77-5.12 ms
    (~195-210 FPS).
  - IOMMU: `CONFIG_ROCKCHIP_IOMMU=y`; RK3568 IOMMU works here — 8 groups
    populated (npu, vdpu, jpegd, vepu, iep, rkvenc, rkvdec, vop) and dmesg says
    `RKNPU: rknpu iommu is enabled, using iommu mode`; no IOMMU faults.
  - Userspace access: `/dev/mpp_service` and `/dev/rga` are root-only by
    default; `rootfs/etc/udev/rules.d/50-rockchip-accel.rules` sets
    mpp_service/rga/rknpu and all `SUBSYSTEM=="dma_heap"` devices to 0660 group
    video (oem is in video/render); DRM render nodes are already group render.
    `rootfs/etc/ld.so.conf.d/rockchip-accel.conf` adds `/opt/rknn`, `/opt/mpp`,
    `/opt/rga`. Userspace ready: `/opt/rknn` (librknnrt 2.5.0 + test_npu +
    bench/tiny models), `/opt/mpp`, `/opt/rga`. Note: live `udevadm trigger`
    may leave new modes unapplied for ~1s or need `--action=add`; a reboot
    applies the rules at device creation.

## Known limitations

- Only `BRANCH=vendor` is provided: mainline kernels do not have a RK3568 eDP driver.
- VLC + VPU hardware decode: `post_family_tweaks__zte_w600e5g_vlc_rkmpp`
  in `config/boards/zte-w600e5g.conf` installs stock Ubuntu jammy VLC 3.0.16,
  then adds `ppa:liujianfeng1994/rockchip-multimedia` only for
  upgrading the FFmpeg 4.4.2 ABI libraries to the `4.4.2+rkmpp20230327`
  builds (`libavcodec58`, `libavformat58`, `libavutil56`, `libswscale5`,
  `libswresample3`, `libpostproc55`, `libavfilter7`, `libavdevice58`,
  `librockchip-mpp1`). Then it installs the PPA's **ffmpeg 6.0.1**
  (`--enable-rkmpp --enable-rkrga --enable-gpl`, full ffmpeg-rockchip build
  with libx264/libx265/libvpx/libaom/libdav1d etc.). Its FFmpeg 6 ABI libraries
  and binaries are moved to `/opt/ffmpeg6/lib` and `/opt/ffmpeg6/bin`;
  `/usr/local/bin/{ffmpeg,ffprobe,ffplay}` wrappers set `LD_LIBRARY_PATH` to
  `/opt/ffmpeg6/lib` (the Ubuntu ffmpeg 4.4 CLI is deliberately not installed
  because it pins exact libav* versions). Keeping libavcodec60 out of
  `/usr/lib/aarch64-linux-gnu` is required for Firefox (see below), while the
  `ffmpeg` CLI still provides hardware decoders/encoders (`h264_rkmpp`,
  `hevc_rkmpp`, `vp9_rkmpp`, ...) and RGA filters (`scale_rkrga`,
  `vpp_rkrga`, `overlay_rkrga`); verify with
  `ffmpeg -hide_banner -decoders | grep rkmpp`, `ffmpeg -encoders | grep
  rkmpp`, `ffmpeg -filters | grep rkrga`. The 4.4 rkmpp libraries make
  `avcodec_find_decoder()` return `h264_rkmpp`/`hevc_rkmpp`/`vp9_rkmpp` by
  default and support YUV420P/NV12 copy-back output (verified in an arm64
  chroot/QEMU that PPA libavcodec58 returns `h264_rkmpp`; by contrast PPA
  ffmpeg 6.0 + VLC 3.0.18 returns software `h264` and is intentionally NOT
  used). Stock VLC 3.0.16 stays ABI-compatible, so no VLC plugin or patch is
  needed; the PPA source is removed after package installation. PPA FFmpeg 4.4
  rkmpp hardcodes `/dev/dma_heap/system-dma32`, which the BSP kernel does not
  register; `50-rockchip-accel.rules` aliases it to `/dev/dma_heap/system`
  (2GB RAM is all DMA32). Verified on device: VLC logs `RKMPP decoder
  initialized successfully` and plays 720p; `ffmpeg -vcodec h264_rkmpp`
  decodes a 720p clip normally.
- Firefox + RKMPP VPU hardware decode (two labelled launchers):
  - Application menu entries:
    * `Firefox（普通·沙箱·软解）` — existing `/usr/share/applications/firefox.desktop`
      (renamed in the hook), executes `/usr/bin/firefox` (`firefox.sh`), keeps
      the RDD seccomp sandbox enabled and uses the stock system libavcodec58
      (its rkmpp decoders carry `AV_CODEC_CAP_HARDWARE`, so Firefox skips them
      and software-decodes).
    * `Firefox（VPU硬解）` — `/usr/share/applications/firefox-rkmpp.desktop`
      + `/usr/local/bin/firefox-rkmpp` wrapper. The wrapper sets
      `LD_LIBRARY_PATH=/opt/firefox-rkmpp/lib` and
      `MOZ_DISABLE_RDD_SANDBOX=1` only for this launcher (needed because the
      RDD seccomp policy blocks `/dev/mpp_service`, `/dev/rga`; with seccomp on
      the RDD dies as soon as rkmpp initializes).
  - `/opt/firefox-rkmpp/lib/libavcodec.so.58.134.100` is a copy of the PPA
    libavcodec58 patched by `scripts/firefox_rkmpp_patch.py`: clears
    `AV_CODEC_CAP_HARDWARE` on the nine rkmpp decoders and sets it on software
    h264/hevc/vp9/vp8/av1, so the VPU launcher selects `h264_rkmpp`/`hevc_rkmpp`
    (ordinary YUV420P copy-back frames). The system libavcodec58 is left
    untouched.
  - Default pref `/usr/lib/firefox/defaults/pref/zte-rkmpp.js` (source
    `firefox/zte-rkmpp.js`) sets
    `media.ffmpeg.customized-buffer-allocation=false`: Firefox lets FFmpeg
    allocate frames (the custom planar get_buffer2 crashed the RDD with rkmpp:
    `Invalid plane size`).
  - `firefox.sh` must NOT export `MOZ_DISABLE_RDD_SANDBOX=1` globally; the hook
    removes any such line and asserts it is gone (normal launcher stays
    sandboxed).
  - 2GB first-launch stability: the first-ever Firefox GUI launch in a fresh
    image (profile creation: `places.sqlite`, `favicons.sqlite`, `storage/`)
    can freeze the whole system; after a hard reboot the profile exists and
    Firefox is stable with full GPU acceleration and VPU decode. Panfrost
    `Purging ... bytes` messages also occur on stable boots and are not the
    root cause; forcing software GL on boot 1 did not prevent the freeze.
    Fix: `/usr/local/bin/zte-firefox-firstrun-init.sh` (XDG autostart
    `etc/xdg/autostart/zte-firefox-firstrun-init.desktop`) runs Firefox
    `--headless` on first login when `~/.config/mozilla/firefox/profiles.ini`
    is absent, waits until `places.sqlite` + `favicons.sqlite` exist, then
    stops it cleanly. `firefox.sh` waits up to 60 s on the init flock
    (`$XDG_RUNTIME_DIR/zte-firefox-init.lock`) so clicking Firefox during init
    cannot collide with it. GPU acceleration and VPU hard decode stay enabled
    on every boot; `firefox/zte-rkmpp.js` keeps 2GB memory tuning
    (32MiB cache, `dom.ipc.processCount=1`, unload tabs) and disables
    first-run welcome/default-browser/telemetry prompts. Verified: init script
    in a clean HOME creates the full profile in ~17 s and exits with no
    leftover Firefox process/lock.
  - libavcodec60 stays private in `/opt/ffmpeg6`: FFmpeg 6's rkmpp decoder only
    outputs DRM_PRIME/NV12 (avctx->pix_fmt defaults to DRM_PRIME), which Firefox
    cannot consume; Firefox therefore loads libavcodec58 (keep `/opt/ffmpeg6`
    wrappers for the ffmpeg 6 CLI).
  - Verified on TF card for the VPU launcher: local H264 test uses
    `codec h264_rkmpp`; Bilibili video (HEVC) uses `codec hevc_rkmpp`, logs
    `FFmpeg decoder init successful` and `Requesting pixel format YUV420P`;
    while playing, the RDD has `/dev/mpp_service`, `/dev/rga`,
    `/dev/dma_heap/system` open and RDD CPU is under 1% (VPU decode). Firefox
    must be fully restarted (all windows closed) after changing launchers.
- 5G module and lid/hall switch are not wired yet.
- On this laptop the vendor 2017.09 U-Boot on eMMC is kept (no saveenv, Ctrl+C
  breaks autoboot). The Armbian image U-Boot is built with the Rock 3A defconfig and
  is not intended to overwrite `uboot_a` on the board until verified.

## Kernel crash / freeze diagnostics

Enabled so a Firefox/freeze event leaves a trace instead of a silent hang:

- Kernel config (`config/kernel/linux-rk35xx-vendor.config`):
  `CONFIG_SOFTLOCKUP_DETECTOR=y`, `CONFIG_HARDLOCKUP_DETECTOR=y`,
  `CONFIG_DETECT_HUNG_TASK=y` (30 s), `CONFIG_BOOTPARAM_*_PANIC=y`,
  `CONFIG_WQ_WATCHDOG=y`, `CONFIG_PSTORE_PMSG=y`,
  `CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE=1`, `CONFIG_PANIC_TIMEOUT=20`,
  `CONFIG_RCU_CPU_STALL_TIMEOUT=30`.  Requires a kernel rebuild
  (`CLEAN_LEVEL=make-kernel`).
- Boot cmdline (armbianEnv `extraargs` and flasher 1.0.14+ boot_a/booti):
  `panic=20 softlockup_panic=1 softlockup_all_cpu_backtrace=1
  hardlockup_all_cpu_backtrace=1 hung_task_panic=1
  rcupdate.rcu_cpu_stall_timeout=30 sysrq_always_enabled`.
- Runtime overrides in `/etc/sysctl.d/90-zte-kernel-debug.conf`:
  `kernel.sysrq=1`, `kernel.panic=20`, hung-task 30 s + panic,
  soft/hard-lockup panic + all-CPU backtrace.
- Capture paths: TTL serial `console=ttyS2,115200`; ramoops pstore
  (`reserved-memory/ramoops@110000`, console-size 512 KiB, pmsg enabled) is
  copied by `systemd-pstore` on the next boot to
  `/var/lib/systemd/pstore/console-ramoops-0` (and `pmsg-ramoops-0`), or read
  live at `/sys/fs/pstore/`. A panic auto-reboots after 20 s so pstore can be
  read without a power cycle.
- To stop automatic panic/reboot while keeping pstore: set
  `kernel.panic=0 hung_task_panic=0 softlockup_panic=0 hardlockup_panic=0` in
  `/etc/sysctl.d/90-zte-kernel-debug.conf` and `systemctl restart systemd-sysctl`
  (or remove the panic args from the boot cmdline). Trigger a manual dump over
  TTL with SysRq (`w` blocked tasks, `t` all task stacks, `l` all CPU stacks);
  `/proc/sysrq-trigger` also works if the system still responds.
- Automatic log preservation without serial:
  - `rootfs/etc/systemd/journald.conf.d/90-zte-persistent.conf` overrides
    Armbian's `Storage=volatile` with `Storage=persistent`, `SyncIntervalSec=2s`,
    `SystemMaxUse=256M`; kernel printk logs reach `/var/log/journal` within
    ~2 s, so they survive a hard power-off.
  - `rootfs/etc/systemd/system.conf.d/90-zte-watchdog.conf` sets
    `RuntimeWatchdogSec=60s` (+ `RebootWatchdogSec=2min`) on the RK3568 DW
    watchdog `/dev/watchdog` (`watchdog@fe600000`, `CONFIG_DW_WATCHDOG=y`).  If
    PID1/kernel stops responding, the SoC resets at ~60 s; 60 s > hung_task
    30 s + panic=20 so software panic dumps finish first.  pstore survives the
    warm reset.
  - `rootfs/usr/local/bin/zte-crash-collect.sh` + enabled
    `zte-crash-collect.service` run at each boot after `systemd-pstore.service`
    and archive to `/var/log/zte-crash/<timestamp>/` (latest symlink at
    `/var/log/zte-crash/latest`):
    `pstore-saved/console-ramoops-0` + `pmsg-ramoops-0`, `pstore-live/`,
    `prev-boot-kernel.log` (`journalctl -b -1 -k`), and
    `prev-boot-journal-tail.log`.  Only the 5 newest archives are kept.
  - After a freeze/reboot, inspect via SSH (no serial needed):
    `ls -lt /var/log/zte-crash/`, `cat /var/log/zte-crash/latest/prev-boot-kernel.log`,
    `cat /var/log/zte-crash/latest/pstore-saved/console-ramoops-0`,
    `journalctl -b -1 -k`.  Wait at least ~60 s after a freeze so watchdog/panic
    can auto-reboot (preserving pstore); if you power off sooner, persistent
    journal still has the last ~2 s of kernel logs.
