@echo off
rem SPDX-License-Identifier: MIT
rem RAM-only native-AIC HAL canary. Never modifies the internal Windows image.
setlocal EnableExtensions
set "AURORA_BUILD=native-aic-live-winpe-canary-v2"
set "STAGE=X:\"
set "OUT=X:\results"
if not exist "%OUT%" mkdir "%OUT%" >nul 2>&1

echo AURORA_AIC_CANARY_BEGIN build=%AURORA_BUILD% candidate=@CANDIDATE_SHA256@
call :require_file "%STAGE%Windows\System32\HalExtAppleInterruptController.dll" live-hal
if errorlevel 1 goto done
call :require_file "%STAGE%NTASI-AIC-CANARY.TAG" canary-tag
if errorlevel 1 goto done
call :require_file "%STAGE%NTASI-APPLE-NVME-STAGE.TAG" nvme-tag
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.inf" nvme-inf
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.sys" nvme-sys
if errorlevel 1 goto done
call :require_file "%STAGE%package\AppleNvme.cat" nvme-cat
if errorlevel 1 goto done
call :require_file "%STAGE%readgate\aurora-readgate.exe" read-gate
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Root_CA_2017.cer" root-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" intermediate-cert
if errorlevel 1 goto done
call :require_file "%STAGE%certs\OEM_Test_Cert_2017.cer" publisher-cert
if errorlevel 1 goto done

rem This proves only that the byte-compared payload reached WinPE. The host must
rem independently prove the loaded module, BCM-class controller, and anchored
rem HAL map before accepting the canary; reaching this shell is not HAL proof.
type "%STAGE%NTASI-AIC-CANARY.TAG"
echo AURORA_AIC_CANARY_HAL_PAYLOAD_PRESENT candidate=@CANDIDATE_SHA256@

rem These stores and all result files live in the disposable RAM WinPE only.
certutil.exe -addstore -f Root "%STAGE%certs\OEM_Root_CA_2017.cer" >"%OUT%\cert-root.txt" 2>&1
if errorlevel 1 goto abort_cert_root
certutil.exe -addstore -f CA "%STAGE%certs\OEM_Intermediate_Cert_2017.cer" >"%OUT%\cert-intermediate.txt" 2>&1
if errorlevel 1 goto abort_cert_intermediate
certutil.exe -addstore -f TrustedPublisher "%STAGE%certs\OEM_Test_Cert_2017.cer" >"%OUT%\cert-publisher.txt" 2>&1
if errorlevel 1 goto abort_cert_publisher
echo AURORA_AIC_CANARY_CERTS_READY

rem AppleNvme and the read gate exercise real device interrupt delivery. The
rem gate opens the measured ANS disk read-only and performs no offline writes.
echo AURORA_AIC_CANARY_NVME_LOAD_BEGIN
drvload.exe "%STAGE%package\AppleNvme.inf" >"%OUT%\drvload-nvme.txt" 2>&1
if errorlevel 1 goto abort_nvme
echo AURORA_AIC_CANARY_NVME_LOAD_END rc=0
echo AURORA_AIC_CANARY_READ_GATE_BEGIN
"%STAGE%readgate\aurora-readgate.exe" --locate-windows >"%OUT%\gate.txt" 2>&1
if errorlevel 1 goto abort_gate
type "%OUT%\gate.txt"
echo AURORA_AIC_CANARY_READ_GATE_END rc=0
echo AURORA_AIC_CANARY_GUEST_PASS candidate=@CANDIDATE_SHA256@
title AURORA_AIC_CANARY_GUEST_PASS
exit /b 0

:abort_cert_root
echo AURORA_AIC_CANARY_ABORT certificate store=Root
type "%OUT%\cert-root.txt"
goto done
:abort_cert_intermediate
echo AURORA_AIC_CANARY_ABORT certificate store=CA
type "%OUT%\cert-intermediate.txt"
goto done
:abort_cert_publisher
echo AURORA_AIC_CANARY_ABORT certificate store=TrustedPublisher
type "%OUT%\cert-publisher.txt"
goto done
:abort_nvme
echo AURORA_AIC_CANARY_ABORT AppleNvme drvload failed
if exist "%OUT%\drvload-nvme.txt" type "%OUT%\drvload-nvme.txt"
goto done
:abort_gate
echo AURORA_AIC_CANARY_ABORT read gate failed
if exist "%OUT%\gate.txt" type "%OUT%\gate.txt"
goto done

:require_file
if exist "%~1" exit /b 0
echo AURORA_AIC_CANARY_ABORT missing=%~2 path=%~1
exit /b 1

:done
title AURORA_AIC_CANARY_ABORT
exit /b 1
