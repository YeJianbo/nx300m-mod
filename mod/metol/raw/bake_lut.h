/* 33^3 RGB LUT kernel for baked JPEG colour: packed-table blend plus
 * in-place tetrahedral interpolation over packed RGB888 rows.
 *
 * rgb[] index layout follows the standard .cube line order (red
 * fastest): index = r + 33*g + 1089*b for grid coordinates 0..32, so a
 * loader can fill rgb[] sequentially from .cube lines. Protocol:
 *   1. fill rgb[] with the full-strength table,
 *   2. bake_lut_prepare(lut, strength) once per fill,
 *   3. bake_lut_apply(lut, rgb888, pixels) per packed row / image.
 * prepare() blends rgb[] in place toward the identity grid and builds
 * the per-value coordinate table, so changing strength means refilling
 * rgb[] from the loader's original table before calling it again.
 * strength 0 makes apply() leave every byte untouched.
 */
#ifndef NX_BAKE_LUT_H
#define NX_BAKE_LUT_H

#include <stdint.h>

typedef struct bake_lut {
    uint8_t rgb[33 * 33 * 33][3];
    /* Q16 grid coordinate per input value: round(v * 32 * 65536 / 255).
     * Base cell is coord >> 16, cell fraction is coord & 0xffff. */
    uint32_t coord[256];
    uint8_t strength;     /* clamped 0..100, set by prepare() */
    uint8_t coord_ready;  /* 1 once prepare() has built coord[] */
} bake_lut;

/* Round-to-nearest grid coordinate in Q16 (denominator 255 is odd, so
 * adding 127 rounds halves down, matching the exact fraction). */
static inline uint32_t bake_lut_coord_q16(unsigned v)
{
    return (v * 2097152u + 127u) / 255u;
}

/* Blend the filled table toward identity by strength (0..100, clamped)
 * and precompute the coordinate table used by apply(). The identity
 * node for axis a is a*255/32, kept exact instead of pre-rounded:
 *   blended = orig*s/100 + (a*255/32)*(100-s)/100
 *           = (orig*s*32 + a*255*(100-s) + 1600) / 3200, rounded.
 * Strength 100 keeps rgb[] byte-identical; strength 0 turns it into
 * the rounded identity grid (apply() still bypasses it, see below). */
static inline void bake_lut_prepare(bake_lut *lut, unsigned strength)
{
    unsigned s = strength > 100u ? 100u : strength;
    unsigned orig_scale = s * 32u;
    unsigned ident_scale = (100u - s) * 255u;
    unsigned i, r, g, b;

    if (!lut)
        return;
    for (i = 0; i < 256u; i++)
        lut->coord[i] = bake_lut_coord_q16(i);
    i = 0;
    for (b = 0; b < 33u; b++) {
        for (g = 0; g < 33u; g++) {
            for (r = 0; r < 33u; r++) {
                uint8_t *node = lut->rgb[i++];
                node[0] = (uint8_t)((node[0] * orig_scale +
                                     r * ident_scale + 1600u) / 3200u);
                node[1] = (uint8_t)((node[1] * orig_scale +
                                     g * ident_scale + 1600u) / 3200u);
                node[2] = (uint8_t)((node[2] * orig_scale +
                                     b * ident_scale + 1600u) / 3200u);
            }
        }
    }
    lut->strength = (uint8_t)s;
    lut->coord_ready = 1u;
}

/* In-place tetrahedral interpolation of packed RGB888 (3*pixels bytes).
 * Integer only, no division in the pixel loop: the Q16 cell fractions
 * are looked up per channel, sorted descending f0 >= f1 >= f2 along
 * axes with strides o0, o1, o2, and the four tetrahedron corners
 * (0,0,0), o0, o0+o1 and (1,1,1) are blended with weights
 * (65536-f0, f0-f1, f1-f2, f2), which sum to 65536, so the shifted
 * result with +32768 rounding always lands in 0..255. A value of 255
 * maps to base 31 with fraction exactly 65536 (the far corner).
 * A table that was filled but never prepared is used at full strength
 * via a stack coordinate table, keeping apply() correct standalone. */
static inline void bake_lut_apply(const bake_lut *lut, uint8_t *rgb,
                                  unsigned pixels)
{
    uint32_t local_coord[256];
    const uint32_t *coord = lut ? lut->coord : 0;
    unsigned p, i, vr, vg, vb, cr, cg, cb, br, bg, bb, fr, fg, fb;
    unsigned base, f0, f1, f2, o0, o1, o2, t;
    unsigned w0, w1, w2, w3;
    const uint8_t *c0, *c1, *c2, *c3;
    uint8_t *px;

    if (!lut || !rgb || !pixels)
        return;
    if (lut->coord_ready && lut->strength == 0u)
        return;
    if (!lut->coord_ready) {
        for (i = 0; i < 256u; i++)
            local_coord[i] = bake_lut_coord_q16(i);
        coord = local_coord;
    }
    px = rgb;
    for (p = 0; p < pixels; p++, px += 3) {
        vr = px[0];
        vg = px[1];
        vb = px[2];
        cr = coord[vr];
        cg = coord[vg];
        cb = coord[vb];
        br = cr >> 16;
        fr = cr & 0xffffu;
        if (br >= 32u) {
            br = 31u;
            fr = 65536u;
        }
        bg = cg >> 16;
        fg = cg & 0xffffu;
        if (bg >= 32u) {
            bg = 31u;
            fg = 65536u;
        }
        bb = cb >> 16;
        fb = cb & 0xffffu;
        if (bb >= 32u) {
            bb = 31u;
            fb = 65536u;
        }
        base = br + bg * 33u + bb * 1089u;
        f0 = fr;
        f1 = fg;
        f2 = fb;
        o0 = 1u;
        o1 = 33u;
        o2 = 1089u;
        if (f0 < f1) {
            t = f0; f0 = f1; f1 = t;
            t = o0; o0 = o1; o1 = t;
        }
        if (f1 < f2) {
            t = f1; f1 = f2; f2 = t;
            t = o1; o1 = o2; o2 = t;
        }
        if (f0 < f1) {
            t = f0; f0 = f1; f1 = t;
            t = o0; o0 = o1; o1 = t;
        }
        w0 = 65536u - f0;
        w1 = f0 - f1;
        w2 = f1 - f2;
        w3 = f2;
        c0 = lut->rgb[base];
        c1 = lut->rgb[base + o0];
        c2 = lut->rgb[base + o0 + o1];
        c3 = lut->rgb[base + 1123u];
        px[0] = (uint8_t)((w0 * c0[0] + w1 * c1[0] + w2 * c2[0] +
                           w3 * c3[0] + 32768u) >> 16);
        px[1] = (uint8_t)((w0 * c0[1] + w1 * c1[1] + w2 * c2[1] +
                           w3 * c3[1] + 32768u) >> 16);
        px[2] = (uint8_t)((w0 * c0[2] + w1 * c1[2] + w2 * c2[2] +
                           w3 * c3[2] + 32768u) >> 16);
    }
}

#endif
