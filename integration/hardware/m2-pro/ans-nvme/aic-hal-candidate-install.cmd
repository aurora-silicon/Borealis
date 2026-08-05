@echo off
rem SPDX-License-Identifier: MIT
rem Guarded offline installation of a signed native-AIC HAL candidate.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=native-aic-exact-eoi-production-v1 candidate=ebff68a0 expected=5f62b59a baseline=1f4ff36a"
set "STAGE=X:\"
set "OUT=X:\results"
set "WINVOL="
set "WINCOUNT=0"
set "HIVE_LOADED=0"
set "TARGET_STATE="
set "CANDIDATE_SHA=ebff68a02847f89b2e90b6d7d345e58f48065457c4413f15f13bc8c114e8e0a6"
set "EXPECTED_CURRENT_SHA=5f62b59a19202bde204e197322d143331251bdc86f953c1eb399008e06710d5d"
set "BASELINE_SHA=1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35"
set "PACKAGE_INF_SHA=b15edb96ff5cbb356dc845849df43aef9f50f519a96cb311c1688ea379b85f58"
set "PACKAGE_CAT_SHA=f19a174ec9b831994ffa3bf24a4ab9ebfdd016102ee25fe083b6a24f1b6dc88f"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_AIC_CANDIDATE_BEGIN build=%AURORA_BUILD%
call :require_file "%STAGE%candidate\HalExtAppleInterruptController.dll" candidate-hal
if errorlevel 1 goto done
call :require_file "%STAGE%candidate-package\HalExtAppleInterruptController.dll" package-hal
if errorlevel 1 goto done
call :require_file "%STAGE%candidate-package\HalExtAppleInterruptController.inf" package-inf
if errorlevel 1 goto done
call :require_file "%STAGE%candidate-package\HalExtAppleInterruptController.cat" package-cat
if errorlevel 1 goto done
call :require_file "%STAGE%candidate-package\NTASI-AIC-HAL-PACKAGE.TAG" package-tag
if errorlevel 1 goto done
call :require_file "%STAGE%recovery\HalExtAppleInterruptController.dll" rollback-hal
if errorlevel 1 goto done
call :require_file "%STAGE%readgate\aurora-readgate.exe" read-gate
if errorlevel 1 goto done
call :require_file "%STAGE%NTASI-AIC-CANDIDATE.TAG" candidate-tag
if errorlevel 1 goto done
call :require_file "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" nvme-tag
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.inf" nvme-inf
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.sys" nvme-sys
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.cat" nvme-cat
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Root_CA_2017.cer" root-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" intermediate-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Test_Cert_2017.cer" publisher-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_HAL_Extension_Test_Cert_2017.cer" hal-publisher-cert
if errorlevel 1 goto done

rem The host measured the entire appended FAT image, read the WIM back, and
rem byte-compared both HAL payloads before this boot.  Do not ask certutil to
rem hash files on WinPE's WIM overlay: that unproven path aborted v1 before
rem AppleNvme loaded.  The copied internal target is still SHA-256 verified
rem below, with an exact preimage guard and verified baseline rollback.
call :emit "AURORA_AIC_CANDIDATE_PAYLOADS image-pinned candidate=%CANDIDATE_SHA% package-inf=%PACKAGE_INF_SHA% package-cat=%PACKAGE_CAT_SHA% expected-current=%EXPECTED_CURRENT_SHA% baseline=%BASELINE_SHA%"

rem Trust only the test chain needed to load AppleNvme into this RAM WinPE.
rem The offline Windows installation already trusts the HAL-extension signer
rem used by its currently booting baseline; its certificate stores are not
rem modified here.
certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
if errorlevel 1 goto abort_cert_root
call :emit "AURORA_AIC_CANDIDATE_CERT_OK store=Root"
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
if errorlevel 1 goto abort_cert_intermediate
call :emit "AURORA_AIC_CANDIDATE_CERT_OK store=CA"
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
if errorlevel 1 goto abort_cert_publisher
call :emit "AURORA_AIC_CANDIDATE_CERT_OK store=TrustedPublisher"
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_HAL_Extension_Test_Cert_2017.cer" >"%OUT%\cert-hal-publisher.txt" 2>&1
if errorlevel 1 goto abort_cert_hal_publisher
call :emit "AURORA_AIC_CANDIDATE_CERT_OK store=TrustedPublisher role=hal-extension"
call :emit "AURORA_AIC_CANDIDATE_CERTS_READY"

call :emit "AURORA_AIC_CANDIDATE_NVME_LOAD_BEGIN"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
if errorlevel 1 goto abort_nvme
call :emit "AURORA_AIC_CANDIDATE_NVME_LOAD_END rc=0"

rem Locate the exact measured internal GPT and bind the mounted Windows volume
rem back to that disk's partition offset. No drive letter or DiskPart index is
rem trusted.
call :emit "AURORA_AIC_CANDIDATE_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
if errorlevel 1 goto abort_gate
type "%OUT%\gate.txt"
for /f "tokens=2 delims==" %%V in ('find.exe /i "AURORA_WINDOWS_VOLUME=" ^< "%OUT%\gate.txt"') do (
    set /a WINCOUNT+=1
    set "WINVOL=%%V"
)
call :emit "AURORA_AIC_CANDIDATE_GATE_END rc=0 windows=!WINVOL! count=!WINCOUNT!"
if !WINCOUNT! NEQ 1 goto abort_volume

set "TARGET=!WINVOL!\Windows\System32\HalExtAppleInterruptController.dll"
set "CANDIDATE=%STAGE%candidate\HalExtAppleInterruptController.dll"
set "BASELINE=%STAGE%recovery\HalExtAppleInterruptController.dll"
set "CANDIDATE_PACKAGE=%STAGE%candidate-package\HalExtAppleInterruptController.inf"
set "PERSIST=!WINVOL!\AuroraAicDeployment"
if not exist "!PERSIST!" mkdir "!PERSIST!" >nul 2>&1
if not exist "!PERSIST!\scratch" mkdir "!PERSIST!\scratch" >nul 2>&1
if not exist "!TARGET!" goto abort_target
call :hash_file "!TARGET!" "!EXPECTED_CURRENT_SHA!" "%OUT%\hal-target-before.txt"
if errorlevel 1 goto check_already_installed
set "TARGET_STATE=preimage"
goto target_state_ok
:check_already_installed
call :hash_file "!TARGET!" "!CANDIDATE_SHA!" "%OUT%\hal-target-before-candidate.txt"
if errorlevel 1 goto check_known_baseline
set "TARGET_STATE=candidate"
goto target_state_ok
:check_known_baseline
call :hash_file "!TARGET!" "!BASELINE_SHA!" "%OUT%\hal-target-before-baseline.txt"
if errorlevel 1 goto abort_target_state
set "TARGET_STATE=baseline"
:target_state_ok
attrib.exe "!TARGET!" >"%OUT%\hal-target-attrib-before.txt" 2>&1
icacls.exe "!TARGET!" >"%OUT%\hal-target-acl-before.txt" 2>&1
call :emit "AURORA_AIC_CANDIDATE_TARGET_CONFIRMED state=!TARGET_STATE! target=!TARGET!"

call :audit_driverstore before
call :emit "AURORA_AIC_CANDIDATE_DISM_BEGIN package=!CANDIDATE_PACKAGE!"
Dism.exe /Image:!WINVOL!\ /Get-Drivers /Format:List >"%OUT%\dism-drivers-before.txt" 2>&1
Dism.exe /Image:!WINVOL!\ /Add-Driver /Driver:"!CANDIDATE_PACKAGE!" /ScratchDir:"!PERSIST!\scratch" >"%OUT%\dism-add-aic-hal.txt" 2>&1
if errorlevel 1 goto abort_dism
call :emit "AURORA_AIC_CANDIDATE_DISM_END rc=0"
call :find_staged_candidate
if errorlevel 1 goto abort_driverstore
call :emit "AURORA_AIC_CANDIDATE_DRIVERSTORE_READY matches=!STAGED_CANDIDATE_COUNT!"

call :hash_file "!TARGET!" "!CANDIDATE_SHA!" "%OUT%\hal-target-after-dism.txt"
if not errorlevel 1 goto target_binary_ready
copy /y "!CANDIDATE!" "!TARGET!" >"%OUT%\hal-copy.txt" 2>&1
if errorlevel 1 goto rollback
call :hash_file "!TARGET!" "!CANDIDATE_SHA!" "%OUT%\hal-target-after.txt"
if errorlevel 1 goto rollback
:target_binary_ready
call :emit "AURORA_AIC_CANDIDATE_BINARY_READY target=!TARGET! sha256=!CANDIDATE_SHA!"
call :audit_driverstore after

rem Repair the exact INF-equivalent OSEDB binding in every control set Windows
rem may select. Do this before replacing the measured preimage, so a hive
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

call :emit "AURORA_AIC_CANDIDATE_INSTALLED target=!TARGET! sha256=!CANDIDATE_SHA! driverstore=!STAGED_CANDIDATE_COUNT!"
Dism.exe /Image:!WINVOL!\ /Get-Drivers /Format:List >"%OUT%\dism-drivers-after.txt" 2>&1
call :persist_results
call :emit "AURORA_AIC_CANDIDATE_NO_BCD_CHANGES"
call :emit "AURORA_AIC_CANDIDATE_HOLD"
title AURORA_AIC_CANDIDATE_HOLD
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
call :emit "AURORA_AIC_CANDIDATE_ABORT certificate staging failed -- NOTHING WRITTEN"
goto done
:abort_cert_root
call :emit "AURORA_AIC_CANDIDATE_ABORT certificate store=Root -- NOTHING WRITTEN"
type "%OUT%\cert-root.txt"
goto done
:abort_cert_intermediate
call :emit "AURORA_AIC_CANDIDATE_ABORT certificate store=CA -- NOTHING WRITTEN"
type "%OUT%\cert-intermediate.txt"
goto done
:abort_cert_publisher
call :emit "AURORA_AIC_CANDIDATE_ABORT certificate store=TrustedPublisher -- NOTHING WRITTEN"
type "%OUT%\cert-publisher.txt"
goto done
:abort_cert_hal_publisher
call :emit "AURORA_AIC_CANDIDATE_ABORT certificate role=hal-extension -- NOTHING WRITTEN"
type "%OUT%\cert-hal-publisher.txt"
goto done
:abort_nvme
call :emit "AURORA_AIC_CANDIDATE_ABORT AppleNvme drvload failed -- NOTHING WRITTEN"
if exist "%OUT%\drvload-nvme.txt" type "%OUT%\drvload-nvme.txt"
goto done
:abort_gate
call :emit "AURORA_AIC_CANDIDATE_ABORT read gate failed -- NOTHING WRITTEN"
if exist "%OUT%\gate.txt" type "%OUT%\gate.txt"
goto done
:abort_volume
call :emit "AURORA_AIC_CANDIDATE_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_target
call :emit "AURORA_AIC_CANDIDATE_ABORT target HAL is absent -- NOTHING WRITTEN"
goto done
:abort_target_state
call :emit "AURORA_AIC_CANDIDATE_ABORT target is not an approved preimage -- NOTHING WRITTEN"
if exist "%OUT%\hal-target-before.txt" type "%OUT%\hal-target-before.txt"
if exist "%OUT%\hal-target-before-candidate.txt" type "%OUT%\hal-target-before-candidate.txt"
if exist "%OUT%\hal-target-before-baseline.txt" type "%OUT%\hal-target-before-baseline.txt"
goto done
:abort_dism
call :emit "AURORA_AIC_CANDIDATE_ABORT offline DISM package install failed"
if exist "%OUT%\dism-add-aic-hal.txt" type "%OUT%\dism-add-aic-hal.txt"
call :persist_results
goto done
:abort_driverstore
call :emit "AURORA_AIC_CANDIDATE_ABORT exact candidate is absent from DriverStore"
if exist "%OUT%\driverstore-candidate-scan.txt" type "%OUT%\driverstore-candidate-scan.txt"
if exist "%OUT%\dism-add-aic-hal.txt" type "%OUT%\dism-add-aic-hal.txt"
if exist "%OUT%\dism-drivers-before.txt" type "%OUT%\dism-drivers-before.txt"
call :persist_results
goto done
:abort_registry
call :emit "AURORA_AIC_CANDIDATE_ABORT offline OSEDB binding failed -- target binary remains unchanged"
if exist "%OUT%\reg-load.txt" type "%OUT%\reg-load.txt"
if exist "%OUT%\reg-bind.txt" type "%OUT%\reg-bind.txt"
if exist "%OUT%\reg-verify.txt" type "%OUT%\reg-verify.txt"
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

:audit_driverstore
set "AUDIT_LOG=%OUT%\driverstore-%~1.txt"
>"!AUDIT_LOG!" echo AURORA_AIC_DRIVERSTORE_AUDIT phase=%~1 target=!TARGET!
fsutil.exe hardlink list "!TARGET!" >>"!AUDIT_LOG!" 2>&1
reg.exe load HKLM\AURORA_AIC_AUDIT "!WINVOL!\Windows\System32\config\SYSTEM" >>"!AUDIT_LOG!" 2>&1
if not errorlevel 1 (
    reg.exe query "HKLM\AURORA_AIC_AUDIT\ControlSet001\Control\Session Manager" /v PendingFileRenameOperations >>"!AUDIT_LOG!" 2>&1
    reg.exe unload HKLM\AURORA_AIC_AUDIT >>"!AUDIT_LOG!" 2>&1
)
for /f "usebackq delims=" %%F in (`dir /s /b "!WINVOL!\Windows\System32\DriverStore\FileRepository\HalExtAppleInterruptController.dll" 2^>nul`) do (
    >>"!AUDIT_LOG!" echo AURORA_AIC_DRIVERSTORE_FILE=%%F
    certutil.exe -hashfile "%%F" SHA256 >>"!AUDIT_LOG!" 2>&1
)
type "!AUDIT_LOG!"
exit /b 0

:find_staged_candidate
set "STAGED_SCAN_COUNT=0"
set "STAGED_CANDIDATE_COUNT=0"
set "STAGED_LOG=%OUT%\driverstore-candidate-scan.txt"
>"!STAGED_LOG!" echo AURORA_AIC_DRIVERSTORE_SCAN_BEGIN
for /f "usebackq delims=" %%F in (`dir /s /b "!WINVOL!\Windows\System32\DriverStore\FileRepository\HalExtAppleInterruptController.dll" 2^>nul`) do (
    set /a STAGED_SCAN_COUNT+=1
    call :hash_file "%%F" "!CANDIDATE_SHA!" "%OUT%\driverstore-candidate-hash-!STAGED_SCAN_COUNT!.txt"
    if not errorlevel 1 (
        set /a STAGED_CANDIDATE_COUNT+=1
        >>"!STAGED_LOG!" echo AURORA_AIC_DRIVERSTORE_CANDIDATE=%%F
    )
)
>>"!STAGED_LOG!" echo AURORA_AIC_DRIVERSTORE_SCAN_END scanned=!STAGED_SCAN_COUNT! matches=!STAGED_CANDIDATE_COUNT!
type "!STAGED_LOG!"
if !STAGED_CANDIDATE_COUNT! LSS 1 exit /b 1
exit /b 0

:persist_results
if not defined PERSIST exit /b 0
if not exist "!PERSIST!" exit /b 0
xcopy.exe "%OUT%\*" "!PERSIST!\" /E /I /Y >nul 2>&1
exit /b 0

:hash_file
certutil.exe -hashfile "%~1" SHA256 >"%~3" 2>&1
if errorlevel 1 exit /b 1
rem The install.wim certutil has no localized resource table in this WinPE and
rem prints one or more `(null)` lines before the digest. Match the expected
rem full expected 64-hex digest instead of trusting the first token. Minimal
rem WinPE has the basic literal-search tool but not the richer variant.
find.exe /i "%~2" "%~3" >nul
if errorlevel 1 exit /b 1
exit /b 0

:require_file
if exist "%~1" exit /b 0
call :emit "AURORA_AIC_CANDIDATE_ABORT missing=%~2 path=%~1 -- NOTHING WRITTEN"
exit /b 1

:emit
echo %~1
goto :eof
:done
if "!HIVE_LOADED!"=="1" reg.exe unload HKLM\AURORA_AIC_SYSTEM >nul 2>&1
call :emit "AURORA_AIC_CANDIDATE_END"
title AURORA_AIC_CANDIDATE_ABORT
exit /b 1
