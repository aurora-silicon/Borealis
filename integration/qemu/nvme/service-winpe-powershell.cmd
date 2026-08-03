@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "INPUT="
set "OUTPUT="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\AURORA-WINPE-SERVICE.TAG" set "INPUT=%%D:"
    if exist "%%D:\AURORA-WINPE-RESULT.TAG" set "OUTPUT=%%D:"
)
if not defined INPUT goto fail_inputs
if not defined OUTPUT goto fail_inputs

set "LOG=%OUTPUT%\service-winpe.log"
echo Aurora Silicon Arm64 WinPE servicing >"%LOG%"
echo input=%INPUT% output=%OUTPUT% >>"%LOG%"

(
    echo list disk
) >X:\list-disks.txt
diskpart.exe /s X:\list-disks.txt >X:\list-disks.out 2>&1
type X:\list-disks.out >>"%LOG%"

set "SCRATCH_DISK="
set /a SCRATCH_MATCHES=0
for /f "tokens=1,2,4,5" %%A in (X:\list-disks.out) do (
    if /I "%%A"=="Disk" if "%%C"=="12" if /I "%%D"=="GB" (
        set "SCRATCH_DISK=%%B"
        set /a SCRATCH_MATCHES+=1
    )
)
if not "!SCRATCH_MATCHES!"=="1" (
    echo STOP: expected exactly one 12 GB QEMU scratch disk. >>"%LOG%"
    goto fail
)

(
    echo select disk !SCRATCH_DISK!
    echo detail disk
    echo clean
    echo convert gpt
    echo create partition primary
    echo format fs=ntfs quick label=AURORA_SCRATCH
    echo assign letter=S
) >X:\prepare-scratch.txt
diskpart.exe /s X:\prepare-scratch.txt >>"%LOG%" 2>&1
if errorlevel 1 goto fail

mkdir S:\mount
copy /y "%INPUT%\winpe.wim" S:\winpe.wim >>"%LOG%" 2>&1
if errorlevel 1 goto fail

dism.exe /Mount-Image /ImageFile:S:\winpe.wim /Index:1 /MountDir:S:\mount >>"%LOG%" 2>&1
if errorlevel 1 goto fail

for %%P in (WMI NetFX Scripting PowerShell StorageWMI) do (
    dism.exe /Image:S:\mount /Add-Package /PackagePath:"%INPUT%\WinPE_OCs\WinPE-%%P.cab" >>"%LOG%" 2>&1
    if errorlevel 1 goto fail_mounted
    dism.exe /Image:S:\mount /Add-Package /PackagePath:"%INPUT%\WinPE_OCs\en-us\WinPE-%%P_en-us.cab" >>"%LOG%" 2>&1
    if errorlevel 1 goto fail_mounted
)

dism.exe /Unmount-Image /MountDir:S:\mount /Commit >>"%LOG%" 2>&1
if errorlevel 1 goto fail
copy /y S:\winpe.wim "%OUTPUT%\serviced-winpe.wim" >>"%LOG%" 2>&1
if errorlevel 1 goto fail
echo 0>"%OUTPUT%\service-winpe.result"
wpeutil.exe shutdown
exit /b 0

:fail_mounted
dism.exe /Unmount-Image /MountDir:S:\mount /Discard >>"%LOG%" 2>&1

:fail
echo 1>"%OUTPUT%\service-winpe.result"
wpeutil.exe shutdown
exit /b 1

:fail_inputs
wpeutil.exe shutdown
exit /b 2
