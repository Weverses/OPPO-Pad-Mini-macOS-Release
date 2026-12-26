// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in Memory.mm. The caller's retained IOSurfaceRef owns the mapping.
// This board's ABI pins 4K units, while the CPU's mappings use vm_page_size.
static kern_return_t importMappedSurface(adreno::Device *gpu, IOSurfaceRef surface, adreno::Allocation *out) {
    opd::SurfaceRange range{};
    if (!opd::surfaceRange(uintptr_t(IOSurfaceGetBaseAddress(surface)), IOSurfaceGetAllocSize(surface),
                           vm_page_mask, range)) return kIOReturnBadArgument;
    auto kr = adreno::importSurface(gpu, {range.base, range.size, IOSurfaceGetID(surface)}, out);
    if (kr) return kr;
    out->offset = range.offset;
    out->address += range.offset;
    out->contents = IOSurfaceGetBaseAddress(surface);
    out->bytes = IOSurfaceGetAllocSize(surface);
    return KERN_SUCCESS;
}
