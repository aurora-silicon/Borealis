@echo off
rem SPDX-License-Identifier: MIT
rem Runs inside a throwaway WinPE VM: ARM64 InfVerif over the display INF,
rem then MakeCat over the already-Authenticode-signed package.  InfVerif runs
rem FIRST so an INF defect fails before a catalog is ever produced.
setlocal EnableExtensions EnableDelayedExpansion

set "MEDIA=%~1"
if "%MEDIA%"=="" exit /b 20
if not exist "%MEDIA%NTASI-APPLE-DISPLAY-STAGE.TAG" exit /b 21
if not exist "%MEDIA%package\AppleDisplay.inf" exit /b 22
if not exist "%MEDIA%package\AppleDisplay.sys" exit /b 23
if not exist "%MEDIA%package\AppleDisplay.cdf" exit /b 24
if not exist "%MEDIA%makecat\makecat.exe" exit /b 25
if not exist "%MEDIA%tools\infverif.exe" exit /b 26

if not exist "%MEDIA%results" mkdir "%MEDIA%results"
set "INFLOG=%MEDIA%results\infverif.log"
set "LOG=%MEDIA%results\make-catalog.log"

"%MEDIA%tools\infverif.exe" /w /v "%MEDIA%package\AppleDisplay.inf" >"%INFLOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
if not "!RESULT!"=="0" exit /b 30

pushd "%MEDIA%package"
"%MEDIA%makecat\makecat.exe" -v AppleDisplay.cdf >"%LOG%" 2>&1
set "RESULT=!ERRORLEVEL!"
popd
if not "!RESULT!"=="0" exit /b !RESULT!
if not exist "%MEDIA%package\AppleDisplay.cat" exit /b 27
exit /b 0
