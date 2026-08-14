#!/bin/zsh
# Read the MTP telemetry page off the live guest and decode + replay it.
#
# ONE hv eval only: every call pauses EL1 for 0.4-1.0s, and an abandoned one
# has frozen the machine before.  Guest writes are uncached, so dc_civac first
# or a stale clean line at EL2 satisfies the read.
set -uo pipefail

SP=/private/tmp/claude-501/-Users-mcruz-Developer-aurora-silicon/4cf393f5-97d0-43a5-95f7-a360b11a482d/scratchpad
W=/private/tmp/aurora-native-aic3-hw-20260813
ABG=/Users/mcruz/Developer/aurora-silicon/AuroraSilicon/auroradbg/.venv/bin/abg
PHYS=0x100200FF000
STAMP=$(date +%H%M%S)

print "== reading telemetry page =="
"$ABG" hv eval --timeout 60 \
  "p.dc_civac($PHYS, 4096); print(iface.readmem($PHYS, 4096).hex())" \
  > "$SP/page-$STAMP.txt" 2>&1
rc=$?
if [[ $rc -ne 0 ]]; then
    print "hv eval FAILED rc=$rc"; cat "$SP/page-$STAMP.txt"; exit 1
fi

# Pull the one long hex run out of whatever framing abg prints around it.
python3 - "$SP/page-$STAMP.txt" "$SP/page-$STAMP.bin" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
runs = re.findall(r'[0-9a-fA-F]{512,}', text)
if not runs:
    print("NO HEX PAYLOAD -- raw output follows:")
    print(text[:2000])
    sys.exit(1)
blob = max(runs, key=len)[:4096 * 2]
open(sys.argv[2], 'wb').write(bytes.fromhex(blob))
print(f"page: {len(blob)//2} bytes")
PY
[[ $? -ne 0 ]] && exit 1

print "\n== decode =="
python3 "$W/tools/decode-apple-mtp-hid-telemetry.py" --raw "$SP/page-$STAMP.bin"

print "\n== replay trackpad frames through the shipping parser =="
python3 "$W/tools/decode-apple-mtp-hid-telemetry.py" --raw "$SP/page-$STAMP.bin" 2>/dev/null \
  | awk '/^  #[0-9]+ if1 /{getline; gsub(/ /,""); print}' > "$SP/cap-$STAMP.txt"
if [[ -s "$SP/cap-$STAMP.txt" ]]; then
    /tmp/mtp-replay "$SP/cap-$STAMP.txt" contacts v
    print -r -- "-- same frames, mouse mode --"
    /tmp/mtp-replay "$SP/cap-$STAMP.txt" mouse v
else
    print "(no if1 trackpad frames captured)"
fi
print "\nartifacts: $SP/page-$STAMP.bin  $SP/cap-$STAMP.txt"
