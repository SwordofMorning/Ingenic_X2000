# 烧录说明（Darwin_X2000_V2.1.1 SPI-NAND & x2000_minilite eMMC）

> **说明**：第 0–7 节针对 `darwin_v211`（SPI-NAND）；**`x2000_minilite`（A-PCB-MB-TSIN01 / 64 GB eMMC）请直接参见[第 8 节](#8-x2000_minilite64-gb-emmc烧录与台架上电说明)**（交付物位于 `build/release/x2000_minilite/`，含一键配置 `vot_x2000h_minilite.cfg` 与 `partitions.tab`）。

## 0. 交付物

`./build.sh release` 生成 `build/release/darwin_v211/`：

| 文件 | 分区 | 说明 |
|------|------|------|
| `u-boot-spl-pad.bin` (24 KB) | uboot | SPL + U-Boot（SFC NAND 启动）。**启动参数在本文件里**，换 rootfs 类型必须一起重烧 |
| `xImage` (~5 MB) | kernel | 5.10.186 内核（君正私有格式，**不能**用 uImage 代替） |
| `rootfs.ubi` (~42 MB) | rootfs | **可写根文件系统**（UBIFS in UBI，卷名 `rootfs`，autoresize）。当前产品用这个 |
| `rootfs.ubifs` (~41 MB) | — | UBI 内层镜像，仅在自己 ubinize / 手工写入时需要 |
| `rootfs.squashfs` (~30 MB) | rootfs | 只读回退方案（需配套旧的 `rootfstype=squashfs ro` 启动参数） |
| `md5sum.txt` / `notes.txt` | — | 校验与构建记录 |

> 启动参数由 u-boot 生成（见 `configs/uboot/darwin_v211/include/configs/x2000_base_common.h` 覆盖）：
> `ubi.mtd=rootfs root=ubi0:rootfs rootwait rootfstype=ubifs rw`。
> 因此 rootfs 分区需要 ≥64 MB（镜像 42 MB + 运行期写入余量）。

## 1. 烧录工具（不在 SDK 内）

```bash
# Ubuntu 版（厂商 FTP；该账号是厂商文档页公开的下载账号）
wget ftp://szingenic:hq7Wy0gws@ftp.ingenic.com.cn/DevSupport/Tools/USBBurner/cloner-latest-ubuntu.tar.gz
tar xzf cloner-latest-ubuntu.tar.gz && cd cloner-* && sudo ./cloner
```

Windows 版把 `-ubuntu.tar.gz` 换成 `-windows.zip`（需先装驱动）。

## 2. cloner 操作步骤

1. **INFO → 选择板级**：x2000 + nand。
   ⚠️ **DDR 选项必须选 X2000H（512 MB）**。X2000 / X2000E / X2000H 是 pin 兼容的，
   差异只体现在烧录工具的 DDR 参数上；选错会导致内存只认到 128 MB。
2. **SFC 面板 → 设定分区**：偏移 / 大小 / 名称，与 `device/NAND_LAYOUT.md` 第 2 节一致
   （默认 `uboot 1M` / `kernel 8M` / `rootfs 40M` / `data` 其余）。
3. **选择镜像文件**：uboot → `u-boot-spl-pad.bin`；kernel → `xImage`；**rootfs → `rootfs.ubi`**。
4. **OPS → 选存储器类型**：nand flash 选 `SFC_NAND`（nor 选 `SFC_NOR`）；
   rootfs 分区的 `Manage_mode` 必须是 **`MTD_MODE`**（裸分区写入）——UBI/UBIFS、squashfs 都要求这样，
   否则内核挂载会报 `No filesystem could mount root`。
5. **开始烧录**：点击"开始"后，**按住开发板 BOOT 键不放 → 再按 Reset（或重新上电）**。
6. 首次/全量烧录建议勾选"全部擦除"；擦除阶段耗时较久属正常。

## 3. 串口

- 波特率 **3000000 8N1**（无流控），串口芯片 **CH343**（驱动在
  `vendor/doc/.Markdown/开发使用说明/CH343串口驱动安装/`，或 `make && sudo make load`）。
- 本板 log 口为 **uart2_pd**（厂商 `testlist` 记录：`darwin_x2000_v2.1.1: x2000h + nand, uart2_pd`）。
- 开发阶段若看不到内核打印：`dmesg`；或去掉 u-boot 的 `ARG_QUIET`（见厂商 FAQ）。

## 4. 上电后自查

```sh
cat /proc/meminfo | head -2      # X2000H 应看到 ~500 MB（已开启 CONFIG_HIGHMEM）
cat /proc/mtd                    # NAND 分区表（见 device/NAND_LAYOUT.md）
uname -a                         # 应显示 5.10.186
lsmod | head                     # 驱动模块（bcmdhd 等）
ifconfig -a                      # wlan0 是否出现（WiFi 见 docs/）
cat /etc/init.d/S4*wifi*         # 无线启动脚本
```

## 5. 已知注意事项

- 本仓库使用**厂商默认分区**，未启用君正 A/B OTA（`OTA=n`，见 `products/darwin_v211.conf`）。
- 出厂镜像里还有 `userdata.ubifs`（data 分区镜像）；当前构建产出 `rootfs.squashfs`（只读回退）
  与 `rootfs.ubifs` + `rootfs.ubi`（**烧录用后者**），`userdata.ubifs` 尚未生成，
  若需要可写数据分区的镜像，再按厂商 `ubi` 相关配置生成（`APP_br_ubi_*`）。
- 若烧录后只能看到 u-boot 打印：八成是把 `uImage` 当 `xImage` 烧了，或 kernel 偏移设错。
- 只改了 rootfs 时**只烧 `rootfs.ubi` 即可**（u-boot 与内核未变）；全量重烧见第 0 节的三个文件。

## 6. 登录板端（出厂账号 root / cdjp123）

- 出厂账号：**用户名 `root`，口令 `cdjp123`**。真源是 `products/darwin_v211.conf` 的
  `ROOT_PASSWORD`；改完重新 `./build.sh fs` 并重烧 `rootfs.ubi` 即可。
  镜像里存的是 SHA-512 哈希（`/etc/shadow`，`0600 root:root`），**串口与 SSH 共用同一套账号**。
- 串口：见第 3 节（3000000 8N1）。串口是唯一的"救砖"入口，建议先接好再烧录。
  注意当前 `etc/inittab` 的串口是 `respawn:-/bin/sh`，**不要求登录**（直接就是 root shell）。
- 网络：`wlan0` 用 `S60WiFi connect <ssid> [pwd]` 联网（见 `docs/bringup_v211_fixes.md` 第 11 节），
  或 USB 网络直连（NCM 链路 `usbncm0` 是 169.254.9.168，见第 7 节）。板子能 ping 通说明网络层没问题。
- SSH：镜像内是 buildroot 的 **OpenSSH**（`sshd` + `ssh-keygen`），由我们自己的 `S80SSH` 管理
  （不再使用 buildroot/vendor 的 `S50sshd`，原因见 `docs/bringup_v211_fixes.md` 第 14.12 节）；
  认证方式为**口令**（`PubkeyAuthentication no`，板上不需要放任何密钥）：

  ```sh
  ssh root@<板子IP>        # 口令 cdjp123
  ```

- 排错与自检（都走 S80SSH）：
  - `/etc/init.d/S80SSH status`：进程、22 端口监听、主机密钥是否**可用**、配置权限、
    privsep 目录属主、root 口令状态，一次全给；
  - 主机密钥坏了（历史故障：文件是 0 字节）不用手敲命令：`/etc/init.d/S80SSH keys` 重建；
  - 起不来时 `/etc/init.d/S80SSH debug` 前台跑并打印 sshd 的完整调试输出。
  历史排查记录见 `docs/bringup_v211_fixes.md` 第 12/13 节，脚本整合见第 14.12 节。

## 7. USB 直连：MTP 与 RNDIS

- 两个 USB 口别插错：**Type-C = 只供电**，**Micro-USB&Download = 数据/烧录口**
  （厂商《x2000H Darwin v2.0 快速上手》第 5 节）。进烧录模式：按住 BOOT_KEY，再按一下 RST_KEY 后松手。
- **MTP**（插上即用）：Windows 资源管理器里出现设备（名字 `VOT X2000 Board`），存储就是可写的
  `/usr/data`（ubi 数据分区）。不需要装驱动，也不需要 INF。
- **RNDIS**（USB 网卡，板子是 `192.168.8.168/24`）：
  - Windows 侧应出现 "Remote NDIS Compatible Device"（设备管理器 → 网络适配器）；
    `ipconfig` 会拿到 `192.168.8.100-149`（板子的 udhcpd 分配），`ping 192.168.8.168` 应通。
  - 认不到时：设备管理器勾"显示隐藏的设备"，卸载"未知设备"/旧实例后再插拔（换过序列号的板子
    会被当成新设备重新读描述符）；兜底可给该网卡配静态 IP `192.168.8.50/24`，
    或安装内核自带的 `Documentation/usb/linux.inf`。
  - 板端自查：`/etc/init.d/S70USB status`（会打印 os_desc 状态、compatible id 与 usb0 的 rx/tx 包数；
    rx 长期为 0 说明主机还没挂上 RNDIS 驱动）。
- 为什么以前只有 MTP 能用、RNDIS 认不到：见 `docs/bringup_v211_fixes.md` 第 14 节（缺 Microsoft OS 描述符）。
- **CDC-NCM 是默认链路**（Windows 11 / Linux / macOS），板子固定 `usbncm0 = 169.254.9.168/16`，
  不给 DHCP：主机在无 DHCP 时会自己分配一个 `169.254.x.x`（APIPA），两边同一个 /16 直接互通。
  **Windows 侧看到 `Autoconfiguration IPv4 Address 169.254.x.x` 就是正常状态**，不要去给它配静态 IP。
  Windows 上直接 `ping 169.254.9.168`、`ssh root@169.254.9.168` 即可。
- **主机上看不到任何 USB 设备时，先看线和口**（2026-09-29 现场踩过两次）：
  - 板端自查一句就够：`/etc/init.d/S70USB status`，或直接看
    `cat /sys/class/udc/13500000.otg/state` —— 显示 `not attached` 就是"控制器没看到主机的 VBUS/会话"，
    和驱动、描述符、MTP 全都无关；
  - 已知的两个物理原因：**用了 USB 延长线**（信号/供电劣化，实测直接把设备"弄没"）、
    烧录后数据线没插回 `Micro-USB&Download` 口（cloner 用的也是这个口）；
  - 换一根短的数据线、直插主机（台式机建议后置口）就能恢复；S70USB 现在会在启动时把结论直接打到控制台
    （`host attached (state: ...)` 或 `WARN: no host on the Micro-USB&Download port - check the cable`）。
- 板端→主机的 `ping` 可能不通，这是 Windows 防火墙默认丢弃入站 ICMP，不代表链路有问题：
  判断链路更可靠的依据是 ARP 是否解析（`cat /proc/net/arp`，`usbncm0` 上应能看到主机的
  `169.254.x.x` 与其 MAC）以及网卡收发计数是否在增长。

---

## 8. `x2000_minilite`（64 GB eMMC）烧录与台架上电说明

### 8.1 交付物与 Cloner 配置（`vot_x2000h_minilite.cfg`）

`./build.sh all && ./build.sh release` 生成 `build/release/x2000_minilite/`：

| 文件 | GPT 分区 / 偏移 | 镜像大小 | 说明 |
|------|-----------------|----------|------|
| `vot_x2000h_minilite.cfg` | — | ~3 KB | Windows Cloner `2.5.43` 专用配置（CRLF，12 条 `policy` 与 `partitions.tab` 100% 对齐，`LPDDR3_NK6CL256M16DKX-H1` 512 MB，`uart3_pc` `115200`，`ops="6,2,0"` 写 eMMC UDA） |
| `u-boot-with-spl-mbr-gpt.bin` | `0x0`（MBR+GPT+`xboot`） | ~287 KB | 含 Protective MBR、15 分区主 GPT、SPL（早启解锁 `BQ25798 REG10=0xA8` `12V VAC_OVP`）与 U-Boot |
| `logo.img` | `logo`（`0x1000000`） | 2 MB | 开机 Logo（零填充至 2 MB） |
| `misc.bin` | `misc`（`0x1800000`） | 64 KB | 3 域 A/B 启动控制块（出厂默认 Slot A 就绪） |
| `xImage` | `kernel_a`（`0x2000000`） | ~5.1 MB | Linux 5.10.186 内核镜像 |
| `rootfs.ext4` | `rootfs_a`（`0x3000000`） | 128 MB | 可写 ext4 根文件系统（`root` / `cdjp123`） |
| `app.ext4` | `app_a`（`0x13000000`） | **32 MB**（GPT 256 MB） | 出厂紧凑镜像；首次启动由 `S20mount` 调用 `/sbin/resize2fs` 自动无损扩容至 **256 MB** |
| `resource.ext4` | `resource_a`（`0x33000000`） | **32 MB**（GPT 256 MB） | 出厂紧凑镜像；首次启动自动扩容至 **256 MB**（若出厂全盘空 `0x00`/`0xFF` 且无已确认回退槽，亦自动格式化为 ext4 挂载） |
| `manufacturer.ext4` | `manufacturer`（`0x53000000`） | 16 MB | 产线标定/持久化配置分区 |

> **为什么 `app.ext4` / `resource.ext4` 默认打包为 32 MB？**
> Windows 版 `cloner-2.5.43` 的 `core.exe` 为 32 位进程（2 GiB 虚拟地址上限）。开启 `read_back_chk=1` 连续烧录两个 256 MB 空镜像会在第 7 项 `resource_a` 触发 `malloc` 堆耗尽并秒报 `"0:0:6:7:INIT ERR;"`。缩减为 32 MB 后，全量烧录总载荷从 **~664 MiB 降至 ~216 MiB（-67%）**，彻底消除 `INIT ERR` 并大幅缩短产线烧录耗时；后续若构建阶段 `/app` 或 `/resource` 实际文件超过 32 MB，`scripts/pack_images.sh` 会自动按需增大镜像直至 256 MB GPT 分区上限。

**Cloner 烧录步骤**：
1. 将 `build/release/x2000_minilite/` 全部文件拷贝至 Windows 目录 `D:\_Workspace_\07_ingenic\image\x2000_minilite\`（或将 `vot_x2000h_minilite.cfg` 拷入 Cloner `configs\x2000\` 并在 GUI `POLICY` 页统一修改镜像目录）。
2. 打开 Cloner 加载 `vot_x2000h_minilite.cfg`，点击 **Start**。
3. **进入 USB 烧录模式**：按住 **`SW2`（MENU 键）** 不放，通过 `USB_VA` 板 Type-C 口（`JP1`）连接电脑并上电，识别到设备开始 `boot` 阶段后松开 `SW2`。

### 8.2 台架稳压源供电规范（`CON9` vs `CON8`）与按键开机（`SW4 >= 3s`）

`A-PCB-JK-THG02-USB_VA` 板提供两路电池输入，硬件特性截然不同：

- **外置 18650 电池仓接口 `CON9`（`VBAT_OUT` → `BQ25798` `Pin 8 VAC2`，经背靠背 `Q5/Q6` 供电）**：
  - `BQ25798` 硬件上电复位（POR）默认 **`VAC_OVP = 7.0V`（实测触发带 `6.7V – 7.3V`）**，仅当 BootROM 加载 SPL 执行 `spl_board_init()` 首条指令写入 `REG10 = 0xA8` 后才切换为 `12V VAC_OVP`。
  - **台架稳压源接 `CON9` 冷启动时必须设为 `< 6.7V`（推荐 `6.5V`，范围 `6.4V – 6.6V`）**！切勿直接设在 `7.0V`（否则在进入 SPL 前即落入 `6.7V – 7.3V` OVP 区间导致 `ACDRV2` 拒开或负载跳变关断 `PWR_SYS`）。SPL 启动后即可正常承受最高 `8.4V` 的双节锂电电压。
- **内置 16340 电池座 `CON8`（`BAT_IN` → `Q9` Ship FET → `BQ25798` `BAT1/2`）**：
  - 走内部电池直通路径，**不受 `7.0V` `VAC_OVP` 限制**，稳压源可直接设定 **`7.4V – 8.4V`（推荐 `7.6V – 8.0V`）**。
- **开机按键 `SW4`（PWR 键）长按 `>= 3 秒`**：
  - 转接板 `BT1` 纽扣电池维持 X2000 RTC 域，Cloner 烧录断电后芯片自动进入掉电休眠（`HCR.PD = 1`，`RTC_PWRON = 0V`）；在首次启动 SPL 将 `RTC_HWFCR` 固定为 `1000 ms` 前，硬件 `HWFCR` 上电随机值最长可达 `2.0s`。**首次按 `SW4` 开机请持续按住至少 `3 秒`**，待电源轨完全锁存后再松手。

### 8.3 调试串口接线（`USB_VA CON5` `ARM调试接口`，`115200 8N1`）

- 物理接口：`A-PCB-JK-THG02-USB_VA` 板 **`CON5`**（`wafer0.8mm 4P H`，经 `U1 MS4553S` 双向隔离器连接核心板 X2000 `UART3` `PC26/PC25`）。
- 串口参数：**`115200 8N1`，无硬件流控**（注意：`x2000_minilite` 波特率固定为 **`115200`**，并非 `darwin_v211` 的 `3000000`）。
- **`CON5` 引脚定义与接线**（600-DPI 原理图 `A-PCB-JK-THG02-USB_VA.pdf` p.3 核对确认；注意与旧款 Hi3556/Hi3559 Mini-Lite 调试线相比 **Pin 1/2 TX/RX 已对调**，旧线直接插会出现 0 字节无输出）：

| `CON5` 引脚 | 原理图网络名 | 方向（相对单板 X2000） | 宿主机 USB-TTL 接法 |
|-------------|--------------|------------------------|---------------------|
| **Pin 1** | `UART_TX`（← `DEBUG_UART0_TX` ← `PC26`） | 单板 **TXD 输出** | 接 USB-TTL **`RXD`** |
| **Pin 2** | `UART_RX`（→ `DEBUG_UART0_RX` → `PC25`） | 单板 **RXD 输入** | 接 USB-TTL **`TXD`** |
| **Pin 3** | `GND`（与固定焊盘 `5=P1`、`6=P2` 共地） | 信号地 | 接 USB-TTL **`GND`** |
| **Pin 4** | `3V3`（受 `PWR_SEQ0` 控制的系统 `3.3V`） | 板载电源输出 | **悬空 NC（严禁接 USB-TTL 的 VCC！）** |

- **免串口快速验活**：正常开机进入 Linux 后将 USB Type-C（`JP1`，不按 `SW2`）直插电脑，默认以 **`rndis_uvc`** 复合模式枚举出 **`Mini-Lite`**（`VID=0x1D6B, PID=0x0141`：RNDIS 虚拟网卡 `usb0` **`192.168.8.168/24`**，主机通过 `udhcpd` 自动获取 `192.168.8.20–100` + UVC 960×720 摄像头 `/dev/video0`），可直接 `ssh root@192.168.8.168`（口令 `cdjp123`）。如需切换至 MTP / ADB / CDC-NCM（`192.168.9.168/24`）/ CDC-ACM 等模式，使用 `/etc/init.d/S85USB` 或 `/usr/bin/uvc_ctl`。



