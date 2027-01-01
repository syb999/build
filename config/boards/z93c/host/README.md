# Sunniwell Z93C 主机端分步刷机工具（纯 C / X11）

`sunniwell-z93c-flasher` 是运行在 Linux 主机上的纯 C + Xlib/Xft GUI 程序，不依赖
GTK/Qt/Python。针对 **Sunniwell Z93C（RK3568B2 一体机，4GB/32GB eMMC，23 寸 LVDS
1920x1080，TTL 1500000 8N1）**，沿用 W600E5G 刷机工具的分步安全流程。

## 步骤

1. **固件镜像**：点 `选择镜像...` 选 Armbian `.img` / `.raw`（内置文件选择器，
   支持 `~/桌面`/`~/下载`/`~/文档` 等中文路径；主路径框可直接编辑）。可选自定义开机 Logo：点右上角 `开机 Logo：原厂默认` 打开文件选择器选择
   任意分辨率的未压缩 **24 位/32 位 BMP（BI_RGB）**（例如 1920×1080），工具会自动
   双线性缩放为 1280×720 24 位 BMP（RSCE 要求）；`恢复默认` 退回原厂中国移动云电脑 Logo。
   自定义 Logo 会保存到卡内 `/root/recovery/custom_logo.bmp`，并写入 160MiB boot
   镜像的 RSCE 资源（logo.bmp / logo_kernel.bmp），刷入 eMMC p7 后生效；不写 p15
   （原厂 p15 为空）。构建 boot 镜像时会自动给 DTB 的 `&lvds` 补上 U-Boot 需要的
   `dual-channel;` 属性（旧镜像 DTB 只有 `rockchip,dual-channel` 时也能正常显示）。
2. **目标 U 盘/TF 卡**：只列 USB/可移动 `sdX`，自动排除系统盘，不显示 eMMC。
   - `写入并准备 U 盘/TF 卡`：写镜像，构建 Z93C 160MiB Android boot v2 镜像
     （`Image + raw gzip initrd + rk3568-z93c.dtb`，cmdline
     `root=/dev/mmcblk0p17 console=ttyFIQ0,1500000`），并向卡 rootfs 注入一次性
     串口代理 `z93c-serial-agent`（屏蔽 `serial-getty@ttyFIQ0`）。
   - `仅准备已刷好的卡（不重写）`：只重新生成 boot 镜像并注入代理。
   - 不写一体机 eMMC、不改原厂 boot chain。
3. **TTL 串口与引导 U 盘启动**：连接 TTL（CH340，**1500000 8N1**，`/dev/ttyUSB0`），
   卡插入一体机，关机后点 `一键引导到 U 盘启动`，再按一体机电源键。程序通过
   `Ctrl+C` 进入 U-Boot `=>`，执行 `usb reset / usb storage / fatload / booti`，
   等待卡内代理输出 `Z93C_AGENT_READY`。只引导，不写卡/eMMC。
4. **写入一体机 eMMC（单独确认，自动合并 p7+p8）**：
   - 点击后二次确认，通过 TTL 发送触发口令；代理先做只读预检：
     - 根文件系统必须是 `/dev/sd*`，不能是 eMMC；
     - 卡内 `boot_a_armbian.img` 必须为 160MiB；
     - p17（userdata）容量 >= U 盘 rootfs，p7/p8/p17 未挂载；
     - p7+p8 必须是原厂布局（p7 start 51200 size 81920；p8 start 133120
       size 245760）或已合并布局（p7 start 51200 size 327680，p8 已不存在）；
     - 卡 rootfs 剩余空间 >= 400MB；工具齐全。
   - 原厂布局时：备份 GPT 到卡内 `/root/recovery/emmc_gpt_before_merge.bin`，
     备份原 p7 到 `bk_boot_prev.img`、原 p8 到 `bk_recovery_prev.img`；
     用 sgdisk 删除 p7/p8，新建 **p7 = 51200..378879（160MiB，名称 boot）**，
     p9..p17 编号不变。
   - 复制 rootfs 到 `/dev/mmcblk0p17`，`e2fsck + resize2fs` 扩展；
     写入并 SHA256 校验 `/dev/mmcblk0p7` 的 160MiB boot 镜像；自动重启进 eMMC。
   - 不修改 `uboot`、`trust`、`security`、`misc`、`vbmeta`、`p16 super`、`p15 logo`。
   - 单独的 `合并 p7+p8` 按钮：显式执行同样的合并+重装流程；普通 `写入`
     也会自动合并，若 p7 已合并则直接跳过 GPT 修改重装。
   - 需要重新执行第 2 步准备卡才能升级卡内代理（旧代理不支持 Z93C 分区）。
5. **仅更新开机 Logo（不重写系统）**：
   - 先在主机上关掉一体机、拔出 U 盘/TF 卡，选好目标自定义 BMP，点第 2 步
     `仅准备已刷好的卡（不重写）`：工具会把缩放后的 1280×720 Logo 保存到卡内
     `/root/recovery/custom_logo.bmp`，并注入新版串口代理与 Logo 修补脚本。
   - 卡插回一体机，用第 3 步 `一键引导到 U 盘启动` 进入卡系统。
   - 点 `仅更新开机 Logo`：代理先备份原 160MiB boot p7 到卡内
     `/root/recovery/bk_boot_prev.img`，再只把 `logo.bmp` / `logo_kernel.bmp`
     原地写入 eMMC `/dev/mmcblk0p7` 的 RSCE 并回读校验；**不改内核/initrd/DTB、
     不重写 rootfs、不重启**。断电重启后即可看到新 Logo。
   - 卡内的自定义 Logo 文件在下次第 2 步重新准备卡时更新；旧版卡内代理会提示
     missing-logo-helper，重新执行第 2 步即可升级。

## 冲突说明与安全

- Z93C 原厂 p7 boot 只有 40MiB，而 Armbian 6.1 内核 Image 约 44MiB，装不下；
  因此工具把相邻的原厂 `p8 recovery`（120MiB）合并给 boot，形成 160MiB p7
  （与 W600E5G 的 boot_a 160MiB 一致）。合并前会完整备份 GPT、p7、p8 到卡内
  `/root/recovery/`。恢复 Android 需用卡内备份恢复 GPT 及 p7/p8。
- 第一次务必先在第 3 步的 U 盘/TF 系统验证显示、网口、WiFi、USB，再点第 4 步；
  首次启动请在本机屏幕操作（代理占用 TTL ttyFIQ0，屏蔽 serial getty）。
- 代理在复制前删除自身 unit/flag，不会自动刷机，也不会在 eMMC 系统中再次运行。

## 编译 / 打包

```bash
cd config/boards/z93c/host
./build.sh              # 动态编译
./build.sh --static     # 全静态（跨发行版）
./package_deb.sh        # 生成 dist/sunniwell-z93c-flasher_1.0.1_<arch>.deb
STATIC=1 VERSION=1.0.1-static ./package_deb.sh
```

## 自检命令

```bash
./sunniwell-z93c-flasher --build-bootimg <bootfs目录> /tmp/z93c_boot.img [自定义任意分辨率24/32位BMP]
./sunniwell-z93c-flasher --dump-agent-script | sh -n
./sunniwell-z93c-flasher --dump-agent-unit
./sunniwell-z93c-flasher --dump-logo-helper > /tmp/z93c-logo-patch.py && python3 -m py_compile /tmp/z93c-logo-patch.py
```

## eMMC 分区对照（原厂 / 合并后）

```text
p1 security 4M   p2 uboot 4M    p3 trust 4M    p4 misc 4M
p5 dtbo 4M       p6 vbmeta 1M   p7 boot 40M -> 160M (合并 p8)
p8 recovery 120M -> 合并进 p7（原厂备份保留在卡内）
p9 backup 384M   p10 cache 1G   p11 metadata 16M
p12 baseparameter 1M  p13 swdevinfo 2M  p14 swdb 16M
p15 logo 16M（保持原厂） p16 super 3.04G（不动）
p17 userdata 约 24.5G -> Armbian rootfs + resize2fs
```
