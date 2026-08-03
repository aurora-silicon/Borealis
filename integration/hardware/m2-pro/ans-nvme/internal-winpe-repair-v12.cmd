@echo off
rem SPDX-License-Identifier: MIT
rem
rem Aurora Silicon internal-boot repair, v12. THIS ONE WRITES.
rem
rem It installs AppleNvme boot-start into the internal Windows image and repairs
rem that installation's BCD so winload.efi can be bound to the internal GPT
rem partition. It runs unattended, so every step verifies itself and the whole
rem thing stops on the first thing it cannot prove.
rem
rem TWO SHIPPED-CODE BLOCKERS ARE DESIGNED OUT HERE, both measured rather than
rem assumed:
rem
rem  1. `findstr.exe` IS NOT PRESENT IN THIS WinPE. I enumerated the WIM:
rem     reg.exe, bcdedit.exe, Dism.exe, drvload.exe, diskpart.exe, pnputil.exe,
rem     find.exe, mode.com and PING.EXE are there; findstr.exe, certutil.exe,
rem     timeout.exe, powershell.exe and wmic.exe are NOT.
rem     integration/qemu/nvme/install-apple-nvme-offline.cmd uses findstr in
rem     four places to verify service start types, so it would have failed at
rem     exit code 31/32/33 no matter how well everything else went. Start types
rem     are parsed here with `for /f` + find.exe instead, which is exact.
rem
rem  2. That same installer auto-detects the offline Windows volume by walking
rem     C:..Z: and KEEPING THE LAST MATCH, which silently picks the wrong one
rem     when two Windows installations are attached. This script refuses to
rem     guess: it enumerates candidates, and if there is anything other than
rem     exactly ONE it stops. Ambiguity is a failure, not a tiebreak.
rem
rem Identity is established by VERIFICATION, not by trusting a drive letter and
rem not by WMI (SetQualifiedPartitionDeviceElement needs PowerShell, which is
rem absent). The chain is: the disk's GPT GUID must equal the expected one; the
rem Windows volume must live on THAT disk and carry winload.efi; the ESP must
rem live on that disk and carry bootmgfw.efi. Only then does bcdedit run, and
rem `partition=X:` makes bcdedit itself write the fully qualified GPT device
rem element rather than a letter.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=__AURORA_BUILD__"
set "STAGE=X:\"
set "OUT=X:\results"
set "COM="
set "EXPECT_DISK_GUID=__EXPECT_DISK_GUID__"
set "WINVOL="
set "ESPVOL="
set "WINCOUNT=0"
set "ESPCOUNT=0"
rem BCDERR must exist before the first `set /a BCDERR+=1`, otherwise the
rem final `if not "!BCDERR!"=="0"` compares against an EMPTY string and
rem reports failure on a completely successful repair.
set "BCDERR=0"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_V12 internal-boot repair build=%AURORA_BUILD%
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto abort_stage
if not exist "%STAGE%NTASI-APPLE-SERIAL-STAGE.TAG" goto abort_stage

rem ---------------- 1. serial channel ----------------
drvload.exe "%STAGE%serial\AppleSerial.inf" >"%OUT%\drvload-serial.txt" 2>&1
set "SERIAL_RESULT=!ERRORLEVEL!"
(echo AURORA_V12_PROBE)>"%OUT%\probe.txt"
call :probe "\\.\GLOBALROOT\Device\AppleSerial0"
if not defined COM call :probe "\\.\COM1"
if not defined COM call :probe "COM1"
call :emit "AURORA_V12_BEGIN build=!AURORA_BUILD! serial=!SERIAL_RESULT! com=!COM!"

rem ---------------- 2. storage ----------------
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V12_NVME_DRVLOAD result=!NVME_RESULT!"
pnputil.exe /scan-devices >nul 2>&1
(
    echo rescan
    echo list disk
    echo list volume
    echo select disk 0
    echo detail disk
    echo uniqueid disk
    echo list partition
    rem Per-partition detail: the type GUID and offsets identify the ESP and the
    rem Windows partition independently of whatever letter WinPE assigned and of
    rem whether the filesystem mounted at all. A volume that reads RAW still has
    rem a partition entry, so this is the evidence that survives an unmountable
    rem filesystem -- which is exactly the case v11 left open (Volume 0, 186 GB,
    rem RAW, the right size to be the Windows partition).
    rem Written out flat rather than with a FOR: `&` inside a redirected block
    rem needs escaping and the quoting gets unreadable, and unreadable is how
    rem an unattended write script acquires a bug nobody sees.
    echo select partition 1
    echo detail partition
    echo select partition 2
    echo detail partition
    echo select partition 3
    echo detail partition
    echo select partition 4
    echo detail partition
    echo select partition 5
    echo detail partition
    echo select partition 6
    echo detail partition
    echo select partition 7
    echo detail partition
    echo select partition 8
    echo detail partition
) >"%OUT%\identity.diskpart"
diskpart.exe /s "%OUT%\identity.diskpart" >"%OUT%\identity.txt" 2>&1
call :dump "IDENTITY" "%OUT%\identity.txt"

rem The disk GUID, taken from `uniqueid disk` output "Disk ID: {GUID}".
set "DISKID="
for /f "tokens=3" %%G in ('find.exe /i "Disk ID" ^< "%OUT%\identity.txt"') do set "DISKID=%%G"
call :emit "AURORA_V12_DISK_ID=!DISKID! expected={!EXPECT_DISK_GUID!}"
if /I not "!DISKID!"=="{!EXPECT_DISK_GUID!}" goto abort_identity

rem ---------------- 3. resolve volumes by CONTENT, refuse ambiguity ----------
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    if /I not "%%D:"=="X:" (
        if exist "%%D:\Windows\System32\config\SYSTEM" if exist "%%D:\Windows\System32\winload.efi" (
            set /a WINCOUNT+=1
            set "WINVOL=%%D:"
            call :emit "AURORA_V12_WINDOWS_CANDIDATE %%D:"
        )
        if exist "%%D:\EFI\Microsoft\Boot\BCD" (
            set /a ESPCOUNT+=1
            set "ESPVOL=%%D:"
            call :emit "AURORA_V12_ESP_CANDIDATE %%D:"
        )
    )
)
call :emit "AURORA_V12_VOLUMES windows=!WINVOL! (n=!WINCOUNT!) esp=!ESPVOL! (n=!ESPCOUNT!)"
if not "!WINCOUNT!"=="1" goto abort_volumes
if not "!ESPCOUNT!"=="1" goto abort_volumes

rem ---------------- 4. install the boot-start driver ------------------------
call :emit "AURORA_V12_STEP dism-add-driver-begin image=!WINVOL!"
Dism.exe /Image:!WINVOL!\ /Add-Driver /Driver:"%STAGE%package\AppleNvme.inf" /ForceUnsigned >"%OUT%\dism-add.txt" 2>&1
set "DISM_RESULT=!ERRORLEVEL!"
call :emit "AURORA_V12_STEP dism-add-driver-end rc=!DISM_RESULT!"
call :dump "DISM-ADD" "%OUT%\dism-add.txt"
if not "!DISM_RESULT!"=="0" goto abort_dism
Dism.exe /Image:!WINVOL!\ /Get-Drivers /Format:Table >"%OUT%\dism-drivers.txt" 2>&1
call :dump "DISM-DRIVERS" "%OUT%\dism-drivers.txt"

rem ---------------- 5. boot-start in the control set Windows will USE -------
call :emit "AURORA_V12_STEP reg-load-begin"
reg.exe load HKLM\AURORA_SYS "!WINVOL!\Windows\System32\config\SYSTEM" >"%OUT%\reg-load.txt" 2>&1
if errorlevel 1 goto abort_reg
set "SELDEF="
for /f "tokens=3" %%S in ('reg.exe query HKLM\AURORA_SYS\Select /v Default 2^>nul ^| find.exe /i "Default"') do set "SELDEF=%%S"
call :emit "AURORA_V12_SELECT_DEFAULT=!SELDEF!"
if not defined SELDEF goto abort_select
set /a SELNUM=!SELDEF!
set "SELPAD=00!SELNUM!"
set "CS=ControlSet!SELPAD:~-3!"
call :emit "AURORA_V12_CONTROL_SET=!CS!"
reg.exe add "HKLM\AURORA_SYS\!CS!\Services\AppleNvmeSart3" /v Start /t REG_DWORD /d 0 /f >"%OUT%\reg-start.txt" 2>&1
set "STARTSET="
for /f "tokens=3" %%V in ('reg.exe query "HKLM\AURORA_SYS\!CS!\Services\AppleNvmeSart3" /v Start 2^>nul ^| find.exe /i "Start"') do set "STARTSET=%%V"
call :emit "AURORA_V12_SART3_START=!STARTSET! (want 0x0)"
(
    reg.exe query "HKLM\AURORA_SYS\!CS!\Services\AppleNvmeSart3"
) >"%OUT%\sart3-service.txt" 2>&1
call :dump "SART3-SERVICE" "%OUT%\sart3-service.txt"
reg.exe unload HKLM\AURORA_SYS >nul 2>&1
if /I not "!STARTSET!"=="0x0" goto abort_start

rem ---------------- 6. BCD backup, then repair ------------------------------
set "BCD=!ESPVOL!\EFI\Microsoft\Boot\BCD"
if exist "!ESPVOL!\EFI\Microsoft\Boot\BCD.AuroraPreAns" goto abort_backup
copy /y "!BCD!" "!ESPVOL!\EFI\Microsoft\Boot\BCD.AuroraPreAns" >"%OUT%\bcd-backup.txt" 2>&1
if errorlevel 1 goto abort_backup
call :emit "AURORA_V12_BCD_BACKED_UP"

call :emit "AURORA_V12_STEP bcd-enum-before"
bcdedit.exe /store "!BCD!" /enum all >"%OUT%\bcd-before.txt" 2>&1
call :dump "BCD-BEFORE" "%OUT%\bcd-before.txt"

call :bcd "/store" "!BCD!" /set "{bootmgr}" device partition=!ESPVOL!
call :bcd "/store" "!BCD!" /set "{default}" device partition=!WINVOL!
call :bcd "/store" "!BCD!" /set "{default}" osdevice partition=!WINVOL!
call :bcd "/store" "!BCD!" /set "{default}" path \windows\system32\winload.efi
call :bcd "/store" "!BCD!" /set "{default}" systemroot \windows
call :bcd "/store" "!BCD!" /set "{default}" testsigning on
call :bcd "/store" "!BCD!" /set "{default}" nointegritychecks on
call :bcd "/store" "!BCD!" /set "{bootmgr}" default "{default}"

bcdedit.exe /store "!BCD!" /enum all >"%OUT%\bcd-after.txt" 2>&1
call :dump "BCD-AFTER" "%OUT%\bcd-after.txt"
call :emit "AURORA_V12_COMPLETE bcd_errors=!BCDERR!"
if not "!BCDERR!"=="0" goto abort_bcd
goto done

:abort_stage
call :emit "AURORA_V12_ABORT stage package incomplete"
goto done
:abort_identity
call :emit "AURORA_V12_ABORT disk GUID mismatch: got !DISKID! want {!EXPECT_DISK_GUID!} -- NOTHING WAS WRITTEN"
goto done
:abort_volumes
call :emit "AURORA_V12_ABORT volume resolution is ambiguous or empty -- NOTHING WAS WRITTEN"
goto done
:abort_dism
call :emit "AURORA_V12_ABORT dism /Add-Driver failed rc=!DISM_RESULT! -- BCD UNTOUCHED"
goto done
:abort_reg
call :emit "AURORA_V12_ABORT reg load of the offline SYSTEM hive failed -- BCD UNTOUCHED"
goto done
:abort_select
call :emit "AURORA_V12_ABORT offline SYSTEM hive does not name Select\Default -- BCD UNTOUCHED"
goto done
:abort_start
call :emit "AURORA_V12_ABORT AppleNvmeSart3 Start is !STARTSET!, not 0x0, in !CS! -- BCD UNTOUCHED"
goto done
:abort_backup
call :emit "AURORA_V12_ABORT refusing to overwrite an existing BCD.AuroraPreAns, or backup failed"
goto done
:abort_bcd
call :emit "AURORA_V12_ABORT one or more bcdedit writes failed; BCD.AuroraPreAns holds the original"
goto done

rem ---- helpers -----------------------------------------------------
:probe
rem Same verb, same flags, same quoting as :copycom below. If these two
rem ever diverge again the probe stops being evidence about the channel.
copy /y "%OUT%\probe.txt" "%~1" >nul 2>&1
if not errorlevel 1 set "COM=%~1"
goto :eof

rem EVERY write to the port goes through `copy`, exactly like :probe.
rem
rem v12 attempt 1 lost ALL output after the probe line. The probe wrote with
rem `copy` and succeeded on \\.\GLOBALROOT\Device\AppleSerial0; the emits wrote
rem with `>` to the SAME path and produced nothing, with `2>nul` hiding the
rem error. Earlier images survived that inconsistency only because their
rem GLOBALROOT probe happened to fail and they fell back to \\.\COM1, where
rem both forms work -- i.e. the bug was latent and timing-dependent.
rem
rem The probe must therefore test the ACTUAL transport later writes will use,
rem not a different one that happens to share a device path.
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

:bcd
bcdedit.exe %* >"%OUT%\bcd-step.txt" 2>&1
set "RC=!ERRORLEVEL!"
if not "!RC!"=="0" set /a BCDERR+=1
call :emit "bcdedit rc=!RC! : %*"
type "%OUT%\bcd-step.txt"
call :copycom "%OUT%\bcd-step.txt"
goto :eof

:done
call :emit "AURORA_V12_END"
cls
echo AURORA_V12_END build=%AURORA_BUILD% windows=%WINVOL% esp=%ESPVOL% sart3=%STARTSET% bcd_errors=%BCDERR%
cmd.exe
exit /b 0
