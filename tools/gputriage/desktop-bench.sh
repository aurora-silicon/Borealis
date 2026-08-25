#!/usr/bin/env bash
# Measure one iteration the same way every time.
#
# Two probe captures bracket a known workload, so every number is a delta over
# a known window rather than a counter accumulated since boot.  Absolute
# counters cannot be compared across builds -- uptime differs, and a longer
# boot looks like more work.  Only the bracketed delta is a result.
#
# Usage:
#   desktop-bench.sh idle [SECONDS]        measure the desktop doing nothing
#   desktop-bench.sh triangle [FRAMES] [SUBMITS]
#                                          measure the windowed D3D11 triangle
#
# Writes BUILD/gputriage/bench-<tag>-{before,after,delta}.txt and prints the
# delta.  The triangle mode also prints the app-side fps the harness reported,
# which is the number the 0.1.705..0.1.710 entries in HARDWARE-ITERATIONS.md
# are directly comparable against.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${AURORA_TRIAGE_OUT:-$REPO/build/gputriage}"
GUEST="${AURORA_GUEST:-j414s}"
# FLIP_DISCARD, not the legacy blt sample.
#
# d3d11-triangle-710.exe used DXGI_SWAP_EFFECT_DISCARD, which this driver
# refuses on a normal context (FLIP_PRESENT reject_reason 2, NOT_FLIP). Every
# frame it "presented" was rejected, it rendered a black window, and the panel
# numbers it produced described the rejection path rather than the desktop --
# measured 600 of 627 flip-present entries in one run were its rejected blts.
# The flip build uses FLIP_DISCARD with three buffers, which is what DWM and
# every modern app actually do.
TRIANGLE='C:\Aurora\Tests\d3d11-triangle-flip.exe'

mode="${1:-idle}"
mkdir -p "$OUT"

probe() { "$HERE/agx-probe.sh" --no-build --paging-diagnostics >"$1" 2>/dev/null; }

case "$mode" in
idle)
    seconds="${2:-60}"
    tag="idle${seconds}"
    probe "$OUT/bench-$tag-before.txt"
    sleep "$seconds"
    probe "$OUT/bench-$tag-after.txt"
    ;;
triangle)
    frames="${2:-600}"
    submits="${3:-0}"
    tag="tri${frames}-s${submits}"
    probe "$OUT/bench-$tag-before.txt"
    # The app MUST run in the interactive session.  A process started over ssh
    # lands on a different window station, where DXGI refuses the swapchain
    # with DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (0x887a0022) -- which reads as a
    # driver failure and is not one.  A scheduled task with an Interactive
    # principal is the only launcher that reaches the real desktop.
    run=$("$HERE/guest-ps.sh" "
        \$exe = 'C:\\Aurora\\Tests\\d3d11-triangle-flip.exe'
        \$out = 'C:\\aurora\\bench-triangle'
        New-Item -ItemType Directory -Force -Path \$out | Out-Null
        \$cmd = '/d /v:on /c set NTAGX_ENUM_LOG=1&&\"' + \$exe +
                '\" --frames=$frames --sync=0 --submits=$submits 1>\"' + \$out +
                '\\run.stdout\" 2>\"' + \$out + '\\run.stderr\" & echo !errorlevel! >\"' +
                \$out + '\\run.rc\"'
        Unregister-ScheduledTask -TaskName AuroraBenchTriangle -Confirm:\$false -ErrorAction SilentlyContinue
        \$a = New-ScheduledTaskAction -Execute 'C:\\Windows\\System32\\cmd.exe' -Argument \$cmd
        \$p = New-ScheduledTaskPrincipal -UserId 'auroratest' -LogonType Interactive -RunLevel Highest
        Register-ScheduledTask -TaskName AuroraBenchTriangle -Action \$a -Principal \$p | Out-Null
        Remove-Item (\$out + '\\run.rc'), (\$out + '\\run.stdout'),
                    (\$out + '\\run.stderr') -ErrorAction SilentlyContinue
        \$sw = [Diagnostics.Stopwatch]::StartNew()
        Start-ScheduledTask -TaskName AuroraBenchTriangle
        # Poll the task, not the process: the task is the only thing whose
        # start and finish both belong to the interactive session.
        while (\$sw.Elapsed.TotalSeconds -lt 60) {
            Start-Sleep -Milliseconds 250
            if ((Get-ScheduledTask -TaskName AuroraBenchTriangle).State -ne 'Running') {
                if (Test-Path (\$out + '\\run.rc')) { break }
            }
        }
        \$sw.Stop()
        'ELAPSED_MS=' + [int]\$sw.Elapsed.TotalMilliseconds
        'RC=' + ((Get-Content (\$out + '\\run.rc') -ErrorAction SilentlyContinue) -join '')
        Get-Content (\$out + '\\run.stderr') -ErrorAction SilentlyContinue | Select-Object -Last 4
    ")
    printf '%s\n' "$run" | tee "$OUT/bench-$tag-run.txt"
    elapsed=$(printf '%s' "$run" | sed -n 's/.*ELAPSED_MS=\([0-9]*\).*/\1/p' | head -1)
    probe "$OUT/bench-$tag-after.txt"
    seconds=$(awk "BEGIN{print ${elapsed:-1000}/1000}")
    if [ -n "$elapsed" ] && [ "$elapsed" -gt 0 ]; then
        awk -v f="$frames" -v ms="$elapsed" \
            'BEGIN{printf "APP %.2f fps (%d frames in %.3f s)\n", f/(ms/1000), f, ms/1000}'
    fi
    ;;
*)
    sed -n '2,20p' "$0" >&2; exit 2 ;;
esac

python3 "$HERE/diag-delta.py" \
    "$OUT/bench-$tag-before.txt" "$OUT/bench-$tag-after.txt" \
    --seconds "$seconds" | tee "$OUT/bench-$tag-delta.txt"
