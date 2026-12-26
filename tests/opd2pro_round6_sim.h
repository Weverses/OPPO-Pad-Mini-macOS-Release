// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sensitivity model, not hardware predictions. Round 6, first run:
// mean thermal maximum; mean(prime MHz * busiest prime % / 100); GPU cycles
// per us from cumulative counters; time-weighted GPU MHz; sampled Prime MHz.
// Use the same periodic CPU governor for both profiles. Assume a full
// 144-Hz period of slack per 60-fps frame, no touch and no competing work.
struct Round6Scene {
    const char *name;
    double die, primeWork, gpuWork, gpuObserved, primeObserved;
};

// Isolate the silicon loop from shell-gear changes with a fixed 31 C
// heat sink. A 6 W base plus 6.5 W at full speed drives it across 105 C.
static void tripSettling() {
    BoardCooling cap{};
    RcThermalPlant plant;
    plant.tDie = 100;
    double peak = 0;
    unsigned changes = 0, prev = 20;
    for (unsigned i = 0; i < 20000; ++i) {
        const auto level = cap.step(int(plant.tDie * 10), true, i * 12, 20);
        plant.tShell = 31;
        plant.step(6. + 6.5 * level / 20., 0.012);
        peak = fmax(peak, plant.tDie);
        if (i >= 17500 && level != prev) ++changes;
        prev = level;
    }
    assert(peak > 105 && peak < 112 && fabs(plant.tDie - 105.) < 1. && changes == 0);
    printf("model passive trip: peak %.2f C, final %.2f C, level %u/20, %u changes in final 30 s\n",
           peak, plant.tDie, prev, changes);
}

static void round6Simulation() {
    tripSettling();
    const Round6Scene scenes[] = {
        {"Multiply", 71.4, 2158, 53, 271, 2787}, {"Arcs", 69.4, 1982, 451, 984, 2751},
        {"Leaves", 71.1, 1983, 99, 278, 2730}, {"Paths", 66.7, 2113, 404, 854, 2958},
        {"Lines", 68.7, 1728, 164, 417, 2347}, {"Images", 65.8, 2279, 102, 279, 3204},
        {"Design", 72.1, 2033, 192, 477, 2685}, {"Suits", 69.6, 2463, 342, 733, 2935},
    };
    // SCMI Prime levels recorded in power_host_test.cpp. Level 20 is sustained.
    constexpr uint32_t prime[] = {384000,556800,768000,960000,1113600,1267200,1497600,1651200,1804800,
        1996800,2150400,2323200,2496000,2668800,2841600,2995200,3148800,3244800,3321600,3379200,
        3436800,3532800,3648000,3724800,3801600};
    ScmiPerfLevel levels[25]{};
    for (unsigned i = 0; i < 25; ++i) levels[i] = {i, prime[i]};
    for (auto scene : scenes) {
        printf("model %-8s Prime MHz / GPU MHz / peak die C", scene.name);
        for (int port = 0; port < 2; ++port) {
            const auto &pol = thermalPolicyParams(port ? kThermalProfileBoard : kThermalProfileBalanced);
            RcThermalPlant plant;
            plant.tDie = scene.die;
            // Hold unmodelled heat (other cluster, DRAM, etc.) constant between
            // variants. Fit it at the recorded scene's mean die temperature.
            auto watts = [&](double cpu, double gpu) {
                return estimateCpuClusterPowerW(cpu, 3801.6, fmin(1., scene.primeWork / cpu), 4.8) +
                       estimateGpuPowerW(gpu, fmin(1., scene.gpuWork / gpu));
            };
            const auto other = (scene.die - plant.tShell) / plant.rDieSh - watts(scene.primeObserved, scene.gpuObserved);
            double peak = scene.die, sumPrime = 0, sumGpu = 0;
            CpuGovDomainState cpu{};
            cpu.curIdx = 14;
            CpuGovConfig cfg{145, 7, 5, 20, 24, true, pol.boostMaxTempDeciC, false, 125, 2, pol.riseGuardDeciC, 0};
            ThermalDomainCap cap{};
            cap.init(20, 9);
            BoardCooling trip{}, gpuTrip{};
            GpuDcvsState gpu{};
            gpu.init(5, kMaxGpuOpp, 5);
            FrameGovernor governor{};
            int gear = 0;
            uint8_t pressure = 0;
            for (unsigned ms = 0; ms < 30000; ++ms) {
                const auto temp = static_cast<int32_t>(plant.tDie * 10);
                if (ms % 5000 == 0) gear = shellGearStep(gear, int(plant.tShell * 10));
                const auto shell = shellGearPressure(gear);
                if (ms % 96 == 0) pressure = diePressureStepProfile(temp, pressure, pol);
                const uint32_t old = prime[cpu.curIdx];
                if (ms % 12 == 0) {
                    const auto util = uint32_t(fmin(1000., scene.primeWork * 1000000. / old));
                    const auto shellKhz = gear >= 0 ? kShellCpuCap100Khz[1][gear] * 100u : 0;
                    const auto shellCap = shellKhz ? scmiLevelAtMostKhz(levels, 25, shellKhz) : 20u;
                    if (!port) cap.step20ms(temp, ms % 96 == 0, ms, 800, 860, 920, true);
                    else trip.stepCpu(cap, temp, true, false, ms % 96 == 0, ms);
                    const auto limit = cap.effectiveCeiling();
                    cpuGovStep(levels, 25, cfg, cpu, util, temp, limit, shellCap,
                               pressure > shell ? pressure : shell, false, false);
                }
                if (ms % 16 == 0) {
                    const uint32_t mhz = kGpuOppsMhz[gpu.curOpp];
                    const auto load = uint32_t(fmin(1000., 1000. * scene.gpuWork / mhz));
                    uint32_t requested = 0, boardLimit = 0;
                    if (port) {
                        const uint64_t start = 1000000000ull + uint64_t(ms) * 1000000;
                        const auto duration = uint64_t(scene.gpuWork * 16666667 / mhz);
                        governor.frame(mhz * 1000, 1225000, start, start + duration, start + 6944444, 6944444);
                        governor.window(start + duration, mhz * 1000, load);
                        requested = gpuOppForMhz(kGpuOppsMhz, 17, (governor.khz() + 999) / 1000);
                        boardLimit = 1 + gpuTrip.step(temp, true, ms, 16, true);
                    }
                    gpuDcvsStep(kGpuOppsMhz, gpu, uint64_t(load) * 16000, 16000000, true, false, temp,
                                port || ms % 96 == 0, shell, ms, 85, port ? 1150 : pol.gpuPassiveDeciC, pol.gpuCoolDeciC,
                                pol.gpuShellCapMhz, boardLimit, 0, requested);
                    assert(gpu.curOpp <= gpu.thermalCapOpp);
                }
                const double mhz = prime[cpu.curIdx] / 1000., gx = kGpuOppsMhz[gpu.curOpp];
                plant.step(other + watts(mhz, gx), 0.001);
                sumPrime += mhz;
                sumGpu += gx;
                peak = fmax(peak, plant.tDie);
            }
            assert(peak < 105.);
            printf(" %s%.0f / %.0f / %.1f", port ? "-> " : "", sumPrime / 30000, sumGpu / 30000, peak);
        }
        puts("");
    }
}
