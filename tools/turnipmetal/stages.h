// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone experiment: a temporary bundle is not registered with the
// system compiler service. Feed each of our single-entry AIR libraries
// to the bundled compiler directly, using the driver's actual keys and PSOs.
#pragma once
#import <Metal/Metal.h>
#include "shader_abi.h"

@protocol SingleLibrary
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error;
@end

@protocol TurnipPipelines
- (void *)computeFunctionKeyWithComputePipelineDescriptor:(MTLComputePipelineDescriptor *)desc
                                                 options:(NSUInteger)options keySize:(NSUInteger *)size;
- (void *)fragmentFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                 options:(NSUInteger)options previousStateVariant:(id)prev fragmentKeySize:(NSUInteger *)size;
- (void *)vertexFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)desc
                                               options:(NSUInteger)options nextStageVariant:(id)next vertexKeySize:(NSUInteger *)size;
- (void)freeComputeFunctionKey:(void *)key keySize:(NSUInteger)size;
- (void)freeFragmentFunctionKey:(void *)key fragmentKeySize:(NSUInteger)size;
- (void)freeVertexFunctionKey:(void *)key vertexKeySize:(NSUInteger)size;
- (id)newComputeVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)stats;
- (id)newVertexVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)stats;
- (id)newFragmentVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)stats;
- (id<MTLComputePipelineState>)newComputePipelineWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                       variant:(id)variant errorMessage:(NSString **)error;
- (id<MTLRenderPipelineState>)newRenderPipelineWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                               vertexVariant:(id)vs fragmentVariant:(id)fs errorMessage:(NSString **)error;
@end

extern "C" void *MTLCompilerCreate(const void *, size_t);
extern "C" void MTLCompilerDelete(void *);
extern "C" int MTLCompilerBuildRequestWithSerializedBitcode(void *, const void *, size_t, uint32_t, const void *, size_t,
    const void **, size_t *, const void **, size_t *, const void **, size_t *, const char **);

namespace {
template<class T>
T field(NSData *data, NSUInteger offset) {
    T value;
    [data getBytes:&value range:NSMakeRange(offset, sizeof value)];
    return value;
}

struct Stage {
    id<MTLFunction> function;
    NSData *bitcode;

    Stage(id<MTLDevice> device, NSString *source, NSString *name) {
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        check(lib && lib.functionNames.count == 1 && [lib.functionNames.firstObject isEqual:name], name, error);
        function = [lib newFunctionWithName:name];
        check(function != nil, @"Function");
        NSURL *url = [NSURL fileURLWithPath:[name stringByAppendingString:@".metallib"]];
        check([lib respondsToSelector:@selector(serializeToURL:error:)], @"Library serialization unavailable");
        BOOL saved = [(id<SingleLibrary>)lib serializeToURL:url error:&error];
        check(saved, @"Serialize Metal library", error);
        NSData *data = [NSData dataWithContentsOfURL:url];
        check(data.length >= 92 && field<uint32_t>(data, 0) == 0x424c544d && field<uint32_t>(data, 88) == 1,
              @"Expected a single-entry MTLB");
        uint64_t at = field<uint64_t>(data, 72), span = field<uint64_t>(data, 80);
        check(at <= data.length && span <= data.length - at && span >= 20 &&
              field<uint32_t>(data, at) == 0x0b17c0de, @"LLVM wrapper");
        uint32_t offset = field<uint32_t>(data, at + 8), length = field<uint32_t>(data, at + 12);
        check(offset >= 20 && offset <= span && length <= span - offset && length >= 4 &&
              field<uint32_t>(data, at + offset) == 0xdec04342, @"AIR bounds");
        bitcode = [data subdataWithRange:NSMakeRange(at + offset, length)];
    }

    dispatch_data_t compile(const void *key, NSUInteger keySize) const {
        check(key && keySize == sizeof(shader::CompileKey), @"CompileKey");
        void *plugin = MTLCompilerCreate(&shader::chipID, sizeof(shader::chipID));
        const void *binary = nullptr, *stats = nullptr, *time = nullptr;
        const char *why = nullptr;
        size_t bytes = 0, statBytes = 0, timeBytes = 0;
        int rc = MTLCompilerBuildRequestWithSerializedBitcode(plugin, key, keySize, 0, bitcode.bytes, bitcode.length,
            &binary, &bytes, &stats, &statBytes, &time, &timeBytes, &why);
        check(!rc && bytes > sizeof(shader::CompiledStage), why ? @(why) : @"Compile AIR");
        printf("TurnipMetal in-process: %s AIR %lu -> %zu bytes\n", function.name.UTF8String, bitcode.length, bytes);
        auto reply = dispatch_data_create(binary, bytes, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        MTLCompilerDelete(plugin);
        return reply;
    }
};

id<MTLComputePipelineState> computePipeline(id<TurnipPipelines> dev, const Stage &stage) {
    auto desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = stage.function;
    NSUInteger size = 0;
    void *key = [dev computeFunctionKeyWithComputePipelineDescriptor:desc options:0 keySize:&size];
    id variant = [dev newComputeVariantWithCompilerOutput:stage.compile(key, size) pipelineStatisticsOutput:nil];
    [dev freeComputeFunctionKey:key keySize:size];
    check(variant != nil, @"Compute variant");
    NSString *message = nil;
    auto pipeline = [dev newComputePipelineWithDescriptor:desc variant:variant errorMessage:&message];
    check(pipeline != nil, message ?: @"Compute pipeline");
    return pipeline;
}

id<MTLRenderPipelineState> renderPipeline(id<TurnipPipelines> dev, const Stage &vertex, const Stage &fragment) {
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vertex.function;
    desc.fragmentFunction = fragment.function;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSUInteger size = 0;
    void *key = [dev fragmentFunctionKeyWithRenderPipelineDescriptor:desc options:0 previousStateVariant:nil fragmentKeySize:&size];
    id fs = [dev newFragmentVariantWithCompilerOutput:fragment.compile(key, size) pipelineStatisticsOutput:nil];
    [dev freeFragmentFunctionKey:key fragmentKeySize:size];
    check(fs != nil, @"Fragment variant");
    key = [dev vertexFunctionKeyWithRenderPipelineDescriptor:desc options:0 nextStageVariant:fs vertexKeySize:&size];
    id vs = [dev newVertexVariantWithCompilerOutput:vertex.compile(key, size) pipelineStatisticsOutput:nil];
    [dev freeVertexFunctionKey:key vertexKeySize:size];
    check(vs != nil, @"Vertex variant");
    NSString *message = nil;
    auto pipeline = [dev newRenderPipelineWithDescriptor:desc vertexVariant:vs fragmentVariant:fs errorMessage:&message];
    check(pipeline != nil, message ?: @"Render pipeline");
    return pipeline;
}
} // namespace
