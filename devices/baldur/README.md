# UniXNU-baldur

**Lenovo Legion Tab Y700 Gen 5** · TB323FU · `baldur` · macOS 27.3

[简体中文](#简体中文) · [English](#english) · [项目首页](https://github.com/PiPiGaui/UniXNU-baldur) · [温控面板](#hephaestus-thermal) · [PD 旁路](#pd-快充自动旁路) · [构建](#配置与构建) · [开发清单](TODO.md) · [实测记录](records/) · [硬件档案](porting.toml)

## 简体中文

UniXNU-baldur 是联想拯救者 Y700 五代的 macOS 实验性移植项目，由 [PiPiGaui](https://github.com/PiPiGaui) 基于 [UniXNU](https://github.com/UniXNU/UniXNU) 开发和维护。设备树、内核配置和驱动使用板名 `baldur`。

当前版本支持横屏桌面、原生多点触控与 USB-C 外接显示。默认启动项支持显示器热插拔，长边接口输出 DisplayPort 信号时，短边接口可同时连接 USB 键盘和鼠标。

> [!IMPORTANT]
> 目前是开发版。下文实测来自一台 **16 GB + 512 GB 的 TB323FU**。这台机器使用单系统布局，macOS 占用 Android 的 `userdata` 分区，写入会清除原有用户数据。仓库只提供源码和构建配置，不分发系统镜像、密钥或厂商固件。

### 硬件与系统配置

| 部件 | 规格与运行配置 |
| --- | --- |
| 平台 | Snapdragon 8 Elite Gen 5 · SM8850P · 6 个 Oryon 核心 + 2 个 Prime 核心 |
| 图形与显示 | Adreno 840 · DPU 13 · 双路 DSI · 横屏 3040 × 1904（默认真固定 165 Hz，系统设置支持 `165 / 144 / 120 / 90 / 60 Hz`） |
| 内存与存储 | 16 GB RAM，系统可见约 13 GiB · 512 GB UFS，实测 APFS Data 卷 430 GiB |
| 系统 | macOS 27.3 `26C5035r` · XNU `12377.121.6` · 16 KiB 逻辑页 / 4 KiB 硬件页（`VM16K`） |
| 无线与输入 | WCN7860 · 联咏 NT36536 多点触控 · 双 USB-C |

### 主要适配进展

**最近一次真机验证**　[R169 / R169b](records/2026-12-27-r169.md) 已通过全部 6 套主机 ASan/UBSan 校验并经在线双回读 `boot_b` 部署至 Y700（运行 `kern.uuid` `B050B589-7820-39D2-A507-DB28C03D7B17`，`boot-r169b.img` SHA `806aa670`，`UNXNFAT1` 余量 `316,658 B`，`BaldurNativeMetal.bundle` SHA `ee2883fc`，VM16K）：① **Minecraft 1.21.4 光标漂移/冻结/闪烁全链路根治**：NativeMetal V2 合入 `baldur-r169-gl-a840.patch`（A840 GMEM `CCU_INVALIDATE_DEPTH` 后 `CP_WAIT_FOR_IDLE`、GL 队列限深=2、`NMV2GLDrawable` SharedEvent 等 GPU fence、CA 165 Hz 放行），内核合入光标独立 PFN fence + 异步 DPU 队列 + 单寄存器 `OUT_XY` 快路径（`fast=14/21`）、GPU 软件双优先级准入（`hw.baldur_gpu_pace=1`，`max_depth=2, max_ahead=0..1`）与 USB `500 µs/1 ms` 锁相 + IRQ 唤醒；实测 `baldur-rotate` 耗时从 R168b **`13.87/29.24 ms`** 骤降至 **`1.10–1.84 ms`（`p95 1.14–1.89 ms`, `head16=0`, `head48=0`, 11,040 帧 0 失败）**；② **自动 MEMLAT 5333 MHz + Metal 带宽破纪录**：`hw.baldur_memlat_auto=1` 重载自动升频 `DDR 5333 / LLCC 1350 MHz`（空闲回落），512 MiB Metal 显存拷贝带宽由 R163 `63.06 GB/s` 飙升至 **`71.68 GB/s`（`+13.7%`）**、FP16 峰值 **`3,649.02 GFLOP/s`**，`panel-window` 165 Hz 稳锁 **`165.01 Hz`（`p50=6.00 ms, max=7.49 ms, 1% low=140.22 FPS, late=0`）**；③ **AC `DEFAULT` QoS 走大核 + 115–120 °C 阶梯温控 + 音频/蓝牙/Wi-Fi 加固**：`0022-baldur-edge-default-prime.patch` 使普通用户进程 Prime 4.608 GHz 驻留从 **`0% → 81.2%`**，`hw.baldur_gpu_tj_step=1` 持续 1200 MHz 至 114.9 °C，扬声器 `baldur-audio-curve=1` 回收 `+2.25 dB` 并消除 `100 ms` 唤醒延迟，蓝牙 `tb-bt-mask=2` 保护配对事件，自研手动召唤虚拟键盘 `BaldurTouchKeyboard.app` 稳定运行。

- **Minecraft 光标/冻结/闪烁根治、自动 MEMLAT `71.68 GB/s`、AC `DEFAULT` 走大核与音频/蓝牙/Wi-Fi 加固（真机全验）**　[R169 / R169b](records/2026-12-27-r169.md)（R169b UUID `B050B589`, `806aa670`）：合入 `baldur-r169-gl-a840.patch`、光标独立 PFN fence + 异步 DPU 单寄存器 `OUT_XY` 快路径、`hw.baldur_gpu_pace=1`、USB `usb-ir-mode=2` 500 µs/1 ms 锁相、自动 `hw.baldur_memlat_auto=1`（`DDR 5333 / LLCC 1350 MHz`）、`0022-baldur-edge-default-prime.patch`（Prime 驻留 `0% → 81.2%`）、`hw.baldur_gpu_tj_step=1`（115–120 °C 阶梯）、扬声器 `+2.25 dB` & 零 100 ms 延迟、`tb-bt-mask=2` 与 `wifi-rxtap`；实测 Minecraft 下 `baldur-rotate` 降 **7.5×–12.7×**（`13.87 → 1.10–1.84 ms`、`max_ahead=0..1`、`head48=0`），Metal 带宽 **`71.68 GB/s`（`+13.7%`）**、FP16 **`3,649.02 GFLOP/s`**、`panel-window` **`165.01 Hz`**。
- **OpenGL 桌面桥接、手动召唤虚拟键盘与 `Cinebench 2026` 基准（真机已验）**　[R168b](records/2026-12-27-r168b.md)（UUID `77AF2A67`, `1ba19edb`）：打通 OpenGL Surface Broker 与大页回退解除 Minecraft 1.21.4 白屏，上线纯手动召唤 `BaldurTouchKeyboard.app`，实测 `Cinebench 2026` 多核 **`1,997.72`** 与 `Geekbench 6.4.0` 16/16 CPU + 11/11 Metal 全项跑通，定位的 5 项 Minecraft 根因已于 R169 全部根治。
- **Qualcomm SCMI MEMLAT 调频、Safari HEVC `dcap` 修复、VP9 8/10-bit 硬解与 Prime PSCI C4（真机全验）**　[R167](records/2026-12-26-r167.md)（UUID `7BE13F4C`, `ad92f7e9`）：CPUCP SCMI MEMLAT 11/11 监视器首启全通（`DDR 5333 MHz / LLCC 1350 MHz`），64 MB 内存延迟由 `395.12 ns` 降至 **`202.52 ns`（`−48.7%`）**；实现 `dcap/,dca` v6 能力 RPC 令 `AVURLAsset` 全线放行 `hvc1.*`，Iris VPU 4.0 跑通 H.264 / HEVC 8&10-bit / **VP9 8-bit（`314 FPS`）/ VP9 10-bit P010** **`300/300` 帧 0 错**（AV1 `0x4000003` 转 R168）；`0021-baldur-c4.patch` 实机 4,000+ 次 Prime C4 浅休眠零错误；`TouchBurst` 抬手留峰（`330–335 Hz`）；全屏 Weather A/B 实证 `MEMLAT floor=1 + SCHEDULED_PRESENT=1` 降 GPU 占用 `86.4% → 70.3%`。
- **NT36536 硬件边沿锁存高刷触控与 Iris VPU 4.0 / `vt_paravirt` 开机自启（真机全验）**　[R166](records/2026-12-26-r166.md)（UUID `63AFD267`, `732f290a`）：TLMM GPIO 158 硬件上升沿锁存（`0x00000742→0x00000756`, `INTR_ENABLE=0`）+ `91–100 µs` SPI DMA + `250 µs` 活跃唤醒 + `BatchInterval=0` 根治 165 Hz 单指拖窗掉帧（捕获 `3,493` 次脉冲其中 `91.2%` 原被电平轮询漏掉，交付 `3,178` 帧有效新坐标、0 错误，用户确认丝滑）；Iris VPU 4.0 + `kern.vt_paravirt=2` 开机自启 + Apps-SMMU 共享归属与并发 `EBUSY` 互斥锁实测 4 会话 `240/240` 帧 0 错误；新增 `hw.baldur_drag` 分段遥测与 `BALDUR_ROTATE_TRACE=stages`，解锁后 `panel-rate 164.96–165.05 FPS`。
- **内屏原厂真固定 165 Hz、系统设置 5 档原生切换与 `0xAF000000` 黑匣子存活（真机全验）**　[R165](records/2026-12-26-r165.md)（UUID `11800CA6`, `2de7771a`）：DPU 13 + 双 DSI 实现原厂 `dfps_custom` 6 档时序与 500 ms 看门狗，开机直开固定 `165 Hz`（ProMotion 默认关，`baldur-promotion=1` 可选）；macOS 系统设置曝光 `165 / 144 / 120 / 90 / 60 Hz`（256 B DisplayID 2.0 Type VII EDID，`CGDisplaySetDisplayMode` 5/5 `err=0` 无黑屏热切）；动态 `hw_pace=1` + GPU 交互底频实现 `panel-rate` 满帧 **`165.01 FPS`**（`600/600` 帧 `< 7 ms`，`rotate max 1.15 ms`）与息屏唤醒 165 Hz 零回滚；实证 `0xAF000000` 热重启黑匣子存活。
- **Adreno 840 18 MiB GMEM 全系统启用与 Iris VPU 4.0 `VideoToolbox` 零拷贝硬解（240/240 帧，真机全验）**　[R164](records/2026-12-26-r164.md)（UUID `30ADEF77`, `5b61a14e`）：全系统上线 18 MiB GMEM（`rt-panel 1.47×/1.52×`、`4K 1.54×/1.59×`、`textures12-100 1.94×`，`BALDUR_A840_DISABLE_GMEM` 回退）；打通 macOS 27.3 `kern.vt_paravirt=2` 至 Iris VPU 4.0 HFI Gen2 硬件解码，修复 HEVC `PERSIST`/`H265D_MAX_SLICE`/`codecAlign`，实测 H.264 + HEVC 8-bit + HEVC 10-bit P010 连续 4 会话 **`240/240` 帧 0 错误**；补齐 Wi-Fi RX BPF 并迁移黑匣子至 `0xAF000000`。
- **120 °C 安全温控墙、独立 GPUSS 测温、IPv4 网关 ARP 不断流与电源模式桥接（真机全验）**　[R163](records/2026-12-26-r163.md)（UUID `677C55F4`, `b340bf6d`）：开放 `55..120 °C` 温控墙与新版 `Hephaestus Thermal.app`，默认开启 `hw.baldur_gpuss_mode=2` 彻底根治 CPU 尖峰误杀 GPU；`CoreMark 8T` 创 **`222,779.17`（`+19.4%`）** 新高，3 轮热压零重启；修复小米路由器 ARP 断流/双 BPF/`en0 Ipkts`/USB 2.5 s 切口风暴；打通 `kern.unixnu_power_mode` 与 `baldur-rotate` `pri=48`，`qos8=initiated` 达 **`5,012.5 / 5,026.7`**。
- **DPU 13 硬件光标（`CursorPlane=1`）零闪烁上线、Edge `qos8=initiated` 反超与物理拔线电池调度验收（真机全验）**　[R162](records/2026-12-26-r162.md)（UUID `19B0FC3E`, `14a65167`）：发布 `CursorPlane=1`、显式 `dc cvac` PoC 清理、64 跳 `TAILQ_REMOVE` / 64 槽无锁 CAS、`tbPlaneBgOnly` 空操作与 `(0,0)` 自检槽隔离，实机跑通 Layer 1 硬件光标（`presents=592 / latches=592`，跨中缝双 DMA0+DMA1，`l0-partial-rej=0`）；`qos8=initiated` 提至 `5,002.0 / 4,906.6`；实机物理拔线零假冷却秒切离电并稳守 `120 Hz`。
- **电源感知双档调度（插电/PD 旁路 2+6 激进 vs 离电大核保交互 + 小核封顶/保帧率解锁，真机全验）**　[R161](records/2026-12-26-r161.md)（UUID `4FA132DD`, `f61da6da`）：新增 `BaldurBattery` 电源/旁路导出、动态 Edge 矩阵与 `P→E` `dst_load==0` 保护守卫（`sched_edge_config_verify()` 实机通过）、小核 `65%` 封顶与 FPS-first 自动解锁。插电/旁路与离电双档 `interactive`/`initiated` 均 **`300/300` 稳驻 Prime 大核**，离电纯后台封顶 `2362 MHz`、重载自动解锁 `3629/4608 MHz`、`panel-rate 120.00 Hz` 零掉帧。
- **Iris VPU 4.0 逐比特精确硬解、DPU 13 四层硬翻页、前摄 `GC08A8` 读回与 NativeMetal V2 默认桌面（真机全验）**　[R160](records/2026-12-26-r160.md) 通过全部 8 套主机消毒器门控并在线双回读部署至 Y700（内层 UUID `2E91570A-B77E-3090-8000-EC4614727D81`）：达成 **Iris VPU 4.0 冷/热双会话逐比特精确 H.264 硬件解码**（`READY+DEC_EXACT`, `crc=1`, 0 故障）；通过 **DPU 13 10 帧 4 层透明硬翻页自检**并彻底消除 R160b 光标闪烁/冻结（`119.96–120.07 Hz`, 200 步光标扫屏零异常）；隔离三轨 **6/6 读回前摄 `GC08A8`（`0x08a8`）**；**NativeMetal V2 + 自适应 GPU IRQ（`mode=2`）** 成为默认桌面，4K 合成器达 **`592.55–599.92 gpu_fps`**（**3.25–3.29×**）、峰值 **`1,705.20 FP32 / 1,690.83 FP16 GFLOPS / 63.06 GB/s`**；默认 **8 核全速调度（`< 95 °C`）** 达 **`4,492.5–4,992.3 Msteps/s`**，消除单核瓶颈；音频、蓝牙 BLE 扫描、Wi-Fi、FairPlay、显示休眠唤醒全通。
- **Apple ID/FairPlay 身份修复、NativeMetal V2 UBWC 6.0 加速与蓝牙协议加固（真机已验）**　[R159](records/2026-12-26-r159.md)（R159a `33ED66D2` / R159b `8DAB0A95`）新增 `BaldurFairPlayIdentity` 与 `PE_builtin_boot_args` 并获用户实机完成 **Apple ID 登录**（`vmm_hide_hits=1459, fairplay_0x89c_uses=2, aks_refkey=1`），合入 A840 私有 UBWC 6.0 / 直通 `IOSurface` 批量清理、DSC v1.2/FEC 解析与蓝牙协议主机测试 `check-baldur-bt.py`，并完成 PG27UCDM 4K120 零拷贝验证（`flush=453 µs / copy=126 µs / over=0`）与前摄/VPU 4.0 Phase-1 根因定位。
- **Iris VPU 4.0 首次点亮、外屏零拷贝无闪根治、息屏温复位修复与 DP 直切/镜像（真机全验）**　[R158](records/2026-12-25-r158.md) 通过 8 套主机消毒器与门控并在线双回读部署至 Y700（内层 UUID `F5F75B8B-EDBE-3415-A6FC-D6029C517CCE`）：原地只读 `super/vendor_a` 点亮 **Iris VPU 4.0**（`128 ms` `HFI READY`、`cb=76` 与外屏 `cb=75` 共存）；**外屏 4K120 零拷贝 `mode=2`** 获用户确认彻底无闪烁（`1,492` 翻页 `copy=76 µs`、`dc cvac 290 µs`、0 故障 0 欠载）；息屏 3 轮 `check151 bench` 零重启与 5 轮休眠唤醒全通（唤醒 `1290.34 GFLOPS / 52.01 GB/s / 745.20 4K fps`）；`4K120 ↔ 4K60` 直切、系统镜像、双麦停启与摄像头只读普查全通。
- **WCD9395 双模拟麦克风全双工录音与 ADSP/Wi-Fi 串行化（真机已验）**　[R157](records/2026-12-25-r157.md) 通过 7 套主机验证并在线双回读部署至 Y700（内层 UUID `397EB112-4637-3A4B-8AB2-404103804B9C`）：首启一次打通 `AMIC1+AMIC4` 双模拟麦（`48,000.0 Hz`、1 kHz 声学回采 `+70.50 dB`、用户确认可用）与 ADSP/Wi-Fi/蓝牙零抢跑冷启（`896 ms`、`acf=74/74`）；外屏 `mode=2` 累计 `5,044` 次零拷贝翻页 `0` 故障 `0` 欠载，但仍存偶发闪帧，保持无闪烁 `mode=1` 转入 R158。
- **16 KiB 逻辑页（`VM16K`）主线、`AW88461` 校准与零拷贝延后回收（真机已验）**　[R156](records/2026-12-25-r156.md) 通过 7 套主机验证并在线双回读部署至 Y700（内层 UUID `E7F167E1-4641-303B-A182-55002CF953C7`）：落地 `hw.pagesize=16384` 与 13 GiB 内存采纳、CoreMark 8T **`186,599.80`（`+11.4%`）** / 1T **`31,809.15`** 新高、`AW88461` `acf=74/74` 根治音量抽吸，以及外屏 4K120 零拷贝 `latch_us −75%`（`mode=2` 残余极短暂下半屏闪烁与第 1 启偶发 ADSP/WCN 抢跑转入 R157 根治）。
- **DPU 13 `SID 0x0800` 运行时接管与 4K120 硬件零拷贝（真机已验）**　[R155](records/2026-12-25-r155.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `5C77A22E-7057-37A4-9CF3-67371798175E`）：实证运行时 `CB76←CB2` 接管/回滚零故障、`CoreMark 1T 31,796.50` 新高、`5,160` 次 4K120 零拷贝直扫（`copyUs −78.4%`、`120.04 Hz`、`dp_under=0`），并定位 `mode=2` 提前 `relbuf` 闪烁与 `AW88461` `acf=0/0` 音量波动转入 R156 随 16 KiB 逻辑页一并修复。
- **39-bit GPU VA、95 °C 全速温控与 R150 NativeMetal V2 桌面实测（真机已验）**　[R154](records/2026-12-25-r154.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `4DF4E5AF-9E8B-37E2-B949-5B9162A42ED2`）：实证 39-bit GPU VA 单进程 `2.0–3.0 GiB` 零错字零泄漏、`95 °C` 全速温控（`hw.baldur_thermal_limit_c` 运行时 `95→70→95` 可调）、DPU 13 `SID 0x0800` 实时普查与 R150 `full150` NativeMetal V2 桌面（`1507.51 FP32 GFLOPS / 51.68 GB/s`、PG27UCDM 4K120 `120.00 Hz` 零欠载、B 站 `WindowServer 17.3% / WebKit.GPU 2.2%` 零报错）。
- **GPU 按页显存回退、ADSP 错峰与联合调度默认化（真机已验）**　[R153](records/2026-12-25-r153.md) 通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700（内层 UUID `E88F7142-A388-3FD8-9FCC-B8802237E2B9`）：实证 `1.7–1.91 GiB` GPU 显存无错字零泄漏、`check151 bench` `1256.49 FP32 GFLOPS / 49.17 GB/s`、ADSP `wq=0` 与 `vol=86% / att=109`、外屏 4K120 `latch_us` −358 至 −831 µs 及重型网页恢复正常显示；同时定位兼容桌面 `WindowServer` 占 `85–94%` CPU 与默认 `70 °C` 温控墙将 GPU 压在 `1000 MHz`，转入 R154 推进 DPU13 硬件翻页与 NativeMetal 桌面验证。
- **DP AUX / 音频修复与双屏 4K120 实测（真机已验）**　[R152](records/2026-12-25-r152.md) 修复 SM8850P `DP_AUX_TRANS_CTRL` `GO` 位不自清零导致的 300–550 ms/次卡顿与音频音量双重衰减（`40% → 88%`），明确 TB323FU 3 属性 AVB2 签名约束；实机完成 8 轮双屏 4K120 ABBA/BAAB（TSENS5 ch11 DDR 传感 `65.8–67.7 °C`）、蓝牙首会话、Wi-Fi 0 丢包与 DPU13 Phase-0 寄存器普查，并捕获 `1024 MiB` GPU 显存池耗尽瓶颈。
- **内核稳定性与全外设上机（真机已验）**　[R151](records/2026-12-25-r151.md) 在 Y700 实机验证 `BaldurBootResetReason` 发布、蓝牙第 1 会话零超时、ADSP AudioReach + 双 AW882xx 外放音乐出声、TSENS5 DDR 传感与触控/手写笔 `displayUUID` 配对；暴露的 DP AUX 与音量问题已由 R152 修正。
- **原生图形独立实测（真机独立进程已验，未替换桌面）**　[R150](records/2026-12-25-r150.md) 在 Y700 完成 60 进程 ABBA+BAAB 与 `rotate-ab` 实测（全部 0 像素失配、`7,471` 次提交 `issued==retired`）：`shared-rw` **−19.62%**、`layers` **−2.29%**、`rt-private` **−1.50%**（`workerToSchedule −38.1%`）、`nocopy-rw` 退休后直通 IOSurface `dc civac 30 MiB (60/60)`，`textures12`（+1.11%）与 `buffers`（+3.44%）轻微回退如实保留。
- **双屏高负载**　[R148](records/2026-12-25-r148.md) 两屏均以每秒 120 次为目标移窗。串行与分担缓存维护及复制分别为每秒 85.21 和 85.09 次外屏确认，保留串行。
- **换帧前的负载**　[R147](records/2026-12-25-r147.md) 在 R145 上完成 12 轮独立测量。双屏高负载下，GPU 请求在上限内和超过上限时都出现了长间隔。
- **分段数据校验**　[R146](records/2026-12-25-r146.md) 已核对 R145 真机 30 个完整批次的 3,598 个有效间隔。
- **等待下一帧的时间**　[R145](records/2026-12-25-r145.md) 两屏分别以每秒 60 和 120 次的目标移窗时，系统完成回调平均占 0.020 毫秒，返回后至下一帧校验通过平均 5.53 毫秒。
- **外屏计时校对**　[R144](records/2026-12-25-r144.md) 用 14 个硬件确认时间点校对复制和释放日志。初始画面也占一次确认，不能按同一编号直接配对。
- **拖窗掉帧定位**　[R143](records/2026-12-25-r143.md) 在 4K120 八轮测试中，77 个至少跨 2.5 个刷新周期的确认间隔，只有 2 个与记录到的慢移窗通知重合。
- **外屏换帧间隔**　[R142](records/2026-12-25-r142.md) 在 4K120 两窗同时移动测试中，约 36.7% 的相邻确认间隔达到 12.5 毫秒，掉帧仍待解决。
- **窗口移动计时**　[R141](records/2026-12-25-r141.md) 在 R140 上配对了 227 次移动通知的经过时间与线程 CPU 时间，尚未复现启动时的长帧。
- **外屏复制协作**　[R140](records/2026-12-25-r140.md) 双屏同时移窗时，外屏从每秒 85.34 次锁存变为 86.96 次。反序测试差异很小，保留串行默认值。
- **纹理回收测试**　[R139](records/2026-12-25-r139.md) 构建机按 A840 和 A740 的实际布局分别校验回收与恢复，36 组通过。未修改平板驱动。
- **外屏复查期限**　[R138](records/2026-12-25-r138.md) 提前到来的锁存和同步通知不再推迟同一帧的 GPU 复查。实测缩短复查间隔没有稳定收益，保留默认值。
- **直接缓冲视图**　[R137](records/2026-12-25-r137.md) 独立原生测试下，共享视图的编码和总耗时在 12 对中均缩短，6,048 帧像素检查通过。尚未用于系统合成。
- **原生纹理对照**　[R136](records/2026-12-25-r136.md) 两种原生插件独立测试 6,048 帧，像素一致。共享视图编码有改善，普通纹理出现回退，保留实验开关。
- **双屏实时采样**　[R135](records/2026-12-25-r135.md) 在 R133 兼容会话连续记录 145 秒。网页测试窗单独运动时外屏每秒锁存 112.08 次，双屏同时运动时为 91.18 次。
- **长边通道恢复**　[R134](records/2026-12-25-r134.md) 记录 R133 重启后长边与电池的恢复过程。新内核仅在打开通道且未读队列停滞时补发通知。已随 R138 上机，这次正常打开，未触发重试。两次非预期重启仍在排查。
- **双屏送帧**　[R133](records/2026-12-25-r133.md) 复验 4K120，内屏窗口叠放影响外屏合成。另一次重启后通信通道未就绪，正在排查。
- **网页窗口并发**　[R132](records/2026-12-25-r132.md) 同尺寸 WebKit 窗口在内屏并发移窗时，外屏每秒锁存从约 111 次降至 98 次。
- **外屏拖动**　[R131](records/2026-12-25-r131.md) 在 4K120 下实测 Safari 拖窗平均每秒锁存约 81 次，无欠载，仍有明显卡顿。
- **真机验证**　[R130](records/2026-12-25-r130.md) 独立进程的共享视图单帧中位耗时从 7.19 降至 4.51 毫秒。内屏两路扫描约 120 Hz，八轮快速移窗时整屏换址每秒约 102 至 115 次。
- **主机测试校准**　[R129](records/2026-12-25-r129.md) R121 的新版对照从创建时就选择 A840。两种负载的 16 帧指令均一致。
- **分层测试**　[R128](records/2026-12-25-r128.md) 结束采样后单独核对每层未完成的命令，等待时间不计入帧率。独立工具已签名，待真机复测。
- **内屏中断**　[R127](records/2026-12-25-r127.md) 新周期不沿用旧时间戳，避免把休眠或未监听的间隔计作一帧。仅完成编译和模拟回放。
- **联合候选**　[R126](records/2026-12-25-r126.md) R125 内核和 R121 插件已完成签名与六版对照。部署结果见 R130。
- **外屏重接**　[R125](records/2026-12-25-r125.md) 区分同一连接换档与重新接屏，阻止旧帧转入新连接。内核已编译，尚未部署。
- **外屏清队**　[R124](records/2026-12-25-r124.md) 系统取消待处理帧时同步清理本地状态。128 组同址复用回放通过，待真机验证。
- **联合候选**　[R123](records/2026-12-25-r123.md) R122 内核和 R121 原生插件已合包。五版共 1,280 块比对通过，尚未部署。
- **双簇频率**　[R122](records/2026-12-25-r122.md) 修正提前唤醒时的计时，按簇对照固件读回和上次请求。模拟调频决策保持一致，未部署。
- **共享纹理视图**　[R121](records/2026-12-25-r121.md) 构建机模拟 A840 的共享视图编码用时缩短，8 帧 GPU 命令一致。独立纹理约持平，Y700 尚未实测。
- **分级复制**　[R120](records/2026-12-25-r120.md) 修正压缩纹理复制第 0 级时同时覆盖后续级别的问题。命令和读回分开验证，尚未部署。
- **零拷贝纹理**　[R119](records/2026-12-25-r119.md) 修复直接导入的可写纹理在用途未指定时丢失局部写入。构建机回归通过，待真机验证。
- **内屏唤醒**　[R118](records/2026-12-25-r118.md) 修正扫描等待在唤醒后仍保持停用的问题。内核已编译，尚未部署。
- **纹理复制**　[R117](records/2026-12-25-r117.md) 新增 BC7 上传、局部复制与下载校验。构建机整块测试通过，A840 非对齐数据待实测。
- **本地候选**　[R116](records/2026-12-25-r116.md) 采用 R114 内核，保留 R109 的原生插件、启动菜单与回退入口。四版逐块核验通过，尚未部署。

- **桌面**　[原生 Metal 试验](records/2026-12-24-r60.md)中，WindowServer 和横屏旋转进程都加载了 Adreno 840 的 NativeMetal 插件。日常启动保留旧驱动，便于复测和回退。[R64](records/2026-12-24-r64.md) 修复了 Safari 测试页上的横条。
- **外屏**　进入桌面后接上 USB-C 显示器，在「系统设置 → 显示器」中调整排列、缩放和刷新率。驱动按 EDID 和当前链路选择可用档位。[4K 120 Hz](records/2026-12-24-r54.md) 下可用 1920 × 1080 点的 2× HiDPI，实际输出仍为 3840 × 2160。
- **调度**　[R65b](records/2026-12-24-r65.md) 启用 XNU Edge，交互任务优先调度至两颗 Prime 核心，繁忙时可转至六核簇。高优先级单线程整数测试的吞吐量较 R64 提高约 20%，[R66b 八线程 CoreMark 中位数](records/2026-12-24-r66.md)仍低于 R64。
- **供电**　[R68b](records/2026-12-24-r68.md) 加入 PD 快充自动旁路。用 Hephaestus Thermal 1.2 开启后，原装 PPS 充电器实测电池充入电流降到约 0.1 A。拔插和接电重启均能自动恢复。关闭该选项可恢复原充电策略。

<details>
<summary>R69 至 R115 的测试结果和已知限制</summary>

- **原生图形诊断**　[R115](records/2026-12-25-r115.md) 可单独检查设备发现和名称读取，启动日志可分开保存。已在构建机验证，待平板复测。
- **通用外屏时序**　[R114](records/2026-12-25-r114.md) 保留原先可用的方案，按通道能力重算传输单元。历史显示器样本的档数未变。内核已编译，未部署。
- **外屏恢复**　[R113](records/2026-12-25-r113.md) 系统切换超时后仅恢复一次原档，撤销过期请求。24 个场景回放通过，待实机验证。
- **外屏切换**　[R112](records/2026-12-25-r112.md) 按实际行周期计算高刷双路桌面的重试窗口。内核和模拟回放通过，待实机重复直切。
- **外屏选档**　[R111](records/2026-12-25-r111.md) 保留实际接通的时序，首档需要四通道时重新初始化。内核已编译，待实测。
- **远程测试**　[R110](records/2026-12-25-r110.md) 支持检查亮屏与登录状态，按需临时保持唤醒。平板待测。
- **本地候选**　[R109](records/2026-12-25-r109.md) 组合 R105 内核与 R108 原生插件。已完成签名和载荷对照，尚未在平板上启动。

- **函数缓存**　[R108](records/2026-12-25-r108.md) 修复着色器副本丢失编译信息。两种编译配置的缓存测试通过。
- **私有纹理布局**　[R107](records/2026-12-25-r107.md) 分开验证私有渲染目标与共享读回，保留原系统配置。
- **旋转进程退出**　[R106](records/2026-12-25-r106.md) 增加资源释放和提前退出诊断。构建机回放通过，平板待测。
- **内屏双路扫描**　[R105](records/2026-12-25-r105.md) 可短时核对两侧地址。未切换主层缓冲，待实测。
- **稀疏任务调频**　[R104](records/2026-12-25-r104.md) 增加按需复查开关。已编译，尚未实测功耗与帧间隔。
- **拖窗调频测量**　[R103](records/2026-12-25-r103.md) 复用运动区间首尾读数，分开统计两簇 CPU 读回与 GPU 请求。
- **连续裁剪**　[R102](records/2026-12-25-r102.md) 仅更新变化的裁剪框。已完成主机命令对照，尚未上机。
- **桌面提交测量**　[R101](records/2026-12-25-r101.md) 按完成序号关联捕获等待与已生成的命令。已编译，待上机。
- **绘制命令**　[R100](records/2026-12-25-r100.md) 合并重复的寄存器检查。连续裁剪的构建机测试耗时下降，未部署。
- **外屏重试**　[R99](records/2026-12-25-r99.md) 核对等待前后的图像来源。候选镜像已签名，尚未上机。
- **原生 GPU 命令生成**　[R98](records/2026-12-25-r98.md) 按需建立资源引用索引，构建机 240 组输出相同。平板尚未部署。
- **外屏缓存维护**　[R97](records/2026-12-25-r97.md) 已编译按物理段维护的可选路径，保留默认方式，实际锁存收益待测。
- **图形缓冲区导入**　[R96](records/2026-12-25-r96.md) 合并连续物理页查询，减少一次页数组分配和复制。内屏末页和碎片化内存已回放，尚未上机。
- **CPU 热点采样**　[R95](records/2026-12-25-r95.md) 修正热点通道漏读时提前解除限温的问题。两个簇的正常读数决策对照通过，内核尚未部署。
- **主线程与内屏排队**　[R94](records/2026-12-25-r94.md) 可选诊断能区分捕获等待、提交和合成收尾的重叠时间。仅通过离线验证。
- **内屏等待**　[R93](records/2026-12-25-r93.md) 日常双屏配置可独立测试中断等待。默认仍轮询，已通过主机回放，未部署。
- **窗口移动**　[R92](records/2026-12-25-r92.md) 重新分析 4,004 次内屏交换。系统设置在前台时，下次排队前的间隔显著延长。新增分配测量工具尚未部署。
- **着色器编译**　[R91](records/2026-12-25-r91.md) A840 减少满占用时无法获选的重试。循环与间接参数组编译加快，界面与旋转组没有稳定收益。未部署。
- **GPU 内存分配**　[R90](records/2026-12-25-r90.md) 常驻池大块清零与其他队列可并行。并发分配与异常回收回放通过，尚未部署。
- **光标分层**　[R89](records/2026-12-25-r89.md) 修正光标探测后部分副层请求误触主屏状态的问题。离线回放通过，未部署。
- **着色器编译**　[R88](records/2026-12-25-r88.md) 减少 A840 的重复编译。228 组构建机输出一致，已编译，未部署。
- **启动长帧**　[R87](records/2026-12-25-r87.md) 可选记录旋转启动的六段耗时。旧真机记录回放与构建机像素验证通过，未部署。
- **内屏时序**　[R86](records/2026-12-25-r86.md) 修正内屏 120 Hz 对照档的像素时钟描述。构建机回放通过，默认调度和外屏保持原状。
- **内屏扫描**　[R85](records/2026-12-25-r85.md) 增加双路计数复核，性能工具分别报告扫描率和交换率。已编译并完成构建机回放，未部署。
- **旋转输出诊断**　[R84](records/2026-12-25-r84.md) 增加测试窗口位置与 Metal 启动阶段检测，已通过构建机验证。真机在原版测试预热期间失去远程响应，原因待查。
- **移窗计时**　[R83](records/2026-12-25-r83.md) 对齐了应用与内屏回调。35 个完整覆盖的长间隔各有 3 次完成回调，尚不能证明窗口位置同步更新。
- **桌面回归**　[R82](records/2026-12-25-r82.md) 在七个进程中确认加载 R81 原生插件。Core Image 和 Safari 本地页面回读通过。内屏共享时，系统设置前台仍有移窗长帧，Finder 也出现一次集中降速。
- **原生驱动诊断**　[R81](records/2026-12-25-r81.md) 在 A840 构建中关闭了会引发队列停顿的硬件分段采样。旧桌面经正常重启恢复，新插件已通过独立进程回归。
- **内屏交换**　[R80](records/2026-12-25-r80.md) 追踪 2,810 次交换。屏幕共享期间，完成至下一次提交平均间隔为设置 11.83 ms、Finder 4.46 ms。单独启用 GPU 硬件分段计时曾导致卡死，暂勿使用。
- **图形资源复用**　[R79](records/2026-12-25-r79.md) 在独立进程中将 12 纹理测试的单帧总耗时中位数降低 7.54%。两个较轻场景 P99 略升，该轮桌面使用 R77。
- **移窗长帧**　[R78](records/2026-12-25-r78.md) 对齐应用事件和旋转时间。屏幕共享时，两轮设置前台测试的 60 次长间隔内均有多次软件交还。窗口移动事件处理仍有延迟，实际显示帧数待测。
- **原生图形性能**　[R77](records/2026-12-25-r77.md) 已在 WindowServer 和旋转服务启用。对比 R69，两项离屏测试的总耗时中位数缩短 6.3% 和 11.4%。屏幕共享时，系统设置在前台仍会出现移窗长帧。R76 的一次意外重启原因待查。
- **GPU 完成中断**　[R75](records/2026-12-25-r75.md) 已在 Adreno 840 上验证中断唤醒和切回轮询。离屏旋转耗时下降，复杂桌面移窗仍有长帧。默认保留轮询。
- **桌面合成**　[R74](records/2026-12-25-r74.md) 用相同轨迹比较不同背景下的内屏移窗。原桌面平均每秒交换 102.86 次，遮住背景窗口后为 119.75 次。复杂桌面仍有掉帧。
- **内屏移窗**　[R72](records/2026-12-25-r72.md) 在 Adreno 840 原生 Metal 会话中按画面更新节奏调整旋转线程优先级。四轮各 36 秒，内屏平均交换率由 90.33 提高至 92.61 次/秒。HUD 新增旋转耗时均值和 P95。
- **内屏调度**　[R71](records/2026-12-24-r71.md) 在系统设置前台移窗时，单独提高旋转线程的调度优先级。R71b 由系统服务启动，四轮各 36 秒，内屏交换率均值从 93.39 提高到 96.54 次/秒。该轮保留原调度策略。
- **旋转与缓存**　[R70](records/2026-12-24-r70.md) 在独立进程中将离屏旋转耗时降低约 9.6%。前台移窗的交换速率尚未显示稳定提升。该轮保留 R69 系统插件。
- **命令编码**　[R69](records/2026-12-24-r69.md) 将 A840 的寄存器范围检查改为编译期生成的位图索引。270338 项对照结果一致。在设置窗口可见的移窗测试中，每帧后台命令提交阶段的耗时从约 3.8–4.0 ms 降至 1.7–1.9 ms。
</details>

### 高刷新率与窗口移动实测

下表记录外屏锁存或内屏缓冲交换的实测速率。显示器输入刷新率为链路参数，应用渲染帧率需单独测量。跨版本数据仅用于说明各项测试的表现。

| 测试场景 | 实机读数 | 计数方式 |
| --- | ---: | --- |
| [R60](records/2026-12-24-r60.md) · 4K120 扩展，仅外屏播放测试动画 | 119.99 / 119.92 次/秒 | 外屏锁存，两轮 |
| [R60](records/2026-12-24-r60.md) · 内外屏同时播放动画 | 108.10 / 108.36 次/秒 | 同上，仅计外屏 |
| [R61 记录](records/2026-12-24-r61.md) · R60 外屏快速移窗 | 69.40 次/秒 | 外屏锁存，首轮开启窗口阴影 |
| [R68b](records/2026-12-24-r68.md) · CPU 并发负载，隐藏「登录项」设置窗口 | 118.33 次/秒 | 内屏缓冲交换，小电流维持，GPU 独立温控试验 |
| [R68b](records/2026-12-24-r68.md) · 再次显示同一设置窗口 | 73.32 次/秒 | 同上，移窗调用 P95 达 10.30 ms |

[R69 同场景对照](records/2026-12-24-r69.md)采用相同的 CPU 代理温控策略，保持「系统设置 → 通用 → 登录项」可见。单独移窗时，内屏由 R68b 的 78.00 次交换/秒提高到 88.84–89.67 次/秒。并发运行两个 CPU 任务时，由 75.09 提高到 84.50–85.17 次/秒。开机初期仍有长帧，外屏性能尚未复测。

### 硬件支持

| 子系统 | 状态 | 已验证的范围与限制 |
| --- | --- | --- |
| 启动与存储 | 可用 | UFS 上的 APFS 系统可进入桌面。带屏冷启动曾发生 I/O 超时，建议进桌面后再接屏 |
| 内屏与背光 | 可用 | 横屏、GPU 旋转、系统亮度调节；默认真固定 `165 Hz` + 系统设置 `165 / 144 / 120 / 90 / 60 Hz` 在位热切（[R165](records/2026-12-26-r165.md)） |
| 触控 | 可用（高刷硬件锁存） | [R166](records/2026-12-26-r166.md) GPIO 158 硬件上升沿锁存 + `91–100 µs` SPI DMA + `BatchInterval=0` 根治 165 Hz 单指拖窗掉帧（`99.6%` 新坐标、0 错误，用户确认丝滑）；实测五指并发、滚动、缩放与三指手势 |
| USB 与 Wi-Fi | 可用 | 两个口分别通过键鼠换口测试，长边 DP 与短边键鼠可共存。Wi-Fi 已用于 SSH 和无线更新 |
| DisplayPort | 可用 | 已验证直连扩展（1440p120、4K60、4K120 2× HiDPI）、`4K120 ↔ 4K60` 无回退直切、macOS 系统镜像与零闪烁 4K120 零拷贝 `mode=2`；16B DSC v1.2/FEC 能力已解析，8-bpc DSC 输出待启 |
| DPU 分层 | 可用（硬件光标+4 层基座） | [R162](records/2026-12-26-r162.md) 正式发布 `CursorPlane=1` 跑通桌面真实 Layer 1 硬件光标（`presents=592/latches=592`、96.7% 独立快路径、跨中缝双 DMA0+DMA1、零闪烁零拒绝）；[R160](records/2026-12-26-r160.md) 通过 10 帧 4 层透明硬翻页自检；多应用自动拆层与外屏 4K120 共存待复验 |
| NativeMetal | 可用（默认 + 18 MiB GMEM） | [R164](records/2026-12-26-r164.md) 全系统上线 Adreno 840 片上 **18 MiB GMEM**（UBWC 6.0 / FastSync / 自适应 GPU 中断 `mode=2`，`rt-panel 1.47×/1.52×`、`4K 1.54×/1.59×`、`textures12-100 1.94×`），4K 合成器 `580–600 fps`、冷机峰值 `1705 FP32 GFLOPS / 63.1 GB/s`，保留 `m2v` 兼容回退 |
| CPU 与温控 | 可用 | **电源感知 6 小 + 2 大双档调度 + 120 °C 硅片安全温控墙 + 独立 GPUSS 测温**（[R161](records/2026-12-26-r161.md)–[R163](records/2026-12-26-r163.md)）：`55..120 °C` 运行时可调（默认 `110 °C`），`CoreMark 8T 222,779.17`、`qos8=initiated 5,012.5 / 5,026.7`，打通 `kern.unixnu_power_mode`；离电大核保交互 + 小核封顶 `65%` 且活跃帧自动解锁 `100%`（`120 Hz` `over16_7ms=0`） |
| 电池与 PD | 部分可用 | 可读电量、温度和电流。自动旁路默认关闭，原装 PPS 实测稳定约 0.1 A；电池物理隔离与其他充电器待验 |
| 蓝牙与音频 | 可用 | 蓝牙首会话零超时上线并稳定发现 BLE 设备（R164 按句柄独立记账，外设配对重连待测）；ADSP AudioReach + 双 `AW88461` 扬声器（`acf=74/74`）+ `WCD9395` 双模拟麦（`AMIC1+AMIC4`）全双工与空闲停启已实机验收 |
| 视频、相机与睡眠 | 可用（VPU 硬解已通） | **[R164](records/2026-12-26-r164.md) Iris VPU 4.0 macOS 27.3 `VideoToolbox` 零拷贝硬解全通（H.264 / HEVC 8-bit / HEVC 10-bit P010 240/240 帧 0 错误）**、前摄 `GC08A8` 隔离轨 6/6 读回（`0x08a8`）、连续显示休眠唤醒与 Apple ID 登录均已实机通过；浏览器长测/VP9/AV1、相机出图与整机深度睡眠待推 |

### 源码导航

| 模块 | 源码与文档 |
| --- | --- |
| 板级配置与固件 | [board.toml](board.toml) · [内核配置](configs/) · [固件清单](proprietary-files.txt) |
| CPU、内屏与外设 | [CPU](package/BaldurArmCpu/) · [DPU](package/BaldurDpuDisplay/) · [USB-C、DP 与电池](package/BaldurUsbDp/) |
| 原生图形与性能 | [NativeMetal 构建](scripts/build-baldur-native-metal.py) · [Metal 与移窗测试](scripts/baldur-metal-check.mm) · [温控面板](scripts/HephaestusThermal.mm) |
| 复测与提交 | [版本记录](records/) · [移植状态](porting.toml) · [开发清单](TODO.md) |

### 使用与诊断

默认桌面同时保留多点触控与外屏热插拔。启动后用长边接显示器，短边接扩展坞。若直连屏只报低刷新率，先核对当前链路速率和通道数，重新插拔后再看「系统设置 → 显示器」。HDMI 扩展坞已读到显示器信息并保留键鼠，视频出图需单独验证。

在 macOS 中核对热插拔代次和显示器状态。

```sh
ioreg -r -n IOResources -d 1 -l | grep -E 'BaldurDP(State|Generation|BaseEDID)|BaldurSoCCPPan'
```

`edid-valid` 表示已读到显示器信息。验证扩展桌面时，还要核对系统模式、显示器输入读数、桌面内容和硬件锁存计数。[R53 的模式筛选](records/2026-12-24-r53.md)和 [R54 的高刷实测](records/2026-12-24-r54.md)记录了这些步骤。

<details>
<summary>显示诊断和旧版启动参数</summary>

### 显示诊断

**R38 的 `dpu-overlay=3` 试验曾两次出现内屏黑屏，包含一次未接外设的启动。R39 将常用项调回 `dpu-overlay=2`，默认单层。** 模式 3 仅供排查。在显示服务注册前，驱动先试挂并撤下跨双路 DSI 的透明图层，确认硬件状态恢复后才公布双层能力。只有观测到真实的独立提交，才能确认系统使用了第二层。日志项保留单层。参考 [iDroid 的独立光标更新处理](https://github.com/tiann/iDroid/commit/67c0fa516d5b725977e644e70aba8aec89af78bb) 和 [Linux DPU13 的当前扫描地址定义](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp_v13.c#L57-L67)。

在 GPU 日志中，`source_offer/writer/tail` 记录首次观测到的旋转请求编号、最近的候选写入序号和当时的队尾。三处物理页采样只用于关联事件，不能证明两个缓冲区完全独立。频率字段是请求值。

</details>

### Hephaestus Thermal

R163 内核对齐 `kaanapali.dtsi` 提供独立的 CPU、GPU 第一档温度设置，范围 **`55–120 °C`**（严守 `< 125 °C` 临界墙）。未保存自定义策略时，内核默认 **`110 / 115 / 120 °C`** 三档（上限 `120 / 122 / 124 °C`），降温 3 °C 解除对应档位，并默认启用 **独立 GPUSS `TSENS5` 测温（`hw.baldur_gpuss_mode=2`）** 防止 CPU 尖峰误限 GPU。从面板 1.1 起，温度显示只读已有缓存，会标明温度来源。

在构建 Mac 上执行下列命令，将生成的应用拷贝到平板 `/Applications/Hephaestus Thermal.app`。需要带温控接口的内核，R35 及更早版本无法使用此控制面板。

```sh
sh scripts/build-hephaestus-thermal.sh "$PWD/out"
```

R38 已实测命令行保存 68/69 °C，重启后两值自动恢复，重置后回到 70/70 °C。实测时 GPU 策略参考 CPU 最高温。

在应用中调节两条滑杆并点「保存」。首次或再次保存时 macOS 会要求管理员授权。应用立即回读两项生效值，把启动参数写入 `/Library/LaunchDaemons/io.github.pipigaui.hephaestus.thermal.plist`。开机时只运行一次恢复命令。退出窗口不影响控制，移动或删除应用前请点「恢复默认」移除开机配置。命令行也可操作。

```sh
tool="/Applications/Hephaestus Thermal.app/Contents/MacOS/HephaestusThermal"
"$tool" status
sudo "$tool" set 68 70
sudo "$tool" reset
```

### PD 快充自动旁路

[R68b 原装充电器实测](records/2026-12-24-r68.md) 已验证 PD 供电时让电池维持小电流。Hephaestus Thermal 1.2 的「PD 快充自动旁路」开关需要管理员授权，单独保存，首次安装默认只监测。打开后接上 PD 快充，等待升压并正常起充。约半分钟后可在面板核对电池电流，重新插线可能更久。需要给电池正常充电时关闭开关。

原装 PPS 实测输入约 8.8 V，电池仍充入约 0.1 A。系统电池图标可能继续显示充电。面板中的电池正电流表示充入，负值表示放电。电流上限由固件回读，实际电流由电池计量。未确认电池物理断开。普通 5 V 输入不满足启用条件，已通过回放，仍待实测。开关与温控策略独立，恢复温控默认值不会关闭自动旁路。

```sh
tool="/Applications/Hephaestus Thermal.app/Contents/MacOS/HephaestusThermal"
sudo "$tool" pd-on    # 启用并保存
# sudo "$tool" pd-off  # 关闭并恢复原上限
```

开启和关闭命令二选一。开机任务位于 `/Library/LaunchDaemons/io.github.pipigaui.hephaestus.pd.plist`，只在开机时运行一次。卸载前关闭开关并等面板确认退出。

## 配置与构建

本仓库使用 UniXNU Format 2。同一份 [board.toml](board.toml) 保留两个系统配置，均基于 [XNU 12377.121.6](unixnu.lock)，CPU 页大小为 4 KiB。

| 系统 | 配置 | 内核配置 | 目标分区 |
| --- | --- | --- | --- |
| macOS 27.3，当前开发重点 | `macos-27.3-26C5035r` | [baldur_macos_defconfig](configs/baldur_macos_defconfig) | `userdata`，单系统布局 |
| iPadOS 27.0.1，仓库默认，未验证实机启动 | `ipados-27.0.1-24A446` | [baldur_ipados27_defconfig](configs/baldur_ipados27_defconfig) | `unixnu`，独立分区 |

**两种布局不能混用。** macOS 目标与 Android 用户数据分区重叠，写入会破坏原数据。分区范围只对应这台测试机的布局，操作前需核对 GPT 并保留完整备份。仓库不分发系统镜像、厂商固件、设备标识或密钥。

### 检查配置

将本仓库与 [UniXNU 框架](https://github.com/UniXNU/UniXNU) 并排检出，框架需包含子模块。以下命令从本仓库根目录运行，使用 Python 3.11 或更新版本。

```sh
python3 tools/ci_audit.py
python3 ../UniXNU/scripts/porting-record.py check --device .
python3 ../UniXNU/unixnu status --json --os macos-27.3-26C5035r -D .
bash scripts/package.sh --dry-run --os macos --gpu-backend m2v --unixnu ../UniXNU --uefi ../uefi-baldur
```

`--dry-run` 只预览命令。通用脚本对 macOS 27 和 iPadOS 27 显示默认标签 `16k`，本板的两个基础 defconfig 均关闭了 `CONFIG_XNU_ARM64_16K_PAGES`，请同时核对解析结果与最终内核配置。

### macOS 打包入口

**原生图形试验**　先阅读 [R55 的独立进程构建与读回测试](records/2026-12-24-r55.md)，再核对 [R56 双驱动菜单](records/2026-12-24-r56-r57.md) 和 [R65b 调度器参数](records/2026-12-24-r65.md)。[构建脚本](scripts/build-baldur-native-metal.py) 的 `--dual` 保留兼容插件并添加试验入口，`--edge` 需要匹配 R65 系列之后支持 Edge 的内核。启动后检查 WindowServer 和旋转进程实际加载的插件。

**兼容图形路径**　下方 `--gpu-backend m2v` 命令用于旧版 Metal 转译后端。

按 [构建指南](https://unixnu.com/zh/building) 准备工具链、匹配的系统输入和本地平台参数。将 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium/tree/08e225dcf92bf954fae48ac6eda3d2d572191d12) 及子模块放在 `../uefi-baldur`。GPU 固件清单见 [proprietary-files.txt](proprietary-files.txt)，触控和音频还需要[本地固件工具](scripts/inject-baldur-firmware.py)列出的输入。固件文件放在 `.cache/firmware/`。

```sh
python3 scripts/stage-baldur-a840-mesa.py --unixnu ../UniXNU
bash scripts/package.sh --os macos --gpu-backend m2v --unixnu ../UniXNU --uefi ../uefi-baldur
```

完整参数、Data 初始化和依赖安装见 [package 工作流](.github/workflows/package.yml)。以上是开发用构建入口，完整打包和真机复现仍需用同一提交重新验证。

### 板级限制

- 不同版本的固件文件、内存映射和分区布局需要单独核对。不能直接用 2.0.12.088 的哈希为 2.0.12.043 的固件文件做验证。
- TLMM 实测基址为 `0x0F100000`。访问厂商设备树中的 `0x0F000000` 可能导致复位。显示时钟开启前不要读取 MDSS `0x09800000`。
- 保留开源 [UEFI 覆盖层](firmware/)，避免引入会关闭屏幕扫描时钟的原厂 DXE。帧缓冲区采用 write-combine 映射。

## 版本档案

<details>
<summary>R38 至 R154 的实测索引与早期移植结果</summary>

以下保留各版当时的结论，启动项和限制以所测版本为准。

[R154 39-bit GPU VA 8× 扩容、95 °C 全速温控释放、DPU 13 SMMU 普查与 R150 NativeMetal V2 桌面实测](records/2026-12-25-r154.md)。已通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700，实证兼容与 R150 `full150` NativeMetal V2 双桌面、3.0 GiB 实时 VA39 压测、95 °C 全速释放与 PG27UCDM 4K120 `120.00 Hz` + B 站流畅播放。

[R153 GPU 非连续按页 BO 显存回退、ADSP 冷启动错峰、外屏 200 µs 分段锁存与联合调度默认启用](records/2026-12-25-r153.md)。已通过 6 套主机消毒器（含 TSan）并在线双回读部署至 Y700 实机验证。

[R152 DP AUX 616× 修复、音频音量映射与双屏 4K120 联合调度 8 轮实测](records/2026-12-25-r152.md)。已完整 3 属性 AVB2 签名并在 Y700 实机验证。

[R151 静默重启加固、显示同步、4K120、联合调频与外设修复](records/2026-12-25-r151.md)。已在 Y700 实机验证；暴露的 DP AUX 与音量问题已由 R152/R153 修正。

[R150 NativeMetal 缓存维护、视觉修复与同步](records/2026-12-25-r150.md)。已在 Y700 实机完成 60 进程独立探针 ABBA+BAAB 验证（未替换桌面）。

[R149 启动记录与内屏等待](records/2026-12-25-r149.md)。兼容桌面对照与内屏诊断窗口修正。

[R148 双屏高负载](records/2026-12-25-r148.md)。比较两阶段协作与串行，修正完整批次判定。

[R147 换帧前的负载](records/2026-12-25-r147.md)。按上一次 GPU 决策与内屏更新分组。

[R146 分段数据校验](records/2026-12-25-r146.md)。用原始时钟和完整批次排除预热与缺项。

[R145 外屏等待分段](records/2026-12-25-r145.md)。镜像已核验并部署，记录移窗时的回调和下一帧校验时间。

[R144 外屏批次时钟](records/2026-12-25-r144.md)。按实际读数配对，排除初始画面的计数偏差。

[R143 拖窗长间隔](records/2026-12-25-r143.md)。结合外屏确认区间与窗口事件，两类负载交替对照。

[R142 外屏确认间隔](records/2026-12-25-r142.md)。报告相邻确认的上下界和期间完成的移窗调用。

[R141 窗口移动计时](records/2026-12-25-r141.md)。比较主线程耗时、请求频率和外屏实际锁存。

[R140 外屏复制协作](records/2026-12-25-r140.md)。保留串行默认值，分开验证缓存维护和复制。

[R139 纹理回收](records/2026-12-25-r139.md)。主机复核工作集上限和描述符恢复。

[R138 外屏复查期限](records/2026-12-25-r138.md)。已部署，含长边通信、双屏移窗计时及兼容会话崩溃记录。

[R137 直接缓冲视图](records/2026-12-25-r137.md)。共享视图在 12 对中均改善，独立纹理没有稳定收益。

[R136 纹理描述符快照](records/2026-12-25-r136.md)。仅共享视图有稳定编码收益，普通纹理回退，未切换桌面。

[R135 双屏实时采样](records/2026-12-25-r135.md)。记录兼容驱动下网页移窗和内外屏并发时的锁存差异。

[R134 长边通道通知重试](records/2026-12-25-r134.md)。GLINK 复现未读队列停滞。兼容驱动已恢复 4K120，重启原因仍待查。

[R133 双屏送帧](records/2026-12-25-r133.md)。换帧观察、网页窗口对照和启动回退。

[R132 网页窗口并发](records/2026-12-25-r132.md)。固定外框、双屏并发及缓存维护对照。

[R131 外屏拖动](records/2026-12-25-r131.md)。实测 Safari、阴影与请求节奏。

[R130 真机部署](records/2026-12-25-r130.md)。R126 独立回读通过，原生桌面与独立插件分开验收。

[R129 模拟校准](records/2026-12-25-r129.md)。从创建设备开始对齐 A840 配置，区分主机回放与平板数据。

[R128 末帧验证](records/2026-12-25-r128.md)。提交结束时保存显示统计，再逐阶段检查两层成功数、错误和超时。

[R127 内屏中断采样](records/2026-12-25-r127.md)。待机与临时停止监听不再合并到同一采样段。

[R126 显示联合候选](records/2026-12-25-r126.md)。沿用原启动菜单和兼容驱动。

[R125 外屏重接](records/2026-12-25-r125.md)。模拟旧屏未及时撤销和复制中途断开，均拒绝旧帧。

[R124 外屏取消](records/2026-12-25-r124.md)。同址复用模拟不再跳过新帧的同步、缓存刷新与复制。

[R123 联合候选](records/2026-12-25-r123.md)。签名及五包对照通过，保留兼容驱动。

[R122 双簇频率](records/2026-12-25-r122.md)。已编译并通过模拟回放，尚无真机新数据。

[R121 共享视图登记](records/2026-12-25-r121.md)。按资源筛选候选，保留合并和同步顺序。

[R120 压缩纹理分级复制](records/2026-12-25-r120.md)。核对指定级别、相邻切片和行距。

[R119 零拷贝写入](records/2026-12-25-r119.md)。核对用途、映射权限和非对齐副本。

[R118 内屏唤醒](records/2026-12-25-r118.md)。重建计数基线，排除跨周期读数。

[R117 BC7 复制](records/2026-12-25-r117.md)。构建机测试与设备验证分开记录。

[R116 内核候选包](records/2026-12-25-r116.md)。相对 R109 只更换内核，未部署。

[R115 设备发现](records/2026-12-25-r115.md)。独立工具未替换日常旋转服务。

[R114 传输规划](records/2026-12-25-r114.md)。按实际通道发布，低刷新率退出仍待实测。

[R113 超时恢复](records/2026-12-25-r113.md)。原档恢复与重新发布仍需真机验证。

[R112 外屏切流](records/2026-12-25-r112.md)。内核已编译，实机切换尚未复测。

[R111 外屏选档](records/2026-12-25-r111.md)。修正同档时序去重和首次四通道协商，未部署。

[R110 会话检查](records/2026-12-25-r110.md)。支持限时保持唤醒和移窗前后检查，保留正常锁屏。

[R109 整包核对](records/2026-12-25-r109.md)。R81、R99 和本轮共 768 个压缩块已核对，候选未部署。

[R108 着色器副本](records/2026-12-25-r108.md)。保留常量特化和已完成的分箱版本。两项模拟失败继续跟踪。

[R107 私有纹理](records/2026-12-25-r107.md)。新增非压缩分块试验，构建机两组图像通过，A840 待测。

[R106 旋转退出](records/2026-12-25-r106.md)。新增可选阶段记录，未部署。

[R105 双路地址](records/2026-12-25-r105.md)。短时只读诊断，未部署。

[R104 稀疏调频](records/2026-12-25-r104.md)。模拟验证采样时序，实际帧收益待测。

[R103 调频测量](records/2026-12-25-r103.md)。工具已编译，待采集真机数据。

[R102 连续裁剪](records/2026-12-25-r102.md)。驱动候选已编译，待真机逐像素验证。

[R101 桌面工作量](records/2026-12-25-r101.md)。按主线程、后台和捕获分类，测量实际生成的命令。

[R100 绘制命令](records/2026-12-25-r100.md)。记录连续绘制的命令生成耗时和 84 份桌面 CPU 采样复核结果。

[R99 外屏重试](records/2026-12-25-r99.md)。原生插件、内核和信任模块已经逐项核对，实机保留 R81。

[R98 资源引用索引](records/2026-12-25-r98.md)。在引用密集的合成批次上减少命令生成时间。保留计算写屏障，尚无真机性能结论。

[R97 外屏页集](records/2026-12-25-r97.md)。只复用已有固定页，需在实际外屏核对覆盖率。

[R96 按段导入](records/2026-12-25-r96.md)。内屏末页和页数组移交已回放，首次导入收益待测。

[R95 热点漏读](records/2026-12-25-r95.md)。正常时沿用既有温控和频点，待实机对照。

[R94 主线程采样](records/2026-12-25-r94.md)。记录主线程时间与交换间隔的重叠验证。

[R93 内屏中断等待](records/2026-12-25-r93.md)。记录切换条件、退避、主机时序回放与测试顺序。

[R92 移窗间隔与内存](records/2026-12-25-r92.md)。记录内屏排队前的间隔及分配测试方法。

[R91 着色器并发上限](records/2026-12-25-r91.md)。记录编译选择条件、四组缓存互读和首次编译时间。

[R90 GPU 缓冲区并发](records/2026-12-25-r90.md)。记录分配、映射失败回滚、并发回放及四档计数。

[R89 光标与主屏状态](records/2026-12-25-r89.md)。记录掩码组合与跨探测到期的回放。

[R88 A840 编译与缓存](records/2026-12-25-r88.md)。记录等价重试、主机编译耗时及缓存互读。

[R87 旋转服务启动计时](records/2026-12-25-r87.md)。记录旧日志回放、分段定义与构建机像素验收。

[R86 内屏时序对照](records/2026-12-25-r86.md)。说明像素时钟截断和对照档限制。

[R85 内屏双路计数](records/2026-12-25-r85.md)。记录扫描率、交换率和计数复核边界。

[R84 旋转输出与启动诊断](records/2026-12-25-r84.md)。记录测试卡定位、离线回放与远程连接故障。

[R83 移窗与完成回调](records/2026-12-25-r83.md)。记录时钟校准、窗口事件与温控对照。

[R82 原生桌面复测](records/2026-12-25-r82.md)。包含桌面部署、资源规划对照、移窗与应用回归。

[R81 采样故障与 CPU 诊断](records/2026-12-25-r81.md)。记录原生驱动恢复和清理范围对照。

[R80 内屏提交与旧层释放](records/2026-12-25-r80.md)。记录逐次交换、追踪边界与对照测试。

[R79 命令缓冲区对象保留](records/2026-12-25-r79.md)。记录 102 轮离屏对照和缓冲区绑定验证。

[R78 窗口事件和交还时序](records/2026-12-25-r78.md)。记录玻璃效果、移窗事件、共享画面和中断对照。

[R77 渲染资源索引与提交分段](records/2026-12-25-r77.md)。包含原生插件部署、离屏对照、移窗速度和长帧。

[R76 纹理缓存与桌面合成](records/2026-12-25-r76.md)。记录资源跟踪、逐像素校验、移窗对照和异常重启。

[R75 GPU 完成中断](records/2026-12-25-r75.md)。包含中断路由、像素回读、离屏并发及屏幕共享下的移窗对照。

[R74 桌面合成与旋转交付](records/2026-12-25-r74.md)。包含 Iceland 显示路径对照、移窗测试和 CPU/GPU 交替写入回读。

[R73 副层请求恢复](records/2026-12-25-r73.md)。修复已包含在 R75 中，第二层尚待实机回归。

[R72 自适应调度与性能浮窗](records/2026-12-25-r72.md)。包含内屏移窗对照、持续负载、合成画面与缓存试验。

[R71 内屏交换与旋转调度](records/2026-12-24-r71.md)。包含十段耗时、交互调度、并发任务和多纹理逐像素回读。

[R70 缓存维护与内屏旋转](records/2026-12-24-r70.md)。包含提交、等待和显示缓冲归还计时，以及前台移窗与 CPU 并发对照。

[R69 原生图形命令编码与移窗](records/2026-12-24-r69.md)。包含系统插件实测、温控对照、首次读回异常和回退基线。

[R68b PD 旁路与插拔](records/2026-12-24-r68.md)。原装 PPS 充电头实测支持小电流维持、拔线恢复和重新接入。控制面板新增独立开关。

[R67 独立测温与供电](records/2026-12-24-r67.md)。Adreno 840 的 11 路传感器已实测。温控面板区分限温时间和实际需求受限时间。独立调节仍在试验。

[R66b 分簇温度与性能回归](records/2026-12-24-r66.md)。八线程 CoreMark 回升到 179930 次/秒，仍低于 R64。实测两路内屏扫描约 120 Hz，软件回调 165 次/秒。

[R65b 双簇调度实测](records/2026-12-24-r65.md)。高优先级单线程固定整数负载约快 20%，默认八线程 CoreMark 中位数下降 6.22%。已恢复 12.98 GiB 可用内存窗口，继续核对多线程回退。

[R64 浏览器修复与开源性能实测](records/2026-12-24-r64.md)。A840 修正分支栈上限后，Safari 的横条测试页恢复。CoreMark 三轮中位数为单线程 31,788、八线程 186,198 次/秒。Metal 负载及交叉校验见记录。尚缺同机 Android 对照。

[R63 索引绘制与横条定位](records/2026-12-24-r63.md)。[Geekbench 7](records/2026-12-24-geekbench7.md) 保留历史记录，已停用。

[R62 原生绘制与提交耗时](records/2026-12-24-r62.md) 修复了测试中遮罩漏绘，系统插件连续 108 帧逐像素检查通过，桌面日历和天气文字恢复完整。Safari、登录画面和连续索引绘制仍需修复。原生路径继续保留为试验项。

[R61 拖窗复现与应用验收](records/2026-12-24-r61.md) 已在实机启动。新增内屏交换、外屏锁存、CPU 均频、GPU 忙时和 HUD。R60 外屏快速移窗约 68–69 次换址/秒，仍需优化。R61 的 Safari 和 Preview 测试图正常，桌面小组件有局部文字异常。

[R60 纯 NativeMetal 与 4K120 扩展桌面](records/2026-12-24-r60.md) 已在真机试验会话验证。仅外屏跑动画时，两轮测到 **119.99 / 119.92 次换址/秒**。内外屏同时跑动画时，外屏为 **108.10 / 108.36 次/秒**。用户确认本轮两屏正常。原生插件仍在试验项，日常默认保留旧驱动。

[R58 和 R59 的原生 Metal 与显示同步](records/2026-12-24-r58-r59.md) 记录系统进程实际加载的插件、内屏旋转、外屏逐帧等待和离屏计时。日常启动仍保留已验证的原驱动。

[R56 和 R57 的日常启动与更新](records/2026-12-24-r56-r57.md) 将多点触控保留在日常桌面。接上显示器后系统自动检测，拔下时移除外屏。USB 线可用于进入原厂 Fastboot，启动镜像通过受限的 Wi-Fi 通道更新。原生 Metal 为独立试验项，参见 [同机离屏读回和计时](records/2026-12-24-r55.md)。

[R54 的外屏扩展测试](records/2026-12-24-r54.md) 已确认 3840 × 2160、120 Hz 的 2× HiDPI。在该模式下测到约 94–96 次换址/秒，输入频率和实际画面更新速度仍有差距。

### 历史验证

[R47 外屏与 USB 联调](records/2026-12-24-r47.md) 保留两项菜单和单层启动。正常项已实测跨双路 DSI 的第二层交替换址，首次锁存和 9 次换址均成功。日志项已实测 1080p60、1440p60 和 1080p120 桌面镜像。显示器确认 120 Hz，动态内容尚未持续跑满 120 帧/秒。该版每轮需手动触发，限时 60 秒。重连后有一次等待消隐超时，重试成功。

[R46 开发与验证](records/2026-12-24-r46.md) 包括外屏交接、1080p120 和 1440p60 试验、GPU 缩放、双路分层与调频。R45 上的 Adreno 840 已通过新客户端离屏像素检查。R46 在 PG27UCDM 上依次输出 1440p60 和 1080p120 棋盘，均能保持接收端同步。三档共 7 次切至 DPU 均未等到同步。桌面镜像最近成功于 R45。短边先接好键鼠再接显示器，反序接入仍有选口问题。

[R38 至 R45 实测与开发记录](records/2026-12-24-r38-r39.md) 包括两版启动镜像的校验值、温控保存与恢复、内屏黑屏对照、长帧和 HDMI 热插拔。

测试机为国行 16 GiB + 512 GB 版本，出厂系统记录为 ZUXOS 2.0.12.043。上游[硬件记录](device/host-probe-20261220.txt)和 [GPU 固件哈希](proprietary-files.txt)来自 2.0.12.088。以下结果来自开发机本地构建，不保证直接使用公开仓库和其他固件版本可以复现。

| 部分 | 已经验证 | 仍需处理 |
| --- | --- | --- |
| 桌面和输入 | R35 横屏 3040 × 1904，2× 缩放，原生多点触屏，双指缩放、滚动、三指手势 | 继续测更多应用的触控行为 |
| 图形与显示 | R34 双路 DSI 上的独立 DMA 层跨中线叠加与撤层均成功两次。R35 两段各 600 次交换均用时 5 秒 | 应用自动拆层尚未观测到。横屏仍需 GPU 旋转。压缩直出尚未验证 |
| GPU 同步 | 13500 次提交收到 13499 份写入清单，其中 13479 份通过完整性检查 | 留有 WindowServer 长帧，写入采样只用于观测 |
| 接口与电源 | 两个 USB-C 口分别通过扩展坞键鼠及换口测试。Wi-Fi、亮度和电池读数可用。R47 在 PG27UCDM 上确认 1440p60 桌面和 1080p120 输入，5 个 USB 设备保持在线 | 首次出图不稳定，常用项仅探测显示器。蓝牙仍有通信超时 |
| 内存与存储 | macOS 报告约 13 GiB，测试机 Data 卷 430 GiB | 固件和设备保留区不能分配给应用。分区边界因设备而异 |

</details>

<details>
<summary>从读出 EDID 到第一次桌面镜像</summary>

### USB-C 与外屏

R57 日常桌面和日志项共用 `usb=2 dp=2 tb-tpg=2 dpu-overlay=1`，仅在长边口检测到 DP 连接后开启外屏。USB 2.0 主机负责键鼠。收到有效的 HPD 后，驱动核对 PHY 状态，再读取显示器的 EDID 和接收端能力。带 HDMI 的扩展坞可以同时提供 USB 设备和视频转接，拔掉 HDMI 时只清理显示器信息。R38 在长边口同时识别了 PD2706 的 USB 2.0 Hub 和 4K60 模式，断开后已清除 EDID。R39 通过同一只扩展坞读取了 HDMI 显示器的 1440 × 900 模式，插入 HDMI 后键鼠仍可操作，拔出后 5 个 USB 设备的编号不变。两个物理口同时传输 USB 数据仍待验证。

`edid-valid` 只表示读到了显示器信息。R40 日志项按引脚和接收端能力选择两通道或四通道 HBR2，在确认支持 1080p60 后尝试发送 30 秒棋盘图。R40 至 R43 的日志项停用 USB 键鼠。R44 的共存实验仅在日志项使用 `usb=2 dp=2 tb-tpg=2`。

R40 直连实测中，两台显示器在正反两个方向都能锁住前两条通道。PG27UCDM 的第 3 条没有锁定，PD2706 两次首轮都短暂锁住四条，发图约 0.2 秒后全部失锁，重训时只有前两条锁住。两台都没有可见图案。R41 测试项对具备四通道 HBR2 能力的直连屏按 HBR2 ×4、HBR ×4、HBR2 ×2 的顺序尝试，传送的测试图保持 1920 × 1080、60 Hz。扩展坞保持两通道。仅在该日志项内，连接保持且上轮结束后，可对现有的 `baldur-metal-check` 诊断程序传入 `dp-pattern` 重新触发，无需重新插线。退出码 0 只代表工作线程已接收请求。

**R41 在 PD2706 和 PG27UCDM 上都显示了棋盘图。** HBR2 双通道下，两台显示器各测 30 秒，共 18 次接收端采样全部锁定。图案由 DP 控制器生成。R42 日志项优先使用这个档位，增加 `dp-scanout` 选项来验证 DPU 能否交替显示两张写入内存的 Y700 色卡。常用项继续保留键鼠和显示器识别。详见[测试步骤及观测条件](records/2026-12-24-r38-r39.md#r42-独立的外屏扫描实验)。

R42 在 PG27UCDM 上显示了独立 DPU 色卡，9 次换址成功，关闭外屏时最后一次刷新仍未完成。R43 日志项第二次尝试时，PG27UCDM 显示了锁屏镜像，60 秒内完成 934 次换帧，两次退出都已完成刷新并还原。该接口能读出 4K 240 Hz 时序，实测信号为 1080p60。R44 日志项同时保留了短边的 5 个 USB 设备和长边的外屏测试图。旧版缓冲区检查拒绝切至镜像，R45 修改后，五次镜像尝试有一次显示了解锁后的桌面，持续 60 秒完成 1647 次翻页。稳定接入和持续出图仍待解决。显示器模式表、带宽估算和实测出图分开记录。详见[适配待办](TODO.md)。

</details>

## 协作与来源

复现问题时，请注明设备型号、固件版本、框架和设备仓库的提交、启动镜像哈希、启动参数及最后一段日志。提交板级改动时，按[设备适配记录规范](https://unixnu.com/zh/porting/records)同步更新对应区域，区分源码实现、主机检查和实机结果。

感谢 [UniXNU](https://github.com/UniXNU/UniXNU) 提供通用框架，也感谢 [buhuisi](https://github.com/buhuisi/UniXNU-baldur) 的 Y700 五代设备仓库和早期移植工作。部分 SM8850 平台与外设代码源自 UniXNU-wuji，沿用原有许可和署名。早期的 [M2](docs/M2-CONTRACT.md)、[M3](docs/M3-CONTRACT.md) 和 [M4](docs/M4-CONTRACT.md) 文档记录了移植各阶段的设计。

图形开发与首页编排参考 [NativeMetal](https://github.com/UniXNU/NativeMetal)、[Iceland](https://github.com/zhangxucheng018/UniXNU-iceland)、[Caihong](https://github.com/breezeczz/UniXNU-caihong) 和 [Sheng](https://github.com/UniXNU/UniXNU-sheng)，充电策略参考 [tb323fu-linux](https://github.com/joonhoekim/tb323fu-linux)。

---

## English

UniXNU-baldur is [PiPiGaui](https://github.com/PiPiGaui)'s experimental [UniXNU](https://github.com/UniXNU/UniXNU) port of macOS 27.3 (`26C5035r`) to the Lenovo Legion Tab Y700 Gen 5. The board name in the source tree is `baldur`.

> [!WARNING]
> The tested TB323FU uses Android’s `userdata` partition for macOS. Installing this single-OS layout erases existing user data. Check your own partition map and back up your device. System images and vendor firmware are not included.

### Test hardware and support

The test unit has a Snapdragon 8 Elite Gen 5 (SM8850P), Adreno 840, DPU 13, 16 GB of RAM and 512 GB of UFS storage. Starting with R156, XNU `12377.121.6` runs 16 KiB logical pages over 4 KiB hardware pages (`VM16K`).

| Subsystem | Verified behavior | Limitations |
| --- | --- | --- |
| Tablet | 3040 × 1904 landscape desktop (**true fixed `165 Hz` default + System Settings `165/144/120/90/60 Hz` live in-place switching**, `600/600` frames `< 7 ms`, `baldur-promotion=1` opt-in), **high-rate NT36536 GPIO 158 edge-latch touch** ([R166](records/2026-12-26-r166.md): `91–100 µs` SPI DMA, `BatchInterval=0`, user-confirmed smooth single-finger dragging), GPU rotation (`max 1.15 ms`), brightness, **DPU 13 live `CursorPlane=1` hardware cursor** + 4-layer flip self-test (`10/10`), front `GC08A8` sensor ID (`0x08a8`, 6/6 isolated rails), display sleep/wake at 165 Hz | Multi-app automatic plane detachment, camera frame streaming, and full system suspend |
| Connectivity | Wi-Fi (R163 ARP keepalive + gateway probe, 0% loss under load, fixed `en0 Ipkts` & single BPF), SSH, Apple ID login (R159 FairPlay/AKS bridge), USB keyboards/mice on either port (R163 idle mux quiet), Bluetooth cold-boot BLE discovery, ADSP AudioReach + dual AW88461 speakers (`acf=74/74`) + WCD9395 dual analog microphones (`AMIC1+AMIC4`) full-duplex | Bluetooth HID pairing/reconnect, USB-C headset routing |
| Displays | Plug a USB-C monitor into the long edge after login. Direct 1440p120 / 4K60 / 4K120 2× HiDPI extension, direct `4K120 ↔ 4K60` switching without rollback, macOS system mirroring, and flicker-free `mode=2` zero-copy scanout | Booting with display attached; 8-bpc DSC output and dual-4K120 + 4-layer coexistence recheck |
| Graphics & Video | **NativeMetal V2 + 18 MiB GMEM default desktop** ([R164](records/2026-12-26-r164.md): `rt-panel 1.47×/1.52×`, `4K 1.54×/1.59×`, `textures12-100 1.94×`, `580–600 4K fps`, peak `1705 FP32 GFLOPS / 63.1 GB/s`, `m2v` fallback retained) and **boot-auto-enabled Iris VPU 4.0 macOS 27.3 `VideoToolbox` zero-copy hardware decode** ([R167](records/2026-12-26-r167.md): `dcap/,dca` v6 HEVC/AV1 capability RPC flipping `AVURLAsset hvc1.* 0→1`, `300/300` frames across H.264 / HEVC 8&10-bit / **VP9 8-bit `314 FPS` / VP9 10-bit P010**, 0 errors) | AV1 HFI `0x4000003` open/start fix & NativeMetal V2 Weather/Liquid Glass FB→SYSMEM optimization (R168) |
| Power | **Qualcomm CPUCP SCMI MEMLAT** ([R167](records/2026-12-26-r167.md): 11/11 monitors, DDR `5333 MHz` / LLCC `1350 MHz`, 64 MiB DRAM latency `395.12 → 202.52 ns` `−48.7%`), opt-in per-core **PSCI C4** (`0021-baldur-c4.patch`, `errors=0`), power-aware 6E+2P dual-profile scheduling + `55..120 °C` ceiling ([R161](records/2026-12-26-r161.md)–[R163](records/2026-12-26-r163.md): `CoreMark 8T 222,779.17` `+19.4%` with 0 resets across 3× sustained `120 °C` runs), **`0xAF000000` warm-reboot persistent flight recorder verified** ([R165](records/2026-12-26-r165.md)), opt-in PD bypass | Full system suspend, DDR_QOS_MOBILE load tuning, third-party chargers |

### Display and charging measurements

**Last device test**　[R169 / R169b](records/2026-12-27-r169.md) passes all 6 host ASan/UBSan suites and deploys online via double-readback `boot_b` update on TB323FU (runtime `kern.uuid` `B050B589-7820-39D2-A507-DB28C03D7B17`, `boot-r169b.img` SHA `806aa670`, `UNXNFAT1` margin `316,658 B`, VM16K): resolves R168b Minecraft 1.21.4 mouse drift, freezes, and background flicker end-to-end via `baldur-r169-gl-a840.patch` (A840 GMEM post-`CCU_INVALIDATE_DEPTH` WFI, GL queue depth=2 cap, `NMV2GLDrawable` SharedEvent GPU-fence sync, CA 165 Hz allow), cursor-specific PFN frame-fence + async DPU `IOWorkLoop` + 1-reg `OUT_XY` fast path (`fast=14/21`), weighted GPU priority pacing (`hw.baldur_gpu_pace=1`, `max_depth=2, max_ahead=0..1`), USB `500 µs/1 ms` phase-locked + SPI165 IRQ wake (`usb-ir-mode=2`), automatic `hw.baldur_memlat_auto=1` (`DDR 5333 / LLCC 1350 MHz`), AC `DEFAULT` QoS Prime promotion (`0022-baldur-edge-default-prime.patch`: `0% → 81.2%` Prime residency), smooth `115–120 °C` GPU ladder (`hw.baldur_gpu_tj_step=1`), speaker `+2.25 dB` / non-blocking audio wake (`baldur-audio-curve=1`), BT `tb-bt-mask=2`, and Wi-Fi `wifi-rxtap`. Under live Minecraft, `baldur-rotate` drops **7.5×–12.7×** (`13.87/29.24 ms → 1.10–1.84 ms avg / 1.76–2.35 ms max`, `11,040` frames `0` failures, `head16=0, head48=0`); Metal 512 MiB copy bandwidth reaches **`71.68 GB/s` (`+13.7%`)**, FP16 FMA **`3,649.02 GFLOP/s`**, and `panel-window` locks **`165.01 Hz`** (`p50=6.00 ms, max=7.49 ms, 1% low 140.22 FPS, late=0`).

- [R169 / R169b](records/2026-12-27-r169.md) (R169b UUID `B050B589`, `806aa670`): full-stack Minecraft 1.21.4 cursor/freeze/flicker cure (`baldur-rotate 13.87 → 1.10–1.84 ms`, `max_depth=2`, `max_ahead=0..1`, `head48=0`), automatic MEMLAT `5333/1350 MHz` (`71.68 GB/s` Metal copy `+13.7%`, `3,649.02` FP16 GFLOP/s), AC `DEFAULT` QoS Prime residency `0% → 81.2%`, `165.01 Hz` `panel-window` (`1% low 140.22 FPS, late=0`), smooth `115–120 °C` GPU ladder, speaker `+2.25 dB` + non-blocking wake, BT `tb-bt-mask=2`, and Wi-Fi `wifi-rxtap`.
- [R168b](records/2026-12-27-r168b.md) (UUID `77AF2A67`, `1ba19edb`): OpenGL surface broker + large pageable BO fallback (clearing Minecraft 1.21.4 white screen), manual-summon `BaldurTouchKeyboard.app`, `Cinebench 2026` MC **`1,997.72`**, `Geekbench 6.4.0` 16/16 CPU + 11/11 Metal completion, GravityMark ICB gap isolation, and Minecraft root-cause capture resolved in R169.
- [R167](records/2026-12-26-r167.md) (UUID `7BE13F4C`, `ad92f7e9`): Qualcomm CPUCP SCMI MEMLAT (`DDR 5333 / LLCC 1350 MHz`, 64 MiB DRAM latency `395.12 → 202.52 ns` `−48.7%`), VideoToolbox `dcap/,dca` v6 capability RPC (`AVURLAsset hvc1.* 0→1`), Iris VPU 4.0 VP9 8/10-bit + H.264/HEVC `300/300` frames 0 errors (VP9 8-bit `314 FPS`; AV1 `0x4000003` for R168), opt-in Prime PSCI C4 (`errors=0`, `0021-baldur-c4.patch`), `TouchBurst` telemetry (`330–335 Hz`), and fullscreen Weather A/B.
- [R166](records/2026-12-26-r166.md) (UUID `63AFD267`, `732f290a`): SM8850P TLMM GPIO 158 rising-edge RAW latch high-rate touch (`91.2%` missed-pulse root cause fixed, `91–100 µs` SPI DMA, `BatchInterval=0`, user-confirmed smooth dragging), boot-time Iris VPU 4.0 + `kern.vt_paravirt=2` auto-enable (`240/240` frames 0 errors, concurrent `EBUSY` interlock, shared Apps-SMMU reservations, zero-polling idle worker), `hw.baldur_drag` stage telemetry, and `164.96–165.05 FPS` (`600/600` `< 7 ms`).
- [R165](records/2026-12-26-r165.md) (UUID `11800CA6`, `2de7771a`): stock fixed-clock `dfps_custom` true fixed `165 Hz` built-in panel default (`baldur-promotion=1` opt-in), System Settings `165 / 144 / 120 / 90 / 60 Hz` live in-place switching (`CGDisplaySetDisplayMode` 5/5 `err=0`, 256 B DisplayID 2.0 EDID), dynamic `hw_pace=1` + GPU interactive floor (`165.01 FPS`, `600/600` `< 7 ms`, `rotate max 1.15 ms`), and `0xAF000000` warm-reboot flight recorder survival verified.
- [R164](records/2026-12-26-r164.md) (UUID `30ADEF77`, `5b61a14e`): system-wide Adreno 840 18 MiB GMEM (`1.47×–1.94×` ABBA, 0 mismatches), live Iris VPU 4.0 `VideoToolbox` zero-copy H.264 + HEVC 8-bit + HEVC 10-bit P010 hardware decode (`240/240` frames, 0 errors), R11 Wi-Fi RX BPF (`4/4` ICMP), R08–R16 subsystem hardening, and `0xAF000000` flight recorder relocation.
- [R163](records/2026-12-26-r163.md) (UUID `677C55F4`, `b340bf6d`): `55..120 °C` thermal ceiling (`CoreMark 8T 222,779.17` `+19.4%`, 3× hot stress 0 resets), default independent GPUSS `TSENS5` (`1200 MHz` even at `104.3 °C` CPU), MiWiFi IPv4 ARP/BPF/Skywalk/DMA fixes (`90/90` `0.0%` loss), `kern.unixnu_power_mode` bridge, `baldur-rotate pri=48`, and new `qos8=initiated` highs (`5,012.5 / 5,026.7`).
- [R162](records/2026-12-26-r162.md) (UUID `19B0FC3E`, `14a65167`): live DPU 13 `CursorPlane=1` hardware cursor (`592/592` latches, `extra_only=232/240`, `active_pipes=3` across seam, zero rejects/flicker), `qos8=initiated` recovery (`5,002.0 / 4,906.6`), and physical unplug Battery verification (`ext=0`, zero fake PD cooldown, `120 Hz` `over16_7ms=0`).
- [R161](records/2026-12-26-r161.md) (UUID `4FA132DD`, `f61da6da`): power-aware dual-profile 6E+2P scheduling (`BaldurBattery` power/bypass exports, dynamic Edge matrix with `UI_APP`/`GAME_MODE` Prime preference & `P→E` `dst_load==0` guard, `65%` battery small-core cap with FPS-first `100%` unlock); verified live `300/300` Prime UI pinning, `2362 MHz` pure-BG cap, `3629/4608 MHz` auto-unlock, and `120.00 Hz` Battery vs `119.99 Hz` AC (`over16_7ms=0`).
- [R160](records/2026-12-26-r160.md) passes all 8 host sanitizer/gate suites and deploys live on TB323FU (inner UUID `2E91570A-B77E-3090-8000-EC4614727D81`): achieves **bit-exact Iris VPU 4.0 H.264 hardware decode** (`READY+DEC_EXACT`, cold & warm, `crc=1`, 0 faults), passes **DPU 13 10-frame 4-layer transparent flip self-test** while curing R160b cursor flicker/freeze (`119.96–120.07 Hz`, 200-step cursor sweep 0 stuck), reads **front camera `GC08A8` `0x08a8` 6/6** on isolated rails, promotes **NativeMetal V2 + adaptive GPU IRQ (`mode=2`)** to default desktop (`592.55–599.92 4K fps`, peak `1,705.20 FP32 / 1,690.83 FP16 GFLOPS / 63.06 GB/s`), enables **8-core full-throttle scheduling (`< 95 °C`)** (`4,492.5–4,992.3 Msteps/s`), and verifies audio, BT, Wi-Fi, FairPlay, and display sleep/wake.
- [R159](records/2026-12-26-r159.md) (R159a `33ED66D2` / R159b `8DAB0A95`) adds `BaldurFairPlayIdentity` + `PE_builtin_boot_args` (live **Apple ID login** verified: `vmm_hide_hits=1459`, `fairplay_0x89c_uses=2`, `aks_refkey=1`), NativeMetal V2 UBWC 6.0 / direct-IOSurface patches, DP DSC v1.2/FEC parsing, hardened BT protocol + `check-baldur-bt.py`, PG27UCDM 4K120 `mode=2` (`flush=453 µs / copy=126 µs / over=0`), and Camera/VPU Phase-1 diagnostics closed out in R160.
- [R158](records/2026-12-25-r158.md) passes all 8 host sanitizer/gate suites and deploys live on TB323FU: brings up **Qualcomm Iris VPU 4.0** (`128 ms` HFI `READY` from read-only LUN 0 `super/vendor_a`, `cb=76` coexisting with DPU13 `cb=75`), cures **4K120 zero-copy `mode=2` flicker** (user-confirmed completely stable, `copy=76 µs`, `dc cvac 290 µs`, `1,492` flips `0` faults/underruns), fixes **asleep warm-reset** (`3×` asleep bench 0 resets, 5/5 sleep/wake, awake **`1290.34 GFLOPS / 52.01 GB/s / 745.20 4K fps`**), and verifies direct `4K120 ↔ 4K60` switching, macOS system mirroring, WCD9395 mic restart, and zero-write Camera Phase-0 census.
- [R157](records/2026-12-25-r157.md) passes 7 host checks and deploys live on TB323FU: brings up full-duplex WCD9395 dual analog mic capture (`AMIC1+AMIC4`, `48,000.0 Hz`, `+70.50 dB` 1 kHz acoustic FFT, user-confirmed OK), serializes ADSP/Wi-Fi cold-boot (`896 ms`, `wq=0`, `acf=74/74`), and hardens `mode=2` zero-copy (`5,044` flips, `0` faults/underruns; occasional flash kept on flicker-free `mode=1` for R158).
- [R156](records/2026-12-25-r156.md) passes 7 host checks and deploys live on TB323FU: promotes 16 KiB logical pages (`VM16K`, `hw.pagesize=16384`), sets new CoreMark highs (`1T 31,809.15` / `8T 186,599.80` `+11.4%`), fixes `AW88461` volume pumping (`acf=74/74`), and cuts `mode=2` `latch_us` by `−75%` (residual brief lower-half flash and transient boot-1 ADSP/WCN race queued for R157).
- [R155](records/2026-12-25-r155.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies runtime DPU 13 `SID 0x0800` `CB76<-CB2` takeover/revert, CoreMark 1T `31,796.50` high, `5,160` 4K120 zero-copy flips (`copyUs −78.4%`, `dp_under=0`), and isolates `mode=2` premature `relbuf` flicker plus `AW88461` `acf=0/0` pumping for R156 alongside 16 KiB logical pages.
- [R154](records/2026-12-25-r154.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies 39-bit GPU VA (`8 GiB/app`, `3.00 GiB` live stress), `< 95 °C` thermal ceiling (`hw.baldur_thermal_limit_c` runtime `95→70→95`), DPU 13 `SID 0x0800` census, and R150 `full150` NativeMetal V2 desktop (`1507.51 FP32 GFLOPS / 51.68 GB/s`, 4K120 `120.00 Hz` `dp_under=0`, smooth Bilibili at `17.3%` WindowServer / `2.2%` WebKit.GPU CPU).
- [R153](records/2026-12-25-r153.md) passes 6 host sanitizer suites (incl. TSan) and deploys live on TB323FU: verifies `1.7–1.91 GiB` paged GPU VRAM, `check151 bench` (`1256.49 FP32 GFLOPS / 49.17 GB/s`), ADSP `wq=0` cold-boot + `vol=86% / att=109`, segmented `200 µs` DP latch, default joint `7/1/1`, and heavy webpage recovery; isolates remaining compat `WindowServer` CPU (`85–94%`) and `70 °C` thermal `1000 MHz` GPU cap for R154.
- [R152](records/2026-12-25-r152.md) fixes the R151 DP AUX GO-bit stall and audio volume double-attenuation (`40% → 88%`), documents the TB323FU 3-property AVB2 signing requirement (`2368 B` VBMeta), verifies 8-round dual-4K120 ABBA/BAAB with live TSENS5 ch11 DDR sensing (`65.8–67.7 °C`), Bluetooth cold-boot Session 1, Wi-Fi 0% loss, DPU13 Phase-0 register census, and captures the `1024 MiB` GPU pool bottleneck.
- [R151](records/2026-12-25-r151.md) verified `BaldurBootResetReason`, Bluetooth cold-boot Session 1 with zero HCI timeouts, audible ADSP AudioReach + dual AW882xx speaker playback, TSENS5 DDR readings, and Touch/Pen `displayUUID` pairing on the tablet; the two live regressions (DP AUX and low speaker volume) were addressed in R152.
- [R150](records/2026-12-25-r150.md) completed standalone 60-process ABBA+BAAB and `rotate-ab` validation on the tablet (`0` pixel mismatches, `7,471` submits `issued==retired`, desktop unchanged): `shared-rw` **−19.62%**, `layers` **−2.29%**, `rt-private` **−1.50%** (`workerToSchedule −38.1%`), `nocopy-rw` `30.00 MiB` post-fence direct IOSurface `dc civac` (`60/60`); slight regressions on `textures12` (+1.11%) and `buffers` (+3.44%) noted honestly.
- [R148](records/2026-12-25-r148.md) compared serial and shared cache maintenance and copying at 120 requested moves/s per screen. The driver confirmed 85.21 and 85.09 external flips/s respectively. Serial remains the default.
- [R147](records/2026-12-25-r147.md) compared the GPU governor and internal display activity before each external flip. Under dual-screen load, long gaps occurred both within and above the GPU request cap.
- [R146](records/2026-12-25-r146.md) checks delivery markers against active gap totals. The tool verified 3,598 active intervals across 30 complete batches on R145.
- [R145](records/2026-12-25-r145.md) separates time before, during and after parent completion. With a target of 60 internal and 120 external moves/s, the callback accounted for 0.020 ms on average. Another 5.53 ms elapsed from its return until the next successful validation.
- [R144](records/2026-12-25-r144.md) aligns desktop copy and release logs with external flip confirmations. The initial scanout counts toward the hardware sequence.
- [R143](records/2026-12-25-r143.md) found that only 2 of 77 long external confirmation gaps overlapped a recorded slow WindowMoved dispatch. Investigation continues.
- [R142](records/2026-12-25-r142.md) measured external flip confirmation intervals on R140. With both test windows moving at 4K120 output, 36.7% reached 12.5 ms.
- [R141](records/2026-12-25-r141.md) pairs AppKit event latency with thread CPU time on the R140 desktop. Startup stalls remain under investigation.
- [R140](records/2026-12-25-r140.md) measured 85.34 external latches per second with serial copies and 86.96 with parallel copies. The gain nearly disappeared in reverse order. Serial remains the default.
- [R139](records/2026-12-25-r139.md) checks purge and restore on two simulated GPU families across three builds. No tablet change.
- [R138](records/2026-12-25-r138.md) preserves external fence retry deadlines across early wakeups. The optional shorter interval showed no consistent gain on the tablet.
- [R137](records/2026-12-25-r137.md) reduces encoding time for pinned buffer views in isolated A840 tests. System compositor usage is unverified.
- [R136](records/2026-12-25-r136.md) keeps descriptor snapshots opt-in after 6,048 checked frames showed mixed performance on the tablet.
- [R135](records/2026-12-25-r135.md) adds live display and GPU snapshots. The R133 compatibility desktop averaged 112.08 external latches per second with WebKit movement alone and 91.18 with concurrent panel movement.
- [R134](records/2026-12-25-r134.md) replays an unread SoCCP OPEN and retries the notification without duplicating the packet. Deployed in R138. Normal channel opening did not exercise the retry. Two unexpected R133 restarts remain under investigation.
- [R133](records/2026-12-25-r133.md) measured dual-screen timing at 4K120. A subsequent boot stalled during SoCCP channel setup.
- [R132](records/2026-12-25-r132.md) compared same-size WebKit and plain windows. Concurrent panel motion reduced external latches from about 111 to 98 per second.
- [R131](records/2026-12-25-r131.md) measured 81 external latches per second during manual Safari dragging at 4K120. Stutter remains.
- [R130](records/2026-12-25-r130.md) records R126 on the tablet. Shared-view median time fell from 7.19 to 4.51 ms. Internal screen swaps ranged from 102 to 115 per second.
- [R129](records/2026-12-25-r129.md) aligns the mock transport and frontend on A840. Sixteen frames matched across the R120 and R121 builds.
- [R128](records/2026-12-25-r128.md) checks late Metal completions separately from the timed display run. Host tests passed, tablet comparison pending.
- [R127](records/2026-12-25-r127.md) isolates VBlank intervals across sleep and interrupt gaps. Host replay retained a genuine 50 ms interval. Hardware tests are pending.
- [R126](records/2026-12-25-r126.md) integrates the R125 kernel with the R121 plugin. Six local images passed payload verification. See R130 for device results.
- [R125](records/2026-12-25-r125.md) tracks DisplayPort attachments across coalesced events and rejects old frames. Only host replay has been completed.
- [R124](records/2026-12-25-r124.md) resets pending external swap state when the system cancels the queue. Same-address reuse passed host replay. Device verification is pending.
- [R123](records/2026-12-25-r123.md) combines the R122 kernel and R121 plugin. All 1,280 blocks across five images passed offline checks. No device update.
- [R122](records/2026-12-25-r122.md) aligns cluster readbacks with elapsed time and the previous accepted request. Governor decisions matched in 200,000 simulated callbacks.
- [R121](records/2026-12-25-r121.md) reduces host encoding time in the shared-view test. Eight PM4 frames matched. Device results are pending.
- [R120](records/2026-12-25-r120.md) bounds linear compressed blits to the requested mip and slice. Host command and M4 data checks passed. Y700 testing is pending.
- [R119](records/2026-12-25-r119.md) fixes dropped writes to aligned, writable no-copy textures of unspecified usage. Host checks passed. Device testing is pending.
- [R118](records/2026-12-25-r118.md) restarts panel pacing on wake after repeated missed edges. The kernel passed host replay and awaits device testing.
- [R117](records/2026-12-25-r117.md) checks BC7 uploads, subregions, downloads and padding. Aligned host cases passed. A840 data verification is pending.
- [R116](records/2026-12-25-r116.md) uses the R114 kernel with the same native plugin and boot menu as R109. Four images passed offline checks. Device validation is pending.
- [R60](records/2026-12-24-r60.md) reached **119.99 external scanout updates/s** with one animated window on the 4K120 display. Animating both screens brought the external count to **108.10/s**. [Moving a titled window rapidly](records/2026-12-24-r61.md) reached **69.40 latches/s** on the first run with shadows. These counters measure display updates. Game FPS must be measured separately.
- [R68b](records/2026-12-24-r68.md) reduced battery charging current to about **100 mA** on the original PPS adapter. The setting reapplied after a cable reconnect and a controlled restart. Turn off automatic PD bypass in Hephaestus Thermal 1.2 to resume normal charging. Electrical isolation of the battery remains unverified.

<details>
<summary>R69 through R115 tests and limitations</summary>

- [R115](records/2026-12-25-r115.md) isolates Metal discovery and records startup markers separately. Host tests passed, tablet pending.
- [R114](records/2026-12-25-r114.md) preserves existing RGB8 plans and considers higher link capacity for the same advertised timing. Built and tested on the host.
- [R113](records/2026-12-25-r113.md) recovers a timed-out external mode once and rejects obsolete requests. Host tests passed, tablet verification pending.
- [R112](records/2026-12-25-r112.md) checks the scan position before a delayed split desktop handoff. Built and replayed on the host only.
- [R111](records/2026-12-25-r111.md) keeps the actual trained timing and checks lane and training capabilities. Kernel built, hardware validation pending.
- [R110](records/2026-12-25-r110.md) checks desktop availability before remote tests and can prevent idle sleep for a limited time.
- [R109](records/2026-12-25-r109.md) combines the R105 kernel and R108 graphics plugin. The signed image passed offline comparison and has not booted on the tablet.

- [R108](records/2026-12-25-r108.md) preserves specialization data on shader copies. Tests passed with and without AIR on the build host.
- [R107](records/2026-12-25-r107.md) adds an opt-in private BGRA8 tiling experiment and two-pass pixel checks. Device verification is pending.
- [R106](records/2026-12-25-r106.md) traces rotation service teardown and early exit. Host tests only.
- [R105](records/2026-12-25-r105.md) checks both panel sources on request. No primary buffer switch has been tested.
- [R104](records/2026-12-25-r104.md) adds a default-off GPU governor recheck. Kernel built, hardware tests pending.
- [R103](records/2026-12-25-r103.md) aligns CPU readback and GPU votes with window motion. Host replay only.
- [R102](records/2026-12-25-r102.md) tests scissor-only changes on the build host. The driver option remains off.
- [R101](records/2026-12-25-r101.md) links CPU-side work counters to capture waits. Host tests passed. No rollout yet.
- [R100](records/2026-12-25-r100.md) reduces repeated packet checks. Output matched across three GPU targets in host replay.
- [R99](records/2026-12-25-r99.md) checks the external source on retry. Host replay and image verification passed. Tablet tests are pending.
- [R98](records/2026-12-25-r98.md) adds optional A840 relocation indexing on demand. Host output matched in 240 cases. Device testing is pending.
- [R97](records/2026-12-25-r97.md) Optional external cache maintenance for pinned runs, compiled with host replay only.
- [R96](records/2026-12-25-r96.md) A840 import runs and page array ownership, compiled and tested on the build host.
- [R95](records/2026-12-25-r95.md) CPU thermal release on missing hotspot data, compiled and replayed offline.
- [R94](records/2026-12-25-r94.md) aligns optional WindowServer CPU samples with display queue gaps. Tested offline only.
- [R93](records/2026-12-25-r93.md) decouples panel IRQ wait tests from the overlay. Polling remains the default. Hardware tests are pending.
- [R92](records/2026-12-25-r92.md) separates display queue timing in recorded traces and adds GPU allocation counters to the HUD. Device tests are pending.
- [R91](records/2026-12-25-r91.md) cuts A840 shader retries in selected host workloads. UI and rotation showed no consistent gain. Device testing is pending.
- [R90](records/2026-12-25-r90.md) allows concurrent submissions during large wired buffer clears. Host tests passed. Hardware timing is pending.
- [R89](records/2026-12-25-r89.md) fixes primary blank and wake handling for cursor-only updates in host replay. Hardware tests are pending.
- [R88](records/2026-12-25-r88.md) skips duplicate A840 shader retries. All 228 host comparisons produced identical output. Device tests are pending.
- [R87](records/2026-12-25-r87.md) adds optional rotation startup timing. Historical replay and host pixel checks passed. Device tests are pending.
- [R86](records/2026-12-25-r86.md) fixes the internal 120 Hz test profile in host replay. Default scheduling and external EDID are unchanged.
- [R85](records/2026-12-25-r85.md) rechecks paired DSI counters and reports panel scan rates separately from swaps. Build and host replay passed. Device tests are pending.
- [R84](records/2026-12-25-r84.md) adds test window tracking and Metal startup diagnostics. Host checks passed. Tablet access stalled during the unmodified baseline test. The cause remains open.
- [R83](records/2026-12-25-r83.md) matched window timing to internal display callbacks. Each of the 35 fully traced long intervals contained three callbacks. Distinct visible positions still need verification.
- [R82](records/2026-12-25-r82.md) confirmed the R81 native bundle in seven processes. Core Image and local Safari readbacks passed. Window motion still stalled with System Settings in front and during one Finder run while sharing the internal display.
- [R81](records/2026-12-25-r81.md) disables hardware pass profiling on A840 following a queue stall. A restart restored the previous desktop. The new bundle passed isolated regression tests.
- [R80](records/2026-12-25-r80.md) traced 2,810 internal swaps. The average time from retirement to the next submission was 11.83 ms in Settings and 4.46 ms in Finder with screen sharing. Avoid the separate hardware pass profiler after a GPU stall.
- [R79](records/2026-12-25-r79.md) reduced median host frame time by 7.54% in an isolated twelve-texture test. Two lighter workloads showed slightly higher P99. That round used the R77 desktop.
- [R78](records/2026-12-25-r78.md) aligned application events with rotation timing. All 60 long intervals during two shared-screen Settings trials included multiple software handoffs. Window movement still stalls. Hardware presentation timing remains unverified.
- [R77](records/2026-12-25-r77.md) ran in WindowServer and the rotation service. Median wall time fell 6.3% and 11.4% versus R69 in two offscreen tests. Long intervals persist during window movement over active Settings with screen sharing. An unexpected R76 reboot remains under investigation.
- [R75](records/2026-12-25-r75.md) verified opt-in Adreno 840 fence interrupts and a return to polling. Offscreen rotation took less time, but moving windows on a busy desktop still showed long frames. Polling remains the default.
- [R74](records/2026-12-25-r74.md) measured 102.86 internal swaps/s with the desktop visible and 119.75 with the same window moving over an opaque background. Frame pacing on a busy desktop remains open.
- [R72](records/2026-12-25-r72.md) adjusts rotation thread QoS during sustained motion on Adreno 840 NativeMetal V2. Four 36-second window movement runs averaged 90.33 internal swaps/s with inherited QoS and 92.61 with adaptive QoS. The HUD now shows mean and P95 host rotation latency.
- [R71](records/2026-12-24-r71.md) measured ten stages of internal display delivery. In four 36-second window movement tests under launchd, interactive QoS for the rotation thread raised the mean from 93.39 to 96.54 swaps/s. R71b kept this setting opt-in.
- [R70](records/2026-12-24-r70.md) reduced offscreen rotation time by 9.6% in a separate process. Window movement showed no consistent throughput improvement. WindowServer remained on R69.
- [R69](records/2026-12-24-r69.md) reduced CPU time spent encoding A840 commands. Moving a window over System Settings reached 88.84–89.67 internal buffer swaps/s, up from 78.00 on R68b. An initial Safari Canvas 2D readback failed once and passed on subsequent launches.
</details>

### Building and testing

This is the device tree (`device/baldur`, default branch for UniXNU catalog discovery). See [the full framework branch (`main`)](https://github.com/PiPiGaui/UniXNU-baldur/tree/main) and [the board instructions](#配置与构建) for the standalone layout. Use Python 3.11 or later and explicitly select `macos-27.3-26C5035r`. The iPadOS profile uses a different partition and has no verified device boot. See [R55](records/2026-12-24-r55.md) and [R65b](records/2026-12-24-r65.md) for the NativeMetal and Edge build options.

[Device configuration](board.toml) · [Firmware list](proprietary-files.txt) · [Test notes](records/) · [Open work](TODO.md)
