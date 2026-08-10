@echo off
rem SPDX-License-Identifier: MIT
rem Guarded offline deployment of a signed AppleBcmWifi candidate.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=__AURORA_BUILD__"
set "CANDIDATE_SYS_SHA=__CANDIDATE_SYS_SHA__"
set "CANDIDATE_INF_SHA=__CANDIDATE_INF_SHA__"
set "CANDIDATE_CAT_SHA=__CANDIDATE_CAT_SHA__"
set "CANDIDATE_DRIVER_VER=__CANDIDATE_DRIVER_VER__"
set "STAGE=X:\"
set "OUT=X:\results"
set "WINVOL="
set "WINCOUNT=0"
set "HIVE_LOADED=0"
set "VERDICT=script-did-not-reach-a-verdict"
set "STAGED_CANDIDATE_COUNT=0"
set "CANDIDATE_OEM_COUNT=0"
set "CANDIDATE_OEM="
set "SUPERSEDED_OEM_COUNT=0"
set "BLUETOOTH_DISABLED_COUNT=0"
set "WIFI_DEVNODE_NORMALIZED_COUNT=0"
set "FAILSAFE_DISABLED_COUNT=0"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

call :emit "AURORA_BCM_WIFI_CANDIDATE_BEGIN build=%AURORA_BUILD%"
for %%F in (AppleBcmWifi.inf AppleBcmWifi.sys AppleBcmWifi.cat) do (
    call :require_file "%STAGE%candidate-wifi\%%F" candidate-%%F
    if errorlevel 1 goto done
)
call :require_file "%STAGE%readgate\aurora-readgate.exe" read-gate
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.inf" nvme-inf
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Root_CA_2017.cer" root-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" intermediate-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Test_Cert_2017.cer" publisher-cert
if errorlevel 1 goto done
rem The installer later recognizes the candidate OEM INF by this exact
rem DriverVer line. Runs 0.64-v1 and 0.65-v1 shipped an embedded value whose
rem DATE the builder had hardcoded (08/05/2026) while the INF said 08/06/2026;
rem every install then aborted at superseded-package removal with the old
rem driver still bound. Fail closed at step one if the embedded value cannot
rem match the staged INF, before anything is written anywhere.
find.exe /i "DriverVer = %CANDIDATE_DRIVER_VER%" "%STAGE%candidate-wifi\AppleBcmWifi.inf" >nul 2>&1
if errorlevel 1 goto abort_selfcheck
call :emit "AURORA_BCM_WIFI_CANDIDATE_PAYLOAD image-pinned sys=%CANDIDATE_SYS_SHA% inf=%CANDIDATE_INF_SHA% cat=%CANDIDATE_CAT_SHA%"

certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
if errorlevel 1 goto abort_cert
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
if errorlevel 1 goto abort_cert
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
if errorlevel 1 goto abort_cert

call :emit "AURORA_BCM_WIFI_CANDIDATE_NVME_LOAD_BEGIN"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
if errorlevel 1 goto abort_nvme
call :emit "AURORA_BCM_WIFI_CANDIDATE_NVME_LOAD_END rc=0"

call :emit "AURORA_BCM_WIFI_CANDIDATE_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
if errorlevel 1 goto abort_gate
type "%OUT%\gate.txt"
for /f "tokens=2 delims==" %%V in ('find.exe /i "AURORA_WINDOWS_VOLUME=" ^< "%OUT%\gate.txt"') do (
    set /a WINCOUNT+=1
    set "WINVOL=%%V"
)
call :emit "AURORA_BCM_WIFI_CANDIDATE_GATE_END windows=!WINVOL! count=!WINCOUNT!"
if not "!WINCOUNT!"=="1" goto abort_volume

set "CANDIDATE=%STAGE%candidate-wifi\AppleBcmWifi.sys"
set "CANDIDATE_INF=%STAGE%candidate-wifi\AppleBcmWifi.inf"
set "TARGET=!WINVOL!\Windows\System32\drivers\AppleBcmWifi.sys"
set "PERSIST=!WINVOL!\AuroraWifiDeployment\__AURORA_BUILD__"
if not exist "!PERSIST!" mkdir "!PERSIST!" >nul 2>&1
if not exist "!PERSIST!\scratch" mkdir "!PERSIST!\scratch" >nul 2>&1

rem Surface every verdict an earlier run persisted. The console reaches the
rem framebuffer, and the host can read it with
rem `abg windows debug framebuffer <label>` while this shell holds, so this
rem is the one place a previous silent failure becomes evidence.
for /f "delims=" %%P in ('dir /b /ad "!WINVOL!\AuroraWifiDeployment" 2^>nul') do (
    if exist "!WINVOL!\AuroraWifiDeployment\%%P\LAST-RESULT.txt" (
        call :emit "AURORA_BCM_WIFI_CANDIDATE_PRIOR_RESULT dir=%%P"
        type "!WINVOL!\AuroraWifiDeployment\%%P\LAST-RESULT.txt"
        copy /y "!WINVOL!\AuroraWifiDeployment\%%P\LAST-RESULT.txt" "%OUT%\prior-%%P.txt" >nul 2>&1
    )
)

rem An earlier partial run may already have staged this exact package (both
rem 0.64-v1 and 0.65-v1 aborted AFTER their DISM add succeeded). Re-adding is
rem the only step whose duplicate behavior is not fully predictable, so skip
rem DISM when the exact candidate is already present and recognized.
call :count_candidate_oem
call :find_staged_candidate
if errorlevel 1 goto stage_candidate
if !CANDIDATE_OEM_COUNT! LSS 1 goto stage_candidate
call :emit "AURORA_BCM_WIFI_CANDIDATE_DISM_SKIPPED already-staged matches=!STAGED_CANDIDATE_COUNT! oem=!CANDIDATE_OEM_COUNT!"
goto staged
:stage_candidate
call :emit "AURORA_BCM_WIFI_CANDIDATE_DISM_BEGIN package=!CANDIDATE_INF!"
Dism.exe /Image:!WINVOL!\ /Add-Driver /Driver:"!CANDIDATE_INF!" /ScratchDir:"!PERSIST!\scratch" >"%OUT%\dism-add-wifi.txt" 2>&1
if errorlevel 1 goto abort_dism
call :emit "AURORA_BCM_WIFI_CANDIDATE_DISM_END rc=0"
:staged
call :find_staged_candidate
if errorlevel 1 goto abort_driverstore
call :emit "AURORA_BCM_WIFI_CANDIDATE_DRIVERSTORE_READY matches=!STAGED_CANDIDATE_COUNT!"
call :remove_superseded_packages
if errorlevel 1 goto abort_superseded
call :emit "AURORA_BCM_WIFI_CANDIDATE_PACKAGE_BOUND candidate=!CANDIDATE_OEM! removed=!SUPERSEDED_OEM_COUNT!"

if not exist "!TARGET!" goto copy_target
call :hash_file "!TARGET!" "!CANDIDATE_SYS_SHA!" "%OUT%\target-before-copy.txt"
if not errorlevel 1 goto target_ready
:copy_target
copy /y "!CANDIDATE!" "!TARGET!" >"%OUT%\target-copy.txt" 2>&1
if errorlevel 1 goto abort_copy
call :hash_file "!TARGET!" "!CANDIDATE_SYS_SHA!" "%OUT%\target-after-copy.txt"
if errorlevel 1 goto abort_copy
:target_ready
call :emit "AURORA_BCM_WIFI_CANDIDATE_BINARY_READY target=!TARGET! sha256=!CANDIDATE_SYS_SHA!"

set "SYSTEM_HIVE=!WINVOL!\Windows\System32\config\SYSTEM"
reg.exe load HKLM\AURORA_WIFI_SYSTEM "!SYSTEM_HIVE!" >"%OUT%\reg-load.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=1"
for %%S in (Current Default LastKnownGood) do (
    set "SELECT_%%S="
    for /f "tokens=3" %%V in ('reg.exe query HKLM\AURORA_WIFI_SYSTEM\Select /v %%S 2^>nul ^| find.exe /i "%%S"') do set "SELECT_%%S=%%V"
    if not defined SELECT_%%S goto abort_registry
    call :normalize_controlset !SELECT_%%S! %%S
    if errorlevel 1 goto abort_registry
)
reg.exe unload HKLM\AURORA_WIFI_SYSTEM >"%OUT%\reg-unload.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=0"
if not "!BLUETOOTH_DISABLED_COUNT!"=="3" goto abort_registry
if !WIFI_DEVNODE_NORMALIZED_COUNT! LSS 1 goto abort_registry

set "VERDICT=installed"
call :persist_verdict
call :persist_results
call :emit "AURORA_BCM_WIFI_CANDIDATE_INSTALLED build=%AURORA_BUILD% sha256=%CANDIDATE_SYS_SHA%"
call :emit "AURORA_BCM_WIFI_CANDIDATE_BLUETOOTH_DISABLED controlsets=!BLUETOOTH_DISABLED_COUNT!"
call :emit "AURORA_BCM_WIFI_CANDIDATE_DEVNODE_UNBOUND instances=!WIFI_DEVNODE_NORMALIZED_COUNT!"
call :emit "AURORA_BCM_WIFI_CANDIDATE_NO_HAL_WRITES"
call :emit "AURORA_BCM_WIFI_CANDIDATE_NO_BCD_CHANGES"
call :emit "AURORA_BCM_WIFI_CANDIDATE_VERDICT verdict=installed failsafe=0"
call :emit "AURORA_BCM_WIFI_CANDIDATE_HOLD"
title AURORA_BCM_WIFI_CANDIDATE_HOLD
exit /b 0

:normalize_controlset
set /a "CSNUM=%~1" >nul 2>&1
if errorlevel 1 exit /b 1
if !CSNUM! LSS 1 exit /b 1
if !CSNUM! GTR 999 exit /b 1
set "CSPAD=00!CSNUM!"
set "CONTROLSET=ControlSet!CSPAD:~-3!"
set "SERVICE_KEY=HKLM\AURORA_WIFI_SYSTEM\!CONTROLSET!\Services\AppleBcmWifi"
set "PARAM_KEY=!SERVICE_KEY!\Parameters"
call :emit "AURORA_BCM_WIFI_CANDIDATE_CONTROLSET select=%~2 value=%~1 controlset=!CONTROLSET!"
reg.exe add "!SERVICE_KEY!" /v Start /t REG_DWORD /d 3 /f >"%OUT%\reg-start-!CONTROLSET!.txt" 2>&1
if errorlevel 1 exit /b 1
set "BLUETOOTH_SERVICE_KEY=HKLM\AURORA_WIFI_SYSTEM\!CONTROLSET!\Services\AppleBcmBluetooth"
reg.exe add "!BLUETOOTH_SERVICE_KEY!" /v Start /t REG_DWORD /d 4 /f >"%OUT%\reg-disable-bluetooth-!CONTROLSET!.txt" 2>&1
if errorlevel 1 exit /b 1
set /a BLUETOOTH_DISABLED_COUNT+=1
call :unbind_wifi_devnodes !CONTROLSET!
if errorlevel 1 exit /b 1
rem TcmBackplaneRoute IS DELIBERATELY SET TO 1, NOT ZEROED (2026-08-06).
rem
rem It used to be in the zeroing list below, which is where the stale
rem TcmBackplaneRoute = 0x0 in the guest's registry came from -- and that value
rem silently held the driver on the direct BAR2 route for this entire
rem investigation. MEASURED 2026-08-06, driver 0.49 generation 60: with the
rem backplane route selected the driver writes the whole firmware image, NVRAM
rem and signed trailer through the BAR0 4 KiB window (3014660 bytes, 3555
rem window moves), verifies the image in SRAM, and releases the CA7 -- with the
rem guest alive throughout and no BAR2 transaction anywhere in the copy. Direct
rem BAR2 succeeded once in eleven-plus attempts and killed the machine on the
rem rest.
rem
rem So the safe default for BOTH deployment and recovery is the backplane
rem route. Zeroing it here turned every install and every recovery into a
rem silent downgrade to the path that crashes.
rem
rem TcmProbeArmed is pinned to 0 for the same reason: its slot 0x1 reads BAR2
rem before anything has established the aperture and ends the boot.
reg.exe add "!PARAM_KEY!" /v TcmBackplaneRoute /t REG_DWORD /d 1 /f >"%OUT%\reg-TcmBackplaneRoute.txt" 2>&1
if errorlevel 1 exit /b 1
reg.exe add "!PARAM_KEY!" /v TcmProbeArmed /t REG_DWORD /d 0 /f >"%OUT%\reg-TcmProbeArmed.txt" 2>&1
if errorlevel 1 exit /b 1
for %%V in (TcmAperturePostedProbe TcmApertureSizingQuirk TcmApertureSizingQuirkRan TcmApertureSizingQuirkStep) do (
    reg.exe add "!PARAM_KEY!" /v %%V /t REG_DWORD /d 0 /f >"%OUT%\reg-%%V-!CONTROLSET!.txt" 2>&1
    if errorlevel 1 exit /b 1
)
exit /b 0

:unbind_wifi_devnodes
rem DISM changes the offline Driver Store, not an already-enumerated devnode's
rem binding. Delete the stale Driver/Service binding from every BCM4388 Wi-Fi
rem instance in each selectable control set. With every superseded OEM package
rem already removed, pci.sys/PnP must rank and bind the one candidate package
rem on the next boot instead of following a deleted oem*.inf class instance.
set "ENUM_ROOT=HKLM\AURORA_WIFI_SYSTEM\%~1\Enum\PCI"
for /f "usebackq delims=" %%D in (`reg.exe query "!ENUM_ROOT!" 2^>nul ^| find.exe /i "VEN_14E4&DEV_4434"`) do (
    for /f "usebackq delims=" %%I in (`reg.exe query "%%D" 2^>nul ^| find.exe /i "%%D\"`) do (
        reg.exe query "%%I" /v HardwareID >nul 2>&1
        if not errorlevel 1 (
            call :delete_value_if_present "%%I" Driver "!WIFI_DEVNODE_NORMALIZED_COUNT!-driver"
            if errorlevel 1 exit /b 1
            call :delete_value_if_present "%%I" Service "!WIFI_DEVNODE_NORMALIZED_COUNT!-service"
            if errorlevel 1 exit /b 1
            reg.exe add "%%I" /v ConfigFlags /t REG_DWORD /d 0 /f >"%OUT%\reg-devnode-!WIFI_DEVNODE_NORMALIZED_COUNT!-configflags.txt" 2>&1
            if errorlevel 1 exit /b 1
            set /a WIFI_DEVNODE_NORMALIZED_COUNT+=1
        )
    )
)
reg.exe delete "HKLM\AURORA_WIFI_SYSTEM\%~1\Services\AppleBcmWifi\Enum" /f >"%OUT%\reg-service-enum-%~1.txt" 2>&1
exit /b 0

:delete_value_if_present
reg.exe query "%~1" /v %~2 >nul 2>&1
if errorlevel 1 exit /b 0
reg.exe delete "%~1" /v %~2 /f >"%OUT%\reg-devnode-%~3.txt" 2>&1
if errorlevel 1 exit /b 1
exit /b 0

:find_staged_candidate
set "STAGED_CANDIDATE_COUNT=0"
for /f "usebackq delims=" %%F in (`dir /s /b "!WINVOL!\Windows\System32\DriverStore\FileRepository\AppleBcmWifi.sys" 2^>nul`) do (
    call :hash_file "%%F" "!CANDIDATE_SYS_SHA!" "%OUT%\driverstore-hash-!STAGED_CANDIDATE_COUNT!.txt"
    if not errorlevel 1 set /a STAGED_CANDIDATE_COUNT+=1
)
if !STAGED_CANDIDATE_COUNT! LSS 1 exit /b 1
exit /b 0

:count_candidate_oem
rem Count the OEM INFs whose DriverVer is exactly the candidate's. More than
rem one is legitimate after a partial earlier run left the identical package
rem staged; every copy carries the same signed payload.
set "CANDIDATE_OEM_COUNT=0"
set "CANDIDATE_OEM="
for %%F in ("!WINVOL!\Windows\INF\oem*.inf") do (
    call :is_wifi_inf "%%F"
    if not errorlevel 1 (
        call :is_candidate_inf "%%F"
        if not errorlevel 1 (
            set /a CANDIDATE_OEM_COUNT+=1
            if not defined CANDIDATE_OEM set "CANDIDATE_OEM=%%~nxF"
        )
    )
)
exit /b 0

:remove_superseded_packages
rem Offline DISM stages a package but does not update an already-bound PnP
rem devnode. On the next boot Windows can therefore restore the old service
rem binary from the old OEM package before loading it. Identify every OEM INF
rem carrying the candidate's unique DriverVer, then remove every other
rem AppleBcmWifi OEM package before installing the exact target binary.
call :count_candidate_oem
if !CANDIDATE_OEM_COUNT! LSS 1 exit /b 1

for %%F in ("!WINVOL!\Windows\INF\oem*.inf") do (
    call :is_wifi_inf "%%F"
    if not errorlevel 1 (
        call :is_candidate_inf "%%F"
        if errorlevel 1 (
            call :emit "AURORA_BCM_WIFI_CANDIDATE_REMOVE_SUPERSEDED package=%%~nxF"
            Dism.exe /Image:!WINVOL!\ /Remove-Driver /Driver:%%~nxF /ScratchDir:"!PERSIST!\scratch" >"%OUT%\dism-remove-%%~nF.txt" 2>&1
            if errorlevel 1 exit /b 1
            set /a SUPERSEDED_OEM_COUNT+=1
        )
    )
)

rem Fail if a superseded matching package survived removal. This is the gate
rem that prevents PnP from silently replacing the exact target on next boot.
for %%F in ("!WINVOL!\Windows\INF\oem*.inf") do (
    call :is_wifi_inf "%%F"
    if not errorlevel 1 (
        call :is_candidate_inf "%%F"
        if errorlevel 1 exit /b 1
    )
)
exit /b 0

:is_wifi_inf
find.exe /i "VEN_14E4&DEV_4433" "%~1" >nul 2>&1
if not errorlevel 1 exit /b 0
find.exe /i "VEN_14E4&DEV_4434" "%~1" >nul 2>&1
exit /b %errorlevel%

:is_candidate_inf
find.exe /i "DriverVer = !CANDIDATE_DRIVER_VER!" "%~1" >nul 2>&1
exit /b %errorlevel%

:hash_file
certutil.exe -hashfile "%~1" SHA256 >"%~3" 2>&1
if errorlevel 1 exit /b 1
find.exe /i "%~2" "%~3" >nul
if errorlevel 1 exit /b 1
exit /b 0

:persist_verdict
rem WHY THIS EXISTS. WinPE's console does not reach this machine's serial log,
rem so an install that aborts is COMPLETELY unobservable: "it stopped at the
rem read gate" and "the script never ran" look identical from the host. The
rem only durable channel is the Windows volume itself.
rem
rem :persist_results was reached only on the success path and only once PERSIST
rem was defined -- which happens after the read gate. Every abort before that
rem wrote nothing anywhere. This routine runs on EVERY exit, and when PERSIST
rem is not defined it goes and finds a Windows volume itself, so the verdict
rem survives an abort at any step that still leaves storage reachable.
rem
rem The one irreducible case is an AppleNvme load or read-gate failure: with no
rem reachable volume there is nowhere to write. That case is now identifiable
rem by ELIMINATION -- if LAST-RESULT.txt is absent entirely, the run died at or
rem before the gate, or never started.
set "VERDICT_DIR="
if defined PERSIST set "VERDICT_DIR=!PERSIST!"
if not defined VERDICT_DIR (
    for %%V in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
        if not defined VERDICT_DIR (
            if exist "%%V:\Windows\System32\config\SYSTEM" (
                set "VERDICT_DIR=%%V:\AuroraWifiDeployment\__AURORA_BUILD__"
            )
        )
    )
)
if not defined VERDICT_DIR exit /b 0
if not exist "!VERDICT_DIR!" mkdir "!VERDICT_DIR!" >nul 2>&1
> "!VERDICT_DIR!\LAST-RESULT.txt" echo AURORA_BCM_WIFI_CANDIDATE_RESULT=!VERDICT!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo build=__AURORA_BUILD__
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo driver_ver=__CANDIDATE_DRIVER_VER__
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo sys_sha256=__CANDIDATE_SYS_SHA__
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo windows_volume=!WINVOL!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo candidate_oem=!CANDIDATE_OEM!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo superseded_removed=!SUPERSEDED_OEM_COUNT!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo devnodes_normalized=!WIFI_DEVNODE_NORMALIZED_COUNT!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo bluetooth_disabled=!BLUETOOTH_DISABLED_COUNT!
>>"!VERDICT_DIR!\LAST-RESULT.txt" echo failsafe_disabled=!FAILSAFE_DISABLED_COUNT!
exit /b 0

:persist_results
if not defined PERSIST exit /b 0
xcopy.exe "%OUT%\*" "!PERSIST!\" /E /I /Y >nul 2>&1
exit /b 0

:require_file
if exist "%~1" exit /b 0
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT missing=%~2 path=%~1 -- NOTHING WRITTEN"
exit /b 1

:abort_selfcheck
set "VERDICT=embedded-driverver-mismatch"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT embedded DriverVer %CANDIDATE_DRIVER_VER% is not in the staged INF -- builder drift -- NOTHING WRITTEN"
goto done
:abort_cert
set "VERDICT=certificate-import-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT certificate import failed -- NOTHING WRITTEN"
goto done
:abort_nvme
set "VERDICT=applenvme-load-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT AppleNvme load failed -- NOTHING WRITTEN"
type "%OUT%\drvload-nvme.txt"
goto done
:abort_gate
set "VERDICT=read-gate-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT read gate failed -- NOTHING WRITTEN"
type "%OUT%\gate.txt"
goto done
:abort_volume
set "VERDICT=windows-volume-not-exactly-one"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_dism
set "VERDICT=offline-dism-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT offline DISM failed"
type "%OUT%\dism-add-wifi.txt"
goto done
:abort_driverstore
set "VERDICT=candidate-absent-from-driverstore"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT exact candidate absent from DriverStore"
goto done
:abort_superseded
set "VERDICT=superseded-package-removal-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT superseded OEM package removal failed"
goto done
:abort_copy
set "VERDICT=target-copy-or-readback-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT target copy or readback failed"
goto done
:abort_registry
set "VERDICT=offline-registry-normalization-failed"
call :emit "AURORA_BCM_WIFI_CANDIDATE_ABORT offline registry normalization failed"
goto done

:failsafe_disable
rem A failed install used to leave the fault-looping 0.63 driver bound, which
rem also took down the NEXT Windows boot and with it the online (pnputil over
rem SSH) repair path. When the read gate identified exactly one Windows
rem volume, force the Wi-Fi service off in every control set present so
rem Windows always comes back up for an online install. The success path
rem writes Start=3, so this runs only on non-installed verdicts. Never let a
rem failure here replace the original verdict.
if /i "!VERDICT!"=="installed" exit /b 0
if not "!WINCOUNT!"=="1" exit /b 0
if not defined WINVOL exit /b 0
reg.exe load HKLM\AURORA_WIFI_SYSTEM "!WINVOL!\Windows\System32\config\SYSTEM" >"%OUT%\reg-failsafe-load.txt" 2>&1
if errorlevel 1 (
    call :emit "AURORA_BCM_WIFI_CANDIDATE_FAILSAFE_UNAVAILABLE hive-load-failed"
    exit /b 0
)
for /f "delims=" %%C in ('reg.exe query HKLM\AURORA_WIFI_SYSTEM 2^>nul ^| find.exe /i "\AURORA_WIFI_SYSTEM\ControlSet"') do (
    reg.exe add "%%C\Services\AppleBcmWifi" /v Start /t REG_DWORD /d 4 /f >nul 2>&1
    if not errorlevel 1 set /a FAILSAFE_DISABLED_COUNT+=1
)
reg.exe unload HKLM\AURORA_WIFI_SYSTEM >"%OUT%\reg-failsafe-unload.txt" 2>&1
call :emit "AURORA_BCM_WIFI_CANDIDATE_FAILSAFE_DISABLED controlsets=!FAILSAFE_DISABLED_COUNT!"
exit /b 0

:emit
echo %~1
goto :eof
:done
if "!HIVE_LOADED!"=="1" reg.exe unload HKLM\AURORA_WIFI_SYSTEM >nul 2>&1
set "HIVE_LOADED=0"
call :failsafe_disable
call :persist_verdict
if defined PERSIST call :persist_results
call :emit "AURORA_BCM_WIFI_CANDIDATE_VERDICT verdict=!VERDICT! failsafe=!FAILSAFE_DISABLED_COUNT!"
call :emit "AURORA_BCM_WIFI_CANDIDATE_END"
title AURORA_BCM_WIFI_CANDIDATE_ABORT
exit /b 1
