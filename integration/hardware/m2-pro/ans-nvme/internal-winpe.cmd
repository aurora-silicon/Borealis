@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "STAGE=X:\"
set "OUT=X:\results"
if not exist "%OUT%" mkdir "%OUT%"

echo Aurora Silicon internal ANS deployment WinPE
echo This shell loads AppleNvme from RAM and inventories storage.
echo It does not modify the internal SSD automatically.
echo.

if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto missing_stage
if not exist "%STAGE%package\AppleNvme.inf" goto missing_stage
if not exist "%STAGE%package\BUILD-MODE.txt" goto missing_stage

set "BUILD_MODE="
for /f "usebackq tokens=1,* delims==" %%A in ("%STAGE%package\BUILD-MODE.txt") do (
    if /I "%%A"=="mode" set "BUILD_MODE=%%B"
)
if /I not "!BUILD_MODE!"=="internal-boot" (
    echo STOP: appended AppleNvme package is not mode=internal-boot.
    goto shell
)

echo Loading the appended AppleNvme package...
drvload.exe "%STAGE%package\AppleNvme.inf"
if errorlevel 1 (
    echo STOP: drvload failed with error !ERRORLEVEL!.
    goto shell
)
pnputil.exe /scan-devices >"%OUT%\device-scan.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\NTAS2003\0" /drivers /properties >"%OUT%\NTAS2003.txt" 2>&1
type "%OUT%\NTAS2003.txt"

(
    echo rescan
    echo list disk
    echo list volume
) >"%OUT%\inventory.diskpart"
diskpart.exe /s "%OUT%\inventory.diskpart" >"%OUT%\storage-inventory.txt" 2>&1
type "%OUT%\storage-inventory.txt"

echo.
echo AppleNvme is loaded from the WinPE RAM disk. Identify and assign letters
echo to the internal EFI System Partition and Windows partition with diskpart.
echo Then run the read-only audit first, substituting the actual letters and
echo the exact GUIDs measured by Mu:
echo.
echo   X:\prepare-apple-nvme-internal-boot.cmd X: S: W: DISK-GUID ESP-GUID WINDOWS-GUID
echo.
echo Only after the disk, ESP, Windows hive, and BCD identities are confirmed:
echo.
echo   X:\prepare-apple-nvme-internal-boot.cmd X: S: W: DISK-GUID ESP-GUID WINDOWS-GUID APPLY-CONFIRMED
echo.
echo The apply form backs up BCD before installing the boot-start driver and
echo changing device/osdevice. Nothing in this startup script invokes it.
goto shell

:missing_stage
echo STOP: the internal-boot AppleNvme stage is incomplete.

:shell
echo.
echo Entering the WinPE command shell. Use wpeutil reboot when finished.
cmd.exe
exit /b 0
