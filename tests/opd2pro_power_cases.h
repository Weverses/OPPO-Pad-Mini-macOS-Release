// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent vectors from OPD2515 PowerProto limits and opd2pro 03aee499
// governor policies. All calculations run the same headers as the drivers.
#pragma once
#include "../board/opd2515/package/Opd2515BoardPower.h"
#include "../board/opd2515/package/Opd2515FrameGovernor.h"

static void testOpd2Policies() {
    using namespace opd2515_power;
    BoardCooling c{};
    assert(c.step(1049, true, 0, 20) == 20);
    assert(c.step(1050, true, 1, 20) == 19);
    for (unsigned i = 1; i <= 100; ++i)
        assert(c.step(i & 1 ? 1049 : 1051, true, i * 96 + 1, 20) == 19);
    assert(c.step(1060, true, 9800, 20) == 18);
    assert(c.step(1120, true, 9801, 20) <= 6);
    assert(c.step(1140, true, 9802, 20) == 0);
    assert(c.step(900, false, 11000, 20) == 0);
    assert(c.step(kTsensInvalidDeciC, false, 11200, 20) == 0);
    assert(c.step(990, true, 11400, 20) == 1);
    assert(c.step(990, true, 11412, 20) == 1);
    BoardCooling gpu{};
    assert(gpu.step(1050, true, UINT64_MAX - 48, 16, true) == 15);
    assert(gpu.step(1060, true, 49, 16, true) == 14);
    assert(gpu.step(1150, true, 50, 16, true) == 0);
    assert(gpu.step(1000, false, 500, 16, true) == 0);
    BoardCooling steady{};
    ThermalDomainCap hard{};
    hard.init(16, 5);
    for (unsigned i = 0; i < 16; ++i) {
        steady.stepCpu(hard, 1050, true, false, i % 8 == 0, 1200 + i * 12);
        assert(hard.effectiveCeiling() == 15);
    }
    steady.forgetTrend();
    steady.stepCpu(hard, 500, true, false, true, 1390, true);
    assert(hard.effectiveCeiling() == 15 && steady.state == 1);
    steady.stepCpu(hard, 1120, true, false, false, 1400);
    assert(hard.capIdx <= 2 && hard.effectiveCeiling() <= 2);
    steady.stepCpu(hard, 1140, false, false, false, 1401);
    assert(hard.capIdx == 0);
    hard.init(16, 5);
    steady = {};
    steady.stepCpu(hard, 0, false, true, true, 2000);
    steady.stepCpu(hard, 600, true, false, false, 2012);
    assert(hard.effectiveCeiling() == 0);
    steady.stepCpu(hard, 600, true, false, true, 2100);
    assert(hard.effectiveCeiling() == 1);
    hard.forgetTrend();
    steady.stepCpu(hard, 600, true, false, true, 3099);
    assert(hard.effectiveCeiling() == 1);
    steady.stepCpu(hard, 600, true, false, true, 3100);
    assert(hard.effectiveCeiling() == 2);

    hard.init(16, 5);
    for (unsigned i = 1; i <= 8; ++i) hard.step20ms(1050, i == 8, 1000 + 12 * i, 800, 860, 920, true);
    const auto held = hard.pceilIdx;
    const auto dropped = hard.lastCeilDropMs;
    hard.forgetTrend(); // announcement
    hard.forgetTrend(); // cancellation or wake
    assert(!hard.histCount && !hard.histAt && hard.prevTempDeciC == kTsensInvalidDeciC);
    assert(hard.capIdx == 0 && hard.pceilIdx == held && hard.lastCeilDropMs == dropped);
    hard.step20ms(900, false, 1108, 800, 860, 920, true);
    assert(hard.effectiveCeiling() == 0);

    const auto &board = thermalPolicyParams(kThermalProfileBoard);
    const auto &bal = thermalPolicyParams(kThermalProfileBalanced);
    assert(board.shellOffsetDeciC == bal.shellOffsetDeciC);
    for (unsigned i = 0; i < 4; ++i) assert(board.gpuShellCapMhz[i] == bal.gpuShellCapMhz[i]);
    int32_t grid[kTsensCtrlCount][kTsensMaxSensors]{};
    // Empty hardware answers 0 or -1, including before blind debounce expires.
    for (const int32_t empty : {0, -1}) {
        for (auto &ctrl : grid) for (auto &v : ctrl) v = empty;
        TsensSummary ts{};
        tsensSummarize(grid, &ts);
        ThermalBlind blind{};
        assert(dieUnseen(ts) && blind.step(true, 12) == ThermalBlind::kSees);
        uint32_t never[kTsensCtrlCount]{};
        assert(!zoneComplete(grid, 0, 1, never) && !zoneComplete(grid, 2, 3, never));
        assert(!zoneComplete(grid, 5, 5, never) && !sensorReading(empty));
        assert(wakeLevel(7, 1, 17, zoneComplete(grid, 5, 5, never)) == 1);
    }
    for (auto &ctrl : grid) for (auto &v : ctrl) v = 500;
    assert(zoneComplete(grid, 0, 1));
    // A console sample while the governor reads the case, four ms after
    // approval. The fallback temperature is plausible but the GPU is blind.
    BoostSamples samples{};
    auto observe = [&] {
        samples.record(zoneComplete(grid, 0, 1), zoneComplete(grid, 2, 3), zoneComplete(grid, 5, 5));
        return samples.serial;
    };
    samples.approve(observe(), 1000);
    assert(samples.ready(1004));
    const auto governor = observe();
    for (auto &v : grid[5]) v = 0;
    observe();
    TsensSummary partial{};
    tsensSummarize(grid, &partial);
    assert(!dieUnseen(partial) && groupTempDeciC(partial.gpuMaxDeciC, partial.overallMaxDeciC) == 500);
    assert(!samples.ready(1004) && wakeLevel(7, 1, 17, samples.ready(1004)) == 1);
    samples.approve(governor, 1004);
    assert(!samples.ready(1004));
    for (auto &v : grid[5]) v = 500;
    const auto latest = observe();
    samples.approve(governor, 1004); // same millisecond, not the same sample
    assert(!samples.ready(1004));
    samples.approve(latest, 1004);
    assert(samples.ready(1052) && !samples.ready(1053));
    for (auto &v : grid[0]) v = -1;
    observe();
    assert(!samples.ready(1005));
    for (auto &v : grid[0]) v = 500;
    grid[1][11] = kTsensInvalidDeciC;
    assert(!zoneComplete(grid, 0, 1) && zoneComplete(grid, 2, 3));
    // A sensor silent since boot does not count, one that went silent does.
    uint32_t seen[kTsensCtrlCount]{};
    for (unsigned c = 0; c < kTsensCtrlCount; ++c) seen[c] = (1u << kTsensCtrls[c].numSensors) - 1u;
    for (int32_t v : {0, -1, kTsensInvalidDeciC}) {
        grid[1][11] = v;
        assert(!zoneComplete(grid, 0, 1, seen));
    }
    seen[1] &= ~(1u << 11);
    assert(zoneComplete(grid, 0, 1, seen));
    for (unsigned i = 0; i < kTsensCtrls[3].numSensors; ++i) grid[3][i] = kTsensInvalidDeciC;
    assert(!zoneComplete(grid, 2, 3, seen));
    seen[3] = 0;
    assert(!zoneComplete(grid, 2, 3, seen)); // no core of the cluster reports, however many of its caches do
    grid[3][0] = grid[3][2] = 500;
    seen[3] = 5;
    assert(zoneComplete(grid, 2, 3, seen));
    // Board trips move the slew guard; every other profile keeps it.
    static_assert(kThermalProfileBoard == 4 && validThermalProfile(4));
    static_assert(!validThermalProfile(3) && !validThermalProfile(5) && !validThermalProfile(UINT32_MAX));
    static_assert(All == (Frames | Memory | Wake | Top));
    for (uint8_t p : {kThermalProfileBalanced, kThermalProfilePerf, kThermalProfileLegacy, kThermalProfileBoard})
        assert(thermalPolicyParams(p).riseGuardDeciC == (p == kThermalProfileBoard ? 950 : kThermalRiseGuardDeciC));
    ScmiPerfLevel ladder[25]{};
    for (unsigned i = 0; i < 25; ++i) ladder[i] = {i, 384000u + i * 142400u};
    for (int guard : {0, 950}) {
        CpuGovConfig cfg{145, 7, 5, 20, 24, true, 1050, false, 125, 2, guard, 0};
        CpuGovDomainState st{};
        st.curIdx = 4;
        const uint32_t next = cpuGovStep(ladder, 25, cfg, st, 950, 900, 20, 20, 0, false, false);
        assert(guard ? next > 8 : next == 6);                                  // 90 C: free below 95, two levels above 80
        CpuGovDomainState hot{};
        hot.curIdx = 4;
        assert(cpuGovStep(ladder, 25, cfg, hot, 950, 960, 20, 20, 0, false, false) == 6);
    }
    // The levels above the highest sustained one: only above 82 % load, or by demand like the others.
    for (uint32_t opens : {0u, 1u}) {
        CpuGovConfig cfg{145, 7, 5, 20, 24, true, 1050, false, 125, 2, 950, opens};
        auto step = [&](uint32_t from, uint32_t busy, int32_t temp, uint32_t ceiling, uint8_t pressure = 0) {
            CpuGovDomainState st{};
            st.curIdx = from;
            return cpuGovStep(ladder, 25, cfg, st, busy, temp, ceiling, 20, pressure, false, false);
        };
        assert(step(20, 740, 900, 20) == (opens ? 22u : 20u)); // 74 % of 3232 MHz and 45 % on top: 3468 MHz
        assert(step(20, 760, 900, 20) == (opens ? 24u : 20u)); // from 75 % on twice the clock
        assert(step(20, 900, 900, 20) == 24);
        assert(step(20, 760, 1050, 20) == 20 && step(20, 760, 900, 18) == 18 && step(20, 760, 900, 20, 1) == 20); // every limit wins
        assert(step(0, 100, 500, 20) == 0);                                   // little load asks for little
    }
    assert(!freshSample(0, 1, 36) && freshSample(UINT64_MAX - 5, 4, 10) && !freshSample(1, 38, 36));
    assert(safeDemand(24, 10, 20, false) == 10 && safeDemand(24, 10, 6, false) == 6);
    assert(wakeLevel(7, 1, 4, true) == 4 && wakeLevel(7, 1, 4, false) == 1);
    assert(wakeLevel(17, 1, 0, true) == 1);

    FrameGovernor f{};
    f.window(1, 600000, 375);
    assert(f.khz() == 300000); // 375/750 of 600 MHz
    f.frame(600000, 1200000, 1000, 5000, 6000, 10000);
    f.window(10000, 600000, 0);
    assert(f.khz() == 528000); // 4/5 of 600, plus ten percent
    for (unsigned i = 0; i < 5; ++i) f.window(20000 + i, 600000, 0);
    assert(f.khz() == 528000);
    f.window(30000, 600000, 0);
    assert(!f.khz());
    f.pause();
    assert(f.khz() == 700000);
    f.window(40000, 600000, 900);
    assert(f.khz() == 1200000);
    f.frame(600000, 0, 0, 1, 1, 0);
    f.frame(600000, 1200000, UINT64_MAX - 1, 1, 2, 10);
    assert(f.khz() == 1200000);
    FrameGovernor video{};
    for (unsigned i = 1; i < 20; ++i) {
        const uint64_t start = 20000 * i;
        video.frame(600000, 1200000, start, start + 4000, start + 5000, 10000);
        video.window(start + 10000, 600000, 200);
    }
    assert(video.khz() == 266666); // slow cadence: 200/450, not the urgent 528 MHz

    // Eight avoidable misses suppress urgent requests for a second. Frame
    // duration is 6 ms; budget 5 ms, then 15 ms during the quiet interval.
    FrameGovernor late{};
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t start = 10000000ull * (i + 1);
        late.frame(600000, 1225000, start, start + 6000000, start + 5000000, 10000000);
    }
    late.window(90000000, 600000, 0);
    // The window which detected the miss still contains its last request.
    // Feed a full six-window history at the relaxed deadline.
    assert(late.khz() == 792000);
    for (unsigned i = 0; i < 6; ++i) {
        const uint64_t start = 100000000ull + i * 10000000ull;
        late.frame(600000, 1225000, start, start + 6000000, start + 5000000, 10000000);
        late.window(start + 10000000, 600000, 0);
    }
    assert(late.khz() == 264000);
    late.window(1200000000, 600000, 0);
    late.frame(600000, 1225000, 1210000000, 1216000000, 1215000000, 10000000);
    late.window(1220000000, 600000, 0);
    assert(late.khz() == 792000);
    GpuDcvsState dcvs{};
    constexpr uint32_t table[] = {0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891};
    assert(fastSwapInterval(18000000, 40, false) && !fastSwapInterval(33000000, 40, false));
    assert(fastSwapInterval(33000000, 40, true) && !fastSwapInterval(33000000, 18, true));
    auto atLoad = [&](bool input, bool swaps, bool ready) {
        dcvs.init(1, 11, 5);
        const bool ui = uiDemand(input, swaps, ready);
        return gpuDcvsStep(table, dcvs, 14400000, 16000000, true, ui, 0, true, 0, 3000,
                           ui ? 50 : 85, 860, 810, bal.gpuShellCapMhz);
    };
    assert(atLoad(false, true, false) == atLoad(false, false, false));
    assert(atLoad(false, true, true) == 11 && atLoad(true, true, false) == 11);
    assert(atLoad(true, false, false) == 11);
    dcvs.init(1, 11, 5);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 2, 1,
                       50, 1050, 1000, board.gpuShellCapMhz, 11, 0, 11) == 6);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 0, 2,
                       50, 1050, 1000, board.gpuShellCapMhz, 3, 0, 11) == 3);
    // Frame demand changes only the estimate. The low pressure entry is
    // a real ceiling, even when the owner's floor would ask for more.
    const uint32_t saver[] = {646, 646, 500, 403};
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 0, 3,
                       50, 1050, 1000, saver, 11, 891, 11) == 6);
    assert(gpuDcvsStep(table, dcvs, 0, 16000000, true, true, 850, false, 0, 4,
                       50, 1050, 1000, nullptr, 11, 0, 1) == 5);
    assert(gpuDcvsStep(table, dcvs, 0, 16000000, true, false, 850, false, 0, 5,
                       50, 1050, 1000, nullptr, 11, 714, 1) == 7);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 3, 6,
                       50, 1050, 1000, kBlindGpuMhz, 11, 891, 11) == 1);
    dcvs.init(11, 11, 5);
    BoardCooling gx{};
    for (unsigned i = 0; i < 8; ++i) {
        const auto ceiling = 1 + gx.step(1050, true, i * 96, 10, true);
        assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 1050, true, 0, i * 96,
                           50, 1150, 1000, nullptr, ceiling, 0, 11) == 10);
    }
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 1150, true, 0, 800,
                       50, 1150, 1000, nullptr, 11, 0, 11) == 1);
    dcvs.lastThermRiseMs = 750;
    auto upstream = dcvs;
    assert(upstream.parkOpp(5, false) == 5 && dcvs.parkOpp(5, true) == 1);
    upstream.resume(5, 11, 5, false);
    assert(upstream.curOpp == 5 && upstream.thermalCapOpp == 11 && !upstream.lastThermRiseMs);
    dcvs.resume(1, 11, 5, true);
    assert(dcvs.thermalCapOpp == 1 && dcvs.lastThermRiseMs == 750 && !dcvs.fullRunMs);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 840, true, 0, 10000,
                       50, 860, 810) == 1);
    MemoryDemand memory{};
    assert(!memory.step(UINT64_MAX - 3, true, 0) && !memory.step(3, true, 7));
    assert(memory.step(UINT64_MAX - 1, true, 8) && memory.step(61, false, 0) && !memory.step(62, false, 0));
    assert(!memory.step(80, true, 1) && !memory.step(81, false, 0) && !memory.step(89, true, 7));
    DdrAutoState ddr{0,0,0};
    assert(ddrAutoStepCpuOnly({}, ddr, 950, 950, 2200, 40) == 0);
    assert(ddrAutoStepCpuOnly({}, ddr, 0, 0, 0, 0, false, true) == 16500000);
    puts("PASS board trips, frame windows, top-step DDR and wake clamps");
}
