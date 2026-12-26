// SPDX-License-Identifier: BSD-2-Clause-Patent
// The user client takes bytes, not dwords. From Opd2515AgxAccelerator.cpp
// mSubmit and Opd2515GpuProbe.cpp opd2515_gpu_agx_submit: max 0xfffff words,
// 128 records, a whole IB within a single mapped BO.
#include "../tools/turnipmetal/opd_abi.h"
#include "../tools/turnipmetal/surface.h"
#include "../tools/turnipmetal/timeline.h"
#include <cassert>
#include <cstddef>
#include <cstdio>

static void queueRetirement() {
    // ABI v2: mWaitFence rejects 0 and >32-bit fences. The ring also carries
    // other clients, so there need not be a fence for each number here.
    opd::Timeline jobs;
    assert(!jobs.push(1, 0).ticket && !jobs.push(1, 0x100000000ull).ticket);
    const auto a = jobs.push(1, 0xfffffff8);
    const auto b = jobs.push(2, 0xfffffffe);
    const auto c = jobs.push(1, 4);
    assert(a.value == 1 && b.value == 1 && c.value == 2);
    assert(jobs.find(1, 2).ticket == c.ticket && !jobs.find(2, 2).ticket);
    assert(jobs.coalesce(a, 1).ticket == b.ticket && jobs.coalesce(a, 4).ticket == c.ticket);
    unsigned seen = 0;
    auto finish = [&](opd::Pending item) { ++seen; assert(item.ticket == seen); };
    jobs.retire(c.ticket, finish);
    assert(seen == 3 && jobs.empty());
    assert(jobs.next(1) == 3); // empty queue marker after the drain
    jobs.open(1);
    const auto reused = jobs.push(1, 12);
    assert(reused.value == 1);
    jobs.retire(b.ticket, finish); // a late concurrent waiter
    assert(seen == 3 && jobs.oldest().ticket == reused.ticket);
    for (unsigned i = 0; i < 15; ++i) assert(jobs.push(2, 13 + i).ticket);
    assert(jobs.full() && !jobs.push(2, 28).ticket);
    jobs.retire(reused.ticket, finish);
    assert(jobs.push(2, 28).value == 17);
    jobs.retire(jobs.latest().ticket, finish);
    assert(seen == 20 && jobs.empty());

    // SharedStatLine as published by Opd2515GpuProbe.cpp:2427-2448.
    opd::StatusLine line{};
    line.magic = 0x41445253;
    line.version = line.flags = 1;
    line.seq = 3;
    line.retired = 57;
    uint32_t hint = 0;
    assert(!line.snapshot(hint));
    line.seq = 4;
    assert(line.snapshot(hint) && hint == 57);
    line.flags = 2;
    assert(!line.snapshot(hint));
    line.flags = 1;
    line.version = 2;
    assert(!line.snapshot(hint));
}

static void markers() {
    opd::Timeline jobs;
    assert(jobs.marker(1).value == 1 && jobs.empty());
    const auto a = jobs.push(1, 5);
    const auto m1 = jobs.marker(2);
    const auto m2 = jobs.marker(2);
    assert(m1.ticket == a.ticket && m2.value == 2);
    assert(jobs.find(2, m1.value).fence == 5);
    const auto b = jobs.push(2, 17);
    const auto m3 = jobs.marker(1);
    assert(m3.ticket == b.ticket && jobs.find(1, m3.value).fence == 17);
    uint64_t completed[3]{};
    auto publish = [&](opd::Pending item) {
        assert(completed[item.queue] < item.value);
        completed[item.queue] = item.value;
    };
    jobs.retire(a.ticket, publish);
    assert(completed[1] == 2 && completed[2] == 2);
    jobs.retire(b.ticket, publish);
    assert(completed[1] == 3 && completed[2] == 3);
}

int main() {
    queueRetirement();
    markers();
    static_assert(opd::SubmitFlex == 21 && opd::BindSurface == 22);
    static_assert(opd::fitsFlex(8, 160) && opd::fitsFlex(32, 136));
    static_assert(!opd::fitsFlex(0, 1) && !opd::fitsFlex(9, 160) && !opd::fitsFlex(33, 0) && !opd::fitsFlex(1, 161));
    static_assert(opd::Query == 1 && opd::Submit == 5 && opd::Wait == 6 && opd::Info == 15);
    static_assert(offsetof(opd::Submission, buffers) == 32);
    constexpr uint64_t base = 0x100000000ull;
    opd::Submission batch{};
    batch.queue = 1;
    assert(batch.append(23, base, 4096, base + 4080, 4));
    assert(batch.count == 1 && batch.buffers[0].handle == 23);
    assert(batch.buffers[0].iova == 0x100000ff0ull && batch.buffers[0].bytes == 16);
    assert(!batch.append(23, base, 4096, base + 4080, 5));
    assert(!batch.append(23, base, 4096, base - 4, 1));
    assert(!batch.append(23, base, 4096, base, 0));
    assert(!batch.append(23, base, 4096, UINT64_MAX - 3, 1));
    assert(!batch.append(23, base, 0x400000, base, 0x100000));
    assert(batch.count == 1);
    for (unsigned n = 1; n < 128; ++n)
        assert(batch.append(42, base, 0x400000, base, 0xfffff));
    assert(batch.count == 128 && batch.buffers[127].bytes == 0x3ffffc);
    assert(!batch.append(42, base, 4096, base, 1));
    // vm_page_mask may cover multiple 4 KiB GPU pages. Import every touched
    // page exactly once, including a prefix when the plane isn't page aligned.
    opd::SurfaceRange r{};
    assert(opd::surfaceRange(base + 4095, 2, 4095, r));
    assert(r.base == base && r.offset == 4095 && r.size == 8192);
    assert(opd::surfaceRange(base + 4096, 12288, 16383, r));
    assert(r.base == base && r.offset == 4096 && r.size == 16384);
    assert(opd::surfaceRange(base, 1088 * 131, 16383, r));
    assert(r.base == base && r.offset == 0 && r.size == 9 * 16384);
    assert(!opd::surfaceRange(0, 4096, 4095, r));
    assert(!opd::surfaceRange(base, 0, 4095, r));
    assert(!opd::surfaceRange(UINT64_MAX - 10, 20, 4095, r));
    assert(!opd::surfaceRange(UINT64_MAX - 10, 1, 4095, r));
    puts("PASS: TurnipMetal OPD2515 IB range, surface pages and queue retirement");
}
