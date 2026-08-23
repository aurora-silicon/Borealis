#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon

set -euo pipefail

host=j414s
probe=''
memory_probe=''
timeout_seconds=180
delay_ms=250
output_dir=''

usage() {
  print -ru2 -- "usage: run-d3d11-cross-pipe-ladder.sh --probe 'C:\\path\\d3d11probe-arm64.exe' [--memory-probe 'C:\\path\\agxw-memory-probe.exe'] [--host j414s] [--timeout 180] [--delay-ms 250] [--output-dir DIR]"
  exit 2
}

while (( $# )); do
  case "$1" in
    --host) host=$2; shift 2 ;;
    --probe) probe=$2; shift 2 ;;
    --memory-probe) memory_probe=$2; shift 2 ;;
    --timeout) timeout_seconds=$2; shift 2 ;;
    --delay-ms) delay_ms=$2; shift 2 ;;
    --output-dir) output_dir=$2; shift 2 ;;
    -h|--help) usage ;;
    *) usage ;;
  esac
done

[[ -n "$probe" ]] || usage
[[ "$timeout_seconds" == <1-9999> ]] || usage
[[ "$delay_ms" == <0-60000> ]] || usage

if [[ -z "$output_dir" ]]; then
  output_dir="build/d3d11-cross-pipe-$(date -u +%Y%m%dT%H%M%SZ)"
fi
mkdir -p "$output_dir"

ps_quote() {
  print -rn -- "'${1//\'/\'\'}'"
}

run_ps() {
  local script=$1
  local encoded
  encoded=$(print -rn -- "$script" | iconv -f UTF-8 -t UTF-16LE | base64 | tr -d '\n')
  ssh -o BatchMode=yes -o ConnectTimeout=8 "$host" \
    "powershell.exe -NoLogo -NoProfile -NonInteractive -EncodedCommand $encoded"
}

collect_snapshot() {
  local label=$1
  local script="\$ErrorActionPreference='Continue';"
  if [[ -n "$memory_probe" ]]; then
    script+="& $(ps_quote "$memory_probe") --paging-diagnostics;"
  fi
  script+="Get-WinEvent -LogName 'Microsoft-Windows-DxgKrnl/Administrative' -MaxEvents 12 -ErrorAction SilentlyContinue | Select-Object TimeCreated,Id,LevelDisplayName,Message | Format-List;"
  run_ps "$script" >"$output_dir/${label}.log" 2>&1 || true
}

run_rung() {
  local name=$1
  local marker=$2
  shift 2
  local -a args=("$@")
  local arg_expr=''
  local arg
  for arg in "${args[@]}"; do
    [[ -n "$arg_expr" ]] && arg_expr+=','
    arg_expr+=$(ps_quote "$arg")
  done
  local script="\$ErrorActionPreference='Stop'; \$out=[IO.Path]::GetTempFileName(); \$err=[IO.Path]::GetTempFileName(); try { \$p=Start-Process -FilePath $(ps_quote "$probe") -ArgumentList @($arg_expr) -NoNewWindow -PassThru -RedirectStandardOutput \$out -RedirectStandardError \$err; if (-not \$p.WaitForExit($(( timeout_seconds * 1000 )))) { Stop-Process -Id \$p.Id -Force -ErrorAction SilentlyContinue; Write-Output 'J414S_D3D11_LADDER_TIMEOUT'; exit 124 }; Get-Content -LiteralPath \$out; Get-Content -LiteralPath \$err; exit \$p.ExitCode } finally { Remove-Item -LiteralPath \$out,\$err -Force -ErrorAction SilentlyContinue }"

  print "== $name ==" | tee "$output_dir/${name}.log"
  if ! run_ps "$script" 2>&1 | tee -a "$output_dir/${name}.log"; then
    collect_snapshot "${name}-failure-evidence"
    print -u2 "FAIL: $name; stopped ladder, evidence in $output_dir"
    return 1
  fi
  if ! grep -Fq "$marker" "$output_dir/${name}.log"; then
    collect_snapshot "${name}-missing-marker-evidence"
    print -u2 "FAIL: $name missing $marker; stopped ladder"
    return 1
  fi
  collect_snapshot "${name}-post"
}

collect_snapshot pre
run_rung graphics-only J414S_D3D11_GRAPHICS_ONLY_PASS --system-hardware --graphics-only
run_rung compute-only J414S_D3D11_COMPUTE_ONLY_PASS --system-hardware --compute-only
run_rung split-graphics J414S_D3D11_GRAPHICS_ONLY_PASS --system-hardware --graphics-only
run_rung combined J414S_D3D11_SYSTEM_UMD_PASS --system-hardware
run_rung delayed-combined J414S_D3D11_SYSTEM_UMD_PASS --system-hardware --inter-rung-delay-ms "$delay_ms"
if ! grep -Fq "J414S_D3D11_INTER_RUNG_DELAY_COMPLETE ms=$delay_ms" \
    "$output_dir/delayed-combined.log"; then
  collect_snapshot delayed-combined-missing-delay-evidence
  print -u2 "FAIL: delayed combined passed without exact delay marker"
  exit 1
fi

print "J414S_D3D11_CROSS_PIPE_LADDER_PASS output=$output_dir"
