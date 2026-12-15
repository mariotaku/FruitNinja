#ifndef FN_PLATFORM_FIXEDSTEPDRIVER_H
#define FN_PLATFORM_FIXEDSTEPDRIVER_H

// fixed-step accumulator shared between the SDL desktop build
// and the Emscripten web build.  No SDL / GL / emscripten dependencies -- pure
// arithmetic so it compiles in any translation unit that includes it.
//
// The simulation design rate is 60 ticks/s (SystemManager::Update writes a
// hardcoded dt = 1/60 s per tick; binary 0x0018ade0).  The accumulator
// converts real elapsed time (ms) into a discrete tick count, guaranteeing
// the simulation always advances at the correct wall-clock rate regardless of
// display refresh (60 / 120 / 144 Hz, or 30 fps when the GPU is under load).
//
// maxSteps=5 is the spiral-of-death guard: on a badly lagging frame the sim
// drains at most 5 ticks so it can never fall further behind.
//
// alpha() returns the fractional residual in [0,1) -- reserved for Phase 2
// render interpolation; Phase 1 does not use it.

namespace fn {

struct FixedStepDriver {
    double frameMs;
    int    maxSteps;
    double accumulator;

    explicit FixedStepDriver(double f = 1000.0 / 60.0, int m = 5)
        : frameMs(f), maxSteps(m), accumulator(0.0) {}

    // Advance the accumulator by `ms` real milliseconds.
    // Returns the number of simulation steps that should be executed.
    // Clamps `ms` to frameMs*maxSteps before accumulating (spiral guard).
    int advance(double ms) {
        if (ms < 0.0) ms = 0.0;
        double cap = frameMs * maxSteps;
        if (ms > cap) ms = cap;
        accumulator += ms;
        int s = 0;
        while (accumulator >= frameMs && s < maxSteps) {
            accumulator -= frameMs;
            ++s;
        }
        return s;
    }

    // Fractional residual in [0, 1) for Phase 2 render interpolation.
    double alpha() const { return accumulator / frameMs; }
};

// Evens out measured frame times while vsync paces the loop. The display shows frames
// at exact intervals, but the loop wakes up to a few ms early or late; fed straight to
// the accumulator, that jitter makes moving objects shake. Returns the average interval
// and pays the difference back in small parts, so no time is lost or added in the long
// run. A hitch (over 25% off) passes through as it is.
struct FrameSmoother {
    double avg;    // current frame interval, 0 = unknown
    double debt;   // measured minus returned so far
    int    off;    // consecutive frames outside the 25% window

    FrameSmoother() : avg(0.0), debt(0.0), off(0) {}

    double smooth(double ms) {
        const double diff = ms - avg;
        if (avg <= 0.0 || diff > 0.25 * avg || diff < -0.25 * avg) {
            if (avg <= 0.0 || ++off >= 8) {   // start, or the frame rate really changed
                avg = ms;
                off = 0;
            }
            return ms;
        }
        off = 0;
        avg += diff * 0.02;
        debt += ms - avg;
        const double pay = debt * 0.05;
        debt -= pay;
        return avg + pay;
    }
};

} // namespace fn

#endif // FN_PLATFORM_FIXEDSTEPDRIVER_H
