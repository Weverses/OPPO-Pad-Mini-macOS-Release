// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opd2515FrameWatch.h: which GPU time a displayed frame is given. Times in ms below, a 120 Hz panel latching every 8.333 ms.
#pragma once
#include "../board/opd2515/package/Opd2515FrameGovernor.h"
#include "../board/opd2515/package/Opd2515FrameWatch.h"
#include <atomic>
#include <thread>
#include <vector>

static void testFrameWatch() {
    using namespace opd2515_power;
    constexpr uint64_t ms = 1000000;
    const uint64_t t0 = 1000 * ms, latch = t0 / 1000; // us
    auto expect = [](FrameWatch &w, std::vector<std::pair<uint64_t, uint64_t>> want) {
        FrameRun got[FrameWatch::kRuns];
        const uint32_t n = w.take(got);
        assert(n == want.size());
        for (uint32_t i = 0; i < n; ++i) assert(got[i].since == want[i].first && got[i].done == want[i].second && got[i].period == 8333333);
        assert(!w.take(got));
        return n ? got[n - 1] : FrameRun{};
    };

    // A hang at full load and an outstanding fence, without a sleep or toggle.
    FrameEpoch epoch{};
    FrameGovernor estimator{};
    FrameWatch stale;
    estimator.window(100000000, 975000, 1000);
    assert(estimator.khz() == 1950000);
    stale.kick(17, t0 + ms, 975);
    stale.frame(17, latch, 120);
    assert(!epoch.changed(0, 0) && epoch.changed(0, 1));
    assert(epoch.reset(stale, estimator, 0, 1));
    assert(!epoch.changed(0, 1) && epoch.changed(1, 1));
    stale.retired(17, t0 + 3 * ms);
    expect(stale, {});
    estimator.window(6400000000ull, 589000, 0);
    assert(estimator.khz() == 0);

    // WindowServer waits for its job before the display hears of the frame: still a sample.
    FrameWatch w;
    w.kick(1, t0 + ms, 500);
    w.frame(1, latch, 120);
    w.retired(1, t0 + 3 * ms);
    const auto run = expect(w, {{t0 + ms, t0 + 3 * ms}});
    assert(run.due == (latch + 8333) * 1000 && run.mhz == 500);

    // Queued behind another process: only the time after that one ended counts.
    w.kick(2, t0 + 10 * ms, 500);
    w.kick(3, t0 + 11 * ms, 500);
    w.frame(3, latch + 8333, 120);
    w.retired(2, t0 + 14 * ms);
    w.retired(3, t0 + 15 * ms);
    expect(w, {{t0 + 14 * ms, t0 + 15 * ms}});

    // The interrupt came before the submitting thread said whose job it was.
    w.kick(4, t0 + 20 * ms, 500);
    w.retired(4, t0 + 21 * ms);
    w.frame(4, latch + 2 * 8333, 120);
    w.retired(4, t0 + 22 * ms);
    expect(w, {{t0 + 20 * ms, t0 + 21 * ms}});

    // Another job kicked in between, a clock change half way, no recent latch, a job that took more than four refreshes: no sample.
    uint32_t skipped = w.skipped;
    w.kick(5, t0 + 25 * ms, 500);
    w.kick(6, t0 + 25 * ms, 500);
    w.frame(5, latch + 25000, 120);
    w.retired(6, t0 + 26 * ms);
    assert(w.skipped == ++skipped);
    w.kick(7, t0 + 30 * ms, 500);
    w.frame(7, latch + 25000, 120);
    w.changed(t0 + 31 * ms);
    w.retired(7, t0 + 32 * ms);
    assert(w.skipped == ++skipped);
    w.kick(11, t0 + 40 * ms, 500);
    w.kick(12, t0 + 41 * ms, 500);
    w.frame(12, latch + 33333, 120);
    w.changed(t0 + 42 * ms);            // while it was queued: it ran at the new clock, but the note says the old one
    w.retired(11, t0 + 43 * ms);
    w.retired(12, t0 + 44 * ms);
    assert(w.skipped == ++skipped);
    w.kick(13, t0 + 90 * ms, 500);
    w.frame(13, latch, 120);
    w.retired(13, t0 + 91 * ms);
    w.kick(14, t0 + 100 * ms, 500);
    w.frame(14, latch + 95000, 120);
    w.retired(14, t0 + 140 * ms);
    assert(w.skipped == ++skipped);
    expect(w, {});

    w.kick(15, t0 + 150 * ms, 500);
    w.frame(15, latch + 145000, 120);
    assert(w.reset());
    w.retired(15, t0 + 151 * ms);
    expect(w, {});

    // Fences wrap around; 0 is one like any other.
    FrameWatch wrap;
    for (uint32_t f = 0xfffffffeu, i = 0; i < 4; ++i, ++f) {
        const uint64_t at = t0 + i * 8 * ms;
        wrap.kick(f, at + ms, 500);
        wrap.frame(f, at / 1000, 120);
        wrap.retired(f, at + 2 * ms);
    }
    expect(wrap, {{t0 + ms, t0 + 2 * ms}, {t0 + 9 * ms, t0 + 10 * ms}, {t0 + 17 * ms, t0 + 18 * ms}, {t0 + 25 * ms, t0 + 26 * ms}});

    // Both frames of a 16 ms look reach the governor, so 120 fps is not taken for a video at 60; the oldest go first when too many wait.
    FrameWatch fast;
    FrameGovernor governor;
    uint64_t ran = 0;
    for (uint32_t f = 1; f <= 60; ++f) {
        const uint64_t at = t0 + f * 8333333ull;
        fast.kick(f, at + ms, 600);
        fast.frame(f, at / 1000, 120);
        fast.retired(f, at + 4 * ms);
        if (f % 2) continue;
        FrameRun got[FrameWatch::kRuns];
        const uint32_t n = fast.take(got);
        assert(n == 2);
        ran += n;
        for (uint32_t i = 0; i < n; ++i) governor.frame(got[i].mhz * 1000, 1225000, got[i].since, got[i].done, got[i].due, got[i].period);
        governor.window(at + 4 * ms, 600000, 360);
    }
    assert(ran == 60 && governor.khz() == 288000); // 36 % of 600 MHz at the usual 75 %, not at a video's 45 %

    // Submitters, interrupt and worker at once: nothing is waited for and every frame handed out makes sense.
    FrameWatch busy;
    std::atomic<uint32_t> issued{0};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> clock{t0}, seen{0};
    std::vector<std::thread> threads;
    for (int who = 0; who < 2; ++who) threads.emplace_back([&, who] {
        while (!stop) {
            const uint64_t now = clock += 1000;
            const uint32_t f = ++issued;
            busy.kick(f, now, 500);
            if (who) busy.frame(f, now / 1000 - 1, 120);
        }
    });
    threads.emplace_back([&] { while (!stop) busy.retired(issued, clock += 1000); });
    threads.emplace_back([&] {
        while (!stop) {
            FrameRun got[FrameWatch::kRuns];
            const uint32_t n = busy.take(got);
            for (uint32_t i = 0; i < n; ++i) assert(got[i].done > got[i].since && got[i].done - got[i].since <= 4 * got[i].period && got[i].mhz == 500);
            seen += n;
            if (n) busy.changed(got[0].since);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    stop = true;
    for (auto &t : threads) t.join();
    assert(seen > 0);
    puts("PASS frame watch: sync hand-off, queued work, early interrupt, two frames a look, wrap-around, contention");
}
