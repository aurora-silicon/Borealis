@echo off
rem SPDX-License-Identifier: MIT
rem
rem Aurora Silicon READ-VERIFICATION action. THIS ONE WRITES NOTHING.
rem
rem Mandated by READ_VERIFY_GATE.md after the v12 incident: no image may write a
rem single byte to internal storage until every partition has been read back and
rem positively identified by content. This action is that measurement and
rem nothing else.
rem
rem WHAT IS DELIBERATELY ABSENT, and why:
rem   * no Dism /Add-Driver          -- writes into the offline Windows image
rem   * no reg load / reg add        -- writes the offline SYSTEM hive
rem   * no bcdedit /store /set       -- writes the internal ESP's BCD
rem   * no copy/del/mkdir to any letter other than X:  -- X: is the RAM disk
rem   * no C:..Z: `if exist` walk    -- v13 died inside exactly that loop, and
rem                                     the gate does not need drive letters:
rem                                     it resolves the disk by GPT GUID
rem The build script REFUSES to package this file if any of those appear in it,
rem so the guarantee is enforced by the builder rather than promised in a
rem comment.
rem
rem THE LOG CHANNEL. v12 lost its entire log because the probe wrote with `copy`
rem and the emits wrote with `>`; `>` to \\.\GLOBALROOT\Device\AppleSerial0
rem silently produces nothing, and `2>nul` hid the error. The fix here is
rem structural, not a convention: there is exactly ONE routine that touches the
rem port, `:send`, and the probe and every emit both call it. They cannot use
rem different verbs because there is only one verb, in one place. The build
rem script additionally rejects any `>` redirect aimed at a device path.
rem
rem The gate executable opens the same port itself and reports the result of
rem that open on its first line, so its output does not depend on this script's
rem probe being right either.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=__AURORA_BUILD__"
set "STAGE=X:\"
set "OUT=X:\results"
set "COM="
set "EXPECT_DISK_GUID=__EXPECT_DISK_GUID__"
set "GATERC=none"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_V14_READGATE build=%AURORA_BUILD%
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto abort_stage
if not exist "%STAGE%NTASI-APPLE-SERIAL-STAGE.TAG" goto abort_stage
if not exist "%STAGE%readgate\aurora-readgate.exe" goto abort_stage

rem ---------------- 1. serial channel ----------------
drvload.exe "%STAGE%serial\AppleSerial.inf" >"%OUT%\drvload-serial.txt" 2>&1
set "SERIAL_RESULT=!ERRORLEVEL!"
call :probe "\\.\GLOBALROOT\Device\AppleSerial0"
if not defined COM call :probe "\\.\COM1"
if not defined COM call :probe "COM1"
call :emit "AURORA_V14_BEGIN build=!AURORA_BUILD! serial=!SERIAL_RESULT! com=!COM!"

rem ---------------- 2. storage driver ----------------
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V14_NVME_DRVLOAD result=!NVME_RESULT!"
pnputil.exe /scan-devices >nul 2>&1

rem ---------------- 3. THE GATE ----------------
rem Run first, before anything else that could hang or reset the guest. v13
rem produced a perfect identity dump and then died before its next step; the
rem decisive measurement goes first so the same thing cannot cost us again.
rem
rem Output reaches the host twice on purpose: the executable writes each line
rem straight to the port as it produces it (so a mid-run reset cannot swallow
rem the verdict), and the redirected copy is sent afterwards (so a failure to
rem open the port inside the executable does not lose everything). Duplicated
rem evidence is cheap; lost evidence cost us a whole run.
rem SURVEY FIRST, THEN GATE. Both are read-only.
rem
rem The survey applies no expected layout, so it works on a disk we have no pin
rem for -- which is the situation immediately after a repartition. It is what
rem produces the measurement the pin is regenerated from, and it cannot fail
rem because the layout changed.
rem
rem The gate runs afterwards and WILL report LAYOUT-IDENTITY until the pin is
rem regenerated. That is the correct, expected result on a repartitioned disk,
rem not a defect: a gate that passed on a disk it was not built for would be
rem the defect. Running both in one boot means a single hardware run yields
rem the new measurement AND confirmation that the old pin no longer applies.
call :emit "AURORA_V14_SURVEY_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --survey >"%OUT%\survey.txt" 2>&1
set "SURVEYRC=!ERRORLEVEL!"
call :send "%OUT%\survey.txt"
call :emit "AURORA_V14_SURVEY_RC=!SURVEYRC!"

call :emit "AURORA_V14_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" >"%OUT%\gate.txt" 2>&1
set "GATERC=!ERRORLEVEL!"
call :send "%OUT%\gate.txt"
call :emit "AURORA_V14_GATE_RC=!GATERC!  (0=PASS 1=FAIL 2=READS-OK-BUT-UNMOUNTABLE)"

rem ---------------- 4. read-only cross reference ----------------
rem diskpart is used ONLY with commands that report. `rescan`, `list`, `detail`
rem and `uniqueid` do not modify the disk. There is no `create`, `delete`,
rem `format`, `assign`, `active`, `clean`, `convert` or `set id` anywhere here,
rem and the build script rejects the file if one appears.
(
    echo rescan
    echo list disk
    echo list volume
    echo select disk 0
    echo detail disk
    echo uniqueid disk
    echo list partition
) >"%OUT%\identity.diskpart"
diskpart.exe /s "%OUT%\identity.diskpart" >"%OUT%\identity.txt" 2>&1
call :emit "----- BEGIN IDENTITY"
call :send "%OUT%\identity.txt"
call :emit "----- END IDENTITY"

rem `select disk 0` above is a GUESS: diskpart cannot select by GUID, so the
rem index is assumed. The gate does not share that assumption -- it scans
rem PhysicalDrive0..7 and resolves the disk by GPT GUID -- but this dump would
rem silently describe a DIFFERENT disk if the ANS device were not index 0, and
rem two adjacent reports about two different disks is how a reader is misled.
rem So the assumption is asserted rather than left implicit.
set "DUMPID="
for /f "tokens=3" %%G in ('find.exe /i "Disk ID" ^< "%OUT%\identity.txt"') do set "DUMPID=%%G"
if /I "!DUMPID!"=="{!EXPECT_DISK_GUID!}" (
    call :emit "AURORA_V14_DISKPART_DISK_ID=!DUMPID! MATCHES the expected disk"
) else (
    call :emit "AURORA_V14_DISKPART_DISK_ID=!DUMPID! DOES NOT MATCH {!EXPECT_DISK_GUID!} -- the diskpart dump above describes a DIFFERENT disk than the gate examined; read the gate's own scan lines, not this dump"
)

goto done

:abort_stage
call :emit "AURORA_V14_ABORT stage incomplete -- NOTHING READ, NOTHING WRITTEN"
goto done

rem ---- helpers -----------------------------------------------------
rem :send is the ONLY place in this file that writes to the port.
:send
if not defined COM goto :eof
copy /y "%~1" "%COM%" >nul 2>&1
goto :eof

rem The probe writes through :send, so it proves the exact code path every
rem later emit uses. If :send is ever changed, the probe changes with it.
:probe
set "COM=%~1"
(echo AURORA_V14_PROBE %~1)>"%OUT%\line.txt"
call :send "%OUT%\line.txt"
if errorlevel 1 set "COM="
goto :eof

:emit
echo %~1
if not defined COM goto :eof
(echo %~1)>"%OUT%\line.txt"
call :send "%OUT%\line.txt"
goto :eof

:done
call :emit "AURORA_V14_END build=!AURORA_BUILD! gate_rc=!GATERC!"
cls
echo AURORA_V14_END build=%AURORA_BUILD% gate_rc=%GATERC%
echo 0=PASS 1=FAIL 2=READS-OK-BUT-UNMOUNTABLE
echo NOTHING WAS WRITTEN TO INTERNAL STORAGE.
cmd.exe
exit /b 0
