#!/usr/bin/env bash
# Pull EVERY guest-side log to the host and summarise the failures in one place.
#
# WHY THIS EXISTS: the failures that actually broke the desktop were never in the
# kernel counters. The shared-handle export refusal (1472 hits) and the 33k
# STATUS_INVALID_PARAMETER D3DKMT calls only ever appeared in user-mode logs that
# nobody was pulling, while the KMD probe reported a healthy-looking driver. So
# the rule is: pull everything, every run, and count it -- do not sample by hand.
#
# Usage:
#   pull-all-logs.sh [label]
#
# Output: build/gputriage/logs-<stamp>[-label]/ containing the raw logs plus
# SUMMARY.txt. Exit status is 0 even when failures are found -- this is a
# collector, not a gate.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
label="${1:-}"
stamp=$(date +%Y%m%d-%H%M%S)
out="$REPO/build/gputriage/logs-$stamp${label:+-$label}"
mkdir -p "$out"

echo "pulling guest logs -> $out" >&2

# Everything worth having, guest path -> local basename. Keep the .prev files:
# a driver that reloaded mid-session leaves the interesting failure in .prev.
files=(
  'C:\aurora\logs\gpu-log-epoch.txt'
  'C:\aurora\logs\gpu-log-epoch.txt.prev'
  'C:\ProgramData\AuroraSilicon\honeykrisp-va.log'
  'C:\ProgramData\AuroraSilicon\honeykrisp-va.log.prev'
  'C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log'
  'C:\ProgramData\AuroraSilicon\kif-probe.log'
  'C:\aurora\logs\agx_d3dkmt_fail.log'
  'C:\aurora\logs\agx-pack-assert.log'
  'C:\aurora\logs\triton.log'
  'C:\aurora\logs\triton-abort.log'
  'C:\aurora\logs\autoprobe.txt'
)

# Some of these grow without bound -- triton.log has been seen at 421 MB. Dragging
# that over the link stalls the whole collection for the sake of bytes nobody
# reads, so anything past MAXMB is fetched as a TAIL instead of whole. The tail is
# what matters: these are append-only logs and the live failure is at the end.
MAXMB="${AURORA_LOG_MAX_MB:-24}"

for f in "${files[@]}"; do
  base=$(basename "${f//\\//}")
  guestpath="${f//\\//}"
  size=$("$HERE/guest-ps.sh" "if (Test-Path -LiteralPath '$f') { (Get-Item -LiteralPath '$f').Length } else { -1 }" 2>/dev/null | tr -d '\r \n')
  case "$size" in ''|*[!0-9-]*) size=-1 ;; esac
  if [ "$size" -lt 0 ]; then
    printf '  %-28s <absent>\n' "$base" >&2
    continue
  fi
  if [ "$size" -gt $((MAXMB * 1024 * 1024)) ]; then
    # Tail it on the guest, then fetch the small result.
    "$HERE/guest-ps.sh" "Get-Content -LiteralPath '$f' -Tail 20000" >"$out/$base" 2>/dev/null || true
    printf '  %-28s %s bytes (TAIL of %s)\n' "$base" "$(wc -c <"$out/$base" | tr -d ' ')" "$size" >&2
    echo "NOTE: truncated -- guest file is $size bytes, kept last 20000 lines" >>"$out/$base"
  elif scp -q -o ConnectTimeout=15 "$GUEST:$guestpath" "$out/$base" 2>/dev/null; then
    printf '  %-28s %s bytes\n' "$base" "$(wc -c <"$out/$base" | tr -d ' ')" >&2
  else
    printf '  %-28s <absent>\n' "$base" >&2
  fi
done

# DXVK uses one file per process, so retain the whole directory.  Do not copy
# C:\aurora\logs recursively: that directory also contains versioned probe
# snapshots from prior boots, and treating those files as current produced a
# false v41 verdict during the v99 run.  Every live Aurora log consumed by the
# summary is listed explicitly above; the inventory below records any unknown
# file without silently ingesting stale contents.
for d in 'C:\dxvklogs'; do
  name=$(basename "${d//\\//}")
  mkdir -p "$out/$name"
  scp -q -r -o ConnectTimeout=15 "$GUEST:${d//\\//}/*" "$out/$name/" 2>/dev/null || true
done

# Scope every raw file against the marker created immediately after the last
# verified clear/rotation. A surviving file whose LastWriteTime predates that
# marker is stale by construction, even if NTFS corruption preserved it under
# its expected current filename.
"$HERE/guest-ps.sh" '
  $marker = "C:\aurora\logs\gpu-log-epoch.txt"
  $epochUtc = $null
  if (Test-Path -LiteralPath $marker) {
    $line = Get-Content -LiteralPath $marker | Where-Object { $_ -like "utc=*" } | Select-Object -First 1
    if ($line) {
      $text = ([string]$line).Trim()
      try { $epochUtc = [DateTime]::Parse($text.Substring(4)).ToUniversalTime() } catch { $epochUtc = $null }
    }
  }
  "epoch_utc=" + $(if ($epochUtc) { $epochUtc.ToString("o") } else { "MISSING" })
  foreach ($p in @("C:\dxvklogs\*.log", "C:\aurora\logs\*.log", "C:\ProgramData\AuroraSilicon\*.log")) {
    Get-Item $p -EA SilentlyContinue | Sort-Object FullName | ForEach-Object {
      $scope = if (-not $epochUtc) { "UNSCOPED" } elseif ($_.LastWriteTimeUtc -lt $epochUtc) { "STALE_PRE_EPOCH" } else { "CURRENT" }
      "{0}`t{1}`t{2}`t{3}" -f $scope,$_.LastWriteTimeUtc.ToString("o"),$_.Length,$_.FullName
    }
  }
' >"$out/log-epoch-scope.txt" 2>/dev/null || echo 'epoch_utc=UNAVAILABLE' >"$out/log-epoch-scope.txt"

"$HERE/guest-ps.sh" '
  Get-ChildItem -LiteralPath "C:\aurora\logs" -File -ErrorAction SilentlyContinue |
    Sort-Object FullName | ForEach-Object {
      "{0}`t{1}`t{2}" -f $_.LastWriteTimeUtc.ToString("o"),$_.Length,$_.FullName
    }
' >"$out/aurora-log-inventory.txt" 2>/dev/null || true

# The atomic scanout callback has its own tiny registry ABI so its verdict is
# still available when NTFS cannot create triton.log or a full diagnostics
# query cannot finish.
"$HERE/guest-ps.sh" '
  $class = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
  Get-ChildItem -LiteralPath $class -ErrorAction SilentlyContinue |
    Sort-Object PSChildName | ForEach-Object {
      $b = (Get-ItemProperty -LiteralPath $_.PSPath -Name AgxwAtomicAllocationTrace -ErrorAction SilentlyContinue).AgxwAtomicAllocationTrace
      if ($b -and $b.Length -ge 80 -and [BitConverter]::ToUInt32($b, 0) -eq 0x52544141) {
        "key={0} version={1} size={2} phase={3} status=0x{4:x8} stage={5} output_mask=0x{6:x} resource_output={7} sequence={8} requested={9} size0={10} size1={11}" -f
          $_.PSChildName,
          [BitConverter]::ToUInt32($b, 4),
          [BitConverter]::ToUInt32($b, 8),
          [BitConverter]::ToUInt32($b, 12),
          [BitConverter]::ToUInt32($b, 32),
          [BitConverter]::ToUInt32($b, 36),
          [BitConverter]::ToUInt32($b, 44),
          [BitConverter]::ToUInt32($b, 48),
          [BitConverter]::ToUInt32($b, 52),
          [BitConverter]::ToUInt64($b, 56),
          [BitConverter]::ToUInt64($b, 64),
          [BitConverter]::ToUInt64($b, 72)
      }
    }
' >"$out/atomic-allocation-trace.txt" 2>/dev/null || true

# Bugcheck / TDR events. These are the failures that leave no file behind.
"$HERE/guest-ps.sh" '
  Get-WinEvent -FilterHashtable @{LogName="System"; Id=1001,41,6008,4101,4102} -MaxEvents 40 -ErrorAction SilentlyContinue |
    Select-Object TimeCreated,Id,ProviderName,Message | Format-List | Out-String -Width 200
' >"$out/system-events.txt" 2>/dev/null || echo "<event log unavailable>" >"$out/system-events.txt"

# ---------------------------------------------------------------------------
# SUMMARY: normalise digits/hex so N occurrences of the same failure collapse to
# one line with a count. A raw tail hides a 1472x repeat behind whatever
# happened last.
# ---------------------------------------------------------------------------
summary="$out/SUMMARY.txt"
seen=""
{
  echo "guest log summary  $stamp ${label:+($label)}"
  echo
  echo "=== log epoch scope ==="
  sed -n '1,80p' "$out/log-epoch-scope.txt"
  echo

  while IFS= read -r f; do
    [ -f "$f" ] || continue
    case "$f" in *SUMMARY.txt|*system-events.txt) continue ;; esac
    case " $seen " in *" $(basename "$f") "*) continue ;; esac
    case "$f" in
      *.log)
        base=$(basename "$f")
        file_scope=$(awk -F '\t' -v b="$base" '
          {
            n = split($4, p, /\\/)
            if (p[n] == b) {
              if ($1 == "CURRENT") current = 1
              else if ($1 == "STALE_PRE_EPOCH") stale = 1
              else unscoped = 1
            }
          }
          END {
            if (current) print "CURRENT"
            else if (stale) print "STALE_PRE_EPOCH"
            else if (unscoped) print "UNSCOPED"
            else print "UNKNOWN"
          }
        ' "$out/log-epoch-scope.txt")
        if [ "$file_scope" != CURRENT ]; then
          echo "=== $base skipped ($file_scope; not fresh evidence) ==="
          echo
          seen="$seen $base"
          continue
        fi
        ;;
    esac
    n=$(wc -l <"$f" | tr -d ' ')
    [ "$n" -gt 0 ] || continue
    echo "=== $(basename "$f")  ($n lines) ==="
    # Failure-ish lines only, normalised, top 12 by count.
    # -a: several of these carry stray NULs and grep would otherwise report
    # "Binary file matches" and swallow every count.
    grep -aiE 'fail|error|refus|denied|unsupported|invalid|abort|assert|lost|E_|0xc0|0x88' "$f" 2>/dev/null |
      sed -E 's/0x[0-9a-fA-F]+/0xN/g; s/[0-9]+/N/g' |
      sort | uniq -c | sort -rn | head -12 |
      sed 's/^/    /'
    echo
    # Directory copies duplicate files already fetched at the top level; keeping
    # both prints every failure class twice and doubles the apparent counts.
    seen="$seen $(basename "$f")"
  done < <(find "$out" -type f \( -name '*.log' -o -name '*.txt' \) | sort |
           awk -F/ '!dup[$NF]++')

  echo "=== system events (bugcheck 1001 / unexpected shutdown 41,6008 / TDR 4101,4102) ==="
  grep -cE '^Id +: (1001|41|6008|4101|4102)' "$out/system-events.txt" 2>/dev/null |
    sed 's/^/    matching events: /' || echo "    none"
} >"$summary" 2>/dev/null

echo >&2
echo "summary: $summary" >&2
sed -n '1,60p' "$summary"
