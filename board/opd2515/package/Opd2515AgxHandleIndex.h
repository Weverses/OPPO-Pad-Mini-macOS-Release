// SPDX-License-Identifier: BSD-2-Clause-Patent
// A connection's buffer by its handle, without walking the table.
//
// WebKit's GPU process holds about 1,800 surfaces in MotionMark's Images test, and a submission looks up some twenty handles: half of
// this driver's time there went into walking the table (native-metal-a829/results/mm-lab/spin60).
//
// The table stays the only truth. An entry here is a hint, checked against the buffer that is in its slot now, so nothing has to be
// taken back when a buffer goes or its slot is used again. A handle without a hint is looked for in the table as before, and noted.
// Handles count up, so neighbours fall into different sets; four ways hold the older ones that share a set with them.
//
// No kernel dependencies: tests/agx_handle_index_host_test.cpp compiles it too.
#pragma once

#include <stdint.h>

struct AgxHandleIndex {                 // all zero: no index, every handle is looked for in the table
	static constexpr uint32_t kWays = 4;

	uint32_t * entry;               // sets * kWays of them: a slot + 1, or 0
	uint32_t sets;                  // a power of two

	uint32_t entries(void) const { return sets * kWays; }
	uint32_t set(uint64_t handle) const { return (uint32_t)handle & (sets - 1); }

	// handleAt(slot) is the handle in the table's slot, 0 when it is free. The slot + 1, or 0: look in the table.
	template <class HandleAt>
	uint32_t
	find(uint64_t handle, HandleAt handleAt) const
	{
		if (sets == 0 || handle == 0) {
			return 0;
		}
		const uint32_t * way = entry + set(handle) * kWays;

		for (uint32_t i = 0; i < kWays; i++) {
			if (way[i] != 0 && handleAt(way[i] - 1) == handle) {
				return way[i];
			}
		}
		return 0;
	}

	// The buffer `handle` is in `slot` of the table.
	template <class HandleAt>
	void
	note(uint64_t handle, uint32_t slot, HandleAt handleAt)
	{
		if (sets == 0 || handle == 0 || find(handle, handleAt) != 0) {
			return;
		}
		uint32_t * way = entry + set(handle) * kWays;
		uint32_t pick = (uint32_t)(handle / sets) % kWays;      // four living ones share the set: one makes room

		for (uint32_t i = 0; i < kWays; i++) {
			const uint64_t there = way[i] != 0 ? handleAt(way[i] - 1) : 0;

			if (there == 0 || set(there) != set(handle)) {
				pick = i;                               // empty, or its buffer is gone
				break;
			}
		}
		way[pick] = slot + 1;
	}
};
