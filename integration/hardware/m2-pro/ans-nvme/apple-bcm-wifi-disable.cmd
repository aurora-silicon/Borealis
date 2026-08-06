@echo off
rem SPDX-License-Identifier: MIT
rem
rem Offline recovery for an experimental AppleBcmWifi TCM route that faults
rem before Windows reaches SSH.  The RAM WinPE image loads only AppleNvme,
rem identifies the internal Windows volume through the hardware-proven read
rem gate, and returns every selectable control set to the no-TCM-access
rem default.  It does not replace a driver, touch the HAL, or change BCD.
setlocal EnableExtensions EnableDelayedExpansion
set "AURORA_BUILD=apple-bcm-wifi-disable-v1"
set "STAGE=X:\"
set "OUT=X:\results"
set "WINVOL="
set "WINCOUNT=0"
set "HIVE_LOADED=0"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

call :emit "AURORA_BCM_WIFI_RECOVERY_BEGIN build=%AURORA_BUILD%"
call :require_file "%STAGE%readgate\aurora-readgate.exe" read-gate
if errorlevel 1 goto abort_payload
call :require_file "%STAGE%package\AppleNvme.inf" nvme-inf
if errorlevel 1 goto abort_payload
call :require_file "%STAGE%certs\OEM_Root_CA_2017.cer" root-cert
if errorlevel 1 goto abort_payload
call :require_file "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" intermediate-cert
if errorlevel 1 goto abort_payload
call :require_file "%STAGE%certs\OEM_Test_Cert_2017.cer" publisher-cert
if errorlevel 1 goto abort_payload

certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
if errorlevel 1 goto abort_cert_root
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
if errorlevel 1 goto abort_cert_intermediate
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
if errorlevel 1 goto abort_cert_publisher

call :emit "AURORA_BCM_WIFI_RECOVERY_NVME_LOAD_BEGIN"
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
if errorlevel 1 goto abort_nvme
call :emit "AURORA_BCM_WIFI_RECOVERY_NVME_LOAD_END"

call :emit "AURORA_BCM_WIFI_RECOVERY_GATE_BEGIN"
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
if errorlevel 1 goto abort_gate
type "%OUT%\gate.txt"
for /f "tokens=2 delims==" %%V in ('find.exe /i "AURORA_WINDOWS_VOLUME=" ^< "%OUT%\gate.txt"') do (
    set /a WINCOUNT+=1
    set "WINVOL=%%V"
)
call :emit "AURORA_BCM_WIFI_RECOVERY_GATE_END windows=!WINVOL! count=!WINCOUNT!"
if not "!WINCOUNT!"=="1" goto abort_volume

set "SYSTEM_HIVE=!WINVOL!\Windows\System32\config\SYSTEM"
if not exist "!SYSTEM_HIVE!" goto abort_registry
reg.exe load HKLM\AURORA_WIFI_SYSTEM "!SYSTEM_HIVE!" >"%OUT%\reg-load.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=1"
for %%S in (Current Default LastKnownGood) do (
    set "SELECT_%%S="
    for /f "tokens=3" %%V in ('reg.exe query HKLM\AURORA_WIFI_SYSTEM\Select /v %%S 2^>nul ^| find.exe /i "%%S"') do set "SELECT_%%S=%%V"
    if not defined SELECT_%%S goto abort_registry
    call :disable_route !SELECT_%%S! %%S
    if errorlevel 1 goto abort_registry
)
reg.exe unload HKLM\AURORA_WIFI_SYSTEM >"%OUT%\reg-unload.txt" 2>&1
if errorlevel 1 goto abort_registry
set "HIVE_LOADED=0"
call :emit "AURORA_BCM_WIFI_RECOVERY_ROUTE_DISABLED"
call :emit "AURORA_BCM_WIFI_RECOVERY_NO_DRIVER_WRITES"
call :emit "AURORA_BCM_WIFI_RECOVERY_NO_HAL_WRITES"
call :emit "AURORA_BCM_WIFI_RECOVERY_NO_BCD_CHANGES"
call :emit "AURORA_BCM_WIFI_RECOVERY_HOLD"
cmd.exe /k "title AURORA_BCM_WIFI_RECOVERY_HOLD"
exit /b 0

:disable_route
set /a "CSNUM=%~1" >nul 2>&1
if errorlevel 1 exit /b 1
if !CSNUM! LSS 1 exit /b 1
if !CSNUM! GTR 999 exit /b 1
set "CSPAD=00!CSNUM!"
set "CONTROLSET=ControlSet!CSPAD:~-3!"
set "PARAM_KEY=HKLM\AURORA_WIFI_SYSTEM\!CONTROLSET!\Services\AppleBcmWifi\Parameters"
set "SVC_KEY=HKLM\AURORA_WIFI_SYSTEM\!CONTROLSET!\Services\AppleBcmWifi"
call :emit "AURORA_BCM_WIFI_RECOVERY_CONTROLSET select=%~2 value=%~1 controlset=!CONTROLSET!"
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
for %%V in (TcmApertureSizingQuirk TcmApertureSizingQuirkRan TcmApertureSizingQuirkStep) do (
    reg.exe add "!PARAM_KEY!" /v %%V /t REG_DWORD /d 0 /f >"%OUT%\reg-%%V.txt" 2>&1
    if errorlevel 1 exit /b 1
    reg.exe query "!PARAM_KEY!" /v %%V >"%OUT%\reg-verify-%%V.txt" 2>&1
    if errorlevel 1 exit /b 1
    find.exe /i "%%V" "%OUT%\reg-verify-%%V.txt" >nul
    if errorlevel 1 exit /b 1
    find.exe /i "0x0" "%OUT%\reg-verify-%%V.txt" >nul
    if errorlevel 1 exit /b 1
)
rem AppleBcmWifi.sys faults at +0x11e30 during boot and hangs the guest before
rem SSH is reachable, so the service cannot be disabled from inside Windows.
rem Start=4 (SERVICE_DISABLED) stops the driver loading at all. --no-wireless
rem does NOT prevent this: it only stops m1n1 arming the wireless handoff; the
rem devnode is still published and the driver still binds and faults.
reg.exe add "!SVC_KEY!" /v Start /t REG_DWORD /d 4 /f >"%OUT%\reg-start.txt" 2>&1
if errorlevel 1 exit /b 1
reg.exe query "!SVC_KEY!" /v Start >"%OUT%\reg-verify-start.txt" 2>&1
if errorlevel 1 exit /b 1
find.exe /i "0x4" "%OUT%\reg-verify-start.txt" >nul
if errorlevel 1 exit /b 1
exit /b 0

:require_file
if exist "%~1" exit /b 0
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT missing=%~2"
exit /b 1

:abort_payload
goto done
:abort_cert_root
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT root certificate import failed -- NOTHING WRITTEN"
type "%OUT%\cert-root.txt"
goto done
:abort_cert_intermediate
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT intermediate certificate import failed -- NOTHING WRITTEN"
type "%OUT%\cert-intermediate.txt"
goto done
:abort_cert_publisher
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT publisher certificate import failed -- NOTHING WRITTEN"
type "%OUT%\cert-publisher.txt"
goto done
:abort_nvme
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT AppleNvme load failed -- NOTHING WRITTEN"
type "%OUT%\drvload-nvme.txt"
goto done
:abort_gate
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT read gate failed -- NOTHING WRITTEN"
type "%OUT%\gate.txt"
goto done
:abort_volume
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT Windows volume count is not exactly one -- NOTHING WRITTEN"
goto done
:abort_registry
call :emit "AURORA_BCM_WIFI_RECOVERY_ABORT offline registry update failed"
if exist "%OUT%\reg-load.txt" type "%OUT%\reg-load.txt"
goto done

:emit
echo %~1
goto :eof
:done
if "!HIVE_LOADED!"=="1" reg.exe unload HKLM\AURORA_WIFI_SYSTEM >nul 2>&1
call :emit "AURORA_BCM_WIFI_RECOVERY_END"
cmd.exe /k "title AURORA_BCM_WIFI_RECOVERY_ABORT"
exit /b 1
