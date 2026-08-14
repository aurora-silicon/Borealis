#!/usr/bin/env bash
# Produce the signed AppleAgxWddm.cat by running MakeCat ON THE GUEST.
#
# MakeCat is a Windows tool. The packaging pipeline normally runs it inside a
# throwaway WinPE QEMU VM, but that VM needs firmware/binaries that are not
# always present on this Mac. The guest IS a Windows ARM64 machine reachable
# over ssh, so it can hash the package directly.
#
# The signing key never leaves the host: MakeCat only hashes files, and the
# catalog is signed here with osslsigncode afterwards.
#
# Usage: make-catalog-on-guest.sh [stage-dir]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
stage="${1:-$REPO/build/apple-agx-wddm-stage}"
pkg="$stage/package"
ws="${AURORA_ASAHI_WORKSPACE:-$HOME/Developer/Asahi/windows-on-apple-silicon}"
certs="$ws/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates"
signer="${OSSLSIGNCODE:-$(command -v osslsigncode || true)}"

[ -d "$pkg" ] || { echo "no package dir at $pkg" >&2; exit 2; }
[ -x "$signer" ] || { echo "missing osslsigncode" >&2; exit 2; }
[ -f "$stage/makecat/makecat.exe" ] || { echo "missing makecat.exe in $stage/makecat" >&2; exit 2; }

remote='C:\Windows\Temp\agxw-makecat'
echo "staging package on the guest ..."
"$HERE/guest-ps.sh" "
  \$p = '$remote'
  if (Test-Path -LiteralPath \$p) { Remove-Item -LiteralPath \$p -Recurse -Force }
  New-Item -ItemType Directory -Force -Path \$p | Out-Null" >/dev/null
scp -q -o ConnectTimeout=10 "$pkg"/* "$stage/makecat/makecat.exe" "$GUEST:/C:/Windows/Temp/agxw-makecat/"

echo "running MakeCat on the guest ..."
out=$("$HERE/guest-ps.sh" "
  Set-Location -LiteralPath '$remote'
  Remove-Item -LiteralPath 'AppleAgxWddm.cat' -ErrorAction SilentlyContinue
  \$r = & .\\makecat.exe -v AppleAgxWddm.cdf 2>&1 | Out-String
  Write-Output \$r
  if (Test-Path -LiteralPath 'AppleAgxWddm.cat') {
    Write-Output ('CAT_BYTES=' + (Get-Item 'AppleAgxWddm.cat').Length)
  } else { Write-Output 'CAT_MISSING' }")
printf '%s\n' "$out" | tail -12
printf '%s' "$out" | grep -q 'CAT_MISSING' && { echo "MakeCat produced no catalog" >&2; exit 3; }

echo "pulling the catalog back ..."
scp -q -o ConnectTimeout=10 "$GUEST:/C:/Windows/Temp/agxw-makecat/AppleAgxWddm.cat" "$pkg/AppleAgxWddm.cat"

echo "signing the catalog on the host ..."
"$signer" sign -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" -pass '' \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" -h sha256 \
    -n 'Aurora Silicon Apple T6020 AGX WDDM render miniport catalog' \
    -in "$pkg/AppleAgxWddm.cat" -out "$pkg/AppleAgxWddm.cat.signed" >/dev/null
mv "$pkg/AppleAgxWddm.cat.signed" "$pkg/AppleAgxWddm.cat"

# A catalog that does not cover the exact shipped bytes installs and then fails
# to load, which looks like a driver bug rather than a packaging one.
echo "verifying the catalog covers the shipped bytes ..."
python3 "$REPO/tools/internal/driver/verify-catalog-hashes.py" \
    "$pkg/AppleAgxWddm.cat" "$pkg/AppleAgxWddm.inf" "$pkg/AppleAgxWddm.sys"

"$HERE/guest-ps.sh" "Remove-Item -LiteralPath '$remote' -Recurse -Force -ErrorAction SilentlyContinue" >/dev/null
echo "catalog ready: $pkg/AppleAgxWddm.cat"
