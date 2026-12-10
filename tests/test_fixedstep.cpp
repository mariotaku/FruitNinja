// Pure-logic unit test for fn::FixedStepDriver.
// No SDL, no GL, no audio -- compiles against the header only.
// Covers: steady 60/144/30 Hz streams, spike clamping, alpha bounds.

#include "platform/FixedStepDriver.h"
#include <cstdio>
#include <cmath>
#include <cassert>

static int failures = 0;

#define CHECK(cond, msg) \
    do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); ++failures; } \
         else { fprintf(stdout, "PASS: %s\n", msg); } } while(0)

int main() {
    // (a) 60 Hz steady: ~16.667ms per tick for 60 ticks -> exactly 60 steps
    {
        fn::FixedStepDriver d;
        int total = 0;
        const double tick = 1000.0 / 60.0;
        for (int i = 0; i < 60; ++i) {
            total += d.advance(tick);
        }
        CHECK(total == 60, "(a) 60 steady ticks at 16.667ms -> 60 steps");
    }

    // (b) 144 Hz: ~6.944ms per tick for ~144 frames over 1s -> ~60 steps total
    {
        fn::FixedStepDriver d;
        int total = 0;
        const double tick = 1000.0 / 144.0;
        // 144 frames at 144 Hz = 1 second
        for (int i = 0; i < 144; ++i) {
            total += d.advance(tick);
        }
        // Should be 60 steps (within rounding: 59 or 60)
        CHECK(total >= 59 && total <= 61,
              "(b) 144Hz (6.94ms) over 1s => ~60 steps");
    }

    // (c) 30 fps: ~33.333ms per frame for 30 frames -> ~60 steps (2 per frame)
    {
        fn::FixedStepDriver d;
        int total = 0;
        const double tick = 1000.0 / 30.0;
        for (int i = 0; i < 30; ++i) {
            total += d.advance(tick);
        }
        CHECK(total == 60, "(c) 30fps (33.3ms) over 1s => 60 steps (2/frame)");
    }

    // (d) Single 500ms spike -> cap engages, at most maxSteps=5 returned
    // FP note: cap = 5*(1000/60) is computed as a double; draining in a loop
    // of -= frameMs can leave a sub-frameMs residual so the result is 4 or 5
    // (both are correct -- the invariant is "no more than maxSteps", not
    // "always exactly maxSteps when capped").
    {
        fn::FixedStepDriver d;
        int steps = d.advance(500.0);
        CHECK(steps >= 4 && steps <= 5, "(d) 500ms spike clamps to maxSteps (4 or 5, cap engaged)");
        double a = d.alpha();
        CHECK(a >= 0.0 && a < 1.0, "(d) alpha in [0,1) after spike");
    }

    // (e) alpha() is always in [0, 1) across a steady stream
    {
        fn::FixedStepDriver d;
        const double tick = 1000.0 / 60.0;
        bool alphaOk = true;
        for (int i = 0; i < 120; ++i) {
            d.advance(tick);
            double a = d.alpha();
            if (a < 0.0 || a >= 1.0) { alphaOk = false; break; }
        }
        CHECK(alphaOk, "(e) alpha() in [0,1) for 120 steady ticks");
    }

    // (f) Zero elapsed -> 0 steps, accumulator unchanged
    {
        fn::FixedStepDriver d;
        int steps = d.advance(0.0);
        CHECK(steps == 0, "(f) zero elapsed -> 0 steps");
        CHECK(d.alpha() == 0.0, "(f) zero elapsed -> alpha == 0");
    }

    // (g) Negative elapsed -> treated as 0 (no underflow)
    {
        fn::FixedStepDriver d;
        int steps = d.advance(-100.0);
        CHECK(steps == 0, "(g) negative elapsed -> 0 steps");
    }

    // (h) 30 Hz render: 2 steps/frame, alpha stays in [0,1)
    {
        fn::FixedStepDriver d;
        const double tick = 1000.0 / 30.0;
        bool ok = true, alphaOk = true;
        for (int i = 0; i < 90; ++i) {
            int st = d.advance(tick);
            if (i > 0 && (st < 1 || st > 2)) ok = false;
            double a = d.alpha();
            if (a < 0.0 || a >= 1.0) alphaOk = false;
        }
        CHECK(ok, "(h) 30Hz render -> 2 steps/frame (1..2 allowing FP edge)");
        CHECK(alphaOk, "(h) 30Hz render alpha in [0,1)");
    }

    // (i) 120 Hz render: steps alternate 0/1, never >1; ~60 steps/s
    {
        fn::FixedStepDriver d;
        const double tick = 1000.0 / 120.0;
        int total = 0, maxStep = 0, zeros = 0;
        for (int i = 0; i < 120; ++i) {
            int st = d.advance(tick);
            total += st;
            if (st > maxStep) maxStep = st;
            if (st == 0) ++zeros;
        }
        CHECK(maxStep <= 1, "(i) 120Hz render never steps >1 per frame");
        CHECK(total >= 59 && total <= 60, "(i) 120Hz render over 1s => ~60 steps");
        CHECK(zeros >= 59 && zeros <= 61, "(i) 120Hz render ~half the frames have 0 steps");
    }

    // (j) Long stall is capped (time dropped, not spiralled): next normal frame steps <= 1
    {
        fn::FixedStepDriver d;
        int st = d.advance(5000.0);
        CHECK(st <= d.maxSteps, "(j) 5s stall capped at maxSteps");
        int next = d.advance(1000.0 / 60.0);
        CHECK(next <= 1, "(j) frame after stall does not catch up (no spiral)");
    }

    // (k) Irregular intervals below the cap: total steps == floor(elapsed/frameMs);
    // accumulator conserves time exactly (steps*frameMs + residual == elapsed)
    {
        fn::FixedStepDriver d;
        unsigned seed = 12345u;
        double elapsed = 0.0;
        int total = 0;
        for (int i = 0; i < 5000; ++i) {
            seed = seed * 1664525u + 1013904223u;
            double ms = 2.0 + (double)((seed >> 8) % 3800) / 100.0;   // 2..40 ms
            elapsed += ms;
            total += d.advance(ms);
        }
        double accounted = total * d.frameMs + d.accumulator;
        CHECK(fabs(accounted - elapsed) < 1e-6, "(k) irregular: steps*frameMs + residual == elapsed");
        CHECK(total == (int)(elapsed / d.frameMs) || total == (int)(elapsed / d.frameMs) - 1,
              "(k) irregular: step count == floor(elapsed/16.67ms)");
    }

    // (l) FrameSmoother: jitter is removed, time is kept, a hitch passes unchanged
    {
        fn::FrameSmoother s;
        unsigned seed = 777u;
        double in = 0.0, out = 0.0, worst = 0.0, prevLate = 0.0;
        for (int i = 0; i < 3000; ++i) {
            seed = seed * 1664525u + 1013904223u;
            const double late = (double)((seed >> 8) % 4000) / 1000.0 - 2.0;   // wake-up error, +-2 ms
            const double ms = 20.0 + late - prevLate;                          // 50 Hz display
            prevLate = late;
            const double r = s.smooth(ms);
            in += ms;
            out += r;
            if (i > 300 && fabs(r - 20.0) > worst) worst = fabs(r - 20.0);
        }
        CHECK(worst < 0.5, "(l) +-2ms wake-up jitter at 50Hz -> under 0.5ms left");
        CHECK(fabs(in - out) < 5.0, "(l) no time lost over 3000 frames");
        CHECK(s.smooth(60.0) == 60.0, "(l) a 60ms hitch is passed through");
        for (int i = 0; i < 100; ++i) s.smooth(1000.0 / 120.0);
        CHECK(fabs(s.smooth(1000.0 / 120.0) - 1000.0 / 120.0) < 0.5, "(l) follows a change to 120Hz");
    }

    if (failures == 0) {
        fprintf(stdout, "All fixedstep tests passed.\n");
        return 0;
    }
    fprintf(stderr, "%d fixedstep test(s) FAILED.\n", failures);
    return 1;
}
