#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# ABI conformance gate for agxw_bridge_ddi.h (the vendored WDDM DDI callback
# subset). Syntax-only compile of agxw_bridge_conformance.cpp against the REAL
# WDK/SDK headers; the static_asserts fire at compile time. Mirrors the thunk
# ABI gate gpu/honeykrisp-port/tests/run-host-tests.sh runs for agx_d3dkmt.h.
#
# Needs, on the include path:
#   WINDDK  - a directory holding the staged real WDK headers (d3d10umddi.h and
#             the DDI chain). The Aurora UMD build stages exactly these into
#             build/aurora-umd/winddk; point WINDDK there, or at the SDK.
#   MESALIB - the Honeykrisp winsys dir (src/asahi/lib) for agx_d3dkmt.h.
#
# usage: WINDDK=... MESALIB=... [CXX=...] run-conformance.sh

set -euo pipefail
here=${0:A:h}
winddk=${WINDDK:?set WINDDK to a dir with staged d3d10umddi.h + DDI chain}
mesalib=${MESALIB:?set MESALIB to the Honeykrisp src/asahi/lib}
cxx=${CXX:-${TOOLCHAINS:-$HOME/Toolchains}/llvm-mingw/bin/aarch64-w64-mingw32-clang++}

[[ -f $winddk/d3d10umddi.h ]] || { print -u2 "no d3d10umddi.h under $winddk"; exit 2; }
[[ -f $mesalib/agx_d3dkmt.h ]] || { print -u2 "no agx_d3dkmt.h under $mesalib"; exit 2; }

"$cxx" -fsyntax-only -std=c++17 \
   -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A000010 \
   -Wno-unknown-pragmas -Wno-ignored-attributes \
   -Wno-microsoft-enum-forward-reference \
   -I"$winddk" -I"$mesalib" -I"$here" \
   "$here/agxw_bridge_conformance.cpp"
print "agxw-bridge-conformance: OK (vendored DDI callback ABI matches WDK 26100.6584)"
