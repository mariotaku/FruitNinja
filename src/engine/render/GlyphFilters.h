// Shadow/glow and outline filters for TTF glyph cells (FontCacheObjectTTF.cpp).
// Header-only so tests/test_glyph_filters.cpp can check them against the literal
// versions of the specs below.
#ifndef MORTAR_GLYPH_FILTERS_H
#define MORTAR_GLYPH_FILTERS_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Mortar {

// BuildBlur -- separable squared-tent blur filter for shadow/glow glyph rasterisation.
// ASM-spec v1.6.1 Mortar::BuildBlur @0x0024f030:
//   K = 2*radius+1; per-tap weight w = clamp((1 - |radius-i|/radius) + 0.2, 0, 1); wt = w*w;
//   normalize wt so sum==1; two-pass separable convolution (vertical pass then horizontal
//   pass), samples clipped at the buffer edge (no wrap/extend); output floored at 0.
// Port specific: the binary packs coverage into the high byte of a 16-bit pixel
// (px=(cov<<8)|0xFF) and filters only that byte; the port's atlas glyph buffer is
// already a plain 8-bit coverage byte per pixel (FontInterface.h "glyph atlas is
// RGBA" note), so the filter runs directly on it -- identical weights/math, only the
// storage width differs.
// Port specific: same sums in the same order, but the vertical pass walks whole rows
// and rows without ink are skipped (they add 0).
inline void BuildBlur(uint8_t* buf, int width, int height, int radius) {
    if (radius <= 0 || width <= 0 || height <= 0) return;

    const int K = 2 * radius + 1;
    std::vector<float> wt((size_t)K);
    float sum = 0.0f;
    for (int i = 0; i < K; i++) {
        int d = radius - i;
        if (d < 0) d = -d;
        float w = (1.0f - (float)d / (float)radius) + 0.2f;
        if (w < 0.0f) w = 0.0f;
        if (w > 1.0f) w = 1.0f;
        wt[i] = w * w;
        sum += wt[i];
    }
    if (sum > 0.0f) {
        for (int i = 0; i < K; i++) wt[i] /= sum;
    }

    std::vector<char> ink((size_t)height);
    for (int y = 0; y < height; y++) {
        const uint8_t* row = buf + (size_t)y * width;
        ink[y] = std::count(row, row + width, 0) != width;
    }

    // Pass 1: vertical (buf -> tmp), clip rows [0,H).
    std::vector<uint8_t> tmp((size_t)width * (size_t)height);
    std::vector<float> acc((size_t)width);
    for (int y = 0; y < height; y++) {
        std::fill(acc.begin(), acc.end(), 0.0f);
        for (int k = 0; k < K; k++) {
            const int sy = y + (k - radius);
            if (sy < 0 || sy >= height || !ink[sy]) continue;
            const uint8_t* src = buf + (size_t)sy * width;
            const float w = wt[k];
            for (int x = 0; x < width; x++) acc[x] += (float)src[x] * w;
        }
        uint8_t* dst = &tmp[(size_t)y * width];
        for (int x = 0; x < width; x++) dst[x] = (uint8_t)std::min((int)acc[x], 255);
    }

    // Pass 2: horizontal (tmp -> buf), clip cols [0,W).
    for (int y = 0; y < height; y++) {
        const uint8_t* src = &tmp[(size_t)y * width];
        uint8_t* dst = buf + (size_t)y * width;
        for (int x = 0; x < width; x++) {
            const int k0 = std::max(0, radius - x);
            const int k1 = std::min(K, width - x + radius);
            float a = 0.0f;
            for (int k = k0; k < k1; k++) a += (float)src[x + k - radius] * wt[k];
            dst[x] = (uint8_t)std::min((int)a, 255);
        }
    }
}

// ASM-spec v1.6.1 FontCacheObjectTTF::BuildStrokes @0x0024edb8 (SDF outline; uint8_t coverage buf W*H, texel radius R):
//  pass1: for each px, best = min over dy,dx in [-(R+1)..R+1] of ( sqrt(dx*dx+dy*dy) - cov(yy,xx)/255 ),
//         counting only texels with cov!=0; dist = found ? best : 99999
//  pass2: if (R <= dist) a=0; else { t=pow(dist/R, R+1); a = dist>=0.01 ? max(0,(int)((1-t)*255)) : 255 }  buf[i]=a
// Port specific: same result, from the ink's side: every ink texel lowers `best` around
// itself. A texel with four opaque neighbours is skipped, because one of them is closer to
// any other pixel. Visiting the whole square for every pixel instead took most of a 190 ms
// freeze when the bonus screen first drew its text on a TV. Texels R+1 or more away can
// only give dist >= R, i.e. a=0, so the disc below is enough.
inline void BuildStrokes(uint8_t* buf, int width, int height, int radius) {
    if (radius <= 0 || width <= 0 || height <= 0) return;

    const int m = radius + 1;
    const int side = 2 * m + 1;
    std::vector<float> dist((size_t)(side * side));
    for (int i = 0; i < side * side; i++) {
        const int dx = i % side - m, dy = i / side - m;
        dist[i] = sqrtf((float)(dx * dx + dy * dy));
    }

    const float R = (float)radius;
    const int stride = width + 2 * m;   // a margin, so the disc needs no bounds checks
    std::vector<float> best((size_t)stride * (size_t)(height + 2 * m), R);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            const uint8_t* p = buf + (size_t)y * width + x;
            if (*p == 0) continue;
            const float cov = (float)*p / 255.0f;
            float* centre = &best[(size_t)(y + m) * stride + x + m];
            *centre = std::min(*centre, 0.0f - cov);
            if (*p == 255 && x > 0 && x < width - 1 && y > 0 && y < height - 1
                && p[-1] == 255 && p[1] == 255 && p[-width] == 255 && p[width] == 255) continue;
            for (int dy = -m; dy <= m; dy++) {
                const float* d = &dist[(size_t)((dy + m) * side)];
                float* row = centre + dy * stride - m;
                for (int i = 0; i < side; i++) {
                    const float v = d[i] - cov;
                    row[i] = v < row[i] ? v : row[i];
                }
            }
        }
    }

    for (int y = 0; y < height; y++) {
        const float* row = &best[(size_t)(y + m) * stride + m];
        for (int x = 0; x < width; x++) {
            uint8_t a = 255;
            if (row[x] >= R) {
                a = 0;
            } else if (row[x] >= 0.01f) {
                const int iv = (int)((1.0f - powf(row[x] / R, R + 1.0f)) * 255.0f);
                a = (uint8_t)std::max(0, std::min(iv, 255));
            }
            buf[(size_t)y * width + x] = a;
        }
    }
}

} // namespace Mortar

#endif
