#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# macOS host tools and arm64e bitcode reader, built from the TurnipMetal pin.
set -euo pipefail
cd "$(dirname "$0")/../.."
root="$PWD/work/llvm21"
mkdir -p "$root"
python3 - "$root" "${1:-work/opd2pro/pins/metal-compiler.lock.toml}" <<'PY'
import hashlib, subprocess, sys, tomllib
from pathlib import Path
work = Path(sys.argv[1])
pin = tomllib.loads(Path(sys.argv[2]).read_text())["llvm"]
for name, expected in pin["sha256"].items():
    archive = work / (name + ".tar.xz")
    if not archive.exists():
        subprocess.run(["curl", "-fLSs", "--retry", "2", pin["url"].format(name=name), "-o", archive], check=True)
    with archive.open('rb') as src:
        if hashlib.file_digest(src, 'sha256').hexdigest() != expected:
            sys.exit(f"{archive}: does not match {pin['version']} source pin")
    dest = work / name
    if not dest.exists():
        tmp = work / (name + ".unpack")
        tmp.mkdir(exist_ok=True)
        subprocess.run(["tar", "-xf", archive, "--strip-components=1", "-C", tmp], check=True)
        tmp.rename(dest)
PY
sdk=$(xcrun --sdk macosx --show-sdk-path)
opts=(-G Ninja -S "$root/llvm" -DCMAKE_OSX_SYSROOT="$sdk" -DCMAKE_BUILD_TYPE=MinSizeRel
  -DCMAKE_C_COMPILER="$(xcrun -f clang)" -DCMAKE_CXX_COMPILER="$(xcrun -f clang++)"
  -DLLVM_TARGETS_TO_BUILD= -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_UTILS=OFF
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF
  -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF
  -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_CRASH_OVERRIDES=OFF -DLLVM_ENABLE_BACKTRACES=OFF)
cmake "${opts[@]}" -B "$root/native"
ninja -j "${JOBS:-6}" -C "$root/native" llvm-min-tblgen llvm-tblgen
cmake "${opts[@]}" -B "$root/target" -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 \
  -DCMAKE_OSX_ARCHITECTURES=arm64e -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DLLVM_HOST_TRIPLE=arm64e-apple-darwin26 \
  -DLLVM_NATIVE_TOOL_DIR="$root/native/bin" -DLLVM_TABLEGEN="$root/native/bin/llvm-tblgen" \
  -DLLVM_MIN_TABLEGEN="$root/native/bin/llvm-min-tblgen"
ninja -j "${JOBS:-6}" -C "$root/target" LLVM{BitReader,Core,Remarks,BitstreamReader,BinaryFormat,TargetParser,Support,Demangle}
