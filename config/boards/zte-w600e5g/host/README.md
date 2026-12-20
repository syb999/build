# ZTE W600E5G 主机端分步刷机工具（纯 C / X11，支持动态/静态编译）

`zte-w600e5g-flasher` 是运行在 Linux 主机上的纯 C + Xlib/Xft GUI 程序，
不依赖 GTK/Qt/Python。默认 `./build.sh` 动态编译，兼容 Linux Mint 20/21/22、
Deepin 20.x、Ubuntu/Debian；如需跨发行版直接分发，可用 `./build.sh --static`
编译全静态版本（不依赖目标系统的 glibc/X11/Xft/fontconfig/zlib 动态库），
并可用 `STATIC=1 VERSION=1.0.7-static ./package_deb.sh` 生成静态 deb。

## 界面与操作（已拆分，按 1 → 2 → 3 → 4 顺序）

界面不再锁定分辨率，可自由调整窗口大小，最小 780×560；启动时按当前屏幕大小
自动选择窗口尺寸，小分辨率机器也能完整显示。

1. **固件镜像**：不写死任何镜像路径；点 `选择镜像...` 打开内置文件选择器：
   - 默认打开 `/home/<用户名>`（sudo 时通过 `SUDO_USER` 取实际用户，不会落到 `/root`）
   - 左侧快捷栏（主目录/桌面/下载/文档/根目录/媒体）按 XDG 用户目录配置
     `~/.config/user-dirs.dirs` 解析，兼容中文系统的 `~/桌面`、`~/下载`、`~/文档`，
     并回退到英文 `Desktop`/`Downloads`/`Documents`；不存在的目录自动禁用
   - 顶部路径框可直接输入/粘贴目录，按回车跳转；也可输入完整 `.img` 路径按回车选中
   - 支持 `主目录`、`/`、`上一级`、`上一页/下一页`、鼠标滚轮、`↑/↓` 选择、回车进入/选中、`Esc` 返回
   - 列表显示子目录和 `.img`/`.raw` 文件；也可直接在主界面路径框手动编辑路径，
     或用命令行 `--image /path/to.img` 指定。默认不自动选镜像。
   - 第 1 步右上角有 **`开机 Logo：默认天翼云`** 按钮：点它打开内置文件选择器
     选择自定义开机 Logo（`.bmp` 高亮），选好后按钮变成 `开机 Logo：自定义`，
     旁边的 **`恢复默认`** 按钮可切回天翼云 logo。自定义 Logo 会在下一次
     `写入并准备 U 盘/TF 卡` 或 `仅准备已刷好的卡` 时放入卡内
     `/root/recovery/logo_custom.bmp`（boot_a 里也会同步带上）。
   - 重要：厂商 U-Boot 实际从 eMMC 的 **logo 分区 `/dev/mmcblk0p17`** 读取开机
     Logo（该分区前 12.4MB 存两份 1920×1080 BMP：logo.bmp 和 logo_kernel.bmp），
     不是从 boot_a 的 RSCE 资源读取。因此第 4 步 `写入笔记本 eMMC` 在检测到
     自定义 Logo 时会先把原 32MB logo 分区备份到卡内
     `/root/recovery/bk_logo_prev.img`，再把两份 BMP 写入 p17 并做 SHA256 校验；
     未选自定义 Logo 时不碰 p17。
   - 已经刷好 eMMC、只想换 Logo：先让笔记本关机并拔出 U 盘/TF 卡（请勿在笔记本
     运行该卡时准备卡，会两边同时挂载损坏文件系统），在电脑上选中自定义 Logo
     并点 `仅准备已刷好的卡（不重写）`；插卡到笔记本，用第 3 步引导卡系统；然后
     点第 4 步新增的 **`仅更新 Logo`** 按钮（只写 p17，不复制 rootfs、不改
     boot_a），完成后重启笔记本即可。
   - 自定义 Logo 必须是 **1920×1080、24 位、未压缩 BMP（BI_RGB）**，文件不超过
     8 MiB；选择时会自动校验，不合格会弹出红色错误提示。刷机工具会自动把标准
     BMP（正高度/自下而上，或负高度/自上而下）统一转换为厂商 U-Boot/p17 需要的
     格式（高度 +1080、像素行自上而下），不会出现上下/180° 倒置。
     可用 GIMP 导出，或命令转换：
     `convert logo.png -resize 1920x1080! -type TrueColor BMP3:logo.bmp`。
2. **目标 U 盘/TF 卡**：只列出 USB/可移动 `sdX`，自动排除系统盘，不显示 eMMC。
   - `写入并准备 U 盘/TF 卡`：写入镜像，重读分区表，生成 eMMC 用 `boot_a`，
     并向卡 rootfs 注入**串口代理**（需要 sudo）。
   - `仅准备已刷好的卡（不重写）`：对你已经手动写好的卡只做挂载校验并注入
     `boot_a` 与串口代理，不重写镜像（需要 sudo）。
3. **TTL 串口与引导 U 盘启动**：
   - 提示：将刷好的 U 盘/TF 卡插入笔记本，接好 TTL，关机后点右侧按钮再按开机键。
   - `一键引导到 U 盘启动`：只通过 TTL 发送 Ctrl+C 进入 U-Boot，执行
     `usb reset / usb storage / fatload / booti` 引导卡系统；**不写卡、不写 eMMC**。
   - 引导后等待卡内串口代理输出 `ZTE_AGENT_READY`，界面显示“串口代理：就绪”。
4. **写入笔记本 eMMC（单独确认，自动合并 p19+p20）**：
   - 只有在第 3 步成功、U 盘系统已启动并验证后，点击才有效。
   - 点击后会弹出二次确认；确认后通过 TTL 向卡内代理发送触发口令，
     代理才执行：**若 p19（原 Android super，5GiB）仍存在且 p19/p20 布局为标准
     5G + 21.6G，先自动把原 GPT 备份到卡内 `/root/recovery/emmc_gpt_before_merge.bin`，
     删除 p19/p20 并新建编号 20、名称 `userdata`、范围 4831232..60620735 的
     26.6GiB p20，然后继续复制 rootfs 并 resize2fs 扩容；如果 p19 已被合并过则
     自动跳过 GPT 修改直接重装；如 p19/p20 布局异常则拒绝写入，不动 GPT/rootfs**；
     随后：备份原 `boot_a`（如选择了自定义 Logo，也备份原 logo 分区到
     `/root/recovery/bk_logo_prev.img`）→ 删除 fstab 的 `/boot` 行 → 复制 rootfs 到
     新 `/dev/mmcblk0p20` → `e2fsck` + `resize2fs` → 写入/校验 `/dev/mmcblk0p11`
     （`boot_a`）→ 如有自定义 Logo，写入/校验 `/dev/mmcblk0p17`（logo 分区，
     两份 BMP）→ 自动重启到 eMMC。GUI 检测到
     `Kernel command line: ... root=/dev/mmcblk0p20` 后显示完成。
   - **`仅更新 Logo`**：不复制 rootfs、不改 boot_a，只备份并把卡内自定义 Logo
     写入 `/dev/mmcblk0p17`，用于已经刷好 eMMC 后快速换开机 Logo。
   - **`合并 p19+p20`**：显式触发同样的“备份 GPT + 合并 p19+p20 + 重装”流程；
     与普通「写入笔记本 eMMC」的区别只是按钮更醒目，普通写入现在也会自动合并。
     如果已合并过（p20 已是 26.6GiB），会自动跳过 GPT 步骤只重装 rootfs。
     需要用本版本工具重新执行第 2 步准备卡以升级卡内代理。

注意：使用本工具准备的卡启动时，串口代理会占用 TTL 串口（屏蔽该卡的
`serial-getty@ttyS2`），因此首次启动设置请在笔记本本机屏幕/键盘完成；
如果只想手动通过 TTL 串口登录调试，请使用未准备的手动卡或 README 的手动流程。
代理不会自动刷 eMMC，必须由第 4 步按钮显式触发。

## 一键编译脚本

```bash
cd config/boards/zte-w600e5g/host
./build.sh
```

`build.sh` 会：

- 检测当前发行版和 `gcc/cc`、`make`、`pkg-config`
- 检测 `pkg-config` 的 `x11`、`xft`、`fontconfig`、`zlib` 开发包
- 缺少依赖时自动用 `apt-get`（Mint/Deepin/Ubuntu/Debian）或 `dnf/yum/pacman`
  安装；可用 `./build.sh --check` 只检查不安装/不编译
- 检查中文字体（缺失会尝试安装 `fonts-noto-cjk` / `fonts-wqy-microhei`，
  失败只警告，不影响编译）
- 默认动态编译 `./zte-w600e5g-flasher`，并确认不是静态可执行文件；
  加 `--static` 时执行全静态编译并确认 `ldd` 显示不是动态可执行文件

生成 deb 包：

```bash
# 动态包（目标系统上编译）
./package_deb.sh

# 全静态包（跨发行版；依赖仅 pkexec/polkit，不再依赖 libx11-6/libxft2/libfontconfig1/zlib1g）
STATIC=1 VERSION=1.0.7-static ./package_deb.sh
```

依赖包（Debian 系）：`build-essential pkg-config libx11-dev libxft-dev
libfontconfig1-dev zlib1g-dev`，推荐中文字体 `fonts-noto-cjk`。

运行（写卡/准备需要 root；TTL 引导和写 eMMC 只需串口权限）：

```bash
sudo ./zte-w600e5g-flasher
```

也可指定镜像（可选）和自定义开机 Logo（可选）：
```bash
sudo ./zte-w600e5g-flasher --image /path/to/Armbian-..._xfce_desktop.img
sudo ./zte-w600e5g-flasher --logo /path/to/custom_logo.bmp
```

## 安全边界

- 主机端只写界面选中的 `/dev/sdX`，拒绝系统盘、拒绝 `mmcblk0`/非 `sd` 设备；
  写卡前检查设备容量 >= 镜像大小并卸载目标卡分区；写后必须成功 `BLKRRPART`
  重读分区表，否则中止
- 准备卡只写该卡的 bootfs/rootfs 内的 boot_a 与代理文件；不碰笔记本 eMMC
- 第 3 步只发 U-Boot 命令引导，不写任何块设备
- 第 4 步必须由二次确认按钮触发；设备端再次校验 `p20`=20、`p11`=11、
  目标未挂载、boot_a 为 160MiB、p20 容量 >= rootfs 后才写
- 只写 `/dev/mmcblk0p11`（boot_a）、`/dev/mmcblk0p20`（userdata）；如显式选择了
  自定义开机 Logo，才额外写 `/dev/mmcblk0p17`（logo 分区，先备份原 32MB logo
  到卡内 `/root/recovery/bk_logo_prev.img`，再校验 SHA256）；`仅更新 Logo`
  模式更是只写 p17
- 不写 `uboot_a/b`、`trust_a/b`、`vbmeta_a/b`、`boot_b`、GPT、`p19 super`
- 写 eMMC 前自动备份原 boot_a 到卡内 `/root/recovery/bk_boot_a_prev.img`
- 不要在笔记本正从某张 U 盘/TF 卡运行时，把同一张卡插到电脑上执行“准备卡”
  （两边同时挂载会损坏文件系统）；准备卡前请先关掉笔记本并拔出卡
- 代理在复制 rootfs 前清理自身 unit、flag 与 `serial-getty@ttyS2` mask，
  并删除旧版本可能遗留的 `auto_emmc_install` / `zte-auto-emmc-install` 文件，
  因此复制到 eMMC 的系统不会再次自动运行代理
- 中途失败仍可用 TTL 从 U 盘/TF 启动救援；原厂 boot chain 从未修改

## 自检命令

```bash
./zte-w600e5g-flasher --build-bootimg <bootfs目录> /tmp/boot_a.img
./zte-w600e5g-flasher --build-bootimg <bootfs目录> /tmp/boot_a.img /path/to/custom_logo.bmp
./zte-w600e5g-flasher --dump-agent-script
./zte-w600e5g-flasher --dump-agent-unit
```

`--build-bootimg` 的第 4 个参数可选：给定时使用该自定义 BMP 替换 `logo.bmp` /
`logo_kernel.bmp`（仍会做 1920×1080 24 位 BMP 校验）；不给时使用 bootfs 中的
`zte-logo.bmp.gz`。不带自定义 Logo 时生成结果与旧版逐字节一致。

已验证：boot_a 与内核 `scripts/mkbootimg` 输出逐字节一致（含由
`<bootfs>/zte-logo.bmp.gz` + 内核 DTB 生成的 4 项天翼云开机 logo/DTB RSCE second 阶段；
RSCE 必须包含 `/rk-kernel.dtb` 和 `rk3568-w600e5g#_saradc_ch1=853#_saradc_ch4=955.dtb`
两项，否则原厂 U-Boot 报 `Failed to load DTB, ret=-19` 并无法启动；只含 logo 时没有
second 阶段会报 `No file: logo.bmp` / `failed to display uboot logo`）；
代理脚本通过 `sh -n`；
界面在 1024×600（944×560 窗口）和 1366×768（1080×668 窗口）下截图检查无裁切，
窗口可缩放；`build.sh --check` 和 `./build.sh` 依赖检查+动态编译通过。
完整硬件刷机流程需在实机 + U 盘/TF + TTL 下执行。
