@echo off
REM Compatibility entry point. The PowerShell runner owns timeout enforcement,
REM fresh evidence directories, provenance capture, and semantic PASS checks.
setlocal EnableExtensions
powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0run-d3d11-smoke.ps1" %*
exit /b %errorlevel%
