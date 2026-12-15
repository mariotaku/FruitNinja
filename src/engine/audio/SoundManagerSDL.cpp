// Analysed: 2026-04-25T10:30
//
// SoundManager -- SDL2 audio backend.
//
// Replaces the bottom two layers of the original architecture:
//   MAMAudioController + MAMAudioThread + BadaSound  ->  SDL2 AudioCallback
//
// PCM format: S16LE, 16kHz mono (MAMAudioThread sampleRate = 16000).
// .wav.pcm header: 5 x int32 = 20 bytes (type, sampleRate, bitDepth, sampleCount, loop).
// Sample level: full scale / unity, no pre-attenuation (kSfxHeadroomShift=0 in
// LoadSound; binary's MAMAudioController::LoadSound used >>4 -- see comment
// there). Per-voice level comes from the 0-255 volume byte applied as a linear
// gain at mix time; summed peaks are caught by the output limiter (see
// kLimiterCeiling), which is inert unless the mix actually exceeds full scale.
// Voices: 16 entries (MAMAudioThread voice limit).
// Music: TODO -- stub, mp3 streaming not implemented.
// DIFFERS: music is stubbed (no Osp::Media::Player equivalent yet).
//
// Port specific (web only): the .wav.pcm assets this file loads are 16kHz on
// disk for desktop, but on the Emscripten build the CMake preload is pointed
// at a build-time-resampled 48kHz copy (tools/web/resample-audio-web.py,
// fn_asset_staging target) so the SDL device (opened at 48000 Hz in
// Init(), see below) never needs a per-callback resample. This file's
// loading/mixing code is unaware of the swap -- it just reads whatever is at
// the (unchanged) virtual data path.
//
// Port specific (FN_OGG_AUDIO, default ON for webOS): LoadSound loads
// sfx/<name>.ogg (stb_vorbis decode) instead of sfx/<name>.wav.pcm to shrink
// the IPK. The .ogg is transcoded from the same .wav.pcm at build time
// (tools/assets/stage-assets.py --ogg-audio) at the identical rate/channels
// (mono S16), so the decoded PCM fills SoundBuffer exactly like the .wav.pcm
// path -- no resample. The only thing the .ogg container can't carry is the
// custom 20-byte loop-point header, so loopStart comes from a separate
// build-generated lookup table (SfxLoopStartSamples, see SfxLoopTable.h)
// instead.

#include "audio/SoundManager.h"
#include <SDL.h>            // SDL audio backend (SoundManager is SDL-bound)
#include "util/StringHash.h"
#include "util/PathCI.h"
#include "asset/TextureManager.h"
#include "debug/Logger.h"
#include "debug/DebugFlags.h"
#include "debug/OSD.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>

#if defined(FN_OGG_AUDIO)
#include <deque>
#include "audio/SfxLoopTable.h"
// third_party/stb/stb_vorbis.c is compiled as its own C translation unit
// (src/engine/CMakeLists.txt, FN_OGG_AUDIO block); forward-declare the one
// entry point this file calls rather than including the whole single-file
// decoder's implementation into a second TU.
extern "C" int stb_vorbis_decode_memory(const unsigned char* mem, int len,
                                         int* channels, int* sample_rate,
                                         short** output);
#endif

// .wav.pcm header layout (5 x int32, little-endian, 20 bytes)
// Offset 0: type/format field (always 1)
// Offset 4: sample rate (16000 for all SFX)
// Offset 8: bit depth (16)
// Offset 12: sample count (number of 16-bit samples)
// Offset 16: loop flag (0 or 1)

namespace Mortar {

// Static globals -- default volumes match BadaSound constructor
// DAT_0018b89c = 0.45f (music), DAT_0018b8a0 = 0.4f (sfx)
float SoundManager::s_SFXVolume   = 0.4f;
float SoundManager::s_MusicVolume = 0.45f;
bool  SoundManager::s_SFXMuted    = false;
bool  SoundManager::s_MusicMuted  = false;

// Device sample rate actually granted by SDL_OpenAudioDevice (see Init). Only
// the output limiter reads it, to keep its release time constant in seconds
// rather than in callback blocks.
static int s_DeviceRate = 16000;

SoundManager::SoundManager()
    : m_AudioDevice(0)
    , m_Interrupted(false)
    , m_NextSoundId(1)
{
    // Voice table zeroed by default constructors
    memset(m_Voices, 0, sizeof(m_Voices));
    for (int i = 0; i < VOICE_COUNT; i++) {
        m_Voices[i].id      = 0;
        m_Voices[i].buf     = nullptr;
        m_Voices[i].cursor  = 0;
        m_Voices[i].volume  = 255;
        m_Voices[i].playing = false;
    }
    m_MusicVoice.id      = 0;
    m_MusicVoice.buf     = nullptr;
    m_MusicVoice.cursor  = 0;
    m_MusicVoice.volume  = 255;  // unused for music -- s_MusicVolume scales in callback
    m_MusicVoice.playing = false;
}

#if defined(FN_OGG_AUDIO)
// Port specific: background decoding for PreLoadSound. Decoding an .ogg takes tens of
// milliseconds on a TV, and the game preloads them in groups inside one tick (arcade
// start, bonus screen), which froze the picture for about 190 ms. One worker decodes
// the queue; only the game thread touches m_SoundCache, so the mixer is unaffected.
// LoadSound uses no member state, and stb_vorbis only shares a constant CRC table. Everything below is guarded by s_PreLock.
static SDL_mutex*                        s_PreLock   = nullptr;
static SDL_cond*                         s_PreCond   = nullptr;  // queue, busy or ready changed
static SDL_Thread*                       s_PreThread = nullptr;
static std::deque<std::string>           s_PreQueue;
static uint32_t                          s_PreBusy   = 0;        // hash being decoded, 0 = idle
static std::map<uint32_t, SoundBuffer*>  s_PreReady;             // decoded, not collected yet
static bool                              s_PreQuit   = false;

int SoundManager::PreloadThread(void* self) {
    SDL_LockMutex(s_PreLock);
    while (!s_PreQuit) {
        if (s_PreQueue.empty()) {
            SDL_CondWait(s_PreCond, s_PreLock);
            continue;
        }
        const std::string name = s_PreQueue.front();
        s_PreQueue.pop_front();
        const uint32_t hash = StringHash(name.c_str());
        s_PreBusy = hash;
        SDL_UnlockMutex(s_PreLock);
        SoundBuffer* buf = static_cast<SoundManager*>(self)->LoadSound(name.c_str());
        SDL_LockMutex(s_PreLock);
        if (buf) s_PreReady[hash] = buf;
        s_PreBusy = 0;
        SDL_CondBroadcast(s_PreCond);
    }
    SDL_UnlockMutex(s_PreLock);
    return 0;
}

// Game thread: move finished buffers into the cache. `hash` is about to be used, so
// wait if it is being decoded, and drop it from the queue if it has not started (the
// caller then decodes it at once instead of waiting for the sounds ahead of it).
// 0 = only collect.
void SoundManager::CollectPreloaded(uint32_t hash) {
    if (!s_PreThread) return;
    SDL_LockMutex(s_PreLock);
    for (size_t i = 0; i < s_PreQueue.size(); ++i) {
        if (StringHash(s_PreQueue[i].c_str()) == hash) {
            s_PreQueue.erase(s_PreQueue.begin() + i);
            break;
        }
    }
    while (hash != 0 && s_PreBusy == hash) SDL_CondWait(s_PreCond, s_PreLock);
    m_SoundCache.insert(s_PreReady.begin(), s_PreReady.end());
    s_PreReady.clear();
    SDL_UnlockMutex(s_PreLock);
}
#endif

SoundManager::~SoundManager() {
#if defined(FN_OGG_AUDIO)
    if (s_PreThread) {
        SDL_LockMutex(s_PreLock);
        s_PreQuit = true;
        SDL_CondBroadcast(s_PreCond);
        SDL_UnlockMutex(s_PreLock);
        SDL_WaitThread(s_PreThread, nullptr);
        CollectPreloaded(0);   // so the cache loop below frees them
        s_PreThread = nullptr;
    }
#endif
    if (m_AudioDevice) {
        SDL_CloseAudioDevice(m_AudioDevice);
        m_AudioDevice = 0;
    }
    // Free sound cache
    for (std::map<uint32_t, SoundBuffer*>::iterator it = m_SoundCache.begin(); it != m_SoundCache.end(); ++it) {
        if (it->second) {
            delete[] it->second->samples;
            delete it->second;
        }
    }
    m_SoundCache.clear();
}

// SDL2 audio init. Must be called after SDL_Init(SDL_INIT_AUDIO).
void SoundManager::Init() {
    if (m_AudioDevice) return;  // already open

    // Re-init SDL audio subsystem if not already done
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
            LOG_ERROR("SoundManager", "SDL_InitSubSystem(AUDIO) failed: %s",
                      SDL_GetError());
            return;
        }
    }

    SDL_AudioSpec want, got;
    SDL_memset(&want, 0, sizeof(want));
    // MAMAudioThread: sampleRate=16000, 16-bit, mono
    want.format   = AUDIO_S16LSB;
    want.channels = 1;
    // Buffer size: ~10ms at 16kHz = 160 samples.
    // Use 256 as next power-of-two (SDL requires power-of-two).
#if defined(__EMSCRIPTEN__)
    // Port specific: open the device at 48000 Hz -- the common browser
    // AudioContext native rate -- instead of the source 16000 Hz. Every SFX/
    // music .wav.pcm asset is pre-resampled to 48000 Hz ONCE at build time
    // (tools/web/resample-audio-web.py, staged into the build-time staging
    // dir and preloaded in place of the real FruitNinjaBada/Data/sfx -- see the
    // fn_asset_staging CMake target). With device rate == AudioContext
    // rate == buffer rate, emscripten's SDL2 backend never has to resample
    // a mix-callback buffer, which matters on a slow device (webOS TV
    // Chrome). AudioCallback below is unchanged: it plays buffer samples
    // 1:1 into the device either way.
    want.freq = 48000;

    // Buffer size: ~64ms at 48000 Hz, rounded up to a power of two (SDL
    // requires power-of-two) -> 4096. Emscripten's SDL2 audio backend runs
    // the mix callback on the JS main thread via a ScriptProcessorNode; a
    // short buffer is a tight deadline that a slow device misses under
    // normal frame/GC pressure, causing underruns (crackle/pops). ~64ms
    // gives enough headroom to absorb a missed callback without audible
    // dropout (was a hardcoded 1024 @16kHz = 64ms; 4096 @48kHz is the same
    // 64ms budget at the new rate).
    want.samples = 4096;
#else
    want.freq     = 16000;
#if defined(FRUIT_PLATFORM_WEBOS)
    // Port specific: 256 samples @16kHz = 16ms with allowed_changes=0 makes
    // SDL resample on its own thread, and that tight deadline risks underruns
    // on webOS TV. Use 1024 (64ms) like the web build. To be validated on device.
    want.samples  = 1024;
#else
    want.samples  = 256;
#endif
#endif
    want.callback = SoundManager::AudioCallback;
    want.userdata = this;

    m_AudioDevice = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
    if (!m_AudioDevice) {
        LOG_ERROR("SoundManager", "SDL_OpenAudioDevice failed: %s", SDL_GetError());
        return;
    }

    s_DeviceRate = (got.freq > 0) ? got.freq : want.freq;

    LOG_INFO("SoundManager", "Audio opened: freq=%d ch=%d fmt=%d samples=%d",
             got.freq, got.channels, got.format, got.samples);

    // Start playback
    SDL_PauseAudioDevice(m_AudioDevice, 0);

#if defined(FN_OGG_AUDIO)
    // Port specific: the two songs are by far the longest files (185 ms on a TV for the
    // in-game one, right after the first match starts). Decode them while the rest loads.
    PreLoadSound("music-menu");
    PreLoadSound("background");
#endif
}

#if defined(FN_OGG_AUDIO)
// Load sfx/<name>.ogg into a heap buffer via stb_vorbis. The .ogg is
// transcoded from the same .wav.pcm at the same rate/channels (mono S16;
// tools/assets/stage-assets.py --ogg-audio), so the decoded PCM fills
// SoundBuffer identically to the .wav.pcm path below -- no resample. loopStart
// comes from the build-generated SfxLoopTable (the .ogg container has no
// .wav.pcm header to carry it). Returns nullptr on any failure.
SoundBuffer* SoundManager::LoadSound(const char* name) {
    // Build path: DATA_DIR/sfx/<name>.ogg
    std::string path = std::string(TextureManager::GetDataDir()) + "/sfx/" + name + ".ogg";

    SDL_RWops* rw = SDL_RWFromFile(path.c_str(), "rb");
    if (!rw) {
        // Case-insensitive POSIX fallback -- see the .wav.pcm path's comment.
        std::string ciPath = Mortar::ResolvePathCI(path.c_str());
        if (!ciPath.empty()) {
            rw = SDL_RWFromFile(ciPath.c_str(), "rb");
            if (rw) path = std::move(ciPath);
        }
    }
    if (!rw) {
        LOG_ERROR("SoundManager", "LoadSound: cannot open '%s': %s",
                  path.c_str(), SDL_GetError());
        return nullptr;
    }

    Sint64 fileSize = rw->size(rw);
    if (fileSize <= 0) {
        LOG_ERROR("SoundManager", "LoadSound: bad file size for '%s'", path.c_str());
        rw->close(rw);
        return nullptr;
    }

    unsigned char* fileBuf = new unsigned char[(size_t)fileSize];
    size_t readBytes = rw->read(rw, fileBuf, 1, (size_t)fileSize);
    rw->close(rw);
    if (readBytes != (size_t)fileSize) {
        LOG_ERROR("SoundManager", "LoadSound: short read on '%s'", path.c_str());
        delete[] fileBuf;
        return nullptr;
    }

    int channels = 0, rate = 0;
    short* decoded = nullptr;
    int sampleCount = stb_vorbis_decode_memory(fileBuf, (int)fileSize, &channels, &rate, &decoded);
    delete[] fileBuf;

    if (sampleCount <= 0 || !decoded) {
        LOG_ERROR("SoundManager", "LoadSound: stb_vorbis decode failed for '%s'", path.c_str());
        if (decoded) free(decoded);
        return nullptr;
    }

    // All sfx assets are mono (the .ogg was transcoded from mono .wav.pcm);
    // downmix defensively if a stray asset ever decodes as stereo+ so a
    // single bad file doesn't corrupt playback rate/timing.
    int16_t* raw = new int16_t[sampleCount];
    if (channels <= 1) {
        memcpy(raw, decoded, sizeof(int16_t) * (size_t)sampleCount);
    } else {
        for (int i = 0; i < sampleCount; i++) {
            raw[i] = decoded[(size_t)i * channels];  // take channel 0
        }
    }
    free(decoded);

    // Lowercased basename (no extension) is the SfxLoopTable key -- name
    // arrives already lowercase from every caller (SFXPlay/SongPlay), but
    // normalise defensively since the generated table is keyed strictly
    // lowercase.
    std::string lowerName(name);
    for (size_t i = 0; i < lowerName.size(); ++i) {
        if (lowerName[i] >= 'A' && lowerName[i] <= 'Z') lowerName[i] = (char)(lowerName[i] + ('a' - 'A'));
    }
    int loopStart = (int)Mortar::SfxLoopStartSamples(lowerName.c_str());
    bool loop = (loopStart != 0);

    SoundBuffer* buf = new SoundBuffer();
    buf->samples     = raw;
    buf->sampleCount = sampleCount;
    buf->loop        = loop;
    buf->loopStart   = loopStart;
    return buf;
}
#else
// Load .wav.pcm file into heap buffer, apply >>4 sample shift.
// Returns nullptr on any failure (file not found, bad header, etc.)
SoundBuffer* SoundManager::LoadSound(const char* name) {
    // Build path: DATA_DIR/sfx/<name>.wav.pcm
    // Uses TextureManager::GetDataDir() (set at boot by Game::init) to get base data dir.
    std::string path = std::string(TextureManager::GetDataDir()) + "/sfx/" + name + ".wav.pcm";

    SDL_RWops* rw = SDL_RWFromFile(path.c_str(), "rb");
    if (!rw) {
        // Case-insensitive POSIX fallback. Binary uses Title-Case literals
        // ("Pause", "Bomb-Fuse", "Game-start") that Bada's sound loader
        // resolves CI; the SDL port matches via Mortar::ResolvePathCI.
        std::string ciPath = Mortar::ResolvePathCI(path.c_str());
        if (!ciPath.empty()) {
            rw = SDL_RWFromFile(ciPath.c_str(), "rb");
            if (rw) path = std::move(ciPath);
        }
    }
    if (!rw) {
        LOG_ERROR("SoundManager", "LoadSound: cannot open '%s': %s",
                  path.c_str(), SDL_GetError());
        return nullptr;
    }

    // Read 20-byte header (5 x int32 LE)
    // Port specific: rw->read/rw->close (SDL_RWops member calls) instead of the
    // SDL_RWread/SDL_RWclose function-call macros -- identical behavior, but the
    // member form doesn't pull in the newer SDL_RWread/SDL_RWclose symbol names
    // some older device SDL2 builds lack (webosbrew-elf-verify flagged these).
    int32_t hdr[5];
    if (rw->read(rw, hdr, sizeof(int32_t), 5) != 5) {
        LOG_ERROR("SoundManager", "LoadSound: short header in '%s'", path.c_str());
        rw->close(rw);
        return nullptr;
    }

    // hdr[0] = type (1), hdr[1] = sampleRate (16000), hdr[2] = bitDepth (16),
    // hdr[3] = sampleCount, hdr[4] = loop-start sample offset (0 = no loop).
    // ASM-verified: 2026-07-26T09:09Z v1.6.1 MAMAudioController::LoadSound @ 0x0022f46c (asm-inspector)
    // Bomb-Fuse hdr[4] = 12736: skip the 0.8s ignition intro, loop the 5.4s
    // burn tail forever. Matches the binary's MAMAudioThread::FillBuffer
    // rewind-to-loopStart behaviour.
    int sampleCount = hdr[3];
    int loopStart   = hdr[4];
    bool loop       = (loopStart != 0);

    if (sampleCount <= 0 || sampleCount > 4 * 1024 * 1024) {
        LOG_ERROR("SoundManager", "LoadSound: bad sampleCount %d in '%s'",
                  sampleCount, path.c_str());
        rw->close(rw);
        return nullptr;
    }

    int16_t* raw = new int16_t[sampleCount];
    int read = (int)rw->read(rw, raw, sizeof(int16_t), (size_t)sampleCount);
    rw->close(rw);

    if (read <= 0) {
        LOG_ERROR("SoundManager", "LoadSound: no sample data in '%s'", path.c_str());
        delete[] raw;
        return nullptr;
    }
    // Clamp if file was shorter than header claimed
    if (read < sampleCount) sampleCount = read;

    // DIFFERS: original = fixed asr #4 pre-attenuation at load (v1.6.1
    // MAMAudioController::LoadSound @0x0022f46c: `ldrsh / mov r1,r1,asr #0x4 /
    // strh` on every sample -- constant, never volume-dependent) relying on
    // device amp compensation (Osp::Media::AudioOut::SetVolume was the real
    // output stage, applied after the shift); port mixes full-scale behind the
    // output peak limiter (see kLimiterCeiling below) because it has no make-up
    // gain stage -- adopting >>4 verbatim would play ~24 dB quieter than the
    // game felt on-device, and the limiter covers the voice pile-up headroom
    // the shift existed for without touching a mix that already fits.
    static const int kSfxHeadroomShift = 0;  // unity: no pre-attenuation (full scale)
    if (kSfxHeadroomShift > 0) {
        for (int i = 0; i < sampleCount; i++) {
            raw[i] = raw[i] >> kSfxHeadroomShift;
        }
    }

    SoundBuffer* buf = new SoundBuffer();
    buf->samples     = raw;
    buf->sampleCount = sampleCount;
    buf->loop        = loop;
    buf->loopStart   = loopStart;
    return buf;
}
#endif  // FN_OGG_AUDIO

// Find a voice by monotonic ID. Returns nullptr if not found.
Voice* SoundManager::FindVoice(uint32_t id) {
    if (id == 0) return nullptr;
    for (int i = 0; i < VOICE_COUNT; i++) {
        if (m_Voices[i].id == id) return &m_Voices[i];
    }
    return nullptr;
}

// Output-stage peak limiter (port-specific mixer stage; the binary had no
// equivalent -- see LoadSound's DIFFERS about the fixed >>4 it used instead).
//
// The port mixes at unity so a sound reaches the device at the level it was
// authored, and every voice is scaled by its own volume byte before it lands
// in the accumulator. The only thing left to protect against is SUMMING: the
// SFX assets are mastered to 0dBFS (121 of the 134 shipped .wav.pcm files peak
// above 0.7 full scale), so two loud sounds landing on the same sample can
// exceed the int16 ceiling.
//
// This is a GAIN-REDUCTION limiter, not a waveshaper. A waveshaping soft clip
// with a knee below full scale would fire on nearly every LONE sound, because
// nearly every lone sound already crosses such a knee -- it would round the
// peaks of every single sound in the game, permanently, and be a constant
// participant in the signal path. Instead: measure the block's peak and, only
// when the summed mix would actually exceed the ceiling, scale the whole block
// down by exactly enough to fit. A mix that fits is copied out with no
// arithmetic at all, bit-identical -- so one sound played alone is untouched.
//
// Attack is instantaneous: this block's gain comes from this block's own peak,
// so a block can never overshoot and the clamp below is unreachable in
// practice. Release is exponential back to unity (kLimiterReleaseSec) so the
// mix recovers smoothly instead of stepping back at the next block boundary.
// Gain is constant across a block (256 samples = 16ms at the device rate) and
// only moves at block boundaries; during release it moves a few percent of the
// remaining distance per block, far too small to zipper, and the one large step
// it can take (attack) lands on the transient that caused it.
//
// Matches the Web Audio backend's shared DynamicsCompressorNode limiter
// (SoundManagerWebAudio.cpp), which is likewise thresholded at full scale so
// singles pass untouched and only sums are caught.
static const int32_t kLimiterCeiling    = 32767;
static const float   kLimiterReleaseSec = 0.25f;

// Limiter gain carried across callbacks. Audio-thread only.
static float s_LimiterGain = 1.0f;

// SDL2 audio callback. Runs on the audio thread.
// Mixes all active voices + music voice into the output buffer.
// Output: S16LE mono 16kHz.
void SoundManager::AudioCallback(void* userdata, uint8_t* stream, int len) {
    SoundManager* self = static_cast<SoundManager*>(userdata);
    int16_t* out = reinterpret_cast<int16_t*>(stream);
    int nSamples = len / sizeof(int16_t);

    // Zero output
    SDL_memset(stream, 0, (size_t)len);

    // Per-callback int32 mix accumulator (no per-voice clamping -- see the
    // output-limiter rationale above). Sized to the largest callback frame
    // count actually requested (want.samples: 256 @16kHz desktop, 4096
    // @48kHz emscripten -- see Init()).
    static const int kMaxCallbackSamples = 4096;
    static int32_t s_MixAccum[kMaxCallbackSamples];
    int mixSamples = nSamples;
    if (mixSamples > kMaxCallbackSamples) mixSamples = kMaxCallbackSamples;
    SDL_memset(s_MixAccum, 0, sizeof(int32_t) * (size_t)mixSamples);

    // Mix each SFX voice.
    // ASM-verified: 2026-07-26T09:09Z v1.6.1 MAMAudioThread::FillBuffer @ 0x0022f7f0 (asm-inspector)
    // What the binary does: the per-voice volume byte (voice+0xf) is a pure
    // ON/OFF GATE, never a gain. It is read exactly once, as `cmp r3,#0x5 /
    // bls skip` -- byte <= 5 takes the skip-mix path, byte >= 6 mixes RAW at
    // full amplitude (`mixbuf[i] += src[i]`, no multiply/shift/table anywhere
    // in the function). The category flag (voice+0x42) selects which mute byte
    // applies (this+0xc / this+0xd) -- that is the SFX-vs-music mute split,
    // mapped here onto s_SFXMuted / s_MusicMuted.
    //
    // DIFFERS: original = mute gate, byte > 5 plays at FULL amplitude with
    // samples mixed raw (v1.6.1 MAMAudioThread::FillBuffer @0x0022f7f0); port
    // scales by the byte instead because reproducing the gate turns every
    // in-game fade into an abrupt on/off and forces sounds the game intends at
    // 1-7% to full volume -- a limitation of the 2010 mixer rather than a
    // design choice.
    //
    // Faithful and load-bearing: a silent voice is NOT paused. The binary's
    // skip path (@0x0022f950-58) still advances the play cursor by the full
    // chunk and still runs loop-wrap + finished handling, so muting never
    // stalls playback or defers completion (GameSound reaps the slot off that
    // completion). The loop below matches: cursor/loop/completion bookkeeping
    // runs unconditionally; only the accumulate is scaled.
    //
    // Accumulates into s_MixAccum (int32, unclamped) instead of out[]
    // directly -- see the limiter rationale above.
    for (int vi = 0; vi < VOICE_COUNT; vi++) {
        Voice& v = self->m_Voices[vi];
        if (v.id == 0 || !v.playing || !v.buf) continue;

        // Linear gain from the raw volume byte; the SFX category mute forces 0.
        const float voiceVol = s_SFXMuted ? 0.0f : (float)v.volume * (1.0f / 255.0f);

        MixVoiceChunked(v, nSamples, mixSamples, voiceVol, s_MixAccum);
    }

    // Mix music voice.
    // DIFFERS: original = music voices mixed raw at full amplitude like SFX,
    // gated only by the music mute byte (v1.6.1 MAMAudioThread::FillBuffer
    // @0x0022f7f0 -- same gate-only mixer, category flag routes the mute),
    // with the device media-volume stage providing the actual level; using a
    // float s_MusicVolume multiply because the port has no device output
    // stage and full-scale music would change perceived loudness (music has
    // always played scaled by s_MusicVolume here).
    {
        Voice& mv = self->m_MusicVoice;
        if (mv.id != 0 && mv.playing && mv.buf) {
            const float musicVol = s_MusicMuted ? 0.0f : s_MusicVolume;   // 0.0..1.0; 1.0 = passthrough.
            MixVoiceChunked(mv, nSamples, mixSamples, musicVol, s_MixAccum);
        }
    }

    // Output stage: gain-reduction limiter, int32 accumulator -> int16 out.
    // See the kLimiterCeiling block above for the design. Gain 1.0 (the normal
    // case) copies the accumulator straight out, untouched.
    int32_t peak = 0;
    for (int s = 0; s < mixSamples; s++) {
        int32_t a = s_MixAccum[s];
        if (a < 0) a = -a;
        if (a > peak) peak = a;
    }

    float gain = s_LimiterGain;
    if (peak > kLimiterCeiling) {
        const float needed = (float)kLimiterCeiling / (float)peak;
        if (needed < gain) gain = needed;   // instantaneous attack
    }

    if (gain >= 1.0f) {
        // peak <= kLimiterCeiling here, so the cast cannot overflow.
        for (int s = 0; s < mixSamples; s++) {
            out[s] = (int16_t)s_MixAccum[s];
        }
    } else {
        for (int s = 0; s < mixSamples; s++) {
            int32_t v = (int32_t)((float)s_MixAccum[s] * gain);
            if (v >  kLimiterCeiling) v =  kLimiterCeiling;
            if (v < -kLimiterCeiling) v = -kLimiterCeiling;
            out[s] = (int16_t)v;
        }
    }

    // Release toward unity for the next block.
    const float tauSamples = kLimiterReleaseSec * (float)s_DeviceRate;
    const float coef = 1.0f - expf(-(float)mixSamples / tauSamples);
    s_LimiterGain = gain + (1.0f - gain) * coef;
    if (s_LimiterGain > 1.0f) s_LimiterGain = 1.0f;
}

// 0x0018cab8 -- allocates MortarSoundMAM (port: plain MortarSound)
MortarSound* SoundManager::CreateNewSound() {
    return new MortarSound();
}

// 0x0018d2d8 -- stub nop
void SoundManager::PreLoadSound(const char* name) {
    if (!name || !*name) return;
    uint32_t hash = StringHash(name);
    if (m_SoundCache.count(hash)) return;  // already loaded
#if defined(FN_OGG_AUDIO)
    if (!s_PreThread) {
        if (!s_PreLock) s_PreLock = SDL_CreateMutex();
        if (!s_PreCond) s_PreCond = SDL_CreateCond();
        if (s_PreLock && s_PreCond) s_PreThread = SDL_CreateThread(PreloadThread, "fn-preload", this);
    }
    if (s_PreThread) {
        SDL_LockMutex(s_PreLock);
        bool known = s_PreBusy == hash || s_PreReady.count(hash) != 0;
        for (size_t i = 0; i < s_PreQueue.size() && !known; ++i) {
            known = StringHash(s_PreQueue[i].c_str()) == hash;
        }
        if (!known) {
            s_PreQueue.push_back(name);
            SDL_CondBroadcast(s_PreCond);
        }
        SDL_UnlockMutex(s_PreLock);
        return;
    }
#endif
    SoundBuffer* buf = LoadSound(name);
    if (buf) m_SoundCache[hash] = buf;
}

// 0x0018ce78 -- stub nop
void SoundManager::PreLoadSoundEx(const char* name, bool /*preload*/) {
    PreLoadSound(name);
}

// Port specific: handle of the most recent play that posted an OSD toast, so
// SFXSetVolume can complete that toast with the volume byte. 0 = nothing
// pending (already completed, or the dev flag is off).
static uint32_t s_OsdVolHandle = 0;

// 0x0018d388 -- loads buffer if not cached, finds free voice, assigns ID.
// If sound != NULL, stores the new handle into sound->m_Handle.
uint32_t SoundManager::SFXPlay(const char* name, MortarSound* sound) {
    if (!m_AudioDevice) {
        // Audio not initialised -- silently ignore (game may call before Init)
        return 0;
    }
    if (!name || !*name) return 0;

    // GetSound: lookup or load
    uint32_t hash = StringHash(name);
    SoundBuffer* buf = nullptr;
    {
#if defined(FN_OGG_AUDIO)
        if (!m_SoundCache.count(hash)) CollectPreloaded(hash);
#endif
        std::map<uint32_t, SoundBuffer*>::iterator it = m_SoundCache.find(hash);
        if (it != m_SoundCache.end()) {
            buf = it->second;
            if (!buf) return 0;  // null entry: a prior SongPlay load failed
        } else {
            buf = LoadSound(name);
            if (!buf) return 0;
            m_SoundCache[hash] = buf;
        }
    }

    // Assign new monotonic ID (matches MAMAudioController::m_NextSoundId increment)
    uint32_t newId = m_NextSoundId++;
    if (m_NextSoundId == 0) m_NextSoundId = 1;  // skip 0 (idle sentinel)

    // Port specific: dev-tool SFX readout -- when FN::g_bOsdSfx is ON, toast
    // one line for every SFX play request that reaches voice allocation (a
    // request dropped below because all voices are busy still toasts).
    // Display-only; the audio path below is never gated. Fields, matching the
    // Web Audio backend's readout where the quantity exists on both:
    //   a=N/16 voices busy at request time -- a=16/16 means this play is
    //          DROPPED (the binary never steals a playing voice)
    //   m=1    SFX muted (AudioCallback forces the per-voice gain to 0)
    //   v=     the raw 0-255 volume byte, appended by SFXSetVolume -- the
    //          voice's linear gain is v/255, so v=255 is full, v=0 silent,
    //          v=20 about 8%. A line with NO v= never got a SetVolume for this
    //          handle (e.g. it was dropped, so MortarSound::m_Handle stayed 0).
    // The web backend's d= (deferred decode) and c= (AudioContext state) have
    // no SDL equivalent -- loading here is synchronous and a load failure
    // returns above, before this toast -- so they are omitted, not faked.
    if (FN::g_bOsdSfx) {
        int busy = 0;
        SDL_LockAudioDevice(m_AudioDevice);
        for (int i = 0; i < VOICE_COUNT; i++) {
            if (m_Voices[i].id != 0) busy++;
        }
        SDL_UnlockAudioDevice(m_AudioDevice);

        char osd[64];
        snprintf(osd, sizeof(osd), "[%06u] %s a=%d/%d m=%d",
                 Debug::g_LogTick, name, busy, VOICE_COUNT, s_SFXMuted ? 1 : 0);
        OSD_AddMessage(osd);
        s_OsdVolHandle = newId;
    }

    // Find a free voice and assign it (SDL_LockAudioDevice guards voice table)
    SDL_LockAudioDevice(m_AudioDevice);
    {
        // Look for idle voice first
        Voice* slot = nullptr;
        for (int i = 0; i < VOICE_COUNT; i++) {
            if (m_Voices[i].id == 0) { slot = &m_Voices[i]; break; }
        }
        // ASM-spec v1.6.1 MAMAudioThread::PlayNewSound @0x0022f6c4: all
        // voices busy -> new sound is dropped (SendSoundStoppedCmd), never
        // steals a playing voice; FindFreeVoice @0x0022f330. This invariant
        // is load-bearing: GameUpdate's bomb-fuse block holds a raw
        // MortarSound* with no IsValid guard, correct only because a playing
        // voice is never killed by another play.
        if (!slot) {
            SDL_UnlockAudioDevice(m_AudioDevice);
            // Port specific: the binary's drop is silent; log it so voice-pool
            // exhaustion (a plausible "sound X never plays" report) is visible.
            LOG_INFO("SFX", "SFXPlay('%s') DROPPED -- all %d voices busy", name, VOICE_COUNT);
            return 0;
        }
        slot->id      = newId;
        slot->buf     = buf;
        slot->cursor  = 0;
        slot->volume  = 255;  // fresh voice starts at full gain (volume byte, see AudioCallback)
        slot->playing = true;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);

    // Store handle into MortarSound if provided (SFXPlayInternal branch)
    if (sound) {
        sound->m_Handle = newId;
        sound->m_State  = 2;  // playing
    }

    return newId;
}

// Stop voice by ID (immediate, no fade -- fadeTime always 0.0f in binary)
void SoundManager::SFXStop(uint32_t handle) {
    if (!m_AudioDevice || handle == 0) return;
    SDL_LockAudioDevice(m_AudioDevice);
    Voice* v = FindVoice(handle);
    if (v) {
        v->id      = 0;
        v->playing = false;
        v->buf     = nullptr;
        v->cursor  = 0;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);
}

// Pause voice (preserve cursor)
void SoundManager::SFXPause(uint32_t handle) {
    if (!m_AudioDevice || handle == 0) return;
    SDL_LockAudioDevice(m_AudioDevice);
    Voice* v = FindVoice(handle);
    if (v && v->playing) {
        v->playing = false;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);
}

// Resume paused voice
void SoundManager::SFXResume(uint32_t handle) {
    if (!m_AudioDevice || handle == 0) return;
    SDL_LockAudioDevice(m_AudioDevice);
    Voice* v = FindVoice(handle);
    if (v && v->id != 0 && !v->playing) {
        v->playing = true;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);
}

// SetVolume: vol is the raw 0-255 byte from MortarSound::SetVolume. Plain byte
// store, no arithmetic -- exactly as the binary does it. AudioCallback then
// applies it as a linear gain (the binary applied it as a >5 gate; see the
// DIFFERS there).
// ASM-verified: 2026-07-26T09:09Z v1.6.1 MAMAudioThread::SetSoundVolume @ 0x0022f3ec (asm-inspector)
void SoundManager::SFXSetVolume(uint32_t handle, uint8_t vol) {
    if (!m_AudioDevice || handle == 0) return;

    // Port specific: dev-tool -- complete this play's OSD line with the volume
    // byte (SFXPlay had to toast before MortarSound::SetVolume computed it).
    // One-shot per play: later volume changes on the same handle (bomb-fuse
    // ramp) do not re-append. Display-only, never gates the store below.
    if (FN::g_bOsdSfx && handle == s_OsdVolHandle) {
        s_OsdVolHandle = 0;
        char suffix[16];
        snprintf(suffix, sizeof(suffix), " v=%u", (unsigned)vol);
        OSD_AppendToLast(suffix);
    }

    // Port specific: lock-free single atomic byte store (fade ramps call this
    // every frame). Only the game thread allocates voices, so a voice freed by
    // the callback between lookup and store just gets a dead write that
    // SFXPlay resets to 255.
    Voice* v = FindVoice(handle);
    if (v) {
        v->volume = vol;
    }
}

// Query active/paused state of a voice by handle (no voice table mutation)
bool SoundManager::SFXIsActive(uint32_t handle) {
    if (!m_AudioDevice || handle == 0) return false;
    // Port specific: lock-free (id/playing are atomic; see Voice). Called per
    // GameSound slot per frame, so avoid SDL_LockAudioDevice churn.
    Voice* v = FindVoice(handle);
    return (v != nullptr && v->id != 0 && v->playing);
}

bool SoundManager::SFXIsPaused(uint32_t handle) {
    if (!m_AudioDevice || handle == 0) return false;
    Voice* v = FindVoice(handle);   // lock-free, see SFXIsActive
    return (v != nullptr && v->id != 0 && !v->playing);
}

// Pause all SFX voices -- vtable +0x08
void SoundManager::SFXPauseAll() {
    if (!m_AudioDevice) return;
    SDL_LockAudioDevice(m_AudioDevice);
    for (int i = 0; i < VOICE_COUNT; i++) {
        if (m_Voices[i].id != 0) m_Voices[i].playing = false;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);
}

// Unpause all SFX voices -- vtable +0x0c
void SoundManager::SFXUnpauseAll() {
    if (!m_AudioDevice) return;
    SDL_LockAudioDevice(m_AudioDevice);
    for (int i = 0; i < VOICE_COUNT; i++) {
        if (m_Voices[i].id != 0) m_Voices[i].playing = true;
    }
    SDL_UnlockAudioDevice(m_AudioDevice);
}

// Interruption (phone call / OS focus loss) -- vtable +0x10/+0x14/+0x18
// v1.6.1 SoundManager::BeginInterruption @0x00230ed0 / EndInterruption
// @0x00230ed4: empty bodies (bx lr).
void SoundManager::BeginInterruption() {
}

void SoundManager::EndInterruption() {
}

// Port specific: analogue of v1.6.1 MAMAudioController::StopAudioSubsystem /
// StartAudioSubsystem (FruitNinja::OnBackground @0x001ef660 / OnForeground
// @0x001ef6dc). Pausing the device freezes the mixer; voice cursors and
// playing flags are untouched so resume restores exactly what was playing.
void SoundManager::StopAudioSubsystem() {
    if (!m_AudioDevice) return;
    SDL_PauseAudioDevice(m_AudioDevice, 1);
}

// DIFFERS: original = start only if a SettingInfo bool is false (v1.6.1
// FruitNinja::OnForeground @0x001ef6dc); the bool is not RE'd, so start
// unconditionally so the device is never left paused.
void SoundManager::StartAudioSubsystem() {
    if (!m_AudioDevice) return;
    SDL_PauseAudioDevice(m_AudioDevice, 0);
}

bool SoundManager::IsInterrupted() { return m_Interrupted; }

// Music control
// DIFFERS: original = Osp::Media::Player::OpenFile + Play streaming .caf files.
// Bada package only ships music-menu.wav.pcm (one PCM track); background.caf
// source is absent. We route the PCM through the existing voice mixer with
// loop=true.
//
// Name mapping: original calls SongPlay("Music-menu") (CamelCase, .caf), but
// the shipped asset is music-menu.wav.pcm (lowercase). Lowercase the name
// before passing to LoadSound.
//
// ASM-spec v1.6.1 SoundManager::SongPlay @0x002307a0 -> SFXPlayInternal @0x002306ec
//  -> MAMAudioController::PlaySound(isMusic=1) @0x0022fd40. Music runs through the
// same MAM voice mixer as SFX; isMusic only routes mute. Loop point is from the PCM
// header word[4] via MAMAudioController::LoadSound @0x0022f46c (music-menu=24004,
// NOT musicdesc.xml's defunct .caf 66162); PlayNewSound @0x0022f6c4 sets
// loop=(loopStart!=0); FillBuffer @0x0022f7f0 rewinds to loopStart on end. LoadSound
// already set buf->loop/buf->loopStart from the header -- do not override.
void SoundManager::SongPlay(const char* name) {
    if (!m_AudioDevice || !name) return;

    // Lowercase the name so "Music-menu" -> "music-menu" matches the asset.
    std::string lower(name);
    for (size_t i = 0; i < lower.size(); ++i) {
        if (lower[i] >= 'A' && lower[i] <= 'Z') lower[i] = (char)(lower[i] + ('a' - 'A'));
    }

    // v1.6.1 SongPlay @0x002307a0: a live song (+0x34 != 0) is stopped first
    // (SongStop @0x00230598); the old buffer stays cached, never freed.
    if (m_MusicVoice.id != 0) SongStop();

    // v1.6.1 Mortar::GetSound @0x00230654: StringHash(name) lookup in the
    // sound cache; miss -> LoadSound + insert. Songs are never reloaded.
    // Port specific: a failed load is cached as a null entry so a missing
    // asset (e.g. "background") does not re-hit the filesystem every call;
    // the binary's GetSound retries. SFXPlay treats a null entry as a miss-drop.
    uint32_t hash = StringHash(lower.c_str());
    SoundBuffer* buf = nullptr;
#if defined(FN_OGG_AUDIO)
    if (!m_SoundCache.count(hash)) CollectPreloaded(hash);
#endif
    std::map<uint32_t, SoundBuffer*>::iterator cit = m_SoundCache.find(hash);
    if (cit != m_SoundCache.end()) {
        buf = cit->second;
    } else {
        buf = LoadSound(lower.c_str());
        m_SoundCache[hash] = buf;
    }
    if (!buf) {
        // background.caf isn't shipped -- silent fallthrough so caller-side
        // music attempts don't crash.
        LOG_WARN("MUSIC", "SongPlay('%s'): asset not found, skipping", lower.c_str());
        if (FN::g_bOsdSfx) {
            char osd[64];
            snprintf(osd, sizeof(osd), "[music] %s: not found", lower.c_str());
            OSD_AddMessage(osd);
        }
        return;
    }
    SDL_LockAudioDevice(m_AudioDevice);
    m_MusicVoice.id      = ++m_NextSoundId;
    m_MusicVoice.buf     = buf;
    m_MusicVoice.cursor  = 0;
    m_MusicVoice.volume  = 255;   // unused for music -- s_MusicVolume scales in callback
    m_MusicVoice.playing = true;
    SDL_UnlockAudioDevice(m_AudioDevice);

    LOG_INFO("MUSIC", "SongPlay('%s') loopStart=%d", lower.c_str(), (int)buf->loopStart);

    // Port specific: dev-tool music readout -- mirrors the SFX toast above.
    if (FN::g_bOsdSfx) {
        char osd[64];
        snprintf(osd, sizeof(osd), "[music] %s", lower.c_str());
        OSD_AddMessage(osd);
    }
}

void SoundManager::SongStop() {
    if (!m_AudioDevice) return;
    SDL_LockAudioDevice(m_AudioDevice);
    m_MusicVoice.id      = 0;
    m_MusicVoice.playing = false;
    m_MusicVoice.buf     = nullptr;
    m_MusicVoice.cursor  = 0;
    SDL_UnlockAudioDevice(m_AudioDevice);

    LOG_INFO("MUSIC", "SongStop");
}

void SoundManager::SongPause() {
    if (!m_AudioDevice) return;
    SDL_LockAudioDevice(m_AudioDevice);
    if (m_MusicVoice.id != 0) m_MusicVoice.playing = false;
    SDL_UnlockAudioDevice(m_AudioDevice);

    LOG_INFO("MUSIC", "SongPause");
}

void SoundManager::SongResume() {
    if (!m_AudioDevice) return;
    SDL_LockAudioDevice(m_AudioDevice);
    if (m_MusicVoice.id != 0) m_MusicVoice.playing = true;
    SDL_UnlockAudioDevice(m_AudioDevice);

    LOG_INFO("MUSIC", "SongResume");
}

// v1.6.1 Mortar::SoundManager::SongSetMemorySize @0x00230650 -- stub nop
void SoundManager::SongSetMemorySize(int size) { (void)size; }

// v1.6.1 Mortar::SoundManager::SetMusicVolume @0x00230534
void SoundManager::SetMusicVolume(float vol) {
    s_MusicVolume = vol;   // AudioCallback reads this directly for the music mix
    SyncMutes();
}

// Binary: SoundManager::Initialise(this, const char* basePath) @ 0x0010557c (PLT thunk).
// Called from GameInit step 23 @ 0x0016cc6c.
// basePath in binary = "Sound/Win32Project/Win/FruitNinja".
// DIFFERS: Bada sound path is meaningless on SDL2; port receives translated path.
// TODO: implement cue-file scanning.
void SoundManager::Initialise(const char* /*basePath*/) {
    // TODO: implement SoundManager::Initialise.
}

// v1.6.1 Mortar::SoundManager::SetSFXVolume @0x002304f4
void SoundManager::SetSFXVolume(float vol) {
    s_SFXVolume = vol;
    SyncMutes();
}

// Binary per channel: muted = (MasterMute || vol < 0.1) -> SetMusicMute / SetSfxMute.
// The MasterMute byte has NO writer in FruitNinja -- its only setter,
// SoundManager::MuteSound @0x00230578, has zero in-binary callers -- so the port
// omits the OR. If MuteSound() is ever ported, OR its result in here.
// ASM-verified: 2026-04-29T00:00Z v1.6.1 Mortar::SyncMutes @ 0x002302e4 (asm-inspector)
void SoundManager::SyncMutes() {
    s_SFXMuted   = ((double)s_SFXVolume   < 0.1);
    s_MusicMuted = ((double)s_MusicVolume < 0.1);
}

} // namespace Mortar
