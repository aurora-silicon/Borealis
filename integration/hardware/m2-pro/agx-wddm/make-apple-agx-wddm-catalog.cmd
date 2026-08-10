@echo off
rem SPDX-License-Identifier: MIT
rem Build and sign the AppleAgxWddm catalog from the already-embed-signed .sys.
setlocal EnableExtensions EnableDelayedExpansion

set "MEDIA=%~1"
if "%MEDIA%"=="" exit /b 20
if not exist "%MEDIA%NTASI-APPLE-AGX-WDDM-STAGE.TAG" exit /b 21
if not exist "%MEDIA%package\AppleAgxWddm.inf" exit /b 22
if not exist "%MEDIA%package\AppleAgxWddm.sys" exit /b 23
if not exist "%MEDIA%package\AppleAgxWddm.cdf" exit /b 24
rem The CDF hashes the complete render bundle. MakeCat must see every member.
if not exist "%MEDIA%package\AuroraD3D11Triton.dll" exit /b 30
if not exist "%MEDIA%package\dxvk_d3d11.dll" exit /b 31
if not exist "%MEDIA%package\dxvk_dxgi.dll" exit /b 32
if not exist "%MEDIA%package\vulkan_asahi.dll" exit /b 33
if not exist "%MEDIA%package\asahi_d3dkmt_icd.json" exit /b 34
if not exist "%MEDIA%makecat\makecat.exe" exit /b 25
if not exist "%MEDIA%signing\signtool.exe" exit /b 26
if not exist "%MEDIA%signing\OEM_Test_Cert_2017.pfx" exit /b 27
if not exist "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" exit /b 28

if not exist "%MEDIA%results" mkdir "%MEDIA%results"
set "LOG=%MEDIA%results\make-catalog.log"
pushd "%MEDIA%package"
"%MEDIA%makecat\makecat.exe" -v AppleAgxWddm.cdf >"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
popd
if not "!RESULT!"=="0" exit /b !RESULT!
if not exist "%MEDIA%package\AppleAgxWddm.cat" exit /b 29

rem Use the WDK SignTool in WinPE so Windows sees the same catalog format and
rem certificate chain as the normal Windows driver-signing workflow.
"%MEDIA%signing\signtool.exe" sign /v /fd SHA256 /f "%MEDIA%signing\OEM_Test_Cert_2017.pfx" /p "" /ac "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" "%MEDIA%package\AppleAgxWddm.cat" >>"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
if not "!RESULT!"=="0" exit /b !RESULT!
exit /b 0
