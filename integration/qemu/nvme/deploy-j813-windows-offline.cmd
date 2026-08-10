@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem This script runs only in the disposable QEMU WinPE guest created by
rem tools/build-j813-windows-offline-qemu.sh.  QEMU presents exactly one NVMe
rem disk (disk 0), the Windows setup ISO, and a small result volume.  Never run
rem this script against a physical machine.

set "SETUP="
set "RESULT="
set "DRIVER="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    if exist "%%D:\AURORA-J813-SETUP.TAG" set "SETUP=%%D:"
    if exist "%%D:\AURORA-J813-RESULT.TAG" set "RESULT=%%D:"
    if exist "%%D:\NTASI-APPLE-NVME-STAGE.TAG" set "DRIVER=%%D:"
)

if "%RESULT%"=="" exit /b 20
set "LOG=%RESULT%\j813-windows-deploy.log"
call :main >"%LOG%" 2>&1
set "RC=!ERRORLEVEL!"
echo !RC!>"%RESULT%\j813-windows-deploy.result"
type "%LOG%"
wpeutil shutdown
exit /b !RC!

:run
echo.
echo ^> %*
%*
if errorlevel 1 exit /b !ERRORLEVEL!
exit /b 0

:main
echo Aurora Silicon J813 offline Windows deployment
echo Policy: QEMU-only, disk 0, Windows 11 Pro ARM64, NTFS 16 KiB clusters
echo Setup: %SETUP%
echo Result: %RESULT%
if "%SETUP%"=="" exit /b 21
if not exist "%SETUP%\sources\install.wim" exit /b 22

set "DPS=%TEMP%\j813-windows-diskpart.txt"
>"%DPS%" echo select disk 0
>>"%DPS%" echo clean
>>"%DPS%" echo convert gpt
>>"%DPS%" echo create partition efi size=512
>>"%DPS%" echo format quick fs=fat32 label=AURORA_ESP
>>"%DPS%" echo assign letter=S
>>"%DPS%" echo create partition msr size=16
>>"%DPS%" echo create partition primary
>>"%DPS%" echo format quick fs=ntfs unit=16384 label=WINDOWS
>>"%DPS%" echo assign letter=W
>>"%DPS%" echo list partition
>>"%DPS%" echo list volume

call :run diskpart.exe /s "%DPS%"
if errorlevel 1 exit /b !ERRORLEVEL!
if not exist S:\ exit /b 23
if not exist W:\ exit /b 24

call :run fsutil.exe fsinfo ntfsinfo W:
if errorlevel 1 exit /b !ERRORLEVEL!
fsutil.exe fsinfo ntfsinfo W: | findstr.exe /i /r /c:"Bytes Per Cluster.*16384" >nul
if errorlevel 1 (
    echo ERROR: Windows volume is not using 16384-byte allocation units.
    exit /b 25
)

call :run dism.exe /Apply-Image /ImageFile:"%SETUP%\sources\install.wim" /Index:3 /ApplyDir:W:\
if errorlevel 1 exit /b !ERRORLEVEL!

if "%DRIVER%"=="" (
    echo AppleNvme internal-boot package absent; leaving driver injection pending.
) else (
    echo AppleNvme stage: %DRIVER%
    call "%DRIVER%\install-apple-nvme-offline.cmd" "%DRIVER%\" W:
    if errorlevel 1 exit /b !ERRORLEVEL!
)

call :run bcdboot.exe W:\Windows /s S: /f UEFI /v
if errorlevel 1 exit /b !ERRORLEVEL!
if not exist S:\EFI\Boot mkdir S:\EFI\Boot
call :run copy /y S:\EFI\Microsoft\Boot\bootmgfw.efi S:\EFI\Boot\bootaa64.efi
if errorlevel 1 exit /b !ERRORLEVEL!

rem Mu has Secure Boot disabled.  The AppleNvme development package is test
rem signed, so keep the on-disk BCD explicit and deterministic.
call :run bcdedit.exe /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on
if errorlevel 1 exit /b !ERRORLEVEL!
call :run bcdedit.exe /store S:\EFI\Microsoft\Boot\BCD /set {bootmgr} timeout 3
if errorlevel 1 exit /b !ERRORLEVEL!

echo aurora.j813.windows.offline.v1>W:\AURORA-J813-WINDOWS.TAG
echo PASS: Windows 11 Pro ARM64 applied and ESP populated.
exit /b 0
