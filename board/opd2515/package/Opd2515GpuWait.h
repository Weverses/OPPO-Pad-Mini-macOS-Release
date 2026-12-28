// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace opd2515_power {

// Pin neither the whole cluster nor the system. The waiter may migrate
// on wake: undo the exact reservations taken before blocking.
inline uint32_t gpuWaitMask(uint32_t waiter, uint32_t irq) {
    return (waiter < 8 ? 1u << waiter : 0u) | (irq < 8 ? 1u << irq : 0u);
}
inline void gpuWaitRefs(uint32_t *refs, uint32_t mask, bool enter) {
    for (unsigned i=0; i<8; ++i) {
        if (!(mask & (1u << i))) continue;
        if (enter) __atomic_fetch_add(&refs[i], 1u, __ATOMIC_ACQ_REL);
        else __atomic_fetch_sub(&refs[i], 1u, __ATOMIC_ACQ_REL);
    }
}

struct GpuWakeCpu { uint32_t cpu, mhz, state, ageUs; };
struct GpuWakeData {
    uint64_t irq, pub, block, wake, marker;
    GpuWakeCpu in, out;
    uint32_t waitCpu, mask;
};

// One ring, multiple producers. Never spin in an interrupt that may have
// interrupted another producer. A missed field stays zero, not a stale time.
class GpuWakeSlot {
    uint32_t busy, epoch, fence, collisions, stale;
    GpuWakeData data;
    bool enter() {
        if (!__atomic_exchange_n(&busy,1u,__ATOMIC_ACQUIRE)) return true;
        __atomic_fetch_add(&collisions,1u,__ATOMIC_RELAXED);
        return false;
    }
    void leave() { __atomic_store_n(&busy,0u,__ATOMIC_RELEASE); }
    bool match(uint32_t e, uint32_t f) {
        if (!enter()) return false;
        if (epoch==e && fence==f) return true;
        __atomic_fetch_add(&stale,1u,__ATOMIC_RELAXED);
        leave();
        return false;
    }
public:
    uint32_t contention() const { return __atomic_load_n(&collisions,__ATOMIC_RELAXED); }
    uint32_t mismatches() const { return __atomic_load_n(&stale,__ATOMIC_RELAXED); }
    void arm(uint32_t e, uint32_t f) {
        if (!enter()) return;
        epoch=e;
        fence=f;
        data={};
        leave();
    }
    void irq(uint32_t e, uint32_t f, uint64_t at, uint64_t pub, GpuWakeCpu cpu) {
        if (!match(e,f)) return;
        if (!data.irq) { data.irq=at; data.pub=pub; data.in=cpu; }
        leave();
    }
    void wake(uint32_t e, uint32_t f, uint64_t block, uint64_t awake, uint32_t before, GpuWakeCpu cpu, uint32_t mask) {
        if (!match(e,f)) return;
        if (!data.wake) {
            data.block=block;
            data.wake=awake;
            data.waitCpu=before;
            data.out=cpu;
            data.mask=mask;
        }
        leave();
    }
    void marker(uint32_t e, uint32_t f, uint64_t at) {
        if (!match(e,f)) return;
        if (!data.marker) data.marker=at;
        leave();
    }
    bool get(uint32_t e, uint32_t f, GpuWakeData &out) {
        if (!match(e,f)) return false;
        out=data;
        leave();
        return true;
    }
};

} // namespace opd2515_power
