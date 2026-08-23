#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# Point every AppleAgxWddm registration at the package that is actually installed.
#
# WHY THIS EXISTS: pnputil installs a new package into a NEW DriverStore
# directory, and purging the old packages deletes the directories they lived in
# -- but three registrations keep pointing at the deleted directory, and nothing
# updates them unless PnP performs a full rebind. All three bit in one session:
#
#   1. Services\AppleAgxWddm\ImagePath
#        -> the driver never loads AT ALL. CM_PROB_DRIVER_FAILED_LOAD with
#           Kernel-PnP status 0xC000026C, and DriverEntry never executes, so it
#           looks exactly like a code regression. Hours were spent diffing PE
#           imports, sections, checksums, CFG config and signatures of a binary
#           Windows was never even opening.
#   2. SOFTWARE\Khronos\Vulkan\Drivers
#        -> Vulkan silently loads the OLD honeykrisp ICD, so a freshly deployed
#           Mesa/honeykrisp fix appears to do nothing.
#   3. Class\{4d36e968-...}\NNNN UserModeDriverName
#        -> DWM silently loads the OLD user-mode driver, so a freshly deployed
#           UMD fix appears to do nothing.
#
# Symptoms 2 and 3 are the dangerous ones: everything "works", the counters just
# report the previous build's behaviour, and you conclude the fix failed.
#
# Everything is flushed because these sessions end with an m1n1-level reset and
# Windows never writes the registry hive on a hard reset.
#
# Usage: repoint-registrations.sh          # repoint + report
#        repoint-registrations.sh --check  # report only, non-zero if stale
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODE="${1:-apply}"

read -r -d '' PS <<'PSEOF' || true
$apply = "__APPLY__" -eq "apply"
$sys = Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository" -Filter "AppleAgxWddm.sys" -Recurse -ErrorAction SilentlyContinue |
       Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $sys) { Write-Output "ERROR: no installed AppleAgxWddm.sys"; exit 1 }
$dir = $sys.Directory.FullName
Write-Output ("package dir : " + $dir)
$stale = 0

# 1. service ImagePath
$want = "\SystemRoot\System32\DriverStore\FileRepository\" + $sys.Directory.Name + "\AppleAgxWddm.sys"
$cur  = (Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Services\AppleAgxWddm" -ErrorAction SilentlyContinue).ImagePath
if ($cur -ne $want) {
  $stale++
  Write-Output ("ImagePath   : STALE -> " + $cur)
  if ($apply) {
    $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SYSTEM\CurrentControlSet\Services\AppleAgxWddm", $true)
    if ($k) { $k.SetValue("ImagePath", $want, [Microsoft.Win32.RegistryValueKind]::ExpandString); $k.Flush(); $k.Close(); Write-Output "ImagePath   : repointed" }
  }
} else { Write-Output "ImagePath   : ok" }

# 2. Vulkan ICD
$icd = Join-Path $dir "asahi_d3dkmt_icd.json"
if (Test-Path $icd) {
  $v = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SOFTWARE\Khronos\Vulkan\Drivers", $true)
  if ($v) {
    $names = @($v.GetValueNames())
    $bad = @($names | Where-Object { $_ -ne $icd })
    if ($bad.Count -gt 0 -or $names -notcontains $icd) {
      $stale++
      Write-Output ("VulkanICD   : STALE (" + $bad.Count + " wrong/dead entries)")
      if ($apply) {
        foreach ($n in $bad) { $v.DeleteValue($n, $false) }
        $v.SetValue($icd, 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        $v.Flush(); Write-Output "VulkanICD   : repointed"
      }
    } else { Write-Output "VulkanICD   : ok" }
    $v.Close()
  }
}

# 3. UserModeDriverName on the GPU devnode's class key
$umd = Join-Path $dir "AuroraD3D11Triton.dll"
$drv = (Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0024\0" -ErrorAction SilentlyContinue).Driver
if ($drv -and (Test-Path $umd)) {
  $ck  = "SYSTEM\CurrentControlSet\Control\Class\" + $drv
  $now = @((Get-ItemProperty -LiteralPath ("HKLM:\" + $ck) -ErrorAction SilentlyContinue).UserModeDriverName)
  if (($now | Select-Object -First 1) -ne $umd) {
    $stale++
    Write-Output ("UMD name    : STALE -> " + ($now | Select-Object -First 1))
    if ($apply) {
      $c = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($ck, $true)
      if ($c) { $c.SetValue("UserModeDriverName", [string[]]@($umd,$umd,$umd), [Microsoft.Win32.RegistryValueKind]::MultiString); $c.Flush(); $c.Close(); Write-Output "UMD name    : repointed" }
    }
  } else { Write-Output "UMD name    : ok" }
}

Write-Output ("stale count : " + $stale)
if (-not $apply -and $stale -gt 0) { exit 1 }
PSEOF

if [ "$MODE" = "--check" ]; then PS="${PS//__APPLY__/check}"; else PS="${PS//__APPLY__/apply}"; fi
"$HERE/guest-ps.sh" "$PS"
