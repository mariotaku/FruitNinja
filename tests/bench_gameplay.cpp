// bench_gameplay -- repeatable heavy-gameplay frame-time benchmark.
//
// Boots headless, starts a level (as test_wave_timeline), then times each
// RunHeadless(1) (sim + render + glFinish). With --slice (default on) every
// live fruit in ActorManager group 0 is sliced via Fruit::CollisionResponse
// before each frame to generate juice/splats/particles.
//
// Not a ctest test (built only; see tests/CMakeLists.txt).
//
// Usage: bench_gameplay [--mode=classic|arcade|zen] [--frames=N] [--slice|--no-slice] [--out=FILE.json]

#include "test_harness.h"
#include "game/WaveManager.h"
#include "game/StartupEffects.h"
#include "entities/ActorManager.h"
#include "entities/Fruit.h"
#include "entities/SlashEntity.h"
#include "entities/Entity.h"
#include "screens/MainScreen.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <list>
#include <algorithm>

typedef void (FN_GL_APIENTRY *PFN_glFinish_t)(void);

static double Pct(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    size_t i = (size_t)(p * (double)(sorted.size() - 1) + 0.5);
    return sorted[i];
}

#ifdef __linux__
static long ReadStatusKb(const char* key) {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long v = -1;
    size_t kl = std::strlen(key);
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, key, kl) == 0) { v = std::atol(line + kl); break; }
    }
    std::fclose(f);
    return v;
}
#endif

int main(int argc, char* argv[]) {
    int gameMode = 2;
    const char* modeName = "arcade";
    int frameCount = 1800;
    bool slice = true;
    const char* outPath = NULL;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--mode=", 7) == 0) {
            const char* m = argv[i] + 7;
            if (!std::strcmp(m, "classic")) { gameMode = 0; modeName = "classic"; }
            else if (!std::strcmp(m, "arcade")) { gameMode = 2; modeName = "arcade"; }
            else if (!std::strcmp(m, "zen")) { gameMode = 3; modeName = "zen"; }
            else { std::fprintf(stderr, "FAIL: unknown --mode=%s\n", m); return 1; }
        } else if (std::strncmp(argv[i], "--frames=", 9) == 0) {
            int n = std::atoi(argv[i] + 9);
            if (n > 0) frameCount = n;
        } else if (!std::strcmp(argv[i], "--slice")) slice = true;
        else if (!std::strcmp(argv[i], "--no-slice")) slice = false;
        else if (std::strncmp(argv[i], "--out=", 6) == 0) outPath = argv[i] + 6;
    }

    fn::TestHarness h(argc, argv, "bench_gameplay");
    h.SetInitFrames(120);
    if (!h.ParseFlags()) return 1;
    if (!h.Init()) return 1;

    if (!game_work.mHud || !WaveManager::GetInstance()) {
        std::fprintf(stderr, "FAIL: HUD/WaveManager null after init\n");
        return 1;
    }

    ClearMenuItems();
    if (game_work.mMainScreen) game_work.mMainScreen->SetState(STATE_CAMERA_FADE);
    game_work.gameMode = (uint8_t)gameMode;
    PrepareForLevelStart();
    game_work.bM_bPaused = 0;
    h.RunHeadless(120);

    Mortar::ActorManager* am = h.game.actorManager;
    if (!am) { std::fprintf(stderr, "FAIL: ActorManager null\n"); return 1; }

    PFN_glFinish_t pFinish = (PFN_glFinish_t)SDL_GL_GetProcAddress("glFinish");

    std::vector<double> ms;
    ms.reserve((size_t)frameCount);
    const double freq = (double)SDL_GetPerformanceFrequency();
    long slicedTotal = 0;

    for (int frame = 0; frame < frameCount; ++frame) {
        if (slice) {
            std::vector<Fruit*> live;
            std::list<Mortar::Entity*>::iterator it;
            for (Mortar::Entity* e = am->GetEntityFirst(0, it); e; e = am->GetEntityNext(0, it)) {
                Fruit* f = static_cast<Fruit*>(e);
                if (f->IsActive() && !f->m_bSliced) live.push_back(f);
            }
            for (size_t k = 0; k < live.size(); ++k) {
                _Vector3<float> vel(60.0f, 10.0f, 0.0f);
                live[k]->CollisionResponse(g_pSlashEntities[0], 0, 0, &vel);
                ++slicedTotal;
            }
        }
        Uint64 t0 = SDL_GetPerformanceCounter();
        h.RunHeadless(1);
        if (pFinish) pFinish();
        Uint64 t1 = SDL_GetPerformanceCounter();
        ms.push_back((double)(t1 - t0) * 1000.0 / freq);
    }

    std::vector<double> sorted(ms);
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (size_t i = 0; i < ms.size(); ++i) sum += ms[i];
    const double avg = sum / (double)ms.size();
    const double med = Pct(sorted, 0.5), p95 = Pct(sorted, 0.95), p99 = Pct(sorted, 0.99);
    const double mn = sorted.front(), mx = sorted.back();

    long peakKb = -1, rssKb = -1;
#ifdef __linux__
    peakKb = ReadStatusKb("VmHWM:");
    rssKb = ReadStatusKb("VmRSS:");
#endif

    std::printf("BENCH mode=%s frames=%d slice=%d sliced=%ld avg=%.3fms med=%.3f p95=%.3f p99=%.3f max=%.3f min=%.3f peakRSS=%ldKB rss=%ldKB\n",
                modeName, frameCount, slice ? 1 : 0, slicedTotal, avg, med, p95, p99, mx, mn, peakKb, rssKb);

    if (outPath) {
        FILE* f = std::fopen(outPath, "w");
        if (!f) { std::fprintf(stderr, "FAIL: cannot open %s\n", outPath); return 1; }
        std::fprintf(f, "{\n  \"mode\": \"%s\",\n  \"frames\": %d,\n  \"slice\": %s,\n  \"sliced_total\": %ld,\n",
                     modeName, frameCount, slice ? "true" : "false", slicedTotal);
        std::fprintf(f, "  \"avg_ms\": %.4f,\n  \"median_ms\": %.4f,\n  \"p95_ms\": %.4f,\n  \"p99_ms\": %.4f,\n  \"max_ms\": %.4f,\n  \"min_ms\": %.4f,\n",
                     avg, med, p95, p99, mx, mn);
        std::fprintf(f, "  \"peak_rss_kb\": %ld,\n  \"final_rss_kb\": %ld,\n  \"per_second_avg_ms\": [", peakKb, rssKb);
        for (size_t s = 0; s * 60 < ms.size(); ++s) {
            size_t b = s * 60, e = std::min(ms.size(), b + 60);
            double ss = 0.0;
            for (size_t i = b; i < e; ++i) ss += ms[i];
            std::fprintf(f, "%s%.4f", s ? ", " : "", ss / (double)(e - b));
        }
        std::fprintf(f, "]\n}\n");
        std::fclose(f);
    }

    return h.Shutdown();
}
