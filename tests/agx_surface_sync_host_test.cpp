// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of Opd2515AgxSurfaceSync.h: a CPU lock of a surface sees what the GPU wrote, without the writer
// waiting. IOSurface.kext is modelled after the instructions of the 27.3 (26C5035r) collection:
//   set_current_device_cache     marks the cache current, under the surface's lock
//   synchronize_device_caches    takes the mark off, drops the lock, calls operations 0, 2, 3, takes the lock again; with
//                                no current cache and a lock for writing it calls 2 and 3 on every cache
//   lockSurface                  refuses (0xe00002cc) an "avoid sync" lock while a device is current

#include "Opd2515AgxSurfaceSync.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

// ---- the GPU: one ring, jobs retire in order
struct Gpu {
	std::mutex m;
	std::condition_variable cv;
	uint32_t issued = 0, retired = 0;
	bool done(uint32_t f) { std::lock_guard<std::mutex> l(m); return (int32_t)(retired - f) >= 0; }
	void retire(uint32_t f) { std::lock_guard<std::mutex> l(m); retired = f; cv.notify_all(); }
	void wait(uint32_t f)
	{
		std::unique_lock<std::mutex> l(m);
		cv.wait(l, [&] { return (int32_t)(retired - f) >= 0; });
	}
};

struct Surface;
struct Cache {
	Surface * surface;
	int refs = 1;
};

Gpu gpu;
AgxSurfTable table;
std::mutex table_lock;
std::atomic<int> waits, giveBacks, waitedWithLock;

struct Surface {
	std::mutex lock;
	std::atomic<std::thread::id> owner{};
	Cache cache{ this };
	Cache * current = nullptr;
	std::atomic<int> pixels{ 0 };

	void take() { lock.lock(); owner = std::this_thread::get_id(); }
	void give() { owner = std::thread::id(); lock.unlock(); }
	void setCurrent() { take(); current = &cache; give(); }
	bool cpuLock(bool writes, bool avoidSync = false);
};

// ---- the driver's side, as in Opd2515AgxAccelerator.cpp
void
control(Cache * cache, unsigned op)
{
	if (op == kAgxSurfWait) {
		uint32_t fence = 0;
		bool pending;

		waitedWithLock += cache->surface->owner == std::this_thread::get_id();
		{
			std::lock_guard<std::mutex> l(table_lock);
			pending = agx_surf_fence(&table, cache, &fence);
		}
		if (pending && !gpu.done(fence)) {
			waits++;
			gpu.wait(fence);
		}
	} else if (op == kAgxSurfRelease) {
		giveBacks++;
		cache->refs--;
	}
}

bool
Surface::cpuLock(bool writes, bool avoidSync)
{
	take();
	if (avoidSync && current != nullptr) {
		give();
		return false;
	}
	if (Cache * c = current; c != nullptr) {
		c->refs++;
		current = nullptr;
		give();
		control(c, 0);
		control(c, kAgxSurfWait);
		control(c, kAgxSurfRelease);
		take();
	} else if (writes) {
		cache.refs++;
		give();
		control(&cache, kAgxSurfWait);
		control(&cache, kAgxSurfRelease);
		take();
	}
	give();
	return true;
}

// a submission that writes the surface; the GPU finishes it when retire() says so
uint32_t
submit(Surface & s)
{
	const uint32_t f = ++gpu.issued;

	{
		std::lock_guard<std::mutex> l(table_lock);
		assert(agx_surf_written(&table, &s.cache, f));
	}
	s.setCurrent();
	return f;
}

void
finish(Surface & s, uint32_t f, int pixels, int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
	s.pixels = pixels;
	gpu.retire(f);
}

// Without the mark a lock returns at once and reads the old picture: the fault this file exists for.
void
testOldKernelReadsStalePixels()
{
	Surface s;

	s.pixels = 1;
	const uint32_t f = ++gpu.issued;                /* a submission nobody told IOSurface about */
	std::thread g(finish, std::ref(s), f, 2, 30);
	assert(s.cpuLock(false));
	assert(s.pixels == 1);
	g.join();
	assert(s.pixels == 2);
}

void
testLockWaitsForTheWrite()
{
	Surface s;
	AgxSurfRecord r;

	assert(agx_surf_bind(&table, &s.cache, &r));
	for (int round = 0; round < 3; round++) {
		const int before = waits;
		const uint32_t f = submit(s);
		std::thread g(finish, std::ref(s), f, 10 + round, 20);

		assert(!s.cpuLock(true, true));         /* "avoid sync" is refused, not answered with old pixels */
		assert(s.cpuLock(round & 1));
		assert(s.pixels == 10 + round && waits == before + 1);
		assert(s.cpuLock(false) && waits == before + 1);        /* nothing new: no wait */
		g.join();
	}
	assert(waitedWithLock == 0 && s.cache.refs == 1);
	assert(agx_surf_unbind(&table, &s.cache) == &r && table.records == 0);
}

// The writer goes on at once: submitting does not wait for the GPU.
void
testWriterDoesNotWait()
{
	Surface s;
	AgxSurfRecord r;
	const int before = waits;

	agx_surf_bind(&table, &s.cache, &r);
	for (int i = 0; i < 100; i++) {
		submit(s);
	}
	assert(waits == before && !gpu.done(gpu.issued));
	gpu.retire(gpu.issued);
	assert(s.cpuLock(false) && waits == before);
	agx_surf_unbind(&table, &s.cache);
}

// A CPU writer waits for the last GPU write too, although a reader took the mark off before.
void
testCpuWriterWaitsWithoutMark()
{
	Surface s;
	AgxSurfRecord r;

	agx_surf_bind(&table, &s.cache, &r);
	const uint32_t f = submit(s);
	std::thread g(finish, std::ref(s), f, 5, 30);
	std::thread reader([&] { s.cpuLock(false); });
	std::this_thread::sleep_for(std::chrono::milliseconds(8));
	assert(s.cpuLock(true) && s.pixels == 5);
	reader.join();
	g.join();
	agx_surf_unbind(&table, &s.cache);
}

void
testSharedAndRecycled()
{
	static AgxSurfTable t;
	std::vector<AgxSurfRecord> pool(300);
	std::vector<char> keys(300 * 64);
	uint32_t f = 0;

	for (int i = 0; i < 300; i++) {                 /* every bucket is used many times over */
		assert(agx_surf_bind(&t, &keys[i * 64], &pool[i]));
	}
	assert(t.records == 300);
	AgxSurfRecord extra;
	assert(!agx_surf_bind(&t, &keys[64], &extra));  /* a second import of a surface */
	assert(agx_surf_written(&t, &keys[64], 7) && !agx_surf_fence(&t, &keys[0], &f));
	assert(agx_surf_unbind(&t, &keys[64]) == nullptr);
	assert(agx_surf_fence(&t, &keys[64], &f) && f == 7);    /* still known through the first */
	assert(agx_surf_unbind(&t, &keys[64]) == &pool[1]);
	assert(!agx_surf_fence(&t, &keys[64], &f) && !agx_surf_written(&t, &keys[64], 8));
	assert(agx_surf_unbind(&t, &keys[64]) == nullptr);
	assert(agx_surf_bind(&t, &keys[64], &pool[1]) && !agx_surf_fence(&t, &keys[64], &f));   /* a new surface there */
	for (int i = 0; i < 300; i++) {
		assert(agx_surf_unbind(&t, &keys[i * 64]) == &pool[i]);
	}
	assert(t.records == 0);
	for (AgxSurfRecord * b : t.bucket) {
		assert(b == nullptr);
	}
}

void
testFenceOrder()
{
	static AgxSurfTable t;
	AgxSurfRecord r;
	int key = 0;
	uint32_t f = 0;

	agx_surf_bind(&t, &key, &r);
	agx_surf_written(&t, &key, 0xfffffff0u);
	agx_surf_written(&t, &key, 5);                  /* the counter wrapped */
	assert(agx_surf_fence(&t, &key, &f) && f == 5);
	agx_surf_written(&t, &key, 0xfffffff8u);        /* two connections, reported out of order */
	assert(agx_surf_fence(&t, &key, &f) && f == 5);
	assert(agx_surf_unbind(&t, &key) == &r);
}

}

int
main()
{
	testOldKernelReadsStalePixels();
	testLockWaitsForTheWrite();
	testWriterDoesNotWait();
	testCpuWriterWaitsWithoutMark();
	testSharedAndRecycled();
	testFenceOrder();
	std::printf("agx_surface_sync_host_test: 6/6 passed (%d waits, %d references given back)\n", waits.load(),
	    giveBacks.load());
	return 0;
}
