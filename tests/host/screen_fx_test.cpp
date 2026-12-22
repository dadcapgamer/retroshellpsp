#include "src/platform/psp/screen_fx_math.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace rs::fx;

namespace {

int ch(uint32_t p, int c) { return int(p >> (8 * c)) & 255; }

/* EmuStation 0.9.4's color function, evaluated directly. */
void reference(int color, const float in[3], float out[3]) {
    static const float M[3][3] = {
        {0.80f, 0.17f, 0.03f}, {0.10f, 0.76f, 0.14f}, {0.06f, 0.16f, 0.78f}};
    assert(color == COLOR_GBA);
    for (int c = 0; c < 3; c++) {
        float sum = 0.f;
        for (int i = 0; i < 3; i++)
            sum += M[c][i] * std::pow(in[i], 2.6f) * 0.97f;
        out[c] = std::pow(sum, 1.f / 2.2f) * 255.f;
    }
}

void testGbaColor() {
    static uint32_t mix[3][256], enc[3][256];
    for (int c = 0; c < 3; c++) {
        mixTable(COLOR_GBA, c, 32, mix[c]);
        encodeTable(c, enc[c]);
    }
    double total = 0;
    int n = 0;
    for (int r = 0; r < 32; r++)
        for (int g = 0; g < 32; g++)
            for (int b = 0; b < 32; b++) {
                int sum[3], out[3] = {};
                for (int c = 0; c < 3; c++) {
                    sum[c] = ch(mix[0][r], c) + ch(mix[1][g], c) + ch(mix[2][b], c);
                    if (sum[c] > 255) sum[c] = 255;
                }
                for (int c = 0; c < 3; c++)       /* added up, as the GE does */
                    for (int k = 0; k < 3; k++) out[k] += ch(enc[c][sum[c]], k);
                const float in[3] = {r / 31.f, g / 31.f, b / 31.f};
                float want[3];
                reference(COLOR_GBA, in, want);
                for (int c = 0; c < 3; c++) {
                    total += std::fabs(out[c] - want[c]);
                    n++;
                }
                if (!r && !g && !b) assert(!out[0] && !out[1] && !out[2]);
            }
    std::printf("GBA screen: mean error %.2f of 255\n", total / n);
    assert(total / n < 1.0);
}

void testTints() {
    for (int color = COLOR_FIRST_TINT; color < SETTINGS[COLOR].count; color++)
        for (int levels : {32, 64, 256}) {
            static uint32_t mix[3][256], ramp[256];
            int white = 0;
            for (int c = 0; c < 3; c++) {
                mixTable(color, c, levels, mix[c]);
                assert(ch(mix[c][0], 0) == 0);
                white += ch(mix[c][levels - 1], 1);
            }
            assert(white == 255);     /* white reaches the ramp's last color */
            rampTable(color, ramp);
            for (int i = 1; i < 256; i++)
                assert(ch(ramp[i], 1) >= ch(ramp[i - 1], 1) || color == 5);
        }
    uint32_t dmg[256];
    rampTable(COLOR_FIRST_TINT, dmg);
    assert(dmg[0] == rgb(15, 56, 15) && dmg[255] == rgb(155, 188, 15));
}

void testMasks() {
    for (int effect = SCANLINES; effect <= CRT_TV; effect++)
        for (float scale : {1.f, 1.5f, 1.7f, 1.875f, 3.f, 6.f}) {
            float previous = 2.f;
            for (int s = 0; s < 3; s++) {
                static Mask m;
                buildMask(m, effect, s, scale, scale);
                assert(m.colors >= 2 && m.colors <= 256);
                assert(m.boost >= 0.f && m.boost <= 1.f);
                assert((effect < LCD3X) == (m.boost == 0.f));
                double sum = 0;
                for (uint8_t i : m.index) {
                    assert(i < m.colors);
                    for (int c = 0; c < 3; c++) sum += ch(m.palette[i], c);
                }
                const float average = float(sum / (MASK * MASK * 3 * 255.));
                assert(average > 0.25f && average < previous);  /* stronger */
                previous = average;
                /* Lines are even: each repeats after one period exactly. */
                const int p = effect == CRT_TV ? 12 : period(scale);
                for (int y = 0; y + p < MASK; y++)
                    assert(!std::memcmp(m.index + y * MASK,
                                        m.index + (y + p) * MASK, MASK));
            }
        }
    /* LCD3x: every third of a pixel favors its own color. */
    static Mask m;
    buildMask(m, LCD3X, 1, 1.7f, 1.7f);
    for (int x = 0; x < 3; x++)
        for (int c = 0; c < 3; c++)
            if (c != x)
                assert(ch(m.palette[m.index[x]], x) > ch(m.palette[m.index[x]], c));
}

void testCurve() {
    constexpr int NX = 16, NY = 12;
    const CurvePoint mid = curvePoint(NX / 2, NY / 2, NX, NY, 408.f, 272.f);
    assert(std::fabs(mid.x) < 1e-3f && std::fabs(mid.y) < 1e-3f);
    const CurvePoint left = curvePoint(0, NY / 2, NX, NY, 408.f, 272.f);
    assert(std::fabs(left.x + 1.f) < 1e-3f);
    const CurvePoint corner = curvePoint(0, 0, NX, NY, 408.f, 272.f);
    assert(corner.x > -0.97f && corner.y > -0.97f && corner.shade < mid.shade);
    for (int j = 0; j <= NY; j++)
        for (int i = 0; i <= NX; i++) {
            const CurvePoint p = curvePoint(i, j, NX, NY, 408.f, 272.f);
            assert(p.u >= -1e-5f && p.u <= 1.00001f && p.v >= -1e-5f && p.v <= 1.00001f);
            assert(std::fabs(p.x) <= 1.0001f && std::fabs(p.y) <= 1.0001f);
            assert(p.shade > 0.5f && p.shade <= 1.f);
        }
}

void testSettings() {
    for (const Setting& s : SETTINGS) {
        assert(indexOf(s, "") == s.fallback && indexOf(s, "nonsense") == s.fallback);
        for (int i = 0; i < s.count; i++)
            assert(indexOf(s, s.values[i].value) == i);
    }
}

}  // namespace

int main() {
    testGbaColor();
    testTints();
    testMasks();
    testCurve();
    testSettings();
    return 0;
}
