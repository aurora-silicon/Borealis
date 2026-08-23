#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# Run the disposable real-runtime AllocateCb donor/adopter probe in the
# interactive Windows session and correlate its UMD verdict with KMD counters.
# No rendering, submission, presentation, or scanout is performed.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
EXE="${AURORA_ALLOC_PAIR_PROBE_EXE:-$REPO/build/aurora-umd/aurora-allocpair-probe.exe}"

[ -f "$EXE" ] || {
  echo "missing $EXE" >&2
  echo "build it with: umd/build-macos.sh" >&2
  exit 2
}

counter_snapshot() {
  # The full v99 diagnostics query is intentionally not part of this tiny
  # allocation probe. It can take minutes at level 2 and obscures the very
  # callback latency being measured. Opt in only when broader counters are
  # genuinely needed; the dedicated 80-byte registry trace below is the
  # default KMD verdict.
  if [ "${AURORA_ALLOC_PAIR_FULL_COUNTERS:-0}" != 1 ]; then
    return 0
  fi
  "$HERE/agx-probe.sh" "$@" --paging-diagnostics 2>&1 || true
}

counter_value() {
  text=$1
  line=$2
  key=$3
  printf '%s\n' "$text" | awk -v line="$line" -v key="$key" '
    $1 == line {
      for (i = 2; i <= NF; i++) {
        split($i, pair, "=")
        if (pair[1] == key) value = pair[2]
      }
    }
    END { if (value != "") print value }
  '
}

before=$(counter_snapshot)
log_offset=$("$HERE/guest-ps.sh" '
  $path = "C:\aurora\logs\triton.log"
  if (Test-Path $path) { (Get-Item $path).Length } else { 0 }
' | tr -d '\r' | tail -n 1)
case "$log_offset" in
  ''|*[!0-9]*) log_offset=0 ;;
esac
set +e
run_output=$("$HERE/run-in-session.sh" "$EXE" 2>&1 | tr -d '\r')
run_rc=$?
set -e
printf '%s\n' "$run_output"

atomic_trace=$("$HERE/guest-ps.sh" '
  $class = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
  $found = $false
  Get-ChildItem -LiteralPath $class -ErrorAction SilentlyContinue |
    Sort-Object PSChildName | ForEach-Object {
      $b = (Get-ItemProperty -LiteralPath $_.PSPath -Name AgxwAtomicAllocationTrace -ErrorAction SilentlyContinue).AgxwAtomicAllocationTrace
      if ($b -and $b.Length -ge 80 -and [BitConverter]::ToUInt32($b, 0) -eq 0x52544141) {
        $found = $true
        "KMD_ATOMIC key={0} version={1} size={2} phase={3} flags=0x{4:x8} count={5} resource_private={6} allocation_private=0x{7:x8} status=0x{8:x8} stage={9} cache={10} output_mask=0x{11:x} resource_output={12} sequence={13} requested={14} size0={15} size1={16}" -f
          $_.PSChildName,
          [BitConverter]::ToUInt32($b, 4),
          [BitConverter]::ToUInt32($b, 8),
          [BitConverter]::ToUInt32($b, 12),
          [BitConverter]::ToUInt32($b, 16),
          [BitConverter]::ToUInt32($b, 20),
          [BitConverter]::ToUInt32($b, 24),
          [BitConverter]::ToUInt32($b, 28),
          [BitConverter]::ToUInt32($b, 32),
          [BitConverter]::ToUInt32($b, 36),
          [BitConverter]::ToUInt32($b, 40),
          [BitConverter]::ToUInt32($b, 44),
          [BitConverter]::ToUInt32($b, 48),
          [BitConverter]::ToUInt32($b, 52),
          [BitConverter]::ToUInt64($b, 56),
          [BitConverter]::ToUInt64($b, 64),
          [BitConverter]::ToUInt64($b, 72)
      }
    }
  if (-not $found) { "KMD_ATOMIC unavailable" }
' | tr -d '\r')
printf '%s\n' "$atomic_trace"

after=$(counter_snapshot --no-build)
triton_verdict=$("$HERE/guest-ps.sh" "
  \$path = 'C:\aurora\logs\triton.log'
  if (Test-Path \$path) {
    \$stream = [IO.File]::Open(\$path, [IO.FileMode]::Open,
      [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    if ($log_offset -le \$stream.Length) {
      [void]\$stream.Seek($log_offset, [IO.SeekOrigin]::Begin)
    }
    \$reader = [IO.StreamReader]::new(\$stream)
    \$appended = \$reader.ReadToEnd()
    \$reader.Close()
    \$appended -split '[\r\n]+' |
      Select-String 'ALLOC_PAIR_PROBE verdict=' |
      Select-Object -Last 1 |
      ForEach-Object { \$_.Line }
  }
" | tr -d '\r' | tail -n 1)

if [ -n "$triton_verdict" ]; then
  echo "TRITON_VERDICT $triton_verdict"
else
  echo "TRITON_VERDICT unavailable (debug capture/triton.log not active)"
fi

if [ -n "$before" ] && [ -n "$after" ]; then
  for item in \
      'CREATE_SCANOUT donor' \
      'CREATE_SCANOUT adopt' \
      'ADOPT_CHAIN donor_attempts' \
      'ADOPT_CHAIN adopt_attempts'; do
    line=${item% *}
    key=${item#* }
    old=$(counter_value "$before" "$line" "$key")
    new=$(counter_value "$after" "$line" "$key")
    if [ -n "$old" ] && [ -n "$new" ]; then
      echo "KMD_DELTA $key=$((new - old)) before=$old after=$new"
    fi
  done
else
  echo "KMD_DELTA unavailable"
fi

if ! printf '%s\n' "$run_output" | grep -q '^ALLOC_PAIR_PROBE PASS$'; then
  [ "$run_rc" -eq 0 ] && exit 1
  exit "$run_rc"
fi
[ "$run_rc" -eq 0 ] || exit "$run_rc"
[ -z "$triton_verdict" ] || printf '%s\n' "$triton_verdict" |
  grep -q 'ALLOC_PAIR_PROBE verdict=PASS' || exit 1
