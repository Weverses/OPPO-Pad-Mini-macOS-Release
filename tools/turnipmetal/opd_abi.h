// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>

// Wire records of board/opd2515/package/Opd2515AgxAccelerator.cpp, ABI v2.
// These are not the in-process TurnipMetal Gpu* records.
namespace opd {
constexpr uint32_t Open = 0x4147, Tunnel = 0x4e544e4c;
enum Method : uint32_t {
    Query = 1, Alloc, Map, Free, Submit, Wait, Timestamp, Status,
    CpuMap = 13, CpuUnmap, Info, Import, SubmitFlex = 21, BindSurface
};
struct Params { uint32_t version, input, output, flags; uint64_t maxBytes; };
struct Device {
    uint32_t chip, gmem;
    uint64_t base, trap, va, size;
    uint32_t bank, swizzle, macro, ubwc, flags, reserved;
};
struct Allocation { uint64_t bytes; uint32_t align, contiguous; };
struct Mapping { uint64_t handle, iova; uint32_t permissions, writeback, shareability, reserved; };
struct Lease { uint32_t token, reserved; uint64_t bytes; };
struct Unmap { uint64_t handle; uint32_t token, reserved; };
struct Imported { uint64_t address, bytes; };
struct Binding { uint64_t handle; uint32_t surface, reserved; };
constexpr uint32_t SurfaceSync = 1u << 16, ManifestFlex = 64;
// In-process only. GpuBoSurface carries the address of this descriptor until
// BoCreate returns. An IB with names sent separately cannot claim completeness.
struct SurfacePages { uint64_t address, bytes; uint32_t id; };
constexpr uint32_t SeparateNames = 1u << 31;

struct Buffer { uint64_t handle, iova, bytes; };
struct Submission {
    static constexpr uint32_t capacity = 128;
    uint32_t count, reserved;
    uint64_t queue, waitFence, waitTimeout;
    Buffer buffers[capacity];

    bool append(uint64_t handle, uint64_t base, uint64_t size, uint64_t address, uint32_t dwords) {
        const uint64_t bytes = uint64_t(dwords) * 4;
        if (count >= capacity || !dwords || dwords > 0xfffff || bytes > size ||
            address < base || address - base > size - bytes) return false;
        buffers[count++] = {handle, address, bytes};
        return true;
    }
};
struct Access { uint64_t handle; uint32_t offsetPages, pagesAndFlags; uint64_t cpuTag; };
struct FlexHeader {
    uint32_t count, accesses, flags, reserved;
    uint64_t queue, waitFence, waitTimeout, sequence;
};
constexpr unsigned maxPacket = 4080;
constexpr bool fitsFlex(unsigned buffers, unsigned accesses) {
    return buffers && buffers <= 32 && accesses <= 160 && buffers + accesses <= 168;
}
static_assert(sizeof(Binding) == 16 && sizeof(Access) == 24 && sizeof(FlexHeader) == 48);
static_assert(sizeof(FlexHeader) + 168 * sizeof(Access) == maxPacket);
struct WaitFor { uint64_t fence, ns; };
struct Counters { uint64_t faults, restarts; };
static_assert(sizeof(Params) == 24 && sizeof(Device) == 64 && sizeof(Submission) == 3104);
static_assert(sizeof(Mapping) == 32 && sizeof(Lease) == 16 && sizeof(Unmap) == 16);
static_assert(sizeof(Allocation) == 16 && sizeof(Imported) == 16 && sizeof(WaitFor) == 16);
} // namespace opd
