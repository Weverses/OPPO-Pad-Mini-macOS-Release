// SPDX-License-Identifier: BSD-2-Clause-Patent
// Method 22 and metadata imports share the real table, submit collection and control callback.
// Only IOSurface and the GPU are simulated. No timers or assumptions about thread scheduling.
#include "Opd2515AgxSurface.h"
#include "Opd2515AgxNmFallback.h"

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using namespace opd2515_surface;

struct Object {
    std::atomic<int> refs{1};
    void retain() { ++refs; }
    void release() { assert(--refs >= 0); }
};
struct Surface : Object {
    struct Cache : Object {
        Surface *owner;
        explicit Cache(Surface *s) : owner(s) {}
    } cache{this};
    std::atomic<void *> current{nullptr};
    uint32_t pixels = 0, valid = 0;
    ~Surface() { assert(refs == 1 && cache.refs == 1); }
};

struct Rig {
    std::vector<Entry> entries = std::vector<Entry>(kTableEntries);
    Table t{entries.data(), kTableEntries, 0, 0};
    Stats stats{};
    std::mutex tableLock;
    bool cpulock = true;
    bool locked = false, compositor = false, hung = false, noCache = false;
    unsigned controls = 0, lastLimit = 0;
    uint32_t retired = 0, waiting = 0;
    uint64_t clock = 0, signalled = 0;
    std::mutex gate;
    std::condition_variable cv;
    bool pause = false;

    ~Rig() { assert(!locked && t.used == 0); }
    void lockTable() { tableLock.lock(); locked = true; }
    void unlockTable() { locked = false; tableLock.unlock(); }
    void release(void *o) { assert(!locked); static_cast<Object *>(o)->release(); }
    void *cacheFor(void *s) {
        assert(!locked);
        if (noCache) return nullptr;
        auto &c = static_cast<Surface *>(s)->cache;
        c.retain();
        return &c;
    }
    void setControl(void *) { assert(!locked); ++controls; }
    void *current(void *s) { return static_cast<Surface *>(s)->current.load(); }
    void setCurrent(void *p) {
        uint32_t f;
        assert(!locked && lastWrite(t, p, &f));  // fence visible before the mark
        static_cast<Surface::Cache *>(p)->owner->current = p;
    }
    void markValid(void *p) { assert(!locked); ++static_cast<Surface::Cache *>(p)->owner->valid; }
    uint64_t now() { return clock; }
    bool done(uint32_t f) { return static_cast<int32_t>(retired - f) >= 0; }
    uint32_t limitMs() { return waitLimitMs(compositor); }
    int wait(uint32_t fence, uint32_t ms) {
        assert(!locked);
        std::unique_lock<std::mutex> l(gate);
        waiting = fence;
        lastLimit = ms;
        cv.notify_all();
        cv.wait(l, [&] { return !pause; });
        clock += hung ? ms : 1;
        return done(fence) ? 0 : -1;
    }
    void signal(void *, uint64_t v) { signalled = v; }
    void finish(Surface &s, uint32_t f) {
        std::lock_guard<std::mutex> l(gate);
        s.pixels = retired = f;
        pause = false;
        cv.notify_all();
    }
    void waitStarted(uint32_t f) {
        std::unique_lock<std::mutex> l(gate);
        cv.wait(l, [&] { return waiting == f; });
    }
    bool cpuLock(Surface &s, bool write, bool avoid = false) {
        if (avoid) return s.current == nullptr;
        if (s.current.exchange(nullptr) || write) {
            s.cache.retain();  // IOSurface owns a callback reference independently of any import
            control(*this, t, stats, &s.cache, kCacheWait, 0);
            control(*this, t, stats, &s.cache, kCacheRelease, 0);
        }
        return true;
    }
    uint32_t acquire(Surface &s) {
        s.retain();
        return static_cast<uint32_t>(attach(*this, t, stats, &s) + 1);
    }
    void give(uint32_t watch) { if (watch) detach(*this, t, static_cast<int>(watch - 1)); }
};

struct Bo { Binding binding{}; uint32_t fence = 0; };
struct Access { uint64_t handle; uint32_t offset, flags; };
struct View { const uint8_t *acc; uint32_t acc_count, acc_stride; bool scoped; };
struct Client {
    Rig &r;
    uint32_t watching = 0, bound = 0;
    std::vector<Bo> bos;
    explicit Client(Rig &rig, unsigned n = 1) : r(rig), bos(n) {}
    ~Client() { close(); }
    void freeBo(unsigned i) { r.give(remove(bos[i].binding, watching, bound)); }
    void close() {
        for (unsigned i = 0; i < bos.size(); ++i) freeBo(i);
        assert(!watching && !bound);
    }
    bool name(unsigned i, Surface &s, uint32_t id, bool bind = true) {
        uint32_t release = 0;
        const bool ok = install(&bos[i].binding, r.acquire(s), id, bind, watching, bound, release, r.cpulock);
        r.give(release);
        return ok;
    }
    Writes collect(uint32_t f, bool scoped, std::initializer_list<Access> accesses, uint32_t stride = 16) {
        std::vector<uint8_t> bytes(1 + accesses.size() * stride);
        unsigned i = 1;  // the caller's wire need not be aligned
        for (auto &a : accesses) { std::memcpy(bytes.data() + i, &a, sizeof(a)); i += stride; }
        View v{bytes.data() + 1, static_cast<uint32_t>(accesses.size()), stride, scoped};
        Writes w{};
        w.collect(r.t, r.stats, bos.data(), static_cast<uint32_t>(bos.size()), bound, v, f,
                  [&](uint64_t h) -> Bo * { return h && h <= bos.size() ? &bos[h - 1] : nullptr; }, r.cpulock);
        return w;
    }
    void submit(uint32_t f, uint32_t access) {
        auto w = collect(f, true, {{1, 0, (access << 30) | 1u}});
        w.publish(r, r.t, r.stats, f);
    }
};

void wireAndRefusal() {
    BindRequest b{}, input{0x100000023ULL, 42, 0};
    uint8_t data[17];
    std::memcpy(data + 1, &input, sizeof(input));
    assert(decodeBind(data + 1, 16, b) && b.handle == input.handle && b.surface_id == 42);
    assert(!decodeBind(nullptr, 16, b) && !decodeBind(&input, 15, b) && !decodeBind(&input, 17, b));
    for (BindRequest bad : {BindRequest{0, 42, 0}, BindRequest{1, 0, 0}, BindRequest{1, 42, 1}})
        assert(!decodeBind(&bad, sizeof(bad), b));
    for (unsigned mask = 0; mask < 16; ++mask)
        assert(canBind(mask & 1, mask & 2, mask & 4, mask & 8) == (mask == 15));
    const Span pages = spanOf(8192, [](uint64_t off) { return 0x8000 + off; });
    assert(isItsMemory(pages, 8192, [](uint64_t off) { return 0x8000 + off; }));
    assert(!isItsMemory(pages, 8192, [](uint64_t off) { return off ? 0xb000ULL : 0x8000ULL; }));
    Rig r;
    Surface a, b2;
    Client c(r);
    r.noCache = true;
    assert(!c.name(0, a, 7) && r.t.used == 0 && a.refs == 1);
    r.noCache = false;
    assert(c.name(0, a, 7) && c.name(0, a, 7));
    assert(!c.name(0, b2, 8) && !c.name(0, b2, 8, false));
    assert(c.watching == 1 && c.bound == 1 && r.t.used == 1 && b2.refs == 1);
    assert(r.t.entries[c.bos[0].binding.watch - 1].refs == 1);
    uint32_t release = 0;
    assert(!install(nullptr, r.acquire(b2), 8, true, c.watching, c.bound, release));
    r.give(release);  // close between lookup and commit
    assert(b2.refs == 1 && b2.cache.refs == 1);
    c.freeBo(0);
    assert(r.t.used == 0 && !c.bound && !c.watching);
    assert(c.name(0, a, 7, false) && c.name(0, a, 7) && c.bound == 1 && c.watching == 1);
}

void pixelsAndWriterProgress() {
    Rig r;
    Surface s;
    Client c(r);
    s.pixels = 1;
    assert(r.cpuLock(s, false) && s.pixels == 1); // without a mark, stale pixels
    assert(c.name(0, s, 7));
    for (unsigned f = 1; f <= 100; ++f) c.submit(f, 2);
    assert(!r.done(100) && !r.stats.waited && s.valid == 100 && !r.cpuLock(s, true, true));
    r.pause = true;
    std::thread reader([&] { assert(r.cpuLock(s, false) && s.pixels == 100); });
    r.waitStarted(100);
    assert(!s.current && s.pixels == 1);
    r.finish(s, 100);
    reader.join();
    assert(r.cpuLock(s, false) && r.stats.waited == 1 && !r.stats.late);
    c.submit(101, 3);
    s.current = nullptr;  // a CPU writer consults the list even after a reader took the mark
    r.pause = true;
    std::thread writer([&] { assert(r.cpuLock(s, true) && s.pixels == 101); });
    r.waitStarted(101);
    r.finish(s, 101);
    writer.join();
    assert(r.stats.waited == 2);
}

void sharedWritersAndUnscoped() {
    Rig r;
    Surface s, own, advisory, other;
    Client legacy(r), app(r, 4), peer(r);
    assert(legacy.name(0, s, 1, false) && app.name(0, s, 1) && app.name(1, own, 2));
    assert(app.name(2, advisory, 3, false) && app.name(3, s, 1) && peer.name(0, other, 4));
    assert(r.t.used == 4 && s.refs == 2 && s.cache.refs == 2);
    legacy.submit(1, 2);
    app.submit(2, 1);
    assert(!s.current);
    app.submit(3, 2);
    legacy.submit(4, 3);
    uint32_t f = 0;
    assert(lastWrite(r.t, &s.cache, &f) && f == 4 && !own.current);
    auto w = app.collect(5, false, {});
    w.publish(r, r.t, r.stats, 5);
    assert(lastWrite(r.t, &s.cache, &f) && f == 5 && s.valid == 3); // alias marked once
    assert(own.current && !advisory.current && !other.current);
    assert(app.bos[0].fence == 5 && app.bos[1].fence == 5 && app.bos[3].fence == 5);
    auto partial = app.collect(6, false, {{99, 0, 0xc0000001u}, {3, 0, 0xc0000001u}}, 24);
    partial.publish(r, r.t, r.stats, 6);
    assert(advisory.current && !other.current && r.stats.unscoped == 2);
    assert(lastWrite(r.t, &own.cache, &f) && f == 6);
    app.close();
    assert(lastWrite(r.t, &s.cache, &f) && f == 6 && r.t.used == 2);
    legacy.close();
    assert(!lastWrite(r.t, &s.cache, &f));
}

void refusalAndRecycling() {
    Rig r;
    std::vector<Surface> ss(kTableEntries + 1);
    Client c(r, kTableEntries + 1);
    for (unsigned i = 0; i < kTableEntries; ++i) assert(c.name(i, ss[i], i + 1));
    assert(!c.name(kTableEntries, ss.back(), 5000) && ss.back().refs == 1 && r.t.full == 1);
    auto w = c.collect(100, false, {});
    c.close();  // a snapshot holds all slots even when the last connection disappears
    assert(r.t.used == kTableEntries);
    w.publish(r, r.t, r.stats, 100);
    assert(r.t.used == 0);
    for (unsigned i = 0; i < kTableEntries; ++i) assert(ss[i].valid == 1 && ss[i].refs == 1);
    assert(c.name(0, ss[0], 1));
    uint32_t f;
    assert(!lastWrite(r.t, &ss[0].cache, &f));
    c.submit(0xfffffff0u, 3);
    c.submit(5, 3);
    c.submit(0xfffffff8u, 3);
    assert(lastWrite(r.t, &ss[0].cache, &f) && f == 5);
}

void limitsAndSignal() {
    for (bool ws : {false, true}) {
        Rig r;
        Surface s;
        Client c(r);
        assert(c.name(0, s, 2));
        c.submit(1, 2);
        r.compositor = ws;
        r.hung = true;
        assert(r.cpuLock(s, false));
        assert(r.lastLimit == (ws ? 50u : 250u) && r.stats.late == 1 && r.stats.waitedAbs == r.lastLimit);
        r.finish(s, 1);
        SignalRequest request{9, 77, &s, -1};
        control(r, r.t, r.stats, &s.cache, kCacheSignal, reinterpret_cast<uintptr_t>(&request));
        assert(r.signalled == 77 && request.result == 0 && r.stats.signals == 1);
    }
}

void disableAfterBind() {
    Rig r;
    Surface s, other, legacy;
    Client c(r, 3);
    assert(c.name(0, s, 7) && c.name(1, legacy, 8, false));
    c.submit(10, 2);
    r.cpulock = false;
    assert(!c.name(2, other, 9) && c.bound == 1 && r.t.used == 2);
    assert(r.cpuLock(s, false) && r.waiting == 10 && r.stats.waited == 1);
    auto scoped = c.collect(11, true, {{1, 0, 0x80000001u}, {2, 0, 0xc0000001u}});
    scoped.publish(r, r.t, r.stats, 11);
    assert(c.bos[0].fence == 11 && !legacy.current);
    assert(r.cpuLock(s, false) && r.waiting == 11 && r.stats.waited == 2);
    auto plain = c.collect(12, false, {});
    plain.publish(r, r.t, r.stats, 12);
    assert(c.bos[0].fence == 12 && r.cpuLock(s, false) && r.waiting == 12);
    c.freeBo(0);
    uint32_t fence;
    assert(!lastWrite(r.t, &s.cache, &fence) && !c.bound);
}

void closeDuringWaitAndFallback() {
    assert(agx_selectors_valid(0, true) && agx_selectors_valid(1, false) && !agx_selectors_valid(1, true));
    Rig r;
    Surface s;
    Client c(r);
    assert(c.name(0, s, 42));
    c.submit(9, 2);
    r.pause = true;
    std::thread reader([&] { assert(r.cpuLock(s, false) && s.pixels == 9); });
    r.waitStarted(9);
    agx_nmfb fb{};
    const bool offered = agx_offer_surface_bind(&fb, true, true);
    assert(offered && !agx_offer_surface_bind(&fb, false, true) && !agx_offer_surface_bind(&fb, true, false));
    for (int pid : {11, 12}) {
        assert(agx_nmfb_told(&fb, pid, 0));
        agx_nmfb_left(&fb, pid, 0, true);
    }
    assert(fb.off && offered && !agx_offer_surface_bind(&fb, true, true) && s.cache.refs == 3);
    c.close();
    assert(r.t.used == 0 && s.cache.refs == 2);
    Client next(r);
    assert(next.name(0, s, 42, false));
    next.submit(10, 3);
    r.finish(s, 9);
    reader.join();
    uint32_t f;
    assert(lastWrite(r.t, &s.cache, &f) && f == 10 && r.stats.waited == 1 && !r.stats.late);
    next.close();
    assert(s.cache.refs == 1 && s.refs == 1);
}
} // namespace

int main() {
    wireAndRefusal();
    pixelsAndWriterProgress();
    sharedWritersAndUnscoped();
    refusalAndRecycling();
    limitsAndSignal();
    disableAfterBind();
    closeDuringWaitAndFallback();
    std::puts("agx_surface_sync_host_test: PASS (bind, pixels, mixed clients, unscoped, recycling, timeout, close/fallback)");
}
