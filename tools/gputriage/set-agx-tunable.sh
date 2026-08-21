#!/usr/bin/env bash
# Read or write one AppleAgxWddm driver-key DWORD tunable.
#
# The knobs live on the PLUGPLAY_REGKEY_DRIVER key -- the Class\{GUID}\NNNN
# node the devnode's Driver value points at, NOT the Enum key. Resolve it
# rather than hardcoding an index, which changes across reinstalls.
#
# The driver reads every tunable once, in AgxwLoadTunables during StartDevice,
# so a write only takes effect on the next COLD BOOT. Restarting the devnode is
# not a substitute (see tools/gputriage/README.md).
#
# Usage: set-agx-tunable.sh NAME [VALUE]      omit VALUE to just read
#   e.g. set-agx-tunable.sh AgxwDirectFlushPolicy 1
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
name="${1:-}"
want="${2:-}"
[ -n "$name" ] || { sed -n '2,14p' "$0" >&2; exit 2; }

"$HERE/guest-ps.sh" "
\$enum = 'HKLM:\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0024\\0'
\$drv  = (Get-ItemProperty -LiteralPath \$enum -EA SilentlyContinue).Driver
if (-not \$drv) { 'ERROR: devnode has no Driver value'; exit 1 }
\$key  = 'SYSTEM\\CurrentControlSet\\Control\\Class\\' + \$drv
\$ps   = 'HKLM:\\' + \$key
'driver key : ' + \$key
\$cur = (Get-ItemProperty -LiteralPath \$ps -EA SilentlyContinue).'$name'
'current    : ' + \$(if (\$null -eq \$cur) { '(unset -> 0)' } else { \"\$cur\" })
if ('$want' -ne '') {
  \$k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(\$key, \$true)
  if (-not \$k) { 'ERROR: cannot open driver key for write'; exit 1 }
  \$k.SetValue('$name', [int]'$want', [Microsoft.Win32.RegistryValueKind]::DWord)
  # Flush explicitly: an unflushed hive loses the value across the reboot the
  # knob exists to be read on.
  \$k.Flush(); \$k.Close()
  \$now = (Get-ItemProperty -LiteralPath \$ps).'$name'
  'written    : ' + \$now + ' (flushed; takes effect on the next cold boot)'
  if (\$now -ne [int]'$want') { 'ERROR: readback mismatch'; exit 1 }
}
"
