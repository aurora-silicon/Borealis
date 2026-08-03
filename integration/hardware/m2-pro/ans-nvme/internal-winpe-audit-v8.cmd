@echo off
rem SPDX-License-Identifier: MIT
rem
rem Aurora Silicon read-only AppleNvme WinPE audit, v8.
rem
rem v7 PROVED the serial half works: `ACPI\APPL8900\0 service=AppleSerial
rem state=Started problem=0`, drvload returned 0, and COM1 existed. What failed
rem was this script, not the driver: every emit used `>>` (append), and cmd
rem implements append by seeking to end-of-file. A COM port is a character
rem device and cannot seek, so each write died with ERROR_INVALID_FUNCTION --
rem the "Incorrect function." lines on the console -- and not one byte reached
rem the host. `>` (open-and-write, no seek) is the correct form for a character
rem device; that is the whole fix.
rem
rem The distinction mattered: "no telemetry arrived" was consistent with BOTH
rem "the driver never wrote it" and "the channel silently dropped it", and the
rem devnode state is what separated them.
rem
rem Order is otherwise unchanged and still load-bearing:
rem   1. drvload AppleSerial FIRST, so COM1 exists,
rem   2. prove the channel and record WHICH device name worked,
rem   3. hold a gate BEFORE AppleNvme is touched so a host-side ANS liveness
rem      sample separates cold-vs-warm from the failure teardown,
rem   4. only then drvload AppleNvme,
rem   5. emit the 744-byte AppleNvmeStartTelemetryV1 record from both publish
rem      targets.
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

echo AURORA_V8 read-only AppleNvme WinPE audit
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
echo mode_result=!ERRORLEVEL!
type "%OUT%\mode.txt"

rem Probe the channel instead of assuming a spelling. Whichever device name
rem accepts a write is recorded and used for the rest of the run; if none does,
rem COM stays empty and every emit degrades to console-only rather than
rem spraying "Incorrect function." and losing the evidence silently.
type nul >"%OUT%\probe.err"
call :probe "\\.\COM1"
if not defined COM call :probe "COM1"
if not defined COM call :probe "\\.\COM2"
type "%OUT%\probe.err"
if not defined COM (
    echo AURORA_V8_NO_COM_CHANNEL
) else (
    echo AURORA_V8_COM_CHANNEL=!COM!
)

call :emit "AURORA_V8_SERIAL_ONLINE serial_drvload=!SERIAL_RESULT! channel=!COM!"
call :dump "drvload-serial" "%OUT%\drvload-serial.txt"
call :dump "mode" "%OUT%\mode.txt"
call :dump "APPL8900" "%OUT%\APPL8900.txt"

rem ------------------------------------------------------------------
rem 2. Pre-ANS gate. Nothing in WinPE has touched the ANS coprocessor
rem    between these two markers, so a host-side `abg windows debug ans`
rem    taken here measures what Mu left at ExitBootServices -- not what
rem    AppleNvme's failure unwind left. PING is only a clock and WinPE has
rem    no configured network, so DISM's WIM header read is chained behind
rem    it as a second, network-independent one. If both collapse the gate
rem    is short and the driver's own *_entry samples remain primary.
rem ------------------------------------------------------------------
call :emit "AURORA_V8_PRE_ANS_GATE_OPEN"
ping.exe -n 21 127.0.0.1 >nul 2>&1
Dism.exe /Get-WimInfo /WimFile:"%STAGE%sources\boot.wim" >"%OUT%\wiminfo.txt" 2>&1
ping.exe -n 11 127.0.0.1 >nul 2>&1
call :emit "AURORA_V8_PRE_ANS_GATE_CLOSED"

rem ------------------------------------------------------------------
rem 3. AppleNvme.
rem ------------------------------------------------------------------
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V8_NVME_DRVLOAD result=!NVME_RESULT!"
call :dump "drvload-nvme" "%OUT%\drvload-nvme.txt"

pnputil.exe /scan-devices >"%OUT%\scan-nvme.txt" 2>&1
pnputil.exe /enum-devices /instanceid "ACPI\NTAS2003\0" /drivers /properties >"%OUT%\NTAS2003.txt" 2>&1
call :dump "NTAS2003" "%OUT%\NTAS2003.txt"

rem ------------------------------------------------------------------
rem 4. The telemetry record, from BOTH publish targets. This is the whole
rem    point of the run: 744 bytes, signature "ANSR", decoded host-side
rem    from AppleNvmeStartTelemetry.layout.json.
rem ------------------------------------------------------------------
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\AppleNvmeSart3" /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-service.txt" 2>&1
call :dump "TELEMETRY-SERVICE" "%OUT%\telemetry-service.txt"
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-e325-11ce-bfc1-08002be10318}" /s /v AppleNvmeStartTelemetryV1 >"%OUT%\telemetry-class.txt" 2>&1
call :dump "TELEMETRY-CLASS" "%OUT%\telemetry-class.txt"
reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\AppleNvmeSart3" >"%OUT%\service-key.txt" 2>&1
call :dump "SERVICE-KEY" "%OUT%\service-key.txt"

rem ------------------------------------------------------------------
rem 5. Device and storage inventory.
rem ------------------------------------------------------------------
pnputil.exe /enum-devices >"%OUT%\enum-devices.txt" 2>&1
find.exe /i "NTAS" <"%OUT%\enum-devices.txt" >"%OUT%\enum-ntas.txt" 2>&1
call :dump "ENUM-NTAS" "%OUT%\enum-ntas.txt"

(
    echo rescan
    echo list disk
    echo list volume
) >"%OUT%\inventory.diskpart"
diskpart.exe /s "%OUT%\inventory.diskpart" >"%OUT%\storage-inventory.txt" 2>&1
call :dump "DISKPART" "%OUT%\storage-inventory.txt"

call :emit "AURORA_V8_END nvme_drvload=!NVME_RESULT! serial_drvload=!SERIAL_RESULT!"

rem Re-emit the decisive record last so a host that only caught the tail of the
rem stream still has it.
call :dump "TELEMETRY-SERVICE-REPEAT" "%OUT%\telemetry-service.txt"
call :emit "AURORA_V8_DONE"
goto shell

:missing_nvme
echo STOP: appended AppleNvme audit package is incomplete.
goto shell

:missing_serial
echo STOP: appended AppleSerial package is incomplete.
goto shell

rem ---- helpers -----------------------------------------------------
rem `>` opens the device and writes. `>>` would ask cmd to seek to end-of-file,
rem which a character device rejects with ERROR_INVALID_FUNCTION. Losing that
rem distinction cost the whole of v7.
rem
rem Two further cmd traps are avoided deliberately:
rem  * a failed redirection does NOT reliably set ERRORLEVEL, so the probe
rem    decides on whether cmd wrote anything to stderr, not on the exit code;
rem  * a redirection target is resolved when its LINE is parsed, so a guard and
rem    a `>%COM%` must never share a line -- an empty COM would be a parse error
rem    even on the branch that is not taken. Each redirect therefore lives on
rem    its own line behind an earlier `goto`.
:probe
(echo AURORA_V8_PROBE %~1) 2>"%OUT%\probe.err" >%~1
for %%s in ("%OUT%\probe.err") do if %%~zs EQU 0 set "COM=%~1"
goto :eof

:emit
echo %~1
if not defined COM goto :eof
call :emitcom "%~1"
goto :eof

:emitcom
(echo %~1)>%COM% 2>nul
goto :eof

:dump
call :emit "----- BEGIN %~1"
type "%~2"
call :dumpcom "%~2"
call :emit "----- END %~1"
goto :eof

:dumpcom
if not defined COM goto :eof
(type "%~1")>%COM% 2>nul
goto :eof

:shell
echo Read-only audit complete. No internal-storage write command is embedded.
cmd.exe
exit /b 0
