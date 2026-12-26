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
    const auto &board = thermalPolicyParams(kThermalProfileBoard);
    const auto &bal = thermalPolicyParams(kThermalProfileBalanced);
    assert(board.shellOffsetDeciC == bal.shellOffsetDeciC);
    for (unsigned i = 0; i < 4; ++i) assert(board.gpuShellCapMhz[i] == bal.gpuShellCapMhz[i]);
    int32_t grid[kTsensCtrlCount][kTsensMaxSensors]{};
    assert(zoneComplete(grid, 0, 1));
    grid[1][11] = kTsensInvalidDeciC;
    assert(!zoneComplete(grid, 0, 1) && zoneComplete(grid, 2, 3));
    // A sensor silent since boot does not count, one that went silent does.
    uint32_t seen[kTsensCtrlCount]{};
    for (unsigned c = 0; c < kTsensCtrlCount; ++c) seen[c] = (1u << kTsensCtrls[c].numSensors) - 1u;
    assert(!zoneComplete(grid, 0, 1, seen));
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
    dcvs.init(1, 11, 5);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 2, 1,
                       50, 1050, 1000, board.gpuShellCapMhz, 11, 11) == 6);
    assert(gpuDcvsStep(table, dcvs, 16000000, 16000000, true, true, 850, false, 0, 2,
                       50, 1050, 1000, board.gpuShellCapMhz, 3, 11) == 3);
    MemoryDemand memory{};
    assert(!memory.step(UINT64_MAX - 3, true, 0) && !memory.step(3, true, 7));
    assert(memory.step(UINT64_MAX - 1, true, 8) && memory.step(61, false, 0) && !memory.step(62, false, 0));
    assert(!memory.step(80, true, 1) && !memory.step(81, false, 0) && !memory.step(89, true, 7));
    DdrAutoState ddr{0,0,0};
    assert(ddrAutoStepCpuOnly({}, ddr, 950, 950, 2200, 40) == 0);
    assert(ddrAutoStepCpuOnly({}, ddr, 0, 0, 0, 0, false, true) == 16500000);
    puts("PASS board trips, frame windows, top-step DDR and wake clamps");
}
