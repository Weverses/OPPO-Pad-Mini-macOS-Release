// SPDX-License-Identifier: BSD-2-Clause-Patent
// A padded, odd-sized BGRA surface: verify every row both ways without
// reading a shadow copy through the same Metal object that wrote it.
#pragma once
#import <IOSurface/IOSurface.h>

namespace {
id<MTLTexture> makeSurface(id<MTLDevice> device, unsigned w, unsigned h, size_t row) {
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @(uint32_t('BGRA'))});
    check(surface != nullptr, @"Create IOSurface");
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto tex = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    check(tex != nil && tex.iosurface == surface, @"Import IOSurface");
    CFRelease(surface);
    return tex;
}

void checkSurface(id<MTLDevice> device, id<MTLCommandQueue> queue, unsigned w, unsigned h) {
    const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, w * 4);
    auto tex = makeSurface(device, w, h, row);
    IOSurfaceRef surface = tex.iosurface;
    auto dest = [device newBufferWithLength:row * h options:MTLResourceStorageModeShared];
    check(dest.contents, @"Surface readback allocation");
    for (unsigned n = 0; n < 3; ++n) @autoreleasepool {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(n == 0, n == 1, n == 2, 1);
        auto cmd = [queue commandBuffer];
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
        [cmd commit];
        [cmd waitUntilScheduled];
        check(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == 0, @"CPU read lock");
        auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
        const uint32_t color = 0xff000000u | (0xff0000u >> (8 * n));
        for (unsigned y = 0; y < h; ++y) {
            auto *p = reinterpret_cast<uint32_t *>(base + y * row);
            for (unsigned x = 0; x < w; ++x)
                if (p[x] != color) {
                    fprintf(stderr, "surface[%u,%u] = %#x, expected %#x\n", x, y, p[x], color);
                    check(false, @"GPU -> CPU surface");
                }
        }
        check(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr), @"CPU read unlock");
        [cmd waitUntilCompleted];
        check(cmd.status == MTLCommandBufferStatusCompleted, @"Surface clear", cmd.error);
        check(!IOSurfaceLock(surface, 0, nullptr), @"CPU write lock");
        for (unsigned y = 0; y < h; ++y) {
            auto *p = reinterpret_cast<uint32_t *>(base + y * row);
            for (unsigned x = 0; x < w; ++x) p[x] = (x + 1) ^ (y << 16) ^ (n << 28);
        }
        check(!IOSurfaceUnlock(surface, 0, nullptr), @"CPU write unlock");
        auto copy = [queue commandBuffer];
        auto blit = [copy blitCommandEncoder];
        [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(w,h,1) toBuffer:dest destinationOffset:0
          destinationBytesPerRow:row destinationBytesPerImage:row*h];
        [blit endEncoding];
        finish(copy);
        for (unsigned y = 0; y < h; ++y) {
            auto *p = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(dest.contents) + y * row);
            for (unsigned x = 0; x < w; ++x)
                if (p[x] != ((x + 1) ^ (y << 16) ^ (n << 28))) check(false, @"CPU -> GPU surface");
        }
    }
    printf("PASS IOSurface %ux%u stride=%zu, GPU -> CPU and CPU -> GPU x3\n", w, h, row);
}

void checkSharedQueues(id<MTLDevice> device, id<MTLCommandQueue> writer, id<MTLRenderPipelineState> pattern,
                       id<MTLRenderPipelineState> sample) {
    constexpr unsigned size = 512;
    const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size * 4);
    id<MTLTexture> images[3];
    for (auto &image : images) image = makeSurface(device, size, size, row);
    auto reader = [device newCommandQueue];
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                 width:size height:size mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto output = [device newTextureWithDescriptor:desc];
    check(reader && output, @"Shared queue setup");
    auto render = [](id<MTLCommandBuffer> cmd, id<MTLTexture> target) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        return [cmd renderCommandEncoderWithDescriptor:pass];
    };
    auto paint = [&](id<MTLTexture> image, unsigned phase) {
        auto cmd = [writer commandBuffer];
        auto enc = render(cmd, image);
        [enc setRenderPipelineState:pattern];
        [enc setFragmentBytes:&phase length:sizeof phase atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cmd commit];
        return cmd;
    };
    auto verify = [](const void *data, size_t stride, unsigned phase) {
        for (unsigned y = 0; y < size; ++y) {
            auto line = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(data) + stride * y);
            for (unsigned x = 0; x < size; ++x) {
                const uint32_t expected = 0xff000000u | ((x & 32) ? 0xff0000 : 0) |
                    ((y & 16) ? 0xff00 : 0) | (((x ^ y ^ phase) & 1) ? 255 : 0);
                if (line[x] != expected) {
                    fprintf(stderr, "shared frame %u (%u,%u): %#x != %#x\n", phase, x, y, line[x], expected);
                    check(false, @"Shared frame pixels");
                }
            }
        }
    };
    std::vector<uint32_t> pixels(size * size);
    for (unsigned n = 0; n < 6; ++n) @autoreleasepool {
        auto image = images[n % 3];
        auto producer = paint(image, n);
        auto cmd = [reader commandBuffer]; // no CPU wait between producer and consumer
        auto enc = render(cmd, output);
        [enc setRenderPipelineState:sample];
        [enc setFragmentTexture:image atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cmd);
        [producer waitUntilCompleted];
        check(producer.status == MTLCommandBufferStatusCompleted, @"Cross-queue render", producer.error);
        [output getBytes:pixels.data() bytesPerRow:size * 4 fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0];
        verify(pixels.data(), size * 4, n);
    }
    puts("PASS cross-queue IOSurface render -> shader sample");
    unsigned early = 0;
    for (unsigned n = 6; n < 24; ++n) @autoreleasepool {
        auto image = images[n % 3];
        IOSurfaceRef surface = image.iosurface;
        auto cmd = paint(image, n);
        [cmd waitUntilScheduled];
        const auto before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        check(!IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr), @"Rotating read lock");
        verify(IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface), n);
        check(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr), @"Rotating read unlock");
        [cmd waitUntilCompleted];
        check(cmd.status == MTLCommandBufferStatusCompleted, @"Rotation completion", cmd.error);
        if (cmd.GPUEndTime > cmd.GPUStartTime && cmd.GPUEndTime * 1e9 > before + 100000) ++early;
    }
    printf("PASS 3 rotating IOSurfaces x6, lock attempted >100 us before GPU end: %u/18\n", early);
}
} // namespace
