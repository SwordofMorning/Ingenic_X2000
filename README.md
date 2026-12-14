# X2000 SDK 仓库（Ingenic Darwin 5.10 / X2000H / 多产品隔离沙箱）

本仓库把君正 X2000 的 BSP 从"压缩包 + 手动解压 + 手动配置"变成一个**可以直接 clone（含 Git LFS）、一条命令离线出镜像**的多产品仓库。
支持目标板：
- **`x2000_minilite`**（默认）：`A-PCB-MB-TSIN01` V1.0 + `JK` 子板（芯片 X2000H，512 MB LPDDR3，64 GB 纯 eMMC `MSC0`，AIC8800D80 WiFi `MSC1`）。
- **`darwin_v211`**（`-p darwin_v211`）：`Darwin_X2000_V2.1.1`（芯片 X2000H，512 MB LPDDR3，1 Gbit SPI-NAND）。

参考同门仓库：`_Workspace_/Hi3559V200_SDK_V2.0.1.0`（Hi3556V200），本仓库沿用它的约定：
`vendor/` 源码树只读、编译在 `build/<product>/` 隔离沙箱、显式 `configs/` 与 `fs_overlay/` 覆盖层、固定交付树、二进制与离线补充源码包（`configs/dl_cache/`）走 Git LFS。

---

## 1. 五分钟上手

```bash
# 0) 前置：Ubuntu 18.04/20.04（本仓库在 18.04 上验证），python2 与 git-lfs 可用
#    确保已执行 git lfs pull；工具链不进 git，需把两个压缩包放到 toolchains/（见第 3 节）

./build.sh toolchain check              # 校验工具链（sha256 + gcc 版本 + 编译冒烟测试）
./build.sh toolchain setup              # 解压到 toolchains/<name>/（相对路径，不写 /opt）

# 构建默认产品 x2000_minilite (64 GB eMMC):
./build.sh check
./build.sh all                          # 全量构建 -> build/x2000_minilite/
./build.sh release                      # 汇总可烧录包到 build/release/x2000_minilite/
ls -lh build/release/x2000_minilite/

# 构建 EVB SPI-NAND 产品 darwin_v211:
./build.sh -p darwin_v211 check
./build.sh -p darwin_v211 all           # 全量构建 -> build/darwin_v211/
./build.sh -p darwin_v211 release       # 汇总可烧录包到 build/release/darwin_v211/
```

`darwin_v211` 产物与烧录步骤见 `device/README.md`，NAND 分区口径见 `device/NAND_LAYOUT.md`；`x2000_minilite` 移植手册与 eMMC 15 分区 GPT（`partitions.tab`）见 `docs/target/TODO_X2000_MINILITE_PORTING.md`。

## 2. 常用命令

所有命令均支持 `-p <product>`（默认 `x2000_minilite`，EVB SPI-NAND 传 `-p darwin_v211`）与 `-j <N>`：

| 命令 | 作用 |
|------|------|
| `./build.sh [-p <prod>] env` | 打印产品 / 配置四元组 / 工具链 / 沙箱路径 |
| `./build.sh [-p <prod>] check` | 一键自检：产品四元组配置、厂商树、`configs/dl_cache/` 离线源码包、工具链、宿主依赖 |
| `./build.sh [-p <prod>] sync` | 把 `vendor/` 同步到 `build/<product>/`，叠加 `configs/{common,<product>}`（带 `overlay_manifest.txt` 增量追踪）、注入 `configs/dl_cache/`、建立工具链软链 |
| `./build.sh [-p <prod>] config` | 执行产品 defconfig（纯文本配置，等价于 IConfigTool 的文本路径） |
| `./build.sh [-p <prod>] all` | 全量构建（配置 + 4 个构建阶段，见下） |
| `./build.sh [-p <prod>] uboot\|kernel\|buildroot\|apps\|module_driver` | 单模块编译 |
| `./build.sh -p x2000_minilite module_test [tool ...]` | 独立编译并安装 `configs/module_test/` CLI 工具与出厂 `misc.bin` |
| `./build.sh [-p <prod>] fs` | 只重做文件系统：刷新内核 `=m` 模块、`module_test`、`fs_overlay/` 并重新打包镜像 |
| `./build.sh [-p <prod>] release` | 汇总交付包到 `build/release/<product>/`（含 `md5sum.txt` + `notes.txt`） |
| `./build.sh [-p <prod>] clean [all]` | 删除当前产品 `build/<product>/`（或 `clean all` 清空整个 `build/`，**不动** `vendor/` 与 `toolchains/`） |

`./build.sh [-p <prod>] all` 的执行流程：

```text
phase 0/4  写入产品配置 (.config.in + kernel/buildroot .config SHA-256 戳校验)
phase 1/4  u-boot  →  buildroot（产出 host 工具链与 staging sysroot）
phase 2/4  预编译 staging 依赖（third_party/speexdsp） →  kernel（xImage + 内核 =m 模块）
phase 3/4  vendor apps（module_driver 等） →  buildroot 终态汇总（NAND 可选 overlay_bootfs）
phase 4/4  同步内核 =m 模块、编译 module_test、应用 fs_overlay/（含 prune.txt）并由 pack_images.sh 打包镜像
```

## 3. 工具链（不进 git）与离线源码缓存（Git LFS）

| 包 | 大小 | 用途 |
|----|------|------|
| `mips-gcc720-glibc229.tar.xz` | 228 MB | u-boot / SPL（全部 x2000 配置） |
| `mips-gcc930-glibc228.tar.xz` | 1.5 GB | 5.10 内核、`module_driver`、rootfs 与 `module_test` |

工具链放在仓库根的 `toolchains/` 下即可；`./build.sh toolchain setup` 会解压成
`toolchains/<name>/`，`sync` 阶段在沙箱内建立**相对软链**（`build/<product>/tools/toolchains/<name>`），
厂商写死的两处相对路径（`../tools/toolchains/...`、`$(TOPDIR)/../../tools/toolchains/...`）因此原样生效，
全程不写 `/opt`、不需要 root。`MANIFEST.sha256` 记录 sha256 与文件数，`toolchain check` 会核对。

**Buildroot 离线补充源码缓存（`configs/dl_cache/`，已纳入 Git LFS）**：
- `vendor/buildroot/buildroot/dl/` 未包含的 **8 个**离线构建必需源码包（`dosfstools-4.1`、`e2fsprogs-1.45.5`、`gptfdisk-1.0.4`、`haveged-1.9.8`、`hostapd-2.9`、`iw-5.3`、`mmc-utils`、`popt-1.16`）已全部存放在 `configs/dl_cache/` 并由 Git LFS 跟踪，全新离线克隆无需外网或外部兄弟仓库即可完成完整构建。
- 如需额外覆盖/扩展离线源码包，可通过环境变量 `BR2_DL_CACHE=/path/to/dl`（或本地未跟踪的 `dl_cache/` 目录）注入沙箱。

## 4. 目录结构

```text
build.sh             唯一构建入口
products/            产品真源（darwin_v211.conf / x2000_minilite.conf）
configs/             分层覆盖（build, kernel, uboot, module_driver, third_party, module_test, dl_cache）
fs_overlay/          产品根文件系统层（common + darwin_v211 / x2000_minilite，含 prune.txt）
device/              烧录说明与 NAND 分区口径
vendor/doc/.Markdown/ 厂商文档（Markdown 版，1886 个文件；PDF 未导入）
docs/                项目文档、原理图与移植手册（docs/target/TODO_X2000_MINILITE_PORTING.md）
scripts/             prune_vendor.sh + pack_images.sh（fakeroot 多介质镜像打包）
toolchains/          [不进 git] 交叉工具链压缩包与解压结果
vendor/              [厂商基线，只读勿改] 见 vendor/meta/
build/               [不进 git] 多产品隔离沙箱（build/<product>/ + build/release/<product>/）
```

## 5. 厂商基线的边界（重要）

- `vendor/` 只做**整组件**裁剪（清单在 `vendor/meta/prune_manifest.tsv`），组件内部**逐字节与厂商快照一致**；
  唯一例外是 `doc/` 只导入 `.Markdown` 子树。
- `vendor/meta/` 记录了可复现性证据：`repo-manifest.xml`（上游 repo 清单）、`project_lock.tsv`
  （53 个子项目的 HEAD）、`files.sha256`（全树校验）、`prune_manifest.tsv`（保留/裁掉清单）。
- 我们对厂商文件的改动**全部集中在** `configs/{common,<product>}/` 与 `fs_overlay/`，
  每处都能与 `vendor/` 逐行 diff。
- 厂商快照时间：**2024-04-07**（tag `vendor/20240407`），随原厂补丁 `sdk_patch` v1.0.0 一并导入。

## 6. 配置体系

```text
products/<product>.conf             ← 产品真源（darwin_v211.conf / x2000_minilite.conf）
        │
        ├─ APP_CONFIG      = 主配置（configs/build/<product>/configs/）
        ├─ KERNEL_CONFIG   = 内核 defconfig（configs/kernel/<product>/arch/mips/configs/）
        ├─ UBOOT_CONFIG    = U-Boot 板级条目（configs/uboot/<product>/boards.cfg）
        └─ ROOTFS_CONFIG   = Buildroot defconfig（configs/build/<product>/configs/buildroot/）
```

例如 `products/darwin_v211.conf` 对应 `configs/build/darwin_v211/configs/vot_x2000_ingenic_board_defconfig`、`configs/kernel/darwin_v211/arch/mips/configs/x2000_module_base_linux_sfc_nand_defconfig` 与 `configs/uboot/darwin_v211/`；`products/x2000_minilite.conf` 对应 `configs/build/x2000_minilite/configs/x2000_minilite_emmc_defconfig`、`x2000_mb_tsin01_emmc_defconfig` 与 `x2000_mb_tsin01_xImage_mmc0`。

出厂登录（统一出厂配置）：账号 `root`，口令来自 `products/<product>.conf` 的
`ROOT_PASSWORD`（构建时算成 SHA-512 哈希写进镜像的 `/etc/shadow`，串口与 SSH 共用一套账号）。

## 7. 当前状态与已知事项

- **`x2000_minilite`（默认产品，64 GB eMMC，已上板实测验证）**：
  - 已打通：`toolchain check/setup` → `all` → `release`，产出 `u-boot-with-spl-mbr-gpt.bin`、`xImage`（`CONFIG_HIGHMEM=y` + `CONFIG_MD_BUILTIN=y` 内建核心与显示驱动）、`logo.img`、`misc.bin`、`rootfs.ext4`（128M 可写 `rw,noatime`）、`app.ext4` / `resource.ext4`（32M 紧凑镜像，首启 `S20mount` 自动 `resize2fs` 扩容至 256M）与 `manufacturer.ext4`（16M）。
  - 核心能力已验证：15 分区 GPT + 自研 3 域 A/B `xota`（`OTA=n` 禁用原厂 `ota_updater`）、U-Boot Mini-BIOS 与低电保护、调试串口 **`UART3`（`PC25/26`，`uart3_pc`，`115200 8N1`）**、SeeYA `SY049WDM01` OLED（2-Lane MIPI-DSI 锁定 `960p50` + `rcS` 早期 Logo）、`Planck640` 8-bit DVP（`VIC0` 旁路 `/dev/vic0` + `vio_test`）、`Helix`/`Felix` VPU、USB 复合设备默认 **`rndis_uvc`**（RNDIS `192.168.8.168/24` + UVC 960p `/dev/video0` + `uvc_ctl`）、OpenSSH 8.1p1（`root` / `cdjp123`，主机密钥持久化于 `/manufacturer/ssh/`）、`AIC8800D80` 双频 WiFi（`MSC1`，默认 0V 断电，BT 禁用）、`BQ25798` + 双路 SADC、`ICM-20948` IMU、4 键 `gpio_keys` 与 10 套 `configs/module_test/` CLI 工具。
  - 修改内建显示/RMEM/Rotator 源码后须执行 `./build.sh -p x2000_minilite kernel` 更新 `xImage`。
- **`darwin_v211`（EVB SPI-NAND 备选产品，`-p darwin_v211`）**：
  - 已打通：`toolchain check/setup` → `all` → `release`，产出 `u-boot-spl-pad.bin` / `xImage` / `rootfs.ubi` / `rootfs.squashfs`，已开启 `CONFIG_HIGHMEM=y` 与 `LPJ="11935744"`，包含 `CYW43438`（`bcmdhd` SDIO + `wpa_supplicant`/`bluez`）与 `S70USB`（MTP + CDC-NCM `169.254.9.168`），详见 `device/README.md` 第 0–7 节与 `device/NAND_LAYOUT.md`。
