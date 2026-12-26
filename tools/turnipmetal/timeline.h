// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace opd {
// ABI v2 has one ordered ring shared with other processes. A queue value is
// never a ring fence. A locally unique ticket lets waiters finish out of order
// without publishing a completion for a reused queue or a wrapped fence.
struct Pending {
    uint64_t ticket, value;
    uint32_t queue, fence;
};

// Two slots per virtual queue in the upstream 16 KiB progress page.
constexpr unsigned queueCount = (16384 - 64) / 16;
class Timeline {
    static constexpr unsigned capacity = 16;
    std::array<Pending, capacity> pending{};
    std::array<uint64_t, queueCount> issued{};
    std::array<std::vector<Pending>, capacity> markers;
    uint64_t nextTicket = 0;
    unsigned first = 0, count = 0;

    Pending at(unsigned i) const { return pending[(first + i) % capacity]; }

public:
    bool empty() const { return count == 0; }
    bool full() const { return count == capacity; }
    Pending oldest() const { return at(0); }
    Pending latest() const { return at(count - 1); }
    void open(unsigned queue) { issued[queue] = 0; }
    uint64_t last(unsigned queue) const { return issued[queue]; }
    uint64_t next(unsigned queue) { return ++issued[queue]; }

    Pending push(unsigned queue, uint64_t fence) {
        if (!fence || fence > UINT32_MAX || full()) return {};
        Pending item{++nextTicket, next(queue), queue, uint32_t(fence)};
        pending[(first + count++) % capacity] = item;
        return item;
    }

    // Markers consume no ring space, even with 16 outstanding submissions.
    // Same queue + same dependency: one release store covers all those values.
    Pending marker(unsigned queue) {
        Pending point = empty() ? Pending{} : latest();
        point.queue = queue;
        point.value = next(queue);
        if (point.ticket) {
            auto &list = markers[(first + count - 1) % capacity];
            for (auto &old : list) {
                if (old.queue == queue) return old = point;
            }
            list.push_back(point);
        }
        return point;
    }

    Pending find(unsigned queue, uint64_t value) const {
        for (unsigned i = 0; i < count; ++i) {
            const auto item = at(i);
            if (item.queue == queue && item.value == value) return item;
            for (const auto &point : markers[(first + i) % capacity])
                if (point.queue == queue && point.value >= value) return point;
        }
        return {};
    }

    // A STAT hint can combine waits, never prove completion. The caller must
    // wait on the returned fence and verify fault counters before retiring it.
    Pending coalesce(Pending target, uint32_t retired) const {
        for (unsigned i = count; i > 0; --i) {
            const auto item = at(i - 1);
            if (item.ticket <= target.ticket) break;
            if (int32_t(retired - item.fence) >= 0) return item;
        }
        return target;
    }

    template<class Publish>
    void retire(uint64_t ticket, Publish publish) {
        while (count && oldest().ticket <= ticket) {
            publish(oldest());
            for (const auto &point : markers[first]) publish(point);
            markers[first].clear();
            first = (first + 1) % capacity;
            --count;
        }
    }
};

// Opd2515GpuProbe.cpp SharedStatLine: a read-only hint, not a timeline.
struct StatusLine {
    uint32_t magic, version, seq, flags, submitted, retired, ring[2];
    uint32_t faults, restarts, recovered, reserved[5];

    bool snapshot(uint32_t &result) const {
        auto load = [](const uint32_t &value) { return __atomic_load_n(&value, __ATOMIC_ACQUIRE); };
        const auto before = load(seq);
        if (!before || (before & 1) || load(magic) != 0x41445253 || load(version) != 1 || load(flags) != 1)
            return false;
        const auto value = load(retired);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!value || before != load(seq)) return false;
        result = value;
        return true;
    }
};
static_assert(sizeof(StatusLine) == 64);
} // namespace opd
