/** Screen effects, color and LCD ghosting for the game picture.
 *
 * All of it is GE work: the CPU only builds small tables when a setting or
 * the picture's size changes. Everything lives in the VRAM a running game
 * leaves free, so nothing here costs core arena or module size.
 *
 *   core frame -> [color, at the game's size] -> [ghosting] -> screen
 *              -> [pattern] -> [CRT glow]
 */
#pragma once

#include "platform/psp/gu_renderer.h"

namespace rs::gfx {

class ScreenFx {
public:
    struct Settings {
        int effect = 0, strength = 1, color = 0, ghosting = 0;
        bool any() const { return effect || color || ghosting; }
    };

    /* Draws w x h pixels of `frame` at (dx, dy, dw, dh) with `s` applied.
     * `sequence` identifies the core frame: per-frame work runs once each.
     * False if nothing was drawn; draw the picture plainly instead. */
    bool draw(Renderer& r, const Texture& frame, int w, int h, u32 sequence,
              float dx, float dy, float dw, float dh, bool nearest,
              const Settings& s);
    /* VRAM contents were lost (sleep): build everything again. */
    void invalidate() { m_ready = false; }

private:
    struct Target { u8* px = nullptr; u32 bytes = 0; };
    /* A texture as the GE should read it, optionally through a table applied
     * to (texel >> shift) & mask. */
    struct Source {
        const void* px;
        int stride, texW, texH, psm;
        bool swizzled;
        const u32* table;
        int shift, mask;
    };
    struct Mesh {
        VertT* v = nullptr;
        float key[7] = {};
    };

    bool ensure(Target& t, u32 bytes);
    void bind(const Source& s, bool linear);
    void cover(float su, float sv, float dx, float dy, float dw, float dh,
              u32 tint);
    void setTarget(void* px, int stride, int psm, int w, int h);
    void picture(const Source& s, Mesh& mesh, float u, float v, float dx,
                 float dy, float dw, float dh, bool curved, bool linear,
                 u32 tint);
    bool buildTables(int psm, int color);

    Target m_mix, m_color, m_ghost, m_half, m_glow, m_scratch;
    u32*   m_mixTables = nullptr;      /* 3 x 256, then second stage 3 x 256 */
    u32*   m_maskPalette = nullptr;
    u8*    m_maskTexels = nullptr;
    Mesh   m_pictureMesh, m_glowMesh;

    bool   m_ready = false;            /* targets hold the last frame */
    bool   m_failed = false;           /* reported running out of VRAM */
    Settings m_last;
    int    m_w = 0, m_h = 0, m_psm = -1;
    int    m_tablePsm = -1, m_tableColor = 0;
    u32    m_sequence = 0;
    int    m_maskKey[4] = {-1, -1, -1, -1};
    float  m_boost = 0.f;
};

}  // namespace rs::gfx
