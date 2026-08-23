#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# Capture the live DCP scanout buffer through m1n1's hypervisor and say what is
# actually in it. Read-only: it touches neither guest nor DCP state.
#
# This is the ground truth a black screen needs. Windows can report a healthy
# adapter, a committed VidPn, a visible source and a running DWM while the
# buffer the panel actually scans out is all zeros -- and only this tells them
# apart. An all-zero buffer means nothing ever reached the primary; a buffer
# with content means the failure is downstream in DCP/scanout geometry.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"

json=$(cd "$REPO/.." && timeout "${AURORA_HV_TIMEOUT:-180}" abg hv call debug win_capture_framebuffer 2>&1)
raw=$(printf '%s' "$json" | python3 -c "import sys,json;print(json.load(sys.stdin)['value']['raw_path'])" 2>/dev/null || true)
if [ -z "$raw" ] || [ ! -f "$raw" ]; then
  echo "framebuffer capture failed:" >&2; printf '%s\n' "$json" >&2; exit 2
fi

printf '%s' "$json" | python3 -c "
import sys,json
v=json.load(sys.stdin)['value']
print('capture : %dx%d stride=%d %s' % (v['width'],v['height'],v['stride'],v['pixel_format']))
print('base    : 0x%x  (%d bytes)' % (v['base'],v['raw_size']))
print('ppm     : %s' % v['ppm_path'])
"

python3 - "$raw" <<'PY'
import collections, sys
path = sys.argv[1]
data = open(path,'rb').read()
nz = sum(1 for b in data if b)
print("content : %d / %d non-zero bytes (%.4f%%)" % (nz, len(data), 100.0*nz/len(data) if data else 0))
if nz == 0:
    print("verdict : SCANOUT BUFFER IS ENTIRELY ZERO")
    print("          Nothing has ever been written to the primary. The panel is")
    print("          black because there is no image, not because of scanout")
    print("          geometry, timing or backlight. Look at the present path.")
else:
    c = collections.Counter()
    for off in range(0, len(data)-4, 4*997):
        c[data[off:off+4]] += 1
    print("verdict : buffer HAS content.")
    print("          !! THIS IS THE INHERITED FRAMEBUFFER, NOT NECESSARILY THE PANEL.")
    print("          Under AGXW_DISPLAY_SCANOUT_DIRECT_V3 (mode=2) DCP scans out the")
    print("          WDDM primary instead, so this buffer holds stale pre-takeover")
    print("          content and proves NOTHING about what is on screen. It is ground")
    print("          truth ONLY on the DIAGNOSTIC_CPU path (mode=1).")
    print("          Check first:  tools/gputriage/agx-probe.sh | grep DISPLAY_SCANOUT")
    print("          For the flip path use CDD_VA_CONTENT byte_or / nonzero_pages,")
    print("          which measures the surface the compositor actually wrote.")
    print("          A black panel now implicates DCP scanout/geometry or backlight.")
    print("top pixels (BGRA):")
    for px,n in c.most_common(5):
        print("  %s  x%d" % (px.hex(), n))
PY
