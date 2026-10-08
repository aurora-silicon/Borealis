#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${OUT_DIR:?Set OUT_DIR}
wdk=${WDK_ROOT:?Set WDK_ROOT}
sdk=${SDK_ROOT:?Set SDK_ROOT}
program=${1:-ControlStartup}
case "$program" in ControlStartup|BluetoothClassicScan|BluetoothLeScan|BluetoothDiagnosticInspect|WinpeRuntimeInspect|BluetoothRuntimeLoad|BluetoothTrace|WifiInspect|WifiScan|WifiDisconnect) ;; *) echo "Unknown program: $program" >&2; exit 2;; esac
source=$root/$program.c
extra=()
if [[ $program == WifiInspect || $program == WifiScan ]]; then source=$root/../../../drivers/AppleCentauriWifi/CentauriWifiInspect.c; fi
if [[ $program == WifiScan ]]; then extra+=(/DCEN_RUN_WIFI_SCAN=1); fi
if [[ $program == BluetoothLeScan ]]; then source=$root/$program.cpp; extra+=(/std:c++17 /GR- /clang:-Wno-extern-c-compat); fi
if [[ $program == BluetoothLeScan && ${BLE_WAIT_TRACE:-0} == 1 ]]; then extra+=(/DBLUETOOTH_SCAN_WAIT_TRACE=1); fi
if [[ $program == BluetoothLeScan && ${BLE_EXTENDED:-0} == 1 ]]; then extra+=(/DBLUETOOTH_SCAN_EXTENDED=1); fi
mkdir -p "$out"
clang-cl --target=aarch64-pc-windows-msvc /DNTDDI_VERSION=0x0A000010 /nologo /c /O2 /GS- /Zl /W4 /WX \
 /clang:-Wno-nonportable-include-path /clang:-Wno-unknown-pragmas \
 /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-ignored-attributes \
 /clang:-Wno-pragma-pack /clang:-Wno-comment /clang:-Wno-microsoft-anon-tag \
 /I "$wdk/Include/10.0.26100.0/km/crt" \
 /I "$sdk/Include/10.0.26100.0/um" /I "$sdk/Include/10.0.26100.0/shared" \
 /I "$sdk/Include/10.0.26100.0/ucrt" \
 "${extra[@]}" /I "$sdk/Include/10.0.26100.0/winrt" "$source" "/Fo$out/$program.obj"
cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
AcquireSRWLockExclusive
ReleaseSRWLockExclusive
CloseHandle
CreateToolhelp32Snapshot
Process32FirstW
Process32NextW
CreateFileW
CreateThread
CreateProcessW
WaitForSingleObject
GetExitCodeProcess
TerminateProcess
GetCurrentProcess
GetCurrentProcessId
GetCommandLineW
GetCurrentThreadId
GetCurrentThreadStackLimits
OpenThread
SuspendThread
ResumeThread
GetThreadContext
ReadProcessMemory
Module32FirstW
Module32NextW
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
lstrlenW
DEF
llvm-dlltool -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
cat > "$out/cfgmgr32.def" <<'DEF'
LIBRARY cfgmgr32.dll
EXPORTS
CM_Get_Device_Interface_List_SizeW
CM_Get_Device_Interface_ListW
DEF
llvm-dlltool -m arm64 -d "$out/cfgmgr32.def" -l "$out/cfgmgr32.lib"
cat > "$out/combase.def" <<'DEF'
LIBRARY combase.dll
EXPORTS
RoInitialize
RoUninitialize
RoActivateInstance
RoGetActivationFactory
WindowsCreateString
WindowsDeleteString
WindowsGetStringRawBuffer
DEF
llvm-dlltool -m arm64 -d "$out/combase.def" -l "$out/combase.lib"
cat > "$out/advapi32.def" <<'DEF'
LIBRARY advapi32.dll
EXPORTS
OpenSCManagerW
OpenServiceW
QueryServiceStatusEx
CloseServiceHandle
StartTraceW
ControlTraceW
EnableTraceEx2
OpenTraceW
ProcessTrace
CloseTrace
DEF
llvm-dlltool -m arm64 -d "$out/advapi32.def" -l "$out/advapi32.lib"
cat > "$out/tdh.def" <<'DEF'
LIBRARY tdh.dll
EXPORTS
TdhGetEventInformation
TdhGetPropertySize
TdhGetProperty
DEF
llvm-dlltool -m arm64 -d "$out/tdh.def" -l "$out/tdh.lib"
lld-link /timestamp:0 /machine:arm64 /subsystem:console /entry:mainCRTStartup /nodefaultlib \
 "/out:$out/$program.exe" "$out/$program.obj" "$out/kernel32.lib" "$out/cfgmgr32.lib" "$out/combase.lib" "$out/advapi32.lib" "$out/tdh.lib"
sha256sum "$out/$program.exe"
