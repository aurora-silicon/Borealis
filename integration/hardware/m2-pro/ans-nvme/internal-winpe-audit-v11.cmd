@echo off
rem SPDX-License-Identifier: MIT
rem
rem Aurora Silicon read-only AppleNvme WinPE audit, v11.
rem
rem WHY v9 EXISTS. Getting 744 bytes off this machine has now failed twice, each
rem time for a different reason, and each time the failure looked exactly like
rem "the driver never wrote the telemetry":
rem
rem   v7: `>>` append redirect. cmd implements append by seeking to end-of-file;
rem       a character device rejects that with ERROR_INVALID_FUNCTION
rem       ("Incorrect function."). The device WAS open -- the write was not.
rem   v8: `>` redirect to \\.\COM1 failed with ERROR_FILE_NOT_FOUND ("The system
rem       cannot find the file specified"), a DIFFERENT error meaning the name
rem       did not resolve at all. On that boot `ACPI\APPL8900\0` came up
rem       `service=<none>` even though AppleSerial.sys was loaded, i.e. the
rem       \DosDevices\COMn symlink is NOT reliably present.
rem
rem So v9 stops depending on the COM symlink and stops depending on redirection:
rem
rem   * \\.\GLOBALROOT\Device\AppleSerial0 is tried FIRST. AppleSerial.c:78
rem     names its device object `\Device\AppleSerial0` unconditionally in
rem     EvtDeviceAdd; the COMn symlink is a separate, later, best-effort step.
rem     The GLOBALROOT path therefore exists whenever the driver has a device,
rem     independent of PortName, the Ports class installer and serenum.
rem   * writes go through `copy`, which sets a real ERRORLEVEL. A FAILED
rem     REDIRECTION DOES NOT RELIABLY SET ERRORLEVEL and cmd prints its error to
rem     the ORIGINAL stderr, not the redirected one -- which is exactly why v8's
rem     probe returned a false positive and then lost every byte.
rem   * the run ends with `cls` followed by nothing but the telemetry record, so
rem     the guest FRAMEBUFFER carries it even if no serial channel works at all.
rem     `abg windows debug framebuffer` reads the panel out of guest memory at
rem     3024x1964 exactly, and the console font is unambiguous at that scale.
rem     Two independent channels, neither of which can fail silently.
rem
rem Strictly read-only: no offline installer, no BCD helper, no write-confirmation
rem argument, no write to internal storage. The literal apply-phase token is
rem deliberately absent from this file so the builder's "audit image contains no
rem apply token" gate stays a real test rather than a comment-matching one.
setlocal EnableExtensions EnableDelayedExpansion
set "STAGE=X:\"
set "OUT=X:\results"
set "COM="
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

rem The build tag is substituted by the image builder, so every run
rem IDENTIFIES ITSELF in the log. Marker strings name a PHASE, not a run:
rem v10 shipped v9's action verbatim and its "AURORA_V9_END" was read as
rem evidence that the v9 image had booted. Cross-checking the ramdisk CRC
rem caught it, but the log should not have needed a cross-check.
set "AURORA_BUILD=__AURORA_BUILD__"
echo AURORA_V11 read-only AppleNvme WinPE audit build=%AURORA_BUILD%
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto missing_nvme
if not exist "%STAGE%NTASI-APPLE-SERIAL-STAGE.TAG" goto missing_serial

rem ------------------------------------------------------------------
rem 1. AppleSerial FIRST.
rem ------------------------------------------------------------------
drvload.exe "%STAGE%serial\AppleSerial.inf" >"%OUT%\drvload-serial.txt" 2>&1
set "SERIAL_RESULT=!ERRORLEVEL!"
type "%OUT%\drvload-serial.txt"
echo serial_drvload_result=!SERIAL_RESULT!
pnputil.exe /scan-devices >"%OUT%\scan-serial.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\APPL8900\0" /drivers /properties >"%OUT%\APPL8900.txt" 2>&1
type "%OUT%\APPL8900.txt"
mode.com >"%OUT%\mode-list.txt" 2>&1
type "%OUT%\mode-list.txt"

(echo AURORA_V11_PROBE)>"%OUT%\probe.txt"
call :probe "\\.\GLOBALROOT\Device\AppleSerial0"
if not defined COM call :probe "\\.\COM1"
if not defined COM call :probe "COM1"
if not defined COM call :probe "\\.\COM2"
if not defined COM echo AURORA_V11_NO_COM_CHANNEL
if defined COM echo AURORA_V11_COM_CHANNEL=!COM!

call :emit "AURORA_V11_SERIAL_ONLINE build=!AURORA_BUILD! serial_drvload=!SERIAL_RESULT!"
call :dump "APPL8900" "%OUT%\APPL8900.txt"
call :dump "MODE" "%OUT%\mode-list.txt"

rem ------------------------------------------------------------------
rem 2. Pre-ANS gate. The host samples ANS liveness between these markers,
rem    where nothing in Windows has touched the coprocessor yet.
rem ------------------------------------------------------------------
call :emit "AURORA_V11_PRE_ANS_GATE_OPEN"
ping.exe -n 16 127.0.0.1 >nul 2>&1
Dism.exe /Get-WimInfo /WimFile:"%STAGE%sources\boot.wim" >"%OUT%\wiminfo.txt" 2>&1
call :emit "AURORA_V11_PRE_ANS_GATE_CLOSED"

rem ------------------------------------------------------------------
rem 3. AppleNvme.
rem ------------------------------------------------------------------
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V11_NVME_DRVLOAD result=!NVME_RESULT!"
call :dump "drvload-nvme" "%OUT%\drvload-nvme.txt"
pnputil.exe /scan-devices >"%OUT%\scan-nvme.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\NTAS2003\0" /drivers /properties >"%OUT%\NTAS2003.txt" 2>&1
call :dump "NTAS2003" "%OUT%\NTAS2003.txt"

rem ------------------------------------------------------------------
rem 4. The telemetry record, from both publish targets.
rem    publish_target=1 is the driver software key under the SCSIAdapter class
rem    (PLUGPLAY_REGKEY_DRIVER); =2 is the service key fallback. v8 proved the
rem    service key is EMPTY, so the class key is the one that matters.
rem ------------------------------------------------------------------
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-08002be10318}" /s /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-class.txt" 2>&1
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\AppleNvmeSart3" /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-service.txt" 2>&1
call :dump "TELEMETRY-CLASS" "%OUT%\telemetry-class.txt"
call :dump "TELEMETRY-SERVICE" "%OUT%\telemetry-service.txt"

(
    echo rescan
    echo list disk
    echo list volume
) >"%OUT%\inventory.diskpart"
diskpart.exe /s "%OUT%\inventory.diskpart" >"%OUT%\storage-inventory.txt" 2>&1
call :dump "DISKPART" "%OUT%\storage-inventory.txt"
call :emit "AURORA_V11_END nvme_drvload=!NVME_RESULT! serial_drvload=!SERIAL_RESULT!"

rem ------------------------------------------------------------------
rem 5. Clean screen, then ONLY the record. This is the framebuffer channel:
rem    whatever is on screen at the end is readable exactly, so the last thing
rem    on screen must be the evidence and nothing else.
rem ------------------------------------------------------------------
cls
echo AURORA_V11_TELEMETRY_BEGIN build=!AURORA_BUILD! serial=!SERIAL_RESULT! com=!COM! nvme=!NVME_RESULT!
type "%OUT%\telemetry-class.txt"
type "%OUT%\telemetry-service.txt"
echo AURORA_V11_TELEMETRY_END
goto shell

:missing_nvme
echo STOP: appended AppleNvme audit package is incomplete.
goto shell

:missing_serial
echo STOP: appended AppleSerial package is incomplete.
goto shell

rem ---- helpers -----------------------------------------------------
:probe
copy /y "%OUT%\probe.txt" "%~1" >nul 2>&1
if not errorlevel 1 set "COM=%~1"
goto :eof

:emit
echo %~1
if not defined COM goto :eof
(echo %~1)>"%OUT%\line.txt"
call :copycom "%OUT%\line.txt"
goto :eof

:dump
call :emit "----- BEGIN %~1"
type "%~2"
call :copycom "%~2"
call :emit "----- END %~1"
goto :eof

:copycom
if not defined COM goto :eof
copy /y "%~1" "%COM%" >nul 2>&1
goto :eof

:shell
cmd.exe
exit /b 0
