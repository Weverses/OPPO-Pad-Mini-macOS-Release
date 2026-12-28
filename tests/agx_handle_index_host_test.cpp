// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of Opd2515AgxHandleIndex.h: whatever comes and goes, a handle finds the buffer that walking the table finds.
// The table below is made, searched and grown as in Opd2515AgxAccelerator.cpp (find, noted, slot).

#include "Opd2515AgxHandleIndex.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

namespace {

struct Buffer {
	uint64_t handle;
	char rest[200];                 // as far apart as in the driver
};

struct Table {
	std::vector<Buffer> bos;
	std::vector<uint32_t> entry;
	AgxHandleIndex index{};
	uint32_t probe = 0, live = 0;
	uint64_t next, walks = 0;

	Table(bool indexed, uint64_t first) : bos(64), next(first) { if (indexed) reindex(); }

	auto at() { return [this](uint32_t i) { assert(i < bos.size()); return bos[i].handle; }; }
	void reindex()
	{
		entry.assign(bos.size() / 2 * AgxHandleIndex::kWays, 0);
		index = { entry.data(), (uint32_t)bos.size() / 2 };
		assert(index.entries() == entry.size());
		for (uint32_t i = 0; i < bos.size(); i++) index.note(bos[i].handle, i, at());
	}
	uint32_t walk(uint64_t handle) const
	{
		for (uint32_t i = 0; handle != 0 && i < bos.size(); i++)
			if (bos[i].handle == handle) return i + 1;
		return 0;
	}
	uint32_t find(uint64_t handle)
	{
		if (const uint32_t hint = index.find(handle, at())) return hint;
		walks++;
		const uint32_t found = walk(handle);
		if (found) index.note(handle, found - 1, at());
		return found;
	}
	uint64_t make(bool canGrowIndex = true)
	{
		uint32_t slot = 0;
		bool found = false;
		for (uint32_t n = 0; n < bos.size() && !found; n++) {
			slot = (probe + n) & (uint32_t)(bos.size() - 1);
			found = bos[slot].handle == 0;
		}
		if (!found) {
			slot = (uint32_t)bos.size();
			bos.resize(2 * bos.size());
			if (index.sets && canGrowIndex) reindex();
		}
		probe = slot + 1;
		bos[slot].handle = next++;
		index.note(bos[slot].handle, slot, at());
		live++;
		return bos[slot].handle;
	}
	void drop(uint64_t handle) { bos[find(handle) - 1] = {}; live--; }
};

void churn(uint64_t first, bool canGrowIndex)
{
	std::mt19937_64 random(first + canGrowIndex);
	Table t(true, first);
	std::vector<uint64_t> live;
	uint64_t lookups = 0;

	for (unsigned step = 0; step < 60000; step++) {
		const bool grow = live.size() < 1800 ? random() % 100 < 60 : random() % 100 < 50;
		if (live.empty() || grow) {
			live.push_back(t.make(canGrowIndex));
		} else {
			const size_t i = random() % live.size();
			const uint64_t gone = live[i];
			t.drop(gone);
			live[i] = live.back();
			live.pop_back();
			assert(t.find(gone) == 0);                      // never another buffer in the same slot
		}
		for (unsigned n = 0; n < 4 && !live.empty(); n++, lookups++) {
			const uint64_t handle = live[random() % live.size()];
			const uint32_t found = t.find(handle);
			assert(found != 0 && found == t.walk(handle) && t.bos[found - 1].handle == handle);
		}
	}
	assert(t.live == live.size() && t.find(0) == 0 && t.find(t.next) == 0);
	const uint64_t before = t.walks;
	for (int round = 0; round < 5; round++) for (uint64_t h : live) assert(t.find(h));
	printf("  first handle %#llx, index %s: %zu live in %zu slots, walks in five rounds over all: %llu of %zu\n",
	    (unsigned long long)first, canGrowIndex ? "grown with the table" : "kept small", live.size(), t.bos.size(),
	    (unsigned long long)(t.walks - before), 5 * live.size());
	if (canGrowIndex) assert((t.walks - before) * 100 < 5 * live.size());
}

void crowdedSet()
{
	// Six living buffers whose handles share a set: two are always without a hint and are still found.
	Table t(true, 1);
	std::vector<uint64_t> same;
	for (unsigned i = 0; i < 40; i++) {
		const uint64_t h = t.make();
		if (i % 7 == 0) same.push_back(h); else t.drop(h);
		if (i % 7 == 0) t.next = h + t.index.sets - (h + t.index.sets) % t.index.sets + 5;
	}
	assert(same.size() == 6);
	for (int round = 0; round < 3; round++)
		for (uint64_t h : same) assert(t.find(h) == t.walk(h) && t.find(h) != 0);
}

void withoutMemory()
{
	Table t(false, 1);                      // no index at all: as before this change
	const uint64_t a = t.make(), b = t.make();
	t.drop(a);
	assert(t.find(a) == 0 && t.find(b) == 2 && t.walks == 3);
}

void speed()
{
	double ns[2];
	for (int indexed = 0; indexed < 2; indexed++) {
		Table t(indexed, 1);
		std::vector<uint64_t> live;
		for (int i = 0; i < 1800; i++) live.push_back(t.make());
		std::mt19937 random(1);
		uint64_t sum = 0;
		const int count = indexed ? 400000 : 20000;
		const auto began = std::chrono::steady_clock::now();
		for (int i = 0; i < count; i++) sum += t.find(live[random() % live.size()]);
		ns[indexed] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - began).count() / count;
		assert(sum);
	}
	printf("  a lookup among 1,800 buffers on this machine: %.0f ns walking, %.0f ns with the index\n", ns[0], ns[1]);
}

} // namespace

int
main()
{
	churn(1, true);
	churn(1, false);
	churn(0xffffff00ull, true);             // handles pass 32 bits
	crowdedSet();
	withoutMemory();
	speed();
	puts("  PASS: agx_handle_index_host_test (180,000 changes, 720,000 lookups against the walk)");
}
