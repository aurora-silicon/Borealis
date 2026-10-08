@echo off
if /i not "%SystemDrive%"=="X:" exit /b 1
mkdir X:\n1\startup-attempt >nul 2>&1
if errorlevel 1 exit /b 1
set AURORA_N1_STAGE=packages
call X:\mtp\install-bth-catalog.cmd
if errorlevel 1 goto failed
call X:\mtp\install-frontends.cmd
if errorlevel 1 goto failed
set AURORA_N1_STAGE=le-enumerator-install
call X:\mtp\install-bthle.cmd
if errorlevel 1 goto failed
set AURORA_N1_STAGE=control-install
cd /d X:\mtp
trust-test-certs.exe
if errorlevel 1 goto failed
makecat.exe /v AppleCentauriControl.cdf
if errorlevel 1 goto failed
signtool.exe sign /fd SHA256 /f OEM_Test_Cert_2017.pfx /p "" AppleCentauriControl.cat
if errorlevel 1 goto failed
pnputil /add-driver AppleCentauriControl.inf /install
if errorlevel 1 goto failed
set AURORA_N1_STAGE=firmware-startup
X:\n1\ControlStartup.exe
if errorlevel 1 goto failed
set AURORA_N1_STAGE=bluetooth-radio
X:\mtp\BthRadioInspect.exe
if errorlevel 1 goto failed
X:\mtp\WifiInspect.exe
if errorlevel 1 goto failed
echo AURORA_N1_AUTOSTART_COMPLETE>X:\n1\startup.done
type X:\n1\startup.done
exit /b 0
:failed
set AURORA_N1_ERROR=%errorlevel%
echo AURORA_N1_AUTOSTART_FAILED stage=%AURORA_N1_STAGE% error=%AURORA_N1_ERROR%>X:\n1\startup.failed
type X:\n1\startup.failed
exit /b 1
