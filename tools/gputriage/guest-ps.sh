#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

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

timeout "$TIMEOUT" ssh "${SSH_OPTS[@]}" "$HOST" \
  "powershell -NoProfile -NonInteractive -EncodedCommand $encoded" 2>/dev/null
