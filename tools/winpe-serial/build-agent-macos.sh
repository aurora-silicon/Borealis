#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -euo pipefail

here=${0:A:h}
project=${here:h:h}
toolchains=${TOOLCHAINS:-/Users/dj/Toolchains}
cc=${CC:-$toolchains/llvm-mingw/bin/aarch64-w64-mingw32-clang}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project/build/winpe-serial-agent}

for required in "$cc" "$readobj" "$here/aurora-winpe-agent.c"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done
mkdir -p "$out"
"$cc" -std=c11 -O2 -Wall -Wextra -Werror -municode \
    -D_WIN32_WINNT=0x0A00 "$here/aurora-winpe-agent.c" \
    -Wl,--no-insert-timestamp \
    -o "$out/aurora-winpe-agent.exe" -lbcrypt -lkernel32

headers=$("$readobj" --file-headers --coff-imports \
    "$out/aurora-winpe-agent.exe")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 'recovery agent is not ARM64'; exit 3
}
[[ $headers == *'Name: bcrypt.dll'* || $headers == *'Name: BCRYPT.dll'* ]] || {
    print -u2 'recovery agent does not import CNG authentication'; exit 3
}
(cd "$out" && shasum -a 256 aurora-winpe-agent.exe > SHA256SUMS.txt)
print "WinPE serial recovery agent: $out/aurora-winpe-agent.exe"
cat "$out/SHA256SUMS.txt"
