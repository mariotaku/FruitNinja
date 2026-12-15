// GlyphFilters.h must be bit-identical to the literal per-texel versions of the
// v1.6.1 specs (the Ref* copies below). Header-only: no font, no GL.
#include "render/GlyphFilters.h"
#include <cstdio>
#include <cstdlib>

static void RefBlur(uint8_t* buf, int width, int height, int radius) {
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

    std::vector<uint8_t> tmp((size_t)width * (size_t)height);

    // Pass 1: vertical (buf -> tmp), clip rows [0,H).
    for (int x = 0; x < width; x++) {
        for (int y = 0; y < height; y++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++) {
                int sy = y + (k - radius);
                if (sy < 0 || sy >= height) continue;
                acc += (float)buf[sy * width + x] * wt[k];
            }
            int iv = (int)acc;
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            tmp[(size_t)y * width + x] = (uint8_t)iv;
        }
    }

    // Pass 2: horizontal (tmp -> buf), clip cols [0,W).
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            float acc = 0.0f;
            for (int k = 0; k < K; k++) {
                int sx = x + (k - radius);
                if (sx < 0 || sx >= width) continue;
                acc += (float)tmp[(size_t)y * width + sx] * wt[k];
            }
            int iv = (int)acc;
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            buf[(size_t)y * width + x] = (uint8_t)iv;
        }
    }
}

static void RefStrokes(uint8_t* buf, int width, int height, int radius) {
    if (radius <= 0 || width <= 0 || height <= 0) return;

    const std::vector<uint8_t> src(buf, buf + (size_t)width * (size_t)height);
    std::vector<float> dist((size_t)width * (size_t)height, 99999.0f);

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            float best = 99999.0f;
            bool found = false;
            for (int dy = -(radius + 1); dy <= (radius + 1); dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= height) continue;
                for (int dx = -(radius + 1); dx <= (radius + 1); dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= width) continue;
                    uint8_t cov = src[(size_t)yy * width + xx];
                    if (cov == 0) continue;
                    float d = sqrtf((float)(dx * dx + dy * dy)) - (float)cov / 255.0f;
                    if (!found || d < best) { best = d; found = true; }
                }
            }
            dist[(size_t)y * width + x] = found ? best : 99999.0f;
        }
    }

    const float R = (float)radius;
    for (int i = 0; i < width * height; i++) {
        float d = dist[i];
        uint8_t a;
        if (R <= d) {
            a = 0;
        } else {
            float t = powf(d / R, R + 1.0f);
            if (d >= 0.01f) {
                int iv = (int)((1.0f - t) * 255.0f);
                if (iv < 0) iv = 0;
                if (iv > 255) iv = 255;
                a = (uint8_t)iv;
            } else {
                a = 255;
            }
        }
        buf[i] = a;
    }
}

// A glyph-like cell: blank pad, a few soft-edged blobs, optionally noise.
static std::vector<uint8_t> MakeCell(int w, int h, int pad, int kind, unsigned seed) {
    std::vector<uint8_t> c((size_t)w * h, 0);
    std::srand(seed);
    for (int b = 0; b < 3 && kind != 0; b++) {
        const float cx = (float)(std::rand() % w), cy = (float)(std::rand() % h), r = 1.0f + (float)(std::rand() % 8);
        for (int y = pad; y < h - pad; y++) {
            for (int x = pad; x < w - pad; x++) {
                const float v = r + 0.5f - sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy));
                if (v > 0.0f) c[(size_t)y * w + x] = (uint8_t)std::max((int)c[(size_t)y * w + x], v >= 1.0f ? 255 : (int)(v * 255.0f));
                if (kind == 2 && std::rand() % 11 == 0) c[(size_t)y * w + x] = (uint8_t)(std::rand() % 256);
            }
        }
    }
    return c;
}

int main() {
    int cells = 0;
    for (int radius = 1; radius <= 12; radius++) {
        for (int kind = 0; kind < 3; kind++) {             // blank, blobs, blobs + noise
            for (unsigned seed = 1; seed <= 12; seed++) {
                const int pad = (seed % 3) ? radius : 0;   // also ink touching the edge
                const int w = 2 * pad + 1 + (int)(seed * 7) % 41, h = 2 * pad + 1 + (int)(seed * 5) % 37;
                const std::vector<uint8_t> src = MakeCell(w, h, pad, kind, seed * 31 + radius);
                std::vector<uint8_t> a = src, b = src;
                RefStrokes(&a[0], w, h, radius); Mortar::BuildStrokes(&b[0], w, h, radius);
                if (a != b) { std::printf("FAIL: strokes r=%d kind=%d seed=%u\n", radius, kind, seed); return 1; }
                a = src; b = src;
                RefBlur(&a[0], w, h, radius); Mortar::BuildBlur(&b[0], w, h, radius);
                if (a != b) { std::printf("FAIL: blur r=%d kind=%d seed=%u\n", radius, kind, seed); return 1; }
                cells++;
            }
        }
    }
    std::printf("PASS: %d cells identical\n", cells);
    return 0;
}
