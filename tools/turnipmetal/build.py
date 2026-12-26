#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the OPD2515 TurnipMetal plugin and probes with the macOS 27 SDK."""
from functools import cache
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WORK = ROOT / "work"
PIN = "03aee4990260644e69be3176de9745f4fc33c84d"
UP = WORK / ("opd2pro-" + PIN[:12])
OUT = ROOT / "out/turnipmetal"
CACHE = OUT / ("build-" + PIN[:12])
MESA = CACHE / "mesa"
DARWIN = MESA / "src/freedreno/vulkan/darwin"
MIRROR = "https://chromium.googlesource.com/external/gitlab.freedesktop.org/mesa/mesa"
JOBS = int(os.environ.get("JOBS", "5"))
SDK = Path(subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
TARGET = ["-target", "arm64e-apple-macos27.0", "-isysroot", SDK]
CXX = ["xcrun", "clang++", *TARGET, "-std=c++20", "-O2", "-fvisibility=hidden"]
LIB = "src/freedreno/vulkan/libvulkan_freedreno.a"


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def write(path, data):
    if not path.exists() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def edit(source, dest, changes):
    text = source.read_text()
    for a, b in changes:
        if text.count(a) != 1:
            raise ValueError(f"{source}: expected exactly one {a!r}")
        text = text.replace(a, b)
    write(dest, text.encode())


def sources():
    CACHE.mkdir(parents=True, exist_ok=True)
    WORK.mkdir(exist_ok=True)
    if not UP.exists():
        run("git", "init", "-q", UP)
        run("git", "-C", UP, "remote", "add", "origin", "https://github.com/yzddmr6/onepluspad-2pro-macos.git")
    if subprocess.run(["git", "-C", UP, "rev-parse", "--verify", "-q", "HEAD"], stdout=subprocess.DEVNULL).returncode:
        run("git", "-C", UP, "fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", PIN)
        run("git", "-C", UP, "sparse-checkout", "set", "userland/metal", "drivers/common/include",
            "drivers/soc/gpu/Sm8750Gpu/core", "pins", "tools/build-support", "tests/metal")
        run("git", "-C", UP, "checkout", "-q", "--detach", PIN)
    if subprocess.check_output(["git", "-C", UP, "rev-parse", "HEAD"], text=True).strip() != PIN:
        sys.exit(f"Expected OPD2413 {PIN} at {UP}")
    run("git", "-C", UP, "diff", "--exit-code", "HEAD", "--", "userland/metal", "drivers", "pins", "tools/build-support", "tests/metal")
    rev = tomllib.loads((UP / "pins/mesa.lock.toml").read_text())["source"]["commit"]
    store = WORK / "mesa.git"
    git = ["git", f"--git-dir={store}"]
    if not store.exists():
        run("git", "init", "--bare", store)
    if subprocess.run([*git, "cat-file", "-e", rev], stderr=subprocess.DEVNULL).returncode:
        run(*git, "fetch", "--no-tags", "--depth=1", MIRROR, rev + ":refs/heads/opd2pro")
    metal = UP / "userland/metal"
    stamp = CACHE / "mesa.pin"
    if not stamp.exists():
        import tempfile
        with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
            with subprocess.Popen([*git, "archive", rev], stdout=subprocess.PIPE) as proc:
                run("tar", "-xf", "-", "-C", tmp, stdin=proc.stdout)
            if proc.returncode:
                sys.exit("Mesa extraction failed")
            for name in (metal / "mesa/series").read_text().splitlines():
                if name and not name.startswith("#"):
                    run("patch", "-f", "-s", "-F", "0", "-p1", "-d", tmp, "-i", metal / "mesa" / name)
            Path(tmp).rename(MESA)
        stamp.write_text(PIN + " " + rev)
    if stamp.read_text() != PIN + " " + rev or not MESA.is_dir():
        sys.exit("Stale Mesa tree: use a fresh output directory")
    edit(metal / "shader_abi.h", DARWIN / "shader_abi.h",
         [("0x44050001", "0x44030a20"), ("SM8750's Adreno 830", "OPD2515 Adreno 829")])


def platform_sources():
    metal = UP / "userland/metal"
    for src in (metal / "backend").iterdir():
        dst = DARWIN / "backend" / src.name
        if src.name == "kernel.cc":
            write(dst, (HERE / "kernel.cc").read_bytes())
        elif src.name == "tu_knl_darwin.cc":
            edit(src, dst, [('#include "tu_knl_darwin.h"', '#include "tu_knl_darwin.h"\n#include "opd_abi.h"'),
                            ("jobRoom = (GpuMaxInput - sizeof(GpuSubmit)) / sizeof(GpuIb)",
                             "jobRoom = opd::Submission::capacity"),
                            ("const Streams &streams = *static_cast<Streams *>(submit);",
                             "Streams &streams = *static_cast<Streams *>(submit);"),
                            ("    if (around) {", """    // Reject unsupported events and impossible splits before submitting even a names-only job.
    if (!waits.empty() || !signals.empty())
        return vk_error(tu->device, VK_ERROR_FEATURE_NOT_PRESENT);
    const size_t room = around ? jobRoom : jobRoom - surfaces.size();
    for (size_t at = 0; at < streams.size();) {
        const size_t end = end_of_job(streams, at, room);
        if (end == at)
            return vk_errorf(tu->device, VK_ERROR_UNKNOWN, "command buffer exceeds %zu IB slots", room);
        if (around) streams[at].flags |= opd::SeparateNames;
        at = end;
    }
    if (around) {""")])
        elif src.name == "adreno.h":
            edit(src, dst, [('#include "coded_rows.h"', '#include "coded_rows.h"\n#include "opd_abi.h"'),
                            ("importSurface(Device *, uint32_t surfaceID,", "importSurface(Device *, const opd::SurfacePages &pages,")])
        elif src.name == "memory.cc":
            edit(src, dst, [("importSurface(Device *d, uint32_t surfaceID, Allocation *out) { return import(d, GpuBoSurface, surfaceID, 0, nullptr, out); }",
                             """importSurface(Device *d, const opd::SurfacePages &pages, Allocation *out) {
    return import(d, GpuBoSurface, uintptr_t(&pages), pages.bytes, nullptr, out);
}""")])
        elif src.name == "jobs.cc":
            # Empty queues also submit a stop marker. Collect closed queues
            # even in workloads which never reuse a suballocation or descriptor.
            edit(src, dst, [("Queue *Jobs::open(tu_device *device) {", "Queue *Jobs::open(tu_device *device) {\n    done(0);"),
                            ("void Jobs::close(Queue *queue) {", "void Jobs::close(Queue *queue) {\n    done(0);")])
        elif src.name == "queue.cc":
            # Even after split preflight the kernel can refuse a later job.
            # Metal treats a zero result as never submitted, so finish the prefix first.
            edit(src, dst, [("    return accepted ? queue->value : 0;",
                             """    if (!accepted && queue->value) wait(d, queue, queue->value, UINT64_MAX);
    return accepted ? queue->value : 0;""")])
        else:
            write(dst, src.read_bytes())
    write(DARWIN / "backend/gpu_abi.h", (UP / "drivers/soc/gpu/Sm8750Gpu/gpu_abi.h").read_bytes())
    for header in ("opd_abi.h", "timeline.h"):
        write(DARWIN / "backend" / header, (HERE / header).read_bytes())
    for src in (metal / "compiler").glob("*"):
        dst = DARWIN / "compiler" / src.name
        if src.name == "translator.cpp":
            edit(src, dst, [("return {};\n}\n\nValue Translator::constant",
                             "return nir_const_value_for_raw_uint(0, 64);\n}\n\nValue Translator::constant")])
        else:
            write(dst, src.read_bytes())


@cache
def setup():
    sys.path.insert(0, str(UP / "tools/build-support"))
    import metal_backend as backend
    backend.LLVM = Path("/opt/homebrew/opt/llvm/bin")
    backend.OPTIONS = [*backend.OPTIONS, "spirv-tools=disabled"]
    cross = OUT / "arm64e.ini"
    bins = "".join(f"{name} = ['xcrun','{cc}','-target','arm64e-apple-macos27.0','-isysroot','{SDK}']\n"
                   for name, cc in (("c", "clang"), ("cpp", "clang++"), ("objc", "clang"), ("objcpp", "clang++")))
    write(cross, ("[binaries]\n" + bins + "ar = ['xcrun','ar']\nstrip = ['xcrun','strip']\npkg-config = '/usr/bin/false'\n"
                  "[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64e'\nendian = 'little'\n"
                  "[properties]\nneeds_exe_wrapper = true\n").encode())
    return backend, cross


def mesa_compiler():
    backend, cross = setup()
    compiled = backend.Build(MESA, CACHE / "compiler",
                             ["freedreno-kmds=wsl", "buildtype=release", "b_ndebug=true"], cross, str(JOBS))
    compiled.archive(OUT / "compiler/libturnip.a", vulkan=False)
    write(OUT / "compiler/flags", compiled.flags().encode())


def mesa_driver():
    backend, cross = setup()
    config = ["freedreno-kmds=darwin", f"turnip-builtin-shaders={OUT}/builtin_shaders.h",
              "buildtype=release", "b_ndebug=true"]
    build = backend.Build(MESA, CACHE / "driver", config, cross, str(JOBS))
    build.archive(OUT / "driver/libadreno.a", vulkan=True)


def builtins():
    backend, _ = setup()
    host = backend.Build(MESA, CACHE / "host", ["freedreno-kmds=wsl", "buildtype=debugoptimized",
                         "debug=false"], jobs=str(JOBS))
    obj = host.compile(DARWIN / "backend/builtin_shaders.cc", "tu_shader.cc", OUT / "builtin.o", "-std=c++20")
    run("clang++", "-Wl,-dead_strip", obj, host.directory / LIB, "-lz", "-lcompression", "-o", OUT / "builtins")
    write(OUT / "builtin_shaders.h", subprocess.check_output([OUT / "builtins"]))


def compile_units(name, sources, options):
    from concurrent.futures import ThreadPoolExecutor
    obj = OUT / name
    obj.mkdir(exist_ok=True)

    def compile_one(source):
        output = obj / (source.name + ".o")
        run(*CXX, *options, "-c", source, "-o", output)
        return output

    with ThreadPoolExecutor(JOBS) as pool:
        return list(pool.map(compile_one, sorted(sources)))


def sign(path):
    run("codesign", "--force", "--sign", "-", "--pagesize", "4096", path)
    run("codesign", "--verify", "--strict", path)


def check_link(binary):
    run("lipo", "-verify_arch", "arm64e", binary)
    deps = subprocess.check_output(["otool", "-L", binary], text=True).splitlines()[1:]
    for dep in deps:
        if not dep.strip().startswith(("/System/Library/", "/usr/lib/", "@rpath/libAdrenoCompiler.dylib")):
            sys.exit(f"Unexpected dependency: {dep}")


def plugin():
    llvm = WORK / "llvm21"
    flags = (OUT / "compiler/flags").read_text().splitlines()
    flags.extend(["-Wall", "-Werror", "-isystem", llvm / "llvm/include", "-isystem", llvm / "target/include"])
    objects = compile_units("air", (DARWIN / "compiler").glob("*.cpp"), flags)
    names = ["BitReader", "Core", "Remarks", "BitstreamReader", "BinaryFormat", "TargetParser", "Support", "Demangle"]
    libs = [llvm / "target/lib" / f"libLLVM{lib}.a" for lib in names]
    result = OUT / "libAdrenoCompiler.dylib"
    run(*CXX, "-dynamiclib", "-Wl,-dead_strip", "-Wl,-exported_symbol,_MTLCompiler*",
        "-Wl,-install_name,@rpath/libAdrenoCompiler.dylib", *objects,
        OUT / "compiler/libturnip.a", *libs, "-lz", "-lcompression", "-o", result)
    check_link(result)
    sign(result)


def executable(name, *args):
    import struct
    target = OUT / name
    run(*CXX, *args, "-framework", "IOKit", "-framework", "CoreFoundation", "-o", target)
    # Match the arm64e pointer authentication ABI of the tablet's system processes.
    with target.open("r+b") as f:
        magic, cpu, subtype = struct.unpack("<III", f.read(12))
        if magic != 0xfeedfacf or cpu != 0x0100000c or subtype & 0xffffff != 2:
            sys.exit("Expected a thin arm64e Mach-O")
        f.seek(8)
        f.write(struct.pack("<I", subtype & 0xf0ffffff))
    sign(target)
    check_link(target)


def dispatch_probe():
    sys.path.insert(0, str(UP / "tests/metal/compiler"))
    import air
    os.environ["LLVM_AS"] = "/opt/homebrew/opt/llvm/bin/llvm-as"
    program = air.kernel("%m = mul i32 %x0, 3\n%r0 = add i32 %m, 7", ["i32"], ["i32"])
    # The generic test builder marks every argument read/write. This probe
    # deliberately checks that the input remains read-only in the reflection.
    program = program.replace('!"air.read_write"', '!"air.read"', 1)
    write(OUT / "affine.bc", air.assemble(program))
    executable("tm-dispatch", "-I", DARWIN, "-I", MESA / "include", HERE / "dispatch.cpp",
               OUT / "driver/libadreno.a", OUT / "libAdrenoCompiler.dylib",
               "-Wl,-rpath,@executable_path", "-Wl,-dead_strip", "-lz", "-lcompression")


def frontend():
    import hashlib
    src = UP / "userland/metal/driver"
    dest = DARWIN / "driver"
    changes = {
        "BlitEncoder.mm": [("sourcePlane:(NSInteger)sourcePlane", "sourcePlane:(MTLTensorPlaneType)sourcePlane"),
                           ("destinationPlane:(NSInteger)plane)", "destinationPlane:(MTLTensorPlaneType)plane)")],
        "Capabilities.mm": [('productName { return @"830"; }', 'productName { return @"829"; }'),
                            ("gpuCoreCount { return 3; }", "gpuCoreCount { return 2; }"),
                            ("supportsMemorylessRenderTargets { return YES; }", """supportsMemorylessRenderTargets {
    static const bool enabled = [] {
        const char *value = getenv("TM_MEMORYLESS");
        if (value && !strcmp(value, "0")) return false;
        if (value && !strcmp(value, "1")) return true;
        return strcmp(getprogname(), "WindowServer") != 0;
    }();
    return enabled;
}""")],
        # Don't persist Core Animation settings in every application that opens Metal.
        "Plugin.mm": [('CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);\n'
                       '    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);',
                       '[NSUserDefaults.standardUserDefaults registerDefaults:@{@"CAEnableFramebufferCompression": @NO, '
                       '@"CAEnableIOSurfaceCompression": @NO}];')],
        "Memory.mm": [("#include <mach/mach.h>", '#include <mach/mach.h>\n#include "surface.h"\n#include "surface_import.inc"'),
                      # ABI v2 cannot create an unbacked address. Keep Metal's
                      # transient lifetime, but back it privately on first use.
                      ("case MTLStorageModeMemoryless: return adreno::Storage::Memoryless;",
                       "case MTLStorageModeMemoryless: return adreno::Storage::Private;"),
                      ("adreno::importSurface(device->_gpu, IOSurfaceGetID(surface), &memory->_allocation)",
                       "importMappedSurface(device->_gpu, surface, &memory->_allocation)")],
        # Upstream's memoryless memory has no pages, so no command refers to it and a pass need not keep it. Ours has pages, and
        # Turnip writes them whenever a pass bypasses tile memory: they must outlive the command buffer, also one not yet committed.
        "RenderPass.mm": [("if (!one.texture.isMemoryless) commandBuffer->_upkeep.retain(one.texture);",
                           "if (!one.texture.isMemoryless) commandBuffer->_upkeep.retain(one.texture);\n"
                           "            else commandBuffer->_upkeep.retain((id)one.texture->_memory);")],
        "Texture.mm": [("../../../drivers/common/include/SurfacePixels.h", "SurfacePixels.h"),
                       ("(buffer ? buffer->_memoryOffset : 0) + _bufferOffset",
                        "(buffer ? buffer->_memoryOffset : _memory->_allocation.offset) + _bufferOffset")],
    }
    # NativeLegacyDisplay consumes plain rows even for the compositor's '&BGA'
    # surfaces. OPD2413's UBWC5 layout is not a valid scanout format here.
    layout = (UP / "drivers/common/include/SurfacePixels.h").read_text()
    first = layout.index("    if (plane.compressionType &&")
    last = layout.index("    const bool rows =", first)
    write(dest / "SurfacePixels.h", (layout[:first] + layout[last:]).encode())
    for name in ("surface.h", "surface_import.inc"):
        write(dest / name, (HERE / name).read_bytes())
    for source in src.iterdir():
        edit(source, dest / source.name, changes.get(source.name, []))
    objects = compile_units("objc", dest.glob("*.mm"),
                            ["-fobjc-arc", "-fno-exceptions", "-Wall", "-Werror", "-Wno-deprecated-declarations",
                             "-I", MESA / "include", "-I", UP / "drivers/common/include"])
    bundle = OUT / "TurnipMetal.bundle"
    binary = bundle / "Contents/MacOS/TurnipMetal"
    resources = bundle / "Contents/Resources"
    binary.parent.mkdir(parents=True, exist_ok=True)
    resources.mkdir(parents=True, exist_ok=True)
    run(*CXX, "-bundle", "-Wl,-dead_strip", "-Wl,-exported_symbol,_OBJC_CLASS_$_TurnipMetalDevice",
        *objects, OUT / "driver/libadreno.a", "-F", SDK / "System/Library/PrivateFrameworks",
        "-framework", "IOGPU", "-framework", "IOKit", "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "Metal", "-framework", "IOSurface", "-lz", "-lcompression", "-o", binary)
    check_link(binary)
    shutil.copy2(src / "Info.plist", bundle / "Contents/Info.plist")
    plugin = resources / "libAdrenoCompiler.dylib"
    shutil.copy2(OUT / plugin.name, plugin)
    # Required by MTLCompiler: the identity includes the target-specific ABI.
    write(resources / "compiler.identity", hashlib.sha256(plugin.read_bytes() + (DARWIN / "shader_abi.h").read_bytes()).digest())
    sign(bundle)


def baseline():
    executable("tm-system", "-fobjc-arc", "-Wall", "-Werror", "-DTM_SYSTEM", HERE / "baseline.mm",
               "-framework", "Metal", "-framework", "Foundation", "-framework", "IOSurface")
    executable("tm-baseline", "-fobjc-arc", "-Wall", "-Werror", HERE / "baseline.mm",
               "-I", DARWIN, "-I", MESA / "include", OUT / "libAdrenoCompiler.dylib",
               "-Wl,-rpath,@executable_path/TurnipMetal.bundle/Contents/Resources",
               "-framework", "Metal", "-framework", "Foundation", "-framework", "IOSurface")


if __name__ == "__main__":
    os.environ["PATH"] = "/opt/homebrew/opt/bison/bin:" + os.environ["PATH"]
    os.environ.update(CC="clang", CXX="clang++")
    sources()
    platform_sources()
    run("bash", HERE / "llvm.sh", UP / "pins/metal-compiler.lock.toml")
    builtins()
    mesa_compiler()
    plugin()
    mesa_driver()
    dispatch_probe()
    frontend()
    baseline()
    print(f"TurnipMetal OPD2515: {OUT / 'TurnipMetal.bundle'}, tm-baseline and tm-system")
