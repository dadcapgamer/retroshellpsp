#include "platform/psp/gu_screen_fx.h"
#include "platform/psp/screen_fx_math.h"
#include "platform/psp/vram.h"
#include "runtime/log.h"

#include <pspgu.h>
#include <pspkernel.h>

#include <cstring>

namespace rs::gfx {

namespace {

constexpr int VTYPE =
    GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D;
constexpr int GRID_X = 16, GRID_Y = 12;
constexpr int MESH_VERTS = GRID_Y * (GRID_X + 1) * 2;
constexpr int MASK_TEX = 64;                    /* power of two around MASK */
constexpr float COLUMN = 32.f;                  /* see Renderer::spriteColumns */
constexpr u32 WHITE = 0xFFFFFFFFu;

u32 grey(float v) {
    const u32 c = u32(rsClamp(v, 0.f, 1.f) * 255.f + 0.5f);
    return 0xFF000000u | c << 16 | c << 8 | c;
}

void blendOff()  { sceGuDisable(GU_BLEND); }
void blendAdd() {
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, 0xFFFFFF, 0xFFFFFF);
}
void blendMultiply() {
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_OTHER_COLOR, GU_FIX, 0, 0);
}
void blendAlpha() {
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
}

}  // namespace

bool ScreenFx::ensure(Target& t, u32 bytes) {
    if (t.bytes >= bytes) return true;
    /* The texture region is a bump allocator, emptied when the game exits. */
    u8* px = static_cast<u8*>(vram::alloc(bytes, 64));
    if (!px) {
        if (!m_failed)
            RS_LOGW("screen effects: %u KB of video memory needed, %u KB free",
                    unsigned(bytes / 1024), unsigned(vram::available() / 1024));
        m_failed = true;
        return false;
    }
    std::memset(px, 0, bytes);
    sceKernelDcacheWritebackInvalidateRange(px, bytes);
    t.px = px;
    t.bytes = bytes;
    return true;
}

void ScreenFx::setTarget(void* px, int stride, int psm, int w, int h) {
    sceGuDrawBufferList(psm, px, stride);
    sceGuScissor(0, 0, w, h);
}

void ScreenFx::bind(const Source& s, bool linear) {
    if (s.table) {
        sceGuClutMode(GU_PSM_8888, s.shift, s.mask, 0);
        sceGuClutLoad(256 / 8, s.table);
    }
    sceGuTexMode(s.psm, 0, 0, s.swizzled ? 1 : 0);
    sceGuTexImage(0, s.texW, s.texH, s.stride, s.px);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGB);   /* frames carry no alpha */
    const int f = linear ? GU_LINEAR : GU_NEAREST;
    sceGuTexFilter(f, f);
    sceGuTexFlush();
}

/* The bound texture's (0, 0, su, sv) over a rectangle, in narrow columns. */
void ScreenFx::cover(float su, float sv, float dx, float dy, float dw, float dh,
                    u32 tint) {
    const int n = int((dw + COLUMN - 1.f) / COLUMN);
    if (n <= 0 || dh <= 0.f) return;
    auto* v = static_cast<VertT*>(sceGuGetMemory(n * 2 * int(sizeof(VertT))));
    for (int i = 0; i < n; i++) {
        const float x0 = float(i) * COLUMN;
        const float x1 = i == n - 1 ? dw : x0 + COLUMN;
        v[i * 2 + 0] = {su * x0 / dw, 0.f, tint, dx + x0, dy, 0.f};
        v[i * 2 + 1] = {su * x1 / dw, sv, tint, dx + x1, dy + dh, 0.f};
    }
    sceGuDrawArray(GU_SPRITES, VTYPE, n * 2, nullptr, v);
}

void ScreenFx::picture(const Source& s, Mesh& mesh, float u, float v, float dx,
                       float dy, float dw, float dh, bool curved, bool linear,
                       u32 tint) {
    bind(s, linear);
    if (!curved || !mesh.v) {
        cover(u, v, dx, dy, dw, dh, tint);
        return;
    }
    const float key[7] = {u, v, dx, dy, dw, dh, float(tint & 0xFF)};
    if (std::memcmp(key, mesh.key, sizeof key) != 0) {
        std::memcpy(mesh.key, key, sizeof key);
        VertT* out = mesh.v;
        for (int j = 0; j < GRID_Y; j++)
            for (int i = 0; i <= GRID_X; i++)
                for (int k = 0; k < 2; k++) {
                    const fx::CurvePoint p =
                        fx::curvePoint(i, j + k, GRID_X, GRID_Y, dw, dh);
                    *out++ = {p.u * u, p.v * v,
                              grey(p.shade * float(tint & 0xFF) / 255.f),
                              dx + (p.x + 1.f) * 0.5f * dw,
                              dy + (p.y + 1.f) * 0.5f * dh, 0.f};
                }
        sceKernelDcacheWritebackRange(mesh.v, MESH_VERTS * sizeof(VertT));
    }
    constexpr int STRIP = (GRID_X + 1) * 2;
    for (int j = 0; j < GRID_Y; j++)
        sceGuDrawArray(GU_TRIANGLE_STRIP, VTYPE, STRIP, nullptr,
                       mesh.v + j * STRIP);
}

bool ScreenFx::buildTables(int psm, int color) {
    if (m_tablePsm == psm && m_tableColor == color) return true;
    const int green = psm == GU_PSM_5650 ? 64 : 32;
    for (int c = 0; c < 3; c++)
        fx::mixTable(color, c, psm == GU_PSM_8888 ? 256 : c == 1 ? green : 32,
                     m_mixTables + c * 256);
    if (color == fx::COLOR_GBA)
        for (int c = 0; c < 3; c++)
            fx::encodeTable(c, m_mixTables + (3 + c) * 256);
    else
        fx::rampTable(color, m_mixTables + 3 * 256);
    sceKernelDcacheWritebackRange(m_mixTables, 6 * 256 * 4);
    m_tablePsm = psm;
    m_tableColor = color;
    return true;
}

bool ScreenFx::draw(Renderer& r, const Texture& frame, int w, int h,
                    u32 sequence, float dx, float dy, float dw, float dh,
                    bool nearest, const Settings& want) {
    /* Render targets are clipped to the screen's own size. */
    if (!want.any() || w <= 0 || h <= 0 || w > RS_SCREEN_W || h > RS_SCREEN_H)
        return false;
    Settings s = want;

    /* Tables, pattern and tube grids: about 32 KB, once. */
    if (!m_scratch.px) {
        constexpr u32 TABLES = 6 * 256 * 4, PALETTE = 256 * 4,
                      TEXELS = MASK_TEX * MASK_TEX,
                      MESH = (MESH_VERTS * sizeof(VertT) + 63u) & ~63u;
        if (!ensure(m_scratch, TABLES + PALETTE + TEXELS + MESH * 2))
            return false;
        u8* p = m_scratch.px;
        m_mixTables = reinterpret_cast<u32*>(p);
        m_maskPalette = reinterpret_cast<u32*>(p += TABLES);
        m_maskTexels = p += PALETTE;
        m_pictureMesh.v = reinterpret_cast<VertT*>(p += TEXELS);
        m_glowMesh.v = reinterpret_cast<VertT*>(p += MESH);
    }
    if (!m_ready) {
        m_tablePsm = -1;
        m_maskKey[0] = -1;
        m_pictureMesh.key[4] = m_glowMesh.key[4] = 0.f;
    }

    /* Working pictures in a few fixed sizes, so a core that changes
     * resolution does not keep taking new video memory. Three of the middle
     * size (PC Engine reaches 352x242) still fit beside everything else;
     * the small one leaves room for the handhelds' border. */
    const bool small = w <= 256 && h <= 160, medium = w <= 384 && h <= 256;
    const int stride = small ? 256 : medium ? 384 : 512;
    const u32 bytes = u32(stride) * (small ? 160u : medium ? 256u : 272u) * 4u;
    if (s.color && !(ensure(m_mix, bytes) &&
                     (s.color != fx::COLOR_GBA || ensure(m_color, bytes))))
        s.color = 0;
    if (s.ghosting && !ensure(m_ghost, bytes)) s.ghosting = 0;
    constexpr int HALF_W = 256, HALF_H = 136, GLOW_W = 128, GLOW_H = 68;
    bool glow = s.effect >= fx::CRT_PVM && ensure(m_half, HALF_W * HALF_H * 2) &&
                ensure(m_glow, GLOW_W * GLOW_H * 4);

    const bool sameShape = m_ready && m_w == w && m_h == h &&
                           m_psm == frame.psm && m_last.color == s.color &&
                           m_last.ghosting == s.ghosting;
    const bool newFrame = !sameShape || m_sequence != sequence;
    const bool newGlow = newFrame || m_last.effect < fx::CRT_PVM;

    sceGuEnable(GU_TEXTURE_2D);
    const int texW = int(rsNextPow2(u32(stride)));
    const auto target = [&](const Target& t) {
        return Source{t.px, stride, texW, 256 < h ? 512 : 256, GU_PSM_8888,
                      false, nullptr, 0, 0};
    };
    const float fw = float(w), fh = float(h);
    Source src{frame.pixels, frame.texW, frame.texW, frame.texH, frame.psm,
               frame.swizzled, nullptr, 0, 0};

    if (s.color) {
        buildTables(frame.psm, s.color);
        const bool gba = s.color == fx::COLOR_GBA;
        if (newFrame) {
            /* Each channel in turn, read as an index into its own table. */
            static const u8 SHIFT_5551[3] = {0, 5, 10}, SHIFT_5650[3] = {0, 5, 11},
                            SHIFT_8888[3] = {0, 8, 16};
            const bool wide = frame.psm == GU_PSM_8888;
            const bool is565 = frame.psm == GU_PSM_5650;
            const u8* shift = wide ? SHIFT_8888 : is565 ? SHIFT_5650 : SHIFT_5551;
            setTarget(m_mix.px, stride, GU_PSM_8888, w, h);
            for (int c = 0; c < 3; c++) {
                Source in = src;
                in.psm = wide ? GU_PSM_T32 : GU_PSM_T16;
                in.table = m_mixTables + c * 256;
                in.shift = shift[c];
                in.mask = wide ? 0xFF : is565 && c == 1 ? 0x3F : 0x1F;
                if (c == 0) blendOff(); else blendAdd();
                bind(in, false);
                cover(fw, fh, 0.f, 0.f, fw, fh, WHITE);
            }
            if (gba) {
                setTarget(m_color.px, stride, GU_PSM_8888, w, h);
                for (int c = 0; c < 3; c++) {
                    Source in = target(m_mix);
                    in.psm = GU_PSM_T32;
                    in.table = m_mixTables + (3 + c) * 256;
                    in.shift = c * 8;
                    in.mask = 0xFF;
                    if (c == 0) blendOff(); else blendAdd();
                    bind(in, false);
                    cover(fw, fh, 0.f, 0.f, fw, fh, WHITE);
                }
            }
        }
        src = target(gba ? m_color : m_mix);
    }

    if (s.ghosting) {
        if (newFrame) {
            /* The new frame over what the screen still shows, as a slow LCD
             * would: the old one keeps 35% or 50%, then fades away. */
            setTarget(m_ghost.px, stride, GU_PSM_8888, w, h);
            const u32 alpha = !sameShape ? 255u : s.ghosting == 2 ? 128u : 166u;
            blendAlpha();
            bind(src, false);
            cover(fw, fh, 0.f, 0.f, fw, fh, alpha << 24 | 0x00FFFFFFu);
        }
        src = target(m_ghost);
    }
    if (s.color >= fx::COLOR_FIRST_TINT) {
        src.psm = GU_PSM_T32;             /* brightness, through the ramp */
        src.table = m_mixTables + 3 * 256;
        src.shift = 8;
        src.mask = 0xFF;
    }

    /* Glow: a quarter-size copy times itself, so only bright parts are left. */
    const float hw = float((w + 1) / 2), hh = float((h + 1) / 2);
    const float gw = float((w + 3) / 4), gh = float((h + 3) / 4);
    const Source half{m_half.px, HALF_W, HALF_W, 256, GU_PSM_5650, false,
                      nullptr, 0, 0};
    const Source small4{m_glow.px, GLOW_W, GLOW_W, 128, GU_PSM_8888, false,
                        nullptr, 0, 0};
    if (glow && newGlow) {
        blendOff();
        setTarget(m_half.px, HALF_W, GU_PSM_5650, int(hw), int(hh));
        bind(src, true);
        cover(fw, fh, 0.f, 0.f, hw, hh, WHITE);
        setTarget(m_glow.px, GLOW_W, GU_PSM_8888, int(gw), int(gh));
        bind(half, true);
        cover(hw, hh, 0.f, 0.f, gw, gh, WHITE);
        blendMultiply();
        cover(hw, hh, 0.f, 0.f, gw, gh, WHITE);
    }

    r.resetState();                       /* back to the screen */
    sceGuEnable(GU_TEXTURE_2D);
    if (s.effect) {
        const int key[4] = {s.effect, s.strength,
                            fx::period(dw / fw), fx::period(dh / fh)};
        if (std::memcmp(key, m_maskKey, sizeof key) != 0) {
            std::memcpy(m_maskKey, key, sizeof key);
            fx::Mask mask;
            fx::buildMask(mask, s.effect, s.strength, dw / fw, dh / fh);
            for (int y = 0; y < fx::MASK; y++)
                std::memcpy(m_maskTexels + y * MASK_TEX,
                            mask.index + y * fx::MASK, fx::MASK);
            std::memcpy(m_maskPalette, mask.palette, sizeof mask.palette);
            sceKernelDcacheWritebackRange(m_maskTexels, MASK_TEX * MASK_TEX);
            sceKernelDcacheWritebackRange(m_maskPalette, sizeof mask.palette);
            m_boost = mask.boost;
        }
    } else {
        m_boost = 0.f;
    }

    /* The GE can double the picture as it draws: brighter for the pattern to
     * darken again, without drawing it twice. */
    const bool curved = s.effect == fx::CRT_TV;
    blendOff();
    if (m_boost > 0.f) sceGuEnable(GU_FRAGMENT_2X);
    picture(src, m_pictureMesh, fw, fh, dx, dy, dw, dh, curved,
            curved || !nearest,
            m_boost > 0.f ? grey((1.f + m_boost) * 0.5f) : WHITE);
    if (m_boost > 0.f) sceGuDisable(GU_FRAGMENT_2X);

    if (s.effect) {
        const Source tile{m_maskTexels, MASK_TEX, MASK_TEX, MASK_TEX, GU_PSM_T8,
                          false, m_maskPalette, 0, 0xFF};
        const int x0 = rsClamp(int(dx), 0, RS_SCREEN_W);
        const int y0 = rsClamp(int(dy), 0, RS_SCREEN_H);
        const int x1 = rsClamp(int(dx + dw + 0.999f), x0, RS_SCREEN_W);
        const int y1 = rsClamp(int(dy + dh + 0.999f), y0, RS_SCREEN_H);
        const int nx = (x1 - x0 + fx::MASK - 1) / fx::MASK;
        const int ny = (y1 - y0 + fx::MASK - 1) / fx::MASK;
        blendMultiply();
        bind(tile, false);
        if (nx > 0 && ny > 0) {
            auto* v = static_cast<VertT*>(
                sceGuGetMemory(nx * ny * 2 * int(sizeof(VertT))));
            int n = 0;
            for (int y = y0; y < y1; y += fx::MASK)
                for (int x = x0; x < x1; x += fx::MASK) {
                    const int cw = x1 - x < fx::MASK ? x1 - x : fx::MASK;
                    const int ch = y1 - y < fx::MASK ? y1 - y : fx::MASK;
                    v[n++] = {0.f, 0.f, WHITE, float(x), float(y), 0.f};
                    v[n++] = {float(cw), float(ch), WHITE, float(x + cw),
                              float(y + ch), 0.f};
                }
            sceGuDrawArray(GU_SPRITES, VTYPE, n, nullptr, v);
        }
    }
    if (glow) {
        blendAdd();
        picture(small4, m_glowMesh, gw, gh, dx, dy, dw, dh, curved, true,
                grey(fx::glowAmount(s.effect, s.strength)));
    }
    r.resetState();

    m_ready = true;
    m_last = s;
    m_w = w;
    m_h = h;
    m_psm = frame.psm;
    m_sequence = sequence;
    return true;
}

}  // namespace rs::gfx
