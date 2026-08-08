#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

tools=${0:A:h}
driver=${tools:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:-/Users/dj/Developer/Asahi/windows-on-apple-silicon}
sdk_headers=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
sdk_arm64=${SDK_ARM64_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-arm64-26100.6584/package/c}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-agx-gpu-submit-query}
source=$tools/agx-submit-query.c
object=$out/agx-submit-query.obj
unsigned_image=$out/agx-submit-query.unsigned.exe
image=$out/agx-submit-query.exe
sdk_include=$sdk_headers/Include/10.0.26100.0
wdk_include=$wdk/Include/10.0.26100.0
kernel32=$sdk_arm64/um/arm64/kernel32.Lib
certs=$wdk/tools/certificates
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

for required in "$compiler" "$linker" "$readobj" "$source" \
    "$sdk_include/um/Windows.h" "$wdk_include/km/crt/excpt.h" "$kernel32" \
    "$certs/OEM_Test_Cert_2017.pfx" \
    "$certs/OEM_Intermediate_Cert_2017.cer"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || {
    print -u2 'missing dependency: osslsigncode'; exit 2
}

mkdir -p "$out"
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /std:c11 /W4 /WX \
    /Od /GS- /Zl /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path \
    /clang:-Wno-ignored-pragma-intrinsic \
    /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference \
    /clang:-Wno-microsoft-anon-tag \
    /clang:-Wno-language-extension-token \
    /I "$wdk_include/km/crt" /I "$sdk_include/shared" /I "$sdk_include/um" \
    /I "$sdk_include/ucrt" \
    /I "$driver/cores/kmd-uapi-core" "/Fo$object" -- "$source"

"$linker" /machine:arm64 /subsystem:console,6.0 /osversion:6.0 \
    /entry:mainCRTStartup /nodefaultlib /timestamp:0 "/out:$unsigned_image" \
    "$object" "$kernel32"

rm -f "$image"
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple AGX submit-query diag tool' \
    -in "$unsigned_image" -out "$image" >/dev/null
rm -f "$unsigned_image"

headers=$("$readobj" --file-headers --coff-imports "$image")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *"Name: KERNEL32.dll"* ]] || {
    print -u2 "submit-query tool is not an ARM64 KERNEL32 console image"
    exit 3
}

shasum -a 256 "$image"
print "AppleAgxGpu submit-query tool built at $image"
