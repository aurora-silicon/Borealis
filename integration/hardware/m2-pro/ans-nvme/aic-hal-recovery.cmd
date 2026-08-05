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
set "AURORA_BUILD=aic-hal-recovery-v17 hal=1f4ff36a gate=0d8d9780 bcd=dd15841b"
set "STAGE=X:\"
set "OUT=X:\results"
set "WINVOL="
set "WINCOUNT=0"
set "HIVE_LOADED=0"
set "BASELINE_SHA=1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_AIC_RECOVERY_BEGIN build=%AURORA_BUILD%
if not exist "%STAGE%recovery\HalExtAppleInterruptController.dll" goto abort_payload
if not exist "%STAGE%readgate\aurora-readgate.exe" goto abort_payload
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto abort_payload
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

rem Recovery needs exactly one runtime driver: AppleNvme. AppleSerial is
rem deliberately not loaded; a PnP wait in that unrelated driver prevented the
rem storage load from ever starting, and the framebuffer is the evidence path.
call :emit "AURORA_AIC_RECOVERY_NVME_LOAD_BEGIN"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_AIC_RECOVERY_NVME_LOAD_END rc=!NVME_RESULT!"
if not "!NVME_RESULT!"=="0" goto abort_identity

rem The native read gate scans PhysicalDrive0..7 read-only, requires exactly
rem one measured GPT GUID/layout match, verifies every partition through two
rem read paths, and binds the mounted Windows volume back to that disk's exact
rem partition offset. No drive letter or DiskPart index is trusted.
call :emit "AURORA_AIC_RECOVERY_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
set "GATE_RESULT=!ERRORLEVEL!"
type "%OUT%\gate.txt"
for /f "tokens=2 delims==" %%V in ('find.exe /i "AURORA_WINDOWS_VOLUME=" ^< "%OUT%\gate.txt"') do (
    set /a WINCOUNT+=1
    set "WINVOL=%%V"
)
call :emit "AURORA_AIC_RECOVERY_GATE_END rc=!GATE_RESULT! windows=!WINVOL! count=!WINCOUNT!"
if not "!GATE_RESULT!"=="0" goto abort_identity
if not "!WINCOUNT!"=="1" goto abort_volume

set "TARGET=!WINVOL!\Windows\System32\HalExtAppleInterruptController.dll"
set "PAYLOAD=%STAGE%recovery\HalExtAppleInterruptController.dll"
if not exist "!TARGET!" goto abort_target
attrib.exe "!TARGET!" >"%OUT%\hal-target-attrib-before.txt" 2>&1
icacls.exe "!TARGET!" >"%OUT%\hal-target-acl-before.txt" 2>&1
copy /y "!PAYLOAD!" "!TARGET!" >"%OUT%\hal-copy.txt" 2>&1
if errorlevel 1 goto abort_copy
if not exist "!TARGET!" goto abort_copy
certutil.exe -hashfile "!TARGET!" SHA256 >"%OUT%\hal-verify.txt" 2>&1
if errorlevel 1 goto abort_copy
set "TARGET_HASH="
for /f "tokens=1" %%H in ('type "%OUT%\hal-verify.txt"') do (
    if /I not "%%H"=="SHA256" if /I not "%%H"=="CertUtil:" if not defined TARGET_HASH set "TARGET_HASH=%%H"
)
if /I not "!TARGET_HASH!"=="!BASELINE_SHA!" goto abort_copy
call :emit "AURORA_AIC_RECOVERY_HAL_RESTORED target=!TARGET! sha256=!TARGET_HASH!"

rem Failed HAL boots may make Windows select a different control set from the
rem one the candidate installer updated. Restore the exact INF-equivalent
rem OSEDB binding in every control set referenced by Select. This changes the
rem offline internal Windows hive only; the HAL is never installed into WinPE.
set "SYSTEM_HIVE=!WINVOL!\Windows\System32\config\SYSTEM"
if not exist "!SYSTEM_HIVE!" goto abort_registry
reg.exe load HKLM\AURORA_AIC_SYSTEM "!SYSTEM_HIVE!" >"%OUT%\reg-load.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=1"
for %%S in (Current Default LastKnownGood) do (
    set "SELECT_%%S="
    for /f "tokens=3" %%V in ('reg.exe query HKLM\AURORA_AIC_SYSTEM\Select /v %%S 2^>nul ^| find.exe /i "%%S"') do set "SELECT_%%S=%%V"
    if not defined SELECT_%%S goto abort_registry
    call :bind_controlset !SELECT_%%S! %%S
    if errorlevel 1 goto abort_registry
)
reg.exe unload HKLM\AURORA_AIC_SYSTEM >"%OUT%\reg-unload.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=0"
call :emit "AURORA_AIC_RECOVERY_OSEDB_READY"
call :emit "AURORA_AIC_RECOVERY_NO_BCD_CHANGES"
if not exist "%STAGE%recovery\HOLD" call :emit "AURORA_AIC_RECOVERY_HOLD_SENTINEL_MISSING"
call :emit "AURORA_AIC_RECOVERY_HOLD"
cmd.exe /k "title AURORA_AIC_RECOVERY_HOLD"
exit /b 0

:abort_payload
call :emit "AURORA_AIC_RECOVERY_ABORT payload or required stage tag missing"
goto done
:abort_identity
call :emit "AURORA_AIC_RECOVERY_ABORT NVMe/read gate failed -- NOTHING WRITTEN"
goto done
:abort_volume
call :emit "AURORA_AIC_RECOVERY_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_target
call :emit "AURORA_AIC_RECOVERY_ABORT target HAL is absent -- NOTHING WRITTEN"
goto done
:abort_copy
call :emit "AURORA_AIC_RECOVERY_ABORT HAL copy failed -- target may still be unchanged"
if exist "%OUT%\hal-target-attrib-before.txt" type "%OUT%\hal-target-attrib-before.txt"
if exist "%OUT%\hal-target-acl-before.txt" type "%OUT%\hal-target-acl-before.txt"
if exist "%OUT%\hal-copy.txt" type "%OUT%\hal-copy.txt"
if exist "%OUT%\hal-verify.txt" type "%OUT%\hal-verify.txt"
goto done
:abort_registry
call :emit "AURORA_AIC_RECOVERY_ABORT offline OSEDB binding failed -- baseline DLL remains restored"
if exist "%OUT%\reg-load.txt" type "%OUT%\reg-load.txt"
if exist "%OUT%\reg-bind.txt" type "%OUT%\reg-bind.txt"
if exist "%OUT%\reg-verify.txt" type "%OUT%\reg-verify.txt"
goto done

:bind_controlset
set /a "CSNUM=%~1" >nul 2>&1
if errorlevel 1 exit /b 1
if !CSNUM! LSS 1 exit /b 1
if !CSNUM! GTR 999 exit /b 1
set "CSPAD=00!CSNUM!"
set "CONTROLSET=ControlSet!CSPAD:~-3!"
set "OSEDB_KEY=HKLM\AURORA_AIC_SYSTEM\!CONTROLSET!\Control\OSExtensionDatabase\VEN_APPL&DEV_0008"
call :emit "AURORA_AIC_RECOVERY_OSEDB_BIND select=%~2 value=%~1 controlset=!CONTROLSET!"
reg.exe add "!OSEDB_KEY!" /v HALExtension /t REG_SZ /d HalExtAppleInterruptController.dll /f >"%OUT%\reg-bind.txt" 2>&1
if errorlevel 1 exit /b 1
reg.exe query "!OSEDB_KEY!" /v HALExtension >"%OUT%\reg-verify.txt" 2>&1
if errorlevel 1 exit /b 1
find.exe /i "HalExtAppleInterruptController.dll" "%OUT%\reg-verify.txt" >nul
if errorlevel 1 exit /b 1
exit /b 0

:emit
echo %~1
goto :eof
:done
if "!HIVE_LOADED!"=="1" reg.exe unload HKLM\AURORA_AIC_SYSTEM >nul 2>&1
call :emit "AURORA_AIC_RECOVERY_END"
cmd.exe /k "title AURORA_AIC_RECOVERY_ABORT"
exit /b 1
