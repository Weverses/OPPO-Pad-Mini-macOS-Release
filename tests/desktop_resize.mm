// SPDX-License-Identifier: BSD-2-Clause-Patent
// On OPD2515, compare the installed Metal driver with a bundle loaded in this
// process only. Exercise changing row pitches, odd edges and a live sibling.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

@protocol ResizeDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> loadDevice(const char *path) {
    if (!path) return MTLCreateSystemDefaultDevice();
    setenv("NATIVE_ADRENO_METAL_FORCE_PUBLISH", "1", 1);
    NSBundle *bundle = [NSBundle bundleWithPath:@(path)];
    if (![bundle loadAndReturnError:nil]) return nil;
    auto port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!port) return nil;
    return (id<MTLDevice>)[(id<ResizeDevice>)[bundle.principalClass alloc] initWithAcceleratorPort:port];
}

static id<MTLTexture> target(id<MTLDevice> dev, NSUInteger w, NSUInteger h) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    return [dev newTextureWithDescriptor:d];
}

static void clear(id<MTLCommandBuffer> cb, id<MTLTexture> texture, bool red) {
    auto rp = [MTLRenderPassDescriptor renderPassDescriptor];
    auto c = rp.colorAttachments[0];
    c.texture = texture;
    c.loadAction = MTLLoadActionClear;
    c.storeAction = MTLStoreActionStore;
    c.clearColor = MTLClearColorMake(red, 0, !red, 1);
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
}

static void check(id<MTLCommandQueue> q, id<MTLTexture> tex, uint32_t expected) {
    NSUInteger row = (tex.width * 4 + 255) & ~255UL;
    auto buffer = [q.device newBufferWithLength:row * tex.height options:MTLResourceStorageModeShared];
    auto cb = [q commandBuffer];
    auto blit = [cb blitCommandEncoder];
    if (!buffer || !blit) exit(2);
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(tex.width, tex.height, 1) toBuffer:buffer destinationOffset:0
    destinationBytesPerRow:row destinationBytesPerImage:row * tex.height];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) exit(3);
    for (NSUInteger y = 0; y < tex.height; ++y) {
        auto line = (const uint32_t *)((const uint8_t *)buffer.contents + row * y);
        for (NSUInteger x = 0; x < tex.width; ++x) {
            if (line[x] != expected) {
                fprintf(stderr, "pixel %lu,%lu: %08x != %08x\n", x, y, line[x], expected);
                exit(1);
            }
        }
    }
}

static constexpr uint32_t red = 0xffff0000, blue = 0xff0000ff;

// Empty must relinquish the backing. Restore while a second, live target
// still contains a different color, with an oversized retired donor available.
static void restore(id<MTLCommandQueue> q) {
    std::vector<uint64_t> ns;
    for (int i = 0; i < 64; ++i) @autoreleasepool {
        auto a = target(q.device, 1397, 829);
        auto b = target(q.device, 1396, 828);
        if (!a || !b) exit(2);
        @autoreleasepool {
            auto donor = target(q.device, 1501, 842);
            if (!donor) exit(2);
            auto cb = [q commandBuffer];
            clear(cb, a, true);
            clear(cb, b, false);
            clear(cb, donor, true);
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) exit(3);
        }
        if ([a setPurgeableState:MTLPurgeableStateEmpty] != MTLPurgeableStateNonVolatile ||
            a.allocatedSize != 0) exit(4);
        auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto previous = [a setPurgeableState:MTLPurgeableStateNonVolatile];
        auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (previous != MTLPurgeableStateEmpty || !a.allocatedSize || a.width != 1397 || a.height != 829) exit(4);
        if (i >= 4) ns.push_back(elapsed);
        check(q, a, 0);
        check(q, b, blue);
        auto cb = [q commandBuffer];
        clear(cb, a, true);
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) exit(3);
        check(q, a, red);
        check(q, b, blue);
    }
    std::sort(ns.begin(), ns.end());
    printf("PASS restore=64 restore_us n=%zu p50=%.1f p95=%.1f\n", ns.size(),
           ns[ns.size()/2-1] / 1000., ns[ns.size()*95/100-1] / 1000.);
}

// Interleave long runs of single-target passes with a second attachment.
// Check both outputs to catch stale slots across pass and command boundaries.
static void attachments(id<MTLCommandQueue> q) {
    auto a = target(q.device, 357, 239);
    auto b = target(q.device, 357, 239);
    if (!a || !b) exit(2);
    for (int i = 0; i < 8; ++i) @autoreleasepool {
        auto cb = [q commandBuffer];
        for (unsigned j = 0; j < 73; ++j) {
            if (j != 24 && j != 51) {
                clear(cb, a, (j + i) & 1);
                continue;
            }
            auto rp = [MTLRenderPassDescriptor renderPassDescriptor];
            for (unsigned slot = 0; slot < 2; ++slot) {
                auto c = rp.colorAttachments[slot];
                c.texture = slot ? b : a;
                c.loadAction = MTLLoadActionClear;
                c.storeAction = MTLStoreActionStore;
                bool isRed = slot && ((j + i) & 1);
                c.clearColor = MTLClearColorMake(isRed, 0, !isRed, 1);
            }
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) exit(3);
        check(q, a, (i & 1) ? red : blue);
        check(q, b, (i & 1) ? blue : red);
    }
    puts("PASS attachments=8");
}

// Replay seven consecutive pairs per size class. Keep three
// generations alive; matching a smaller, still-live texture is never valid.
// Report each cold allocation separately from the following warm cycles.
static void grow(id<MTLCommandQueue> q, bool medium) {
    constexpr unsigned windows[7][2] = {
        {1536, 1280}, {1728, 1344}, {1856, 1408}, {1920, 1408},
        {1984, 1472}, {2112, 1472}, {2176, 1472},
    };
    // Includes the 486x648 conversion target seen while scrolling Music.
    // Check the first reuse as well: mapping can push work into the next clear.
    constexpr unsigned tiles[7][2] = {
        {320, 320}, {384, 512}, {448, 576}, {486, 648},
        {512, 704}, {576, 768}, {640, 800},
    };
    const auto &sizes = medium ? tiles : windows;
    id<MTLTexture> live[3][2] = {};
    for (unsigned i = 0; i < 42; ++i) @autoreleasepool {
        const auto [w, h] = sizes[i % 7];
        auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto a = target(q.device, w, h);
        auto b = target(q.device, w, h);
        auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (!a || !b || a.width != w || a.height != h || b.width != w || b.height != h) exit(2);
        printf("%s %u %u %u %llu %llu %llu\n", medium ? "medium" : "pair", i, w, h,
               (unsigned long long)elapsed,
               (unsigned long long)a.allocatedSize, (unsigned long long)b.allocatedSize);
        auto cb = [q commandBuffer];
        clear(cb, a, i & 1);
        clear(cb, b, !(i & 1));
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) exit(3);
        if (i >= 3) {
            check(q, live[i % 3][0], (i & 1) ? blue : red);
            check(q, live[i % 3][1], (i & 1) ? red : blue);
        }
        live[i % 3][0] = a;
        live[i % 3][1] = b;
    }
    for (unsigned i = 39; i < 42; ++i) {
        check(q, live[i % 3][0], (i & 1) ? red : blue);
        check(q, live[i % 3][1], (i & 1) ? blue : red);
    }
    puts(medium ? "PASS medium=42" : "PASS grow=42");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 2) return 2;
        auto dev = loadDevice(argc == 2 ? argv[1] : nullptr);
        auto q = [dev newCommandQueue];
        if (!q) return 2;
        grow(q, false);
        std::vector<uint64_t> ns;
        for (int i = 0; i < 128; ++i) @autoreleasepool {
            NSUInteger w = 1536 - (37 * i % 173), h = 896 - (17 * i % 57);
            auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            auto a = target(dev, w, h);
            auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            if (i >= 8) ns.push_back(elapsed);
            auto b = target(dev, w - 1, h - 1);
            if (!a || !b || a.width != w || a.height != h) return 2;
            auto cb = [q commandBuffer];
            clear(cb, a, i & 1);
            clear(cb, b, !(i & 1));
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return 3;
            check(q, a, (i & 1) ? red : blue);
            check(q, b, (i & 1) ? blue : red);
        }
        std::sort(ns.begin(), ns.end());
        printf("PASS pairs=128 allocation_us n=%zu p50=%.1f p95=%.1f\n", ns.size(),
               ns[ns.size()/2-1] / 1000., ns[ns.size()*95/100-1] / 1000.);
        restore(q);
        attachments(q);
        grow(q, true);
    }
}
