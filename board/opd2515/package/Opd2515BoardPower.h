// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2515 opt-in controls. Policy references: opd2pro 03aee499 ThermalEnvelope.h
// (Linux step_wise) and Sm8750BandwidthVotes.h. No SM8750 OPPs.
#pragma once
#include "Opd2515PowerProto.h"

namespace opd2515_power {
enum Experiment : uint32_t { Frames = 2, Memory = 4, Wake = 8, Trips = 16, Top = 32, All = Frames | Memory | Wake | Top };

inline bool freshSample(uint64_t stamp, uint64_t now, uint64_t lifetime) {
    return stamp && now - stamp <= lifetime;
}

inline bool sensorReading(int32_t deciC) {
    return deciC > kTsensInvalidDeciC && deciC != 0 && deciC != -1;
}

// seen[c] has a bit for every sensor that has given a reading since boot. One
// that never has says nothing about the zone and today's maximum leaves it out
// as well; one that has stops every rise when it goes silent. Of each controller
// (cores and caches are on different ones) at least half must have reported.
inline bool zoneComplete(const int32_t grid[][kTsensMaxSensors], unsigned first, unsigned last,
                         const uint32_t *seen = nullptr) {
    for (unsigned c = first; c <= last; ++c) {
        unsigned silent = 0;
        for (unsigned i = 0; i < kTsensCtrls[c].numSensors; ++i) {
            if (sensorReading(grid[c][i])) continue;
            if (!seen || (seen[c] >> i & 1u)) return false;
            ++silent;
        }
        if (silent * 2 > kTsensCtrls[c].numSensors) return false;
    }
    return true;
}

// Every TSENS reader holds the same lock while recording a sample. Only the
// governor can approve it, after the (potentially slow) case sensor reads.
// Use a serial, not milliseconds: two reads can finish during the same tick.
struct BoostSamples {
    uint64_t serial, approvedMs;
    bool perf, prime, gpu;

    void revoke() { __atomic_store_n(&approvedMs, 0ull, __ATOMIC_RELEASE); }
    void record(bool perfOk, bool primeOk, bool gpuOk) {
        ++serial;
        perf = perfOk;
        prime = primeOk;
        gpu = gpuOk;
        if (!perf || !prime || !gpu) revoke();
    }
    void approve(uint64_t sample, uint64_t ms) {
        if (sample == serial && perf && prime && gpu)
            __atomic_store_n(&approvedMs, ms, __ATOMIC_RELEASE);
    }
    bool ready(uint64_t now) const {
        return freshSample(__atomic_load_n(&approvedMs, __ATOMIC_ACQUIRE), now, 48);
    }
};

// Cooling state is the number of levels below the highest sustained clock.
// Act on crossing, then only on a trend at the passive poll. A drop below
// hysteresis releases one step per poll rather than all 14 steps at once.
struct BoardCooling {
    uint32_t state;
    int32_t previous;
    uint64_t lastMs;
    bool passive, heavy, floor;

    void forgetTrend() { previous = kTsensInvalidDeciC; }

    // The first trip is step-wise. The independent hard ceiling can only
    // reopen on a base tick, one level a second, including after blindness.
    void stepCpu(ThermalDomainCap &cap, int32_t temp, bool complete, bool blind, bool base, uint64_t ms, bool asleep = false) {
        if (blind || temp >= kThermalFloorTripDeciC) {
            cap.capIdx = 0;
        } else if (temp >= kThermalHeavyTripDeciC) {
            const uint32_t heavyLimit = cap.topSustainedIdx > 14u ? cap.topSustainedIdx - 14u : 0u;
            if (cap.capIdx > heavyLimit) cap.capIdx = heavyLimit;
        } else if (!asleep && base && complete && sensorReading(temp) && temp < thermalPolicyParams(kThermalProfileBoard).dieCoolDeciC &&
                   cap.capIdx < cap.topSustainedIdx && ms >= cap.lastCapRiseMs + 1000u) {
            ++cap.capIdx;
            cap.lastCapRiseMs = ms;
        }
        if (!blind && !asleep) cap.pceilIdx = step(temp, complete, ms, cap.topSustainedIdx);
    }

    uint32_t step(int32_t temp, bool complete, uint64_t ms, uint32_t top, bool gpu = false) {
        const int32_t floorTrip = gpu ? kGpuFloorTripDeciC : kThermalFloorTripDeciC;
        if (previous == kTsensInvalidDeciC && sensorReading(temp)) previous = temp;
        const bool hit = temp >= kThermalAlertDeciC;
        const bool crossed = hit && !passive;
        if (temp >= floorTrip) floor = true;
        if (!gpu && temp >= kThermalHeavyTripDeciC) heavy = true;
        if (hit) passive = true;
        if (complete && sensorReading(temp)) {
            if (temp < floorTrip - 50) floor = false;
            if (temp < kThermalHeavyTripDeciC - 50) heavy = false;
            if (temp < kThermalAlertDeciC - 50) passive = false;
        }
        const uint32_t minimum = floor ? top : heavy ? (top < 14 ? top : 14) : passive ? 1u : 0u;
        if (crossed || ms - lastMs >= 96) {
            // Ignore sub-0.5 C noise, not a slow cumulative change. On a
            // falling trend still above the passive trip, never raise the cap.
            const bool rising = crossed || temp >= previous + 5;
            const bool falling = temp <= previous - 5;
            if (passive && rising && state < top) ++state;
            else if (complete && sensorReading(temp) && state > minimum &&
                     (!passive || (!hit && falling))) --state;
            if (sensorReading(temp) && (rising || falling)) previous = temp;
            lastMs = ms;
        }
        if (state < minimum) state = minimum;
        if (state > top) state = top;
        return top - state;
    }
};

// The board has two validated host votes; the GMU separately votes its own
// GPU IB. Add a floor for a sustained top CPU step, even with the GPU active.
struct MemoryDemand {
    uint64_t lastHigh;
    bool high;
    bool step(uint64_t ms, bool top, uint64_t residencyMs) {
        if (top) {
            if (residencyMs >= 8) high = true;
            if (high) lastHigh = ms;
        } else {
            if (ms - lastHigh >= 64) high = false;
        }
        return high;
    }
};

inline uint32_t safeDemand(uint32_t requested, uint32_t current, uint32_t ceiling, bool valid) {
    if (!valid && requested > current) requested = current;
    return requested > ceiling ? ceiling : requested;
}

// The HFI worker may get a head start; the first submit still verifies the
// vote before touching WPTR. Never request a boost with no current sample.
inline uint32_t wakeLevel(uint32_t saved, uint32_t current, uint32_t limit, bool fresh) {
    if (!saved || !current || !limit) return 1;
    return safeDemand(saved, current, limit, fresh);
}
} // namespace opd2515_power

extern "C" uint32_t opd2515_power_experiments(void);
extern "C" bool opd2515_power_gpu_ready(void);
extern "C" bool opd2515_power_options_active(void);
extern "C" void opd2515_gpu_prepare_submit(void);
extern "C" void opd2515_gpu_frame_submitted(uint32_t fence);
extern "C" void opd2515_gpu_experiment_status(void);
