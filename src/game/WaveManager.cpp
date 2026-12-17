#include "WaveManager.h"
#include "game/GlobalProbabilityOveride.h"
#include "GameMode.h"
#include "ScoreState.h"
#include "WaveStructs.h"
#include "Game.h"
#include "FruitSaveData.h"
#include "AchievementManager.h"
#include "hud/ScoreControl.h"
#include "audio/GameSound.h"
#include "entities/ActorManager.h"
#include "entities/Fruit.h"
#include "entities/Bomb.h"
#include "entities/FruitInfo.h"
#include "entities/SuperFruitState.h"
#include "entities/SuperFruitControl.h"
#include "hud/HUD.h"
#include "screens/PauseScreen.h"
#include "math/MathUtil.h"
#include "util/StringHash.h"
#include "xml/TiXml.h"
#include "GameOver.h"
#include "PowerUpManager.h"
#include "ScreenEffect.h"
#include "hud/TimeControl.h"
#include "render/Layout.h"
#include "hud/SpeedControl.h"
#include "engine/network/NetworkManager.h"
#include "engine/network/P2PMessageHandling.h"
#include "entities/EntityTracker.h"
#include "debug/Logger.h"

// Port-only debug logging: the binary has no equivalent. Suppressed in non-debug
// builds to avoid inflating asm-verify diffs (already no-ops under __bada__).
#ifndef DEBUG
#undef LOG_DEBUG
#undef LOG_INFO
#define LOG_DEBUG(...) ((void)0)
#define LOG_INFO(...)  ((void)0)
#endif

#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>
#include "game/GameWork.h"
#include "debug/Trace.h"   // Port specific: trace tap (tests only)

// Forward-declare; defined in CoinChanceinator.cpp.
// WaveStructs.h has the full COIN_CHANCEINATOR layout; CoinChanceinator.h
// conflicts (empty struct re-definition). Include neither -- just declare.
void ParseCoinChanceinator(COIN_CHANCEINATOR* pDst, TiXmlElement* pElem);

// Analysed: 2026-04-30T00:00

// Fixed timestep matching binary DAT_00125bd4 = 0x3c888889 = 1/60
static const float WAVE_STEP = 1.0f / 60.0f;

// Mode-to-XML mapping per wave-system-impl.md §7.
// Filenames are lowercase to match the actual files in FruitNinjaBada/Data/xml/.
static const char* const s_WaveXML[4] = {
    "xml/originalwavelist.xml",   // mode 0 = Classic
    "xml/combowavelist.xml",      // mode 1 = Combo
    "xml/arcadewavelist.xml",     // mode 2 = Arcade
    "xml/zenwavelist.xml",        // mode 3 = Zen
};

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------

int WaveManager::SplitWords(const char* str, std::vector<std::string>& out) {
    out.clear();
    if (!str || !*str) return 0;
    const char* p = str;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ',' && *p != '\t') ++p;
        const char* end = p;
        while (end > start && (*(end-1) == ' ' || *(end-1) == '\t')) --end;
        if (end > start)
            out.push_back(std::string(start, end));
    }
    return (int)out.size();
    // ASM-spec v1.6.1 binary @0x001231d8: (was ASM-verified; not confirmed by the asm-verify sweep)
}

// v1.6.1 ParsePlacement @0x001291c0: StringHash(side) vs {BOTTOM,TOP,LEFT,RIGHT,LEFT_RIGHT}.
SpawnPlacement ParsePlacement(const char* side) {
    if (!side) return PLACEMENT_BOTTOM;
    if (strcmp(side, "BOTTOM") == 0 || strcmp(side, "bottom") == 0) return PLACEMENT_BOTTOM;
    if (strcmp(side, "TOP") == 0) return PLACEMENT_TOP;
    if (strcmp(side, "LEFT") == 0) return PLACEMENT_LEFT;
    if (strcmp(side, "RIGHT") == 0) return PLACEMENT_RIGHT;
    if (strcmp(side, "LEFT_RIGHT") == 0 || strcmp(side, "RANDOM") == 0) return PLACEMENT_RANDOM_SIDE;
    return PLACEMENT_BOTTOM;
}

// ASM-spec v1.6.1 ParseSpawner @0x00129314
// Parses a <Spawn> element into SPAWNER_INFO. Returns 1 if the element's tag hashes
// to StringHash("Spawn"), else 0. Faithful standalone port of the binary's spawner
// parser. NOTE: WaveManager::Init still uses its own inline <Spawn> loop (which
// additionally resolves fruit-type hashes eagerly and accumulates m_TotalWeight);
// consolidating Init onto ParseSpawner would require wiring SPAWNER_INFO::SelectTypes,
// which is a wave-loading change out of scope for the save/load round-trip (#291).
int ParseSpawner(TiXmlElement* elem, SPAWNER_INFO* out) {
    if (!elem || !out) return 0;
    static uint32_t s_spawnHash = StringHash("Spawn");
    const char* tag = elem->Name();
    if (!tag || StringHash(tag) != s_spawnHash) return 0;

    const char* types = elem->Attribute("type");
    out->m_FruitTypeCount = WaveManager::SplitWords(types, out->m_FruitTypeNames);
    if (out->m_FruitTypeCount > 0) {
        out->m_pFruitTypeHashes = new int[out->m_FruitTypeCount];
        for (int i = 0; i < out->m_FruitTypeCount; ++i)
            out->m_pFruitTypeHashes[i] = -1;   // -1 = unresolved (SelectTypes resolves later)
    }

    elem->QueryFloatAttribute("min",      &out->m_SpawnMin);
    elem->QueryFloatAttribute("max",      &out->m_SpawnMax);
    elem->QueryFloatAttribute("mininc",   &out->m_GrowthInc);
    elem->QueryFloatAttribute("maxinc",   &out->m_GrowthInc);   // maxinc overwrites mininc (binary)
    elem->QueryFloatAttribute("delay",    &out->m_Delay);
    elem->QueryFloatAttribute("delayinc", &out->m_DelayInc);
    elem->QueryFloatAttribute("horizmin", &out->m_HorizMin);
    elem->QueryFloatAttribute("horizmax", &out->m_HorizMax);
    elem->QueryFloatAttribute("velscale", &out->m_VelXScale);
    out->m_VelYScale = out->m_VelXScale;
    elem->QueryFloatAttribute("velXscale", &out->m_VelXScale);
    elem->QueryFloatAttribute("velYscale", &out->m_VelYScale);
    elem->QueryFloatAttribute("dt",        &out->m_TimeScale);

    const char* grav = elem->Attribute("gravity");
    if (grav && *grav) {
        _Vector3<float> g = ParseVector(grav);
        out->m_Gravity_x = g.x;
        out->m_Gravity_y = g.y;
        out->m_Gravity_z = g.z;
    }

    const char* placement = elem->Attribute("placement");
    out->m_SpawnType = placement ? ParsePlacement(placement) : PLACEMENT_BOTTOM;

    const char* mirror = elem->Attribute("mirror");
    out->m_bMirror = (uint8_t)((mirror && strcmp("true", mirror) == 0) ? 1 : 0);

    return 1;
}

// ----------------------------------------------------------------------------
// Construction / singleton
// ----------------------------------------------------------------------------

WaveManager::WaveManager()
    : m_SpawnLevel(1.0f)
    , m_CritChanceMult(1.0f)
    , m_SyncLocalReady(1)   // TODO: v1.6.1 WaveManager::WaveManager @ 0x00123ef8 -- binary ctor omits this (BSS-zero); Reset() sets it to 1 unconditionally
    , m_SyncRemotePending(0)
    , m_SyncReceived(0)
    , m_SyncWaveIdx(-1)
    , m_SyncScore(0.0f), m_NetTimerA(0.0f)
    , m_NetTimerB(0.0f)
    , m_BombChance(1.0f)
    , m_FruitChance(1.0f)
    , m_SpeedAccum(1.0f)
    , m_SpeedScale(1.0f), m_ComboSpeedDivisor(1.0f)
    // m_NextWaveDelay_P0 is a member of the anonymous wave-slot union on __bada__,
    // so it cannot sit in the mem-init list -- it is zeroed in the body below.
    , m_NextWaveDelay_P1(0.0f)
    , m_WaveActive(0), m_BlitzSpawnCount(0), m_BlitzState(0), _pad247(0)
    , m_NextBlitzTime(0.0f)
    , m_MaxWaveIdP0(0)
    , m_RecentFruitCount{0, 0}
    , m_SyncScoreSnapshot(0)
    , m_StepAccumulator(0.0f)
    , m_SavedWaveDelay(0)
    , m_pWaveQue(nullptr), m_pWaveQueItem(nullptr)
{
    m_ComboTimer = 0.0f;
    m_ComboSpeed = 0.0f; m_TargetComboSpeed = 0.0f;
    m_BlitzLevel = 0;
    m_ColdTimer  = 0.0f;
    // Wave-slot group (+0x234..+0x243). The binary ctor @0x00123ef8 writes nothing
    // here -- WaveManager is a static singleton, so the whole group is BSS-zero.
    // The port zeroes it explicitly. On __bada__ these names overlap
    // (m_pCurrentWave[1] IS m_WaveCount[0], m_WaveCount[1] IS m_NextWaveDelay_P0),
    // so the writes must all be zero and the delay store must come last.
    m_pCurrentWave[0] = m_pCurrentWave[1] = nullptr;
    m_WaveCount[0] = m_WaveCount[1] = 0;
    m_NextWaveDelay_P0 = 0.0f;
    // m_DtIncPerMode, m_SpeedClampStart, m_SpeedClampMax:
    // v1.6.1 WaveManager ctor @ 0x00123ef8 leaves these BSS-zero; Init() fills
    // them from <defaults> globalDtInc/globalDtStart/globalDtMax. All 4 shipped
    // modes have globalDtInc=0 (no ramp), so inc=0 is binary-faithful.
    // globalDtStart/globalDtMax default to 1.0 when absent; with inc=0 the
    // clamp range is unreachable anyway, so 1.0 is the correct sentinel.
    m_DtIncPerMode[0] = m_DtIncPerMode[1] = 0.0f;
    m_DtIncPerMode[2] = m_DtIncPerMode[3] = 0.0f;
    m_SpeedClampStart[0] = m_SpeedClampStart[1] = 1.0f;
    m_SpeedClampStart[2] = m_SpeedClampStart[3] = 1.0f;
    m_SpeedClampMax[0] = m_SpeedClampMax[1] = 1.0f;
    m_SpeedClampMax[2] = m_SpeedClampMax[3] = 1.0f;
    for (int j = 0; j < 32; ++j)
        m_FruitQueue[j] = -1;
    m_MaxWaveIdP0 = 0;
    m_RecentFruitCount[0] = 0;
    m_SpeedControl[0] = m_SpeedControl[1] = nullptr;
}

WaveManager::~WaveManager() {
    Destroy();
}

WaveManager* WaveManager::GetInstance() {
    static WaveManager s_Instance;
    return &s_Instance;
}

// ----------------------------------------------------------------------------
// Init — parse XML files
// ----------------------------------------------------------------------------

void WaveManager::Init() {
    LOG_DEBUG("WaveManager", "Init");

    for (int mode = 0; mode < 4; ++mode) {
        // Free any previously-loaded wave infos for this mode.
        // Range-for replaced with iterator form for GCC 4.4 cross-build.
        for (std::vector<WAVE_INFO*>::iterator it = m_WaveInfo[mode].begin();
             it != m_WaveInfo[mode].end(); ++it)
            delete *it;
        m_WaveInfo[mode].clear();

        TiXmlDocument doc;
        if (!doc.LoadFile(s_WaveXML[mode])) {
            continue;
        }

        TiXmlElement root = doc.RootElement();
        if (!root) continue;

        // ASM-spec v1.6.1 WaveManager::Init @0x00129934
        // -- pre-loop Reset + single-pass dispatch + per-defaults re-Reset +
        //    coin_chances/WaveInfo/defaults/OverideProbability strings all match.
        // Binary resets DEFAULT_WAVE_INFO before the loop so an XML missing
        // <defaults> still produces ctor-default values (rather than inheriting
        // from a prior Init() call's state).
        m_DefaultWaveInfo[mode] = DEFAULT_WAVE_INFO();
        int waveIndex = 0;
        for (TiXmlElement el = root.FirstChildElement();
             el; el = el.NextSiblingElement())
        {
            const char* elName = el.Name();
            if (!elName) continue;

            if (strcmp(elName, "defaults") == 0) {
                // Re-Reset on each occurrence so second block overrides first.
                // Binary calls DEFAULT_WAVE_INFO::Reset (placement-new via ctor).
                m_DefaultWaveInfo[mode] = DEFAULT_WAVE_INFO();
                DEFAULT_WAVE_INFO& def = m_DefaultWaveInfo[mode];
                el.QueryIntAttribute("waveChance",       &def.m_WaveChance);
                // DIFFERS: binary reads "waveChanceRegrowth"; shipping XML uses "waveChanceGrowth".
                // Neither key matches the other; binary default 0.25 covers both. Parse both for safety.
                el.QueryFloatAttribute("waveChanceRegrowth", &def.m_WaveChanceRegrowth);
                el.QueryFloatAttribute("waveChanceGrowth",   &def.m_WaveChanceRegrowth);
                el.QueryFloatAttribute("dt",             &def.m_SpawnTimeScale);
                el.QueryFloatAttribute("criticalChance", &def.m_CritChanceVal);
                // globalDtInc -> per-mode WaveManager speed accumulator (binary key is "globalDtInc", not "dtInc").
                el.QueryFloatAttribute("globalDtInc",   &m_DtIncPerMode[mode]);
                // globalDtStart/globalDtMax -> per-mode speed clamp bounds.
                el.QueryFloatAttribute("globalDtStart", &m_SpeedClampStart[mode]);
                el.QueryFloatAttribute("globalDtMax",   &m_SpeedClampMax[mode]);
                // Additional <defaults> attrs written to DEFAULT_WAVE_INFO per binary audit.
                el.QueryFloatAttribute("dtInc",          &def.m_DtInc);
                el.QueryFloatAttribute("dtSpInc",        &def.m_DtSpInc);
                el.QueryFloatAttribute("beforeDelay",    &def.m_BeforeDelay);
                el.QueryFloatAttribute("beforeDelayInc", &def.m_BeforeDelayInc);
                el.QueryFloatAttribute("nextDelay",      &def.m_NextDelay);
                el.QueryFloatAttribute("nextDelayInc",   &def.m_NextDelayInc);
                el.QueryFloatAttribute("nextDelaySpInc", &def.m_NextDelaySpInc);
                if (const char* wfe = el.Attribute("waitForEntities"))
                    def.m_bWaitForEntities = (strcmp(wfe, "false") != 0) ? 1 : 0;
                if (const char* wfp = el.Attribute("waitForProcessing"))
                    def.m_bWaitForProcessing = (strcmp(wfp, "false") != 0) ? 1 : 0;
                el.QueryFloatAttribute("speedLoss",      &def.m_SpeedLoss);
                el.QueryIntAttribute("overideProbabiltyPool", &def.m_OverideProbabilityPool);
            } else if (strcmp(elName, "coin_chances") == 0) {
                ParseCoinChanceinator(&m_CoinChanceinator[mode], &el);
            } else if (strcmp(elName, "OverideProbability") == 0) {
                PROBABILITY_OVERIDE po;
                const char* types = el.Attribute("types");
                if (types) po.m_TypeCount = SplitWords(types, po.m_Types);
                el.QueryIntAttribute("percentageChance", &po.m_PercentChance);
                el.QueryIntAttribute("perWave", &po.m_PerWave);
                el.QueryIntAttribute("waveCount", &po.m_PerWaveCount);
                el.QueryFloatAttribute("disableWhenPowered", &po.m_DisableWhenPowered);
                m_ProbabilityOverride[mode].push_back(po);
            } else if (strcmp(elName, "WaveInfo") == 0) {
                WAVE_INFO* wi = new WAVE_INFO();
                wi->m_WaveIndex = waveIndex++;
                // ASM-spec v1.6.1 WaveInfo::WaveInfo(DefaultWaveInfo*) @0x0012a9f0: (was ASM-verified; not confirmed by the asm-verify sweep)
                // (re-analyst): the binary constructs each WaveInfo FROM the per-mode DefaultWaveInfo,
                // copying ALL <defaults> fields; the XML parse below then overrides per-wave. The port
                // previously copied only wfe/wfp/pool, so waves without a <NextWaveDelay> child kept the
                // C++ ctor's m_NextWaveDelay=2.0 instead of inheriting the mode default (arcade
                // beforeDelay=0) -- a ~2s pre-spawn delay on every such wave. Copy the full set here.
                DEFAULT_WAVE_INFO& dwi = m_DefaultWaveInfo[mode];
                wi->m_WaveDt             = dwi.m_SpawnTimeScale;   // +0x0c "dt"        -> +0x10
                wi->m_WaveDtInc          = dwi.m_DtInc;            //       "dtInc"     -> +0x14
                wi->m_WaveDtSpInc        = dwi.m_DtSpInc;          //       "dtSpInc"   -> +0x18
                wi->m_NextWaveSpeedLoss  = dwi.m_SpeedLoss;        //       "speedLoss" -> +0x1c
                wi->m_NextWaveDelay      = dwi.m_BeforeDelay;      //       "beforeDelay"    -> +0x20
                wi->m_NextWaveDelayInc   = dwi.m_BeforeDelayInc;   //       "beforeDelayInc" -> +0x24
                wi->m_NextWaveWait       = dwi.m_NextDelay;        //       "nextDelay"      -> +0x28
                wi->m_reserved2c         = dwi.m_NextDelayInc;     //       "nextDelayInc"   -> +0x2c
                wi->m_NextWaveWaitSpInc  = dwi.m_NextDelaySpInc;   //       "nextDelaySpInc" -> +0x30
                wi->m_Chance             = dwi.m_WaveChance;       //       "waveChance"     -> +0x3c
                wi->m_ChanceRegrowth     = dwi.m_WaveChanceRegrowth; //     "waveChanceGrowth" -> +0x44
                wi->m_CurrentRegrowth    = dwi.m_WaveChanceRegrowth; // ctor sets BOTH regrowth fields -> +0x48
                wi->m_CriticalChance     = dwi.m_CritChanceVal;   // +0x08 "criticalChance" -> +0x64
                wi->m_bWaitForEntities   = dwi.m_bWaitForEntities;   // +0x2c -> +0x38
                wi->m_bWaitForProcessing = dwi.m_bWaitForProcessing; // +0x2d -> +0x39
                wi->m_OverideProbabilityPool = dwi.m_OverideProbabilityPool; // +0x34 -> +0x70

                // waveNo attr -> binary stores to local then +0x0 (m_ScoreThreshold) via conditional.
                // m_OverideProbabilityPool also written to +0x70 (second read wins in binary).
                // ASM-spec v1.6.1 WaveManager::Init @0x00129934: waveNo is stored into
                // m_ScoreThreshold UNCONDITIONALLY only for mode==2 (Arcade); other modes
                // only store when waveNo>=0 -- a negative/"forever" waveNo on a non-Arcade
                // mode leaves m_ScoreThreshold at the ctor default (0).
                const char* waveNoStr = el.Attribute("waveNo");
                if (waveNoStr) {
                    int waveNo = (strcmp(waveNoStr, "forever") == 0) ? -2 : atoi(waveNoStr);
                    if (mode == 2 || waveNo >= 0) {
                        wi->m_ScoreThreshold = waveNo;
                    }
                }

                // overideProbabiltyPool at +0x70 — typo matches binary literal. Writes same slot as waveNo in binary.
                el.QueryIntAttribute("overideProbabiltyPool", &wi->m_OverideProbabilityPool);

                // until attr -> m_EndScore (+0x04). Ctor default is -1 (unresolved); the
                // per-mode post-pass below (after the whole mode's wave file is parsed;
                // see the marker there) fills in the bounded m_EndScore for waves that
                // stay at -1. Explicit until accepted only when non-empty, >=0, and >= waveNo.
                const char* untilStr = el.Attribute("until");
                if (untilStr && *untilStr) {
                    if (strcmp(untilStr, "forever") == 0) {
                        wi->m_EndScore = -2;
                    } else {
                        int untilVal = atoi(untilStr);
                        if (untilVal >= 0 && untilVal >= wi->m_ScoreThreshold)
                            wi->m_EndScore = untilVal;
                    }
                }
                // else: leave m_EndScore at ctor default -1 -- post-pass below derives it.

                // "chance" -> m_Chance (+0x3c). "chanceRegrowth" -> m_ChanceRegrowth (+0x44).
                el.QueryIntAttribute("chance",           &wi->m_Chance);
                el.QueryFloatAttribute("chanceRegrowth", &wi->m_ChanceRegrowth);
                wi->m_CurrentChance   = wi->m_Chance;
                wi->m_CurrentRegrowth = wi->m_ChanceRegrowth;

                // criticalChance -> m_CriticalChance (+0x64).
                el.QueryFloatAttribute("criticalChance", &wi->m_CriticalChance);

                // "games" / "gamesMin" -> m_GamesMin (+0x4c); "gamesMax" -> m_GamesMax (+0x50).
                // Binary reads "games" first (overwrites +0x4c), then "gamesMin" overwrites same slot.
                el.QueryIntAttribute("games",    &wi->m_GamesMin);
                el.QueryIntAttribute("gamesMin", &wi->m_GamesMin);
                el.QueryIntAttribute("gamesMax", &wi->m_GamesMax);
                // Binary post-process: if GamesMin < 0: GamesMin = GamesMax; if GamesMax < 0: GamesMax = GamesMin.
                if (wi->m_GamesMin < 0) wi->m_GamesMin = wi->m_GamesMax;
                if (wi->m_GamesMax < 0) wi->m_GamesMax = wi->m_GamesMin;

                // <ChooseFrom> child -> m_SpecialFruits (+0x54); m_reserved60 always cleared to 0.
                {
                    TiXmlElement cfEl = el.FirstChildElement("ChooseFrom");
                    if (cfEl) {
                        wi->m_SpecialFruits.clear();
                        wi->m_reserved60 = 0;
                        const char* types = cfEl.Attribute("types");
                        if (types) SplitWords(types, wi->m_SpecialFruits);
                    }
                }

                // <Wave_dt> child.
                {
                    TiXmlElement dtEl = el.FirstChildElement("Wave_dt");
                    if (dtEl) {
                        dtEl.QueryFloatAttribute("dt",    &wi->m_WaveDt);
                        dtEl.QueryFloatAttribute("inc",   &wi->m_WaveDtInc);
                        dtEl.QueryFloatAttribute("spinc", &wi->m_WaveDtSpInc);
                    }
                }

                // <NextWaveDelay> child.
                {
                    TiXmlElement ndEl = el.FirstChildElement("NextWaveDelay");
                    if (ndEl) {
                        ndEl.QueryFloatAttribute("wait",      &wi->m_NextWaveWait);
                        ndEl.QueryFloatAttribute("waitSpinc", &wi->m_NextWaveWaitSpInc);
                        ndEl.QueryFloatAttribute("speedLoss", &wi->m_NextWaveSpeedLoss);
                        // Binary: if (wait > 0) { delay = 0; inc = 0; } then read delay/inc.
                        if (wi->m_NextWaveWait > 0.0f) {
                            wi->m_NextWaveDelay    = 0.0f;
                            wi->m_NextWaveDelayInc = 0.0f;
                        }
                        ndEl.QueryFloatAttribute("delay", &wi->m_NextWaveDelay);
                        ndEl.QueryFloatAttribute("inc",   &wi->m_NextWaveDelayInc);
                        // waitForEntities: 1 if attr absent OR != "false"; 0 if "false".
                        if (const char* wfe = ndEl.Attribute("waitForEntities"))
                            wi->m_bWaitForEntities = (strcmp(wfe, "false") != 0) ? 1 : 0;
                        // waitForProcessing: stored as (CompareWords == 0 => 1; else 0).
                        if (const char* wfp = ndEl.Attribute("waitForProcessing"))
                            wi->m_bWaitForProcessing = (strcmp(wfp, "false") != 0) ? 1 : 0;
                    }
                }

                // <Spawn> children — collect spawners.
                int spawnerCount = 0;
                for (TiXmlElement sp = el.FirstChildElement("Spawn");
                     sp; sp = sp.NextSiblingElement("Spawn"))
                    ++spawnerCount;

                if (spawnerCount > 0) {
                    wi->m_pSpawners = new SPAWNER_INFO[spawnerCount];
                    wi->m_SpawnerCount = spawnerCount;
                    int si = 0;
                    for (TiXmlElement sp = el.FirstChildElement("Spawn");
                         sp; sp = sp.NextSiblingElement("Spawn"), ++si)
                    {
                        SPAWNER_INFO& s = wi->m_pSpawners[si];

                        const char* types = sp.Attribute("type");
                        if (types) {
                            SplitWords(types, s.m_FruitTypeNames);
                            s.m_FruitTypeCount = (int)s.m_FruitTypeNames.size();
                            // v1.6.1 ParseSpawner @0x00129314: Init leaves every type hash
                            // UNRESOLVED (-1). SPAWNER_INFO::SelectTypes @0x0012dcc8 (called by
                            // Reset per wave) resolves them: "bomb"->-2, "1fruit"->RandomFruit(false)
                            // ONCE per wave (one fixed type for the whole wave), else FruitType.
                            // Resolving eagerly here made a "1fruit" spawner (FruitType("1fruit")==-1)
                            // fall into the per-spawn random path -> a different fruit every spawn.
                            if (s.m_FruitTypeCount > 0) {
                                s.m_pFruitTypeHashes = new int[s.m_FruitTypeCount];
                                for (int ti = 0; ti < s.m_FruitTypeCount; ++ti)
                                    s.m_pFruitTypeHashes[ti] = -1;
                            }
                        }

                        sp.QueryFloatAttribute("min", &s.m_SpawnMin);
                        sp.QueryFloatAttribute("max", &s.m_SpawnMax);
                        // mininc and maxinc both write to +0x44 (single slot); maxinc wins.
                        sp.QueryFloatAttribute("mininc", &s.m_GrowthInc);
                        sp.QueryFloatAttribute("maxinc", &s.m_GrowthInc);
                        // "delay" -> m_Delay (+0x48, chuck delay base).
                        sp.QueryFloatAttribute("delay",    &s.m_Delay);
                        sp.QueryFloatAttribute("delayinc", &s.m_DelayInc);
                        // "gravity" attr -> Vec3 at +0x18..+0x20 (binary ParseVector).
                        {
                            const char* grav = sp.Attribute("gravity");
                            if (grav) {
                                float gx = 0.0f, gy = 0.0f, gz = 0.0f;
                                sscanf(grav, "%f,%f,%f", &gx, &gy, &gz);
                                s.m_Gravity_x = gx;
                                s.m_Gravity_y = gy;
                                s.m_Gravity_z = gz;
                            }
                        }
                        // velscale -> copies to both +0x24 and +0x28; then velXscale/velYscale override.
                        sp.QueryFloatAttribute("velscale",  &s.m_VelXScale);
                        s.m_VelYScale = s.m_VelXScale;
                        sp.QueryFloatAttribute("velXscale", &s.m_VelXScale);
                        sp.QueryFloatAttribute("velYscale", &s.m_VelYScale);
                        // horizmin -> +0x2c; horizmax -> +0x30.
                        sp.QueryFloatAttribute("horizmin", &s.m_HorizMin);
                        sp.QueryFloatAttribute("horizmax", &s.m_HorizMax);
                        // mirror at +0x60: cleared to 0 when attr absent (movs r3,#0 path in binary).
                        s.m_bMirror = 0;
                        if (const char* mir = sp.Attribute("mirror"))
                            s.m_bMirror = (strcmp(mir, "false") != 0) ? 1 : 0;

                        const char* placement = sp.Attribute("placement");
                        if (placement) s.m_SpawnType = ParsePlacement(placement);

                        // Total weight contribution.
                        wi->m_TotalWeight += (int)((s.m_SpawnMin + s.m_SpawnMax) * 0.5f);
                    }
                }

                m_WaveInfo[mode].push_back(wi);
            }
        } // end single-pass document-order walk

        // ASM-spec v1.6.1 WaveManager::Init @0x00129934 (tail, per-mode): waves without "until" get m_EndScore = (smallest waveNo strictly greater than this wave's) - 1, or -2 (forever) if none is greater. Explicit until accepted only when non-empty, >=0, and >= waveNo.
        {
            std::vector<WAVE_INFO*>& waves = m_WaveInfo[mode];
            for (std::vector<WAVE_INFO*>::size_type wIdx = 0; wIdx < waves.size(); ++wIdx) {
                WAVE_INFO* wi = waves[wIdx];
                if (wi->m_EndScore != -1) continue;
                wi->m_EndScore = -2;
                int best = 1000000;
                for (std::vector<WAVE_INFO*>::size_type oIdx = 0; oIdx < waves.size(); ++oIdx) {
                    WAVE_INFO* o = waves[oIdx];
                    if (wi->m_ScoreThreshold < o->m_ScoreThreshold && o->m_ScoreThreshold <= best)
                        best = o->m_ScoreThreshold - 1;
                }
                if (best < 1000000) wi->m_EndScore = best;
            }
        }

        LOG_DEBUG("WaveManager", "Init: mode %d -> %d waves from %s",
                  mode, (int)m_WaveInfo[mode].size(), s_WaveXML[mode]);
    }

    // v1.6.1 WaveManager::Init @0x00129934: call ParseGlobalProbabilityOverides at tail.
    // ASM-spec v1.6.1 ParseGlobalProbabilityOverides @0x00129718
    ParseGlobalProbabilityOverides("xml/globalprobabilities.xml");
}

// ----------------------------------------------------------------------------
// Destroy
// ----------------------------------------------------------------------------

// ASM-spec v1.6.1 WaveManager::Destroy @0x00123b54:
// 1. For each of 4 modes: dtor+delete+null each slot in m_WaveInfo[mode], then clear().
// 2. m_pCurrentWave[0] = 0.
// 3. Indexed teardown of m_GlobalProbabilityOverride: dtor+delete+null each element, clear().
// 4. Free m_pWaveQue (+0x28) then m_pWaveQueItem (+0x24).
void WaveManager::Destroy() {
    for (int mode = 0; mode < 4; ++mode) {
        std::vector<WAVE_INFO*>& v = m_WaveInfo[mode];
        for (std::vector<WAVE_INFO*>::iterator it = v.begin(); it != v.end(); ++it) {
            WAVE_INFO* w = *it;
            if (w) {
                w->~WAVE_INFO();
                operator delete(w);
                *it = 0;
            }
        }
        v.clear();
    }

    m_pCurrentWave[0] = 0;

    // GlobalProbabilityOveride teardown — indexed loop matching binary.
    // v1.6.1 WaveManager::Destroy @0x00123b54
    std::vector<GlobalProbabilityOveride*>& gpo = m_GlobalProbabilityOverride;
    for (std::vector<GlobalProbabilityOveride*>::size_type i = 0; i < gpo.size(); ++i) {
        if (gpo[i]) {
            gpo[i]->~GlobalProbabilityOveride();
            operator delete(gpo[i]);
            gpo[i] = 0;
        }
    }
    gpo.clear();

    // Free WaveQue (+0x28) before WaveQueItem (+0x24) — binary order.
    if (m_pWaveQue) {
        m_pWaveQue->~WaveQue();
        operator delete(m_pWaveQue);
        m_pWaveQue = 0;
    }
    if (m_pWaveQueItem) {
        m_pWaveQueItem->~WaveQueItem();
        operator delete(m_pWaveQueItem);
        m_pWaveQueItem = 0;
    }
}

// ----------------------------------------------------------------------------
// ParseGlobalProbabilityOverides / CheckForGlobalProbabilityOveride
// ----------------------------------------------------------------------------

// v1.6.1 WaveManager::ParseGlobalProbabilityOverides @0x00129718
// Loads globalprobabilities.xml, selects the file sub-element based on the
// "super_fruit_probability_system" save value, then populates
// m_GlobalProbabilityOverride with base/PointBased/Timed entries.
void WaveManager::ParseGlobalProbabilityOverides(const char* path)
{
    TiXmlDocument doc;
    if (!doc.LoadFile(path)) return;

    // v1.6.1 ParseGlobalProbabilityOverides @0x00129718: `ldr r0,[r3,#0x50]`
    // @0x0012975c feeds FruitSaveData::GetTotal @0x00129760 with no cmp between. The
    // only gate in the function is `TiXmlDocument::LoadFile() != 0` @0x00129744.
    int sys = game_work.m_SaveData->GetTotal("super_fruit_probability_system");

    char buf[64];
    // OS_SPrintf equivalent: build "probabilityFileN"
    snprintf(buf, sizeof(buf), "probabilityFile%i", sys);

    TiXmlElement file = doc.FirstChildElement(buf);
    if (!file) return;

    // 1) <globalProbability> -> base class
    for (TiXmlElement el = file.FirstChildElement("globalProbability");
         el; el = el.NextSiblingElement("globalProbability"))
    {
        GlobalProbabilityOveride* g = new GlobalProbabilityOveride();
        g->Parse(&el);
        m_GlobalProbabilityOverride.push_back(g);
    }

    // 2) <globalProbabilityPointBased> -> PointBased (memset 0 before ctor matches binary)
    for (TiXmlElement el = file.FirstChildElement("globalProbabilityPointBased");
         el; el = el.NextSiblingElement("globalProbabilityPointBased"))
    {
        GlobalProbabilityOveridePointBased* g = new GlobalProbabilityOveridePointBased();
        g->Parse(&el);
        m_GlobalProbabilityOverride.push_back(g);
    }

    // 3) <globalProbabilityTimed> -> Timed
    for (TiXmlElement el = file.FirstChildElement("globalProbabilityTimed");
         el; el = el.NextSiblingElement("globalProbabilityTimed"))
    {
        GlobalProbabilityOverideTimed* g = new GlobalProbabilityOverideTimed();
        g->Parse(&el);
        m_GlobalProbabilityOverride.push_back(g);
    }

    LOG_DEBUG("WaveManager", "ParseGlobalProbabilityOverides: loaded %d entries from %s (sys=%d)",
              (int)m_GlobalProbabilityOverride.size(), path, sys);
}

// ASM-spec v1.6.1 WaveManager::GetNextWave @0x0012573c (candidate filter 0x001258f4-2c; comparator
// 0x00108150 is an unresolved ARM veneer). Defunct: no shipped v1.6.1 wave XML sets exclusiveTag ->
// m_ExclusiveTag always null -> Compare(null,null,x) is a structural no-op. Wire field+call for parity;
// stub Compare to always-pass (return 0). Re-RE the veneer only if a data file adds exclusiveTag.
static int CompareExclusiveTag(ExclusiveTag* currentTag, ExclusiveTag* candidateTag) {
    // Defunct: exclusive-tag candidate filter -- no-op stub; v1.6.1 WaveManager::GetNextWave @0x0012573c
    return (currentTag == nullptr && candidateTag == nullptr) ? 0 : 0;
}

// v1.6.1 WaveManager::CheckForGlobalProbabilityOveride @0x00123228
// Iterates m_GlobalProbabilityOverride; calls CheckForOverride on each.
// Returns the first GPO that fires (writes outType) or null if none fires.
GlobalProbabilityOveride* WaveManager::CheckForGlobalProbabilityOveride(int& outType)
{
    for (size_t i = 0; i < m_GlobalProbabilityOverride.size(); ++i) {
        GlobalProbabilityOveride* g = m_GlobalProbabilityOverride[i];
        if (g && g->CheckForOverride(outType)) return g;
    }
    return 0;
}

// ----------------------------------------------------------------------------
// Reset — per wave-system-impl.md §1
// ----------------------------------------------------------------------------

void WaveManager::Reset(bool fullReset) {
    // v1.6.1 WaveManager::Reset @ 0x0012ba78
    // NOTE: the binary loads game_work straight from the GOT (ldr r3,[r5,r3] @0x0012bac0)
    // and never calls Game::GetInstance -- there is no null guard here.

    // ASM-spec v1.6.1 WaveManager::Reset @ 0x0012ba78: when not online-multiplayer,
    // unconditionally reseeds this WaveManager's own RNG from a fresh
    // Math::g_random.Rand32(0) draw, before the arcade-texture-load block below.
    if (!IsOnlineMultiplayer()) {
        m_Random.Seed(Math::g_Random.Rand32(0));
    }

    // ASM-spec v1.6.1 binary @0x00125bfe: (was ASM-verified; not confirmed by the asm-verify sweep)
    // (prior marker note: (range 0x00125bfe..0x00125c0a) (re-analyst).)
    // Reset prologue: load arcade powerup textures unconditionally on every
    // Reset when gameMode == ARCADE, independent of fullReset. This is the
    // ONLY path that loads ScreenEffect / EffectImage textures during normal
    // play; without it ScreenEffect::Activate copies empty SmartPtrs into
    // HUDControl3d, HUDControl3d::Draw's `if (m_Texture)` gate fails, and
    // arcade_go / arcade_60seconds / ice_cover / clock_freeze / hud_x2_sign
    // popups never render. Binary's resume-from-save path repeats the same
    // gated call (0x00124d12..0x00124d1e); the port already mirrors that one
    // in WaveManager::Load.
    if (game_work.gameMode == GAME_MODE_ARCADE) {
        PowerUpManager::GetInstance()->LoadTextures();
    }

    // Reset combo state — binary @ 0x00125cdc (g_ComboCount = 0) and
    // adjacent last-slasher write. Binary writes 1 to last-slasher at reset;
    // port uses -1 (cold-boot sentinel) to keep consistent with TimeControl
    // game-over path and avoid a spurious same-player guard on first slice.
    g_ComboCount     = 0;
    g_ComboFruitType = -1;

    LOG_DEBUG("WaveManager", "Reset(full=%d) gameMode=%d waveInfos[%d].size=%zu",
              fullReset ? 1 : 0, (int)game_work.gameMode, (int)game_work.gameMode,
              m_WaveInfo[game_work.gameMode].size());

    // 1. Drop wave queue.
    delete m_pWaveQue;     m_pWaveQue = nullptr;
    delete m_pWaveQueItem; m_pWaveQueItem = nullptr;

    // 2. Per-frame state flags.
    m_SyncRemotePending = 0;
    m_SyncLocalReady = 1;
    m_SyncReceived = 0;
    m_SyncWaveIdx = -1;
    m_SyncScoreSnapshot = 0;
    m_RecentFruitCount[1] = 0;
    m_StepAccumulator = 0.0f;
    m_SyncScore = 0.0f; m_NetTimerA = 0.0f;
    m_NetTimerB = 0.0f;
    m_NextWaveDelay_P0 = 0.0f;
    m_NextWaveDelay_P1 = 0.0f;
    m_ComboTimer = 0.0f;
    m_ComboSpeed = 0.0f; m_TargetComboSpeed = 0.0f;

    // 3. Game-side flags / score.
    game_work.m_bUnsullied = 0;
    m_BlitzSpawnCount = 0;
    m_BlitzState = 0;
    m_NextBlitzTime = m_Random.RandF(10.0f) + 10.0f;
    SetScore(0, -1);       // v1.6.1 SetScore @0x0011a0ec; playerIdx -1 = all (defunct MP sig)
    SetMissCount(0, -1);   // v1.6.1 SetMissCount @0x0011a12c
    ET_ClearKnownEntities(-1);

    // 4. Per-player wave state.
    m_WaveActive = 1;          // wave-active flag (player 0)
    // v1.6.1 WaveManager::Reset @0x0012ba78: `mvn r2,#0 ; str r2,[r4,#0x238]` --
    // the counter is written for P0 ONLY. There is no m_WaveCount[1] store: +0x23c
    // is m_NextWaveDelay_P0, which Reset leaves for GetNextWave to fill. The port
    // used to write m_WaveCount[1] = -1 as well, which on the cross-build stamps
    // 0xffffffff into that float slot.
    m_WaveCount[0] = -1;      // pre-incremented by GetNextWave
    // Camera reset not ported (FruitCamera stubs).

    // NOTE: this HUD test is GENUINE. v1.6.1 WaveManager::Reset @0x0012ba78 does
    // `ldr r0,[r3,#0x40] ; cmp r0,#0x0 ; beq 0x0012bd20` at 0x0012bd10-0x0012bd18
    // before HUD::ResetControls (0x0010761c).
    if (game_work.mHud) {
        game_work.mHud->ResetControls();
    }

    // 5. Clear unspawned fruits + bombs, disable active ones.
    Fruit::ClearUnspawned(false);
    Bomb::ClearUnspawned();
    Mortar::ActorManager* am = Mortar::ActorManager::GetInstance();
    if (am) {
        for (int i = 0; ; i++) {
            Mortar::Entity* e = am->GetEntity(0, i);
            if (!e) break;
            static_cast<Fruit*>(e)->Disable();
        }
        for (int i = 0; ; i++) {
            Mortar::Entity* e = am->GetEntity(1, i);
            if (!e) break;
            static_cast<Bomb*>(e)->Disable();
        }
    }

    // 6. Reset per-wave chance counters + PROBABILITY_OVERIDE state.
    ResetWaveChances();
    m_BlitzLevel = 0;
    m_ColdTimer  = 0.0f;
    for (std::vector<PROBABILITY_OVERIDE>::iterator pit = m_ProbabilityOverride[game_work.gameMode].begin();
         pit != m_ProbabilityOverride[game_work.gameMode].end(); ++pit)
        pit->SelectType();

    // Binary resets m_RecentFruitCount and clears the fruit queue here.
    // v1.6.1 WaveManager::Reset @0x0012ba78: seeds m_RecentFruitCount[0] = 1 (fruit-queue seed).
    for (int j = 0; j < 32; ++j)
        m_FruitQueue[j] = -1;
    m_MaxWaveIdP0 = 0;
    m_RecentFruitCount[0] = 1;

    // 7. Kick first wave if waves loaded.
    if (!m_WaveInfo[game_work.gameMode].empty()) {
        LOG_DEBUG("WaveManager", "Reset: calling GetNextWave(0)");
        GetNextWave(0);
        LOG_DEBUG("WaveManager", "Reset: m_pCurrentWave[0]=%p",
                  (void*)m_pCurrentWave[0]);
        // IsSameScreenMultiplayer() returns false (single-player) — skip MP delay bump.
    } else {
        LOG_WARN("WaveManager", "Reset: NO WAVES for mode %d! GetNextWave skipped.",
                 (int)game_work.gameMode);
    }

    // 8. Final per-mode speed-multiplier defaults.
    // v1.6.1 WaveManager::Reset @0x0012beb8: clear the opponent-ready gate (+0x1A1).
    game_work.m_bP2POpponentReady = 0;
    m_SpeedScale = 1.0f;
    // ASM-spec v1.6.1: globalDt base is m_SpeedAccum (+0x78), not field_0x74
    m_SpeedAccum = m_SpeedClampStart[game_work.gameMode];

    // v1.6.1 WaveManager::Reset @0x0012ba78: iterate m_GlobalProbabilityOverride,
    // call slot4 NewGameStarted on each, then if (fullReset) NewGame().
    // ASM-spec v1.6.1 NewGameStarted loop @0x00125be4 area (before fullReset tail).
    for (size_t i = 0; i < m_GlobalProbabilityOverride.size(); ++i) {
        GlobalProbabilityOveride* g = m_GlobalProbabilityOverride[i];
        if (g) g->NewGameStarted();
    }

    if (fullReset)
        NewGame();
}

// ----------------------------------------------------------------------------
// Resume / SaveWaveInfo
// ----------------------------------------------------------------------------

// v1.6.1 SkipToPause @ 0x001cb424 — free function defined in PauseScreen.cpp.
// (Stale marker was 0x00169c48, a v1.5.1 address.)
// Implemented in screens/PauseScreen.cpp alongside PauseGame/UnpauseGame.

// ASM-spec corrected 2026-05-18: SkipToGameOver is also a free function at
// binary @ 0x0016ada0 (not 0x00125450). Binary body conditionally zeroes
// pCamera +0x10c and TimeControl +0x7c when IsTimedGame, then writes
// gs->bombHitTimer/m_TransitionTimer, conditionally fires GameOver,
// clears MainScreen flag_0xf8, then HUD::Skip(hud). Port stub kept until
// MainScreen::Hide + the camera/timecontrol field offsets are wired.
void SkipToGameOver(int /*goState*/, float /*goTimer*/,
                    float /*nextComboBonus*/, float /*bombHitTimer*/,
                    int /*field5*/) {
    // TODO: implement once MainScreen::Hide is exposed; full spec above.
}

// v1.6.1 WaveManager::Resume @ 0x0012bf58
void WaveManager::Resume() {
    // Resume is only called on restore-from-save, never on cold boot.
    // Cold boot uses WaveManager::NewGame() -> Reset(true) -> GetNextWave(0).

    // v1.6.1 WaveManager::Resume @0x0012bf58: the entry block is
    // `ldr r6,[r5,r3] ; ldr r3,[r6,#0x50] ; ldr r0,[r3,#0x64] ; bl SetScore` at
    // 0x0012bf74-0x0012bf80 -- no branch of any kind before 0x0012bfd8.
    FruitSaveData* sd = game_work.m_SaveData;

    // TODO: v1.6.1 0x0012bf58 (WaveManager::Resume) -- the m_bHasActiveGame sentinel
    //   below is NOT the binary's; there is no such test in the entry block. Settle
    //   what actually stops the binary re-entering Resume on a cold boot before
    //   dropping it, since removing it blind would run a full restore over a fresh
    //   game.
    if (!sd->m_bHasActiveGame) return;

    // 1. Restore score + miss count.
    // Binary @ 0x00124b7c-0x00124b8c: calls SetScore(sd->m_CurrentScore, -1) +
    // SetMissCount(sd->m_CurrentMissCount, -1).
    SetScore(sd->m_CurrentScore, -1);
    SetMissCount((int)sd->m_CurrentMissCount, -1);

    // 2. Restore per-player base speed from save.
    // m_ComboTimer <- sd+0x100 (combo timer snapshot).
    // m_ColdTimer  <- sd+0x108 (cold-timer snapshot; binary vldr/vstr raw word move).
    m_ComboTimer = sd->m_Speed_P0;
    m_ColdTimer  = sd->m_Speed_P1;  // ASM-spec v1.6.1 WaveManager::Resume @0x0012bf58: (was ASM-verified; not confirmed by the asm-verify sweep)
    // (prior marker note: vldr/vstr -- raw word move)

    // 3. Restore was-game-over flag.
    game_work.m_bUnsullied = sd->m_bWasGameOver;

    // 4. Re-roll all PROBABILITY_OVERIDE entries.
    // Port specific: PROBABILITY_OVERIDE::SelectType() not yet ported; skipped.
    // for each po in m_ProbabilityOverride[game_work.gameMode]: po.SelectType();

    // 5. Reset transient queue fields.
    m_MaxWaveIdP0 = 0;
    m_RecentFruitCount[0] = 1;
    for (int i = 0; i < 32; ++i)
        m_FruitQueue[i] = -1;

    // 6. Re-spawn saved entities from sd->m_EntityStates.
    // Binary @ 0x00124b9c-0x00124cd8: per-EntityState dispatch.
    // g_FruitCount = **DAT_00124f04, i.e. the g_FruitInfoCount global @0x00332a1c.
    // Default spawn Vec3* = DAT_00124f08 -> GOT slot -> Save.cpp file-scope
    // global Vec3 (1,1,1), constructed in _GLOBAL__I_Save_cpp @ 0x0012bfe0
    // (same GOT offset 0x77cc as DAT_00124f08; the ctor literal is 1.0,1.0,1.0).
    // It is passed as Init's p3 = scale. Entity::Init's documented contract is
    // "p3 nullable, defaults to (1,1,1)", so passing nullptr is the exact
    // functional equivalent of passing &g_DefaultSpawnVec.
    // Binary @ 0x00124f08
    const int g_FruitCount = g_FruitInfoCount;
    bool respawned = false;
    for (std::list<EntityState>::iterator eit = sd->m_EntityStates.begin();
         eit != sd->m_EntityStates.end(); ++eit)
    {
        EntityState& es = *eit;

        // Kind selection from m_KindIndex (binary @ 0x00124b9c):
        //   idx >= g_FruitCount -> kind=1 (Bomb)
        //   idx < 0             -> kind=4 (PowerUp)
        //   else                -> kind=0 (Fruit)
        int idx = es.m_KindIndex;
        int kind;
        if (idx >= g_FruitCount)     kind = 1;
        else if (idx < 0)            kind = 4;
        else                         kind = 0;

        Mortar::Entity* e = Mortar::ActorManager::GetInstance()->Add(kind, true);
        if (!e) continue;

        // vtable+0x08 = Init(this, 0, typeIndex, &defaultSpawnVec).
        // m_KindIndex serves as BOTH kind discriminator and Init type-index.
        e->Init(nullptr, (long)idx, nullptr);

        // Restore velocity then position (binary order: vel first, then pos).
        e->vel = _Vector3<float>(es.m_Velocity[0], es.m_Velocity[1], es.m_Velocity[2]);
        e->pos = _Vector3<float>(es.m_Position[0], es.m_Position[1], es.m_Position[2]);

        if (kind == 1) {
            // Bomb overlay -> m_AccelForce (acceleration/gravity Vec3 at binary +0x8c).
            // ASM @ 0x00124c50-0x00124c66: the kind==1 branch does a plain 3-word
            //   ldmia es+0x20,{r0,r1,r2}; stm bomb+0x8c,{r0,r1,r2}
            // block-copy of the EntityState overlay into the Bomb's m_AccelForce
            // Vec3. The decompiler's "m_RotAxis_z/m_PlayerIdx/m_TimeScale" labels
            // are a misread of the three m_AccelForce components -- there are no
            // separate fields; SaveWaveInfo stores m_AccelForce here on save.
            // Binary @ 0x00124b1c (kind==1 overlay restore).
            Bomb* b = static_cast<Bomb*>(e);
            b->m_AccelForce = _Vector3<float>(es.m_Overlay[0], es.m_Overlay[1], es.m_Overlay[2]);
            if (game_work.gameMode == GAME_MODE_ARCADE) b->SetForPlayer(1);
            // Chuck/SetHit gate: m_Wait > 0.0f; m_BombHitFlag==0 -> Chuck, else -> SetHit.
            if (es.m_Wait > 0.0f) {
                if (es.m_BombHitFlag == 0)
                    b->Chuck(es.m_Wait);
                else
                    b->SetHit(es.m_Wait);
            }
        } else if (kind == 0) {
            // Fruit overlay: m_Overlay = gravity Vec3.
            Fruit* f = static_cast<Fruit*>(e);
            f->m_Gravity = _Vector3<float>(es.m_Overlay[0], es.m_Overlay[1], es.m_Overlay[2]);
            if (es.m_Wait > 0.0f)
                f->Chuck(es.m_Wait);

            // Rebuild the super-fruit controller if the fruit carried one.
            // Binary @ 0x0012bf58: the restore ctor self-registers SuperFruitControls[f];
            // AddControl is the separate HUD registration that makes HUD::Update tick it
            // (both needed, no double-register).
            if (es.m_pSuperFruitState != NULL) {
                // v1.6.1 Resume @0x0012bf58: `ldr r0,[r3,#0x40] ; bl HUD::AddControl`
                // at 0x0012c1a0-0x0012c1a4, no cmp between. The real gates are the two
                // above it -- Entity b_pad_35 == 0 (@0x0012c140) and
                // es.m_pSuperFruitState != NULL (@0x0012c158).
                SuperFruitControl* ctrl = new SuperFruitControl(f, *es.m_pSuperFruitState);
                game_work.mHud->AddControl(ctrl, false);
                delete es.m_pSuperFruitState;
                es.m_pSuperFruitState = NULL;
            }
        } else if (kind == 4) {
            // PowerUp ENTITY (ActorManager type 4) -- distinct from game/PowerUp.h
            // (the XML-template/modifier object). ASM @ 0x00124cc0-0x00124cd0:
            //   ldr r3,[entity+0x0]; vldr s0,[es+0x2c]; ldr r3,[r3+0x10]; blx r3
            // i.e. a virtual call through the entity's own vtable slot +0x10 -- the
            // plain Update(float dt) slot -- with dt = es.m_Wait. (The earlier
            // "(float chuckMag, Entity*)" reading was a misdecode; slot +0x10 is
            // Update(float).) The port's Mortar::Entity has Update(float) at +0x10,
            // but the kind-4 PowerUp-entity subclass itself is entirely unported.
            // TODO: v1.6.1 WaveManager::Resume @0x0012bf58 -- PowerUp-entity (ActorManager type 4)
            //   Update(es.m_Wait); blocked on unported PowerUp-entity subsystem.
        }
        respawned = true;
    }

    // 7. Mortar::ActorManager::Update(dt=0) to settle respawned entities.
    Mortar::ActorManager::GetInstance()->Update(0.0f);

    // 8. Arcade mode (m_GameMode == 2): PowerUpManager::LoadTextures().
    // Binary @ 0x0011840c — iterates m_AllPowerUps and m_ScreenEffectPool.
    if (game_work.gameMode == GAME_MODE_ARCADE) {
        PowerUpManager::GetInstance()->LoadTextures();
    }

    // 9. Branch selection: SkipToGameOver vs SkipToPause.
    bool gameOver = (sd->m_BombHitTimer > 0.0f && sd->m_GameMode != 2)
                    || (sd->m_GameOverScreenState >= 0);

    if (gameOver) {
        SkipToGameOver(sd->m_GameOverScreenState,
                       sd->m_GameOverTimer,
                       sd->m_NextComboBonus,
                       sd->m_BombHitTimer,
                       /*field5=*/-1);
    } else if ((respawned || !sd->m_WaveStates.empty())
               && sd->m_CurrentMissCount < 3) {
        SkipToPause(true);

        // Wave-state restore after SkipToPause.
        m_RecentFruitCount[0]  = sd->m_FruitQueueCount;
        memcpy(&m_FruitQueue[0], &sd->m_FruitQueue[0], 0x80);
        m_BlitzSpawnCount      = (uint8_t)sd->m_blitzSpawnedThisGame;
        m_BlitzState           = (uint8_t)sd->m_blitzForceSpawnedCounter;
        m_NextBlitzTime        = sd->m_blitzSpawnTime;
        m_NextWaveDelay_P0     = sd->m_WaveDelay;
        m_NextWaveDelay_P1     = sd->m_WaveWait;
        // ASM-spec v1.6.1: globalDt base is m_SpeedAccum (+0x78), not field_0x74
        m_SpeedAccum         = sd->m_ProbabilityOverideFlag;
        // sd->m_pCurrentWave_P1 (FruitSaveData+0x140) stores the SAVED WAVE INDEX
        // (uint), used to look up via the WaveState restore loop. The field name
        // inherited from earlier RE was misleading.
        m_SyncWaveIdx        = sd->m_pCurrentWave_P1;   // saved wave index
        m_ComboTimer         = sd->m_Speed_P0;
        m_ColdTimer          = sd->m_Speed_P1;  // ASM-spec v1.6.1 WaveManager::Resume @0x0012bf58: (was ASM-verified; not confirmed by the asm-verify sweep)
        // (prior marker note: vldr/vstr -- raw word move)
        m_WaveActive = 1; m_SyncLocalReady = 1;
        m_SyncRemotePending = 0; m_SyncReceived = 0;
        m_ComboSpeed         = sd->m_Speed_P0_alias;
        m_TargetComboSpeed   = sd->m_Speed_P0_alias;
        // Binary: hash of "blitz_bonus" — same key AddSpeed increments.
        m_BlitzLevel = sd->GetTotal("blitz_bonus");

        ResetWaveChances();

        // Binary @ 0x00124d20-0x00124df8: WaveState/SpawnState restore.
        int mode = game_work.gameMode;
        for (std::list<WaveState>::iterator wit = sd->m_WaveStates.begin();
             wit != sd->m_WaveStates.end(); ++wit)
        {
            WaveState& ws = *wit;
            // ws.index = sequential index into m_WaveInfo[mode] (SaveWaveInfo stores candidateIdx).
            // ws.waveIdx = revisit counter (m_RevisitCounter).
            if (ws.index < 0 || ws.index >= (int)m_WaveInfo[mode].size()) continue;
            WAVE_INFO* w = m_WaveInfo[mode][ws.index];
            w->m_RevisitCounter = (float)ws.waveIdx;
            if (!ws.spawners.empty()) {
                m_pCurrentWave[0] = w;
                int s = 0;
                for (std::list<SpawnState>::iterator sit = ws.spawners.begin();
                     sit != ws.spawners.end(); ++sit, ++s)
                {
                    if (s >= w->m_SpawnerCount) break;
                    SPAWNER_INFO& sp = w->m_pSpawners[s];
                    sp.m_SpawnTimer     = sit->timer;
                    sp.m_RemainingCount = (int)sit->count;
                    sp.m_reserved58     = 0;
                    sp.m_SpawnCountF    = sit->count;
                    sp.SelectTypes();
                }
            }
        }
    }

    // 10. Copy ShakeIntensity/ShakeDecay to fade screen; clear m_EntityStates.
    // TODO: fade-screen shake fields not yet mapped.
    sd->m_EntityStates.clear();
}

int WaveManager::SaveWaveInfo(FruitSaveData* sd) {
    // v1.6.1 WaveManager::SaveWaveInfo @ 0x001254b0: the very first instruction pair
    // stores through the argument (`vstr.32 s15,[r1,#0x100]` @0x001254b8) -- there is
    // no `cmp r1,#0` anywhere in the function.
    sd->m_Speed_P0       = 0.0f;
    sd->m_Speed_P0_alias = 0.0f;
    sd->m_Speed_P1       = 0.0f;

    sd->m_blitzSpawnedThisGame     = m_BlitzSpawnCount;
    sd->m_blitzSpawnTime           = m_NextBlitzTime;
    sd->m_blitzForceSpawnedCounter = m_BlitzState;

    // Binary @ 0x001254b0 writes WaveManager+0x78 into FruitSaveData::m_WaveScalar_v161.
    sd->m_WaveScalar_v161 = m_SpeedScale;

    sd->m_WaveStates.clear();

    // NOTE: no Game guard in the binary -- game_work comes straight from the GOT
    // (ldr r3,[r6,r3] @0x00125504) and m_bSplitPlayerWaves is read unguarded.

    // Sentinel: only save if single-player (m_bSplitPlayerWaves == 0 or waveCount < 0)
    // and waves are loaded for this mode.
    // v1.6.1 WaveManager::SaveWaveInfo @0x001254b0:
    //   ldrb r3,[r3,#0x5]      ; game_work.m_bSplitPlayerWaves
    //   cmp  r3,#0x0 ; beq     ; -> save path
    //   ldr  r3,[r4,#0x238]    ; m_WaveCount[0]  <-- P0, not P1
    //   cmp  r3,#0x0 ; bge     ; -> return 0
    // The port read m_WaveCount[1]. That happened to hit +0x238 while the union was
    // flat, and would have moved to +0x23c once the union was fixed.
    bool splitPlayer = IsSameScreenMultiplayer();
    if ((!splitPlayer || m_WaveCount[0] < 0)
        && !m_WaveInfo[game_work.gameMode].empty())
    {
        // ASM-spec v1.6.1: globalDt base is m_SpeedAccum (+0x78), not field_0x74
        sd->m_ProbabilityOverideFlag = m_SpeedAccum;

        static const int MAX_CAND = 20;
        WAVE_INFO* candidates[MAX_CAND];
        int candidateIdx[MAX_CAND];
        int numCandidates = 0;
        int waveIdx = 0;
        for (std::vector<WAVE_INFO*>::iterator wit = m_WaveInfo[game_work.gameMode].begin();
             wit != m_WaveInfo[game_work.gameMode].end(); ++wit) {
            WAVE_INFO* wi = *wit;
            if (wi->m_ScoreThreshold <= m_WaveCount[0]
                && (m_WaveCount[0] <= wi->m_EndScore || wi->m_EndScore == -2))
            {
                if (numCandidates < MAX_CAND) {
                    candidates[numCandidates]  = wi;
                    candidateIdx[numCandidates] = waveIdx;
                    ++numCandidates;
                }
            }
            ++waveIdx;
        }

        for (int i = 0; i < numCandidates; ++i) {
            WaveState state;
            state.index   = candidateIdx[i];
            state.waveIdx = (int)candidates[i]->m_RevisitCounter;  // revisit counter
            state.spawners.clear();
            if (candidates[i] == m_pCurrentWave[0]) {
                for (int s = 0; s < candidates[i]->m_SpawnerCount; ++s) {
                    SpawnState ss;
                    SPAWNER_INFO& sp = candidates[i]->m_pSpawners[s];
                    ss.timer = sp.m_SpawnTimer;
                    ss.count = sp.m_SpawnCountF;
                    state.spawners.push_back(ss);
                }
            }
            sd->m_WaveStates.push_back(state);
        }

        sd->m_pCurrentWave_P1 = m_WaveCount[0];
        sd->m_FruitQueueCount = m_MaxWaveIdP0;
        sd->m_WaveDelay       = m_NextWaveDelay_P0;
        sd->m_WaveWait        = m_NextWaveDelay_P1;
        sd->m_Speed_P0        = m_ComboSpeed;
        sd->m_Speed_P1        = m_ColdTimer;  // ASM-spec v1.6.1 WaveManager::SaveWaveInfo @0x001254b0: (was ASM-verified; not confirmed by the asm-verify sweep)
        // (prior marker note: vldr/vstr -- raw word move)
        sd->m_Speed_P0_alias  = m_TargetComboSpeed;
        memcpy(&sd->m_FruitQueue[0], &m_FruitQueue[0], 0x80);
        // ASM-spec v1.6.1 WaveManager::SaveWaveInfo @0x001254b0: (was ASM-verified; not confirmed by the asm-verify sweep)
        // (prior marker note: reads +0x2d0 (m_RecentFruitCount[0]) into save+0x7c.)
        sd->m_FruitQueueCount = m_RecentFruitCount[0];
        return 1;
    }
    return 0;
}

// ----------------------------------------------------------------------------
// GameOver / NewGame
// ----------------------------------------------------------------------------

// ASM-spec v1.6.1 WaveManager::GameOver @0x0012b838: verified by instruction-by-instruction
// read of the Ghidra disassembly against this body, NOT by a cross-compile-and-diff.
// ASM-verified is reserved for the compile+diff pass, so this stays ASM-spec until
// asm-verify or asm-inspector confirms it.
//   Binary body, instruction for instruction:
//     stmdb sp!,{r4,lr} / vmov.f32 s0,#1.0 / bl ResetGlobalDt / bl PowersEnabled / cmp r0,#0
//     / ldmiaeq sp!,{r4,pc} / bl PowerUpManager::GetInstance / mov r1,#0 / b PowerUpManager::Reset
//   __thiscall: r0 is never written before `bl ResetGlobalDt`, so the incoming `this` is what
//   ResetGlobalDt receives. There is NO self-null-check (a null WaveManager faults inside
//   ResetGlobalDt, loudly) and NO WaveManager::GetInstance call. The PowersEnabled gate IS
//   genuine here -- contrast NewGame @0x0012b860, which has no gate.
void WaveManager::GameOver() {
    ResetGlobalDt(1.0f);
    if (PowersEnabled()) {
        PowerUpManager::GetInstance()->Reset(false);
    }
}

// ASM-spec v1.6.1 WaveManager::NewGame @0x0012b860: verified by instruction-by-instruction
// read of the Ghidra disassembly against this body, NOT by a cross-compile-and-diff.
// ASM-verified is reserved for the compile+diff pass, so this stays ASM-spec until
// asm-verify or asm-inspector confirms it.
//   Binary body, instruction for instruction:
//     stmdb sp!,{r4,lr} / vmov.f32 s0,#1.0 / bl ResetGlobalDt
//     / bl PowerUpManager::GetInstance / mov r1,#1 / b PowerUpManager::Reset
//   Same __thiscall shape as GameOver. Both calls are unconditional: no self-null-check and
//   no PowersEnabled gate -- NewGame always resets power-ups.
void WaveManager::NewGame() {
    ResetGlobalDt(1.0f);
    PowerUpManager::GetInstance()->Reset(true);
}

// ASM-verified: v1.6.1 PowersEnabled @0x0011a034 hash=2ddd1adce4125378
// (prior marker note: (thunk 0x001069e0) (asm-inspector))
//   Cross-compile matches binary instruction-for-instruction: ldrb game_work+0x4 == 2, movne/moveq.
bool PowersEnabled() {
    // Binary: ldrb game_work+0x4 (1-byte gameMode) == 2 (GAME_MODE_ARCADE); no Game::GetInstance guard.
    return game_work.gameMode == GAME_MODE_ARCADE;
}

void WaveManager::ResetGlobalDt(float dt) {
    // v1.6.1 WaveManager::ResetGlobalDt @ 0x0012b770
    // Walks m_ProbabilityOverride[gameMode], erasing entries
    // with m_SelectedType >= 0; advances past those with m_SelectedType < 0.
    // DIVERGES fix: binary checks *(it+0x74) = m_SelectedType, not m_PerWaveCount (+0x70).
    // Binary @ 0x00121ee8 confirms ldr from offset +0x74 of PROBABILITY_OVERIDE.
    // The binary walks the vector unconditionally -- there is no Game::GetInstance()
    // guard around the loop (decompile @0x0012b770 goes straight to vector::begin).
    std::vector<PROBABILITY_OVERIDE>& vec = m_ProbabilityOverride[game_work.gameMode];
    for (std::vector<PROBABILITY_OVERIDE>::iterator it = vec.begin(); it != vec.end(); ) {
        if (it->m_SelectedType < 0) {
            ++it;
        } else {
            it = vec.erase(it);
        }
    }
    // ASM-spec v1.6.1: globalDt base is m_SpeedAccum (+0x78), not field_0x74
    m_SpeedAccum        = dt;
    m_StepAccumulator   = 0.0f;   // m_StepAccumulator (+0x2dc)
}

void WaveManager::ResetWaveChances() {
    // Reset m_CurrentChance (+0x40) back to m_Chance (+0x3c) for each wave in current mode.
    // v1.6.1 WaveManager::ResetWaveChances @0x0012b87c: also resets
    // m_CurrentRegrowth (+0x48) = m_ChanceRegrowth (+0x44) and m_RevisitCounter = 1.0.
    // No Game guard: game_work is a GOT load (ldr r7,[r4,r3] @0x0012b898).
    for (std::vector<WAVE_INFO*>::iterator it = m_WaveInfo[game_work.gameMode].begin();
         it != m_WaveInfo[game_work.gameMode].end(); ++it) {
        WAVE_INFO* wi = *it;
        wi->m_CurrentChance   = wi->m_Chance;
        wi->m_CurrentRegrowth = wi->m_ChanceRegrowth;
        wi->m_RevisitCounter        = 1.0f;
    }
}

// ----------------------------------------------------------------------------
// Update — fixed timestep pump (wave-system-impl.md §8)
// ----------------------------------------------------------------------------

void WaveManager::Update(float dt) {
    // No Game guard: v1.6.1 WaveManager::Update @0x001267a0 loads game_work from the
    // GOT (ldr r3,[r5,r3] @0x001267e4) and dereferences it unguarded.

    // Reset per-frame multipliers.
    // v1.6.1 WaveManager::Update @0x001267a0
    m_SpawnLevel     = 1.0f;
    m_BombChance     = 1.0f;
    m_FruitChance    = 1.0f;
    m_CritChanceMult = 1.0f;

    // Defunct: online P2P -- no-op stub; v1.6.1 WaveManager::Update @ 0x001267dc.
    // `bl IsOnlineMultiplayer ; cmp r0,#0 ; beq` then `ldrb r3,[gw,#0x1a1] ; cmp r3,#0 ;
    // vmoveq.f32 s16,s15` -- while the P2P opponent is not ready the whole update is frozen
    // by substituting dt = 0. IsOnlineMultiplayer() is a hard false in v1.6.1, so inert.
    if (IsOnlineMultiplayer() && !game_work.m_bP2POpponentReady) {
        dt = 0.0f;
    }

    // v1.6.1 WaveManager::Update @0x001267f8: `vldr.32 s15,[r4,#0x80] ; vmul.f32 s16,s16,s15`
    // -- dt is scaled by m_ComboSpeedDivisor ONCE here, and every consumer below (pum->Update,
    // the m_SpeedAccum integrator, m_ElapsedGameTime, the step accumulator, UpdateComboSpeed)
    // uses the scaled value. m_ComboSpeedDivisor is 1.0 on all shipped data.
    dt *= m_ComboSpeedDivisor;                      // +0x80

    // v1.6.1 WaveManager::Update @0x00126818: drive m_SpeedScale (+0x7c) from PowerUpManager's
    // m_DtMod (modifier dt mult).
    // NOTE: UpdateWave @0x00125d7c clamps m_SpeedScale<1.0 back up to 1.0 before the spawn-timer
    // tick (see the `if (dtMod < 1.0f) dtMod = 1.0f;` clamp below), so freeze (m_DtMod<1) does
    // NOT slow spawn cadence -- only frenzy (m_DtMod>1) speeds it up. Freeze's visible slow-mo
    // is actor dt via GameUpdate/GetWavedt, not spawn cadence.
    {
        PowerUpManager* pum = PowerUpManager::GetInstance();
        if (game_work.m_PauseAmount >= 1.0f || !PowersEnabled()) {   // flM_PauseAmount @+0x0C
            pum->SetDefaults();
            m_SpeedScale = 1.0f;
        } else {
            pum->Update(dt);
            m_SpeedScale = pum->m_DtMod;            // +0x64
        }
    }

    // Spawn-pump gate. v1.6.1 WaveManager::Update @0x00126848:
    //   ldrb r3,[r3,#0x5]     ; game_work.bM_bPaused
    //   cmp  r3,#0x0 ; beq    ; -> spawn pump
    //   ldr  r3,[r4,#0x238]   ; m_WaveCount[0]
    //   cmp  r3,#0x0 ; ble    ; -> spawn pump
    //   b    UpdateComboSpeed ; tail call, combo tick only
    // The tail call RETURNS, so everything after this gate (speed accumulator, elapsed-time
    // accumulator, upside-down clear, fixed-step loop) is skipped on the combo-only path.
    // The counter slot is +0x238, not +0x230 as an earlier note claimed.
    //
    // Menu suppression flow (cold boot / menu state):
    //   - GameInit @0x1ce1c0 sets bM_bPaused[+0x05]=1, bM_Mode[+0x02]=0 (menu state).
    //   - Ctor BSS-zeros m_WaveCount[0] = 0.
    //   - Frame 1: bM_bPaused=1, m_WaveCount[0]=0 -> gate FALSE -> spawn pump runs ->
    //     UpdateWave with m_pCurrentWave[0]==null -> wave-end -> GetNextWave(0)
    //     populates m_pCurrentWave[0] AND increments m_WaveCount[0] to 1.
    //     No fruit spawns (spawn body skipped because wave was null on first call).
    //   - Frame 2+: bM_bPaused=1, m_WaveCount[0]=1 -> gate TRUE -> only UpdateComboSpeed runs.
    //   - PrepareForLevelStart -> Reset sets m_WaveCount[0]=-1 then GetNextWave
    //     bumps to 0; bM_bPaused cleared to 0 -> gate always FALSE -> spawn pump runs
    //     for real gameplay.
    // ASM-spec v1.6.1 WaveManager::Update @0x00126848
    if (game_work.bM_bPaused != 0 && m_WaveCount[0] > 0) {
        UpdateComboSpeed(dt);
        return;
    }

    // Defunct: online P2P -- no-op stub; v1.6.1 WaveManager::Update @ 0x00126890.
    // Second `IsOnlineMultiplayer() && !m_bP2POpponentReady` gate, this one an early return
    // (`beq 0x001269e8`, the epilogue) that skips the whole spawn pump. Inert offline.
    if (IsOnlineMultiplayer() && !game_work.m_bP2POpponentReady) {
        return;
    }

    // Wave speed accumulator: per-mode inc=0 in all shipped modes (globalDtInc absent),
    // so m_SpeedAccum stays at m_SpeedClampStart (1.0) and the clamp is a no-op.
    // v1.6.1 WaveManager::Update @0x001269b8: this block sits AFTER the spawn-pump gate,
    // so the combo-only path never integrates it.
    {
        int mode = game_work.gameMode;
        // Binary @ 0x001267a0: accumulator is at +0x78 (m_SpeedAccum), NOT +0x74.
        // 0x001269cc: speed = m_SpeedAccum + dt * m_DtIncPerMode[gameMode]
        float s = m_SpeedAccum + dt * m_DtIncPerMode[mode];
        float lo = m_SpeedClampStart[mode];
        float hi = m_SpeedClampMax[mode];
        m_SpeedAccum = (s < lo) ? lo : (s < hi) ? s : hi;
    }

    // Elapsed game-time accumulator + retry-streak reset.
    // ASM-spec v1.6.1 WaveManager::Update @0x001268b4:
    //   s15 = game_work.m_ElapsedGameTime (+0x1b8); s15 += dt; store back;
    //   if (new > 10.5f && (new - dt) <= 10.5f) m_SaveData->ClearTotal(StringHash("retries_in_a_row"));
    // The threshold is 10.5f (0x41280000), the same constant PauseScreen::Retry tests before
    // it credits a retry. This is the ONLY writer of m_ElapsedGameTime outside the save
    // loader / SetupGameWork, so without it the time-gated GlobalProbabilityOveride never
    // fires and the retry-streak gate stays permanently open. m_SaveData (+0x50) is loaded
    // untested (`ldr r6,[r3,#0x50]` @0x001268e8).
    {
        const float oldElapsed = game_work.m_ElapsedGameTime;
        const float newElapsed = dt + oldElapsed;
        game_work.m_ElapsedGameTime = newElapsed;
        if (newElapsed > 10.5f && oldElapsed <= 10.5f) {
            game_work.m_SaveData->ClearTotal(StringHash("retries_in_a_row"));
        }
    }

    // Upside-down hold release.
    // ASM-spec v1.6.1 WaveManager::Update @0x00126900:
    //   if (game_work.m_bUpsideDownActive (+0x1b4) && m_ElapsedGameTime > 5.0f && dt > 0.0f
    //       && !IsDeviceUpsideDown()) m_bUpsideDownActive = 0;
    // Nothing else clears the flag, so GameOver's upside-down branch would latch forever.
    if (game_work.m_bUpsideDownActive
            && game_work.m_ElapsedGameTime > 5.0f
            && dt > 0.0f
            && !IsDeviceUpsideDown()) {
        game_work.m_bUpsideDownActive = 0;
    }

    {
        float accumDt = m_StepAccumulator + dt;
        while (accumDt > WAVE_STEP) {
            // ASM-spec v1.6.1 WaveManager::Update @0x001267a0:
            //   call UpdateWave only when m_WaveInfo[gameMode] is non-empty; otherwise the
            //   menu pump would deref a stale m_pCurrentWave[mode] (dangling from the prior
            //   game) -> ACCESS_VIOLATION, and spawn fruit with that wave's garbage
            //   SPAWNER_INFO.m_TimeScale (+0x14) -> over-fast spin (bombs ignore +0x14).
            if (!m_WaveInfo[game_work.gameMode].empty()) {
                UpdateWave(WAVE_STEP, 0, game_work.gameMode);
            }
            accumDt -= WAVE_STEP;
        }
        m_StepAccumulator = accumDt;
    }
    // Removed per-frame Update spam; spawn events themselves print via [Spawn].

    // Binary @ 0x00125b64 dispatches a vector::size() whose result is unused.
    // Likely a debug/profiling watchpoint left in. Elided in port.
}

// ----------------------------------------------------------------------------
// UpdateWave — per docs/functions/wave.md (298 lines)
// ----------------------------------------------------------------------------

// Wave-end gate flag. Binary @ 0x00132f70 (TU-local file-scope static byte
// in WaveManager's translation unit, NOT a struct member). Cleared at the
// top of UpdateWave; set to 1 in the pre-spawn-timer-ticking branch (when
// m_NextWaveDelay_P0 > 0); read by the wave-end block to suppress GetNextWave
// while the pre-spawn delay is still counting down.
// ASM-spec (was ASM-verified; not checkable by markers.py): 2026-05-10 v1.6.1 binary @ 0x001253b0 / 0x00125928 / 0x0012593e
// (asm-inspector). Without this gate the wave-end block fires GetNextWave
// every frame the pre-spawn delay is active (no entities yet but timer is
// ticking), which resets m_NextWaveDelay_P0 -> infinite loop -> first wave never
// spawns.
static bool s_PreSpawnTickedThisFrame = false;

void WaveManager::UpdateWave(float dt, int playerIdx, int /*unk*/) {
    // v1.6.1 binary @ 0x00125d7c: TU-local static still_spawning flag cleared at entry.
    // ASM: 00125da8 strb r2,[r3,#0x448] sets byte at GOT+0x448 to 0.
    s_PreSpawnTickedThisFrame = false;

    // v1.6.1 binary @ 0x00125dac: gate entry — check first byte of this+0x00
    // (m_SpeedControl[0]). If non-zero (SpeedControl already created), skip to
    // wave-end check. Non-Arcade modes never create SpeedControl, so gate is
    // always open. Arcade creates SpeedControl on first frame, gate closes
    // after — spawn loop only runs in burst (Arcade waves use delay=0).
    // ASM: ldrb r3,[r0,#0x0]; cmp r3,r2; bne epilogue
    // Wave-slot group (+0x234..+0x243, see WaveManager.h). The binary indexes all
    // four members with playerIdx*4 off their own base. m_pCurrentWave and
    // m_WaveCount are declared as [2] arrays and index correctly on both builds;
    // delay/wait have no array form (P1 of `wait` would be m_WaveActive), so the
    // cross-build keeps the raw offsets to reproduce the binary's addressing.
    WAVE_INFO*& pCurrentWave = m_pCurrentWave[playerIdx];
    int&        waveCount    = m_WaveCount[playerIdx];
#if defined(__bada__)
    float& delay = *(float*)((uint8_t*)this + 0x23c + playerIdx * 4);
    float& wait  = *(float*)((uint8_t*)this + 0x240 + playerIdx * 4);
    // Gate check: first byte of this+0x00 (m_SpeedControl[0] LSB on __bada__).
    if (*(const uint8_t*)this != 0)
        goto wave_end_check;
#else
    float& delay = m_NextWaveDelay_P0;     // SP only
    float& wait  = m_NextWaveDelay_P1;     // SP only
    // Gate check: v1.6.1 binary @ 0x00125dac: ldrb r3,[r0,#0x0]; cmp r3,r2; bne epilogue.
    if (m_SpeedControl[0] != nullptr)
        goto wave_end_check;
#endif

    UpdateComboSpeed(dt);

    // v1.6.1 binary @ 0x00125dbc-0x00125de4: MP retry timer increment (stub).
    // game_work.m_bMPRetryPending -> m_NetTimerA += dt; m_NetTimerB += dt.
    // Defunct: P2P MP timers unused in port.

    // v1.6.1 binary @ 0x00125de8-0x00125df8: UpdateNetworking gate.
    // If non-zero (network busy), skip spawn — fall through to wave-end check.
    if (UpdateNetworking(dt, playerIdx) == 0 && pCurrentWave != 0) {

        // v1.6.1 binary @ 0x00126710-0x00126728: two-way branch on delay slot.
        if (delay <= 0.0f) {
            // v1.6.1 binary @ 0x00125e14: *(undefined4*)(slot) = 0 (clamp).
            delay = 0.0f;

            // Process each spawner.
            for (int s = 0; s < pCurrentWave->m_SpawnerCount; ++s) {
                SPAWNER_INFO& spawner = pCurrentWave->m_pSpawners[s];

                float dtMod = m_SpeedScale;
                if (dtMod < 1.0f) dtMod = 1.0f;

                spawner.m_SpawnTimer -= dt * dtMod;

                // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::UpdateWave reroll+pick @0x00125e5c..0x00125f20 (asm-inspector)
                // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (pick 0x00125e9c-ebc, reroll-guard 0x00125ec0-edc,
                // reroll-loop 0x00125ee0-f20): when m_FruitTypeCount>1 and bombs spawned by this spawner this tick
                // >= half its remaining-count snapshot, reroll while the picked slot is a bomb (-2).
                int halfRemaining = spawner.m_RemainingCount / 2;
                int bombsThisTick = 0;

                while (spawner.m_RemainingCount > 0) {
                    if (spawner.m_SpawnTimer > 0.0f) break;

                    if (spawner.m_FruitTypeCount < 1) {
                        spawner.m_SpawnTimer = 0.0f;
                        spawner.m_RemainingCount = 0;
                        break;
                    }

                    // Pick a random type from the spawner's list.
                    // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (pick 0x00125e9c): Rand32(m_FruitTypeCount)
                    // is called UNCONDITIONALLY — a draw is consumed even when count==1 (result trivially 0).
                    // Do not special-case count==1: skipping the draw desyncs the seeded RNG stream from the
                    // binary (and between MP peers sharing a spawn seed) on every single-type spawn.
                    int typeIdx = (int)m_Random.Rand32((uint32_t)spawner.m_FruitTypeCount);
                    int fruitType = spawner.m_pFruitTypeHashes
                        ? spawner.m_pFruitTypeHashes[typeIdx]
                        : -1;

                    // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (pick 0x00125e9c-ebc, reroll-guard 0x00125ec0-edc,
                    // reroll-loop 0x00125ee0-f20): when m_FruitTypeCount>1 and bombs spawned by this spawner this tick
                    // >= half its remaining-count snapshot, reroll while the picked slot is a bomb (-2).
                    if (spawner.m_FruitTypeCount > 1 && bombsThisTick >= halfRemaining) {
                        while (fruitType == -2) {
                            typeIdx = (int)m_Random.Rand32((uint32_t)spawner.m_FruitTypeCount);
                            fruitType = spawner.m_pFruitTypeHashes[typeIdx];
                        }
                    }

                    if (fruitType == -2) {
                        // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::UpdateWave bomb/fruit-chance gates @0x001263f8/0x0012642c (asm-inspector)
                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (0x001263f8-14 bomb gate, 0x0012642c-38 fruit gate):
                        // SpawnBomb/SpawnFruit only fire when m_BombChance/m_FruitChance > 0. LATENT on shipped data.
                        if (m_BombChance > 0.0f) SpawnBomb(1, &spawner, playerIdx);
                        bombsThisTick++;
                    } else if (fruitType == -1 || spawner.m_FruitTypeNames[typeIdx] == "1fruit") {
                        // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::UpdateWave 1fruit-divert @0x00125f24..0x00125f58 (asm-inspector)
                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (0x00125f24-58): a spawner slot whose NAME
                        // == "1fruit" is diverted into the SAME override/blitz block as the -1 path (its type is already
                        // resolved to one fixed fruit for the whole wave). chosenType seeds from fruitType so a non-firing
                        // override reverts to that fixed type, not a fresh RandomFruit(false).
                        // Probabilistic override blitz selection.
                        int chosenType = fruitType;
                        // ASM-spec v1.6.1 WaveManager::UpdateWave override block @0x00126124-0x0012676c:
                        // corner-spawner pick, set only when the override block below resolves a
                        // super-fruit or a still-active-power skip; overrides spawner.
                        SPAWNER_INFO* powerSpawner = 0;

                        int blitzAdvance = 0;
                        bool gateOpen = false;
                        // v1.6.1 UpdateWave @0x00125d7c, gate @0x00125f64-0x00125f8c:
                        // `cmp r9,#0x2 ; bne` on gameMode is the ONLY gate. The
                        // TimeControl deref that follows is unconditional
                        // (`ldr r0,[r3,#0x184] ; vldr.32 s17,[r0,#0x7c]` @0x00125f70)
                        // -- mCountDown is a hard invariant in Arcade. The port's old
                        // zero-init fallback did not merely skip the read, it forced
                        // `-m_NextBlitzTime >= 0` and silently held the blitz gate shut.
                        if (game_work.gameMode == GAME_MODE_ARCADE) {
                            float timeRemaining  = game_work.mCountDown->m_TimeRemaining;
                            float countdownStart = game_work.mCountDown->GetCountDown();
                            if (countdownStart - m_NextBlitzTime >= timeRemaining) {
                                gateOpen = true;
                            }
                        }

                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c: blitz state machine
                        // is Arcade-only. Non-Arcade must never advance m_BlitzState/m_NextBlitzTime.
                        if (game_work.gameMode != GAME_MODE_ARCADE) {
                            blitzAdvance = 0;
                        } else if (!gateOpen) {
                            blitzAdvance = 0;
                        } else if (m_BlitzState == 0) {
                            m_BlitzState = 1;
                            blitzAdvance = (m_BlitzSpawnCount < 2) ? (1 - (int)m_BlitzSpawnCount) : 0;
                            m_NextBlitzTime = m_Random.RandF(10.0f) + 35.0f;
                        } else if (m_BlitzState == 1 && m_BlitzSpawnCount == 1) {
                            m_BlitzState = 2;
                            blitzAdvance = 1;
                        } else {
                            blitzAdvance = 0;
                        }

                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c: the binary passes
                        // only the resolved wave/corner spawner here -- there is no separate
                        // blitz-spawner table (k_BlitzSpawners was a field-shifted misread of the
                        // power-spawner data). Removed; blitzAdvance still gates the force-spawn
                        // bypass below.
                        int mode = game_work.gameMode;
                        std::vector<PROBABILITY_OVERIDE>& overrides = m_ProbabilityOverride[mode];

                        if (!overrides.empty()) {
                            if (pCurrentWave->m_OverideProbabilityPool > 0) {
                                int roll = (int)m_Random.Rand32((uint32_t)pCurrentWave->m_OverideProbabilityPool);
                                int cumulative = 0;
                                for (std::vector<PROBABILITY_OVERIDE>::iterator oit = overrides.begin();
                                     oit != overrides.end(); ++oit)
                                {
                                    PROBABILITY_OVERIDE& po = *oit;
                                    // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (force-fire check 0x00126024-38,
                                    // gates 0x0012603c-126120, fire 0x00126124): a force-spawn-eligible entry
                                    // (m_PercentChance>0 && blitzAdvance!=0) bypasses m_PerWave/waveCount/m_DisableWhenPowered
                                    // entirely -- checked BEFORE those gates, not after.
                                    if (!(po.m_PercentChance > 0 && blitzAdvance != 0)) {
                                        if (po.m_PerWave > 0 && po.m_Counter >= po.m_PerWave) continue;
                                        // ASM-spec v1.6.1 binary @0x00125606: (was ASM-verified; not confirmed by the asm-verify sweep)
                                        // (prior marker note: (range 0x00125606..0x00125622) (re-analyst).)
                                        // Uses m_WaveCount[playerIdx] at binary offset this+0x238+p*4.
                                        if (waveCount >= 0
                                                && po.m_PerWaveCount > 0
                                                && waveCount < po.m_PerWaveCount) continue;
                                        if (po.m_DisableWhenPowered > 0.0f) {
                                            // ASM-spec v1.6.1 UpdateWave @0x00125d7c: progression lookahead
                                            // uses the pending chuck delay (0.21f), not 0.0f -- predicts
                                            // whether the active power will still be running by the time a
                                            // fruit spawned now would actually land.
                                            float prog = PowerUpManager::GetInstance()
                                                             ? PowerUpManager::GetInstance()->GetActiveProgression(0.21f)
                                                             : 2.0f;
                                            if (po.m_DisableWhenPowered >= prog) continue;
                                        }
                                    }
                                    int pc = po.m_PercentChance;
                                    if (m_BlitzSpawnCount > 5) pc >>= 1;
                                    cumulative += pc;
                                    if (roll < cumulative || (po.m_PercentChance > 0 && blitzAdvance != 0)) {
                                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00126124: timed-power
                                        // allowance reject. Empty on all shipped data (m_PowerAllowance
                                        // never populated by arcadewavelist.xml) -- inert, kept for call-graph
                                        // parity (#340).
                                        int allowSz = (int)po.m_PowerAllowance.size();
                                        if (allowSz > 0) {
                                            int numActive = PowerUpManager::GetInstance()->GetNumActiveTimedPowers();
                                            int idx = (numActive < allowSz) ? numActive : (allowSz - 1);
                                            if (po.m_PowerAllowance[idx] <= (int)m_Random.Rand32(100))
                                                break;
                                        }
                                        // ASM-spec v1.6.1 WaveManager::UpdateWave override block
                                        // @0x00126124-0x0012676c: retry GetType() up to 30x while the
                                        // picked type's powers are already active elsewhere (avoid
                                        // stacking duplicate power-fruits), then pick a corner spawner
                                        // for super-fruits / power-fruits and gate the blitz-spawn count.
                                        chosenType = po.GetType();
                                        const FruitInfo* fi = (chosenType >= 0) ? FruitInfo_Get(chosenType) : nullptr;
                                        FRUIT_POWERS* powers = fi ? fi->m_pPowers : nullptr;
                                        bool hasPowers = false;
                                        for (int n = 30; ; --n) {
                                            hasPowers = (powers != nullptr);
                                            if (!powers || n == 0) break;
                                            if (!powers->AnyActivePowers()) break;  // usable type found
                                            chosenType = po.GetType();              // retry
                                            fi = (chosenType >= 0) ? FruitInfo_Get(chosenType) : nullptr;
                                            powers = fi ? fi->m_pPowers : nullptr;
                                        }

                                        if (fi && fi->m_bIsSuperFruit)
                                            powerSpawner = GetRandomPowerSpawner(false);  // exclude centre
                                        if (hasPowers) {
                                            if (powers->AnyActivePowers()) {
                                                // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (retry-exhaust 0x0012630c-0x001263e8,
                                                // commit 0x001263b0-c8): exhaust leaves the spawn-type slot UNWRITTEN (stays at its -1
                                                // sentinel) and skips po.m_Counter++. Downstream chosenType<0 -> GPO check -> RandomFruit.
                                                // chosenType seeds from fruitType (A2 coupling): on the raw -1 path this is a no-op
                                                // (fruitType==-1 already); on a "1fruit"-diverted concrete-type slot it reverts to
                                                // that fixed type instead of falling through to a fresh RandomFruit(false).
                                                chosenType = fruitType;
                                            } else {
                                                powerSpawner = GetRandomPowerSpawner(true);  // include centre; overrides corner pick
                                                if (m_FruitChance > 0.0f && Fruit::NumberOfPowerupFruits() < 1
                                                        && (game_work.m_SaveData->m_TimeRemainingSave >= 8.0f
                                                            || powers->m_pArray[0].m_PowerHash == StringHash("freeze"))
                                                        && !powers->AnyActivePowers())
                                                    m_BlitzSpawnCount++;
                                                po.m_Counter++;
                                            }
                                        } else {
                                            po.m_Counter++;
                                        }
                                        break;
                                    }
                                }
                            }
                        }

                        // v1.6.1 WaveManager::UpdateWave: resolve chosenType via RandomFruit fallback first;
                        // GlobalProbabilityOveride and SpawnFruit are only reached together, gated as a pair.
                        if (chosenType < 0) {
                            chosenType = Fruit::RandomFruit(false);
                        }
                        // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::UpdateWave bomb/fruit-chance gates @0x001263f8/0x0012642c (asm-inspector)
                        // ASM-spec v1.6.1 CheckForGlobalProbabilityOveride @0x00123228.
                        GlobalProbabilityOveride* gpo = 0;
                        Mortar::Entity* spawnedGPO = nullptr;
                        if (m_FruitChance > 0.0f) {
                            gpo = CheckForGlobalProbabilityOveride(chosenType);
                            spawnedGPO = SpawnFruit(1, chosenType,
                                powerSpawner ? powerSpawner : &spawner, playerIdx);
                        }
                        // Subscribe Entity events for GPO re-arm when the super-fruit is killed/expires.
                        // ASM-spec v1.6.1 UpdateWave @0x001263ec: onKilled (+0x178) -> FruitWasKilled,
                        //   onThrown (+0x180) -> FruitWasThrown.
                        if (gpo && spawnedGPO) {
                            Fruit* spawnedFruit = static_cast<Fruit*>(spawnedGPO);
                            spawnedFruit->m_OnKilled +=
                                Mortar::Delegate1<void, Fruit*>::Make(gpo,
                                    &GlobalProbabilityOveride::FruitWasKilled);
                            spawnedFruit->m_OnExpired +=
                                Mortar::Delegate1<void, Fruit*>::Make(gpo,
                                    &GlobalProbabilityOveride::FruitWasThrown);
                        }
                    } else {
                        // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c (LAB_001263e8 -> DISPATCH 0x0012643c-58): the
                        // fixed/concrete-type direct path also runs CheckForGlobalProbabilityOveride (may rewrite type in place),
                        // not just the -1/override path.
                        int concreteType = fruitType;
                        // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::UpdateWave fixed-type GPO inside fruit-chance gate @0x0012642c..0x00126458 (asm-inspector)
                        GlobalProbabilityOveride* gpo = 0;
                        Mortar::Entity* spawnedGPO = nullptr;
                        if (m_FruitChance > 0.0f) {
                            gpo = CheckForGlobalProbabilityOveride(concreteType);
                            spawnedGPO = SpawnFruit(1, concreteType, &spawner, playerIdx);
                        }
                        // Subscribe Entity events for GPO re-arm when the super-fruit is killed/expires.
                        // ASM-spec v1.6.1 UpdateWave @0x001263ec: onKilled (+0x178) -> FruitWasKilled,
                        //   onThrown (+0x180) -> FruitWasThrown.
                        if (gpo && spawnedGPO) {
                            Fruit* spawnedFruit = static_cast<Fruit*>(spawnedGPO);
                            spawnedFruit->m_OnKilled +=
                                Mortar::Delegate1<void, Fruit*>::Make(gpo,
                                    &GlobalProbabilityOveride::FruitWasKilled);
                            spawnedFruit->m_OnExpired +=
                                Mortar::Delegate1<void, Fruit*>::Make(gpo,
                                    &GlobalProbabilityOveride::FruitWasThrown);
                        }
                    }

                    m_WaveActive = 1;
                    spawner.m_RemainingCount--;

                    // ASM-spec v1.6.1 WaveManager::UpdateWave @0x00125d7c
                    // (LAB_00126568 @0x0012630c): re-arm delay = Max(0, m_Delay + m_DelayInc*revisit).
                    // The revisit term is ADDED (vmla), same as ResetDelay @0x0012dfa0; was subtracted.
                    float spawnDt = spawner.m_Delay + spawner.m_DelayInc * pCurrentWave->m_RevisitCounter;
                    if (spawnDt < 0.0f) spawnDt = 0.0f;
                    spawner.m_SpawnTimer += spawnDt;
                }
            }
        } else {
            // v1.6.1 binary @ 0x001265ec-0x00126600: delay > 0 branch.
            delay -= dt;
            s_PreSpawnTickedThisFrame = true;  // still_spawning = 1
        }
    }

wave_end_check:
    // v1.6.1 binary @ 0x00126604-0x00126780: wave-end block (unconditional entry).
    if (!IsWaveProcessing(playerIdx) && !s_PreSpawnTickedThisFrame) {
        if (pCurrentWave == 0) {
            // wave was null — fall through to GetNextWave directly.
        } else if (wait > 0.0f) {
            // v1.6.1 binary @ 0x00126654-0x00126668: write decremented wait back,
            // then suppress GetNextWave if still positive.
            wait -= dt;
            if (wait > 0.0f)
                goto epilogue;
        }
        // v1.6.1 WaveManager::UpdateWave @0x0012666c: freeze wave-hold gate.
        // Advance UNLESS single-player + game_work.bM_bPaused + freeze NOT active.
        if (!IsOnlineMultiplayer() && game_work.bM_bPaused != 0) {
            static uint32_t s_FreezeHash = StringHash("freeze");
            if (PowerUpManager::GetInstance()->GetActiveSingle(s_FreezeHash) == 0)
                goto epilogue;
        }
        GetNextWave(playerIdx);
    }

epilogue:
    ;  // matching binary's branch-to-epilogue pattern
}

void WaveManager::UpdateComboSpeed(float dtIn) {
    // v1.6.1 WaveManager::UpdateComboSpeed @0x001238dc
    // ASM-spec v1.6.1 WaveManager::UpdateComboSpeed @0x001238dc (downgraded from
    // ASM-verified 2026-05-20: the stamp cited 0x00122f5e, which is SPAWNER_INFO's
    // ctor, and the body it covered carried a port-added Game::GetInstance guard).
    // DUAL gate:
    //   (game_work.m_PauseAmount == 0.0f) AND (gameMode == ARCADE)
    // game_work.m_PauseAmount (+0x0C) is the pause/fade indicator: 0.0f during
    // active gameplay, non-zero during pause/gameover/quit transitions
    // (e.g. -1.0f post-quit-to-main). The previous port comment claiming
    // "m_PauseAmount not in port" was wrong (see GameWork.h:39).
    // Without the m_PauseAmount == 0 half, quit-to-main from Arcade leaves
    // gameMode==ARCADE and the body lazy-recreates SpeedControl in the
    // menu HUD, leaking the empty-gauge frame.
    // No Game guard: game_work is a GOT load (ldr r3,[r5,r3] @0x001238fc).
    if (game_work.m_PauseAmount != 0.0f) return;
    if (game_work.gameMode != GAME_MODE_ARCADE) return;

    // Ease m_ComboSpeed (+0x58) toward target (or 0 if target < 2.9).
    // Binary: divide both ease delta and decay by m_ComboSpeedDivisor (+0x80).
    // v1.6.1 UpdateComboSpeed @0x001238dc
    float curSpeed  = m_ComboSpeed;        // +0x58
    float target    = m_TargetComboSpeed;  // +0x5c
    if (target < 2.9f) target = 0.0f;     // DAT_001230dc/e0

    float easeRate = (dtIn * -5.0f) / m_ComboSpeedDivisor;
    float delta;
    if (curSpeed == target)         delta = 0.0f;
    else if (target < curSpeed)     delta = std::max(target - curSpeed, easeRate);
    else                            delta = std::min(target - curSpeed, -easeRate);
    m_ComboSpeed = curSpeed + delta;

    // Binary @ 0x00122f50: lazy SpeedControl alloc + push to HUD.
    // Widget lives in slot [1] (+0x04); slot [0] (+0x00) is the spawn-gate (always 0 in SP).
    float cur = m_ComboSpeed;
    HUDControl3d* sc = m_SpeedControl[1];
    if (!sc) {
        sc = new SpeedControl();
        m_SpeedControl[1] = sc;
        // ASM-spec v1.6.1 WaveManager::UpdateComboSpeed @0x001238dc: (was ASM-verified; not confirmed by the asm-verify sweep)
        // (prior marker note: (re-analyst) constructs a)
        // Delegate1<void, HUDControl*>::QCallee<WaveManager>(this, &DeleteSpeedControl)
        // and stores it into sc->m_RemoveCallback so HUD::Release nulls
        // m_SpeedControl when the control is torn down on GameExit.
        sc->m_RemoveCallback = Mortar::Delegate1<void, HUDControl*>::Make(
            this, &WaveManager::DeleteSpeedControl);
        // v1.6.1 UpdateComboSpeed @0x001238dc: `ldr r0,[r3,#0x40] ; bl HUD::AddControl`
        // at 0x00123a30-0x00123a34, no cmp. The only gate is the lazy-alloc test
        // `ldr r3,[r4,#0x4] ; cmp r3,#0x0 ; bne` @0x00123990.
        game_work.mHud->AddControl(sc, false);
    }
    SpeedControl* spc = static_cast<SpeedControl*>(sc);
    spc->m_DisplayedSpeed = cur;
    spc->m_Speed          = m_ComboTimer;  // +0x50

    // Decay m_ComboTimer (+0x50) via GetWavedt/m_ComboSpeedDivisor/m_NextWaveSpeedLoss.
    // v1.6.1 UpdateComboSpeed @0x001238dc: wd = clamp(GetWavedt(0)/m_ComboSpeedDivisor, ...1.0)
    if (m_ComboTimer > 0.0f && m_pCurrentWave[0] != nullptr
        && m_pCurrentWave[0]->m_NextWaveSpeedLoss > 0.0f)
    {
        float wd = GetWavedt(0) / m_ComboSpeedDivisor;
        if (wd > 1.0f) wd = 1.0f;
        m_ComboTimer -= (wd * dtIn) / m_pCurrentWave[0]->m_NextWaveSpeedLoss;
        if (m_ComboTimer <= 0.0f)
            ResetSpeed(0);
    }
}

// ----------------------------------------------------------------------------
// GetNextWave — per docs/functions/wave.md (227 lines)
// ----------------------------------------------------------------------------

void WaveManager::GetNextWave(int playerIdx) {
    // Wave-slot group (+0x234..+0x243, see WaveManager.h).
    // v1.6.1 GetNextWave @0x0012573c:
    //   ldr  r3,[r4+playerIdx*4,#0x234]  -> m_pCurrentWave[playerIdx]
    //   ldr  r3,[r4,(playerIdx+0x8e)*4]  -> m_WaveCount[playerIdx]  (+0x238+p*4)
    //   vstr s15,[r7,#0x4] (r7 = r4+(playerIdx+0x8e)*4) -> delay    (+0x23c+p*4)
    //   str  r1,[r4,(playerIdx+0x90)*4]  -> wait                    (+0x240+p*4)
    WAVE_INFO*& pCurrentWave = m_pCurrentWave[playerIdx];
    int&        waveCount    = m_WaveCount[playerIdx];
#if defined(__bada__)
    float& delay = *(float*)((uint8_t*)this + 0x23c + playerIdx * 4);
    float& wait  = *(float*)((uint8_t*)this + 0x240 + playerIdx * 4);
#else
    float& delay = m_NextWaveDelay_P0;     // SP only (SSM would need array)
    float& wait  = m_NextWaveDelay_P1;     // SP only (SSM would need array)
#endif
    // No Game guard: v1.6.1 WaveManager::GetNextWave @0x0012573c reaches game_work
    // through the GOT (ldr r7,[r6,r3] @0x00125760) and derefs pM_SaveData unguarded.

    // ASM-spec v1.6.1 WaveManager::GetNextWave @ 0x0012573c (head, before wave-select logic):
    //   AchievementManager* am = AchievementManager::GetInstance();
    //   game_work.m_SaveData->UnlockTotals();                 // FruitSaveData::UnlockTotals
    //   int score = GetCurrentScore(0);
    //   am->UnlockScoreAchievement(score);
    //   am->UnlockTotalFruitAchievement((int)(intptr_t)game_work.m_pLastScoredSaveEntry);
    AchievementManager* am = AchievementManager::GetInstance();
    // v1.6.1 GetNextWave @0x0012573c: `ldr r0,[r7,#0x50]` @0x00125768 feeds
    // FruitSaveData::UnlockTotals @0x0012576c with no cmp between.
    game_work.m_SaveData->UnlockTotals();
    int liveScore = GetCurrentScore(0);
    am->UnlockScoreAchievement(liveScore);
    am->UnlockTotalFruitAchievement((int)(intptr_t)game_work.m_pLastScoredSaveEntry);

    waveCount++;
    LOG_DEBUG("WaveManager", "GetNextWave(p=%d) waveCount=%d mode=%d waveInfos=%zu",
              playerIdx, waveCount, (int)game_work.gameMode,
              m_WaveInfo[game_work.gameMode].size());

    // Speed ramp: increment revisit counter on previously-visited wave.
    if (waveCount > 1 && pCurrentWave)
        pCurrentWave->m_RevisitCounter += 1.0f;

    // Wave queue path (survival/combo — null in normal play).
    if (m_pWaveQue) {
        // TODO: queue path not ported.
        return;
    }

    // Score-based selection.
    int gm = game_work.gameMode;
    int totalWeight = 0;
    int matchCount = 0;
    static const int MAX_CANDIDATES = 20;
    WAVE_INFO* candidates[MAX_CANDIDATES];

    // ASM-spec v1.6.1 WaveManager::GetNextWave @0x0012573c: capture the OUTGOING wave's
    // exclusive tag before pCurrentWave is overwritten below -- the candidate filter
    // compares each candidate's tag against this, not against the freshly-picked wave.
    ExclusiveTag* currentWaveTag = pCurrentWave ? pCurrentWave->m_ExclusiveTag : nullptr;

    // ASM-spec v1.6.1 WaveManager::GetNextWave @0x0012573c -- covers this seed (@0x00125884),
    // the regrowth rate in the match loop and the m_CurrentChance=0 write (both @0x00125790):
    //   seed m_pCurrentWave[mode] = m_WaveInfo[mode].front() UNCONDITIONALLY before the
    //   match loop, so a no-match (e.g. waveCount==0 right after Reset) never leaves it
    //   stale. The per-match assignment below only refines this.
    pCurrentWave = m_WaveInfo[gm].front();

    for (std::vector<WAVE_INFO*>::iterator wit = m_WaveInfo[gm].begin();
         wit != m_WaveInfo[gm].end(); ++wit) {
        WAVE_INFO* wi = *wit;
        // Regrowth: grow m_CurrentChance toward m_Chance.
        // The growth rate reads the RUNNING regrowth m_CurrentRegrowth (+0x48), NOT m_ChanceRegrowth (+0x44).
        if (wi->m_CurrentRegrowth > 0.0f && wi->m_CurrentChance < wi->m_Chance) {
            float growth = (float)wi->m_Chance * wi->m_CurrentRegrowth;
            if (growth < 1.0f) growth = 1.0f;
            wi->m_CurrentChance = std::min(wi->m_Chance, (int)(wi->m_CurrentChance + growth));
        }

        // Check wave range using m_ScoreThreshold (waveNo) and m_EndScore (until).
        bool inRange = (wi->m_ScoreThreshold <= waveCount) &&
                       (waveCount <= wi->m_EndScore || wi->m_EndScore == -2);
        if (!inRange) continue;

        // ASM-spec (was ASM-verified; not checkable by markers.py): 2026-07-08 v1.6.1 WaveManager::GetNextWave ExclusiveTag filter @0x001258f4..0x0012592c (asm-inspector)
        // ASM-spec v1.6.1 WaveManager::GetNextWave @0x0012573c (candidate filter 0x001258f4-2c;
        // comparator 0x00108150 is an unresolved ARM veneer). Defunct on shipped data (see
        // CompareExclusiveTag) -- always matches, kept for candidate-filter parity.
        if (CompareExclusiveTag(currentWaveTag, wi->m_ExclusiveTag) != 0) continue;

        if (matchCount == 0)
            pCurrentWave = wi;
        if (matchCount < MAX_CANDIDATES)
            candidates[matchCount++] = wi;
        totalWeight += wi->m_CurrentChance;
    }

    // Weighted random selection among candidates.
    if (matchCount > 1 && totalWeight > 0) {
        uint32_t roll = m_Random.Rand32((uint32_t)(totalWeight * 10));
        int cumulative = 0;
        for (int i = 0; i < matchCount; ++i) {
            cumulative += candidates[i]->m_CurrentChance * 10;
            if (roll < (uint32_t)cumulative) {
                pCurrentWave = candidates[i];
                break;
            }
        }
    }

    WAVE_INFO* wave = pCurrentWave;
    LOG_DEBUG("WaveManager", "GetNextWave: matchCount=%d totalWeight=%d picked=%p (waveNo=%d, spawners=%d)",
              matchCount, totalWeight, (void*)wave,
              wave ? wave->m_ScoreThreshold : -999,
              wave ? wave->m_SpawnerCount : -1);
    if (!wave) return;

    // Zero the selected wave's running chance (regrowth restores it over later picks).
    // The binary writes +0x40 (m_CurrentChance) = 0 outright, not a decrement -- decrementing
    // let the same wave keep winning and starved the others.
    wave->m_CurrentChance = 0;

    // Build ChooseFrom fruit queue if wave has one (m_SpecialFruits at +0x54).
    if (!wave->m_SpecialFruits.empty()) {
        int queueSize = (int)wave->m_SpecialFruits.size();
        if (queueSize > 32) queueSize = 32;
        m_RecentFruitCount[0] = queueSize;
        (void)playerIdx;  // SP only uses [0]
        for (int i = 0; i < queueSize; ++i) {
            const std::string& tn = wave->m_SpecialFruits[i];
            int ft;
            if (tn == "random")
                ft = Fruit::RandomFruit(false);
            else
                ft = Fruit::FruitType(tn.c_str(), false);
            m_FruitQueue[i] = ft;
        }
    }

    // Set wave timing (m_WaveDt at +0x10, m_WaveDtInc at +0x14, m_WaveDtSpInc at +0x18).
    (void)(wave->m_WaveDt + wave->m_WaveDtInc * wave->m_RevisitCounter);  // consumed by GetWavedt

    // v1.6.1 binary @ 0x001251cc / 0x00125210 (re-analyst):
    //   WAVE_INFO+0x20 (m_NextWaveDelay, XML "delay") -> delay slot (pre-spawn timer)
    //   WAVE_INFO+0x28 (m_NextWaveWait,  XML "wait")  -> wait slot (wave-end gate)
    if (wave->m_NextWaveDelay > 0.0f) {
        float d = wave->m_NextWaveDelay + wave->m_NextWaveDelayInc * wave->m_RevisitCounter;
        if (d < 0.05f) d = 0.05f;
        delay = d;
    } else {
        delay = 0.0f;          // DAT_00125328
    }
    {
        float w  = wave->m_NextWaveWait;
        float spinc = wave->m_NextWaveWaitSpInc;
        if (spinc != 0.0f) {
            float w2 = w + spinc * m_ComboSpeed;  // +0x58: displayed speed (P0); v1.6.1 @0x00123050
            if (w2 < 0.05f) w2 = 0.05f;
            w = w2;
        }
        wait = w;
    }

    // Reset all spawners in this wave.
    for (int i = 0; i < wave->m_SpawnerCount; ++i)
        wave->m_pSpawners[i].Reset(wave->m_RevisitCounter);

    FN_TRACE("wave", "n=%d mode=%d from=%d until=%d spawners=%d delay=%.3f wait=%.3f",
             waveCount, gm, wave->m_ScoreThreshold, wave->m_EndScore,
             wave->m_SpawnerCount, delay, wait);

    // v1.6.1 WaveManager::GetNextWave @0x0012573c (tail): per-wave reset of each
    // probability-override's budget counter + age-out of timed overrides.
    // Without this, freeze/frenzy/scorex2 OverideProbability (perWave=1) is consumed
    // after one banana spawn and m_Counter (1) >= m_PerWave (1) gates it off forever.
    // Static arcade overrides have m_SelectedType=-1 (< 1), so only the m_Counter=0
    // branch runs for them; the erase branch handles timed (countdown) overrides only.
    {
        std::vector<PROBABILITY_OVERIDE>& ov = m_ProbabilityOverride[gm];
        for (std::vector<PROBABILITY_OVERIDE>::iterator it = ov.begin(); it != ov.end(); ) {
            if (it->m_SelectedType < 1 || wave == nullptr || (--it->m_SelectedType != 0)) {
                it->m_Counter = 0;
                ++it;
            } else {
                it = ov.erase(it);
            }
        }
    }

    // Multiplayer sync (not ported).
    // if (IsMultiplayer()) SendWaveSyncPacket();
}

// ----------------------------------------------------------------------------
// SetCurrentWave — per wave-system-impl.md §3
// ----------------------------------------------------------------------------

void WaveManager::SetCurrentWave(int waveNo, float aDelay, int playerIdx) {
    // v1.6.1 SetCurrentWave @0x00125d1c:
    //   add r5,r2,#0x8e ; str r6,[r4,r5,lsl #2]   -> m_WaveCount[playerIdx] (+0x238+p*4)
    //   add r4,r4,r5,lsl #2 ; vldr/vstr [r4,#0x4] -> delay                  (+0x23c+p*4)
    int& count = m_WaveCount[playerIdx];
#if defined(__bada__)
    // No array form for the delay slot -- keep the binary's +0x23c+p*4 addressing.
    float& delay = *(float*)((uint8_t*)this + 0x23c + playerIdx * 4);
#else
    float& delay = m_NextWaveDelay_P0;     // SP only
#endif
    ClearUnspawned();
    count = waveNo - 1;
    GetNextWave(0);  // binary always calls GetNextWave with playerIdx=0

    // v1.6.1 binary: delay slot at this+0x23c+playerIdx*4 += aDelay, clamped >= 0
    float v = delay + aDelay;
    if (v < 0.0f) v = 0.0f;
    delay = v;
}

void WaveManager::SetupWaveQue() {
    // Deferred: WaveManager::SetupWaveQue (v1.6.1 @0x00123458) is only used in
    // survival/combo modes. In v1.6.1 it has ZERO xrefs — exported symbol only, no
    // bl and no data reference — so nothing in the shipped image builds a wave que;
    // m_pWaveQue stays null in Classic/Arcade/Zen and GetNextWave's early-out
    // handles that. It is the sole caller of WaveQue::AddWave @0x0012d014 (6 call
    // sites), which is therefore also dead in v1.6.1. Re-open if Combo mode is
    // ported (combowavelist.xml / survivalwavelist.xml do ship).
}

// ----------------------------------------------------------------------------
// ClearUnspawned — per wave-system-impl.md §5
// ----------------------------------------------------------------------------

void WaveManager::ClearUnspawned() {
    Fruit::ClearUnspawned(false);
    Bomb::ClearUnspawned();
}

// ----------------------------------------------------------------------------
// IsWaveProcessing — per wave-system-impl.md §4
// ----------------------------------------------------------------------------

// ASM-spec v1.6.1 WaveManager::IsWaveProcessing @0x00123294: (was ASM-verified; not confirmed by the asm-verify sweep)
// Updated 2026-05-22: restored the entry-flag gate (was incorrectly removed
// as "invented" -- the binary genuinely has `ldrb r3,[r4,#0x244+p]; cbz r3, ...`
// at 0x00122a48). Flag is set by Reset (m_WaveActive = 1 for player 0) and
// by UpdateWave's per-spawn loop (`m_WaveActive = 1` after each
// SpawnFruit/SpawnBomb). Flag is cleared by IsWaveProcessing tail when
// "nothing left to wait for". This stateful counter lets IsWaveProcessing
// return false immediately on the frame AFTER the last entity drained,
// matching binary semantics that prevent the tight GetNextWave loop.
bool WaveManager::IsWaveProcessing(int playerIdx) {
    // Entry-flag gate (binary @ 0x00122a48). If the per-player wave-active
    // flag is 0, no wave activity is in progress for this player -- return
    // false without checking entities or clearing the flag.
    if ((&m_WaveActive)[playerIdx] == 0) return false;

    WAVE_INFO* w = m_pCurrentWave[playerIdx];

    if (playerIdx == 0) {
        Mortar::ActorManager* am = Mortar::ActorManager::GetInstance();
        bool checkedShortPath = false;
        if (w) {
            if (w->m_bWaitForProcessing == 0) {
                checkedShortPath = true;
            } else if (w->m_bWaitForEntities == 0) {
                if (Fruit::GetNumActiveForPlayer(-1, false) >= 1) return true;
                // Fix 5 (binary @ 0x00122a76): arg2=false, NOT true. Port was over-counting bombs.
                if (Bomb::GetNumActiveForPlayer(-1, false) >= 1) return true;
                checkedShortPath = true;
            }
        }
        if (!checkedShortPath) {
            if (am && am->GetNumEntities(0) != 0) return true;
            if (am && am->GetNumEntities(1) != 0) return true;
        }
        (&m_WaveActive)[0] = 0;
        return false;
    } else {
        if (Fruit::GetNumActiveForPlayer(playerIdx, true) >= 1) return true;
        if (Bomb::GetNumActiveForPlayer(playerIdx, true) >= 1) return true;
        (&m_WaveActive)[playerIdx] = 0;
        return false;
    }
}

// ----------------------------------------------------------------------------
// SpawnFruit — v1.6.1 WaveManager::SpawnFruit @0x00124298
// ----------------------------------------------------------------------------

Mortar::Entity* WaveManager::SpawnFruit(long count, long fruitType, SPAWNER_INFO* info, int playerIdx) {
    // Binary @0x001242a8: `count` is only a >=1 guard -- exactly ONE fruit spawns per
    // call (no loop, pos.z=0 @0x00124510). The multiplier-cascade caller passes cnt-1
    // and still gets a single fruit.
    if (count < 1) return NULL;

    float minAngle = info ? info->m_HorizMin : -1.0f;
    float maxAngle = info ? info->m_HorizMax :  1.0f;

    // DIFFERS: opt-in widescreen (Layout::HalfWidth); faithful 240 under __bada__ --
    // fruit throw-arc + side-spawn edge constants below scale by k so the field fills
    // the wider ortho instead of leaving dead edges. k==1.0f (identity) when the
    // layout is not wide, so the math below is unchanged from the original in that case.
#ifdef __bada__
    const float k = 1.0f;
#else
    const float k = Layout::HalfWidth() / 240.0f;
#endif

    // Stage 1: degree baseline (-150.0 / +150.0).
    float baseRange = (-150.0f * k) * minAngle + (150.0f * k) * maxAngle;
    uint32_t roll1 = (baseRange > 0.0f) ? m_Random.Rand32((uint32_t)baseRange) : 0;
    int iBase = (int)((float)roll1 + minAngle * (150.0f * k));

    // Stage 2: parabolic spread. spread = 20 for BOTTOM/TOP (spawner==0 or type<2), 12 for LEFT/RIGHT.
    float spread = (info && (uint8_t)info->m_SpawnType >= 2) ? 12.0f : 20.0f;
    float r      = m_Random.RandF(1.0f);
    float halfR  = (r < 0.5f) ? r : (1.0f - r);
    float sign   = (r < 0.5f) ? -1.0f : 1.0f;
    int center   = (int)(((float)iBase / (-150.0f * k)) * spread * 0.5f);
    int off      = (int)(spread * (halfR * halfR * -2.0f + 0.5f) * sign);
    uint16_t angle = (uint16_t)(((short)(center + off)) * 0xb6);   // 0xb6 = 182

    float speed = m_Random.RandF(1.5f) + 9.5f;   // 9.5..11.0
    float sin_a = SinIdx(angle);
    float cos_a = CosIdx(angle);

    float velMultX = info ? info->m_VelXScale : 1.0f;
    float velMultY = info ? info->m_VelYScale : 1.0f;
    // The 1.075f boost is on the VERTICAL (cos -> vel.y) component.
    // DIFFERS: opt-in widescreen -- horizontal launch velocity scales by the same k as
    // the widened spawn-X field so throw arcs span the wider ortho proportionally
    // instead of under-arcing into the new dead space. velY (arc height) is untouched.
    // k==1.0f under __bada__, so this is identity there.
    float velX = sin_a * speed * velMultX * k;
    float velY = cos_a * speed * 1.075f * velMultY;

    SpawnPlacement spawnType = info ? info->m_SpawnType : PLACEMENT_BOTTOM;

    // Post-Init launch direction (binary local_74). Applied after Init as
    // pos += throwDir * (scale.y * 100). BOTTOM:-UnitY, TOP:+UnitY, LEFT:-UnitX, RIGHT:+UnitX.
    _Vector3<float> throwDir(0.0f, -1.0f, 0.0f);   // BOTTOM default = -UnitY
    float posX = (float)iBase;
    float posY = -160.0f;               // off-screen below (binary default arm iVar3=-0xa0)

    switch (spawnType) {
    case PLACEMENT_BOTTOM:
    default:
        break;
    case PLACEMENT_TOP:
        // Binary @0x0012449c: sign vector (-1,-1,-1) negates pos+vel; throwDir=+UnitY; velY halved.
        posX = -(float)iBase;
        posY = 160.0f;                  // -(-160)
        velX = -velX;
        velY = -(velY * 0.5f);
        throwDir = _Vector3<float>(0.0f, 1.0f, 0.0f);   // +UnitY
        break;
    case PLACEMENT_RANDOM_SIDE: {
        bool goLeft = (m_Random.Rand32(2) == 0);
        spawnType = goLeft ? PLACEMENT_LEFT : PLACEMENT_RIGHT;
    }   /* fall through */
    case PLACEMENT_LEFT:
    case PLACEMENT_RIGHT: {
        // Binary @0x0012456c: velocity sources swapped between axes, then LEFT/RIGHT sign applied.
        //   pos.x = (int)(240 * sign);              pos.y = (int)(iBase * 320 / 480)
        //   vel.x = velY_pre * -0.75 * sign;        vel.y = velX_pre + speed*gravY*-0.65
        //   sign  = -1 for LEFT (throwDir -UnitX), +1 for RIGHT (throwDir +UnitX)
        float gravY = info ? info->m_Gravity_y : 0.0f;
        float signX = (spawnType == PLACEMENT_LEFT) ? -1.0f : 1.0f;
        // DIFFERS: opt-in widescreen (Layout::HalfWidth); faithful 240 under __bada__.
        posX = (float)((long)((240.0f * k) * signX));
        posY = (float)((long)(((float)iBase * 320.0f) / 480.0f));
        float newVelX = velY * (-0.75f) * signX;
        float newVelY = velX + speed * gravY * (-0.65f);
        velX = newVelX;
        velY = newVelY;
        throwDir = (spawnType == PLACEMENT_LEFT) ? _Vector3<float>(-1.0f, 0.0f, 0.0f)
                                                 : _Vector3<float>( 1.0f, 0.0f, 0.0f);
        break;
    }
    }

    float zOffset = info ? info->m_SpawnTimer : 0.0f;   // +0x5c

    Mortar::ActorManager* am = Mortar::ActorManager::GetInstance();
    if (!am) return NULL;
    Mortar::Entity* e = am->Add(0, true);
    if (!e) {
        LOG_WARN("WAVE/SpawnFruit", "ActorManager::Add returned null");
        return NULL;
    }
    Fruit* f = static_cast<Fruit*>(e);
    f->pos = _Vector3<float>(posX, posY, 0.0f);   // binary z literal = 0 @0x00124510
    f->vel = _Vector3<float>(velX, velY, 0.0f);
    f->Init(nullptr, (long)fruitType, nullptr);
    // DIFFERS: original = X, using Y because v1.6.1 @0x00124298 only writes the player
    // index in the online-MP branch via SetForPlayer(newFruit, 0). For SSM (same-screen
    // split-touch), per-fruit attribution is required by AddShadow / KillFruit ->
    // MissControl::MakeDisappear, so the port wires it from the spawn parameter.
    f->m_PlayerIdx = playerIdx;
    f->m_TimeScale = info ? info->m_TimeScale : 1.0f;   // spawner+0x14 (binary sets 1.0 when info==0)

    // Post-Init gravity from spawner Vec3: m_Gravity = spawnerGrav * (-m_Gravity.y).
    if (info) {
        float negGravY = -f->m_Gravity.y;
        f->m_Gravity = _Vector3<float>(info->m_Gravity_x * negGravY,
                                       info->m_Gravity_y * negGravY,
                                       info->m_Gravity_z * negGravY);
        // +/-0.01 nudge for side-spawned fruit (WaveManager::SpawnFruit gravity arm @0x00124298).
        if (spawnType == PLACEMENT_LEFT)  f->m_Gravity.x += 0.01f;
        else if (spawnType == PLACEMENT_RIGHT) f->m_Gravity.x -= 0.01f;
    }

    // Launch offset (binary @0x00124714): pos += throwDir * (scale.y * 100), literal @0x00124518.
    f->pos += throwDir * (f->scale.y * 100.0f);

    LOG_VERBOSE("Spawn", "fruit type=%ld pos=(%.1f,%.1f) vel=(%.2f,%.2f) place=%d",
                fruitType, posX, posY, velX, velY, (int)spawnType);

    // Chuck skipped when spawner is idle (m_SpawnTimer <= -10). Binary @0x00124754.
    if (zOffset > -10.0f) {
        float chuckDelay = (zOffset >= 0.0f) ? zOffset + 0.21f : 0.21f;
        f->Chuck(chuckDelay);
    }
    FN_TRACE("spawn", "kind=fruit type=%s pos=(%.3f,%.3f,%.3f) vel=(%.3f,%.3f) place=%d",
             Fruit::FruitTypeName(fruitType), f->pos.x, f->pos.y, f->pos.z,
             f->vel.x, f->vel.y, (int)spawnType);
    return e;
}

// ----------------------------------------------------------------------------
// SpawnBomb — v1.6.1 WaveManager::SpawnBomb @0x001247c4
// ----------------------------------------------------------------------------

void WaveManager::SpawnBomb(long count, SPAWNER_INFO* spawner, int playerIdx) {
    Mortar::ActorManager* am = Mortar::ActorManager::GetInstance();
    if (!am) return;

    for (long i = 1; i <= count; ++i) {
        float minAngle, maxAngle;
        if (spawner == nullptr) { minAngle = -1.0f; maxAngle = 1.0f; }
        else                    { minAngle = spawner->m_HorizMin; maxAngle = spawner->m_HorizMax; }

        // DIFFERS: opt-in widescreen (Layout::HalfWidth); faithful 240 under __bada__ --
        // k==1.0f (identity) when the layout is not wide.
#ifdef __bada__
        const float k = 1.0f;
#else
        const float k = Layout::HalfWidth() / 240.0f;
#endif

        float range = minAngle * (-150.0f * k) + maxAngle * (150.0f * k);
        uint32_t r1 = (range > 0.0f) ? m_Random.Rand32((uint32_t)range) : 0;
        int baseDeg = (int)((float)r1 + minAngle * (150.0f * k));

        float spread = (spawner == nullptr || spawner->m_SpawnType < 2) ? 20.0f : 12.0f;
        long center  = (long)(((float)baseDeg / (-300.0f * k)) * spread * 0.5f);
        long lo      = (long)((float)center + spread * -0.5f);
        long hi      = (long)((float)center + spread *  0.5f);
        long rng2    = (hi > lo) ? (long)m_Random.Rand32((uint32_t)(hi - lo)) : 0;
        uint16_t angle = (uint16_t)((short)(lo + rng2) * 0xb6);  // 0xb6 = 182

        float speed = m_Random.RandF(1.5f) + 9.5f;
        float sin_a = SinIdx(angle);
        float cos_a = CosIdx(angle);
        float velMultX = (spawner == nullptr) ? 1.0f : spawner->m_VelXScale;
        float velMultY = (spawner == nullptr) ? 1.0f : spawner->m_VelYScale;
        float zOffset  = (spawner == nullptr) ? 0.0f : spawner->m_SpawnTimer;

        // The 1.075f boost is on the VERTICAL (cos -> vel.y) component.
        // DIFFERS: opt-in widescreen -- horizontal launch velocity scales by the same k
        // as the widened spawn-X field so bomb arcs match SpawnFruit's wider spread.
        // k==1.0f under __bada__, so this is identity there.
        float velX = sin_a * speed * velMultX * k;
        float velY = cos_a * speed * 1.075f * velMultY;

        // Spawn position (BOTTOM default). Binary @0x001247c4 default arm: iVar11 = -0xa0
        // (posY base = -160, off-screen below the visible y=0..-160 strip); the post-Init
        // pos.y += -100*scale.y nudge then places it at y~-260 (rising into view).
        float spawnX = (float)baseDeg;
        float spawnY = -160.0f;
        float spawnZ = (float)i * 32.0f;   // z stride = i*32 (binary iVar8*32)

        if (spawner != nullptr) {
            SpawnPlacement st = spawner->m_SpawnType;
            if (st == PLACEMENT_RANDOM_SIDE)
                st = (m_Random.Rand32(2) == 0) ? PLACEMENT_LEFT : PLACEMENT_RIGHT;

            switch (st) {
            case PLACEMENT_BOTTOM:
            default:
                break;
            case PLACEMENT_TOP:
                // Binary @0x00124968: sign vector (-1,-1,-1) negates pos+vel; velY halved.
                spawnX = -spawnX;          // -baseDeg
                spawnY = -spawnY;          // -(-160) = +160
                velX   = -velX;
                velY   = -(velY * 0.5f);
                break;
            case PLACEMENT_RIGHT:
            case PLACEMENT_LEFT: {
                // ASM-spec v1.6.1 WaveManager::SpawnBomb @0x00124a18: side-spawn mirrors
                // SpawnFruit -- velocity sources are SWAPPED between axes, then the
                // LEFT/RIGHT sign is applied:
                //   pos.x = (int)(240 * sign);          pos.y = (int)(baseDeg * 320 / 480)
                //   vel.x = velY_pre * -0.75 * sign;    vel.y = velX_pre + speed*gravY*-0.65
                //   sign  = -1 for LEFT, +1 for RIGHT
                float signX = (st == PLACEMENT_LEFT) ? -1.0f : 1.0f;
                // DIFFERS: opt-in widescreen (Layout::HalfWidth); faithful 240 under __bada__.
                spawnX = (float)((long)((240.0f * k) * signX));
                spawnY = (float)((long)(((float)baseDeg * 320.0f) / 480.0f));
                float newVelX = velY * (-0.75f) * signX;
                float newVelY = velX + speed * spawner->m_Gravity_y * (-0.65f);
                velX = newVelX;
                velY = newVelY;
                break;
            }
            case PLACEMENT_RANDOM_SIDE: break;  // handled above
            }
        }

        // Single-player path only (MP defunct/not ported); binary else-arm @0x001247c4.
        Mortar::Entity* e = am->Add(1, true);
        if (!e) continue;
        Bomb* b = static_cast<Bomb*>(e);
        b->pos = _Vector3<float>(spawnX, spawnY, spawnZ);
        b->vel = _Vector3<float>(velX, velY, 0.0f);
        b->Init(nullptr, 0, nullptr);
        // Post-Init launch offset (BOTTOM only, always Y-axis): pos.y += -100 * scale.y.
        b->pos.y += -100.0f * b->scale.y;
        // Chuck skipped when spawner is idle (m_SpawnTimer <= -10). Binary @0x00124754.
        if (zOffset > -10.0f) {
            float chuckDelay = (zOffset >= 0.0f) ? zOffset + 0.21f : 0.21f;
            b->Chuck(chuckDelay);
        }

        // Binary @0x001247c4 tail: if default-spawner bomb and bomb-multiplier
        // powerup active (playerIdx > 0), scale the bomb up.
        if (spawner == nullptr && playerIdx > 0)
            b->MakeFat(false);

        // v1.6.1 WaveManager::SpawnBomb @0x001247c4 tail (0x00124eb8): game_work comes
        // from the GOT and gameMode is read unguarded -- no Game::GetInstance here.
        if (game_work.gameMode == GAME_MODE_ARCADE)
            b->SetForPlayer(1);  // arcade single-player

        FN_TRACE("spawn", "kind=bomb pos=(%.3f,%.3f,%.3f) vel=(%.3f,%.3f)",
                 b->pos.x, b->pos.y, b->pos.z, b->vel.x, b->vel.y);
    }
}

// ----------------------------------------------------------------------------
// Draw
// ----------------------------------------------------------------------------

void WaveManager::Draw(int playerIdx) {
    // Binary @ 0x00122ae8. Delegates to PowerUpManager::Draw for player 0 only.
    if (playerIdx == 0) {
        PowerUpManager::GetInstance()->Draw();
    }
}

// ASM-spec v1.6.1 binary @0x001217d4: (was ASM-verified; not confirmed by the asm-verify sweep)
void WaveManager::DeleteSpeedControl(HUDControl* c) {
    // Binary @ 0x001217d4: ldr from [r0, #0x4] — slot [1] (+0x04), the SpeedControl widget.
    // (Old port comment "slot 0" was the collapse bug; binary checks +0x04, not +0x00.)
    if (m_SpeedControl[1] == c) m_SpeedControl[1] = nullptr;
}

// ----------------------------------------------------------------------------
// Queries
// ----------------------------------------------------------------------------

float WaveManager::GetSpeed(int /*playerIdx*/) {
    // v1.6.1 @0x00122fa0: reads m_ComboSpeed (+0x58) for P0.
    // DIFFERS: v1.6.1 WaveManager::GetSpeed @0x00122fa0 indexes this+off+playerIdx*4, but the combo/speed block is
    // single-player SCALARS (idx=1 aliases the adjacent field, stride 4) -- not a [2] array. Port
    // hardcodes P0 (idx=0); no live caller passes idx=1. Nothing to port. (layout-verified 0x2f0)
    return m_ComboSpeed;  // +0x58
}

float WaveManager::GetWavedt(int playerIdx) {
    // v1.6.1 WaveManager::GetWavedt @0x00123050
    // SpInc term uses m_ComboSpeed (+0x58) for P0.
    WAVE_INFO* w = m_pCurrentWave[playerIdx];
    float waveDt = (w == nullptr)
        ? 1.0f
        : w->m_WaveDt
          + w->m_WaveDtInc * w->m_RevisitCounter
          + w->m_WaveDtSpInc * m_ComboSpeed;  // +0x58 (P0 displayed speed)

    float dtMod = (playerIdx == 0) ? (m_SpeedAccum * m_SpeedScale) : 1.0f;
    float result = waveDt * dtMod * m_ComboSpeedDivisor;
    if (result <= -100.0f) return -100.0f;
    if (result >= 100.0f) return 100.0f;
    return result;
}

// ASM-spec v1.6.1 WaveManager::SetAbsoluteDtMod @0x001bee08: vstr s0,[r0,#0x80] --
// single store to m_ComboSpeedDivisor (+0x80).
void WaveManager::SetAbsoluteDtMod(float v) {
    m_ComboSpeedDivisor = v;
}

float WaveManager::GetCriticalChance(int playerIdx) {
    // v1.6.1 @0x00123174: waveCritChance * m_CritChanceMult (+0x74)
    WAVE_INFO* w = m_pCurrentWave[playerIdx];
    float cc = w ? w->m_CriticalChance : 1.0f;
    return cc * m_CritChanceMult;  // m_CritChanceMult now at +0x74
}

bool WaveManager::CriticalMode(int playerIdx) {
    // ASM-spec v1.6.1 WaveManager::CriticalMode @0x00123194: GetCriticalChance(p) > (float)(Fruit::CRITICAL_CHANCE / 2)
    // (integer div-by-2 BEFORE the float cast; Fruit::CRITICAL_CHANCE @0x002d8d4c, fruitlist.xml
    // <critical chance="50">). NOT a function of RNG state -- port previously compared against the raw LCG word,
    // which made this return true ~50% of frames and bumped trail-emitter blade m_Scale/colour every other tick.
    return GetCriticalChance(playerIdx) > (float)(Fruit::CRITICAL_CHANCE / 2);
}

float WaveManager::GetComboBonusProgression(int /*playerIdx*/) {
    // v1.6.1 WaveManager::GetComboBonusProgression @0x00122fb0
    // Reads m_BlitzLevel (+0x60) + clamp(m_ColdTimer/-2.5+1, 0, 1), /6 clamp<=1.
    // DIFFERS: v1.6.1 WaveManager::GetComboBonusProgression @0x00122fb0 indexes this+off+playerIdx*4, but the
    // combo/speed block is single-player SCALARS (idx=1 aliases the adjacent field, stride 4) -- not a [2]
    // array. Port hardcodes P0 (idx=0); no live caller passes idx=1. Nothing to port. (layout-verified 0x2f0)
    float progress = m_ColdTimer / -2.5f + 1.0f;  // m_ColdTimer at +0x64
    if (!(progress >= 0.0f)) progress = 0.0f;  // NaN-safe lower clamp
    if (progress > 1.0f) progress = 1.0f;
    float result = ((float)m_BlitzLevel + progress) / 6.0f;  // m_BlitzLevel at +0x60
    if (result > 1.0f) result = 1.0f;
    return result;
}

PROBABILITY_OVERIDE* WaveManager::GetCurrentOverideList(int playerIdx) {
    // v1.6.1 WaveManager::GetCurrentOverideList @ 0x001231f0. Returns pointer to the vector header at
    // this+0x1fc + gameMode*0xc + playerIdx*0x30 (callers cast to vector<PROBABILITY_OVERIDE>*).
    // Port uses m_ProbabilityOverride[gameMode] directly; playerIdx 0 is the primary slot.
    // Binary is pure address arithmetic -- no Game::GetInstance() guard and no
    // empty()/null early-out (decompile @0x001231f0 is a single return expression).
    // vector::data() already yields nullptr for an empty list, so the dropped
    // .empty() branch was redundant as well as unfaithful.
    (void)playerIdx;  // port has single-player override list only
    return m_ProbabilityOverride[game_work.gameMode].data();
}

// ----------------------------------------------------------------------------
// Mutators
// ----------------------------------------------------------------------------

void WaveManager::AddToSpeedLossTime(float amount, int playerIdx) {
    // Binary @ 0x00123018. Clamps DOWN to 1.0 -- speed-loss accumulator cannot exceed 1.0.
    // DIFFERS: v1.6.1 WaveManager::AddToSpeedLossTime @0x00123018 indexes this+off+playerIdx*4, but the
    // combo/speed block is single-player SCALARS (idx=1 aliases the adjacent field, stride 4) -- not a [2]
    // array. Port hardcodes P0 (idx=0); no live caller passes idx=1. Nothing to port. (layout-verified 0x2f0)
    (void)playerIdx;
    if (m_ComboTimer > 0.0f) {
        float v = m_ComboTimer + amount;
        if (v > 1.0f) v = 1.0f;  // caps at maximum 1.0f (binary: vcmpe s0,s15; it pl; vmovpl s0,s15)
        m_ComboTimer = v;
    }
}

void WaveManager::ResetSpeed(int playerIdx) {
    // Binary @ 0x001237f4. Re-verified 2026-05-22 (asm-inspector): clears
    // both the int blitz-level AND the float cold-timer (binary writes
    // separate stores: `mov r1,#0; str.w r1, [r2,#0x4]` for the int and
    // `vmov r1,s15; str.w r1, [r6,r5,lsl#0x2]` with s15=0.0f for the float).
    // DIFFERS: v1.6.1 WaveManager::ResetSpeed @0x001237f4 indexes this+off+playerIdx*4, but the combo/speed
    // block is single-player SCALARS (idx=1 aliases the adjacent field, stride 4) -- not a [2] array. Port
    // hardcodes P0 (idx=0); no live caller passes idx=1. Nothing to port. (layout-verified 0x2f0)
    (void)playerIdx;
    m_TargetComboSpeed = 0.0f;  // +0x5c
    m_ComboSpeed       = 0.0f;  // +0x58
    m_ComboTimer       = 0.0f;  // +0x50

    // Lazy-init "blitz_bonus" hash and clear total.
    static uint32_t s_blitzBonusHash = 0;
    if (s_blitzBonusHash == 0)
        s_blitzBonusHash = StringHash("blitz_bonus");
    // v1.6.1 WaveManager::ResetSpeed @0x001237f4 (0x0012387c): loads game_work from the
    // GOT, then ldr r0,[r3,#0x50] (pM_SaveData) -> ClearTotal with no null test on either.
    game_work.m_SaveData->ClearTotal(s_blitzBonusHash);

    m_BlitzLevel = 0;   // +0x60
    m_ColdTimer  = 0.0f;  // +0x64

    // ASM-spec v1.6.1 WaveManager::ResetSpeed @0x001237f4
    // Binary @ 0x001237f4: ldr from [r0, #0x4] -> slot [1] (+0x04), the SpeedControl widget.
    HUDControl3d* sc = m_SpeedControl[1];
    if (sc) {
        SpeedControl* spc = static_cast<SpeedControl*>(sc);
        spc->m_Speed          = 0.0f;
        spc->m_DisplayedSpeed = 0.0f;
    }
}

// Binary g_BlitzSfxTable @ 0x001e87d8. 6 entries indexed by clamp(level, 1, 6) - 1.
static const char* const k_BlitzSfx[6] = {
    "combo-blitz-1", "combo-blitz-2", "combo-blitz-3",
    "combo-blitz-4", "combo-blitz-5", "combo-blitz-6",
};

void WaveManager::AddSpeed(float amount, int playerIdx) {
    // v1.6.1 WaveManager::AddSpeed @0x00124f48
    // Re-verified 2026-05-22 (asm-inspector): the cold-start gate / timer-
    // countdown logic operates on the FLOAT m_ColdTimer field at +0x64
    // (vldr.32 / vcmpe / vsub / vmov.f32 #3.0 / vstr.32). The int
    // m_BlitzLevel field at +0x60 only holds the AddToTotal()-returned
    // level counter (1..6+) used to drive score and SFX selection.
    // DIFFERS: v1.6.1 WaveManager::AddSpeed @0x00124f48 indexes this+off+playerIdx*4, but the combo/speed
    // block is single-player SCALARS (idx=1 aliases the adjacent field, stride 4) -- not a [2] array. Port
    // hardcodes P0 (idx=0); no live caller passes idx=1. Nothing to port. (layout-verified 0x2f0)
    (void)playerIdx;

    // Accumulate m_TargetComboSpeed (+0x5c), clamp [0, 14].
    const float oldSpeed = m_TargetComboSpeed;
    float v = oldSpeed + amount;
    if (v <= 0.0f)       v = 0.0f;
    else if (v >= 14.0f) v = 14.0f;
    m_TargetComboSpeed = v;

    if (amount <= 0.0f) return;

    LOG_INFO("BLITZ", "AddSpeed p=%d amount=%.3f speed=%.3f->%.3f coldTimer=%.3f level=%d",
             playerIdx, amount, oldSpeed, m_TargetComboSpeed,
             m_ColdTimer, m_BlitzLevel);

    static uint32_t s_blitzBonusHash = 0;
    if (!s_blitzBonusHash) s_blitzBonusHash = StringHash("blitz_bonus");

    // On amount>0 set m_ComboTimer (+0x50) to 1.
    m_ComboTimer = 1.0f;

    // v1.6.1 WaveManager::AddSpeed @0x00124f48: the whole blitz block has exactly four
    // gates and none of them is a pointer test --
    //   amount > 0            `vcmpe.f32 s16,#0 ; ble 0x001253b4` @0x00124f94
    //   m_ColdTimer <= 0      `vcmpe.f32 s15,#0 ; ble 0x0012517c` @0x00125018
    //   cold-start only       `vcmpe.f32 s14,s15(2.9) ; ble`      @0x00125188
    //   continuation only     `vcmpe.f32 s16,#0 ; bhi`            @0x00125028
    // Every m_SaveData use is an untested `ldr rN,[gw,#0x50]` (0x0012505c, 0x001251b4,
    // 0x001251d4, and twice in the best_blitz tail 0x00125368-0x001253b0), and both
    // SFXPlay calls read an untested +0x18c (0x001250c0, 0x0012527c).
    FruitSaveData* sd = game_work.m_SaveData;

    if (m_ColdTimer <= 0.0f) {
        // Cold-start path (v1.6.1 AddSpeed @0x00124f48, block 0x0012517c-0x001252e0).
        if (m_TargetComboSpeed > 2.9f) {    // vcmpe.f32 s14,s15 @0x00125188
            // The binary writes m_ColdTimer at 0x001251a8, BEFORE it touches the save
            // at all -- the old `if (sd)` wrapper made both this and m_BlitzLevel
            // conditional on state the binary never inspects.
            m_ColdTimer = 3.0f;  // vstr.32 s15,[r3,#0x4] @0x001251a8 (3.0f)
            sd->ClearTotal(s_blitzBonusHash);                                    // 0x001251b8
            int newCount = sd->AddToTotal("blitz_bonus", s_blitzBonusHash, 1, false, false); // 0x001251d8
            m_BlitzLevel = newCount;
            AddToCurrentScore(5, playerIdx, false, false);
            // ASM-spec v1.6.1 WaveManager::AddSpeed @0x00124f48 (cold-start tier @0x0012526c).
            // Cold-start branch hashes the literal "blitz_1" (rodata @ 0x001ba773).
            static uint32_t s_blitz1Hash = 0;
            if (!s_blitz1Hash) s_blitz1Hash = StringHash("blitz_1");
            PowerUpManager::GetInstance()->ActivateScreenEffect(s_blitz1Hash);
            game_work.mGameSound->SFXPlay("combo-blitz-1", 1.0f, 1.0f);          // 0x001252ac
            LOG_INFO("BLITZ", "  COLD-START FIRE p=%d level=%d +5 score, combo-blitz-1 SFX, blitz_1 effect",
                     playerIdx, newCount);
        } else {
            LOG_INFO("BLITZ", "  cold-start: speed=%.3f <= 2.9, no fire yet (need %.3f more)",
                     m_TargetComboSpeed, 2.9f - m_TargetComboSpeed);
        }
    } else {
        // Combo continuation path (v1.6.1 AddSpeed @0x00124f48, block
        // 0x00125024-0x00125178). Binary subtracts the FLOAT amount from the
        // cold-timer (vsub.f32), then gates on `vcmpe.f32 s16,#0 ; bhi` @0x00125028.
        const float oldTimer = m_ColdTimer;
        m_ColdTimer -= amount;
        if (m_ColdTimer <= 0.0f) {
            int newCount = sd->AddToTotal("blitz_bonus", s_blitzBonusHash, 1, false, false); // 0x00125068
            int level = (newCount < 6) ? newCount : 6;
            m_BlitzLevel = newCount;

            {
                // ASM-spec v1.6.1 WaveManager::AddSpeed @0x00124f48 (continuation tier @0x001250b4).
                // Continuation tier uses format "blitz_%i" (snprintf @0x00125098).
                char buf[16];
                std::snprintf(buf, sizeof(buf), "blitz_%i", level);
                PowerUpManager::GetInstance()->ActivateScreenEffect(StringHash(buf));
            }
            {
                int sfxLevel = newCount;
                if (sfxLevel < 1) sfxLevel = 1;
                if (sfxLevel > 6) sfxLevel = 6;
                game_work.mGameSound->SFXPlay(k_BlitzSfx[sfxLevel - 1], 1.0f, 1.0f);  // 0x00125104
            }

            int clamped = (m_BlitzLevel > 5) ? 6 : m_BlitzLevel;
            AddToCurrentScore(clamped * 5, playerIdx, false, false);
            m_ColdTimer = 3.0f;  // reset timer for next level-up
            LOG_INFO("BLITZ", "  LEVEL-UP FIRE p=%d level=%d (clamped=%d) +%d score, combo-blitz-%d SFX, blitz_%d effect",
                     playerIdx, newCount, clamped, clamped * 5, level, level);
        } else {
            LOG_INFO("BLITZ", "  continuation: timer %.3f->%.3f (need %.3f more drain to fire next tier)",
                     oldTimer, m_ColdTimer, m_ColdTimer);
        }
    }

    // v1.6.1 AddSpeed @0x00124f48: trailing best_blitz update (unconditional when amount>0).
    // Binary: AddToTotal("best_blitz", max(m_BlitzLevel - GetTotal("best_blitz"), 0))
    static uint32_t s_bestBlitzHash = 0;
    if (!s_bestBlitzHash) s_bestBlitzHash = StringHash("best_blitz");
    // Tail at 0x00125368-0x001253b0 derefs +0x50 twice, both untested.
    {
        int existing = sd->GetTotal(s_bestBlitzHash);
        int delta    = m_BlitzLevel - existing;
        if (delta > 0)
            sd->AddToTotal("best_blitz", s_bestBlitzHash, delta, false, false);
    }
}

void WaveManager::RecievedSync(int /*waveIdx*/, float /*score*/) {
    // Binary @ 0x00122af8: per-frame wave-state network sync.
    // Defunct (P2P MP): NetworkManager::SyncWaveState is a no-op stub.
    Mortar::NetworkManager::GetInstance()->SyncWaveState();
}

// ----------------------------------------------------------------------------
// Power-up modifiers
// ----------------------------------------------------------------------------

void WaveManager::BombScale(float mult)          { m_BombChance    *= mult; }   // +0x6c
void WaveManager::BombMultiplyer(float mult)     { m_SpawnLevel    *= mult; }   // +0x68
void WaveManager::FruitMultiplyer(float mult)    { m_FruitChance   *= mult; }   // +0x70
void WaveManager::CriticalChanceMod(float mult)  { m_CritChanceMult *= mult; }  // +0x74

// ----------------------------------------------------------------------------
// Networking stubs
// ----------------------------------------------------------------------------

// Defunct: P2P MP networking pump -- no-op stub; v1.6.1 WaveManager::UpdateNetworking @0x00123108
// (the binary body is `mov r0,#0 ; bx lr` -- it already returns 0 unconditionally).
// MEMBER, not static: UpdateWave @0x00125de8 passes `this` in r0 alongside dt in s0.
int  WaveManager::UpdateNetworking(float /*dt*/, int /*playerIdx*/) { return 0; }
// Defunct: P2P MP wave-sync packet -- no-op stub; v1.6.1 WaveManager::SendWaveSyncPacket @0x00123110
// (the binary body is empty too -- a bare `bx lr`); only the GOT trampoline at 0x00102390 had a body,
// and that calls a NetworkManager fn pointer that's null on Bada.
void WaveManager::SendWaveSyncPacket()                               {}
// Defunct: P2P MP wave-wait indicator -- no-op stub; v1.6.1
// WaveManager::ShouldDisplayNetworkWaitIndicator @0x00123114. The binary reads
// m_SyncLocalReady / m_SyncRemotePending / m_NetTimerA off `this` behind a global MP gate
// (game_work+0x174) that is never set in single-player, so the live result is always false.
// TODO: v1.6.1 0x00123114 (WaveManager::ShouldDisplayNetworkWaitIndicator) -- port the real
// body once the game_work+0x174 MP-enabled global is identified.
bool WaveManager::ShouldDisplayNetworkWaitIndicator()               { return false; }

// Binary @ 0x00121778.
int COIN_CHANCEINATOR::GetCoins() {
    Math::Random& rng = WaveManager::GetInstance()->GetRandom();
    for (int i = 0; i < m_Count; ++i) {
        Entry* e = &m_pEntries[i];
        if (rng.Rand32(e->chance) == 0) {
            if (e->min < e->max)
                return e->min + (int)rng.Rand32((uint32_t)(e->max - e->min));
            return e->min;
        }
    }
    return 0;
}

// v1.6.1 WaveManager::RequestCoins @0x001233b0.
// First: try the global chanceinator via m_pCurrentWave[0]->m_pCoinChance.
// If that yields > 0, done. Else: advance RNG via fallback m_CoinChanceinator[idx].
// The fallback byte index comes from the current game-mode coin-table slot.
void WaveManager::RequestCoins() {
    // ASM-spec v1.6.1 WaveManager::RequestCoins @0x001233b0: a __thiscall MEMBER -- the very
    // first instruction is `ldr r3,[r0,#0x234]` (m_pCurrentWave[0]) and the tail computes
    // `add r0,r5,#0x1e4` off r5 = r0. No WaveManager::GetInstance call anywhere in the body.
    // The binary dereferences m_pCurrentWave[0] UNCONDITIONALLY (ldr r3,[r3,#0x6c]) -- there is
    // no curWave null-check, and no bounds check on the gameMode fallback index either.
    WAVE_INFO* curWave = m_pCurrentWave[0];
    COIN_CHANCEINATOR* primary = static_cast<COIN_CHANCEINATOR*>(curWave->m_pCoinChance);
    if (primary && primary->GetCoins() > 0)
        return;
    // Fallback: RNG-advance only — return value discarded (binary behaviour).
    // coinChance index = game_work.gameMode (uint8 @ +0x04). Per-mode table at
    // WaveManager+0x1e4, stride 8.
    m_CoinChanceinator[game_work.gameMode].GetCoins();
}

// ASM-spec v1.6.1 GetRandomPowerSpawner @0x0012403c
// Function-local static SPAWNER_INFO[3]: centre-bottom, right-side, left-side.
// Lazy-initialised on first call (C++ static guard).
// includeCenter=true: picks from all 3 entries (base=0, range=3).
// includeCenter=false: skips entry 0 (centre), picks from entries 1/2 (base=1, range=2).
SPAWNER_INFO* GetRandomPowerSpawner(bool includeCenter) {
    static bool s_inited = false;
    static SPAWNER_INFO spinfos[3];
    if (!s_inited) {
        s_inited = true;

        // Entry 0: top-drop (PLACEMENT_TOP, binary type 1)
        spinfos[0].m_SpawnType  = PLACEMENT_TOP;
        spinfos[0].m_Gravity_x  = 0.0f;
        spinfos[0].m_Gravity_y  = -1.1f;
        spinfos[0].m_Gravity_z  = 0.0f;
        spinfos[0].m_VelXScale  = 0.6667f;   // 0x3f2a7efa ~ 2/3
        spinfos[0].m_VelYScale  = 0.0f;
        spinfos[0].m_HorizMin   = -0.5f;
        spinfos[0].m_HorizMax   =  0.5f;
        spinfos[0].m_TimeScale  =  0.75f;
        spinfos[0].m_SpawnTimer = -3.0f;     // immediately ready

        // Entry 1: right-side (PLACEMENT_RIGHT)
        // ASM-spec v1.6.1 GetRandomPowerSpawner @0x0012403c: only entry 0 (top/centre)
        // gets m_TimeScale=0.75; side spawners keep the ctor default 1.0.
        spinfos[1].m_SpawnType  = PLACEMENT_RIGHT;
        spinfos[1].m_VelYScale  = 0.75f;
        spinfos[1].m_HorizMin   = -1.0f;
        spinfos[1].m_HorizMax   = -0.5f;
        spinfos[1].m_SpawnTimer = -3.0f;

        // Entry 2: left-side (PLACEMENT_LEFT)
        spinfos[2].m_SpawnType  = PLACEMENT_LEFT;
        spinfos[2].m_VelYScale  = 0.75f;
        spinfos[2].m_HorizMin   = -1.0f;
        spinfos[2].m_HorizMax   = -0.5f;
        spinfos[2].m_SpawnTimer = -3.0f;
    }

    WaveManager* wm = WaveManager::GetInstance();
    uint32_t range = includeCenter ? 3u : 2u;
    uint32_t idx   = wm->m_Random.Rand32(range);
    int base       = includeCenter ? 0 : 1;
    return &spinfos[base + (int)idx];
}

// ASM-spec v1.6.1 ReachedEnd @0x1253c0
// Saves "limitsReached" stat, plays "time-up" SFX, then triggers game over.
void ReachedEnd() {
    // v1.6.1 ReachedEnd @0x001253c0 has ZERO conditional branches -- every `b` in the
    // body is an unconditional fallthrough from an EH landing pad. +0x50 is loaded at
    // 0x001253e4 and used at 0x00125404; +0x18c at 0x00125408 and used at 0x00125444.
    FruitSaveData* sd = game_work.m_SaveData;
    uint32_t h = StringHash("limitsReached");
    sd->AddToTotal("limitsReached", h, 1, true, true);
    game_work.mGameSound->SFXPlay("time-up", 1.0f, 1.0f);
    GameOver(-1, -1.0f, -1);
}
