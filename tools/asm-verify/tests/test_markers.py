"""Unit tests for ledger.py / markers.py. Run:
    python3 -m unittest discover tools/asm-verify/tests
"""
import json
import pathlib
import sys
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import ledger  # noqa: E402
import markers  # noqa: E402

H1 = "0123456789abcdef"
H2 = "fedcba9876543210"


def make_ledger(entries=None):
    e = {
        "_ZN5Fruit4InitEv": {"name": "Fruit::Init()", "addr": "0x001dc5d8",
                             "asm_hash": H1, "raw_verdict": "MATCH"},
        "_ZN3HUDC1Ev": {"name": "HUD::{ctor}()", "addr": "0x00100000",
                        "asm_hash": H1, "raw_verdict": "COSMETIC"},
        "_ZN3HUDD1Ev": {"name": "HUD::{base dtor}()", "addr": "0x00100100",
                        "asm_hash": H1, "raw_verdict": "MATCH"},
        "_ZN4Bomb6UpdateEf": {"name": "Bomb::Update(float)", "addr": "0x00200000",
                              "asm_hash": H1, "raw_verdict": "DIVERGE"},
    }
    if entries is not None:
        e = entries
    return {"schema": 1, "binary": "v1.6.1", "sweep": "x", "scripts": {}, "entries": e}


class Base(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._tmp.name)
        self.src = self.root / "src"
        self.src.mkdir()
        self.ledger_path = self.root / "verified.json"
        self.out = self.root / "out"

    def tearDown(self):
        self._tmp.cleanup()

    def write_ledger(self, data=None):
        ledger.write_ledger(self.ledger_path, data or make_ledger())

    def write_src(self, text, name="a.cpp", crlf=False):
        p = self.src / name
        if crlf:
            text = text.replace("\n", "\r\n")
        p.write_bytes(text.encode())
        return p

    def run_check(self):
        return markers.main(["check", "--src", str(self.src), "--ledger", str(self.ledger_path),
                             "--out-dir", str(self.out), "--no-sweep-id"])

    def run_stamp(self, *extra):
        return markers.main(["stamp", "--src", str(self.src), "--ledger", str(self.ledger_path),
                             "--out-dir", str(self.out), *extra])

    def check_json(self):
        return json.loads((self.out / "check.json").read_text())


class CheckTests(Base):
    def test_valid_marker_passes(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=%s\nvoid f();\n" % H1)
        self.assertEqual(self.run_check(), 0)
        self.assertEqual(self.check_json()["failed"], 0)

    def test_qualification_and_ctor_dtor_tolerance(self):
        self.write_ledger()
        self.write_src(
            "// ASM-verified: v1.6.1 Init @0x001dc5d8 hash=%s\n"
            "// ASM-verified: v1.6.1 HUD::HUD @0x00100000 hash=%s\n"
            "// ASM-verified: v1.6.1 HUD::~HUD @0x00100100 hash=%s\n" % (H1, H1, H1))
        self.assertEqual(self.run_check(), 0)

    def test_missing_hash_fails(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8\n")
        self.assertEqual(self.run_check(), 1)
        self.assertIn("no hash=", self.check_json()["failures"][0]["reason"])

    def test_wrong_hash_fails(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=%s\n" % H2)
        self.assertEqual(self.run_check(), 1)
        self.assertIn("hash", self.check_json()["failures"][0]["reason"])

    def test_non_match_verdict_fails(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Bomb::Update @0x00200000 hash=%s\n" % H1)
        self.assertEqual(self.run_check(), 1)
        self.assertIn("DIVERGE", self.check_json()["failures"][0]["reason"])

    def test_symbol_mismatch_fails(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Fruit::Update @0x001dc5d8 hash=%s\n" % H1)
        self.assertEqual(self.run_check(), 1)
        self.assertIn("does not match", self.check_json()["failures"][0]["reason"])

    def test_addr_not_in_ledger_fails(self):
        self.write_ledger()
        self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x00999999 hash=%s\n" % H1)
        self.assertEqual(self.run_check(), 1)

    def test_unparsable_fails_and_uncited_is_informational(self):
        self.write_ledger()
        self.write_src("// ASM-verified: 2026-01-01 v1.6.1 A::a @0x001dc5d8 + B::b @0x001dc5e8:\n")
        self.assertEqual(self.run_check(), 1)
        j = self.check_json()
        self.assertIn("unparsable", j["failures"][0]["reason"])
        self.assertEqual(len(j["ledger_entries_uncited"]), 4)

    def test_uncited_alone_is_not_failure(self):
        self.write_ledger()
        self.write_src("int x;\n")
        self.assertEqual(self.run_check(), 0)

    def test_missing_ledger_fails(self):
        self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=%s\n" % H1)
        self.assertEqual(self.run_check(), 1)

    def test_sweep_id_mismatch_fails(self):
        self.write_ledger()
        self.write_src("int x;\n")
        rc = markers.main(["check", "--src", str(self.src), "--ledger", str(self.ledger_path),
                           "--out-dir", str(self.out)])
        self.assertEqual(rc, 1)
        self.assertTrue(self.check_json()["ledger_errors"])


class StampTests(Base):
    LEGACY = "    // ASM-verified: 2026-06-18T10:00Z v1.6.1 Fruit::Init @ 0x001dc5d8 (asm-inspector)\n"

    def test_stamp_legacy_to_canonical_and_idempotent(self):
        self.write_ledger()
        p = self.write_src(self.LEGACY + "void f();\n")
        self.assertEqual(self.run_stamp(), 0)
        want = "    // ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=%s\nvoid f();\n" % H1
        self.assertEqual(p.read_text(), want)
        self.assertEqual(self.run_check(), 0)
        self.run_stamp()
        self.assertEqual(p.read_text(), want)

    def test_hashless_new_form_is_stamped(self):
        self.write_ledger()
        p = self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8\n")
        self.run_stamp()
        self.assertIn("hash=" + H1, p.read_text())

    def test_stale_hash_is_restamped(self):
        self.write_ledger()
        p = self.write_src("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=%s\n" % H2)
        self.run_stamp()
        self.assertIn("hash=" + H1, p.read_text())

    def test_demotion_text(self):
        self.write_ledger()
        p = self.write_src("// ASM-verified: v1.6.1 Bomb::Update @0x00200000 hash=%s\n" % H1)
        self.run_stamp()
        self.assertEqual(
            p.read_text(),
            "// ASM-spec v1.6.1 Bomb::Update @0x00200000: (was ASM-verified; not confirmed "
            "by the asm-verify sweep)\n")
        self.assertEqual(self.run_check(), 0)  # no ASM-verified markers left

    def test_symbol_mismatch_demotes(self):
        self.write_ledger()
        p = self.write_src("// ASM-verified: v1.6.1 Other::Thing @0x001dc5d8\n")
        self.run_stamp()
        self.assertIn("ASM-spec v1.6.1 Other::Thing", p.read_text())

    def test_note_is_kept_on_following_line(self):
        self.write_ledger()
        p = self.write_src("// ASM-verified: 2026-01-01 v1.6.1 Fruit::Init @0x001dc5d8: only the tail\n")
        self.run_stamp()
        lines = p.read_text().splitlines()
        self.assertEqual(lines[0], "// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash=" + H1)
        self.assertIn("only the tail", lines[1])
        before = p.read_text()
        self.run_stamp()
        self.assertEqual(p.read_text(), before)

    def test_range_stamped_by_start_and_unparsable_demoted(self):
        self.write_ledger()
        cases = [
            "// ASM-verified: 2026-01-01 v1.6.1 Fruit::Init @ 0x001dc5d8..0x001dc700 (asm-inspector)\n",
            "// ASM-verified: 2026-01-01 v1.6.1 A::a @0x001dc5d8 + B::b @0x001dc5e8:\n",
            "// ASM-verified: 2026-01-01 binary @ 0x001dc5d8 (asm-inspector)\n",
            "// ASM-verified: v1.6.1 Fruit::Init (no address)\n",
        ]
        p = self.write_src("".join(cases))
        self.run_stamp()
        lines = p.read_text().splitlines()
        self.assertTrue(lines[0].startswith("// ASM-verified: v1.6.1 Fruit::Init @0x001dc5d8 hash="))
        self.assertIn("range 0x001dc5d8..0x001dc700", lines[1])
        for orig, got in zip(cases[1:], lines[2:]):
            self.assertNotIn("ASM-verified:", got)
            self.assertEqual(got.split("markers.py):", 1)[1], orig.rstrip("\n").split("ASM-verified:", 1)[1])
        self.assertEqual(self.run_check(), 0)
        before = p.read_text()
        self.run_stamp()
        self.assertEqual(p.read_text(), before)

    def test_prose_mention_without_colon_is_ignored(self):
        self.write_ledger()
        text = ("// (The old ASM-verified stamp cited a stale address 0x0016a058.)\n"
                "// (Downgraded from ASM-verified: the stamp survived a port edit.)\n")
        p = self.write_src(text)
        self.run_stamp()
        self.assertEqual(p.read_text(), text)
        self.assertEqual(self.run_check(), 0)

    def test_dry_run_changes_nothing(self):
        self.write_ledger()
        p = self.write_src(self.LEGACY)
        self.run_stamp("--dry-run")
        self.assertEqual(p.read_text(), self.LEGACY)
        plan = json.loads((self.out / "stamp.json").read_text())
        self.assertEqual(plan["counts"], {"stamped": 1})

    def test_crlf_preserved(self):
        self.write_ledger()
        p = self.write_src(self.LEGACY + "x\n", crlf=True)
        self.run_stamp()
        data = p.read_bytes()
        self.assertNotIn(b"\n", data.replace(b"\r\n", b""))
        self.assertIn(b"hash=" + H1.encode() + b"\r\n", data)


class LedgerTests(Base):
    def row(self, mangled, addr, verdict="MATCH", h=H1, **kw):
        r = {"mangled": mangled, "addr": "0x%08x" % addr, "raw_verdict": verdict,
             "verdict": verdict, "asm_hash": h}
        r.update(kw)
        return r

    def write_report(self, rows, **top):
        p = self.root / "report.json"
        d = {"resolve_operands": True, "symbols": rows}
        d.update(top)
        p.write_text(json.dumps(d))
        return str(p)

    def update(self, report, *extra):
        return ledger.main(["update", "--report", report, "--ledger", str(self.ledger_path), *extra])

    def entries(self):
        return ledger.load_ledger(self.ledger_path)["entries"]

    def test_full_only_keeps_match_and_cosmetic(self):
        rep = self.write_report([self.row("_ZN1A1fEv", 0x1000), self.row("_ZN1A1gEv", 0x1100, "COSMETIC"),
                                 self.row("_ZN1A1hEv", 0x1200, "SUSPICIOUS")], filter=None)
        self.assertEqual(self.update(rep), 0)
        self.assertEqual(sorted(self.entries()), ["_ZN1A1fEv", "_ZN1A1gEv"])
        self.assertEqual(self.entries()["_ZN1A1fEv"]["addr"], "0x00001000")

    def test_partial_merges_and_removes(self):
        full = self.write_report([self.row("_ZN1A1fEv", 0x1000), self.row("_ZN1A1gEv", 0x1100)], filter=None)
        self.update(full)
        part = self.write_report([self.row("_ZN1A1fEv", 0x1000, "DIVERGE"),
                                  self.row("_ZN1A1kEv", 0x1300, h=H2)], filter="*A1*")
        self.assertEqual(self.update(part), 0)
        self.assertEqual(sorted(self.entries()), ["_ZN1A1gEv", "_ZN1A1kEv"])

    def test_full_replaces_everything(self):
        self.update(self.write_report([self.row("_ZN1A1fEv", 0x1000)], filter=None))
        self.update(self.write_report([self.row("_ZN1A1gEv", 0x1100)], filter=None))
        self.assertEqual(sorted(self.entries()), ["_ZN1A1gEv"])

    def test_scope_flags(self):
        old = self.write_report([self.row("_ZN1A1fEv", 0x1000)])  # no filter key
        self.assertEqual(self.update(old), 2)  # ambiguous
        self.assertEqual(self.update(old, "--full"), 0)
        self.assertEqual(self.update(old, "--partial"), 0)
        scoped = self.write_report([self.row("_ZN1A1fEv", 0x1000)], filter="*A*")
        self.assertEqual(self.update(scoped, "--full"), 2)  # contradicts report
        whole = self.write_report([self.row("_ZN1A1fEv", 0x1000)], filter=None)
        self.assertEqual(self.update(whole, "--partial"), 2)

    def test_partial_without_ledger_refused(self):
        rep = self.write_report([self.row("_ZN1A1fEv", 0x1000)], filter="*A*")
        self.assertEqual(self.update(rep), 2)

    def test_output_is_deterministic(self):
        rep = self.write_report([self.row("_ZN1A1gEv", 0x1100), self.row("_ZN1A1fEv", 0x1000)], filter=None)
        self.update(rep)
        first = self.ledger_path.read_bytes()
        self.update(rep)
        self.assertEqual(first, self.ledger_path.read_bytes())
        self.assertTrue(first.endswith(b"}\n"))

    def test_no_resolve_report_refused(self):
        rep = self.write_report([self.row("_ZN1A1fEv", 0x1000)], filter=None, resolve_operands=False)
        self.assertEqual(self.update(rep), 2)


class NameTests(unittest.TestCase):
    def test_names(self):
        m = markers.names_match
        self.assertTrue(m("Fruit::Init", "void Mortar::Fruit::Init(int, float)"))
        self.assertTrue(m("Init", "Fruit::Init()"))
        self.assertTrue(m("Texture::~Texture", "Mortar::Texture::{base dtor}()"))
        self.assertTrue(m("HUD::HUD", "HUD::{ctor}()"))
        self.assertTrue(m("T_2044", "T.2044"))
        self.assertTrue(m("Read<SmartPtr<Effect>,allocator>",
                          "void Mortar::Read<Mortar::SmartPtr<Mortar::Effect>, std::allocator<X>>(int&)"))
        self.assertFalse(m("Fruit::Update", "Fruit::Init()"))
        self.assertFalse(m("Bomb::Init", "Fruit::Init()"))
        self.assertFalse(m("A::~A", "A::{ctor}()"))


if __name__ == "__main__":
    unittest.main()
