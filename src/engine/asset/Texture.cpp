#include "asset/Texture.h"
#include "asset/TextureManager.h"
#include "asset/AlternativeTextureLoader.h"
#include "asset/TextureFileFormat.h"
#include "asset/File.h"
#include "render/DisplayManager.h"
#include "render/Renderer.h"
#include "debug/Logger.h"
#include "debug/GLHandleLeakCheck.h"
#include "util/Endian.h"
#include "util/StringHash.h"
#include <cstring>
#include <vector>
#ifndef __bada__
#include <set>
#include <map>
#include <algorithm>
#include <string>
#endif

#if defined(FRUIT_PLATFORM_WII)
// Port specific: pre-tiled "GXT1" textures (all transcodable Tex1 game art +
// widgets) upload via Wii_UploadTiledGX (see the kGxtxTexFmt cases below).
// <gccore.h> must precede gl_funcsWii.h (GXTexObj typedef).
#include <gccore.h>
#include "render/gl_funcsWii.h"
#endif

namespace {
// Port specific: bounded once-only warning sets. No allocation, no growth: when a
// set is full, further distinct keys are silently dropped.
template <size_t N>
struct OnceSet {
    uint32_t keys[N];
    size_t   count;
    OnceSet() : count(0) {}
    // Returns true the first time `key` is seen (and room remains).
    bool First(uint32_t key) {
        for (size_t i = 0; i < count; ++i) {
            if (keys[i] == key) return false;
        }
        if (count >= N) return false;
        keys[count++] = key;
        return true;
    }
};

// Load-time only (never per frame): report a failed glTexImage2D (e.g. GL_OUT_OF_MEMORY).
void CheckUploadError(const char* path, int width, int height, unsigned fmt) {
#if !defined(FRUIT_PLATFORM_WII) && !defined(__bada__)
    GLenum err = glGetError();
    if (err != 0) {
        LOG_ERROR("TEXTURE/Upload", "GL error 0x%04x uploading '%s' %dx%d fmt=0x%02x",
                  (unsigned)err, path ? path : "<memory>", width, height, fmt);
    }
#else
    (void)path; (void)width; (void)height; (void)fmt;
#endif
}
} // namespace

#if defined(FN_BIG_ENDIAN)
namespace {
// Port specific: Tex1 16-bit-per-texel formats (RGBA5551/RGBA4444/RGB565) are
// little-endian 2-byte values on disk (matching the binary's ARM-LE format).
// GL/GX both consume them as native uint16_t texels, so on FN_BIG_ENDIAN
// targets (Wii) the whole pixel buffer must be byteswapped once before upload.
// RGB888/RGBA8888 are plain byte streams and need no swap.
void SwapPixels16(const void* src, void* dstBuf, size_t pixelCount) {
    const uint16_t* s = static_cast<const uint16_t*>(src);
    uint16_t* d = static_cast<uint16_t*>(dstBuf);
    for (size_t i = 0; i < pixelCount; ++i) {
        d[i] = Endian::fnByteSwap16(s[i]);
    }
}
}
#endif

namespace Mortar {

Mortar::Texture* Texture::s_CurrentlySetTexture = 0;

GLuint Texture::s_LastBoundTexId = 0;

// v1.6.1 addition: AlternativeTextureLoader path-rewrite toggle.
// Binary: bool global @ data segment; default false (Prefix/Postfix are empty in shipped data).
bool Texture::UseAlternativeTextureLoader = false;

// Binary base ctor @0x00268ea4.
Texture::Texture()
    : m_HasAlpha(true)
    , m_DeviceResVptr(0)
    , m_RegistryNext(0)
{
    // Defunct: DeviceResource registry -- no-op stub; v1.6.1 Texture::Texture @0x00268ea4
}

Texture::~Texture() {
    // Notify the TextureManager so its cache drops the entry pointing at us BEFORE
    // the GL handle is freed. Mirrors the binary's WeakPtr cleanup path.
    TextureManager::GetInstance().OnTextureDestroyed(this);
    // Defunct: DeviceResource unregister -- no-op stub; v1.6.1 Texture::~Texture @0x00268e1c
}

// Vtable slot 3 -- base default: no GL state (subclass Texture2D_Bada overrides).
void Texture::Set() {
}

// Vtable slot 4 -- base default: no GL state (subclass Texture2D_Bada overrides).
void Texture::UnSet(bool /*flag*/) {
}

// Binary @0x00188da4 -- cache-gated bind: forwards to Set().
void Texture::SetUnCached() {
    Set();
}

// Binary @0x00188d9c -- uncached unbind: forwards to UnSet().
void Texture::UnSetUnCached() {
    UnSet();
}

// Binary ctor @0x00268d44.
Texture2D::Texture2D()
    : m_MeshVptr(0)
{
    // DIFFERS: original sets m_MeshVptr to UVMesh secondary vtable pointer;
    //   port = null placeholder (UVMesh interface unused in live render path).
}

Texture2D::~Texture2D() {
}

} // namespace Mortar

// ---------------------------------------------------------------------------
// Mortar::Bada::Texture2D_Bada
// ---------------------------------------------------------------------------
namespace Mortar {
namespace Bada {

#ifndef __bada__
// Port specific: GameDestroy teardown leak guard -- see debug/GLHandleLeakCheck.h
// for the invariant and why this is __bada__-gated. STATIC storage: Texture2D_Bada
// is size-pinned by `operator new(100)` and must not grow an instance member.
//
// Registry (not a member) backs both the live count and the identity dump in
// GLLiveLog_Texture2D -- insert/erase are O(log n), fine for bulk load/teardown.
//
// DELIBERATELY LEAKED (heap, never deleted), and this is the whole point: as a
// plain file-static std::set it was itself destroyed at atexit, and then
// ~Texture2D_Bada -- which runs LATER, from other atexit dtors such as
// s_FruitInfos' -- called erase() on the destroyed container and segfaulted
// 202 tests. That is exactly the static-destruction-order bug this guard exists
// to detect, so the detector must not be able to have it. A never-destructed
// heap container makes erase-after-atexit safe by construction.
static std::set<Texture2D_Bada*>& LiveTexture2DSet() {
    static std::set<Texture2D_Bada*>* p = new std::set<Texture2D_Bada*>();
    return *p;
}
#endif

// Port specific: no binary counterpart (used by the UploadTex1ToGL DIFFERS load path).
Texture2D_Bada::Texture2D_Bada()
    : m_PrimType(0)
    , m_TexId(0)
    , m_Pad5c(0)
    , m_Source()
{
#ifndef __bada__
    LiveTexture2DSet().insert(this);
#endif
}

// Binary ctor @0x0022a7d8.
Texture2D_Bada::Texture2D_Bada(const Mortar::SmartPtr<TextureSource>& src, unsigned long param2)
    : m_PrimType(0)
    , m_TexId(0)
    , m_Pad5c(0)
    , m_Source()
{
#ifndef __bada__
    LiveTexture2DSet().insert(this);
#endif
    SetSource(src, param2);
}

// Binary dtor @0x00229b8c (in-place).
Texture2D_Bada::~Texture2D_Bada() {
#ifndef __bada__
    LiveTexture2DSet().erase(this);
#endif
    ReleaseCache();
}

// Vtable slot 3 @0x00229710 -- bind this GL texture.
void Texture2D_Bada::Set() {
    // Only the GL/Renderer bind is platform-gated. The m_TexId==0 early-out and
    // both global stores are the binary's own control flow and must compile in
    // every build -- Renderer::DrawQuad reads s_CurrentlySetTexture unguarded
    // (the same predicate Mesh::DrawQuadUnCached @0x00240a70 evaluates).
    if (m_TexId == 0) {
        static OnceSet<32> s_warned;
        if (s_warned.First((uint32_t)(uintptr_t)this)) {
            LOG_WARN("TEXTURE/Set", "m_TexId==0 (load failed or not yet uploaded); skipping bind");
        }
        Texture::s_LastBoundTexId = 0;
        Texture::s_CurrentlySetTexture = 0;
        return;
    }
#if !defined(__bada__)
    // Port specific: sampling bind goes through the Renderer's lazy shadow
    // (real glBindTexture happens at the next draw). Bookkeeping unchanged.
    if (Renderer* r = Renderer::GetInstance()) {
        r->BindTexture2D((uint32_t)m_TexId);
    } else {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_TexId);
    }
#endif
    Texture::s_LastBoundTexId = m_TexId;
    Texture::s_CurrentlySetTexture = this;
}

// Vtable slot 4 @0x002296ac -- unbind.
void Texture2D_Bada::UnSet(bool /*flag*/) {
#if !defined(__bada__)
    if (Renderer* r = Renderer::GetInstance()) {
        r->BindTexture2D(0);
    } else {
        glBindTexture(GL_TEXTURE_2D, 0);
    }
#endif
    Texture::s_LastBoundTexId = 0;
    Texture::s_CurrentlySetTexture = 0;
}

// Vtable slot 5 @0x0022964c -- return hash from source.
unsigned int Texture2D_Bada::GetHash() const {
    if (m_Source.IsValid()) {
        return m_Source->GetHash();
    }
    return 0;
}

// Vtable slot 6 @0x0022a8d0 -- debug string.
const char* Texture2D_Bada::Debug_ToString() {
    return "Texture2D_Bada";
}

// Vtable slot 7 @0x0022a8b4 -- UVMesh ID (stub: 0).
unsigned int Texture2D_Bada::GetUVMeshID() const {
    return 0;
}

// ReleaseCache: delete GL texture and reset m_TexId.
// Unguarded on purpose: gl_compat.h declares glDeleteTextures for the __bada__
// cross-build (declarations only, no link step), and the binary's own body frees
// the texture name and zeroes the field. Guarding it compiled an empty function
// AND left m_TexId permanently 0, which fed Set()'s early-out.
void Texture2D_Bada::ReleaseCache() {
    if (m_TexId != 0) {
        glDeleteTextures(1, &m_TexId);
        // Port specific: keep the Renderer's texture shadow off the dead name.
        if (Renderer* r = Renderer::GetInstance()) {
            r->NotifyTextureDeleted((uint32_t)m_TexId);
        }
        m_TexId = 0;
    }
}

// Cache @0x0022a4f4: fill DataInfo dims, glGenTextures, upload pixels.
// Port specific: implements the binary Cache() body which calls FindBestFormat,
// fills DataInfo, then glGenTextures + glTexImage2D. The binary calls LockLayers
// on m_Source to get the parsed data; port does the same.
void Texture2D_Bada::Cache() {
    if (!m_Source.IsValid()) {
        return;
    }

    TextureSourceData* raw = m_Source->LockLayers();
    if (!raw) {
        return;
    }

    if (TextureFileFormat::IsTex2Produced(raw)) {
        // TODO: v1.6.1 0x0022b404 (Tex2Format::ReadFormatInternal) -- Tex2 GL upload not ported
        LOG_ERROR("TEXTURE/Cache", "Tex2 texture not supported (upload not ported)");
        m_Source->UnlockLayers(raw);
        return;
    }

    TextureFileFormat::Tex1Data* tex1 =
        static_cast<TextureFileFormat::Tex1Data*>(raw);

    if (tex1) {
        int width  = (int)tex1->info.apparentWidth;
        int height = (int)tex1->info.apparentHeight;
        const uint8_t* pixels = static_cast<const uint8_t*>(tex1->pixels);

        // Fill DataInfo in the base Texture with apparent dimensions.
        m_DataInfo.apparentWidth  = (uint32_t)width;
        m_DataInfo.apparentHeight = (uint32_t)height;
        m_DataInfo.rawWidth       = tex1->info.rawWidth;
        m_DataInfo.rawHeight      = tex1->info.rawHeight;

        // Unguarded on purpose: this is the ONLY writer of m_TexId on the
        // Cache() path, and gl_compat.h declares the GL entry points for the
        // __bada__ cross-build. Guarding it left m_TexId at 0 forever there, so
        // Texture2D_Bada::Set() always took its m_TexId==0 early-out and the
        // s_CurrentlySetTexture store (read unguarded by Renderer::DrawQuad)
        // was never reached.
        DisplayManager& dm = DisplayManager::GetInstance();

        if (m_TexId == 0) {
            glGenTextures(1, &m_TexId);
        }
        // Port specific: upload bind -- immediate, with Renderer shadow sync.
        if (Renderer* r = Renderer::GetInstance()) {
            r->BindTextureForUpload((uint32_t)m_TexId);
        } else {
            glBindTexture(GL_TEXTURE_2D, m_TexId);
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, dm.GetPlatformMagFilter());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, dm.GetPlatformMinFilter());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, dm.GetPlatformWrapS());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, dm.GetPlatformWrapT());

        switch (tex1->texFmt) {
            case 0x00: // RGB888
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                             GL_RGB, GL_UNSIGNED_BYTE, pixels);
                break;
            case 0x01: // RGBA8888
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                break;
            case 0x0f: { // RGBA5551
#if defined(FN_BIG_ENDIAN)
                std::vector<unsigned char> swapped((size_t)width * (size_t)height * 2);
                SwapPixels16(pixels, swapped.data(), (size_t)width * (size_t)height);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                             GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, swapped.data());
#else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                             GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, pixels);
#endif
                break;
            }
            case 0x10: { // RGBA4444 -> CPU-unpack to RGBA8888
                const size_t pixCount = (size_t)width * (size_t)height;
                std::vector<unsigned char> rgba(pixCount * 4);
                const unsigned short* src16 = reinterpret_cast<const unsigned short*>(pixels);
                size_t i;
                for (i = 0; i < pixCount; ++i) {
                    unsigned short p = src16[i];
#if defined(FN_BIG_ENDIAN)
                    // On-disk value is little-endian; the native load above
                    // assembled it byte-swapped, so swap back before unpacking.
                    p = Endian::fnByteSwap16(p);
#endif
                    unsigned char r = (unsigned char)((p >> 12) & 0xF);
                    unsigned char g = (unsigned char)((p >>  8) & 0xF);
                    unsigned char b = (unsigned char)((p >>  4) & 0xF);
                    unsigned char a = (unsigned char)((p >>  0) & 0xF);
                    rgba[i*4 + 0] = (r << 4) | r;
                    rgba[i*4 + 1] = (g << 4) | g;
                    rgba[i*4 + 2] = (b << 4) | b;
                    rgba[i*4 + 3] = (a << 4) | a;
                }
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                break;
            }
            case 0x11: { // RGB565
#if defined(FN_BIG_ENDIAN)
                std::vector<unsigned char> swapped((size_t)width * (size_t)height * 2);
                SwapPixels16(pixels, swapped.data(), (size_t)width * (size_t)height);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                             GL_RGB, GL_UNSIGNED_SHORT_5_6_5, swapped.data());
#else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                             GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
#endif
                break;
            }
#if defined(FRUIT_PLATFORM_WII)
            case TextureFileFormat::kGxtxTexFmt:
                // Port specific: "GXT1" pre-tiled native GX textures; actual
                // GX format travels in gxNativeFmt (see the identical case in
                // UploadTex1ToGL below).
                Wii_UploadTiledGX(m_TexId, pixels,
                                  (unsigned int)tex1->pixelsSize, width, height,
                                  tex1->gxNativeFmt);
                break;
#endif
            default:
                LOG_ERROR("TEXTURE/Cache", "unsupported format 0x%02x", (unsigned)tex1->texFmt);
                break;
        }
        CheckUploadError(0, width, height, (unsigned)tex1->texFmt);
    }

    m_Source->UnlockLayers(raw);
}

// SetSource @0x0022a7a8.
void Texture2D_Bada::SetSource(const Mortar::SmartPtr<TextureSource>& src, unsigned long /*param2*/) {
    ReleaseCache();
    m_Source = src;
    Cache();
}

} // namespace Bada
} // namespace Mortar

#ifndef __bada__
namespace {

// One row of the identity dump: a name (m_Path, or "<unnamed>" when the
// texture was loaded via LoadFromMemory/ParseTexBuffer and never got a path
// -- see Texture2D_Bada::Debug_ToString's own limits below) plus how many
// live instances share it and a capped sample of their m_TexId's.
struct GLTexGroupEntry {
    std::string name;
    int count;
    std::vector<GLuint> sampleIds;
    GLTexGroupEntry() : count(0) {}
};

bool GLTexGroupCountDesc(const GLTexGroupEntry& a, const GLTexGroupEntry& b) {
    if (a.count != b.count) return a.count > b.count;
    return a.name < b.name;
}

// Task #144 drained-backlog allow-list for the GameDestroy hard-fail gate
// (see FN::GLLiveTexture2D_AllExpected below and debug/GLHandleLeakCheck.h).
// Every entry is a Texture2D_Bada that legitimately survives to GameDestroy
// because the binary function that WOULD release it is dead code (zero
// call-site xrefs in v1.6.1) and defers the release to atexit -- see the
// PowerUpManager::UnloadTextures @0x00140b10 walk documented in GameDestroy
// (game/GameInitialise.cpp) for the full chain. Names are the exact
// Texture2D_Bada::m_Path value ("textures/<name>.tex", set by Texture::Load;
// TextureManager::LoadLocalisedTexture only prepends a "textures/<lang>/"
// dir when a localised file actually exists, which none of these have).
// A name dropping off this list because a future fix releases it faithfully
// is fine -- shrink the list, don't paper over a shrinking one with a count.
const char* const kExpectedLeakedTextureNames[] = {
    // PowerUp::m_Texture1 ("bar" attr, meter icon) -- PowerUp::UnloadTextures
    // @0x00118350 only null-guards m_pScreenEffect/m_pPurchaseInfo; it never
    // touches m_Texture1/m_Texture2.
    "textures/arcade_banana_meter_freeze.tex",
    "textures/arcade_banana_meter_frenzy.tex",
    "textures/arcade_banana_meter_scorex2.tex",
    // PowerUp::m_Texture2 ("popup" attr, word overlay) -- same reason.
    "textures/word_freeze.tex",
    "textures/word_frenzy.tex",
    "textures/word_scorex2.tex",
    // ScreenEffect clone images (EffectImage) cloned into a live
    // m_ActivePowerUps entry -- PowerUpManager::UnloadTextures walks only
    // m_AllPowerUps + m_ScreenEffectPool, and that walk has zero call-site
    // xrefs in v1.6.1 anyway, so a live clone's images are never released.
    "textures/clock_freeze.tex",
    "textures/ice_cover.tex",
    "textures/hud_x2_sign.tex",
};
const size_t kExpectedLeakedTextureCount =
    sizeof(kExpectedLeakedTextureNames) / sizeof(kExpectedLeakedTextureNames[0]);

bool IsExpectedLeakedTextureName(const std::string& name) {
    for (size_t i = 0; i < kExpectedLeakedTextureCount; ++i) {
        if (name == kExpectedLeakedTextureNames[i]) return true;
    }
    return false;
}

}  // namespace

namespace FN {

int GLLiveCount_Texture2D() { return (int)Mortar::Bada::LiveTexture2DSet().size(); }

// Identity dump for the leak guard. Texture2D_Bada carries no name of its own
// (m_PrimType/m_TexId/m_Pad5c/m_Source are all it has past the Texture2D base
// -- see Texture.h); the only identifying string reachable from a live
// instance is the base class's port-side m_Path (set by Texture::Load after a
// successful file load; left empty by the LoadFromMemory/ParseTexBuffer path,
// which is why some groups below print as "<unnamed>"). Debug_ToString()
// (vtable slot 6) is no help either -- it always returns the literal
// "Texture2D_Bada" (see the override above), not a per-instance name.
// Grouped by name because a pathological run can hold hundreds of instances
// of the same leaked path; a per-instance line would flood the log without
// adding information the group ID doesn't already carry.
void GLLiveLog_Texture2D(int maxLines) {
    std::map<std::string, GLTexGroupEntry> groups;
    std::set<Mortar::Bada::Texture2D_Bada*>::const_iterator it;
    for (it = Mortar::Bada::LiveTexture2DSet().begin();
         it != Mortar::Bada::LiveTexture2DSet().end(); ++it) {
        Mortar::Bada::Texture2D_Bada* tex = *it;
        std::string name = tex->m_Path.empty() ? std::string("<unnamed>") : tex->m_Path;
        GLTexGroupEntry& e = groups[name];
        e.name = name;
        e.count += 1;
        if (e.sampleIds.size() < 5) {
            e.sampleIds.push_back(tex->m_TexId);
        }
    }

    std::vector<GLTexGroupEntry> sorted;
    sorted.reserve(groups.size());
    std::map<std::string, GLTexGroupEntry>::const_iterator git;
    for (git = groups.begin(); git != groups.end(); ++git) {
        sorted.push_back(git->second);
    }
    std::sort(sorted.begin(), sorted.end(), GLTexGroupCountDesc);

    LOG_ERROR("GAMEINIT", "Texture2D_Bada leak identities: %d live instance(s), %d distinct name(s)",
              (int)Mortar::Bada::LiveTexture2DSet().size(), (int)sorted.size());

    int printed = 0;
    for (size_t i = 0; i < sorted.size() && printed < maxLines; ++i, ++printed) {
        const GLTexGroupEntry& e = sorted[i];
        std::string ids;
        for (size_t j = 0; j < e.sampleIds.size(); ++j) {
            if (j != 0) ids += ",";
            ids += std::to_string((unsigned)e.sampleIds[j]);
        }
        const char* more = (e.count > (int)e.sampleIds.size()) ? ",..." : "";
        LOG_ERROR("GAMEINIT", "  %s x%d (texId: %s%s)", e.name.c_str(), e.count, ids.c_str(), more);
    }
    if ((int)sorted.size() > printed) {
        LOG_ERROR("GAMEINIT", "  ... %d more distinct name(s) truncated", (int)sorted.size() - printed);
    }
}

// Task #144 hard-fail gate: the identity-set check GameDestroy asserts on.
// A bare count would pass if one allow-listed texture stopped leaking while
// an unrelated one started -- this checks every live name individually
// against kExpectedLeakedTextureNames above instead. Unnamed (m_Path-empty)
// instances are never expected, and are reported as "<unnamed>".
bool GLLiveTexture2D_AllExpected(std::vector<std::string>* outUnexpected) {
    std::set<std::string> unexpected;
    std::set<Mortar::Bada::Texture2D_Bada*>::const_iterator it;
    for (it = Mortar::Bada::LiveTexture2DSet().begin();
         it != Mortar::Bada::LiveTexture2DSet().end(); ++it) {
        Mortar::Bada::Texture2D_Bada* tex = *it;
        const std::string& name = tex->m_Path;
        if (!IsExpectedLeakedTextureName(name)) {
            unexpected.insert(name.empty() ? std::string("<unnamed>") : name);
        }
    }
    if (outUnexpected) {
        outUnexpected->assign(unexpected.begin(), unexpected.end());
    }
    return unexpected.empty();
}

}  // namespace FN
#endif

// ---------------------------------------------------------------------------
// Texture::Load factory + helpers (binary @0x0022a854 Texture2D::Load)
// ---------------------------------------------------------------------------
namespace Mortar {

// Upload a parsed Tex1Data to GL using a Texture2D_Bada. Called by Load() and LoadFromMemory().
// Port specific: GL boundary. Matches GPUafyTexture (0x001898d8) + TexFmtToGL (0x00189f78).
static Mortar::SmartPtr<Texture> UploadTex1ToGL(
        Bada::Texture2D_Bada* tex,
        const TextureFileFormat::Tex1Data* d,
        const char* pathForLog)
{
    int width  = (int)d->info.apparentWidth;
    int height = (int)d->info.apparentHeight;
    const uint8_t* raw = static_cast<const uint8_t*>(d->pixels);

    tex->m_DataInfo.apparentWidth  = (uint32_t)width;
    tex->m_DataInfo.apparentHeight = (uint32_t)height;
    tex->m_DataInfo.rawWidth       = d->info.rawWidth;
    tex->m_DataInfo.rawHeight      = d->info.rawHeight;

    // Unguarded on purpose: the other writer of m_TexId (Texture::Load goes
    // through here, not through Cache()). See the note in Cache().
    DisplayManager& dm = DisplayManager::GetInstance();

    if (tex->m_TexId == 0) {
        glGenTextures(1, &tex->m_TexId);
    }
    // Port specific: upload bind -- immediate, with Renderer shadow sync.
    if (Renderer* r = Renderer::GetInstance()) {
        r->BindTextureForUpload((uint32_t)tex->m_TexId);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex->m_TexId);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, dm.GetPlatformMagFilter());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, dm.GetPlatformMinFilter());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, dm.GetPlatformWrapS());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, dm.GetPlatformWrapT());

    switch (d->texFmt) {
        case 0x00: // RGB888
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                         GL_RGB, GL_UNSIGNED_BYTE, raw);
            break;
        case 0x01: // RGBA8888
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, raw);
            break;
        case 0x0f: { // RGBA5551
#if defined(FN_BIG_ENDIAN)
            std::vector<unsigned char> swapped((size_t)width * (size_t)height * 2);
            SwapPixels16(raw, swapped.data(), (size_t)width * (size_t)height);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, swapped.data());
#else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, raw);
#endif
            break;
        }
        case 0x10: { // RGBA4444 -> CPU-unpack to RGBA8888
            const size_t pixCount = (size_t)width * (size_t)height;
            std::vector<unsigned char> rgba(pixCount * 4);
            const unsigned short* src16 = reinterpret_cast<const unsigned short*>(raw);
            size_t i;
            for (i = 0; i < pixCount; ++i) {
                unsigned short p = src16[i];
#if defined(FN_BIG_ENDIAN)
                // On-disk value is little-endian; the native load above
                // assembled it byte-swapped, so swap back before unpacking.
                p = Endian::fnByteSwap16(p);
#endif
                unsigned char r = (unsigned char)((p >> 12) & 0xF);
                unsigned char g = (unsigned char)((p >>  8) & 0xF);
                unsigned char b = (unsigned char)((p >>  4) & 0xF);
                unsigned char a = (unsigned char)((p >>  0) & 0xF);
                rgba[i*4 + 0] = (r << 4) | r;
                rgba[i*4 + 1] = (g << 4) | g;
                rgba[i*4 + 2] = (b << 4) | b;
                rgba[i*4 + 3] = (a << 4) | a;
            }
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            break;
        }
        case 0x11: { // RGB565
#if defined(FN_BIG_ENDIAN)
            std::vector<unsigned char> swapped((size_t)width * (size_t)height * 2);
            SwapPixels16(raw, swapped.data(), (size_t)width * (size_t)height);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                         GL_RGB, GL_UNSIGNED_SHORT_5_6_5, swapped.data());
#else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0,
                         GL_RGB, GL_UNSIGNED_SHORT_5_6_5, raw);
#endif
            break;
        }
#if defined(FRUIT_PLATFORM_WII)
        case TextureFileFormat::kGxtxTexFmt:
            // Port specific: "GXT1" pre-tiled native GX textures
            // (stage-assets.py --wii + tools/lib/gx_encoder.py; reader
            // TextureFileFormat::ReadGxtx). All transcodable Tex1 game
            // textures plus the WebP-only UI widget art are decoded + tiled
            // at staging time, with the GX format (d->gxNativeFmt: RGB565=4
            // / RGB5A3=5 / RGBA8=6) preserving the source bit-depth; the
            // file bytes are already in GX tiled layout and upload directly
            // -- no glTexImage2D, no runtime tiling. width/height are the
            // true apparent dims (no isHd halving applies:
            // FN_ENABLE_HD_ASSETS is OFF on Wii and hd_* widget art is not
            // staged).
            Wii_UploadTiledGX(tex->m_TexId, raw,
                              (unsigned int)d->pixelsSize, width, height,
                              d->gxNativeFmt);
            break;
#endif
        default:
            LOG_ERROR("TEXTURE/Load", "unsupported format 0x%02x in '%s'", (unsigned)d->texFmt,
                      pathForLog ? pathForLog : "<memory>");
            return Mortar::SmartPtr<Texture>();
    }
    CheckUploadError(pathForLog, width, height, (unsigned)d->texFmt);

    return Mortar::SmartPtr<Texture>(tex);
}

// Texture2D::Load @0x0022a854.
// Binary flow: src null -> null SmartPtr; else operator new(100) -> Texture2D_Bada ctor
//   -> SetSource(src,param2).
// Port: we don't have a TextureSource at Load(path) time, so we create the Texture2D_Bada
// and call Cache() directly after parsing the Tex1 data.
// DIFFERS: binary calls SetSource which calls Cache(); port calls UploadTex1ToGL inline
//   (same GL result; SetSource/Cache is the correct binary path but TextureSource
//   setup for file-path-based loading is TODO: 0x0022a854).
Mortar::SmartPtr<Texture> Texture::Load(const char* path) {
    // v1.6.1: AlternativeTextureLoader::CreateLoader handles both the fast path
    // (Prefix/Postfix empty -> returns TextureLoader over original path) and the
    // slow path (Prefix/Postfix set -> SubstituteApparentSizeTextureSource).
    AsciiString pathStr(path);
    SmartPtr<TextureSource> src = AlternativeTextureLoader::CreateLoader(pathStr);

    if (!src.IsValid()) {
        // Port-specific fallback: try TextureOverloadPrefix path.
        // DIFFERS: binary has no TextureOverloadPrefix; SDL asset-root override.
        DisplayManager& dm = DisplayManager::GetInstance();
        if (dm.m_TextureOverloadPrefix[0] != '\0') {
            std::string altPath = std::string(dm.m_TextureOverloadPrefix) + path;
            return Texture::Load(altPath.c_str());
        }
        static OnceSet<256> s_missing;
        if (s_missing.First(StringHash(path))) {
            LOG_ERROR("TEXTURE/Load", "no such file '%s' (caller handles via IsValid)", path);
        }
        return Mortar::SmartPtr<Texture>();
    }

    // Lock the source to get parsed pixel data.
    TextureSourceData* raw = src->LockLayers();
    if (!raw) {
        LOG_ERROR("TEXTURE/Load", "failed to parse '%s'", path);
        return Mortar::SmartPtr<Texture>();
    }

    if (TextureFileFormat::IsTex2Produced(raw)) {
        // Tex2 reader yields a plain TextureSourceData, not Tex1Data; casting it would read past the object.
        // TODO: v1.6.1 0x0022b404 (Tex2Format::ReadFormatInternal) -- Tex2 GL upload not ported
        LOG_ERROR("TEXTURE/Load", "Tex2 texture not supported (upload not ported): '%s'", path);
        src->UnlockLayers(raw);
        return Mortar::SmartPtr<Texture>();
    }

    // TODO: re-verify v1.6.1 Mortar::TextureFileFormat format-dispatch address -- binary type-dispatch mechanism for multi-format raw*.
    TextureFileFormat::Tex1Data* tex1 =
        static_cast<TextureFileFormat::Tex1Data*>(raw);

    Mortar::SmartPtr<Texture> result;
    if (tex1) {
        Bada::Texture2D_Bada* t = new Bada::Texture2D_Bada();
        result = UploadTex1ToGL(t, tex1, path);
        if (!result.IsValid()) {
            delete t;
        } else {
#if !defined(__bada__)
            t->m_Path = path;
#endif
        }
    } else {
        // TODO: v1.6.1 TextureFileFormat::Tex3Format::ReadFormatInternal @0x0022bc6c -- Tex3 full decode + GL upload.
        // TODO: v1.6.1 TextureFileFormat::DDSFormat::ReadFormatInternal @0x0022c7d4 -- DDS full decode + GL upload.
        // TODO: v1.6.1 TextureFileFormat::Tex2Format::ReadFormatInternal @0x0022b404 -- Tex2 full decode + GL upload.
        LOG_INFO("TEXTURE/Load", "tex3/dds/tex2 format not yet decoded for '%s'"
                 " (TODO: 0x0022bc6c / 0x0022c7d4 / 0x0022b404)", path);
    }

    src->UnlockLayers(raw);
    return result;
}

// Binary @0x00189d80 Mortar::Texture::LoadFromMemory(void const*, int).
// DIFFERS: binary constructs Texture2DFromFile_Bada and parses via GPUafyTexture;
//   port calls ReadTex1Format directly (same logic, no TextureLoader wrapping needed
//   for memory blobs -- LoadFromMemory is never called with Tex3/Tex2/DDS data).
Mortar::SmartPtr<Texture> Texture::LoadFromMemory(void const* buf, int len) {
    return ParseTexBuffer(buf, (long)len, 0);
}

// ParseTexBuffer -- shared helper for LoadFromMemory and the test path.
Mortar::SmartPtr<Texture> Texture::ParseTexBuffer(const void* data, long size,
                                                  const char* pathForLog) {
    TextureSourceData* raw = TextureFileFormat::ReadTex1Format(data, (unsigned long)size);
    if (!raw) {
        return Mortar::SmartPtr<Texture>();
    }
    TextureFileFormat::Tex1Data* d = static_cast<TextureFileFormat::Tex1Data*>(raw);
    Bada::Texture2D_Bada* tex = new Bada::Texture2D_Bada();
    Mortar::SmartPtr<Texture> result = UploadTex1ToGL(tex, d, pathForLog);
    if (!result.IsValid()) {
        delete tex;
    }
    delete raw;
    return result;
}

// ParseTex3Buffer -- magic-check only; full decode is TODO.
// Binary: Mortar::TextureFileFormat::Tex3Format::Read @0x0022bd7c.
Mortar::SmartPtr<Texture> Texture::ParseTex3Buffer(const void* data, long size,
                                                    const char* pathForLog)
{
    TextureSourceData* raw = TextureFileFormat::ReadTex3Format(data, (unsigned long)size);
    if (!raw) {
        return Mortar::SmartPtr<Texture>();
    }
    // TODO: v1.6.1 TextureFileFormat::Tex3Format::ReadFormatInternal @0x0022bc6c -- Tex3Data GL upload path (no Tex3 assets in shipped packs).
    delete raw;
    (void)pathForLog;
    return Mortar::SmartPtr<Texture>();
}

} // namespace Mortar

// ASM-spec v1.6.1 GetTextureScale1to1 @ 0x0014fa48
// Returns Vec3(GetWidth(), GetHeight(), 0) for a valid texture; Vec3::Zero otherwise.
// Binary: (w*480)/480 = w, (h*320)/320 = h (compiler artefact -- nets to identity).
_Vector3<float> GetTextureScale1to1(Mortar::SmartPtr<Mortar::Texture> tex) {
    if (tex) {
        float w = (float)tex->GetWidth();
        float h = (float)tex->GetHeight();
        return _Vector3<float>(w, h, 0.0f);
    }
    return _Vector3<float>::Zero();
}
