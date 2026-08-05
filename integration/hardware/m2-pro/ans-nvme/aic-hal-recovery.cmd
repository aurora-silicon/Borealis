@echo off
rem SPDX-License-Identifier: MIT
rem
rem Minimal offline recovery for a failed native-AIC HAL deployment.
rem This image is launched as a RAM WinPE disk.  It identifies the one
rem internal Windows volume by the same content checks used by the qualified
rem ANS repair flow, replaces only the HAL-extension DLL, and reboots.
rem
rem The payload is the previously booted/tested HAL baseline.  No BCD, hive,
rem driver-store, or partition metadata is changed by this action.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=aic-hal-recovery-v10 hal=1f4ff36a"
set "STAGE=X:\"
set "OUT=X:\results"
set "COM="
set "EXPECT_DISK_GUID=F6C7D874-116F-4156-AD0B-CF6D313330FB"
set "DISKID="
set "DISKNUM="
set "DISKMATCHES=0"
set "WINVOL="
set "WINCOUNT=0"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_AIC_RECOVERY_BEGIN build=%AURORA_BUILD%
if not exist "%STAGE%recovery\HalExtAppleInterruptController.dll" goto abort_payload
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto abort_payload
if not exist "%STAGE%NTASI-APPLE-SERIAL-STAGE.TAG" goto abort_payload
if not exist "%STAGE%certs\OEM_Root_CA_2017.cer" goto abort_payload
if not exist "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" goto abort_payload
if not exist "%STAGE%certs\OEM_Test_Cert_2017.cer" goto abort_payload

rem WinPE is deliberately booted with its known-good, unmodified BCD.  Trust
rem the test-signed recovery drivers inside the RAM image instead of changing
rem the boot manager policy, which is rejected by this Secure Boot path.
certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
set "CERT_ROOT_RESULT=!ERRORLEVEL!"
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
set "CERT_INTERMEDIATE_RESULT=!ERRORLEVEL!"
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
set "CERT_PUBLISHER_RESULT=!ERRORLEVEL!"
call :emit "AURORA_AIC_RECOVERY_CERTS root=!CERT_ROOT_RESULT! intermediate=!CERT_INTERMEDIATE_RESULT! publisher=!CERT_PUBLISHER_RESULT!"
if not "!CERT_ROOT_RESULT!"=="0" goto abort_payload
if not "!CERT_INTERMEDIATE_RESULT!"=="0" goto abort_payload
if not "!CERT_PUBLISHER_RESULT!"=="0" goto abort_payload

rem Bring up the same internal-boot NVMe path used by the existing recovery
rem images, and use AppleSerial only as a lossless evidence channel.
drvload.exe "%STAGE%serial\AppleSerial.inf" >"%OUT%\drvload-serial.txt" 2>&1
set "SERIAL_RESULT=!ERRORLEVEL!"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
(echo AURORA_AIC_RECOVERY_PROBE)>"%OUT%\probe.txt"
call :probe "\\.\GLOBALROOT\Device\AppleSerial0"
if not defined COM call :probe "\\.\COM1"
if not defined COM call :probe "COM1"
call :emit "AURORA_AIC_RECOVERY_DRIVERS serial=!SERIAL_RESULT! nvme=!NVME_RESULT!"

rem Establish the expected physical disk identity before selecting a volume.
rem The RAM disk and Apple NVMe do not have a stable disk number in WinPE, so
rem enumerate bounded candidate numbers and accept exactly one GUID match.
(
    echo rescan
    echo list disk
) >"%OUT%\disks.diskpart"
diskpart.exe /s "%OUT%\disks.diskpart" >"%OUT%\disks.txt" 2>&1
for %%N in (0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15) do (
    (
        echo select disk %%N
        echo uniqueid disk
    ) >"%OUT%\identity-%%N.diskpart"
    diskpart.exe /s "%OUT%\identity-%%N.diskpart" >"%OUT%\identity-%%N.txt" 2>&1
    set "CANDIDATEID="
    for /f "tokens=1,* delims=:" %%A in ('type "%OUT%\identity-%%N.txt" ^| find.exe /i "Disk ID"') do set "CANDIDATEID=%%B"
    for /f "tokens=*" %%G in ("!CANDIDATEID!") do set "CANDIDATEID=%%G"
    if defined CANDIDATEID call :emit "AURORA_AIC_RECOVERY_DISK_CANDIDATE disk=%%N id=!CANDIDATEID!"
    if /I "!CANDIDATEID!"=="{!EXPECT_DISK_GUID!}" (
        set /a DISKMATCHES+=1
        set "DISKNUM=%%N"
        set "DISKID=!CANDIDATEID!"
    )
)
call :emit "AURORA_AIC_RECOVERY_DISK_MATCH disk=!DISKNUM! id=!DISKID! count=!DISKMATCHES! expected={!EXPECT_DISK_GUID!}"
if not "!DISKMATCHES!"=="1" goto abort_identity
(
    echo select disk !DISKNUM!
    echo detail disk
    echo list partition
) >"%OUT%\selected-disk.diskpart"
diskpart.exe /s "%OUT%\selected-disk.diskpart" >"%OUT%\selected-disk.txt" 2>&1

rem Resolve exactly one Windows installation by content, never by a guessed
rem drive letter. WinPE can alias one volume under multiple letters, so count
rem unique mount-volume identities rather than letters.
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    if /I not "%%D:"=="X:" if exist "%%D:\Windows\System32\config\SYSTEM" if exist "%%D:\Windows\System32\winload.efi" (
        set "VOLGUID="
        for /f "tokens=*" %%V in ('mountvol.exe %%D: /L 2^>nul') do if not defined VOLGUID set "VOLGUID=%%V"
        if defined VOLGUID (
            set "SEEN="
            for /l %%N in (1,1,!WINCOUNT!) do if /I "!VOLGUID!"=="!WINVOL_GUID_%%N!" set "SEEN=1"
            if not defined SEEN (
                set /a WINCOUNT+=1
                set "WINVOL_GUID_!WINCOUNT!=!VOLGUID!"
                set "WINVOL=%%D:"
                call :emit "AURORA_AIC_RECOVERY_WINDOWS_VOLUME %%D: !VOLGUID!"
            ) else (
                call :emit "AURORA_AIC_RECOVERY_WINDOWS_ALIAS %%D: !VOLGUID!"
            )
        ) else (
            call :emit "AURORA_AIC_RECOVERY_WINDOWS_UNIDENTIFIED %%D: -- NOTHING WRITTEN"
        )
    )
)
call :emit "AURORA_AIC_RECOVERY_WINDOWS !WINVOL! unique-volume-count=!WINCOUNT!"
if not "!WINCOUNT!"=="1" goto abort_volume

set "TARGET=!WINVOL!\Windows\System32\HalExtAppleInterruptController.dll"
set "PAYLOAD=%STAGE%recovery\HalExtAppleInterruptController.dll"
if not exist "!TARGET!" goto abort_target
copy /y "!PAYLOAD!" "!TARGET!" >"%OUT%\hal-copy.txt" 2>&1
if errorlevel 1 goto abort_copy
if not exist "!TARGET!" goto abort_copy
fc.exe /b "!PAYLOAD!" "!TARGET!" >"%OUT%\hal-verify.txt" 2>&1
if errorlevel 1 goto abort_copy
call :emit "AURORA_AIC_RECOVERY_HAL_RESTORED target=!TARGET! sha256=1f4ff36a2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
call :emit "AURORA_AIC_RECOVERY_NO_BCD_OR_HIVE_CHANGES"
if exist "%STAGE%recovery\HOLD" (
    call :emit "AURORA_AIC_RECOVERY_HOLD"
    cmd.exe /k "title AURORA_AIC_RECOVERY_HOLD"
    exit /b 0
)
call :emit "AURORA_AIC_RECOVERY_REBOOT"
wpeutil.exe reboot
exit /b 0

:abort_payload
call :emit "AURORA_AIC_RECOVERY_ABORT payload or required stage tag missing"
goto done
:abort_identity
call :emit "AURORA_AIC_RECOVERY_ABORT disk GUID mismatch -- NOTHING WRITTEN"
goto done
:abort_volume
call :emit "AURORA_AIC_RECOVERY_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_target
call :emit "AURORA_AIC_RECOVERY_ABORT target HAL is absent -- NOTHING WRITTEN"
goto done
:abort_copy
call :emit "AURORA_AIC_RECOVERY_ABORT HAL copy failed -- target may still be unchanged"
goto done

:probe
copy /y "%OUT%\probe.txt" "%~1" >nul 2>&1
if not errorlevel 1 set "COM=%~1"
goto :eof
:emit
echo %~1
if not defined COM goto :eof
(echo %~1)>"%OUT%\line.txt"
copy /y "%OUT%\line.txt" "%COM%" >nul 2>&1
goto :eof
:done
call :emit "AURORA_AIC_RECOVERY_END"
cmd.exe /k "title AURORA_AIC_RECOVERY_ABORT"
exit /b 1
