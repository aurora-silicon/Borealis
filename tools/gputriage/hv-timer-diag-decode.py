"""Decode `abg hv eval` output for m1n1's native_aic_timer_diag array."""
import json
import sys

NAMES = [
    "last_programmed_cval", "last_fiq_counter", "last_fiq_guest_counter",
    "last_event_counter", "last_rearm_counter", "max_deadline_lateness",
    "max_fiq_to_event", "max_event_to_rearm", "event_count",
    "ipi_bypass_count", "max_ipi_bypass_age", "repost_count",
    "repost_already_unread_count", "repost_stale_count",
    "selfheal_repost_count", "selfheal_repost_asserted_count",
]
SHOW = [
    "event_count", "last_event_counter", "last_rearm_counter",
    "max_event_to_rearm", "max_deadline_lateness", "repost_count",
    "selfheal_repost_count", "selfheal_repost_asserted_count",
]

raw = sys.stdin.read()
try:
    doc = json.loads(raw)
except ValueError:
    print(raw)
    sys.exit(0)
rows = doc.get("value")
if not rows:
    print("no value: " + json.dumps(doc)[:800])
    sys.exit(0)

for cpu, flat in enumerate(rows):
    fields = {n: (flat[i * 2], flat[i * 2 + 1]) for i, n in enumerate(NAMES)}
    for src, label in ((0, "P"), (1, "V")):
        if fields["event_count"][src] == 0 and fields["last_fiq_counter"][src] == 0:
            continue
        # A consumed generation that was never completed: the guest read the
        # EVENT after its most recent timer write, so nothing will re-enable
        # the masked source until the self-heal reposts it.
        stranded = fields["last_event_counter"][src] > fields["last_rearm_counter"][src]
        cells = "  ".join(
            "%s=%d" % (k.replace("last_", "").replace("_counter", ""), fields[k][src])
            for k in SHOW
        )
        print("cpu%-2d %s  %s%s" % (
            cpu, label, cells,
            "   <-- EVENT AFTER LAST REARM" if stranded else ""))
