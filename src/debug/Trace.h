#ifndef FN_DEBUG_TRACE_H
#define FN_DEBUG_TRACE_H

// Port specific: gameplay scenario trace recorder (tests only).
//
// Records game-level events (RNG draws, waves, spawns, slices, score, misses,
// bonuses, game over, SFX/music) as one text line each:
//
//     <tick> <kind> <key=value ...>
//
// The scenario tests (tests/scenarios/) compare that stream against committed
// goldens (tests/golden/traces/) to catch an unintended gameplay change. The
// format is deliberately binary-agnostic -- game-level facts only, no port
// pointers or container internals -- so the same stream can later be produced
// from the original binary and cross-checked.
//
// Tap points call FN_TRACE(kind, fmt, ...) (printf-style payload, floats as
// %.3f). The macro compiles to nothing unless the translation unit is built
// with FN_TRACE_ENABLED, which only the tests' cloned trace libraries define
// (tests/scenarios/CMakeLists.txt) -- never the game executable and never the
// __bada__ cross-build. Arguments are not evaluated when disabled.
//
// Runtime contract (only meaningful in an FN_TRACE_ENABLED build):
//   SetSink(f)     start recording to f (NULL stops); resets the tick to 0
//                  and drops pending RNG aggregates.
//   BeginTick(t)   call once before each sim step; flushes the RNG summary
//                  of the previous tick under that tick's number.
//   Finish()       flush the last RNG summary and the stream.
//
// RNG draws are aggregated per tick and per stream into one line
//   <tick> rng src=<g|w> n=<draws> h=<fnv1a of (max,result) pairs>
// ("g" = Math::g_Random, "w" = WaveManager::m_Random, the only other
// Math::Random instance). Every draw matters -- n catches an extra or missing
// draw, h a changed bound or result. Set FN_TRACE_RNG_DETAIL=1 to emit one
// "rng" line per draw instead (debugging a divergence; goldens use the
// aggregated form).
//
// Ordering within a tick: events in call order, then the tick's RNG summary.

#include <cstdio>
#include <stdint.h>

namespace fn {
namespace trace {

void SetSink(std::FILE* sink);
void BeginTick(int tick);
void Finish();

#ifdef __GNUC__
void Emit(const char* kind, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#else
void Emit(const char* kind, const char* fmt, ...);
#endif

// src: 'g' (Math::g_Random) or 'w' (WaveManager::m_Random).
void Rng(char src, uint32_t max, uint32_t result);

} // namespace trace
} // namespace fn

#if defined(FN_TRACE_ENABLED) && !defined(__bada__)
#define FN_TRACE(...) ::fn::trace::Emit(__VA_ARGS__)
#define FN_TRACE_RNG(src, max, result) ::fn::trace::Rng((src), (max), (result))
#else
#define FN_TRACE(...) ((void)0)
#define FN_TRACE_RNG(src, max, result) ((void)0)
#endif

#endif // FN_DEBUG_TRACE_H
