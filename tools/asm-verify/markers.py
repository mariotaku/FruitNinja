#!/usr/bin/env python3
"""Stamp and check `// ASM-verified:` markers against the ledger.

    python3 tools/asm-verify/markers.py check            # CI; exit 1 on any bad marker
    python3 tools/asm-verify/markers.py stamp [--dry-run]

Canonical marker (the only valid form):

    // ASM-verified: v1.6.1 <Symbol> @0x<addr8> hash=<asm_hash16>

It is valid only if tools/asm-verify/verified.json (written by ledger.py update
from an asm-verify sweep) has an entry with the same address, a matching symbol
name, the same asm_hash and a MATCH/COSMETIC verdict. Pure stdlib: no docker,
no binary, no lief.

stamp   rewrites every parseable ASM-verified marker: backed by the ledger ->
        canonical form (hash filled in / refreshed); not backed -> demoted to
        `// ASM-spec v1.6.1 <Symbol> @0x<addr>: (was ASM-verified; ...)`.
        A marker is how the orchestrator PROMOTES an ASM-spec: write
        `// ASM-verified: v1.6.1 <Symbol> @0x<addr>` (no hash) and run stamp.
        Unparsable markers (ranges, several symbols, no address, no version)
        are never modified; they are listed and fail `check`.
check   fails on: unparsable marker, missing hash=, address not in ledger,
        symbol-name mismatch, hash mismatch, ledger verdict not MATCH/COSMETIC,
        unusable ledger, or a ledger whose sweep id (hash of the normalizer/
        scorer scripts) no longer matches the scripts in the tree.
        Ledger entries cited by no marker are reported (informational).

Output: concise summary on stdout, machine-readable JSON in tmp/markers/.
"""
import argparse
import json
import pathlib
import re
import sys

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import ledger as ledger_mod  # noqa: E402

PROJECT_ROOT = SCRIPT_DIR.parent.parent
SRC_DEFAULT = PROJECT_ROOT / "src"
OUT_DEFAULT = PROJECT_ROOT / "tmp" / "markers"
EXTENSIONS = {".cpp", ".h", ".cc", ".cxx", ".hpp", ".inl"}

KEYWORD = "ASM-verified:"
# The keyword must directly follow a comment leader (// , /* , or a block-comment *).
_LEADER_RE = re.compile(r"(?://+|/\*+|\*)[ \t]*ASM-verified:")
_MIDLINE_MARKER_RE = re.compile(r"ASM-verified:\s+(?:\d{4}-\d{2}|v1\.6\.1|binary\b)")
_SYM = r"[A-Za-z_~][^\s@]*"
_CANON_RE = re.compile(
    r"^\s*v1\.6\.1\s+(?P<sym>" + _SYM + r")\s+@0x(?P<addr>[0-9a-f]{8})"
    r"\s+hash=(?P<hash>[0-9a-f]{16})\s*$")
# Legacy / hash-less: optional ISO date, version, symbol, @ addr, then a tail.
_LEGACY_RE = re.compile(
    r"^\s*(?:(?P<date>\d{4}-\d{2}-\d{2}\S*)\s+)?v1\.6\.1\s+(?P<sym>" + _SYM + r")"
    r"\s+@\s?(?P<addr>0x[0-9a-fA-F]{6,8})(?P<rest>.*)$")
_RANGE_RE = re.compile(r"^\s*\.\.\s*0x[0-9a-fA-F]{6,8}")
_REST_OK_RE = re.compile(r"^(?:\s|:|;|\(|-|\.(?!\.))")
_REST_BAD_RE = re.compile(r"^\s*(?:\.\.|/|,|\+)")
_ATTRIB_RE = re.compile(
    r"^\s*[.:;]?\s*\((?:asm-inspector|re-analyst|asm-verify)[^)]*\)\s*[.:;]?\s*$", re.I)

UNPARSABLE_DEMOTED = "ASM-spec (was ASM-verified; not checkable by markers.py):"
M_OK, M_CANON, M_LEGACY, M_BAD = "ok", "canonical", "legacy", "unparsable"


# ---------------------------------------------------------------------------
# Symbol-name tolerance (stdlib re-implementation of the part of
# stale-marker-lint's matcher this needs; lint itself needs lief).
# ---------------------------------------------------------------------------
def _depth_split(s: str, sep_pred):
    """Split on positions where sep_pred(s, i) returns the separator length
    (0 = not a separator), at bracket depth 0."""
    out, buf, depth, i = [], [], 0, 0
    while i < len(s):
        ch = s[i]
        if depth == 0:
            n = sep_pred(s, i)
            if n:
                out.append("".join(buf))
                buf = []
                i += n
                continue
        if ch in "<{(":
            depth += 1
        elif ch in ">})" and depth > 0:
            depth -= 1
        buf.append(ch)
        i += 1
    out.append("".join(buf))
    return out


def _strip_tpl(s: str) -> str:
    out, depth = [], 0
    for ch in s:
        if ch == "<":
            depth += 1
        elif ch == ">":
            depth = max(0, depth - 1)
        elif depth == 0:
            out.append(ch)
    return "".join(out)


def _cut_params(s: str) -> str:
    depth = 0
    for i, ch in enumerate(s):
        if ch == "(" and depth == 0:
            return s[:i]
        if ch in "<{":
            depth += 1
        elif ch in ">}":
            depth = max(0, depth - 1)
    return s


_OP_CALL_RE = re.compile(r"operator\s*\(\)")
_OP_SYM_RE = re.compile(r"operator\s*([^\w\s(]+)")


def _fix_operators(s: str) -> str:
    s = _OP_CALL_RE.sub("operator_call", s)
    return _OP_SYM_RE.sub(lambda m: "operator_" + "".join("%02x" % ord(c) for c in m.group(1)), s)


def name_path(name: str) -> tuple:
    """Normalised right-anchorable path: return type, params, template args and
    thunk/ctor/dtor spellings folded away. 'void Mortar::X::{base dtor}()' and
    'X::~X' both become (..., 'X', '~X')."""
    s = _cut_params(_fix_operators(name.strip())).strip()
    toks = [t for t in _depth_split(s, lambda t, i: 1 if t[i] in " \t" else 0) if t.strip()]
    s = toks[-1].strip() if toks else s
    segs = [_strip_tpl(p).strip()
            for p in _depth_split(s, lambda t, i: 2 if t.startswith("::", i) else 0)]
    segs = [p for p in segs if p]
    if not segs:
        return ()
    last = segs[-1]
    owner = segs[-2] if len(segs) > 1 else None
    if re.match(r"^\{.*dtor\}$", last) and owner:
        segs[-1] = "~" + owner
    elif re.match(r"^\{.*ctor\}$", last) and owner:
        segs[-1] = owner
    m = re.match(r"^T[._](\d+)$", segs[-1])
    if m:
        segs[-1] = "T_" + m.group(1)
    return tuple(segs)


def names_match(cited: str, candidate: str) -> bool:
    a, b = name_path(cited), name_path(candidate)
    if not a or not b:
        return False
    n = min(len(a), len(b))
    return a[-n:] == b[-n:]


# ---------------------------------------------------------------------------
# Marker parsing
# ---------------------------------------------------------------------------
def _split_eol(line: str):
    for e in ("\r\n", "\n", "\r"):
        if line.endswith(e):
            return line[:-len(e)], e
    return line, ""


def parse_line(line: str):
    """None if the line carries no `ASM-verified:` token, else a dict:
    status (canonical/legacy/unparsable), reason, prefix (text before the
    keyword), sym, addr (int), hash, rest, eol."""
    body, eol = _split_eol(line)
    if KEYWORD not in body:
        return None
    rec = {"status": M_BAD, "reason": None, "eol": eol, "text": body.strip(),
           "sym": None, "addr": None, "hash": None, "rest": "", "prefix": ""}
    if body.count(KEYWORD) > 1:
        rec["reason"] = "several ASM-verified: tokens on one line"
        return rec
    m = _LEADER_RE.search(body)
    if not m:
        # Prose ("Downgraded from ASM-verified: the stamp ...") is not a marker;
        # a mid-line token followed by a marker-looking tail is, and is unparsable.
        if not _MIDLINE_MARKER_RE.search(body):
            return None
        rec["reason"] = "ASM-verified: not at the start of a comment"
        return rec
    kw = m.end() - len(KEYWORD)
    rec["prefix"] = body[:kw]
    tail = body[m.end():]
    c = _CANON_RE.match(tail)
    if c:
        rec.update(status=M_CANON, sym=c["sym"], addr=int(c["addr"], 16), hash=c["hash"])
        return rec
    g = _LEGACY_RE.match(tail)
    if not g:
        rec["reason"] = "no 'v1.6.1 <Symbol> @0x<addr>' (old/odd form)"
        return rec
    rest = g["rest"]
    r = _RANGE_RE.match(rest) if rest else None
    if r:
        # `@ 0xSTART..0xEND`: the ledger is keyed on the function start, so the
        # start address is what gets checked; the range survives as a note.
        rec.update(status=M_LEGACY, sym=g["sym"], addr=int(g["addr"], 16),
                   rest=" (range " + g["addr"] + r.group(0).strip() + ")" + rest[r.end():])
        return rec
    if rest and (_REST_BAD_RE.match(rest) or not _REST_OK_RE.match(rest)):
        rec["reason"] = "range / several addresses / symbols after the address"
        return rec
    rec.update(status=M_LEGACY, sym=g["sym"], addr=int(g["addr"], 16), rest=rest)
    return rec


def scan_markers(src_dir: pathlib.Path):
    """[(relpath, lineno, rec)] for every line with an ASM-verified: token."""
    out = []
    for p in sorted(src_dir.rglob("*")):
        if p.suffix not in EXTENSIONS or not p.is_file():
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        try:
            rel = str(p.relative_to(src_dir.parent))
        except ValueError:
            rel = str(p)
        for i, line in enumerate(text.splitlines(keepends=True), 1):
            rec = parse_line(line)
            if rec:
                out.append((rel.replace("\\", "/"), i, rec))
    return out


# ---------------------------------------------------------------------------
# Ledger lookup
# ---------------------------------------------------------------------------
class Index:
    def __init__(self, ledger):
        self.by_addr = {}
        for key, e in ledger["entries"].items():
            try:
                self.by_addr.setdefault(int(e["addr"], 16), []).append((key, e))
            except (KeyError, ValueError, TypeError):
                pass

    def lookup(self, addr: int, sym: str):
        """(key, entry, None) or (None, None, reason)."""
        cands = self.by_addr.get(addr)
        if not cands:
            return None, None, "address 0x%08x not in ledger" % addr
        for key, e in cands:
            if names_match(sym, e.get("name", "")) or (
                    e.get("port_name") and names_match(sym, e["port_name"])):
                return key, e, None
        return None, None, "symbol %r does not match ledger name %r at 0x%08x" % (
            sym, cands[0][1].get("name"), addr)


def canonical_text(sym: str, addr: int, h: str) -> str:
    return "ASM-verified: v1.6.1 %s @0x%08x hash=%s" % (sym, addr, h)


def demoted_text(sym: str, addr: int) -> str:
    return ("ASM-spec v1.6.1 %s @0x%08x: (was ASM-verified; not confirmed by the "
            "asm-verify sweep)" % (sym, addr))


def _note_from_rest(rest: str):
    if not rest.strip() or _ATTRIB_RE.match(rest):
        return None
    return rest.strip().replace("ASM-verified:", "ASM-verified")


# ---------------------------------------------------------------------------
# stamp
# ---------------------------------------------------------------------------
def stamp_text(text_lines, idx: Index):
    """Rewrite one file's lines. Returns (new_lines, plan[list of dict])."""
    new, plan = [], []
    for lineno, line in enumerate(text_lines, 1):
        rec = parse_line(line)
        if rec is None:
            new.append(line)
            continue
        item = {"line": lineno, "symbol": rec["sym"], "text": rec["text"]}
        if rec["status"] == M_BAD:
            # No script can check it, so it is not a verified claim: keep the
            # text, drop the keyword.
            item.update(action="demoted-unparsable", reason=rec["reason"])
            plan.append(item)
            new.append(line.replace(KEYWORD, UNPARSABLE_DEMOTED, 1))
            continue
        key, entry, why = idx.lookup(rec["addr"], rec["sym"])
        if entry is not None and entry.get("raw_verdict") not in ledger_mod.VERIFIED_VERDICTS:
            entry, why = None, "ledger verdict is %s" % entry.get("raw_verdict")
        item["addr"] = "0x%08x" % rec["addr"]
        indent = re.match(r"\s*", rec["prefix"]).group(0)
        note = _note_from_rest(rec["rest"])
        if entry is not None:
            h = entry["asm_hash"]
            item["hash"] = h
            if rec["status"] == M_CANON and rec["hash"] == h:
                item["action"] = "unchanged"
                plan.append(item)
                new.append(line)
                continue
            item["action"] = "restamped" if rec["status"] == M_CANON else "stamped"
            out = rec["prefix"] + canonical_text(rec["sym"], rec["addr"], h)
        else:
            item.update(action="demoted", reason=why)
            out = rec["prefix"] + demoted_text(rec["sym"], rec["addr"])
        new.append(out + rec["eol"])
        if note:
            new.append("%s// (prior marker note: %s)%s" % (indent, note, rec["eol"] or "\n"))
            item["note_kept"] = note
        plan.append(item)
    return new, plan


def cmd_stamp(args) -> int:
    try:
        led = ledger_mod.load_ledger(pathlib.Path(args.ledger))
    except ValueError as e:
        print("stamp: %s" % e, file=sys.stderr)
        return 2
    idx = Index(led)
    src = pathlib.Path(args.src)
    plan_all, counts = [], {}
    for p in sorted(src.rglob("*")):
        if p.suffix not in EXTENSIONS or not p.is_file():
            continue
        with p.open("r", encoding="utf-8", errors="surrogateescape", newline="") as fh:
            lines = fh.read().splitlines(keepends=True)
        if not any(KEYWORD in l for l in lines):
            continue
        new, plan = stamp_text(lines, idx)
        try:
            rel = str(p.relative_to(src.parent)).replace("\\", "/")
        except ValueError:
            rel = str(p)
        for it in plan:
            it["file"] = rel
            counts[it["action"]] = counts.get(it["action"], 0) + 1
        plan_all.extend(plan)
        if new != lines and not args.dry_run:
            with p.open("w", encoding="utf-8", errors="surrogateescape", newline="") as fh:
                fh.write("".join(new))
    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "stamp.json").write_text(json.dumps(
        {"dry_run": args.dry_run, "counts": counts, "plan": plan_all}, indent=2) + "\n")
    print("stamp%s: %s" % (" (dry run)" if args.dry_run else "",
                           ", ".join("%s %d" % (k, counts[k]) for k in sorted(counts)) or "no markers"))
    for it in plan_all:
        if it["action"] == "demoted-unparsable":
            print("  DEMOTED-UNPARSABLE %s:%d  %s  [%s]" % (it["file"], it["line"], it["text"][:110], it["reason"]))
    if args.dry_run or args.verbose:
        for it in plan_all:
            if it["action"] in ("demoted", "stamped", "restamped"):
                print("  %-9s %s:%d %s%s" % (it["action"].upper(), it["file"], it["line"],
                                              it["symbol"], "  (%s)" % it["reason"] if it.get("reason") else ""))
    print("  plan: %s" % (out_dir / "stamp.json"))
    return 0


# ---------------------------------------------------------------------------
# check
# ---------------------------------------------------------------------------
def check_markers(markers, led, verify_sweep: bool, script_dir=None):
    """Returns (failures, cited_keys, ledger_errors)."""
    failures, cited, lerrs = [], set(), []
    if verify_sweep:
        want = ledger_mod.sweep_id(script_dir or ledger_mod.SCRIPT_DIR)
        if led.get("sweep") != want:
            cur = ledger_mod.script_hashes(script_dir or ledger_mod.SCRIPT_DIR)
            diff = [n for n, h in cur.items() if (led.get("scripts") or {}).get(n) != h]
            lerrs.append("ledger sweep id %s != current %s (changed: %s); re-run the "
                         "sweep and ledger.py update --full"
                         % (led.get("sweep"), want, ", ".join(diff) or "?"))
    idx = Index(led)
    for rel, lineno, rec in markers:
        def fail(reason, rel=rel, lineno=lineno, rec=rec):
            failures.append({"file": rel, "line": lineno, "reason": reason,
                             "text": rec["text"][:160]})
        if rec["status"] == M_BAD:
            fail("unparsable: " + rec["reason"])
            continue
        if rec["status"] != M_CANON:
            fail("no hash= (not stamped; run markers.py stamp)")
            continue
        key, entry, why = idx.lookup(rec["addr"], rec["sym"])
        if entry is None:
            fail(why)
            continue
        cited.add(key)
        if entry.get("raw_verdict") not in ledger_mod.VERIFIED_VERDICTS:
            fail("ledger verdict is %s, not MATCH/COSMETIC" % entry.get("raw_verdict"))
        elif entry.get("asm_hash") != rec["hash"]:
            fail("hash %s != ledger %s (asm changed since stamp)" % (rec["hash"], entry.get("asm_hash")))
    return failures, cited, lerrs


def cmd_check(args) -> int:
    markers = scan_markers(pathlib.Path(args.src))
    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    try:
        led = ledger_mod.load_ledger(pathlib.Path(args.ledger))
    except ValueError as e:
        (out_dir / "check.json").write_text(json.dumps(
            {"ok": False, "ledger_error": str(e), "markers": len(markers)}, indent=2) + "\n")
        print("check FAIL: %s (%d ASM-verified markers cannot be backed)" % (e, len(markers)))
        return 1
    failures, cited, lerrs = check_markers(markers, led, not args.no_sweep_id)
    uncited = sorted((k, e["name"], e["addr"]) for k, e in led["entries"].items() if k not in cited)
    ok = not failures and not lerrs
    (out_dir / "check.json").write_text(json.dumps({
        "ok": ok, "markers": len(markers), "failed": len(failures),
        "ledger_errors": lerrs, "failures": failures,
        "ledger_entries": len(led["entries"]),
        "ledger_entries_uncited": [{"mangled": k, "name": n, "addr": a} for k, n, a in uncited],
    }, indent=2) + "\n")
    print("check %s: %d markers, %d ok, %d failed; ledger %d entries, %d cited by no marker"
          % ("PASS" if ok else "FAIL", len(markers), len(markers) - len(failures),
             len(failures), len(led["entries"]), len(uncited)))
    for e in lerrs:
        print("  LEDGER %s" % e)
    limit = args.limit or len(failures)
    for f in failures[:limit]:
        print("  %s:%d  %s" % (f["file"], f["line"], f["reason"]))
    if len(failures) > limit:
        print("  ... %d more (see %s)" % (len(failures) - limit, out_dir / "check.json"))
    return 0 if ok else 1


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("stamp", "check"):
        sp = sub.add_parser(name)
        sp.add_argument("--src", default=str(SRC_DEFAULT))
        sp.add_argument("--ledger", default=str(ledger_mod.LEDGER_DEFAULT))
        sp.add_argument("--out-dir", default=str(OUT_DEFAULT))
        if name == "stamp":
            sp.add_argument("--dry-run", action="store_true")
            sp.add_argument("--verbose", action="store_true")
        else:
            sp.add_argument("--limit", type=int, default=60,
                            help="max failures printed (0 = all); JSON always has all")
            sp.add_argument("--no-sweep-id", action="store_true",
                            help="skip the ledger-vs-scripts sweep id comparison")
    args = ap.parse_args(argv)
    return cmd_stamp(args) if args.cmd == "stamp" else cmd_check(args)


if __name__ == "__main__":
    sys.exit(main())
