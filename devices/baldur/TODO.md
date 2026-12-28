# Y700 五代适配待办

**当前状态 · 2026-12-28**　[R177p](records/2026-12-28-r177p.md) A840 五路 AHB 超时和 CX 初值通过 73 次采样核对，GX 自动断电未验证。四轮休眠都唤醒，第四轮首次查路由失败，稍后自动恢复。已采电池供电下的混合负载读数，续航未测。

## R177p 后续

- 查 Wi-Fi 唤醒时 reason=6 来自本地还是接入点，分别记录关联、默认路由和第一轮收发恢复的时间。保留第四轮首次检查失败。
- 在不撤最后一路 GPU 持电请求的前提下继续核对 GX 断电条件。检查 DRV2 与共享晶振请求、蓝牙 HIDProfile 等待和音频 out_late。
- 在可操作实机时验证按键与霍尔唤醒、无定时器长时离电休眠、电池续航、真实相机画面和光学闪屏。

**R177o1 基线**　[R177o1](records/2026-12-28-r177o1.md) 修复重复开启 Wi-Fi 清空连接的问题。四轮休眠后 SSH 都可用，16 次收发检查全部成功。其中三轮曾短暂断链并自动重新加入。另做六次重复开启，连接都保留。

**R177n 基线**　[R177n](records/2026-12-28-r177n.md) A840 非上下文初始化 51 项已与本机原厂驱动对齐，休眠前后 2208 个值全部相符。四次定时休眠均唤醒，Wi-Fi 仍需手动重连。CX_MISC 计数 73 次均读零。GX 断电和离电续航未验证。

**R177m 基线**　[R177m](records/2026-12-28-r177m.md) 按本机原厂驱动校准 A840 休眠恢复表，把末条保护规则写回第 63 号槽。休眠前后 2208 个寄存器值零差异，4 次休眠全部恢复。最后一路 GPU 供电仍保留，尚未测得 GX 断电或离电续航。

**R177l 基线**　[R177l](records/2026-12-28-r177l.md) 音频 DSP 接管后撤销专用 LP0 启动带宽，保留共享请求。7 次休眠均恢复。满电 36 秒试验中应用处理器休眠占比 99.0155%，音频和计算 DSP 均为 100%。实测充电阶段不同，SoCCP 和内存驻留也有差异。未测离电功耗。

**R177k 基线**　[R177k](records/2026-12-28-r177k.md) 修复应用注销后系统仍等满 30 秒的问题。双进程提前注销时，桌面进入后台从 30.005 秒缩至 1.102 秒。连续复测中，netbiosd 注销后 2.328 ms 完成这一阶段。15 次请求中 13 次睡眠恢复、2 次提前取消。蓝牙等待和整机功耗仍待查。

**R177j 基线**　[R177j](records/2026-12-28-r177j.md) 把板级停机移到内核休眠通知阶段，移除多余应答。常规与快速连续休眠共八轮，均恢复八核和内屏。快速复测命中一次 30.005 秒延迟，确认系统在等待已退出的 netbiosd。注销处理仍待修复。

**R177i 基线**　[R177i](records/2026-12-28-r177i.md) 内屏零散更新不再反复延长 GPU 和内存加速。接电、解锁静止桌面复测，DDR 最高频驻留从 99.1172% 降至 0.1992%。移动窗口每秒交换 165.006 次，四段前台视频交付 1,444/1,444 帧。四轮休眠都恢复，一轮入睡前等待 30 秒。离电功耗未测。

**R177h2 基线**　[R177h2](records/2026-12-28-r177h2.md) 修复息屏 AV1 首帧丢失和混合负载下的大缓冲分配失败。十次视频会话交付 2,664/2,664 帧，三轮视频、Metal、Linux 并发交付 1,080/1,080 帧。三轮 SS3 中，处理器子系统的休眠驻留占内核采样时间的 99.2653%。整机深睡和离电续航仍待验证。

**R177g 基线**　[R177g](records/2026-12-28-r177g.md) 接入 ADSP 休眠和恢复通知。四轮定时唤醒中，八次共享内存更新与本地发送均通过。唤醒后双声道静音样本播放成功。整机深睡和离电续航仍待验证。

**R177f 基线**　[R177f](records/2026-12-28-r177f.md) A840 已向 GMU 发送最低带宽策略。混合负载 55 次采样均确认 IFPC 和最低带宽功能位，四轮定时唤醒后仍保留。GX 完整断电和整机深睡尚未验证。

**R177e 基线**　[R177e](records/2026-12-28-r177e.md) 四轮定时唤醒后八核和内屏均恢复。三轮 SS3 共返回 54 次，APPS 的四组休眠和唤醒命令在各采样点均未使能。整机深睡仍待验证。

**R177d 基线**　[R177d](records/2026-12-28-r177d.md) AV1 预加载改为解码队列就绪后计时。Y700 休眠前后冷启动 24/24，另测原片非关键帧定位 708/708 和取消 354/354，均无硬件排空。

**R177c 基线**　[R177c](records/2026-12-28-r177c.md) 新增 Baldur AV1 播放器。Y700 直接读取两条 4K AV1 原片，亮屏全量定位 708/708、取消 354/354。另有四次预加载超时，已定位到硬件排空时段。

**R177b 基线**　[R177b](records/2026-12-28-r177b.md) 接电七轮休眠均唤醒。两秒检查周期比默认半秒每 12 秒平均多睡 87.543 毫秒。ADSP 启动时第 2 号 DDR 请求变为 0x21000400。整机电源域仍无新增休眠记录。

**R177a 基线**　[R177a](records/2026-12-28-r177a.md) 接电两轮 SS3 的 APSS 与 CPUCP 都各增 24 次，普通等待均为零。48 次交叉试验确认 GPU 和 MEMLAT 分别影响 DDR 第 9、1 号请求。整机电源域仍无新增休眠记录。

**R177 基线**　[R177](records/2026-12-28-r177.md) CPUCP 确认接电休眠确实进入 SS3。5、12、60 秒三轮共 154 次，普通等待两轮均为零。AOSS、CX 和 DDR 的休眠计数仍为零。

**R176z 基线**　[R176z](records/2026-12-28-r176z.md) A840 已接入 GMU 共享寄存器页。开机、两档混合负载和接电 SS3 前后共 140 次读取均确认固件应答，27 轮 Metal 共享读写零差异。GX 完整断电待验证。

**R176y 基线**　[R176y](records/2026-12-28-r176y.md) A840 的 475 MHz 档在 16 对试验中，HFI 应答快 13 对，PERF 应答快 15 对。Metal 共享读写 P50 只快 7 对，保留开机 200 MHz。两档 4K AV1 均通过 360/360 帧。

**R176x 基线**　[R176x](records/2026-12-28-r176x.md) A840 已实测切换到原厂 475 MHz GMU 档并恢复。接电 SS3 前 16 次、唤醒后 16 次通过。测试保持 GPU 供电，开机仍为 200 MHz，完整 GX 断电待验证。

**R176w1 基线**　[R176w1](records/2026-12-28-r176w1.md) Gunyah 双核 Linux 已接入代理唤醒中断，BusyBox 默认使用高精度定时器。同一高精度来宾的 64 对试验中，63 对中断更快。双核连续等待 24 次、每次 125 微秒时，含启动与回收的往返中位数从 92.32 降至 32.76 毫秒。

**R176v2 基线**　[R176v2](records/2026-12-28-r176v2.md) 后摄 S5KJNS 已支持 4080×3072 RAW10 内部彩条。17 次 CoreMedia 采集中，后摄 1734 帧合计 30.060 帧/秒，前摄 738 帧合计 30.260 帧/秒。SS3 唤醒后可切换。实景和系统相机仍待接入。

**R176u1 基线**　[R176u1](records/2026-12-28-r176u1.md) A840 启动档位表与带宽表传输核对通过。三轮息屏唤醒和混合负载共 85 次，TCS1 的 GX 档位编码均与请求一致。GMU 内部表未读到有效行数，完整 GX 断电仍待验证。

**R176t 基线**　[R176t](records/2026-12-27-r176t.md) 原厂 Gunyah 双核 Linux 实机通过。158 次启动中双核 101 次、单核 57 次，全部回收。双进程计算 42 组中双核快 41 组。物理 EL2 仍由 Gunyah 管理。

**R176s 基线**　[R176s](records/2026-12-27-r176s.md) 定位到 4K AV1 片段的 MP4 依赖标志问题。平板工具为每条片修正 90 个字节，保留原片。修正副本通过全部 708 次非关键帧直接定位和 354 次取消。

**R176r 基线**　[R176r](records/2026-12-27-r176r.md) 4K AV1 播放器首帧后的最长间隔从约 1.25 秒降到 89.703–96.290 毫秒。四轮共 1440 帧，48 个顺放定位目标和 24 次取消均通过。直接跳到第 17 帧仍失败。

**R176q1 基线**　[R176q1](records/2026-12-27-r176q1.md) Y700 已可通过原厂 Gunyah 执行 Linux 命令，112 次 BusyBox 和 22 次原镜像全部通过。开启内存复用后，亮屏命令往返中位数从 45.021 降至 23.051 毫秒。物理 EL2 仍由 Gunyah 管理。

**R176p1 基线**　[R176p1](records/2026-12-27-r176p1.md) Y700 通过原厂 Gunyah 实跑 Linux 6.12.41，100 次启动、子进程校验、关机和内存回收均通过，主机往返中位数 34.829 毫秒。来宾单核 EL1，物理 EL2 仍属 Gunyah。

**R176o 基线**　[R176o](records/2026-12-27-r176o.md) A840 已按原厂顺序请求六路时钟，常开域门控参数读回正确。连续三轮接电 SS3 共 72 次返回无误，14 轮 Metal 共享读写无差异。GX 完整断电待验。

**R176n 基线**　[R176n](records/2026-12-27-r176n.md) 正常重启后，主心跳标志丢失四位仍恢复成功。两轮 GPU 阶段时间戳共 18/18 一致。八路时钟中，CXO_AON 与 AHB 的使能位仍读为 0。

**R176m 基线**　[R176m](records/2026-12-27-r176m.md) FreeRTOS 来宾过滤未到期中断，自主管理页表与缓存。最终 880 次运行通过，息屏 50 对主机往返中位数由 21.894 降至 13.018 毫秒，49 对更快。

**R176l 基线**　[R176l](records/2026-12-27-r176l.md) AV1 8 位及 10 位的 4K 关键帧跳转与 1080p/4K 切换两轮共 2400 帧通过。时间戳和两平面 CRC 全部匹配。切换分辨率时需要重建会话，播放器帧率未测。

**R176k1 基线**　[R176k1](records/2026-12-27-r176k1.md) A840 三个分区在 SS3 前后共核对 2904 个恢复值，全部一致。正常重启后九个阶段时间戳完整保留，普通心跳头仍有损坏。GX 完整断电待验。

**R176j 基线**　[R176j](records/2026-12-27-r176j.md) 原厂 Gunyah 已在 Y700 启动独立的 FreeRTOS 来宾。100 轮实测共 934 次定时中断，781110 字节输出全部相符，12 次原 EL0 任务回归通过。物理 EL2 由 Gunyah 管理。

**R176i 基线**　[R176i](records/2026-12-27-r176i.md) 前摄彩条单次取流已到 900 帧，7 组 2507 帧合计 30.262 帧/秒。阻塞恢复、SS3、Metal 与 12 次来宾任务通过。A840 完整断电和系统相机仍待验证。

**R176h 基线**　[R176h](records/2026-12-27-r176h.md) 前摄传感器彩条已进入 Core Media，16 次打开共 512 帧通过。息屏来宾 50 对往返中位耗时从 17.749 ms 降到 7.065 ms，45 对更快。尚未接入系统相机。

**R176g 基线**　[R176g](records/2026-12-27-r176g.md) A840 在内屏息屏空闲后撤销带宽请求，10 次唤醒均恢复。Gunyah 实跑带可写数据与 BSS 的静态 ELF，50 次图像处理逐字节通过。GX 仍保持供电。

**R176f 基线**　[R176f](records/2026-12-27-r176f.md) Gunyah 资源管理器收包改用中断。相同分页程序 50 对测试中，主机往返中位耗时从 13.012 ms 降到 2.372 ms，49 对更快，100 份输出全部相符。A840 保持供电。

**R176e 基线**　[R176e](records/2026-12-27-r176e.md) Gunyah 来宾已支持分页和缓存。同一程序的 50 对图像输出全部相符，主机往返中位耗时由 22.587 ms 降至 13.257 ms。A840 持电时 12 次 GX 停流握手通过，完整断电待解。

**R176d 基线**　[R176d](records/2026-12-27-r176d.md) Y700 已能从命令行提交独立 AArch64 来宾程序。原厂 Gunyah 虚拟机内完成中文回传和 128×128 灰度图处理各 50 次，结果逐字节相符。XNU 仍在 EL1，未接通苹果 Hypervisor.framework。

**R176c1 基线**　[R176c1](records/2026-12-27-r176c1.md) 前摄 3264×2448 RAW10 转 640×480 YUY2 已能逐帧完成，熄屏与亮屏均通过。传感器内置彩条累计 768 帧，组内输出速率 30.245 帧/秒。A840 持电时通过主机侧计数器刷新。

**R176b 基线**　[R176b](records/2026-12-27-r176b.md) Gunyah 的 EL1 来宾在 SS3 前后共 100 次正确收到虚拟定时器中断并返回。前摄红绿蓝和彩条 12 组共 384 帧验证了 RGGB，取流 30.261 帧/秒，每组转换一帧。已确认 A840 固件会检查隔离和计数器刷新条件，GX 仍保持供电。

**R176a1 基线**　[R176a1](records/2026-12-27-r176a1.md) 前摄 3264×2448 RAW10 双缓冲通过 14 组连续 32 帧测试，取流平均 30.263 帧/秒，覆盖亮屏、熄屏和 SS3 唤醒。每组将缓冲 0 的第 31 帧转 YUY2 并与 NV12 交叉检验。信号来自传感器内置彩条，实景和相机应用待测。

**R176 基线**　[R176](records/2026-12-27-r176.md) Y700 的 Gunyah 内置来宾通过 100/100 轮用户态计算和虚拟定时器检查，其中 49 轮在 SS3 后完成。每轮核对 1024 字、两次系统调用和资源回收。物理 EL2 仍由 Gunyah 管理。

**R175z1 基线**　[R175z1](records/2026-12-27-r175z1.md) Gunyah 在 Y700 上实际运行了 14 次内置单核 EL1 来宾，含 SS3 唤醒后 3 次。结果和资源回收均通过。4K AV1 8 位、10 位各完成 360 帧和 1800 帧硬解，零丢帧。Hypervisor.framework 仍未可用。

**R175y 基线**　[R175y](records/2026-12-27-r175y.md) Y700 前摄传感器内置彩条通过 14/14 次 RAW10 取流检查，覆盖亮屏、熄屏与 SS3 恢复。实景、后摄和 macOS 相机应用尚未验收。

**R175x 基线**　[R175x](records/2026-12-27-r175x.md) Y700 已从 Gunyah 资源管理器读到本机 VMID 3。动态分配和归还来宾 ID 通过 14/14 次，含 SS3 恢复后 3 次。尚未运行来宾指令。

**R175w 基线**　[R175w](records/2026-12-27-r175w.md) Y700 上的 XNU 已实测运行在 EL1，识别出 Gunyah v1 和资源管理器的收发队列，尚未启动来宾。前摄接收端时钟、硬件版本读取和 CSID 复位应答通过，尚未采集图像。

**R175v 基线**　[R175v](records/2026-12-27-r175v.md) Y700 前摄 GC08A8 亮屏、熄屏各 6 次完整写入并读回 3264×2448 四通道配置。传感器保持待机，尚未取得图像。

**R175u 基线**　[R175u](records/2026-12-27-r175u.md) Y700 试验内核直接使用 SS3，定时 12 秒和 90 秒均能唤醒，8 核、SSH、165 Hz 内屏和 Metal 恢复。AV1 8 位和 10 位 1080p 硬解通过。USB 空端口熄屏时每次主中断对应的辅助轮询由 3 次降至 2 次。GPU 空闲检查通过，仍保留供电。

**R175t 基线**　[R175t](records/2026-12-27-r175t.md) GPU 供电保持对照通过。专用轮询内核释放供电请求后重启一次，最后阶段标记为 a8404002，尚未确认 GX 断电。实机已恢复 R175t4 动态调频和中断，保留供电。8 秒定时休眠后 8 核、SSH、165 Hz 内屏和 Metal 全部恢复。

**R175s 基线**　[R175s](records/2026-12-27-r175s.md) Y700 试验内核 R175s4 完成 1 次 WFI 和 3 次 SS3 定时休眠，8 核、SSH、165 Hz 内屏均恢复。系统累计补回约 36.024 秒。蓝牙休眠应答由 28 秒超时恢复到 1512–1516 毫秒。GPU 释放试验曾导致一次重启，日常保持供电。整机功耗和按键唤醒待测。

**R175r 基线**　[R175r](records/2026-12-27-r175r.md) Y700 的 CoreML 28 层 3B 推理共用 196 个 LUT4 矩阵。正式服务八步解码 2.01 tok/s，另测十六步 1.92 tok/s。默认 MLModel 轮换输入的 MLP 24/24、LM 头 6/6 轮快于 CPU。独立 GGUF 短提示仍比 CPU 慢。

**R175q 基线**　[R175q](records/2026-12-27-r175q.md) Y700 独立 ggml-hexagon 的 3B Q4_0 连续投影开始在四线程基准中超过 CPU。16 词元平均 17.69 对 12.13 tok/s，64 词元 17.55 对 13.17。九词元内容相同，短提示八步解码仍慢于 CPU。

**R175p 基线**　[R175p](records/2026-12-27-r175p.md) 已刷入 R175p。12 组 CDSP 交替释放零故障，五次连续内屏唤醒均恢复 165 Hz，首个旋转窗口 p50 为 1087–1136 µs。默认 MLModel 固定输入下 MLP 赢 32/32、LM 头赢 4/4 轮，变动输入仍有 MLP 慢轮。全 28 层混合推理为 1.37 tok/s。

**R175o 基线**　[R175o](records/2026-12-27-r175o.md) 独立 llama.cpp 已通过上游 ggml-hexagon 调度 Y700 的 HTP0。九词元与 CPU 完全相同。四线程 tg16 三轮平均混合 7.27、CPU 14.01 tok/s。196 个投影矩阵驻留，KV 和注意力仍走 CPU。

**R175n 基线**　[R175n](records/2026-12-27-r175n.md) Y700 独立 llama.cpp 的 196 个 Q4_0 矩阵已驻留，九词元输出和 CPU 完全一致。八步混合解码从 R175m 的 0.55 提高到 7.35 和 7.62 tok/s，CPU 同轮为 12.21 和 14.59 tok/s。权重准备另耗 2956 和 669 ms。

**R175m 基线**　[R175m](records/2026-12-27-r175m.md) Y700 电池自动调度下，直接用系统默认 MLModel 加载，应用无需指定设备。TestMlp256 比 CPUOnly 快 120/120 轮，独立 3B LM 头快 36/36 轮，逐轮加速比中位数为 2.02× 和 1.54×。强制交流调度及内存高档时 MLP 赢 28/32 轮。整模型仍为混合推理。

**R175l 基线**　[R175l](records/2026-12-27-r175l.md) 在原版 MLModel 和同一配对程序下，Y700 独立 LM 头合计赢 23/24 轮，TestMlp256 赢 30/32 轮。系统可提前分配四个新临时表面，未缓存输出。快速 CPU 轮次和开机负载下仍会落后。

**R175j 基线**　[R175j](records/2026-12-27-r175j.md) Y700 的 ANE 短请求已用共享队列直接收发，8016 次转发无错误或超时。开机负载回落后，默认 MLModel 的 LM 头赢 11/12 轮，TestMlp256 用时 167 µs，CPU 为 139 µs。

**R175i 基线**　[R175i](records/2026-12-27-r175i.md) 独立 LM 头在系统 CoreML 下、TestMlp256 在可选 BaldurANESession 下各赢得全部 24 轮对比（固定和轮换输入各 12 轮），轮换输入时的配对加速中位数分别为 1.44×、1.81×。系统默认 MLModel 的 MLP 仍慢于 CPU。

**R175h 基线**　[R175h](records/2026-12-27-r175h.md) Y700 的稀疏 MLP 已连续在 HVX 上运行，440 次预测共发起 5 次 FastRPC。独立 LM 头固定输入六轮均快于 CPU，改换输入后十轮赢八轮。TestMlp256 仍慢于 CPU。

**R175g 基线**　[R175g](records/2026-12-27-r175g.md) Y700 在 HTP 上直接读取已有 FP16 权重页，LM 头每次从 16 个分块降至 8 个。Llama 3.2 3B 全 28 层平均解码 781.3 ms/步，九个词元与 M4 Max 一致。独立 LM 头六轮中两轮快于 CPU，MLP 仍落后。

**R175f 基线**　[R175f](records/2026-12-27-r175f.md) Y700 内屏十次唤醒均恢复 165 Hz，双路状态回读正常，连续两帧无欠载。独立 llama.cpp 经 libcdsprpc 调用 v81，九词元与 CPU 一致，短基准仍慢于 CPU。

**R175d 基线**　[R175d](records/2026-12-27-r175d.md) 在 Y700 上以 HVX 直接查表执行 LUT4，复用分组注意力的 KV，三层 MLP 合并为一次 FastRPC。Llama 3.2 3B 全 28 层正式服务平均每词元 1059.5 ms，较 R175c 快约 6.6 倍，九个 ID 与 M4 Max ANE 一致。独立 LM 头和 MLP 热跑仍慢于 CPU。

**R175c 基线**　[R175c](records/2026-12-27-r175c.md) 在 Y700 上经 CoreML、BaldurANE 和 Hexagon HTP v81 跑通了 Llama 3.2 3B 全 28 层。生成的 9 个词元与 M4 Max ANE 逐个相同，开头为 ` Paris. The capital of France is`。八路 HVX 配合按需读取 KV，解码平均 6986.0 ms。仍有 CPU 算子，尚未达到加速目标。

**R175b 基线**　[R175b](records/2026-12-27-r175b.md) 在 TB323FU 上实测 3B `lm_head`，CoreML 从 Hexagon HTP v81 读回 `argmax=64205 val=1.2881`，与 M4 Max ANE 基线一致。单核热跑 685.21 和 602.29 ms，CPU 对照 622.85 ms、1.2891。两版内核各完成 12 轮 CDSP 交替释放测试。开机自动启用的服务空闲 5 秒归还 HTP。全 28 层生成与内屏唤醒仍在验证，双 DSI 状态 bit 13 仍有残留。

**R175a 基线 · 2026-12-27**　真机在 [R173](records/2026-12-27-r173.md)（R173k 内层运行 `kern.uuid` `69750F20-CDEF-33D3-9724-11B45BFE010F`，完整 3 属性 AVB2 `30a0e389`，`UNXNFAT1` 余量 `267,352 B`，`hw.pagesize=16384`）在线内核之上已完成 **[R175a](records/2026-12-27-r175a.md) 真实 3B 大模型（Llama-3.2-3B）CoreML→ANE→Hexagon HTP v81 硬件实测、HVX-128B 归约缺陷根治与 R175 内核根因取证**（零重启部署 `/Library/UniXNU/baldur-aned` SHA `0d66c1b4` + `/usr/local/lib/hexagon/libbaldur_htp_skel.so` SHA `81e11c96`）：捕获并根治 `package/BaldurHTP/kernels.c:97` `for(int r=64; r; r>>=1)` 对 32 位 `float` 误做 `r=2/1` 字节旋转导致真实权重炸飞 `±65504.0` 的严重硬件缺陷（修正为 `r >= 4` 并按 QuRT ELF ABI 重编），扩展 `BaldurANE` 支持紧凑 LUT4、`state`、多函数、`FAST DISK LOAD`（`752 MiB` 权重 ~0.2 s 直读）、分块零拷贝 DMA GEMM 与批量多头 `Matmul`。Y700 真机实测 3B `lm_head`（`752 MiB`, `8 × [16032, 3072]`, 128,256 词表）100% 落真 Hexagon HTP v81 硅片（`ran_on_htp=1`, 0 CPU 回退，热缓存加载 `186.1 ms`，单 HVX 核 `967.94 ms` 接近 8 核 ARM CPU `725.78 ms`，`OUT[0..3]` 与 FP32 真值精确对齐至 **`≤ 0.0001–0.0002`**，112/112 FastRPC 零错，`gfsr=0x0`）；14 层 `chunk01`（98 个 LUT4 投影）通过 `VALIDATE(0x11)` 全部 1,012/1,159 FP16 算子。同时真机止闪（临时 `hw.baldur_disp_standby_mode=0`）并完成 R175 内核两项 P0 根因取证（`BaldurDpu13.cpp` 唤醒 `0x29`/`VID_EN` 顺序闪屏 + `BaldurCdspPas.cpp` `session_close` UAF）。下一步 **R175**：① 内核刷机根治闪屏（恢复默认 `standby_mode=3`）+ `BaldurCdspPas.cpp` UAF（恢复 5 s 空闲释放）+ 合入 `BaldurVirtAne` OOL 修复；② 补齐 `lm_head` `8.09 MiB` `IOSurface` 写回步幅偏移 + `multiprocedure/ane_mil_model` 多函数分发跑通全 28 层 3B 端到端吐字；③ `BaldurHTP` 多核 HVX 池（`workers=1 → 4..8`）+ 原生 Q4/LUT4 算子 + 整图单 RPC 批处理（4×~8× 提速）与 Track A `llama.cpp`/`ggml-hexagon` v81 实测。

**基线 · R174**　[R174](records/2026-12-27-r174.md)（零重启部署 `/Library/UniXNU/baldur-aned` SHA `3a6446f6` + `/Library/LaunchDaemons/com.baldur.aned.plist` 开机自启）：实现 `_ANEVirtualClient` Selector `0x11`、E5RT MIL 步幅/缓存直载、`board=0x110 / arch=h16g/h16c`、JSON `modelAttributes` 回写与 `rpcmem_alloc` 零拷贝 DMA；实测 Xcode 标准 3 层 FP16 MLP+ReLU `TestMlp256.mlmodelc` 5/5 算子 0 回退直落 Hexagon HTP v81（`8,192/8,192 max_abs_err=0.000000`, `32.7–33.2 ms`, `ran_on_htp=1`）及 `com.baldur.aned` 与 `htp-smoke` 双轨共存。

**基线 · R173**　[R173](records/2026-12-27-r173.md)（R173k 内层运行 `kern.uuid` `69750F20-CDEF-33D3-9724-11B45BFE010F`，完整 3 属性 AVB2 `30a0e389`，`UNXNFAT1` 余量 `267,352 B`，`hw.pagesize=16384`，`/usr/local/lib/libcdsprpc.dylib` SHA `398a7f7b`，`/usr/local/lib/hexagon/libbaldur_htp_skel.so` SHA `5d7f147f`）。R173（R173f → R173h → R173i → R173j → R173k）历史性达成 **SM8850P Hexagon HTP v81 NPU 双轨硬件首通**（共享 IPCC SPI 246 + PAS 37/18 + `compute-cb@1` `bank=74` + 只读 LUN 4 `dsp_b` 4 ms 加载 `fastrpc_shell_unsigned_3` + 20 ms 无签名 UserPD + 0.38 ms 零拷贝 `FASTRPC_MAP_FD`），首通 `cdsp-smoke`、`htp-smoke`、`baldur-ane-e2e` 与 `baldur-hvx-bench`，同步修复 `BaldurVirtAne` >4 KiB OOL 溢出。

**基线 · R172**　[R172](records/2026-12-27-r172.md)（R172c 内层运行 `kern.uuid` `1AF79F24-A7A4-35CD-9EE1-2CD310A0BB2F`，完整 3 属性 AVB2 `810d8ad9`，`UNXNFAT1` 余量 `302,639 B`，`hw.pagesize=16384`，`/Library/UniXNU/baldur-powerd` SHA `676b5fb0`，`/Library/UniXNU/baldur-rotate` SHA `bc8dac96`，`BaldurNativeMetal.bundle` SHA `ee2883fc`）。R172（R172 → R172b 根治 WC `bzero`/`dc zva` 崩溃 → R172c 默认化晋升）落地四大底层续航突破：① **SM8850P 双 DSI 真硬件关屏 Stage 1D 默认开启（`hw.baldur_disp_standby_mode=3`）**：息屏通过 `0xD0070000` WC DMA 发原厂 LP DCS `0x28/0x10`、停 `INTF2→INTF1` 与双 DSI、门控全部 9 路 `DISP_CC` 叶子分支（`0x08000001→0x88000000`, `gated=0x8ff, run=0, misc=0x10`），跨 R172b+R172c 实测 **7/7 轮息屏/唤醒、28/28 条 LP DCS、5/5 轮 9 路关钟/复钟与 Patch `0065` LPM `60→120→关屏→60→165 Hz` 闭环零故障零欠载（`ur=0/0`, `fsr=400`, Wi-Fi 唤醒 `0%` 丢包）**；② **开机默认 7 核 PSCI C4（`0xFE`）**：实机累计 **`324,047 / 324,047` 次 CPU 1..7 零错误 C4 断电**；③ **`BaldurSleep` Phase 1 就绪**：`0024-baldur-platform-sleep.patch` + `ArmCpuSleep` + `BaldurSleep`（`notifier=1 pon_apid=465 hall=1`，默认 `platform-sleep=0` 保留 `0023` 按需息屏）；④ **Adreno 840 GMU IFPC Phase 1 开机武装**：`boot=1 pwrup=1`（HFI `IFPC=9` ACK、1,852 B `pwrup_reglist`、AO 计数器与影子 `RPTR` 全通），默认安全钉住 GX ON（`hw.baldur_gpu_ifpc=0`），动态放开 GX 塌陷触发 panic 转后续抓串口 PC/ESR 根治。

**基线 · R171**　[R171](records/2026-12-27-r171.md)（内层运行 `kern.uuid` `DFE8DE24-FA87-3A45-A273-F2779449BF74`，完整 3 属性 AVB2 `77a9469c`，`UNXNFAT1` 余量 `316,883 B`，`hw.pagesize=16384`，`/Library/UniXNU/baldur-powerd` SHA `676b5fb0`，`/Library/UniXNU/baldur-rotate` SHA `bc8dac96`，`BaldurNativeMetal.bundle` SHA `ee2883fc`）。R171 基于整夜 `CurrentPowerlog` 取证落地四大续航突破：① **旁路充电 `<50%` 正常快充**：新增 `hw.baldur_pd_min_pct=50`（带 2% 迟滞，息屏 `<80%` 自动快充），实测 55% 稳态旁路、切 `60` 秒回 `fcc_ua=4310000` 全速快充；② **全链路息屏减耗**：内屏息屏物理降频 `30 Hz`（`vt=13600, ur=0/0`，Normal `165 Hz` 与 LPM `60→30→60→165 Hz` 精准闭环）、GPU 息屏 `bw=0`（`0 KBps, 0 错`）、挂通 UFS 4.1 Auto-Hibern8、Wi-Fi 动态 802.11 PS ON/OFF + 180 s GARP、蓝牙 LE 占空比限制、触控 0 Hz 等待 + QUP4 关钟、SoCCP 200 ms / USB 1 Hz / 音频 30 s 降唤醒，全 7 核 C4 `0xFE` 默认化；③ **相册/媒体分析治本**：`AGXAccelerator` 放行 `mediaanalysisd`/`photoanalysisd`/`Photos` 走 Adreno 840 Metal GPU，`baldur-powerd` 经零 CPU `hw.baldur_pm_wait` 实现离电息屏 20 s 自动冻结、亮屏/插电秒解冻，并关闭离电 `tcpkeepalive`；④ **R172 硬件关屏基线已采获**：`hw.baldur_disp_standby_audit` 完整读回 `DISP_CC` / `DSI0+1` / `INTF1+2` 寄存器快照。

**基线 · R170 / R170b**　[R170 / R170b](records/2026-12-27-r170.md)（内层运行 `kern.uuid` `40D5AD8E-A3B5-3ACB-BE15-A83E4F6EA3D2`，完整 3 属性 AVB2 `e46a3c62`，`UNXNFAT1` 余量 `317,906 B`，`hw.pagesize=16384`，`/Library/UniXNU/baldur-powerd` SHA `d0f5ac0a`，`BaldurNativeMetal.bundle` SHA `ee2883fc`，`/Library/UniXNU/baldur-rotate` SHA `2a8021a9`）。R170/R170b 全面落地续航与电源体验五大突破：① **硬件软关机就绪**：`ArmCpu` 接入 `PSCI_SYSTEM_OFF (0x84000008)`（`hw.baldur_poweroff_ready=1`、`BaldurBootPowerOffReady=1`，回退 `baldur-poweroff=0`）；② **修复苹果菜单「睡眠」与 `pmset sleepnow` 不息屏**：`0023-baldur-demand-sleep-hook.patch` 挂接 `IOPMrootDomain::privateSleepSystem()` + 零轮询 `/Library/UniXNU/baldur-powerd`（`0.0% CPU`），实测 `pmset sleepnow` 返 **`exit_code=0`** 并瞬间息屏（`sleep_req=258`，只读 `sysctl -a` 零阻塞）；③ **物理电源键状态机**（`baldur-pwr-btn=1`）：短按 `<1.3 s` 无 tickle 锁屏+息屏，长按 `≥1.3 s` 弹原生关机/重启对话框，息屏再按直唤锁屏；④ **深度息屏节能**：自动 `165→60 Hz`（`ur=0/0`，唤醒自动无闪恢复 `165 Hz`）、自动开启 Prime CPU6/7 单核 PSCI C4（实机 `89,811+` 次 `errors=0`，严禁 CL5/SS3）、CPU OPP0 `384/768 MHz`（`1000 ms` 轮询）、GPU `160 MHz`（`500 ms` 静默）、DDR `547/282 MHz`（`floor=0`）、USB 40 Hz、触控/按键降频、电池 `powerd` 30 s 节流、`pmset -b powernap 0` 及 Wave64 #58 防误唤醒；⑤ **真省电模式（`kern.unixnu_power_mode=1`）**：自动 `165↔60 Hz`（`meas=59.877 / 163.666 Hz`, `ur=0/0`）、CPU 50%/65% 硬上限（实测 `1901 / 2746 / 3648 MHz`）、GPU `≤646 MHz` + 配对带宽、DDR 动态不锁 5333、C4 自动开启。

**基线 · R169 / R169b**　[R169 / R169b](records/2026-12-27-r169.md)（内层运行 `kern.uuid` `B050B589-7820-39D2-A507-DB28C03D7B17`，完整 3 属性 AVB2 `806aa670`，`UNXNFAT1` 余量 `316,658 B`，`hw.pagesize=16384`，`BaldurNativeMetal.bundle` SHA `ee2883fc`，`/Library/UniXNU/baldur-rotate` SHA `2a8021a9`）。R169 基于 64 线程 Codex Ultra 深度审计达成五大实机突破：① **Minecraft 1.21.4 光标漂移/画面冻结/背景闪烁全链路根治**：NativeMetal V2 合入 `baldur-r169-gl-a840.patch`（A840 GMEM WFI、GL 限深=2、SharedEvent 等 GPU fence、CA 165 Hz 放行），内核合入光标独立 PFN fence + 异步 DPU `IOWorkLoop` + 单寄存器 `OUT_XY` 快路径（`fast=14/21`）、GPU 加权双优先级准入（`hw.baldur_gpu_pace=1`, `max_depth=2, max_ahead=0..1`）与 USB `500 µs/1 ms` 锁相 + IRQ 唤醒，实测 `baldur-rotate` 从 `13.87/29.24 ms` 骤降至 **`1.10–1.84 ms`（`p95 1.14–1.89 ms, head16=0, head48=0`, 11,040 帧 0 失败）**；② **自动 MEMLAT 5333 MHz + Metal 显存带宽破纪录**：`hw.baldur_memlat_auto=1` 重载自动升频 `DDR 5333 / LLCC 1350 MHz`（`valid=0x7ff bad=0x0`），512 MiB Metal 拷贝带宽冲至 **`71.68 GB/s`（`+13.7%`）**、FP16 **`3,649.02 GFLOP/s`**，`panel-window` 165 Hz 稳锁 **`165.01 Hz`（`p50=6.00 ms, max=7.49 ms, 1% low=140.22 FPS, late=0`）**；③ **AC `DEFAULT` QoS 走大核**：`0022-baldur-edge-default-prime.patch` 使普通用户进程 Prime 4.608 GHz 驻留从 **`0% → 81.2%`**；④ **115–120 °C GPU 阶梯温控**（`hw.baldur_gpu_tj_step=1`）持续 1200 MHz 至 114.9 °C 并已补齐 TSENS5 通道/ch11 300 ms 瞬时 ADC 防误限；⑤ **外设与桌面体验加固**：扬声器 `baldur-audio-curve=1` 回收 `+2.25 dB` 中音量并消除 `100 ms` 唤醒延迟、蓝牙 `tb-bt-mask=2` 保护配对事件、Wi-Fi 新增 `wifi-rxtap` 与 TX 归属统计、自研纯手动召唤触控虚拟键盘 `BaldurTouchKeyboard.app` 稳定在线。

**历史基线 · 2026-12-26**　真机已通过在线 `boot_b` 更新至 [R167](records/2026-12-26-r167.md)（内层运行 `kern.uuid` `7BE13F4C-7FB9-34E0-896F-97D9C47ED3C3`，完整 3 属性 AVB2 `ad92f7e9`，`hw.pagesize=16384`，`hw.memsize=13941866496`，**Qualcomm CPUCP SCMI MEMLAT 内存/LLCC 调频 + Safari HEVC `dcap` 修复 + Iris VPU 4.0 VP9 8/10-bit 硬件解码 + Prime PSCI C4 可选浅休眠与 Weather GPU 排队拆解**）。R167 达成四大实机突破：① **SCMI MEMLAT 首次点亮并使 64 MB 内存延迟腰斩**：11/11 监视器首启全通（`phase=2 valid=0x7ff bad=0x0`、`seq` 精确 `+11` 零后台轮询），DDR 从 `547 MHz` 动态拉升至 `4780–5333 MHz`、LLCC 升至 `1211–1350 MHz`，`memlat_bench` 64 MB 随机延迟从 R166 `395.12 ns` 降至 **`202.52 ns`（`−48.7%`）**（负载下 `DDR_QOS_MOBILE` 监视器 7..10 `bad=0x780 / qos=0` 转入 R168 调优）；② **Safari HEVC `dcap` 修复与 VP9 8/10-bit 硬解全通**：实现 macOS 27.3 `dcap` / `,dca` v6 能力 RPC（`dcap12 ok12:f0`），`AVURLAsset` 对全部 `hvc1.*` 从 **`0 → 1`**，Iris VPU 4.0 实机跑通 **H.264 / HEVC 8-bit / HEVC 10-bit / VP9 Profile 0 8-bit（`314 FPS`）/ VP9 Profile 2 10-bit P010** 共 **`300/300` 帧零错误**（`gfsr=0x0`；AV1 8/10-bit 在 `open/start` 命中 `0x4000003 port=1` 已交 Codex 定位并入 R168）；③ **Prime 诊断与可选逐核 PSCI C4 零错误验证**：`0021-baldur-c4.patch` 与 `ArmCpu.cpp` PAC `#0xba5` 逐位匹配，实机 `c4=1` 累计完成 `c6=1393/1392, c7=2733/2732, errors=0` 零异常往返（默认保持 `c4=0`）；④ **165 Hz 稳态保持与 Weather A/B 定性**：`panel-rate` 保持 **`165.00 FPS`（`late=0, ur=0/0`）**，实测全屏 `Weather.app` 全局关 GMEM 反退至 `30.25 FPS`，而 `MEMLAT floor=1 + SCHEDULED_PRESENT=1` 使 GPU 忙时 `86.4% → 70.3%`、等待降 `25.7%`。下一步 R168 推进 **AV1 `0x4000003` 修复 + MEMLAT QoS/自适应调优 + NativeMetal V2 天气/液态玻璃选择性 FB→SYSMEM & GMEM 分区保持 + 锁屏/桌面自研全功能触控虚拟键盘 + 前摄 RAW10/UVC 与 DP DSC 1.2/FEC**。

**[R60](records/2026-12-24-r60.md) 已在纯 NativeMetal 会话中接入 4K120 扩展桌面，用户确认画面正常。仅外屏动画实测约 120 次换址/秒，双屏同时动画约 108 次/秒。下列版本按日期保留历史结果。**

**R54 用户已确认 4K120 扩展桌面与内屏同时正常。系统为 1920 × 1080 点、3840 × 2160 像素的 2× HiDPI，线路为 RGB 6 位。两轮动画平均约 94.5 和 95.8 次换址/秒。直接从 60 Hz 切换仍可能回退，已两次验证从屏幕报告的约 97 Hz 切到 120 Hz。**

**R53 已实测 1440p120 扩展与 4K 约 97 Hz 的 2× HiDPI。用户确认两档正常，1440p 的显示器读数为 120 Hz，仍有掉帧。4K120 持续欠载，自动退到 4K60 后需重新接入外屏才能恢复画面。**

**R52 已在 PG27UCDM 的系统设置中选到原生 3840 × 2160、60 Hz 扩展桌面，用户确认显示正常，动画约 53.0 次换址/秒。4K120 仍为纯蓝。带屏启动出现过 I/O 读超时，暂时请先启动第 2 项、进入桌面后接屏。R51 已在 PG27UCDM 上确认 1080p 扩展桌面。120 Hz 连续动画两轮约 109.2 和 110.1 次换址/秒，60 Hz 约 51.5 次。R50 能跨屏拖动系统设置并切换 60 / 120 Hz。R48 已在 PG27UCDM 上确认 4K120 棋盘。R47 已确认 1440p60 桌面和 1080p120 输入。用户确认 1440p 更清晰、颜色与键鼠正常，显示器在 120 Hz 实测时显示 120。** 最近核对于 2026-12-24，TB323FU，SM8850P，macOS 27.3。常用项使用原生横屏 3040 × 1904 和多点触控。R57 起常用项与日志项都支持外屏接入。以下每项分别记录完成的范围和还需要通过的测试。

## R175a · 2026-12-27 真实 3B LLM（Llama-3.2-3B）CoreML→Hexagon HTP v81 实测、HVX `r >= 4` 硬件归约修复与 R175 根因取证

- [R175a](records/2026-12-27-r175a.md) 基于在线 R173k 内核（`kern.uuid 69750F20-CDEF-33D3-9724-11B45BFE010F`，零刷机重启），主机 ASan/UBSan（`check_baldur_mil_parser` 含 LUT4/多函数/`state`/掩码切片测试 + `test_baldur_mil_lowering`）及离线 3B 解析全绿，部署 `/Library/UniXNU/baldur-aned`（SHA `0d66c1b4`）与 `/usr/local/lib/hexagon/libbaldur_htp_skel.so`（SHA `81e11c96`）。
- **捕获并根治 HVX-128B FP32 归约严重硬件缺陷**：修正 `package/BaldurHTP/kernels.c:97` `for(int r=64; r; r>>=1)` → `r >= 4`（消除 32 位浮点 `r=2/1` 字节移位破坏指数位），按 QuRT ELF ABI 链接参数重编后，真实 3B `lm_head`（`752 MiB`, `8 × [16032, 3072]` 1×1 Conv, 128,256 词表）100% 在 Hexagon HTP v81 硅片执行（`FAST DISK LOAD ~0.2 s`、热缓存加载 `186.1 ms`、单 HVX 核 `967.94 ms` vs 8 核 ARM CPU `725.78 ms`、`OUT[0..3]` 误差 **`≤ 0.0001–0.0002`**、`ok=112 fail=0 gfsr=0x0`）；14 层 `chunk01` 通过 `VALIDATE(0x11)` 全部 1,012/1,159 FP16 算子（含 98 个 LUT4 投影）。
- **明确 R175 内核与全 3B 收口任务**：① 内核刷机根治 `BaldurDpu13.cpp` 唤醒 `0x29`/`VID_EN` 闪屏（恢复 `standby_mode=3`）+ `BaldurCdspPas.cpp` `session_close` UAF（恢复 5 s 空闲释放）+ 合入 `BaldurVirtAne` OOL 修复；② 修复 `lm_head` `8.09 MiB` `IOSurface` 写回步幅偏移 + `multiprocedure/ane_mil_model` 多函数分发打通全 28 层 3B 端到端吐字；③ 启用 `BaldurHTP` 多核 HVX 池（`workers=1 → 4..8`）+ 原生 Q4/LUT4 算子 + 整图单 RPC 批处理，并推进 `libcdsprpc.dylib` Track A `llama.cpp`/`ggml-hexagon` v81。

## R174 · 2026-12-27 原生 `CoreML.framework` / E5RT 直落 Hexagon HTP v81、零拷贝 DMA、`com.baldur.aned` 常驻与双轨共存

- [R174](records/2026-12-27-r174.md) 基于在线 R173k 内核（`kern.uuid 69750F20-CDEF-33D3-9724-11B45BFE010F`，零刷机重启），主机 ASan/UBSan（`check_baldur_mil_parser` + `test_baldur_mil_lowering`）全绿，部署 `/Library/UniXNU/baldur-aned`（SHA `3a6446f6`）与 `/Library/LaunchDaemons/com.baldur.aned.plist` 开机自启。
- **未改动原生 `CoreML.framework`（`MLComputePlan` + `E5RT` + `MLModel`）全链上 Hexagon HTP v81（0 次 CPU 回退）**：补齐 `_ANEVirtualClient` Selector `0x11`（`validateNetworkCreate` `bplist00` 回显 `vreq.version`）、E5RT MIL 解析（`program(1.0..1.4)`、`tensor_buffer`/步幅、`main_ane`、内联常量、`weights1.bin`）、`board=0x110 / arch=h16g/h16c` 身份对齐、`ioSIDModelAttributes` JSON（`ANEFModelDescription` + `NetworkStatusList`）回写、E5RT 缓存直载（`cmd=5/2`）、零拷贝 `rpcmem_alloc` SMMU DMA（支持 >64 KiB 权重至 64 MiB）与 HTP `ReLU`/`SiLU`/`GELU`/`Add`/`Mul` 硬件调度；实测 Xcode 编译的标准 3 层 FP16 MLP+ReLU `TestMlp256.mlmodelc` 全部 5 算子首选 `<MLNeuralEngineComputeDevice>`，冷编译与热缓存直载均 **8,192/8,192 输出 `max_abs_err=0.000000`**（延迟 `81.072 → 32.678–33.177 ms`，0 回退，`ran_on_htp=1`），`baldur-ane-e2e` 与 `baldur-hvx-bench`（`8.969 ms`）全绿。
- **`com.baldur.aned` 常驻 + 5 秒空闲自动释放双轨共存**：实测常驻期间独立 `htp-smoke` → `CoreML` → `ANE` → 空闲 5 秒后再次 `htp-smoke` → 再次 `CoreML` 无缝重接管全通（260/260 FastRPC 零错、5,990/5,990 IOSurface I/O 零错）。

## R173 · 2026-12-27 SM8850P Hexagon HTP v81 NPU 全栈首通与原生 `AppleNeuralEngine` 硬件转译

- [R173](records/2026-12-27-r173.md)（R173f → R173h → R173i → R173j → R173k）通过全部 6 套主机 ASan/UBSan 套件（`check-baldur-r151.py` 10/10、`check-baldur-pon.py`、`check-baldur-r158.py`、`check-baldur-r173-cdsp.py --sanitize`、`check_baldur_mil_parser`、`test_baldur_mil_lowering`）及 W01/W04 门控校验，完成干净 VM16K 3 属性 AVB2 `boot-r173k.img`（`30a0e389`，`kernel.macho` SHA `a517b21e`，实机运行 `kern.uuid` `69750F20-CDEF-33D3-9724-11B45BFE010F`，`UNXNFAT1` 余量 `267,352 B`），确认 `BaldurDPHPD=No` 后双独立 96 MiB 回读刷入 `boot_b` 一次拉起。
- **轨道 A · Hexagon HTP v81 NPU 真硅片执行 + 保留 LLM 直连轨道**：新增共享 IPCC SPI 246 分发中心（与 ADSP 零冲突共存 `hub=148/0/0`）、`BaldurCdsp`（PAS 37/18 冷启 + Apps-SMMU `compute-cb@1` `bank=74` + 只读 LUN 4 `dsp_b` 4 ms 加载 `fastrpc_shell_unsigned_3` + `FASTRPC_SCALARS(7,4,0)` 20 ms 拉起无签名 UserPD + 独立反向线程 `tid=clientId+0x10000` + 0.38 ms 零拷贝 `FASTRPC_MAP_FD` `apps_std sub=36`）、无外部依赖 Hexagon v81 ELF `/usr/local/lib/hexagon/libbaldur_htp_skel.so`（`5d7f147f`）与标准 FastRPC 动态库 `/usr/local/lib/libcdsprpc.dylib`（`398a7f7b`，预留 `r->images[1]` 供后续 `llama.cpp`/`ggml-hexagon` 直跑大模型）。实机 `cdsp-smoke`（`arch=0x8081, hvx128=8, vtcm=8 MiB, 4 MiB DMA rw_ok=1`）与 `htp-smoke`（`ABI=1 arch=81 HVX=128 xor_smoke PASS 64B rc=0x0`）全通。
- **轨道 B · 原生 `AppleNeuralEngine.framework` → `baldur-aned` → Hexagon HTP v81 HVX-128B 硬件转译**：内核发布延迟初始化 `AppleVirtIONeuralEngineDevice`（`__mod_deferred`, `arch=h16g/a0`），用户态 `/Library/UniXNU/baldur-aned`（`615f7345`）完成 MIL 解析/Lowering/缓存并直落 Hexagon HTP v81。实机一次通关 `baldur-ane-e2e`（4×4 FP16 MIL Linear `y=[3,5,7,9]`, `ran_on_htp=1`）与 **`baldur-hvx-bench`（`[64×128]×[128×128]` FP16 HVX-128B SIMD GEMM：`8,192/8,192` 输出 `max_abs_err=0.000000`，平均 `9.717 ms`，11/11 轮 `ran_on_htp=1`, `sio=134/0`）**；捕获并永久修复 `BaldurVirtAne` >4 KiB OOL `structureOutputDescriptorSize` 溢出重启（内核永久修复已全量编译验证 `f07f260e`，运行态 `baldur-aned` 4 KiB 分块零重启）。CoreML `MLModel` 烟雾已通，Selector `0x11`（`validateNetworkCreate`）与 `com.baldur.aned.plist` 自启排入 R174。

## R172 · 2026-12-27 SM8850P 双 DSI 真硬件关屏、9 路 `DISP_CC` 门控、开机 7 核 C4 与 IFPC/`BaldurSleep` Phase 1

- [R172](records/2026-12-27-r172.md)（R172 → R172b 根治 `kIOMapWriteCombineCache` `bzero`/`dc zva` 崩溃 → R172c 默认化晋升）通过全部主机 ASan/UBSan 消毒器（`check-baldur-r151.py` 10/10 含新增显示关屏/IFPC/整机休眠 3 项单元测试），完成干净 VM16K 3 属性 AVB2 `boot-r172c.img`（`810d8ad9`，`kernel.macho` SHA `eba83888`，实机运行 `kern.uuid` `1AF79F24-A7A4-35CD-9EE1-2CD310A0BB2F`，`UNXNFAT1` 余量 `302,639 B`），确认 `BaldurDPHPD=No` 后双独立 96 MiB 回读刷入 `boot_b`（备份 R172b `4a0904d0`）一次拉起。
- **双 DSI 真硬件关屏 Stage 1D（开机默认 `hw.baldur_disp_standby_mode=3`）+ 开机 7 核 C4 + `BaldurSleep` / IFPC Phase 1**：跨 R172b+R172c 实测 **7/7 轮息屏/唤醒、28/28 条 LP DCS（`0x28/0x10/0x11/0x29`）、5/5 轮 9 路 `DISP_CC` 门控（`gated=0x8ff, run=0, misc=0x10`）与 Patch `0065` LPM `60→120→关屏→60→165 Hz` 闭环零欠载（`ur=0/0`, `fsr=400`, Wi-Fi 唤醒 `0%` 丢包）**；开机 7 核 C4 `0xFE` 累计 **`324,047 / 324,047` 次零错误**；`BaldurSleep` Phase 1 就绪（`notifier=1 pon_apid=465 hall=1`, `platform-sleep=0`）；Adreno 840 GMU IFPC 开机武装（`boot=1 pwrup=1` HFI ACK）并安全钉住 GX ON（`hw.baldur_gpu_ifpc=0`），动态 GX 塌陷 panic 转 R173 抓串口 PC/ESR 根治。

## R171 · 2026-12-27 整夜待机深度减耗、`<50%` 正常快充、相册 GPU 放行/离电冻结与 R172 硬件关屏普查

- [R171](records/2026-12-27-r171.md) 通过全部 6 套主机 ASan/UBSan 消毒器（含 `check-baldur-r151.py` 新增 Test #7 `<50%` 正常快充与 2% 迟滞测试），完成干净 VM16K 3 属性 AVB2 `boot-r171.img`（`77a9469c`，`kernel.macho` SHA `31cb68c7`，实机运行 `kern.uuid` `DFE8DE24-FA87-3A45-A273-F2779449BF74`，`UNXNFAT1` 余量 `316,883 B`）与 `/Library/UniXNU/baldur-powerd`（`676b5fb0`）、`baldur-rotate`（`bc8dac96`）、`BaldurTouchKeyboard.app`，确认 `BaldurDPHPD=No` 后双回读刷入 `boot_b` 一次拉起。
- **旁路充电 `<50%` 正常快充 + 深度息屏减耗**：`hw.baldur_pd_min_pct=50` 实测 55% 稳态旁路、切 `60` 秒回 `fcc_ua=4310000`；息屏 DPU 物理降频 **`30 Hz`**（`vt=13600, ur=0/0`, LPM `60→30→60→165 Hz` 全闭环）、GPU **`bw=0`**（`0 KBps, 0 错`）、挂通 UFS Auto-Hibern8、Wi-Fi 802.11 PS ON/OFF（`ping 0%` 丢包）、蓝牙 LE 限制、触控 0 Hz + QUP4 关钟、SoCCP 200 ms / USB 1 Hz / 音频 30 s 降唤醒、全 7 核 C4 `0xFE` 默认化、`mediaanalysisd`/`Photos` 放行 Metal GPU 与 `baldur-powerd` 离电息屏冻结、关闭离电 `tcpkeepalive`，并采获 Stage 1B `DISP_CC`/`DSI0+1`/`INTF1+2` 寄存器基线供 R172 真硬件关屏使用。

## R170 / R170b · 2026-12-27 硬件软关机、修复苹果菜单「睡眠」、电源键锁屏息屏、深度息屏节能与真省电模式

- [R170 / R170b](records/2026-12-27-r170.md) 通过全部 6 套主机 ASan/UBSan 消毒器（含新增 `check-baldur-r151.py` Test #6 低电量模式测试），完成干净 VM16K 3 属性 AVB2 `boot-r170b.img`（`e46a3c62`，`kernel.macho` SHA `6f35fde4`，实机运行 `kern.uuid` `40D5AD8E-A3B5-3ACB-BE15-A83E4F6EA3D2`，`UNXNFAT1` 余量 `317,906 B`）与 `/Library/UniXNU/baldur-powerd`（SHA `d0f5ac0a`，无私有权限 ad-hoc 签名），确认 `BaldurDPHPD=No` 后在线双回读写入 `boot_b` 一次拉起。
- **软关机、睡眠修复与电源键**：`ArmCpu` 接入 `PSCI_SYSTEM_OFF 0x84000008`（`hw.baldur_poweroff_ready=1`、`BaldurBootPowerOffReady=1`）；`0023-baldur-demand-sleep-hook.patch` 在 `IOPMrootDomain::privateSleepSystem()` 接管软件/合盖睡眠配合零轮询 `baldur-powerd`（`pmset sleepnow exit_code=0`, `sleep_req=258`，只读 `sysctl -a` 零阻塞）；电源键实现 `<1.3 s` 无 tickle 锁屏息屏 / `≥1.3 s` 关机框 / 息屏唤醒锁屏（实体按键与 `shutdown -h now` 断电待用户现场试按）。
- **深度息屏节能与真省电模式**：息屏自动 `165→60 Hz`（`ur=0/0`，唤醒自动恢复 `165 Hz`）、自动开启 Prime CPU6/7 单核 PSCI C4（`89,811+` 次 `errors=0`）、CPU OPP0 `384/768 MHz`（`1000 ms`）、GPU `160 MHz`（`500 ms`）、DDR `547/282 MHz`（`floor=0`）、USB 40 Hz、触控/按键降频、电池 `powerd` 30 s 节流与 Wave64 #58 防误唤醒；系统省电模式（`kern.unixnu_power_mode=1`）自动 `165↔60 Hz`（`ur=0/0`）、CPU 50%/65% 硬上限（实测 `1901 / 2746 / 3648 MHz`）、GPU `≤646 MHz` + 配对带宽、动态 DDR 与 C4 自动开启，`baldur-powerd` 全程 `0.0% CPU`。

## R169 / R169b · 2026-12-27 Minecraft 光标/冻结/闪烁全链路根治、自动 MEMLAT `71.68 GB/s`、AC `DEFAULT` 走大核与音频/蓝牙/Wi-Fi 加固

- [R169 / R169b](records/2026-12-27-r169.md) 通过全部 6 套主机 ASan/UBSan 消毒器与 PAC 校验，完成干净 VM16K 3 属性 AVB2 `boot-r169.img`（`5dd67e73`）与 `boot-r169b.img`（`806aa670`，`kernel.macho` SHA `8a1eeb19`，实机运行 `kern.uuid` `B050B589-7820-39D2-A507-DB28C03D7B17`，`UNXNFAT1` 余量 `316,658 B`，`BaldurNativeMetal.bundle` SHA `ee2883fc`，`/Library/UniXNU/baldur-rotate` SHA `2a8021a9`），确认外屏断开后在线双回读写入 `boot_b` 一次拉起。
- **Minecraft 1.21.4 全链路根治**：合入 `baldur-r169-gl-a840.patch`（A840 GMEM WFI、GL 限深=2、SharedEvent GPU fence、CA 165 Hz）、光标独立 PFN fence + 异步 DPU `IOWorkLoop` + 单寄存器 `OUT_XY` 快路径（`fast=14/21`）、`hw.baldur_gpu_pace=1`（`max_depth=2, max_ahead=0..1`）与 USB `usb-ir-mode=2` 500 µs/1 ms 锁相；实测 Minecraft 下 `baldur-rotate` 从 `13.87/29.24 ms` 降至 **`1.10–1.84 ms`（`p95 1.14–1.89 ms, head16=0, head48=0`, 11,040 帧 0 失败）**。
- **自动 MEMLAT + AC `DEFAULT` 走大核 + 外设加固**：`hw.baldur_memlat_auto=1` 重载自动升至 `DDR 5333 / LLCC 1350 MHz`（Metal 512 MiB 拷贝 **`71.68 GB/s` `+13.7%`**、FP16 **`3,649.02 GFLOP/s`**，`panel-window` **`165.01 Hz`**, `1% low 140.22 FPS`）；`0022-baldur-edge-default-prime.patch` 使 AC `DEFAULT` QoS Prime 驻留 **`0% → 81.2%`**；补齐 `hw.baldur_gpu_tj_step=1` TSENS5 300 ms 瞬时 ADC 防误限、`baldur-audio-curve=1`（`+2.25 dB` 与零 100 ms 唤醒延迟）、`tb-bt-mask=2` 与 `wifi-rxtap`。

## R168b · 2026-12-27 OpenGL Surface Broker、手动召唤虚拟键盘、`Cinebench 2026` 基准与 Minecraft 根因定位

- [R168b](records/2026-12-27-r168b.md)（UUID `77AF2A67`, `1ba19edb`）打通 OpenGL Surface Broker 与大页回退解除 Minecraft 1.21.4 白屏，上线纯手动召唤 `BaldurTouchKeyboard.app`，实测 `Cinebench 2026` 多核 **`1,997.72`** 与 `Geekbench 6.4.0` 16/16 CPU + 11/11 Metal 跑通，捕获的 5 项 Minecraft 根因已在 R169 全部落地根治。

## R167 · 2026-12-26 Qualcomm SCMI MEMLAT 内存/LLCC 调频、Safari HEVC `dcap` 修复、VP9 8/10-bit 硬解与 Prime PSCI C4

- [R167](records/2026-12-26-r167.md) 通过全部 8 套主机 ASan/UBSan 消毒器（含新增 `MEMLAT_TEST` 黄金 FNV-1a `0x3A4A3EAD` 与 `check-baldur-r159.py` 5/5 VP9/AV1 缓冲/解析/多包 HFI + C++17 `dcap/,dca` v6 `bplist00` 线协议校验）与 `_cpu_idle`/`_baldur_c4_prepare` PAC `#0xba5` 汇编核对，完成干净 VM16K 3 属性 AVB2 `boot-r167.img`（`ad92f7e9`，`kernel.macho` SHA `5729336d`，实机运行 `kern.uuid` `7BE13F4C-7FB9-34E0-896F-97D9C47ED3C3`，`UNXNFAT1` 余量 `341,343 B`），确认外屏断开后在线双回读写入 `boot_b`（备份 R166 `732f290a`）一次启动成功。
- **Qualcomm CPUCP SCMI MEMLAT 首启与 64 MB 延迟腰斩**：11 路监视器（`DDR 0..3 / LLCC 4..6 / DDR_QOS_MOBILE 7..10`）首启全通（`phase=2 valid=0x7ff bad=0x0`、`seq` 精确 `+11` 零轮询），DDR 拉升至 `4780–5333 MHz`、LLCC 升至 `1211–1350 MHz`，64 MB 随机延迟从 R166 `395.12 ns` 降至 **`202.52 ns`（`−48.7%`）**；记录负载下 `DDR_QOS_MOBILE bad=0x780 / qos=0` 转入 R168 调优。
- **Safari HEVC `dcap` 修复与 Iris VPU 4.0 VP9 8/10-bit 硬解**：实现 `BaldurVtCaps.h` + `VtHost.cpp` `dcap/,dca` v6 RPC（`dcap12 ok12:f0`），`VTCopyHEVCDecoderCapabilitiesDictionary` 返回 Profile 1/2 `L153`、`VTCopyAV1DecoderCapabilitiesDictionary` 返回 Profile 0 `L13`（`110`, `08/10`），`AVURLAsset` 对全部 `hvc1.*` 翻 **`0 → 1`**；实机 `video-probe-r167 --require-hardware` 连续 5 会话（H.264 / HEVC-8 / HEVC-10 / **VP9 8-bit `314 FPS`** / **VP9 10-bit P010**）**`300/300` 帧零错误**（`gfsr=0x0`）；AV1 8/10-bit 命中 `0x4000003 port=1` 转入 R168 根治。
- **Prime 诊断、PSCI C4 与 165 Hz / Weather A/B**：`hw.baldur_cpufreq_diag` 暴露 PDP 限幅与 `opp26..28`；实机 `hw.baldur_psci_c4=1` 累计 `c6=1393/1392, c7=2733/2732, errors=0` 零异常（默认 `c4=0`）；`TouchBurst` 抬手保留峰值遥测；`panel-rate` 保持 **`165.00 FPS`（`ur=0/0`）**；全屏 `Weather.app` A/B 证实全局关 GMEM 反退至 `30.25 FPS` 而 `MEMLAT floor=1 + SCHEDULED_PRESENT=1` 降 GPU 忙时 `86.4% → 70.3%`、等待 `−25.7%`。

## R166 · 2026-12-26 NT36536 硬件边沿锁存高刷触控、Iris VPU 4.0 / `vt_paravirt` 开机自启与 165 Hz 拖窗分段遥测

- [R166](records/2026-12-26-r166.md) 通过全部 8 套主机 ASan/UBSan 消毒器（含 `check-baldur-r151.py` 新增 Test #7 `PASS NT36536 R166`）与 `baldur-gpu-rotate.mm` `-Wall -Wextra -Werror` 零告警编译，完成干净 VM16K 3 属性 AVB2 `boot-r166.img`（`732f290a`，`kernel.macho` SHA `5465cffa`，实机运行 `kern.uuid` `63AFD267-3412-39DD-BDD3-9E235265CF1F`，`UNXNFAT1` 余量 `348,923 B`），确认外屏断开后在线双回读写入 `boot_b`（备份 R165 `2de7771a`）一次启动成功。
- **高刷触控硬件边沿锁存（用户现场确认“现在很丝滑了”）**：在 `BaldurTouch` / `BaldurNt36536` / `BaldurHidInput` 实现 TLMM GPIO 158 上升沿 RAW 锁存（`0x00000742 → 0x00000756`、`INTR_ENABLE=0`）、先清锁存再 19.2 MHz SPI DMA（`91–100 µs`）、活跃期 `250 µs` 精准唤醒、`BASEPRI_KERNEL+2`、精确去重、`BatchInterval=0` 及 `hw.baldur_touch_status` / `hw.baldur_touch_sense`（默认 `2`）。真机实录 **`edge_cnt=3,493, edge_low=3,185`（`91.2%` 真实脉冲此前被 R165 电平轮询漏掉）**、**`hid=3,192 / unique=3,178 (99.6%)`**、`hid_us=29 µs`、`0` 错误；息屏还原/亮屏重武装及 `2→3→0→2` 热切全通。
- **Iris VPU 4.0 + `kern.vt_paravirt=2` 开机自启与 SMMU 共享保留**：默认开启 `baldur-video=1` / `vt-paravirt=1` 并于 `Macos27Services` 进用户态前设就绪栅栏，引入 Apps-SMMU 软件归属表（`DPU`/`IRIS`）与 `bankBackLocked()` 锁修复、零唤醒空闲媒体线程及活跃解码 vs 热自检 `EBUSY` 互斥锁。开机零手动命令即达 `kern.vt_paravirt=2` + `READY+DEC_EXACT`，4 会话 H.264 / HEVC 8-bit / HEVC 10-bit P010 **`240/240` 帧硬解 0 错误**，活跃并发 `hw.baldur_video_probe=2` 安全返 `EBUSY`；定位 Safari HEVC 拒绝根因（`VTCopyHEVCDecoderCapabilitiesDictionary` 缺 `SupportedProfiles`/`PerProfileSupport`，而 `AVURLAsset` 已放行 `av01`）。
- **165 Hz 解锁复验、拖窗分段遥测与 CPU/MEMLAT 审计**：`panel-rate` 保持 **`164.96–165.05 FPS`**（`600/600` `< 7 ms`, `late=0, ur=0/0`），`hw.baldur_drag=1` 实出 `BALDUR drag class=0/1/2 pre/ahead/own/post_us=820/0/837/47`，`0xAF000000` 黑匣子再跨热重启存活；同步实测并逆向 `pdp.elf` 查明小核跑满 `3.617 GHz`、大核因缺 PSCI C4 卡双核档 `4.393 GHz`、CPU 侧缺失高通 **SCMI MEMLAT**（R167 P0 立即推进）。

## R165 · 2026-12-26 内屏原厂真固定 165 Hz、系统设置 5 档刷新率切换与 `0xAF000000` 黑匣子热重启存活

- [R165](records/2026-12-26-r165.md) 通过全部 8 套主机 ASan/UBSan 消毒器（含新增 6 档 DFPS 寄存器校验与 5 档 IOAV + 256 B DisplayID 2.0 EDID 往返测试），完成干净 VM16K 3 属性 AVB2 `boot-r165.img`（`2de7771a`，内层 UUID `11800CA6-FB67-39C4-A44B-27D0F02FD8BB`，`UNXNFAT1` 余量 `359,167 B`），确认外屏断开后在线双回读写入 `boot_b`（备份 R164 `5b61a14e`）一次启动成功。
- **原厂固定时钟 `dfps_custom` 真 165 Hz（ProMotion 可选但默认关闭）**：ABL 只读普查全位零误差（`cal=1 bad=0x0 W=254 D=159`），开机直切固定 `165 Hz`（`DPU13 panel hz=165.006–165.124 Hz`, `vt=3120`, `ur=0/0`, `rb=0`），支持 `dpu-refresh=<hz|0>` 与 `hw.baldur_dpu_refresh_hz` / `hw.baldur_dpu_dfps_status` / `hw.baldur_dpu_timing` 遥测控制及 500 ms 欠载看门狗自动回滚。
- **macOS 系统设置 → 显示器 5 档原生刷新率下拉（`165 / 144 / 120 / 90 / 60 Hz`）**：`IOMobileFramebufferLegacy` 发布 5 档 `TimingElements`（`ID 1000..1004`）与 256 B DisplayID 2.0 Type VII EDID（保留 ContainerID UUID、根治 Base DTD `0xFFFF` 截断），固定 `IOMFBDisplayRefresh`（`min==max, step=0`；可选 `baldur-promotion=1`）。实机 `CGDisplaySetDisplayMode` 连续切换 `165 → 144 → 120 → 90 → 60 → 165 Hz` 全返 `err=0`（实测 `143.994 / 119.756 / 89.822 / 59.878 / 165.007 Hz`, `rb=0, ur=0/0`），`WindowServer` 与 `baldur-rotate` 全程未重启、零黑屏。
- **真 165 Hz 零掉帧步进 + `0xAF000000` 黑匣子存活**：默认启用动态 `tb-hw-pace=1`、插电清醒 GPU 底频（`578/646 MHz`）与翻页/触控预提频；`check151 panel-rate` 实测 `two-fixed` / `two-moving` / `base-restored` 全部锁死 **`165.00–165.01 FPS`**（`p50=6.05 ms, max=7.61 ms, late=0, over16_7ms=0, missed=0/0, gpu_errors=0`），连续 `600/600` 帧 `< 7 ms`（`swap=4.77 ms`, `rotate=1.04 ms / max 1.15 ms` 较 R164 降 `−90.1%`）；息屏唤醒 165 Hz 稳态保持；60 Hz 对照精准 `60.00 FPS`；**`hw.baldur_last_flight` 跨热重启 100% 存活**（`prev=heartbeat seq=3764`）；Iris VPU 4.0 `READY+DEC_EXACT`（`kern.vt_paravirt=2`）、Wi-Fi、蓝牙、DPU 硬件光标回归全绿。

## R164 · 2026-12-26 Adreno 840 18 MiB GMEM 全系统上线与 Iris VPU 4.0 VideoToolbox 多格式硬件解码（240/240 帧）

- [R164](records/2026-12-26-r164.md) 通过全部 8 套主机 ASan/UBSan 消毒器校验，部署新版 `BaldurNativeMetal.bundle`（`11502e95`）与干净 VM16K 3 属性 AVB2 `boot-r164.img`（`5b61a14e`，内层 UUID `30ADEF77-07ED-327E-95E2-58870675E572`，`UNXNFAT1` 余量 `369,345 B`），无屏在线双回读写入 `boot_b`（备份 R163 `b340bf6d`）一次拉起。
- **Adreno 840 18 MiB GMEM 全系统启用**：新增 `patches/native-metal/baldur-a840-gmem-18mib.patch`（回退 `BALDUR_A840_DISABLE_GMEM=1`），`baldur-native-probe` ABBA 全 12 模式 0 像素失配：`rt-panel 3040×1904` **`1.47×` 主机 / `1.52×` GPU**、`1080p` **`1.46×/1.55×`**、`4K` **`1.54×/1.59×`**、`textures12-100` **`1.94×` GPU**；全系统 `baldur-metal-check-r163` `verify` 全 `bad=0`、`verify-pacing 4,016.38 FPS`、`bench-compositor 580.08 FPS`（`miss_8.33ms=0`）。
- **Iris VPU 4.0 `VideoToolbox` 零拷贝硬解全通（240/240 帧）**：新增 `VtHost.cpp` / `VtParavirt.cpp` / `BaldurIrisMedia.cpp` 完整桥接 `kern.vt_paravirt=2` 与 HFI Gen2，修复 Kaanapali VPU 4.0 HEVC `PERSIST`（`737,280 B`）、`H265D_MAX_SLICE`（`1201→3601`）`NON_COMV` 与 `codecAlign`（16/32）裁剪；实机 `video-probe --require-hardware` 连续 4 会话覆盖 **H.264 1080p（`420v`）、HEVC 8-bit 1080p（`420v`）、HEVC 10-bit P010 1080p（`x420`）及 H.264 复测**，总计 **`in240/out240/err0(0:0)/m4:4:240:240/me0(0x0)`** 零错误零丢帧。
- **R08–R16 加固与非 splash 黑匣子迁移**：补齐 R11 Wi-Fi RX BPF（`tcpdump -Q in` 4/4 ICMP 0 丢包）、R09 蓝牙按连接句柄记账、R10 音频/双麦、R08 相机时钟与 R15/R16 DP DSC 守卫；黑匣子迁至 `0xAF000000`（`DBI_Dump` NoHob，首启已武装，待 R165 重启验收持久化）。
- **转入 R165**：已从本机原厂 `dtbo_a.img` 提取 `dfps_custom` 固定时钟 165 Hz 时序表，R165 立即推进 **内屏物理真 165 Hz + 动态 `hw_pace=1` + 降低 `wait`/`baldur-rotate` 延迟与 GPU DCVS 交互保底**，并验证 Safari/B 站真实硬解回放与 `0xAF000000` 持久化。

## R163 · 2026-12-26 120 °C 安全温控墙、独立 GPUSS 测温、IPv4 网关 ARP 不断流与系统电源桥接

- [R163](records/2026-12-26-r163.md) 通过全部 8 套主机 ASan/UBSan 消毒器校验，完成干净 VM16K 3 属性 AVB2 `boot.img`（`b340bf6d`，内层 UUID `677C55F4-37B0-35B6-AAD6-BE4D1149540C`，`UNXNFAT1` 余量 `395,745 B`，`_native_legacy_display_allocate` 仅 `0x44` B），无屏在线双回读写入 `boot_b`（备份 R162 `14a65167`）并同步更新 `Hephaestus Thermal.app` 与 `org.unixnu.baldur-rotate.plist` 一次拉起。
- **120 °C 硅片温控墙 + 独立 GPUSS `TSENS5` 测温（零关机、破纪录）**：对齐 `kaanapali.dtsi`（`hot=120 °C / critical=125 °C`）将可调范围扩至 `55..120 °C`（默认 `110/115/120 °C`，上限 `120/122/124 °C`），`121/54 °C` 正确 `EINVAL`；默认开启 `hw.baldur_gpuss_mode=2`（连续 3 次全通道合格，`tb-gpu-tsens=0` 回退）并修正 CPU 代理尖峰绕过；`120 °C` 亮屏连跑 3 轮 `CoreMark 8T + Metal Bench` 零意外重启，**`CoreMark 8T` 达 `222,779.17`（`+19.4%` 破 R156 纪录）**，CPU `104.3 °C` 时 GPUSS 仅 `80.2–85.7 °C` 稳守 `1200 MHz`（**`1,699.87–1,704.27 FP32 GFLOPS / 62.99 GB/s / 594.45 4K gpu_fps`**）。
- **IPv4 网关 ARP 不断流 + `en0` 协议栈修复 + 电源桥接 + 旋转交互 QoS**：移除 `gLastTxMs` 抑制并加 25 s DHCP Option-3 网关 ARP 探测，90 s 满载烤机 `ping` `90/90`（`0.0%` 丢包）、180 s 长测不断流、B 站 `0.14–0.17 s`；修复双 `bpf_tap_out`、`en0 Ipkts` 恢复、升级 `ifnet_input_extended` 与 DMA 并发修复（`dma=50520/131072KiB oom=0`）；静音 2.5 s USB 空闲切口；打通 `kern.unixnu_power_mode`（`0/1/2`）；`baldur-rotate` 固定交互优先级 `pri=48`；`qos8=initiated` 升至 **`5,012.5`（插电）/ `5,026.7`（离电）**；蓝牙/前摄 `0x08a8`/音频/DPU `CursorPlane=1` 回归全绿。
- **转入 R164**：实机证实 TB323FU ABL 热重启清零 `cont_splash`（`0xFDEF0000`），R164 迁移黑匣子至非 splash 保留介质，并推进 **NativeMetal V2 A840 18 MiB GMEM** 与 **Iris VPU 4.0 VideoToolbox 用户态硬解**。

## R162 · 2026-12-26 DPU 13 硬件光标（`CursorPlane=1`）零闪烁根治、`qos8=initiated` 反超与物理拔线电池调度验收

- [R162](records/2026-12-26-r162.md) 通过全部 5 套主机 ASan/UBSan 消毒器校验（含新增 R162 硬件光标/平面规划/温控清理/无假冷却测试），完成干净 VM16K 3 属性 AVB2 `boot.img`（`14a65167`，内层 UUID `19B0FC3E-B5D2-39E2-BE34-27DE95D73BE2`，`UNXNFAT1` 余量 `627,093 B`，`_native_legacy_display_allocate` 仅 `0x44` B），无屏在线双回读写入 `boot_b`（备份 R161 `f61da6da`）一次拉起。
- **DPU 13 4 层硬件光标零闪烁上线**：在 `BaldurOverlay.inc` 正式发布 `CursorPlane=1`、显式 ARM64 `dc cvac` PoC 清理、四边负热点裁剪与 `tbPlaneBgOnly` 背景伪层空操作；在 `build-baldur-gop-display.py` 升级 64 跳完整 `TAILQ_REMOVE` 与 64 槽无锁 CAS `validated[64]`；在 `BaldurDpu13.cpp`/`BaldurDpuProto.c` 迁出自检槽至保留 `(0,0)` 并修复 `opaque_rgb` 与 drop 顺序。实机桌面 `ioreg` 确认 `CursorPlane=1`，累计 **`presents=592 / latches=592`**（96.7% 独立硬件光标快路径 `extra_only=232/240`，跨中缝双 DMA0+DMA1 `active_pipes=3`），**`l0-partial-rej=0`、`fault=0`、`drop=0`**。
- **调度反超与物理拔线首验**：`0018-baldur-edge.patch` 引入 `TH_BUCKET_SHARE_IN` 预入队容量 `p_depth < p_cap`，将 `qos8=initiated` 拉升至 **`5,002.0`（插电 `+5.1%` vs R161, `+14.3%` vs Legacy）/ `4,906.6`（离电 `+13.6%` vs R161）**，`interactive`/`initiated` 仍 `300/300` 稳驻大核，纯后台离电严格封顶 `2362 MHz`（大核 `0.2%`），`panel-rate` 离电 4 阶段全部 `over16_7ms=0`（`119.94–120.31 Hz`）；实机物理拔线毫秒级切换 `ext=0 eff=2 edge=2`（`pm=2 ulk=0↔1` 自动解锁/回落，零 62.88 s PD 假冷却）。
- **转入 R163 的 3 项真机问题**：① 跑分期间 1 次无 panic 日志 `PS_HOLD` 温复位（`pbs=01/08 smem403=00000080_02800209`）→ 增加持久化 Panic 堆栈捕获并修热墙/竞态；② 小米路由器 IPv4 ARP 老化导致外网间歇断流 + `en0` 双 BPF/`Ipkts=0`/DMA 竞态；③ Safari 软解视频下 `BaldurA840Core.c` CPU 代理瞬时峰值误杀 GPU 至 `578 MHz` + 离电软解小核封顶 + `baldur-rotate` 降级。

## R161 · 2026-12-26 电源感知双档调度（插电/PD 旁路 2+6 激进稳释 vs 离电大核保交互 + 小核封顶/保帧率解锁）

- [R161](records/2026-12-26-r161.md) 通过 M4 Max ASan/UBSan 校验（`check-baldur-r151.py` 新增 9 组 AC/离电/FPS 解锁/温控硬墙断言全过）并在线双回读写入 `boot_b`（内层 UUID `4FA132DD-EE6F-3258-93CC-E917D5E48C5A`，3 属性 AVB2 `f61da6da`，`UNXNFAT1` 余量 `620,587 B`，`DEVELOPMENT` 内核 `sched_edge_config_verify()` 实时通过）。
- **实时电源/旁路感知 + Edge 大核保护**：`BaldurBattery` 导出无锁 `baldur_power_source_state()` 与 `baldur_power_bypass_active()`（开机实时识别 `ext=1 bypass=1 eff=1 edge=1`）；`0018-baldur-edge.patch`（`--fuzz=0`）扩展 `UI_APP`/`GAME_MODE` 归大核，新增运行时 `baldur_edge_apply_mode(1|2|3)` 与 `P→E` `dst_load==0` 保护守卫，根治 R160 小核跑 `80–145 s` 而大核仅 `66–72 s` 的失衡。
- **降温稳态实测（`tier=0/0/0`）**：① 插电/旁路（`eff=1`）：`interactive`/`initiated` `300/300` 大核（`725.0/731.6`），`default`/`utility`/`background` 全 `300/300` 小核（`background 602.7` `+21.2%`），`qos8=default 4,880.1`（`+2.1%`）；② 离电（`profile=2 -> eff=2`）：`interactive`/`initiated` `300/300` 大核（`727.3/731.9`），纯后台小核严格封顶 **`2362 MHz`（`65%`）** 且大核零打扰，8T/帧压力下立刻 **`small_unlock=1`** 解锁 **`3629/4608 MHz`**（`qos8=default 4,817.6`）；③ `panel-rate` 离电 **`120.00 Hz`** vs 插电 **`119.99 Hz`**（`over16_7ms=0, missed=0/0, gpu_errors=0`），零帧率牺牲；④ 运行时可调 `hw.baldur_sched_profile`（默认 `0=auto`）、`hw.baldur_batt_small_cap_pct`（默认 `65`）与 `hw.baldur_sched_status`。

## R160 · 2026-12-26 Iris VPU 4.0 逐比特精确硬件解码、DPU 13 四层硬翻页、前摄 `GC08A8` 实机读回与 NativeMetal V2 默认桌面

- [R160](records/2026-12-26-r160.md) 通过全部 8 套主机消毒器与门控（含新增 `check-baldur-r160-dpu-layers.py` 10,000 场景分层模糊测试、`check-baldur-r159.py`、`check-baldur-bt.py`），完成最终干净 VM16K 3 属性 AVB2 `boot.img`（`e7dff46b`，内层 UUID `2E91570A-B77E-3090-8000-EC4614727D81`，`UNXNFAT1` 余量 `632,186 B`），无屏在线双回读写入 `boot_b` 一次拉起。
- **Qualcomm Iris VPU 4.0 逐比特精确 H.264 硬件解码（`READY+DEC_EXACT`）**：修复 Kaanapali 共享 RCG（`MVS0C/MVS0/MVS0B/MVS0A`）、`WRAP_CORE_PWR_STAT` `0xB0080`、移除 14 处误用 SM8650 QoS 写、补齐 `non_comv/line` 缓冲与 PSC 重配、`BALDUR_IRIS_MAX_OUT_BUFS 8→24` 及 SPS `192×128→128×128` 裁剪；冷/热双会话均 100% 命中黄金 CRC（`y=0x164a112f, uv=0xd0fdd23e`, `bars=235/209/144/17`, `crc=1`, `gfsr=0x0, cbfsr=0x400`, `wd=0`；无额外调试输出实测 `15.7 ms`）。
- **DPU 13 4 层透明硬翻页与零闪烁根治**：`hw.baldur_dpu_layers_en=2` 10/10 帧通过底层 `VIG0/1` + 3 路叠加平面（`DMA0/1 + DMA4 + DMA5/INT2`）透明硬翻页自检并干净撤层（`presents=10, latches=10, disables=1, max_layers=4`, 0 故障 0 欠载）；恢复 `FullFrameRequired=True` + Layer 0 护栏彻底根治 R160b 光标闪烁与 55 s 冻结（`panel-rate 119.96–120.07 Hz`, `over16_7ms=0`, 200 步光标扫屏零异常）。
- **前摄 `GC08A8` 6/6 读回 + NativeMetal V2 默认桌面 + 8 核全速调度**：隔离三轨（`L16B/L18B/L10B`）100/400 kHz 6/6 返回 `id=0x08a8`；默认 NativeMetal V2 + 自适应 GPU IRQ（`mode=2`, `7341/7341` 零丢失）实测 4K 合成器 **`592.55–599.92 gpu_fps`（3.25–3.29×）**、冷机峰值 **`1,705.20 FP32 / 1,690.83 FP16 GFLOPS / 63.06 GB/s`**；默认 8 核调度（`cpufreq=3, joint=3, fixpri=1, bw_policy=7, 95 °C`）实测 **`4,492.5–4,992.3 Msteps/s`**（`verified=8, missed=0`）；音频、蓝牙 BLE 扫描、Wi-Fi、FairPlay、显示休眠唤醒全通。外接 PG27UCDM 4K120 待接回后复验双屏 4K120 + 4 层共存。

## R159 · 2026-12-26 NativeMetal V2 4K 合成加速、Apple ID/FairPlay 修复、蓝牙 BLE 加固与前摄/VPU Phase-1 联调

- [R159](records/2026-12-26-r159.md)（R159a `80558784` / UUID `33ED66D2`；R159b `d6d3ef01` / UUID `8DAB0A95`）落地 `BaldurFairPlayIdentity` + `PE_builtin_boot_args`（`0020-baldur-builtin-boot-args.patch`），实机验收用户 Apple ID 成功登录（`vmm_hide_hits=1459, fairplay_0x89c_uses=2, nonce_0x8a4_uses=2, aks_refkey=1`）；合入 A840 私有 UBWC 6.0 / 直通 `IOSurface` 快速清理补丁、DSC v1.2/FEC 解析与可调 `tb-zc-relbuf-split`（默认无撕裂 `held-zc`，PG27UCDM 4K120 `mode=2` `flush=453 µs / copy=126 µs / over=0`）、蓝牙协议拆分解耦与 `check-baldur-bt.py`，并完成前摄 `GC08A8` 与 Iris VPU 4.0 Phase-1 实机根因定位，由 R160 全面闭环。

## R158 · 2026-12-25 Iris VPU 4.0 首次实机点亮、外屏 4K120 零拷贝闪烁根治、息屏温复位修复与 DP 直切/系统镜像

- [R158](records/2026-12-25-r158.md) 通过全部 8 套主机消毒器与门控（含新增 `check-baldur-r158.py` `BaldurUfsSuperExt4` + `Iris VPU 4.0` ASan/UBSan、`check-baldur-pon.py` `L11B_E0` 防改压与 `L1D_E0` 欠压守卫、TSan 与 8 项代码签名门控），完成干净 VM16K 3 属性 AVB2 `boot.img`（`3e4340ad`，内层 UUID `F5F75B8B-EDBE-3415-A6FC-D6029C517CCE`，`UNXNFAT1` 余量 `667,580 B`），确认外屏物理断开后经在线 `boot_b` 双回读部署（保留 R157 `428d907e` 备份）一次拉起。
- **Qualcomm Iris VPU 4.0 Phase-0 首次实机点亮**：新增纯只读 `liblp v10 + ext4` 读取器 `4 ms` 原地从本机 UFS LUN 0 读取 `vendor_a:/firmware/vpu40_2v.mbn`（`2,474,696 B`），`128 ms` 完成全链路拉起：`cb=76`（与外屏 SMMU `cb=75` 零冲突共存）、`efuse=0x80000800`、`ctrl=0x1`、PAS ID 9 + 2× `MP_VIDEO_VAR` `scm=0/0x0`、GIC INTID 206 `irq=3(wd=0)`、HFI Gen2 `SYS_INIT + IMAGE_VERSION` 握手 **`READY`**（`14:vfw-4.0:rel0042 PROD`）。
- **外屏 4K120 零拷贝 `mode=2` 闪烁彻底根治（用户现场确认）**：合入 B1–B5 五项根因修复（`VFP=0` 危险行窗护栏 `zc_guard=22`、2 线程 `dc cvac` `286–290 µs`、锁存发布顺序重排、清队重入保护、SMMU `TG1=4K`），累计 `1,492` 次零拷贝翻页零故障零欠载，`copy=76–78 µs`（`−93.5%`）、GPU 占用降 `3.5–5%`、`setFrameOrigin p99` 减半（`5.0–5.6 → 2.3–2.8 ms`），用户现场目视与拖窗确认彻底不闪；双活跃负载下 `dp_per_s` `70.34–76.84 Hz` vs `mode=1` `80.68–83.33 Hz` 如实保留。
- **息屏温复位根治 + 5 轮显示休眠唤醒全通**：`pmset displaysleepnow` 下连跑 3 轮 `check151 bench` 零重启（自动封顶 `578 MHz / BW3`、`TSENS5 GPUSS` 11/11 通道在线接管 `47.1–47.9 °C`），唤醒瞬时创 **`1290.34 FP32 GFLOPS / 52.01 GB/s / 745.20 4K gpu_fps`** 新高；连续 5 轮显示休眠唤醒后 `WindowServer`/`baldur-rotate` `failed=0`、`afplay` 正常。
- **DP 直切/系统镜像/DSC-FEC + 音频麦重启 + 摄像头只读普查**：`4K120 ↔ 4K60` 连续两次直切零棋盘零回退（`20.52 ms`、`BaldurDPModeCount=25`）、macOS 系统镜像（`3040×1904 → 3840×2160 @ 120 Hz`）与恢复扩展 `rc=0/0` 零拒绝并自动恢复 `mode=2`、完整采集 16B DSC v1.2 + FEC 能力；WCD9395 双麦停止 3.5 s 后重启正常（`delta_in=55680, fault=0x0`）；`hw.baldur_cam_phase0` 零写入确认 4 路 PMIC GPIO（`0x0B8/0x0BF/0x892/0x893`）归属 EE0 与 9 路 `cmd-db` 地址（含 `mmcx.lvl`/`mxc.lvl`）。

## R157 · 2026-12-25 WCD9395 双模拟麦克风（`AMIC1+AMIC4`）全双工录音、ADSP/Wi-Fi 串行化与外屏 4K120 零拷贝加固

- [R157](records/2026-12-25-r157.md) 通过 7 套主机消毒器与静态检查（含新增全页物理页哈希 / `shown_slot` 同槽拒绝、`WUJI_AR_OP_READ_DONE offset==0` 与 PRM/采集 GPR 检查、TSan 及 8 项代码签名门控），完成干净 VM16K 3 属性 AVB2 `boot.img`（`428d907e`，内层 UUID `397EB112-4637-3A4B-8AB2-404103804B9C`，`UNXNFAT1` 余量 `679,664 B`），无屏在线双回读写入 `boot_b`（备份 R156 `6fc5d14e`）一次拉起。
- **WCD9395 双模拟麦克风（`AMIC1+AMIC4`）首启一次打通并获用户确认**：补齐 `vreg_bob1` 供电与先供电后复位时序，新增 `BaldurMicHw.cpp`（SoundWire `swr2` `port=3 lane=1 si=3 mask=0x5` + WCD9395 `MICBIAS1/4 1.8 V`、`ADC1/3 +22.5 dB`、`4.8 MHz` + LPASS TX Macro `DEC0/1 +10 dB` 与 10 对降噪滤波寄存器）及 AudioReach `TX_CODEC_DMA_TX_3` 2ch 48 kHz 采集直通 CoreAudio `inRing`（`baldur-mic=0/1/2`）。实机全双工连续采集 `2,020+` 帧零断流（`peakL=11303 / peakR=14053`），1 kHz 隔空回采 FFT 实证精准 `48,000.0 Hz`、`+70.50 dB` 声学响应（SNR `+56.50 dB`），用户现场确认“麦克风 ok”。
- **ADSP / Wi-Fi 冷启串行化**：新增 `baldur_adsp_boot_state()` 显式原子状态（回退 `baldur-adsp-wifi-ser=0`），首启 ADSP `stagger=300ms`、4 次 SCM `wq=0`、`896 ms` 就绪、`AW88461` `acf=74/74`，Wi-Fi 与蓝牙同启零超时。
- **外屏 4K120 零拷贝 `mode=2`**：合入 64 位全页物理哈希、`shown_slot` 同槽拒绝与 `tbExtHeldZc` 边界保护，4 轮 ABBA + 桌面实测累计 `5,044` 次零拷贝翻页（`0` 故障 `0` 欠载、`check151 bench 718.94 4K gpu_fps`），但用户仍观察到偶发闪一下且 3 缓冲交换链有效余量减 1（`mode=2` `85.17–91.01 Hz` vs `mode=1` `99.51–106.85 Hz`）；已如实切回无闪烁 `mode=1`，转入 R158 继续定位缓存清理/双管线刷新边界。

## R156 · 2026-12-25 16 KiB 逻辑页（`VM16K`）主线合入、`AW88461` ACF `v0.0.0.1` 校准与外屏零拷贝延后 `relbuf`

- [R156](records/2026-12-25-r156.md) 通过 7 套主机消毒器（含 `check-code-signing-granules.py` 8 项实际门控、TSan、`AW88461` 双格式 ACF 解析与延后 `relbuf` 回归），完成完整 3 属性 AVB2 签名 `boot.img`（`6fc5d14e`，内层 UUID `E7F167E1-4641-303B-A182-55002CF953C7`，`kernel.macho` 全部 11 段 16 KiB 对齐，`UNXNFAT1` 余量 `684,831` B），在线无屏双回读写入 `boot_b`（备份 R155 `d47be61b`）一次拉起。
- **16 KiB 逻辑页（`VM16K`）主线验证**：`hw.pagesize=16384`、`vm.pagesize=16384`、`hw.memsize=13941866496`（外侧银行采纳 `326,656` 个 16 KiB 页 = `5.0 GiB`），双 GPU 驱动（R150 `full150` NativeMetal V2 与 `m2v`）零改动兼容；`check151 verify` 全项 `bad=0`、`r154_va39_stress 2.00 GiB` 0 错字 0 泄漏；亮屏 `< 95 °C` CoreMark 1T **`31,809.15`**、8T **`186,599.80`（`+11.4%` 刷新全项目纪录）**，`check151 bench` 4K 合成器 `727.96 gpu_fps`。
- **`AW88461` 原厂校准（用户确认根治）**：补齐 `AW_CFG_HDR_VER_0_0_0_1`（64 字节 DDE）解析后，3 次启动均加载 `acf=74/74` 原厂寄存器（`L/R=0x2308`、`vol=82%`），用户实机听音确认扬声器播放稳定不再忽大忽小；第 1 启偶发 ADSP/WCN 启动抢跑（`stage=-11 err=-60`，第 2/3 启正常 `801/785 ms`）转入 R157 序列化根治。
- **外屏 4K120 零拷贝延后 `relbuf`**：4 轮匹配 ABBA 将 `latch_us` 由 `~7.04 ms` 降至 **`1.50–2.10 ms`（`−75%`）**，累计 `6,775` 次零拷贝翻页 `0` 故障 `0` 欠载，弹窗透底消除；但用户仍观察到极短暂下半屏闪烁，实机已回切无闪烁 `mode=1`（用户确认闪烁消失），并连同第 2 启息屏跑 `check151 bench` 期间的 1 次温复位记录转入 R157/R158 跟进。

## R155 · 2026-12-25 DPU 13 外屏 SMMU 实时接管、4K120 零拷贝 ABBA 实测与 AW88461/零拷贝根因定位

- [R155](records/2026-12-25-r155.md) 已通过 6 套主机消毒器（含 TSan 及新增 4 槽 LRU 零拷贝 50k 模糊测试），完成完整 3 属性 AVB2 签名 `boot.img`（`d47be61b`，内层 UUID `5C77A22E-7057-37A4-9CF3-67371798175E`，`UNXNFAT1` 余量 `679,894` B），无屏在线双回读写入 `boot_b`（备份 R154 `60819deb`）配 `baldur-native-once` 一次拉起。
- **Phase 1 Display SMMU `SID 0x0800` 安全接管**：息屏 `panelAwake()` 返回 `EIO`（零 MMIO），亮屏 `0→1` 一次生效（`cb76<-cb2 smr=2 oas=1 id2=5211 faults=0` 无黑屏），`1→0` 回切与 `0→1` 重武装全通；亮屏 `< 95 °C` CoreMark 1T 创 **`31,796.50` iter/s** 新高（8T `167,480.81`）。
- **Phase 2A PG27UCDM 4K120 硬件零拷贝**：`hw.baldur_dpu_ext_smmu=2` 累计 **`5,160`** 次零拷贝翻页（`DMA2/3` 直扫 `0x40000000/0x42000000`，`zc_hits=5154 / zc_misses=6 / faults=0 / dp_under=0`），4 轮匹配 ABBA 将 `copyUs` 由 `~1,204 µs` 降至 **`~260 µs`（`−78.4%`）**、`120.04 Hz`；活跃扫描 `2→0` 正确返回 `EBUSY` 并在静态帧后干净回切 `CB2`。
- **真机发现与 R156 根治项**：用户实测 `mode=2` 存在轻微闪烁/弹窗透底（退回 `mode=1` 立即 100% 消失），根因为 `BaldurExtSwap.inc:532-540` 入队即触发 `relbuf` 提前归还扫描中的 `IOSurface`；另定位用户反馈的扬声器音量忽大忽小并非 ADSP 断流（`ShengAudioDiag` 0 错），而是 `wuji_aw88480_acf_extract_music()` 未解析 `AW_CFG_HDR_VER_0_0_0_1`（64B DDE）致 `AW88461` `acf=0/0` 未加载 74 项原厂校准寄存器。两项修复连同 **16 KiB 逻辑页（`VM16K`）** 已排入 R156。

## R154 · 2026-12-25 39-bit GPU VA 8× 扩容、95 °C 温控释放、DPU 13 普查与 R150 NativeMetal V2 桌面实测

- [R154](records/2026-12-25-r154.md) 已通过 6 套主机消毒器（含 TSan），完成完整 3 属性 AVB2 签名 `boot.img`（`60819deb`，内层 UUID `4DF4E5AF-9E8B-37E2-B949-5B9162A42ED2`，`UNXNFAT1` 余量 `681,216` B），并将双驱动内 `BaldurNativeMetal.bundle` 升级至 R150 实测通过的 `full150`（`43d29f51`），在线无屏双回读写入 `boot_b`（备份 R153 `ec1e693a`）一次拉起。
- **根治浏览器显存崩溃**：GPU SMMU 升至 39-bit（`512 GiB`）VA（回退 `baldur-gpu-va39=0`），应用客户端 `4..47` 每进程独立 **`8 GiB`** VA（8× 扩容），`BALDUR_GPU_MAX_BOS` 扩至 `16384`，按页 BO 补 `physicalMask=0` 重试。单进程 `r154_va39_stress` 在兼容驱动实测 `2.00 GiB / 3.00 GiB`、在 NativeMetal V2 实测 `2.00 GiB` 实时 `IOSurface MTLTexture` + GPU 渲染/跨窗 32 MiB 拷贝回读均 **0 错字、0 故障、0 泄漏**。
- **95 °C 全速温控释放**：CPU/GPU 温控档位抬升至 **`95 / 98 / 101 °C`**（DDR `95/92 °C`，保留 `98/101 °C` 零延迟原始峰值急升安全墙），扩展 CPU 代理温控平滑，并新增运行时可调 `hw.baldur_thermal_limit_c`（实测 `95→70→95` 即时生效）。`< 95 °C` 下 `check151 bench`：`m2v` 达 `1267.29 FP32 GFLOPS / 49.90 GB/s / 704.36 4K fps`，R150 `full150` NativeMetal V2 达 **`1507.51 FP32 GFLOPS / 51.68 GB/s`**（`FastSync ccu_saved=1999`，`3840×2160` 合成器 `182.14 gpu_fps / p50=5.411 ms / miss=0` 如实保留）。
- **R150 `full150` NativeMetal V2 + PG27UCDM 4K120 + B 站实机验收**：单次切换实证 `WindowServer` 与 `baldur-rotate` 均加载新版原生驱动，`check151 verify` 全项 `bad=0`；用户接回 PG27UCDM 4K120 实测 B 站确认流畅正常，外屏 4K120 稳定 `120.00 Hz`（`4,920+` 次锁存 `dp_under=0`），`WindowServer` CPU 由 `85–94%` 降至 **`17.3%`**、`WebKit.GPU` 仅 **`2.2%`** 零崩溃（`0` `MTLTexture` 失败、`0` `ANGLE: ERR`）；同步捕获 DPU 13 `SID 0x0800` 实时普查（`SMR2/CB2`、空闲 `CB78`、`id2=0x5211`）。

## R153 · 2026-12-25 GPU 按页显存回退、ADSP 冷启动错峰、外屏 200 µs 分段锁存与联合调度默认启用

- [R153](records/2026-12-25-r153.md) 已通过 6 套主机消毒器（含 TSan），完成完整 3 属性 AVB2 签名 `boot.img`（`ec1e693a`，内层 UUID `E88F7142-A388-3FD8-9FCC-B8802237E2B9`，`UNXNFAT1` 余量 `702,010` B），经无屏在线 `boot_b` 双回读更新部署至 Y700 并实机验证。
- **GPU 按页 BO 显存回退**：`BALDUR_GPU_MAX_BOS` 扩至 `8192`，连续池不足时自动回退至内核非连续按页 BO + 无竞态 `map_pins` WC 映射（回退开关 `baldur-a840-paged-bo=0`）。单/双客户端压测分别实证 `880 MiB` 与 `1.7 GiB` 实时显存 0 错字、峰值软上限 `1.91 GiB` 且退出后 `paged_live=0` / `tlb_quarantined=0`；用户重型网页恢复正常打开，`WebKit.GPU` CPU 由 `82%` 降至 `12–15%`，`check151 bench` 达 `1256.49 FP32 GFLOPS` / `49.17 GB/s`。
- **ADSP 错峰与功放音量**：识别 `wifi=3` 错峰 `2500 ms`（`adsp-stagger-ms=0` 回退），4 次 SCM `wq=0` 零超时，`AudioReach` `918 ms` 上线，`afplay` 退出 0，`AW88480` 实报 `vol=86% / att=109`（较 R151 提声 `+7.5 dB`，待用户听音复验主观响度）。
- **联合调度默认化与外屏 200 µs 分段锁存**：默认启用 `7/1/1`（回退 `baldur-bw-policy=0` / `baldur-cpu-joint=0` / `baldur-gpu-smooth=0`）与 `tb-dp-latch-seg=1`（回退 `0`）。PG27UCDM 4K120 `21.28 ms` 一次锁定，`latch_us` 降至 `4318 µs`（单外屏）/`4588 µs`（双屏），双屏 4 轮内屏交换 `99.60 /s`（+9.04%）、`app_low1` +17.20%、`miss_16.67ms` −66.67%、`dp_under=0`；外屏 `dp_per_s` 为 `81.06 Hz`（低于 R152 `83.59–83.88 Hz`），兼之兼容桌面 `WindowServer` CPU 占 `85–94%` 且默认 `70 °C` 温控墙将 GPU 压在 `1000 MHz`，转入 R154 推进 DPU13 硬件翻页、外屏零拷贝与 NativeMetal 桌面实测。

## R152 · 2026-12-25 DP AUX 修复、音频音量映射与双屏 4K120 联合调度实机验证

- [R152](records/2026-12-25-r152.md) 已完成完整 3 属性 AVB2 签名 `boot.img`（`a0499ee6`，内层 UUID `920E0406-EAFB-3633-B6BF-BE58B173930E`，`UNXNFAT1` 余量 `704,076` B）并在 Y700 实机部署验证：修复 R151 在 SM8850P 实机暴露的 `DP_AUX_TRANS_CTRL` bit 9 不自清零卡顿（LTTPR AUX `530 ms → 0.86 ms`，4K120 HBR3×4 `21.86 ms` 一次锁定，`36,478+` 锁存 `dp_under=0`）与音频 `initVolPct=40%` 双重衰减偏小问题（调至 `88%` 且 `-2%/octave`）。
- 8 轮双屏 4K120 ABBA+BAAB（默认 `0/0/0` vs 联合调度 `7/1/1`，测毕已恢复 `0/0/0`）：内屏交换 `91.34 → 96.30 /s`（+5.42%）、`app_low1` `63.32 → 78.71`（+24.31%）、`app_p99` `13.13 → 10.72 ms`（−18.32%）、`miss_16.67ms` `3.75 → 0.50`（−86.67%）、`demand_over_cap` −62.48%、`busy` −14.82%，正反序一致；外屏锁存率持平（`83.88` vs `83.59 Hz`）。同步捕获 DPU13 Phase-0 实机普查（`VIG0/1 current=fc800000`、`SID 0x0800 SMR1 S2CR=2 CB2 S1_BYP`）。
- 本轮新暴露两项真机问题转入 R153 优先修复：① 重型网页+双屏 4K120 吃满 `1024 MiB` 连续 GPU 显存池（`bo_alloc ENOMEM free=19/1024 MiB max=8 MiB`、`WebKit.GPU` `Failed to allocate MTLTexture` 飙至 82% CPU）；② EDL 冷启下 `wuji_adsp_pas.cpp` 仅检查 `wuji-wifi` 未命中 `wifi=3` 致 ADSP 启动竞态超时（R152 `88%` 音量待 R153 修好错峰后复验）。

## R151 · 2026-12-25 静默重启加固、显示同步、4K120、联合调频与全外设修复

- [R151](records/2026-12-25-r151.md) 已在 Y700 实机上机验证（内层 UUID `F2A9E933-9916-32D3-974A-C86EAD284679`）：实证 `IOResources.BaldurBootResetReason` 发布、蓝牙第 1 会话零超时上线、ADSP AudioReach + 双 AW882xx 播放音乐有声、TSENS5 ch11 DDR 实时读温（`46.7–56.4 °C`）、触控/手写笔 `displayUUID` 配对与 `check151 verify/bench`；同时暴露 DP AUX `GO` 位不自清与音频音量双重衰减两项实机缺陷，均已由 [R152](records/2026-12-25-r152.md) 修正。

## R150 · 2026-12-25 NativeMetal 缓存维护、视觉修复、同步与独立探针

- [R150](records/2026-12-25-r150.md) 已在 Y700 实机（R145 内核，免重启独立进程）完成 **60 进程 ABBA+BAAB** 与 `rotate-ab` 实测（未替换桌面驱动）：全部 0 像素失配、`7,471` 次提交 `issued==retired`、`dp_under +0`。`shared-rw` **−19.62%**（`748.33 → 0.00 MiB` clean）、`layers` **−2.29%**、`rt-private` **−1.50%**（`workerToSchedule −38.1%`）、`nocopy-rw` 退休后直通 IOSurface `dc civac 30.00 MiB (60/60)`、`rotate-ab depth=3` **−1.5%**（`48.74 GB/s`）；`textures12`（+1.11%）与 `buffers`（+3.44%）存在小幅回退如实保留，两项回退环境变量均实机验通。

## R149 · 2026-12-25 启动会话与内屏控制

- [R149](records/2026-12-25-r149.md) 独立工具已编译、在线部署并实测。内屏控制固定目标后，中断和轮询均能切换并由内核确认。兼容会话八轮外屏确认率分别为 86.92 和 93.84 次/秒，维持轮询。原生桌面待复测。
- 优先排查 R145 非主动重启。完整保留启动会话边界与两种图形驱动的证据。仍未定位重启原因。用独立进程验证候选插件，区分用户态更新、策略切换和重启加载。

## R148 · 2026-12-25 双屏高负载和批次边界

- [R148](records/2026-12-25-r148.md) 在 R145 上测试了 8 轮两屏同时每秒请求 120 次移窗。串行和分担两项工作的外屏确认率分别为 85.21、85.09 次/秒。反序结果不同，未启用新默认策略。累计 4,086 次确认，无新增欠载。报告已修正日志起点丢失时的完整批次判定。
- 后续重点核对回调返回后到新帧进入校验的节奏。队首耗时减少约 1.59 毫秒，下一次校验前等待同时增加约 1.55 毫秒，原因待查。

## R147 · 2026-12-25 外屏换帧前的 GPU 请求和内屏活动

- [R147](records/2026-12-25-r147.md) 已独立编译、签名、部署，内核仍为 R145。八轮 4,399 个外屏间隔按起点前的 GPU 策略与内屏活动分组。高负载下，请求未超过上限时有 16 / 841 个间隔达到 2.5 周期，超过时为 22 至 23 / 850，另有 417 次决策过期。不能归结为单一温控问题。
- 另四轮采样开关对照存在波动，维持默认关闭。后续对齐提交、缓存维护、复制和实际配置时刻，按相同负载正反序测试单项修改。主线不改温控或缓冲所有权。

## R146 · 2026-12-25 校验外屏分段计时

- [R146](records/2026-12-25-r146.md) 主机报告支持 R145 分段计时。复算旧真机日志 14 批，新增 21 项合成检查，历史 53 项回归通过。R145 实机八轮的 38 个批尾对齐，30 个完整批次有 3,598 个有效间隔。
- 继续对齐驱动收到下一次请求、进入校验和首次通过校验的时间。保留批次与逐帧的区别，优先用已有单调时钟事件做关联。

## R145 · 2026-12-25 分段记录外屏等待下一帧的时间

- [R145](records/2026-12-25-r145.md) 已实现分段计时，内核已编译，镜像已签名，六版共 1,536 块及载荷核对通过。两套检测各通过 14 组，覆盖 120 到 121 帧和清队重入。已备份 R140，更新并两次回读 boot_b，重启后核对新内核及两个原生 Metal 进程。用户确认两屏正常。
- 4K120 外屏锁存均值为 105.67 次/秒，内屏同时每秒请求 60 次移动时为 87.80 次/秒。两屏移窗时，平均 5.53 毫秒在系统完成回调返回后至下一帧通过校验之间。要分别检查合成、调度、校验和双屏相互影响。启动时长帧与日常掉帧仍待解决。
- 另八轮将内屏目标从每秒 30 次增至 120 次，外屏平均确认率 91.80 和 91.93 次/秒，但至少 2.5 个周期的间隔由 9 增至 45。需同步记录 GPU 请求超过上限、缓存维护与复制时间，核对具体迟到帧。单轮内核日志时间戳丢失，已剔除该轮分段耗时。

## R144 · 2026-12-25 对齐外屏复制、释放和驱动确认

- [R144](records/2026-12-25-r144.md) 离线报告已用 R143 的三轮记录交叉验证。初始槽位也计入 DPU 确认，不能直接按相同批号匹配。14 个正式批尾的复制与释放日志相距 33 至 57 微秒。
- 仍需检查非批尾、重入和等待下次校验的时间。保留逐表面写入者检查和扫描槽回收顺序。

## R143 · 2026-12-25 移窗通知与外屏长间隔的时间关系

- [R143](records/2026-12-25-r143.md) 在 R140 原生桌面完成八轮交替测试。77 个至少 2.5 周期的确认间隔中，只有 2 个与记录到的慢移窗通知重合。快速拖窗仍有掉帧。
- 优先定位上一帧复制结束到下一帧校验的等待，分开检查合成、释放回调与槽位。启动后长帧和异常重启仍待复现。

## R142 · 2026-12-25 外屏相邻换帧确认的间隔

- [R142](records/2026-12-25-r142.md) 独立工具已在 R140 实测。4K120 同时移动两窗时 379/1,034 个确认间隔至少 12.5 毫秒，仅移外屏时为 232/1,193。36 个至少 2.5 个周期的间隔内，应用均已完成至少两次移窗调用。
- 继续把慢帧逐一对应到 WindowServer 合成、上一帧释放、表面校验和槽位等待。尚未解决掉帧或异常重启。

## R141 · 2026-12-25 测量移窗事件的主线程时间

- [R141](records/2026-12-25-r141.md) 独立工具已编译、验签并在 R140 上验证。八轮对照中四轮取得 227 个移窗事件样本，最长派发 8.789 毫秒，线程 CPU 仅 0.411 毫秒。未重现启动后至少 48 毫秒的移窗间隔。
- 继续分离显示确认的间隔与应用主线程阻塞。外屏仍为 4K120，系统调频和显示设置未改。

## R140 · 2026-12-25 外屏复制协作与双屏对照

- [R140](records/2026-12-25-r140.md) 已部署，完整回读，原生插件和两屏已验证。16 轮共 8,120 次外屏锁存，无新增欠载。只分担复制时 85.34 → 86.96 次/秒，反序未见稳定收益。两个开关均已恢复 0。
- R133 兼容会话两屏同时移窗，外屏实际锁存 94.99 至 104.67 次/秒。未复现原生会话中大幅受遮挡区域影响的现象。继续检查下帧校验前的空档、启动后窗口移动通知长帧、长边异常重握手与重启原因。

## R139 · 2026-12-25 按芯片与内存校验纹理回收

- 已修正 [R136 测试前提](records/2026-12-25-r139.md)。模拟 A840 和 A740 分别校验线性及 UBWC 4 纹理的回收、描述符失效与恢复。三份构建共通过 36 组及 13 项关联回归。
- 未部署。继续追踪原生双屏异常重启和真实拖窗帧时间，主机测试不计作实机验证。

## R138 · 2026-12-25 保留外屏复查期限

**已部署并回读，真机双屏已验证。** [R138](records/2026-12-25-r138.md) 合入 R134，同一帧提前收到槽位或 VSync 通知时保留复查期限，校正同址新图层计时。12 组回放、四版 1,024 块和载荷核验通过。正常重启后两进程均加载纯 NativeMetal。28 轮 4K120 移窗无欠载，短复查收益不稳定，已恢复默认。

- 已定位时间段。临时覆盖内屏背景后外屏均值 88.10 → 99.76 次/秒，队首约 5.82 毫秒不变，提交到下次验证缩短约 1.57 毫秒。下一步逐屏区分合成和请求交付，继续测长帧及热稳态。
- 内屏背景、移动区域及测试窗阴影分别对照。固定背景后远离交界处能观察到内屏零交换，外屏仍会低于 120 次锁存/秒。检查系统合成和显示通知的相位关系，保持默认阴影与外观。
- R133 兼容桌面在断屏附近的 WindowServer 崩溃栈匹配旧插件与 Vulkan 库。待查具体触发条件。与原生会话整机重启分别追踪。

## R137 · 2026-12-25 直接缓冲视图的描述符复用

**独立原生进程真机通过。** [R137](records/2026-12-25-r137.md) 只复用直接线性缓冲视图的形状输入。共享视图 12 对总时间 P50 均缩短，两组配对变化为 −6.72% 和 −7.34%。普通纹理未见稳定收益。未部署为桌面驱动，待核对实际合成命中。

## R136 · 2026-12-25 原生纹理描述符快照对照

**独立插件真机验证，普通纹理存在回退，未替换桌面。** [R136](records/2026-12-25-r136.md) 每帧像素核对共 6,048 帧通过。间隔测试共享视图的编码 P50 缩短 2.71%，普通纹理增加 1.61%。保留可选，继续缩小优化范围。A840 回收组合测试存在 UBWC 4 假设。

## R135 · 2026-12-25 双屏实时采样和兼容驱动移窗

**独立工具已编译并在 R133 实测。** [R135 双屏移窗](records/2026-12-25-r135.md) 在接收端保存 145 秒、7,249 条记录。兼容驱动的外屏锁存均值在仅外屏测试窗运动时为 112.08 次/秒，加入内屏运动后为 91.18 次/秒。继续排查跨屏合成与频率限制。

## R134 · 2026-12-25 SoCCP 打开通道时的通知重试

**随 R138 部署，未触发重试。** [R134 回放与恢复记录](records/2026-12-25-r134.md)。原版 R133 正常重启恢复长边及电池，之后再次出现非预期重启，当次自动回到兼容驱动。已在 GLINK 回放验证 56/8 停滞时仅补通知。待真机确认对端进度，独立排查双屏重启。

## R133 · 2026-12-25 外屏换帧间隔与合成开销

- **已部署，存在回退**　[实测](records/2026-12-25-r133.md)。4K120 正常扩展，快速移窗仍掉帧。逐画面短间隔复查已命中但收益不稳定，恢复默认。遮盖内屏叠放区域后外屏锁存和合成调用量显著变化。另一次重启后 SoCCP 卡在 wait-open，USB 短边正常，电池和外屏不可用，需独立定位。

## R132 · 2026-12-25 网页窗口及双屏并发对照

- **已编译，实测仍有回退**　[同尺寸对照](records/2026-12-25-r132.md) 中普通窗口约 119 次/秒。静态 WebKit 窗口在单独与双屏并发条件下，第二组平均为 110.92 和 97.80 次/秒。协作维护没有稳定提升，已恢复默认。继续定位合成提交长尾及真实拖动与模拟负载的差别。

## R131 · 2026-12-25 4K120 扩展桌面与实际拖窗

- **已实测，仍掉帧**　[外屏实测](records/2026-12-25-r131.md) 复验 4K120、2× 缩放和触控共存。真实 Safari 拖动 50 秒外屏平均锁存 80.99 次/秒，无欠载。队首平均 7.69 毫秒，等待写入者最长 37.91 毫秒。继续区分合成、内屏并发和缓存复制。

## R130 · 2026-12-25 R126 真机部署与原生桌面复验

- **已部署 R126，部分实测通过**　[实测](records/2026-12-25-r130.md) 覆盖正常重启、旁路、NativeMetal 七进程、2,880 帧独立对照、系统回读与八轮内屏移窗。共享视图的总 P50 降低约 37%，独立纹理持平。中断等待未见稳定提升，已恢复轮询。继续查间歇黑屏、浏览器滚动和外屏实机表现。

## R129 · 2026-12-25 校准 A840 主机模拟

- **已在构建机验证**　[主机模拟](records/2026-12-25-r129.md) 从传输创建起选择 A840，纠正此前只切前端的回放。两组 16 帧各 51,107 字，R120 与 R121 逐字节相同。下一步在真机复测共享视图和独立纹理。

## R128 · 2026-12-25 分层与双屏测试的末帧验证

- **已编译，待实测**　[独立 Metal 工具](records/2026-12-25-r128.md) 固定采样终点后再等回调，分层与内外屏测试逐阶段核对提交和完成数。构建机 20,000 个并发回调、延迟、失败、超时与迟到均通过。复测时同时保留应用节奏、屏幕换址和锁存数据。

## R127 · 2026-12-25 内屏中断采样的有效区间

- [R127](records/2026-12-25-r127.md) 已编译、未部署。隔离休眠和临时停用内屏中断期间的时间戳。10 万轮回放中回调次数一致，连续监听中的 50 毫秒延迟仍可识别。
- 待实测持续与间歇监听、唤醒首帧和双屏并发。R126 联合包不含本项。

## R126 · 2026-12-25 外屏清队与重接联合候选

- [R126](records/2026-12-25-r126.md) 已签名、未部署。R125 内核与 R121 原生插件，六版共 1,536 个压缩块比对通过。相对 R123 只更新内核。
- 真机恢复后，分别检查运行进程、驱动加载、像素、离屏耗时、拖窗换址与接屏。

## R125 · 2026-12-25 外屏重接与旧帧隔离

- [R125](records/2026-12-25-r125.md) 已编译、未部署。外屏根据视频流起停复查连接，拒绝跨连接代次的写入和换档。合并事件、无事件轮询和复制中途拔线回放通过。
- 待实测普通切档不掉桌面、重新插拔获取新表、睡眠换屏和键鼠共存。

## R124 · 2026-12-25 外屏队列取消和同址复用

- [R124](records/2026-12-25-r124.md) 已编译、未部署。外屏取消时清除待处理帧状态，保留当前完成回调。强制同址复用的 128 组模拟中，新帧跳过复制从 32 组降至 0。
- 待测真实取消路径、两屏并发、拔插、切模与应用退出。R123 签名包未包含本项。

## R123 · 2026-12-25 内核与原生图形插件联合候选

- [R123](records/2026-12-25-r123.md) 整合 R122 内核与 R121 插件，五版 1,280 块核对通过。未部署。保留 R116 作为上一份本地候选，R81 作为最近真机基线。
- 恢复连接后先保存现场。在同一已解锁会话内完成设备发现与独立像素对照，再安排系统级验证。

## R122 · 2026-12-25 双簇调频请求与读回时间对齐

- [R122](records/2026-12-25-r122.md) 已编译，未部署。提前调度时读回驻留按快照间隔累加，按簇比较上次成功请求。20 万次模拟回调中超窗从 10,331 降至 0，调频决策一致。
- 真机与拖窗记录对齐，分别看六核簇、双 Prime 簇的覆盖、低于目标比例及温控。

## R121 · 2026-12-25 原生图形共享视图的访问登记

- [R121](records/2026-12-25-r121.md) 已编译、未部署。构建机模拟 A840 的共享视图负载，CPU 编码 12 对中位数由 7.133 降至 3.492 毫秒，普通纹理约持平。8 帧 PM4 对照完全一致。小批和高度重叠的访问登记仍有额外开销。
- 真机先用同一程序对照 R120 和 R121 的 `views12`、`textures12`，再观察窗口合成与真实锁存。

## R120 · 2026-12-25 压缩纹理分级复制

- [R120](records/2026-12-25-r120.md) 已编译、未部署。原版 BC1 复制第 0 级会发出跨级复制命令。新版本 64 组模拟命令和构建机 192 组 BC7 数据检查通过。
- 待设备恢复后用独立包执行 `bc7-mips`。同缓冲区重叠、非对齐传输和分级复制分别验证。

## R119 · 2026-12-25 零拷贝纹理的写入权限

- [R119](records/2026-12-25-r119.md) 已编译、未部署。原版的零拷贝局部写入失败已在主机复现。修复后 77 组场景在两种环境下通过，保留原有只读与非对齐边界。
- 待测直接导入的设备写入和上屏数据。非对齐临时副本的写回单独跟进。

## R118 · 2026-12-25 内屏唤醒后重新同步扫描

- 已编译、未部署。[R118](records/2026-12-25-r118.md) 内屏扫描等待按亮屏周期恢复。10 万组正常轨迹保持，另验证连续错过、跨周期、回绕和 128 组中断路径。
- 真机待测唤醒首帧与两路计数。R116 未包含本项，R123 已合入。

## R117 · 2026-12-25 BC7 分块复制与显存预算复查

- 已编译、未部署。[R117](records/2026-12-25-r117.md) 新增 BC7 整块与原生非对齐读回。M4 Max 完成 128 个对齐场景，模拟 A840 验证非对齐命令几何。两项原始主机断言保留失败记录。
- A840 上先验证设备发现，随后检查整块、子区域、边界和行填充。需要真机数据才能判断是否改动原生复制。

## R116 · 2026-12-25 外屏内核候选包与回归基线

- [R116](records/2026-12-25-r116.md) 本地签名及四包 1,024 个压缩块回放通过。R114 内核加 R108 插件，相对 R109 仅更新内核。尚未部署。
- 使用下方[当前验收顺序](#先做什么)。设备重新在线后先保存现场，核对实际启动版本并完成会话内测试。

## R115 · 2026-12-25 原生图形设备发现与日志分离

- 已编译、未部署。[R115](records/2026-12-25-r115.md) 分离系统设备发现与插件直载，支持用独立文件记录启动标记。48 次设备发现、20 个拒绝场景、7 个模拟工厂场景和旋转回归通过。
- 待设备恢复后先保留 R84 现场，亮屏、已解锁时依次验证两条设备发现路径。未确定原阻塞位置。

## R114 · 2026-12-25 外屏传输规划、读能力与低刷新率停机

- 已编译、未部署。[R114](records/2026-12-25-r114.md) 保持原档位顺序，RGB8 传输单元无解时按实际能力尝试更大链路。修正扩展能力读取的瞬时失败处理和低刷新率末帧等待。
- 原有 76,704 个模拟方案逐字节一致，历史显示器样本可发布的组合数不变。其他时序须以新显示器实际报告为准。

## R113 · 2026-12-25 系统切换超时后的原档恢复

- 已编译、未部署。[R113](records/2026-12-25-r113.md) 修复旧桌面退出时超时导致无人重新训练、新档超时缺少重连和旧请求跨连接生效。24 个双向切换场景回放通过。
- 待实机核对回退后首次送帧、物理拔出、待机及重新接入，不额外延长系统等待。

## R112 · 2026-12-25 高刷新率外屏的消隐交接

- [x] [R112 交接时机](records/2026-12-25-r112.md) 已编译。首次窗口维持，错过后按实际时序放宽高刷双路桌面的范围并复核位置。7,971 组行号与 31,104 组链路判断通过。
- [ ] 未部署。重复直切 4K120，分开记录接收就绪、消隐、欠载和应用送帧。继续检查超时后的原档恢复。

## R111 · 2026-12-25 保留外屏实际时序与通道配置

- 已编译、未部署。[R111](records/2026-12-25-r111.md) 修正同分辨率同刷新率的两套时序导致活动项被删、首档需四通道却沿用双通道初始化的问题。HBR3 只在支持 TPS4 时发布。
- 31,104 组链路判断、模拟重复时序与实机 EDID 回放通过。待验证实际插拔、直切 4K120 和切换超时回退。

## R110 · 2026-12-25 远程桌面测试的会话检查

- 已编译、未部署。[R110](records/2026-12-25-r110.md) 增加远程图形测试前的会话检查与限时保持唤醒。构建机已验证正常和提前退出均释放，平板仍待恢复。
- 仅在已解锁的亮屏会话中启动后续图形测试。保持共享连接，退出锁屏后停止启动新任务。未更改系统登录策略。

## R109 · 2026-12-25 内核与原生图形候选包核验

- 已签名、未部署。[R109](records/2026-12-25-r109.md) 使用 R105 最终内核和 R108 最终原生插件。与 R81、R99 逐项核对，三个包共 768 块通过。旋转服务另行验证。
- 平板仍待恢复远程操作。恢复后先取回 R84 证据，确认显示和 GPU 正常，再按相同条件做独立进程与整机回归。

## R108 · 2026-12-25 着色器函数副本的完整性

- 已编译、未部署。[R108](records/2026-12-25-r108.md) 修复已编译函数复制丢失的特化字段和已完成的分箱版本。带 AIR 和不带 AIR 的缓存回归均通过。未证明帧率提升。
- 两项模拟失败与测试条件不符。继续核对 BC7 的命令和实机数据、不同内存容量下的工作集策略。

## R107 · 2026-12-25 私有 BGRA8 渲染目标布局

- 已编译、未部署。[R107](records/2026-12-25-r107.md) 在可选插件中单独测试私有 BGRA8 的非压缩分块布局。两组主机像素和 252 个离线着色器对照通过，真机待测。
- R102、R107 模拟运行库均复现函数副本缺字段、BC 非对齐数据和工作集断言失败，分开复查。

## R106 · 2026-12-25 旋转进程的提前退出与资源释放

- 已编译、未部署。[R106](records/2026-12-25-r106.md) 补充旋转进程的资源释放阶段及不足 120 帧的汇总。64 组构建机旋转、20 次镜像布局及 8 组服务模拟通过。
- R84 离线原因仍未定位。恢复后先取回原日志，核对提交和完成计数，再做独立验证。

## R105 · 2026-12-25 运行中的内屏双路扫描地址

- 已编译、未部署。[R105](records/2026-12-25-r105.md) 的 `panel-vig` 在原内屏显示路径低频读取两路编程地址和当前地址。开关默认关，模拟 10 万组放行轨迹通过。
- 真机待检查单屏、双屏和唤醒时地址、路由与读取代价。主层同步换址未验证，严禁复用仍被外屏或副层占用的缓冲。

## R104 · 2026-12-25 稀疏 GPU 提交的调频复查

- 已编译、未部署。[R104](records/2026-12-25-r104.md) 可按本次启动试验 32 至不足 50 毫秒的 GPU 提交复查。默认关闭，未改温控。
- 回放定位到错过短任务的采样窗口。待检查额外唤醒成本、交互档驻留及实际帧间隔，不能把复查等待的缩短当作帧收益。

## R103 · 2026-12-25 拖窗期间的调频与带宽统计

- 已编译、未部署。[R103](records/2026-12-25-r103.md) 为拖窗测试增加 GPU 投票分布、额外 DDR 请求时长和 CPU 两簇读回覆盖率。17 对历史快照通过，原日志报告保持一致。
- 设置前台的 12 轮记录都以高档 GPU 请求为主，仍需定位单帧延迟。待在相同前台、供电和共享条件下复测。

## R102 · 2026-12-25 单视口的连续裁剪

- 已编译、未部署。[R102](records/2026-12-25-r102.md) 只在单视口裁剪框变化时省去重复命令，720 组主机对照通过。深度标志反复变化时有额外开销。
- 保持默认关闭。待验证真机条带、浏览器、透明窗口与双屏拖动的像素和帧时间。

## R101 · 2026-12-25 桌面提交与捕获等待的关联

- 已编译、未部署。[可选 CPU 采样](patches/native-metal/baldur-ws-work.patch) 记录主线程、后台及对应捕获写入的命令量。保留原同步和硬件采样禁用条件。
- [R101](records/2026-12-25-r101.md) 通过并发、跨轮和命令一致性测试。按完成序号核对捕获与渲染，分别测前台应用、共享开关和双屏负载，正式性能测量关闭采样。

## R100 · 2026-12-25 A840 连续绘制命令的生成成本

- 已编译、未部署。[PM4 写入器](patches/native-metal/baldur-packets.patch) 共用寄存器索引。三平台 30,000 组列表、84 组连续渲染及 R98 的 240 组对照输出一致。
- [R100](records/2026-12-25-r100.md) 构建机 144 段连续裁剪 P50 从 64.146 降到 55.250 微秒。保留捕获写入同步。待测独立插件像素与设备性能，R99 启动包未变。

## R99 · 2026-12-25 外屏重试时的图像来源

- 已实现、已编译、已签名，未部署。[外屏交换](package/BaldurGopDisplay/BaldurExtSwap.inc) 在取得写入序号或清理缓存后核对图像来源。144 组重试回放中，换源后沿用旧状态的完成次数由 60 降至 0。
- [R99](records/2026-12-25-r99.md) 含 R98 可选原生驱动。与 R81 各 256 块核验通过。待验证独立插件、双屏和热插拔，保留 R81 回退。

## R98 · 2026-12-25 A840 命令的资源引用索引

- 已实现、已编译，未部署。[可选补丁](patches/native-metal/baldur-reloc-index.patch) 对 A840 无输出表且整批预算充足的命令按需建立索引。保留布局检查和写屏障。
- 构建机 240 组逐字节一致，20 对计时。864 次绘制、每次 12 条顺序引用的命令生成 P50 从 44.813 降至 24.834 微秒。平板帧率与像素仍待对照，外部 cffdump 未测。见 [R98](records/2026-12-25-r98.md)。

## R97 · 2026-12-25 外屏连续物理页缓存维护

- **已编译，未部署**　[记录](records/2026-12-25-r97.md) · 外屏 ext-flush 2 只在已固定的完整源帧上按物理段维护，0 仍为默认。6000 组布局及 54 组队首状态已回放，待真机测覆盖率、锁存、欠载和画面。

## R96 · 2026-12-25 A840 图形缓冲区按段导入

- **已编译，未部署**　[记录](records/2026-12-25-r96.md) · A840 BO_IMPORT 按物理段展开页序列并转移原数组。8252 组边界与并发回放通过，保留内屏 2048 字节末页特例。需复测首帧、复用与双屏切换。

## R95 · 2026-12-25 CPU 热点漏读与温控退档

- **已编译，未部署**　[记录](records/2026-12-25-r95.md) · BaldurScmiCpufreq / Proto。上次热点缺读时延后一次解除限温，全部缺读时保留原档。正常读数 228608 组与 R93 一致。历史 119676 个区间回放切换少 138 次，没有放宽。实机复测 held_cooling、读回频率和窗口尾延迟。

## R94 · 2026-12-25 WindowServer 主线程时间与内屏排队

- **已编译，未部署**　[R94 记录](records/2026-12-25-r94.md)。可选的 WindowServer 主线程区间与内屏排队间隔对齐，重叠部分只计一次。10,000 组区间并集与历史记录回放通过。
- **待实测**　同轮采集主线程 CPU 时间和内屏交换，对比设置与 Finder。保留捕获同步，勿启用 R81 的硬件采样。

## R93 · 2026-12-25 双屏配置下的内屏等待切换

- **已编译，未部署**　[R93 记录](records/2026-12-25-r93.md)。双屏配置可单独请求内屏轮询或中断等待，默认轮询。2,304 组开关与 650 组时序回放通过。
- **待实测**　同次启动比较 `poll → irq → irq → poll`，核对 CPU、长帧、双路计数、外屏欠载与唤醒。

## R92 · 2026-12-25 移窗长间隔与 GPU 内存计数

- **已定位时间段，工具已编译，未部署**　[R92 记录](records/2026-12-25-r92.md)。复算 R83 的 4,004 次交换。165 档从前次退休结束到下次排队前，设置为 11.905 ms，Finder 为 4.655 ms。没有将这段时间归为单一驱动等待。
- **待实测**　R90 分配差值已接入 HUD、窗口日志和 `pool`。恢复后复测各档、分开运行首次分配及复用，再对齐桌面合成时间。

## R91 · 2026-12-25 A840 满占用时的编译回退

- **已编译，未部署**　[R91 记录](records/2026-12-25-r91.md)。A840 只跳过零溢出且并发波数已达上限时不可能获选的重试。244 个输出一致，488 次缓存互读通过。构建机循环和间接参数组首次编译分别缩短 41.06% 和 35.50%。
- **待实测**　普通界面及旋转组没有稳定收益。用独立插件核对应用首帧、像素和移窗。

## R90 · 2026-12-25 A840 缓冲区清零与并发分配

- **已编译，未部署**　[R90 记录](records/2026-12-25-r90.md)。A840 常驻池大块清零不再全程占用提交锁，映射失败回滚。8 线程 16,384 次分配回收、满槽及关闭重开回放通过。
- **待实测**　按 `hw.baldur_gpu_pool` 分段记录清零、复锁与提交重叠。比较冷启动、大纹理和移窗。旋转导入不计为新分配。

## R89 · 2026-12-25 光标请求与主屏状态

- **已编译，未部署**　[R89 记录](records/2026-12-25-r89.md)。光标请求按实际更新的主副层统一分类，避免误触整屏熄灭与唤醒。61,440 组输入无新增接纳，保留既有格式和回退。
- **待实测**　真实独立副层到达、探测到期、光标交还及待机唤醒。日常配置继续单层。

## R88 · 2026-12-25 A840 着色器重复编译

- **已编译，未部署**　[R88 记录](records/2026-12-25-r88.md)。`--air-hoist` 只跳过 A840 的等价候选，保留完整的全局地址回退。四组共 228 个输出及 456 次跨版本缓存命中通过。构建机界面组首次编译中位 3.515 → 2.706 ms，旋转组无稳定收益。
- **待实测**　A840 独立插件对照、应用首帧与像素一致性待恢复访问后验证。

## R87 · 2026-12-25 旋转启动长帧分段

- **已编译，未部署**　[R87 记录](records/2026-12-25-r87.md)。可选计时覆盖六笔匿名预热和服务前 120 笔，分出源、编码、提交、等待、后处理和交还。旧真机 70 组回放及构建机 32 组旋转、10 组镜像内存测试通过。
- **待实测**　区分冷启动与热重启。核对新导入、等待与提交线程时间。R82 启动时 1,654 ms 峰值原因尚未查明。

## R86 · 2026-12-25 内屏 120 Hz 对照档

- **已编译，未部署**　[R86 记录](records/2026-12-25-r86.md)。内屏显式 120 Hz 对照档通过 DisplayID Type VII 描述原生时序。两方向和 1,450 组不变性回放通过。外屏 EDID 和默认 165 调度不变。
- **待实测**　默认档旧合成时钟仍截断。需核对系统首选项、双路扫描与实际移窗，以及 120 档是否重现 R29 的双周期间隔。

## R85 · 2026-12-25 内屏双路扫描计数

- **已编译，未部署**　[R85 记录](records/2026-12-25-r85.md)。跨帧读到左右差 1 时有条件复读一次，HUD 分开显示实测扫描率、交换与外屏锁存。历史 14 组有效窗口两侧均为 119.889–120.222 Hz。保留原有调度与物理时序。
- **暂时阻塞**　远程登录尚未恢复。恢复后先保留 R84 现场，再验证计数合拢、待机前后样本隔离和窗口有效位置变化，复测触控及外屏。不能用构建机回放替代实测。

## R84 · 2026-12-25 旋转输出与远程阻塞

- **暂时阻塞**　[R84 记录](records/2026-12-25-r84.md)。R81 锁屏后原版旋转测试预热等待，最后一次 GPU 提交、完成相等，随后 SSH 登录和屏幕共享均无响应。恢复访问先查启动时间、日志、进程、驱动和供电。不把文件长度当作故障定位结果。
- **已编译，未部署**　移窗程序记录测试卡请求位置，旋转程序可选检测输出缓冲位置与 Metal 启动阶段。报告区分变化、重复与未知。构建机 24 组旋转、15 组镜像内存验证通过。内屏真机回读与采样开销待测。保留 tile 行跨度 33。

## R83 · 2026-12-25 内屏回调与事件分发

- **已部署，实机验证**　[移窗与内屏回调](records/2026-12-25-r83.md)。更新用户态移窗和离线报告工具，校准连续时钟，同窗比较 CPU / GPU 温控档位、忙时和 GPU 需求超限。保留原有温控与驱动。
- **仍有长帧**　16 轮、4,004 次完整交换。35 个完全落在追踪内的应用长间隔各有 3 次完成回调。设置前台每秒移动 30 次时，内屏仍交换约 56 次。检查实际位置变化、重复画面与生产开销。

## R82 · 2026-12-25 原生桌面复测

- **已部署**　[R81 原生插件](records/2026-12-25-r82.md) 通过整包回读，内核仍为 R75。七个进程映射已核对。Core Image、预览、Safari 本地页面和单个对话框回归通过，未覆盖所有透明与条纹问题。
- **存在长帧**　内屏共享下 16 轮移窗，设置 120 次、Finder 7 次应用间隔 ≥48 ms。Finder 异常轮中，上一帧完成至下一提交的间隔增加约 4 ms。下一步对齐应用与内核时钟并同步记录忙时与温控。
- **未采用**　72 轮离屏对照未证明资源别名加速和扩大数组复用有普遍收益。保留原实现。外接屏、实体触摸与键鼠本轮未测。

## R81 · 2026-12-25 A840 硬件采样故障与恢复

- **已恢复**　[诊断与分块对照](records/2026-12-25-r81.md)。旧硬件采样在第一笔带时间戳的提交卡住共享 GPU，正常重启恢复 R77。旧插件不要启用硬件逐通道分析。尚无运行中复位能力。
- **已编译，独立进程实机验证**　默认板级补丁在 A840 上阻止旧硬件分段采样。仅构建机重放触发判断。正式版常规路径回归通过，未替换系统驱动。可选 CPU 诊断新增实际清理范围和字节数。
- **未采用**　15 轮计数、30 轮计时。减小描述符块后清理量下降，12 纹理耗时未改善。保留原值。后续验证提交前资源元数据查询和 GPU 停顿恢复。

## R80 · 2026-12-25 内屏提交流程

- **实机验证**　[内屏提交流程与旧层释放](records/2026-12-25-r80.md)。16 轮移窗，8 次短时追踪，2,810 次完整交换。前帧结束至下一次提交平均间隔设置 11.83 ms、Finder 4.46 ms。校验与映射约 1.60 / 0.89 ms，旧层尾段约 0.76 / 0.83 ms。
- **已实现**　baldur-frame-report.py --iomfb 仅分析 R75 单内屏 S0x3180 追踪。保留原有同步和默认温控。后续拆分共享表面与本机合成，继续核实真实锁存和层回收。
- **后续故障**　R80 测量结束后，额外的 NativeMetal 硬件时间戳采样卡在 GPU 队首。不要重跑该硬件采样，转用 CPU 分段诊断。

## R79 · 2026-12-25 原生 Metal 对象保留与缓冲区绑定

- **已编译，独立进程实机验证**　[缓存与绑定对照](records/2026-12-25-r79.md)。新增 --retained-cache，默认关闭。54 轮选型与 48 轮正式对照，12 纹理总耗时 P50 降 7.54%，双纹理降 2.31%。双纹理和缓冲区的 P99 略升，扩大样本后再判断。
- **已部署**　仅更新用户目录的 baldur-native-probe。新增 buffers 检查顶点、片元的同槽绑定、偏移和同偏移换对象。系统插件仍为 R77，内核为 R75。
- **研究中**　核对每帧 IOSurface 准备及旧层释放耗时，保留原同步和完整回收。未验证实际桌面收益或外接屏回归。

## R78 · 2026-12-25 窗口移动和旋转交还时序

- **已部署，实机验证**　[移窗、玻璃效果和 GPU 等待对照](records/2026-12-25-r78.md)。已更新用户态测试工具，内核与插件保留 R77 组合。八轮对齐 7,612 个交还间隔。设置前台 60 次应用长间隔中，每次仍有至少两次旋转交还，收帧时 1,070 次采样都在 Prime 核。
- **已定位部分开销**　设置前台，窗口移动事件在长间隔内平均占约 31–34 ms。应用栈可见同步显示配置查询，WindowServer 另有共享表面合成与 GPU 等待。8 轮完成中断对照未稳定改善尾部，已恢复轮询。测试程序合并玻璃效果后交换率改善，无法据此推断全系统收益。
- **研究中**　保留事件、同步及默认温控，复测无共享状态下的相同窗口。核对交还期间约 0.8 ms CPU 开销来自何处，再决定是否更改显示节拍。继续验证内屏双路锁存与自动分层，现场回归触控、键鼠和 DP 高刷。

## R77 · 2026-12-25 原生插件资源索引与桌面复核

- **已部署，实机验证**　[版本记录](records/2026-12-25-r77.md)。保留 R75 内核，WindowServer 和旋转进程已核实加载新原生插件。固定绘制量，按命令缓冲区区分编码、后台处理、调度至完成和返回。32 轮离屏对照 R69，12 纹理和双纹理总耗时 P50 分别缩短 11.37% 和 6.26%。仅测试版启用逐段日志。保留兼容启动，单次原生标记已消耗。
- **仍有掉帧**　共享状态下做 20 轮内屏移窗。系统设置在前台的原始窗口实测 54.66 和 49.82 次交换/秒，切到 Finder 为 118.46 次。首尾两轮应用循环合计 64 次达到 48 ms，GPU 队首未新增 16 或 48 ms 事件。主线程合成和捕获等待仍需拆分。不能据此判断无共享或外屏效果。
- **下一步**　把移窗、旋转请求和归还时刻对齐，分别检验应用、合成、排队与扫描。保留 IOSurface 写入同步，复查视觉效果与捕获负载。继续查 R76 的意外重启、带屏启动、双路实际锁存、触控和外屏 4K120。温控及显示设置未改变。

## R76 · 2026-12-25 纹理缓存、资源跟踪和桌面合成

- **已编译，独立进程实机验证**　[纹理及资源补丁对照](records/2026-12-25-r76.md)。用已安装的 R69 对比组合候选，12 纹理总耗时 P50 从 4237.10 降到 3829.35 µs，双纹理从 882.85 降到 838.75 µs。32 轮逐帧像素检查通过，没有 CPU 和 GPU 受限增量。两个构建开关默认关闭，尚未在系统桌面验证。
- **已部署测试工具，继续定位**　R75 内核和 R69 桌面下，屏幕共享期间做 26 轮内屏移窗。保持遮罩面积不变，露左边时约 52 次交换/秒，露右边约 93 次，全部遮住约 117 次。热限制时长解释不了这组差距，捕获开销仍在。保留原显示、捕获同步和温控。
- **存在回退**　另外一轮分段测试期间设备意外重启，未获取可定位的崩溃记录。已恢复 R69 单次原生会话。先保留主机端逐轮日志，区分插件、渲染阶段数、唤醒和系统负载。未更换启动镜像。下一步验证同条件桌面移窗、本地无共享对照、外屏、触控及副层。

## R75 · 2026-12-25 GPU 完成中断与移窗长帧

- **已部署，实机验证通过**　[完成中断和前台窗口对照](records/2026-12-25-r75.md)。核对原机设备树后接入 INTID 332。收到 119178 次完成中断，空中断为零。R69 原生插件、R72 旋转和新版浮窗已运行，48 帧交替写入回读零错误。已恢复轮询。R73 副层修复随内核部署，副层仍待实测。
- **已定位复现条件**　共享连接中，保留「登录项与扩展」窗口可见。系统设置与 Finder 在前台时移窗循环 P95 平均 44.59 和 7.88 ms。中断使部分离屏负载耗时下降，尚未证明复杂桌面提速。两种前台状态的绘制量、主线程 CPU 和线性表面捕获等待差异很大。
- **研究中**　脱离共享会话复测，拆分前台控件与侧栏合成、跨进程写入者、旋转队列和真实锁存。保留捕获同步。中断默认启用前补齐电源状态和长稳验证。继续保留双屏、多点触控、外设和温控的回归任务。

## R74 · 2026-12-25 桌面合成与旋转交付

- **实机验证通过**　[同轨迹内屏移窗和 Iceland 对照](records/2026-12-25-r74.md)。新增临时背景和请求频率选项，已安装到 Y700 Bench。原桌面与遮挡背景平均 102.86 和 119.75 次交换/秒。单独降低移动请求频率没有改善。在原桌面下每帧约 352 次绘制，旋转进程收到请求至交还缓冲平均 4.398 ms。
- **已编译，独立进程实测**　两种存储模式、两个方向交替 CPU/GPU 写入，48 帧共 277,831,680 个像素零差异。已知写入者的优化未改善 P95，跨进程脏区通知尚未验证。继续运行 R71 内核、R69 原生插件和 R72 旋转服务。
- **研究中**　拆分 WindowServer 合成、跨客户端 GPU 排队、完成中断和唤醒，测量两路 DSI 锁存。为内屏旋转输出设计与 DP 分离的缓冲区，保留原有写入依赖与线性回退。真实双屏快速拖窗和持续温控仍需验证。

## R73 · 2026-12-25 DPU 第二层请求恢复

- **已编译，未部署**　[内核与主机回放](records/2026-12-25-r73.md) 修正副层拒绝导致已排队画面被撤回的问题。按更新位隔离旧主层标识。110 项显示状态检查、6,170 项生成代码检查通过，签名和载荷比对通过。平板保留 R71 内核与 R72 用户态服务。
- **待实机验证**　单独验证双路锁存、探测过期、拒绝后恢复和故障回退。日常项的外屏和内屏副层仍共用扫描缓冲，自动分层未验收。
- **研究中**　三分钟持续移窗时 CPU 受限时间增多，GPU 忙碌占比下降。继续区分全屏切换时的偶发队首等待、常温持续降速与短时帧间隔波动。

## R72 · 2026-12-25 内屏自适应调度和旋转耗时

- **已部署，实机验证**　[旋转服务与 HUD](records/2026-12-25-r72.md) 已在 R71 内核和 R69 原生插件上运行。内屏移窗四轮各 36 秒，继承和自适应调度平均 90.33 和 92.61 次交换/秒。两组各 4,800 个稳态收帧间隔中，超过 16.7 ms 的次数为 17 和 6。抽查 38,656 个像素无差异。暂未达到稳定 120 次交换/秒。
- **已编译，未采用**　八条缓存线一组的清理循环与缩小旋转临时区分别测试，未观察到可重复的桌面增益。保留原插件及完整缓存维护。
- **研究中**　已核对居中、移动、实色、半透明的四张合成图，系统仅公布一层。继续检查第二层格式拒绝后的恢复、未更新的表面引用和内外屏缓冲区共用。尚待重测 4K120 双屏、实际输入、重启回退和长期功耗。

## R71b · 2026-12-25 旋转服务与长帧测量

- **已编译，临时服务实测**　[四轮 36 秒移窗](records/2026-12-24-r71.md)中，系统服务默认和交互线程的交换率均值分别为 93.39 和 96.54 次/秒，差约 3.4%。保留 R71 镜像与原启动配置。低帧率指标仍有波动，双屏和长时间功耗待验。
- **实机验证**　移窗程序可指定时长，旋转程序每 600 个收帧间隔汇总一次 P50、P95、P99、1% Low、长帧、失败和核心分布。保持原有默认行为。继续分开观察应用请求、主屏交换、旋转收帧与 DPU 锁存。

## R71 · 内屏交付、双簇调度和多纹理回读

- **已部署，实机验证**　[内屏计时](records/2026-12-24-r71.md) 将正常主屏 GPU 交换分为十段。四个窗口共 2,400 次，校验到队首平均 1.66–1.68 ms，父类完成约 0.72 ms。CPU 并发时到达间隔由 4.33–4.41 增至 4.77–5.12 ms。两侧扫描约 120 Hz。R71 只更新内核，两个原生进程沿用 R69 插件。
- **已编译，临时进程实测**　旋转线程可选交互优先级，Prime 核收帧采样从 0.3–1.1% 增至 99.7–99.9%。关闭逐帧追踪和 WS 分析后，移窗由 96.00–96.25 增至 101.67–101.84 次交换/秒。慢帧改善未获证实。恢复原服务，长时温控、功耗和双屏并发待测。
- **实机验证**　原生探针新增 `layers`，每帧 92 张纹理、368 次绘制、94,208 像素回读。系统插件和两版独立插件通过。256 槽资源表未改善总耗时中位数，未合入。
- **研究中**　区分 IOSurface 映射与释放、异步提交及合成开销，保持原有缓存和写入依赖。开机首批旋转最长 575 ms。Safari 旧标签恢复报错，刷新后像素检查通过，继续跟踪首次加载。R71 的 4K120、触控、键鼠、DPU 分层及长期稳定性仍需验证。

## R70 · 旋转、缓存维护与双簇调度

- **已编译，独立进程实测**　[缓存维护与交付计时](records/2026-12-24-r70.md)。新插件以八条缓存线为一组，保持原维护范围与同步。离屏旋转单帧平均值的中位数由 1178.05 降至 1065.00 µs。新旋转进程抽查 25,856 个像素无差异。正反向、双槽镜像与三缓冲离屏测试通过。系统插件和启动镜像保留 R69。
- **已定位部分开销**　前台移窗约每帧 368 次绘制，调用线程等待完成消耗约 0.1 ms CPU，归还扫描缓冲消耗约 0.7 ms CPU。前台移窗和两路 CPU 并发均未证明桌面交换速率提升。并发时交互和用户发起的基准任务分别有 97.3%、96.9% 的采样在 Prime 核。
- **实机复核**　恢复 R69 后，两段各 600 次交换中，两路面板均约 120 Hz，分别有 214、258 次交换间隔跨两个扫描周期。内核准备扫描平均仅 7 µs。校验至退休路径还有约 2.2–2.3 ms 待分解。
- **研究中**　拆分显示工作循环、父类完成通知与下一帧交付，核对双路面板计数、硬件 VBlank、GPU 完成和超时。保留单缓冲完成顺序和逐画面写入同步，继续定位窗口合成开销。不要将窗口失去焦点后的低负载样本混入正常前台对照。
- **待验证**　R70 在 WindowServer 中的长期表现、Safari 首次画布读回、双屏和触控回归。继续按 R69 保留开机与并发时的长帧问题。

## R69 · 原生图形命令编码与内屏移窗

- **已部署并实机验证**　[A840 寄存器索引与内屏对照](records/2026-12-24-r69.md)。原生单次启动中两个系统进程均加载新插件。内屏「登录项」可见时，单独移窗 88.84–89.67 次交换/秒，并发 CPU 84.50–85.17 次/秒。系统计算读回、索引、三类遮罩及 66 个渲染编码器的逐像素测试通过。
- **已定位**　每帧后台 FFI 耗时由约 3.8–4.0 ms 降至 1.7–1.9 ms。后台完成等待仍约 5 ms。独立 GPU 测温降低了需求受限时间，未证明能提高移窗吞吐，已恢复模式 0。
- **研究中**　分析 GPU 完成至旋转提交、显示服务返回和硬件翻页的各段耗时。保留开机长帧与并发隐藏窗口 P95 回退。Safari 首次检查 Canvas 2D 全图读回不符，重新打开及两次重启后未复现。复测标签恢复、首次绘制和读回同步。
- **待验证**　R69 外屏 4K120 扩展、双屏快速移窗、USB 和触控回归。高刷验收分别统计应用循环、内屏缓冲交换、外屏硬件锁存、扫描频率和欠载。

## R68b · PD 快充低电流维持

- **实机验证通过**　[原装 PPS、插拔与电流回读](records/2026-12-24-r68.md)。Hephaestus Thermal 1.2 已安装。两次启用可维持约 0.1 A，手动关闭可恢复快充。拔线恢复原上限，重插等待实际升压再限流。恢复原上限后接电重启，开机任务自动重新启用，实测 +76 mA。此功能不证明电池物理隔离。
- **已定位**　「系统设置 → 通用 → 登录项」可见时，带阴影移窗并发测试从约 118 降到 73–77 次交换/秒，普通充电和小电流模式都出现。关闭阴影无明显改善。跟踪 WindowServer 背景处理、提交排队和 GPU 旋转，保留设置窗口可见的验收用例。
- **待验证**　短边 PD 输入、普通 5 V、扩展坞与外屏同时使用、不同充电头、休眠唤醒、长期满载、限流中异常重启的恢复。保留 R67 接电后意外重启记录，原因未明。

## R67 · GPU 独立测温与供电

- **实机验证通过**　[独立温度、移窗和 Metal 对照](records/2026-12-24-r67.md)。11 路 GPU 传感器和温控面板 1.1 已部署。CPU 代理能高估也能低估 GPU 热点。试验后已恢复模式 0。
- **存在回退**　GPU 独立调节时电池供电的 FP16 单轮中位吞吐下降 15.9%，一级往返 13 次。单独移窗约 120 次交换/秒。充电并发 CPU 工作时 112–113 次/秒。继续核实频率、带宽、充电路径与硬件 VSync。
- **研究中**　机主要求 PD 快充自动旁路。核实本板 USB 类型、电压、电流、电池温度和充电电流上限，区分电池低电流维持和物理隔离。退出快充恢复原策略。保留温控与两口数据功能。

## R66b · 传感器与持续性能

- **实机验证通过**　[分簇测温与线程落核](records/2026-12-24-r66.md)。八线程热点中位 74.8°C，最高 79.0°C，CPU 非零温控档占时 97.64%。停载后约 5 秒降至 45.9°C。默认阈值未改。
- **存在回退**　八线程 CoreMark 179930 次/秒，较 R65b 回升 3.65%，比 R64 低 2.79%。高优先级单线程保持 Prime。继续测跨簇迁移和持续性能。
- **已定位**　带阴影移窗时 GPU 需求超过上限占时 11.63%，温控由 CPU 代理。核对 TSENS5 的 0–10 号 GPUSS 通道，11 号 DDR 不采入。双路计数实测 120 Hz，应用仍按 165 Hz 运行，硬件 VSync 和欠载覆盖仍需补齐。Safari 新开本地页零错误像素，旧文件标签恢复失败。

## R65b · CPU 双簇调度

- **实机验证通过**　[Edge 调度与落核样本](records/2026-12-24-r65.md)。8 核在线，交互和用户发起两类工作均优先 Prime，固定整数任务分别提高 20.2% 和 20.8%。默认、实用和后台任务单独运行时留在六核簇。原生插件索引及遮罩 48 帧通过。
- **已修复并验证**　初版 R65 丢失启动器窗口参数，R65b 已恢复 13,941,866,496 字节，排除页数为零。四个入口均需保留 `window-auto=0 memory-outside=2` 及 `armcpu-edge=1`。
- **存在回退**　同一脚本八线程 CoreMark 中位数从 185099 降至 173592。短负载证实八核均有工作，仍需核对迁移频度、温控驻留、持续吞吐及交互并发。保留 R64 回退。外屏与锁屏后拖动未回归。

## R64 · Safari 及本地跑分

- **实机验证通过**　[A840 分支栈与合成回归](records/2026-12-24-r64.md)。Safari 本地页横条消失，双画布恢复。系统插件索引与三种遮罩共 48 帧通过。Safari 起始页弹窗点击后仍有背景。其他弹窗、登录框闪动、双屏拖动继续观察。
- **实机验证通过**　同一内核下完成 CoreMark 单线程、八线程及 Metal FP32、FP16、拷贝各三轮。八线程温控非零占时超过 95%，单线程 Prime 簇平均回读较低。后续用相同负载对照大小核调度。Geekbench 已卸载并停止提交。
- **实机验证通过**　[外置散热器下的温控与换帧](records/2026-12-24-r64.md#加装散热器后复测)。八线程热点中位 72.5°C，非零温控档占时 97.2%，停载后快速退出。单线程和两轮移窗没有限频。两路 INTF 均实测约 120 Hz，系统仍报告 165 Hz。已扩展 HUD、文本和温控采样。
- **已定位，待开发**　核对内屏实际时序与系统刷新率发布，复查 81.8°C 瞬时采样的通道来源，区分 CPU 温控档、GPU 实际受限和显示供帧。保持默认温控。
- **已编译**　Android ARM64 同源对照，使用[共用脚本](scripts/run-coremark.sh)。缺少原生 Android 实测，不以其他机型代替。
- **已编译，尚未部署**　独立的 XNU Edge 内核，需要匹配双簇初始化参数。R64 仍是 Clutch。保留可完整回退的 R64 镜像。

## R63 · 索引绘制、合成器与大小核

- **实机验证通过**　[系统插件](records/2026-12-24-r63.md) 索引累加和三种遮罩测试共 48 帧通过。**已定位**　Safari 横条与 WindowServer 同时捕获到片元分支栈 64 被限制为 63 的校验拒绝。弹窗透明、解锁闪动仍需逐场景回归。
- **已运行，成绩暂时阻塞**　[R62 上的 Geekbench 7 CPU 和 Metal、Android 基线及独立负载](records/2026-12-24-geekbench7.md)。两次结果页均拦截。三次单线程测试的最忙核都在 E 簇，八线程能覆盖全部核心。高负载温控和前台调度分开测试。
- **开发中**　按任务优先级改善大小核分工，保留系统温控和全核并发。对照同平台 Wuji 与 Caihong 的 Edge 实现。独立验证导入大块内存和连续 GPU 地址耗尽。

## R62 · 原生绘制和系统应用

- **实机验证通过**　[R62 遮罩复现、系统插件和分段计时](records/2026-12-24-r62.md)。桌面日历、天气文字恢复。三组遮罩各 36 帧均通过。回退入口和内核保持不变。
- **已定位**　Safari 和 WindowServer 记录 PM4 绑定管线拒绝，另有连续索引绘制合批漏画。核对管线被拒的参数，保留无关管线的合批。浏览器条纹及登录解锁回车后闪动单独复测。
- **研究中**　补入 Geekbench 7 CPU、Metal 实机验收，记录软件小版本、供电、温度和测试条件。分别对照同型号 Android 单核和多核。GPU 接口分列。外屏实机恢复连接后再测拖窗与并行缓存清理。

## R61 · 快速拖窗和日常应用

- **已部署、实机验证通过**　[原生会话和记录](records/2026-12-24-r61.md)。R61 保留 R60 原生驱动与旧驱动回退。新增 CPU 两簇固件均频、GPU 忙时和请求驻留、内外屏差分计数及 HUD。内屏稳定后移窗每 600 次交换用时 5084 / 5117 毫秒。后续仍需区分真实 VBlank、重复内容和丢帧。
- **已定位**　R60 外屏快速移动 AppKit 窗口仅 67.66–69.40 次锁存/秒，去阴影约 72。交帧前等提交线程平均 4.27–4.55 毫秒。下一步计入后台线程的 CPU 提交时间，按表面查明等待范围。
- **已部署、外屏待测**　成功复制后的源释放通知、可切换的双线程缓存维护、锁存和欠载计数。先确认连接与真实模式，再对照默认串行和并行。保留此前已验证的扩展和镜像路径。
- **存在画面问题**　Core Image 变化图样、Safari WebGL 2 和 Canvas 2D 读回通过。截图核对了浏览器、Preview、系统显示设置。桌面日历和天气小组件文字仍残缺，先复现纹理采样和混合，暂不切换日常默认插件。
- **研究中**　[对照 Caihong 的 v519 记录](https://github.com/breezeczz/UniXNU-caihong/commit/83d6ea5b9251d26afcfd7d17043fa1d9a4d85dca)。分层、直接取数、硬件 VBlank、UBWC、游戏与视频负载仍需单独验收。独立 VM16K 分支完成 XNU 片段测试，扩展内存和旋转映射仍有阻塞，日常保持 4 KiB。

## R58 至 R60 · 原生 Metal、显示同步和持续性能

- [x] [R60 实测](records/2026-12-24-r60.md)。R59 修复内屏末页，纯原生双进程接管，用户报告画面异常。R60 去除轻量提交的进程级共享节流，本轮用户确认画面正常。旋转抽查 33,536 个像素零差异，恢复系统服务后驱动 600 次交换用时 5 秒。
- [ ] 内屏系统报告 165 Hz，但这轮持续动画约 120 次/秒。核查下一次 drawable、系统合成节奏、硬件 VBlank、首次显示尖峰和冷机至热机的长帧。继续复测 R59 反馈的画面问题。

- [x] [实现、实测和对照数据](records/2026-12-24-r58-r59.md)。R58 一次性原生启动已验证 WindowServer 加载、系统 Metal 计算和离屏绘图，旋转服务导入失败后由电脑触发普通重启，回到原驱动。保留多点触控、默认外屏热插拔和单独的手动分层入口。
- [ ] **NativeMetal**　继续复测双屏与长时间稳定性。拆分 GPU 执行与主机等待，逐项验证缓存、GMEM、UBWC 和三缓冲。切换默认前保留旧驱动回退能力。
- [x] **外屏逐画面同步**　R60 接屏读到 25 档，4K120 扩展单独动画 119.99 / 119.92 次换址/秒。双屏同时动画 108.10 / 108.36 次/秒，2280 次快照中 18 次提前等待目标。
- [ ] **双屏长帧和带宽**　每帧缓存维护从约 1.5 毫秒上升至 2.6–2.9 毫秒。优先评估缓存、带宽与写入归属，测模式 0 和 2 同条件对照，保持未确认时的全局等待。复测 4K120 直切、镜像、带屏启动、亮灭屏及拔插。始终按接收端实际报告的模式和链路能力选择。
- [ ] **硬件 VSync、DPU 自动分层**　核对硬件锁存、真实换址、合成和图层释放。先验证独立光标，再验证视频和 UI 的遮挡、分片、缩放，失败时保留单层路径。
- [ ] **持续性能**　同一负载对齐 CPU 频率、GPU 忙时、队列深度、缓存和 DDR 请求、热点温度及长帧。分开验证轻交互、桌面拖动和游戏，记录冷机与热机。无实测前不照搬不同 SoC 的固定频率和功耗阈值。
- [ ] **Metal HUD 与验收**　并列显示实际屏幕更新、应用提交、等待、GPU 时间、P50/P95/P99、热限频和掉帧。固定画质、渲染尺寸、帧生成与垂直同步，保留原始记录在本地。
- [ ] **硬件编解码**　先核对本机视频固件、SMMU 和缓冲区格式，从 H.264 短片逐帧校验开始，再验 HEVC、10 位、硬编及视频层直接显示。

## R56 / R57 · 日常桌面、热插拔和远程更新

- [x] [实现与实测记录](records/2026-12-24-r56-r57.md)。R56 真机通过 macOS 远程进入 Bootloader、Fastboot 状态查询、continue 返回桌面。Wi-Fi 管理工具完成备份和相同镜像的无写入提交，独立回读一致。
- [x] 同一镜像内安装原驱动与 NativeMetal。第 1 项日常桌面保留多点触控，R57 将外接显示器热插拔合入日常项，第 2 项提供相同功能和详细日志。原内屏手动 DPU 分层测试单列，避免与外屏共用扫描缓冲。
- [x] R56 → R57 真机 Wi-Fi 更新，完整回读后进入 Fastboot，通过 continue 启动默认桌面，重启后的系统端再次备份核对。普通 USB 电脑线未误报显示器，触控和短边键鼠设备已枚举。
- [ ] R58 已验证普通重启，继续验证带屏启动、熄屏插拔、唤醒、反复接入拔出和换屏。确认多指手势、键鼠、扩展与镜像、系统显示设置、EDID 档位和 HiDPI。
- [ ] 一次性启动已核实 WindowServer 接管，手选第 3 项和原生双屏性能待复核。标准桌面仍走原驱动。优先解决帧时间和多层合成，持续记录真实更新次数和长帧。

## R55 · Adreno 840 原生 Metal 优先

- [x] 在 R54 真机核对 WindowServer 映射，现用前端仍加载 Vulkan Freedreno 动态库。保留 R54 作为已验证的桌面对照。
- [x] [R55 原生 Metal 及重启记录](records/2026-12-24-r55.md)。A840 独立进程已通过 256 项计算读回、四种旋转、双布局镜像和 1080p、4K 绘图。第一版会卡住共享 GPU 队列，已修正提交顺序和计算波宽。
- [x] 新增独立构建入口。保留 R54 系统桌面作为对照。普通重启补入 PSCI SYSTEM_RESET，候选镜像签名、载荷及干净目录重建通过。
- [ ] R58 已验证系统加载和普通重启，仍需完整桌面和性能对照。独立 NativeMetal 的第一轮 4K 绘图中位数 1393.7 µs，原版 424.2 µs，反序复测仍慢。拆分提交与 GPU 等待后再评估默认后端。
- [x] R56 已验证系统请求进入引导程序。当前 ABL 命令表没有临时启动命令，开发迭代使用管理员 Wi-Fi 更新。
- [ ] 对照真实换址、GPU 等待、拷贝开销、温度与长帧。单独验证 UBWC、GMEM 和 DPU 真实分层。继续处理高刷直切超时和均衡失败重试。

## R54 · 4K120 供数及黑屏恢复

- [x] [R54 开发与验证记录](records/2026-12-24-r54.md)。按实际双像素节拍申请显示供电和临时分频，失败重新枚举，补运行中欠载检测。接入真实缓冲释放通知，分开测量 GPU 等待与显示槽位等待。
- [x] 实测 4K60 约 54.5、4K 约 97 Hz 为 85.3、1440p120 约 115.2、1080p120 约 110.4 次换址/秒。4K120 平均 4.0–4.1 ms 等 GPU，3.4 ms 刷新缓存和复制。内屏保持单层，短边 5 个 USB 设备、6 个 HID 接口。重新接入长边恢复 HBR3 与 21 档。
- [ ] 缩短 GPU 等待、缓存维护和整帧复制，低分辨率查槽位等待。复测持续热机、实际鼠标、系统镜像与休眠唤醒。
- [x] 4K120 实际桌面已确认，2820 次锁存未采到欠载，切回恢复分频和电源请求。首次两次交接超时均自动恢复 4K60 桌面。
- [ ] 由当前时序计算可用消隐窗口，修复直接 60 → 120 Hz 超时。限制接收端均衡失败后的自动重试。按实际链路能力重建列表，避免 4K60 与 1080p60 循环。
- [ ] 检查内屏真实释放回调，继续验证独立光标与窗口分层，保留单层启动。

## R53 · 通用外屏、DPU 与持续性能

- [x] [R53 外屏与性能记录](records/2026-12-24-r53.md)。EDID 逐项匹配或动态计算参数，按本次接线能力过滤。五份样本交叉回放通过，保留超宽屏和无 1080p 输入的屏幕。按首选详细时序识别尺寸，读取原色、白点和 Gamma。
- [x] 增加双路欠载采样、外屏锁存唤醒与扫描相位校正、CPU 交互期 8 ms 采样、GPU 短时升频和带宽请求。主机回放通过。
- [x] 真机发布 21 个时序。已核对 1920 × 1080 点对应 3840 × 2160 像素的 2× 模式。用户确认 1440p120 与 4K 约 97 Hz 扩展正常，动画分别约 111.0、86.0 次换址/秒，4K60 复测约 53.7 次。
- [ ] 首次连接时系统仍可能只渲染 1080p 后放大，继续验证 HiDPI 默认选择、系统镜像与真实 1080p 输入。
- [ ] 解决 4K120 蓝屏及回退黑屏。实测 MDP 532 MHz，双像素节拍需 548.875 MHz，5/5 欠载。硬件退回 60 后没有新帧，软件重接可恢复。加入自动重接、运行中欠载检测，核实供电和时钟。
- [ ] 在相同负载下对比 1080p120、1440p 和 4K60 换址率、间隔抖动及两簇和 GPU 热机表现。区分重复帧、长帧和接收端标称刷新率。
- [ ] **内屏 DPU 分层**　核实缓冲释放回调注册与实际通知。R47 的人工叠加已通过，独立提交未确认。保持单层启动，先用鼠标验证光标独立提交和撤层，再测应用窗口与休眠。
- [ ] 复查 xHCI 次级中断和短边键鼠，复测带屏冷启、热插拔和唤醒。

## R52 首要目标 · 设置中选择 4K 桌面

- [x] [R52 完整高分辨率路径与主机验证](records/2026-12-24-r52.md)。预留独立 64 MiB，增加全宽 1440p60、双路 4K60 和 4K120，支持缩放及黑边。保留原有桌面与诊断模式。
- [x] 用户已确认 1440p60 单路全宽和 4K60 双路原生扩展。实机发布 6 档，验证 1× 和 2× 桌面尺寸、两侧换址和 1440p60 ↔ 4K60 恢复。4K60 原生约 53.0 次换址/秒。
- [ ] 修复 4K120 纯蓝。区分历史欠载和连续欠载，测显示核心时钟与带宽，失败时自动恢复之前的桌面。
- [ ] 记录真实 xHCI RTSOFF，减少次级空闲中断，复测带屏启动、短边键鼠和反复热插拔。
- [ ] 复测 720p 缩放与系统镜像。

## R51 · 提高独立桌面的实际帧率

- [x] [分开外屏同步时钟和提交唤醒](records/2026-12-24-r51.md)。增加等待原因和锁存用时统计。主机回放通过。
- [x] 用 R50 同一程序复测两档及切换恢复。120 Hz 约 109–110 次换址/秒，60 Hz 约 51.5 次。短时可到每周期一次，平均仍有提升空间。
- [ ] 处理 720p 逻辑缩放和系统镜像。两者可进入系统状态，但提交被拒，恢复 1080p120 扩展后再次测试通过。先记录实际源和目标矩形、表面尺寸、格式与丢弃原因。

## R50 · 在系统设置中管理外屏

- [x] [R50 请求队列修正与自动接入](records/2026-12-24-r50.md)。主机回放通过。第 2 项亮屏插线自动接管，保留手动停止、测试图和等比镜像命令。
- [x] R50 第 2 项自动进入扩展。用户确认两屏内容不同、橙色卡片移动、窗口跨屏、60 → 120 Hz 切换。就绪掩码和双槽锁存均已核实。
- [x] R51 已提升真实送帧速度。将重试与垂直同步通知分开，减少每次错过就等待整帧的情况。保留队列就绪、GPU 完成和扫描槽互斥。用相同的独立窗口和实际换址速率复测。

- [x] [R48 实现与主机验证](records/2026-12-24-r48.md) 包括独立显示服务、IOAV 模式、工作队列、单层 BGRA 复制和硬件换址。主机模拟覆盖正常切换、超时回退、热拔插和 15 组链路异常。编译通过，实机验收单列。

- [x] [R49 提前注册与真机记录](records/2026-12-24-r49.md)。第 2 项提前发布外屏，已挂接 2 个客户端。系统能列出两屏，用户从 1080p120 改到 1080p60，接收端重锁且系统读数随之改变。停用后恢复单屏。
- [x] R49 两档均为 0 次桌面换址的问题已在 R50 修复。区分入队验证与提交时的完成标记。
- [ ] 在 macOS「系统设置 → 显示器」继续验证系统镜像、主屏与排列，再切回扩展。
- [ ] R51 的首轮模式为 1280 × 720 60 Hz、1920 × 1080 60 / 120 Hz。验证来回切换、重复选中、失败回退、拔插、息屏唤醒与键鼠共存。禁止把内部等比镜像的 2304 × 1440 缓冲冒充完整的 2560 × 1440 桌面。
- [x] **4K120 测试图真机通过**。PG27UCDM 的 USB-C 输入显示 3840 × 2160、120 Hz 棋盘。DisplayID 1097.75 MHz，长边 pin C、HBR3 四通道、RGB 6 位，约 30 秒 RX 和锁定各 8/8。短边 5 个设备、6 个 HID 接口在线。P0 计帧状态没有观察到边沿。
- [ ] R52 已接入双混合器和独立缓冲，实机结果见顶部。4K120 的 RGB 8 位需要另外解决传输带宽、DSC 与 FEC。CTA 1188 MHz 尚未上机。
- [ ] R47 从就绪到提交平均 0.567 ms 的一轮，活跃采样约 75.9 次换址/秒。R48 的 1080p120 CPU 镜像实测就绪到提交平均 20 微秒，锁存另需约 4.96 ms，60 秒含静止共 1296 次换址。不同负载和缩放路径不能直接横比。

## 已实测通过的部分

- [x] R34 内屏第二层覆盖和撤销测试两次，色块可覆盖移动的窗口。
- [x] R39 单层桌面可用。启动时自动恢复独立保存的 CPU / GPU 首档，卸载配置可恢复默认值。
- [x] R41 两台 USB-C 直连显示器均观察到棋盘图。
- [x] R42 外屏独立扫描和 9 次换址，PG27UCDM 可见交替画面。
- [x] R43 在 PG27UCDM 上看到平板锁屏镜像。重发后持续 60 秒，934 次换帧，120 次链路检查通过，未采到欠载。两次退出均确认 CTL1 刷新归零，67 个配置字一致。
- [x] R43 在同一 USB-C 输入读出 25 条时序，包含 4K 240 Hz。实际输出仍为 1080p60。
- [x] R44 短边扩展坞和长边 PG27UCDM 同时连接，测试图可见。接入和停止前后，5 个 USB 设备的编号均未改变。
- [x] R45 短边接扩展坞、长边接 PG27UCDM，看到解锁后的桌面镜像。成功轮连续 60 秒通过 120 次状态检查，5 个 USB 设备在接入前、镜像中、退出后保持同一组编号。**5 次镜像请求只有 1 次进入正常换帧**。

## R47 实机联调

[真机与开发记录](records/2026-12-24-r47.md)

- [x] 修正空 USB 口一直锁在长边的策略。两个口同时有主机候选且无设备时先试短边。保护已枚举和复位中的端口，空口收到新提示后先试一次，仍空再按 2.5 秒轮询。主机已回放 R46 的双插状态和旧扩展坞撤线残留状态。
- [x] 保持原有 P0 画面，先让 INTF0 首槽锁存，在新帧第 0 至 16 行切换。等过一整帧后再检查两个不同帧的接收端同步。观察上限 2 秒。连续缺失且双通道均衡仍正常时，完整恢复再在原连接代次重训一次，跳过棋盘，直接从 INTF0 发视频。切换模式和拔线都不会继承桌面请求。
- [x] 主机回放通过 447 项，含 48 次完整工作线程流程。R46 真机的 8 组起始行在模拟中落到 0 至 2 行。检查接收端同步抖动、热拔、清理失败、断钟与重试上限。仍需实际显示器验证。
- [x] R47 编译与签名通过。96 MiB 镜像摘要为 `9bd363920654105e19da3278ed20ce9c560ecf4f3ecde0613717aacab808a9ea`。解开 256 块后比对 7 个文件，只有内核变化。
- [x] 1080p60、1440p60、1080p120 三档色卡均在首次切换时同步，每档完成 9 次换址、18 次链路检查，恢复 67 个配置字，未采到欠载。用户确认蓝紫两张 Y700 色卡交替且键鼠可用。
- [x] 第 1 项两口同时接入选中短边。第 2 项带两根线启动时短边 5 个设备、6 个 HID 接口，长边可投放桌面。
- [x] 原旋转程序在 1080p60、1440p60、1080p120 各完成 60 秒桌面镜像。临时启用 GPU 缩放，1080p120 两个完整窗口分别换帧 1870 和 2873 次。一次静止时发生 HPD 低，5.419 秒内无新帧，已正常退出。再次连接恢复 60 Hz 棋盘，用户读数为 60。
- [ ] 修正重连后一次 `blank timeout gen=5 frame=7:419`。本次未切换，在下一次手动请求时成功。降低消隐期循环内读寄存器的开销。同时处理静止桌面在首次新提交前仍保留测试卡的问题。
- [ ] 再测仅接显示器一段时间后加接短边、失步重训、热拔与唤醒。长期目标仍是稳定的桌面镜像，常用项不自动输出。

## R46 开发进度

**R46 启动镜像已完整回读。** 第 2 项进入 macOS，8 核、约 13 GiB 内存、430 GiB Data、Wi-Fi 和内屏 GPU 旋转正常。键鼠先接短边、等到可以操作再接长边显示器。以下测试不增加启动项。[开发记录与复测顺序](records/2026-12-24-r46.md)

- [x] 使用 PG27UCDM 的完整时序核对 1080p120 和 1440p60，复算五组 TU。R45 原有三组 1080p60 时钟、链路寄存器与恢复值在主机模拟中一致。
- [x] 在 R45 的 Adreno 840 上运行 `--test-mirror`，两种输出布局各测两槽。外屏 10,782,720 个像素检查通过，内屏旋转和未写区均无差异。未改常驻旋转程序。
- [x] 第 2 项重复切换 1080p60 五次，首次与重发各 0/5。1440p60 和 1080p120 各一次，首次及重发也均超时。7 次均锁存首槽并恢复 67 个配置字，未进入交替色卡或镜像。
- [x] 用户确认短边先接好再接显示器后键鼠都能用。5 个 USB 设备编号在试验期间不变。
- [x] R47 已修复空口提示阻止轮询的问题。双插启动能保留短边，继续复测不同接入顺序。
- [ ] R47 保持原流的方式已出图。直接从 INTF0 发首帧的重训路径尚未在实机触发。
- [x] 第 2 项 `dp-pattern-1440` 和 `dp-pattern-120` 已完成色卡和桌面实测，另有 120 Hz 显示器读数。镜像需单独触发。重插恢复 1080p60。连续运行仍限 60 秒。
- [x] R47 共 11 次进入 DPU 配置，10 次接收端跨帧同步，6 次完整桌面各通过 120 次检查，3 次色卡、1 次被 HPD 中断、1 次消隐超时。每次都归还 67 项配置。3 轮 GPU 缩放时 CPU 外屏复制均为 0，已恢复原程序。
- [ ] 120 Hz 仍有重复帧。用户确认 120 的那轮，60 秒换帧 2873 次，取连续 46 组每 60 次换址的计数区间估算约 75.9 次/秒。补记源帧、无可用槽、相邻锁存跨过的实际扫描数，区分静止与漏帧。
- [x] R47 第 1 项 `plane-flip` 跨双 DSI 交替换址 9 次，共 10 次锁存，地址一致，拒绝 0，撤层 8.269 ms。
- [ ] R47 第 1 项 `cursor` 已限时试开 15 秒并自动撤回，`surfaces=0 cursor_only=0 rejects=0`。检查能力读取和真实提交掩码。保持默认单层。
- [x] R46 第 2 项内屏原客户端下，固定整数测试各五次，单线程吞吐量中位数 600.6 Msteps/s，八线程 4738.0 Msteps/s，校验值分别稳定为 `9af6e349` / `467b82a8`。Metal 两种头文件路径各 262144 个浮点数、Core Image 4096 像素，以及匿名双槽缩放 10782720 像素均无差异。四帧旋转加缩放用时 1474–1519 微秒。该测试不含外屏锁存。
- [x] R46 记录到 WindowServer 队首 6377 首次持续等待 51.063 ms，至下一次观察时已退场，时间上界 68.843 ms。首次记录时为 1000 MHz、CPU/GPU 温控均第 1 档、队列深度 3，不能仅凭此认定瓶颈归属。
- [ ] 对比相同初温和负载下的触摸唤醒、孤立提交、积压与持续渲染。用 `head48`、`from_first_us` 和温控限档时间关联长帧。保持原来的温控档位与持久化。

## 先做什么

在新设备证据出现前，区分已上机、仅编译和离线回放。下表为当前顺序，前文逐版记录保留各自当时的结论。

| 优先级 | 范围和当前证据 | 下一次验收 |
| --- | --- | --- |
| P0 | [原生桌面](records/2026-12-25-r82.md) 七进程已核对。[远程访问](records/2026-12-25-r84.md) 阻塞。 | 保留原进程、原日志与调用栈，核对重启、当前插件、GPU 队列和供电。使用 [会话检查](records/2026-12-25-r110.md) 和 [设备发现](records/2026-12-25-r115.md)，保持同一远程连接。 |
| P0 | Safari、预览、Core Image 有通过记录。历史条纹、透明弹窗与登录闪烁仍需覆盖。 | 同一页面及弹窗在冷、热缓存下拍图并做像素对照。实际提交、完成和画面分别检查。 |
| P1 | [移窗记录](records/2026-12-25-r83.md) 中 35 个完整长间隔各有三次完成回调。 | 在同一供电与温度下比较设置和 Finder、共享与本地、120 与 165 调度。对齐窗口位置、GPU 写入与完成、旋转、DPU 锁存和双路计数。报告 1% Low、P50/P95/P99。 |
| P1 | 已有手动分层和硬件边沿记录。日常内屏仍需完整的翻页与自动分层验收。 | [双路地址](records/2026-12-25-r105.md) 先观察、再测换址和光标。检查老帧释放、遮挡与跨分片，随后测试独立视频层、缩放和压缩。保持单层回退。 |
| P1 | [独立测温](records/2026-12-24-r67.md) 与 [PD 小电流维持](records/2026-12-24-r68.md) 已上机。 | 核对两簇调度、GPU 请求和实际频率、DDR 与缓存带宽、功耗、温控滞回及持续负载后的桌面恢复。温控默认值保留。 |
| P2 | [4K120 扩展](records/2026-12-24-r60.md) 单屏动画约 120 次换址/秒，双屏同时约 108 次。 | 复测 [R126](records/2026-12-25-r126.md) 的热插拔、直接切档、失败回退和低刷退出。镜像、双屏、扩展坞与键鼠同时使用分开验收。DSC、FEC、高色深及 4K240 待验证。 |
| P2 | 音频、蓝牙、视频编解码、睡眠唤醒及关机重启仍需逐项核对。 | macOS 27.3 主线已全面采用 16 KiB 逻辑页（`VM16K`，iPadOS 保持 4 KiB）；继续推进 R170 内屏 3 缓冲 DPU13 硬翻页、Metal ICB（GravityMark）、前摄 RAW10/UVC、DP 1.4a 8-bpc DSC 1.2 + FEC 与 AV1 `0x4000003` 修复。 |

## 创始人建议逐项核对

以下两表保留早期 R30 至 R45 的测量条件。当前进度见上方验收顺序和对应版本记录。

| 项目 | 已有证据 | 还要做 |
|---|---|---|
| 零拷贝 | 内屏使用 GPU 旋转。R35 两个稳定窗口平均约 1.11 和 1.05 ms。 | 横屏仍有全帧读写。核对能否由显示硬件直接取横向源，分开统计全帧读写和直接扫描。 |
| 三缓冲 | R42 两项均配置 `ca-triple-buffer=1`，R35 旋转服务复用了三个源表面。R42 外屏有两个独立扫描槽。 | 验证排队深度、输入延迟和过期帧丢弃。内屏仍固定扫描同一缓冲区。 |
| BGRA | R42 正常项统计 1200 张 BGRA，GPU 路径 1162、CPU 路径 38、直接扫描 0。R42 两张色卡按每行 7680 字节写入，用户确认能看到交替。 | 补外屏色序、灰阶、边缘、非紧密行距测试，单测 HDR 与半浮点。 |
| GMEM 片上显存 | R30 重混合每轮 73 次中 71 次选 GMEM，单次绘制选系统内存。12 轮对照检查 138,915,840 像素，差异 0。 | **R42 的 Metal 进程确认 `TU_DEBUG=sysmem`**。插件按启动参数优先使用系统内存，部分临时附件仍可用 GMEM。进程统计未开启，桌面比例未知，须对照自动策略。 |
| UBWC 压缩 | R30 单独对照期间画面卡住且远程连接中断。没有完整故障日志。 | 直出保持关闭。先排查同步、布局和休眠，不能据此断定崩溃根因。 |
| 硬件 VSync | R35 两段各 600 次交换用时 5 秒，分别成功等到 596 和 600 次硬件边沿，超时 0。R39 另有一段 594 次硬件边沿和 6 次快速通过。 | R42 空闲采样为 `no-client`，仅有按需中断证据。测连续交互和待机恢复后的帧间隔。相邻样本出现过 600 次耗时 6.8 秒。系统调度上限 165 Hz 不等于实测扫描率。 |
| DPU 分层 | R34 实机两次确认双色层盖在移动窗口上。R38 自动公布双层后两次黑屏，R39 起恢复单层。 | 等待真实应用独立提交。R42 外屏换址不计作内屏自动分层。 |
| 并行着色器编译 | R30 热缓存 12 个管线请求，双工作队列两轮完整耗时 9.64 / 9.26 ms，同步 23.25 / 14.78 ms。 | 按进程选择开启。R34 首轮异步总时长反而更长，须测真实页面冷启动。 |
| 缓存读取 | 已有磁盘缓存和预编译路径，热缓存任务可重复完成。 | 分开测命中、未命中、读取和重新编译。系统设置慢还涉及本地化资源读取。 |

## CPU、GPU 与长帧

早期基线。独立 GPU 温度、PD 和后续长帧测量见 R67、R68b、R83、R103。

| 项目 | 实测及判断 | 下一步 |
|---|---|---|
| CPU | R42 报告 8 核，固件档位回读峰值为两簇 3629 / 4608 MHz。已按负载、触摸和温度调节。 | 测热机驻留时间、线程放置和触摸到升频延迟。峰值不能说明持续性能。 |
| GPU | Adreno 840 已参与真实桌面。R42 正常项前 1200 次旋转完成，失败和放弃均为 0。驱动可容纳 48 个客户端，实测上限与同时在跑的客户端数分开。 | 1200 / 1000 / 826 MHz 是温控策略上限。补实际时钟、队列占用和持续渲染测量。 |
| 每帧同步 | R42 常用项前 600 次旋转前观测到 499 次已追平，95 次同页候选，6 次仅有其他任务。 | 验证写入清单、完成序号和缓存可见性，确认没有漏等才能跳过无关等待。 |
| 长帧 | R35 队首观测到 48.522 / 49.147 ms，当时 GPU 策略档为 1200 MHz。R38 又捕获 49.290 / 48.456 ms。 | 对齐帧号与队首进度。一次队首停顿引发的多个等待超时只计一次。 |
| 温控 | 内核有默认首档 CPU / GPU 各 70 °C，软件保存的 68 / 69 重启生效，已恢复默认。R42 日志仍使用 CPU 温度源。 | 验证 GPU 独立测温，测温控滞回和帧时间波动。 |
| 设置首次加载 | R30 SettingsHost 短采样 41 个样本中 26 个涉及本地化，18 个涉及读文件，可能重叠。 | 同一页面测首次和二次打开，区分进程启动、资源读取、着色器和首帧等待。 |

## 外屏验收表

| 阶段 | 状态 |
|---|---|
| 长边 USB-C 直连 | R41 的 PD2706、PG27UCDM 各看见 1080p60 棋盘图，均锁定 9/9。 |
| 扩展坞 HDMI 与键鼠 | R39 识别显示器和 5 个 USB 设备，拔插 HDMI 时键鼠可用。视频输出待测。 |
| 独立 DPU 扫描 | R54 双路退出恢复 112 项寄存器，差异为 0。确认 4K120 桌面双侧锁存。 |
| 外屏镜像 | R43 第二项手动触发。PG27UCDM 上确认锁屏画面。输出 1920 × 1080、60 Hz，内屏保持原生。CPU 取样缩放平均 2.365 ms，峰值 6.463 ms，未计映射和缓存刷新。 |
| 桌面实测 | R45 第二项在 PG27UCDM 上显示了解锁桌面，用户反馈分辨率和帧率偏低，未感到明显延迟或卡顿。真实信号 1080p60，内容 1724 × 1080。成功轮 1647 次翻页，等待硬件锁存平均 9.113 ms，发生在独立工作线程。 |
| 扩展桌面 | R50 起支持设置中切换模式和跨屏拖动。R54 已确认原生 4K120 扩展，直接切换与热插拔仍需优化。 |
| PG27UCDM 的 USB-C 输入 | 已解析 4K 60 / 120 / 240 和 1440p 60 / 120 Hz 等时序。此轮未解析出 1440p 144 / 165 / 240 Hz，不能外推其他接口。DSC 有能力位，FEC 在 D0 前后均读到 0xff，能力待确认，两者均未开启。 |
| 分辨率及刷新率 | R53 按实际时序和接口能力发布。R54 用户确认 4K120 2×，动画实测约 94–96 次换址/秒。 |

### 早期显存与传输限制及当前进度

R45 扫描槽每个 10 MiB，共两个。R46 的 1440p60 试验只存横屏桌面和每侧两列填充，按 RGB888 紧密排列。2304 × 1440 × 3 = 9,953,280 字节，单槽还剩 532,480 字节。LM4 负责左右各 128 像素黑边，桌面实际占 2300 × 1440。这个布局只适用于等比镜像，完整 2560 × 1440 的 BGRA 独立桌面仍需更大缓冲区。

早期 HBR2 双通道有效带宽约 8.64 Gbit/s。R52 起已有两个 32 MiB 槽，R54 直连已实测 HBR3 四通道。下表用外屏 BGRA 每像素 4 字节计算独立缓冲区，线路用 PG27UCDM 报出的像素时钟乘以 RGB 8 位的 24 bit 估算，尚未计额外开销。

| 外屏目标 | 单帧最小空间 | 未压缩线路估算 | 首先要解决的问题 |
|---|---:|---:|---|
| 1080p60 | 7.91 MiB | 3.56 Gbit/s | 首次视频同步、键鼠联测与长时间连续运行 |
| 1080p120 | 7.91 MiB | 7.13 Gbit/s | 297 MHz，色卡与桌面已出图，显示器读数 120，持续内容帧率另计 |
| 1440p60 | 14.06 MiB | 5.80 Gbit/s | 241.5 MHz，RGB888 桌面颜色正常，清晰度提升 |
| 1440p120 | 14.06 MiB | 11.95 Gbit/s | R53 实测用户确认 120 Hz，R54 约 115 次换址/秒 |
| 4K60 | 31.64 MiB | 12.80 Gbit/s | R52 已验证原生和 2× 显示，支持四通道输出 |
| 4K120 | 31.64 MiB | 26.35 Gbit/s | HBR3 四通道有效带宽 25.92 Gbit/s。DisplayID 时序的 RGB 6 位需 19.76 Gbit/s，R54 已通过扩展桌面 |
| 4K240 | 31.64 MiB | 54.99 Gbit/s | 验证发送端与接收端协商、DSC、FEC 和传输速率，当前不能承诺可用 |

显示内存压缩 UBWC 和外屏链路压缩 DSC 解决不同的问题。只启用其中一种，不能同时消除显存、扫描和传输的全部限制。

保留事项包括蓝牙发现与连接、动态壁纸闪烁。NPU 本轮暂缓。技术细节见[实机记录](records/2026-12-24-r38-r39.md)。每次实机测试后更新本页，并将未能复现或恢复失败的项目保留为待办。
