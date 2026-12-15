"""Re-render report.md from existing report.json + (possibly updated) triage.json.

Used after editing triage.json manually to regenerate report.md without
re-running the full asm-verify Docker pipeline.

Usage:
    python tools/asm-verify/rerender-report.py [--project <root>]

    --project  Path to project root (default: two dirs above this script,
               i.e. the fruit-ninja repo root).

Reads:  <project>/tmp/asm-verify/report.json
        <project>/tools/asm-verify/triage.json
Writes: <project>/tmp/asm-verify/report.md (and updates report.json verdicts in-place)
"""
import argparse
import json
from collections import Counter
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
parser.add_argument("--project", default=None,
                    help="Project root (default: inferred from script location)")
args = parser.parse_args()

PROJECT = Path(args.project).resolve() if args.project else Path(__file__).resolve().parent.parent.parent
REPORT_JSON = PROJECT / "tmp" / "asm-verify" / "report.json"
REPORT_MD   = PROJECT / "tmp" / "asm-verify" / "report.md"
TRIAGE_JSON = PROJECT / "tools" / "asm-verify" / "triage.json"

with open(REPORT_JSON, encoding="utf-8") as f:
    payload = json.load(f)
results = payload["symbols"]
with open(TRIAGE_JSON, encoding="utf-8") as f:
    triage = json.load(f)


def apply_triage(rs, tr):
    """Same rule as asm-verify.py apply_triage: keyed on asm_hash; an entry with
    no asm_hash never suppresses a row; a FORWARDER pairing is never cleared.
    Starts from `raw_verdict` (the machine verdict) so re-applying an edited
    triage.json can also UN-apply a removed or invalidated entry."""
    for r in rs:
        if r.get("raw_verdict"):
            r["verdict"] = r["raw_verdict"]
            r["reason"] = r.pop("raw_reason", None) or r.get("reason")
        for k in ("triage_stale", "triage_unhashed"):
            r.pop(k, None)
        entry = tr.get(r["mangled"])
        if not entry:
            continue
        susp = r.get("pairing_suspect")
        if susp and susp.get("shape") == "FORWARDER":
            r["triage_suppressed_by_pairing"] = True
            continue
        if not entry.get("asm_hash"):
            r["triage_unhashed"] = True
            continue
        if r.get("asm_hash") != entry["asm_hash"]:
            r["triage_stale"] = True
            continue
        new_v = entry.get("verdict")
        if new_v in ("ACCEPT-cosmetic", "ACCEPT-deferred", "ACCEPT-defunct", "FIX-NEEDED"):
            r["raw_reason"] = r.get("reason")
            r["verdict"] = new_v
            r["reason"] = "triaged: " + entry.get("reason", entry.get("verdict"))
    return rs


results = apply_triage(results, triage)

VERDICTS = ("MATCH", "COSMETIC", "ACCEPT-cosmetic", "ACCEPT-deferred",
            "ACCEPT-defunct", "SUSPICIOUS", "FIX-NEEDED", "DIVERGE",
            "SUSPICIOUS-FORWARDER", "UNPAIRED")
_need = [r for r in results if r["verdict"] not in ("MATCH", "COSMETIC")]
n_unhashed = sum(1 for r in _need if r.get("triage_unhashed"))
n_stale = sum(1 for r in _need if r.get("triage_stale"))

lines = ["# asm-verify report", ""]
counts = Counter(r["verdict"] for r in results)
lines.append("## Summary")
for v in VERDICTS:
    if v in counts:
        lines.append(f"- {v}: {counts[v]}")
if n_unhashed:
    lines.append(f"- untriaged (triage entry has no asm_hash): {n_unhashed}")
if n_stale:
    lines.append(f"- untriaged (triage entry stale: asm_hash changed): {n_stale}")
lines.append("")
lines.append("## Per-symbol verdicts")
lines.append("")
lines.append("| Verdict | Symbol | Binary @ | Reason |")
lines.append("|---|---|---|---|")
for r in results:
    lines.append(f"| {r['verdict']} | `{r['mangled']}` | `{r['addr']}` | {r['reason']} |")
lines.append("")
escalations = [r for r in results
               if r["verdict"] in ("SUSPICIOUS", "DIVERGE", "FIX-NEEDED",
                                   "SUSPICIOUS-FORWARDER")]
if escalations:
    lines.append("## Escalations (need triage)")
    for r in escalations:
        lines.append("")
        lines.append(f"### `{r['mangled']}` @ `{r['addr']}`")
        if r.get("triage_stale"):
            lines.append("")
            lines.append("WARNING: triage entry stale (normalized asm changed since last triage)")
        if r.get("triage_unhashed"):
            lines.append("")
            lines.append("WARNING: triage entry has no asm_hash -- ignored, row is untriaged")
        lines.append("")
        lines.append("Notes: ")
        if r.get("score") is not None:
            lines.append(f"Score: {r['score']}/{r.get('max_score', '?')}")
        lines.append("")
        lines.append("```diff")
        lines.extend(r.get("diff", []))
        lines.append("```")
REPORT_MD.write_text("\n".join(lines) + "\n", encoding="utf-8")

# Update report.json in place: every field (raw_verdict, asm_hash,
# pairing_suspect, cause/likelihood, resolve_operands, ...) is preserved; only
# the triage-derived fields change.
payload["symbols"] = results
with open(REPORT_JSON, "w", encoding="utf-8") as f:
    json.dump(payload, f, indent=2)

print("Verdict tally:")
for v in VERDICTS:
    if v in counts:
        print(f"  {v}: {counts[v]}")
if n_unhashed:
    print(f"  untriaged (triage entry has no asm_hash): {n_unhashed}")
if n_stale:
    print(f"  untriaged (triage entry stale: asm_hash changed): {n_stale}")
print(f"\nReport: {REPORT_MD}")
