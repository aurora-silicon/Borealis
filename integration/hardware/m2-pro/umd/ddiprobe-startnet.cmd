@echo off
rem SPDX-License-Identifier: MIT
rem Milestone 0 in the WinPE VM: run aurora-ddiprobe.exe against the built
rem AuroraD3D11.dll, with Microsoft's ARM64 d3d11.dll/dxgi.dll staged BESIDE
rem the probe so Stage B resolves them from the application directory.  WinPE
rem itself ships no D3D user-mode runtime (umd/README.md §4.2), which is
rem exactly why the runtime DLLs travel on the stage media.
setlocal EnableExtensions EnableDelayedExpansion

wpeinit
set "MEDIA="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    if exist "%%D:\NTASI-AURORA-DDIPROBE-STAGE.TAG" set "MEDIA=%%D:\"
)
if "%MEDIA%"=="" (
    echo 20>X:\ntasi-aurora-ddiprobe.result
    wpeutil shutdown
    exit /b 20
)

if not exist "%MEDIA%results" mkdir "%MEDIA%results"

rem Run 1 -- the shipping artifact.  The canonical Milestone 0 result.
rem The probe binary's directory is the DLL search anchor: AuroraD3D11.dll,
rem d3d11.dll, dxgi.dll and DXCore.dll all sit beside it on the media.
"%MEDIA%aurora-ddiprobe.exe" "%MEDIA%AuroraD3D11.dll" > "%MEDIA%results\ddiprobe.log" 2>&1
set "RESULT=!ERRORLEVEL!"
echo !RESULT!>"%MEDIA%results\ddiprobe.result"

rem Run 2 -- the KMT-diagnostic variant.  Same driver plus 37 logging D3DKMT*
rem stubs; whatever the runtime resolves from the software module lands in
rem kmt-diag.log beside the DLL.  Diagnostic only: its exit code is recorded
rem but does not gate the run.
if exist "%MEDIA%AuroraD3D11_diag.dll" (
    del /q "%MEDIA%kmt-diag.log" 2>nul
    "%MEDIA%aurora-ddiprobe.exe" "%MEDIA%AuroraD3D11_diag.dll" > "%MEDIA%results\ddiprobe-diag.log" 2>&1
    echo !ERRORLEVEL!>"%MEDIA%results\ddiprobe-diag.result"
    if exist "%MEDIA%kmt-diag.log" copy /y "%MEDIA%kmt-diag.log" "%MEDIA%results\kmt-diag.log" >nul
)

wpeutil shutdown
exit /b !RESULT!
