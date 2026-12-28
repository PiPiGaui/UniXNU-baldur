# UniXNU-baldur

<p align="center">
  <img src="docs/unixnu-y700.png" width="324" alt="誓死效忠油腻讯! UniXNU 吉祥物敬礼，佩戴 UEFI 与 ARM64 芯片发饰">
</p>

<p align="center"><strong>联想拯救者 Y700 五代 · Lenovo Legion Tab Y700 Gen 5</strong><br>
TB323FU · Snapdragon 8 Elite Gen 5 · macOS 27.3</p>

[功能清单](#功能清单) · [仍在开发](#仍在开发) · [配置与构建](#配置与构建) · [验收记录](records/) · [开发清单](TODO.md) · [English](#english)

## 简体中文

[PiPiGaui](https://github.com/PiPiGaui) 基于 [UniXNU](https://github.com/UniXNU/UniXNU) 为 Y700 五代移植 macOS。测试机是 16 GB + 512 GB 的国行 TB323FU，板名为 `baldur`。它能从内置存储启动 macOS，在 165 Hz 内屏上运行触控桌面，用 Adreno 840 处理图形、Iris 解码视频、Hexagon 运行本地模型。

**最近一次真机验证**　[R177p](records/2026-12-28-r177p.md) · 2026-12-28。内屏息屏与恢复各 9 次，4K AV1 交付 360/360 帧。四轮系统休眠均唤醒，第四轮首次检查时默认路由不可用，随后自行恢复。

> [!WARNING]
> 这是开发版。测试机的 macOS 单系统布局占用 Android 的 `userdata`，写入会清除原数据。仓库只提供源码与构建配置，系统镜像、设备密钥、厂商固件和模型需自行准备。

## 功能清单

✅ 表示这项功能已在 Y700 上通过实机验证。完成版本以该行列出的实测范围为准，点击版本号可查看原始记录。

[系统](#系统与存储) · [内屏](#内屏与触控) · [外接设备](#usb-与外接显示) · [处理器](#处理器与内存) · [无线与音频](#无线与音频) · [视频与相机](#视频与摄像头) · [本地模型](#npu-与本地模型) · [虚拟化](#虚拟化) · [电源](#电池与休眠)

### 系统与存储

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ APFS 数据卷扩容 | [R18](porting.toml) | 测试机从 128 GiB 扩至 430 GiB，卷校验通过 |
| ✅ 无线更新与正常重启 | [R56](records/2026-12-24-r56-r57.md) | 经 SSH 更新 boot_b，写入后独立回读 |
| ✅ VM16K 从 UFS 启动 macOS | [R156](records/2026-12-25-r156.md) | 验证 APFS 根卷和 16 KiB 逻辑页，硬件页为 4 KiB |
| ✅ Apple ID 登录 | [R159](records/2026-12-26-r159.md) | 测试机完成登录和系统同步 |
| ✅ 热重启保留诊断记录 | [R165](records/2026-12-26-r165.md) | 重启后可读取前一次内核运行状态 |

### 内屏与触控

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ 横屏桌面 | [R35](docs/validation-history.md#初期桌面验证) | 3040 × 1904，2× 缩放，GPU 负责旋转 |
| ✅ 多指手势 | [R21](porting.toml) | 记录到五条触控路径，验证双指缩放和三指调出调度中心 |
| ✅ 四层硬件合成自检 | [R160](records/2026-12-26-r160.md) | 10 帧透明图层翻页，限自检场景 |
| ✅ 桌面硬件光标 | [R162](records/2026-12-26-r162.md) | 跨双路 DSI 更新，592 次提交全部锁存 |
| ✅ 系统设置切换刷新率 | [R165](records/2026-12-26-r165.md) | 60、90、120、144、165 Hz 五档，默认 165 Hz |
| ✅ 165 Hz 触控拖窗 | [R166](records/2026-12-26-r166.md) | NT36536 硬件锁存，单指拖窗新坐标占 99.6% |
| ✅ 虚拟键盘 | [R168b](records/2026-12-27-r168b.md) | 手动调出屏幕键盘 |
| ✅ 息屏时关闭显示时钟 | [R172c](records/2026-12-27-r172.md) | 双路 DSI 进入待机，九路显示时钟关闭，默认模式 3 |
| ✅ 点亮面板前恢复扫描 | [R175f](records/2026-12-27-r175f.md) | 两组各五轮，恢复到 165 Hz 档，未见扫描欠载 |

### USB 与外接显示

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ 双 USB-C 键鼠 | [R19](porting.toml) | 同一扩展坞从短边换到长边再换回，键鼠均能使用 |
| ✅ 外屏和 USB 同时使用 | [R47](records/2026-12-24-r47.md) | 长边连接 DisplayPort，短边接扩展坞与键鼠 |
| ✅ 桌面热插拔 | [R57](records/2026-12-24-r56-r57.md) | 默认启动项接入显示器后读取 EDID 并启用外屏 |
| ✅ 4K 120 Hz 扩展桌面 | [R60](records/2026-12-24-r60.md) | 外屏动画两轮分别锁存 119.99、119.92 次/秒 |
| ✅ 外屏零拷贝 | [R155](records/2026-12-25-r155.md) | DPU 直接扫描 4K 120 Hz 帧缓冲 |
| ✅ 4K 刷新率直切 | [R158](records/2026-12-25-r158.md) | 60 Hz 与 120 Hz 往返，未回退到低分辨率 |
| ✅ 系统镜像 | [R158](records/2026-12-25-r158.md) | 将内屏画面投到 3840 × 2160，再切回扩展桌面 |

### 处理器与内存

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ 双簇 CPU 调度 | [R65b](records/2026-12-24-r65.md) | 6 个 Oryon 核心和 2 个 Prime 核心分工 |
| ✅ 显存按页分配 | [R153](records/2026-12-25-r153.md) | 连续显存不足时可回退到非连续物理页 |
| ✅ NativeMetal V2 桌面 | [R160](records/2026-12-26-r160.md) | Adreno 840 作为默认图形后端 |
| ✅ 片上图形内存 | [R164](records/2026-12-26-r164.md) | 18 MiB GMEM 和 UBWC 6.0 已用于系统图形路径 |
| ✅ 内存与缓存动态调频 | [R167](records/2026-12-26-r167.md) | 通过 SCMI 调整 MEMLAT 和 LLCC |
| ✅ OpenGL 游戏显示 | [R169](records/2026-12-27-r169.md) | 验证 Minecraft 1.21.4 的光标、背景和窗口更新 |
| ✅ 从核空闲省电 | [R172c](records/2026-12-27-r172.md) | CPU 1–7 启用 PSCI C4，324,047 次进入无错误 |
| ✅ 减少静止桌面高频驻留 | [R177i](records/2026-12-28-r177i.md) | 插电解锁静置，DDR 最高频时间占比从 99.1172% 降至 0.1992% |
| ✅ A840 寄存器恢复表校准 | [R177m](records/2026-12-28-r177m.md) | 校准三组表和保护槽 63，共核对 2,208 个值 |
| ✅ A840 非上下文寄存器 | [R177n](records/2026-12-28-r177n.md) | 51 项值、顺序和管线掩码与同机原厂配置相符 |
| ✅ A840 启动计时与超时 | [R177p](records/2026-12-28-r177p.md) | 五路 AHB 均为 0x1b11，73 份样本均保留 CX 初值 |

### 无线与音频

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ Wi-Fi 和 SSH | [R5](porting.toml) | 通过 DHCP 获取地址，验证网关、HTTPS 与 SSH |
| ✅ 蓝牙扫描 | [R151](records/2026-12-25-r151.md) | 控制器冷启动后可发现附近的低功耗蓝牙设备 |
| ✅ 双扬声器播放 | [R152](records/2026-12-25-r152.md) | 通过 ADSP 和两路功放输出声音 |
| ✅ 扬声器校准 | [R156](records/2026-12-25-r156.md) | AW88461 配置核对 74/74 |
| ✅ 双麦克风录音 | [R157](records/2026-12-25-r157.md) | WCD9395 支持录音与播放同时进行 |
| ✅ 音频处理器休眠通知 | [R177g](records/2026-12-28-r177g.md) | 四轮休眠和唤醒的八次状态更新均完成 |
| ✅ 重复开启 Wi-Fi 时保留连接 | [R177o1](records/2026-12-28-r177o1.md) | 已连接时连续发出六次开启请求，均保持关联并收到回包 |

### 视频与摄像头

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ H.264 硬件解码 | [R160](records/2026-12-26-r160.md) | Iris VPU 4.0 解码结果与参考像素逐位一致 |
| ✅ VideoToolbox 解码 | [R164](records/2026-12-26-r164.md) | H.264、HEVC 8 位和 10 位通过多会话测试 |
| ✅ VP9 硬件解码 | [R167](records/2026-12-26-r167.md) | 8 位和 10 位 1080p 样片各通过 60/60 帧 |
| ✅ 4K AV1 硬件解码 | [R175z1](records/2026-12-27-r175z1.md) | 8 位和 10 位测试片均解码 1,800/1,800 帧 |
| ✅ AV1 非关键帧定位 | [R176s](records/2026-12-27-r176s.md) | 从目标帧的参考链开始解码 |
| ✅ 直接打开 AV1 原片 | [R177c](records/2026-12-28-r177c.md) | 在访达选择 Baldur AV1，限本地、非分片、未加密的 MP4 |
| ✅ 息屏视频首帧 | [R177h2](records/2026-12-28-r177h2.md) | 修正首帧丢失，十次会话交付 2,664/2,664 帧 |
| ✅ 4K AV1 混合负载播放 | [R177p](records/2026-12-28-r177p.md) | 同时运行 Metal 和 Linux 来宾，交付 360/360 帧，29.835 帧/秒 |
| ✅ 前摄测试图输出 | [R176h](records/2026-12-27-r176h.md) | GC08A8 内部彩条进入 Core Media |
| ✅ 后摄测试图与双摄切换 | [R176v2](records/2026-12-28-r176v2.md) | S5KJNS 和 GC08A8 可切换，取流验证使用传感器内部彩条 |

### NPU 与本地模型

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ Hexagon HTP v81 启动 | [R173](records/2026-12-27-r173.md) | CDSP、FastRPC 和向量计算在平板上跑通 |
| ✅ Core ML 接入 | [R174](records/2026-12-27-r174.md) | 通过 E5RT 和 ANE 接口把受支持的算子交给 Hexagon |
| ✅ LM 头读回 | [R175b](records/2026-12-27-r175b.md) | 修正 IOSurface 偏移和行步幅，最大值索引 64205 与 M4 Max 一致 |
| ✅ CDSP 会话关闭 | [R175b](records/2026-12-27-r175b.md) | 空闲释放与独立 HTP 交替 12 轮，24 次释放无残留或崩溃 |
| ✅ Llama 3.2 3B 全 28 层生成 | [R175c](records/2026-12-27-r175c.md) | 首词元和后续八个词元与 M4 Max 一致，开头为 “Paris. The capital of France is” |
| ✅ 原生 LUT4 投影 | [R175d](records/2026-12-27-r175d.md) | HVX 直接查表，支持分组注意力和线性层融合 |
| ✅ 独立 llama.cpp | [R175n](records/2026-12-27-r175n.md) | Q4_0 权重驻留，使用 libcdsprpc.dylib |
| ✅ ggml-hexagon 后端 | [R175o](records/2026-12-27-r175o.md) | HTP 运行符合条件的矩阵计算，保留 CPU 侧算子 |
| ✅ 合并连续投影 | [R175q](records/2026-12-27-r175q.md) | 16 词元基准含热身，9,604 个投影合并为 37 次 FastRPC |
| ✅ 八线程 HVX 与共享权重 | [R175r](records/2026-12-27-r175r.md) | Core ML 3B 测试中，首词元后八步解码为 2.01 tok/s |
| ✅ 默认 MLModel 的 TestMlp256 | [R175r](records/2026-12-27-r175r.md) | 中位数 0.215 ms，CPU 为 0.432 ms，24/24 轮更快 |
| ✅ 默认 MLModel 的独立 LM 头 | [R175r](records/2026-12-27-r175r.md) | 中位数 22.79 ms，CPU 为 35.10 ms，6/6 轮更快 |

### 虚拟化

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ Gunyah 资源管理器 | [R175x](records/2026-12-27-r175x.md) | 实机收发管理请求和应答 |
| ✅ 虚拟机生命周期 | [R175z1](records/2026-12-27-r175z1.md) | 创建、运行、停止并回收来宾资源 |
| ✅ 独立 ELF 来宾 | [R176g](records/2026-12-27-r176g.md) | 加载静态 AArch64 程序并执行 |
| ✅ FreeRTOS 来宾 | [R176j](records/2026-12-27-r176j.md) | 启动实时系统并执行任务 |
| ✅ Linux 来宾 | [R176p1](records/2026-12-27-r176p1.md) | 通过原厂 Gunyah 启动 arm64 Linux |
| ✅ 来宾命令执行 | [R176q1](records/2026-12-27-r176q1.md) | 通过共享内存提交命令并取回输出 |
| ✅ 双核 Linux 来宾 | [R176t](records/2026-12-27-r176t.md) | 两颗虚拟 CPU 均运行在 EL1 |
| ✅ 虚拟中断与定时器 | [R176w1](records/2026-12-28-r176w1.md) | 验证虚拟 CPU 唤醒和 Linux 高精度定时器 |

### 电池与休眠

| 已完成功能 | 完成版本 | 实测范围 |
| --- | --- | --- |
| ✅ 温控设置保存 | [R38](records/2026-12-24-r38-r39.md) | Hephaestus Thermal 保存阈值，重启后恢复 |
| ✅ PD 小电流维持 | [R68b](records/2026-12-24-r68.md) | 原装 PPS 供电下电池仍充入约 0.1 A，未确认物理隔离 |
| ✅ 切换电池供电 | [R162](records/2026-12-26-r162.md) | 拔线后识别外部电源断开并报告放电电流 |
| ✅ 独立 GPU 测温 | [R163](records/2026-12-26-r163.md) | 使用 GPUSS TSENS5，CPU 和 GPU 可分别设置温控阈值 |
| ✅ 苹果菜单睡眠 | [R170](records/2026-12-27-r170.md) | 验证系统的睡眠请求可以关闭内屏并恢复显示 |
| ✅ 低电量模式 | [R170b](records/2026-12-27-r170.md) | 开启后内屏切至 60 Hz 并调整 CPU 频率上限 |
| ✅ 系统定时休眠 | [R175s](records/2026-12-27-r175s.md) | 验证 WFI 和 SS3 定时进入与返回 |
| ✅ 休眠驻留计量 | [R177h2](records/2026-12-28-r177h2.md) | 在内核休眠窗口单独测量各子系统驻留时间 |
| ✅ 取消已退出应用的休眠等待 | [R177k](records/2026-12-28-r177k.md) | 对照测试中，提前注销时的等待从 30.005 秒降至 1.102 秒 |
| ✅ 释放音频启动带宽 | [R177l](records/2026-12-28-r177l.md) | ADSP 接管后撤销启动时独占的 LP0 请求 |
| ✅ 离电混合负载采样 | [R177p](records/2026-12-28-r177p.md) | 57 秒内读取 12 次，电池端折算 1.79–8.48 W，包含重复读数 |

## 仍在开发

| 功能 | 当前进度 | 待验收 |
| --- | --- | --- |
| 内屏唤醒 | 两路 DSI 和 VSync 均有计数，九轮恢复无欠载 | 用光学录制确认无瞬时闪屏，补测旋转响应 |
| 桌面分层 | 已用硬件光标，四层自检通过 | 普通应用自动拆层，以及与双屏同时运行 |
| 外屏兼容 | 直连 DP 已验 4K 120 Hz，HDMI 扩展坞能读到显示信息 | HDMI 出图、DSC 输出、带屏冷启动和高负载移窗 |
| Wi-Fi | 重复开启可保留连接，休眠后仍有短暂断链 | 排查原因码 6 和唤醒后首轮路由失败 |
| 蓝牙 | 冷启动、扫描及睡眠应答有实测 | 更多键鼠配对、断连重连和唤醒测试 |
| 摄像头 | 两颗传感器均能传回内部彩条 | 镜头实景、图像处理与系统相机应用 |
| 端侧推理 | 两项默认 MLModel 短测已超过 CPU | 独立 llama.cpp 八步解码在 [R175r](records/2026-12-27-r175r.md) 实测 16.46 tok/s，CPU 为 23.89 tok/s，仍需提速 |
| 虚拟化 | 原厂 Gunyah 管理物理 EL2，macOS 与 Linux 来宾运行在 EL1 | 原生 Hypervisor.framework 和嵌套 EL2 尚未打通 |
| GPU 省电 | 恢复表、停流和启动计时均已验证 | 仍保留最后一路持电请求，GX 自动断电未验证 |
| 系统休眠 | 测试内核设为 12 秒自动唤醒。三轮 SS3 的处理器子系统驻留占内核采样窗口的 99.26% | 无定时器长时间休眠，以及实体键与霍尔唤醒 |
| 电池续航 | 已采集离电混合负载读数 | 受控亮屏、息屏、整机休眠的耗电与续航对比 |
| iPadOS | 保留板级配置 | 尚未在本机验证启动 |

详细进度见 [TODO](TODO.md) 和 [18 个移植模块](porting.toml)。早期基准和版本说明已移至[历史记录](docs/validation-history.md)。

## 源码导航

| 模块 | 源码与文档 |
| --- | --- |
| 板级配置 | [board.toml](board.toml) · [内核配置](configs/) · [UFS](package/BaldurUfs/) · [平台通信与电源](package/BaldurPlatformIpc/) |
| 计算 | [CPU 与 Gunyah](package/BaldurArmCpu/) · [A840](package/BaldurA840/) · [NativeMetal 构建](scripts/build-baldur-native-metal.py) · [图形测试](scripts/baldur-metal-check.mm) |
| 屏幕与外设 | [DPU](package/BaldurDpuDisplay/) · [触控](package/BaldurTouch/) · [USB-C、DP 与电池](package/BaldurUsbDp/) · [无线](package/BaldurWireless/) |
| 多媒体 | [视频](package/BaldurVideo/) · [音频](package/BaldurAudio/) · [相机](package/BaldurCamera/) |
| 模型推理 | [ANE 接口](package/BaldurANE/) · [CDSP](package/BaldurCdsp/) · [HTP 算子](package/BaldurHTP/) |

## 使用与诊断

### 显示诊断

建议进桌面后再接外屏。长边接 DisplayPort，短边接键鼠扩展坞。在「系统设置 → 显示器」核对模式，并查看内屏扫描和外屏状态。

```sh
sysctl hw.baldur_dpu_dfps_status hw.baldur_disp_standby_audit
ioreg -r -n IOResources -d 1 -l | grep -E 'BaldurDP(State|Generation|BaseEDID)|BaldurSoCCPPan'
```

`edid-valid` 只表示读取了显示器信息。实际出图、输入刷新率与应用渲染帧率需要分别验证。[外屏测试方法](records/2026-12-24-r54.md)记录了核对步骤。

### Hephaestus Thermal

在构建 Mac 上执行 `sh scripts/build-hephaestus-thermal.sh "$PWD/out"`，将生成的应用复制到平板的 `/Applications/`。面板可分别设置 CPU 与 GPU 的温控阈值，保存时需要管理员授权。传感器来源和阈值范围见 [R163](records/2026-12-26-r163.md)。

```sh
tool="/Applications/Hephaestus Thermal.app/Contents/MacOS/HephaestusThermal"
"$tool" status
```

### PD 快充自动旁路

Hephaestus Thermal 1.2 支持在 PD 供电时降低电池充电电流。默认只监测。用原装 PPS 充电器实测电池仍充入约 0.1 A，系统可能继续显示充电图标。[R68b](records/2026-12-24-r68.md) 记录了接入、退出和恢复过程。

<details>
<summary>温控和 PD 命令行选项</summary>

上面的 `tool` 变量在同一个终端中有效。按需选择一项操作。

| 操作 | 命令 |
| --- | --- |
| 保存 CPU 与 GPU 阈值示例 | `sudo "$tool" set 68 70` |
| 恢复温控默认值 | `sudo "$tool" reset` |
| 启用小电流维持 | `sudo "$tool" pd-on` |
| 关闭并恢复原充电上限 | `sudo "$tool" pd-off` |

PD 设置独立保存，温控重置不会将它关闭。开机任务为 `/Library/LaunchDaemons/io.github.pipigaui.hephaestus.pd.plist`。卸载前先关闭 PD 开关并确认恢复。

</details>

## 配置与构建

本板使用 UniXNU Format 2 和 [XNU 12377.121.6](unixnu.lock)。两种布局不能混用，写入前请核对分区表并备份。

| 系统 | 构建目标 | 内核配置 | 目标分区 |
| --- | --- | --- | --- |
| macOS 27.3，当前实机系统 | `macos-27.3-26C5035r` | [baldur_macos_defconfig](configs/baldur_macos_defconfig) | `userdata` |
| iPadOS 27.0.1，未验启动 | `ipados-27.0.1-24A446` | [baldur_ipados27_defconfig](configs/baldur_ipados27_defconfig) | `unixnu` |

macOS 配置通过 `BALDUR_VM16K=1` 使用 16 KiB 逻辑页和 4 KiB 硬件页表。构建时显式指定系统，核对最终内核和打包参数。测试机使用的 2.0.12.043 固件与[早期硬件档案](device/host-probe-20261220.txt)中 2.0.12.088 的哈希不能混用。

### 检查配置

默认分支 [device/baldur](https://github.com/PiPiGaui/UniXNU-baldur/tree/device/baldur) 直接放置板级文件，完整框架在 [main](https://github.com/PiPiGaui/UniXNU-baldur/tree/main)。以下命令在设备仓库根目录执行，使用 Python 3.11 或更新版本。将框架及其子模块放在相邻的 `../UniXNU`，将 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium/tree/08e225dcf92bf954fae48ac6eda3d2d572191d12) 及其子模块放在 `../uefi-baldur`。

```sh
python3 tools/ci_audit.py
python3 ../UniXNU/scripts/porting-record.py check --device .
python3 ../UniXNU/unixnu status --json --os macos-27.3-26C5035r -D .
bash scripts/package.sh --dry-run --os macos --gpu-backend native --unixnu ../UniXNU --uefi ../uefi-baldur
```

### macOS 打包入口

`--dry-run` 只预览构建命令。按[构建指南](https://unixnu.com/zh/building)和[固件清单](proprietary-files.txt)准备系统输入与本地参数。触控和音频所需文件见[固件工具](scripts/inject-baldur-firmware.py)，放入 `.cache/firmware/`。实际打包时移除 `--dry-run`。依赖和 Data 初始化见[打包工作流](.github/workflows/package.yml)。

<details>
<summary>兼容图形后端与硬件限制</summary>

旧版 Metal 转译后端使用单独的构建参数。

```sh
python3 scripts/stage-baldur-a840-mesa.py --unixnu ../UniXNU
bash scripts/package.sh --os macos --gpu-backend m2v --unixnu ../UniXNU --uefi ../uefi-baldur
```

- TLMM 实测基址为 `0x0F100000`。访问厂商设备树中的 `0x0F000000` 可能导致复位。显示时钟开启前不要读取 MDSS `0x09800000`。
- 保留[开源 UEFI 覆盖层](firmware/)，以免关闭屏幕扫描时钟。帧缓冲使用 write-combine 映射。
- 原生图形早期验证请参阅 [R55](records/2026-12-24-r55.md) 和 [R56 双驱动菜单](records/2026-12-24-r56-r57.md)。

</details>

## 协作与来源

提交问题时，请带上设备型号、固件版本、框架和设备仓库提交、启动参数以及已去除个人信息的日志。板级改动请按[适配记录规范](https://unixnu.com/zh/porting/records)更新对应模块，注明主机检查与实机验收的范围。

感谢 [UniXNU](https://github.com/UniXNU/UniXNU) 和 [NativeMetal](https://github.com/UniXNU/NativeMetal) 的开发者。本分支保留了 [buhuisi 的 Y700 五代移植](https://github.com/buhuisi/UniXNU-baldur)的提交历史。部分平台及外设代码源自 [Wuji](https://github.com/K1ym/UniXNU-wuji)，沿用原有许可和署名。

同平台适配与首页编排参考 [Iceland](https://github.com/zhangxucheng018/UniXNU-iceland)，图形和性能验证参考 [Caihong](https://github.com/breezeczz/UniXNU-caihong) 与 [Sheng](https://github.com/UniXNU/UniXNU-sheng)，充电策略参考 [tb323fu-linux](https://github.com/joonhoekim/tb323fu-linux)。早期设计见 [M2](docs/M2-CONTRACT.md)、[M3](docs/M3-CONTRACT.md) 和 [M4](docs/M4-CONTRACT.md)。

## English

UniXNU-baldur is an experimental macOS 27.3 port for the Lenovo Legion Tab Y700 Gen 5 (TB323FU). The [feature checklist](#功能清单) links each tested feature to its verification build. See [open work](#仍在开发) before using it on a device.

**Last device test**　[R177p](records/2026-12-28-r177p.md) verified five AHB timeout settings and the CX timer seed. All four sleep cycles resumed. Wi-Fi recovered automatically after a failed route check on the fourth cycle. Battery samples cover a short mixed workload. GX power collapse and full battery life remain unverified.

**The tested macOS layout overwrites Android userdata.** Review the [build instructions](#配置与构建), [board configuration](board.toml) and [firmware list](proprietary-files.txt) first.
