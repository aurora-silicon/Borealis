@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem Audit or prepare an existing internal Windows installation for ANS boot.
rem No target-storage write occurs unless the fourth argument is exactly
rem APPLY-CONFIRMED. Audit-only mode writes evidence to the stage media.
rem Usage: prepare-apple-nvme-internal-boot.cmd MEDIA ESP WINDOWS DISK-GUID ESP-GUID WINDOWS-GUID [APPLY-CONFIRMED]

set "MEDIA=%~d1\"
set "ESP=%~d2"
set "WINDOWS=%~d3"
set "DISK_GUID=%~4"
set "ESP_GUID=%~5"
set "WINDOWS_GUID=%~6"
set "APPLY=%~7"
if "%MEDIA%"=="\" set "MEDIA=%~d0\"

if "%ESP%"=="" exit /b 20
if "%WINDOWS%"=="" exit /b 21
if /I "%ESP%"=="%WINDOWS%" exit /b 22
if "%DISK_GUID%"=="" exit /b 26
if "%ESP_GUID%"=="" exit /b 27
if "%WINDOWS_GUID%"=="" exit /b 28
set "BCD_STORE=%ESP%\EFI\Microsoft\Boot\BCD"
set "BCD_BACKUP=%ESP%\EFI\Microsoft\Boot\BCD.AuroraPreAns"

if not exist "%MEDIA%NTASI-APPLE-NVME-STAGE.TAG" exit /b 10
if not exist "%MEDIA%package\BUILD-MODE.txt" exit /b 11
findstr.exe /x /c:"mode=internal-boot" "%MEDIA%package\BUILD-MODE.txt" >nul 2>&1
if errorlevel 1 exit /b 12
if not exist "%BCD_STORE%" exit /b 23
if not exist "%WINDOWS%\Windows\System32\winload.efi" exit /b 24
if not exist "%WINDOWS%\Windows\System32\config\SYSTEM" exit /b 25

if not exist "%MEDIA%results" mkdir "%MEDIA%results"
set "LOG=%MEDIA%results\internal-boot-prepare.log"
call :main >"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
echo !RESULT!>"%MEDIA%results\internal-boot-prepare.result"
type "%LOG%"
exit /b !RESULT!

:run
echo.
echo ^> %*
%*
if errorlevel 1 exit /b !ERRORLEVEL!
exit /b 0

:restore_bcd
echo Restoring the pre-change BCD after a failed update.
copy /b /y "%BCD_BACKUP%" "%BCD_STORE%" >nul
exit /b 0

:main
echo Aurora Silicon internal ANS boot preparation
echo Stage media: %MEDIA%
echo EFI system partition: %ESP%
echo Offline Windows partition: %WINDOWS%
echo BCD store: %BCD_STORE%
echo Expected GPT disk: %DISK_GUID%
echo Expected ESP partition: %ESP_GUID%
echo Expected Windows partition: %WINDOWS_GUID%

rem Prove the supplied volume letters resolve to the exact GPT identities
rem measured by Mu before considering any target write.
call :run powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%MEDIA%set-qualified-ans-bcd.ps1" -Mode Audit -StorePath "%BCD_STORE%" -EspRoot "%ESP%" -WindowsRoot "%WINDOWS%" -DiskGuid "%DISK_GUID%" -EspGuid "%ESP_GUID%" -WindowsGuid "%WINDOWS_GUID%"
if errorlevel 1 exit /b 29

rem This enumeration is the authoritative, read-only first phase. It proves
rem the store and default loader are parseable before any driver or BCD write.
call :run bcdedit.exe /store "%BCD_STORE%" /enum all /v
if errorlevel 1 exit /b 30
bcdedit.exe /store "%BCD_STORE%" /enum all /v >"%MEDIA%results\internal-bcd-before.txt" 2>&1
call :run bcdedit.exe /store "%BCD_STORE%" /enum {default} /v
if errorlevel 1 exit /b 31

if /I not "%APPLY%"=="APPLY-CONFIRMED" (
    echo.
    echo AUDIT-ONLY PASS: only stage-media evidence was written; target BCD, registry, and driver store are unchanged.
    echo Re-run with APPLY-CONFIRMED only after the Mu GUID audit proves the intended ESP and Windows volume.
    exit /b 0
)

rem Preserve the exact pre-ANS store and refuse to trample earlier evidence.
if exist "%BCD_BACKUP%" (
    echo Refusing to overwrite existing BCD backup: %BCD_BACKUP%
    exit /b 32
)
call :run copy /b /v "%BCD_STORE%" "%BCD_BACKUP%"
if errorlevel 1 exit /b 33

rem Install and verify the boot-start miniport first. The callee resolves the
rem offline SYSTEM hive's Select\Default control set and proves SART3 Start=0.
call "%MEDIA%install-apple-nvme-offline.cmd" "%MEDIA%" "%WINDOWS%"
if errorlevel 1 (
    echo AppleNvme offline installation failed; BCD remains unchanged.
    exit /b 34
)

rem Use Microsoft's qualified-partition WMI API so the BCD embeds both the
rem measured GPT disk GUID and unique partition GUID. Drive-letter-only
rem assignments are intentionally not used for this cross-firmware repair.
call :run powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%MEDIA%set-qualified-ans-bcd.ps1" -Mode Apply -StorePath "%BCD_STORE%" -EspRoot "%ESP%" -WindowsRoot "%WINDOWS%" -DiskGuid "%DISK_GUID%" -EspGuid "%ESP_GUID%" -WindowsGuid "%WINDOWS_GUID%"
if errorlevel 1 (call :restore_bcd & exit /b 40)
call :run bcdedit.exe /store "%BCD_STORE%" /set {default} path \Windows\system32\winload.efi
if errorlevel 1 (call :restore_bcd & exit /b 43)
call :run bcdedit.exe /store "%BCD_STORE%" /set {default} testsigning on
if errorlevel 1 (call :restore_bcd & exit /b 44)

bcdedit.exe /store "%BCD_STORE%" /enum all /v >"%MEDIA%results\internal-bcd-after.txt" 2>&1
if errorlevel 1 (call :restore_bcd & exit /b 45)
echo Internal Windows BCD and AppleNvme boot-start package prepared successfully.
echo Backup: %BCD_BACKUP%
exit /b 0
