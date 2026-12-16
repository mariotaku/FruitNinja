// test_scenario_trace -- deterministic gameplay scenarios recorded as text
// traces and compared against committed goldens (tests/golden/traces/).
//
//   test_scenario_trace <scenario> [--golden-dir=<dir>] [--out-dir=<dir>] [--update-golden]
//
// Without --golden-dir the trace is only written (out-dir defaults to
// ./traces) -- e.g. run twice into two dirs and diff to check determinism.
//
// Scenarios (all start from a cold boot with a fresh hermetic save):
//   boot     boot to the main menu, idle 600 ticks, no input
//   classic  slice New Game, slice Classic, sweep the play area until game
//            over (or 30 s), then let the game-over screen settle
//   zen      New Game -> Zen, sweep for 30 s
//   arcade   New Game -> Arcade, sweep for 30 s
//   dojo     slice the Dojo ring, wait, slice the Dojo back bomb, settle
//
// Every input goes through the REAL path: synthetic SDL_FINGER* events into
// InputTranslatorSDL::DrainSDLEvent (Game::runFrames only honours SDL_QUIT),
// dispatched by Game::stepUpdate's DispatchForSimTick. Menu swipes are aimed
// at the live position of the target button's entity (read-only), so the
// script survives layout tweaks; the injected coordinates are themselves
// recorded as "input" lines, so the golden pins the exact per-tick input.
//
// Determinism: TestHarness pins FN_RNG_SEED=1; this driver pins
// FN_FIXED_DAY (FN::Platform_GetDayNumber) and steps one fixed 1/60 tick per
// iteration with no wall clock. Tick 0 = Game::init; tick N = the Nth sim
// step.
//
// Trace content comes from FN_TRACE tap points, which only record when the
// game/engine libraries are the FN_TRACE_ENABLED clones (FN_TRACE_COMPARE=1,
// Linux x86_64 only -- see tests/scenarios/CMakeLists.txt). Elsewhere the
// scenario still runs end to end through real input and only its completion
// is checked. The driver's own "scenario"/"input"/"state" lines are written
// in both cases.

#define FN_TEST 1
#include "test_harness.h"
#include "debug/Trace.h"
#include "platform/InputTranslatorSDL.h"
#include "screens/MainScreen.h"
#include "screens/GameModeScreen.h"
#include "screens/DojoScreen.h"
#include "screens/GameOverScreen.h"
#include "screens/PauseScreen.h"
#include "screens/BonusScreen.h"
#include "screens/ShopScreen.h"
#include "screens/AboutScreen.h"
#include "hud/MenuButton.h"
#include "hud/HUD.h"
#include "entities/Entity.h"
#include "game/GameWork.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <list>
#include <fstream>
#include <sys/stat.h>
#ifdef _WIN32
#  include <direct.h>
#endif

#ifndef FN_TRACE_COMPARE
#define FN_TRACE_COMPARE 0
#endif

namespace {

const char* const kFixedDay = "20000";   // 2024-10-04, any fixed value works

// ---------------------------------------------------------------- utilities

void MakeDir(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur += path[i];
        if ((path[i] == '/' || path[i] == '\\' || i + 1 == path.size()) && cur.size() > 1) {
#ifdef _WIN32
            _mkdir(cur.c_str());
#else
            mkdir(cur.c_str(), 0755);
#endif
        }
    }
}

bool ReadLines(const std::string& path, std::vector<std::string>& out) {
    std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') line.erase(line.size() - 1);
        out.push_back(line);
    }
    return true;
}

bool CopyTextFile(const std::string& from, const std::string& to) {
    std::ifstream in(from.c_str(), std::ios::in | std::ios::binary);
    std::ofstream out(to.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    if (!in || !out) return false;
    out << in.rdbuf();
    return (bool)out;
}

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// ---------------------------------------------------------- live game state

template <class T>
T* FindControl() {
    if (!game_work.mHud) return NULL;
    for (std::list<HUDControl*>::iterator it = game_work.mHud->controls.begin();
         it != game_work.mHud->controls.end(); ++it) {
        T* t = dynamic_cast<T*>(*it);
        if (t) return t;
    }
    return NULL;
}

std::string ScreenList() {
    std::string s;
    struct Entry { const char* name; bool present; };
    Entry e[] = {
        { "Main",     FindControl<MainScreen>()     != NULL },
        { "GameMode", FindControl<GameModeScreen>() != NULL },
        { "Dojo",     FindControl<DojoScreen>()     != NULL },
        { "Shop",     FindControl<ShopScreen>()     != NULL },
        { "About",    FindControl<AboutScreen>()    != NULL },
        { "GameOver", FindControl<GameOverScreen>() != NULL },
        { "Bonus",    FindControl<BonusScreen>()    != NULL },
    };
    for (size_t i = 0; i < sizeof(e) / sizeof(e[0]); ++i) {
        if (!e[i].present) continue;
        if (!s.empty()) s += '+';
        s += e[i].name;
    }
    return s.empty() ? std::string("none") : s;
}

std::string StateLine() {
    MainScreen*     ms  = game_work.mMainScreen;
    PauseScreen*    ps  = FindControl<PauseScreen>();
    GameOverScreen* gos = FindControl<GameOverScreen>();
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "task=%d mode=%d paused=%d score=%d misses=%d main=%d pause=%d gameover=%d screens=%s",
                  (int)game_work.taskStateIndex, (int)game_work.gameMode,
                  (int)game_work.bM_bPaused, game_work.currentScore,
                  (int)game_work.missCount,
                  ms ? ms->m_State : -1, ps ? ps->m_State : -1,
                  gos ? gos->m_State : -1, ScreenList().c_str());
    return buf;
}

// ------------------------------------------------------------------ driver

enum InputKind { IN_DOWN, IN_MOVE, IN_UP };

struct ScheduledInput {
    int       tick;
    int       finger;
    InputKind kind;
    float     x, y;   // game coords: x in [-240,240] right-positive, y in [-160,160] up-positive
};

struct Driver {
    fn::TestHarness* h;
    int tick;
    std::vector<ScheduledInput> pending;
    std::string lastState;

    explicit Driver(fn::TestHarness* harness) : h(harness), tick(0) {}

    void Inject(const ScheduledInput& in) {
        static const char* const kNames[] = { "down", "move", "up" };
        fn::trace::Emit("input", "finger=%d act=%s x=%.3f y=%.3f",
                        in.finger, kNames[in.kind], in.x, in.y);
        SDL_Event ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.type = in.kind == IN_DOWN ? SDL_FINGERDOWN
                : in.kind == IN_MOVE ? SDL_FINGERMOTION : SDL_FINGERUP;
        ev.tfinger.fingerId = (SDL_FingerID)(100 + in.finger);
        // Inverse of Layout::TouchToGame for the harness's full-window 3:2
        // viewport: gx = nx*480 - 240, gy = 160 - ny*320.
        ev.tfinger.x = (in.x + 240.0f) / 480.0f;
        ev.tfinger.y = (160.0f - in.y) / 320.0f;
        ev.tfinger.pressure = in.kind == IN_UP ? 0.0f : 1.0f;
        h->game.inputTranslator->DrainSDLEvent(ev, h->window);
    }

    void Step() {
        ++tick;
        fn::trace::BeginTick(tick);
        std::vector<ScheduledInput> later;
        for (size_t i = 0; i < pending.size(); ++i) {
            if (pending[i].tick == tick) Inject(pending[i]);
            else later.push_back(pending[i]);
        }
        pending.swap(later);
        h->game.runFrames(1);
        ObserveState();
    }

    void ObserveState() {
        std::string s = StateLine();
        if (s != lastState) {
            fn::trace::Emit("state", "%s", s.c_str());
            lastState = s;
        }
    }

    bool Alive() const { return h->game.running; }

    void RunTicks(int n) {
        for (int i = 0; i < n && Alive(); ++i) Step();
    }

    // Steps until cond() holds (checked before each step); false on timeout.
    bool RunUntil(bool (*cond)(), int maxTicks) {
        for (int i = 0; i < maxTicks && Alive(); ++i) {
            if (cond()) return true;
            Step();
        }
        return cond();
    }

    // One finger stroke from (x0,y0) to (x1,y1): down on the next tick, a
    // move per tick for `moves` ticks, up on the tick after. Runs those ticks.
    void Swipe(float x0, float y0, float x1, float y1, int moves) {
        ScheduledInput in;
        in.finger = 0;
        in.tick = tick + 1; in.kind = IN_DOWN; in.x = x0; in.y = y0;
        pending.push_back(in);
        for (int i = 1; i <= moves; ++i) {
            const float t = (float)i / (float)moves;
            in.tick = tick + 1 + i; in.kind = IN_MOVE;
            in.x = x0 + (x1 - x0) * t;
            in.y = y0 + (y1 - y0) * t;
            pending.push_back(in);
        }
        in.tick = tick + 2 + moves; in.kind = IN_UP; in.x = x1; in.y = y1;
        pending.push_back(in);
        RunTicks(moves + 2);
    }
};

// ---------------------------------------------------- menu target selection

typedef MenuButton* (*ButtonGetter)();

MenuButton* NewGameButton() { return game_work.mMainScreen ? game_work.mMainScreen->m_pGameModeButton : NULL; }
MenuButton* DojoRingButton() { return game_work.mMainScreen ? game_work.mMainScreen->m_pStoreButton : NULL; }
MenuButton* ClassicButton() { GameModeScreen* g = FindControl<GameModeScreen>(); return g ? g->m_pClassicButton : NULL; }
MenuButton* ZenButton()     { GameModeScreen* g = FindControl<GameModeScreen>(); return g ? g->m_pZenButton : NULL; }
MenuButton* ArcadeButton()  { GameModeScreen* g = FindControl<GameModeScreen>(); return g ? g->m_pArcadeButton : NULL; }
MenuButton* DojoBackButton() { DojoScreen* d = FindControl<DojoScreen>(); return d ? d->TestGetBackButton() : NULL; }

ButtonGetter s_Target = NULL;
bool TargetReady() {
    MenuButton* b = s_Target ? s_Target() : NULL;
    return b && b->m_pEntity;
}

bool GameModeScreenUp()   { return FindControl<GameModeScreen>() != NULL; }
bool DojoScreenUp()       { return FindControl<DojoScreen>() != NULL; }
bool DojoScreenGone()     { return FindControl<DojoScreen>() == NULL; }
// The back bomb self-removes when its slice lands (its pointer then dangles,
// so "done" must not wait for the slower screen fade-out before retrying).
bool DojoBackFired()      { DojoScreen* d = FindControl<DojoScreen>(); return !d || d->TestTransitionFired(); }
bool GameOverScreenUp()   { return FindControl<GameOverScreen>() != NULL; }
bool GameplayRunning()    { return FindControl<GameModeScreen>() == NULL && game_work.bM_bPaused == 0; }

// Swipe through the target button's entity until done() holds. Each attempt
// waits for the button, lets its intro settle, swipes a short near-horizontal
// stroke through the entity's live position, then waits for the transition.
// The stroke is kept short so it cannot reach neighbouring menu items (the
// main menu's quit bomb quits the game).
bool SliceMenuButton(Driver& d, ButtonGetter target, bool (*done)(), const char* what) {
    for (int attempt = 0; attempt < 6 && d.Alive(); ++attempt) {
        s_Target = target;
        if (!d.RunUntil(TargetReady, 900)) {
            std::fprintf(stderr, "[scenario] %s: button never appeared\n", what);
            return false;
        }
        d.RunTicks(60);
        MenuButton* b = target();
        if (!b || !b->m_pEntity) continue;
        const float px = b->m_pEntity->pos.x;
        const float py = b->m_pEntity->pos.y;
        d.Swipe(px - 70.0f, py + 8.0f, px + 70.0f, py - 8.0f, 6);
        if (d.RunUntil(done, 400)) return true;
        std::fprintf(stderr, "[scenario] %s: attempt %d did not transition\n", what, attempt + 1);
    }
    return false;
}

// Repeated full-width strokes across the play area at varying heights and
// directions, so some fruit are sliced, some missed, and bombs get hit. With
// stopOnGameOver, returns early once the game-over screen is up (+ settle) so
// no stroke ever lands on the game-over menu.
void PlaySweeps(Driver& d, int totalTicks, bool stopOnGameOver) {
    static const float kHeights[] = { -30.0f, 35.0f, 0.0f, 65.0f, -60.0f, 15.0f, 50.0f, -15.0f };
    const int nHeights = (int)(sizeof(kHeights) / sizeof(kHeights[0]));
    const int end = d.tick + totalTicks;
    int i = 0;
    while (d.tick < end && d.Alive()) {
        if (stopOnGameOver && GameOverScreenUp()) break;
        const float y = kHeights[i % nHeights];
        if ((i & 1) == 0) d.Swipe(-220.0f, y - 10.0f, 220.0f, y + 10.0f, 12);
        else              d.Swipe( 220.0f, y + 10.0f, -220.0f, y - 10.0f, 12);
        d.RunTicks(16);
        ++i;
    }
    if (stopOnGameOver && GameOverScreenUp()) d.RunTicks(240);
}

// --------------------------------------------------------------- scenarios

bool ScenarioBoot(Driver& d) {
    d.RunTicks(600);
    return d.Alive();
}

bool EnterMode(Driver& d, ButtonGetter modeButton, const char* what) {
    if (!SliceMenuButton(d, NewGameButton, GameModeScreenUp, "new game")) return false;
    return SliceMenuButton(d, modeButton, GameplayRunning, what);
}

bool ScenarioClassic(Driver& d) {
    if (!EnterMode(d, ClassicButton, "classic")) return false;
    PlaySweeps(d, 1800, true);
    return d.Alive();
}

bool ScenarioZen(Driver& d) {
    if (!EnterMode(d, ZenButton, "zen")) return false;
    PlaySweeps(d, 1800, false);
    return d.Alive();
}

bool ScenarioArcade(Driver& d) {
    if (!EnterMode(d, ArcadeButton, "arcade")) return false;
    PlaySweeps(d, 1800, false);
    return d.Alive();
}

bool ScenarioDojo(Driver& d) {
    if (!SliceMenuButton(d, DojoRingButton, DojoScreenUp, "dojo")) return false;
    d.RunTicks(120);
    if (!SliceMenuButton(d, DojoBackButton, DojoBackFired, "dojo back")) return false;
    if (!d.RunUntil(DojoScreenGone, 600)) {
        std::fprintf(stderr, "[scenario] dojo back: DojoScreen never left\n");
        return false;
    }
    d.RunTicks(240);
    return d.Alive();
}

struct Scenario {
    const char* name;
    bool (*run)(Driver&);
};

const Scenario kScenarios[] = {
    { "boot",    ScenarioBoot    },
    { "classic", ScenarioClassic },
    { "zen",     ScenarioZen     },
    { "arcade",  ScenarioArcade  },
    { "dojo",    ScenarioDojo    },
};

// ---------------------------------------------------------------- compare

int CompareToGolden(const std::string& goldenPath, const std::string& actualPath) {
    std::vector<std::string> golden, actual;
    if (!ReadLines(goldenPath, golden)) {
        std::fprintf(stderr, "FAIL: golden %s missing -- generate it with --update-golden "
                             "(see tests/golden/traces/README.md)\n", goldenPath.c_str());
        return 1;
    }
    if (!ReadLines(actualPath, actual)) {
        std::fprintf(stderr, "FAIL: cannot read actual trace %s\n", actualPath.c_str());
        return 1;
    }
    const size_t n = golden.size() < actual.size() ? golden.size() : actual.size();
    size_t diff = n;
    for (size_t i = 0; i < n; ++i) {
        if (golden[i] != actual[i]) { diff = i; break; }
    }
    if (diff == n && golden.size() == actual.size()) {
        std::printf("PASS: trace matches golden (%u lines)\n", (unsigned int)golden.size());
        return 0;
    }
    std::fprintf(stderr, "FAIL: trace diverges from golden at line %u "
                         "(golden %u lines, actual %u lines)\n",
                 (unsigned int)(diff + 1), (unsigned int)golden.size(), (unsigned int)actual.size());
    const size_t from = diff >= 5 ? diff - 5 : 0;
    for (size_t i = from; i < diff; ++i) {
        std::fprintf(stderr, "  %6u   %s\n", (unsigned int)(i + 1), golden[i].c_str());
    }
    for (size_t i = diff; i < diff + 5; ++i) {
        if (i < golden.size()) std::fprintf(stderr, "- %6u   %s\n", (unsigned int)(i + 1), golden[i].c_str());
    }
    for (size_t i = diff; i < diff + 5; ++i) {
        if (i < actual.size()) std::fprintf(stderr, "+ %6u   %s\n", (unsigned int)(i + 1), actual[i].c_str());
    }
    std::fprintf(stderr, "golden: %s\nactual: %s\n", goldenPath.c_str(), actualPath.c_str());
    return 1;
}

} // namespace

int main(int argc, char* argv[]) {
    const char* scenarioName = NULL;
    std::string goldenDir;
    std::string outDir = "traces";
    bool updateGolden = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strncmp(a, "--golden-dir=", 13) == 0)      goldenDir = a + 13;
        else if (std::strncmp(a, "--out-dir=", 10) == 0)    outDir = a + 10;
        else if (std::strcmp(a, "--update-golden") == 0)    updateGolden = true;
        else if (a[0] != '-' && !scenarioName)              scenarioName = a;
    }
    const Scenario* scenario = NULL;
    for (size_t i = 0; scenarioName && i < sizeof(kScenarios) / sizeof(kScenarios[0]); ++i) {
        if (std::strcmp(kScenarios[i].name, scenarioName) == 0) scenario = &kScenarios[i];
    }
    if (!scenario) {
        std::fprintf(stderr, "usage: %s <boot|classic|zen|arcade|dojo> --golden-dir=DIR "
                             "--out-dir=DIR [--update-golden]\n", argv[0]);
        return 2;
    }

    MakeDir(outDir);
    const std::string actualPath = outDir + "/" + scenario->name + ".trace";
    std::FILE* sink = std::fopen(actualPath.c_str(), "wb");
    if (!sink) {
        std::fprintf(stderr, "FAIL: cannot write %s\n", actualPath.c_str());
        return 1;
    }

    SetEnv("FN_FIXED_DAY", kFixedDay);

    std::string label = std::string("scenario_") + scenario->name;
    fn::TestHarness h(argc, argv, label.c_str());
    h.SetInitFrames(0);
    if (!h.ParseFlags()) return 1;

    fn::trace::SetSink(sink);
    fn::trace::BeginTick(0);
    fn::trace::Emit("scenario", "name=%s seed=1 day=%s", scenario->name, kFixedDay);
    if (!h.Init()) {
        fn::trace::SetSink(NULL);
        std::fclose(sink);
        return 1;
    }

    Driver d(&h);
    d.ObserveState();
    const bool completed = scenario->run(d);
    fn::trace::Emit("end", "ticks=%d completed=%d", d.tick, completed ? 1 : 0);
    fn::trace::Finish();
    fn::trace::SetSink(NULL);
    std::fclose(sink);

    h.Shutdown();

    std::printf("[%s] %d ticks, trace written to %s\n", scenario->name, d.tick, actualPath.c_str());
    if (!completed) {
        std::fprintf(stderr, "FAIL: scenario '%s' could not be driven to completion through real "
                             "input (see [scenario] lines above)\n", scenario->name);
        return 1;
    }

#if FN_TRACE_COMPARE
    if (goldenDir.empty()) {
        // Ad-hoc run (e.g. a determinism check diffing two runs' traces).
        std::printf("PASS: scenario completed; no --golden-dir, comparison skipped\n");
        return 0;
    }
    const std::string goldenPath = goldenDir + "/" + scenario->name + ".trace";
    if (updateGolden) {
        MakeDir(goldenDir);
        if (!CopyTextFile(actualPath, goldenPath)) {
            std::fprintf(stderr, "FAIL: cannot write golden %s\n", goldenPath.c_str());
            return 1;
        }
        std::printf("UPDATED golden %s\n", goldenPath.c_str());
        return 0;
    }
    return CompareToGolden(goldenPath, actualPath);
#else
    (void)updateGolden;
    std::printf("PASS: scenario completed; golden comparison skipped (traces are only "
                "compared on Linux x86_64 -- see tests/golden/traces/README.md)\n");
    return 0;
#endif
}
