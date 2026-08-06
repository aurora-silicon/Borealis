@echo off
REM Headless D3D11-on-DXVK-on-Vulkan-on-AGX execution ladder for J414s.
REM Modeled on gpu/vkd3d-port/run-headless-d3d12.cmd: stop at the first failed
REM rung, write one log per rung, and end with a single unambiguous marker.
setlocal enabledelayedexpansion

set HERE=%~dp0
if "%NTASI_DXVK_EVIDENCE_DIR%"=="" set NTASI_DXVK_EVIDENCE_DIR=%TEMP%\j414s-dxvk-evidence
if not exist "%NTASI_DXVK_EVIDENCE_DIR%" mkdir "%NTASI_DXVK_EVIDENCE_DIR%"

REM Capture DXVK's own view of adapter/feature selection alongside the probe
REM output. DXVK_LOG_PATH must be a directory; it writes <exename>_d3d11.log.
set DXVK_LOG_LEVEL=info
set DXVK_LOG_PATH=%NTASI_DXVK_EVIDENCE_DIR%
set DXVK_HUD=

echo === rung 0: what is actually on disk ===
dir "%HERE%" > "%NTASI_DXVK_EVIDENCE_DIR%\00-layout.log" 2>&1
type "%NTASI_DXVK_EVIDENCE_DIR%\00-layout.log"

echo.
echo === rung 1: is d3d11/dxgi a KnownDLL on this system? ===
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs" > "%NTASI_DXVK_EVIDENCE_DIR%\01-knowndlls.log" 2>&1
type "%NTASI_DXVK_EVIDENCE_DIR%\01-knowndlls.log"

echo.
echo === rung 2: d3d11probe (device + compute + graphics + readback) ===
"%HERE%d3d11probe-arm64.exe" > "%NTASI_DXVK_EVIDENCE_DIR%\02-d3d11probe.log" 2>&1
set RC=%ERRORLEVEL%
type "%NTASI_DXVK_EVIDENCE_DIR%\02-d3d11probe.log"
if not "%RC%"=="0" (
  echo.
  echo J414S_D3D11_SMOKE_FAIL rung=d3d11probe rc=%RC%
  exit /b %RC%
)

echo.
echo === DXVK log ===
if exist "%NTASI_DXVK_EVIDENCE_DIR%\d3d11probe-arm64_d3d11.log" type "%NTASI_DXVK_EVIDENCE_DIR%\d3d11probe-arm64_d3d11.log"
if exist "%NTASI_DXVK_EVIDENCE_DIR%\d3d11probe-arm64_dxgi.log" type "%NTASI_DXVK_EVIDENCE_DIR%\d3d11probe-arm64_dxgi.log"

echo.
echo J414S_D3D11_SMOKE_PASS
exit /b 0
