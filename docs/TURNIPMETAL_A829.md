# OPD2515 上的 TurnipMetal

**当前异步版 T2.1 只通过了主机测试，尚未在平板上运行。** 真机显示桌面并跑完 Safari MotionMark 的是同步版 T1.1。以下真机成绩都早于上游 v0.5.3（`55fb074`）的合并。[NativeMetal 的 3,345.59 分](A829_MOTIONMARK.md)属于另一套驱动。

## T1.1：真机跑完八项，目标 60 fps 时得 718.74 分

2026 年 12 月 26 日，OPD2515，macOS 27.3（26C5035r），内存启动。Safari 视口 1070 × 684 CSS 像素，DPR 2，MotionMark 1.3.1。两次都用同一个 T1.1 镜像。

- [目标 30 fps：2,675.78 分](turnipmetal-a829-motionmark.json)。页面自动选定目标。结束时 GPU 已提交并完成 57,368 批，丢失、重启、SMMU 错误均为 0。Wi-Fi 固件看门狗触发过一次，随后恢复。
- [目标 60 fps：718.74 分](turnipmetal-a829-motionmark-60.json)，区间 702.41–767.64。面板保持 144 Hz，只给这次 Safari 进程设置了 WebKit 的 60 fps 偏好。

目标帧率决定每帧的时间预算，不是面板刷新率，也不是实际平均帧率。两档分数不能直接比较。跑完一次也不能证明长期稳定。

### 为什么 T1.1 慢

| 原因 | 测到或查到的情况 | 影响范围 |
|---|---|---|
| 提交后几乎每次都等 GPU | 60 fps 那轮的 317 秒里，WebKit GPU 进程提交 32,207 次，等待 32,135 次，累计约 138.6 秒。WindowServer 等了约 56.3 秒。两段等待有重叠，不能相加 | 全部场景 |
| 路径改由 CPU 填充 | 移植时把 `supportsMemorylessRenderTargets` 从 `YES` 改为 `NO`。在这条 QuartzCore 路径上，只有报告支持时才用 GPU 填充 | Arcs、Paths、Lines、Suits。与 NativeMetal 第六轮的差距不能全归给这一项 |
| 内核和设置不同 | NativeMetal 第六轮平均 2,349.19 分，使用带内存与画布同步优化的内核，面板 120 Hz，提频和静置策略已开。T1.1 用旧内核和默认设置 | 全部场景，未单独量出各项差距 |

最初的系统版虽然有提交，实际画面却是黑的。可丢弃缓冲区恢复失败，临时渲染附件也没有后备内存。T1.1 记录缓冲区原状态，并给临时目标分配私有内存。通过系统编译、64 KiB 填充、可丢弃状态恢复、4× MSAA 解析，以及 257 × 131 和 1680 × 2520 两种线性 IOSurface 的双向读写。最终从帧缓冲确认了桌面、Dock 和菜单栏。只看进程存活会误判。

## T0：此前只测了一个进程

桌面仍跑 NativeMetal。测试进程单独加载 TurnipMetal 驱动和编译器，每轮更换输入，逐元素或逐像素核对。每项预热三次，再取 [31 个样本](turnipmetal-a829-baseline.csv)。计时含编码、提交和等待完成，不含管线编译和读回校验，不能换算成桌面帧率。

| 任务 | 中位数 | P95 |
|---|---:|---:|
| 262,144 个整数乘三加偏置 | 291.75 µs | 309.46 µs |
| 256 × 256 BGRA8 离屏绘制 | 417.62 µs | 445.71 µs |
| 1680 × 2520 BGRA8 离屏绘制 | 1,636.92 µs | 1,706.96 µs |

## T2.1：何时能异步提交

早期 T2 只要进程中还有导入的画布，提交就得等。WindowServer 和 WebKit 长期持有这些画布。T2.1 的[适配层](../tools/turnipmetal/kernel.cc)改用方法 22 绑定画布，让 CPU 锁定画布时再等 GPU。绑定不可用或内核拒绝时仍同步等待。每个进程自己跟踪队列进度，任务完成后才真正释放内存。

要试方法 22，先在串口执行 `gpu surfsync on`，再启动应用。现有连接不重新协商，因此先前启动的 WindowServer 仍可能同步等待。方法 22 和上游的元数据接口使用同一套画布记录，合成器最多等 50 ms，其他进程最多等 250 ms。超时不等于像素已经写完。

可用 `TM_SYNC=1` 强制同步、`TM_SCOPED=0` 关闭逐块访问清单、`TM_MEMORYLESS=0` 关闭临时目标能力，分别比较影响。[适配层主机测试](../tests/turnipmetal_adapter_host_test.cpp)用模拟内核、实际适配层和固定版本的 Mesa 分配器，覆盖带清单、不带清单、无法绑定、强制同步和延迟完成。退出码 77 表示缺少构建输入，不能算通过。

## 只为内存启动构建

先备好能启动的[普通镜像](BUILD_FROM_SOURCE.md)。使用 Apple Silicon Mac、Xcode 和 macOS 27 SDK、Python 3.11 以上、CMake、Ninja、Bison 3、glslang、Homebrew LLVM、Meson、Mako、PyYAML 和 packaging。[构建脚本](../tools/turnipmetal/build.py)会下载并执行 [opd2pro 的固定提交 03aee499](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/03aee4990260644e69be3176de9745f4fc33c84d/userland/metal)，采用它锁定的 Mesa 和 LLVM。执行前先审阅来源。本地签名不认证代码作者。

```sh
python3 tools/turnipmetal/build.py
bash tests/turnipmetal_adapter_host_test.sh address,undefined
bash tests/turnipmetal_adapter_host_test.sh thread
bash scripts/build_and_audit.sh --gpu-backend turnipmetal
```

[打包器](../scripts/turnipmetal.py)在私有副本中去掉预装的可选 NativeMetal 插件及其专属信任模块，保留默认插件和 primelist。核对 arm64e 驱动、编译器和签名，加入两个 CDHash，回读核对后才写入 `agx-tm=1`。所有进程和系统编译服务都选用 TurnipMetal。不能与 `agx-nmv2` 混用。驱动打开连接时要读 GetStatus。保留默认值或显式指定 `agx-getstatus=1`，打包器会拒绝关闭它的配置。普通镜像不选用它。

此路径拒绝重置 Data 和双槽 ESP 配置。内存启动仍可能在 Data 卷留下插件。保留可用的回退镜像，不要用它首次安装、导入常规运行时或升级 ESP。NativeMetal 的自动回退不适用于 TurnipMetal。

## 真机还要验证什么

先分开看[早期启动探针](../scripts/probes/turnipmetal.steps)和[桌面探针](../scripts/probes/turnipmetal_desktop.steps)，再用[系统测试](../tools/turnipmetal/trial.py)的 `--system` 模式核对系统编译和画布读回。必须检查实际像素和 CPU 加锁顺序，不能只看启动成功或提交次数增加。

合并后默认有 95 °C 硬件温度墙、内屏 HiDPI 缩放、静止降刷、平台深睡和 30 秒卡死看门狗。比较 Safari 时要固定内核、显示模式、视口、外观和目标帧率。跨进程共享事件和压缩扫描输出尚不支持；内存压力下的资源回收、完成编号回绕及 OpenGL 窗口显示仍待验证。
