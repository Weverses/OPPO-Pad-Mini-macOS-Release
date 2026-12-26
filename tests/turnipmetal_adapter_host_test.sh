#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run after build.py: use its actual pinned headers and host Mesa VMA allocator.
set -euo pipefail
cd "$(dirname "$0")/.."
cache=out/turnipmetal/build-$(sed -n 's/^PIN = "\(.\{12\}\).*/\1/p' tools/turnipmetal/build.py)
driver="$cache/mesa/src/freedreno/vulkan/darwin"
if [ ! -f "$driver/backend/tu_knl_darwin.cc" ] || [ ! -f "$cache/host/src/util/libmesa_util.a.p/vma.c.o" ]; then
    echo "no driver in $cache; run tools/turnipmetal/build.py" >&2
    exit 77
fi
tmp=$(mktemp -d)
trap 'rm -f "$tmp/adapter" "$tmp/split.inc"; rmdir "$tmp"' EXIT
# Use the actual transformed Turnip split/submit routines, without compiling Mesa twice.
sed -n '/^static size_t end_of_job(/,/^}/p; /^static_assert(sizeof(GpuIb)/,/^\/\/ ---- device/p' \
    "$driver/backend/tu_knl_darwin.cc" > "$tmp/split.inc"
clang++ -std=c++20 -Wall -Wextra -Werror -O1 -fno-omit-frame-pointer -fsanitize="${1:?address,undefined or thread}" \
    -I"$tmp" -I"$driver/backend" -I"$driver/driver" -isystem "$cache/mesa/src" -isystem "$cache/mesa/include" \
    tests/turnipmetal_adapter_host_test.cpp "$cache/host/src/util/libmesa_util.a.p/vma.c.o" -o "$tmp/adapter"
unset TM_SYNC TM_SCOPED
"$tmp/adapter" scoped
TM_SCOPED=0 "$tmp/adapter" plain
"$tmp/adapter" absent
TM_SYNC=1 "$tmp/adapter" sync
"$tmp/adapter" slow
