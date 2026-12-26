# OPD2515 performance controls and measured results

The best recorded **NativeMetal** configuration averaged **3,345.59** in three Safari MotionMark 1.3.1 runs targeting 60 fps on one RAM boot. This is a historical result, not a score for the current source tree. The default graphics backend is still metal2vulkan + Turnip. See [NativeMetal build and trust requirements](BUILD_FROM_SOURCE.md#nativemetal-供应链与更新规则) or the [separate TurnipMetal results](TURNIPMETAL_A829.md).

## What changes at runtime

All five policies start **off**. With the thermal governor running, use the console command `pm opd2pro status` to read the state. For example, `pm opd2pro gpu on` enables frame budgeting alone; replace `on` with `off` to undo it. Without a policy name, `pm opd2pro on` or `pm opd2pro off` changes the group. Disable the group before stopping thermal control or manually setting a CPU clock.

| Policy | What it requests |
|---|---|
| `thermal` | Select Board (profile 4): step down at board temperature trips, retaining shell, battery and emergency protection. Turning it off restores the prior profile. |
| `gpu` | Use WindowServer submission and retirement times to budget GPU work against the frame deadline. |
| `ddr` | Request the high memory bandwidth vote after a cluster sustains its top step. The storage interlock takes priority. |
| `wake` | Ask the existing GPU worker to restore a parked bus before submission. The submit path still checks the vote. |
| `top` | Allow the periodic CPU governor to use boost levels on demand instead of waiting for more than 82% busy time. |

The context-switch CPU governor is excluded: fixed scenes took about 2% longer with it. The periodic governor remains the only automatic CPU clock writer. Animation detection is separate: `pm ui_swap_ms` reports the interval (default 18 ms); the trials used `pm ui_swap_ms 26`. The [idle experiment](IDLE_WAKEUPS.md) uses `opd-quiet-mask` (default 0) or `pm quiet`, independent of the upstream `opd-quiet` timer grid.

**Temperature limit:** The board profile does not raise the hardware wall. On kernels with upstream wall control, the default is 95 °C. Reaching the thermal envelope of these older runs would require raising that limit explicitly through upstream's `s6 wall` / `cpu.wall` control. The trials reached about 106 °C on die. They do not establish sustained safety, battery life or a reason to raise the daily limit.

## What was measured on 26 December 2026

[All nine full runs and subtests](a829-motionmark-60-20261226.json) used OPD2515, macOS 27.3 (26C5035r), RAM boot and a 1070 × 646 CSS viewport. The recorded driver identifier is a plugin CDHash, not a source revision. The published d5107da source subsequently fixed descriptor ownership. Do not attribute the scores to a fresh build of that pin.

| Boot and appearance | Settings | Scores | Mean |
|---|---|---|---:|
| Afternoon, light | Board + 26 ms | 2,698.88 | 2,698.88 |
| Afternoon, light | Also GPU, DDR and wake | 3,064.08 / 3,012.08 / 3,050.14 | 3,042.10 |
| Evening, light | Same four policies + 26 ms | 3,309.97 | 3,309.97 |
| Evening, light | All five + 26 ms + 16 KiB zero-fill | 3,331.39 / 3,233.22 / 3,472.16 | 3,345.59 |
| Evening, dark | Four policies + 26 ms, no top or batching | 3,215.41 | 3,215.41 |

The difference between boots with the same settings is larger than the evening difference from adding top clocks and zero-fill. Compare runs within a boot and appearance. In a separate fixed-complexity comparison, frame time changed by −1.5% with the kernel alone (within noise) and −16.1% with Board, frame demand, memory policy and a 26 ms interval. These comparisons do not isolate each switch. The evening image passed 43 graphics checks and the surface-lock test; all 49 temperature sensors reported.

## Kernel changes and limits

The [patch series](../board/opd2515/patches/xnu/series) and AGX handle index are part of the build. The index falls back to a table walk; its host lookup speedup was not measured separately on the tablet.

- **0083** supplies quiet-idle support, disabled by default. **0084–0086** permit speculative store bypass in user and kernel contexts, use inner-shareable normal mappings and table walks, and skip reusable-memory advice **below** 16 KiB. SSBS changes the speculation mitigation; exactly 16 KiB still takes the normal advice path.
- **0087–0088** reduce development diagnostics and adjust desktop resource limits. **0089–0092** cover compositor work intervals, group lifetime, audio auto-join and instance calls. Privilege denials are counted by default; zero observed denials does not validate strict mode (`wi_priv_strict=1`). Use `wi_auto_join=0` to suppress new audio joins.
- **0093–0097** cover workloop ownership probes, VM information, authenticated shared-cache mappings, debug sysctls and failed contiguous allocations. `vm_shared_auth=0` disables the sharing change.
- **0098** batches anonymous zero-fill faults. `vm.zero_fill_around` starts at 0; supported batch sizes are 16,384, 32,768 and 65,536 bytes. The [tablet checker](../tools/tablet/opd-zero-fill-check.c) passed three times each at 0, 16 and 64 KiB, including edges, copy on write, shared/file mappings and eight-thread contention. Recorded first writes cost 997, 578 and 667 ns per 4 KiB page respectively. No equivalent stress result was recorded for 32 KiB.
