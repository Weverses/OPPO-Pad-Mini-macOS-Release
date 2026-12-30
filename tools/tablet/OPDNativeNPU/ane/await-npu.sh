#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The service can briefly report PAUSED during cold start. Never announce
# the provider until the real signed DSP module is ready. Do not force wake.
set -euo pipefail
cd "$(dirname "$0")"
boot=$(sysctl -n kern.boottime | awk '{print $4}' | tr -d ,)
[[ $boot =~ ^[0-9]+$ ]] || exit 1
delay=$((boot + 93 - $(date +%s)))
if (( delay > 0 )); then sleep "$delay"; fi
for attempt in 1 2 3; do
    if ./opd-ane-count; then exit 0; fi
    if (( attempt < 3 )); then sleep 5; fi
done
exit 1
