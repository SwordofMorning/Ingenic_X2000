# 烧录说明（Darwin_X2000_V2.1.1 / X2000H / SPI-NAND）

> **说明**：本文档针对默认产品 `darwin_v211`（SPI-NAND）；`x2000_minilite`（64 GB eMMC）交付物位于 `build/release/x2000_minilite/`（分区表见同目录 `partitions.tab` 与 `docs/target/TODO_X2000_MINILITE_PORTING.md`）。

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


