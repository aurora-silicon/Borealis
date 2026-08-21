#!/usr/bin/env bash
# Run a PowerShell script on the Windows guest, quoting-safe.
#
# Windows OpenSSH hands the remote command to cmd.exe, which mangles quotes,
# backslashes and semicolons -- registry paths like ACPI\NTAS0024\0 are exactly
# the shape that breaks. We sidestep the shell entirely by shipping the script
# as UTF-16LE base64 to powershell -EncodedCommand.
#
# Usage:
#   guest-ps.sh 'Get-Date'          # inline script
#   guest-ps.sh -f script.ps1       # script from a file
#   echo 'Get-Date' | guest-ps.sh   # script from stdin
set -euo pipefail

HOST="${AURORA_GUEST:-j414s}"
SSH_OPTS=(-o ConnectTimeout=10 -o BatchMode=yes)
TIMEOUT="${AURORA_GUEST_TIMEOUT:-120}"

if [ "${1:-}" = "-f" ]; then
  [ -n "${2:-}" ] || { echo "guest-ps.sh -f needs a file" >&2; exit 2; }
  script=$(cat -- "$2")
elif [ $# -ge 1 ]; then
  script="$1"
else
  script=$(cat)
fi

# Progress records come back as CLIXML on stderr and drown real output.
script="\$ProgressPreference='SilentlyContinue'
\$ErrorActionPreference='Continue'
$script"

# UTF-16LE + base64, the encoding powershell -EncodedCommand expects.
encoded=$(printf '%s' "$script" | iconv -f UTF-8 -t UTF-16LE | base64 | tr -d '\n')

# -EncodedCommand rides the Windows command line, which caps out around 8191
# characters. UTF-16LE+base64 inflates a script ~2.7x, so anything over ~3KB of
# PowerShell silently dies with "The command line is too long." -- and because
# this helper discards stderr, the caller sees EMPTY OUTPUT and reads it as
# "nothing to do". That is exactly how a deploy reported success while leaving
# the driver unloadable. Above the limit, ship the script as a FILE instead.
if [ "${#encoded}" -lt 7000 ]; then
  timeout "$TIMEOUT" ssh "${SSH_OPTS[@]}" "$HOST" \
    "powershell -NoProfile -NonInteractive -EncodedCommand $encoded" 2>/dev/null
else
  local_tmp=$(mktemp -t aurora-ps)
  remote="C:/Windows/Temp/aurora-ps-$$.ps1"
  # BOM so PowerShell reads it as UTF-8 regardless of the guest's code page.
  printf '\xef\xbb\xbf%s' "$script" > "$local_tmp"
  if ! timeout "$TIMEOUT" scp "${SSH_OPTS[@]}" -q "$local_tmp" "$HOST:$remote" >/dev/null 2>&1; then
    rm -f "$local_tmp"
    echo "guest-ps.sh: failed to stage script on the guest" >&2
    exit 3
  fi
  rm -f "$local_tmp"
  timeout "$TIMEOUT" ssh "${SSH_OPTS[@]}" "$HOST" \
    "powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $remote" 2>/dev/null
  rc=$?
  timeout 30 ssh "${SSH_OPTS[@]}" "$HOST" "del /q \"${remote//\//\\}\"" >/dev/null 2>&1 || true
  exit $rc
fi
