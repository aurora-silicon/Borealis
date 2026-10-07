#!/usr/bin/env bash
set -euo pipefail
project_dir=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
deps=${WINDOWS_DEPS_ROOT:-$project_dir/build/deps}
wdk=${WDK_ROOT:-$deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/usr/bin/clang-cl}
linker=${LINKER:-/usr/bin/lld-link}
out=${OUT_DIR:?set OUT_DIR for diagnostic artifact}
driver=$project_dir/drivers/AppleNvme
dart=$project_dir/drivers/AppleDart
rtkit=$project_dir/drivers/AppleRtkit
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
readonly_validation=${NVME_READ_ONLY:-1}
async_io=${NVME_ASYNC_IO:-0}
optimize=${NVME_OPTIMIZE:-1}
[[ $optimize = 0 || $optimize = 1 ]] || { echo 'NVME_OPTIMIZE must be 0 or 1' >&2; exit 2; }
[[ $async_io = 0 || $async_io = 1 ]] || { echo 'NVME_ASYNC_IO must be 0 or 1' >&2; exit 2; }
if [[ $readonly_validation != 0 && $readonly_validation != 1 ]]; then
    echo 'NVME_READ_ONLY must be 0 or 1' >&2
    exit 2
fi
internal_boot=0
write_probe=0
mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i 's/&##_variable/\&_variable/' "$shim/wdm.h"
declare -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver"
    /I "$dart"
    /I "$rtkit"
)
flags=(
    --target=aarch64-pc-windows-msvc
    /nologo /c /W4 /WX /kernel /GS- /guard:cf /Zl
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes
    /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic
    /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference
    /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations
    /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable
    /clang:-mgeneral-regs-only
    /DNTASI_ANS_HV_PROGRESS=0
    /DNTASI_ANS_ASYNC_IO="$async_io"
    /DNTASI_ANS_DEBUG_RECORD=${NVME_DEBUG_RECORD:-0}
    /DNTASI_ANS_POOL_ALLOCATION_PROBE=${NVME_POOL_ALLOCATION_PROBE:-0}
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTDDI_VERSION=0x0A00000C /D_WIN32_WINNT=0x0A00
)
if (( optimize )); then flags+=(/O2); fi
if (( readonly_validation )); then
    flags+=(/DNTASI_APPLE_NVME_REQUIRE_READ_ONLY=1)
    readonly_parameter=';readonly=1'
    build_mode=readonly-validation
    sart3_start_type=3
elif (( internal_boot )); then
    flags+=(/DNTASI_APPLE_NVME_REQUIRE_READ_ONLY=0)
    readonly_parameter=''
    build_mode=internal-boot
    sart3_start_type=0
else
    flags+=(/DNTASI_APPLE_NVME_REQUIRE_READ_ONLY=0)
    readonly_parameter=''
    build_mode=standard
    sart3_start_type=3
fi
if [[ -n ${NVME_DIAGNOSTIC_POOL_SIZE:-} ]]; then
    flags+=(/DNTASI_ANS_DIAGNOSTIC_POOL_SIZE="$NVME_DIAGNOSTIC_POOL_SIZE")
fi
if (( write_probe )); then
    flags+=(/DNTASI_APPLE_NVME_WRITE_PROBE=1)
    build_mode="$build_mode+write-probe"
fi
sources=(
    "$driver/AppleNvme.c"
    "$driver/AppleNvmeCore.c"
    "$driver/AppleNvmeControllerCore.c"
    "$driver/AppleNvmeBlockCore.c"
    "$driver/AppleNvmePrpCore.c"
    "$driver/AppleNvmeScsiPolicyCore.c"
    "$dart/AppleSartCore.c"
    "$dart/AppleSartRuntimeCore.c"
    "$rtkit/AppleAscCore.c"
    "$rtkit/AppleRtkitCore.c"
    "$rtkit/AppleRtkitRuntimeCore.c"
)
objects=()

for source in "${sources[@]}"; do
    object=$out/$(basename "${source%.*}").obj
    "$compiler" "${flags[@]}" "${includes[@]}" "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" \
    /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text \
    /merge:memmove_=.text /merge:memset_=.text /merge:strlen_=.text \
    /section:.text,ERP /section:.rdata,RP /section:.data,RWP \
    /section:.pdata,RP \
    /entry:DriverEntry /debug:full /timestamp:0 \
    "/out:$out/AppleNvme.sys" "/pdb:$out/AppleNvme.pdb" \
    "${objects[@]}" \
    "$wdk_lib/storport.lib" "$wdk_lib/ntoskrnl.lib" \
    "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"


file "$out/AppleNvme.sys"
sha256sum "$out/AppleNvme.sys"
