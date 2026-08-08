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

call :section "3. winsys debug + synchronous submission"
set "ASAHI_MESA_DEBUG=sync,scratch,resource"
call :runexe
set "ASAHI_MESA_DEBUG="

call :section "L0. MAP ALIASING -- handle -> user_va pairing"
REM NOT A BUG, resolved 2026-08-06. The earlier reading of this section -- four
REM distinct KMD handles mapped to ONE CPU address -- was a false positive. The
REM probe sampled each address with its own map/unmap pair, and vkUnmapMemory
REM reaches GEM_MUNMAP, which releases the user VA; Windows then hands the
REM freed 64 KiB slot straight back to the next mapping. Addresses sampled one
REM at a time are SUPPOSED to repeat. The probe now samples all four with the
REM mappings simultaneously live, which is the only form of the check that can
REM distinguish aliasing from VA recycling. NTAGX_MMAP lines still pair each
REM handle with the user_va GEM_MMAP returned, which remains useful for
REM correlating against GPU VAs.
set "NTAGX_BO_LOG=1"
echo $ NTAGX_BO_LOG=1 vkcompute-arm64.exe -v --mode fill >> "%OUT%"
"%EXE%" -v --mode fill >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
set "NTAGX_BO_LOG="

call :section "L1. IDENTITY: BO handles + GPU VAs vs CPU VAs (fill, memtype 0)"
set "NTAGX_BO_LOG=1"
set "NTAGX_SUBMIT_LOG=1"
echo $ NTAGX_BO_LOG=1 NTAGX_SUBMIT_LOG=1 vkcompute-arm64.exe -v --mode fill >> "%OUT%"
"%EXE%" -v --mode fill >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
set "NTAGX_BO_LOG="
set "NTAGX_SUBMIT_LOG="

call :section "L2. EMPTY command buffer -- does 'nothing' still take ~13 ms?"
echo $ vkcompute-arm64.exe -v --mode empty >> "%OUT%"
"%EXE%" -v --mode empty >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "L3. WORK SCALING -- 1 fill vs 1000 fills; does latency move?"
echo $ vkcompute-arm64.exe -v --mode fill --fills 1 >> "%OUT%"
"%EXE%" -v --mode fill --fills 1 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
echo $ vkcompute-arm64.exe -v --mode fill --fills 1000 >> "%OUT%"
"%EXE%" -v --mode fill --fills 1000 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "L4. REPEAT -- 8 submissions of one buffer, per-fence latency"
echo $ vkcompute-arm64.exe -v --mode fill --repeat 8 >> "%OUT%"
"%EXE%" -v --mode fill --repeat 8 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "L5. UNCACHED memory type 1 (0x7, no HOST_CACHED)"
echo $ vkcompute-arm64.exe -v --mode fill --memtype 1 >> "%OUT%"
"%EXE%" -v --mode fill --memtype 1 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
echo $ vkcompute-arm64.exe -v --memtype 1 >> "%OUT%"
"%EXE%" -v --memtype 1 >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"

call :section "L6. const + full on memtype 0, with submit log"
set "NTAGX_SUBMIT_LOG=1"
echo $ NTAGX_SUBMIT_LOG=1 vkcompute-arm64.exe -v --mode const >> "%OUT%"
"%EXE%" -v --mode const >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
echo $ NTAGX_SUBMIT_LOG=1 vkcompute-arm64.exe -v >> "%OUT%"
"%EXE%" -v >> "%OUT%" 2>&1
echo REAL_EXIT=!ERRORLEVEL! >> "%OUT%"
set "NTAGX_SUBMIT_LOG="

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
