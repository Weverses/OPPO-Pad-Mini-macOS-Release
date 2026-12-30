#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out=${1:?usage: build-ready.sh OUT}
mkdir -p "$out"
xcrun --sdk macosx clang++ -std=c++17 -O2 -arch arm64 -Wall -Wextra -Werror \
    -iquote "$src/../../../../board/opd2515/package" "$src/StartupReady.cpp" -o "$out/opd-ane-ready"
codesign --force --sign - "$out/opd-ane-ready"
codesign --verify --strict "$out/opd-ane-ready"
