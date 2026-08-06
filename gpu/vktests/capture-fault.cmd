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
REM Output location. Prefer NTASI_CAPTURE_OUT (an environment variable is
REM immune to cmd's argument parsing); then argv; then a default beside this
REM script rather than under %TEMP%.
REM
REM Why not argv alone: over SSH the whole command line arrives as ONE string
REM and cmd treats '=' as a token separator, so
REM   capture-fault.cmd C:\Users\x\AppData\Local\Temp\out.txt
REM parses fine but a caller-quoted "OUT=...\out.txt" form does not, and the
REM %TEMP% default expands to a path that has tripped this already.
set "OUT=%NTASI_CAPTURE_OUT%"
if not defined OUT set "OUT=%~1"
if not defined OUT set "OUT=%HERE%vkfault-capture.txt"
if exist "%OUT%" del "%OUT%" >nul 2>&1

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

call :section "5b. ladder: fill (no shader at all)"
echo $ vkcompute-arm64.exe -v --mode fill >> "%OUT%"
"%EXE%" -v --mode fill >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "5c. ladder: const (dispatch writes 0xC0FFEE00+i, never reads src)"
echo $ vkcompute-arm64.exe -v --mode const >> "%OUT%"
"%EXE%" -v --mode const >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "5c-nosoft. const with soft faults DISABLED"
REM agx_has_soft_fault() is (params.features & FEATURE_SOFT_FAULTS) &&
REM !(debug & AGX_DBG_NOSOFT).  With soft faults on, an unmapped GPU access is
REM silently dropped rather than faulting -- which is EXACTLY "the fence
REM signals and nothing was written".  This also changes the compiler's device
REM key (agx_gather_device_key), so it recompiles the shader.  If the symptom
REM changes here, the GPU page tables are not what the driver thinks they are.
set "ASAHI_MESA_DEBUG=nosoft"
echo $ ASAHI_MESA_DEBUG=nosoft vkcompute-arm64.exe -v --mode const >> "%OUT%"
"%EXE%" -v --mode const >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
set "ASAHI_MESA_DEBUG="

call :section "5d. command-stream trace (agxdecode)"
set "ASAHI_MESA_DEBUG=trace"
echo $ ASAHI_MESA_DEBUG=trace vkcompute-arm64.exe -v --mode const >> "%OUT%"
"%EXE%" -v --mode const >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
set "ASAHI_MESA_DEBUG="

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
