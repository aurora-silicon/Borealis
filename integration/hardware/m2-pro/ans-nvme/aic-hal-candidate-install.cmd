@echo off
rem SPDX-License-Identifier: MIT
rem Guarded offline installation of a signed native-AIC HAL candidate.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=aic-hal-candidate-v2 source=aea7061 candidate=22ad39d4 baseline=1f4ff36a"
set "STAGE=X:\"
set "OUT=X:\results"
set "WINVOL="
set "WINCOUNT=0"
set "HIVE_LOADED=0"
set "CANDIDATE_SHA=22ad39d4a65dbd0b233aeb94a3f9f246e71aa2ca04972ec5acd2ab30f837dad4"
set "BASELINE_SHA=1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_AIC_CANDIDATE_BEGIN build=%AURORA_BUILD%
if not exist "%STAGE%candidate\HalExtAppleInterruptController.dll" goto abort_payload
if not exist "%STAGE%recovery\HalExtAppleInterruptController.dll" goto abort_payload
if not exist "%STAGE%readgate\aurora-readgate.exe" goto abort_payload
if not exist "%STAGE%NTASI-AIC-CANDIDATE.TAG" goto abort_payload
if not exist "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" goto abort_payload
if not exist "%STAGE%certs\OEM_Root_CA_2017.cer" goto abort_payload
if not exist "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" goto abort_payload
if not exist "%STAGE%certs\OEM_Test_Cert_2017.cer" goto abort_payload

call :hash_file "%STAGE%candidate\HalExtAppleInterruptController.dll" "%CANDIDATE_SHA%" "%OUT%\candidate-payload-hash.txt"
if errorlevel 1 goto abort_payload
call :hash_file "%STAGE%recovery\HalExtAppleInterruptController.dll" "%BASELINE_SHA%" "%OUT%\baseline-payload-hash.txt"
if errorlevel 1 goto abort_payload
call :emit "AURORA_AIC_CANDIDATE_PAYLOADS candidate=%CANDIDATE_SHA% baseline=%BASELINE_SHA%"

rem Trust only the test chain needed to load AppleNvme into this RAM WinPE.
rem The offline Windows installation already trusts the HAL-extension signer
rem used by its currently booting baseline; its certificate stores are not
rem modified here.
certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
set "CERT_ROOT_RESULT=!ERRORLEVEL!"
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
set "CERT_INTERMEDIATE_RESULT=!ERRORLEVEL!"
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
set "CERT_PUBLISHER_RESULT=!ERRORLEVEL!"
call :emit "AURORA_AIC_CANDIDATE_CERTS root=!CERT_ROOT_RESULT! intermediate=!CERT_INTERMEDIATE_RESULT! publisher=!CERT_PUBLISHER_RESULT!"
if not "!CERT_ROOT_RESULT!"=="0" goto abort_payload
if not "!CERT_INTERMEDIATE_RESULT!"=="0" goto abort_payload
if not "!CERT_PUBLISHER_RESULT!"=="0" goto abort_payload

call :emit "AURORA_AIC_CANDIDATE_NVME_LOAD_BEGIN"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
set "NVME_RESULT=!ERRORLEVEL!"
call :emit "AURORA_AIC_CANDIDATE_NVME_LOAD_END rc=!NVME_RESULT!"
if not "!NVME_RESULT!"=="0" goto abort_identity

rem Locate the exact measured internal GPT and bind the mounted Windows volume
rem back to that disk's partition offset. No drive letter or DiskPart index is
rem trusted.
call :emit "AURORA_AIC_CANDIDATE_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
set "GATE_RESULT=!ERRORLEVEL!"
type "%OUT%\gate.txt"
for /f "tokens=2 delims==" %%V in ('find.exe /i "AURORA_WINDOWS_VOLUME=" ^< "%OUT%\gate.txt"') do (
    set /a WINCOUNT+=1
    set "WINVOL=%%V"
)
call :emit "AURORA_AIC_CANDIDATE_GATE_END rc=!GATE_RESULT! windows=!WINVOL! count=!WINCOUNT!"
if not "!GATE_RESULT!"=="0" goto abort_identity
if not "!WINCOUNT!"=="1" goto abort_volume

set "TARGET=!WINVOL!\Windows\System32\HalExtAppleInterruptController.dll"
set "CANDIDATE=%STAGE%candidate\HalExtAppleInterruptController.dll"
set "BASELINE=%STAGE%recovery\HalExtAppleInterruptController.dll"
if not exist "!TARGET!" goto abort_target
call :hash_file "!TARGET!" "!BASELINE_SHA!" "%OUT%\hal-target-before.txt"
if errorlevel 1 goto abort_target_state
attrib.exe "!TARGET!" >"%OUT%\hal-target-attrib-before.txt" 2>&1
icacls.exe "!TARGET!" >"%OUT%\hal-target-acl-before.txt" 2>&1
call :emit "AURORA_AIC_CANDIDATE_BASELINE_CONFIRMED target=!TARGET! sha256=!BASELINE_SHA!"

rem Repair the exact INF-equivalent OSEDB binding in every control set Windows
rem may select. Do this while the known-good DLL is still in place, so a hive
rem failure cannot leave a new binary installed.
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
call :emit "AURORA_AIC_CANDIDATE_OSEDB_READY"

copy /y "!CANDIDATE!" "!TARGET!" >"%OUT%\hal-copy.txt" 2>&1
if errorlevel 1 goto rollback
call :hash_file "!TARGET!" "!CANDIDATE_SHA!" "%OUT%\hal-target-after.txt"
if errorlevel 1 goto rollback
call :emit "AURORA_AIC_CANDIDATE_INSTALLED target=!TARGET! sha256=!CANDIDATE_SHA!"
call :emit "AURORA_AIC_CANDIDATE_NO_BCD_CHANGES"
call :emit "AURORA_AIC_CANDIDATE_HOLD"
cmd.exe /k "title AURORA_AIC_CANDIDATE_HOLD"
exit /b 0

:rollback
call :emit "AURORA_AIC_CANDIDATE_ROLLBACK_BEGIN"
copy /y "!BASELINE!" "!TARGET!" >"%OUT%\hal-rollback-copy.txt" 2>&1
if errorlevel 1 goto abort_rollback
call :hash_file "!TARGET!" "!BASELINE_SHA!" "%OUT%\hal-rollback-hash.txt"
if errorlevel 1 goto abort_rollback
call :emit "AURORA_AIC_CANDIDATE_ROLLBACK_OK sha256=!BASELINE_SHA!"
goto done

:abort_payload
call :emit "AURORA_AIC_CANDIDATE_ABORT payload, hash, or required stage tag missing"
goto done
:abort_identity
call :emit "AURORA_AIC_CANDIDATE_ABORT NVMe/read gate failed -- NOTHING WRITTEN"
goto done
:abort_volume
call :emit "AURORA_AIC_CANDIDATE_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_target
call :emit "AURORA_AIC_CANDIDATE_ABORT target HAL is absent -- NOTHING WRITTEN"
goto done
:abort_target_state
call :emit "AURORA_AIC_CANDIDATE_ABORT target is not the pinned baseline -- NOTHING WRITTEN"
goto done
:abort_registry
call :emit "AURORA_AIC_CANDIDATE_ABORT offline OSEDB binding failed -- baseline DLL remains installed"
goto done
:abort_rollback
call :emit "AURORA_AIC_CANDIDATE_ABORT ROLLBACK FAILED -- use the separate v17 baseline recovery image"
goto done

:bind_controlset
set /a "CSNUM=%~1" >nul 2>&1
if errorlevel 1 exit /b 1
if !CSNUM! LSS 1 exit /b 1
if !CSNUM! GTR 999 exit /b 1
set "CSPAD=00!CSNUM!"
set "CONTROLSET=ControlSet!CSPAD:~-3!"
set "OSEDB_KEY=HKLM\AURORA_AIC_SYSTEM\!CONTROLSET!\Control\OSExtensionDatabase\VEN_APPL&DEV_0008"
call :emit "AURORA_AIC_CANDIDATE_OSEDB_BIND select=%~2 value=%~1 controlset=!CONTROLSET!"
reg.exe add "!OSEDB_KEY!" /v HALExtension /t REG_SZ /d HalExtAppleInterruptController.dll /f >"%OUT%\reg-bind.txt" 2>&1
if errorlevel 1 exit /b 1
reg.exe query "!OSEDB_KEY!" /v HALExtension >"%OUT%\reg-verify.txt" 2>&1
if errorlevel 1 exit /b 1
find.exe /i "HalExtAppleInterruptController.dll" "%OUT%\reg-verify.txt" >nul
if errorlevel 1 exit /b 1
exit /b 0

:hash_file
certutil.exe -hashfile "%~1" SHA256 >"%~3" 2>&1
if errorlevel 1 exit /b 1
set "HASH_ACTUAL="
for /f "tokens=1" %%H in ('type "%~3"') do (
    if /I not "%%H"=="SHA256" if /I not "%%H"=="CertUtil:" if not defined HASH_ACTUAL set "HASH_ACTUAL=%%H"
)
if /I not "!HASH_ACTUAL!"=="%~2" exit /b 1
exit /b 0

:emit
echo %~1
goto :eof
:done
if "!HIVE_LOADED!"=="1" reg.exe unload HKLM\AURORA_AIC_SYSTEM >nul 2>&1
call :emit "AURORA_AIC_CANDIDATE_END"
cmd.exe /k "title AURORA_AIC_CANDIDATE_ABORT"
exit /b 1
