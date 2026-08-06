@echo off
REM Machine evidence for the DWM/system-wide-DXVK assessment. Read-only.
echo ############ 1. Is d3d11/dxgi a KnownDLL? ############
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs"
echo.
echo ############ 2. Display class: does ANY adapter publish a D3D UMD? ############
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}" /s /f UserModeDriverName
echo   ---- (also check the D3D12/DX12 UMD value name) ----
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}" /s /f OpenGLDriverName
echo.
echo ############ 3. Display adapters present ############
pnputil /enum-devices /class Display
echo.
echo ############ 4. What D3D modules does dwm.exe have loaded? ############
tasklist /m /fi "imagename eq dwm.exe"
echo.
echo ############ 5. AGX render node status ############
pnputil /enum-devices /instanceid "ACPI\NTAS0023\0"
echo.
echo ############ 6. AppleDisplay / basic display status ############
pnputil /enum-devices /class Display /connected
echo.
echo ############ DONE ############
