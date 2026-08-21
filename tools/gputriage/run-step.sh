#!/usr/bin/env bash
# Run a build/deploy/boot step, GATE ON ITS EXIT STATUS, and never hide a failure.
#
# WHY THIS EXISTS: the recurring failure mode in this project is not a broken
# script -- it is a WORKING script whose failure was invisible at the call site
# because the caller piped it through `tail`/`head` and read "no error" as
# success. Three separate times on 2026-08-15:
#   1. repoint-registrations.sh died (oversized -EncodedCommand) -> stderr was
#      suppressed -> the deploy "succeeded" while the driver could not load.
#   2. `find -newermt "-3H"` matched nothing (bfs rejects relative timestamps)
#      -> concluded "no changes in the tree" when there were ~1000 lines of them.
#   3. deploy-agx.sh aborted after 2 lines; the caller used `tail -2`, saw the
#      banner, and burned a boot testing the PREVIOUS build.
# Each cost a hardware cycle. Truncating output is fine; truncating it WITHOUT
# checking rc is what breaks.
#
# On success: prints the last N lines (default 3) -- keep your output small.
# On failure: prints the FULL captured output and exits non-zero, so a failed
# step can never be mistaken for a quiet one.
#
# usage: run-step.sh [-n LINES] <label> <command...>
set -uo pipefail
lines=3
if [ "${1:-}" = "-n" ]; then lines="$2"; shift 2; fi
label="${1:?usage: run-step.sh [-n N] <label> <command...>}"; shift
log=$(mktemp -t aurora-step)
"$@" >"$log" 2>&1
rc=$?
if [ $rc -ne 0 ]; then
    echo "=== STEP FAILED: $label (rc=$rc) — full output follows ===" >&2
    cat "$log" >&2
    rm -f "$log"
    exit $rc
fi
echo "--- $label: OK (rc=0) ---"
tail -n "$lines" "$log"
rm -f "$log"
