// SPDX-License-Identifier: BSD-2-Clause-Patent
// One ordered hardware ring, per-queue Metal timelines. A successful WaitFence
// (including the kernel's cache maintenance) is the only retirement authority.
#include "kernel.h"
#include "opd_abi.h"
#include "timeline.h"
#include "../shader_abi.h"
#include "util/vma.h"
#include <mach/mach_time.h>
#include <os/log.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>

namespace kernel {
namespace {
struct Bo {
    uint64_t handle, size, cpu;
    uint32_t token;
    bool imported, surface, unsynced;
    uint32_t state = GpuBoKeep;
};
io_connect_t conn;
GpuInfo facts{};
GpuPage progress{};
opd::Counters initial{};
opd::Timeline timeline;
const opd::StatusLine *status;
static_assert(opd::queueCount * 2 == GpuPageSlots);
struct Queue { uint64_t generation; bool open; };
Queue queues[opd::queueCount]{};
unsigned unsynced;
bool canBind, scoped, synchronous;
struct Deferred { uint64_t ticket, va; Bo bo; bool forced = false; };
std::deque<Deferred> deferred;
uint64_t heldBytes;
using Guard = std::unique_lock<std::mutex>;
util_vma_heap space;
std::map<uint64_t, Bo> objects; // ordered by IOVA, also the local BO handle
std::mutex lock;
std::condition_variable changed;
mach_timebase_info_data_t timebase;
struct Statistics {
    uint64_t submits, waited, fallback, busy, full, sync, deferred, forced, bound, refused, flex, lastLog;
} stats{};
os_log_t logHandle;

void noteSubmit(bool fallback, bool busy, bool full, bool sync, bool flex) {
    ++stats.submits;
    stats.waited += fallback || busy || full || sync;
    stats.fallback += fallback;
    stats.busy += busy;
    stats.full += full;
    stats.sync += sync;
    stats.flex += flex;
    const auto now = mach_absolute_time();
    if (stats.lastLog && now - stats.lastLog < 2000000000ull * timebase.denom / timebase.numer) return;
    stats.lastLog = now;
    os_log(logHandle, "submits=%{public}llu waited=%{public}llu unsynced=%{public}llu busy=%{public}llu "
           "full=%{public}llu sync=%{public}llu deferred=%{public}llu forced=%{public}llu "
           "bound=%{public}llu refused=%{public}llu flex=%{public}llu heldBytes=%{public}llu",
           stats.submits, stats.waited, stats.fallback, stats.busy, stats.full, stats.sync,
           stats.deferred, stats.forced, stats.bound, stats.refused, stats.flex, heldBytes);
}

kern_return_t wire(opd::Method method, const void *input, size_t length, void *output, size_t expected) {
    struct Packet { uint32_t magic, method; uint8_t payload[opd::maxPacket]; };
    Packet p;
    p.magic = opd::Tunnel;
    p.method = method;
    if (length) memcpy(p.payload, input, length);
    size_t bytes = expected;
    kern_return_t kr = IOConnectCallStructMethod(conn, 0, &p, 8 + length, output, output ? &bytes : nullptr);
    if (!kr && bytes != expected) kr = kIOReturnBadMessageID;
    if (kr && kr != kIOReturnBusy && kr != kIOReturnTimeout && method != opd::BindSurface)
        fprintf(stderr, "TurnipMetal: ABI v2 method %u failed %#x (%zu/%zu)\n", method, kr, bytes, expected);
    return kr;
}
template<class Out> kern_return_t read(opd::Method method, Out &out) {
    return wire(method, nullptr, 0, &out, sizeof out);
}
template<class In> kern_return_t send(opd::Method method, const In &in) {
    return wire(method, &in, sizeof in, nullptr, 0);
}
template<class In, class Out> kern_return_t send(opd::Method method, const In &in, Out &out) {
    return wire(method, &in, sizeof in, &out, sizeof out);
}

void failDevice() {
    __atomic_store_n(&progress.lost, 1u, __ATOMIC_RELEASE);
    changed.notify_all();
}

// The kernel must perform both coherency work and fault checking even if
// the status page already shows the fence. Never publish on a failed wait.
kern_return_t waitRing(uint32_t fence, uint64_t ns) {
    if (auto kr = send(opd::Wait, opd::WaitFor{fence, ns})) return kr;
    __asm__ volatile("dsb sy" ::: "memory");
    opd::Counters after{};
    if (auto kr = read(opd::Status, after)) return kr;
    if (after.faults != initial.faults || after.restarts != initial.restarts) {
        fprintf(stderr, "TurnipMetal: GPU fault/restart during submit\n");
        return kIOReturnIOError;
    }
    return KERN_SUCCESS;
}

void publish(opd::Pending item) {
    __atomic_store_n(&progress.slots[2 * item.queue], item.value, __ATOMIC_RELEASE);
}

kern_return_t dispose(uint64_t va, Bo bo) {
    if (bo.cpu) {
        if (auto kr = IOConnectUnmapMemory64(conn, bo.token, mach_task_self(), bo.cpu)) {
            fprintf(stderr, "TurnipMetal: unmap CPU view %#x\n", kr);
            return kr;
        }
    }
    if (bo.token) {
        if (auto kr = send(opd::CpuUnmap, opd::Unmap{bo.handle, bo.token, 0})) return kr;
    }
    if (auto kr = send(opd::Free, bo.handle)) return kr;
    util_vma_heap_free(&space, va, bo.size);
    return KERN_SUCCESS;
}

// The user client only tracks IB BOs. Data, heap and indirect addresses can
// outlive Close too. Never recycle a VA until both retirement and Free succeed.
kern_return_t reap() {
    while (!deferred.empty() && (timeline.empty() || deferred.front().ticket < timeline.oldest().ticket)) {
        const auto &entry = deferred.front();
        if (auto kr = dispose(entry.va, entry.bo)) {
            failDevice();
            return kr;
        }
        stats.forced += entry.forced;
        heldBytes -= entry.bo.size;
        deferred.pop_front();
    }
    return KERN_SUCCESS;
}

constexpr uint64_t waitSlice = 100000000ull;
uint64_t remaining(uint64_t deadline) {
    if (deadline == UINT64_MAX) return waitSlice;
    const auto now = mach_absolute_time();
    if (deadline <= now) return 0;
    return std::min<__uint128_t>(waitSlice, __uint128_t(deadline - now) * timebase.numer / timebase.denom);
}

// Every caller passes a copy, never a pointer into the FIFO. Another queue
// may retire this ticket and even reuse its slot while the mutex is dropped.
kern_return_t retire(opd::Pending item, Guard &guard, uint64_t deadline = UINT64_MAX) {
    while (!lost() && !timeline.empty() && timeline.oldest().ticket <= item.ticket) {
        const auto ns = remaining(deadline);
        if (!ns) return kIOReturnTimeout;
        guard.unlock();
        const auto kr = waitRing(item.fence, ns);
        guard.lock();
        if (lost()) break;
        if (timeline.empty() || timeline.oldest().ticket > item.ticket) return KERN_SUCCESS;
        if (kr == kIOReturnTimeout) continue; // kernel still up; no artificial limit on unlimited waits
        if (kr) {
            failDevice();
            return kr;
        }
        if (deadline != UINT64_MAX && mach_absolute_time() > deadline) return kIOReturnTimeout;
        timeline.retire(item.ticket, publish);
        changed.notify_all();
        return reap();
    }
    return lost() ? kIOReturnAborted : KERN_SUCCESS;
}

kern_return_t allocate(const GpuBoCreate &req, GpuBoCreated &result) {
    const bool surface = req.source == GpuBoSurface;
    const bool pages = surface || req.source == GpuBoPages;
    const auto *description = surface ? reinterpret_cast<const opd::SurfacePages *>(req.object) : nullptr;
    const auto address = surface ? description->address : req.object;
    if ((!pages && req.source != GpuBoNew) || (req.flags & GpuBoUnbacked)) return kIOReturnUnsupported;
    if (!req.bytes || req.bytes > facts.max_bo_bytes || (pages && ((req.bytes | address) & 4095)))
        return kIOReturnBadArgument;
    Bo bo{};
    bo.imported = pages;
    bo.surface = surface;
    bo.size = pages ? req.bytes : (req.bytes + 16383) & ~uint64_t(16383);
    const uint64_t va = util_vma_heap_alloc(&space, bo.size, 65536);
    if (!va) return kIOReturnNoMemory;
    auto kr = pages ? send(opd::Import, opd::Imported{address, bo.size}, bo.handle)
                    : send(opd::Alloc, opd::Allocation{bo.size, 14, 0}, bo.handle);
    if (kr) {
        util_vma_heap_free(&space, va, bo.size);
        return kr;
    }
    uint64_t mapped = 0;
    const bool cached = !pages && (facts.flags & GpuInfoCached);
    const uint32_t perms = req.flags & GpuBoGpuReadOnly ? 1 : 3;
    kr = send(opd::Map, opd::Mapping{bo.handle, va, perms, cached ? 1u : 0u, cached ? 3u : 2u, 0}, mapped);
    if (!kr && mapped != va) kr = kIOReturnBadArgument;
    if (!kr && !pages && !(req.flags & GpuBoNoCpu)) {
        opd::Lease lease{};
        kr = send(opd::CpuMap, bo.handle, lease);
        if (!kr) {
            bo.token = lease.token;
            mach_vm_size_t length = 0;
            mach_vm_address_t cpu = 0;
            kr = IOConnectMapMemory64(conn, lease.token, mach_task_self(), &cpu, &length,
                kIOMapAnywhere | (cached ? kIOMapCopybackCache : kIOMapWriteCombineCache));
            if (!kr) {
                bo.cpu = cpu;
                if (!cpu || length < bo.size || lease.bytes != bo.size) kr = kIOReturnVMError;
            }
        }
    }
    if (kr) {
        if (dispose(va, bo)) failDevice();
        return kr;
    }
    if (surface) {
        bo.unsynced = !canBind || send(opd::BindSurface, opd::Binding{bo.handle, description->id, 0});
        if (bo.unsynced) ++unsynced;
        if (canBind) ++(bo.unsynced ? stats.refused : stats.bound);
    }
    objects.emplace(va, bo);
    result = {va, va, bo.cpu, bo.size};
    return KERN_SUCCESS;
}

// Apply pressure to the next allocator, never to a destructor or a completion
// handler. A burst of closes can only add already allocated BOs. At most 16
// distinct fences can own deferred objects, below the kernel's 32 KINV entries.
kern_return_t reclaim(Guard &guard, bool all) {
    const auto target = all ? timeline.latest() : timeline.oldest();
    for (auto &entry : deferred) {
        if (entry.ticket > target.ticket) break;
        entry.forced = true;
    }
    return retire(target, guard);
}

kern_return_t createBo(const GpuBoCreate &req, GpuBoCreated &result, Guard &guard) {
    while (deferred.size() >= 128 || heldBytes >= (64ull << 20)) {
        if (auto kr = reclaim(guard, false)) return kr;
    }
    auto kr = allocate(req, result);
    if ((kr == kIOReturnNoMemory || kr == kIOReturnNoResources || kr == kIOReturnVMError) &&
        !lost() && !timeline.empty()) {
        if (auto error = reclaim(guard, true)) return error;
        kr = allocate(req, result);
    }
    return kr;
}

kern_return_t close(uint64_t handle) {
    if (handle < opd::queueCount) {
        auto &queue = queues[handle];
        if (!queue.open) return kIOReturnBadArgument;
        queue.open = false;
        changed.notify_all();
        return KERN_SUCCESS;
    }
    auto found = objects.find(handle);
    if (found == objects.end()) return kIOReturnBadArgument;
    const Bo bo = found->second;
    objects.erase(found);
    if (bo.unsynced) --unsynced;
    if (!timeline.empty()) {
        deferred.push_back({timeline.latest().ticket, handle, bo});
        heldBytes += bo.size;
        ++stats.deferred;
        return KERN_SUCCESS;
    }
    auto kr = dispose(handle, bo);
    if (kr) failDevice();
    return kr;
}

// The upstream backend serializes all driver_submit calls (State::submitting).
// Build the packet under lock, after any capacity wait, including Busy retries.
kern_return_t issue(const GpuSubmit &job, uint64_t &fence, bool &flex) {
    const auto *ibs = reinterpret_cast<const GpuIb *>(&job + 1);
    const auto *uses = reinterpret_cast<const GpuSurfaceUse *>(ibs + job.ibs);
    opd::Submission batch{}; // queue 0 is permanently open; all queues use one hardware ring
    for (unsigned i = 0; i < job.ibs; ++i) {
        const auto &ib = ibs[i];
        auto it = objects.upper_bound(ib.iova);
        if (it == objects.begin()) return kIOReturnBadArgument;
        --it;
        if (!batch.append(it->second.handle, it->first, it->second.size, ib.iova, ib.dwords))
            return kIOReturnBadArgument;
    }
    flex = scoped && !(ibs[0].flags & opd::SeparateNames) && opd::fitsFlex(job.ibs, job.surfaces);
    uint8_t packet[opd::maxPacket];
    size_t length = 0;
    if (flex) {
        const opd::FlexHeader header{job.ibs, job.surfaces, 3, 0, 0, 0, 0, 0}; // Has | Complete
        memcpy(packet, &header, sizeof header);
        length = sizeof header;
        memcpy(packet + length, batch.buffers, job.ibs * sizeof(opd::Buffer));
        length += job.ibs * sizeof(opd::Buffer);
    }
    for (unsigned i = 0; i < job.surfaces; ++i) {
        auto it = objects.find(uses[i].bo);
        if (it == objects.end() || !it->second.surface) return kIOReturnBadArgument;
        if (flex) {
            const auto &bo = it->second;
            const opd::Access access{bo.handle, 0, uint32_t(bo.size >> 12) | (uses[i].access << 30), 0};
            memcpy(packet + length, &access, sizeof access);
            length += sizeof access;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return flex ? wire(opd::SubmitFlex, packet, length, &fence, sizeof fence) : send(opd::Submit, batch, fence);
}

kern_return_t submit(const GpuSubmit &job, GpuSubmitted &reply, Guard &guard) {
    if (job.waits || job.signals) return kIOReturnUnsupported;
    if (job.queue >= opd::queueCount || !queues[job.queue].open) return kIOReturnBadArgument;
    bool busy = false, full = false, flex = false;
    opd::Pending item;
    if (job.ibs) {
        unsigned backoff = 25;
        for (;;) {
            while (timeline.full()) {
                full = true;
                if (auto kr = retire(timeline.oldest(), guard)) return kr;
            }
            uint64_t fence = 0;
            auto kr = issue(job, fence, flex);
            if (kr == kIOReturnBusy) {
                busy = true;
                // Room can be consumed by a different process, even with an empty FIFO.
                guard.unlock();
                std::this_thread::sleep_for(std::chrono::microseconds(backoff));
                guard.lock();
                if (lost()) return kIOReturnAborted;
                backoff = std::min(backoff * 2, 1000u);
                continue;
            }
            if (kr) return kr;
            item = timeline.push(job.queue, fence);
            if (!item.ticket) return kIOReturnBadMessageID;
            if (!flex && canBind && !deferred.empty()) {
                // Plain Submit marks every bound import, even one awaiting Free.
                // Keep earlier tickets at the front for reap() and reclaim().
                auto bound = std::stable_partition(deferred.begin(), deferred.end(),
                    [](const Deferred &d) { return !d.bo.surface || d.bo.unsynced; });
                for (; bound != deferred.end(); ++bound) bound->ticket = item.ticket;
            }
            break;
        }
    } else {
        item = timeline.marker(job.queue);
        if (!item.ticket) publish(item);
    }
    reply.value = item.value;
    changed.notify_all();
    // Plain no-copy pages have no IOSurfaceLock contract. WaitFence performs
    // KINV before release publication, even when STAT already shows completion.
    const bool fallback = job.ibs && unsynced && !synchronous;
    const bool sync = synchronous && item.ticket;
    noteSubmit(fallback, busy, full, sync, flex);
    return (fallback || sync) ? retire(item, guard) : KERN_SUCCESS;
}

kern_return_t waitFor(const GpuWait &wait, Guard &guard) {
    if (wait.count != 1 || wait.flags) return kIOReturnUnsupported;
    const auto point = *reinterpret_cast<const GpuPoint *>(&wait + 1);
    if (point.handle >= opd::queueCount || !queues[point.handle].open) return kIOReturnBadArgument;
    const auto queue = uint32_t(point.handle);
    const auto generation = queues[queue].generation;
    const bool forever = wait.deadline == UINT64_MAX;
    while (!lost() && queues[queue].open && queues[queue].generation == generation) {
        if (slot(2 * queue) >= point.value) return KERN_SUCCESS;
        const auto ns = remaining(wait.deadline);
        if (!ns) return kIOReturnTimeout;
        auto item = timeline.find(queue, point.value);
        if (!item.ticket) {
            // Retirement starts waiting before the first job is issued.
            if (forever) changed.wait(guard);
            else changed.wait_for(guard, std::chrono::nanoseconds(ns));
            continue;
        }
        uint32_t retired;
        if (forever && status && status->snapshot(retired)) item = timeline.coalesce(item, retired);
        if (auto kr = retire(item, guard, wait.deadline)) return kr;
    }
    return kIOReturnAborted;
}
} // namespace

bool connect(io_service_t accelerator) {
    auto kr = IOServiceOpen(accelerator, mach_task_self(), opd::Open, &conn);
    if (kr) {
        fprintf(stderr, "TurnipMetal: open OPD2515 accelerator %#x\n", kr);
        return false;
    }
    opd::Params params{};
    opd::Device d{};
    uint64_t ticks = 0;
    if (read(opd::Query, params) || params.version != 2 || read(opd::Info, d) ||
        d.chip != shader::chipID || d.trap != shader::ucheTrapBase || d.gmem != 2432 * 1024 ||
        !(d.flags & 1) || !d.size || read(opd::Status, initial) || read(opd::Timestamp, ticks)) {
        fprintf(stderr, "TurnipMetal: incompatible ABI %u chip %#x GMEM %u\n", params.version, d.chip, d.gmem);
        IOServiceClose(conn);
        return false;
    }
    if (params.flags & 32) {
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        if (!IOConnectMapMemory64(conn, 0x53544154, mach_task_self(), &address, &size,
                                  kIOMapAnywhere | kIOMapReadOnly)) {
            if (size >= sizeof(opd::StatusLine)) status = reinterpret_cast<const opd::StatusLine *>(address);
            else IOConnectUnmapMemory64(conn, 0x53544154, mach_task_self(), address);
        }
    }
    canBind = params.flags & opd::SurfaceSync;
    const char *sync = getenv("TM_SYNC"), *scope = getenv("TM_SCOPED");
    synchronous = sync && !strcmp(sync, "1");
    scoped = (params.flags & opd::ManifestFlex) && (!scope || strcmp(scope, "0"));
    logHandle = os_log_create("org.turnipmetal.opd2515", "submission");
    mach_timebase_info(&timebase);
    progress.clock_zero = mach_absolute_time() - GpuTicksToNs(ticks) * timebase.denom / timebase.numer;
    facts = {d.chip, (params.flags & 2) ? uint32_t(GpuInfoCached) : 0u, uintptr_t(&progress),
             d.base, d.trap, d.gmem, d.bank, d.swizzle, d.ubwc, d.macro, 0, params.maxBytes, d.size};
    util_vma_heap_init(&space, d.va, d.size);
    fprintf(stderr, "TurnipMetal: surfsync=%u scoped=%u sync=%u STAT hint=%u\n", canBind, scoped, synchronous, status != nullptr);
    fprintf(stderr, "TurnipMetal: ABI %u chip=%#x GMEM=%u flags=%#x faults=%llu restarts=%llu\n",
            params.version, d.chip, d.gmem, params.flags, initial.faults, initial.restarts);
    return true;
}
const GpuInfo &info() { return facts; }
const GpuPage *page() { return &progress; }

// All callers are in the pinned backend. Only wire() crosses the IOKit boundary.
kern_return_t call(GpuMethod method, const void *in, size_t, void *out, size_t) {
    std::unique_lock guard(lock);
    if (lost()) return kIOReturnAborted;
    switch (method) {
    case GpuMethodBoCreate:
        return createBo(*static_cast<const GpuBoCreate *>(in), *static_cast<GpuBoCreated *>(out), guard);
    case GpuMethodBoState: {
        // ABI v2 pins the backing until Free. Volatile contents therefore
        // survive; Empty discards the contents logically, not the mapping.
        // Upstream passes the same buffer for the request and the reply.
        const auto request = *static_cast<const GpuBoState *>(in);
        auto it = objects.find(request.handle);
        if (it == objects.end() || it->second.imported || request.zero || request.state > GpuBoEmpty)
            return kIOReturnBadArgument;
        *static_cast<GpuBoState *>(out) = {request.handle, it->second.state, 0};
        it->second.state = request.state;
        return KERN_SUCCESS;
    }
    case GpuMethodQueueCreate: {
        for (uint32_t q = 1; q < opd::queueCount; ++q) {
            const auto index = 2 * q;
            // Never reset a slot while a real job or attached marker can still publish to it.
            if (queues[q].open || slot(index) != timeline.last(q)) continue;
            queues[q].open = true;
            ++queues[q].generation;
            timeline.open(q);
            __atomic_store_n(&progress.slots[index], uint64_t(0), __ATOMIC_RELEASE);
            *static_cast<GpuQueueCreated *>(out) = {q, index, index + 1};
            return KERN_SUCCESS;
        }
        return kIOReturnNoResources;
    }
    case GpuMethodClose: return close(static_cast<const GpuHandle *>(in)->handle);
    case GpuMethodSubmit: {
        auto kr = submit(*static_cast<const GpuSubmit *>(in), *static_cast<GpuSubmitted *>(out), guard);
        if (kr == kIOReturnNotReady || kr == kIOReturnIOError || kr == kIOReturnBadMessageID) failDevice();
        return kr;
    }
    case GpuMethodWait: return waitFor(*static_cast<const GpuWait *>(in), guard);
    default:
        fprintf(stderr, "TurnipMetal: unsupported operation %u\n", method);
        return kIOReturnUnsupported;
    }
}
} // namespace kernel
