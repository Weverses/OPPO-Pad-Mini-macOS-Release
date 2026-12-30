# OPD2515 上的 Hexagon CDSP

macOS 已能按需启动原厂 CDSP，经 FastRPC 连接 Root PD，并从 DSP 读取计算能力。应用层使用独立的 [OPDNativeNPU C 接口](../tools/tablet/OPDNativeNPU/README.md)，由内核管理计算进程及其 DMA 映射，无需链接图形驱动。能力查询和计算结果分两节记录。NativeMetal 插件经守护进程使用同一套接口，默认关闭。

## 主线移植验证（2026-12-28）

基线 `55fb074`，RAM 内核 `3df22e31-clean`，NativeMetal-A829 `e7742ea`。OPD2515，ColorOS 17.0.0.104(CN01) 固件，Android `_a`，macOS 27.3（26C5035r），SIP 开启。默认镜像仍使用 AdrenoMetal；[构建与切换说明](BUILD_FROM_SOURCE.md#nativemetal-和-hexagon-的可选-ram-镜像)。

| 检查 | 结果 |
|---|---|
| 主机回归 | 无缓存 Gate C：131 通过，缺少 librime 头文件跳过 1 项键盘测试。通过独立的 ANE 跨进程、模型和过程映射测试。 |
| 镜像回读 | 默认、NativeMetal + NPU、另加 ANE 三份镜像内核一致。两份实验镜像分别使用 961、971 字节启动参数，均核对了 CDSP 保留区、回退驱动、签名及信任项。默认镜像未上机。 |
| 图形 | 在 `--npu` 和 `--npu --ane` 两份镜像上分别用系统 Metal 设备渲染 128×128 图像。原图与 Core Image 运行时反色各 16,384/16,384 像素正确。 |
| 直接计算 | 使用本次构建的 [OPDNativeNPU 套件](../tools/tablet/OPDNativeNPU/README.md)，模块 ABI `0x0001001d`。HVX 与 HMX 的 32×32×32 FP16 矩阵乘法分别通过；常规诊断 616/616、HMX 专项 359/359 通过，均已释放 User PD。 |
| 系统识字 | 使用与内核配对的 ANE 服务和已安装的同 ABI NPU 服务，执行 `native-session.sh vision`。两张合成图各跑 4 轮，中英文转录 8/8 匹配；去掉首轮后，6 次耗时中位数 3,346.92 ms。 |
| 交付与退出 | 80 次真实 DSP 计算，错误 0；其中 62 次采用 NPU 结果（检测 53、方向 2、Latin 2、中日文 5），另 18 次采用 CPU 对照。桥接请求 194/194 完成，注册和撤销各 1 次。退出时已核对 Apple 任务与 IOResources，GPU lost、SMMU 错误和 NPU 超时均为 0。 |

四次直接计算会话结束时，传输计数为 `cancelled=4 unsolicited=4`，后续识字窗口内未增加。ANE 服务撤销后 `offline=13`，不计入已完成的请求。系统任务注册恢复不保证已缓存的模型句柄可复用；结束实验应切回不带 `--ane` 的镜像。本次第二次进入 GBL 时首次等候 45 秒超时；重新枚举后已核对唯一设备及 `product=canoe`，成功启动对照镜像。未在本次组合重测深度休眠、Geekbench 7 或两款应用的手动选字复制。

### 对照镜像：识字恢复与 Metal 选路

同一内核、同一插件，不加 `--ane`。VisionKit 仅列出 GPU 和 CPU，两张图转录 2/2 正确。普通客户端连接平板原有的 ABI `0x0001001d` 服务：50 次开关会话、计算中终止测试子进程、双客户端并行验算均通过，区域、图和字节计数回到零。压力测试与下表计算结束后，服务累计完成 147 次，计算错误 0；GPU lost、SMMU 错误和 NPU 超时均为 0。

[驱动测试程序](https://github.com/Weverses/NativeMetal-A829/blob/e7742eadb36e5265527a0b6e1645ee2b67c8d452/objc/NativeAdrenoMetalV2/npu/tests/Check.mm)对每种图分别运行 `NM_NPU_OFFLOAD=0` 和 `1`，均设 `NM_NPU_FP32=1`，调用 `npu_metal_check bench <图名>`。10 种图 × 2 种缓冲区策略 × 2 种开关状态，40 项均通过。启用卸载的 20 组中有 8 组实际采用 NPU；48 份 NPU 输出与独立 Metal 结果比较，最大相对 L2 误差 0.153%（向上取整）。

表中是**启用卸载时同轮选路**的 GPU / Metal + NPU 候选耗时，单位 ms，取 3 次预热后试算的中位数。只有数值合格且 NPU 执行时间不超过 GPU 的 90% 才卸载。两种缓冲区策略的选路一致，保留 GPU 的行也列出试算耗时。

| 合成图 | 复用缓冲区 | 新分配缓冲区 | 实际采用 |
|---|---:|---:|---|
| sr256 | 8.311 / 7.474 | 8.535 / 7.304 | NPU |
| sr512 | 14.512 / 16.907 | 15.050 / 14.977 | GPU |
| mobile192 | 3.622 / 3.900 | 3.161 / 3.901 | GPU |
| mobile224 | 3.394 / 4.223 | 3.469 / 4.316 | GPU |
| seg256 | 2.708 / 3.550 | 2.536 / 3.500 | GPU |
| seg512 | 7.238 / 7.815 | 7.189 / 7.418 | GPU |
| face192 | 0.876 / 1.484 | 1.172 / 1.644 | GPU |
| gemm512 | 1.749 / 1.078 | 1.788 / 1.157 | NPU |
| gemm1024 | 16.524 / 2.358 | 16.945 / 2.289 | NPU |
| gemm2048 | 180.127 / 11.445 | 181.440 / 11.541 | NPU |

## 移植前的应用验收

[原生实况文本测试](../tools/tablet/OPDNativeNPU/ane/README.md)已在 SIP 开启的 OPD2515 上通过。RAM 内核 `0e1617b5-6f2bf6cc` 保留 Apple 任务，由后台分析服务调用 Hexagon，前台应用使用默认显示配置。NativeMetal 需包含 Core Image 运行时编译宏修复。**「预览」和「照片」大图均正常显示**，原生选中并复制了 `River 7373`（请求 403、425）和 `Forest 7377`（请求 527），图案编号均与系统接收的 HVX 检测结果一致。

同一次注册中，VisionKit 中英文识字 8/8，测试两个应用后另起客户端再测 2/2。后一次窗口内，检测、方向、Latin/Cyrillic 和中日文卷积段共 20 次计算均交付 NPU 结果。整场 NPU 完成 261 次，计算错误 0。**临时服务退出后不能继续使用该实验配置**：实测两张图均返回空文本。切回保留图形修复、不启用 `--ane` 的 RAM 镜像后，识字 2/2 正确。

## 实机结果

`OPD2515_17.0.0.104(CN01)`，Android `_a`，macOS 27.3（26C5035r）NativeMetal RAM 启动，测试内核 `ec08dff3-bd6c333b`。两次独立的能力请求（`ctx=0x20040`、`0x30040`）都返回 `ret=0`，字段完全一致。

| DSP 返回字段 | 实测值 |
|---|---:|
| ARCH_VER | `0x8381` |
| HVX_SUPPORT_64B / HVX_SUPPORT_128B | 0 / 6 |
| VTCM_PAGE × VTCM_COUNT | 8,388,608 B × 1 |
| HMX_SUPPORT_DEPTH / HMX_SUPPORT_SPATIAL | 0 / 0 |

两次查询之间清空了控制页。PAS 37、18 均认证成功，SMP2P 从 `0x2` 变为 `0x6`，临时电源投票已释放。查询后 GLINK 收发计数为 16/19，丢包为 0。CB11 的 FSR 为 `0x400`，UFS 映射前后相同，系统 `fault_mask=0x0 smmu_err=0`，GPU `lost=0`。

HMX 两个字段为零，只说明此接口没有报告这两项能力。HMX 必须单独取得计算资源锁、实际执行矩阵指令，并与 CPU 参考结果对照。不能用 HVX 运算代替矩阵单元验证。

## 计算结果（2026-12-27）

内核 `0e1617b5-a21d9aa4`（dev v0.5.3 基线），计算模块 ABI `0x0001001c`，RAM 启动。HMX 可用，尽管能力查询报告 0：在 unsigned User PD 中取得计算资源后，以模式 0 加锁成功。

| 项目 | 实测 |
|---|---:|
| 诊断用例，与 CPU 参考逐元素比较 | HVX 590/590，HMX 348/348 |
| DSP 时钟，无投票 / 有投票 | 1,248 / 1,862 pcycles/µs |
| HVX 六个上下文，FP16 输入、FP32 累加 | 84.8 G MAC/s |
| HMX 32×32×32 FP16 矩阵块 | 221 M 块/s，约 7.2 T MAC/s |
| VTCM 读 / 写，DDR 读 / 写（六线程） | 614 / 671，47 / 45 GB/s |

下表为普通进程经系统 NativeMetal 插件（`333e811`）运行 MPS 计算图的耗时，单位毫秒，三轮中位数，程序重复使用缓冲区。NPU 一列包含格式转换、进程间通信和写回，图为 FP32，须同意按 FP16 计算。360 次由 NPU 返回的结果都与另一次 GPU 计算比较，相对 L2 误差最大 0.23%。这些图按常见网络结构合成，不代表具体应用。

| 计算图 | GPU | Metal + NPU |
|---|---:|---:|
| 超分 256→512 / 512→1024 | 15.3 / 24.4 | 8.0 / 15.4 |
| MobileNet 形式 192 / 224 | 14.5 / 26.0 | 6.5 / 7.2 |
| 分割 256 / 512 | 9.9 / 16.2 | 4.5 / 8.3 |
| 人脸关键点 192 | 5.8 | 2.2 |
| 矩阵乘 512 / 1024 / 2048 | 4.2 / 11.8 / 34.9 | 1.7 / 3.1 / 9.3 |

GPU 调频使单轮差异较大，例如 MobileNet 224 为 19.7–30.0 ms。`npu_metal_check` 使用每次不同的随机输入，64 项小图、168 项奇数尺寸和多图变体全部通过。系统驱动的 34 项回归通过。休眠只验证了宣布后未真正入睡的情形，包括有任务在执行时；深度休眠尚未实测。未测量长时间负载下的功耗。

### Geekbench 7：有无 NPU

2026-12-27，Geekbench 7.1.2，`geekbench7 --gpu Metal`。同一次开机（内核 `0e1617b5-a21d9aa4`）、同一系统驱动（插件 `00dcee6`，模块 ABI `0x0001001d`），热身一轮后按无、有、有、无、无、有的顺序各跑三次，每次从 28–32 °C 开始，两种配置最高都是 83 °C。只有 `NM_NPU_*` 环境变量不同。用到 NPU 的成绩写作“Metal + NPU”，不当作 GPU 成绩。

| | 三次总分 | 中位数 |
|---|---|---:|
| Metal | 13,146 / 13,160 / 13,288 | 13,160 |
| Metal + NPU | 14,613 / 14,786 / 14,465 | 14,613（+11.0%） |

三对分别提高 11.2%、12.4%、8.9%。每次有 NPU 的运行约 1,217 次 NPU 调用，超时、隔离和 SMMU 错误均为 0；无 NPU 的运行没有计算任务。免费版不显示单项分数，下表来自插件记录和日志时间。

| 神经网络 | 结果 |
|---|---|
| 超分辨率，48×48→192×192，980 次 | 968 次由 NPU 完成。单次 40.7→6.7 ms，相对 L2 误差最大 0.04%；整项从一次调用到下一次由约 45.7 ms 降到约 13 ms，提升几乎全部来自这里 |
| 背景虚化，144×256，200 次 | 约 190 次由 NPU 完成，误差最大 0.15%。网络本身 23.5→7.8 ms，但整帧没有变快：单独各测五次，GPU 平均 25.1 ms，NPU 平均 26.3 ms。网络离开 GPU 后，GPU 由 900–1,150 MHz 降到 195 MHz，其余合成变慢 |
| 人脸跟踪，640×640，200 次 | 留在 GPU。FP16 结果的相对 L2 误差为 1.23%，超过 1% 上限；在 Mac 上以 FP32 计算同一计划也有 1.21%，主要来自权重转为 FP16。此外约一半调用到来时仍有其他 GPU 任务未完成 |

### 调频和功耗对照（另一版内核）

同一插件、另一版 RAM 内核 `0e1617b5-03845f47` 上，Metal 一次为 13,362，Metal + NPU 两次为 16,408 和 16,197。超分辨率相邻调用间隔为 7.7–9.0 ms，背景虚化为 13.4–14.5 ms。这里的测量次数和调频策略与上表不同，不合并计算提升幅度。

**调频。** 网络交给 NPU 后，处理器、GPU、NPU 依次等待，各自的忙碌比例都到不了调频目标：GPU 停在 195 MHz，处理器停在 384 MHz，省下的时间又被其余步骤用掉。图计算实际发送或收到回包后的 100 ms 内，处理器按不超过 1,700 MHz 的最高档设下限（Prime 为 1,651.2 MHz）；若其间还有程序（不含 WindowServer）提交 GPU 任务，GPU 不低于 714 MHz。省电模式、息屏时不生效，温度、外壳温度和用户上限仍然优先。规则见 `Opd2515PowerProto.h` 的 `kNpuGpuMhz`、`kNpuCpuMhz`，用 `s6 tune gpu.npu 1`、`s6 tune cpu.npu 1` 关闭，写 0 恢复。

| 每次间隔，背景虚化 / 超分辨率，ms | GPU 由调频决定 | GPU ≥ 714 MHz |
|---|---:|---:|
| 处理器由调频决定 | 22.6–26.3 / 13.4 | 18.3–20.8 / 11.6–12.0 |
| 处理器 ≥ 1,000 MHz | | 15.1 / 10.0 |
| 处理器 ≥ 1,700 MHz | | 13.5 / 9.3 |
| 处理器 ≥ 2,400 MHz | | 13.1 / 8.7 |

限制：新的上限最迟在下一次调频检查（16 ms）时压下频率，与原有调频相同；内核只看得到守护进程，另一个程序恰好同时使用 GPU 时也会抬高频率。

**功耗。** 断开充电输入（`s6 pm chg_suspend`），亮度 33%，由电量计读整机功耗，每段 32 秒，正序再倒序各测一次，取中位数，两次相差一般不到 0.2 W。负载为 `npu_metal_check steps`：1080p 画面缩小、分割网络 seg256、整幅高斯模糊，每一步都等待上一步完成。规则以固定的 `cpu.min`、`gpu.min` 模拟，持续负载下两者相同。

| 配置 | 30 帧/秒：整机功耗，每帧耗时 | 全速：帧/秒，整机功耗，每帧能耗 |
|---|---|---|
| GPU，原有调频 | 2.47 W，23.6 ms | 46，2.5 W，56 mJ |
| GPU，处理器 ≥ 1,000 MHz | 2.35 W，18.9 ms | 82，3.0 W，37 mJ |
| GPU，处理器 ≥ 1,700 MHz | 2.36 W，17.0 ms | 110，3.4 W，29 mJ |
| NPU，原有调频 | 2.39 W，16.1 ms | 65，2.6 W，42 mJ |
| NPU，上述规则 | 2.49 W，7.6 ms | 138，3.3 W，23 mJ |

帧率固定时各配置的差别与误差相当；全速时更快完成，每帧能耗约减半。静止桌面约 2.05 W。

**历史对照：只用 GPU 的程序也受调频影响。** 以下是移植前手动设置频率的结果。当前版本另有默认启用的 GPU 配对策略（`kPairDefault`），不依赖 NPU。处理器下限设为 1,700 MHz、GPU 下限设为 714 MHz 时，GB7 的 Metal 成绩为 14,368（原有调频 13,146–13,362）。但不能对所有程序一律抬高：网页持续滚动时，处理器下限设为 1,000 MHz 约 3.48 W，设为 1,700 MHz 约 3.63 W，原有调频 3.45 W。

首次探测时，前两张图在 DSP 上超过 2 秒而被放弃：宽度不是 32 的倍数时逐元素搬运，空洞卷积补零后逐点计算。改写后 DSP 时间为 5.2、5.9 和 19.9 ms。HMX 路径原先把乘积取整为 FP16 后才加偏置，现在一并累加。图计算约满 1.5 秒时模块主动退出，不再回收 DSP 进程。

## 准备计算套件

在 Apple Silicon Mac 上使用 Xcode、带 Hexagon V81 后端的 LLVM 和 LLD。`HEXAGON_CLANG`、`HEXAGON_LD` 可指定工具路径。以下三种构建方式任选其一：

```bash
# 仅编译开源部分，输出 out/OPDNativeNPU/，不连接设备
python3 scripts/build_native_npu.py
# 本机已有这台 OPD2515 的原厂 shell，输出 out/OPDNativeNPU-local/
python3 scripts/build_native_npu.py --shell capture/fastrpc_shell_unsigned_3
# 或在 ColorOS 下用授权的 USB ADB 从同一台平板读取该文件并构建本机套件
python3 scripts/build_native_npu.py --adb
```

若文件仅对 root 可读，需先确认平板已授权，再显式加 `--root`。若输出目录仍有旧版工具，新套件放在其下的 `npu4/`，请按构建脚本打印的目录复制。脚本只读取机型和指定文件，校验 ELF32、Hexagon 架构和可执行加载段。专有文件仅用于本机，不进入启动镜像或仓库。请在进入 GBL **之前**准备好本机套件。

## 如何复测

准备好本机运行时输入后，在工程根目录构建并检查 RAM 镜像。只有在确认平板已进入 GBL Fastboot、没有其他测试占用时，才执行最后一条命令：

```bash
python3 scripts/prepare_runtime_inputs.py check
bash scripts/build_and_audit.sh --npu --gpu-backend nativemetal --output out/opd2515-npu-nm.img
bash scripts/boot_and_probe.sh out/opd2515-npu-nm.img out/cdsp.log \
  --probe cdsp_survey --summary-out out/cdsp-summary.md
```

默认设备树已合并保留 CVP、CDSP 和 DTB 共 32.5 MiB，默认不启用 CDSP 命令。`--npu` 仅在 RAM 副本中将该范围拆为驱动逐项核对的三段，保持总覆盖范围不变，并添加 `opd-npu=1` 后读回核对。旧版设备树仅保留 CVP，打包时另加 CDSP 和 DTB 两段。

已有内核和原始 payload 时，可用本地签名的 A829 插件打包测试镜像，不重新编译内核。将插件与构建生成的 `plugin-build.txt` 或 `build.txt` 放在同一目录：

```bash
bash scripts/build_and_audit.sh --pack-and-audit-only --npu --gpu-backend nativemetal \
  --nativemetal-bundle out/kit/NMAdrenoMetal.bundle --output out/opd2515-npu-fusion.img
```

工具核对签名和 CDHash，替换 RAM 副本中的 NativeMetal 插件及对应信任项，在镜像内的 `unixnu.toml` 注释中记录测试标记、源码提交和 CDHash。不传 `--nativemetal-bundle` 时仍选用固定版本。插件默认不启用 NPU 卸载。

在已有同版 RAM 会话中，只需运行以下只读检查。它不启动 CDSP，也不配置 SMMU：

```bash
python3 scripts/device_lease.py run --mode exclusive-ui --owner cdsp-survey -- \
  python3 scripts/usb_console.py --strict-exit --step 'exec:rproc cdsp::\[cdsp\] survey=PASS::20' \
  --step 'exec:sys snap::smmu_err=0::10'
```

`survey=PASS` 表示启动前置检查通过，不能当作 DSP 已经回应或 HMX 已可用。出现 `BLOCKED` 时按同一行的零值定位：

- **memory**：`/chosen/darwinboot-memory-outside-kept` 必须同时列出两段保留区。另用 `arm_vm_outside_range` 遍历 XNU 扣除保留区后的低位 RAM，任何交集都不允许。只换内核、沿用旧 ADT 不满足条件。
- **smem**：应用处理器和 CDSP 必须有独立的共享内存分区。冷启动时尚无远端 SMP2P 或 GLINK 数据是正常的；`slave=0xffffffff` 表示没有取得有效状态。
- **resources**：`cx.lvl`、`mxc.lvl`、`nsp.lvl` 需要能满足原厂请求的 384 级；另查计算总线 `CO0`、加密引擎总线 `CE0` 和 `xo.lvl`。不要把设备树的 `mx-supply` 当成名称相近的 `mx.lvl`。
- **dtb / main**：分别核对 PAS 支持返回值、同一 modem 分区上的 MDT 头、元数据范围和每个加载段的落点。检查通过仅说明镜像布局可加载，实际认证仍由原厂 PAS 完成。

## 按需启动与链路验收

仅在独占测试平板上使用 RAM 启动。先保存工作；首次上电可能需要长按电源键重启。默认不开启 CDSP。在上面的只读检查通过后，等平板开机满 90 秒、屏幕点亮、USB 串口重新枚举完成，再执行以下命令。脚本会先检查 RAM 启动标记和只读探测结果，再发送 `rproc cdsp start`：

```bash
python3 scripts/usb_console.py --strict-exit --script scripts/probes/cdsp_link.steps \
  --log out/cdsp-link.log --summary-out out/cdsp-link-summary.md
```

串口与按需启动共用开机时间、亮屏和休眠检查。启动时重新检查两份已打开的固件；检测到旧 SMP2P、RX FIFO 或非空描述符时拒绝覆盖。每次投票、认证和复位之前重新检查启动条件。若在 PAS 接受首次请求前取消，撤回临时投票和 `load_state`，下次只复用本机已登记的 GLINK 通道及原地址的出站 SMP2P 项。进入 PAS 后本次开机不再尝试冷启动；重复检查用 `rproc cdsp status`。若复位后迟迟没有 READY，不强制关闭状态未知的 DSP，须重启平板。

`start=LINK_UP` 要求两次 PAS 认证成功、SMP2P READY 和 handover、临时电源投票释放成功、GLINK 协商成功、`fastrpcglink-apps-dsp` 双向打开。脚本还会复查链路、丢包及 GPU/SMMU 状态。此时尚未向 DSP 提交计算任务。

## 查询计算能力

在同一次 RAM 启动下，确认 `rproc cdsp status` 返回 `link=UP` 后执行：

```bash
python3 scripts/usb_console.py --strict-exit --script scripts/probes/cdsp_caps.steps \
  --log out/cdsp-caps.log --summary-out out/cdsp-caps-summary.md
```

串口命令 `rproc cdsp caps` 首次调用时连接 Root PD，再向 DSP Utilities 的方法 0 发出能力查询。脚本连查两次，第二次复用会话，使用新请求编号。只有收到匹配的完成回包、返回值为零且架构字段有效才报告 `caps=PASS`。属性索引依照 [Qualcomm remote.h](https://github.com/qualcomm/fastrpc/blob/development/inc/remote.h)；属性 0 由主机提供，所以返回数组从属性 1 起算。请求布局见 [OPPO fastrpc_get_info_from_dsp](https://github.com/oppo-source/android_kernel_modules_and_devicetree_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/vendor/qcom/opensource/dsp-kernel/dsp/fastrpc.c#L5926-L5948)。

这是一次真实的共享内存调用。Root PD 的 `compute-cb@1` 用硬件流 ID `0xc01`，FastRPC 页地址中另有会话号 `1 << 56`。驱动复核原厂 SMMU 几何和当前路由，仅在 CB11、SMR17 和该流均空闲时建立一级翻译。DSP 仅可读写一页 4 KiB 控制数据，页表本身不可见。超时、失联或翻译故障后禁止复用控制页，保留映射至平板重启，防止迟到的 DMA 写入已回收的内存。

## ABI 2：按需启动与计算进程

**早期实机记录：** RAM 内核 `ec08dff3-426897d0` 在亮屏、开机约两分钟时通过 `OpdNpuStart` 启动 CDSP。两次 PAS 认证、链路和能力查询成功，`unsigned_pd=1`。首次 `test` 在分配前报 `DMA census failed (preflight=3)`。后续内核 `ec08dff3-fabe34df` 读到 CB12 的 SCTLR.M=0、CBAR=0、FSR=0、SMR18 无效，TTBR0 却为 `0x12813020_ef551538`。新版按启用位、CBAR、FSR 故障位和有效流表判断占用，不要求复位 TTBR0 为零。该次通过占用检查，但在 DMA 分配或建表阶段退出，未发布路由。

平板使用 4 KiB 主机页。原代码传入 16 KiB 对齐，XNU 因此要求物理连续内存；新代码按 `PAGE_SIZE` 分配可分页对象，显式 `prepare()` 固定物理页，直到路由撤销并同步 TLB 后才 `complete()`。SMMU 仍以 4 KiB 为粒度支持完全离散的物理页。若分配失败，串口报告缓冲区、字节数和步骤，不在内核重试。实机 RAM 内核 `ec08dff3-fc20599a` 已完成分配、映射和 CREATE 发送（`sCR0=0x2e0406 USFCFG=1`），但 CDSP 随即报告 fatal NMI，CB12 FSR 从 `0x400` 变为 `0x408`。未收到 CREATE 回包；内核保留 FAULT 路由并完成 TLB 同步。该次未进入反向监听或算子计算。该版将进程堆也标为不可执行；后续测试内核仅放开堆的执行权限，并在清除故障前记录 CB12 的 FAR、FSYNR0/1、读写方向、指令或数据、特权级和地址所属区域。

Mac 上已编译 ABI 2 内核和 V81 模块，使用同源 arm64 模块跑通 Mach 服务、普通进程共享区与 Add → ReLU。ASan、UBSan、TSan 覆盖畸形计划、客户端中途退出、并发和资源回收。这些测试不测量平板上的 DMA、一致性或时延。

默认不在启动时注册服务。给测试 RAM 镜像的内核参数加入 `opd-npu=1`，仅提前发布 `Opd2515Npu`，不上电、不映射 DMA。第一次计算请求调用 `OpdNpuStart`；开机满 90 秒、内屏正在扫描且背光亮起后，rproc 工作者才执行原有检查、一次冷启动、连接 Root PD 和能力查询。先决条件不满足时保持等待；PAS 接受首次请求后，本次开机不再尝试冷启动。未加此参数时，串口与普通构建的行为相同。ABI 2 的选择器从 0x20 开始，旧工具会收到“不支持”，请勿混用。

换到新 RAM 镜像后，等待开机满 90 秒并保持亮屏，在平板上使用 [ABI 2 套件](../tools/tablet/OPDNativeNPU/README.md)：

```bash
sudo ./opd-npu info        # 只读，冷状态 link=0 正常
sudo ./opd-npu test ./dsp  # 第一次请求会启动 CDSP
sudo ./opd-npu bench ./dsp latency
sudo ./opd-npu bench ./dsp
# 仅在已接受实机矩阵指令实验风险时
sudo ./opd-npu hmx ./dsp
sudo ./opd-npu bench ./dsp hmx
sudo bash install.sh
/usr/local/libexec/opd-npu/opd-npu stress
```

启动完成、压力测试前后，在主机串口分别执行：
```bash
python3 scripts/usb_console.py --strict-exit --script scripts/probes/npu_health.steps
```

驱动仍只接受管理员且互斥。普通进程连接 launchd 按需加载的 `org.opd2515.npud`。服务使用独立的会话发送权、私有计划快照和串行队列。客户端消失由 Mach 无发送者通知触发回收。最多 32 个会话；每会话最多 64 个共享区和 64 张图、计划共 4 MiB。实际可分配量见 `arena_free`。片上最高温度 ≥ 90 °C、电量 < 15%、系统低电量模式、处理器省电模式或温度读数全为 0.0/-0.1 °C 等遥测不可用时暂停提交，调用者收到 EAGAIN。无客户端两分钟后退出。

内核 `ec08dff3-2566b413` 实机已收到 CREATE 和 RELEASE 成功回包，撤销路由并完成 TLB 同步。首次载入模块时，反向监听收到了 102 字节的 `apps_std` 方法 31 请求，旧版返回 5，加载器报无法打开 `./libopd_npu_skel.so`。原厂 shell 的 `apps_std_fopen_with_env_fd` 使用扩展选择器 36；`_rtld_map_object` 对 `0x14` 或 `0x0d` 走文件流路径。新版按只读快照协议回应，已在该内核上实测通过模块加载、Echo、HVX 整数加法、RELEASE 和同次开机五次会话。最初的 FP16 用例失败；更换计算模块后，平板上 HVX 320 项、HMX 78 项均通过。普通进程也已通过 launchd 按需启动守护进程，验证 `mode=direct`、图执行、错误结果拦截和卸载。旧版曾在 448 次决策中退回 433 次 EAGAIN 和 4 次 ETIMEDOUT。以上记录来自移植前的内核；新版合并调用和回收策略还需实机对照。

## 平台休眠与唤醒

系统首次通知将要休眠时就停止接收任务，取消前台调用和反向监听，用独立控制页发出 RELEASE，撤销 User PD 路由并同步 TLB。休眠时等待 RELEASE 最多一秒；未确认时保留 FAULT 路由。已取消的调用稍后返回时不能碰新会话的 DMA。CDSP 启动时借用的电源投票在交接或启动失败时归还。逐项确认，重试未确认项，不重复扣减共享的 CE0 引用。若出现 `[npu] sleep drain incomplete`，保存串口记录：`votes` 位 0/1/2/3 依次表示待撤销的 load_state、CE0、CO0/XO、供电轨；另查 `fenced` 和 `quarantine`。系统原有的 RPMh 休眠表、95 °C 硬件限制和 30 秒看门狗不变。原厂 CDSP 只定义了停止位，休眠不发停机指令。

看到 `[npu] sleep drained` 后，检查平台休眠统计和电池电流。若系统仅进入 DarkWake 而未真正休眠，在图形界面恢复或通知满 45 秒时结束此次休眠准备。唤醒或撤销休眠时，尚未启动的 CDSP 保持冷态；已经使用的链路先复查 SMP2P、GLINK、Root PD 路由并重新查询能力，刷新温度样本后才接受新任务。检查串口 `[npu] wake check=PASS online=1`；若显示 `OFFLINE`，保存日志并改用 GPU。旧客户端需关闭失效会话，重新连接、分配并载入计划。

## 内存隔离、时延与恢复

`compute-cb@8` 为 unsigned 池，SID `0xc08`、地址前缀 `8 << 56`、CB12 和 SMR18。内核分配 4 张 4 KiB 控制页、32 MiB 进程堆和 64 MiB 共享区。仅进程堆供 DSP 执行 shell 和模块代码；控制页和共享区保留 PXN、UXN。共享区前 1 MiB 留给守护进程的协议和图计划，末 2 MiB 留给反向文件服务，其余 61 MiB 按主机页分配。只导出本次分配的页；若 IOKit 映射不能建立等长、可读写的别名，改用普通共享页并按参数方向复制。查看平板 `/var/log/opd-npud.log` 中的 `mode=direct` 或 `mode=copy`。每个 User PD 仅在首次使用相应模式时记录一次，日志中的大小为首次分配量。同一错误按来源、错误域和错误码计数，最多记录十次。已导出的页在本轮 User PD 内不再分配，以免遗留映射看到他人数据。只有新分配因这些页无法满足，或最后一次释放后已空闲 30 秒，且没有任何活动区域时，才在后台更换 User PD。此时查询仍可用，新任务返回 EAGAIN。

Open 立即触发启动，最后一次 Open 或会话 Info 后保留 10 秒需求，短连接无需等到下一次定时检查。守护进程在打开模块时核对 SYS_INFO：模块 ABI 必须为 `0x0001001d`，不符则拒绝并记录实际值和所需值。私有方法 15 在同一次调用中申请 ACTIVE、执行方法 10 的图并将统计写到独立的末尾输出。图记录和公共客户端 ABI 不变。守护进程另按私有计划标出只供 DSP 使用的临时区，模块仅对其中只有一个读者的中间结果走级联捷径。用满 15 个外部跨度时，配套内核的 `OpdNpuInvokeTail` 选择器额外传递一项统计描述符，不挤占客户端跨度。只有已发送、到截止时间还没有 DSP 回复的任务返回 ETIMEDOUT；未提交的排队超时为 EAGAIN，通信中断为 EPIPE。

原厂 `alorp.dts` 的 `compute-cb@1`、`compute-cb@8` 均有 `dma-coherent`。使用普通 WB、内层共享页表属性；默认显式维护缓存，常量首次提交后和 DSP 专用临时区预清理后可跳过。实验参数 `opd-npu-coherent=1` 只对参数区保留屏障、跳过逐行维护，未经实机对照请勿启用。控制页始终单独同步。

`submit_us` 为驱动调用入口至 GLINK 发送，`dsp_us` 为模块计算时间，`wake_us` 为完成回包对应的最近一次 CDSP 门铃至等待线程醒来（未观察到本次门铃则为 0）。门铃可合并；三段并非全程分解。客户端还报告串行队列等待和端到端时间。模拟器耗时不代表平板。

`bench ./dsp latency` 分别在空闲、活动和撤票后测量 31 次空调用；`combined_us` 和 `combined_p95_us` 是逐次相加后再取的中位数和 P95。若 `wake_zero` 非零，先检查门铃采样。移植前一次空闲测试为 269/312 µs。新版发送只唤醒 rproc 的 CDSP 路径，不顺带轮询其他远端；仅同步前台调用者可在阻塞前自适应短等，最多 48 µs。启用时各动态分配器跳过 CB11/12、SMR17/18，生命周期切换时完整核验路由，正常完成只读一次 FSR。实机内核 `0e1617b5-bce2e443` 的一次测试中，提交与唤醒合计的中位数/P95 在空闲、活动和撤票后分别为 23/23、22/27 和 139/194 µs，三组 `wake_zero` 均为 0。活动组往返中位数为 93.083 µs。

User PD 异常、超时或宿主退出时先停止新提交、取消等待，再用独立控制页尝试 RELEASE。若没有创建进程，或已收到匹配的 RELEASE 成功回包，驱动可使 SMR18 失效。否则保留精确匹配 `0xc08`，将 S2CR18 改为 FAULT 并读回，不依赖全局未匹配流策略。两条路径都须先证明路由已撤销，再禁用 CB12、同步 TLB、复核路由、清空 TTBR，随后才可释放内存。

TLB 同步不能证明旧进程已停止发起 DMA。若 `fenced=1`，即使已安全释放内存，本次开机也不再启用此流。若撤销无法确认，`quarantine=1`，驱动保留内存至重启。两种情况下服务均报告离线；保存 `rproc cdsp status`，改用 GPU。只有 `online=1 quarantine=0 fenced=0` 才可用新连接重试。Root PD 控制页仍独立保留至重启。

## 板级依据

本机 `vendor_boot_a` 中 `qcom,alorp`、`qcom,msm-id = <727 65536>` 的基础设备树将两段内存标记为 `no-map`。地址区间均为左闭右开。

| 镜像 | 物理范围 | 容量 | PAS |
|---|---|---:|---:|
| `cdsp.mdt` | `0x9d700000..0x9f000000` | 25 MiB | 18 |
| `cdsp_dtb.mdt` | `0x9f000000..0x9f080000` | 512 KiB | 37 |

`remoteproc-cdsp@26300000` 的 SMEM PID 和 IPCC client 均为 5。SMP2P 收/发 item 为 94/432，信号为 2；GLINK 信号为 0。`slave-kernel` 的 bit 0/1/2 对应 fatal/ready/handover。FastRPC 通道名与传感器使用的 ADSP 相同，但属于另一条 GLINK 链路；不能沿用 ADSP 的上下文或映射。

原厂 Android 上可见 `26300000.remoteproc-cdsp`、`/dev/fastrpc-cdsp`、`/vendor/lib64/libcdsprpc.so` 和 `/odm/lib64/libQnnHtpV81Stub.so`。V81 是原厂用户态提供的 HTP 目标，驱动原样报告架构字段，不丢弃高位。

原厂实现：[OPPO Alor PAS 配置](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/remoteproc/qcom_q6v5_pas.c#L3131-L3146)、[总线关系](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/interconnect/qcom/alor.c#L2805-L2811)、[XO 时钟](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/clk/qcom/clk-rpmh.c#L955-L959)。[X Elite 的实现](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/eaa3489/tools/stage1-kc/native-cdsp)可参考协议分层，但它使用不同的内存范围、IPCC client 与固件。
