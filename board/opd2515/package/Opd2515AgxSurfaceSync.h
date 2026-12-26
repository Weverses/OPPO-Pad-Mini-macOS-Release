// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CPU's lock of an IOSurface waits for the GPU's writes to it.
//
// IOSurface.kext keeps a "device cache" in a surface for each device that asked for one. While a device is the surface's
// current one, the next CPU lock takes that mark off and calls the cache's control function without holding the surface's
// lock: IOSurface::synchronize_device_caches in the 27.3 (26C5035r) collection calls operation 0, then 2 (wait), then 3
// (give back the reference it took). A CPU lock for writing also calls 2 and 3 on the caches of a surface that has no
// current device. So the wait can sit in the kernel, at the CPU's own access, and a client need not hold every frame back
// until the GPU is done. The use of these functions follows yzddmr6/onepluspad-2pro-macos v0.15.0,
// drivers/soc/gpu/Sm8750Gpu/core/GpuSurfaceCache.cpp (MIT); the table below is written for this driver.
//
// This header is the table alone, without kernel dependencies: tests/agx_surface_sync_host_test.cpp compiles it too.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Operations of a device cache's control function that matter here. 4 and 5 come with the surface's lock held.
enum AgxSurfOperation : unsigned {
	kAgxSurfWait = 2,
	kAgxSurfRelease = 3,
	kAgxSurfSignal = 9,
};

// Operation 9's argument (IOSurfaceDeviceCache::signalEventOperation builds it on its stack).
struct AgxSurfSignal {
	uint64_t operation, value;
	void * event;                   // IOSurfaceSharedEvent
	int32_t result;                 // IOReturn, kIOReturnUnsupported until set
};
static_assert(sizeof(AgxSurfSignal) == 32 && offsetof(AgxSurfSignal, result) == 24, "IOSurface.kext's own layout");

// One surface, however many buffers of however many connections are bound to it.
struct AgxSurfRecord {
	const void * cache;             // the surface's device cache for this driver: the key
	AgxSurfRecord * next;
	uint32_t binds;
	uint32_t fence;                 // of the last submission that wrote it
	bool written;                   // fence means something
};

struct AgxSurfTable {
	static constexpr unsigned kBuckets = 32;
	AgxSurfRecord * bucket[kBuckets];
	uint32_t records;
};

static inline AgxSurfRecord **
agx_surf_slot(AgxSurfTable * t, const void * cache)
{
	AgxSurfRecord ** at = &t->bucket[((uintptr_t)cache >> 6) % AgxSurfTable::kBuckets];

	while (*at != nullptr && (*at)->cache != cache) {
		at = &(*at)->next;
	}
	return at;
}

// Takes `fresh` for a surface not seen before. False: it was known and `fresh` is still the caller's.
static inline bool
agx_surf_bind(AgxSurfTable * t, const void * cache, AgxSurfRecord * fresh)
{
	AgxSurfRecord ** at = agx_surf_slot(t, cache);

	if (*at != nullptr) {
		(*at)->binds++;
		return false;
	}
	*fresh = AgxSurfRecord{ cache, nullptr, 1, 0, false };
	*at = fresh;
	t->records++;
	return true;
}

// The record to free once no buffer is bound to the surface any more, else null.
static inline AgxSurfRecord *
agx_surf_unbind(AgxSurfTable * t, const void * cache)
{
	AgxSurfRecord ** at = agx_surf_slot(t, cache);
	AgxSurfRecord * r = *at;

	if (r == nullptr || --r->binds != 0) {
		return nullptr;
	}
	*at = r->next;
	t->records--;
	return r;
}

// Fences are 32-bit and wrap: a later one is ahead by less than half the range.
static inline bool
agx_surf_written(AgxSurfTable * t, const void * cache, uint32_t fence)
{
	AgxSurfRecord * r = *agx_surf_slot(t, cache);

	if (r == nullptr) {
		return false;
	}
	if (!r->written || (int32_t)(fence - r->fence) > 0) {
		r->fence = fence;
	}
	r->written = true;
	return true;
}

// The fence did not come in time: the next CPU access need not wait for it again.
static inline void
agx_surf_gave_up(AgxSurfTable * t, const void * cache, uint32_t fence)
{
	AgxSurfRecord * r = *agx_surf_slot(t, cache);

	if (r != nullptr && r->written && r->fence == fence) {
		r->written = false;
	}
}

// The fence a CPU access has to wait for; false: the GPU never wrote the surface.
static inline bool
agx_surf_fence(AgxSurfTable * t, const void * cache, uint32_t * fence)
{
	const AgxSurfRecord * r = *agx_surf_slot(t, cache);

	if (r == nullptr || !r->written) {
		return false;
	}
	*fence = r->fence;
	return true;
}
