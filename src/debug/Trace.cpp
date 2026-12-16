// Port specific: gameplay scenario trace recorder (tests only). See Trace.h.
#include "debug/Trace.h"

#if !defined(__bada__)

#include <cstdarg>
#include <cstdlib>

namespace fn {
namespace trace {

namespace {

struct RngAggregate {
    unsigned int n;
    uint32_t     h;
};

const uint32_t kFnvOffset = 2166136261u;
const uint32_t kFnvPrime  = 16777619u;

std::FILE*   s_Sink      = NULL;
int          s_Tick      = 0;
bool         s_RngDetail = false;
RngAggregate s_Rng[2];   // [0] = 'g', [1] = 'w'

void ResetRng() {
    for (int i = 0; i < 2; ++i) {
        s_Rng[i].n = 0;
        s_Rng[i].h = kFnvOffset;
    }
}

uint32_t MixWord(uint32_t h, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        h ^= (v >> (i * 8)) & 0xFFu;
        h *= kFnvPrime;
    }
    return h;
}

void FlushRng() {
    static const char kSrc[2] = { 'g', 'w' };
    for (int i = 0; i < 2; ++i) {
        if (s_Rng[i].n == 0) continue;
        std::fprintf(s_Sink, "%d rng src=%c n=%u h=%08x\n",
                     s_Tick, kSrc[i], s_Rng[i].n, (unsigned int)s_Rng[i].h);
    }
    ResetRng();
}

} // namespace

void SetSink(std::FILE* sink) {
    if (s_Sink) {
        FlushRng();
        std::fflush(s_Sink);
    }
    s_Sink = sink;
    s_Tick = 0;
    ResetRng();
    const char* detail = std::getenv("FN_TRACE_RNG_DETAIL");
    s_RngDetail = detail && detail[0] && detail[0] != '0';
}

void BeginTick(int tick) {
    if (s_Sink) FlushRng();
    s_Tick = tick;
}

void Finish() {
    if (!s_Sink) return;
    FlushRng();
    std::fflush(s_Sink);
}

void Emit(const char* kind, const char* fmt, ...) {
    if (!s_Sink) return;
    std::fprintf(s_Sink, "%d %s", s_Tick, kind);
    if (fmt && fmt[0]) {
        std::fputc(' ', s_Sink);
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(s_Sink, fmt, ap);
        va_end(ap);
    }
    std::fputc('\n', s_Sink);
}

void Rng(char src, uint32_t max, uint32_t result) {
    if (!s_Sink) return;
    if (s_RngDetail) {
        Emit("rng", "src=%c max=%u r=%u", src, (unsigned int)max, (unsigned int)result);
        return;
    }
    RngAggregate& a = s_Rng[src == 'g' ? 0 : 1];
    ++a.n;
    a.h = MixWord(a.h, max);
    a.h = MixWord(a.h, result);
}

} // namespace trace
} // namespace fn

#endif // !__bada__
