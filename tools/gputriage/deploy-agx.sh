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
pnputil /add-driver \$inf /install 2>&1 | ForEach-Object { '  ' + \$_ }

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
  if (\$m.Version -ne '$ver') {
    Write-Output ('  delete ' + \$m.Name + ' (' + \$m.Version + ')')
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
# Installing into a new DriverStore directory and purging the old ones leaves
# the service ImagePath, the Vulkan ICD registration and UserModeDriverName all
# pointing at deleted directories -- see repoint-registrations.sh for what each
# one breaks. Never skip this: two of the three fail SILENTLY by running the
# previous build.
"$HERE/repoint-registrations.sh" || true

echo "Deployed. The devnode was NOT restarted -- cold boot to bind:"
echo "  abg boot run --profile internal-storage --gpu-initdata"
