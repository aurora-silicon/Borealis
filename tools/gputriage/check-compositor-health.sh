#!/usr/bin/env bash
# Is the compositor actually ALIVE, or is it crash-looping?
#
# WHY THIS EXISTS: DXVK writes <proc>_d3d11.log with mode "w", so EVERY restart
# TRUNCATES the log. A crash-looping dwm.exe therefore presents as a small,
# clean log with few devices and zero errors -- which reads exactly like health.
# On 2026-08-15 that cost real time: dwm was reported "completely clean"
# (devices=2, allocFail=0, sharedFail=0) while the Application log showed
# **574 dwm.exe faults in 12 hours**. The counts were a fresh process that had
# not done anything yet.
#
# So never conclude the compositor is healthy from the DXVK log alone. The
# authoritative signal is the absence of dwm.exe in the fault log, plus a
# process whose start time is meaningfully older than the last fault.
#
# Two signatures seen so far, both real:
#   0x889800b0 in dwmcore.dll  -- DWM/MIL facility fatal; fits "no usable D3D
#                                 device" (accompanied vkDevFail>0).
#   0xc0000409 in ucrtbase.dll -- STATUS_STACK_BUFFER_OVERRUN, the
#                                 __fastfail/CRT-check path.
#
# Usage: check-compositor-health.sh [hours]   (default 2)
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOURS="${1:-2}"

"$HERE/guest-ps.sh" "
# Scope by the KERNEL'S OWN BOOT EVENT, not uptime. [Environment]::TickCount64
# is UNRELIABLE on this guest -- it reads ~0 regardless of real uptime (this is
# a Windows-on-Apple-Silicon guest with custom clock/timer work), so a
# tick-derived boot time equals 'now' and any 'since boot' filter silently
# matches NOTHING. On 2026-08-15 that produced 'faults this boot: 0' on a guest
# that had 22, i.e. a false all-clear -- the worst possible failure for a health
# gate. Kernel-General Id 12 is the OS-start record and is trustworthy.
\$bootEvt = Get-WinEvent -FilterHashtable @{LogName='System';Id=12;ProviderName='Microsoft-Windows-Kernel-General'} -MaxEvents 1 -EA SilentlyContinue
\$since = if (\$bootEvt) { \$bootEvt.TimeCreated } else { (Get-Date).AddHours(-$HOURS) }
'scope   : since ' + \$(if (\$bootEvt) { 'boot at ' + \$since.ToString('HH:mm:ss') } else { '$HOURS h ago (no boot event)' })
\$faults = @(Get-WinEvent -FilterHashtable @{LogName='Application';Id=1000;StartTime=\$since} -EA SilentlyContinue |
             Where-Object { \$_.Message -match 'dwm\.exe|LogonUI\.exe' })
'compositor faults (last $HOURS h): ' + \$faults.Count
if (\$faults.Count -gt 0) {
  'signatures:'
  \$faults | ForEach-Object {
      \$m=\$_.Message; \$app=''; \$code=''; \$mod=''
      if (\$m -match 'Faulting application name: (\S+?),') { \$app=\$Matches[1] }
      if (\$m -match 'Exception code: (\S+)')             { \$code=\$Matches[1] }
      if (\$m -match 'Faulting module name: (\S+?),')      { \$mod=\$Matches[1] }
      \"\$app \$code \$mod\"
  } | Group-Object | Sort-Object Count -Descending | Select-Object -First 5 |
    ForEach-Object { '  {0,5} x {1}' -f \$_.Count, \$_.Name }
  'most recent : {0:HH:mm:ss}' -f \$faults[0].TimeCreated
}
''
'live processes:'
foreach (\$n in 'dwm','LogonUI') {
  \$p = Get-Process \$n -EA SilentlyContinue | Select-Object -First 1
  if (\$p) { '  {0,-8} pid={1} start={2:HH:mm:ss} cpu={3}' -f \$n, \$p.Id, \$p.StartTime, [math]::Round(\$p.CPU,1) }
  else    { '  {0,-8} NOT RUNNING' -f \$n }
}
''
if (\$faults.Count -eq 0) { 'VERDICT: compositor is not faulting -- DXVK log counts are trustworthy' }
else { 'VERDICT: CRASH LOOP -- DXVK log counts are NOT trustworthy (log truncates per restart)' }
"
