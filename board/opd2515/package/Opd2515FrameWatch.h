// SPDX-License-Identifier: BSD-2-Clause-Patent
// When the GPU worked on each frame of the process that composes the display, for FrameGovernor::frame().
//
// opd2pro 03aee499 takes this from GpuRun, sm8750_gpu_frame_wait and A830Dcvs::noteFrame: every displayed frame counts, whether
// or not the display still had to wait for it, and it counts for the time the GPU spent on that job alone. Here the job is taken
// where WindowServer submits it, because without surface sync WindowServer waits for the GPU itself and the display never does.
//
// One ring: a job begins when it is kicked or when the job before it ends, whichever is later. Called by submitting threads, the
// GPU's interrupt and the governor's worker. Nobody waits: a call that finds another one inside gives up its sample.
#pragma once
#include "Opd2515PowerProto.h"
#include "Opd2515FrameGovernor.h"

namespace opd2515_power {

struct FrameRun {
    uint64_t since, done, due, period; // ns
    uint32_t mhz;                      // the clock it ran at
};

class FrameWatch {
public:
    static constexpr uint32_t kRuns = 8; // frames between two looks of the worker: 120 Hz gives two or three
    uint32_t skipped = 0;

    // A job of any process goes to the ring.
    void kick(uint32_t fence, uint64_t now, uint32_t mhz) {
        if (!enter()) return;
        kick_ = {fence, mhz, now};
        leave();
    }

    // The job just kicked composes the display, which latched its last frame at latchUs and refreshes at hz.
    void frame(uint32_t fence, uint64_t latchUs, uint32_t hz) {
        if (!enter()) return skip();
        watch_ = {};
        const uint64_t due = kick_.fence == fence && kick_.at ? nextDisplayUs(latchUs, hz, kick_.at / 1000) : 0;
        if (kick_.fence != fence) {
            skip();                     // another job was kicked in between
        } else if (due) {
            const FrameRun run = {kick_.at, 0, due * 1000, (1000000000ull + hz / 2) / hz, kick_.mhz};
            if (!ended_ || int32_t(retired_ - fence) < 0) {
                watch_ = run;
                target_ = fence;
            } else if (retired_ == fence) {
                finish(run, before_, ended_); // done before this thread came here
            } else {
                skip();
            }
        }
        leave();
    }

    // Everything up to fence is done. From the interrupt, and after frame() in case the interrupt came first.
    void retired(uint32_t fence, uint64_t now) {
        if (!enter()) {
            __atomic_store_n(&lost_, 1u, __ATOMIC_RELEASE);
            return;
        }
        if (__atomic_exchange_n(&lost_, 0u, __ATOMIC_ACQUIRE) && watch_.period) {
            watch_ = {};                // it may have ended at the completion nobody noted
            skip();
        }
        if (!ended_ || int32_t(fence - retired_) > 0) {
            if (watch_.period && int32_t(fence - target_) >= 0) {
                const FrameRun run = watch_;
                watch_ = {};
                finish(run, ended_, now);
            }
            before_ = ended_;
            ended_ = now;
            retired_ = fence;
        }
        leave();
    }

    // The clock was changed: a job under way ran at two.
    void changed(uint64_t now) { __atomic_store_n(&changed_, now, __ATOMIC_RELEASE); }

    // The frames since the last call, oldest first.
    uint32_t take(FrameRun (&out)[kRuns]) {
        if (!enter()) return 0;
        const uint32_t n = count_;
        for (uint32_t i = 0; i < n; ++i) out[i] = runs_[i];
        count_ = 0;
        leave();
        return n;
    }

    // Forget everything. false: another call is inside, try again at the next look (never spin on a thread that may be preempted).
    bool reset() {
        if (!enter()) return false;
        watch_ = {};
        kick_ = {};
        ended_ = before_ = 0;
        target_ = retired_ = 0;
        __atomic_store_n(&lost_, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&changed_, 0ull, __ATOMIC_RELEASE);
        count_ = 0;
        leave();
        return true;
    }

private:
    bool enter() { return !__atomic_exchange_n(&taken_, 1u, __ATOMIC_ACQUIRE); }
    void leave() { __atomic_store_n(&taken_, 0u, __ATOMIC_RELEASE); }
    void skip() { __atomic_fetch_add(&skipped, 1u, __ATOMIC_RELAXED); }

    void finish(FrameRun run, uint64_t before, uint64_t now) {
        if (run.since <= __atomic_load_n(&changed_, __ATOMIC_ACQUIRE)) return skip(); // mhz is the clock at its kick
        if (run.since < before) run.since = before; // the GPU was at the job before it until then
        run.done = now;
        if (now <= run.since || now - run.since > 4 * run.period) return skip();
        if (count_ == kRuns) {
            for (uint32_t i = 1; i < kRuns; ++i) runs_[i - 1] = runs_[i];
            --count_;
        }
        runs_[count_++] = run;
    }

    struct Kick {
        uint32_t fence, mhz;
        uint64_t at;
    } kick_ = {};
    FrameRun watch_ = {};               // period 0: no frame is under way
    uint32_t target_ = 0;               // its fence
    uint32_t retired_ = 0;              // the newest completion seen,
    uint64_t ended_ = 0, before_ = 0;   // when, and when the one before it (0: none yet)
    uint64_t changed_ = 0;
    FrameRun runs_[kRuns] = {};
    uint32_t count_ = 0, taken_ = 0, lost_ = 0;
};

// A hardware restart invalidates frame timing even if no sleep or mode
// change occurred. Commit the new counters only after the watch is drained.
struct FrameEpoch {
    uint32_t sleep, restart;

    bool changed(uint32_t epoch, uint32_t restarts) const {
        return sleep != epoch || restart != restarts;
    }
    bool reset(FrameWatch &watch, FrameGovernor &clock, uint32_t epoch, uint32_t restarts) {
        if (!watch.reset()) return false;
        clock = {};
        sleep = epoch;
        restart = restarts;
        return true;
    }
};

} // namespace opd2515_power
