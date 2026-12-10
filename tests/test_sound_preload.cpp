// PreLoadSound must never make a sound unplayable: on FN_OGG_AUDIO builds (webOS) it
// decodes on a background thread, so a play can arrive while its sound is still
// queued, half decoded, or done but not collected. Runs on the dummy audio driver.
#include "audio/SoundManager.h"
#include "asset/TextureManager.h"
#include "config.h"
#include <SDL.h>
#include <cstdio>

int main(int, char**) {
    if (SDL_Init(SDL_INIT_AUDIO) != 0) { std::printf("FAIL: SDL_Init: %s\n", SDL_GetError()); return 1; }
    Mortar::TextureManager::SetDataDir(FN_DATA_DIR);
    Mortar::SoundManager& sm = Mortar::SoundManager::GetInstance();
    sm.Init();

    // Same list and order as the arcade start, plus a duplicate and a missing file.
    static const char* const kNames[] = {
        "Combo-Blitz-Backing-Light", "Combo-Blitz-Backing", "Combo-Blitz-Backing",
        "combo-blitz-1", "combo-blitz-2", "Bonus-Banana-Freeze", "Bonus-Banana-Frenzy",
        "Bonus-Banana-X2", "no-such-sound",
    };
    const int kCount = (int)(sizeof(kNames) / sizeof(kNames[0]));
    for (int i = 0; i < kCount; ++i) sm.PreLoadSound(kNames[i]);

    int failures = 0;
    for (int i = kCount - 1; i >= 0; --i) {          // last first: still queued
        const bool want = i != kCount - 1;
        const uint32_t h = sm.SFXPlay(kNames[i], nullptr);
        if ((h != 0) != want) { std::printf("FAIL: SFXPlay(%s) = %u\n", kNames[i], h); ++failures; }
        sm.SFXStop(h);
        if (i == 4) SDL_Delay(200);                  // the rest: decoded, not collected
    }
    sm.SongPlay("Music-menu");
    sm.SongStop();
    for (int i = 0; i < kCount; ++i) sm.PreLoadSound(kNames[i]);   // exit with work queued
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
