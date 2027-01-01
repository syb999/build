# ZTE W600E5G 一键刷机工具 — Windows 静态版（x64）

`zte-w600e5g-flasher-win.exe` 是 ZTE W600E5G 笔记本刷机工具的 Windows 原生版本：
纯 C + Win32 GUI，静态链接，不依赖 GTK/Qt/Python/X11，目标机不需要安装任何运行库
（只使用 Windows 自带的 UCRT/Win32 系统 DLL）。

## 使用方法

1. 程序已内嵌 requireAdministrator manifest，正常双击会弹 UAC（点“是”即可）；
   即使某些启动器忽略了 manifest，程序启动时也会检测 token 并自动用 `runas`
   重新拉起自己，不再在点“写入 U 盘”时用权限检查误拦住。若 UAC 被拒绝，写卡会
   直接尝试打开 PhysicalDrive 并给出具体 Windows 错误码（错误 5/32 等）。
2. 选择固件镜像（`.img`），需要的话可选择自定义开机 Logo（1920×1080、24 位、
   未压缩 BI_RGB BMP，≤8 MiB；程序会自动校验并转成厂商格式）。镜像和 Logo
   文件路径支持中文/中文目录（程序内部用 UTF-16 宽字符打开文件）。
3. 选择目标 U 盘/TF 卡（只列出 USB/可移动磁盘，自动排除系统盘；显示型号和
   实际容量 GB，容量通过磁盘容量 IOCTL 读取，不依赖盘符）。
4. 点 **写入并准备 U盘/TF卡**（会擦除该卡全部数据），或对已写好镜像的卡点
   **仅准备已刷好的卡**。程序会把卡 bootfs 的 `uInitrd` 改写为 `UINITRD2`
   （注入串口代理、自定义 Logo 和设备端 boot_a 生成脚本），**不会写笔记本 eMMC**。
5. 如果 TTL 串口下拉框没有出现 COM 口：Windows 不自带 CH340/CH341 驱动。
   程序界面有 **安装 CH340/CH341 驱动** 按钮（exe 已内嵌 WCH 官方 CH341SER
   驱动，调用 `pnputil /add-driver CH341SER.INF /install` 安装并重新扫描）。
   也可以手动安装压缩包里的 `drivers\CH341SER\CH341SER.INF`，或运行官方
   `drivers\CH341SER_official_4.0.zip` 里的 `SETUP.EXE`。
6. 把卡插入笔记本，接好 TTL（CH340 串口，115200 8N1），选择对应 COM 口，关机后
   点 **一键引导到U盘启动**，再按笔记本电源键。程序会自动发 Ctrl+C 进入 U-Boot，
   执行 `usb reset / usb storage / fatload / booti`（加载 `UINITRD2`），并等待
   `ZTE_AGENT_READY`。
7. 确认 U 盘系统启动后，点 **写入笔记本 eMMC**：程序先做只读预检，通过后由卡内
   代理自动合并 p19+p20（如需要）、备份 boot_a、复制 rootfs、resize、写入并
   SHA256 校验 boot_a / 自定义 Logo 分区 p17，最后重启到 eMMC。
   **仅更新 Logo** 只重写 p17，不复制 rootfs、不改 boot_a。

## Windows 版与 Linux 版的实现差异

- 写卡/读卡直接使用 Win32 PhysicalDrive 原始扇区访问（内置 FAT16 读取/写入），
  不依赖 Windows 盘符挂载，也不会被多分区 U 盘限制。
- Windows 无法直接写 ext4 rootfs，因此卡准备阶段不直接往 rootfs 注入文件，而是：
  1. 生成 `UINITRD2`（在原 `uInitrd` 的 gzip cpio 里追加 init-bottom 脚本和
     `/zte-flasher-hook/` 下的串口代理、systemd unit、
     `zte-mkbootimg.py`）；**自定义 Logo 不嵌入 initrd**，而是作为 FAT 根目录的
     `CUSTOM.BMP` + `LOGO.TXT` 单独存放（`LOGO.TXT` 写 custom/default）。
     原因：把 6.2MB 的 BMP 塞进 initrd 会让 UINITRD2 变成约 23.7MB，实测原厂
     U-Boot `booti` 在打印 `Starting kernel ...` 后立即重启；只注入脚本的
     UINITRD2 约 20.05MB，与原始 uInitrd 大小相当，能正常引导。
  2. 卡启动时 initramfs 的 init-bottom 脚本把上述文件复制进 card rootfs
     （仅当内核命令行 `root=/dev/sd*` 时执行）；卡内串口代理启动后，如果
     `/boot/LOGO.TXT` 是 custom 且 `CUSTOM.BMP` 存在，会把它复制到
     `/root/recovery/logo_custom.bmp`，再生成 boot_a / 写 p17。
  3. 卡内代理启动后用 Python 脚本从卡 `/boot` 分区现场生成
     `/root/recovery/boot_a_armbian.img`（160MiB，与 Linux 版逐字节一致，已
     对比默认 Logo/自定义 Logo 两种输出 SHA256 完全相同），然后再输出
     `ZTE_AGENT_READY`。
- 因此 Windows 准备好了的卡，第 3 步必须用**本 Windows 工具**引导（它加载
  `UINITRD2`）；用 Linux 版工具第 3 步仍会加载原 `uInitrd`，不会注入代理。
  如果卡是 Linux 工具准备的，Windows 工具第 3 步会因为找不到 `UINITRD2` 失败，
  请用 Windows 工具重新执行第 2 步，或者继续用 Linux 工具完成。
- 卡内系统需要 `python3` 来生成 boot_a；Armbian jammy XFCE 镜像默认带 python3。

## 日志与排错

- 日志文件：`%TEMP%\zte-w600e5g-flasher-win.log`（界面下方也实时显示）。
- 写盘顺序：先锁定/卸载卷并清除目标盘旧分区表，再写镜像 1 MiB 之后的主体（此时目标盘上
  没有有效分区表，Windows 不会中途挂载新分区或旧卷），接着直接对 bootfs 打 FAT 补丁
  （UINITRD2），最后才写前 1 MiB 的 GPT/引导头。这样避免 Windows 在看到 GPT/旧卷后立即
  挂载卷，导致后续 WriteFile 报错误 5（Access Denied）。
  日志会记录匹配到的 U 盘卷、锁定/卸载结果、镜像 bootfs 偏移等，便于定位。
- 写卡前请关闭打开该 U 盘的资源管理器窗口/杀毒扫描；如果提示无法锁定/卸载卷，按提示关闭占用后重试。
- 一键引导前请确认：卡已插在笔记本 USB 口、TTL 接好、**笔记本已关机**；先点
  “一键引导到U盘启动”按钮，再按电源键（如果先按电源键，U-Boot 可能已经自动
  从 eMMC 启动，程序会检测到并提示）。
- 界面日志按行显示（CRLF）；长等待时可用“停止/取消等待”按钮，或直接关闭窗口
  （写 U 盘过程中除外）。如果程序检测到系统已经开始启动而非进入 U-Boot，会
  立即中止并提示检查 TTL 接线（模块 TXD→笔记本 RX、RXD→笔记本 TX、GND 共地）。
- 启动后若提示 `Serial Getty on ttyS2` 而没有 `ZTE_AGENT_READY`，说明卡没有
  经过本工具准备（或旧版准备），请重新执行第 2 步。

## 构建

在 Linux 主机用 llvm-mingw 交叉编译：

```bash
cd config/boards/zte-w600e5g/host/win
LLVM_MINGW=/home/oem/opt/llvm-mingw/llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64 ./build_win.sh
```

生成 `zte-w600e5g-flasher-win.exe`（PE32+ GUI，静态 UCRT）。
`gen_embed.py` 会把 `agent/zte-serial-agent.sh`、`agent/zte-serial-agent.service`、
`agent/zz-zte-agent`、`zte-mkbootimg.py` 嵌入 exe；修改这些文件后需重新构建。
`zlib/` 为 zlib 1.2.11 源码子集（静态编译）。
