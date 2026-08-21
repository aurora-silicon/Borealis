#!/usr/bin/env bash
# Install a staged AppleAgxWddm package on the guest and prove it will bind on
# the NEXT boot. Install -> purge older packages -> verify Best Ranked. It never
# reboots and never restarts the devnode: that is a separate, explicit step.
#
# WHY THIS ORDER
#   pnputil's /install triggers an automatic devnode restart. If the GPU node is
#   live, that restart races the driver's own start and the start is cancelled
#   (STATUS_CANCELLED), which looks exactly like a driver bug. So deploy with the
#   GPU absent or stopped, then COLD BOOT. Never substitute /restart-device.
#   (memory: driver-deploy-order-install-purge-coldboot)
#
#   Older packages must be deleted, not merely outranked. Windows picks the Best
#   Ranked match at enumeration, and a leftover package with an equal or better
#   rank silently wins -- you then measure the OLD driver and conclude the fix
#   did nothing. (memory: verify-driver-installs-by-measuring-running-code)
#
# Usage: deploy-agx.sh <stage-dir>       e.g. build/apple-agx-wddm-stage-308
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"

stage="${1:-}"
[ -n "$stage" ] || { echo "usage: deploy-agx.sh <stage-dir>" >&2; exit 2; }
[ -d "$stage/package" ] || { echo "no package/ under $stage" >&2; exit 2; }

inf=$(ls "$stage/package"/*.inf 2>/dev/null | head -1)
[ -n "$inf" ] || { echo "no .inf in $stage/package" >&2; exit 2; }
ver=$(grep -i '^DriverVer' "$inf" | head -1 | sed 's/.*,//' | tr -d ' \r')
echo "package : $stage"
echo "version : $ver"

# 1. Refuse to deploy onto a live GPU node.
state=$("$HERE/guest-ps.sh" '
  $d = Get-PnpDevice -InstanceId "ACPI\NTAS0024\0" -ErrorAction SilentlyContinue
  if ($d) { $d.Problem } else { "ABSENT" }' | tr -d '\r' | head -1)
echo "gpu node: $state"
case "$state" in
  CM_PROB_NONE)
    echo "REFUSING: the GPU devnode is live. Boot a no-GPU profile first," >&2
    echo "  e.g. abg boot run --profile internal-storage-gpu-noacpi --no-gpu-initdata" >&2
    exit 3 ;;
esac

# 2. Copy the package over.
remote="C:\\AuroraDeploy\\agxw-$ver"
echo "copying to $remote ..."
"$HERE/guest-ps.sh" "
  \$p = '$remote'
  if (Test-Path -LiteralPath \$p) { Remove-Item -LiteralPath \$p -Recurse -Force }
  New-Item -ItemType Directory -Force -Path \$p | Out-Null" >/dev/null
scp -q -o ConnectTimeout=10 -r "$stage/package/." "$GUEST:/C:/AuroraDeploy/agxw-$ver/"

# 3. Install, then delete every other AppleAgxWddm package, then prove ranking.
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Continue'
\$inf = Join-Path '$remote' '$(basename "$inf")'
Write-Output '--- add-driver ---'
\$add = (pnputil /add-driver \$inf /install 2>&1) -join \"\`n\"
\$add -split \"\`n\" | ForEach-Object { '  ' + \$_ }
\$published = if (\$add -match 'Published Name:\s*(oem\d+\.inf)') {
  \$Matches[1]
} else { '' }
if (-not \$published) { throw 'pnputil did not report the installed Published Name' }
Write-Output ('  selected=' + \$published)

Write-Output ''
Write-Output '--- installed AppleAgxWddm packages ---'
\$txt = (pnputil /enum-drivers /class Display 2>&1) -join \"\`n\"
\$blocks = \$txt -split \"(?m)^Published Name:\" | Where-Object { \$_ -match 'appleagxwddm' }
\$mine = @()
foreach (\$b in \$blocks) {
  \$name = (\$b -split \"\`n\")[0].Trim()
  \$v = if (\$b -match 'Driver Version:\s*\S+\s+(\S+)') { \$Matches[1] } else { '?' }
  \$mine += [pscustomobject]@{ Name = \$name; Version = \$v }
  Write-Output ('  ' + \$name + '  ' + \$v)
}

Write-Output ''
Write-Output '--- purging older AppleAgxWddm packages ---'
foreach (\$m in \$mine) {
  if (\$m.Name -ne \$published) {
    Write-Output ('  delete ' + \$m.Name + ' (' + \$m.Version +
                 '; keeping ' + \$published + ')')
    pnputil /delete-driver \$m.Name /uninstall /force 2>&1 | ForEach-Object { '    ' + \$_ }
  }
}

Write-Output ''
Write-Output '--- remaining AppleAgxWddm packages ---'
\$txt = (pnputil /enum-drivers /class Display 2>&1) -join \"\`n\"
\$left = \$txt -split \"(?m)^Published Name:\" | Where-Object { \$_ -match 'appleagxwddm' }
foreach (\$b in \$left) {
  \$name = (\$b -split \"\`n\")[0].Trim()
  \$v = if (\$b -match 'Driver Version:\s*\S+\s+(\S+)') { \$Matches[1] } else { '?' }
  Write-Output ('  ' + \$name + '  ' + \$v)
}
Write-Output ('  COUNT=' + @(\$left).Count)
"
echo
# The old split-adapter packages authored a GLOBAL GraphicsDrivers value. INF
# DelReg is the right declarative cleanup, but SetupAPI reference-counts global
# registry writes by driver-package source. This target has accumulated many
# historical packages and setupapi.dev.log records the deletion being refused
# as "still in use by N sources" even after pnputil purges every older active
# AppleAgxWddm package. Leaving it set defeats the standard WDDM POST handoff:
# BasicDisplay cannot adopt the framebuffer after NTAS0024 stops, so WARP has
# no display owner. Perform the one-time migration explicitly after the purge,
# flush it, and fail the deployment if the exact value survives. New installs
# never create the value; this only repairs machines upgraded from <=0.1.649.
echo "--- removing obsolete global POST suppressor ---"
"$HERE/guest-ps.sh" '
$ErrorActionPreference = "Stop"
$key = "HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers"
$name = "DisableAutoAcpiPostDeivce"
$props = Get-ItemProperty -LiteralPath $key -EA Stop
$before = if ($props.PSObject.Properties.Name -contains $name) {
  $props.$name
} else { $null }
if ($null -ne $before) {
  Remove-ItemProperty -LiteralPath $key -Name $name -Force
}
$rk = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
  "SYSTEM\CurrentControlSet\Control\GraphicsDrivers", $true)
if ($rk) { $rk.Flush(); $rk.Close() }
$props = Get-ItemProperty -LiteralPath $key -EA Stop
$after = if ($props.PSObject.Properties.Name -contains $name) {
  $props.$name
} else { $null }
if ($null -ne $after) {
  throw ("obsolete POST suppressor survived cleanup: " + $after)
}
"POST suppressor absent (was {0}); registry flushed" -f $(if ($null -eq $before) { "absent" } else { $before })'

# Installing into a new DriverStore directory and purging the old ones leaves
# the service ImagePath, the Vulkan ICD registration and UserModeDriverName all
# pointing at deleted directories -- see repoint-registrations.sh for what each
# one breaks. Never skip this: two of the three fail SILENTLY by running the
# previous build.
# NOT `|| true`. A repoint that fails leaves ImagePath aimed at the directory
# this deploy just deleted, so the next boot comes up CM_PROB_DRIVER_FAILED_LOAD
# with the GPU absent -- and because D3D11CreateDevice then silently succeeds on
# Microsoft Basic Render, every GPU measurement taken afterwards is of WARP, not
# of this driver. That cost a boot on 2026-08-15: the repoint timed out, printed
# nothing, `|| true` swallowed it, and the deploy still said "Deployed."
if ! "$HERE/repoint-registrations.sh"; then
    echo >&2
    echo "DEPLOY FAILED: registrations were NOT repointed." >&2
    echo "  The package is installed but the driver cannot load. Fix with:" >&2
    echo "    tools/gputriage/repoint-registrations.sh" >&2
    echo "  Do NOT boot to test until it reports every registration ok." >&2
    exit 6
fi

# Prove it, rather than trusting the apply pass we just ran.
if ! "$HERE/repoint-registrations.sh" --check; then
    echo "DEPLOY FAILED: registrations still stale after repoint." >&2
    exit 7
fi

# Every deploy starts a NEW measurement epoch, so wipe the guest-side logs that
# accumulate ACROSS boots. Without this they silently mix builds: DXVK truncates
# <proc>_d3d11.log per PROCESS start, not per boot, and honeykrisp-va.log /
# kif-probe.log only ever append. On 2026-08-15 that produced a dwm log holding
# both a crash-looping 0.1.336 run and a healthy 0.1.337 run, and its 4 stale
# "Failed to allocate image storage" errors were read as current -- while the
# per-boot counters (BO SUMMARY) showed zero failures. Stale logs are worse than
# no logs: they answer confidently and wrongly.
echo "--- clearing guest logs (new measurement epoch) ---"
"$HERE/guest-ps.sh" "
\$ErrorActionPreference = 'Stop'
\$paths = @(\"C:\dxvklogs\*.log*\",
           \"C:\aurora\logs\gpu-log-epoch.txt*\",
           \"C:\aurora\logs\triton.log*\",
           \"C:\aurora\logs\triton-abort.log*\",
           \"C:\aurora\logs\agx_d3dkmt_fail.log*\",
           \"C:\aurora\logs\agx-pack-assert.log*\",
           \"C:\aurora\logs\autoprobe.txt*\",
           \"C:\ProgramData\AuroraSilicon\honeykrisp-va.log*\",
           \"C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log*\",
           \"C:\ProgramData\AuroraSilicon\kif-probe.log*\")
\$n = 0
foreach (\$p in \$paths) {
  Get-Item \$p -EA SilentlyContinue | ForEach-Object {
    Remove-Item \$_.FullName -Force
    \$n++
  }
}
# FLUSH, or the delete is a no-op across the reset. We end sessions with an
# m1n1-level reset, never a clean shutdown, so NTFS never writes the metadata
# back and the "deleted" logs reappear with their pre-clear contents. Measured
# 2026-08-15: files cleared at 14:26 were still present after a 14:42 boot with
# CreationTime 14:26 -- the exact same lazy-write trap as the registry knobs.
Write-VolumeCache -DriveLetter C
\$left = @(foreach (\$p in \$paths) { Get-Item \$p -EA SilentlyContinue })
if (\$left.Count -ne 0) {
  throw ('GPU log clear verification failed: ' + ((\$left.FullName) -join ', '))
}
\$epochDir = 'C:\aurora\logs'
New-Item -ItemType Directory -Force -Path \$epochDir | Out-Null
\$epoch = [guid]::NewGuid().ToString('D')
@('kind=deploy', 'driver=$ver', ('utc=' + [DateTime]::UtcNow.ToString('o')), ('epoch=' + \$epoch)) |
  Set-Content -LiteralPath (Join-Path \$epochDir 'gpu-log-epoch.txt') -Encoding Ascii
Write-VolumeCache -DriveLetter C
\"cleared \$n log file(s); verified empty; epoch=\$epoch (volume flushed)\""

# Every install lands the UMD in a NEW DriverStore package directory, but the
# copies of those same DLLs sitting in System32 are what the loader actually
# finds first (measured: a 151,040-byte AuroraD3D11Triton.dll in System32
# shadowing the 155,528-byte package build, with dxvk/vulkan_asahi absent
# entirely -- honeykrisp then reported "no runtime bridge published for this
# thread (ABI/version mismatch)" and D3D11CreateDevice returned E_FAIL).
# repoint-registrations.sh cannot catch this: it validates registry pointers,
# not duplicate binaries on the DLL search path. Resync them here so a deploy
# can never leave a stale user-mode stack behind.
echo "--- syncing System32 user-mode copies to the installed package ---"
"$HERE/guest-ps.sh" '
$d = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\AppleAgxWddm" -Name ImagePath -EA SilentlyContinue).ImagePath
if (-not $d) { "WARNING: no AppleAgxWddm ImagePath; skipped"; exit 0 }
$d = Split-Path (($d -replace "\\SystemRoot","C:\Windows") -replace "^\\\?\?\\","") -Parent
foreach ($n in @("AuroraD3D11Triton.dll","dxvk_d3d11.dll","dxvk_dxgi.dll","vulkan_asahi.dll")) {
  $src = Join-Path $d $n
  if (-not (Test-Path $src)) { continue }
  $dst = Join-Path "C:\Windows\System32" $n
  $have = if (Test-Path $dst) { (Get-FileHash $dst).Hash } else { "none" }
  if ((Get-FileHash $src).Hash -ne $have) {
    Copy-Item $src $dst -Force -EA SilentlyContinue
    "  {0,-24} resynced" -f $n
  }
}
Write-VolumeCache -DriveLetter C -EA SilentlyContinue
"system32 user-mode stack matches package"' || echo "WARNING: System32 UMD resync failed (stale user-mode stack may load)" >&2

# A devnode keeps the binding it was configured with. Installing a package does
# NOT re-bind an already-configured device, so after install+purge the GPU
# devnode can still name a package this deploy just DELETED. Measured
# 2026-08-18: the store held exactly one package (oem210.inf, 0.1.529) while
# ACPI\NTAS0024\0 still reported inf=oem182.inf ver=0.1.496 and
# System32\drivers\AppleAgxWddm.sys was MISSING -- a whole session of
# black-desktop work was measured against a driver that no longer existed on
# disk. Rebinding happens at ENUMERATION, so the fix is to delete the devnode
# here and let the cold boot enumerate it fresh against Best Ranked.
echo "--- checking devnode binding ---"
"$HERE/guest-ps.sh" "
\$id = 'ACPI\\NTAS0024\\0'
\$dev = Get-PnpDevice -InstanceId \$id -EA SilentlyContinue
if (-not \$dev) { Write-Output '  devnode absent; nothing bound (fresh bind at boot)'; exit 0 }
\$inf = (Get-PnpDeviceProperty -InstanceId \$id -KeyName DEVPKEY_Device_DriverInfPath -EA SilentlyContinue).Data
\$dv  = (Get-PnpDeviceProperty -InstanceId \$id -KeyName DEVPKEY_Device_DriverVersion  -EA SilentlyContinue).Data
Write-Output ('  bound: inf=' + \$inf + ' ver=' + \$dv)
\$store = (pnputil /enum-drivers | Out-String)
\$gone  = \$inf -and (\$store -notmatch [regex]::Escape(\$inf))
if ((\$dv -ne '$ver') -or \$gone) {
  Write-Output ('  STALE (expected $ver' + \$(if (\$gone) { '; bound package no longer in store' } else { '' }) + ') -- removing devnode so it re-enumerates')
  pnputil /remove-device \$id 2>&1 | ForEach-Object { '    ' + \$_ }
} else {
  Write-Output '  binding matches the installed package'
}" || echo "WARNING: devnode binding check failed" >&2

echo "Deployed. The devnode was NOT restarted -- cold boot to bind:"
echo "  abg boot run --profile internal-storage --gpu-initdata"
