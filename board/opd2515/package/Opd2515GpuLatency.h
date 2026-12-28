// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <kern/clock.h>

// Stack-local until a successful hardware submission publishes it under
// gSubmitLock. The *_ao fields are guarded GMU AON reads (19.2 MHz); the
// others use uptime ns so the raw upload_begin_ns in NMPROF can be joined.
struct OpdGpuLat {
    uint64_t entry, entry_ao, locking, locked, locked_ao, checked, attrs, imports;
    uint64_t ringLock, powered, door, door_ao, ack_ao;
    uint32_t epoch, pid, method, pages, accesses, fence, words, flags, retries;
};
extern uint32_t opdGpuLatEpoch;
static inline uint64_t opdLatNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
