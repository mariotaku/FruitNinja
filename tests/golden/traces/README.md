# Scenario trace goldens

Behaviour goldens for the scripted gameplay scenarios in `tests/scenarios/` (ctest label `trace`). Each `<scenario>.trace` is the expected game-level event stream; a PR that changes gameplay behaviour changes a trace and fails CI.

## What is traced

One line per event, `<tick> <kind> <key=value ...>`, tick 0 = boot, tick N = the Nth 1/60 s sim step. Format and tap points: `src/debug/Trace.h` (grep `FN_TRACE(`).

- `input` -- every injected touch event (the scenario's real input path)
- `state` -- task state, mode, score, misses, screen state machines, live screens (on change)
- `rng` -- per tick and stream (`g` = `Math::g_Random`, `w` = `WaveManager::m_Random`): draw count and a hash of every bound and result; `rngseed` on reseed
- `wave`, `spawn`, `slice`, `bombhit`, `miss`, `drop`, `score`, `bonus`, `powerup`, `menuclick`, `gameover`, `sfx`, `music`

The stream holds game-level facts only, so it can later be produced from the original binary and cross-checked.

## Where it is compared

Linux x86_64 only (CI `build-test`): floats are printed `%.3f` and the last digit can differ between compilers and architectures. Elsewhere the scenarios still run through real input and only completion is checked.

## Updating

A diff is a behaviour change. Before updating a golden, establish that the new behaviour is the faithful one: a PR that changes a golden must say why and cite the binary evidence (`v1.6.1 <Symbol> @0x<addr>`) for the new behaviour.

On a Linux x86_64 build:

```
cmake --build build/host --target update-traces
```

A failing CI run uploads the actual traces (artifact `linux-test-screenshots`, `tests/scenarios/traces/`). `FN_TRACE_RNG_DETAIL=1` prints one `rng` line per draw, for locating a divergence (goldens use the aggregated form).
