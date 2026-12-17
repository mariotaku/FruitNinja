---
name: asm-fix-loop
description: Autonomous find, fix, verify, triage loop over asm-verify divergences (extra code in the port and missing code). Dispatches implementer and re-analyst agents, commits precise file sets, re-runs asm-verify. Use for batch divergence reduction across the port.
user_invocable: true
---

# ASM Fix Loop

Chips at asm-verify divergences, round by round: scan, dispatch, build and test, commit, re-verify, triage. The main session orchestrates; it builds and tests, subagents only edit (CLAUDE.md "Builds happen ONLY in the orchestrator").

Pipeline, verdict definitions and report fields: `tools/asm-verify/README.md`. Short version: MATCH / COSMETIC are definitions (identical normalized streams / differences only in register lists and PC-relative offsets); every other difference is SUSPICIOUS (LCS >= 60%) or DIVERGE and is a real operand-level difference to triage or fix. `similarity` / `score` are informational. Staleness keys on `asm_hash`.

Unattended: `/loop asm-fix-loop` (self-paced) or `/loop 5m asm-fix-loop`.

## Pre-requisites
- Docker, and the `fnverify-bada` image (`bash tools/asm-verify/setup.sh`, one-time).
- A fresh full sweep: `bash tools/asm-verify/run.sh` (`tmp/asm-verify/report.json`). Trust the report only as far as its mtime: a failed cross-build leaves the previous report in place.
- Host build configured in `build/host` (the orchestrator builds; GL tests run headless, `xvfb-run -a ctest ...`).

## 1. Scan targets
`run.sh` enriches every escalated row of `report.json` with `cause` and `likelihood` (HIGH/MED/LOW) via `classify-divergences.py`, and writes `tmp/asm-verify/suggested-triage.json`. Rank from that:

```sh
python3 -c "
import json
d = json.load(open('tmp/asm-verify/report.json'))
# verdict is post-triage; open work = still machine-flagged, or triaged FIX-NEEDED
open_v = ('SUSPICIOUS','DIVERGE','UNPAIRED','FIX-NEEDED')
rows = [s for s in d['symbols'] if s.get('likelihood') in ('HIGH','MED')
        and s['verdict'] in open_v]
rows.sort(key=lambda s: (s['likelihood'] != 'HIGH', s.get('cause') or ''))
for s in rows[:25]:
    print(s['likelihood'], (s.get('cause') or '?').ljust(18), s['verdict'].ljust(10), s['mangled'][:80])
"
```

Take HIGH first, then MED `wrong-offset` / `wrong-const` / `call-graph`. `wrong-offset` is MED because a real field-offset bug and a benign embedder shift look alike; confirm against the struct layout first. Rows tagged `isa-mismatch`, `static-init`, `sched`, `got-idiom`, `std-inline` and `port-guard` are LOW noise unless the diff says otherwise. `SUSPICIOUS-FORWARDER` and pairing gaps are not code fixes: add a `port_mangled` alias in `tools/asm-verify/manifest.toml` after reading both sides (`python3 tools/asm-verify/detect-forwarders.py`, `signature-mismatch.py`).

## 2. Categorise
**Extra code in the port** (diff has `+` lines the binary lacks), by priority:
1. Port-only `if (!X::GetInstance()) return;` guards (the binary never null-checks singletons).
2. `LOG_*` calls (compile out under `__bada__`; remove for cleanliness only).
3. `Matrix44` `Identity()` in ctors/loops; redundant `Vec3` temporaries; duplicate or dead blocks.
4. Singleton `GetInstance()` to direct instance access.
5. Container swaps (`std::vector` for the binary's `Mortar::MemoryPool` / `Mortar::List<T>`): structural, needs RE; port the binary's structure (CLAUDE.md "No band-aid fixes").

**Missing code** (diff has `-` lines): `re-analyst` first. If the port has under about half the binary's code, default to emptying the function and rebuilding it from the binary spec; otherwise patch the gaps.

## 3. Dispatch
- Extra code: `implementer` directly. Brief: symbol, file, what to trim, "edit only; report files changed and what to rebuild".
- Missing code: `re-analyst` (binary pseudocode, port-vs-binary diff, patch-or-rebuild verdict), then `implementer` with that spec.
- Two or three agents per round on disjoint files, in parallel, `run_in_background: true`. Agents report changed files; they do not build, test or commit.
- Pick models per CLAUDE.md: sonnet for RE and implementation.

## 4. Build, test, commit (orchestrator)
After agents finish, one at a time:
1. `cmake --build build/host -j$(nproc)` (reconfigure if a `.cpp` was added or a `CMakeLists.txt` changed).
2. `xvfb-run -a ctest --test-dir build/host --output-on-failure`. The behaviour freeze applies: the scenario trace tests (`ctest -L trace`, goldens in `tests/golden/traces/`) must pass. A fidelity fix that legitimately changes gameplay changes goldens; do not regenerate them inside the loop. Stop and surface it to the owner with the binary evidence.
3. Stage only the files each agent reported (never `git add -A`), commit per agent: `ClassName: <what changed>`.

## 5. Re-verify and triage
```sh
bash tools/asm-verify/run.sh                 # full sweep; or --class Foo for a scoped run (report.scoped.*)
```
Check for regressions, cross-build breakage (a TU GCC 4.4.1 cannot parse drops out of the sweep), and gaps that did not close. Then dispatch `asm-triager` for rows that are SUSPICIOUS / DIVERGE / UNPAIRED or flagged `triage_stale` / `triage_unhashed` (`bash tools/asm-verify/triage.sh --class Foo` slices them). Entries need the row's current `asm_hash` or they suppress nothing. A fix that makes a whole function MATCH/COSMETIC is promoted by the orchestrator, never by an agent: ingest the report (`python3 tools/asm-verify/ledger.py update --report tmp/asm-verify/report.json`, or `--report tmp/asm-verify/report.scoped.json` for a scoped run), write the marker as `// ASM-verified: v1.6.1 <Symbol> @0x<addr>`, then run `python3 tools/asm-verify/markers.py stamp`. Agents keep writing `ASM-spec`; `markers.py check` fails any `ASM-verified` marker the ledger does not back.

## 6. Repeat
Back to step 1 with the fresh report. Stop when targets are exhausted (what remains is structural), the cross-build breaks and cannot be fixed quickly, a golden change needs owner review, the user says stop, or the round limit is hit.

## Do not fix
- Mechanical sweeps stay mechanical: trimming is safe, structural rewrites (containers, algorithms) get their own RE session.
- Do not change signatures casually: even `const&` to by-value changes the mangled name, so confirm against the binary's symbol first (`SmartPtr<T> const&` vs `SmartPtr<T>` is ABI-identical but pairs differently).
- Do not touch platform files (`*SDL.cpp`, `*Posix.cpp`, `*Win32.cpp`, `src/platform/<backend>/`); they are outside the sweep.
- GCC 4.4.1 (`-std=gnu++0x`) breaks silently on `alignas`, `auto`, range-for and lambdas; see `implementer.md`.
- `_GLOBAL__I_*` static initialisers are typically ACCEPT-cosmetic (PIC anchor/GOT noise), but still apply the systemic-rationale rule: the cause must explain the whole diff.
- GL 1.x vs ES2 pipeline code in Draw functions is structural, not mechanical.
- ARM vs Thumb: the binary is mixed-ISA (about 94% ARM) and the cross-build compiles ARM by default, with per-TU overrides in `tools/asm-verify/isa-overrides.cmake`. Rows tagged `isa-mismatch` compare codegen across modes; check `detect-isa-mismatch.py` before treating one as a negative-excess target.
- The inlined std-container `base+4` trap: a `wrong-field` HIGH where the binary does `add GREG, #N; bl <SYM>` and the port reads `[GREG, #N+4]` is the port inlining `find()` on `_M_header`; `offsetof` is identical. Confirm by compiling the real header with the Sourcery toolchain, then ACCEPT-cosmetic. Manual check only.
