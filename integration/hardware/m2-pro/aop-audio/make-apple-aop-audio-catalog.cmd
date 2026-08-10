@echo off
rem SPDX-License-Identifier: MIT
rem Build the AppleAopAudio catalog from the already-embed-signed .sys.
setlocal EnableExtensions EnableDelayedExpansion

set "MEDIA=%~1"
if "%MEDIA%"=="" exit /b 20
if not exist "%MEDIA%NTASI-APPLE-AOP-AUDIO-STAGE.TAG" exit /b 21
if not exist "%MEDIA%package\AppleAopAudio.inf" exit /b 22
if not exist "%MEDIA%package\AppleAopAudio.sys" exit /b 23
if not exist "%MEDIA%package\AppleAopAudio.cdf" exit /b 24
if not exist "%MEDIA%makecat\makecat.exe" exit /b 25
if not exist "%MEDIA%signing\signtool.exe" exit /b 26
if not exist "%MEDIA%signing\OEM_Test_Cert_2017.pfx" exit /b 27
if not exist "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" exit /b 28

if not exist "%MEDIA%results" mkdir "%MEDIA%results"
set "LOG=%MEDIA%results\make-catalog.log"
pushd "%MEDIA%package"
"%MEDIA%makecat\makecat.exe" -v AppleAopAudio.cdf >"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
popd
if not "!RESULT!"=="0" exit /b !RESULT!
if not exist "%MEDIA%package\AppleAopAudio.cat" exit /b 29

rem MakeCat alone produces an UNSIGNED catalog, which Windows will not accept:
rem the package installs only if the catalog itself carries a trusted signature.
rem Use the WDK SignTool in WinPE so Windows sees the same catalog format and
rem certificate chain as the normal Windows driver-signing workflow.
"%MEDIA%signing\signtool.exe" sign /v /fd SHA256 /f "%MEDIA%signing\OEM_Test_Cert_2017.pfx" /p "" /ac "%MEDIA%signing\OEM_Intermediate_Cert_2017.cer" "%MEDIA%package\AppleAopAudio.cat" >>"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
if not "!RESULT!"=="0" exit /b !RESULT!
exit /b 0
