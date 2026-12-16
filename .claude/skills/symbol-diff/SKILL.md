---
name: symbol-diff
description: Compare the binary's text symbols against the port's full src/ tree (cross-toolchain compile + nm), classify the diff (Bada platform / tinyxml2 / defunct / phantom / real gameplay), and save organized reports to tmp/symbol-diff/.
user_invocable: true
---

# Symbol Diff

Binary-vs-port symbol coverage. The pipeline is `tools/symbol-diff/run.sh` (Docker cross-compile of every portable `src/**/*.cpp` with Sourcery G++ 4.4.1, then `nm` and diff against `FruitNinjaBada/Bin/FruitNinja.exe`) plus `tools/symbol-diff/classify.py` (buckets the missing symbols). Details and the helper scripts: `tools/symbol-diff/README.md`. Platform-bound files (`*SDL.cpp`, `*Posix.cpp`, `*Win32.cpp`, `src/platform/<backend>/`, `src/main.cpp`) are excluded by the script; see CLAUDE.md "Platform-specific files".

Use it after a batch of subsystem ports to measure coverage, to pick the next biggest gaps, or to check that a Bada/defunct/phantom class is excluded correctly. Per-symbol fidelity is a different tool: `tools/asm-verify/`.

## Pre-requisites
- Docker and the `fnverify-bada` image: `bash tools/asm-verify/setup.sh` (one-time).
- A configured `build/host` (the script copies `build/host/_deps/tinyxml2-src/tinyxml2.h`).

## Run
```sh
bash tools/symbol-diff/run.sh
```

Outputs in `tmp/symbol-diff/`: `binary_symbols_{mangled,demangled}.txt`, `port_full_{mangled,demangled}.txt`, `missing_full_{mangled,demangled}.txt`, `compile_failures.txt`, and `missing_organized.md` (the headline report).

## Report
Read `missing_organized.md` and give the user:
- per-category class and method counts (false positives, Bada, tinyxml2, defunct, phantom, real gameplay);
- the top 10-20 real gameplay gaps;
- the compile-failure count: TUs GCC 4.4.1 cannot parse (lambdas, range-for, `<memory>` smart pointers) are invisible to the diff until fixed.

## Classification rules
The `BADA / LIBRARY / DEFUNCT / PHANTOM / FALSE_POS` sets live in `tools/symbol-diff/classify.py`; keep them in sync with `docs/engine/online-services-audit.md` (the authoritative skip-list). Add a newly identified defunct/Bada/phantom class there.
