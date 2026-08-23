#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

set -euo pipefail
here=${0:A:h}
cc=${CC:-cc}
sanitizer=${SANITIZER_CC:-clang}
tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/agx-bridge-vma.XXXXXX")
trap 'rm -rf -- "$tmpdir"' EXIT

common=(-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror -I"$here")

"$cc" "${common[@]}" "$here/agx_bridge_vma_core.c" \
   "$here/agx_bridge_vma_core_tests.c" -o "$tmpdir/vma-core"
"$tmpdir/vma-core"

if command -v "$sanitizer" >/dev/null 2>&1; then
   "$sanitizer" "${common[@]}" -fsanitize=address,undefined \
      -fno-omit-frame-pointer "$here/agx_bridge_vma_core.c" \
      "$here/agx_bridge_vma_core_tests.c" -o "$tmpdir/vma-core-sanitize"
   "$tmpdir/vma-core-sanitize"
else
   print "agx-bridge-vma-core: sanitizer compiler unavailable; skipped"
fi
