/*
 * libgl: the S3TC block encoder (see gl_s3tc.h).
 *
 * Colour: a block of one colour takes the endpoint pair whose palette colour
 * is nearest to it (tables built on first use). Any other block starts with
 * its extremes along its principal axis as endpoints; every texel takes the
 * nearest palette colour, and the endpoints are fitted again to those
 * indices by least squares (the best 5:6:5 pair around the solution) for as
 * long as the error falls; a block whose texels all take one colour is
 * fitted as a block of its mean colour. Palettes are the ones the GPU
 * decodes: 5:6:5 widened by bit replication, the thirds (or the half, in
 * DXT1's three-colour mode) between.
 *
 * Alpha (DXT5): eight values between the extremes, fitted the same way and
 * then stepped by one either way while that helps; where the block has
 * texels near 0 or 255, also six values between the extremes of the others
 * plus 0 and 255, and the one with the smaller error is kept.
 *
 * On the game textures this was measured on, the error is lower than
 * XGCompressRect's (the S3 quantizer) at about a tenth of its time.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_s3tc.h"

#include <stddef.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/xgl.h>

namespace xgl {

namespace {

inline int iabs(int v) { return v < 0 ? -v : v; }
inline int clamp255(float v) { return v <= 0.0f ? 0 : v >= 255.0f ? 255 : (int)(v + 0.5f); }

inline int expand5(int c) { return (c << 3) | (c >> 2); }
inline int expand6(int c) { return (c << 2) | (c >> 4); }

// The 5- or 6-bit value that widens nearest to an 8-bit one.
int nearest5(int v)
{
    int t = v * 31 + 128, q = (t + (t >> 8)) >> 8, best = q, err = iabs(expand5(q) - v);
    if (q > 0 && iabs(expand5(q - 1) - v) < err)
        best = q - 1, err = iabs(expand5(q - 1) - v);
    if (q < 31 && iabs(expand5(q + 1) - v) < err)
        best = q + 1;
    return best;
}

int nearest6(int v)
{
    int t = v * 63 + 128, q = (t + (t >> 8)) >> 8, best = q, err = iabs(expand6(q) - v);
    if (q > 0 && iabs(expand6(q - 1) - v) < err)
        best = q - 1, err = iabs(expand6(q - 1) - v);
    if (q < 63 && iabs(expand6(q + 1) - v) < err)
        best = q + 1;
    return best;
}

inline uint16_t pack565(int r, int g, int b)
{
    return (uint16_t)(nearest5(r) << 11 | nearest6(g) << 5 | nearest5(b));
}

inline void unpack565(uint16_t c, int *o)
{
    o[0] = expand5(c >> 11);
    o[1] = expand6((c >> 5) & 63);
    o[2] = expand5(c & 31);
}

// One colour: [v] = the endpoint pair whose two-thirds point is nearest v.
// Of pairs equally near, the closer pair wins: GPUs that interpolate at
// less than 8 bits then stray least from it.
uint8_t g_one5[256][2], g_one6[256][2];
bool g_tablesBuilt;

// Each entry is stored once, final: two threads that build the tables at the
// same time (xglCompressS3TC runs on any thread) only write the same values.
void build_one(uint8_t (*table)[2], int size, int (*expand)(int))
{
    for (int v = 0; v < 256; v++) {
        int best = 0x7FFFFFFF, ba = 0, bb = 0;
        for (int a = 0; a < size; a++) {
            for (int b = 0; b < size; b++) {
                int ea = expand(a), eb = expand(b);
                int err = iabs((2 * ea + eb) / 3 - v) * 100 + iabs(ea - eb) * 3;
                if (err < best) {
                    best = err;
                    ba = a;
                    bb = b;
                }
            }
        }
        table[v][0] = (uint8_t)ba;
        table[v][1] = (uint8_t)bb;
    }
}

void build_tables()
{
    build_one(g_one5, 32, expand5);
    build_one(g_one6, 64, expand6);
    g_tablesBuilt = true;
}

// Palette colours: four (two endpoints, thirds between) or three (the half
// between; the fourth is DXT1's transparent black, never matched).
void palette(uint16_t c0, uint16_t c1, bool three, int p[4][3])
{
    unpack565(c0, p[0]);
    unpack565(c1, p[1]);
    for (int k = 0; k < 3; k++) {
        if (three) {
            p[2][k] = (p[0][k] + p[1][k]) / 2;
            p[3][k] = 0;
        } else {
            p[2][k] = (2 * p[0][k] + p[1][k]) / 3;
            p[3][k] = (p[0][k] + 2 * p[1][k]) / 3;
        }
    }
}

// Each texel's nearest palette colour (2 bits a texel, texel 0 lowest);
// texels in `skip` take index 3 (transparent). Returns the squared error.
// The palette colours lie evenly on the line between the endpoints (to
// within their rounding), so a texel's nearest is the one nearest its
// projection onto that line.
uint32_t match(const uint8_t *rgba, const int p[4][3], bool three, uint32_t skip, uint32_t *mask)
{
    // Palette index at each step from endpoint 1 (step 0) to endpoint 0.
    static const uint32_t STEPS4[4] = { 1, 3, 2, 0 };
    static const uint32_t STEPS3[3] = { 1, 2, 0 };
    const uint32_t *steps = three ? STEPS3 : STEPS4;
    const int last = three ? 2 : 3;
    int dir[3] = { p[0][0] - p[1][0], p[0][1] - p[1][1], p[0][2] - p[1][2] };
    int len = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
    // The nearest step is (2 last along + len) / (2 len), clamped to 0..last:
    // step k or more when 2 last along >= (2k - 1) len. Compared, not divided
    // (a division a texel is most of this loop's time on a Pentium III).
    const int len3 = 3 * len, len5 = last == 3 ? 5 * len : 0x7FFFFFFF;
    uint32_t m = 0, total = 0;
    for (int i = 0; i < 16; i++) {
        const uint8_t *t = rgba + i * 4;
        uint32_t index = 3, err = 0;
        if (!(skip >> i & 1)) {
            index = 0;
            if (len) {
                int along = (t[0] - p[1][0]) * dir[0] + (t[1] - p[1][1]) * dir[1] + (t[2] - p[1][2]) * dir[2];
                int v = 2 * last * along;
                index = steps[(v >= len) + (v >= len3) + (v >= len5)];
            }
            int dr = t[0] - p[index][0], dg = t[1] - p[index][1], db = t[2] - p[index][2];
            err = (uint32_t)(dr * dr + dg * dg + db * db);
        }
        m |= index << (2 * i);
        total += err;
    }
    *mask = m;
    return total;
}

// The endpoints that fit the texels best (least squares) for their indices.
// False when every texel has the same weight (nothing to solve).
bool refit(const uint8_t *rgba, uint32_t mask, bool three, uint32_t skip, uint16_t *c0, uint16_t *c1)
{
    // Endpoint 0's weight for each index, in thirds (or halves).
    static const int W4[4] = { 3, 0, 2, 1 };
    static const int W3[4] = { 2, 0, 1, 0 };
    const int *w = three ? W3 : W4;
    const int s = three ? 2 : 3;
    int aa = 0, bb = 0, ab = 0, x0[3] = { 0, 0, 0 }, x1[3] = { 0, 0, 0 };
    for (int i = 0; i < 16; i++) {
        if (skip >> i & 1)
            continue;
        int a = w[(mask >> (2 * i)) & 3], b = s - a;
        aa += a * a;
        bb += b * b;
        ab += a * b;
        for (int k = 0; k < 3; k++) {
            x0[k] += a * rgba[i * 4 + k];
            x1[k] += b * rgba[i * 4 + k];
        }
    }
    int det = aa * bb - ab * ab;
    if (det == 0)
        return false;
    float f = (float)s / (float)det;
    // Each channel's error is a quadratic in its two endpoints,
    //   sum (s x - a E0 - b E1)^2 = aa E0^2 + 2 ab E0 E1 + bb E1^2
    //                               - 2 s (x0 E0 + x1 E1) + const,
    // so the grid pair nearest the solution that has the least error is
    // found among the grid values either side of it.
    int q[2][3];
    for (int k = 0; k < 3; k++) {
        const int size = k == 1 ? 64 : 32;
        const bool six = k == 1;
        int v0 = clamp255((float)(bb * x0[k] - ab * x1[k]) * f), v1 = clamp255((float)(aa * x1[k] - ab * x0[k]) * f);
        int n0 = six ? nearest6(v0) : nearest5(v0), n1 = six ? nearest6(v1) : nearest5(v1);
        int best = 0x7FFFFFFF;
        for (int d0 = -1; d0 <= 1; d0++) {
            int g0 = n0 + d0;
            if (g0 < 0 || g0 >= size)
                continue;
            int e0 = six ? expand6(g0) : expand5(g0);
            for (int d1 = -1; d1 <= 1; d1++) {
                int g1 = n1 + d1;
                if (g1 < 0 || g1 >= size)
                    continue;
                int e1 = six ? expand6(g1) : expand5(g1);
                int cost = aa * e0 * e0 + 2 * ab * e0 * e1 + bb * e1 * e1 - 2 * s * (x0[k] * e0 + x1[k] * e1);
                if (cost < best) {
                    best = cost;
                    q[0][k] = g0;
                    q[1][k] = g1;
                }
            }
        }
    }
    *c0 = (uint16_t)(q[0][0] << 11 | q[0][1] << 5 | q[0][2]);
    *c1 = (uint16_t)(q[1][0] << 11 | q[1][1] << 5 | q[1][2]);
    return true;
}

// The texels farthest apart along the block's principal axis (of the texels
// not in `skip`), as endpoints.
void principal_endpoints(const uint8_t *rgba, uint32_t skip, uint16_t *c0, uint16_t *c1)
{
    int n = 0, s[3] = { 0, 0, 0 }, q[6] = { 0, 0, 0, 0, 0, 0 }, lo[3] = { 255, 255, 255 }, hi[3] = { 0, 0, 0 };
    for (int i = 0; i < 16; i++) {
        if (skip >> i & 1)
            continue;
        int r = rgba[i * 4], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2];
        n++;
        s[0] += r;
        s[1] += g;
        s[2] += b;
        q[0] += r * r;
        q[1] += r * g;
        q[2] += r * b;
        q[3] += g * g;
        q[4] += g * b;
        q[5] += b * b;
        lo[0] = r < lo[0] ? r : lo[0];
        hi[0] = r > hi[0] ? r : hi[0];
        lo[1] = g < lo[1] ? g : lo[1];
        hi[1] = g > hi[1] ? g : hi[1];
        lo[2] = b < lo[2] ? b : lo[2];
        hi[2] = b > hi[2] ? b : hi[2];
    }
    // n^2 times the covariance.
    float cov[6] = { (float)(n * q[0] - s[0] * s[0]), (float)(n * q[1] - s[0] * s[1]), (float)(n * q[2] - s[0] * s[2]),
                     (float)(n * q[3] - s[1] * s[1]), (float)(n * q[4] - s[1] * s[2]), (float)(n * q[5] - s[2] * s[2]) };
    // Power iteration from the bounding box's diagonal.
    float v[3] = { (float)(hi[0] - lo[0]), (float)(hi[1] - lo[1]), (float)(hi[2] - lo[2]) };
    bool found = false;
    for (int it = 0; it < 4; it++) {
        float r = v[0] * cov[0] + v[1] * cov[1] + v[2] * cov[2];
        float g = v[0] * cov[1] + v[1] * cov[3] + v[2] * cov[4];
        float b = v[0] * cov[2] + v[1] * cov[4] + v[2] * cov[5];
        float m = r < 0 ? -r : r, mg = g < 0 ? -g : g, mb = b < 0 ? -b : b;
        m = mg > m ? mg : m;
        m = mb > m ? mb : m;
        if (m <= 0.0f)
            break;
        m = 1.0f / m;
        v[0] = r * m;
        v[1] = g * m;
        v[2] = b * m;
        found = true;
    }
    // In 8.8, the largest component 1.0.
    int d[3] = { 77, 150, 29 };
    if (found)
        for (int k = 0; k < 3; k++)
            d[k] = (int)(v[k] * 256.0f);
    int dmin = 0x7FFFFFFF, dmax = -0x7FFFFFFF - 1, imin = 0, imax = 0;
    for (int i = 0; i < 16; i++) {
        if (skip >> i & 1)
            continue;
        int t = rgba[i * 4] * d[0] + rgba[i * 4 + 1] * d[1] + rgba[i * 4 + 2] * d[2];
        if (t < dmin)
            dmin = t, imin = i;
        if (t > dmax)
            dmax = t, imax = i;
    }
    *c0 = pack565(rgba[imax * 4], rgba[imax * 4 + 1], rgba[imax * 4 + 2]);
    *c1 = pack565(rgba[imin * 4], rgba[imin * 4 + 1], rgba[imin * 4 + 2]);
}

// Fits endpoints from a start, refitting while the error falls.
uint32_t fit(const uint8_t *rgba, bool three, uint32_t skip, uint16_t *c0, uint16_t *c1, uint32_t *mask)
{
    int p[4][3];
    palette(*c0, *c1, three, p);
    uint32_t err = match(rgba, p, three, skip, mask);
    for (int pass = 0; pass < 3 && err; pass++) {
        uint16_t n0, n1;
        if (!refit(rgba, *mask, three, skip, &n0, &n1)) {
            // Every texel on one palette colour: the pair whose two-thirds
            // point is nearest the block's mean (four-colour mode).
            if (three)
                break;
            int sum[3] = { 0, 0, 0 };
            for (int i = 0; i < 16; i++)
                for (int k = 0; k < 3; k++)
                    sum[k] += rgba[i * 4 + k];
            if (!g_tablesBuilt)
                build_tables();
            int r = (sum[0] + 8) >> 4, g = (sum[1] + 8) >> 4, b = (sum[2] + 8) >> 4;
            n0 = (uint16_t)(g_one5[r][0] << 11 | g_one6[g][0] << 5 | g_one5[b][0]);
            n1 = (uint16_t)(g_one5[r][1] << 11 | g_one6[g][1] << 5 | g_one5[b][1]);
        }
        if (n0 == *c0 && n1 == *c1)
            break;
        uint32_t m;
        palette(n0, n1, three, p);
        uint32_t e = match(rgba, p, three, skip, &m);
        if (e >= err)
            break;
        *c0 = n0;
        *c1 = n1;
        *mask = m;
        err = e;
    }
    return err;
}

inline void put_color(uint8_t *out, uint16_t c0, uint16_t c1, uint32_t mask)
{
    out[0] = (uint8_t)c0;
    out[1] = (uint8_t)(c0 >> 8);
    out[2] = (uint8_t)c1;
    out[3] = (uint8_t)(c1 >> 8);
    for (int k = 0; k < 4; k++)
        out[4 + k] = (uint8_t)(mask >> (8 * k));
}

void compress_color(const uint8_t *rgba, bool punch, uint8_t *out)
{
    uint32_t skip = 0;
    if (punch)
        for (int i = 0; i < 16; i++)
            if (rgba[i * 4 + 3] < 128)
                skip |= 1u << i;
    if (skip == 0xFFFF) {
        put_color(out, 0, 0, 0xFFFFFFFFu);   // three-colour mode, all transparent
        return;
    }
    uint16_t c0, c1;
    uint32_t mask;
    if (skip) {
        // Three-colour mode (c0 <= c1): opaque texels on c0, c1 or their half.
        principal_endpoints(rgba, skip, &c0, &c1);
        fit(rgba, true, skip, &c0, &c1, &mask);
        if (c0 > c1) {
            uint16_t t = c0;
            c0 = c1;
            c1 = t;
            for (int i = 0; i < 16; i++)
                if (((mask >> (2 * i)) & 3) < 2)
                    mask ^= 1u << (2 * i);
        }
        put_color(out, c0, c1, mask);
        return;
    }
    bool one = true;
    for (int i = 1; i < 16 && one; i++)
        one = rgba[i * 4] == rgba[0] && rgba[i * 4 + 1] == rgba[1] && rgba[i * 4 + 2] == rgba[2];
    if (one) {
        if (!g_tablesBuilt)
            build_tables();
        c0 = (uint16_t)(g_one5[rgba[0]][0] << 11 | g_one6[rgba[1]][0] << 5 | g_one5[rgba[2]][0]);
        c1 = (uint16_t)(g_one5[rgba[0]][1] << 11 | g_one6[rgba[1]][1] << 5 | g_one5[rgba[2]][1]);
        mask = 0xAAAAAAAAu;   // every texel on index 2, two thirds of c0
    } else {
        principal_endpoints(rgba, 0, &c0, &c1);
        fit(rgba, false, 0, &c0, &c1, &mask);
    }
    // Four-colour mode needs c0 > c1 (DXT1); swapping the endpoints swaps
    // indices 0 and 1, and 2 and 3.
    if (c0 < c1) {
        uint16_t t = c0;
        c0 = c1;
        c1 = t;
        mask ^= 0x55555555u;
    } else if (c0 == c1) {
        mask = 0;
    }
    put_color(out, c0, c1, mask);
}

// DXT5 alpha palette for (a0, a1), as decoded.
void alpha_palette(int a0, int a1, int p[8])
{
    p[0] = a0;
    p[1] = a1;
    if (a0 > a1) {
        for (int k = 1; k < 7; k++)
            p[k + 1] = ((7 - k) * a0 + k * a1) / 7;
    } else {
        for (int k = 1; k < 5; k++)
            p[k + 1] = ((5 - k) * a0 + k * a1) / 5;
        p[6] = 0;
        p[7] = 255;
    }
}

uint32_t alpha_match(const uint8_t *rgba, int a0, int a1, uint64_t *bits)
{
    int p[8];
    alpha_palette(a0, a1, p);
    // The interpolated values in order from the lower endpoint up (their
    // palette indices), and the step between them in 16.16.
    static const int ORDER8[8] = { 1, 7, 6, 5, 4, 3, 2, 0 };
    static const int ORDER6[6] = { 0, 2, 3, 4, 5, 1 };
    const bool eight = a0 > a1;
    const int *order = eight ? ORDER8 : ORDER6;
    const int lo = eight ? a1 : a0, hi = eight ? a0 : a1, n = eight ? 7 : 5;
    const int scale = hi > lo ? (n << 16) / (hi - lo) : 0;
    uint64_t b = 0;
    uint32_t total = 0;
    for (int i = 0; i < 16; i++) {
        int a = rgba[i * 4 + 3];
        int k = a <= lo ? 0 : a >= hi ? n : ((a - lo) * scale) >> 16;
        int index = order[k], best = (a - p[index]) * (a - p[index]);
        // The value either side too (the palette's own rounding).
        for (int j = k - 1; j <= k + 1; j += 2) {
            if (j < 0 || j > n)
                continue;
            int d = (a - p[order[j]]) * (a - p[order[j]]);
            if (d < best)
                best = d, index = order[j];
        }
        if (!eight) {
            if (a * a < best)
                best = a * a, index = 6;
            if ((255 - a) * (255 - a) < best)
                best = (255 - a) * (255 - a), index = 7;
        }
        b |= (uint64_t)index << (3 * i);
        total += (uint32_t)best;
    }
    *bits = b;
    return total;
}

// Least-squares alpha endpoints for the indices; false if the fit has
// nothing to solve or leaves the mode (eight values need a0 > a1).
bool alpha_refit(const uint8_t *rgba, uint64_t bits, bool eight, int *a0, int *a1)
{
    const int s = eight ? 7 : 5;
    int aa = 0, bb = 0, ab = 0, x0 = 0, x1 = 0;
    for (int i = 0; i < 16; i++) {
        int index = (int)((bits >> (3 * i)) & 7), a;
        if (index == 0)
            a = s;
        else if (index == 1)
            a = 0;
        else if (eight || index < 6)
            a = s + 1 - index;
        else
            continue;   // the fixed 0 and 255
        int b = s - a, v = rgba[i * 4 + 3];
        aa += a * a;
        bb += b * b;
        ab += a * b;
        x0 += a * v;
        x1 += b * v;
    }
    int det = aa * bb - ab * ab;
    if (det == 0)
        return false;
    // The whole values either side of the solution, by the same quadratic
    // as the colour endpoints' (refit).
    float f = (float)s / (float)det;
    float e0 = (float)(bb * x0 - ab * x1) * f, e1 = (float)(aa * x1 - ab * x0) * f;
    int f0 = e0 <= 0.0f ? 0 : e0 >= 255.0f ? 255 : (int)e0, f1 = e1 <= 0.0f ? 0 : e1 >= 255.0f ? 255 : (int)e1;
    int best = 0x7FFFFFFF;
    bool any = false;
    for (int n0 = f0; n0 <= f0 + 1 && n0 <= 255; n0++) {
        for (int n1 = f1; n1 <= f1 + 1 && n1 <= 255; n1++) {
            if (eight ? n0 <= n1 : n0 > n1)
                continue;
            int cost = aa * n0 * n0 + 2 * ab * n0 * n1 + bb * n1 * n1 - 2 * s * (x0 * n0 + x1 * n1);
            if (cost < best) {
                best = cost;
                *a0 = n0;
                *a1 = n1;
                any = true;
            }
        }
    }
    return any;
}

uint32_t alpha_fit(const uint8_t *rgba, bool eight, int *a0, int *a1, uint64_t *bits)
{
    uint32_t err = alpha_match(rgba, *a0, *a1, bits);
    for (int pass = 0; pass < 3 && err; pass++) {
        int n0 = *a0, n1 = *a1;
        if (!alpha_refit(rgba, *bits, eight, &n0, &n1) || (n0 == *a0 && n1 == *a1))
            break;
        uint64_t b;
        uint32_t e = alpha_match(rgba, n0, n1, &b);
        if (e >= err)
            break;
        *a0 = n0;
        *a1 = n1;
        *bits = b;
        err = e;
    }
    // Then a step either way on each endpoint while one helps (rounding
    // the fit to whole values can miss the best pair by one).
    for (bool better = err != 0; better;) {
        better = false;
        for (int d = 0; d < 4 && err; d++) {
            int n0 = *a0 + (d == 0 ? 1 : d == 1 ? -1 : 0), n1 = *a1 + (d == 2 ? 1 : d == 3 ? -1 : 0);
            if (n0 < 0 || n0 > 255 || n1 < 0 || n1 > 255 || (eight ? n0 <= n1 : n0 > n1))
                continue;
            uint64_t b;
            uint32_t e = alpha_match(rgba, n0, n1, &b);
            if (e < err) {
                *a0 = n0;
                *a1 = n1;
                *bits = b;
                err = e;
                better = true;
            }
        }
    }
    return err;
}

void compress_alpha(const uint8_t *rgba, uint8_t *out)
{
    int lo = 255, hi = 0, lo6 = 255, hi6 = 0;
    for (int i = 0; i < 16; i++) {
        int a = rgba[i * 4 + 3];
        lo = a < lo ? a : lo;
        hi = a > hi ? a : hi;
        if (a != 0 && a != 255) {
            lo6 = a < lo6 ? a : lo6;
            hi6 = a > hi6 ? a : hi6;
        }
    }
    int a0 = hi, a1 = lo;
    uint64_t bits;
    uint32_t err = alpha_fit(rgba, hi > lo, &a0, &a1, &bits);
    if (err && lo6 <= hi6 && (lo < 32 || hi > 223)) {
        int b0 = lo6, b1 = hi6;
        uint64_t b;
        uint32_t e = alpha_fit(rgba, false, &b0, &b1, &b);
        if (e < err) {
            a0 = b0;
            a1 = b1;
            bits = b;
        }
    }
    out[0] = (uint8_t)a0;
    out[1] = (uint8_t)a1;
    for (int k = 0; k < 6; k++)
        out[2 + k] = (uint8_t)(bits >> (8 * k));
}

void compress_explicit_alpha(const uint8_t *rgba, uint8_t *out)
{
    for (int k = 0; k < 8; k++)
        out[k] = 0;
    for (int i = 0; i < 16; i++)
        out[i / 2] |= (uint8_t)(((rgba[i * 4 + 3] * 15 + 127) / 255) << (4 * (i & 1)));
}

} // namespace

void s3tc_compress_block(const uint8_t *rgba, S3tcMode mode, uint8_t *block)
{
    switch (mode) {
    case S3TC_DXT1_OPAQUE:
        compress_color(rgba, false, block);
        break;
    case S3TC_DXT1_PUNCH:
        compress_color(rgba, true, block);
        break;
    case S3TC_DXT3:
        compress_explicit_alpha(rgba, block);
        compress_color(rgba, false, block + 8);
        break;
    case S3TC_DXT5:
        compress_alpha(rgba, block);
        compress_color(rgba, false, block + 8);
        break;
    }
}

} // namespace xgl

// The whole-image encoder for titles (GL/xgl.h): the blocks glTexImage2D
// stores for the same pixels, laid out as glCompressedTexImage2D takes them.
extern "C" unsigned int xglCompressS3TC(const void *pixels, int width, int height, unsigned int format,
                                        unsigned int internalFormat, void *out)
{
    using namespace xgl;
    S3tcMode mode;
    unsigned int blockBytes;
    switch (internalFormat) {
    case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:  mode = S3TC_DXT1_OPAQUE; blockBytes = 8;  break;
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: mode = S3TC_DXT1_PUNCH;  blockBytes = 8;  break;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT: mode = S3TC_DXT3;        blockBytes = 16; break;
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT: mode = S3TC_DXT5;        blockBytes = 16; break;
    default: return 0;
    }
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || (format != GL_RGBA && format != GL_BGRA))
        return 0;
    const unsigned int bw = ((unsigned int)width + 3) / 4, bh = ((unsigned int)height + 3) / 4;
    const unsigned int size = bw * bh * blockBytes;
    if (!out)
        return size;
    if (!pixels)
        return 0;
    const uint8_t *src = (const uint8_t *)pixels;
    uint8_t *dst = (uint8_t *)out;
    const bool bgra = format == GL_BGRA;
    uint8_t block[64];
    for (unsigned int by = 0; by < bh; by++) {
        for (unsigned int bx = 0; bx < bw; bx++) {
            // A block past the image's edge repeats its last row and column
            // (as glTexImage2D's blocks do).
            for (int r = 0; r < 4; r++) {
                unsigned int sy = by * 4 + r < (unsigned int)height ? by * 4 + r : (unsigned int)height - 1;
                const uint8_t *row = src + (size_t)sy * (unsigned int)width * 4;
                for (int c = 0; c < 4; c++) {
                    unsigned int sx = bx * 4 + c < (unsigned int)width ? bx * 4 + c : (unsigned int)width - 1;
                    const uint8_t *t = row + (size_t)sx * 4;
                    uint8_t *d = block + r * 16 + c * 4;
                    d[0] = t[bgra ? 2 : 0];
                    d[1] = t[1];
                    d[2] = t[bgra ? 0 : 2];
                    d[3] = t[3];
                }
            }
            s3tc_compress_block(block, mode, dst + ((size_t)by * bw + bx) * blockBytes);
        }
    }
    return size;
}
