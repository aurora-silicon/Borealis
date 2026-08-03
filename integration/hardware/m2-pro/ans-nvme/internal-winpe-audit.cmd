@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "STAGE=X:\"
set "OUT=X:\results"
if not exist "%OUT%" mkdir "%OUT%"
echo Aurora Silicon read-only AppleNvme WinPE audit
echo No installation or BCD repair tools are present in this image.
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto missing
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload.txt" 2>&1
set "DRVLOAD_RESULT=!ERRORLEVEL!"
type "%OUT%\drvload.txt"
echo drvload_result=!DRVLOAD_RESULT!
if not "!DRVLOAD_RESULT!"=="0" goto shell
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
goto shell
:missing
echo STOP: appended AppleNvme audit package is incomplete.
:shell
echo Read-only audit complete. No internal-storage write command is embedded.
cmd.exe
exit /b 0
