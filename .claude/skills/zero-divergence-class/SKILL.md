---
name: zero-divergence-class
description: Byte-faithful port of a single class against the original binary. Two-phase workflow producing a complete pseudocode spec via re-analyst, then mechanical fix application via implementer. Use when a class has multiple suspected divergences and the user demands "no divergence allowed".
user_invocable: true
---

# Zero-Divergence Class Port

Takes one class from "probably mostly ported" to byte-faithful, with every method and field checked. The main session orchestrates and builds; subagents edit and analyse only (CLAUDE.md "Builds happen ONLY in the orchestrator").

## When to use
- Visible buggy behaviour that piecemeal RE did not fully explain, or the user says "no divergence allowed".
- asm-verify shows SUSPICIOUS / DIVERGE on a large share of one class's methods, or you have already RE'd about three methods one by one.

Not for: a single-method bug (`re-analyst` then `implementer` directly); a defunct class (stub, do not skip: CLAUDE.md); a class with no port yet (fresh spec, then first-time port).

## Pre-requisites
- GhidraMCP with `FruitNinja_v1_6_1.exe` open.
- Port header and `.cpp` for the class under `src/`.
- Docker image `fnverify-bada` for the final sweep (`bash tools/asm-verify/setup.sh`).

## Step 0: enumerate the class's methods
```sh
mkdir -p tmp/zero-divergence
docker run --rm -v "$(pwd):/work" fnverify-bada bash -c \
  'arm-samsung-nucleuseabi-nm --demangle /work/FruitNinjaBada/Bin/FruitNinja.exe' \
  | grep -E " [TWtw] " > tmp/zero-divergence/binary-text.txt
grep -E " [TWtw] ClassName::" tmp/zero-divergence/binary-text.txt | sort -u
```
`nm` prints raw ELF addresses; Ghidra addresses (and the markers in `src/`) are raw + `0x10000`. Rebase before calling GhidraMCP, and state which convention each address uses in every brief.

## Step 1: Phase 1, re-analyst spec
Dispatch `re-analyst` (background). Brief:

- Goal: a complete, byte-faithful spec for EVERY `<ClassName>` function, to be applied mechanically in Phase 2 with no interpretation.
- Functions: the Step 0 list, with Ghidra addresses.
- Lock the field layout from accessor functions (`GetX` returns `*(this + 0xNN)`); resolve any port-side naming ambiguity with ONE decision.
- Per function: binary pseudocode, the port's current code (`file:line`), the exact divergence, and the spec as `// ASM-spec v1.6.1 <Symbol> @ 0x<addr>: <behaviour>` text. Never `ASM-verified`: an RE spec is not an ASM diff.
- Focus: ctor (all field inits); Reset/Update/Draw as full pseudo-C; weak-inline accessors only for their offsets; large state machines (touch `Update`) broken into named phases.
- Return the spec in the report (the orchestrator saves it to `tmp/zero-divergence/<classname>-spec.md`); cite every binary address.

Do not touch the class while Phase 1 runs.

## Step 2: Phase 2, implementer
Dispatch `implementer` with the saved spec. Brief:

- Apply every fix from the spec mechanically, 1:1. No liberties.
- Add `// ASM-spec v1.6.1 <Symbol> @ 0x<addr>: <behaviour>` per function. Never write `ASM-verified` (the orchestrator promotes in Step 3).
- An unresolved spec item becomes `// TODO: v1.6.1 0x<addr> (<Symbol>) -- <gap>`, never a guess.
- Edit only: no build, no tests, no commit. Report changed files, what to rebuild, which `ctest` cases to run, and any scenario trace you expect to move (behaviour freeze, see `implementer.md`).

## Step 3: verify (orchestrator)
```sh
cmake --build build/host -j$(nproc)                       # must be clean
xvfb-run -a ctest --test-dir build/host --output-on-failure   # incl. -L trace scenario goldens
bash tools/asm-verify/run.sh --class <ClassName>          # tmp/asm-verify/report.scoped.json
rg -n "TODO: v1.6.1" src/<path>/<ClassName>.{cpp,h}       # only intentional deferrals remain
```
If a scenario trace changed, the fix changed gameplay: do not regenerate goldens; show the owner the diff and the binary evidence.

Marker promotion (orchestrator only): ingest the scoped report with `python3 tools/asm-verify/ledger.py update --report tmp/asm-verify/report.scoped.json`, change the `ASM-spec` marker of each symbol whose `raw_verdict` is `MATCH` or `COSMETIC` to `// ASM-verified: v1.6.1 <Symbol> @0x<addr>` (no hash), then run `python3 tools/asm-verify/markers.py stamp`, which fills the hash from the ledger and demotes anything the ledger does not back. Agents never write `ASM-verified`. Every other symbol keeps `ASM-spec`. An `ACCEPT-*` triage verdict is a human judgement, not a confirmation, and `markers.py check` fails an `ASM-verified` marker the ledger does not back. Remaining SUSPICIOUS/DIVERGE rows go to `asm-triager`, or back to Phase 1 if they are real gaps.

Commit per logical fix with precise staging; keep an atomic group together when splitting would leave an inconsistent intermediate state (a field swap and all its readers).

## Pitfalls
1. Address-space confusion (ELF vs Ghidra, above): state the convention in every brief.
2. Field-name swaps from earlier RE: Phase 1 locks layout from accessors.
3. Weak-inline accessors (`GetWidth`): usually right; only confirm the offset.
4. Large physics/state-machine methods need phase-by-phase sub-specs.
5. A caller via vtable `+0xNN` may land on a different address than the symbol's nm address; follow the actual vtable slot.

## Artifacts
`tmp/zero-divergence/<classname>-spec.md` (gitignored), the commits applying it, and an updated `tools/asm-verify/triage.json` after the sweep.
