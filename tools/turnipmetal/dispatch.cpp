// SPDX-License-Identifier: BSD-2-Clause-Patent
// One offline AIR function, the real TurnipMetal compiler plug-in and the
// OPD2515 kernel. No use of MTLCreateSystemDefaultDevice or the system GPU plug-in.
#include "backend/adreno.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>
#include <sys/sysctl.h>

extern "C" void *MTLCompilerCreate(const void *, size_t);
extern "C" void MTLCompilerDelete(void *);
extern "C" int MTLCompilerBuildRequestWithSerializedBitcode(void *, const void *, size_t, uint32_t, const void *, size_t,
    const void **, size_t *, const void **, size_t *, const void **, size_t *, const char **);

static void check(bool ok, const char *step) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", step);
        std::exit(1);
    }
}

int main() {
    setbuf(stdout, nullptr);
    std::ifstream input("affine.bc", std::ios::binary);
    std::vector<uint8_t> air{std::istreambuf_iterator<char>(input), {}};
    check(!air.empty(), "affine.bc");
    shader::CompileKey key{.stage = shader::Stage::Compute, .samples = 1, .amplification = 1};
    auto *compiler = MTLCompilerCreate(&shader::chipID, sizeof(shader::chipID));
    const void *binary = nullptr, *stats = nullptr, *time = nullptr;
    const char *why = nullptr;
    size_t bytes = 0, statsBytes = 0, timeBytes = 0;
    int rc = MTLCompilerBuildRequestWithSerializedBitcode(compiler, &key, sizeof key, 0, air.data(), air.size(),
        &binary, &bytes, &stats, &statsBytes, &time, &timeBytes, &why);
    check(!rc && bytes > sizeof(shader::CompiledStage), why ? why : "compiler output");
    shader::CompiledStage stage;
    memcpy(&stage, binary, sizeof stage);
    check(stage.key.stage == key.stage && stage.codeBytes[0] == bytes - sizeof stage &&
          stage.arguments.buffers == 3 && stage.arguments.writtenBuffers == 2 && stage.arguments.bytes() == 16,
          "affine argument layout");
    printf("AIR -> IR3: %u bytes, SIMD %u\n", stage.codeBytes[0], stage.threadExecutionWidth);
    char build[2048] = {};
    size_t capacity = sizeof build;
    if (sysctlbyname("kern.opd2515.build_info", build, &capacity, nullptr, 0) ||
        !strstr(build, "model=OPD2515 ")) {
        puts("Compiler only: GPU dispatch requires OPD2515.");
        MTLCompilerDelete(compiler);
        return 2;
    }
    io_service_t port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    check(port, "no AGXAccelerator");
    auto *device = adreno::open(port);
    IOObjectRelease(port);
    check(device != nullptr, "Turnip device");
    auto *queue = adreno::makeQueue(device);
    check(queue != nullptr, "queue");
    auto *shader = adreno::loadShader(device, {static_cast<const uint8_t *>(binary) + sizeof stage, stage.codeBytes[0]});
    check(shader != nullptr, "deserialize");
    MTLCompilerDelete(compiler);
    auto link = adreno::link(shader);
    VkComputePipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &link,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main"},
        .layout = device->layout};
    VkPipeline pipeline;
    check(vkCreateComputePipelines(device->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS, "pipeline");
    adreno::freeShader(device, shader);
    constexpr unsigned count = 1024;
    adreno::Allocation src{}, dst{}, args{};
    for (auto *alloc : {&src, &dst, &args})
        check(adreno::allocate(device, alloc == &args ? 16 : count * 4, 64, adreno::Storage::Shared, alloc)
              && alloc->contents, "shared allocation");
    auto *in = static_cast<uint32_t *>(src.contents);
    auto *out = static_cast<uint32_t *>(dst.contents);
    for (unsigned i = 0; i < count; i++) {
        in[i] = i * 7919u;
        out[i] = 0xdeadbeef;
    }
    const uint64_t addresses[] = {src.address, dst.address};
    memcpy(args.contents, addresses, sizeof addresses);
    auto cmd = adreno::begin(device, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    check(cmd != VK_NULL_HANDLE, "command buffer");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdPushConstants(cmd, device->layout, VK_SHADER_STAGE_ALL, shader::recordAddressOffset(key.stage),
                       sizeof args.address, &args.address);
    adreno::dispatch(cmd, {.threadsPerThreadgroup = {64, 1, 1}, .threadgroups = {count / 64, 1, 1}});
    check(vkEndCommandBuffer(cmd) == VK_SUCCESS, "end commands");
    puts("submitting affine");
    const uint64_t value = adreno::submit(device, queue, {&cmd, 1}, {}, {}, {});
    check(value && adreno::wait(device, queue, value, UINT64_MAX) && !adreno::lost(device), "GPU completion");
    unsigned errors = 0;
    for (unsigned i = 0; i < count; i++) {
        const uint32_t expected = i * 7919u * 3 + 7;
        if (out[i] != expected && ++errors <= 4) printf("index %u: got %u, expected %u\n", i, out[i], expected);
    }
    adreno::recycle(device, cmd);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    for (auto *alloc : {&src, &dst, &args}) adreno::free(device, *alloc);
    adreno::freeQueue(device, queue);
    printf("affine: %u/%u correct\n", count - errors, count);
    check(!errors && !adreno::lost(device), "readback/cleanup");
    return 0;
}
