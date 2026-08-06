@echo off
REM Capture everything needed to root-cause the vkcompute access violation,
REM in one run, and leave it in one file to hand back to the build host.
REM
REM   capture-fault.cmd  [output-file]
REM
REM Run it from the directory containing vkcompute-arm64.exe.  Default output
REM is %TEMP%\vkfault-capture.txt.
REM
REM Notes that cost us a day already:
REM   * The AGX compiler's debug variable is AGX_MESA_DEBUG, and the winsys's
REM     is ASAHI_MESA_DEBUG.  AGX_DEBUG is not read by anything, and "all" is
REM     not a valid value for either -- they take comma-separated flag names.
REM     A previous run set AGX_DEBUG=all and concluded "no additional output",
REM     which was a statement about the variable name, not about the driver.
REM   * %ERRORLEVEL% expands when the LINE is parsed, not when the command
REM     runs, so a single-line `prog & echo %ERRORLEVEL%` always prints the
REM     PREVIOUS exit code.  This script uses delayed expansion throughout.
setlocal enabledelayedexpansion

set "HERE=%~dp0"
set "OUT=%~1"
if "%OUT%"=="" set "OUT=%TEMP%\vkfault-capture.txt"
if exist "%OUT%" del "%OUT%"

set "EXE=%HERE%vkcompute-arm64.exe"
if not exist "%EXE%" (
  echo capture-fault: %EXE% not found; run this from the directory holding it
  exit /b 2
)

call :section "0. identity of what is actually running"
call :run certutil -hashfile "%EXE%" SHA256
if defined VK_DRIVER_FILES call :run cmd /c echo VK_DRIVER_FILES=%VK_DRIVER_FILES%
call :run cmd /c type "%VK_DRIVER_FILES%"

call :section "1. baseline, no driver debug"
call :runexe

call :section "2. compiler debug (AGX_MESA_DEBUG, the correct variable)"
set "AGX_MESA_DEBUG=shaders,verbose,internal,noopt,nosched"
call :runexe
set "AGX_MESA_DEBUG="

call :section "3. winsys debug + synchronous submission"
set "ASAHI_MESA_DEBUG=sync,scratch,resource"
call :runexe
set "ASAHI_MESA_DEBUG="

call :section "4. shader disk cache disabled"
set "MESA_SHADER_CACHE_DISABLE=true"
set "MESA_GLSL_CACHE_DISABLE=1"
call :runexe
set "MESA_SHADER_CACHE_DISABLE="
set "MESA_GLSL_CACHE_DISABLE="

call :section "5. single-threaded compile (rules out a worker thread)"
set "MESA_NO_ASYNC_COMPILE=1"
set "mesa_glthread=false"
call :runexe
set "MESA_NO_ASYNC_COMPILE="
set "mesa_glthread="

call :section "6. graphics pipeline instead of compute (vkcube --offscreen)"
if exist "%HERE%vkcube-arm64.exe" (
  call :runexe2 "%HERE%vkcube-arm64.exe" --offscreen
) else (
  echo vkcube-arm64.exe not present; skipped >> "%OUT%"
)

echo. >> "%OUT%"
echo ################ CAPTURE COMPLETE ################ >> "%OUT%"
echo Wrote %OUT%
type "%OUT%"
exit /b 0

:section
echo. >> "%OUT%"
echo ################ %~1 ################ >> "%OUT%"
exit /b 0

:run
echo $ %* >> "%OUT%"
%* >> "%OUT%" 2>&1
exit /b 0

:runexe
echo $ vkcompute-arm64.exe -v >> "%OUT%"
"%EXE%" -v >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
exit /b 0

:runexe2
echo $ %~1 %~2 >> "%OUT%"
"%~1" %~2 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
exit /b 0
