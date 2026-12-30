#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# A clean exit tells launchd not to retry on an unrelated image.
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
cd /usr/local/libexec/opd-ane
args=" $(sysctl -n kern.bootargs) "
[[ $args == *" opd-npu=1 "* && $args == *" opd-ane=1 "* ]] || exit 0
info=" $(sysctl -n kern.opd2515.build_info) "
[[ $info == *" model=OPD2515 "* && $info == *" boot=esp "* &&
   $info == *" build_id=$(cat build-id) "* && $(sw_vers -buildVersion) == 26C5035r ]] || exit 0

# Without Boot Guard the kernel reports slot=unknown. The paired build
# and both boot flags distinguish this Stable from the untouched Next.
[[ $info != *" slot=next "* ]] || exit 0
for job in com.apple.aned com.apple.aneuserd org.opd2515.npud; do
    launchctl print "system/$job" >/dev/null
done
/bin/bash ./await-npu.sh >/dev/null

# The compiler can be quiet between two bursts. Do not bind clients in
# the middle of that queue or while npud is likely to pause for heat.
quiet=0
while (( quiet < 3 )); do
    cpu=$(ps -A -o %cpu,comm | awk '/\/(ANECompilerService|mediaanalysisd|photoanalysisd)$/ {n+=$1} END {print int(n)}')
    if ((cpu < 15)) && ./opd-ane-ready; then
        quiet=$((quiet+1))
    else
        quiet=0
    fi
    if ((quiet < 3)); then sleep 8; fi
done
# Recheck after waiting; the display may have slept meanwhile.
./opd-ane-count >/dev/null
exec ./opd-aned --provider
