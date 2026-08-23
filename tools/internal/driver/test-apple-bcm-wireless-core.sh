#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
out=${OUT_DIR:-$project_dir/build/apple-bcm-wireless-tests}
compiler=${CC:-cc}

mkdir -p "$out"
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I "$project_dir/drivers/AppleBcmCommon" \
    -I "$project_dir/drivers/AppleBcmWifi" \
    -I "$project_dir/drivers/AppleBcmBluetooth" \
    "$project_dir/drivers/AppleBcmCommon/AppleBcmRing.c" \
    "$project_dir/drivers/AppleBcmWifi/AppleBcmWifiCore.c" \
    "$project_dir/drivers/AppleBcmBluetooth/AppleBcmBluetoothCore.c" \
    "$project_dir/tests/AppleBcmWirelessCoreTests.c" \
    -o "$out/AppleBcmWirelessCoreTests"
"$out/AppleBcmWirelessCoreTests"
