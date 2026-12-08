# Ingenic X2000H Mini-Lite 1 个月迁移与验证执行手册（LLM Playbook）

> **文档定位**：面向 Coding Agent / LLM 分步执行的规范化工程移植手册。目标是将 Hi3556V200 `minilite`（`master_mini @ 05ebd065b`）系统基线、外设驱动、OLED 显示、多媒体通路与 Qt5 UI 迁移至 Ingenic **`X2000H`（`A-PCB-MB-TSIN01` V1.0 + 4 块 `JK` 子板）** 64 GB 纯 eMMC 平台，工期 **1 个月（4 个阶段 / 26–28 个工作日）**。
>
> **近期范围硬边界（Month 1 Scope Boundary — 必须严格遵守）**：
> - **仅交付独立单功能 CLI 测试程序**：所有近期验证工具均须参照 `Hi3559V200_SDK_V2.0.1.0/runtime_3dparty/src/module_test/` 模式，放在 `ingenic/configs/module_test/<tool>/` 下独立编译为 `/usr/bin/<tool>`（并软链至 `/root/test/<tool>`）。
> - **严禁集成统一 App Demo 或多进程全负载**：不得在 Month 1 内混入统一应用守护进程、5 秒共享内存 GOP 环形缓冲、动态“干净 Layer 1 vs 含 UI 合成”切换、`xop`/live555 RTSP + `fMP4` 连续/30s 片段录制 + UVC 三路并发扇出、以及 72h 高低温老化烤机。上述内容全部划入文末 **`Phase 2 / Month 2 Out-of-Scope`**。
> - **Principle 1（`vendor/` 源码不可变）**：禁止直接修改 `vendor/` 下任何既有源码；所有 U-Boot、Kernel、模块驱动、第三方补丁、Buildroot 配置及新增 `module_test` 工具一律通过 `configs/` overlay（`configs/uboot/`、`configs/kernel/`、`configs/module_driver/`、`configs/third_party/`、`configs/build/`、`configs/module_test/`）与 `fs_overlay/` 注入（受控恢复的 `vendor/wireless/aicsemi/` 用户态包及 Buildroot 离线 `dl/` 缓存见 `TASK-01` 约定）。

---

## 0. 文档元数据与工程基线（Metadata & Baselines）

| 元数据项 | 权威取值（已核验） |
| :--- | :--- |
| **源参考工程（只读）** | `/hdd/System/Hi3556v200/dandelion-linux-x86_64-ubuntu18/_Workspace_/Hi3559V200_SDK_V2.0.1.0`<br>• 主干基线 **`master_mini`** @ **`05ebd065b`**（PR `#24 Fix: Seeya 0.49`，Linux `4.19.90` + `u-boot-2020.01`）<br>• 最新稳定性修复分支 **`fix/mini-sdk-stability`** @ **`13b5cac73`**（2026-12-06，含 5 笔针对 `#5/#7/#13/#22/#23/#32/#46/#58/#59/#60/#62` 的原子修复，待同步回迁通用项至 X2000） |
| **目标工程（工作区）** | `/hdd/System/Hi3556v200/dandelion-linux-x86_64-ubuntu18/_Workspace_/ingenic`<br>• 主干 **`master`** @ **`1590e769c`**（PR `#1 Feat: EMMC For Vot`）<br>• 当前开发分支 **`fix/stage12-wifi-builtin`** @ **`3224f23f4`**（2026-12-07，Stage 1 & Stage 2 主体已落地并上板实测，Linux `5.10.186` + `uboot-x2000`） |
| **目标硬件堆栈** | 核心板 **`A-PCB-MB-TSIN01` V1.0**（原理图丝印 `X2000`，实际样品芯片 **`X2000H`** `512 MiB` SiP LPDDR3 + 64 GB eMMC `FEMDNN064G-C9A61`/`FEMDRW064G-88A19`）+ `A-PCB-JK-THG-CNT_VA` + `A-PCB-JK-THG02-OLED`（`SY049WDM01` + `TPS65132`）+ `A-PCB-JK-THG02-USB_VA`（`BQ25798` + Type-C + LRF `CON11`）+ `A-PCB-JK-THG02-WIFI`（`BL-M8800DS2` `AIC8800D80` + 4 按键 `SW1–SW4`） |
| **交叉工具链** | • **Kernel 5.10.186 / `module_driver` / Buildroot / Qt5 / `module_test`**：`toolchains/mips-gcc930-glibc228`（`-EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa -D_FILE_OFFSET_BITS=64`）<br>• **U-Boot / SPL 专用**：`toolchains/mips-gcc720-glibc229` |
| **目标命名规范** | Product：`x2000_minilite`（`products/x2000_minilite.conf`）；U-Boot：`x2000_mb_tsin01_xImage_mmc0`；Kernel defconfig：`x2000_mb_tsin01_emmc_defconfig`；DTS：`x2000_mb_tsin01.dts`；SDK defconfig：`x2000_minilite_emmc_defconfig`；Buildroot defconfig：`buildroot_x2000_minilite_defconfig` |
| **权威参考文档** | 硬件以 `docs/board/A-PCB-*.pdf`（原理图）与芯片手册 `X2000_PM_20230711.pdf`、`X2000_DS_v1.40.pdf`、`SY-SPEC-045P_SEEYA_SY049WDM01_Specification_V1.3_20231128.pdf` 为准；系统与风险基线见 `docs/target/EMAIL_X2000_RISK_ASSESSMENT.md`。**严禁直接信任 `docs/board/*.xlsx` 表格坐标！** |

### 0.1 进度快照与关键勘误（2026-12-08 交接基线 — Coding Agent / 接手同事必读）

> **当前实际进度**：基于 `fix/stage12-wifi-builtin`（`3224f23f4`），**Stage 1（`TASK-01..04`）与 Stage 2（`TASK-05..06`）主体功能已落地并完成核心上板实测**（离线 8 包 `configs/dl_cache/`、`rmem_dev.c` SMP 缓存同步、`ddr_bandwidth_monitor.c` `timer_setup()`、`MSC1 46.875 MHz` Wi-Fi、锁定 `960p50` OLED 与 `~1.52s` 冷启出图）。以下 **6 项架构演进勘误** 与 **Hi3556 12/06 补丁回迁清单** 优先级高于后文原始任务卡中的旧写法，执行 `TASK-07..12` 前必须先对齐：

1. **`CONFIG_MD_BUILTIN=y` 架构变更（影响 `TASK-07/08/09/10`）**：`utils`、`rmem_manager`、`soc_rotator`、`soc_fb_layer_mixer`、`soc_fb`、`lcd_sy049wdm01`（以及 `bq25798_charger`、`icm20948`）已改为**直接内建入 `xImage`**（由 `build.sh` 步骤 `4b)` 自动镜像 `configs/module_driver/x2000_minilite/` 源码至 `kernel/.../md_builtin/src/`，按 `fs_initcall_sync` 顺序初始化，不再通过 `insmod soc_fb.ko` / `insmod soc_fb_layer_mixer.ko` 加载）。
   - 修改上述任一显示/核心驱动后，**必须重编内核 `./build.sh -p x2000_minilite kernel`**（仅编 `module_driver` 不会更新 `xImage` 里的内建驱动）。
   - 图层默认开关与帧数已集中在 `configs/module_driver/x2000_minilite/soc/x2000_510/fb/jzfb.c:L145-151`（默认 `L0/L1: enable=1, frame_count=0`，`L2: enable=1, frame_count=2, alpha=255`，`L3/L4: enable=0`）。
   - 运行态启停 `SRDMA_DISPLAY` 统一使用 **`/etc/init.d/S10ko switch-srdma on 3`** / `off` / `status`（免重启热切换）。
2. **SRDMA Writeback 实际设备节点为 `/dev/fb3`，非 `/dev/fb4`（影响 `TASK-08/09`）**：因 `layer3_enable=0`，Linux `register_framebuffer()` 为内部 `jzfb.fbdev[4]` 分配的连续字符设备节点为 **`/dev/fb3`**（`S10ko` 内 `srdma_fb_dev()` 已动态计算，后文 `TASK-08`/`TASK-09` 中的 `/dev/fb4` 仅指代内部索引 `fbdev[4]`，命令行实参请使用 `/dev/fb3` 或动态查询结果）。
3. **`jzfb.c` 与 `fb_layer_mixer.c` 当前行号与剩余未修缺陷清单（影响 `TASK-07/08/10`）**：
   - `jzfb.c` **已修**：`>= 4` 边界检查（`L1314`, `L1506`）与 `L1508` `mutex_unlock`。
   - `jzfb.c` **仍未修（`TASK-07` `FRAMES=0` 必修）**：`lcdc_pan_display()` **`L1123`** `assert(fb_index < fbdev->frame_count)`、`jzfb_blank()` **`L1486`** 调用 `lcdc_pan_display(fbdev, 0)`、`jzfb_pan_display()` **`L1521`** `if (next_frm >= user->frame_count)` 在 `L0/L1 frame_count=0` 时会断言崩溃或返回 `-EINVAL`。
   - `jzfb.c` **仍未修（`TASK-08/10` 必修）**：`L448` `cfg->alpha.enable = 1;`（需改为 `(fbdev->alpha < 255) ? 1 : 0`）、`L456` 写回格式耦合 `pdata->fb_fmt`、`L946-957` `run_fb_mixer()` 缺 `dma_cache_inv()`、`L1321` (`CMD_set_cfg`) 与 `L1403` (`CMD_read_reg`) 缺 `copy_from_user()`、以及新增 `CMD_get_wb_index`。
   - `fb_layer_mixer.c`（当前仅在 `3224f23f4` 中做了 `fs_initcall_sync` 包装）：**`L190`、`L207`** 仍为 `sizeof(frame->framedesc)`（4 字节指针 Bug！须改为 `sizeof(*frame->framedesc)`）；**`L440`** `CMD_SET_INPUT_LAYER` 仍缺 `copy_from_user()`。
4. **OLED 主力模式已锁定 `960p50` 且 `rcS` 开机早启 Logo（影响 `TASK-06/10/11/12`）**：
   - `960p50`（`960x720@50Hz` + 屏端 1.5× `SCACTRL=2`，`780 Mbps/L`）已设为默认锁定模式（`1440p50` 设为 `.experimental=true` 门控）；正常开机走 `VPG_EN=0` 真实 DPI 流，彻底消除 VPG 闪屏与 GBR 字节滑移。
   - `fs_overlay/x2000_minilite/etc/init.d/rcS:L34-37` 在挂完 `/proc`/`/sys` 后即后台拉起 `dsi_test -m 960p50 --logo --keep --no-wait-softstart --no-telemetry`（`~1.52s` 冷启出图），因此系统启动后 `/dev/fb2` 已处于 unblank 点亮状态（可通过内核启动参数 `bootlogo=0` 临时关闭）。
5. **USB 启动脚本与 `TASK-09` UVC 预置底座（影响 `TASK-04/09`）**：
   - `S35USB` 已软链至 `S85USB` 提前异步拉起复合 USB（默认 `adb_mtp_rndis_acm`），DTS 已配 `g-use-dma;`，`dwc2/gadget.c` 已设置 `sg_supported=false`（规避 `f_uvc` DDMA 空指针），`S85USB` 已内置 `Func_SetupUvc()` 框架。
   - **重要参考源**：`Hi3559V200_SDK_V2.0.1.0/open_source/linux/linux-4.19.y/drivers/usb/gadget/function/{f_uvc.c,uvc_configfs.c,uvc_v4l2.c,uvc_video.c,u_uvc.h,uvc.h}` **已完整实现 `UVCG_FRAME_FRAME_BASED` (`H.264`) 与 Bulk ZLP**，`TASK-09` 可直接对照迁移至 X2000 Linux 5.10。
6. **已就绪前置件与 `TASK-11` Qt5 补丁精准说明**：
   - `rmem_dev.c`、`ddr_bandwidth_monitor.c` 及 8 个 `configs/dl_cache/` 离线包均已完成；且已核验 `vendor/buildroot/buildroot/dl/` 中 Qt5 5.12.7 所需的 12 个离线包 100% 齐全。
   - `vendor/buildroot/buildroot_patch/patchs/qt5base/qt-linuxfb-pandisplay.patch`（`L176-182`）**已实现双缓冲 `FBIOPAN_DISPLAY`**，但注释掉了脏矩形循环并改成了全屏 `drawImage(QPointF(0, 0), mScreenImage)`；`TASK-11` 覆写同名补丁的核心目标是**恢复 `touched | mPrevDirty[back]` 脏矩形增量拷贝**以节省 DDR 带宽。
7. **待回迁的 Hi3556 12/06 通用稳定性修复（`Hi3559V200_SDK_V2.0.1.0` 分支 `fix/mini-sdk-stability`）**：
   - **P0 (`3ee6e6ad3`)**：`BQ25798` 关闭 `AUTO_INDET_EN`、USB 500mA 枚举预限流与 UDC 识别（适配 `13500000.otg`）、`<6.1V/6.2V` 过放截断与 `SDRV_DLY=0` Shutdown Mode、无条件关机清零 `ADC_EN/EN_IBAT/PFM_FWD_DIS` 及 `gpio_keys.c` 紧急关机钩子。
   - **P1 (`134de72dd`)**：`uMTP-Responder` 修复 `MTP_REQ_CANCEL` 漏读 6B EP0 卡死与多处内存泄漏 + 新增 `usb_mtp_watchdog` 自愈守护（适配 `13500000.otg` 与 `/dev/usb-ffs/mtp`）。
   - **P1 (`13b5cac73`)**：`aic8800D80` 关闭 `CONFIG_COEX=n`、开启 `CONFIG_TX_NETIF_FLOWCTRL=y`、空指针/UAF 加固与 `S60WiFi` 50ms 轮询提速（注：X2000 Buildroot `hostapd 2.9` 已原生包含 `802.11n/ac`）。
   - **P2 (`c0b895a68`)**：如产品要求冷启动 2s 电源键防误触，可按需从 Hi3556 `mini_bios.c` 回迁冷启门禁及关机 `prepare_poweroff` 寄存器清理。

---

## 1. 硬件与架构不变量总表（Hardware & Architecture Invariants）

| 维度 | 不可违背的硬件/软件事实 | 对移植任务的强制约束 |
| :--- | :--- | :--- |
| **SoC 与内存布局** | `X2000H` 内封 **`512 MiB` 16-bit LPDDR3-1500**（`NK6CL256M16DKX-H1`，`750 MHz`，`CONFIG_DDR_DW32=0`）。`spl_auto_args_mem.c:L70-89` 切分为 **`256 MiB Lowmem @ 0x0` + `256 MiB Highmem @ 0x30000000`**（`CONFIG_HIGHMEM=y`；`0x10000000..0x1FFFFFFF` 为 MMIO 禁区）。 | 1. 低端 `256 MiB` 内划出：`reserved_mem@04000000` **`23.75 MiB`**（`&helix`/`&felix` 专用）、`ramoops@057c0000` **`0.25 MiB`**（`no-map; unbuffered;`）、`/dev/rmem_manager` **`64 MiB`**（`0x0C000000..0x0FFFFFFF`）。<br>2. 净 OS 可用内存 **`424 MiB`**，**彻底消除 OOM**。<br>3. `VDDMEM` 标称 `1.20 V`，**绝对上限 `1.32 V`**。 |
| **DDR 带宽与 L1D 一致性** | 16-bit LPDDR3 理论峰值 `3.0 GB/s`，多主控并发可持续带宽上限 **`~1.65–1.95 GB/s`**；XBurst2 双核 **无硬件跨核 L1D Cache 一致性**（`c-r4k.c:L891-896`）。 | 1. 内存带宽（非容量）是首要瓶颈，Stage 3/4 必须用 `/sys/kernel/debug/ddr/monitors`（`0:1:3:6`）实测监控。<br>2. 任何线程读写 `CCA=0` 的 `rmem` 内存前/后，必须在本核调用 `rmem_cache_sync()`（且须先修复 `rmem_dev.c:L178` `copy_from_user()` 缺陷）。 |
| **存储与总线分配** | • **纯 eMMC（无 SPI-NAND）**：**`MSC0`（`PD17..PD26`，8-bit 1.8V HS200）**，64 GB `FEMDNN064G-C9A61` / `FEMDRW064G-88A19`（`FEMDNN` 裸容量 `59,680 MiB`，GPT 统一采用 **`disk_size = 59000m`** 预留安全余量，`BOOTSEL_1V8_[2:0]=101`）。`MSC2`（`PE00..05`）接 `CON5` 扩展，非 eMMC。<br>• **WiFi（`AIC8800D80` / `BL-M8800DS2`）**：**`MSC1`（`PD08..PD13`，1.8V SDIO）**；`VDDIO_SD`（`PE02..05`）必须锁死 `1.80 V`。<br>• **调试串口**：**`UART3`（`PC25 RX @ B14 / PC26 TX @ B15`，3.3V）**，TX/RX 与 Hi3556 交叉；`UART2`（`PD30/31`）接 IR 机芯；`UART9`（`PB30/31`）接 LRF。<br>• **DVP 传感器**：**`VIC0`（`PA00..PA11` `D[0:11]`、`PA12` `HSYNC`、`PA13` `VSYNC`、`PA14` `PCLK`，1.8V）**。 | 1. Kernel 禁用 `CONFIG_INGENIC_SFC` 与 `MD_X2000_510_MSC`，使用内置 `MMC_SDHCI_INGENIC` 驱动 `MSC0/MSC1`。<br>2. U-Boot 禁用 `CONFIG_JZ_SFC_PE`（防止破坏 `PE16..21`），设定 `SYS_UART_INDEX=3`。<br>3. `AIC8800` 需从 `Hi3559V200` 补充完整 `15` 个固件文件并同步升级至 2025 版 `aic8800_bsp`/`aic8800_fdrv` 驱动。 |
| **OLED (`SY049WDM01`) 与 `I2C1`** | • `MB-TSIN01` `I2C1`（`PC23 SCL / PC24 SDA`）经 `Q6/Q7`（`RYM002N05T2CL`）电平转换至 `CON7.18 (OLED_SCL) / CON7.19 (OLED_SDA)`（`CON7.17=NC`）-> `THG02-OLED` `CON2.3/2` -> `TPS65132`（`0x3E`）与 `J3.30/28`（`SY049` `0x4E`），且 `J3.27` **`IM0=1`**（`R3=4.7kΩ` 上拉），确认**采用 I2C 配置寄存器 + MIPI-DSI 视频流**。<br>• X2000 DSI 物理上限为 **2 Lanes、无 VESA-DSC**（`jz_mipi_dsi.c:L147`）；`SY049` 无 DSC 时限 **`RGB24`（`COLMOD=7`）且 `<= 1.0 Gbps/Lane`**（`UI >= 1.0 ns`）、标称帧率 `60–90 Hz`、电荷泵锁定行频 **`f_H ≈ 74.88 kHz`**（`P12:0xC2=0x0392`）。 | 1. 严格执行 PR `#24`（`05ebd065b`）状态机：`0xF22F=0x0001`（`<=1440`）、`Page 11` `0xC000=0` 暗帘预置 -> `SLPOUT (0x1100)` -> **`<1 ms`** 内起 HS 视频（`VPG_EN=1`）-> `120 ms` -> `DISPON (0x2900)` -> `380 ms` 暗帘 -> `0xC000=0x00FF`，`SLPOUT` 后 **`1600 ms`** 内严禁切换 `0xF001`，`0x6600/0x6800` 必须在 Page 0 读取。<br>2. 严格按 **3 级分辨率回退阶梯**实测：`1440x1080@50Hz`（预期超 1G/Lane 物理失败）-> `1440x1080@40Hz`（1–2 天探测）-> `960x720@50Hz` + 屏端 `1.5x` 居中缩放（`SCACTRL=2`, `CASET XS=160`, `~782 Mbps/L`；若 50Hz 缩放不稳则切 `960x720@60Hz` 合规模式）。 |
| **多媒体与无 GPU 约束** | • **无 2D/3D GPU / IPU**（`vendor/lib2d` 仅适用 AD100/X2600，不适用于 X2000）。<br>• **Tiziano ISP 仅支持 RAW Bayer**：`vic_channel_tiziano.c:L326-339` 拒绝 `UYVY`，DVP 必须走 `VIC0` ISP-bypass DMA。<br>• **`jzfb` 不支持 `fb_fmt_yuv422`**（`jzfb.c:L1110` 拒绝）。<br>• **DPU Writeback 互斥与输出限制**：`DirectEn=1` 与 `WriteBack=1` 互斥；`SRDMA_DISPLAY`（`/dev/fb4`）输出仅支持 `RGB555/RGB565/XRGB8888(32bpp)/ARGB8888`（无 `NV12`、无 3-byte `RGB24`），且锁定为**面板分辨率**的**单一合成画面**。<br>• **`Helix` VPU（`div_ahb0=300 MHz`）**：仅支持 **H.264 / JPEG（无 H.265）**，单有序队列串行调度上限 `1920x1080@30fps`（`62.2 MPix/s`），`1080` 高需 `1088` 宏块对齐，源码比特率硬上限 `4 Mbps`。 | 1. `VIC0` 必须配置为 `DVP_YUV422=3`（非 `6`）且 `DMA_MODE_NV12=6` 直接输出 `NV12` 给 DPU `Layer 0/1`。<br>2. 启用 `SRDMA_DISPLAY` 必须同时配置 `mixer_enable=1 + srdma_enable=1 + layer0_enable=1 + fb_is_srdma=1`，并修复 `jzfb.c` `>=4`/`mutex_unlock`、`fb_layer_mixer.c:L439` `copy_from_user`、`CMD_get_wb_index` + `dma_cache_inv()` 与 `msa_convert.c` `p0` 宏缺陷。<br>3. 内核必须开启 `CONFIG_INGENIC_HELIX_H264E_RC_IN_KERNEL=y`（避免 vendor `h264e-nl-server` 因需要 `GLIBC_2.29` 在 `glibc 2.28` 上崩溃）。 |

---

## 2. 禁止重蹈的陷阱清单（Explicit Do-Not-Repeat Traps）

1. **陷阱 1（`.xlsx` 沟通表硬件错漏与 `SADC` 通道核验勘误）**：`docs/board/X2000-MINI软件沟通表.xlsx` 与 `X2000-EXT软件沟通表.xlsx` 存在 **15 处不存在的 BGA 球号**（X2000 BGA 仅 `A..V × 1..18`，无 19–21 列与 W 行）和 **4 处引脚/电平错漏**（`BQ25798_CE` 为 `PC14` 非 `PB04`；`LASER_EN` 为 `PC05`，`PC07` 为 `MS1836_EN`；`RTC` `PE31/F3/G3` 为 `1.8V` 非 `3.3V`；漏列 `BQ25798` `PC10/PC11` I2C）。**注意 `SADC` 通道逐针原理图核验结论（`Odd_MB + Odd_CNT = 100`）**：经 300-DPI 跨板原理图逐针核验（`USB_VA CON7.8 BAT_IN -> CNT_VA CON6.8 -> CON1.63 <-> MB-TSIN01 CON5.37 [37+63=100] -> SADC_AUX1(V1, ch 1)`；`USB_VA CON7.9 VBAT_OUT -> CNT_VA CON6.9 -> CON1.61 <-> MB-TSIN01 CON5.39 [39+61=100] -> SADC_AUX0(T3, ch 0)`），**`SADC_AUX1 (V1, ch 1)` = 内置 2S 16340 (`BAT_IN`)、`SADC_AUX0 (T3, ch 0)` = 外置 2S 18650 (`VBAT_OUT`)**（`X2000-MINI软件沟通表.xlsx` 将两路写反了，驱动与 DTS 严禁照抄 `.xlsx`）。**所有引脚与电平一律以 `A-PCB-*.pdf` 原理图为准。**
2. **陷阱 2（未改板直接上电烧毁芯片）**：未完成 `RF-01`（`1.35V -> 1.20V`）、`RF-02`（`4.27V -> F3 1.8V`）、`RF-03`（`3.3V I2C5 -> 1.8V ICM-20948`）、`RF-04`（`3.3V -> 1.8V VDDIO_SD`）前严禁对合 `MB-TSIN01` 与 `CNT_VA` 或上电。
3. **陷阱 3（`x2000_base_common.h` LPDDR2 宏覆盖）**：`configs/uboot/x2000_base_common.h:L80-83` 在 `#define CONFIG_DDR_TYPE_LPDDR3` 后于 `L83` 无条件写了 `#define CONFIG_DDR_TYPE_LPDDR2`，`L235` 无条件定义 `CONFIG_JZ_SFC_PE`。必须清理消除。
4. **陷阱 4（`burned_ddr_id @ 0x4480` 丢失导致变砖）**：`burner_x2000` 烧录工具会将 `burned_ddr_id` 写入 `xboot` 镜像偏移 `0x4480..0x4483`（`ddr_innophy.c:L545-572`）。任何后续 `xboot` OTA 覆盖写操作**必须读取并回填保留原 `0x4480..0x4483` 4 字节**。
5. **陷阱 5（`partitions.tab` 字节上限与分区数冲突）**：`vendor/bootloader/uboot-x2000/tools/ingenic-tools/gpt_creator.c:L145` 静态分配 `u8 file_buffer[2048]`，且 `x2000_base_common.h:L696` 默认 `PARTITION_NUM 10`。必须在 `TASK-02` 显式调大 `PARTITION_NUM`（匹配 `minilite` 15 分区 3 域 A/B 或显式合并策略），同时确保 `partitions.tab` 文件字节数 **`< 2048 B`**。
6. **陷阱 6（Buildroot 离线 `dl/` 缺失包与 `harfbuzz` 踩坑）**：已核验 `vendor/buildroot/buildroot/dl/` **存在** `openssh-8.1p1.tar.gz`、`qtbase-everywhere-src-5.12.7.tar.xz`、`freetype-2.10.1.tar.xz`、`fontconfig-2.13.1.tar.bz2`、`libpng-1.6.37.tar.xz`、`libjpeg-turbo-2.0.4.tar.gz`、`wpa_supplicant`、`i2c-tools`、`iperf3`、`sqlite`；但 **缺失** `e2fsprogs`、`dosfstools`、`gptfdisk`、`mmc-utils`、`haveged`、`hostapd`、`iw`（Stage 1/4 需离线补齐）以及 `harfbuzz`、`qt5svg`、`qt5declarative`、`tslib`。**Stage 4 切勿勾选 `BR2_PACKAGE_QT5BASE_HARFBUZZ=y`**（该选项在 `qt5base/Config.in:L237-241` 下会强制 `select BR2_PACKAGE_HARFBUZZ` 触发缺少 `dl/harfbuzz` 报错），改用 `BR2_PACKAGE_QT5BASE_CUSTOM_CONF_OPTS="-qt-harfbuzz"`（`qt5base.mk:L342` 末尾覆盖生效）。
7. **陷阱 7（`S20mount` 分区读写策略漂移）**：源工程 `device/README.md` 仍写着 RO，但 **PR `#22`（`52195c3d6`）与实效脚本 `Hi3559V200/fs_overlay/etc/init.d/S20mount:L105-172` 已改为 `rw,noatime` 挂载 `/`, `/app`, `/resource`, `/manufacturer`**（仅在异常/特定命令下支持 `remount_ro`）。`TASK-04` 须显式遵循 PR `#22` `rw,noatime` 策略，并输出 **`rootfs.ext4`**（禁止 `rootfs.squashfs` 与 `rw,noatime` 混用）。
8. **陷阱 8（`SRDMA_DISPLAY` 漏参、空指针、锁死与分辨率锁定）**：仅设 `srdma_enable=1` 不会激活 `SRDMA_DISPLAY` 且会关闭 `/dev/fb0`（`jzfb.c:L721,L1525`）；`jzfb.c:L1092,L1099,L1181,L1264-1266` 存在 `> 4` 越界、`CMD_set_cfg`/`CMD_read_reg` 缺 `copy_from_user()` 与 `return -1` 未解锁死锁；`fb_layer_mixer.c:L439` 直接解引用用户态指针无 `copy_from_user()`；`fb_layer_mixer.c:L189,L206` 仅 `sync` 了 `4B` 指针大小；且 `fbdev[4]` 强制锁定在**面板输出分辨率**（如 `960x720`）且只有一份含 UI 的合成结果。
9. **陷阱 9（`/dev/fb2` 误调 `CMD_enable_cfg`）**：对 `/dev/fb2` 调用 `CMD_enable_cfg` 会置位 `is_user_setting=1`，导致后续 Qt/测试程序调用 `FBIOPAN_DISPLAY`（`yoffset != 0`）被 `jzfb.c:L1289-1292` 返回 `-EINVAL` 拒绝。`/dev/fb2` 只能走标准 `FBIOPAN_DISPLAY`。
10. **陷阱 10（`VIC0` 误配 `DVP_YUV422_8BIT=6` 与 `libmedia` Planar 拒绝）**：`vic.c:L213,L374,L638` 仅接受 `DVP_YUV422=3`（传入 `6` 会触发断言失败）；`vendor/libmedia/devices/vic/vic_video_reader.c:L137` 拒绝 `NV12`，Stage 3 测试程序必须绕过 `libmedia` 直接调用 `libhardware2/camera.h`。

---

## 3. 1 个月四阶段排期与依赖拓扑（4-Stage Roadmap）

```text
[Stage 0: Day 0]
  TASK-00 (硬件改板门禁 RF-01..16 + 21p->45p 100Ω OLED FPC + USB Cloner a108:eaef)
     │
     ▼
[Stage 1: Week 1, Days 1–6 — 系统移植 (minilite Parity)]
  TASK-01 (重构 build.sh 沙箱/configs overlay + pack_images.sh + aicsemi 15固件 + dl/ 补包)
     └──▶ TASK-02 (uboot-x2000: 512M X2000H, LPDDR3 修复, UART3, GPT 对齐, 0x4480, ab_boot/BIOS/logo分区)
             └──▶ TASK-03 (Kernel 5.10.186: DTS, MSC0/1, I2C1/5, BQ25798/ICM20948/keys/RTC/SADC, WDT/SDHCI/rmem 修复, Helix RC)
                     └──▶ TASK-04 (RootFS 与独立服务: S80SSH/S05zram/S10ko/S20mount(rw)/S30ota/S60WiFi/S85USB/S90haveged/S99ota_confirm/xOTA + 6个基础 module_test)
                             │  [注：Stage 1 结束时允许开机画面异常或未校准]
                             ▼
[Stage 2: Week 2, Days 7–11 — OLED 显示调试]
  TASK-05 (lcd_sy049wdm01.ko + clk-x2000 ROUND_CLOSEST + DSI VPG_EN/<1ms HS + PR#24 I2C1 状态机)
     └──▶ TASK-06 (独立 dsi_test + 严格3级时序回退: 1440p50 -> 1440p40[1-2天] -> 960p50 1.5x[含960p60备选] + 开机 Logo 校验)
                             │
                             ▼
[Stage 3: Week 3, Days 12–19 — 多媒体通路验证（严格 P1 -> P2 -> P3 -> P4 顺序）]
  TASK-07 (P1: VI -> VO, VIC0 bypass NV12 + DPU L0/L1 缩放裁剪 -> vic_vo_test)
     └──▶ TASK-08 (P2: VI -> VO -> DDR -> VENC, 修复 SRDMA/fb_layer_mixer/msa_convert/Helix -> vo_wb_venc_test + DDR带宽测算)
             └──▶ TASK-09 (P3: VI -> VO -> DDR -> VENC -> Other, f_uvc FRAMEBASED/H.264 补丁 -> uvc_gadget_test + eMMC/WiFi 吞吐校验)
                     └──▶ TASK-10 (P4: VI -> VO <- FB(UI), /dev/fb2 双缓冲 ARGB8888 + l_PREMULT 对齐 -> cmd_fb / fb_overlay_test)
                             │
                             ▼
[Stage 4: Week 4, Days 20–28 — QT UI 移植与回归缓冲]
  TASK-11 (Buildroot qt5base 5.12.7 [-linuxfb -qt-harfbuzz] + QLinuxFbScreen FBIOPAN_DISPLAY/脏矩形补丁 + 多语言字体)
     └──▶ TASK-12 (独立 qt_fb_test >=15fps 叠显验收 + 2天跨阶段回归缓冲 + LVGL v8.3.9 应急预案确认)
```

| 周次 | 工作日 | 阶段 | 包含任务 | 独立交付物（`configs/module_test/`） | 阶段出口标准 |
| :--- | :---: | :--- | :--- | :--- | :--- |
| **Pre** | Day 0 | **Stage 0** | `TASK-00` | 万用表供电测量表 + `lsusb` (`a108:eaef`) | 全板无过压：`VDDMEM=1.20V`、`F3<=1.82V`、`VDDIO_SD=1.80V`。 |
| **W1** | Days 1–6 | **Stage 1：系统移植** | `TASK-01..04` | `bat_test`, `btn_test`, `icm20948_test`, `rtc_test`, `evtest`, `uart_listen`, `xota` | 沙箱构建通过；64GB eMMC `MSC0` A/B 启动；WiFi/SSH/USB复合口/外设/xOTA 全通（允许屏显未校准）。 |
| **W2** | Days 7–11 | **Stage 2：OLED 调试** | `TASK-05..06` | `dsi_test` | 完成 3 级回退实测并锁定稳定工作时序；冷/热启动无拉帘无白屏，`P10[0xB608]` 正常，`0x6600/6800==0`，开机 Logo 显示正常。 |
| **W3** | Days 12–19 | **Stage 3：多媒体验证** | `TASK-07..10` | `vic_vo_test`, `vo_wb_venc_test`, `uvc_gadget_test`, `fb_overlay_test` | P1->P4 四路独立 CLI Demo 依次过关；实测 `ddr_bandwidth_monitor` 与 `tft_underrun_count==0`。 |
| **W4** | Days 20–28 | **Stage 4：QT UI 移植** | `TASK-11..12` | `qt_fb_test` | `qt5base 5.12.7` 脏矩形+双缓冲在 `/dev/fb2` 叠显 `VI->VO` 流畅运行（`>=15fps`），无撕裂、无黑边、0 underrun。 |

---

## 4. 分阶段详尽可执行任务卡（`TASK-00` .. `TASK-12`）

---

### `TASK-00`（Stage 0 / Day 0）：硬件改板门禁与 Cloner 联调准备

- **前置依赖**：无（**硬性门禁**：未通过本任务实测前，绝对禁止合板 `MB-TSIN01` 与 `CNT_VA` 或接入电池/USB 供电）。
- **目标与范围**：消除 `A-PCB-MB-TSIN01`、`CNT_VA`、`USB_VA` 原理图与物料焊装中的致命过压/电平冲突，制作 21p->45p OLED 转接 FPC，确认 `UART3` 调试线序与 `X2000H` USB Cloner 烧录通路。
- **涉及参考与修改路径**：
  - `docs/board/A-PCB-MB-TSIN01.pdf`（p.4–9）、`docs/board/A-PCB-JK-THG-CNT_VA.pdf`（p.3–5）、`docs/board/A-PCB-JK-THG02-OLED.pdf`（p.2）、`docs/board/A-PCB-JK-THG02-USB_VA.pdf`（p.4）
  - `docs/target/EMAIL_X2000_RISK_ASSESSMENT.md`（第三节硬件改板清单）
- **具体执行步骤**：
  1. **执行 P0 过压改板（`RF-01..RF-05`）**：
     - `RF-01`：`CNT_VA` p.3 `R66`（`U11 SY8823QUC`）由 `30kΩ` 换为 **`24.0 kΩ 1%`**，确保 `CON1.15/17/19` 输出 **`1.20 V`**（`VDDMEM` 上限 `1.32 V`）。
     - `RF-02`：拆 `MB R170 (0Ω)`，焊共栅 `RYM002N05T2CL` N-MOS（`Gate -> VDDIORTC 1.80V [MB U8.1/C85/C86/TP5]`，**严禁接 `C169/C84` 4.27V**；`Source -> F3`；`Drain -> CON5.25`）。
     - `RF-03`：拆 `CNT R71/R72 (0Ω)`，补焊 `Q6/Q7`（`RYM002N05T2CL`）及 `R62..R65`（`4.7 kΩ 1%`），隔离 `3.3V I2C5` 与 `1.8V ICM-20948`。
     - `RF-04`：**拆空 `MB Q1`** 并将 **`MB R8` 改上拉至 `VCC_3V3`**，开机即锁定 `VDDIO_SD = 1.80 V`（保护 `PE02..05` 挂载的 `AIC8800`/`U10`/`ICM-20948 INT1`）。
     - `RF-05`：割断 `MB VCC_5V` 至 `U8.IN`（`D7` 阴极）走线，串入 `RB521S-30L2` 肖特基二极管防止 `BT1` 纽扣电池漏电。
  2. **执行 P1 功能改板（`RF-06..RF-16`）**：
     - `RF-06a`（启用 `UART9` 前）：拆 `CNT U10` 并用 `0Ω` 短接 `A1<->B1`、`A2<->B2`（注：经核验 `A-PCB-JK-THG-CNT_VA.pdf` p.4 原理图已直接将 `GPIO5_1/UART4_TXD` 连至 `CON1.90` [`12+90=102` 对接 `MB CON5.12 UART9_3V3_TXD`，`CON1.26` 为 `NC`]，旧版风险评估中的 `CON1.90 -> CON1.26` 飞线项在 `CNT_VA` 上已作废无需飞线）。
     - `RF-06b`：制作外部 **TX<->RX 交叉**的 USB-UART 调试线接 `UART3`（`CON5.16 RX / CON5.71 TX`）。
     - `RF-07`：制作 **`100Ω` 差分阻抗 21p->45p OLED 转接 FPC**（`MB CON7` -> `OLED CON2`），仅连 2 组数据 Lane + 时钟（`Lanes 2–3` `CON2.24..27` 悬空）、`PE22`（`CON7.6->CON2.35`）、`I2C1`（`CON7.18/19->CON2.3/2`）、电源与 **全部 7 个 GND 引脚（`7,8,38,39,41,46,47`）**。
     - `RF-11`：`USB_VA` `R26` 由 `6.04 kΩ` 换为 **`8.2 kΩ 1%`**（`750 kHz` 匹配 `L2=2.2µH`）。
     - `RF-13`：**必须拆除 `MB R10`（`1 kΩ` 下拉至 `GND`）**，再于 `MB R9` 补焊 **`10 kΩ 1%`** 上拉至 `VCC_1V8`（`PE23 EFUSE_N`），防止 `R9/R10` 分压将 `Q2` 栅极拉在 `0.16 V`（`Vgs=-1.64 V`）导致复位期间 `AVDEFUSE` 误导通。
     - `RF-14`：**拆除 `MB R148`（`4.7 kΩ` 上拉）**，解除与 OLED 板 `R7`（`4.7 kΩ` 下拉）对 `PE22 LCD_RST` 的分压冲突（确保复位默认保持 `0 V`）。
     - `RF-15/16`：逐针通断测试 20p WiFi FPC（1-to-1）；记录 `U1` 芯片丝印确认 `X2000H`（512 MiB）。
- **构建/验证命令**：
  ```sh
  # 1. 仅 CNT_VA 单独上电 (8.0V, 限流 0.5A, MB 未插): 测 CON1.15/17/19 电压
  # 2. 合板后按住 SW2(MENU) 上电 (若焊 BT1 需长按 SW4>=2s) 进入 Cloner 模式，Linux 宿主机执行:
  lsusb | grep -i "a108:eaef"
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - `CON1.15/17/19 == 1.20 V ± 2%`（严禁 `1.35 V`）；`F3 <= 1.82 V`；`VDDIO_SD == 1.80 V ± 2%`；`ICM-20948` SDA/SCL `== 1.80 V ± 2%`；`PE22 LCD_RST == 0.0 V`；`BT1` 关机漏电 `< 50 µA`；`lsusb` 稳定识别 `a108:eaef`。

---

### `TASK-01`（Stage 1 / Days 1–2）：构建系统沙箱化重构、`aicsemi` 恢复与离线 `dl/` 筹备

- **前置依赖**：无（可与 `TASK-00` 并行）。
- **目标与范围**：将当前耦合于 `darwin_v211`（SPI-NAND）的 `build.sh` 与 `scripts/pack_images.sh` 重构为多产品隔离沙箱架构，落实 **Principle 1（`vendor/` 不可变）**，新增 `configs/module_test/` 独立编译打包通道，恢复 `aicsemi` 驱动与 15 个 `8800d80` 固件，并排查/补齐 Buildroot 离线源码包。
- **涉及参考与修改路径**：
  - 修改：`.gitignore`（`L21`）、`scripts/prune_vendor.sh`（`L56`）、`build.sh`、`scripts/pack_images.sh`
  - 迁移整理（隔离 `darwin_v211`）：`configs/build/Config.in` -> `configs/build/common/Config.in`；`configs/build/configs/` -> `configs/build/darwin_v211/configs/`；`configs/uboot/boards.cfg` -> `configs/uboot/darwin_v211/boards.cfg` 且 **`configs/uboot/{x2000_base.h,x2000_base_common.h}` -> `configs/uboot/darwin_v211/include/configs/`**（匹配递归 `overlay_tree` 目录层级）；`configs/kernel/x2000_module_base_linux_sfc_nand_defconfig` -> `configs/kernel/darwin_v211/arch/mips/configs/`；`configs/module_driver/soc/` -> `configs/module_driver/common/soc/`
  - 恢复与新增：`vendor/wireless/aicsemi/`（受控自 `original_bsp/ingenic/wireless/aicsemi/` 同步用户态构建包、工具与基础固件，剔除 `.git`；注：WiFi 内核态驱动已位于 `vendor/module_driver/devices/wireless/aic8800D80/`）；`fs_overlay/x2000_minilite/lib/firmware/aic_fw/`（从 `Hi3559V200_SDK_V2.0.1.0/fs_overlay/vendor/etc/firmware/` 完整拷贝 **15** 个 `8800d80` 固件）；新建 `products/x2000_minilite.conf`、`configs/build/x2000_minilite/`、`configs/module_test/Makefile`
  - 参考：`Hi3559V200_SDK_V2.0.1.0/build.sh`、`Hi3559V200_SDK_V2.0.1.0/runtime_3dparty/scripts/pkg_module_test.sh`、`Hi3559V200_SDK_V2.0.1.0/runtime_3dparty/src/module_test/Makefile`
- **具体执行步骤**：
  1. **修复 `.gitignore` 与产品目录隔离**：在 `.gitignore:L21` `vendor/**/*.cmd` 后追加 `!vendor/buildroot/buildroot/board/**/boot.cmd`；将现有 `darwin_v211` 专用 `configs/` 文件迁入各自 `darwin_v211/` 子目录（其中 `x2000_base.h` / `x2000_base_common.h` 放在 `configs/uboot/darwin_v211/include/configs/`），确保 `./build.sh -p darwin_v211 check` 保持 100% 兼容。
  2. **重构 `build.sh` 多产品沙箱与全子树 Overlay**：
     - 将 `BUILD_DIR` 改为 `"$REPO_ROOT/build/$PRODUCT"`，统一 **`REL_DIR="$REPO_ROOT/build/release/$OUTPUT_NAME"`**（即产物统一落在 `build/release/x2000_minilite/`）。
     - 将 `sync_sources()`（`L336-376`）改造为通用递归 `overlay_tree "$src_base" "$dst"`，按 `common` -> `$PRODUCT` 顺序覆盖以下全子树：
       - `configs/build/`（含将 `configs/build/$PRODUCT/patches/` 同步至 **`$BUILD_DIR/buildroot/buildroot_patch/patchs/`** 以对接 `vot_x2000_ingenic_board_defconfig:L142` 默认 `BR2_GLOBAL_PATCH_DIR="$(TOPDIR)/../buildroot_patch/patchs"`，从而由 `rsync` 原位覆写同名补丁并完整保留 `fix-limits-not-include-bug.patch`、`qt-linux-input.patch` 等其它 `buildroot_patch/patchs/*` 补丁）；
       - `configs/kernel/`（支持 `arch/mips/configs/`、`module_drivers/dts/`、`module_drivers/drivers/`、`drivers/`、`include/` 等全子树）；
       - `configs/uboot/`（**全子树递归覆盖**：显式涵盖 `boards.cfg`、`include/configs/`、`board/` [含 `board/ingenic/x2000_base/mb_tsin01/partitions.tab` 与 `board.c`]、`common/spl/`、`drivers/mmc/`、`arch/`、`cmd/`）；
       - `configs/module_driver/`（`soc/`、`devices/`、`drivers/`、`package/` 全子树）；
       - **`configs/third_party/`**（映射至 `$BUILD_DIR/third_party/`，确保 `TASK-04` 的 `configs/third_party/usb_mtp/` MS OS 1.0 补丁生效）。
     - **新增 `configs/module_test/` 独立编译钩子（严守 Principle 1）**：在 `build.sh` 新增 `module_test` 阶段（挂接于 `apps` 或 `do_all` 之后、`fs_overlay_apply` 之前），使用 `mips-gcc930-glibc228` 与沙箱 `staging/sysroot` 编译 `configs/module_test/<tool>/`，strip 后安装至 `$BUILD_DIR/buildroot/buildroot/output/target/usr/bin/<tool>`，并建立 `/root/test/<tool> -> ../../usr/bin/<tool>` 软链（复刻 `Hi3559V200` `pkg_module_test.sh` 规范）。**禁止把新 Demo 写进 `vendor/libhardware2/src/cmds/`**。
     - 增加 `sync_defconfig_stamp()` 校验 `KERNEL_CONFIG`/`ROOTFS_CONFIG` SHA-256 变化后自动刷新 `.config`；改造 `pack_images()` 与 `do_release()` 支持 eMMC `u-boot-with-spl-mbr-gpt.bin` 与 `rootfs.ext4`、`app.ext4`、`resource.ext4`、`manufacturer.ext4` 分区镜像收集（仅 `MEDIA="nand"` 才触发 `overlay_bootfs` / UBIFS）。
  3. **重构 `scripts/pack_images.sh`**：在 `fakeroot` 内将 `$TARGET` 复制至临时 staging 目录打包（禁止原地修改 `$TARGET`），执行 `host/bin/makedevs`（确保 `/bin/busybox` `4755`、`/tmp` `1777`），**对齐 `Hi3559V200` PR `#22` 读写策略与 `TASK-02` 15 分区表**：Buildroot 启用 `BR2_TARGET_ROOTFS_EXT2_4=y` 生成 **`rootfs.ext4`**（ext4 根文件系统，**禁用只读 `rootfs.squashfs`**），并打包 **`app.ext4`、`resource.ext4`、`manufacturer.ext4`**。
  4. **恢复 `aicsemi` 用户态包与固件**：使用 `rsync -a --exclude='.git' original_bsp/ingenic/wireless/aicsemi/ vendor/wireless/aicsemi/`（严禁 `cp -a` 引入嵌套 `.git`；该目录为用户态构建包、工具与基础固件，内核驱动已位于 `vendor/module_driver/devices/wireless/aic8800D80/`），修改 `scripts/prune_vendor.sh:L56` 保留 `wireless/aicsemi`，并在 `configs/build/common/Config.in` 取消注释/引入 `aic8800d80/Config.in`。将 `Hi3559V200_SDK_V2.0.1.0/fs_overlay/vendor/etc/firmware/` 全部 **15 个** `8800d80` 固件拷贝至 `fs_overlay/x2000_minilite/lib/firmware/aic_fw/`（备注：`original_bsp` 的 SDIO `aic_fw/` 目录仅有 **12 项**——`11` 个固件/配置文件 + `1` 个 `lbh_server` 可执行文件，缺少 `u04`/`h_u02`/`powerlimit` 等固件）。
  5. **创建 `products/x2000_minilite.conf`**（`CHIP="x2000h"`, `MEDIA="emmc"`, `WIRELESS_DIR="vendor/wireless/aicsemi"`, `APP_CONFIG="x2000_minilite_emmc_defconfig"`, `KERNEL_CONFIG="x2000_mb_tsin01_emmc_defconfig"`, `UBOOT_CONFIG="x2000_mb_tsin01_xImage_mmc0"`, `ROOTFS_CONFIG="buildroot_x2000_minilite_defconfig"`, `FS_OVERLAY="fs_overlay/common fs_overlay/x2000_minilite"`）。
  6. **离线 Buildroot `dl/` 源码包核验与预置**：已核验 `vendor/buildroot/buildroot/dl/` 现有 `openssh-8.1p1.tar.gz`、`qtbase-everywhere-src-5.12.7.tar.xz`、`freetype-2.10.1.tar.xz`、`fontconfig-2.13.1.tar.bz2`、`libpng-1.6.37.tar.xz`、`libjpeg-turbo-2.0.4.tar.gz`；`vendor/buildroot/buildroot/dl/` 缺失的 `e2fsprogs-1.45.5.tar.gz`、`hostapd-2.9.tar.gz`、`iw-5.3.tar.xz` 已纳入 **`configs/dl_cache/`（Git LFS 跟踪）** 并在 `sync_offline_dl()` 自动注入沙箱（同时保留 `BR2_DL_CACHE` 扩展接口；`/userdata` 默认采用 `ext4` 由 `e2fsprogs` 自愈修复，无需额外离线包；Stage 4 `harfbuzz` 见 `TASK-11` 使用 `-qt-harfbuzz` 绕过）。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite check
  ./build.sh -p darwin_v211 check
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 两条 `check` 命令均返回 `0`；`vendor/` 既有源码保持零修改（仅允许受控恢复 `vendor/wireless/aicsemi/` 用户态包，补充离线源码包跟踪于 `configs/dl_cache/` Git LFS）；`fs_overlay/x2000_minilite/lib/firmware/aic_fw/` 含完整 15 个固件文件；Buildroot 离线 `dl/` 缺失包清单已清零或记录替代方案。

---

### `TASK-02`（Stage 1 / Days 2–3）：`uboot-x2000` (`512 MiB` `X2000H`)、64 GB GPT、`burned_ddr_id` 与启动守护移植

- **前置依赖**：`TASK-00`、`TASK-01`。
- **目标与范围**：打通 `X2000H` `512 MiB` LPDDR3 + `MSC0` 64 GB eMMC 启动、`UART3` + USB ACM 双调试通道、协调好 `minilite` 3 域 A/B 分区与 `gpt_creator.c` 约束，保留 `2M logo` 分区与资产并移植 `ab_boot`/`mini_bios`/低电保护（Stage 1 允许屏幕无图或显示未校准）。
- **涉及参考与修改路径**：
  - 修改/新增（`configs/uboot/x2000_minilite/`）：
    - `boards.cfg`（新增 `x2000_mb_tsin01_xImage_mmc0`、`x2000_mb_tsin01_uImage_mmc0`）
    - `include/configs/x2000_base_common.h`（解除 `L83` `LPDDR2` 强覆盖、`L235` `CONFIG_JZ_SFC_PE` 条件保护、`L696` `PARTITION_NUM` 扩展）
    - `include/configs/x2000_mb_tsin01.h`（`CONFIG_LPDDR3_NK6CL256M16DKX_H1`、`RMEM_MB=64`、`SYS_UART_INDEX=3`、`CONFIG_CONSOLE_MUX`、`#ifndef CONFIG_SPL_BUILD`）
    - `board/ingenic/x2000_base/mb_tsin01/partitions.tab`（**文件总字节数严格 `< 2048 B`**）
    - `board/ingenic/x2000_base/board.c`、`common/spl/spl_jzsdhci.c`、`drivers/mmc/mmc_write.c`、`arch/mips/cpu/xburst2/x2000_v12/clk.c`、`cmd/ab_boot.c`、`cmd/mini_bios.c`
  - 参考：`Hi3559V200_SDK_V2.0.1.0/{device/usb-burn.xml,release/env.txt,fs_overlay/logo.jpg,open_source/u-boot/u-boot-2020.01/cmd/{ab_boot.c,mini_bios.c}}`；`ingenic/vendor/bootloader/uboot-x2000/{common/spl/spl_auto_args_mem.c:L70-89,tools/ingenic-tools/gpt_creator.c:L138-152,arch/mips/cpu/xburst2/ddr_innophy.c:L545-572}`
- **具体执行步骤**：
  1. **解决 LPDDR3 宏碰撞与 `512 MiB` 内存切分**：在 `x2000_base_common.h:L80-83` 移除无条件 `#define CONFIG_DDR_TYPE_LPDDR2`，由板级配置选择 `CONFIG_DDR_TYPE_LPDDR3` + `LPDDR3_NK6CL256M16DKX-H1.h`；确认 `spl_auto_args_mem.c:L70-89` 在 `RMEM_MB=64` 下输出 `mem=192M@0x0 rmem=64M@0xc000000 mem=256M@0x30000000`；将 `L235` `CONFIG_JZ_SFC_PE` 包裹在 `#if defined(CONFIG_SPL_SFC_NOR) || defined(CONFIG_SPL_SFC_NAND)` 内以保护 `PE16..21`。
  2. **64 GB eMMC (`disk_size = 59000m`) 8 MiB 对齐 GPT 协调**：
     - 同步解决 `x2000_base_common.h:L696` **`PARTITION_NUM 10`** 与 `minilite` 15 分区（`xboot/uboot`, `env`, `logo [2M]`, `misc [1M]`, `kernel_a/b`, `rootfs_a/b`, `app_a/b`, `resource_a/b`, `manufacturer`, `refactory`, `userdata`）冲突：将 `PARTITION_NUM` 调大至 `16`（`gpt_creator.c:L142` `items[128]` 已支持 >10 分区，**只需保证 `partitions.tab` 文件大小 `< 2048 B`** 匹配 `file_buffer[2048]`），设定 **`disk_size = 59000m`**（为二供 `FEMDRW064G-88A19` 与 JEDEC `59,640 MiB` 颗粒预留 `640–680 MiB` 余量），`userdata` 设为 **`56624m`**（`2368m..58992m`，`LINUX_FS`），末尾 `58992m..59000m` 预留 `8 MiB` 供 UEFI 备份 GPT（`gpt_creator.c` `last_lba = disk_blocks - 34`）；其中 `rootfs_a/b`、`app_a/b`、`resource_a/b`、`manufacturer`、`refactory` 全部采用 `ext4`（`S20mount` 默认将空白 `userdata` 格式化为日志型 `ext4`，同时兼容挂载 `vfat utf8`），保留 `logo` 分区（`2M`）并预置 `fs_overlay/x2000_minilite/logo.jpg` 资产占位。
  3. **6 项必选 SPL / eMMC / 时钟修复**：
     - `board.c` `spl_board_init()` + `board_early_init_f()`：尽早置位 `PC00=1`（`VDDIO_SD=1.8V`）、`CPM_EXCLK_DS[31:30]=3`、`PE23=1`（关 `AVDEFUSE`）、`PC07=0`（关 `MS1836S` 省电 `~428 mA`）、`PC14=0`（使能 `BQ25798 /CE`）、`RTC_HWFCR = HWFCR_WAIT_TIME(1000)`；配置 `spl_start_uboot()` 检测 `PB28`（`SW1 UP`）进入救砖命令行。
     - `spl_jzsdhci.c:L1127,L1137-1147`：`CMD1` OCR 设为 `0x40ff8080`（1.8V VCCQ），超时 `2000 ms`（`>= tINIT`）；`L1170-1182` 修复无符号 `bus_width` 下溢并调用 `msc_set_xfer_bus_width(bus_width)`；`L1184-1216` 修复 `MSC_WORKING_CLK > 52000000` 判断以开启 `HS200`（`93.75 MHz` + `CMD21` 调优）。
     - `drivers/mmc/mmc_write.c:L52,L71`：改用 Normal Erase（`0x00000000`）且超时增至 `30000`（规避 `SECURE_ERASE` `40.5 s` 超时）。
     - `x2000_v12/clk.c:L273-278`：`rate > CONFIG_SYS_EXTAL / 4` 时清除 `CPM_MSC0CDR` 的 `MSCCDR_EXCK_E`（`BIT(21)`）。
  4. **`burned_ddr_id @ 0x4480`、双串口与 `ab_boot`/`mini_bios`**：
     - 启用 `SYS_UART_INDEX=3`（`UART3` `PC25/26`，禁止用 `UART2`）与 USB CDC-ACM 复用终端；移植 `ab_boot` 3 域 A/B 切换（`misc` 双备份 CRC32，最大试错 3 次，看门狗 45s）与 `mini_bios` + `BQ25798` 电池门限检查（**`BAT_BOOT_MIN_MV=6500`**, `BAT_OLED_MIN_MV=5600`, `BAT_RECOVERY_MIN_MV=7200`）。
     - 记录并锁定规则：`burner_x2000` 写入的 `burned_ddr_id` 位于 `xboot` 镜像 **`0x4480..0x4483`**，后续所有 OTA 脚本/工具严禁覆写破坏该 4 字节。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite uboot
  wc -c configs/uboot/x2000_minilite/board/ingenic/x2000_base/mb_tsin01/partitions.tab
  # 使用外部 burner_x2000 (x2000h_mmc0_lpddr3_linux.cfg, MMC0 RAW, Info offset=0x4400) 烧录:
  # build/release/x2000_minilite/u-boot-with-spl-mbr-gpt.bin @ 0x0
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - `partitions.tab` `< 2048` 字节；`mips-gcc720-glibc229` 零错误编译出 `u-boot-with-spl-mbr-gpt.bin`；交叉 `UART3`（`115200 8N1`）打印 SPL 识别 **`512M` `X2000H` LPDDR3**、实测 `bootargs` 含 `mem=192M@0x0 rmem=64M@0xc000000 mem=256M@0x30000000`、`MSC0` 8-bit 运行；按住 `PB28` 可进 U-Boot 命令行，`mmc dev 0; part list mmc 0` 完整列出全部 GPT 分区，且低于 `6500 mV` 触发低电保护拦截（若 `HS200 CMD21` 不稳可临时降频至 `50000000` HS52）。

---

### `TASK-03`（Stage 1 / Days 3–5）：Kernel `5.10.186`、`x2000_mb_tsin01.dts` 与板级外设驱动移植

- **前置依赖**：`TASK-02`。
- **目标与范围**：基于原理图构建 `x2000_mb_tsin01.dts` 与内核 defconfig，打通 `MSC0` eMMC、`MSC1` `AIC8800D80`、`I2C1` 总线（供 Stage 2 `SY049`+`TPS65132`）、`I2C` 电源/IMU 驱动（`BQ25798` + `ICM-20948`）、`gpio_keys`、`RTC`、`SADC`、修复 `WDT`/`SDHCI`/`rmem_dev` 内核缺陷，配好 `DWC2` 纯从机 USB、`ramoops` 与 `Helix` 内核态码率控制。
- **涉及参考与修改路径**：
  - 新增/修改（`configs/kernel/x2000_minilite/`）：
    - `arch/mips/configs/x2000_mb_tsin01_emmc_defconfig`
    - `module_drivers/dts/x2000_mb_tsin01.dts`、`module_drivers/dts/x2000-pinctrl.dtsi`（追加 `i2c5_pc` `PC27/28`）
    - 修复：`module_drivers/drivers/mmc/host/sdhci-ingenic.c`（`L89-91` `&` 枚举误用、`CMD0` `.shutdown` 复位）、`module_drivers/drivers/watchdog/ingenic_wdt.c`（`L133` `drvdata->timeout != new_timeout` 与 start/stop）、`module_drivers/drivers/mfd/{ingenic_adc_v13.c,ingenic_adc_aux.c}`（清 `BIT(15)`、修 `aux_name` 悬垂指针与有符号电压返回，导出 `ingenic_sadc_read_mv()`）、`module_drivers/drivers/rtc/rtc-ingenic.c`（`0xA5`+CRC8 NVRAM、`HWFCR_WAIT_TIME(1000)`、导出 `/sys/devices/platform/hisi_rtc/*`）、`arch/mips/xburst2/soc-x2000/reset.c`（关机前轮询 `PE31` 松手防误唤醒）、`arch/mips/xburst2/common/cpu_ddr_test/{ddr_bandwidth_monitor.c,Makefile}`（修复 **`ddr_bandwidth_monitor.c:L444` 5.10 内核已移除的 `init_timers()` -> `timer_setup()`**）
    - 移植：`drivers/power/supply/bq25798_charger.{c,h}`、`drivers/misc/icm20948/icm20948.{c,h}`、`drivers/input/keyboard/gpio_keys.c`
  - 修改（`configs/module_driver/x2000_minilite/`）：
    - `drivers/rmem_manager/rmem_dev.c`（`L177-207` `CMD_RMEM_CACHE` 与 `CMD_RMEM_RECT_CACHE` 补全 `copy_from_user()`）
    - `devices/wireless/aic8800D80/{Makefile,aic8800_bsp/Makefile,aic8800_btlpm/Makefile,aic8800_fdrv/Makefile,aic8800_bsp/aic_wlan_power_control.c}`
  - 参考：`Hi3559V200_SDK_V2.0.1.0/open_source/linux/linux-4.19.y/drivers/{i2c/charger/BQ25798.c,misc/icm20948/icm20948.c,input/keyboard/gpio_keys.c,rtc/rtc-hibvt.c}`
- **具体执行步骤**：
  1. **Defconfig 单一驱动归属与核心选项**：开启 `CONFIG_HIGHMEM=y`、`CONFIG_CPU_HAS_MSA=y`、`CONFIG_MIPS_CMDLINE_FROM_BOOTLOADER=y`、`CONFIG_MEDIA_SUPPORT=y`、`CONFIG_VIDEO_DEV=y`、`CONFIG_VIDEOBUF2_VMALLOC=y`、`CONFIG_INGENIC_HELIX=y`、**`CONFIG_INGENIC_HELIX_H264E_RC_IN_KERNEL=y`**（严禁走 Netlink）、`CONFIG_ZRAM=y`、`CONFIG_CRYPTO_LZ4=y`、**`# CONFIG_PSTORE_DEFLATE_COMPRESS is not set`**（保留原始 `'DBGC'` 黑匣子）、`CONFIG_PANIC_ON_OOPS=y`、`CONFIG_PANIC_TIMEOUT=3`、`CONFIG_USB_DWC2_PERIPHERAL=y`（`EXT_ID_PIN=n`, `EXT_VBUS_DETECT=n`）。内置 `MMC_SDHCI_INGENIC`、`I2C_INGENIC`、`I2C_GPIO`、`MFD_INGENIC_SADC_V13`、`INGENIC_WDT`、`KEYBOARD_GPIO`、`RTC_DRV_INGENIC`，禁用冲突的 `MD_X2000_510_{MSC,I2C,ADC,WATCHDOG}`、`CONFIG_INGENIC_SFC`、`CONFIG_FB_INGENIC`、`CONFIG_VIDEO_INGENIC_ISP`。
  2. **按原理图编写 `x2000_mb_tsin01.dts`**：
     - 声明 `reserved_mem@04000000`（`23.75 MiB`）与 `ramoops@057c0000`（`256 KiB`）；不写死 `chosen/bootargs`（由 SPL 传入）。
     - `pinctrl` 使用 3-cell GPIO 绑定；锁定 `gpa_voltage=<GPIO_VOLTAGE_1V8>`、`gpe_msc_voltage=<GPIO_VOLTAGE_1V8>`；GPIO hog：`PC00=HIGH`、`PC07=LOW`、`PB00=LOW`、`PB07=LOW`。
     - 挂载 `&i2c1`（`PC23/24`, `400 kHz`，供 OLED+TPS65132）、`i2c-gpio`（`PC10/11` 接 `bq25798@6b`，`PC12` IRQ，`ce-gpios`=`PC14`，**按 `MB-TSIN01` + `CNT_VA` + `USB_VA` 逐针原理图核验设 `ti,int-bat-adc-channel=<1>`, `ti,ext-bat-adc-channel=<0>`**——即 `SADC_AUX1(V1, ch 1)`=内置 16340 `BAT_IN`、`SADC_AUX0(T3, ch 0)`=外置 18650 `VBAT_OUT`）、`&i2c5`（`&i2c5_pc` `PC27/28` 接 `icm20948@68`，`PE05` IRQ）、`&uart2`、`&uart3`、`&uart9`、`&msc0`（8-bit HS200 `100 MHz`）、`&msc1`（4-bit `50 MHz` SDIO）、`&otg`（`dr_mode="peripheral"`, `device-using-dma=<1>`）、`gpio_keys`（`PB28` UP、`PB29` DOWN、`PE25` MENU、`PE31` POWER）。
  3. **修复内核与模块缺陷**：
     - `sdhci-ingenic.c:L89-91` 将按位 `&` 改为 `==` 判断 `ios.timing`，`.shutdown` 发 `CMD0`；`ingenic_wdt.c:L133` 修复 `new_timeout` 比较，确认心跳喂狗与复位生效；`ddr_bandwidth_monitor.c:L444` 将 `init_timers()` 迁移为 Linux 5.10 `timer_setup()`；`rmem_dev.c:L178,L197` 使用 `copy_from_user()` 拷贝参数数组后再调用 `dma_cache_wback`/`dma_cache_inv`。
     - 移植 `bq25798_charger.c`（`REG13|=0x20` `750kHz`、4 阶 5% SoC、勿重复做 `1800/1024` 缩放）、`icm20948.c`（空闲 `0 IRQ/s`、`AK09916` 轴向对齐）、`gpio_keys.c`（10s+3s 强关机）、`rtc-ingenic.c`。
     - 修复 `aic8800D80` 编译（移除 `x2600_510/msc` 依赖、修正 `$(make)->$(MAKE)`、`BTLPM=n`、`PB01` 3.3V -> `20ms` -> `PE02` 1.8V 上电时序与 `ingenic_mmc_manual_detect` 枚举）。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_driver
  # 板端启动内核后验证:
  cat /proc/iomem | grep -E "reserved|ramoops"
  free -m
  dmesg | grep -E "mmc0|bq25798|icm20948|gpio-keys|ingenic-rtc|wdt"
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 内核顺利挂载/打印出 `~424 MiB` 可用 RAM 与 `reserved_mem@04000000` + `ramoops@057c0000`；`msc0` eMMC GPT 节点 `/dev/mmcblk0p*` 全部识别；`BQ25798`（含 **`SADC_AUX1` 内电 / `SADC_AUX0` 外电**，默认 `=m` 按需加载以保安全启动）、`ICM-20948`（默认 `=m` 按需加载，空闲 `0 IRQ/s`）、4 颗物理按键、RTC 掉电保持与看门狗超时重启均通过内核态检查。

---

### `TASK-04`（Stage 1 / Days 5–6）：RootFS、服务脚本、`xOTA` 与 6 项独立基础 `module_test`

- **前置依赖**：`TASK-03`。
- **目标与范围**：完成 Buildroot 软件包使能与 `fs_overlay/x2000_minilite/` 完整启动链（遵循 `Hi3559V200` PR `#22` `rw,noatime` 挂载策略），移植 `OpenSSH 8.1p1`、`S85USB` 复合 USB、`S60WiFi`（`AIC8800D80`）、`xOTA` 3 域 A/B 工具，并在 `configs/module_test/` 实现 6 个非媒体基础硬件测试 CLI。
- **涉及参考与修改路径**：
  - 修改：`configs/build/x2000_minilite/configs/{x2000_minilite_emmc_defconfig,buildroot/buildroot_x2000_minilite_defconfig}`、`configs/third_party/usb_mtp/`（经 overlay 为 `usb_gadget.c` 补丁 MS OS 1.0 `"MTP"` Extended Compat ID）
  - 新增（`fs_overlay/x2000_minilite/`）：`etc/{inittab,fstab}`、`etc/init.d/{rcS,rcK,S00devs,S01udev,S05zram,S10ko,S20mount,S30ota,S60WiFi,S80SSH,S82app,S85USB,S90haveged,S99ota_confirm}`、`usr/bin/xota`
  - 新增独立工具（`configs/module_test/`）：`bat_test`、`btn_test`、`icm20948_test`、`rtc_test`、`evtest`、`uart_listen`
  - 参考：`Hi3559V200_SDK_V2.0.1.0/fs_overlay/etc/init.d/*`、`runtime_3dparty/src/xota/`、`runtime_3dparty/src/module_test/{bat_test,btn_test,icm20948_test,rtc_test,evtest,uart_listen}/`、`ingenic/fs_overlay/common/etc/init.d/{S60WiFi,S70USB,S80SSH}`
- **具体执行步骤**：
  1. **Buildroot 使能与 OpenSSH (`S80SSH`)**：勾选 `BR2_TARGET_ROOTFS_EXT2_4=y`（输出 `rootfs.ext4`，禁止 `rootfs.squashfs`）、`BR2_PACKAGE_OPENSSH=y`、`E2FSPROGS`、`DOSFSTOOLS`（供 `vfat /userdata` 的 `mkfs.vfat`/`fsck.vfat`）、`GPTFDISK`、`MMC_UTILS`、`HAVEGED`、`I2C_TOOLS`、`HOSTAPD`、`WPA_SUPPLICANT`（若离线 `dl/` 缺 `e2fsprogs`/`dosfstools` 等包须在打包前补齐）；`S80SSH` 持久化 host key 于 `/manufacturer/ssh` 并兼容可读写挂载状态。
  2. **服务链与 PR `#22` `S20mount` RW 策略**：
     - `S05zram`：`24 MiB` 磁盘 / `12 MiB` mem_limit，`lz4`，`swappiness=40`。
     - `S10ko`：按序加载 `utils.ko`、`rmem_manager.ko`（匹配 `64 MiB @ 0x0c000000`）、`soc_rotator.ko`、`soc_fb.ko`、`soc_fb_layer_mixer.ko`、`soc_camera.ko`（`vic0_is_enable=1 vic0_is_isp_enable=0 vic0_mclk_io=-1 vic0_frame_nums=5`）。
     - **`S20mount`（明确对齐 `Hi3559V200` PR `#22` `S20mount:L105-172` 与 `TASK-02` 15 分区 GPT）**：先对各 `ext4` 分区执行 `e2fsck -p`，再以 **`ext4 rw,noatime`** 挂载 `/`、`/app`、`/resource`、`/manufacturer`（以及在恢复/维护模式下以 `ext4 rw,noatime` 挂载 `/refactory`，正常开机保持安全默认未挂载；保留 `remount_ro` 手动运维命令）；空白 `/userdata` 默认格式化为日志型 **`ext4`**（`e2fsck -p` 开机自愈，非空白分区挂载失败时严禁自动格式化破坏用户数据），同时保留对已有 `vfat`（`utf8`）分区的挂载兼容；`/tmp` 为 `8 MiB tmpfs`，配置 `vm.dirty_background_bytes=2097152` / `vm.dirty_bytes=6291456`。
     - `S30ota` + `S99ota_confirm` + `xOTA`：归档 `ramoops` 至 `/userdata/log/crash_*.log`，拉起 `watchdog -t 10 -T 45 /dev/watchdog`（`rcK` 发送 `'V'` 优雅退出）；移植 C 版 `xOTA` 支持 `.simg`/raw ext4 刷写及 **`xboot` `0x4480..0x4483` `burned_ddr_id` 保护**。
     - `S60WiFi`：适配 `aic8800_bsp.ko` + `aic8800_fdrv.ko` 与 `/lib/firmware/aic_fw/`（默认启动保持下电 0V，`ap5g` 模式启动 `hostapd` + `udhcpd`）。
     - `S85USB`（取代 `S70USB`）：支持独立及两两复合模式（默认 `rndis/ncm + mtp` 与 `acm`），后台异步绑定 UDC 消除未插线启动卡顿。
  3. **编写 6 个基础 `configs/module_test/` CLI**：从 `Hi3559V200` 移植 `bat_test`、`btn_test`、`icm20948_test`、`rtc_test`、`evtest`、`uart_listen`（适配 X2000 sysfs/evdev/tty 节点，严守信号退出清理）。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite all && ./build.sh -p x2000_minilite release
  # 板端依次单独运行验证:
  bat_test -n 5
  btn_test
  icm20948_test -n 10
  rtc_test -w
  evtest --btn
  /etc/init.d/S60WiFi ap5g && iperf3 -s -D
  ssh root@<device_ip> "mount && free -m && xota --status"
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 整包全量编出 **`rootfs.ext4`、`app.ext4`、`resource.ext4`、`manufacturer.ext4`**、`xImage`、`u-boot-with-spl-mbr-gpt.bin`（100% 对齐 15 分区 GPT，无 `rootfs.squashfs`）；SSH 免重建密钥登录成功；Windows/Linux 宿主同时识别复合 USB（MTP `/userdata` + NCM/RNDIS + ACM）；`S60WiFi ap5g` 可连通；`xOTA` 正确读写 A/B 槽位且保留 `0x4480`；6 个基础 CLI 均返回退出码 `0`（注：此时屏幕显示仍允许异常或无图）。

---

### `TASK-05`（Stage 2 / Days 7–8）：`lcd_sy049wdm01.ko`、时钟/DSI 修复与 PR `#24` I2C1 状态机移植

- **前置依赖**：`TASK-04`。
- **目标与范围**：完成 `clk-x2000.c` 精确分频、MIPI-DSI `VPG` 与 `<1 ms` LP-11->HS 时序控制、I2C1 原子总线防卡死重试，并通过 `configs/module_driver/` 移植 `lcd_sy049wdm01.ko`（完整继承 PR `#24` 所有寄存器与防拉帘/防电荷泵崩塌铁律）。
- **涉及参考与修改路径**：
  - 修改（`configs/kernel/x2000_minilite/`）：
    - `module_drivers/drivers/clk/ingenic-v2/clk-x2000.c`（`L29-35` `EPLL` 降序表+`{0}` 哨兵；`L93` `mux_lcd` 追加 **`CLK_SET_RATE_PARENT`** 或显式 `EPLL` 初始化；`L134` `CLK_DIV_LCD` 改为 **`CLK_DIVIDER_ROUND_CLOSEST`**）
    - `module_drivers/drivers/clk/ingenic-v2/clk-pll-v1.c`（`L161` `pll->rate_count = len;`；注意 `L91` `pll_rd_vs_rg_table[8]` 限制分频 `rd <= 7`）
    - `module_drivers/drivers/i2c/busses/i2c-ingenic.c`（参照 `i2c-hibvt.c` 加入 NACK/超时总线恢复与重试）
  - 新增/修改（`configs/module_driver/x2000_minilite/`）：
    - `devices/lcd/x2000/lcd_sy049wdm01/{lcd_sy049wdm01_data.c,Makefile,Config.in}` + `package/devices/lcd/x2000/lcd_sy049wdm01/lcd_sy049wdm01.mk` + `package/devices/lcd/{lcd.mk,Config.in}`
    - 修复 3 处旧头文件路径 shadowing：`fb_layer_mixer/fb_layer_mixer.h:L4`、`mipi_dsi/jz_mipi_dsi.h:L4`、`fb/lcd_gpio.c:L5` 指向 `x2000_510/fb/lcdc_data.h`
    - `soc/x2000_510/mipi_dsi/{jz_mipi_dsi.c,jz_mipi_dsi_hal.c}`（支持 `.byte_clock` 直配、`VPG_EN=1` 与 LP-11->HS `< 1 ms` 切换）
    - `soc/x2000_510/fb/{jzfb.c,lcdc_data.h}`（扩展 `post_dsi_enable`、`post_first_frame`、`vpg_active` 生命周期）
  - 参考：`Hi3559V200_SDK_V2.0.1.0/open_source/linux/linux-4.19.y/drivers/video/sy049_dsi/sy049_dsi.c`、`Hi3559V200_SDK_V2.0.1.0/docs/note/mipi-dsi/sy049_coldboot_curtain_debug.md`（PR `#24` `05ebd065b`）
- **具体执行步骤**：
  1. **修复时钟精度**：在 `clk-x2000.c:L134` 为 `CLK_DIV_LCD` 添加 `CLK_DIVIDER_ROUND_CLOSEST`（消除 `_div_round_up` 导致 `54.29 MHz` 掉至 `53.57 MHz` 甚至 `-12.5%` 整数阶跃误差），并在 `clk-x2000.c:L93` 为 `mux_lcd` 挂接 `EPLL` 且加上 **`CLK_SET_RATE_PARENT`**（或显式完成 `EPLL` 初始化）。在 `x2000_pll_rate_table` 中严格满足 `clk-pll-v1.c:L91` `pll_rd_vs_rg_table[8]` 的 **`rd <= 7`** 约束：优先使用 **`380 MHz`（`fd=94, rd=5, od=1`, `VCO=760 MHz`）** `/7=54.286 MHz`、**`352 MHz`** `/3=117.333 MHz`、**`401.143 MHz`（`fd=116, rd=6, od=1`）** `/6=66.857 MHz`（或 **`402.0 MHz`（`fd=133, rd=7, od=1`）** `/6=67.000 MHz`，严禁使用需要 `rd=19` 的 `401.4 MHz` 以防数组越界）以及 `632 MHz` `/9=70.222 MHz` 降序表，末尾带 `{0}` 哨兵。
  2. **DSI `VPG` 与 `< 1 ms` 时序控制**：保持 `VSYNC_ACTIVE_LOW=1, HSYNC_ACTIVE_LOW=1`；在 `jz_mipi_dsi_hal.c` 打开 `VPG_EN=1` + `jzfb.vpg_active=1`，确保 `SLPOUT (0x1100)` 后 **`< 1 ms`** 立即输出连续 HS 视频流锁定 `f_H`（同时避开 `jz_mipi_dsi_hal.c:L323-329` `dphy_pll_table[]` 的 **`(745, 750) Mbps` 硬死区**），首帧 pan 前清除 `VPG_EN=0` 并回调 `post_first_frame()`。
  3. **完整移植 PR `#24`（`05ebd065b`）`I2C1` 初始化状态机**：
     - 通过 `i2c-1` 访问 `TPS65132 (0x3E)` 置 `+5.4V/-5.4V`（`0x00=0x0E, 0x01=0x0E`），配合 `RF-14` 后干净的 `PE22` 时序（拉低 `20 ms` -> 拉高 `60 ms` OTP 重载）。
     - 通过 `i2c-1` 配置 `SY049 (0x4E)`（`udelay(100)` + 1 次重试）：关 DSC（`0x0300=0x0000` + `20 ms`）、设 2-Lane `0x6B00=0x0002`、`0x8206=0x0000`、默认亮度 `500 (0x01F4)`、`rot180`（`0x3600=0x03` + P13/P16）、**`Bank FF=5A80: 0xF22F = (xres <= 1440) ? 0x0001 : 0x0000`**；**注意切至 `960x720`（`HTOTAL=1088, VTOTAL=998`, `SCACTRL=2`）时必须在 `lcd_sy049wdm01_data.c` 同步重算并更新 `SY049` `reg_80` / `reg_81` 前后肩（porch）寄存器，禁止直接套用 `1440p50_fix` 的 `reg_80`/`reg_81`**。
     - **严守暗帘与 1.6s 锁定期**：`SLPOUT` 前预先切至 `Page 11`（`0xF000=0xAA, 0xF001=0x11`）并写 `0xC000=0x0000` 全黑静音 -> `SLPOUT` -> `<1 ms` 切 HS 视频 -> 延时 **`120 ms`** -> `DISPON (0x2900)` -> 保持 **`380 ms`** 暗帘收敛 DFLL（**`SLPOUT` 后 `1600 ms` 内零次 `0xF001` 切页**）-> 首帧就绪后写 `0xC000=0x00FF` 解静音。
     - **Page 0 状态回读铁律**：读 `0x6600/0x6800` 必须在切页前于 **Page 0** 完成；`+1700 ms` 之后方允许切 `Page 10` 读 `0xB608`；导出 `/sys/devices/platform/seeya049/{mode,brightness,standby,mirror_flip,status}`。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_driver
  # 板端加载与检测:
  insmod soc_fb.ko && insmod lcd_sy049wdm01.ko
  i2cdetect -y -r 1
  cat /sys/kernel/debug/clk/clk_summary | grep -E "epll|mux_lcd|div_lcd"
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - `i2cdetect` 稳定检出 `0x3E` 与 `0x4E` 且无 I2C 超时报错；`div_lcd` 分频误差 `< 0.5%`（实测 `54.286 MHz` 等目标值）；内核 dmesg 无 DSI/D-PHY 锁相超时，`P10[0xB608]` 稳定在正常区间（非 `0x0004`）。

---

### `TASK-06`（Stage 2 / Days 8–11）：独立 `dsi_test`、3 级时序回退实测与开机 Logo 验证

- **前置依赖**：`TASK-05`。
- **目标与范围**：在 `configs/module_test/dsi_test/` 实现独立 OLED 验证 CLI（完整复刻 `Hi3559V200` `dsi_test` 生命周期），严格按照 **3 级回退阶梯**完成实测锁定最佳可用分辨率，并打通 U-Boot/内核态开机 Logo 正常显示。
- **涉及参考与修改路径**：
  - 新增：`configs/module_test/dsi_test/{dsi_test.c,Makefile}`
  - 参考：`Hi3559V200_SDK_V2.0.1.0/runtime_3dparty/src/module_test/dsi_test/dsi_test.c`、`Hi3559V200_SDK_V2.0.1.0/docs/note/mipi-dsi/README.md`、`ingenic/vendor/libhardware2/src/cmds/fb_main.c`
- **具体执行步骤**：
  1. **构建 `configs/module_test/dsi_test/`**：采用 `libhardware2/fb.h` 操作 `/dev/fb0`、`/dev/i2c-1` 与 `/sys/devices/platform/seeya049/`，支持彩条/棋盘/单像素边框/十字标绘制，于 `+5s/+10s/+15s/+20s` 周期打印 `P00[0x0A00]`、`P00[0x0500]`、`P00[0x6600/0x6800]`、`P10[0xB608]` 与 `tft_underrun_count`；`SIGINT/SIGTERM` 退出时完整清理恢复。
  2. **严格按序执行 3 级时序回退实测**：
     - **第 1 级：`1440x1080@50Hz`（`0.5` 天快速证伪）**：`HTOTAL=1568, VTOTAL=1498, pclk=117.333MHz, 0x6900=0, 0xF22F=1`。2-Lane burst 需求 **`~1691 Mbps/L`**（连理论极限都超 `1.0 Gbps/L`），记录眼图/链接失败日志后立即进入第 2 级。
     - **第 2 级：`1440x1080@40Hz`（限时 1–2 天台架探测）**：注意若锁定 `f_H=74.9 kHz`（`VTOTAL=1872`）带宽仍为 `1.69 Gbps/L` 无降幅；探测最小消隐（`HTOTAL=1504, VTOTAL=1112, pclk=66.857 MHz [401.143M/6] 或 67.000 MHz [402.0M/6] -> ~963 Mbps/L`）并重调 `P12:0xC2`，此时 **`f_H ≈ 44.5 kHz`** 且 `40 Hz < 60–90 Hz` 规格。连续测试冷启动、待机唤醒、`P10[0xB608]` UVLO 及闪烁；若出现异常或达到 2 天时限，立即收敛结案并切入第 3 级。
     - **第 3 级：`960x720@50Hz` + 屏端 `1.5x` 居中缩放（保底主力方案）**：配置 **`SCACTRL (0x6900)=0x0002`**、**`CASET (0x2A00..01)=0x00A0`（`XS=160` 居中偏移 `240px`）**、`0xF22F=0x0001`、`HTOTAL=1088, VTOTAL=998, pclk=54.286 MHz`（`EPLL=380M/7`, `.byte_clock=97500` -> **`~782 Mbps/L`**，行频由 `49.9 kHz` 经屏内 `1.5x` 升至 **`74.84–74.85 kHz`**），**同步更新 `SY049` `reg_80` / `reg_81` 前后肩寄存器以匹配 `HTOTAL=1088, VTOTAL=998`**；**若 `50 Hz` 下屏端缩放出现偶发闪烁/失锁，立即切换 `960x720@60Hz`（`1088x832`, 同为 `782 Mbps/L` 且满足 `60–90 Hz` 手册要求）**；若后续测试 `1280x720@50Hz`（`632M/9=70.22 MHz`）备选模式，必须设 **`.byte_clock <= 125000`（如 `118750 -> 950 Mbps/L`）或将 `H_blank` 压至 `<= 111`**（`HTOTAL=1391, VTOTAL=998` 计算为 `124920 kHz = 999.4 Mbps/L <= 1.0 Gbps/L`），防止 `jz_mipi_dsi.c` `1.2x` 突发公式计算出 `1,011.6 Mbps/L > 1.0 Gbps/L`。
  3. **回补验证开机 Logo**：在锁定的最终物理时序下，适配并验证 `logo` 分区 / `fs_overlay/logo.jpg` 开机画面在冷启动与重启过程中居中完整、无花屏拉帘。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite module_test && ./build.sh -p x2000_minilite fs
  # 板端依次实测并记录日志:
  dsi_test -m 1440p50 -p stripe -t 15
  dsi_test -m 1440p40 -p stripe -t 60
  dsi_test -m 960p50  -p stripe -t 600
  # (若 50Hz 缩放不稳): dsi_test -m 960p60 -p stripe -t 600
  cat /sys/module/soc_fb/parameters/tft_underrun_count
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 锁定模式连续运行 `>= 10 min` 满足：1px 边框与条纹无错位、冷启动 20 次 0 次横拉帘/白闪、`P00[0x0A00]==0x009C`、`P00[0x0500]==0x0000`、`P00[0x6600/0x6800]==0x0000`、`P10[0xB608] ∈ [0x0088, 0x0097]`、`tft_underrun_count == 0`，且开机 Logo 显示正常。

---

### `TASK-07`（Stage 3 Priority 1 / Days 12–13）：`VI -> VO` — `VIC0` ISP-Bypass `NV12`、`DPU` 双层缩放与 `vic_vo_test`

- **前置依赖**：`TASK-06`（**严格按 P1->P2->P3->P4 顺序执行**）。
- **目标与范围**：打通 `DVP 640x512@50fps UYVY -> VIC0 (跳过 ISP/MScaler) -> DDR NV12 -> DPU Layer 0 硬件缩放至面板分辨率 + Layer 1 居中置顶画中画裁剪放大（`400x320`）`，并交付独立 `configs/module_test/vic_vo_test/`。
- **涉及参考与修改路径**：
  - 新增/修改（`configs/module_driver/x2000_minilite/`）：
    - `devices/camera/x2000/planck640_dvp/{planck640_dvp.c,Makefile,Config.in}` + `package/devices/camera/x2000/planck640_dvp/planck640_dvp.mk`
    - `soc/x2000_510/camera/hal/camera_gpio.c`（`L206,L240` 对 `vic0_mclk_io=-1` 跳过申请）
    - `soc/x2000_510/camera/vic/vic_channel_mem.c`（`L645-669` 修复 `wait_event_interruptible_timeout` 期间持 `drv->lock` 阻塞并发与退出卡死，参照 `5e7f32b2e` `mscaler.c`）
    - `soc/x2000_510/camera/hal/vic.c`（`L418` `Yuv422_order=2` 在硬件实测 U/V 字节序，必要时按 `yuv_data_order` 校正）
    - `soc/x2000_510/fb/jzfb.c`（**详见 §0.1 勘误**：修复 `LAYER0/1_FRAMES=0` 下 `L1123` `assert(fb_index < fbdev->frame_count)`、`L1486` `jzfb_blank` 误调 `lcdc_pan_display(fbdev, 0)` 及 `L1521` `next_frm >= user->frame_count` 拒绝问题；注意因 `CONFIG_MD_BUILTIN=y`，修改后须执行 `./build.sh -p x2000_minilite kernel`）及 `fb_layer_mixer/dpu_hal.c` / `fb/lcdc.c`（配置 Full-Range BT.601 `LAY0/1_CSC_*`）
  - 新增独立工具：`configs/module_test/vic_vo_test/{vic_vo_test.c,Makefile}`
  - 参考：`vendor/libhardware2/src/cmds/{camera_nv12_preview.c,fb_scale_main.c}`、`vendor/module_driver/devices/camera/x2000/gc0308_dvp/`
- **具体执行步骤**：
  1. **传感器驱动与 `VIC0` 旁路参数**：编写 `planck640_dvp.c`，必须设定 `.dbus_type = SENSOR_DATA_BUS_DVP`、**`.dvp.data_fmt = DVP_YUV422` (`3`，严禁填 `6`)**、**`.dma_mode = SENSOR_DATA_DMA_MODE_NV12` (`6`)**（因为 `jzfb` 拒绝 `fb_fmt_yuv422`，由 `VIC0` DMA 直接转出 `NV12` 给 DPU 使用，且省 25% DDR 带宽）、`isp_clk_rate = 300000000`。
  2. **绕过 `libmedia` 直调 `libhardware2/camera.h`**：在 `vic_vo_test.c` 直接打开 `/dev/vic0` 取帧，零拷贝将 `NV12` 物理/虚拟地址提交给 DPU `Layer 0`（`Z=0` 硬件双三次缩放至面板分辨率 `960x720` 或锁定模式），同时开启 `Layer 1`（`Z=1`）对 `640x512` 中心区域裁剪并等比缩放至 **`400x320` 居中置顶**（通过 `lcdc_layer` `y.mem/uv.mem` 偏移与全行 `stride=640` 实现零拷贝裁剪，验证两路硬件缩放器同时工作）。
  3. **提供 `--synthetic` 脱机调试模式**：内置软件生成动态 `NV12` 红外渐变条纹写入 `/dev/rmem_manager`（带 `rmem_cache_sync()`），在无物理机芯输入时亦可独立验证 DPU 双层裁剪缩放与 U/V 颜色顺序。
- **构建/验证命令**：
  ```sh
  # 注意：因 CONFIG_MD_BUILTIN=y，修改 jzfb.c/dpu_hal.c/lcdc.c 后必须编 kernel，修改 camera 驱动编 module_driver
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_driver && ./build.sh -p x2000_minilite module_test && ./build.sh -p x2000_minilite fs
  # 板端运行:
  insmod sensor_planck640_dvp.ko cam_bus_num=0 width=640 height=512 dma_mode=6 yuv_order=3 isp_clk_rate=300000000
  vic_vo_test --dev /dev/vic0 --fb /dev/fb0 --out-w 960 --out-h 720 --pip 400x320 --frames 3000
  cat /sys/vic0/show_frm_cnt
  cat /sys/module/soc_fb/parameters/tft_underrun_count
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 实测 `50.0 fps`（`3000` 帧 `60.0 s`）满帧显示；`/sys/vic0/show_frm_cnt` `overflow==0, error==0`；画面黑白灰阶/伪彩正确无 U/V 反色与黑/白切边；`400x320` PiP 居中置顶清晰；`Ctrl-C` 退出耗时 `< 50 ms`（无锁卡死）；`tft_underrun_count == 0`。

---

### `TASK-08`（Stage 3 Priority 2 / Days 14–16）：`VI -> VO -> DDR -> VENC` — 修复 Writeback/MSA/Helix 与 `vo_wb_venc_test`

- **前置依赖**：`TASK-07`。
- **目标与范围**：修复已定位的所有 DPU Writeback（`SRDMA_DISPLAY` / `fb_layer_mixer`）、`msa_convert.c` 及 `Helix` VPU 阻塞缺陷，交付独立 `configs/module_test/vo_wb_venc_test/` 验证 `H.264 + 0.5fps MJPEG` 编码与 `ddr_bandwidth_monitor` 实测，并记录面板分辨率锁定与降带宽应急路径。
- **涉及参考与修改路径**：
  - 修改（`configs/module_driver/x2000_minilite/`）：
    - `soc/x2000_510/fb/jzfb.c`（**注：`CONFIG_MD_BUILTIN=y` 内建于内核，修改后须编 `kernel`；行号已对齐 `3224f23f4`**）：
      1. ~~越界与死锁~~（**已修复**：`L1314`/`L1506` `>= 4` 与 `L1508` `mutex_unlock(&fbdev->dev_lock)` 已在 `3224f23f4` 落地）；
      2. 修复 **`L1321`（`CMD_set_cfg`）与 `L1403`（`CMD_read_reg`）缺少 `copy_from_user()`** 直接解引用用户态 `arg` 指针的内核崩溃隐患；
      3. 在 `L1314` 校验前处理新 ioctl **`CMD_get_wb_index`**（返回当前完成写回的 `wb_index` 槽位）；
      4. 在 `L946-957` `run_fb_mixer()` 写回完成、交由用户态读取写回缓冲（`/dev/fb3`，内部 `fbdev[4]`）前执行 **`dma_cache_inv()`** 消除 Cache 脏读；
      5. 若启用写回 `RGB565` 降带宽应急预案，须在 `jzfb.c`（`L456` 等处）**将 `jzfb.mixer_cfg.format` 与 `srdma_cfg.fb_fmt` 从 `jzfb.pdata->fb_fmt` 解耦**，避免修改全局 `fb_fmt` 导致 `/dev/fb2` 丢失 `ARGB8888` 每像素 Alpha。
    - `soc/x2000_510/fb_layer_mixer/fb_layer_mixer.c`：
      1. 修复 **`L440` `CMD_SET_INPUT_LAYER` 缺少 `copy_from_user()`** 直接解引用用户态指针的内核崩溃隐患；
      2. 修复 **`L190, L207` `m_cache_sync_write(frame->framedesc, sizeof(*frame->framedesc))`**（原代码 `sizeof(frame->framedesc)` 仅刷 4 字节指针长度！）。
  - 修改（`configs/kernel/x2000_minilite/`）：
    - `module_drivers/drivers/media/v4l2-core/videobuf2-dma-contig-ingenic.c`（`L152` 改 `dma_sync_single_for_cpu`、`L636` 清 debug printk、`L656` 补 `+ offset`）
    - `module_drivers/drivers/media/platform/ingenic-vcodec/helix/helix_ops.c`（**`L814` 对 `VB2_MEMORY_USERPTR` 补全 `ALIGN(coded_height, 16)` 校验**、`L851` 修 `>` 为 `<` 比较符、`L1280` 按需放开 `4 Mbps` 硬顶或记录 `4 Mbps` 默认上限）
    - `module_drivers/drivers/media/platform/ingenic-vcodec/helix/h264e.c`（**`L100, L1296` 修复 `ctx->framesize = width * ALIGN(height, 16);`**，解决 `1440x1080` 编码时 `ctx->fb[0..2]` 参考帧按 `1080` 未对齐分配导致 1088 行越界问题）
    - `module_drivers/drivers/media/platform/ingenic-vcodec/helix/h264e_rc.c`（`L397-402` 头编码改写 `CKSEG1ADDR(bs->va)` + `iob()` 防写回丢失 SPS/PPS）
  - 新增独立工具：`configs/module_test/vo_wb_venc_test/{vo_wb_venc_test.c,msa_csc.c,Makefile}`
  - 参考：`vendor/libmedia/core/convert/msa_convert.c:L97-133`（**严禁直接复用**，存在 `p0` 宏硬编码、4B `BGRA` 步长及非 16 像素对齐尾部 Bug）、`vendor/libhardware2/src/cmds/{camera_h264_encode.c,camera_jpeg_encode.c}`
- **具体执行步骤**：
  1. **加载参数与架构约束实配**：
     - 因 `CONFIG_MD_BUILTIN=y` 已将显示栈内建于内核，启用 `SRDMA_DISPLAY` 请直接执行 **`/etc/init.d/S10ko switch-srdma on 3`**（其内部按序设置 `fb_is_srdma=1`、`mixer_enable=1`、`srdma_enable=1`、`srdma_frames=3` 并触发 `seeya049/mode` 重初始化；且因 `layer3_enable=0`，内核注册的写回节点为 **`/dev/fb3`** 而非 `/dev/fb4`，可通过 `/etc/init.d/S10ko switch-srdma status` 确认）。
     - **关键架构事实告知**：`jzfb` 的 `fbdev[4]`（实际设备节点 **`/dev/fb3`**）**强制锁定为当前面板输出分辨率**（如 `960x720`），且同一时刻只能输出**单一合成帧**（无法同时给 Ch1 吐带 UI 帧、给 Ch2 吐无 UI 帧）。若需编码 `1440x1080` 独立无 UI 流，可走 `VIC NV12 -> Helix`（若不需放大）或通过独立 `/dev/fb_layer_mixer`（需加跨驱动互斥锁）或采用 **DPU 直通显示 + 双核 CPU-MSA 旁路缩放/合成方案**。
  2. **重构无 Bug 的 `-mmsa` `XRGB8888/RGB565 -> NV12` 转换与 SMP Cache 同步**：在 `configs/module_test/vo_wb_venc_test/msa_csc.c` 用 `mips-gcc930 -O3 -mmsa` 重写 `xrgb8888_to_nv12_msa()`（正确传递行指针 `p` 修复 `p0` 宏缺陷，并处理 `width % 16 != 0` 尾部）。每个工作线程写完目标 `NV12` 后，必须在本核调用 `rmem_cache_sync(rmem_fd, va, size, rmem_cache_mem_to_dev)` 再送入 `/dev/video1` `USERPTR`。
  3. **配置 `Helix` 编码（H.264 + 0.5fps MJPEG，无 H.265）**：`RC_IN_KERNEL=y`，以 `960x720@25fps`（或若测 `1440x1080` 单路则先应用 `h264e.c:L100,L1296` + `helix_ops.c:L814,L851` 修复，分配 `1440x1088` 对齐内存并清零 `1080..1087` 行）编码 `H.264` + `0.5fps MJPEG`（`V4L2_CID_JPEG_COMPRESSION_QUALITY=2`），注意单路码率上限及单有序工作队列吞吐（`<= 62.2 MPix/s @ 300 MHz`）。
  4. **实测 DDR 带宽与切换应急阶梯**：同步开启 `ddr_bandwidth_monitor` 记录 `960x720 32bpp` vs `RGB565` 带宽占耗与 `tft_underrun_count`（注意若切换 `RGB565` 写回，须先按上述 `jzfb.c` 解耦 `mixer_cfg.format` / `srdma_cfg.fb_fmt` 与 `pdata->fb_fmt` 以保住 `/dev/fb2` `ARGB8888`）。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_driver && ./build.sh -p x2000_minilite module_test && ./build.sh -p x2000_minilite fs
  # 板端测试（先热切换开启 SRDMA 写回；节点通常为 /dev/fb3，可用 switch-srdma status 确认）:
  /etc/init.d/S10ko switch-srdma on 3
  echo "0:1:3:6" > /sys/kernel/debug/ddr/monitors
  vo_wb_venc_test --wb-dev /dev/fb3 --venc-dev /dev/video1 --fps 25 --h264 /userdata/wb_960p.h264 --jpg /userdata/wb_960p.jpg --seconds 30
  cat /sys/kernel/debug/ddr/monitors
  cat /sys/module/soc_fb/parameters/tft_underrun_count
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - `wb_960p.h264` 经宿主 `ffprobe` / `ffmpeg -v error -i ... -f null -` 零报错解码，无隔行重影（`p0` 已修）、无跨核撕裂（`rmem_cache_sync` 生效）、每 IDR 含完整 SPS/PPS；`wb_960p.jpg` 含标准 `0xFFC4` DHT 表可正常打开；`tft_underrun_count == 0` 且实测 DDR 带宽留足余量（若超标，立即启用 **`RGB565` 写回（已解耦 `jzfb` 格式，保留 `/dev/fb2` `ARGB8888`） -> `25fps` 写回 -> `VIC NV12` 旁路 / DPU 直通显示 + 双核 CPU-MSA 旁路缩放/合成方案** 应急阶梯）。

---

### `TASK-09`（Stage 3 Priority 3 / Days 17–18）：`VI -> VO -> DDR -> VENC -> Other` — `f_uvc` H.264 补丁与 `uvc_gadget_test`

- **前置依赖**：`TASK-08`。
- **目标与范围**：突破原厂 `f_uvc` 仅支持 `ISOC + MJPEG/YUV` 的限制，补丁内核 `f_uvc` 支持 `FRAMEBASED` / `H.264`（可选 HS-Bulk + ZLP），交付独立 `configs/module_test/uvc_gadget_test/` 验证向宿主 PC 推流 UVC（`H.264` / `MJPEG`），并完成独立 eMMC 写盘与 `AIC8800` WiFi 吞吐体检。
- **涉及参考与修改路径**：
  - 修改（`configs/kernel/x2000_minilite/`）：
    - `include/uapi/linux/usb/video.h`（追加 `uvc_format_framebased` / `uvc_frame_framebased`）
    - `drivers/usb/gadget/function/{u_uvc.h,uvc.h,uvc_configfs.c,f_uvc.c,uvc_v4l2.c,uvc_video.c,uvc_queue.c}`（新增 `UVCG_FRAME_BASED` / `V4L2_PIX_FMT_H264` 支持、可选 `streaming_bulk` 零 alt 端点切换与 ZLP 修复）
  - 更新：`fs_overlay/x2000_minilite/etc/init.d/S85USB`（新增 `uvc` ConfigFS 配置分支与复合配对）
  - 新增独立工具：`configs/module_test/uvc_gadget_test/{uvc_gadget_test.c,Makefile}`（写回路径直接复用 `TASK-08` 重写的 `configs/module_test/vo_wb_venc_test/msa_csc.c`）
  - 参考：`Hi3559V200_SDK_V2.0.1.0/open_source/linux/linux-4.19.y/drivers/usb/gadget/function/{f_uvc.c,uvc_configfs.c,uvc_v4l2.c,uvc_video.c,u_uvc.h,uvc.h}`（**已完整实现 `UVCG_FRAME_FRAME_BASED` (`H.264`) 与 Bulk ZLP，可直接对照移植至 5.10**）、`Hi3559V200_SDK_V2.0.1.0/mpp/sample/uvc_app/`、`ingenic/configs/kernel/x2000_minilite/drivers/usb/dwc2/gadget.c`（已设置 `sg_supported=false` 规避 DDMA 崩溃）
- **具体执行步骤**：
  1. **补丁 `f_uvc` 驱动**：DTS 已配 `g-use-dma;` 且 `dwc2/gadget.c` 已置 `sg_supported=false`（避开 DDMA `use_sg=1` 空指针崩溃），直接对照 Hi3556 4.19 `f_uvc` 在 `uvc_configfs.c`/`f_uvc.c`/`uvc_v4l2.c` 注册 `FRAMEBASED` `H.264` 格式描述及流控，完善 Bulk/ISOC 与 ZLP 发送；在 `S85USB`（已预置 `Func_SetupUvc()` 框架）补齐 `streaming_bulk` 与 `H.264` 帧格式描述符（**严禁声明原始 `RGB24` 流，USB 2.0 HS 带宽不足**）。
  2. **编写独立 `uvc_gadget_test`**：监听 `/dev/videoX` UVC gadget 事件，拉取 `Helix`（`/dev/video1`）编码产出的 `H.264` / `MJPEG` 码流通过 `QBUF` 推至宿主 PC（`VS_COMMIT_CONTROL` 时强制触发 `Helix` 立即出 IDR 帧）。**输入源明确分工**：使用 `--wb-fb /dev/fb3`（内部 `fbdev[4]`）时，须先执行 `/etc/init.d/S10ko switch-srdma on 3` 并在后台启动 `vic_vo_test &` 以持续产出合成帧，再**直接复用 `TASK-08` 重写的 `msa_csc.c`（`XRGB8888 -> NV12`）**送入 `Helix`；若走无 UI 旁路，则直连 `/dev/vic0` 取 **`VIC NV12`** 裸帧送入 `Helix`（无需 `msa_csc`）。
  3. **独立存储与 WiFi 吞吐基线检查**：在板上独立实测 eMMC `/userdata` 顺序写速（验证远高于 `>= 4 Mbps` 码流）与 `AIC8800D80` `ap5g` 模式下 `iperf3` TCP/UDP 吞吐稳定性。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_test && ./build.sh -p x2000_minilite fs
  # 板端运行（先通过 S10ko switch-srdma on 3 启用 SRDMA_DISPLAY 写回节点 /dev/fb3）:
  /etc/init.d/S10ko switch-srdma on 3
  /etc/init.d/S85USB uvc
  vic_vo_test --dev /dev/vic0 --fb /dev/fb0 --out-w 960 --out-h 720 --frames 6000 &
  uvc_gadget_test --uvc-dev /dev/video3 --venc-dev /dev/video1 --wb-fb /dev/fb3 --seconds 120
  # 宿主机使用 ffplay / Windows 相机 / OBS 验证视频流；并单独测 eMMC 与 WiFi:
  dd if=/dev/zero of=/userdata/bench.bin bs=1M count=100 conv=fsync
  iperf3 -c <host_ip> -u -b 20M -t 30
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 宿主机免驱识别 UVC 设备并连续拉流 `H.264` 与 `MJPEG` 各 `>= 2 min` 无断流、无内核 Panic、无首帧绿屏；eMMC 连续写速 `>= 15 MB/s`；`AIC8800D80` `5GHz AP` 稳定维持 `>= 20 Mbps` 无掉线。

---

### `TASK-10`（Stage 3 Priority 4 / Days 18–19）：`VI -> VO <- FB (UI)` — `/dev/fb2` 双缓冲 `ARGB8888` 叠显与 `fb_overlay_test`

- **前置依赖**：`TASK-07`。
- **目标与范围**：在实时 `VI -> VO` 视频流之上打通 `/dev/fb2`（`DPU Layer 2`）双缓冲 `ARGB8888` 图形叠显，验证彩色矩形、半透明区域与动态移动准星，并与 Stage 4 Qt5 的 **`l_PREMULT`** 预乘策略完全对齐。
- **涉及参考与修改路径**：
  - 修改（`configs/module_driver/x2000_minilite/`）：
    - `devices/lcd/x2000/lcd_sy049wdm01/lcd_sy049wdm01_data.c`（确认 `.fb_fmt = fb_fmt_ARGB8888`）
    - `soc/x2000_510/fb/jzfb.c:L448`（确认将硬编码 `cfg->alpha.enable = 1;` 改为 `cfg->alpha.enable = (fbdev->alpha < 255) ? 1 : 0;`；注意内建于内核，修改后须编 `kernel`）
    - `soc/x2000_510/fb_layer_mixer/dpu_hal.c:L170`（**显式对齐 `l_PREMULT` 策略**：若全流程统一采用预乘 `ARGB` [兼容 Stage 4 Qt5 `QImage::Format_ARGB32_Premultiplied`] 则设为 `l_PREMULT=0` 并在测试绘制时做预乘；或通过 Kconfig/模块参数开关支持直通 `l_PREMULT=1` 与预乘 `l_PREMULT=0` 切换，**严禁与 Stage 4 各自硬编码打架**）
  - 核验：`configs/module_driver/x2000_minilite/soc/x2000_510/fb/jzfb.c:L145-151`（`CONFIG_MD_BUILTIN=y` 下已默认开启 `L0/L1/L2` 且 `LAYER0/1_FRAMES=0`, `LAYER2_FRAMES=2`, `LAYER2_ALPHA=255`，满足 `jzfb.c` 连续层使能校验）
  - 新增独立工具：`configs/module_test/fb_overlay_test/{fb_overlay_test.c,Makefile}`
  - 参考：`vendor/libhardware2/src/cmds/fb_main.c`
- **具体执行步骤**：
  1. **严格隔离 `/dev/fb2` 控制方式**：`/dev/fb0`（`L0`）与 `/dev/fb1`（`L1`）走 `CMD_set_cfg`/`CMD_enable_cfg` 接管实时视频；**`/dev/fb2`（`L2`，`FRAMES=2`，`yres_virtual = 2 * yres`）严禁调用 `CMD_enable_cfg`**，全程仅使用标准 `mmap` + `FBIOPAN_DISPLAY`（切换 `yoffset = 0 / yres`）。
  2. **对齐 `l_PREMULT` 规则**：在 `dpu_hal.c:L170` 确定并记录唯一预乘约定（推荐设 `l_PREMULT=0` 以原生匹配 Stage 4 Qt5 `Format_ARGB32_Premultiplied`，消除抗锯齿准星黑边），`fb_overlay_test` 按同一格式填充内存。
  3. **实现独立 `fb_overlay_test`**：先用 `A=0x00` 清空双缓冲背景（DPU 无硬件 Colorkey，全靠每像素 Alpha 透传底层红外视频），绘制多色矩形、半透明 HUD 框（`A=0x80`）与 50 Hz 移动准星十字，与 `vic_vo_test` 并行运行。
- **构建/验证命令**：
  ```sh
  # 注意：因 CONFIG_MD_BUILTIN=y，修改 jzfb.c/dpu_hal.c/lcdc.c 后必须编 kernel，修改 camera 驱动编 module_driver
  ./build.sh -p x2000_minilite kernel && ./build.sh -p x2000_minilite module_driver && ./build.sh -p x2000_minilite module_test && ./build.sh -p x2000_minilite fs
  # 板端并行启动 VI->VO 与 FB->VO:
  vic_vo_test --dev /dev/vic0 --fb /dev/fb0 --out-w 960 --out-h 720 --frames 3000 &
  fbset -fb /dev/fb2
  fb_overlay_test --fb /dev/fb2 --fps 50 --seconds 30
  cat /sys/module/soc_fb/parameters/tft_underrun_count
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - `fbset -fb /dev/fb2` 确认为 `rgba 8/16,8/8,8/0,8/24` 且 `yres_virtual == 2 * yres`；`FBIOPAN_DISPLAY` 零 `-EINVAL`；彩色矩形、半透明蒙版与移动准星流畅叠加在动态红外视频上，无撕裂、无黑边晕环（halo）、`tft_underrun_count == 0`。

---

### `TASK-11`（Stage 4 / Days 20–23）：Buildroot `qt5base 5.12.7`、`QLinuxFbScreen` 补丁与多语言字库

- **前置依赖**：`TASK-10`。
- **目标与范围**：在离线条件下编译 Buildroot `qt5base 5.12.7`（`-linuxfb` + 内部 `-qt-harfbuzz`），注入强制性的 `QLinuxFbScreen` 双缓冲 `FBIOPAN_DISPLAY` 与脏矩形（Dirty-Rect）刷新补丁，打包 CJK/多语言字体，并与 `TASK-10` 锁定一致的 `l_PREMULT` 契约。
- **涉及参考与修改路径**：
  - 修改：`configs/build/x2000_minilite/configs/buildroot/buildroot_x2000_minilite_defconfig`（沿用 `vot_x2000_ingenic_board_defconfig:L142` 默认 `BR2_GLOBAL_PATCH_DIR="$(TOPDIR)/../buildroot_patch/patchs"`，由 `TASK-01` 的 `sync_sources()` 将 `configs/build/x2000_minilite/patches/` 同步至 **`$BUILD_DIR/buildroot/buildroot_patch/patchs/`**，切勿覆写为仅含本产品补丁的目录以免丢失 `fix-limits-not-include-bug.patch` 与 `qt-linux-input.patch`）
  - 覆写 Buildroot 补丁：`configs/build/x2000_minilite/patches/qt5base/qt-linuxfb-pandisplay.patch`（修改 `src/plugins/platforms/linuxfb/qlinuxfbscreen.{h,cpp}`；刻意沿用与 `vendor/buildroot/buildroot_patch/patchs/qt5base/qt-linuxfb-pandisplay.patch` 同名，使 `rsync` 原位替换原厂全帧重绘补丁并保留 `fix-limits-not-include-bug.patch` 与 `qt-linux-input.patch`）
  - 字体资产：`fs_overlay/x2000_minilite/usr/share/fonts/`（中/日/英/俄/阿文兼容 TTF/OTF 精简字库）及 `/etc/fonts/fonts.conf`
  - 参考：`vendor/buildroot/buildroot/package/qt5/qt5base/{qt5base.mk,Config.in}`、`vendor/buildroot/buildroot/dl/qt5base/qtbase-everywhere-src-5.12.7.tar.xz`
- **具体执行步骤**：
  1. **避开 `dl/harfbuzz` 离线陷阱启用 Qt5**：
     - 在 `buildroot_x2000_minilite_defconfig` 启用 `BR2_PACKAGE_QT5=y`、`BR2_PACKAGE_QT5BASE=y`、`BR2_PACKAGE_QT5BASE_GUI=y`、`BR2_PACKAGE_QT5BASE_WIDGETS=y`、`BR2_PACKAGE_QT5BASE_LINUXFB=y`、`BR2_PACKAGE_QT5BASE_FONTCONFIG=y`、`BR2_PACKAGE_QT5BASE_PNG=y`、`BR2_PACKAGE_QT5BASE_JPEG=y`（关联 `libjpeg-turbo`）、`BR2_PACKAGE_QT5BASE_NETWORK=y`、`BR2_PACKAGE_QT5BASE_SQL=y`、`BR2_PACKAGE_QT5BASE_SQLITE_SYSTEM=y`、`BR2_PACKAGE_FREETYPE=y`、`BR2_PACKAGE_TSLIB=n`、`BR2_PACKAGE_QT5BASE_ICU=n`。
     - **关键配置**：**显式关闭 `BR2_PACKAGE_QT5BASE_HARFBUZZ`（`# BR2_PACKAGE_QT5BASE_HARFBUZZ is not set`）**，改设 **`BR2_PACKAGE_QT5BASE_CUSTOM_CONF_OPTS="-qt-harfbuzz"`**（`qt5base.mk:L342` 将其置于编译选项末尾覆盖 `-no-harfbuzz`，直接编译源码自带 `src/3rdparty/harfbuzz-ng`，零依赖缺失的 `dl/harfbuzz`）。
     - 若确认 `mini-lite-ui` 源码实际使用了 `QSvgRenderer` 或 QML，须提前将 `qt5svg-5.12.7` / `qt5declarative-5.12.7` tarball 放入 `dl/` 后再勾选。
  2. **编写 `QLinuxFbScreen` 强制覆写补丁 (`qt-linuxfb-pandisplay.patch`)**：
     - 注：原厂 `vendor/buildroot/buildroot_patch/patchs/qt5base/qt-linuxfb-pandisplay.patch`（`L176-182`）**已实现 `FBIOPAN_DISPLAY` 双缓冲切换**，但注释掉了脏矩形循环并改为每帧全屏 `blitter->drawImage(QPointF(0, 0), mScreenImage)`，会导致 `278–1866 MB/s` 无效 DDR 带宽浪费；因此必须用同名补丁覆写以恢复增量脏矩形拷贝。
     - 补丁逻辑：当 `vinfo.yres_virtual >= 2 * vinfo.yres` 时映射两块物理帧缓存 `mFbBuf[0]`/`mFbBuf[1]`；维护 `QRegion mPrevDirty[2]`；在 `doRedraw()` 中**仅将 `touched | mPrevDirty[back]` 脏矩形区域**从 `mScreenImage` 拷贝至 `mFbBuf[back]`，更新 `mPrevDirty[back] = touched`，调用 `ioctl(mFbFd, FBIOPAN_DISPLAY, &vinfo)` 切换 `yoffset = back * vinfo.yres`，随后 `back ^= 1`。
  3. **像素格式与字体打包**：`QLinuxFbScreen` 使用 `QImage::Format_ARGB32_Premultiplied` 对齐 `TASK-10` 确立的 `dpu_hal.c:L170` **`l_PREMULT=0`**；精简并安装中/多语字体至 `fs_overlay/x2000_minilite/usr/share/fonts/`（控制总大小合理以适配 rootfs）。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite buildroot
  ls -la build/x2000_minilite/buildroot/buildroot/output/host/bin/qmake
  ls -la build/x2000_minilite/buildroot/buildroot/output/target/usr/lib/qt/plugins/platforms/libqlinuxfb.so
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - Buildroot 全离线编译 `qt5base 5.12.7` 零报错完成；交叉版 `host/bin/qmake` 与 `libQt5{Core,Gui,Widgets}.so`、`libqlinuxfb.so` 生成完毕；`strings libqlinuxfb.so` 可检出补丁标志或反汇编/构建日志确认已覆写的 `qt-linuxfb-pandisplay.patch`（含脏矩形+双缓冲 `FBIOPAN_DISPLAY`）已应用，且 `fix-limits-not-include-bug.patch` 与 `qt-linux-input.patch` 未被丢弃。

---

### `TASK-12`（Stage 4 / Days 24–28）：独立 `qt_fb_test` 叠显验收、全阶段回归缓冲与应急预案

- **前置依赖**：`TASK-11`。
- **目标与范围**：使用 Buildroot `host/bin/qmake` 编译独立 `configs/module_test/qt_fb_test/`，在实时 `VI -> VO` 视频上实测多语言文字、状态 HUD 与动态移动准星（`>= 15 fps`），完成 Days 27–28 跨阶段回归测试，并保留 `LVGL v8.3.9` 作为备选文档预案。
- **涉及参考与修改路径**：
  - 新增：`configs/module_test/qt_fb_test/{qt_fb_test.pro,main.cpp,Makefile}`（`Makefile` 调用 `build/x2000_minilite/buildroot/buildroot/output/host/bin/qmake` 交叉构建，产物入 `/usr/bin/qt_fb_test`）
  - 备选参考（仅应急，不实现）：`vendor/third_party/lvgl/`（`lvgl.8.39.tar.bz2` + `-mmsa`）
- **具体执行步骤**：
  1. **编写 `qt_fb_test`**：使用透明 `QWidget`（`Qt::WA_TranslucentBackground` + `WA_NoSystemBackground`），严格使用局部脏矩形 `update(rect)` 重绘（禁止全屏刷）：
     - 渲染多语言测试文本（简/繁体中文、英文、俄文西里尔字母、阿拉伯文/日文示例）+ 电池/帧率/时间状态 HUD；
     - 以平滑动画移动抗锯齿狙击准星（`>= 15 fps`，目标 25–50 fps）。
  2. **并发带宽与稳定性实测**：后台运行 `vic_vo_test`（`VI -> VO` `/dev/fb0`），前台运行 `qt_fb_test`（`/dev/fb2`），使用 `ddr_bandwidth_monitor`（`0:1:3:6`）、`top` 与 `tft_underrun_count` 记录 DDR 带宽、CPU 占用与 Qt RSS 内存。
  3. **Days 27–28 跨阶段回归缓冲**：全量 `./build.sh -p x2000_minilite all && release` 打包烧录后，逐一回归验证所有独立工具（`bat_test`、`btn_test`、`icm20948_test`、`rtc_test`、`dsi_test`、`vic_vo_test`、`vo_wb_venc_test`、`uvc_gadget_test`、`fb_overlay_test`、`qt_fb_test`），确认 `ramoops` 无异常崩溃记录。
  4. **应急预案（仅当实测未过门禁时启用）**：若 Qt5 在叠加态下仍因复杂动效突破 `1.65 GB/s` 导致 `tft_underrun_count > 0`，先将 Qt 重绘上限节流至 `15–25 fps`；若仍不满足产品需求，则记录切换至 `vendor/third_party/lvgl/`（`v8.3.9` + `-mmsa` 脏矩形）的技术评估结论。
- **构建/验证命令**：
  ```sh
  ./build.sh -p x2000_minilite all && ./build.sh -p x2000_minilite release
  # 板端测试:
  echo "0:1:3:6" > /sys/kernel/debug/ddr/monitors
  vic_vo_test --dev /dev/vic0 --fb /dev/fb0 --out-w 960 --out-h 720 --frames 15000 &
  QT_QPA_PLATFORM=linuxfb:fb=/dev/fb2 QT_QPA_FONTDIR=/usr/share/fonts qt_fb_test --duration 300
  cat /sys/kernel/debug/ddr/monitors
  cat /sys/module/soc_fb/parameters/tft_underrun_count
  ```
- **硬性验收门禁 (Acceptance Gate)**：
  - 中/多语言文字清晰无方块缺字（`□`）；抗锯齿准星以 **`>= 15 fps`** 平滑移动无撕裂、无黑边晕环；Qt 进程 RSS `< 60 MiB`（`424 MiB` 余裕充足）；总 DDR 带宽实测安全低于 **`1.65 GB/s`** 且连续 5 分钟 **`tft_underrun_count == 0`**；全套 Stage 1–4 独立 `module_test` 回归通过。

---

## 5. `Phase 2 / Month 2 Out-of-Scope`（明确排除出近期 1 个月交付）

以下来自 `docs/target/x2000评估验证，仿真跑全负载场景.md` 的集成级与量产级需求**明确不纳入本次 4 阶段（`TASK-00..TASK-12`）拆分**，待 Month 1 全部独立 Demo 验收通过后进入 Phase 2 立项：

1. **统一多进程应用整合**：构建完整 `/app/program/minilite` 业务守护进程与各模块状态机联动（替代 `module_test` 独立 CLI）。
2. **5 秒共享内存 GOP 环形缓冲与双流录制**：实现编码通道 1（`1440x1080@25fps` 或适配分辨率）5s GOP Ring Buffer、全天候连续 `fMP4` 录制与每 30s 触发一次“前 5s 缓存 + 后 10s”事件剪辑保存。
3. **动态“干净 Layer 1 vs 含 UI 合成”双态切换与三路并发编码扇出**：在 `SRDMA_DISPLAY` 仅输出单路合成帧与 `Helix` 300 MHz（`62.2 MPix/s`）上限之间，落地 Ch1（带 UI H.264）+ Ch2（无 UI H.264）+ Ch3（`0.5/1fps` MJPEG）+ UVC + RTSP 并发调度策略（含 **DPU 直通显示 + 双核 CPU-MSA 旁路缩放/合成方案** 或 `375 MHz AHB0` 方案决策）。
4. **`xop` / `live555` RTSP 服务器集成**：交叉编译引入 RTSP/RTP 推流服务端对接 `AIC8800D80` 无线点播。
5. **72 小时高低温老化与掉电烤机**：高低温箱（`-20°C ~ +70°C`）冷热启动、72h 满载长跑与异常掉电恢复测试（依赖外接热电偶 + `BQ25798`/`ICM-20948`/`SY049` 联合测温）。
