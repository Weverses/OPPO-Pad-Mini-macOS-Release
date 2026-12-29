#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -f "$out/opd-ane-check"; rmdir "$out"' EXIT
OPD_NPU_SIMULATOR=1 bash build-model-check.sh "$out"
bash with-sim.sh "$out/opd-ane-check"
# After the detector succeeds, defer RUN three times on the first CJ
# width. Both widths must still satisfy the original CPU comparison.
OPD_NPU_FAULT=retry3 bash with-sim.sh "$out/opd-ane-check"
