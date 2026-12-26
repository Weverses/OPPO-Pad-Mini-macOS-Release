# TurnipMetal on OPD2515

**The current asynchronous adapter (T2.1) has passed host tests only. It has not run on the tablet.** The earlier synchronous T1.1 version displayed the desktop and completed Safari MotionMark. The [NativeMetal measurements](A829_MOTIONMARK.md) are from a different driver.

## Build an opt-in RAM image

Start with a working [ordinary RAM build](BUILD_FROM_SOURCE.md) and a known-good fallback. Use Apple Silicon, Xcode with the macOS 27 SDK, Python 3.11+, CMake, Ninja, Bison 3, glslang, Homebrew LLVM, Meson, Mako, PyYAML and packaging. The [builder](../tools/turnipmetal/build.py) fetches and runs external source from [opd2pro at 03aee499](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/03aee4990260644e69be3176de9745f4fc33c84d/userland/metal), with its Mesa and LLVM pins. Review these inputs before running them; a local signature does not authenticate their authors.

```sh
python3 tools/turnipmetal/build.py
bash tests/turnipmetal_adapter_host_test.sh address,undefined
bash tests/turnipmetal_adapter_host_test.sh thread
bash scripts/build_and_audit.sh --gpu-backend turnipmetal
```

The [packer](../scripts/turnipmetal.py) checks the arm64e driver and compiler, preserves the base plugin and primelist, adds both signatures to a private RAM payload and verifies the readback. It sets `agx-tm=1` for all clients, including the system compiler. Do not combine it with `agx-nmv2`. The ordinary image does not select TurnipMetal. This route rejects a Data reset or dual-slot ESP configuration. A RAM trial can still leave the bundle on the Data volume. Keep the fallback available and do not use this route for first installation or ESP updates.

## What the different versions proved

- **T0, single process.** The desktop remained on NativeMetal. The test loaded its own compiler and driver, changed the inputs each round and checked all elements or pixels. After three warm-ups the [31 samples](turnipmetal-a829-baseline.csv) gave median / P95 times of 291.75 / 309.46 µs for 262,144 integers, 417.62 / 445.71 µs for 256 × 256 BGRA8, and 1,636.92 / 1,706.96 µs for 1680 × 2520. Timings include the fence wait, not pipeline compilation or readback validation. They are not desktop frame rates.
- **T1.1, synchronous system driver.** The initial black screen exposed two missing behaviors: restoring volatile buffers and backing temporary render targets. T1.1 kept buffer state and provided private backing. The system compiler, a 64 KiB fill, purgeable reuse, 4× MSAA resolve and bidirectional linear IOSurface checks at 257 × 131 and 1680 × 2520 passed. Framebuffer inspection confirmed the desktop, Dock and menu bar; process liveness alone had missed the black screen.
- **Safari on T1.1.** On macOS 27.3 (26C5035r), RAM boot, MotionMark 1.3.1 at 1070 × 684 CSS pixels, DPR 2, completed all eight scenes: [2,675.78 at a 30 fps target](turnipmetal-a829-motionmark.json) and [718.74 at 60 fps](turnipmetal-a829-motionmark-60.json). Different frame budgets make the scores incomparable. The 30 fps run ended with all 57,368 submissions retired and no GPU loss, restart or SMMU error. A Wi-Fi firmware watchdog fired and recovered. Neither run demonstrates long-term stability.
- **T2.1, host only.** The [adapter tests](../tests/turnipmetal_adapter_host_test.cpp) compile the real adapter with a simulated kernel and the pinned Mesa allocator. They cover scoped and unscoped submissions, unavailable binding, forced synchronization and slow retirement. Exit 77 means missing build inputs, not a passing run.

## What still needs device evidence

The [adapter](../tools/turnipmetal/kernel.cc) tracks queue progress in process, defers frees until retirement and negotiates IOSurface binding with kernel method 22. It keeps waiting synchronously when binding is unavailable or refused. Enable `gpu surfsync on` before opening a client to test that path; existing connections do not renegotiate. The compositor can therefore remain synchronous. `TM_SYNC=1`, `TM_SCOPED=0` and `TM_MEMORYLESS=0` isolate waits, access lists and temporary-target behavior respectively.

A future trial needs actual pixels and CPU lock ordering, not just a boot or a rising submission count. Check the [early](../scripts/probes/turnipmetal.steps) and [desktop](../scripts/probes/turnipmetal_desktop.steps) probes separately, then the system compiler and surface readbacks with [the system test](../tools/turnipmetal/trial.py) in `--system` mode. Compare Safari on the same kernel, viewport, appearance and target rate. Shared cross-process events, compressed scanout, resource reclamation under pressure, fence wraparound and OpenGL presentation remain unverified or unsupported.
