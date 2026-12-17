#!/usr/bin/env python3
"""ASM-verified ledger: the only thing that makes an `// ASM-verified:` marker valid.

    python3 tools/asm-verify/ledger.py update --report tmp/asm-verify/report.json --full
    python3 tools/asm-verify/ledger.py update --report tmp/asm-verify/report.scoped.json

The ledger (tools/asm-verify/verified.json) is written ONLY by `update`, from an
asm-verify report.json. It lists every symbol whose machine verdict
(`raw_verdict`, before triage.json) is MATCH or COSMETIC, with the content hash
of the normalized asm that earned it. markers.py stamps/checks source markers
against it. Pure stdlib.

Scope of a report (how `update` knows whether to replace or merge):
  * report.json records `filter` (the --filter glob of the run, null for a whole
    manifest). null -> full sweep: the ledger is replaced. A glob -> partial:
    symbols in the report are replaced/removed, all others are kept.
  * A report without a `filter` key (older asm-verify) needs --full or
    --partial explicitly. --full / --partial that contradict the report's own
    `filter` are refused.
  * Reports from --no-resolve-operands runs are refused (comparison-only).

Header `sweep` is a hash of the normalizer/scorer scripts (SWEEP_SCRIPTS): a rule
change makes every entry stale, markers.py check then fails until a new full
sweep is ingested.
"""
import argparse
import hashlib
import json
import pathlib
import re
import shutil
import subprocess
import sys

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent.parent
LEDGER_DEFAULT = SCRIPT_DIR / "verified.json"

SCHEMA = 1
BINARY = "v1.6.1"
VERIFIED_VERDICTS = ("MATCH", "COSMETIC")

# Scripts whose logic decides a row's verdict / asm_hash. Editing any of them
# invalidates the ledger (sweep id mismatch) until a full sweep is re-ingested.
SWEEP_SCRIPTS = ("asm-verify.py", "verdict_rule.py", "operand_resolve.py",
                 "forwarder_rule.py")


def _file_hash(path: pathlib.Path) -> str:
    # Normalise CRLF so a Windows checkout hashes like a Linux one.
    data = path.read_bytes().replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def script_hashes(script_dir: pathlib.Path = SCRIPT_DIR) -> dict:
    return {n: _file_hash(script_dir / n)[:12] for n in SWEEP_SCRIPTS}


def sweep_id(script_dir: pathlib.Path = SCRIPT_DIR) -> str:
    h = hashlib.sha256()
    for n in SWEEP_SCRIPTS:
        h.update(n.encode() + b"\0" + _file_hash(script_dir / n).encode() + b"\0")
    return h.hexdigest()[:16]


def fmt_addr(addr) -> str:
    if isinstance(addr, str):
        addr = int(addr, 16)
    return "0x%08x" % addr


def load_ledger(path: pathlib.Path) -> dict:
    """Parse + validate. Raises ValueError with a one-line reason."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise ValueError("ledger not found: %s" % path)
    except json.JSONDecodeError as e:
        raise ValueError("ledger is not valid JSON: %s" % e)
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        raise ValueError("ledger schema is not %d" % SCHEMA)
    if data.get("binary") != BINARY:
        raise ValueError("ledger binary is %r, expected %r" % (data.get("binary"), BINARY))
    if not isinstance(data.get("entries"), dict):
        raise ValueError("ledger has no entries object")
    return data


def write_ledger(path: pathlib.Path, data: dict) -> None:
    text = json.dumps(data, indent=2, sort_keys=True, ensure_ascii=True) + "\n"
    path.write_text(text, encoding="utf-8", newline="\n")


# ---------------------------------------------------------------------------
# Demangling (update-time only; the ledger stores the result so check needs none)
# ---------------------------------------------------------------------------
_CXXFILT = shutil.which("c++filt")


def demangle(mangled: str) -> str:
    try:
        import itanium_demangler
        node = itanium_demangler.parse(mangled)
        if node is not None:
            return str(node)
    except Exception:
        pass
    if _CXXFILT:
        try:
            out = subprocess.run([_CXXFILT, mangled], capture_output=True,
                                 text=True, check=True).stdout.strip()
            if out:
                return out
        except Exception:
            pass
    return mangled


# ---------------------------------------------------------------------------
def entry_from_row(row: dict) -> dict:
    e = {
        "name": demangle(row["mangled"]),
        "addr": fmt_addr(row["addr"]),
        "asm_hash": row["asm_hash"],
        "raw_verdict": row["raw_verdict"],
    }
    # Aliased pairs: the port may spell the symbol differently than the binary.
    if row.get("port_mangled"):
        e["port_name"] = demangle(row["port_mangled"])
    return e


def row_qualifies(row: dict) -> bool:
    return (bool(row.get("mangled")) and row.get("addr") is not None
            and row.get("raw_verdict") in VERIFIED_VERDICTS
            and bool(row.get("asm_hash"))
            # A suspect pairing (EMPTY-STUB / SMALLER shape) can MATCH while
            # comparing the wrong bodies, so it never backs a marker.
            and not row.get("pairing_suspect"))


def merge(old_entries: dict, rows: list, full: bool):
    """Return (new_entries, stats). `rows` are the report's symbol rows."""
    base = {} if full else dict(old_entries)
    stats = {"added": 0, "changed": 0, "unchanged": 0, "removed": 0}
    for row in rows:
        key = row.get("mangled")
        if not key:
            continue
        if row_qualifies(row):
            new = entry_from_row(row)
            prev = old_entries.get(key)
            if prev is None:
                stats["added"] += 1
            elif prev != new:
                stats["changed"] += 1
            else:
                stats["unchanged"] += 1
            base[key] = new
        else:
            base.pop(key, None)
    stats["removed"] = len(set(old_entries) - set(base))
    return base, stats


def decide_full(report: dict, full_flag: bool, partial_flag: bool) -> bool:
    """True = full sweep. Raises ValueError on contradiction / ambiguity."""
    if full_flag and partial_flag:
        raise ValueError("--full and --partial are mutually exclusive")
    if "filter" in report:
        report_full = report["filter"] in (None, "")
        if full_flag and not report_full:
            raise ValueError("--full given but the report was scoped with --filter %r"
                             % report["filter"])
        if partial_flag and report_full:
            raise ValueError("--partial given but the report covers the whole manifest")
        return report_full
    if not (full_flag or partial_flag):
        raise ValueError("report.json does not record its --filter scope; "
                         "pass --full or --partial explicitly")
    return full_flag


def cmd_update(args) -> int:
    rp = pathlib.Path(args.report)
    try:
        report = json.loads(rp.read_text(encoding="utf-8"))
    except Exception as e:
        print("ledger: cannot read report %s: %s" % (rp, e), file=sys.stderr)
        return 2
    if not report.get("resolve_operands", True):
        print("ledger: refusing a --no-resolve-operands report (comparison-only; "
              "its asm_hash values are not comparable)", file=sys.stderr)
        return 2
    rows = report.get("symbols")
    if not isinstance(rows, list) or not rows:
        print("ledger: report has no symbols", file=sys.stderr)
        return 2
    try:
        full = decide_full(report, args.full, args.partial)
    except ValueError as e:
        print("ledger: %s" % e, file=sys.stderr)
        return 2

    lp = pathlib.Path(args.ledger)
    old = {}
    if lp.exists():
        try:
            prev = load_ledger(lp)
            old = prev["entries"]
            if not full and prev.get("sweep") != sweep_id():
                print("ledger: existing ledger was written under a different sweep id "
                      "(%s vs %s); a partial merge would mix rule versions -- "
                      "re-run with a full sweep and --full" % (prev.get("sweep"), sweep_id()),
                      file=sys.stderr)
                return 2
        except ValueError as e:
            if not full:
                print("ledger: existing ledger unusable (%s); need --full" % e,
                      file=sys.stderr)
                return 2
    elif not full:
        print("ledger: no existing ledger to merge into; need a full sweep (--full)",
              file=sys.stderr)
        return 2

    entries, stats = merge(old, rows, full)
    unnamed = sum(1 for e in entries.values() if e["name"].startswith("_Z"))
    if unnamed:
        print("ledger: WARNING %d entries could not be demangled (install "
              "itanium-demangler or c++filt); markers cannot match them" % unnamed,
              file=sys.stderr)
    data = {
        "schema": SCHEMA,
        "binary": BINARY,
        "sweep": sweep_id(),
        "scripts": script_hashes(),
        "entries": entries,
    }
    write_ledger(lp, data)
    print("ledger: %s sweep, %d rows -> %d entries (added %d, changed %d, "
          "unchanged %d, removed %d) -> %s"
          % ("full" if full else "partial", len(rows), len(entries),
             stats["added"], stats["changed"], stats["unchanged"],
             stats["removed"], lp))
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    up = sub.add_parser("update", help="ingest an asm-verify report.json")
    up.add_argument("--report", required=True)
    up.add_argument("--ledger", default=str(LEDGER_DEFAULT))
    up.add_argument("--full", action="store_true",
                    help="report covers the whole manifest: replace the ledger")
    up.add_argument("--partial", action="store_true",
                    help="report is a --class/--symbol/--filter run: merge")
    args = ap.parse_args(argv)
    if args.cmd == "update":
        return cmd_update(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
