@echo off
rem SPDX-License-Identifier: MIT
rem
rem Aurora Silicon read-only AppleNvme WinPE audit, v7.
rem
rem v6 proved AppleNvme now LOADS and EXECUTES (ACPI\NTAS2003\0 moved from
rem problem=52 CM_PROB_UNSIGNED_DRIVER to problem=10 CM_PROB_FAILED_START with
rem status 0xC0000001), so the failure is now inside HwFindAdapter/HwInitialize.
rem The driver already records a 744-byte apple_nvme_start_telemetry_v1 record
rem (signature "ANSR") as REG_BINARY AppleNvmeStartTelemetryV1, but v6 had no
rem way to get it off the machine: WinPE ships no serial driver for this
rem platform's \_SB.COM0 (ACPI\APPL8900), so echoing to COM1 produced nothing
rem and merely LOOKED like "telemetry was never written".
rem
rem So the order here is deliberate and load-bearing:
rem   1. drvload AppleSerial FIRST, so COM1 exists,
rem   2. prove the COM1 channel with an explicit online marker,
rem   3. hold a bounded gate BEFORE AppleNvme is touched, so a host-side
rem      `abg windows debug ans` sample separates cold-vs-warm from the
rem      failure teardown,
rem   4. only then drvload AppleNvme,
rem   5. read the telemetry record back and emit it over COM1.
rem
rem Strictly read-only: no offline installer, no BCD helper, no write-confirmation
rem argument, no write to internal storage. The literal apply-phase token is
rem deliberately absent from this file so the builder's "audit image contains no
rem apply token" gate stays a real test rather than a comment-matching one.
setlocal EnableExtensions EnableDelayedExpansion
set "STAGE=X:\"
set "OUT=X:\results"
set "COM=\\.\COM1"
set "COM_OK=0"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_V7 read-only AppleNvme WinPE audit
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto missing_nvme
if not exist "%STAGE%NTASI-APPLE-SERIAL-STAGE.TAG" goto missing_serial

rem ------------------------------------------------------------------
rem 1. AppleSerial FIRST. Everything after this can reach the host.
rem ------------------------------------------------------------------
drvload.exe "%STAGE%serial\AppleSerial.inf" >"%OUT%\drvload-serial.txt" 2>&1
set "SERIAL_RESULT=!ERRORLEVEL!"
type "%OUT%\drvload-serial.txt"
echo serial_drvload_result=!SERIAL_RESULT!
pnputil.exe /scan-devices >"%OUT%\scan-serial.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\APPL8900\0" /drivers /properties >"%OUT%\APPL8900.txt" 2>&1
type "%OUT%\APPL8900.txt"

mode.com COM1: BAUD=115200 PARITY=n DATA=8 STOP=1 xon=off odsr=off octs=off dtr=on rts=on idsr=off >"%OUT%\mode.txt" 2>&1
set "MODE_RESULT=!ERRORLEVEL!"
type "%OUT%\mode.txt"
echo mode_result=!MODE_RESULT!

rem Prove the channel end to end before trusting a single later line of it.
>>%COM% echo AURORA_V7_SERIAL_ONLINE serial_drvload=!SERIAL_RESULT! mode=!MODE_RESULT!
if errorlevel 1 (
    echo AURORA_V7_COM_WRITE_FAILED
) else (
    set "COM_OK=1"
)
echo com_online=!COM_OK!
call :emit "AURORA_V7_BEGIN"
call :dump "drvload-serial" "%OUT%\drvload-serial.txt"
call :dump "mode" "%OUT%\mode.txt"
call :dump "APPL8900" "%OUT%\APPL8900.txt"

rem ------------------------------------------------------------------
rem 3. Bounded pre-ANS gate. Nothing in WinPE has touched the ANS
rem    coprocessor at this point, so a host-side `abg windows debug ans`
rem    taken between these two markers measures exactly what Mu left at
rem    ExitBootServices -- not what AppleNvme's failure unwind left.
rem    PING is only a clock here; if it fails the gate collapses and the
rem    driver's own *_entry samples remain the primary evidence.
rem ------------------------------------------------------------------
call :emit "AURORA_V7_PRE_ANS_GATE_OPEN"
ping.exe -n 26 127.0.0.1 >nul 2>&1
call :emit "AURORA_V7_PRE_ANS_GATE_CLOSED"

rem ------------------------------------------------------------------
rem 4. AppleNvme.
rem ------------------------------------------------------------------
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V7_NVME_DRVLOAD result=!NVME_RESULT!"
call :dump "drvload-nvme" "%OUT%\drvload-nvme.txt"

pnputil.exe /scan-devices >"%OUT%\scan-nvme.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\NTAS2003\0" /drivers /properties >"%OUT%\NTAS2003.txt" 2>&1
call :dump "NTAS2003" "%OUT%\NTAS2003.txt"

rem ------------------------------------------------------------------
rem 5. The telemetry record. Both publish targets are read: the driver
rem    software key under the SCSIAdapter class (PLUGPLAY_REGKEY_DRIVER,
rem    publish_target=1) and the service key fallback (publish_target=2).
rem ------------------------------------------------------------------
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\AppleNvmeSart3" /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-service.txt" 2>&1
call :dump "TELEMETRY-SERVICE" "%OUT%\telemetry-service.txt"
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-08002be10318}" /s /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-class.txt" 2>&1
call :dump "TELEMETRY-CLASS" "%OUT%\telemetry-class.txt"
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\AppleNvmeSart3" >"%OUT%\service-key.txt" 2>&1
call :dump "SERVICE-KEY" "%OUT%\service-key.txt"

rem ------------------------------------------------------------------
rem 6. Device and storage inventory.
rem ------------------------------------------------------------------
pnputil.exe /enum-devices >"%OUT%\enum-devices.txt" 2>&1
find.exe /i "NTAS" <"%OUT%\enum-devices.txt" >"%OUT%\enum-ntas.txt" 2>&1
call :dump "ENUM-NTAS" "%OUT%\enum-ntas.txt"
find.exe /i "APPL" <"%OUT%\enum-devices.txt" >"%OUT%\enum-appl.txt" 2>&1
call :dump "ENUM-APPL" "%OUT%\enum-appl.txt"

(
    echo rescan
    echo list disk
    echo list volume
) >"%OUT%\inventory.diskpart"
diskpart.exe /s "%OUT%\inventory.diskpart" >"%OUT%\storage-inventory.txt" 2>&1
call :dump "DISKPART" "%OUT%\storage-inventory.txt"

call :emit "AURORA_V7_END nvme_drvload=!NVME_RESULT! serial_drvload=!SERIAL_RESULT!"
goto shell

:missing_nvme
echo STOP: appended AppleNvme audit package is incomplete.
goto shell

:missing_serial
echo STOP: appended AppleSerial package is incomplete.
goto shell

rem NOTE ON REDIRECTION SYNTAX: `echo some text 0>>\\.\COM1` is parsed by cmd as
rem a handle-0 redirect whenever the text happens to end in a digit, which every
rem `result=!N!` line here does. The parenthesised form binds the redirect to the
rem block instead of to the last token, so it is correct for arbitrary payloads.
:emit
echo %~1
if "!COM_OK!"=="1" (echo %~1)>>%COM%
goto :eof

:dump
call :emit "----- BEGIN %~1"
type "%~2"
if "!COM_OK!"=="1" (type "%~2")>>%COM%
call :emit "----- END %~1"
goto :eof

:shell
echo Read-only audit complete. No internal-storage write command is embedded.
cmd.exe
exit /b 0
