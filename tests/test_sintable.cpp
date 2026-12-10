// test_sintable.cpp -- pins the binary's 4096-entry sin LUT (v1.6.1 @0x0029b894)
// and Math::SinIdx/CosIdx (@0x002420ac/@0x002420d4). Pure CPU.
#include "math/MathUtil.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond) \
    do { if (!(cond)) { std::printf("FAIL (%s:%d): %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

static uint32_t Bits(float f) { uint32_t u; std::memcpy(&u, &f, sizeof(u)); return u; }

int main() {
    const uint32_t* t = Math::detail::g_SinTableBits;
    CHECK(t[0] == 0x00000000u);
    CHECK(t[1] == 0x3AC90FCAu);
    CHECK(t[1023] == 0x3F7FFFECu);
    CHECK(t[1024] == 0x3F800000u);
    CHECK(t[1025] == 0x3F7FFFECu);
    CHECK(t[2048] == 0x36321480u);
    CHECK(t[3072] == 0xBF800000u);
    CHECK(t[4095] == 0xBAC9C1DFu);

    for (unsigned k = 0; k < 4096; ++k) {
        uint16_t idx = (uint16_t)(16 * k);
        CHECK(Bits(SinIdx(idx)) == t[k]);
        CHECK(Bits(Math::SinIdx(idx)) == t[k]);
        // low 4 bits are ignored (no interpolation)
        CHECK(Bits(SinIdx((uint16_t)(idx + 15))) == t[k]);
        unsigned c = (k + 1024) & 0xFFF;
        CHECK(Bits(CosIdx(idx)) == t[c]);
        CHECK(Bits(Math::CosIdx(idx)) == t[c]);
    }
    CHECK(Bits(CosIdx(0xFFFF)) == t[((0xFFFFu >> 4) + 1024u) & 0xFFFu]);
    CHECK(Bits(CosIdx(0xFFFF)) == t[1023]);
    CHECK(Math::AsinIdx(0.5f) == 0 && Math::AcosIdx(0.5f) == 0);

    std::printf("test_sintable: PASS\n");
    return 0;
}
