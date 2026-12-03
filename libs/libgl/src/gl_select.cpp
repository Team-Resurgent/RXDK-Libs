/*
 * libgl: render modes (feedback and selection), the name stack, and the
 * primitives that are assembled on the CPU.
 *
 * In GL_FEEDBACK and GL_SELECT nothing is drawn: GL hands back the
 * transformed, clipped primitives (feedback) or a hit record per name-stack
 * change (selection). The NV2A cannot return those, so in these modes
 * glBegin/glEnd and the array draws collect the vertices, and glEnd runs
 * them through the CPU vertex pipeline (gl_cputnl.cpp), assembles and clips
 * the primitives and writes the results, as GL 1.5 sections 5.2-5.3 say.
 *
 * Line stipple is assembled here too: the NV2A has no line stipple, so a
 * stippled line is cut on the CPU into the dashes its pattern lets through
 * (counted in window pixels along the major axis, as GL counts fragments)
 * and the dashes are drawn as ordinary lines. Each dash end is placed back
 * in object space with the perspective-correct parameter, so the hardware
 * still transforms, lights and textures them.
 *
 * User clip planes normally run on the GPU, in texture stages the textures
 * leave free. When the textures leave too few, primitives are clipped here
 * instead: each one is cut against the planes in eye space and the pieces
 * (convex polygons, segments, points) are drawn by the GPU, which still
 * transforms, lights, textures and rasterises them with GL's polygon modes.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

// ---------------------------------------------------------------------------
// Feedback and selection output
// ---------------------------------------------------------------------------

static inline void fb_put(GLfloat v)
{
    Context *c = g_ctx;
    if (c->feedbackCount < c->feedbackSize)
        c->feedbackBuf[c->feedbackCount] = v;
    else
        c->renderOverflow = true;
    c->feedbackCount++;
}

static void fb_vertex(const CpuVertex &v)
{
    Context *c = g_ctx;
    GLfloat win[4];
    cpu_window(v, win);
    fb_put(win[0]);
    fb_put(win[1]);
    GLenum t = c->feedbackType;
    if (t == GL_2D)
        return;
    fb_put(win[2]);
    if (t == GL_4D_COLOR_TEXTURE)
        fb_put(win[3]);
    if (t == GL_3D)
        return;
    for (int k = 0; k < 4; k++)
        fb_put(v.color[k]);
    if (t == GL_3D_COLOR)
        return;
    for (int k = 0; k < 4; k++)
        fb_put(v.tex[0][k]);
}

static void sel_hit(GLfloat z)
{
    Context *c = g_ctx;
    c->hitFlag = true;
    if (z < c->hitMinZ) c->hitMinZ = z;
    if (z > c->hitMaxZ) c->hitMaxZ = z;
}

// GL 1.5 5.2: a valid raster position (glRasterPos, glWindowPos) is a hit
// in selection mode, at its window z.
void select_raster_hit(GLfloat z)
{
    if (g_ctx->renderMode == GL_SELECT)
        sel_hit(z);
}

static void sel_vertices(const CpuVertex *v, int n)
{
    for (int i = 0; i < n; i++) {
        GLfloat win[4];
        cpu_window(v[i], win);
        sel_hit(clampf(win[2], 0.0f, 1.0f));
    }
}

static inline void sel_put(GLuint v)
{
    Context *c = g_ctx;
    if (c->selectCount < c->selectSize)
        c->selectBuf[c->selectCount] = v;
    else
        c->renderOverflow = true;
    c->selectCount++;
}

// Writes the pending hit record, if any (on every name-stack change and
// when leaving GL_SELECT).
void select_flush_hit()
{
    Context *c = g_ctx;
    if (!c->hitFlag)
        return;
    sel_put((GLuint)c->nameDepth);
    sel_put((GLuint)((double)c->hitMinZ * 4294967295.0));
    sel_put((GLuint)((double)c->hitMaxZ * 4294967295.0));
    for (int i = 0; i < c->nameDepth; i++)
        sel_put(c->nameStack[i]);
    c->hitCount++;
    c->hitFlag = false;
    c->hitMinZ = 1.0f;
    c->hitMaxZ = 0.0f;
}

// A raster-position event (glDrawPixels, glCopyPixels, glBitmap) in
// feedback/select mode: the token and the raster position.
void render_mode_raster(GLenum token)
{
    Context *c = g_ctx;
    if (!c->rasterValid)
        return;
    if (c->renderMode == GL_SELECT) {
        sel_hit(c->rasterPos[2]);
        return;
    }
    fb_put((GLfloat)token);
    fb_put(c->rasterPos[0]);
    fb_put(c->rasterPos[1]);
    GLenum t = c->feedbackType;
    if (t == GL_2D)
        return;
    fb_put(c->rasterPos[2]);
    if (t == GL_4D_COLOR_TEXTURE)
        fb_put(c->rasterPos[3]);
    if (t == GL_3D)
        return;
    for (int k = 0; k < 4; k++)
        fb_put(c->rasterColor[k]);
    if (t == GL_3D_COLOR)
        return;
    for (int k = 0; k < 4; k++)
        fb_put(c->rasterTex[0][k]);
}

// ---------------------------------------------------------------------------
// Clipping (clip space against the view volume, eye space against the user
// planes) -- GL 1.5 section 2.12
// ---------------------------------------------------------------------------

static bool clip_point(const CpuVertex &v)
{
    for (int k = 0; k < 12; k++)
        if (cpu_plane_active(k) && cpu_clip_dist(v, k) < 0.0f)
            return false;
    return true;
}

// Clips a segment; returns false if nothing is left. t0/t1 are the kept
// parameter range on a->b.
static bool clip_line_range(const CpuVertex &a, const CpuVertex &b, GLfloat &t0, GLfloat &t1)
{
    t0 = 0.0f;
    t1 = 1.0f;
    for (int k = 0; k < 12; k++) {
        if (!cpu_plane_active(k))
            continue;
        GLfloat da = cpu_clip_dist(a, k), db = cpu_clip_dist(b, k);
        if (da < 0.0f && db < 0.0f)
            return false;
        if (da < 0.0f) {
            GLfloat t = da / (da - db);
            if (t > t0) t0 = t;
        } else if (db < 0.0f) {
            GLfloat t = da / (da - db);
            if (t < t1) t1 = t;
        }
    }
    return t0 <= t1;
}

static const int kMaxClipVerts = 8 + 12;

// Sutherland-Hodgman; in/out hold up to kMaxClipVerts vertices. Edge
// flags (GL 1.5 2.12): a vertex where the polygon comes back in starts the
// rest of the original edge (its flag); the edge clipping makes along the
// plane, from where the polygon leaves, is a boundary edge (flag TRUE), so
// LINE and POINT modes draw it and the vertex starting it.
static int clip_polygon(CpuVertex *in, int n, CpuVertex *tmp)
{
    CpuVertex *src = in, *dst = tmp;
    for (int k = 0; k < 12 && n > 0; k++) {
        if (!cpu_plane_active(k))
            continue;
        int m = 0;
        for (int i = 0; i < n; i++) {
            const CpuVertex &a = src[i], &b = src[(i + 1) % n];
            GLfloat da = cpu_clip_dist(a, k), db = cpu_clip_dist(b, k);
            if (da >= 0.0f && m < kMaxClipVerts)
                dst[m++] = a;
            if ((da >= 0.0f) != (db >= 0.0f) && m < kMaxClipVerts) {
                cpu_lerp(dst[m], a, b, da / (da - db));
                dst[m++].edge = da >= 0.0f ? 1.0f : a.edge;
            }
        }
        n = m;
        CpuVertex *t = src; src = dst; dst = t;
    }
    if (src != in)
        memcpy(in, src, sizeof(CpuVertex) * (size_t)n);
    return n;
}

// ---------------------------------------------------------------------------
// Primitive output in feedback/select mode
// ---------------------------------------------------------------------------

static void emit_point(const CpuVertex &v)
{
    if (g_ctx->renderMode == GL_SELECT) {
        sel_vertices(&v, 1);
        return;
    }
    fb_put((GLfloat)GL_POINT_TOKEN);
    fb_vertex(v);
}

static void out_point(const CpuVertex &v)
{
    if (clip_point(v))
        emit_point(v);
}

static void out_line(const CpuVertex &a, const CpuVertex &b, bool reset)
{
    GLfloat t0, t1;
    if (!clip_line_range(a, b, t0, t1))
        return;
    CpuVertex p[2];
    cpu_lerp(p[0], a, b, t0);
    cpu_lerp(p[1], a, b, t1);
    if (g_ctx->renderMode == GL_SELECT) {
        sel_vertices(p, 2);
        return;
    }
    fb_put((GLfloat)(reset ? GL_LINE_RESET_TOKEN : GL_LINE_TOKEN));
    fb_vertex(p[0]);
    fb_vertex(p[1]);
}

// Signed window-space area (positive = counter-clockwise).
static GLfloat window_area(const CpuVertex *v, int n)
{
    GLfloat a = 0.0f;
    for (int i = 0; i < n; i++) {
        GLfloat p[4], q[4];
        cpu_window(v[i], p);
        cpu_window(v[(i + 1) % n], q);
        a += p[0] * q[1] - q[0] * p[1];
    }
    return a * 0.5f;
}

static void out_polygon(const CpuVertex *in, int n)
{
    Context *c = g_ctx;
    if (n < 3)
        return;
    CpuVertex v[kMaxClipVerts], tmp[kMaxClipVerts];
    if (n > 8) {
        // Larger polygons are fanned (their outline in feedback is then in
        // pieces, which GL permits for non-convex input only; GL_POLYGON
        // with more than 8 vertices is rare enough).
        for (int i = 1; i + 1 < n; i++) {
            CpuVertex t[3] = { in[0], in[i], in[i + 1] };
            if (i != 1)
                t[0].edge = 0.0f;             // v0 -> vi is inside the polygon
            if (i + 1 != n - 1)
                t[2].edge = 0.0f;             // vi+1 -> v0 too
            out_polygon(t, 3);
        }
        return;
    }
    memcpy(v, in, sizeof(CpuVertex) * (size_t)n);

    // Facing is decided before clipping, from the whole polygon.
    GLfloat area = window_area(v, n);
    bool front = (area > 0.0f) == (c->frontFace == GL_CCW);
    if (c->cullEnabled) {
        if (c->cullMode == GL_FRONT_AND_BACK) return;
        if (c->cullMode == GL_FRONT && front) return;
        if (c->cullMode == GL_BACK && !front) return;
    }
    // Clipped before the polygon mode applies (GL 2.12 then 3.5.4): LINE
    // and POINT modes draw the clipped polygon's boundary edges and the
    // vertices starting them (edge flags, 2.6.2). The line stipple counter
    // restarts with each polygon (LINE_RESET_TOKEN on its first edge).
    GLenum mode = front ? c->polyModeFront : c->polyModeBack;
    n = clip_polygon(v, n, tmp);
    if (n < 3)
        return;
    if (mode == GL_POINT) {
        for (int i = 0; i < n; i++)
            if (v[i].edge != 0.0f)
                emit_point(v[i]);
        return;
    }
    if (mode == GL_LINE) {
        bool first = true;
        for (int i = 0; i < n; i++)
            if (v[i].edge != 0.0f) {
                out_line(v[i], v[(i + 1) % n], first);
                first = false;
            }
        return;
    }
    if (c->renderMode == GL_SELECT) {
        sel_vertices(v, n);
        return;
    }
    fb_put((GLfloat)GL_POLYGON_TOKEN);
    fb_put((GLfloat)n);
    for (int i = 0; i < n; i++)
        fb_vertex(v[i]);
}

static void assemble(GLenum mode, const CpuVertex *v, int n)
{
    switch (mode) {
    case GL_POINTS:
        for (int i = 0; i < n; i++)
            out_point(v[i]);
        break;
    case GL_LINES:
        for (int i = 0; i + 1 < n; i += 2)
            out_line(v[i], v[i + 1], true);
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (int i = 0; i + 1 < n; i++)
            out_line(v[i], v[i + 1], i == 0);
        if (mode == GL_LINE_LOOP && n >= 2)
            out_line(v[n - 1], v[0], n == 2);
        break;
    case GL_TRIANGLES:
        for (int i = 0; i + 2 < n; i += 3)
            out_polygon(v + i, 3);
        break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            CpuVertex t[3];
            if (i & 1) { t[0] = v[i + 1]; t[1] = v[i]; t[2] = v[i + 2]; }
            else       { t[0] = v[i]; t[1] = v[i + 1]; t[2] = v[i + 2]; }
            t[0].edge = t[1].edge = t[2].edge = 1.0f;   // edge flags: independent primitives only (2.6.2)
            out_polygon(t, 3);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (int i = 1; i + 1 < n; i++) {
            CpuVertex t[3] = { v[0], v[i], v[i + 1] };
            t[0].edge = t[1].edge = t[2].edge = 1.0f;
            out_polygon(t, 3);
        }
        break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4)
            out_polygon(v + i, 4);
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2) {
            CpuVertex q[4] = { v[i], v[i + 1], v[i + 3], v[i + 2] };
            q[0].edge = q[1].edge = q[2].edge = q[3].edge = 1.0f;
            out_polygon(q, 4);
        }
        break;
    case GL_POLYGON:
        out_polygon(v, n);
        break;
    }
}

// ---------------------------------------------------------------------------
// Stippled lines (GL_RENDER)
// ---------------------------------------------------------------------------

static VertexSnap snap_lerp(const VertexSnap &a, const VertexSnap &b, GLfloat t)
{
    VertexSnap r;
    const GLfloat *pa = a.pos, *pb = b.pos;
    GLfloat *pr = r.pos;
    const int n = (int)(sizeof(VertexSnap) / sizeof(GLfloat));
    for (int i = 0; i < n; i++)
        pr[i] = pa[i] + (pb[i] - pa[i]) * t;
    return r;
}

// ---------------------------------------------------------------------------
// Non-power-of-two repeat on the CPU
// ---------------------------------------------------------------------------
//
// A padded texture (gl_texture.cpp) samples GL_REPEAT, GL_MIRRORED_REPEAT
// and GL_CLAMP exactly while its coordinates stay within its padding's
// reach (npot_axis). Primitives whose coordinates go further are cut here
// at the repeats' boundaries (whole numbers), each piece's coordinates
// brought back into 0..1 (mirrored in odd periods of GL_MIRRORED_REPEAT;
// held at 1 past 1 for GL_CLAMP) and drawn with the coordinates final: the
// texture matrix (and texgen, prelit) applied here, identity on the GPU.
// Coordinates interpolate linearly across a primitive, so the cuts are
// exact; a projective texture matrix (q varying) is left uncut.

struct NpotAxis {
    int unit, comp;
    GLenum wrap;
    GLfloat lo, hi;                   // the range sampled exactly
    bool nearest;                     // the texture's filters are nearest
};
static NpotAxis s_npot[kMaxUnits * 3];
static int s_npotCount;
static unsigned s_npotUnits;          // units being cut (coordinates final)
static const int kMaxSplitPoly = 48;

bool npot_cpu_possible()
{
    XGL_PROF(PROF_CPUPRIM);
    Context *c = g_ctx;
    return c->renderMode == GL_RENDER && !vp_active() && npot_split_units() != 0;
}

static void npot_setup()
{
    s_npotCount = 0;
    s_npotUnits = 0;
    if (!npot_cpu_possible())
        return;
    unsigned units = npot_split_units();
    for (int u = 0; u < kMaxUnits; u++) {
        if (!(units & (1u << u)))
            continue;
        for (int a = 0; a < 3; a++) {
            NpotAxis e;
            if (npot_axis(u, a, &e.wrap, &e.lo, &e.hi, &e.nearest)) {
                e.unit = u;
                e.comp = a;
                s_npot[s_npotCount++] = e;
                s_npotUnits |= 1u << u;
            }
        }
    }
}

static void npot_drop_unit(int u)
{
    int m = 0;
    for (int i = 0; i < s_npotCount; i++)
        if (s_npot[i].unit != u)
            s_npot[m++] = s_npot[i];
    s_npotCount = m;
    s_npotUnits &= ~(1u << u);
}

// The coordinates of the units being cut, made final (the texture matrix
// applied); a unit whose matrix makes q vary is dropped.
static void npot_finalize(VertexSnap *v, int n)
{
    Context *c = g_ctx;
    for (int u = 0; u < kMaxUnits; u++) {
        if (!(s_npotUnits & (1u << u)))
            continue;
        const Mat4 &m = c->unit[u].stack[c->unit[u].depth];
        bool affine = true;
        for (int i = 0; i < n && affine; i++) {
            const GLfloat *t = v[i].tex[u];
            GLfloat q = m.m[3] * t[0] + m.m[7] * t[1] + m.m[11] * t[2] + m.m[15] * t[3];
            affine = fabsf(q - 1.0f) <= 1e-5f;
        }
        if (!affine) {
            npot_drop_unit(u);
            continue;
        }
        for (int i = 0; i < n; i++) {
            GLfloat *t = v[i].tex[u], o[4];
            for (int r = 0; r < 4; r++)
                o[r] = m.m[r] * t[0] + m.m[4 + r] * t[1] + m.m[8 + r] * t[2] + m.m[12 + r] * t[3];
            o[3] = 1.0f;
            memcpy(t, o, sizeof(o));
        }
    }
}

static bool npot_in_reach(const VertexSnap *v, int n)
{
    for (int k = 0; k < s_npotCount; k++) {
        const NpotAxis &e = s_npot[k];
        for (int i = 0; i < n; i++) {
            GLfloat c = v[i].tex[e.unit][e.comp];
            if (c < e.lo || c > e.hi)
                return false;
        }
    }
    return true;
}

// A piece's coordinates on axis e brought back: period k of a repeat, or
// the part past 1 of GL_CLAMP (k = 1).
static void npot_remap(VertexSnap *v, int n, const NpotAxis &e, int k)
{
    for (int i = 0; i < n; i++) {
        GLfloat &c = v[i].tex[e.unit][e.comp];
        switch (e.wrap) {
        case GL_REPEAT:          c -= (GLfloat)k; break;
        case GL_MIRRORED_REPEAT: c = (k & 1) ? (GLfloat)(k + 1) - c : c - (GLfloat)k; break;
        case GL_CLAMP_TO_BORDER:
            // A bordered image: held at the fringe's reach (npot_axis).
            if (k < 0) c = e.lo;
            if (k > 0) c = e.hi;
            break;
        default:
            // GL_CLAMP past 1: s is 1. Linear filtering there blends the
            // last texel with the border (the padding); nearest takes the
            // last texel (GL 1.5 3.8.8: u = n is texel n - 1), so the
            // coordinate stays just inside it.
            if (k >= 1)
                c = e.nearest ? 0.99999f : 1.0f;
            break;
        }
    }
}

// Sutherland-Hodgman against coord >= b (above) or coord <= b.
static int npot_clip(const VertexSnap *in, int n, const NpotAxis &e, GLfloat b, bool above, VertexSnap *out)
{
    int m = 0;
    for (int i = 0; i < n && m < kMaxSplitPoly - 1; i++) {
        const VertexSnap &a = in[i], &c = in[(i + 1) % n];
        GLfloat ca = a.tex[e.unit][e.comp], cc = c.tex[e.unit][e.comp];
        GLfloat da = above ? ca - b : b - ca, dc = above ? cc - b : b - cc;
        if (da >= 0.0f)
            out[m++] = a;
        if ((da >= 0.0f) != (dc >= 0.0f))
            out[m++] = snap_lerp(a, c, da / (da - dc));
    }
    return m;
}

struct NpotOut;
static void npot_emit_poly(NpotOut &o, const VertexSnap *p, int n);

// Cuts polygon p (n vertices) by axes stage.. and emits the pieces.
static void npot_split_poly(NpotOut &o, VertexSnap *scratch, const VertexSnap *p, int n, int stage)
{
    if (n < 3)
        return;
    if (stage == s_npotCount) {
        npot_emit_poly(o, p, n);
        return;
    }
    const NpotAxis &e = s_npot[stage];
    GLfloat mn = p[0].tex[e.unit][e.comp], mx = mn;
    for (int i = 1; i < n; i++) {
        GLfloat c = p[i].tex[e.unit][e.comp];
        mn = c < mn ? c : mn;
        mx = c > mx ? c : mx;
    }
    VertexSnap *a = scratch + (size_t)stage * 2 * kMaxSplitPoly, *b = a + kMaxSplitPoly;
    VertexSnap *next = scratch;           // deeper stages use their own rows
    if ((mn >= e.lo && mx <= e.hi) || n > kMaxSplitPoly - 4) {
        npot_split_poly(o, next, p, n, stage + 1);
        return;
    }
    if (e.wrap == GL_CLAMP) {
        int m = npot_clip(p, n, e, 1.0f, false, a);
        npot_split_poly(o, next, a, m, stage + 1);
        m = npot_clip(p, n, e, 1.0f, true, b);
        npot_remap(b, m, e, 1);
        npot_split_poly(o, next, b, m, stage + 1);
        return;
    }
    if (e.wrap == GL_CLAMP_TO_BORDER) {
        // below lo, lo..hi, above hi (each piece reuses a then b)
        int m = npot_clip(p, n, e, e.lo, false, a);
        npot_remap(a, m, e, -1);
        npot_split_poly(o, next, a, m, stage + 1);
        m = npot_clip(p, n, e, e.lo, true, a);
        m = npot_clip(a, m, e, e.hi, false, b);
        npot_split_poly(o, next, b, m, stage + 1);
        m = npot_clip(p, n, e, e.hi, true, a);
        npot_remap(a, m, e, 1);
        npot_split_poly(o, next, a, m, stage + 1);
        return;
    }
    int k0 = (int)floorf(mn), k1 = (int)floorf(mx);
    if (k1 - k0 > 4096) {                // absurd ranges: left uncut
        npot_split_poly(o, next, p, n, stage + 1);
        return;
    }
    for (int k = k0; k <= k1; k++) {
        int m = npot_clip(p, n, e, (GLfloat)k, true, a);
        if (m < 3)
            continue;
        m = npot_clip(a, m, e, (GLfloat)(k + 1), false, b);
        if (m < 3)
            continue;
        npot_remap(b, m, e, k);
        npot_split_poly(o, next, b, m, stage + 1);
    }
}

// Cuts segment a-b and adds the pieces to `lines`.
struct SnapList;
static void snaps_add(SnapList &l, const VertexSnap &s);
static void npot_split_line(SnapList &lines, const VertexSnap &a, const VertexSnap &b, int stage)
{
    if (stage == s_npotCount) {
        snaps_add(lines, a);
        snaps_add(lines, b);
        return;
    }
    const NpotAxis &e = s_npot[stage];
    GLfloat ca = a.tex[e.unit][e.comp], cb = b.tex[e.unit][e.comp];
    GLfloat mn = ca < cb ? ca : cb, mx = ca < cb ? cb : ca;
    if (mn >= e.lo && mx <= e.hi) {
        npot_split_line(lines, a, b, stage + 1);
        return;
    }
    // The cut parameters along the segment, in order.
    GLfloat ts[66];
    int nt = 0;
    ts[nt++] = 0.0f;
    if (ca != cb) {
        if (e.wrap == GL_CLAMP) {
            if (mn < 1.0f && mx > 1.0f)
                ts[nt++] = (1.0f - ca) / (cb - ca);
        } else if (e.wrap == GL_CLAMP_TO_BORDER) {
            GLfloat t0 = (e.lo - ca) / (cb - ca), t1 = (e.hi - ca) / (cb - ca);
            if (t0 > t1) { GLfloat x = t0; t0 = t1; t1 = x; }
            if (t0 > 0.0f && t0 < 1.0f) ts[nt++] = t0;
            if (t1 > 0.0f && t1 < 1.0f) ts[nt++] = t1;
        } else {
            int k0 = (int)floorf(mn) + 1, k1 = (int)ceilf(mx) - 1;
            if (k1 - k0 > 63)
                k1 = k0 + 63;
            for (int k = k0; k <= k1; k++)
                ts[nt++] = ((GLfloat)k - ca) / (cb - ca);
            if (cb < ca)
                for (int i = 1, j = nt - 1; i < j; i++, j--) {
                    GLfloat x = ts[i];
                    ts[i] = ts[j];
                    ts[j] = x;
                }
        }
    }
    ts[nt++] = 1.0f;
    for (int i = 0; i + 1 < nt; i++) {
        VertexSnap p[2] = { snap_lerp(a, b, ts[i]), snap_lerp(a, b, ts[i + 1]) };
        GLfloat mid = (p[0].tex[e.unit][e.comp] + p[1].tex[e.unit][e.comp]) * 0.5f;
        int k = e.wrap == GL_CLAMP ? (mid > 1.0f ? 1 : 0)
              : e.wrap == GL_CLAMP_TO_BORDER ? (mid < e.lo ? -1 : mid > e.hi ? 1 : 0)
              : (int)floorf(mid);
        npot_remap(p, 2, e, k);
        npot_split_line(lines, p[0], p[1], stage + 1);
    }
}

// A point's coordinates brought back into range.
static void npot_point(VertexSnap &v)
{
    for (int k = 0; k < s_npotCount; k++) {
        const NpotAxis &e = s_npot[k];
        GLfloat c = v.tex[e.unit][e.comp];
        if (c >= e.lo && c <= e.hi)
            continue;
        int p = e.wrap == GL_CLAMP ? (c > 1.0f ? 1 : 0)
              : e.wrap == GL_CLAMP_TO_BORDER ? (c < e.lo ? -1 : 1)
              : (int)floorf(c);
        npot_remap(&v, 1, e, p);
    }
}

// Pieces of primitives cut on the CPU (stipple dashes, clipped polygons and
// lines) take attributes interpolated between the original vertices. GL
// interpolates what the vertex pipeline made of those vertices: their lit
// colours and generated texture coordinates. With lighting or texgen on, the
// source vertices are prelit (cpu_prelight) and the pieces drawn with
// lighting and texgen off; the colour sum adds the lit specular colour.
static bool s_prelit;

static void draw_pieces(GLenum mode, const VertexSnap *v, int n)
{
    Context *c = g_ctx;
    if (!s_prelit && !s_npotUnits) {
        hw_draw_snaps(mode, v, n);
        return;
    }
    if (!s_prelit) {
        // Coordinates made final on the CPU (npot_finalize).
        c->texFinal = (uint8_t)s_npotUnits;
        c->dirty |= DIRTY_TEXTURES;
        validate_state();
        hw_draw_snaps(mode, v, n);
        c->texFinal = 0;
        c->dirty |= DIRTY_TEXTURES;
        return;
    }
    c->texFinal = (uint8_t)s_npotUnits;
    bool lighting = c->lighting, colorSum = c->colorSum;
    bool gen[kMaxUnits][4], anyGen = false;
    for (int u = 0; u < kMaxUnits; u++)
        for (int k = 0; k < 4; k++) {
            gen[u][k] = c->unit[u].genEnabled[k];
            anyGen = anyGen || gen[u][k];
            c->unit[u].genEnabled[k] = false;
        }
    // Lit: the secondary colour is the lit specular one, added as the lit
    // draw adds it (GL_SEPARATE_SPECULAR_COLOR; for GL_SINGLE_COLOR it is 0
    // and the specular is in the primary); unlit, it is added only when
    // GL_COLOR_SUM is on. Either way the final combiner's sum is the one the
    // draw has, so the texture stages and combiners stay as they are unless
    // texgen or final coordinates change them: the batch costs a lighting
    // flush each way, not a rebuild of every stage (flush_textures).
    c->colorSum = lighting ? c->colorControl == GL_SEPARATE_SPECULAR_COLOR : colorSum;
    c->lighting = false;
    const uint32_t texDirty = anyGen || s_npotUnits ? DIRTY_TEXTURES : 0u;
    c->dirty |= DIRTY_LIGHTING | texDirty;
    validate_state();
    hw_draw_snaps(mode, v, n);
    c->lighting = lighting;
    c->colorSum = colorSum;
    c->texFinal = 0;
    for (int u = 0; u < kMaxUnits; u++)
        for (int k = 0; k < 4; k++)
            c->unit[u].genEnabled[k] = gen[u][k];
    c->dirty |= DIRTY_LIGHTING | texDirty;
}

// The source vertices of a primitive cut on the CPU, prelit when GL's
// vertex pipeline changes their colours or texture coordinates (see
// draw_pieces); returns v itself when it does not. *owned is set to the copy
// to free.
static const VertexSnap *prelit_source(const VertexSnap *v, int n, VertexSnap **owned)
{
    *owned = nullptr;
    s_prelit = cpu_prelight_needed();
    if (!s_prelit && !s_npotUnits)
        return v;
    VertexSnap *p = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)n);
    if (!p) {
        s_prelit = false;              // out of memory: drawn relit, as before
        s_npotUnits = 0;
        s_npotCount = 0;
        return v;
    }
    for (int i = 0; i < n; i++) {
        p[i] = v[i];
        if (s_prelit)
            cpu_prelight(p[i]);
    }
    if (s_npotUnits)
        npot_finalize(p, n);
    *owned = p;
    return p;
}

// A clipped polygon's colours for the face GL sees (window-space winding of
// the clipped vertices, GL 1.5 section 2.14.1): the back face's lit colours
// replace the front's.
static void choose_face(VertexSnap *v, int n)
{
    Context *c = g_ctx;
    if (!s_prelit || !c->lighting || !c->twoSide || n < 3)
        return;
    const Mat4 &mv = eye_modelview();
    const Mat4 &pr = c->projection[c->projectionDepth];
    GLfloat area = 0.0f, px = 0.0f, py = 0.0f, fx = 0.0f, fy = 0.0f;
    for (int i = 0; i < n; i++) {
        GLfloat e[4], cl[4];
        for (int r = 0; r < 4; r++)
            e[r] = mv.m[r] * v[i].pos[0] + mv.m[4 + r] * v[i].pos[1] + mv.m[8 + r] * v[i].pos[2] +
                   mv.m[12 + r] * v[i].pos[3];
        for (int r = 0; r < 4; r++)
            cl[r] = pr.m[r] * e[0] + pr.m[4 + r] * e[1] + pr.m[8 + r] * e[2] + pr.m[12 + r] * e[3];
        GLfloat w = cl[3] != 0.0f ? cl[3] : 1.0f;
        GLfloat x = cl[0] / w * (GLfloat)c->viewport[2], y = cl[1] / w * (GLfloat)c->viewport[3];
        if (i == 0) {
            fx = x; fy = y;
        } else {
            area += px * y - x * py;
        }
        px = x; py = y;
    }
    area += px * fy - fx * py;
    bool front = (area > 0.0f) == (c->frontFace == GL_CCW);
    if (front)
        return;
    for (int i = 0; i < n; i++) {
        memcpy(v[i].color, v[i].backColor, sizeof(v[i].color));
        memcpy(v[i].secondary, v[i].backSecondary, sizeof(v[i].secondary));
    }
}

struct DashOut {
    VertexSnap *v;
    int n, cap;
};

static void dash_add(DashOut &o, const VertexSnap &a, const VertexSnap &b)
{
    if (o.n + 2 > o.cap) {
        int cap = o.cap ? o.cap * 2 : 64;
        VertexSnap *nv = (VertexSnap *)realloc(o.v, sizeof(VertexSnap) * (size_t)cap);
        if (!nv)
            return;
        o.v = nv;
        o.cap = cap;
    }
    o.v[o.n++] = a;
    o.v[o.n++] = b;
}

// Cuts one segment into dashes. `counter` is GL's stipple counter (fragments
// generated so far in this primitive).
static void stipple_segment(const VertexSnap &sa, const VertexSnap &sb, unsigned &counter, DashOut &out)
{
    Context *c = g_ctx;
    CpuVertex a, b;
    cpu_transform(sa, a, false);
    cpu_transform(sb, b, false);
    GLfloat t0, t1;
    if (!clip_line_range(a, b, t0, t1))
        return;
    CpuVertex ca, cb;
    cpu_lerp(ca, a, b, t0);
    cpu_lerp(cb, a, b, t1);
    GLfloat wa[4], wb[4];
    cpu_window(ca, wa);
    cpu_window(cb, wb);
    GLfloat dx = wb[0] - wa[0], dy = wb[1] - wa[1];
    bool xMajor = __builtin_fabsf(dx) >= __builtin_fabsf(dy);
    GLfloat len = xMajor ? __builtin_fabsf(dx) : __builtin_fabsf(dy);
    if (len <= 0.0f)
        return;
    bool smooth = c->lineSmooth && !multisampling();   // LINE_SMOOTH is ignored while multisampling
    unsigned factor = (unsigned)c->lineStippleFactor;
    unsigned pat = c->lineStipplePattern;
    auto bit = [&]() { return ((pat >> ((counter / factor) & 15)) & 1) != 0; };
    // Window parameter s -> segment parameter: perspective-correct with the
    // clip w of the clipped ends, then mapped back into [t0, t1].
    auto seg_t = [&](GLfloat s) {
        GLfloat w0 = ca.clip[3], w1 = cb.clip[3];
        GLfloat den = (1.0f - s) * w1 + s * w0;
        GLfloat u = den != 0.0f ? s * w0 / den : s;
        return t0 + (t1 - t0) * u;
    };
    // One dash: window parameters s0..s1 of the segment.
    auto emit = [&](GLfloat s0, GLfloat s1) {
        VertexSnap da = snap_lerp(sa, sb, seg_t(s0 < 1.0f ? s0 : 1.0f));
        VertexSnap db = snap_lerp(sa, sb, seg_t(s1 < 1.0f ? s1 : 1.0f));
        if (c->shadeModel == GL_FLAT) {
            // A flat line takes its colour from its last vertex (GL 1.5
            // section 2.14.7), the segment's, for every dash.
            memcpy(da.color, sb.color, sizeof(da.color));
            memcpy(da.secondary, sb.secondary, sizeof(da.secondary));
            memcpy(db.color, sb.color, sizeof(db.color));
            memcpy(db.secondary, sb.secondary, sizeof(db.secondary));
        }
        dash_add(out, da, db);
    };
    if (smooth) {
        // An antialiased line is stippled in unit-length pieces from its
        // exact start (GL 1.5 section 3.4.4), so its dash ends fall where the
        // true length puts them, between pixels too.
        int pieces = (int)__builtin_ceilf(len - 1.0e-4f);
        int k = 0;
        while (k < pieces) {
            bool on = bit();
            int start = k;
            while (k < pieces && bit() == on) {
                k++;
                counter++;
            }
            if (on)
                emit((GLfloat)start / len, (GLfloat)k / len);
        }
        return;
    }
    // Without antialiasing the counter counts the fragments of the width-1
    // line (GL 1.5 section 3.4.2) as the NV2A makes them: one per column of
    // the major axis u, from the one holding the start up to the one before
    // the one holding the end, the ends snapped to 1/16 pixel (x rounding
    // ties up, y down: its window is upside down). GL 1.5 section 3.4.1
    // allows this for the diamond-exit rule (at most one fragment more or
    // less, each within a pixel of it; probed: `local/line-ends-probe`).
    // A dash cut inside a column gives that column to the dash that follows,
    // by the same rule. The cut goes at the 1/16 position in the column
    // whose snapped point lies nearest the line the NV2A draws between the
    // snapped ends, so the dash crosses the pixels the whole line would
    // (within that distance: a fragment can still land a pixel across the
    // line from the unstippled line's, allowed, as line stipple is not
    // state fragment generation is invariant to, GL 1.5 appendix A).
    auto snap = [&](GLfloat q, bool y) {
        return y ? __builtin_ceilf(q * 16.0f - 0.5f) * 0.0625f : __builtin_floorf(q * 16.0f + 0.5f) * 0.0625f;
    };
    GLfloat u0 = xMajor ? wa[0] : wa[1], u1 = xMajor ? wb[0] : wb[1];
    GLfloat v0 = xMajor ? wa[1] : wa[0], v1 = xMajor ? wb[1] : wb[0];
    GLfloat du = u1 - u0, dv = v1 - v0;
    GLfloat su0 = snap(u0, !xMajor), su1 = snap(u1, !xMajor), sv0 = snap(v0, xMajor), sv1 = snap(v1, xMajor);
    GLfloat slope = su1 != su0 ? (sv1 - sv0) / (su1 - su0) : 0.0f;
    int cFirst = (int)__builtin_floorf(su0), cEnd = (int)__builtin_floorf(su1);
    int step = cEnd >= cFirst ? 1 : -1;
    auto cut = [&](int col) {
        GLfloat best = (GLfloat)col + 0.5f, bestErr = 1.0e9f;
        for (int k = 1; k < 16; k++) {
            GLfloat u = (GLfloat)col + (GLfloat)k * 0.0625f;
            GLfloat v = v0 + (u - u0) / du * dv;
            GLfloat err = __builtin_fabsf(snap(v, xMajor) - (sv0 + (u - su0) * slope));
            if (err < bestErr) {
                bestErr = err;
                best = u;
            }
        }
        return (best - u0) / du;
    };
    bool on = false;
    GLfloat runStart = 0.0f;
    for (int col = cFirst; col != cEnd; col += step) {
        bool b = bit();
        if (col == cFirst) {
            on = b;
        } else if (b != on) {
            GLfloat s = cut(col);
            if (on)
                emit(runStart, s);
            on = b;
            runStart = s;
        }
        counter++;
    }
    if (cFirst != cEnd && on)
        emit(runStart, 1.0f);
}

static void draw_stippled_lines(GLenum mode, const VertexSnap *src, int n)
{
    VertexSnap *owned;
    const VertexSnap *v = prelit_source(src, n, &owned);
    DashOut out = { nullptr, 0, 0 };
    unsigned counter = 0;
    switch (mode) {
    case GL_LINES:
        for (int i = 0; i + 1 < n; i += 2) {
            counter = 0;
            stipple_segment(v[i], v[i + 1], counter, out);
        }
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (int i = 0; i + 1 < n; i++)
            stipple_segment(v[i], v[i + 1], counter, out);
        if (mode == GL_LINE_LOOP && n >= 2)
            stipple_segment(v[n - 1], v[0], counter, out);
        break;
    }
    if (out.n)
        draw_pieces(GL_LINES, out.v, out.n);
    free(out.v);
    free(owned);
    s_prelit = false;
}

// ---------------------------------------------------------------------------
// User clip planes on the CPU (GL_RENDER, too few free texture stages)
// ---------------------------------------------------------------------------

struct ClipV {
    VertexSnap s;
    GLfloat eye[4];
};

// Set while clipping a vertex program's outputs (vp_output_snap): pos is
// in clip space, the object position is in generic attribute 13.
static bool s_eyeFromAttrib;

static void clipv_make(ClipV &o, const VertexSnap &v)
{
    o.s = v;
    const Mat4 &m = eye_modelview();
    const GLfloat *p = s_eyeFromAttrib ? v.vattrib[13] : v.pos;
    for (int i = 0; i < 4; i++)
        o.eye[i] = m.m[i] * p[0] + m.m[4 + i] * p[1] + m.m[8 + i] * p[2] + m.m[12 + i] * p[3];
}

static inline GLfloat plane_dist(const ClipV &v, int p)
{
    const GLfloat *e = g_ctx->clipEq[p];
    return e[0] * v.eye[0] + e[1] * v.eye[1] + e[2] * v.eye[2] + e[3] * v.eye[3];
}

// The user planes an object-space position is outside (bit k: plane k),
// computed exactly as clipv_make and plane_dist do, so that what is found
// inside here is never cut by the clipper.
unsigned clip_outcode(const GLfloat p[4])
{
    Context *c = g_ctx;
    const Mat4 &m = eye_modelview();
    GLfloat eye[4];
    for (int i = 0; i < 4; i++)
        eye[i] = m.m[i] * p[0] + m.m[4 + i] * p[1] + m.m[8 + i] * p[2] + m.m[12 + i] * p[3];
    unsigned out = 0;
    for (int k = 0; k < 6; k++) {
        if (!c->clipPlane[k])
            continue;
        const GLfloat *e = c->clipEq[k];
        if (e[0] * eye[0] + e[1] * eye[1] + e[2] * eye[2] + e[3] * eye[3] < 0.0f)
            out |= 1u << k;
    }
    return out;
}

// clip_outcode for many vertices of one draw: the planes taken to object
// space once (d = plane . (MV p) = (plane MV) . p), so a vertex costs a dot
// product a plane instead of the modelview transform. The two forms round
// differently; a vertex whose object-space distance is within a margin well
// over that difference (the bound of the rounding of either sum, as
// draw_split_by_planes' chunk bounds use) is classified by clip_outcode
// itself, so every vertex gets clip_outcode's answer.
void clip_classify_setup(ClipClassify &cc)
{
    Context *c = g_ctx;
    const Mat4 &mv = eye_modelview();
    cc.np = 0;
    for (int k = 0; k < 6; k++) {
        if (!c->clipPlane[k])
            continue;
        const GLfloat *e = c->clipEq[k];
        for (int col = 0; col < 4; col++) {
            const GLfloat *m = &mv.m[col * 4];
            cc.q[cc.np][col] = e[0] * m[0] + e[1] * m[1] + e[2] * m[2] + e[3] * m[3];
            cc.qa[cc.np][col] = fabsf(e[0] * m[0]) + fabsf(e[1] * m[1]) + fabsf(e[2] * m[2]) +
                                fabsf(e[3] * m[3]);
        }
        cc.bit[cc.np++] = 1u << k;
    }
}

unsigned clip_classify(const ClipClassify &cc, const GLfloat p[4])
{
    unsigned out = 0;
    const GLfloat a0 = fabsf(p[0]), a1 = fabsf(p[1]), a2 = fabsf(p[2]), a3 = fabsf(p[3]);
    for (int k = 0; k < cc.np; k++) {
        const GLfloat *q = cc.q[k], *qa = cc.qa[k];
        GLfloat d = q[0] * p[0] + q[1] * p[1] + q[2] * p[2] + q[3] * p[3];
        GLfloat tol = (qa[0] * a0 + qa[1] * a1 + qa[2] * a2 + qa[3] * a3) * 1e-5f + 1e-30f;
        if (d < -tol)
            out |= cc.bit[k];
        else if (!(d > tol)) {
            return clip_outcode(p);      // near the plane (or not finite): exactly
        }
    }
    return out;
}

static ClipV clipv_lerp(const ClipV &a, const ClipV &b, GLfloat t)
{
    ClipV r;
    r.s = snap_lerp(a.s, b.s, t);
    for (int i = 0; i < 4; i++)
        r.eye[i] = a.eye[i] + (b.eye[i] - a.eye[i]) * t;
    return r;
}

static const int kMaxClipPoly = 4 + 8 + 8;   // a quad gains at most one vertex per plane

// Set while LINE/POINT-mode polygons the near or far plane cuts are clipped
// on the CPU (depth_cut_capture): clip_poly cuts them there too.
static bool s_depthPlanes;

// The near (0) and far (1) planes in eye space: clip z + w >= 0, w - z >= 0.
// inset: a hair inside (1e-5 of w), so vertices made on the plane are not
// cut again by the NV2A's own clipper, whose new edge it would not draw.
static void depth_plane(int k, GLfloat out[4], bool inset = false)
{
    const Context *c = g_ctx;
    const Mat4 &p = c->projection[c->projectionDepth];
    const GLfloat w = inset ? 1.0f - 1e-5f : 1.0f;
    for (int j = 0; j < 4; j++)
        out[j] = w * p.m[j * 4 + 3] + (k ? -p.m[j * 4 + 2] : p.m[j * 4 + 2]);
}

// Sutherland-Hodgman against the enabled user planes (and near and far,
// s_depthPlanes); returns the count.
static int clip_poly(ClipV *v, int n)
{
    Context *c = g_ctx;
    ClipV tmp[kMaxClipPoly];
    for (int p = 0; p < 8 && n > 0; p++) {
        GLfloat eq[4];
        if (p < 6) {
            if (!c->clipPlane[p])
                continue;
            memcpy(eq, c->clipEq[p], sizeof(eq));
        } else {
            if (!s_depthPlanes)
                continue;
            depth_plane(p - 6, eq, true);
        }
        auto dist = [&](const ClipV &u) {
            return eq[0] * u.eye[0] + eq[1] * u.eye[1] + eq[2] * u.eye[2] + eq[3] * u.eye[3];
        };
        int m = 0;
        for (int i = 0; i < n && m < kMaxClipPoly; i++) {
            const ClipV &a = v[i], &b = v[(i + 1) % n];
            GLfloat da = dist(a), db = dist(b);
            if (da >= 0.0f)
                tmp[m++] = a;
            if ((da >= 0.0f) != (db >= 0.0f) && m < kMaxClipPoly) {
                tmp[m] = clipv_lerp(a, b, da / (da - db));
                tmp[m++].s.edge = da >= 0.0f ? 1.0f : a.s.edge;   // as clip_polygon (feedback)
            }
        }
        n = m;
        for (int i = 0; i < n; i++)
            v[i] = tmp[i];
    }
    return n;
}

struct SnapList {
    VertexSnap *v;
    int n, cap;
};

static void snaps_add(SnapList &l, const VertexSnap &s)
{
    if (l.n == l.cap) {
        int cap = l.cap ? l.cap * 2 : 64;
        VertexSnap *nv = (VertexSnap *)realloc(l.v, sizeof(VertexSnap) * (size_t)cap);
        if (!nv)
            return;
        l.v = nv;
        l.cap = cap;
    }
    l.v[l.n++] = s;
}

// Where cut pieces go: filled polygons as one triangle list drawn at the
// end of the primitive (other polygon modes piece by piece).
struct NpotOut {
    SnapList tris;
    bool fill;
};
static NpotOut s_out;
static VertexSnap *s_scratch;

static void npot_emit_poly(NpotOut &o, const VertexSnap *p, int n)
{
    if (!o.fill) {
        draw_pieces(GL_POLYGON, p, n);
        return;
    }
    for (int i = 1; i + 1 < n; i++) {
        snaps_add(o.tris, p[0]);
        snaps_add(o.tris, p[i]);
        snaps_add(o.tris, p[i + 1]);
    }
}

// One polygon of the primitive (vertex indices into v, in GL order), with
// the index of its flat-shading vertex; flags: its edge flags apply
// (independent triangles, quads and polygons only, 2.6.2).
static void clip_draw_polygon(const VertexSnap *src, const int *idx, int n, int provoking, bool flags = true)
{
    Context *c = g_ctx;
    ClipV v[kMaxClipPoly];
    for (int i = 0; i < n; i++) {
        clipv_make(v[i], src[idx[i]]);
        if (!flags)
            v[i].s.edge = 1.0f;
    }
    int m = clip_poly(v, n);
    if (m < 3)
        return;
    VertexSnap out[kMaxClipPoly];
    for (int i = 0; i < m; i++) {
        out[i] = v[i].s;
        if (c->shadeModel == GL_FLAT) {
            // GL colours the whole primitive from its provoking vertex.
            const VertexSnap &pv = src[provoking];
            memcpy(out[i].color, pv.color, sizeof(pv.color));
            memcpy(out[i].secondary, pv.secondary, sizeof(pv.secondary));
            memcpy(out[i].backColor, pv.backColor, sizeof(pv.backColor));
            memcpy(out[i].backSecondary, pv.backSecondary, sizeof(pv.backSecondary));
            memcpy(out[i].normal, pv.normal, sizeof(pv.normal));
        }
    }
    choose_face(out, m);
    if (s_npotUnits && s_scratch)
        npot_split_poly(s_out, s_scratch, out, m, 0);
    else
        draw_pieces(GL_POLYGON, out, m);
}

static void clip_draw_line(SnapList &lines, const VertexSnap &a, const VertexSnap &b)
{
    Context *c = g_ctx;
    ClipV ca, cb;
    clipv_make(ca, a);
    clipv_make(cb, b);
    GLfloat t0 = 0.0f, t1 = 1.0f;
    for (int p = 0; p < 6; p++) {
        if (!c->clipPlane[p])
            continue;
        GLfloat da = plane_dist(ca, p), db = plane_dist(cb, p);
        if (da < 0.0f && db < 0.0f)
            return;
        if (da < 0.0f) {
            GLfloat t = da / (da - db);
            if (t > t0) t0 = t;
        } else if (db < 0.0f) {
            GLfloat t = da / (da - db);
            if (t < t1) t1 = t;
        }
    }
    if (t0 > t1)
        return;
    VertexSnap pa = snap_lerp(a, b, t0), pb = snap_lerp(a, b, t1);
    if (c->shadeModel == GL_FLAT) {
        memcpy(pa.color, b.color, sizeof(b.color));   // a line's provoking vertex is its last
        memcpy(pa.secondary, b.secondary, sizeof(b.secondary));
    }
    if (s_npotUnits) {
        npot_split_line(lines, pa, pb, 0);
        return;
    }
    snaps_add(lines, pa);
    snaps_add(lines, pb);
}

static void clip_draw_cut(GLenum mode, const VertexSnap *src, int n);

// Only user planes to clip by (FILL faces, nothing cut for other reasons):
// the captured draw taken apart by the planes, as draw_split_by_planes does
// for arrays. Each vertex is classified once. In submission order, runs of
// primitives inside every plane are drawn by the GPU as captured (lit and
// generated there), as contiguous pieces of the draw (strips stay strips);
// primitives outside one plane are dropped; consecutive primitives crossing
// a plane are cut together on the CPU (clip_draw_cut, which lights them
// there, GL lighting the vertices before clipping). False when the draw is
// not one for this.
static bool clip_split_snaps(GLenum mode, const VertexSnap *v, int n)
{
    Context *c = g_ctx;
    if (s_eyeFromAttrib || s_depthPlanes || s_npotUnits || n <= 0 || !clip_planes_on_cpu())
        return false;
    if (mode >= GL_TRIANGLES && (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL))
        return false;                     // edge flags: the cut edges of LINE/POINT faces
    uint8_t local[512];
    uint8_t *out = n <= (int)sizeof(local) ? local : (uint8_t *)malloc((size_t)n);
    if (!out)
        return false;
    unsigned any = 0, all = 0xff;
    XGL_PROF_START(tOut);
    ClipClassify cc;
    clip_classify_setup(cc);
    for (int i = 0; i < n; i++) {
        unsigned o = clip_classify(cc, v[i].pos);
        out[i] = (uint8_t)o;
        any |= o;
        all &= o;
    }
    XGL_PROF_STOP(PROF_OUTCODE, tOut);
    if (!any || all || mode == GL_POLYGON) {
        if (!any)
            hw_draw_snaps(mode, v, n);    // inside every plane whole
        else if (!all)
            clip_draw_cut(mode, v, n);    // a polygon is one primitive
        if (out != local)
            free(out);
        return true;                      // (outside one plane whole: nothing)
    }
    SnapList cut = { nullptr, 0, 0 };
    GLenum cutMode = mode == GL_LINE_STRIP || mode == GL_LINE_LOOP ? GL_LINES
                   : mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN ? GL_TRIANGLES
                   : mode == GL_QUAD_STRIP ? GL_QUADS : mode;
    auto flush_cut = [&]() {
        if (cut.n)
            clip_draw_cut(cutMode, cut.v, cut.n);
        cut.n = 0;
    };
    // The run of inside primitives: primitives [ra, rb) by their first vertex.
    int ra = -1, rb = -1;
    VertexSnap *fan = nullptr;
    auto flush_run = [&]() {
        if (ra < 0)
            return;
        if (c->dirty)
            validate_state();             // after a cut piece lit on the CPU (draw_pieces)
        switch (mode) {
        case GL_POINTS: case GL_LINES: case GL_TRIANGLES: case GL_QUADS:
            hw_draw_snaps(mode, v + ra, rb - ra);
            break;
        case GL_LINE_STRIP: case GL_LINE_LOOP:
            hw_draw_snaps(GL_LINE_STRIP, v + ra, rb - ra + 1);   // segments ra..rb-1
            break;
        case GL_QUAD_STRIP:
            hw_draw_snaps(GL_QUAD_STRIP, v + ra, rb - ra + 2);   // quads ra, ra+2, .. rb-2
            break;
        case GL_TRIANGLE_STRIP: {
            int a = ra;
            if (a & 1) {
                // A strip starting at an odd triangle would wind it the
                // other way round: that one on its own, as GL winds it.
                VertexSnap t[3] = { v[a + 1], v[a], v[a + 2] };
                hw_draw_snaps(GL_TRIANGLES, t, 3);
                a++;
            }
            if (a < rb)
                hw_draw_snaps(GL_TRIANGLE_STRIP, v + a, rb - a + 2);
            break;
        }
        case GL_TRIANGLE_FAN: {
            // Triangles (0, i, i+1) for i in [ra, rb): the centre, then ra..rb.
            int m = rb - ra + 2;
            if (!fan)
                fan = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)n);
            if (fan) {
                fan[0] = v[0];
                memcpy(fan + 1, v + ra, sizeof(VertexSnap) * (size_t)(m - 1));
                hw_draw_snaps(GL_TRIANGLE_FAN, fan, m);
            }
            break;
        }
        }
        ra = rb = -1;
    };
    // Primitive `first` (its vertices ix, in GL's order for the cut list).
    auto prim = [&](int first, int step, const int *ix, int k) {
        unsigned pa = 0xff, po = 0;
        for (int j = 0; j < k; j++) {
            pa &= out[ix[j]];
            po |= out[ix[j]];
        }
        if (!po) {
            flush_cut();
            if (ra < 0 || rb != first) {
                flush_run();
                ra = first;
            }
            rb = first + step;
            return;
        }
        flush_run();
        if (pa)
            return;                       // outside one plane: nothing
        for (int j = 0; j < k; j++)
            snaps_add(cut, v[ix[j]]);
    };
    int ix[4];
    switch (mode) {
    case GL_POINTS:
        for (int i = 0; i < n; i++) { ix[0] = i; prim(i, 1, ix, 1); }
        break;
    case GL_LINES:
        for (int i = 0; i + 1 < n; i += 2) { ix[0] = i; ix[1] = i + 1; prim(i, 2, ix, 2); }
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (int i = 0; i + 1 < n; i++) { ix[0] = i; ix[1] = i + 1; prim(i, 1, ix, 2); }
        if (mode == GL_LINE_LOOP && n >= 2) {
            // The closing segment: never contiguous with the run.
            flush_run();
            unsigned a = out[n - 1], b = out[0];
            if (!(a | b)) {
                flush_cut();
                if (c->dirty)
                    validate_state();
                VertexSnap t[2] = { v[n - 1], v[0] };
                hw_draw_snaps(GL_LINES, t, 2);
            } else if (!(a & b)) {
                snaps_add(cut, v[n - 1]);
                snaps_add(cut, v[0]);
            }
        }
        break;
    case GL_TRIANGLES:
        for (int i = 0; i + 2 < n; i += 3) { ix[0] = i; ix[1] = i + 1; ix[2] = i + 2; prim(i, 3, ix, 3); }
        break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            ix[0] = (i & 1) ? i + 1 : i; ix[1] = (i & 1) ? i : i + 1; ix[2] = i + 2;
            prim(i, 1, ix, 3);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (int i = 1; i + 1 < n; i++) { ix[0] = 0; ix[1] = i; ix[2] = i + 1; prim(i, 1, ix, 3); }
        break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4) {
            for (int j = 0; j < 4; j++)
                ix[j] = i + j;
            prim(i, 4, ix, 4);
        }
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2) {
            // Round the quad from 2j+2, so that its last vertex is 2j+3,
            // the strip's flat shading vertex.
            ix[0] = i + 2; ix[1] = i; ix[2] = i + 1; ix[3] = i + 3;
            prim(i, 2, ix, 4);
        }
        break;
    }
    flush_run();
    flush_cut();
    free(cut.v);
    free(fan);
    if (out != local)
        free(out);
    return true;
}

static void clip_draw_primitive(GLenum mode, const VertexSnap *src, int n)
{
    npot_setup();
    if (!clip_split_snaps(mode, src, n))
        clip_draw_cut(mode, src, n);
}

static void clip_draw_cut(GLenum mode, const VertexSnap *src, int n)
{
    Context *c = g_ctx;
    npot_setup();
    VertexSnap *owned;
    const VertexSnap *v = prelit_source(src, n, &owned);
    // (s_eyeFromAttrib: a position-invariant program's outputs, clipped by
    // the user planes, with the pass-through program now bound.)
    bool planes = s_eyeFromAttrib || clip_planes_on_cpu() || s_depthPlanes;
    if (!planes && s_prelit && !s_npotUnits && !(c->lighting && c->twoSide)) {
        // Lit on the CPU (exact spotlights), nothing to cut: one draw.
        draw_pieces(mode, v, n);
        free(owned);
        s_prelit = false;
        return;
    }
    if (!planes && !s_prelit && (!s_npotUnits || npot_in_reach(v, n))) {
        // Nothing to cut: drawn as captured (lit and generated on the GPU).
        free(owned);
        s_prelit = false;
        s_npotUnits = 0;
        s_npotCount = 0;
        hw_draw_snaps(mode, src, n);
        return;
    }
    if (planes && !s_eyeFromAttrib && !s_depthPlanes && !s_prelit && !s_npotUnits) {
        // Only user planes: a draw whose vertices are all inside every plane
        // is inside them whole (each plane's half-space is convex) and goes
        // to the GPU as captured; one whose vertices are all outside the
        // same plane draws nothing.
        unsigned outAll = 0x3f;
        bool allIn = true;
        for (int i = 0; i < n && (allIn || outAll); i++) {
            ClipV p;
            clipv_make(p, v[i]);
            unsigned out = 0;
            for (int k = 0; k < 6; k++)
                if (c->clipPlane[k] && plane_dist(p, k) < 0.0f)
                    out |= 1u << k;
            allIn = allIn && !out;
            outAll &= out;
        }
        if (allIn || outAll) {
            free(owned);
            if (allIn)
                hw_draw_snaps(mode, src, n);
            return;
        }
    }
    s_out.tris.n = 0;
    s_out.fill = c->polyModeFront == GL_FILL && c->polyModeBack == GL_FILL;
    if (s_npotUnits)
        s_scratch = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)(s_npotCount + 1) * 2 * kMaxSplitPoly);
    SnapList list = { nullptr, 0, 0 };
    switch (mode) {
    case GL_POINTS:
        for (int i = 0; i < n; i++) {
            ClipV p;
            clipv_make(p, v[i]);
            bool in = true;
            for (int k = 0; k < 6 && in; k++)
                in = !g_ctx->clipPlane[k] || plane_dist(p, k) >= 0.0f;
            if (in) {
                snaps_add(list, v[i]);
                if (s_npotUnits)
                    npot_point(list.v[list.n - 1]);
            }
        }
        if (list.n)
            draw_pieces(GL_POINTS, list.v, list.n);
        break;
    case GL_LINES:
        for (int i = 0; i + 1 < n; i += 2)
            clip_draw_line(list, v[i], v[i + 1]);
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (int i = 0; i + 1 < n; i++)
            clip_draw_line(list, v[i], v[i + 1]);
        if (mode == GL_LINE_LOOP && n >= 2)
            clip_draw_line(list, v[n - 1], v[0]);
        break;
    case GL_TRIANGLES:
        for (int i = 0; i + 2 < n; i += 3) {
            int idx[3] = { i, i + 1, i + 2 };
            clip_draw_polygon(v, idx, 3, i + 2);
        }
        break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            // Odd triangles are wound the other way round in the strip.
            int idx[3] = { (i & 1) ? i + 1 : i, (i & 1) ? i : i + 1, i + 2 };
            clip_draw_polygon(v, idx, 3, i + 2, false);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (int i = 1; i + 1 < n; i++) {
            int idx[3] = { 0, i, i + 1 };
            clip_draw_polygon(v, idx, 3, i + 1, false);
        }
        break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4) {
            int idx[4] = { i, i + 1, i + 2, i + 3 };
            clip_draw_polygon(v, idx, 4, i + 3);
        }
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2) {
            int idx[4] = { i, i + 1, i + 3, i + 2 };
            clip_draw_polygon(v, idx, 4, i + 3, false);
        }
        break;
    case GL_POLYGON:
        if (n >= 3) {
            // A polygon is convex; clip it whole (up to kMaxClipPoly - 8
            // vertices at once, larger ones as a fan of pieces).
            int idx[kMaxClipPoly];
            const int maxIn = kMaxClipPoly - 8;
            if (n <= maxIn) {
                for (int i = 0; i < n; i++)
                    idx[i] = i;
                clip_draw_polygon(v, idx, n, 0);
            } else {
                for (int s = 1; s + 1 < n; s += maxIn - 2) {
                    int m = 0;
                    idx[m++] = 0;
                    for (int i = s; i < n && m < maxIn; i++)
                        idx[m++] = i;
                    clip_draw_polygon(v, idx, m, 0);
                }
            }
        }
        break;
    }
    if (list.n && mode != GL_POINTS)
        draw_pieces(GL_LINES, list.v, list.n);
    if (s_out.tris.n)
        draw_pieces(GL_TRIANGLES, s_out.tris.v, s_out.tris.n);
    s_out.tris.n = 0;
    free(list.v);
    free(owned);
    free(s_scratch);
    s_scratch = nullptr;
    s_prelit = false;
    s_npotUnits = 0;
    s_npotCount = 0;
}

// ---------------------------------------------------------------------------
// glBegin/glEnd hooks
// ---------------------------------------------------------------------------

// ARB_point_sprite: the NV2A makes sprite coordinates for texture stage 3
// only, and none while multisampling (D3D's sprite enable is the NV2A's
// point smooth enable, which multisampling turns off). With COORD_REPLACE
// on more than one textured unit, or on any while multisampling, points are
// drawn as quads made here instead (draw_sprite_quads); multisampled points
// that are not sprites as discs (GL 1.5 3.3.3: circles, POINT_SMOOTH or
// not), their samples covered as GL's are. Under a vertex program the
// same, from the program's outputs run on the CPU (cpu_prim_end).
static unsigned sprite_units()
{
    Context *c = g_ctx;
    unsigned mask = 0;
    if (!c->pointSprite)
        return 0;
    for (int u = 0; u < kMaxUnits; u++)
        if (c->coordReplace[u] && unit_complete(u))
            mask |= 1u << u;
    return mask;
}

bool sprite_quads_needed(GLenum mode)
{
    Context *c = g_ctx;
    if (mode != GL_POINTS || c->renderMode != GL_RENDER)
        return false;
    if (!c->pointSprite)
        return multisampling();          // discs
    unsigned m = sprite_units();
    if (multisampling())
        return m != 0;
    return (m & (m - 1)) != 0;          // two units or more
}

static bool stippled_polygons_needed(GLenum mode);

// Polygons drawn in LINE or POINT mode: an edge the near or far plane
// cuts along is a boundary edge (GL 1.5 2.12), but the NV2A's clipper draws
// none there (measured, local/feedback-edges). Such polygons are captured,
// and those with a vertex past near or far are clipped on the CPU
// (depth_cut); the rest go to the GPU as they are.
static bool depth_cut_capture(GLenum mode)
{
    Context *c = g_ctx;
    return mode >= GL_TRIANGLES && mode <= GL_POLYGON && !c->depthClamp && !vp_active() &&
           (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL);
}

static bool depth_cut(const VertexSnap *v, int n)
{
    GLfloat nearEq[4], farEq[4];
    depth_plane(0, nearEq);
    depth_plane(1, farEq);
    for (int i = 0; i < n; i++) {
        ClipV p;
        clipv_make(p, v[i]);
        GLfloat dn = 0.0f, df = 0.0f;
        for (int j = 0; j < 4; j++) {
            dn += nearEq[j] * p.eye[j];
            df += farEq[j] * p.eye[j];
        }
        if (dn < 0.0f || df < 0.0f)
            return true;
    }
    return false;
}

bool cpu_prim_needed(GLenum mode)
{
    XGL_PROF(PROF_CPUPRIM);
    Context *c = g_ctx;
    if (c->renderMode != GL_RENDER)
        return true;
    if (sprite_quads_needed(mode) || stippled_polygons_needed(mode) || depth_cut_capture(mode))
        return true;
    if (vp_cpu())
        return true;                   // a vertex program over the native limits
    if (clip_planes_on_cpu() || spot_lighting_on_cpu())
        return true;
    if (mode == GL_POINTS && attenuated_points_cpu())
        return true;                   // derived sizes rounded (gl_vertex.cpp)
    if (fog_abs_on_cpu())
        return true;                   // |z_eye| fog distances (gl_state.cpp)
    return c->lineStipple && (mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP);
}

// Long captured primitives are drawn in pieces as they come (cpu_prim_slot)
// when cpu_prim_end would take them primitive by primitive anyway (the
// last of its branches): the capture then stays a few dozen kilobytes, in
// the processor's cache, however long the glBegin/glEnd. Each piece ends on
// a primitive boundary; strips keep their last vertices (an even count, so
// the winding goes on), fans their first and last, line loops are drawn as
// strips with the first vertex kept for the closing segment.
static bool s_pieces;
static bool s_loopFirstKept;
static VertexSnap s_loopFirst;
static const int kPiece = 120;                // a multiple of 1, 2, 3 and 4

static void cpu_prim_draw(GLenum mode, const VertexSnap *v, int n, bool cut)
{
    if (g_ctx->dirty)
        validate_state();                          // after an earlier piece lit on the CPU
    if (cut || clip_planes_on_cpu() || npot_cpu_possible() || spot_lighting_on_cpu()) {
        s_depthPlanes = cut;                       // near and far (LINE/POINT modes)
        clip_draw_primitive(mode, v, n);           // user planes, non-power-of-two repeat
        s_depthPlanes = false;
    } else {
        hw_draw_snaps(mode, v, n);                 // two-pass blending
    }
}

void cpu_prim_begin(GLenum mode)
{
    Context *c = g_ctx;
    bool lines = mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
    s_pieces = c->renderMode == GL_RENDER && mode != GL_POLYGON && !vp_active() &&
               !sprite_quads_needed(mode) && !stippled_polygons_needed(mode) && !depth_cut_capture(mode) &&
               !(c->lineStipple && lines);
    s_loopFirstKept = false;
    if (c->cpuCap > 4 * kPiece) {
        // A long capture that could not be drawn in pieces: not kept.
        free(c->cpuVerts);
        c->cpuVerts = nullptr;
        c->cpuCap = 0;
    }
}

static void cpu_prim_piece()
{
    Context *c = g_ctx;
    GLenum mode = c->beginMode;
    int n = c->cpuCount, keep;
    switch (mode) {
    case GL_POINTS:         keep = 0; break;
    case GL_LINES:          keep = n % 2 ? -1 : 0; break;
    case GL_TRIANGLES:      keep = n % 3 ? -1 : 0; break;
    case GL_QUADS:          keep = n % 4 ? -1 : 0; break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:      keep = 1; break;
    case GL_TRIANGLE_STRIP:
    case GL_QUAD_STRIP:     keep = n % 2 ? -1 : 2; break;
    case GL_TRIANGLE_FAN:   keep = 2; break;
    default:                keep = -1; break;
    }
    if (keep < 0)
        return;
    VertexSnap *v = c->cpuVerts;
    if (mode == GL_LINE_LOOP && !s_loopFirstKept) {
        s_loopFirst = v[0];
        s_loopFirstKept = true;
    }
    c->inBegin = false;                            // drawn as glEnd draws
    cpu_prim_draw(mode == GL_LINE_LOOP ? GL_LINE_STRIP : mode, v, n, false);
    c->inBegin = true;
    if (mode == GL_TRIANGLE_FAN)
        v[1] = v[n - 1];                           // the centre stays first
    else if (keep)
        memmove(v, v + n - keep, sizeof(VertexSnap) * (size_t)keep);
    c->cpuCount = keep;
}

// The next captured vertex's place (filled in by the caller), or null.
VertexSnap *cpu_prim_slot()
{
    Context *c = g_ctx;
    if (s_pieces && c->cpuCount >= kPiece)
        cpu_prim_piece();
    if (c->cpuCount == c->cpuCap) {
        int cap = c->cpuCap ? c->cpuCap * 2 : 256;
        VertexSnap *nv = (VertexSnap *)realloc(c->cpuVerts, sizeof(VertexSnap) * (size_t)cap);
        if (!nv) {
            set_error(GL_OUT_OF_MEMORY);
            return nullptr;
        }
        c->cpuVerts = nv;
        c->cpuCap = cap;
    }
    return &c->cpuVerts[c->cpuCount++];
}

void cpu_prim_vertex(const VertexSnap &v)
{
    if (VertexSnap *s = cpu_prim_slot())
        *s = v;
}

static inline void sprite_xform(const Mat4 &m, const GLfloat v[4], GLfloat out[4])
{
    for (int r = 0; r < 4; r++)
        out[r] = m.m[r] * v[0] + m.m[4 + r] * v[1] + m.m[8 + r] * v[2] + m.m[12 + r] * v[3];
}

// Each point a quad: each replaced unit gets s 0..1 left to right and t 0..1
// top to bottom (ARB_point_sprite), the other units the point's coordinates;
// or, multisampled and not a sprite, a disc (a fan fine enough to be within
// a tenth of a pixel of the circle). The size is the derived one (distance
// attenuation, clamped); while multisampling a point below the fade
// threshold is drawn at the threshold with its alpha scaled by
// (size / threshold)^2 (GL 1.5 3.3). A point is discarded whole when its
// centre is clipped (GL 1.5 2.12). The corners are made in clip space and
// taken back to eye space, drawn with an identity modelview so fog and the
// eye position stay GL's.
// vpOut: the vertices are a vertex program's outputs (vp_output_snap): the
// position in clip space, the size the program's when it writes one
// (VERTEX_PROGRAM_POINT_SIZE, else the current size, not attenuated:
// ARB_vertex_program 2.14.3), the corners drawn in clip space through the
// pass-through program; user clip planes only for position-invariant
// programs (2.11: undefined otherwise), from GL's eye position.
static void draw_sprite_quads(const VertexSnap *src, int n, bool vpOut = false)
{
    Context *c = g_ctx;
    unsigned units = sprite_units();
    Mat4 mv = eye_modelview(), pr = c->projection[c->projectionDepth], inv;
    if (!vpOut && !mat_invert(inv, pr))
        return;
    s_npotUnits = 0;
    s_npotCount = 0;
    const bool ms = multisampling();
    const bool disc = ms && !c->pointSprite;
    const int kMaxSeg = 32;
    VertexSnap *owned = nullptr;
    const VertexSnap *v = src;
    if (!vpOut)
        v = prelit_source(src, n, &owned);   // lit colours and texgen, in object space
    bool prelit = vpOut ? false : s_prelit;
    const bool planesOn = !vpOut || vp_current_invariant();
    VertexSnap *tris = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)(disc ? 3 * kMaxSeg : 6) * (size_t)n);
    if (!tris) {
        free(owned);
        s_prelit = false;
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    const GLfloat *a = c->pointAttenuation;
    bool attenuated = !vpOut && (a[0] != 1.0f || a[1] != 0.0f || a[2] != 0.0f);
    GLfloat vw = (GLfloat)(c->viewport[2] > 0 ? c->viewport[2] : 1);
    GLfloat vh = (GLfloat)(c->viewport[3] > 0 ? c->viewport[3] : 1);
    GLfloat maxSize = c->pointSizeMax < 63.875f ? c->pointSizeMax : 63.875f;
    int m = 0;
    for (int i = 0; i < n; i++) {
        GLfloat e[4], cl[4];
        if (vpOut) {
            memcpy(cl, v[i].pos, sizeof(cl));
            sprite_xform(mv, v[i].vattrib[13], e);   // the object position (position-invariant programs)
        } else {
            sprite_xform(mv, v[i].pos, e);
            sprite_xform(pr, e, cl);
        }
        if (cl[3] <= 0.0f || cl[0] < -cl[3] || cl[0] > cl[3] || cl[1] < -cl[3] || cl[1] > cl[3] ||
            cl[2] < -cl[3] || cl[2] > cl[3])
            continue;
        bool out = false;
        for (int k = 0; k < 6 && !out && planesOn; k++)
            if (c->clipPlane[k]) {
                const GLfloat *q = c->clipEq[k];
                out = q[0] * e[0] + q[1] * e[1] + q[2] * e[2] + q[3] * e[3] < 0.0f;
            }
        if (out)
            continue;
        GLfloat size = vpOut && c->vpPointSize ? v[i].vattrib[6][0] : c->pointSize;
        if (attenuated) {
            GLfloat d = __builtin_sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
            GLfloat att = a[0] + a[1] * d + a[2] * d * d;
            if (att > 0.0f)
                size *= __builtin_sqrtf(1.0f / att);
            size = clampf(size, c->pointSizeMin, maxSize);
        } else if (ms) {
            size = clampf(size, c->pointSizeMin, maxSize);
        } else {
            size = clampf(size, 1.0f, maxSize);
        }
        GLfloat fade = 1.0f;
        if (ms && c->pointFadeThreshold > 0.0f && size < c->pointFadeThreshold) {
            fade = size / c->pointFadeThreshold;
            fade *= fade;
            size = c->pointFadeThreshold;
        }
        GLfloat ox = size / vw * cl[3], oy = size / vh * cl[3];   // half the size, in clip units
        if (disc) {
            // Segments: the circle within 0.1 pixel (r (1 - cos(pi / k))).
            GLfloat r = size * 0.5f;
            int segs = 8;
            while (segs < kMaxSeg && r * (1.0f - __builtin_cosf(3.14159265f / (GLfloat)segs)) > 0.1f)
                segs += 4;
            VertexSnap centre = v[i];
            centre.color[3] *= fade;
            centre.backColor[3] *= fade;
            VertexSnap ring[kMaxSeg + 1];
            for (int k = 0; k <= segs; k++) {
                GLfloat ang = 6.28318531f * (GLfloat)(k % segs) / (GLfloat)segs;
                GLfloat cc[4] = { cl[0] + __builtin_cosf(ang) * ox, cl[1] + __builtin_sinf(ang) * oy, cl[2], cl[3] };
                ring[k] = centre;
                if (vpOut)
                    memcpy(ring[k].pos, cc, sizeof(cc));
                else
                    sprite_xform(inv, cc, ring[k].pos);
            }
            for (int k = 0; k < segs; k++) {
                tris[m++] = centre;
                tris[m++] = ring[k];
                tris[m++] = ring[k + 1];
            }
            continue;
        }
        static const GLfloat cx[4] = { -1, 1, 1, -1 }, cy[4] = { -1, -1, 1, 1 };
        VertexSnap q[4];
        for (int k = 0; k < 4; k++) {
            GLfloat cc[4] = { cl[0] + cx[k] * ox, cl[1] + cy[k] * oy, cl[2], cl[3] };
            q[k] = v[i];
            q[k].color[3] *= fade;
            q[k].backColor[3] *= fade;
            if (vpOut)
                memcpy(q[k].pos, cc, sizeof(cc));
            else
                sprite_xform(inv, cc, q[k].pos);
            for (int u = 0; u < kMaxUnits; u++)
                if (units & (1u << u)) {
                    q[k].tex[u][0] = cx[k] < 0.0f ? 0.0f : 1.0f;
                    q[k].tex[u][1] = cy[k] > 0.0f ? 0.0f : 1.0f;   // t 0 at the top
                    q[k].tex[u][2] = 0.0f;
                    q[k].tex[u][3] = 1.0f;
                }
        }
        static const int order[6] = { 0, 1, 2, 0, 2, 3 };
        for (int k = 0; k < 6; k++)
            tris[m++] = q[order[k]];
    }
    if (m) {
        // Drawn as GL draws points: no culling, polygon mode, stipple, offset
        // or clip planes (already applied to the centres).
        bool cull = c->cullEnabled, stip = c->polygonStipple, offFill = c->offsetFill;
        GLenum pf = c->polyModeFront, pb = c->polyModeBack;
        bool planes[6];
        memcpy(planes, c->clipPlane, sizeof(planes));
        Mat4 savedMv = c->modelview[c->modelviewDepth];
        c->cullEnabled = false;
        c->polygonStipple = false;
        c->offsetFill = false;
        c->polyModeFront = c->polyModeBack = GL_FILL;
        memset(c->clipPlane, 0, sizeof(c->clipPlane));
        if (!vpOut)
            mat_identity(c->modelview[c->modelviewDepth]);
        apply_polygon_offset();
        apply_polygon_mode();
        apply_polygon_stipple();
        set_drawing_mode(GL_TRIANGLES);
        c->dirty |= DIRTY_CULL | DIRTY_TEXTURES | DIRTY_MODELVIEW | DIRTY_LIGHTING;
        if (vpOut) {
            // clip-space corners: the pass-through program's own inputs
            if (vp_pass_through_begin()) {
                validate_state();
                hw_draw_snaps(GL_TRIANGLES, tris, m);
                vp_pass_through_end();
            }
        } else {
            s_prelit = prelit;
            s_npotUnits = units;             // their coordinates are final: no texture matrix
            draw_pieces(GL_TRIANGLES, tris, m);
            s_npotUnits = 0;
        }
        c->modelview[c->modelviewDepth] = savedMv;
        c->cullEnabled = cull;
        c->polygonStipple = stip;
        c->offsetFill = offFill;
        c->polyModeFront = pf;
        c->polyModeBack = pb;
        memcpy(c->clipPlane, planes, sizeof(planes));
        apply_polygon_offset();
        apply_polygon_mode();
        apply_polygon_stipple();
        set_drawing_mode(GL_POINTS);
        c->dirty |= DIRTY_CULL | DIRTY_TEXTURES | DIRTY_MODELVIEW | DIRTY_LIGHTING;
    }
    free(tris);
    free(owned);
    s_prelit = false;
}

// ---------------------------------------------------------------------------
// Stippled LINE-mode polygons (GL_RENDER)
// ---------------------------------------------------------------------------
//
// A polygon drawn in LINE mode is rasterised as line segments, line stipple
// applying, its counter restarting with each polygon and running on along
// the edges (GL 1.5 3.5.4). The NV2A has no stipple. Each polygon is taken
// apart here: its facing decides its mode (and culling); a LINE face's
// boundary edges are cut into dashes (stipple_segment), each dash drawn as
// a triangle in the polygon's plane - the dash and a point inside the
// polygon - in LINE mode with only the dash's edge flagged, so the NV2A
// still applies its own polygon offset (the polygon's slope), line width
// and smoothing to it. Faces in FILL or POINT mode are drawn as fans whose
// edge flags keep the polygon's (interior edges unflagged, each vertex
// flagged once).

static bool stippled_polygons_needed(GLenum mode)
{
    Context *c = g_ctx;
    return c->lineStipple && mode >= GL_TRIANGLES && mode <= GL_POLYGON && !vp_active() &&
           (c->polyModeFront == GL_LINE || c->polyModeBack == GL_LINE);
}

static void draw_stippled_polygons(GLenum mode, const VertexSnap *src, int n)
{
    Context *c = g_ctx;
    VertexSnap *owned;
    const VertexSnap *lit = prelit_source(src, n, &owned);   // the dashes take lit colours
    bool prelit = s_prelit;
    VertexSnap *p = (VertexSnap *)malloc(sizeof(VertexSnap) * 2 * (size_t)n);
    if (!p) {
        free(owned);
        s_prelit = false;
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    VertexSnap *q = p + n;
    SnapList fill = { nullptr, 0, 0 }, dash = { nullptr, 0, 0 };

    auto polygon = [&](const int *idx, int cnt, int provoking, bool flags) {
        for (int i = 0; i < cnt; i++) {
            p[i] = src[idx[i]];
            q[i] = lit[idx[i]];
            if (!flags)
                p[i].edge = q[i].edge = 1.0f;   // edge flags: independent primitives only (2.6.2)
            if (c->shadeModel == GL_FLAT && idx[i] != provoking) {
                // GL colours the whole polygon from its provoking vertex.
                const VertexSnap *pv[2] = { &src[provoking], &lit[provoking] };
                VertexSnap *d[2] = { &p[i], &q[i] };
                for (int k = 0; k < 2; k++) {
                    memcpy(d[k]->color, pv[k]->color, sizeof(pv[k]->color));
                    memcpy(d[k]->secondary, pv[k]->secondary, sizeof(pv[k]->secondary));
                    memcpy(d[k]->backColor, pv[k]->backColor, sizeof(pv[k]->backColor));
                    memcpy(d[k]->backSecondary, pv[k]->backSecondary, sizeof(pv[k]->backSecondary));
                    memcpy(d[k]->normal, pv[k]->normal, sizeof(pv[k]->normal));
                }
            }
        }
        GLfloat area = 0.0f, w0[4], w1[4];
        CpuVertex cv;
        cpu_transform(p[cnt - 1], cv, false);
        cpu_window(cv, w0);
        for (int i = 0; i < cnt; i++) {
            cpu_transform(p[i], cv, false);
            cpu_window(cv, w1);
            area += w0[0] * w1[1] - w1[0] * w0[1];
            memcpy(w0, w1, sizeof(w0));
        }
        bool front = (area > 0.0f) == (c->frontFace == GL_CCW);
        if (c->cullEnabled && (c->cullMode == GL_FRONT_AND_BACK || (c->cullMode == GL_FRONT) == front))
            return;
        if ((front ? c->polyModeFront : c->polyModeBack) != GL_LINE) {
            for (int k = 1; k + 1 < cnt; k++) {
                VertexSnap t[3] = { p[0], p[k], p[k + 1] };
                t[0].edge = k == 1 ? p[0].edge : 0.0f;
                t[2].edge = k + 1 == cnt - 1 ? p[cnt - 1].edge : 0.0f;
                for (int j = 0; j < 3; j++)
                    snaps_add(fill, t[j]);
            }
            return;
        }
        s_prelit = prelit;
        choose_face(q, cnt);                   // two-sided lighting: the face's colours
        // A point inside the polygon for the dash triangles: halfway from
        // each dash to the centroid (homogeneous: on the polygon's plane).
        GLfloat cen[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < cnt; i++)
            for (int k = 0; k < 4; k++)
                cen[k] += q[i].pos[k] / (GLfloat)cnt;
        unsigned counter = 0;
        for (int i = 0; i < cnt; i++) {
            if (q[i].edge < 0.5f)
                continue;
            DashOut d = { nullptr, 0, 0 };
            stipple_segment(q[i], q[(i + 1) % cnt], counter, d);
            for (int k = 0; k + 1 < d.n; k += 2) {
                VertexSnap a = d.v[k], b = d.v[k + 1], in = d.v[k];
                for (int j = 0; j < 4; j++)
                    in.pos[j] = 0.25f * (a.pos[j] + b.pos[j]) + 0.5f * cen[j];
                a.edge = 1.0f;
                b.edge = in.edge = 0.0f;
                snaps_add(dash, a);
                snaps_add(dash, b);
                snaps_add(dash, in);
            }
            free(d.v);
        }
    };

    int idx[4];
    switch (mode) {
    case GL_TRIANGLES:
        for (int i = 0; i + 2 < n; i += 3) {
            idx[0] = i; idx[1] = i + 1; idx[2] = i + 2;
            polygon(idx, 3, i + 2, true);
        }
        break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            idx[0] = (i & 1) ? i + 1 : i; idx[1] = (i & 1) ? i : i + 1; idx[2] = i + 2;
            polygon(idx, 3, i + 2, false);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (int i = 1; i + 1 < n; i++) {
            idx[0] = 0; idx[1] = i; idx[2] = i + 1;
            polygon(idx, 3, i + 1, false);
        }
        break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4) {
            idx[0] = i; idx[1] = i + 1; idx[2] = i + 2; idx[3] = i + 3;
            polygon(idx, 4, i + 3, true);
        }
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2) {
            idx[0] = i; idx[1] = i + 1; idx[2] = i + 3; idx[3] = i + 2;
            polygon(idx, 4, i + 3, false);
        }
        break;
    case GL_POLYGON:
        if (n >= 3) {
            int *all = (int *)malloc(sizeof(int) * (size_t)n);
            if (all) {
                for (int i = 0; i < n; i++)
                    all[i] = i;
                polygon(all, n, 0, true);
                free(all);
            }
        }
        break;
    }
    if (dash.n) {
        s_prelit = prelit;
        draw_pieces(GL_TRIANGLES, dash.v, dash.n);
    }
    s_prelit = false;
    free(owned);
    if (fill.n) {
        if (clip_planes_on_cpu() || npot_cpu_possible() || spot_lighting_on_cpu())
            clip_draw_primitive(GL_TRIANGLES, fill.v, fill.n);
        else
            hw_draw_snaps(GL_TRIANGLES, fill.v, fill.n);
    }
    free(fill.v);
    free(dash.v);
    free(p);
}

void cpu_prim_end(GLenum mode)
{
    Context *c = g_ctx;
    s_pieces = false;
    if (s_loopFirstKept && mode == GL_LINE_LOOP) {
        // Drawn in pieces (cpu_prim_piece): the rest as a strip, closed.
        s_loopFirstKept = false;
        if (VertexSnap *s = cpu_prim_slot())
            *s = s_loopFirst;
        mode = GL_LINE_STRIP;
    }
    int n = c->cpuCount;
    c->cpuCount = 0;
    if (n == 0)
        return;
    if (c->renderMode == GL_RENDER) {
        bool stipple = c->lineStipple && (mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP);
        if (vp_active() && sprite_quads_needed(mode)) {
            VertexSnap *o = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)n);
            if (!o)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            for (int i = 0; i < n; i++)
                vp_output_snap(c->cpuVerts[i], o[i]);
            draw_sprite_quads(o, n, true);
            free(o);
            return;
        }
        if (vp_active() && (vp_cpu() || clip_planes_on_cpu() || stipple)) {
            // The program run on the CPU, its outputs clipped (position-
            // invariant programs: GL's eye position from the object
            // position) and stippled as GL does to the vertices a program
            // makes, drawn through the pass-through program.
            VertexSnap *o = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)n);
            if (!o)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            for (int i = 0; i < n; i++)
                vp_output_snap(c->cpuVerts[i], o[i]);
            bool planes = clip_planes_on_cpu();
            if (vp_pass_through_begin()) {
                s_eyeFromAttrib = true;
                validate_state();
                if (stipple)
                    draw_stippled_lines(mode, o, n);
                else if (planes)
                    clip_draw_primitive(mode, o, n);
                else
                    hw_draw_snaps(mode, o, n);
                s_eyeFromAttrib = false;
                vp_pass_through_end();
            }
            free(o);
            return;
        }
        if (sprite_quads_needed(mode)) {
            draw_sprite_quads(c->cpuVerts, n);
            return;
        }
        if (stippled_polygons_needed(mode)) {
            draw_stippled_polygons(mode, c->cpuVerts, n);
            return;
        }
        bool cut = depth_cut_capture(mode) && depth_cut(c->cpuVerts, n);
        if (c->lineStipple && (mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP)) {
            draw_stippled_lines(mode, c->cpuVerts, n);   // clips against the user planes too
        } else {
            cpu_prim_draw(mode, c->cpuVerts, n, cut);
        }
        return;
    }
    CpuVertex *cv = (CpuVertex *)malloc(sizeof(CpuVertex) * (size_t)n);
    if (!cv)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    bool attribs = c->renderMode == GL_FEEDBACK;
    for (int i = 0; i < n; i++)
        cpu_transform(c->cpuVerts[i], cv[i], attribs);
    assemble(mode, cv, n);
    free(cv);
}

void select_shutdown()
{
    Context *c = g_ctx;
    free(c->cpuVerts);
    c->cpuVerts = nullptr;
    c->cpuCount = c->cpuCap = 0;
}

} // namespace xgl

using namespace xgl;

extern "C" {

GLint APIENTRY glRenderMode(GLenum mode)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return 0;
    }
    if (mode != GL_RENDER && mode != GL_SELECT && mode != GL_FEEDBACK) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    GLint result = 0;
    switch (c->renderMode) {
    case GL_SELECT:
        select_flush_hit();
        result = c->renderOverflow ? -1 : c->hitCount;
        break;
    case GL_FEEDBACK:
        result = c->renderOverflow ? -1 : c->feedbackCount;
        break;
    }
    if (mode == GL_SELECT && !c->selectBuf) {
        set_error(GL_INVALID_OPERATION);
        return 0;
    }
    if (mode == GL_FEEDBACK && !c->feedbackBuf) {
        set_error(GL_INVALID_OPERATION);
        return 0;
    }
    c->renderMode = mode;
    c->renderOverflow = false;
    c->selectCount = 0;
    c->hitCount = 0;
    c->hitFlag = false;
    c->hitMinZ = 1.0f;
    c->hitMaxZ = 0.0f;
    c->feedbackCount = 0;
    return result;
}

void APIENTRY glFeedbackBuffer(GLsizei size, GLenum type, GLfloat *buffer)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode == GL_FEEDBACK)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (type != GL_2D && type != GL_3D && type != GL_3D_COLOR &&
        type != GL_3D_COLOR_TEXTURE && type != GL_4D_COLOR_TEXTURE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (size < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    c->feedbackBuf = buffer;
    c->feedbackSize = size;
    c->feedbackType = type;
    c->feedbackCount = 0;
}

void APIENTRY glSelectBuffer(GLsizei size, GLuint *buffer)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode == GL_SELECT)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (size < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    c->selectBuf = buffer;
    c->selectSize = size;
    c->selectCount = 0;
}

void APIENTRY glPassThrough(GLfloat token)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode == GL_FEEDBACK) {
        fb_put((GLfloat)GL_PASS_THROUGH_TOKEN);
        fb_put(token);
    }
}

void APIENTRY glInitNames(void)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode != GL_SELECT)
        return;
    select_flush_hit();
    c->nameDepth = 0;
}

void APIENTRY glLoadName(GLuint name)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode != GL_SELECT)
        return;
    if (c->nameDepth == 0)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    select_flush_hit();
    c->nameStack[c->nameDepth - 1] = name;
}

void APIENTRY glPushName(GLuint name)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode != GL_SELECT)
        return;
    if (c->nameDepth >= kNameStackDepth)
        GL_ERROR_RETURN(GL_STACK_OVERFLOW);
    select_flush_hit();
    c->nameStack[c->nameDepth++] = name;
}

void APIENTRY glPopName(void)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->renderMode != GL_SELECT)
        return;
    if (c->nameDepth == 0)
        GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
    select_flush_hit();
    c->nameDepth--;
}

void APIENTRY glLineStipple(GLint factor, GLushort pattern)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    c->lineStippleFactor = factor < 1 ? 1 : (factor > 256 ? 256 : factor);
    c->lineStipplePattern = pattern;
}

} // extern "C"
