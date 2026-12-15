// MixVoiceChunked (SoundManager.h) must be bit-identical to the original
// per-sample mix loop. Header-only: no SDL, no audio device.
#include "audio/SoundManager.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL: %s (line %d)\n", #cond, __LINE__); std::exit(1); } } while(0)

using namespace Mortar;

// Reference copy of the original per-sample loop.
static void RefMix(Voice& v, int nSamples, int mixSamples, float voiceVol, int32_t* accum) {
    int16_t* src = v.buf->samples;
    int total    = v.buf->sampleCount;
    for (int s = 0; s < nSamples; ) {
        if (v.cursor >= total) {
            if (v.buf->loop) {
                v.cursor = v.buf->loopStart;
            } else {
                v.id = 0;
                v.playing = false;
                break;
            }
        }
        if (voiceVol > 0.0f && s < mixSamples) {
            accum[s] += (int32_t)((float)src[v.cursor] * voiceVol);
        }
        v.cursor++;
        s++;
    }
}

static SoundBuffer MakeBuf(int n, bool loop, int loopStart, int seed) {
    SoundBuffer b;
    b.samples = new int16_t[n];
    for (int i = 0; i < n; i++) b.samples[i] = (int16_t)((i * 7919 + seed * 104729) % 65536 - 32768);
    b.sampleCount = n; b.loop = loop; b.loopStart = loopStart;
    return b;
}

struct Case { int n; bool loop; int loopStart; int startCursor; float vol; };

int main() {
    const int kBlock = 256;
    const Case cases[] = {
        { 100, true,  10, 0,   1.0f  },   // short loop, wraps several times per block
        { 1000, true, 0,  900, 0.37f },   // loop wrap mid-block, vol 0.37
        { 300, false, 0,  200, 0.37f },   // one-shot ends mid-block
        { 5000, false, 0, 0,   0.0f  },   // muted
        { 100, true,  99, 50,  0.0f  },   // muted loop
        { 256, false, 0,  0,   1.0f  },   // ends exactly at block end
        { 4000, true, 5,  3999, 0.5f },   // wrap on first sample
    };
    const int mixLimits[] = { kBlock, 100 };   // second: nSamples > mixSamples

    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        for (size_t mi = 0; mi < 2; mi++) {
            const Case& c = cases[ci];
            SoundBuffer b = MakeBuf(c.n, c.loop, c.loopStart, (int)ci);
            Voice a, r;
            a.buf = r.buf = &b;
            a.id = r.id = 5; a.playing = r.playing = true;
            a.cursor = r.cursor = c.startCursor;
            std::vector<int32_t> accA(kBlock, 0), accR(kBlock, 0);
            for (int blk = 0; blk < 6; blk++) {
                MixVoiceChunked(a, kBlock, mixLimits[mi], c.vol, &accA[0]);
                RefMix(r, kBlock, mixLimits[mi], c.vol, &accR[0]);
                CHECK(a.cursor == r.cursor);
                CHECK((uint32_t)a.id == (uint32_t)r.id);
                CHECK((bool)a.playing == (bool)r.playing);
                for (int i = 0; i < kBlock; i++) CHECK(accA[i] == accR[i]);
                if (r.id == 0) break;
            }
            delete[] b.samples;
        }
    }

    // Summed multi-voice mix, converted to int16 like the output stage.
    {
        SoundBuffer b1 = MakeBuf(200, true, 20, 1), b2 = MakeBuf(180, false, 0, 2),
                    b3 = MakeBuf(500, true, 0, 3);
        Voice a[3], r[3];
        SoundBuffer* bufs[3] = { &b1, &b2, &b3 };
        const float vols[3] = { 0.37f, 1.0f, 0.0f };
        for (int i = 0; i < 3; i++) {
            a[i].buf = r[i].buf = bufs[i];
            a[i].id = r[i].id = i + 1; a[i].playing = r[i].playing = true;
        }
        std::vector<int32_t> accA(kBlock, 0), accR(kBlock, 0);
        for (int i = 0; i < 3; i++) {
            MixVoiceChunked(a[i], kBlock, kBlock, vols[i], &accA[0]);
            RefMix(r[i], kBlock, kBlock, vols[i], &accR[0]);
        }
        for (int i = 0; i < kBlock; i++) CHECK((int16_t)accA[i] == (int16_t)accR[i]);
        CHECK((uint32_t)a[1].id == 0);   // one-shot ended mid-buffer
        delete[] b1.samples; delete[] b2.samples; delete[] b3.samples;
    }

    std::printf("test_sound_mix: PASS\n");
    return 0;
}
