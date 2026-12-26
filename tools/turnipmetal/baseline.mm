// SPDX-License-Identifier: BSD-2-Clause-Patent
// Check the actual device's bundle in both isolated and system modes.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

@protocol AcceleratorPlugin
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned count = 256 * 1024;
constexpr int warmup = 3, rounds = 31;
constexpr auto source = R"MSL(
#include <metal_stdlib>
using namespace metal;
#if TM_STAGE == 0
kernel void affine(device const uint *input [[buffer(0)]], device uint *output [[buffer(1)]],
                   constant uint &bias [[buffer(2)]], uint index [[thread_position_in_grid]]) {
    output[index] = 3 * input[index] + bias;
}
#elif TM_STAGE == 3
vertex float4 corners(uint i [[vertex_id]], constant float2 *p [[buffer(0)]]) {
    return float4(p[i], 0, 1);
}
#elif TM_STAGE == 5
fragment float4 sampleRows(float4 p [[position]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler point(filter::nearest);
    return image.sample(point, p.xy / 512.f);
}
#elif TM_STAGE == 4
fragment float4 weights(float3 b [[barycentric_coord]]) {
    return float4(b, 1);
}
#else
struct Vertex { float4 xy [[position]]; };
#if TM_STAGE == 1
vertex Vertex triangle(uint index [[vertex_id]]) {
    return { float4(index == 1 ? 3.f : -1.f, index == 2 ? 3.f : -1.f, 0, 1) };
}
#else
fragment float4 pattern(Vertex in [[stage_in]], constant uint &phase [[buffer(0)]]) {
    uint2 p = uint2(in.xy.xy);
    return float4((p.x >> 5) & 1u, (p.y >> 4) & 1u, ((p.x ^ p.y) + phase) & 1u, 1);
}
#endif
#endif
)MSL";

void check(bool ok, NSString *step, NSError *error = nil) {
    if (ok) return;
    fprintf(stderr, "FAIL: %s%s%s\n", step.UTF8String, error ? ": " : "", error ? error.description.UTF8String : "");
    _exit(1);
}

} // namespace

#ifndef TM_SYSTEM
#include "stages.h"
#endif

namespace {
id<MTLDevice> openDriver() {
    char build[2048] = {};
    size_t bytes = sizeof build;
    check(sysctlbyname("kern.opd2515.build_info", build, &bytes, nullptr, 0) == 0 &&
          strstr(build, "model=OPD2515 "), @"OPD2515 required");
#ifdef TM_SYSTEM
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    check(device && [[NSBundle bundleForClass:device.class].bundlePath isEqualToString:
        @"/System/Library/Extensions/TurnipMetal.bundle"], @"Default device is not system TurnipMetal");
#else
    auto path = [NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:@"TurnipMetal.bundle"];
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    NSError *error = nil;
    BOOL loaded = [bundle loadAndReturnError:&error];
    check(loaded && [NSStringFromClass(bundle.principalClass) isEqual:@"TurnipMetalDevice"], @"Load TurnipMetal", error);
    auto port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    check(port != IO_OBJECT_NULL, @"AGXAccelerator");
    id<MTLDevice> device = (id<MTLDevice>)[(id<AcceleratorPlugin>)[bundle.principalClass alloc] initWithAcceleratorPort:port];
    IOObjectRelease(port);
    check(device && [NSBundle bundleForClass:device.class] == bundle, @"Device ownership");
#endif
    printf("device: %s (%s)\n", device.name.UTF8String, NSStringFromClass(device.class).UTF8String);
    return device;
}

void finish(id<MTLCommandBuffer> cmd) {
    [cmd commit];
    [cmd waitUntilCompleted];
    check(cmd.status == MTLCommandBufferStatusCompleted, @"Command completion", cmd.error);
}

template <class Encode, class Validate>
void measure(const char *name, id<MTLCommandQueue> queue, Encode encode, Validate validate) {
    std::array<double, rounds> us{};
    for (int n = -warmup; n < rounds; ++n) @autoreleasepool {
        const auto start = Clock::now();
        id<MTLCommandBuffer> cmd = queue.commandBuffer;
        encode(cmd, uint32_t(n + warmup));
        finish(cmd);
        if (n >= 0) us[n] = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
        validate(uint32_t(n + warmup));
    }
    printf("%s samples_us:", name);
    for (double v : us) printf(" %.2f", v);
    std::sort(us.begin(), us.end());
    printf("\nPASS %s: n=%d median=%.2f us p95=%.2f us\n", name, rounds, us[rounds / 2], us[29]);
}

void compute(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline) {
    auto src = [device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared];
    auto dst = [device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared];
    check(src.contents && dst.contents, @"Compute buffers");
    auto *input = static_cast<uint32_t *>(src.contents);
    auto *output = static_cast<uint32_t *>(dst.contents);
    for (uint32_t i = 0; i < count; ++i) input[i] = 7919u * i;
    measure("affine-262144", queue, [&](id<MTLCommandBuffer> cmd, uint32_t bias) {
        id<MTLComputeCommandEncoder> enc = cmd.computeCommandEncoder;
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:dst offset:0 atIndex:1];
        [enc setBytes:&bias length:4 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(count / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
    }, [&](uint32_t bias) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t expected = (i * 7919u) * 3u + bias;
            if (output[i] != expected) {
                fprintf(stderr, "affine[%u] = %u expected %u\n", i, output[i], expected);
                check(false, @"Compute readback");
            }
        }
    });
}

void checkQueues(id<MTLDevice> device, id<MTLCommandQueue> first) {
    auto second = [device newCommandQueue];
    check(second != nil, @"Second queue");
    constexpr unsigned jobs = 48, bytes = 65536;
    auto buffer = [device newBufferWithLength:jobs * bytes options:MTLResourceStorageModeShared];
    check(buffer.contents != nullptr, @"Interleaved output");
    for (unsigned i = 0; i < jobs; ++i) {
        auto cmd = [(i % 2 ? second : first) commandBuffer];
        auto blit = [cmd blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(i * bytes, bytes) value:uint8_t(i + 11)];
        [blit endEncoding];
        [cmd commit];
    }
    // No per-job waits. A marker must not complete before its preceding writes.
    finish([second commandBuffer]);
    finish([first commandBuffer]);
    auto *data = static_cast<const uint8_t *>(buffer.contents);
    for (unsigned i = 0; i < jobs; ++i) {
        auto *p = data + i * bytes;
        check(std::all_of(p, p + bytes, [i](uint8_t x) { return x == i + 11; }), @"Interleaved readback");
    }
    puts("PASS 48 writes, two queues and two completion markers");
}

// Completion callbacks can lag even a synchronous submission. Compare the
// return from commit to the GPU timestamp in the same CLOCK_UPTIME_RAW domain.
void checkRelease(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    constexpr unsigned jobs = 64, stride = 256;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                 width:1024 height:1024 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    auto output = [device newBufferWithLength:jobs * stride options:MTLResourceStorageModeShared];
    check(output.contents, @"Release readback");
    NSMutableArray<id<MTLCommandBuffer>> *commands = [NSMutableArray array];
    uint64_t returned[jobs];
    for (unsigned i = 0; i < jobs; ++i) @autoreleasepool {
        auto temp = [device newTextureWithDescriptor:desc];
        check(temp != nil, @"In-flight texture");
        auto cmd = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = temp;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        color.clearColor = MTLClearColorMake((i + 1) / 255., 1, 0, 1);
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
        auto blit = [cmd blitCommandEncoder];
        [blit copyFromTexture:temp sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(511,511,0)
                   sourceSize:MTLSizeMake(1,1,1) toBuffer:output destinationOffset:i * stride
          destinationBytesPerRow:stride destinationBytesPerImage:stride];
        [blit endEncoding];
        [cmd commit];
        returned[i] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [commands addObject:cmd]; // no client texture reference survives this iteration
    }
    unsigned early = 0;
    for (unsigned i = 0; i < jobs; ++i) {
        auto cmd = commands[i];
        [cmd waitUntilCompleted];
        check(cmd.status == MTLCommandBufferStatusCompleted, @"Release completion", cmd.error);
        check(static_cast<uint32_t *>(output.contents)[i * stride / 4] == (0xff00ff00u | ((i + 1) << 16)),
              @"In-flight texture readback");
        if (cmd.GPUEndTime > cmd.GPUStartTime && cmd.GPUEndTime * 1e9 > returned[i] + 100000) ++early;
    }
    const char *sync = getenv("TM_SYNC");
    printf("GPU end > commit return + 100 us: %u/%u\n", early, jobs);
    if (!sync || strcmp(sync, "1")) check(early > 0, @"Could not prove asynchronous commit");
    puts("PASS 64 in-flight texture releases and readbacks");
}

void checkTransient(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    // The compositor may request transient MSAA even without lazy BOs.
    constexpr unsigned size = 128;
    auto shape = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                width:size height:size mipmapped:NO];
    shape.usage = MTLTextureUsageRenderTarget;
    shape.storageMode = MTLStorageModeShared;
    auto target = [device newTextureWithDescriptor:shape];
    shape.textureType = MTLTextureType2DMultisample;
    shape.sampleCount = 4;
    shape.storageMode = MTLStorageModeMemoryless;
    auto temp = [device newTextureWithDescriptor:shape];
    check(target && temp && temp.storageMode == MTLStorageModeMemoryless, @"Transient texture");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto color = pass.colorAttachments[0];
    color.texture = temp;
    color.resolveTexture = target;
    color.loadAction = MTLLoadActionClear;
    color.storeAction = MTLStoreActionMultisampleResolve;
    color.clearColor = MTLClearColorMake(1, 0, 1, 1);
    auto cmd = [queue commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    finish(cmd);
    std::vector<uint32_t> pixels(size * size);
    [target getBytes:pixels.data() bytesPerRow:size * 4 fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0];
    check(std::all_of(pixels.begin(), pixels.end(), [](uint32_t x) { return x == 0xffff00ff; }), @"Transient resolve");
    puts("PASS memoryless 4x MSAA resolve");
}

// Core Animation drops its transient targets as soon as a pass is encoded. The driver keeps four idle ones and frees the rest, here
// long before the commit, while the recorded passes still name their memory when Turnip bypasses tile memory (TU_DEBUG=sysmem).
void checkTransientChurn(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    constexpr unsigned count = 9;
    auto shape = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    auto cmd = [queue commandBuffer];
    NSMutableArray<id<MTLTexture>> *targets = [NSMutableArray array];
    for (unsigned i = 0; i < count; ++i) @autoreleasepool {
        // More than double each time around, so that no idle one is large enough or small enough to be used again.
        const unsigned size = 64u << (i % 5);
        shape.width = shape.height = size;
        shape.textureType = MTLTextureType2D;
        shape.sampleCount = 1;
        shape.storageMode = MTLStorageModeShared;
        shape.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:shape];
        shape.textureType = MTLTextureType2DMultisample;
        shape.sampleCount = 4;
        shape.storageMode = MTLStorageModeMemoryless;
        auto temp = [device newTextureWithDescriptor:shape];
        check(target && temp, @"Transient churn textures");
        [targets addObject:target];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = temp;
        color.resolveTexture = target;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionMultisampleResolve;
        color.clearColor = MTLClearColorMake((i + 1) / 255., (2 * i + 7) / 255., (255 - i) / 255., 1);
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    finish(cmd);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned size = 64u << (i % 5);
        std::vector<uint32_t> pixels(size * size);
        [targets[i] getBytes:pixels.data() bytesPerRow:size * 4 fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0];
        const uint32_t color = 0xff000000u | ((i + 1) << 16) | ((2 * i + 7) << 8) | (255 - i);
        check(std::all_of(pixels.begin(), pixels.end(), [color](uint32_t x) { return x == color; }), @"Transient churn pixels");
    }
    puts("PASS 9 transient targets released before the commit");
}

// The rasterizer can choose a different first corner for every primitive.
// Check all six vertex orders against the pixel centre in screen space.
void checkWeights(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline) {
    constexpr int size = 64;
    const std::array<float, 2> positions[] = {{{-1, 1}}, {{3, 1}}, {{-1, -3}}};
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                 width:size height:size mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:desc];
    check(target != nil, @"Barycentric target");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    std::array<int, 3> order{0, 1, 2};
    do {
        std::array<float, 2> points[] = {positions[order[0]], positions[order[1]], positions[order[2]]};
        auto cmd = [queue commandBuffer];
        auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBytes:points length:sizeof(points) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cmd);
        std::vector<uint8_t> pixels(4 * size * size);
        [target getBytes:pixels.data() bytesPerRow:4 * size fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0];
        for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
            const float b = (x + .5f) / (2 * size), c = (y + .5f) / (2 * size);
            const float expected[] = {1 - b - c, b, c};
            const auto *pixel = pixels.data() + 4 * (y * size + x);
            for (int i = 0; i < 3; i++)
                check(std::abs(pixel[2 - i] - 255 * expected[order[i]]) <= 1, @"Barycentric weight");
        }
    } while (std::next_permutation(order.begin(), order.end()));
    puts("PASS barycentric coordinates: 6 vertex orders x 4096 pixels");
}

void draw(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline, unsigned w, unsigned h) {
    auto shape = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    shape.usage = MTLTextureUsageRenderTarget;
    shape.storageMode = MTLStorageModeShared;
    auto target = [device newTextureWithDescriptor:shape];
    check(target != nil, @"BGRA target");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    std::vector<uint32_t> pixels(w * h);
    auto name = [NSString stringWithFormat:@"bgra-%ux%u", w, h];
    measure(name.UTF8String, queue, [&](id<MTLCommandBuffer> cmd, uint32_t phase) {
        auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setFragmentBytes:&phase length:sizeof phase atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }, [&](uint32_t phase) {
        [target getBytes:pixels.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x < w; x++) {
            const uint32_t expected = 0xff000000 | ((x & 32) ? 0xff0000 : 0) |
                ((y & 16) ? 0xff00 : 0) | (((x ^ y ^ phase) & 1) ? 255 : 0);
            if (pixels[y * w + x] != expected) {
                fprintf(stderr, "(%u,%u): %#x expected %#x\n", x, y, pixels[y * w + x], expected);
                check(false, @"Render readback");
            }
        }
    });
}
} // namespace

#include "surface_probe.h"

int main() {
    setbuf(stdout, nullptr);
    alarm(35);
    @autoreleasepool {
        auto device = openDriver();
        auto queue = [device newCommandQueue];
        check(queue != nil, @"Queue");
        auto buffer = [device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        check(buffer.contents, @"Buffer");
        auto cmd = [queue commandBuffer];
        auto blit = [cmd blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0x5a];
        [blit endEncoding];
        finish(cmd);
        const auto *data = static_cast<const uint8_t *>(buffer.contents);
        check(std::all_of(data, data + buffer.length, [](uint8_t x) { return x == 0x5a; }), @"Blit readback");
        puts("PASS fill 65536");
        checkQueues(device, queue);
        checkRelease(device, queue);
        checkTransient(device, queue);
        checkTransientChurn(device, queue);
        // OPD2413 conformance/cases/Memory.mm, memory.purgeable. A failed
        // restoration aborts the next command buffer (WindowServer error 8).
        const auto old = [buffer setPurgeableState:MTLPurgeableStateVolatile];
        const auto current = [buffer setPurgeableState:MTLPurgeableStateKeepCurrent];
        const auto restored = [buffer setPurgeableState:MTLPurgeableStateNonVolatile];
        auto refill = [queue commandBuffer];
        auto writer = [refill blitCommandEncoder];
        [writer fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0x76];
        [writer endEncoding];
        finish(refill);
        check(old == MTLPurgeableStateNonVolatile && current == MTLPurgeableStateVolatile &&
              restored == MTLPurgeableStateVolatile, @"Purgeable state transitions");
        check(std::all_of(data, data + buffer.length, [](uint8_t x) { return x == 0x76; }), @"Restored buffer");
        check([buffer setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateNonVolatile &&
              [buffer setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty &&
              [buffer setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateNonVolatile,
              @"Explicitly emptied buffer must be usable again");
        puts("PASS purgeable resource reuse");
        checkSurface(device, queue, 257, 131);
        checkSurface(device, queue, 1680, 2520);
        check(device.supportsShaderBarycentricCoordinates, @"Barycentric capability");
#ifdef TM_SYSTEM
        NSError *error = nil;
        auto library = [&](int n) {
            auto text = [NSString stringWithFormat:@"#define TM_STAGE %d\n%s", n, source];
            auto lib = [device newLibraryWithSource:text options:nil error:&error];
            check(lib != nil, @"System MSL library", error);
            return lib;
        };
        auto kernel = [device newComputePipelineStateWithFunction:[library(0) newFunctionWithName:@"affine"] error:&error];
        check(kernel != nil, @"MTLCompilerService compute", error);
        compute(device, queue, kernel);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library(1) newFunctionWithName:@"triangle"];
        desc.fragmentFunction = [library(2) newFunctionWithName:@"pattern"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        check(pipeline != nil, @"MTLCompilerService render", error);
        desc.fragmentFunction = [library(5) newFunctionWithName:@"sampleRows"];
        auto sample = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        check(sample != nil, @"MTLCompilerService sample", error);
        desc.vertexFunction = [library(3) newFunctionWithName:@"corners"];
        desc.fragmentFunction = [library(4) newFunctionWithName:@"weights"];
        auto bary = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        check(bary != nil, @"MTLCompilerService barycentric", error);
#else
        auto stage = [&](int n, NSString *name) {
            return Stage(device, [NSString stringWithFormat:@"#define TM_STAGE %d\n%s", n, source], name);
        };
        auto compiler = (id<TurnipPipelines>)device;
        auto kernel = computePipeline(compiler, stage(0, @"affine"));
        compute(device, queue, kernel);
        auto triangle = stage(1, @"triangle");
        auto pipeline = renderPipeline(compiler, triangle, stage(2, @"pattern"));
        auto sample = renderPipeline(compiler, triangle, stage(5, @"sampleRows"));
        auto bary = renderPipeline(compiler, stage(3, @"corners"), stage(4, @"weights"));
#endif
        checkWeights(device, queue, bary);
        checkSharedQueues(device, queue, pipeline, sample);
        draw(device, queue, pipeline, 256, 256);
        draw(device, queue, pipeline, 1680, 2520);
    }
    puts("PASS TurnipMetal OPD2515");
    return 0;
}
