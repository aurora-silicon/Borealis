#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
driver_dir=$project_dir/drivers/AppleMtpHid
input_dir=$project_dir/integration/hardware/m2-pro/mtp-input
build_dir=${BUILD_DIR:-$project_dir/build/apple-mtp-hid}
stage=${STAGE_DIR:-$project_dir/build/apple-mtp-hid-stage}
stage_image=${STAGE_IMAGE:-$project_dir/build/apple-mtp-hid-stage.dmg}
sdk=${SDK_ROOT:-${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}/build/deps/windows-sdk-cpp-26100.6584/package/c}

[[ $stage == $project_dir/build/apple-mtp-hid-stage ]] || {
    print -u2 "refusing an unexpected MTP stage directory: $stage"; exit 2
}
[[ $stage_image == $project_dir/build/apple-mtp-hid-stage.dmg ]] || {
    print -u2 "refusing an unexpected MTP stage image: $stage_image"; exit 2
}
for required in "$driver_dir/build-macos.sh" "$input_dir/AppleMtpHid.cdf" \
    "$input_dir/make-apple-mtp-hid-catalog.cmd" "$sdk/bin/10.0.26100.0/arm64/makecat.exe"; do
    [[ -f $required ]] || { print -u2 "missing package input: $required"; exit 2; }
done
for command_name in hdiutil diskutil; do
    command -v "$command_name" >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done

OUT_DIR="$build_dir" "$driver_dir/build-macos.sh"
[[ -f $build_dir/AppleMtpHid.sys && -f $build_dir/AppleMtpHid.inf ]] || {
    print -u2 "driver build did not produce AppleMtpHid.sys and .inf"; exit 3
}
rm -rf "$stage" "$stage_image"
mkdir -p "$stage/package" "$stage/makecat" "$stage/results"
cp -f "$build_dir/AppleMtpHid.sys" "$build_dir/AppleMtpHid.inf" "$input_dir/AppleMtpHid.cdf" \
    "$stage/package/"
cp -f "$input_dir/make-apple-mtp-hid-catalog.cmd" "$stage/"
cp -f "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$stage/makecat/"
print 'Aurora Silicon AppleMtpHid WinPE catalog stage v1' > "$stage/NTASI-APPLE-MTP-HID-STAGE.TAG"
hdiutil create -size 64m -fs MS-DOS -volname NTASI_MTP_HID -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
mount=$(print -r -- "$attach_output" | awk -F '\t' 'NF >= 3 && $NF ~ /^\/Volumes\// { result = $NF } END { print result }')
[[ -n $device && -d $mount ]] || { print -u2 "failed to mount MTP catalog stage"; exit 3; }
cleanup() {
    diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    diskutil eject "$device" >/dev/null 2>&1 || true
}
trap cleanup EXIT HUP INT TERM
COPYFILE_DISABLE=1 cp -R "$stage/." "$mount/"
/usr/sbin/dot_clean -m "$mount"
sync
cleanup
trap - EXIT HUP INT TERM

AURORA_BUILD_ROOT="$project_dir" python3 "$project_dir/tools/catalog.py" apple-mtp-hid
print "AppleMtpHid signed package ready: $stage/package"
