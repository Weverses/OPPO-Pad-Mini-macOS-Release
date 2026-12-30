#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install after a successful RAM trial. First activation is on the next Stable boot.
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
cd "$(dirname "$0")"
source ./service-profile.sh
label=org.opd2515.ane-provider
target=/usr/local/libexec/opd-ane
job=/Library/LaunchDaemons/$label.plist
[[ $EUID == 0 && $(sw_vers -buildVersion) == 26C5035r ]]
id=$(cat build-id)
ane_build_id_valid "$id"
info=" $(sysctl -n kern.opd2515.build_info) "
[[ $info == *" model=OPD2515 "* && $info == *" build_id=$id "* && $info == *" boot=ramdisk "* ]]
for name in com.apple.aned com.apple.aneuserd org.opd2515.npud; do
    launchctl print "system/$name" >/dev/null
done
for name in "$label" org.opd2515.aned; do
    if launchctl print "system/$name" >/dev/null 2>&1; then exit 1; fi
done
check_provider_plists /System/Library/LaunchDaemons "$label.plist"
for parent in /usr/local /usr/local/libexec /Library/LaunchDaemons; do
    [[ -d $parent && ! -L $parent && $(stat -f %u "$parent") == 0 ]]
    (( (8#$(stat -f %Lp "$parent") & 0022) == 0 ))
done
[[ ! -e $target && ! -L $target && ! -e $job && ! -L $job ]]
mkdir -m 755 "$target"
trap 'rm -f "$target"/{opd-aned,opd-ane-count,opd-ane-ready,build-id,daily-provider.sh,await-npu.sh,job.plist}; rmdir "$target"' ERR
install -o root -g wheel -m 755 opd-aned opd-ane-count opd-ane-ready daily-provider.sh await-npu.sh "$target/"
install -o root -g wheel -m 644 build-id "$target/"
for app in opd-aned opd-ane-count opd-ane-ready; do codesign --verify --strict "$target/$app"; done
p=$target/job.plist
install -o root -g wheel -m 644 "$label.plist" "$p"
plutil -replace ProgramArguments -json '["/bin/bash","/usr/local/libexec/opd-ane/daily-provider.sh"]' "$p"
[[ $(plutil -extract ProgramArguments raw "$p") == 2 ]]
plutil -remove StandardErrorPath "$p"
plutil -insert KeepAlive -dictionary "$p"
plutil -insert KeepAlive.SuccessfulExit -bool false "$p"
plutil -insert ThrottleInterval -integer 30 "$p"
plutil -lint "$p"
ln "$p" "$job"
trap - ERR
echo "Installed $label for Stable $id"
