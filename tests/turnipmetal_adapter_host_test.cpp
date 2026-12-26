// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the adapter itself and the pinned driver's retirement loop. The fake
// user client decodes raw wire offsets independently of the adapter's structs.
#include <IOKit/IOKitLib.h>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <span>
#include <thread>
#include <unistd.h>
#include "Retirement.h"
using namespace std::chrono_literals;

namespace fake {
struct Object {
    uint64_t size, va = 0, lastUse = 0;
    bool mapped = false, leased = false, imported = false;
    uint32_t surface = 0;
};
std::mutex mutex;
std::condition_variable changed;
std::map<uint64_t, Object> bos;
uint64_t issued = 7, retired = 7, lastLocal, nextBo = 1;
unsigned binds, waits, busy, plain, flex, marks, freed, unmaps, timeouts;
bool offer = true, failAlloc, full;
uint64_t indirect; // data BO named by the IB contents, not by the submit packet

template<class T> T get(const char *p) {
    T v;
    memcpy(&v, p, sizeof v);
    return v;
}
template<class F> void until(F condition) {
    std::unique_lock lock(mutex);
    assert(changed.wait_for(lock, 5s, condition));
}
void complete(uint64_t fence) {
    std::lock_guard lock(mutex);
    assert(fence >= retired && fence <= issued);
    retired = fence;
    changed.notify_all();
}
kern_return_t open(io_service_t, task_port_t, uint32_t type, io_connect_t *out) {
    assert(type == 0x4147);
    *out = 1;
    return 0;
}
kern_return_t close(io_connect_t) { return 0; }
kern_return_t map(io_connect_t, uint32_t token, task_port_t, mach_vm_address_t *address, mach_vm_size_t *size, IOOptionBits) {
    std::lock_guard lock(mutex);
    auto &bo = bos.at(token);
    assert(bo.leased && !bo.mapped);
    bo.mapped = true;
    *address = bo.va;
    *size = bo.size;
    return 0;
}
kern_return_t unmap(io_connect_t, uint32_t token, task_port_t, mach_vm_address_t address) {
    std::lock_guard lock(mutex);
    auto &bo = bos.at(token);
    assert(bo.mapped && address == bo.va && bo.lastUse <= retired);
    bo.mapped = false;
    ++unmaps;
    return 0;
}
kern_return_t call(io_connect_t, uint32_t selector, const void *packet, size_t n, void *out, size_t *bytes) {
    std::unique_lock lock(mutex);
    const auto *p = static_cast<const char *>(packet);
    assert(!selector && n >= 8 && n <= 4088 && get<uint32_t>(p) == 0x4e544e4c);
    const auto method = get<uint32_t>(p + 4);
    n -= 8;
    p += 8;
    auto reply = [&](auto v) {
        assert(out && *bytes == sizeof v);
        memcpy(out, &v, sizeof v);
        return KERN_SUCCESS;
    };
    switch (method) {
    case 1: {
        struct Params { uint32_t version, input, output, flags; uint64_t max; };
        return reply(Params{2, 39, 36, 3u | (offer ? 0x10040u : 0u), 1ull << 28});
    }
    case 15: {
        struct Device { uint32_t chip, gmem; uint64_t base, trap, va, size; uint32_t other[6]; };
        return reply(Device{0x44030a20, 2432 * 1024, 0, 0x1fffffffff000, 1ull << 32, 1ull << 32, {16, 6, 1, 6, 1, 0}});
    }
    case 7: return reply(uint64_t(1));
    case 8: return reply(std::array<uint64_t, 2>{});
    case 2:
    case 16: {
        assert(n == 16);
        if (failAlloc) { failAlloc = false; return kIOReturnNoMemory; }
        const auto id = nextBo++;
        auto &bo = bos[id];
        bo.imported = method == 16;
        bo.size = get<uint64_t>(p + (bo.imported ? 8 : 0));
        if (bo.imported) assert(get<uint64_t>(p) == 0x200000);
        return reply(id);
    }
    case 3: {
        auto &bo = bos.at(get<uint64_t>(p));
        assert(n == 32 && !bo.va);
        bo.va = get<uint64_t>(p + 8);
        for (const auto &[id, other] : bos)
            if (&other != &bo) assert(other.va + other.size <= bo.va || bo.va + bo.size <= other.va);
        return reply(bo.va);
    }
    case 13: {
        const auto id = get<uint64_t>(p);
        auto &bo = bos.at(id);
        assert(!bo.imported && !bo.leased);
        bo.leased = true;
        return reply(std::array<uint64_t, 2>{id, bo.size});
    }
    case 14: {
        auto &bo = bos.at(get<uint64_t>(p));
        assert(bo.leased && !bo.mapped && bo.lastUse <= retired);
        bo.leased = false;
        return 0;
    }
    case 4: {
        const auto id = get<uint64_t>(p);
        auto &bo = bos.at(id);
        assert(!bo.leased && !bo.mapped && bo.lastUse <= retired);
        bos.erase(id);
        ++freed;
        return 0;
    }
    case 22: {
        auto &bo = bos.at(get<uint64_t>(p));
        assert(offer && bo.imported && bo.va && !bo.surface && n == 16 && !get<uint32_t>(p + 12));
        ++binds;
        const auto id = get<uint32_t>(p + 8);
        if (id == 42) return kIOReturnUnsupported;
        assert(id == 41);
        bo.surface = id;
        return 0;
    }
    case 5:
    case 21: {
        const bool scoped = method == 21;
        const unsigned count = get<uint32_t>(p), names = get<uint32_t>(p + 4);
        assert(count && count <= 128 && !get<uint64_t>(p + (scoped ? 16 : 8)));
        if (scoped) {
            assert(offer && count <= 32 && names <= 160 && count + names <= 168);
            assert(n == 48 + 24 * (count + names) && get<uint32_t>(p + 8) == 3 && !get<uint32_t>(p + 12));
        } else assert(n == 3104 && names == 0);
        if (full) {
            ++busy;
            changed.notify_all();
            return kIOReturnBusy;
        }
        ++(scoped ? flex : plain);
        lastLocal = ++issued;
        p += scoped ? 48 : 32;
        for (unsigned i = 0; i < count; ++i, p += 24) {
            auto &bo = bos.at(get<uint64_t>(p));
            assert(bo.va == get<uint64_t>(p + 8) && get<uint64_t>(p + 16) == 16);
            bo.lastUse = issued;
        }
        if (indirect) bos.at(indirect).lastUse = issued;
        if (!scoped) {
            for (auto &[id, bo] : bos) if (bo.surface) {
                ++marks;
                bo.lastUse = issued;
            }
        }
        for (unsigned i = 0; i < names; ++i, p += 24) {
            auto &bo = bos.at(get<uint64_t>(p));
            const auto flags = get<uint32_t>(p + 12);
            assert(bo.imported && get<uint32_t>(p + 8) == 0 && flags & (1u << 30));
            assert((flags & 0x3fffffffu) * 4096ull == bo.size && !get<uint64_t>(p + 16));
            if (bo.surface && (flags >> 31)) ++marks;
            bo.lastUse = issued;
        }
        changed.notify_all();
        return reply(issued);
    }
    case 6: {
        const auto fence = get<uint64_t>(p);
        assert(n == 16 && fence && fence <= lastLocal);
        ++waits;
        changed.notify_all();
        if (!changed.wait_for(lock, std::chrono::nanoseconds(get<uint64_t>(p + 8)), [&] { return retired >= fence; })) {
            ++timeouts;
            return kIOReturnTimeout;
        }
        return 0;
    }
    default: assert(false); // no hardware queue creation, close or unrelated selector
    }
    return kIOReturnUnsupported;
}
} // namespace fake

#define IOServiceOpen fake::open
#define IOServiceClose fake::close
#define IOConnectMapMemory64 fake::map
#define IOConnectUnmapMemory64 fake::unmap
#define IOConnectCallStructMethod fake::call
#include "../tools/turnipmetal/kernel.cc"
#undef IOServiceOpen
#undef IOServiceClose
#undef IOConnectMapMemory64
#undef IOConnectUnmapMemory64
#undef IOConnectCallStructMethod

namespace {
// Only the transport-facing members used by the real split code.
using Streams = std::vector<GpuIb>;
struct tu_queue { void *device; };
struct tu_darwin_queue {
    tu_queue tu;
    GpuQueueCreated kernel;
    std::span<const GpuSurfaceUse> surfaces;
    std::span<const GpuPoint> waits, signals;
    uint64_t value;
};
#define container_of(ptr, type, member) reinterpret_cast<type *>(ptr)
static VkResult vk_error(void *, VkResult result) { return result; }
static VkResult vk_errorf(void *, VkResult result, const char *, ...) { return result; }
#include "split.inc"
#undef container_of

uint64_t makeQueue() {
    GpuQueueCreated q;
    assert(!kernel::call(GpuMethodQueueCreate, nullptr, 0, &q, sizeof q));
    assert(q.value_slot == 2 * q.handle && kernel::slot(q.value_slot) == 0);
    return q.handle;
}
void drop(uint64_t id) { assert(!kernel::call(GpuMethodClose, GpuHandle{id})); }
uint64_t makeBo(uint32_t surface = 0, bool noCopy = false, uint64_t size = 16384) {
    opd::SurfacePages desc{0x200000, size, surface};
    GpuBoCreate req{surface ? uintptr_t(&desc) : noCopy ? desc.address : 0, size,
                    surface ? GpuBoSurface : noCopy ? GpuBoPages : GpuBoNew, 0};
    GpuBoCreated result;
    assert(!kernel::call(GpuMethodBoCreate, req, &result));
    return result.iova;
}
uint64_t submit(uint64_t q, uint64_t ib = 0, uint64_t surface = 0, unsigned access = 3, unsigned flags = 0) {
    struct Job { GpuSubmit job; GpuIb ib; GpuSurfaceUse use; };
    Job j{{q, uint16_t(ib != 0), uint16_t(surface != 0), 0, 0}, {ib, 4, flags}, {surface, access, 0}};
    GpuSubmitted result;
    assert(!kernel::call(GpuMethodSubmit, &j, sizeof(GpuSubmit) + 16 * (j.job.ibs + j.job.surfaces), &result, sizeof result));
    return result.value;
}
kern_return_t waitFor(uint64_t q, uint64_t value, uint64_t deadline = UINT64_MAX) {
    struct { GpuWait wait; GpuPoint point; } req{{deadline, 1, 0}, {q, value}};
    return kernel::call(GpuMethodWait, req);
}
uint64_t soon() {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return mach_absolute_time() + 5000000ull * base.denom / base.numer;
}
void finish(uint64_t q, uint64_t value) {
    fake::complete(fake::issued);
    assert(!waitFor(q, value));
}
void blockingSubmit(uint64_t q, uint64_t ib, uint64_t surface) {
    const auto old = fake::issued;
    auto submitting = std::async(std::launch::async, [=] { return submit(q, ib, surface); });
    fake::until([&] { return fake::issued > old; });
    assert(submitting.wait_for(10ms) == std::future_status::timeout);
    assert(waitFor(q, 1000, soon()) == kIOReturnTimeout); // no lock held by submit
    fake::complete(old + 1);
    const auto value = submitting.get();
    assert(kernel::slot(2 * q) == value);
}
struct Queue {
    uint64_t q;
    uint64_t completed() const { return kernel::slot(2 * q); }
    bool lost() const { return kernel::lost(); }
    void wait(uint64_t v) const { assert(!waitFor(q, v)); }
    void submitNothing() const { submit(q); }
};
struct Work {
    uint64_t value;
    std::function<void()> callback;
    void finish(const Queue &) { callback(); }
};
void concurrent(uint64_t ib) {
    Queue a{makeQueue()}, b{makeQueue()};
    Retirement<Queue, Work> ra(a), rb(b);
    std::thread ta([&] { ra.run(); }), tb([&] { rb.run(); });
    auto release = makeBo();
    std::promise<void> entered, first, second;
    auto done = first.get_future();
    const auto before = fake::waits;
    const auto start = fake::issued;
    ra.push({{submit(a.q, ib), [&] {
        drop(release);
        entered.set_value();
        rb.wait(1); // reenter the adapter from a completion handler
        first.set_value();
    }}});
    rb.push({{submit(b.q, ib), [&] { second.set_value(); }}});
    fake::until([&] { return fake::waits >= before + 2; });
    auto waiter = std::async(std::launch::async, [&] { return waitFor(b.q, 1); });
    fake::complete(start + 1);
    entered.get_future().get();
    assert(done.wait_for(5ms) == std::future_status::timeout);
    fake::complete(start + 2);
    assert(!waiter.get());
    second.get_future().get();
    done.get();
    ra.wait(1);
    ra.stop();
    rb.stop();
    ta.join();
    tb.join();
    drop(a.q);
    drop(b.q);
}
void splitCases(uint64_t q, uint64_t ib, uint64_t surface) {
    tu_darwin_queue queue{};
    queue.kernel.handle = q;
    // At IB 1 a second, unsplittable command buffer begins. Reject before
    // posting the valid prefix, even if names would have gone out before it.
    Streams streams(130, GpuIb{ib, 4, 0});
    streams[0].flags = streams[1].flags = GpuIbBegins;
    auto run = [&] { return queue_submit(&queue.tu, &streams, nullptr, 0, nullptr, 0, nullptr); };
    const auto before = kernel::stats.submits;
    assert(run() == VK_ERROR_UNKNOWN && kernel::stats.submits == before);
    std::vector<GpuSurfaceUse> names(65, GpuSurfaceUse{surface, 3, 0});
    queue.surfaces = names;
    assert(run() == VK_ERROR_UNKNOWN && kernel::stats.submits == before);
    streams.resize(2);
    const auto plain = fake::plain;
    assert(run() == VK_SUCCESS && fake::plain == plain + 1);
    assert(kernel::stats.submits == before + 3); // read marker, unnamed IBs, write marker
    finish(q, queue.value);
    queue.surfaces = {};
    streams.resize(33, GpuIb{ib, 4, 0});
    assert(run() == VK_SUCCESS && fake::plain == plain + 2); // too many IBs for method 21
    finish(q, queue.value);
}

void asyncCases(uint64_t q, uint64_t ib, bool scoped) {
    const auto q2 = makeQueue();
    assert(waitFor(q, 1, soon()) == kIOReturnTimeout);
    const auto data = makeBo();
    fake::indirect = fake::nextBo - 1;
    const auto value = submit(q, ib);
    assert(!kernel::slot(2 * q) && fake::issued > fake::retired);
    fake::indirect = 0;
    const auto surface = makeBo(41), pages = makeBo(0, true);
    assert(fake::binds == 1 && fake::waits == 0);
    std::thread closer([=] { drop(data); });
    closer.join();
    const auto other = makeBo();
    assert(other != data && !fake::unmaps && !fake::freed);
    const auto marker = submit(q2);
    const auto next = submit(q2);
    assert(!kernel::slot(2 * q2) && !fake::waits);
    assert(waitFor(q, value, soon()) == kIOReturnTimeout && !kernel::lost());
    finish(q2, marker);
    assert(kernel::slot(2 * q) == value && kernel::slot(2 * q2) == next);
    assert(fake::unmaps == 1 && fake::freed == 1);
    const auto reused = makeBo();
    assert(reused == data);
    const auto write = submit(q, ib, surface);
    assert(fake::marks == 1 && fake::issued > fake::retired);
    submit(q, ib, surface, GpuSurfaceRead);
    assert(fake::marks == (scoped ? 1u : 2u));
    auto split = submit(q, ib, 0, 0, opd::SeparateNames);
    assert(fake::marks == (scoped ? 2u : 3u) && (fake::flex > 0) == scoped);
    assert(fake::plain && split == write + 2);
    finish(q, split);
    splitCases(q, ib, surface);
    const auto refused = makeBo(42);
    blockingSubmit(q, ib, 0); // even unnamed work falls back while this import lives
    drop(refused);
    auto after = submit(q, ib);
    assert(fake::retired < fake::issued);
    finish(q, after);
    for (auto bo : {pages, surface, reused, other}) drop(bo);

    // An unscoped B also writes the surface closed after A. Only the
    // ordinary BO behind it may be freed when A retires.
    for (unsigned flags : {unsigned(opd::SeparateNames), 0u}) {
        const auto bound = makeBo(41), ordinary = makeBo();
        const auto boundId = fake::nextBo - 2, ordinaryId = fake::nextBo - 1;
        const auto a = submit(q, ib, bound);
        const auto fenceA = fake::issued;
        drop(bound);
        drop(ordinary);
        const auto b = submit(q2, ib, 0, 0, flags);
        fake::complete(fenceA);
        assert(!waitFor(q, a) && !kernel::lost());
        assert(!fake::bos.count(ordinaryId));
        assert(bool(fake::bos.count(boundId)) == (!scoped || flags != 0));
        finish(q2, b);
        assert(!fake::bos.count(boundId));
    }

    // A different connection fills the ring; our FIFO is empty.
    fake::full = true;
    ++fake::issued;
    auto retry = std::async(std::launch::async, [=] { return submit(q, ib); });
    fake::until([] { return fake::busy >= 4; });
    {
        std::lock_guard lock(fake::mutex);
        fake::full = false;
        fake::retired = fake::issued;
    }
    finish(q, retry.get());
    assert(!kernel::lost());

    for (unsigned i = 0; i < 16; ++i) submit(q, ib);
    const auto fullMarker = submit(q2);
    const auto old = fake::issued;
    const auto before = fake::waits;
    auto pressured = std::async(std::launch::async, [=] { return submit(q, ib); });
    fake::until([&] { return fake::waits > before; });
    fake::complete(old - 15);
    auto last = pressured.get();
    assert(kernel::slot(2 * q2) < fullMarker);
    finish(q, last);
    assert(kernel::slot(2 * q2) == fullMarker);

    // Release a live IB. Its CPU view, lease and GPU mapping must all survive.
    auto temp = makeBo();
    last = submit(q, temp);
    drop(temp);
    fake::failAlloc = true;
    auto n = fake::waits;
    auto alloc = std::async(std::launch::async, [] { return makeBo(); });
    fake::until([&] { return fake::waits > n; });
    fake::complete(fake::issued);
    auto replacement = alloc.get();
    assert(replacement == temp && kernel::stats.forced && !waitFor(q, last));
    drop(replacement);

    // At the high-water mark Close still returns; the next allocation
    // reclaims without waiting for unrelated work submitted after the close.
    auto big = makeBo(0, false, 64ull << 20);
    last = submit(q, big);
    drop(big);
    auto trigger = fake::issued;
    auto later = submit(q, ib);
    n = fake::waits;
    auto pressure = std::async(std::launch::async, [] { return makeBo(); });
    fake::until([&] { return fake::waits > n; });
    fake::complete(trigger);
    auto small = pressure.get();
    assert(kernel::slot(2 * q) == last && kernel::stats.forced == 2);
    finish(q, later);
    drop(small);

    // Reuse only after a marker on a closed queue can no longer publish.
    last = submit(q, ib);
    submit(q2);
    drop(q2);
    auto different = makeQueue();
    assert(different != q2);
    finish(q, last);
    auto again = makeQueue();
    assert(again == q2);
    drop(different);
    drop(again);
    concurrent(ib);
}
} // namespace

int main(int argc, char **argv) {
    alarm(20);
    assert(argc == 2);
    std::string mode = argv[1];
    fake::offer = mode != "absent";
    assert(kernel::connect(1));
    auto q = makeQueue(), ib = makeBo();
    if (mode == "absent" || mode == "sync") {
        auto surface = makeBo(41);
        blockingSubmit(q, ib, surface);
        assert(fake::binds == unsigned(fake::offer));
        drop(surface);
        if (mode == "sync") blockingSubmit(q, ib, 0);
        else finish(q, submit(q, ib));
    } else if (mode == "slow") {
        auto v = submit(q, ib);
        std::thread gpu([] { std::this_thread::sleep_for(3150ms); fake::complete(fake::issued); });
        assert(!waitFor(q, v) && !kernel::lost());
        gpu.join();
        assert(fake::timeouts >= 1);
    } else {
        asyncCases(q, ib, mode == "scoped");
        std::vector<uint64_t> ids;
        for (int i = 0; i < 64; ++i) ids.push_back(makeQueue());
        for (auto id : ids) drop(id);
        for (int i = 0; i < 2048; ++i) {
            auto id = makeQueue();
            assert(submit(id) == 1);
            drop(id);
        }
    }
    drop(ib);
    drop(q);
    assert(fake::bos.empty() && !kernel::lost());
    printf("PASS adapter %s\n", argv[1]);
}
