#include "movie.h"

#include <algorithm>
#include <cmath>
#include <cstring>

void XaSound::sector(const uint8_t *data, std::vector<int16_t> &out)
{
    static const int32_t A[4] = {0, 60, 115, 98}, B[4] = {0, 0, -52, -55};
    for (int group = 0; group < 18; group++, data += 128) {
        int16_t part[8][28];
        for (int unit = 0; unit < 8; unit++) {
            const uint8_t head = data[4 + unit];
            const int side = unit & 1, shift = (head & 15) > 12 ? 9 : head & 15, filter = head >> 4 & 3;
            for (int i = 0; i < 28; i++) {
                const int nibble = data[16 + i * 4 + unit / 2] >> (unit & 1 ? 4 : 0) & 15;
                const int32_t from = (int16_t)(nibble << 12) >> shift;
                const int32_t v = from + ((last[side] * A[filter] + before_last[side] * B[filter] + 32) >> 6);
                before_last[side] = last[side];
                last[side] = std::clamp(v, -32768, 32767);
                part[unit][i] = (int16_t)last[side];
            }
        }
        for (int unit = 0; unit < 8; unit += 2)
            for (int i = 0; i < 28; i++)
                out.push_back(part[unit][i]), out.push_back(part[unit + 1][i]);
    }
}

namespace {
const uint8_t ZIGZAG[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                            35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
// By the place in the codes, as the game gives it to the chip; the same for brightness and colour
const uint8_t SCALE[64] = {2,  16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27, 27, 27, 26, 26, 26, 26, 27, 27, 27, 29, 29, 29, 34, 34, 34, 29,
                           29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38, 37, 35, 35, 34, 35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83};

int tenbit(uint16_t v) { return (int)((v & 0x3FF) ^ 0x200) - 0x200; }

struct Waves {
    float at[8][8];             // [place][wave]
    Waves()
    {
        for (int x = 0; x < 8; x++)
            for (int u = 0; u < 8; u++)
                at[x][u] = (float)((u ? 0.5 : std::sqrt(0.125)) * std::cos((2 * x + 1) * u * 3.14159265358979 / 16));
    }
};

// One block from the codes, turned back from waves to 64 values. false: there is none left
bool block(const uint16_t *&p, const uint16_t *end, float *to)
{
    static const Waves waves;
    while (p < end && *p == 0xFE00)             // filling between blocks
        p++;
    if (p >= end)
        return false;
    float in[64] = {};
    const int scale = *p >> 10;
    in[0] = (float)(tenbit(*p++) * SCALE[0]);
    for (int k = 0; p < end && *p != 0xFE00;) {
        k += (*p >> 10) + 1;
        if (k > 63)
            break;
        in[ZIGZAG[k]] = (float)(tenbit(*p++) * SCALE[k] * scale) / 8;
    }
    if (p < end)
        p++;
    float rows[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            float v = 0;
            for (int u = 0; u < 8; u++)
                v += in[y * 8 + u] * waves.at[x][u];
            rows[y * 8 + x] = v;
        }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            float v = 0;
            for (int u = 0; u < 8; u++)
                v += rows[u * 8 + x] * waves.at[y][u];
            to[y * 8 + x] = v;
        }
    return true;
}
}

bool mdec_picture(const uint16_t *codes, size_t count, int w, int h, uint8_t *rgb)
{
    const uint16_t *p = codes, *end = codes + count;
    for (int left = 0; left < w; left += 16)
        for (int top = 0; top < h; top += 16) {
            float red[64], blue[64], light[4][64];
            if (!block(p, end, red) || !block(p, end, blue))
                return false;
            for (float *l : {light[0], light[1], light[2], light[3]})
                if (!block(p, end, l))
                    return false;
            for (int y = 0; y < 16 && top + y < h; y++)
                for (int x = 0; x < 16 && left + x < w; x++) {
                    // colour has half as many points: between them it is mixed, which the chip does not do
                    const float cx = std::clamp((x - 0.5f) / 2, 0.0f, 7.0f), cy = std::clamp((y - 0.5f) / 2, 0.0f, 7.0f);
                    const int x0 = (int)cx, y0 = (int)cy, x1 = std::min(x0 + 1, 7), y1 = std::min(y0 + 1, 7);
                    auto colour = [&](const float *c) {
                        const float a = c[y0 * 8 + x0] + (c[y0 * 8 + x1] - c[y0 * 8 + x0]) * (cx - (float)x0);
                        const float b = c[y1 * 8 + x0] + (c[y1 * 8 + x1] - c[y1 * 8 + x0]) * (cx - (float)x0);
                        return a + (b - a) * (cy - (float)y0);
                    };
                    const float r = colour(red), b = colour(blue), l = light[y / 8 * 2 + x / 8][y % 8 * 8 + x % 8] + 128;
                    const float all[3] = {l + 1.402f * r, l - 0.3437f * b - 0.7143f * r, l + 1.772f * b};
                    for (int i = 0; i < 3; i++)
                        rgb[((size_t)(top + y) * w + left + x) * 3 + i] = (uint8_t)std::clamp(all[i] + 0.5f, 0.0f, 255.0f);
                }
        }
    return true;
}
