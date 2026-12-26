// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>

namespace opd {
// Import the pages already mapped into the client, never look up someone
// else's surface by its global ID. GPU VA covers the page prefix as well.
struct SurfaceRange {
    uint64_t base, offset, size;
};

inline bool surfaceRange(uint64_t address, uint64_t length, uint64_t pageMask, SurfaceRange &r) {
    if (!address || !length || length > UINT64_MAX - address ||
        address + length > UINT64_MAX - pageMask) return false;
    const uint64_t start = address & ~pageMask;
    r = {start, address - start, ((address + length + pageMask) & ~pageMask) - start};
    return true;
}
} // namespace opd
