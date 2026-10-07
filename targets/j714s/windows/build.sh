#!/usr/bin/env bash
# Cross-build the explicit J714s profile without changing shared M2 drivers.
set -euo pipefail
profile=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$profile/../../.." && pwd)
kind=${1:-all}
output=${OUT_DIR:-$repo/build/j714s-windows}
mkdir -p "$output"
output=$(CDPATH= cd -- "$output" && pwd)
build_one() {
 local name=$1
 case "$name" in
  Control|Wifi|Bluetooth)
   OUT_DIR="$output/$name" AURORA_REPO_ROOT="$repo" bash "$repo/drivers/AppleCentauriCommon/build-linux.sh" "$name" ;;
  aic-halext)
   OUT_DIR="$output/$name" AURORA_REPO_ROOT="$profile" \
    NTASI_ENABLE_SPTM_AIC=1 NTASI_ENABLE_NATIVE_FIQ=1 \
    NTASI_NATIVE_FIQ_ALL_CPUS_READY=1 NTASI_NATIVE_WFI_PRESERVE=1 \
    bash "$profile/tools/internal/driver/build-$name-linux.sh" ;;
  apple-nvme)
   OUT_DIR="$output/$name" NVME_ASYNC_IO=1 \
    bash "$profile/tools/internal/driver/build-$name-linux.sh" ;;
  apple-mtp-hid-m5|apple-serial|apple-smc-m5|apple-smc-battery|apple-kbd-backlight|apple-cpufreq-pep)
   OUT_DIR="$output/$name" AURORA_REPO_ROOT="$profile" \
    bash "$profile/tools/internal/driver/build-$name-linux.sh" ;;
  *) echo "Unknown driver: $name" >&2; exit 2 ;;
 esac
}
if [[ $kind == all ]]; then
 for name in Control Wifi Bluetooth aic-halext apple-mtp-hid-m5 apple-serial apple-nvme apple-smc-m5 apple-smc-battery apple-kbd-backlight apple-cpufreq-pep; do build_one "$name"; done
else
 build_one "$kind"
fi
