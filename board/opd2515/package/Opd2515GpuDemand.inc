// SPDX-License-Identifier: BSD-2-Clause-Patent
// WindowServer's jobs are the display's frames (Opd2515FrameWatch.h); the rest of the load speaks through the busy time.
static struct {
    uint32_t sampled, prepared, fallback, asks, prepare, cap;
    opd2515_power::FrameWatch frames;
    opd2515_power::FrameRun runs[opd2515_power::FrameWatch::kRuns]; // GPU worker only, like all below
    opd2515_power::FrameGovernor clock;
    opd2515_power::BoardCooling cooling;
    bool enabled, paused;
} gDemandGpu;

static bool framesOn() { return (opd2515_power_experiments() & opd2515_power::Frames) != 0; }

static uint64_t gpuTimeNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static void noteKick(uint32_t fence) {
    if (framesOn()) gDemandGpu.frames.kick(fence, gpuTimeNs(), __atomic_load_n(&gCurGpuMhz, __ATOMIC_ACQUIRE));
}

static uint32_t frameRequest(uint64_t ns, uint64_t busyNs, uint64_t spanNs, bool moved, uint32_t prev, bool enabled) {
    auto &d = gDemandGpu;
    if (enabled != d.enabled && d.frames.reset()) {
        d.clock = {};
        d.enabled = enabled;
        d.paused = false;
    }
    if (!enabled || !d.enabled) return 0;
    const uint32_t frames = d.frames.take(d.runs);
    for (uint32_t i = 0; i < frames; ++i) {
        const auto &f = d.runs[i];
        if (ns < f.done || ns - f.done >= 100000000ull) continue;
        d.clock.frame(f.mhz * 1000u, gGpuMhz[gDcvs.maxOpp] * 1000u, f.since, f.done, f.due, f.period);
        __atomic_fetch_add(&d.sampled, 1u, __ATOMIC_RELAXED);
    }
    const uint32_t load = busyNs >= spanNs ? 1000u : static_cast<uint32_t>(busyNs * 1000 / spanNs);
    if (!moved && !load && gDcvs.idleMs + spanNs / 1000000 >= 64) {
        d.clock.pause();
        d.paused = true;
        return 1;
    }
    uint32_t request = d.paused ? d.clock.khz() : 0;
    d.paused = false;
    d.clock.window(ns, gGpuMhz[prev] * 1000u, load);
    if (d.clock.khz() > request) request = d.clock.khz();
    __atomic_store_n(&d.asks, request, __ATOMIC_RELEASE);
    return opd2515_power::gpuOppForMhz(gGpuMhz, gDcvs.maxOpp, (request + 999u) / 1000u);
}
