/** Screen effects: options, lookup tables and patterns.
 *
 * Ported from EmuStation 0.9.4 (src/runner/video.c, MIT), whose LCD3x follows
 * Gigaherz's public-domain shader. No PSP headers here, so the host tests can
 * check the numbers.
 *
 * What differs from EmuStation, and why: a game pixel covers 1-2 screen
 * pixels on the PSP, not 3-5 as on the Vita. Stretching a pattern over the
 * game's lines at such a scale gives uneven bands, so patterns here repeat
 * every whole number of screen pixels (at least two), each holding the
 * average of EmuStation's pattern over the part it covers.
 */
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace rs::fx {

enum Effect : int { OFF, SCANLINES, LCD_GRID, LCD3X, CRT_PVM, CRT_TV };
enum Color : int { COLOR_OFF, COLOR_GBA, COLOR_FIRST_TINT };

struct Choice { const char* value; const char* label; };
struct Setting {
    const char* key;      /* in config.json, beside "scale" and "filter" */
    const char* label;
    const char* help;
    const Choice* values;
    int count;
    int fallback;
};

namespace detail {
constexpr Choice EFFECTS[] = {
    {"off", "Off"}, {"scanlines", "Scanlines"}, {"lcd", "LCD grid"},
    {"lcd3x", "LCD3x"}, {"crt", "CRT (PVM)"}, {"crt_curved", "CRT (TV)"}};
constexpr Choice STRENGTHS[] = {
    {"light", "Light"}, {"medium", "Medium"}, {"strong", "Strong"}};
constexpr Choice COLORS[] = {
    {"off", "Off"}, {"gba", "GBA screen"}, {"dmg", "Game Boy green"},
    {"pocket", "Game Boy Pocket"}, {"light", "Game Boy Light"},
    {"red", "Red on black"}, {"sepia", "Sepia"}, {"grey", "Greyscale"}};
constexpr Choice GHOSTS[] = {
    {"off", "Off"}, {"light", "Light"}, {"strong", "Strong"}};
}  // namespace detail

enum SettingIndex : int { EFFECT, STRENGTH, COLOR, GHOSTING, SETTING_COUNT };
constexpr Setting SETTINGS[SETTING_COUNT] = {
    {"fx_effect", "Screen effect", "Looks of old screens and TVs.",
     detail::EFFECTS, 6, 0},
    {"fx_strength", "Effect strength", "How strong the effect is.",
     detail::STRENGTHS, 3, 1},
    {"fx_color", "Color", "GBA screen is darker and softer, like the "
     "original. The others tint the picture.", detail::COLORS, 8, 0},
    {"fx_ghosting", "LCD ghosting", "A faint trail behind moving things, "
     "like an old handheld.", detail::GHOSTS, 3, 0},
};

/* What the focused choice of a setting does. */
inline const char* helpFor(int setting, int value) {
    static const char* const EFFECT_HELP[] = {
        SETTINGS[EFFECT].help,
        "The dark lines between rows on a CRT TV.",
        "The gaps between pixels on a handheld's screen.",
        "A handheld's red, green and blue stripes.",
        "A sharp studio monitor: color stripes and glowing highlights.",
        "A home TV: curved, with rounded corners and softer pixels."};
    if (setting == EFFECT && value >= 0 && value < 6) return EFFECT_HELP[value];
    return SETTINGS[setting].help;
}

inline int indexOf(const Setting& s, const char* value) {
    for (int i = 0; i < s.count; i++)
        if (std::strcmp(s.values[i].value, value) == 0) return i;
    return s.fallback;
}

/* --- color --------------------------------------------------------------- */

/* GE byte order: red in the low byte, opaque. */
inline uint32_t rgb(int r, int g, int b) {
    return 0xFF000000u | uint32_t(b) << 16 | uint32_t(g) << 8 | uint32_t(r);
}
inline int toByte(float v) {
    return v <= 0.f ? 0 : v >= 1.f ? 255 : int(v * 255.f + 0.5f);
}

/* First stage: what input channel `channel` (0 red, 1 green, 2 blue), at each
 * of its `levels`, adds to the sum. For the GBA screen the sum is linear
 * light, with every color bleeding into the others; for a tint it is
 * brightness, in all three channels. */
inline void mixTable(int color, int channel, int levels, uint32_t out[256]) {
    static const float BLEED[3][3] = {
        {0.80f, 0.17f, 0.03f}, {0.10f, 0.76f, 0.14f}, {0.06f, 0.16f, 0.78f}};
    static const float LUMA[3] = {0.299f, 0.587f, 0.114f};
    for (int i = 0; i < 256; i++) {
        const float v = float(i < levels ? i : levels - 1) / float(levels - 1);
        if (color == COLOR_GBA) {
            const float lin = std::pow(v, 2.6f) * 0.97f;
            out[i] = rgb(toByte(BLEED[0][channel] * lin),
                         toByte(BLEED[1][channel] * lin),
                         toByte(BLEED[2][channel] * lin));
        } else {
            const int y = toByte(LUMA[channel] * v);
            out[i] = rgb(y, y, y);
        }
    }
}

/* GBA screen, second stage: linear light back to screen values, for one
 * output channel (the other two stay zero, so the three results add up). */
inline void encodeTable(int channel, uint32_t out[256]) {
    for (int i = 0; i < 256; i++)
        out[i] = 0xFF000000u |
                 uint32_t(toByte(std::pow(float(i) / 255.f, 1.f / 2.2f)))
                     << (8 * channel);
}

/* Tints, second stage: brightness to a ramp of four colors, darkest first. */
inline void rampTable(int color, uint32_t out[256]) {
    static const uint8_t TINTS[6][4][3] = {
        {{15, 56, 15}, {48, 98, 48}, {139, 172, 15}, {155, 188, 15}},
        {{32, 32, 28}, {84, 88, 70}, {148, 156, 122}, {200, 208, 176}},
        {{0, 36, 48}, {0, 98, 112}, {40, 168, 160}, {130, 226, 206}},
        {{0, 0, 0}, {90, 0, 0}, {180, 10, 10}, {255, 40, 30}},
        {{34, 22, 12}, {104, 74, 46}, {178, 144, 104}, {240, 220, 186}},
        {{0, 0, 0}, {85, 85, 85}, {170, 170, 170}, {255, 255, 255}}};
    const auto& pal = TINTS[color - COLOR_FIRST_TINT];
    for (int i = 0; i < 256; i++) {
        const float t = float(i) / 255.f * 3.f;
        const int k = t >= 3.f ? 2 : int(t);
        int c[3];
        for (int j = 0; j < 3; j++)
            c[j] = int(float(pal[k][j]) +
                       float(pal[k + 1][j] - pal[k][j]) * (t - float(k)) + 0.5f);
        out[i] = rgb(c[0], c[1], c[2]);
    }
}

/* --- patterns -------------------------------------------------------------- */

/* The picture is multiplied by a MASK x MASK tile, one texel per screen pixel,
 * repeated: every pattern period used here (2, 3, 4 and 6) divides 48. */
constexpr int MASK = 48;

/* Screen pixels per game pixel, as a whole pattern period. */
inline int period(float scale) {
    const int p = int(scale + 0.5f);
    return p < 2 ? 2 : p > 4 ? 4 : p;
}

struct Mask {
    uint8_t  index[MASK * MASK];
    uint32_t palette[256];
    int      colors;
    float    boost;       /* extra brightness for the picture under it, 0-1 */
};

/* Average of f over cell `i` of `n` equal cells of 0..1. */
template <class F>
float cellAverage(int i, int n, F f) {
    constexpr int STEPS = 48;
    float sum = 0.f;
    for (int s = 0; s < STEPS; s++)
        sum += f((float(i) + (float(s) + 0.5f) / STEPS) / float(n));
    return sum / STEPS;
}

/* Builds the tile for `effect` at `strength` (0-2), with the picture drawn at
 * scaleX by scaleY screen pixels per game pixel. */
inline void buildMask(Mask& m, int effect, int strength, float scaleX,
                      float scaleY) {
    constexpr float TAU = 6.2831853f;
    const int s = strength < 0 || strength > 2 ? 1 : strength;
    const int px = period(scaleX), py = period(scaleY);
    float row[4] = {1.f, 1.f, 1.f, 1.f};
    float col[4][3];
    for (auto& c : col) c[0] = c[1] = c[2] = 1.f;
    int colPeriod = 1;
    float gap = 1.f;                         /* CRT (TV) slot breaks */

    /* A line's depth over its height: EmuStation's four steps. */
    const auto rows = [&](float depth, float third) {
        for (int i = 0; i < py; i++)
            row[i] = 1.f - depth * cellAverage(i, py, [&](float t) {
                return t < 0.5f ? 0.f : t < 0.75f ? third : 1.f;
            });
    };
    const auto stripes = [&](float other) {  /* one color per screen pixel */
        colPeriod = 3;
        for (int i = 0; i < 3; i++)
            for (int c = 0; c < 3; c++) col[i][c] = i == c ? 1.f : other;
    };
    float restore = 0.f;                     /* share of lost light won back */
    switch (effect) {
        case SCANLINES: {
            static const float D[3] = {0.35f, 0.55f, 0.75f};
            rows(D[s], 0.5f);
            break;
        }
        case LCD_GRID: {
            static const float D[3] = {0.3f, 0.45f, 0.65f};
            rows(D[s], 0.f);
            colPeriod = px;
            for (int i = 0; i < px; i++)
                col[i][0] = col[i][1] = col[i][2] =
                    1.f - D[s] * cellAverage(i, px, [](float t) {
                        return t < 0.75f ? 0.f : 1.f;
                    });
            break;
        }
        case LCD3X: {
            static const float KC[3] = {6.f, 4.f, 2.5f}, KR[3] = {24.f, 16.f, 10.f};
            colPeriod = 3;
            for (int i = 0; i < 3; i++)
                for (int c = 0; c < 3; c++)
                    /* Each color peaks in the middle of its own third. */
                    col[i][c] = (KC[s] + cellAverage(i, 3, [&](float t) {
                        return std::cos(TAU * (t - (float(c) + 0.5f) / 3.f));
                    })) / (KC[s] + 1.f);
            for (int i = 0; i < py; i++)
                row[i] = (KR[s] + cellAverage(i, py, [&](float t) {
                    return std::sin(TAU * t);
                })) / (KR[s] + 1.f);
            restore = 0.6f;
            break;
        }
        case CRT_PVM: {
            static const float M[3] = {0.75f, 0.6f, 0.45f}, D[3] = {0.35f, 0.5f, 0.65f};
            stripes(M[s]);
            rows(D[s], 0.5f);
            restore = 0.7f;
            break;
        }
        case CRT_TV: {
            static const float M[3] = {0.8f, 0.65f, 0.5f}, G[3] = {0.85f, 0.75f, 0.65f},
                               D[3] = {0.3f, 0.45f, 0.6f};
            stripes(M[s]);
            rows(D[s], 0.5f);
            gap = G[s];
            restore = 0.7f;
            break;
        }
        default: break;
    }

    m.colors = 0;
    float sum = 0.f;
    for (int y = 0; y < MASK; y++)
        for (int x = 0; x < MASK; x++) {
            float v = row[y % py];
            if (((y + ((x / 3) & 1) * 2) & 3) == 3) v *= gap;
            const float* c = col[x % colPeriod];
            const uint32_t p = rgb(toByte(c[0] * v), toByte(c[1] * v),
                                   toByte(c[2] * v));
            sum += (c[0] + c[1] + c[2]) * v / 3.f;
            int i = 0;
            while (i < m.colors && m.palette[i] != p) i++;
            if (i == m.colors) m.palette[m.colors++] = p;
            m.index[y * MASK + x] = uint8_t(i);
        }
    for (int i = m.colors; i < 256; i++) m.palette[i] = 0xFFFFFFFFu;
    const float average = sum / float(MASK * MASK);
    m.boost = (1.f / average - 1.f) * restore;
    if (m.boost > 1.f) m.boost = 1.f;
}

/* CRT glow over the picture, 0-1. */
inline float glowAmount(int effect, int strength) {
    static const float G[2][3] = {{0.35f, 0.45f, 0.55f}, {0.45f, 0.55f, 0.65f}};
    return effect < CRT_PVM ? 0.f : G[effect - CRT_PVM][strength];
}

/* --- CRT (TV) tube ----------------------------------------------------------- */

struct CurvePoint { float u, v, x, y, shade; };   /* u, v 0-1; x, y -1..1 */

/* Grid point (i, j) of nx by ny cells, closer together near the edges. The
 * middle of each edge stays put and the corners pull in, so the edges bow
 * outward; corners are rounded, and the shade darkens towards them.
 * `w`, `h`: picture size in pixels, for round (not oval) corners. */
inline CurvePoint curvePoint(int i, int j, int nx, int ny, float w, float h) {
    constexpr float K = 0.07f, HALF_PI = 1.5707963f;
    const float tx = 2.f * float(i) / float(nx) - 1.f;
    const float ty = 2.f * float(j) / float(ny) - 1.f;
    float sx = 0.5f * tx + 0.5f * std::sin(tx * HALF_PI);
    float sy = 0.5f * ty + 0.5f * std::sin(ty * HALF_PI);
    CurvePoint p{(sx + 1.f) * 0.5f, (sy + 1.f) * 0.5f, 0.f, 0.f, 1.f};
    const float hw = w * 0.5f, hh = h * 0.5f;
    const float rad = (hw < hh ? hw : hh) * 0.09f;
    const float ex = std::fabs(sx * hw) - (hw - rad);
    const float ey = std::fabs(sy * hh) - (hh - rad);
    if (ex > 0.f && ey > 0.f) {
        const float k = (ex > ey ? ex : ey) / std::sqrt(ex * ex + ey * ey);
        sx = std::copysign(hw - rad + ex * k, sx) / hw;
        sy = std::copysign(hh - rad + ey * k, sy) / hh;
    }
    const float r2 = sx * sx + sy * sy;
    const float f = (1.f - K * r2) / (1.f - K);
    p.x = sx * f;
    p.y = sy * f;
    p.shade = 1.f - 0.1f * r2 - 0.05f * r2 * r2;
    return p;
}

}  // namespace rs::fx
