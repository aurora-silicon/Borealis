#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${OUT_DIR:?Set OUT_DIR}
wdk=${WDK_ROOT:?Set WDK_ROOT}
sdk=${SDK_ROOT:?Set SDK_ROOT}
program=${1:-ControlStartup}
case "$program" in ControlStartup|BluetoothClassicScan) ;; *) echo "Unknown program: $program" >&2; exit 2;; esac
mkdir -p "$out"
clang-cl --target=aarch64-pc-windows-msvc /DNTDDI_VERSION=0x0A000010 /nologo /c /O2 /GS- /Zl /W4 /WX \
 /clang:-Wno-nonportable-include-path /clang:-Wno-unknown-pragmas \
 /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-ignored-attributes \
 /clang:-Wno-pragma-pack /clang:-Wno-comment /clang:-Wno-microsoft-anon-tag \
 /I "$wdk/Include/10.0.26100.0/km/crt" \
 /I "$sdk/Include/10.0.26100.0/um" /I "$sdk/Include/10.0.26100.0/shared" \
 /I "$sdk/Include/10.0.26100.0/ucrt" \
 "$root/$program.c" "/Fo$out/$program.obj"
cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CloseHandle
CreateFileW
DeviceIoControl
ExitProcess
GetLastError
GetStdHandle
GetTickCount64
GetProcAddress
LoadLibraryExW
FreeLibrary
WideCharToMultiByte
SetLastError
Sleep
WriteFile
lstrlenA
DEF
llvm-dlltool -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
cat > "$out/cfgmgr32.def" <<'DEF'
LIBRARY cfgmgr32.dll
EXPORTS
CM_Get_Device_Interface_List_SizeW
CM_Get_Device_Interface_ListW
DEF
llvm-dlltool -m arm64 -d "$out/cfgmgr32.def" -l "$out/cfgmgr32.lib"
lld-link /timestamp:0 /machine:arm64 /subsystem:console /entry:mainCRTStartup /nodefaultlib \
 "/out:$out/$program.exe" "$out/$program.obj" "$out/kernel32.lib" "$out/cfgmgr32.lib"
sha256sum "$out/$program.exe"
