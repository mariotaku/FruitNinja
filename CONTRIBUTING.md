# Contributing

This is a port of Fruit Ninja v1.6.1 (Samsung Bada build). The goal is to match the original binary, not to improve on it. Project policy in full lives in [AGENTS.md](AGENTS.md); this page is the short version for pull requests.

## One pull request, one issue

- Every PR addresses exactly **one** issue and links it (`Closes #N`). Open an issue first if none exists.
- Unrelated changes go in separate PRs, even when they were found together. A PR that bundles several topics will be asked to split before review.
- Keep each commit to one step that builds on its own.

## Behaviour must match the binary

- Anything that changes gameplay or simulation (input timing, stepping, spawning, scoring, physics, RNG, UI flow) needs evidence from the v1.6.1 binary: cite `v1.6.1 <Symbol> @0x<addr>` in the code and the PR.
- No band-aid fixes: no magic numbers that "look right", no branches that mask a symptom, no tuning by trial and error. Find what the binary does and port that.
- A deliberate deviation carries `// DIFFERS: original = X, using Y because <reason>`; a platform-only change carries `// Port specific:`.
- Platform code lives in `*SDL.cpp` / `*Posix.cpp` / `*Win32.cpp` or `src/platform/<backend>/`; public headers don't expose SDL or OS types.

## Markers

- Write `// ASM-spec v1.6.1 <Symbol> @0x<addr>: ...` for behaviour you ported from RE.
- Don't write `// ASM-verified:` by hand; it is only valid when the asm-verify sweep confirms the symbol ([tools/asm-verify](tools/asm-verify/README.md)).

## Tests

- Build and run the suite before opening the PR (`ctest`; see [tests/README.md](tests/README.md)). CI runs it on every PR.
- New components get a unit test against real data or known binary values.
- Golden files (`tests/golden/`) lock in current behaviour. If your change updates one, say why in the PR and give the binary evidence; regenerate, don't hand-edit.

## Never commit

Game data (`FruitNinjaBada/`), build output, or anything under `tmp/`.
