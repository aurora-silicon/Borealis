@echo off
rem SPDX-License-Identifier: MIT
rem Launch the authenticated serial recovery server. This action deliberately
rem does not modify an offline Windows installation or reboot the target.
setlocal EnableExtensions EnableDelayedExpansion
set "ROOT=X:\AuroraRecovery"
set "RESULTS=X:\results"
if not exist "%RESULTS%" mkdir "%RESULTS%" >nul 2>&1
set "LOG=%RESULTS%\serial-recovery-launch.log"

echo AURORA_SERIAL_RECOVERY_BEGIN>"%LOG%"
if not exist "%ROOT%\AppleSerial\AppleSerial.inf" goto missing
if not exist "%ROOT%\AppleSerial\AppleSerial.sys" goto missing
if not exist "%ROOT%\AppleSerial\AppleSerial.cat" goto missing
if not exist "%ROOT%\aurora-winpe-agent.exe" goto missing
if not exist "%ROOT%\auth.key" goto missing
if not exist "X:\certs\OEM_Root_CA_2017.cer" goto missing
if not exist "X:\certs\OEM_Intermediate_Cert_2017.cer" goto missing
if not exist "X:\certs\OEM_Test_Cert_2017.cer" goto missing

certutil.exe -addstore -f Root "X:\certs\OEM_Root_CA_2017.cer" >>"%LOG%" 2>&1
if errorlevel 1 goto certfail
certutil.exe -addstore -f CA "X:\certs\OEM_Intermediate_Cert_2017.cer" >>"%LOG%" 2>&1
if errorlevel 1 goto certfail
certutil.exe -addstore -f TrustedPublisher "X:\certs\OEM_Test_Cert_2017.cer" >>"%LOG%" 2>&1
if errorlevel 1 goto certfail

rem This is the immutable package used by full Windows, not a WinPE-only UART.
drvload.exe "%ROOT%\AppleSerial\AppleSerial.inf" >>"%LOG%" 2>&1
set "DRVLOAD_RC=!ERRORLEVEL!"
echo AURORA_SERIAL_RECOVERY_DRVLOAD rc=!DRVLOAD_RC!>>"%LOG%"
if not "!DRVLOAD_RC!"=="0" goto driverfail

echo AURORA_SERIAL_RECOVERY_AGENT_START>>"%LOG%"
"%ROOT%\aurora-winpe-agent.exe" --key "%ROOT%\auth.key" --port COM1 --timeout-seconds 120 >>"%LOG%" 2>&1
set "AGENT_RC=!ERRORLEVEL!"
echo AURORA_SERIAL_RECOVERY_AGENT_EXIT rc=!AGENT_RC!>>"%LOG%"
goto hold

:missing
echo AURORA_SERIAL_RECOVERY_ABORT missing sealed payload>>"%LOG%"
goto hold
:certfail
echo AURORA_SERIAL_RECOVERY_ABORT certificate trust setup failed>>"%LOG%"
goto hold
:driverfail
echo AURORA_SERIAL_RECOVERY_ABORT AppleSerial drvload failed rc=!DRVLOAD_RC!>>"%LOG%"
:hold
type "%LOG%"
cmd.exe /k "title AURORA_SERIAL_RECOVERY_HOLD"
exit /b 1
