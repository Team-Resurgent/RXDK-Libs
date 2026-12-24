/*
 * libgl: immediate mode (glBegin/glEnd, glVertex, glColor, glNormal,
 * glTexCoord, glRect) on the Xbox Begin/End path.
 *
 * The NV2A keeps a current value for each of its 16 vertex attributes.
 * SetVertexData* writes one; setting the position register emits a vertex
 * with the current values of the others. That is GL's model exactly, so
 * glColor & co. write straight to the hardware whether or not they are
 * inside glBegin/glEnd, and vertex-array draws pick up the same values for
 * attributes that have no array.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

static const DWORD kPersistent = D3DUSAGE_PERSISTENTDIFFUSE | D3DUSAGE_PERSISTENTSPECULAR |
                                 D3DUSAGE_PERSISTENTBACKDIFFUSE | D3DUSAGE_PERSISTENTBACKSPECULAR;

// GL 1.4 point fade: with multisampling, a point whose derived size is
// below GL_POINT_FADE_THRESHOLD_SIZE is drawn at the threshold with its
// alpha scaled by (size / threshold)^2. The NV2A sizes points itself (the
// minimum is raised to the threshold); the alpha is scaled here.
// Whether point_fade can give less than 1 for this primitive.
static bool point_fade_possible()
{
    const Context *c = g_ctx;
    return c->drawingPoints && c->samples && c->multisample && !c->fbo && c->pointFadeThreshold > 0.0f &&
           !vp_active();
}

static float point_fade(float x, float y, float z, float w)
{
    Context *c = g_ctx;
    if (!point_fade_possible())
        return 1.0f;
    const float *a = c->pointAttenuation;
    float size = c->pointSize;
    if (a[1] != 0.0f || a[2] != 0.0f || a[0] != 1.0f) {
        const float *m = eye_modelview().m;
        float ex = m[0] * x + m[4] * y + m[8] * z + m[12] * w;
        float ey = m[1] * x + m[5] * y + m[9] * z + m[13] * w;
        float ez = m[2] * x + m[6] * y + m[10] * z + m[14] * w;
        float d = sqrtf(ex * ex + ey * ey + ez * ez);
        float att = a[0] + a[1] * d + a[2] * d * d;
        size = att > 0.0f ? size * sqrtf(1.0f / att) : size;
    }
    size = clampf(size, c->pointSizeMin, c->pointSizeMax);
    if (size >= c->pointFadeThreshold)
        return 1.0f;
    float f = size / c->pointFadeThreshold;
    return f * f;
}

// GL 1.4 point parameters, no multisampling: a derived (attenuated) size is
// rounded to the nearest integer like any non-antialiased point's (3.3),
// which the NV2A, deriving it per vertex in hardware (6.3 fixed point), does
// not do. Such points are captured (cpu_prim_needed), each one's size
// derived and rounded here, and runs of points of one size drawn with that
// size and the hardware's attenuation off (draw_points_sized). Sprites are
// not rounded (ARB_point_sprite), multisampled points are discs made on the
// CPU, and a vertex program's sizes are its own.
// Smooth (round) attenuated points are not rounded either (3.3.2), but are
// sized here too: each one's sprite d + 2 wide and its coverage table made
// for d (gl_texture.cpp, point_disc_grid_texture), as for a smooth point of
// the current size (apply_point_line), which the NV2A's per-vertex sizes
// cannot give. Square smooth points (unit 3's stage taken) keep the NV2A's.
bool attenuated_points_cpu()
{
    Context *c = g_ctx;
    if (!c->drawingPoints || vp_active() || c->pointSprite || multisampling())
        return false;
    if (c->pointSmooth && !round_points_possible())
        return false;
    const float *a = c->pointAttenuation;
    return a[0] != 1.0f || a[1] != 0.0f || a[2] != 0.0f;
}

static void draw_snaps_once(GLenum mode, const VertexSnap *v, int n);

static float rounded_point_size(const VertexSnap &v)
{
    Context *c = g_ctx;
    const float *a = c->pointAttenuation, *m = eye_modelview().m, *p = v.pos;
    float ex = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12] * p[3];
    float ey = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13] * p[3];
    float ez = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14] * p[3];
    float d = sqrtf(ex * ex + ey * ey + ez * ez);
    float att = a[0] + a[1] * d + a[2] * d * d;
    float size = att > 0.0f ? c->pointSize * sqrtf(1.0f / att) : c->pointSize;
    size = clampf(size, c->pointSizeMin, c->pointSizeMax);
    if (c->pointSmooth) {
        // the smooth point range, then the NV2A's size granularity (1/8)
        size = clampf(size, 1.0f, kSmoothPointMax);
        return __builtin_floorf(size * 8.0f + 0.5f) * 0.125f;
    }
    size = size < 1.5f ? 1.0f : __builtin_floorf(size + 0.5f);
    return size < 63.0f ? size : 63.0f;       // the largest whole size the NV2A draws (63.875)
}

static void draw_points_sized(const VertexSnap *v, int n)
{
    auto dw = [](float f) { DWORD d; memcpy(&d, &f, 4); return d; };
    D3DDevice_SetRenderState(D3DRS_POINTSCALEENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_POINTSIZE_MIN, dw(0.0f));
    D3DDevice_SetRenderState(D3DRS_POINTSIZE_MAX, dw(63.875f));
    int passes = draw_passes(GL_POINTS);
    const bool smooth = g_ctx->pointSmooth;
    float size = rounded_point_size(v[0]);
    for (int i = 0; i < n;) {
        int j = i + 1;
        float next = 0.0f;
        while (j < n && (next = rounded_point_size(v[j])) == size)
            j++;
        if (smooth) {
            // the sprite 2 px wider, its coverage on stage 3 (flush_textures)
            D3DDevice_SetRenderState(D3DRS_POINTSIZE, dw(size + 2.0f));
            D3DDevice_SetTexture(3, (D3DBaseTexture *)point_disc_grid_texture(size));
        } else {
            D3DDevice_SetRenderState(D3DRS_POINTSIZE, dw(size));
        }
        for (int p = 0; p < passes; p++) {
            draw_pass(p);
            draw_snaps_once(GL_POINTS, v + i, j - i);
        }
        i = j;
        size = next;
    }
    draw_pass(-1);
    apply_point_line();                       // the attenuation back
    if (smooth)
        g_ctx->dirty |= DIRTY_TEXTURES;       // stage 3's table back
}

void send_weights()
{
    const Context *c = g_ctx;
    const GLfloat *w = c->weight;
    // One unit with a free weight is blended as two units of MODELVIEW0
    // (flush_transforms): the second one's weight is 0.
    bool oneFree = !vp_active() && c->vertexBlend && !c->weightSumUnity && c->activeUnits <= 1;
    vertex_data4f(D3DVSDE_BLENDWEIGHT, w[0], oneFree ? 0.0f : w[1], w[2], w[3]);
}

void set_vertex_shader(DWORD handle)
{
    Context *c = g_ctx;
    if (c->currentShader == handle)
        return;
    c->currentShader = handle;
    D3DDevice_SetVertexShader(handle);
}

void vertex_init()
{
    Context *c = g_ctx;
    // Immediate-mode shader: fixed function, every attribute persistent.
    // Texture coordinates are declared 3-wide: for 3 inputs D3D loads the
    // whole 4x4 texture matrix into the hardware, which then multiplies the
    // full (s,t,r,q) attribute that glTexCoord4f wrote. (D3D's fixed-function
    // path has no case for a 4-wide declaration.)
    static const DWORD decl[] = {
        D3DVSD_STREAM(0),
        D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT4),
        D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT3),
        D3DVSD_REG(D3DVSDE_TEXCOORD1, D3DVSDT_FLOAT3),
        D3DVSD_REG(D3DVSDE_TEXCOORD2, D3DVSDT_FLOAT3),
        D3DVSD_REG(D3DVSDE_TEXCOORD3, D3DVSDT_FLOAT3),
        D3DVSD_END()
    };
    D3DDevice_CreateVertexShader(decl, nullptr, &c->immediateShader, kPersistent);
    c->currentShader = 0;
    for (int u = 0; u < kMaxUnits; u++) {
        c->unit[u].current[0] = 0.0f;
        c->unit[u].current[1] = 0.0f;
        c->unit[u].current[2] = 0.0f;
        c->unit[u].current[3] = 1.0f;
    }
}

void vertex_shutdown()
{
    Context *c = g_ctx;
    if (c->immediateShader) {
        D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        D3DDevice_DeleteVertexShader(c->immediateShader);
        c->immediateShader = 0;
    }
}

void send_current_attributes()
{
    Context *c = g_ctx;
    vertex_data4f(D3DVSDE_DIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);
    vertex_data4f(D3DVSDE_BACKDIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);
    vertex_data4f(D3DVSDE_SPECULAR, c->secondaryColor[0], c->secondaryColor[1],
                              c->secondaryColor[2], 0.0f);
    vertex_data4f(D3DVSDE_FOG, c->fogCoord, 0.0f, 0.0f, 0.0f);
    vertex_data4f(D3DVSDE_NORMAL, c->normal[0], c->normal[1], c->normal[2], 0.0f);
    for (int u = 0; u < kMaxUnits; u++) {
        const GLfloat *t = c->unit[u].current;
        set_texcoord(u, t[0], t[1], t[2], t[3]);
    }
    push_edge_flag(c->edgeFlag);
}

// The same after a draw whose hardware streams wrote only `regs` (bits by
// D3DVSDE_* register): the other attributes still hold the current values.
void send_overwritten_attributes(uint32_t regs)
{
    Context *c = g_ctx;
    if (regs & (1u << D3DVSDE_DIFFUSE))
        vertex_data4f(D3DVSDE_DIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);
    if (regs & (1u << D3DVSDE_BACKDIFFUSE))
        vertex_data4f(D3DVSDE_BACKDIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);
    if (regs & (1u << D3DVSDE_SPECULAR))
        vertex_data4f(D3DVSDE_SPECULAR, c->secondaryColor[0], c->secondaryColor[1], c->secondaryColor[2], 0.0f);
    if (regs & (1u << D3DVSDE_FOG))
        vertex_data4f(D3DVSDE_FOG, c->fogCoord, 0.0f, 0.0f, 0.0f);
    if (regs & (1u << D3DVSDE_NORMAL))
        vertex_data4f(D3DVSDE_NORMAL, c->normal[0], c->normal[1], c->normal[2], 0.0f);
    if (regs & (0xFu << D3DVSDE_TEXCOORD0))
        for (int u = 0; u < kMaxUnits; u++) {
            const GLfloat *t = c->unit[u].current;
            set_texcoord(u, t[0], t[1], t[2], t[3]);
        }
}

// GL's edge flag: the NV2A's own per-vertex edge flag (NV097_SET_EDGE_FLAG),
// which hides the edges that start at a vertex flagged FALSE in the line
// and point polygon modes. D3D only ever sets it to TRUE.
void push_edge_flag(bool on)
{
    DWORD *p = D3DDevice_BeginState(2);     // as the attributes: D3D's lazy state is left for the next draw
    p[0] = (1u << 18) | 0x000016bc;
    p[1] = on ? 1u : 0u;
    D3DDevice_EndState(p + 2);
}

// ---------------------------------------------------------------------------
// Attribute setters
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Long primitives
//
// libd3d8 suppresses GPU fences inside a Begin/End bracket, so one bracket
// must stay well under half the push buffer: past that the CPU overwrites
// commands the GPU has not read yet and the NV2A fails with a parse error
// (found on hardware with piglit's longprim). GL puts no limit on how long a
// glBegin/glEnd primitive is, so libgl closes the hardware bracket at a
// primitive boundary every kBracketDwords and reopens it, re-sending the
// vertices a connected primitive continues from. 24 KB is under half of the
// smallest push buffer D3D allows (64 KB).
// ---------------------------------------------------------------------------

static const unsigned kBracketDwords = 24 * 1024 / 4;

static struct {
    unsigned dwords;          // push-buffer dwords since the hardware Begin
    unsigned count;           // vertices of the current GL primitive
    // The last three vertices, ring[(count - 1) % 3] the last: kept for a
    // connected primitive (re-sent when a long one is split) and with
    // lighting on (re-sent lit on the CPU after a glMaterial between
    // glBegin and glEnd). Written in place: a VertexSnap is 420 bytes.
    VertexSnap ring[3];
    VertexSnap first;         // fans, polygons and line loops
    bool track;               // keep ring
    bool keepFirst;           // keep first
    bool vp;                  // a vertex program is active (fixed inside glBegin/glEnd)
    // glVertex sends the position and keeps ring, nothing more: decided
    // once at glBegin (no capture, CPU blending, point fade or CPU lighting).
    bool fast;
    bool capture;             // glVertex only captures (cpuPrim without CPU blending)
    bool cpuLit;              // the rest of this primitive is lit on the CPU
} s_imm;

static inline VertexSnap &imm_last() { return s_imm.ring[(s_imm.count + 2) % 3]; }   // count >= 1
static inline VertexSnap &imm_prev() { return s_imm.ring[(s_imm.count + 1) % 3]; }   // count >= 2

static inline void bracket_dwords(unsigned n)
{
    s_imm.dwords += n;
}

static void snapshot(VertexSnap &v, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    XGL_PROF(PROF_SNAPSHOT);
    Context *c = g_ctx;
    v.pos[0] = x; v.pos[1] = y; v.pos[2] = z; v.pos[3] = w;
    // (__builtin_memcpy: inline moves; memcpy is a call under -fno-builtin)
    __builtin_memcpy(v.color, c->color, sizeof(v.color));
    __builtin_memcpy(v.normal, c->normal, sizeof(v.normal));
    for (int u = 0; u < kMaxUnits; u++)
        __builtin_memcpy(v.tex[u], c->unit[u].current, sizeof(v.tex[u]));
    __builtin_memcpy(v.secondary, c->secondaryColor, sizeof(v.secondary));
    v.fog = c->fogCoord;
    if (c->fogAbsCpu) {
        const float *m = eye_modelview().m;
        float ez = m[2] * x + m[6] * y + m[10] * z + m[14] * w;
        v.fog = ez < 0.0f ? -ez : ez;          // GL's |z_eye| (fog_abs_on_cpu)
    }
    v.edge = c->edgeFlag ? 1.0f : 0.0f;
    // Generic attributes are read only by a vertex program run on the CPU
    // (vp_cpu_vertex): 256 bytes a vertex not copied without one.
    if (!s_imm.vp)
        return;
    memcpy(v.vattrib, c->vattrib, sizeof(v.vattrib));
    int mi = vp_matrix_index_attr();      // vertex.matrixindex rides in an unread generic attribute
    if (mi >= 0)
        for (int k = 0; k < 4; k++)
            v.vattrib[mi][k] = (GLfloat)c->matrixIndex[k];
}

bool g_snapExtras;

// Within one draw_snaps_once (s_sent.on) a vertex sends only the attributes
// that differ from what the vertex before it sent, then its position: the
// NV2A keeps each attribute until it is sent again (GL's current values),
// as the direct immediate path relies on too. Elsewhere (the lit direct
// path, where the application's own attribute calls go to the hardware in
// between) everything is sent.
static struct {
    bool on, valid;
    GLfloat color[4], normal[3], tex[kMaxUnits][4], secondary[3], fog;
    bool edge;
} s_sent;

// Bitwise, as memcmp would, but inline: libgl builds with -fno-builtin, so
// memcmp/memcpy here were library calls, several a vertex.
static inline bool changed(GLfloat *sent, const GLfloat *v, size_t n)
{
    bool diff = !s_sent.valid;
    for (size_t i = 0; i < n; i++) {
        uint32_t a, b;
        __builtin_memcpy(&a, &sent[i], 4);
        __builtin_memcpy(&b, &v[i], 4);
        diff |= a != b;
    }
    if (!diff)
        return false;
    for (size_t i = 0; i < n; i++)
        sent[i] = v[i];
    return true;
}

static void emit_snapshot(const VertexSnap &v)
{
    if (!s_sent.on)
        s_sent.valid = false;
    bool all = !s_sent.valid;
    if (changed(s_sent.color, v.color, 4)) {
        vertex_data4f(D3DVSDE_DIFFUSE, v.color[0], v.color[1], v.color[2], v.color[3]);
        if (!g_snapExtras && g_ctx->backColorNeeded)
            vertex_data4f(D3DVSDE_BACKDIFFUSE, v.color[0], v.color[1], v.color[2], v.color[3]);
        s_imm.dwords += 10;
    }
    if (g_snapExtras) {
        vertex_data4f(7, v.backColor[0], v.backColor[1], v.backColor[2], v.backColor[3]);
        vertex_data4f(8, v.backSecondary[0], v.backSecondary[1], v.backSecondary[2],
                                  v.backSecondary[3]);
        vertex_data4f(6, v.vattrib[6][0], v.vattrib[6][1], v.vattrib[6][2], v.vattrib[6][3]);
        s_imm.dwords += 15;
    }
    if (changed(s_sent.normal, v.normal, 3)) {
        vertex_data4f(D3DVSDE_NORMAL, v.normal[0], v.normal[1], v.normal[2], 0.0f);
        s_imm.dwords += 5;
    }
    bool vp = vp_active();               // (set_texcoord: units without a register send nothing)
    for (int u = 0; u < kMaxUnits; u++)
        if ((vp || g_ctx->texReg[u] >= 0) && changed(s_sent.tex[u], v.tex[u], 4)) {
            set_texcoord(u, v.tex[u][0], v.tex[u][1], v.tex[u][2], v.tex[u][3]);
            s_imm.dwords += 5;
        }
    if (changed(s_sent.secondary, v.secondary, 3)) {
        vertex_data4f(D3DVSDE_SPECULAR, v.secondary[0], v.secondary[1], v.secondary[2], 0.0f);
        s_imm.dwords += 5;
    }
    if (changed(&s_sent.fog, &v.fog, 1)) {
        vertex_data4f(D3DVSDE_FOG, v.fog, 0.0f, 0.0f, 0.0f);
        s_imm.dwords += 5;
    }
    bool edge = v.edge >= 0.5f;
    if (all || edge != s_sent.edge) {
        push_edge_flag(edge);
        s_sent.edge = edge;
        s_imm.dwords += 2;
    }
    s_sent.valid = s_sent.on;
    vertex_data4f(D3DVSDE_VERTEX, v.pos[0], v.pos[1], v.pos[2], v.pos[3]);
    s_imm.dwords += 5;
}

// The hardware primitive used for a GL mode. Line loops are drawn as a strip
// closed by hand in glEnd, so that splitting one never closes a piece early.
static inline D3DPRIMITIVETYPE hw_prim(GLenum mode)
{
    return mode == GL_LINE_LOOP ? D3DPT_LINESTRIP : (D3DPRIMITIVETYPE)(mode + 1);
}

// Whether the primitive may be cut after `n` vertices without changing what
// is drawn (strips restart on an even vertex to keep their winding).
static bool can_split(GLenum mode, unsigned n)
{
    switch (mode) {
    case GL_POINTS:         return true;
    case GL_LINES:          return (n & 1) == 0;
    case GL_TRIANGLES:      return n % 3 == 0;
    case GL_QUADS:          return (n & 3) == 0;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:        return n >= 2;
    case GL_TRIANGLE_STRIP:
    case GL_QUAD_STRIP:     return n >= 2 && (n & 1) == 0;
    }
    return false;
}

static void split_bracket()
{
    Context *c = g_ctx;
    GLenum mode = c->beginMode;
    D3DDevice_End();
    D3DDevice_Begin(hw_prim(mode));
    s_imm.dwords = 0;
    switch (mode) {
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        emit_snapshot(imm_last());
        break;
    case GL_TRIANGLE_STRIP:
    case GL_QUAD_STRIP:
        emit_snapshot(imm_prev());
        emit_snapshot(imm_last());
        break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        emit_snapshot(s_imm.first);
        emit_snapshot(imm_last());
        break;
    default:
        return;
    }
    // Re-sending old vertices changed the hardware's current attributes.
    send_current_attributes();
    s_imm.dwords += 5 * (5 + kMaxUnits);
}

static void light_snapshot(VertexSnap &v);

// glMaterial between glBegin and glEnd: the NV2A lights each vertex as it
// arrives from material registers that cannot change inside a Begin/End
// bracket. So the primitive is continued with CPU lighting (gl_cputnl.cpp):
// the bracket is closed, the vertices the unfinished primitive still needs
// are lit with the material they were given with and sent again, and every
// later vertex is lit with the material current at that vertex. Called
// before the new material is stored.
void immediate_material_change()
{
    Context *c = g_ctx;
    if (!c->inBegin || c->cpuPrim || c->beginSkip || !c->lighting || s_imm.cpuLit)
        return;
    GLenum mode = c->beginMode;
    unsigned n = s_imm.count;
    // Vertices (oldest first) the rest of the primitive builds on.
    VertexSnap pend[4];
    int np = 0;
    auto back = [&](unsigned k) { return s_imm.ring[(n - k) % 3]; };   // k-th last
    switch (mode) {
    case GL_LINES:     if (n & 1) pend[np++] = back(1); break;
    case GL_TRIANGLES: for (unsigned k = n % 3; k > 0; k--) pend[np++] = back(k); break;
    case GL_QUADS:     for (unsigned k = n % 4; k > 0 && k <= 3; k--) pend[np++] = back(k); break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP: if (n >= 1) pend[np++] = imm_last(); break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        if (n >= 1) pend[np++] = s_imm.first;
        if (n >= 2) pend[np++] = imm_last();
        break;
    case GL_TRIANGLE_STRIP:
        if (n == 1) {
            pend[np++] = imm_last();
        } else if (n >= 2) {
            // Keep the winding: an odd next triangle starts with a
            // degenerate one.
            if ((n - 2) & 1)
                pend[np++] = imm_prev();
            pend[np++] = imm_prev();
            pend[np++] = imm_last();
        }
        break;
    case GL_QUAD_STRIP:
        if (n >= 2) {
            unsigned k0 = (n & 1) ? 3 : 2;
            for (unsigned k = k0; k > 0; k--)
                pend[np++] = back(k);
        } else if (n == 1) {
            pend[np++] = back(1);
        }
        break;
    default: break;   // points: nothing pending
    }
    for (int i = 0; i < np; i++)
        light_snapshot(pend[i]);
    if (mode == GL_LINE_LOOP && n >= 1)
        light_snapshot(s_imm.first);          // closes the loop at glEnd

    D3DDevice_End();
    // Unlit from here on: D3D's lazy update applies it, then libgl's own
    // registers that update rewrites go back on.
    D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
    D3DDevice_SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    D3DDevice_Begin(D3DPT_POINTLIST);
    D3DDevice_End();
    push_fog_gen_mode();
    D3DDevice_Begin(hw_prim(mode));
    s_imm.dwords = 0;
    s_imm.cpuLit = true;
    s_imm.fast = false;
    for (int i = 0; i < np; i++)
        emit_snapshot(pend[i]);
    if ((mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) && np >= 1)
        s_imm.first = pend[0];
    // Count as a fresh primitive of the re-sent vertices (ring then holds
    // them: the last, and the one before, are what follows builds on).
    s_imm.count = (unsigned)np;
    for (int i = 0; i < np; i++)
        s_imm.ring[i % 3] = pend[i];
}

// Captured vertices drawn in their GL primitive mode, in brackets well
// under the push-buffer limit. Strips restart on an even vertex (winding),
// fans and polygons repeat their first vertex.
static void draw_snaps_body(GLenum mode, const VertexSnap *v, int n)
{
    const int kChunk = 240;               // a multiple of 1, 2, 3 and 4
    switch (mode) {
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (int s = 0; s < n - 1;) {
            int m = n - s < kChunk ? n - s : kChunk;
            D3DDevice_Begin(D3DPT_LINESTRIP);
            for (int k = 0; k < m; k++)
                emit_snapshot(v[s + k]);
            D3DDevice_End();
            s += m - 1;
        }
        if (mode == GL_LINE_LOOP && n >= 2) {
            D3DDevice_Begin(D3DPT_LINESTRIP);
            emit_snapshot(v[n - 1]);
            emit_snapshot(v[0]);
            D3DDevice_End();
        }
        return;
    case GL_TRIANGLE_STRIP:
    case GL_QUAD_STRIP:
        for (int s = 0; s < n - 2;) {
            int m = n - s < kChunk ? n - s : kChunk;
            if (mode == GL_QUAD_STRIP)
                m &= ~1;
            D3DDevice_Begin(hw_prim(mode));
            for (int k = 0; k < m; k++)
                emit_snapshot(v[s + k]);
            D3DDevice_End();
            s += m - 2;
        }
        return;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:
        for (int s = 1; s < n - 1;) {
            int m = n - s < kChunk - 1 ? n - s : kChunk - 1;
            D3DDevice_Begin(hw_prim(mode));
            emit_snapshot(v[0]);
            for (int k = 0; k < m; k++)
                emit_snapshot(v[s + k]);
            D3DDevice_End();
            s += m - 1;
        }
        return;
    default: {
        int per = mode == GL_POINTS ? 1 : mode == GL_LINES ? 2 : mode == GL_TRIANGLES ? 3 : 4;
        n -= n % per;                     // an unfinished primitive is not drawn
        for (int i = 0; i < n; i += kChunk) {
            int m = n - i < kChunk ? n - i : kChunk;
            D3DDevice_Begin(hw_prim(mode));
            for (int k = 0; k < m; k++)
                emit_snapshot(v[i + k]);
            D3DDevice_End();
        }
        return;
    }
    }
}

static void draw_snaps_once(GLenum mode, const VertexSnap *v, int n)
{
    s_sent.on = true;
    s_sent.valid = false;
    draw_snaps_body(mode, v, n);
    s_sent.on = false;
    s_sent.valid = false;
}

// One primitive at a time through every pass (draw_passes_ordered): each
// polygon in its GL mode (strips and fans as their triangles, quad strips
// as their quads, keeping winding and the flat-shading vertex).
static void draw_snaps_ordered(GLenum mode, const VertexSnap *v, int n, int passes)
{
    auto prim = [&](GLenum m, const VertexSnap *pv, int k) {
        for (int p = 0; p < passes; p++) {
            draw_pass(p);
            draw_snaps_once(m, pv, k);
        }
    };
    switch (mode) {
    case GL_TRIANGLES:
        for (int i = 0; i + 2 < n; i += 3)
            prim(GL_TRIANGLES, v + i, 3);
        break;
    case GL_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < n; i++) {
            VertexSnap t[3] = { (i & 1) ? v[i + 1] : v[i], (i & 1) ? v[i] : v[i + 1], v[i + 2] };
            prim(GL_TRIANGLES, t, 3);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (int i = 1; i + 1 < n; i++) {
            VertexSnap t[3] = { v[0], v[i], v[i + 1] };
            prim(GL_TRIANGLES, t, 3);
        }
        break;
    case GL_QUADS:
        for (int i = 0; i + 3 < n; i += 4)
            prim(GL_QUADS, v + i, 4);
        break;
    case GL_QUAD_STRIP:
        for (int i = 0; i + 3 < n; i += 2)
            prim(GL_QUAD_STRIP, v + i, 4);
        break;
    default:
        prim(mode, v, n);
        break;
    }
}

void hw_draw_snaps(GLenum mode, const VertexSnap *v, int n)
{
    XGL_PROF(PROF_SNAPDRAW);
    Context *c = g_ctx;
    if (n <= 0 || c->scissorEmpty || (c->discardPrims && mode >= GL_TRIANGLES))
        return;
    set_vertex_shader(vp_shader(c->immediateShader));
    if (mode == GL_POINTS && !g_snapExtras && attenuated_points_cpu()) {
        draw_points_sized(v, n);
        send_current_attributes();
        return;
    }
    int passes = draw_passes(mode);
    if (passes > 1 && mode >= GL_TRIANGLES && draw_passes_ordered(mode)) {
        draw_passes(mode);                // draw_passes_ordered left the counts as they are
        draw_snaps_ordered(mode, v, n, passes);
    } else {
        for (int p = 0; p < passes; p++) {
            draw_pass(p);
            draw_snaps_once(mode, v, n);
        }
    }
    draw_pass(-1);
    send_current_attributes();
}

static inline void color4(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    Context *c = g_ctx;
    c->color[0] = r; c->color[1] = g; c->color[2] = b; c->color[3] = a;
    vertex_data4f(D3DVSDE_DIFFUSE, r, g, b, a);
    bracket_dwords(5);
    if (c->colorMaterial)
        track_color_material(c->color);
    // Two-sided colour material lights back faces from the back colour
    // register; GL has one current colour for both.
    if (c->backColorNeeded) {
        vertex_data4f(D3DVSDE_BACKDIFFUSE, r, g, b, a);
        bracket_dwords(5);
    }
}

static inline void normal3(GLfloat x, GLfloat y, GLfloat z)
{
    Context *c = g_ctx;
    c->normal[0] = x; c->normal[1] = y; c->normal[2] = z;
    vertex_data4f(D3DVSDE_NORMAL, x, y, z, 0.0f);
    bracket_dwords(5);
}

static inline void secondary3(GLfloat r, GLfloat g, GLfloat b)
{
    Context *c = g_ctx;
    c->secondaryColor[0] = r; c->secondaryColor[1] = g; c->secondaryColor[2] = b;
    c->secondaryColor[3] = 0.0f;
    vertex_data4f(D3DVSDE_SPECULAR, r, g, b, 0.0f);
    bracket_dwords(5);
}

static inline void fogcoord(GLfloat f)
{
    g_ctx->fogCoord = f;
    vertex_data4f(D3DVSDE_FOG, f, 0.0f, 0.0f, 0.0f);
    bracket_dwords(5);
}

static inline void texcoord4(int unit, GLfloat s, GLfloat t, GLfloat r, GLfloat q)
{
    GLfloat *cur = g_ctx->unit[unit].current;
    cur[0] = s; cur[1] = t; cur[2] = r; cur[3] = q;
    set_texcoord(unit, s, t, r, q);
    bracket_dwords(5);
}

// The colour GL lighting gives a vertex with the current material.
static void light_snapshot(VertexSnap &v)
{
    CpuVertex cv;
    cpu_transform(v, cv, true);
    memcpy(v.color, cv.color, sizeof(v.color));
    v.secondary[0] = v.secondary[1] = v.secondary[2] = 0.0f;
}

static void vertex4_body(GLfloat x, GLfloat y, GLfloat z, GLfloat w);

// Keeps a vertex in ring (and first): the attributes it was given with.
static void imm_track(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    snapshot(s_imm.ring[s_imm.count % 3], x, y, z, w);
    if (s_imm.count == 0 && s_imm.keepFirst)
        snapshot(s_imm.first, x, y, z, w);
}

static void imm_split_check()
{
    if (can_split(g_ctx->beginMode, s_imm.count))
        split_bracket();
}

static void vertex4_slow(GLfloat x, GLfloat y, GLfloat z, GLfloat w);

// glVertex. The common case (s_imm.fast) is the position to the hardware and
// the bookkeeping, inline in each entry point; the rest is vertex4_slow.
static inline void vertex4(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    if (s_imm.fast) {
        vertex_data4f(D3DVSDE_VERTEX, x, y, z, w);
        if (s_imm.track)
            imm_track(x, y, z, w);
        s_imm.count++;
        if ((s_imm.dwords += 5) >= kBracketDwords)
            imm_split_check();
        return;
    }
    if (s_imm.capture) {
        if (VertexSnap *v = cpu_prim_slot())
            snapshot(*v, x, y, z, w);
        return;
    }
    vertex4_slow(x, y, z, w);
}

static void vertex4_slow(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    Context *c = g_ctx;
    if (!c->inBegin || c->beginSkip)
        return;
    if (cpu_blend_active()) {
        // ARB_matrix_palette: blend on the CPU, then draw the eye-space
        // vertex and normal through an identity modelview.
        GLfloat eye[4], en[3], saved[3];
        cpu_blend(x, y, z, w, c->normal, eye, en);
        memcpy(saved, c->normal, sizeof(saved));
        memcpy(c->normal, en, sizeof(en));
        if (!c->cpuPrim)
            vertex_data4f(D3DVSDE_NORMAL, en[0], en[1], en[2], 0.0f);
        // OBJECT_LINEAR texgen from the object position (the GPU's would
        // see the eye-space vertex): the coordinates go in as the vertex's.
        GLfloat savedTex[kMaxUnits][4];
        unsigned objUnits = 0;
        for (int u = 0; u < kMaxUnits; u++) {
            TexUnit &tu = c->unit[u];
            bool any = false;
            for (int k = 0; k < 4; k++)
                any = any || (tu.genEnabled[k] && tu.genMode[k] == GL_OBJECT_LINEAR);
            if (!any)
                continue;
            objUnits |= 1u << u;
            memcpy(savedTex[u], tu.current, sizeof(savedTex[u]));
            for (int k = 0; k < 4; k++)
                if (tu.genEnabled[k] && tu.genMode[k] == GL_OBJECT_LINEAR) {
                    const GLfloat *p = tu.objectPlane[k];
                    tu.current[k] = p[0] * x + p[1] * y + p[2] * z + p[3] * w;
                }
            if (!c->cpuPrim)
                set_texcoord(u, tu.current[0], tu.current[1], tu.current[2], tu.current[3]);
        }
        vertex4_body(eye[0], eye[1], eye[2], eye[3]);
        memcpy(c->normal, saved, sizeof(saved));
        for (int u = 0; u < kMaxUnits; u++) {
            if (!(objUnits & (1u << u)))
                continue;
            memcpy(c->unit[u].current, savedTex[u], sizeof(savedTex[u]));
            if (!c->cpuPrim)
                set_texcoord(u, savedTex[u][0], savedTex[u][1], savedTex[u][2], savedTex[u][3]);
        }
        return;
    }
    vertex4_body(x, y, z, w);
}

static void vertex4_body(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    Context *c = g_ctx;
    if (c->cpuPrim) {
        if (VertexSnap *v = cpu_prim_slot())
            snapshot(*v, x, y, z, w);
        return;
    }
    if (s_imm.cpuLit) {
        VertexSnap &v = s_imm.ring[s_imm.count % 3];
        snapshot(v, x, y, z, w);
        light_snapshot(v);
        emit_snapshot(v);
        if (s_imm.count == 0 && s_imm.keepFirst)
            s_imm.first = v;
        s_imm.count++;
        if (s_imm.dwords >= kBracketDwords)
            imm_split_check();
        return;
    }
    {
        // GL point fade (multisampled points below the fade threshold):
        // alpha scaled per vertex.
        float fade = point_fade(x, y, z, w);
        if (fade < 1.0f) {
            Context *c = g_ctx;
            vertex_data4f(D3DVSDE_DIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3] * fade);
            vertex_data4f(D3DVSDE_VERTEX, x, y, z, w);
            vertex_data4f(D3DVSDE_DIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);
        } else {
            vertex_data4f(D3DVSDE_VERTEX, x, y, z, w);
        }
    }
    if (s_imm.track)
        imm_track(x, y, z, w);
    s_imm.count++;
    if ((s_imm.dwords += 5) >= kBracketDwords)
        imm_split_check();
}

// GL's integer colour conversions (spec table 2.9).
static inline GLfloat ub2f(GLubyte v)  { return v * (1.0f / 255.0f); }
static inline GLfloat b2f(GLbyte v)    { return (2.0f * v + 1.0f) * (1.0f / 255.0f); }
static inline GLfloat us2f(GLushort v) { return v * (1.0f / 65535.0f); }
static inline GLfloat s2f(GLshort v)   { return (2.0f * v + 1.0f) * (1.0f / 65535.0f); }
static inline GLfloat ui2f(GLuint v)   { return (GLfloat)(v * (1.0 / 4294967295.0)); }
static inline GLfloat i2f(GLint v)     { return (GLfloat)((2.0 * v + 1.0) * (1.0 / 4294967295.0)); }

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glBegin(GLenum mode)
{
    XGL_PROF(PROF_BEGIN);
    Context *c = g_ctx;
    GLenum err = primitive_draw_check(mode);
    if (err)
        GL_ERROR_RETURN(err);

    set_vertex_shader(vp_shader(c->immediateShader));
    for (int u = 0; u < kMaxUnits; u++) {
        if (c->texInCount[u] != 3) {
            c->texInCount[u] = 3;
            c->dirty |= DIRTY_TEXTURES;
        }
    }
    set_drawing_mode(mode);
    validate_state();

    c->inBegin = true;
    c->beginMode = mode;
    // Two-pass blending replays the primitive, so it is captured first.
    c->cpuPrim = cpu_prim_needed(mode) || draw_passes(mode) > 1 || npot_cpu_possible();
    c->fogAbsCpu = c->cpuPrim && fog_abs_on_cpu();
    // Blending with a primitive assembled on the CPU: blended there too
    // (cpu_blend_active), so the CPU paths get eye positions.
    bool cpuBlend = c->cpuPrim && blend_on();
    if (cpuBlend != c->cpuBlendPrim) {
        c->cpuBlendPrim = cpuBlend;
        c->dirty |= DIRTY_MODELVIEW | DIRTY_TEXTURES;   // identity modelview; OBJECT_LINEAR texgen
        validate_state();
    }
    c->cpuCount = 0;
    if (c->cpuPrim)
        cpu_prim_begin(mode);
    // Culling FRONT_AND_BACK removes every polygon but keeps points/lines.
    // (Feedback and selection apply culling themselves.)
    c->beginSkip = !c->cpuPrim && ((c->discardPrims && mode >= GL_TRIANGLES) || c->scissorEmpty);
    s_imm.count = 0;
    s_imm.dwords = 0;
    s_imm.vp = vp_active();
    s_imm.keepFirst = mode == GL_LINE_LOOP || mode == GL_TRIANGLE_FAN || mode == GL_POLYGON;
    s_imm.track = s_imm.keepFirst || mode == GL_LINE_STRIP || mode == GL_TRIANGLE_STRIP ||
                  mode == GL_QUAD_STRIP || c->lighting;
    s_imm.capture = c->cpuPrim && !cpu_blend_active();
    if (!c->beginSkip && !c->cpuPrim) {
        draw_pass(0);                     // one pass; it may be the back faces' stencil state
        D3DDevice_Begin(hw_prim(mode));   // D3DPT_* == GL mode + 1
        s_imm.fast = !cpu_blend_active() && !point_fade_possible();
    }
}

void APIENTRY glEnd(void)
{
    XGL_PROF(PROF_END);
    Context *c = g_ctx;
    if (!c->inBegin)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    s_imm.fast = false;
    s_imm.capture = false;
    if (c->cpuPrim) {
        c->inBegin = false;
        c->cpuPrim = false;
        cpu_prim_end(c->beginMode);
        c->fogAbsCpu = false;
        if (c->cpuBlendPrim) {
            c->cpuBlendPrim = false;
            c->dirty |= DIRTY_MODELVIEW | DIRTY_TEXTURES;
        }
        return;
    }
    if (!c->beginSkip) {
        // A loop is drawn as a strip; close it back to its first vertex.
        if (c->beginMode == GL_LINE_LOOP && s_imm.count >= 2) {
            emit_snapshot(s_imm.first);
            send_current_attributes();
        }
        D3DDevice_End();
        draw_pass(-1);
    }
    c->inBegin = false;
    c->beginSkip = false;
    if (s_imm.cpuLit) {
        // Back to hardware lighting with the materials as they now are.
        s_imm.cpuLit = false;
        c->dirty |= DIRTY_LIGHTING;
        send_current_attributes();
    }
}

// glVertex -------------------------------------------------------------------

void APIENTRY glVertex2f(GLfloat x, GLfloat y) { vertex4(x, y, 0.0f, 1.0f); }
void APIENTRY glVertex2fv(const GLfloat *v) { vertex4(v[0], v[1], 0.0f, 1.0f); }
void APIENTRY glVertex2d(GLdouble x, GLdouble y) { vertex4((GLfloat)x, (GLfloat)y, 0.0f, 1.0f); }
void APIENTRY glVertex2dv(const GLdouble *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], 0.0f, 1.0f); }
void APIENTRY glVertex2i(GLint x, GLint y) { vertex4((GLfloat)x, (GLfloat)y, 0.0f, 1.0f); }
void APIENTRY glVertex2iv(const GLint *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], 0.0f, 1.0f); }
void APIENTRY glVertex2s(GLshort x, GLshort y) { vertex4(x, y, 0.0f, 1.0f); }
void APIENTRY glVertex2sv(const GLshort *v) { vertex4(v[0], v[1], 0.0f, 1.0f); }
void APIENTRY glVertex3f(GLfloat x, GLfloat y, GLfloat z) { vertex4(x, y, z, 1.0f); }
void APIENTRY glVertex3fv(const GLfloat *v) { vertex4(v[0], v[1], v[2], 1.0f); }
void APIENTRY glVertex3d(GLdouble x, GLdouble y, GLdouble z) { vertex4((GLfloat)x, (GLfloat)y, (GLfloat)z, 1.0f); }
void APIENTRY glVertex3dv(const GLdouble *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1.0f); }
void APIENTRY glVertex3i(GLint x, GLint y, GLint z) { vertex4((GLfloat)x, (GLfloat)y, (GLfloat)z, 1.0f); }
void APIENTRY glVertex3iv(const GLint *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1.0f); }
void APIENTRY glVertex3s(GLshort x, GLshort y, GLshort z) { vertex4(x, y, z, 1.0f); }
void APIENTRY glVertex3sv(const GLshort *v) { vertex4(v[0], v[1], v[2], 1.0f); }
void APIENTRY glVertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { vertex4(x, y, z, w); }
void APIENTRY glVertex4fv(const GLfloat *v) { vertex4(v[0], v[1], v[2], v[3]); }
void APIENTRY glVertex4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { vertex4((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w); }
void APIENTRY glVertex4dv(const GLdouble *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glVertex4i(GLint x, GLint y, GLint z, GLint w) { vertex4((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w); }
void APIENTRY glVertex4iv(const GLint *v) { vertex4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glVertex4s(GLshort x, GLshort y, GLshort z, GLshort w) { vertex4(x, y, z, w); }
void APIENTRY glVertex4sv(const GLshort *v) { vertex4(v[0], v[1], v[2], v[3]); }

// glColor --------------------------------------------------------------------

void APIENTRY glColor3f(GLfloat r, GLfloat g, GLfloat b) { color4(r, g, b, 1.0f); }
void APIENTRY glColor3fv(const GLfloat *v) { color4(v[0], v[1], v[2], 1.0f); }
void APIENTRY glColor3d(GLdouble r, GLdouble g, GLdouble b) { color4((GLfloat)r, (GLfloat)g, (GLfloat)b, 1.0f); }
void APIENTRY glColor3dv(const GLdouble *v) { color4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1.0f); }
void APIENTRY glColor3ub(GLubyte r, GLubyte g, GLubyte b) { color4(ub2f(r), ub2f(g), ub2f(b), 1.0f); }
void APIENTRY glColor3ubv(const GLubyte *v) { color4(ub2f(v[0]), ub2f(v[1]), ub2f(v[2]), 1.0f); }
void APIENTRY glColor3b(GLbyte r, GLbyte g, GLbyte b) { color4(b2f(r), b2f(g), b2f(b), 1.0f); }
void APIENTRY glColor3bv(const GLbyte *v) { color4(b2f(v[0]), b2f(v[1]), b2f(v[2]), 1.0f); }
void APIENTRY glColor3us(GLushort r, GLushort g, GLushort b) { color4(us2f(r), us2f(g), us2f(b), 1.0f); }
void APIENTRY glColor3usv(const GLushort *v) { color4(us2f(v[0]), us2f(v[1]), us2f(v[2]), 1.0f); }
void APIENTRY glColor3s(GLshort r, GLshort g, GLshort b) { color4(s2f(r), s2f(g), s2f(b), 1.0f); }
void APIENTRY glColor3sv(const GLshort *v) { color4(s2f(v[0]), s2f(v[1]), s2f(v[2]), 1.0f); }
void APIENTRY glColor3ui(GLuint r, GLuint g, GLuint b) { color4(ui2f(r), ui2f(g), ui2f(b), 1.0f); }
void APIENTRY glColor3uiv(const GLuint *v) { color4(ui2f(v[0]), ui2f(v[1]), ui2f(v[2]), 1.0f); }
void APIENTRY glColor3i(GLint r, GLint g, GLint b) { color4(i2f(r), i2f(g), i2f(b), 1.0f); }
void APIENTRY glColor3iv(const GLint *v) { color4(i2f(v[0]), i2f(v[1]), i2f(v[2]), 1.0f); }
void APIENTRY glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { color4(r, g, b, a); }
void APIENTRY glColor4fv(const GLfloat *v) { color4(v[0], v[1], v[2], v[3]); }
void APIENTRY glColor4d(GLdouble r, GLdouble g, GLdouble b, GLdouble a) { color4((GLfloat)r, (GLfloat)g, (GLfloat)b, (GLfloat)a); }
void APIENTRY glColor4dv(const GLdouble *v) { color4((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) { color4(ub2f(r), ub2f(g), ub2f(b), ub2f(a)); }
void APIENTRY glColor4ubv(const GLubyte *v) { color4(ub2f(v[0]), ub2f(v[1]), ub2f(v[2]), ub2f(v[3])); }
void APIENTRY glColor4b(GLbyte r, GLbyte g, GLbyte b, GLbyte a) { color4(b2f(r), b2f(g), b2f(b), b2f(a)); }
void APIENTRY glColor4bv(const GLbyte *v) { color4(b2f(v[0]), b2f(v[1]), b2f(v[2]), b2f(v[3])); }
void APIENTRY glColor4us(GLushort r, GLushort g, GLushort b, GLushort a) { color4(us2f(r), us2f(g), us2f(b), us2f(a)); }
void APIENTRY glColor4usv(const GLushort *v) { color4(us2f(v[0]), us2f(v[1]), us2f(v[2]), us2f(v[3])); }
void APIENTRY glColor4s(GLshort r, GLshort g, GLshort b, GLshort a) { color4(s2f(r), s2f(g), s2f(b), s2f(a)); }
void APIENTRY glColor4sv(const GLshort *v) { color4(s2f(v[0]), s2f(v[1]), s2f(v[2]), s2f(v[3])); }
void APIENTRY glColor4ui(GLuint r, GLuint g, GLuint b, GLuint a) { color4(ui2f(r), ui2f(g), ui2f(b), ui2f(a)); }
void APIENTRY glColor4uiv(const GLuint *v) { color4(ui2f(v[0]), ui2f(v[1]), ui2f(v[2]), ui2f(v[3])); }
void APIENTRY glColor4i(GLint r, GLint g, GLint b, GLint a) { color4(i2f(r), i2f(g), i2f(b), i2f(a)); }
void APIENTRY glColor4iv(const GLint *v) { color4(i2f(v[0]), i2f(v[1]), i2f(v[2]), i2f(v[3])); }

// glNormal -------------------------------------------------------------------

void APIENTRY glNormal3f(GLfloat x, GLfloat y, GLfloat z) { normal3(x, y, z); }
void APIENTRY glNormal3fv(const GLfloat *v) { normal3(v[0], v[1], v[2]); }
void APIENTRY glNormal3d(GLdouble x, GLdouble y, GLdouble z) { normal3((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void APIENTRY glNormal3dv(const GLdouble *v) { normal3((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void APIENTRY glNormal3b(GLbyte x, GLbyte y, GLbyte z) { normal3(b2f(x), b2f(y), b2f(z)); }
void APIENTRY glNormal3bv(const GLbyte *v) { normal3(b2f(v[0]), b2f(v[1]), b2f(v[2])); }
void APIENTRY glNormal3s(GLshort x, GLshort y, GLshort z) { normal3(s2f(x), s2f(y), s2f(z)); }
void APIENTRY glNormal3sv(const GLshort *v) { normal3(s2f(v[0]), s2f(v[1]), s2f(v[2])); }
void APIENTRY glNormal3i(GLint x, GLint y, GLint z) { normal3(i2f(x), i2f(y), i2f(z)); }
void APIENTRY glNormal3iv(const GLint *v) { normal3(i2f(v[0]), i2f(v[1]), i2f(v[2])); }

// glTexCoord (unit 0) --------------------------------------------------------

void APIENTRY glTexCoord1f(GLfloat s) { texcoord4(0, s, 0, 0, 1); }
void APIENTRY glTexCoord1fv(const GLfloat *v) { texcoord4(0, v[0], 0, 0, 1); }
void APIENTRY glTexCoord1d(GLdouble s) { texcoord4(0, (GLfloat)s, 0, 0, 1); }
void APIENTRY glTexCoord1dv(const GLdouble *v) { texcoord4(0, (GLfloat)v[0], 0, 0, 1); }
void APIENTRY glTexCoord1i(GLint s) { texcoord4(0, (GLfloat)s, 0, 0, 1); }
void APIENTRY glTexCoord1iv(const GLint *v) { texcoord4(0, (GLfloat)v[0], 0, 0, 1); }
void APIENTRY glTexCoord1s(GLshort s) { texcoord4(0, s, 0, 0, 1); }
void APIENTRY glTexCoord1sv(const GLshort *v) { texcoord4(0, v[0], 0, 0, 1); }
void APIENTRY glTexCoord2f(GLfloat s, GLfloat t) { texcoord4(0, s, t, 0, 1); }
void APIENTRY glTexCoord2fv(const GLfloat *v) { texcoord4(0, v[0], v[1], 0, 1); }
void APIENTRY glTexCoord2d(GLdouble s, GLdouble t) { texcoord4(0, (GLfloat)s, (GLfloat)t, 0, 1); }
void APIENTRY glTexCoord2dv(const GLdouble *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], 0, 1); }
void APIENTRY glTexCoord2i(GLint s, GLint t) { texcoord4(0, (GLfloat)s, (GLfloat)t, 0, 1); }
void APIENTRY glTexCoord2iv(const GLint *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], 0, 1); }
void APIENTRY glTexCoord2s(GLshort s, GLshort t) { texcoord4(0, s, t, 0, 1); }
void APIENTRY glTexCoord2sv(const GLshort *v) { texcoord4(0, v[0], v[1], 0, 1); }
void APIENTRY glTexCoord3f(GLfloat s, GLfloat t, GLfloat r) { texcoord4(0, s, t, r, 1); }
void APIENTRY glTexCoord3fv(const GLfloat *v) { texcoord4(0, v[0], v[1], v[2], 1); }
void APIENTRY glTexCoord3d(GLdouble s, GLdouble t, GLdouble r) { texcoord4(0, (GLfloat)s, (GLfloat)t, (GLfloat)r, 1); }
void APIENTRY glTexCoord3dv(const GLdouble *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1); }
void APIENTRY glTexCoord3i(GLint s, GLint t, GLint r) { texcoord4(0, (GLfloat)s, (GLfloat)t, (GLfloat)r, 1); }
void APIENTRY glTexCoord3iv(const GLint *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1); }
void APIENTRY glTexCoord3s(GLshort s, GLshort t, GLshort r) { texcoord4(0, s, t, r, 1); }
void APIENTRY glTexCoord3sv(const GLshort *v) { texcoord4(0, v[0], v[1], v[2], 1); }
void APIENTRY glTexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) { texcoord4(0, s, t, r, q); }
void APIENTRY glTexCoord4fv(const GLfloat *v) { texcoord4(0, v[0], v[1], v[2], v[3]); }
void APIENTRY glTexCoord4d(GLdouble s, GLdouble t, GLdouble r, GLdouble q) { texcoord4(0, (GLfloat)s, (GLfloat)t, (GLfloat)r, (GLfloat)q); }
void APIENTRY glTexCoord4dv(const GLdouble *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glTexCoord4i(GLint s, GLint t, GLint r, GLint q) { texcoord4(0, (GLfloat)s, (GLfloat)t, (GLfloat)r, (GLfloat)q); }
void APIENTRY glTexCoord4iv(const GLint *v) { texcoord4(0, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glTexCoord4s(GLshort s, GLshort t, GLshort r, GLshort q) { texcoord4(0, s, t, r, q); }
void APIENTRY glTexCoord4sv(const GLshort *v) { texcoord4(0, v[0], v[1], v[2], v[3]); }

// glMultiTexCoord (GL 1.3, and the ARB names) --------------------------------

static inline int unit_of(GLenum target)
{
    int u = (int)target - (int)GL_TEXTURE0;
    if (u < 0 || u >= kMaxUnits) {
        set_error(GL_INVALID_ENUM);
        return -1;
    }
    return u;
}

#define MTC(name, T, n)                                                          \
    void APIENTRY name(GLenum target, const T *v)                                \
    {                                                                            \
        int u = unit_of(target);                                                 \
        if (u < 0) return;                                                       \
        texcoord4(u, (GLfloat)v[0], n > 1 ? (GLfloat)v[1] : 0.0f,                \
                  n > 2 ? (GLfloat)v[2] : 0.0f, n > 3 ? (GLfloat)v[3] : 1.0f);   \
    }

MTC(glMultiTexCoord1fv, GLfloat, 1)
MTC(glMultiTexCoord2fv, GLfloat, 2)
MTC(glMultiTexCoord3fv, GLfloat, 3)
MTC(glMultiTexCoord4fv, GLfloat, 4)
MTC(glMultiTexCoord1dv, GLdouble, 1)
MTC(glMultiTexCoord2dv, GLdouble, 2)
MTC(glMultiTexCoord3dv, GLdouble, 3)
MTC(glMultiTexCoord4dv, GLdouble, 4)
MTC(glMultiTexCoord1iv, GLint, 1)
MTC(glMultiTexCoord2iv, GLint, 2)
MTC(glMultiTexCoord3iv, GLint, 3)
MTC(glMultiTexCoord4iv, GLint, 4)
MTC(glMultiTexCoord1sv, GLshort, 1)
MTC(glMultiTexCoord2sv, GLshort, 2)
MTC(glMultiTexCoord3sv, GLshort, 3)
MTC(glMultiTexCoord4sv, GLshort, 4)
#undef MTC

void APIENTRY glMultiTexCoord1f(GLenum t, GLfloat s) { int u = unit_of(t); if (u >= 0) texcoord4(u, s, 0, 0, 1); }
void APIENTRY glMultiTexCoord2f(GLenum t, GLfloat s, GLfloat tt) { int u = unit_of(t); if (u >= 0) texcoord4(u, s, tt, 0, 1); }
void APIENTRY glMultiTexCoord3f(GLenum t, GLfloat s, GLfloat tt, GLfloat r) { int u = unit_of(t); if (u >= 0) texcoord4(u, s, tt, r, 1); }
void APIENTRY glMultiTexCoord4f(GLenum t, GLfloat s, GLfloat tt, GLfloat r, GLfloat q) { int u = unit_of(t); if (u >= 0) texcoord4(u, s, tt, r, q); }
void APIENTRY glMultiTexCoord1d(GLenum t, GLdouble s) { glMultiTexCoord1f(t, (GLfloat)s); }
void APIENTRY glMultiTexCoord2d(GLenum t, GLdouble s, GLdouble tt) { glMultiTexCoord2f(t, (GLfloat)s, (GLfloat)tt); }
void APIENTRY glMultiTexCoord3d(GLenum t, GLdouble s, GLdouble tt, GLdouble r) { glMultiTexCoord3f(t, (GLfloat)s, (GLfloat)tt, (GLfloat)r); }
void APIENTRY glMultiTexCoord4d(GLenum t, GLdouble s, GLdouble tt, GLdouble r, GLdouble q) { glMultiTexCoord4f(t, (GLfloat)s, (GLfloat)tt, (GLfloat)r, (GLfloat)q); }
void APIENTRY glMultiTexCoord1i(GLenum t, GLint s) { glMultiTexCoord1f(t, (GLfloat)s); }
void APIENTRY glMultiTexCoord2i(GLenum t, GLint s, GLint tt) { glMultiTexCoord2f(t, (GLfloat)s, (GLfloat)tt); }
void APIENTRY glMultiTexCoord3i(GLenum t, GLint s, GLint tt, GLint r) { glMultiTexCoord3f(t, (GLfloat)s, (GLfloat)tt, (GLfloat)r); }
void APIENTRY glMultiTexCoord4i(GLenum t, GLint s, GLint tt, GLint r, GLint q) { glMultiTexCoord4f(t, (GLfloat)s, (GLfloat)tt, (GLfloat)r, (GLfloat)q); }
void APIENTRY glMultiTexCoord1s(GLenum t, GLshort s) { glMultiTexCoord1f(t, s); }
void APIENTRY glMultiTexCoord2s(GLenum t, GLshort s, GLshort tt) { glMultiTexCoord2f(t, s, tt); }
void APIENTRY glMultiTexCoord3s(GLenum t, GLshort s, GLshort tt, GLshort r) { glMultiTexCoord3f(t, s, tt, r); }
void APIENTRY glMultiTexCoord4s(GLenum t, GLshort s, GLshort tt, GLshort r, GLshort q) { glMultiTexCoord4f(t, s, tt, r, q); }

void APIENTRY glMultiTexCoord2fARB(GLenum t, GLfloat s, GLfloat tt) { glMultiTexCoord2f(t, s, tt); }
void APIENTRY glMultiTexCoord2fvARB(GLenum t, const GLfloat *v) { glMultiTexCoord2fv(t, v); }
void APIENTRY glMultiTexCoord3fARB(GLenum t, GLfloat s, GLfloat tt, GLfloat r) { glMultiTexCoord3f(t, s, tt, r); }
void APIENTRY glMultiTexCoord4fARB(GLenum t, GLfloat s, GLfloat tt, GLfloat r, GLfloat q) { glMultiTexCoord4f(t, s, tt, r, q); }

// glRect ---------------------------------------------------------------------

void APIENTRY glRectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2)
{
    CHECK_NOT_IN_BEGIN();
    glBegin(GL_POLYGON);
    glVertex2f(x1, y1);
    glVertex2f(x2, y1);
    glVertex2f(x2, y2);
    glVertex2f(x1, y2);
    glEnd();
}

void APIENTRY glRectfv(const GLfloat *a, const GLfloat *b) { glRectf(a[0], a[1], b[0], b[1]); }
void APIENTRY glRectd(GLdouble x1, GLdouble y1, GLdouble x2, GLdouble y2) { glRectf((GLfloat)x1, (GLfloat)y1, (GLfloat)x2, (GLfloat)y2); }
void APIENTRY glRectdv(const GLdouble *a, const GLdouble *b) { glRectd(a[0], a[1], b[0], b[1]); }
void APIENTRY glRecti(GLint x1, GLint y1, GLint x2, GLint y2) { glRectf((GLfloat)x1, (GLfloat)y1, (GLfloat)x2, (GLfloat)y2); }
void APIENTRY glRectiv(const GLint *a, const GLint *b) { glRecti(a[0], a[1], b[0], b[1]); }
void APIENTRY glRects(GLshort x1, GLshort y1, GLshort x2, GLshort y2) { glRectf(x1, y1, x2, y2); }
void APIENTRY glRectsv(const GLshort *a, const GLshort *b) { glRects(a[0], a[1], b[0], b[1]); }

// Edge flags only affect polygon-mode LINE/POINT outlines; the NV2A has no
// per-edge flag, so they are kept for queries only.
void APIENTRY glEdgeFlag(GLboolean flag)
{
    Context *c = g_ctx;
    c->edgeFlag = flag != GL_FALSE;
    push_edge_flag(c->edgeFlag);
    if (c->inBegin)
        bracket_dwords(2);
}

void APIENTRY glEdgeFlagv(const GLboolean *flag) { glEdgeFlag(flag[0]); }

// glSecondaryColor (GL 1.4) ------------------------------------------------------

void APIENTRY glSecondaryColor3f(GLfloat r, GLfloat g, GLfloat b) { secondary3(r, g, b); }
void APIENTRY glSecondaryColor3fv(const GLfloat *v) { secondary3(v[0], v[1], v[2]); }
void APIENTRY glSecondaryColor3d(GLdouble r, GLdouble g, GLdouble b) { secondary3((GLfloat)r, (GLfloat)g, (GLfloat)b); }
void APIENTRY glSecondaryColor3dv(const GLdouble *v) { secondary3((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void APIENTRY glSecondaryColor3b(GLbyte r, GLbyte g, GLbyte b) { secondary3(b2f(r), b2f(g), b2f(b)); }
void APIENTRY glSecondaryColor3bv(const GLbyte *v) { secondary3(b2f(v[0]), b2f(v[1]), b2f(v[2])); }
void APIENTRY glSecondaryColor3ub(GLubyte r, GLubyte g, GLubyte b) { secondary3(ub2f(r), ub2f(g), ub2f(b)); }
void APIENTRY glSecondaryColor3ubv(const GLubyte *v) { secondary3(ub2f(v[0]), ub2f(v[1]), ub2f(v[2])); }
void APIENTRY glSecondaryColor3s(GLshort r, GLshort g, GLshort b) { secondary3(s2f(r), s2f(g), s2f(b)); }
void APIENTRY glSecondaryColor3sv(const GLshort *v) { secondary3(s2f(v[0]), s2f(v[1]), s2f(v[2])); }
void APIENTRY glSecondaryColor3us(GLushort r, GLushort g, GLushort b) { secondary3(us2f(r), us2f(g), us2f(b)); }
void APIENTRY glSecondaryColor3usv(const GLushort *v) { secondary3(us2f(v[0]), us2f(v[1]), us2f(v[2])); }
void APIENTRY glSecondaryColor3i(GLint r, GLint g, GLint b) { secondary3(i2f(r), i2f(g), i2f(b)); }
void APIENTRY glSecondaryColor3iv(const GLint *v) { secondary3(i2f(v[0]), i2f(v[1]), i2f(v[2])); }
void APIENTRY glSecondaryColor3ui(GLuint r, GLuint g, GLuint b) { secondary3(ui2f(r), ui2f(g), ui2f(b)); }
void APIENTRY glSecondaryColor3uiv(const GLuint *v) { secondary3(ui2f(v[0]), ui2f(v[1]), ui2f(v[2])); }
void APIENTRY glSecondaryColor3fEXT(GLfloat r, GLfloat g, GLfloat b) { secondary3(r, g, b); }
void APIENTRY glSecondaryColor3fvEXT(const GLfloat *v) { secondary3(v[0], v[1], v[2]); }
void APIENTRY glSecondaryColor3ubEXT(GLubyte r, GLubyte g, GLubyte b) { secondary3(ub2f(r), ub2f(g), ub2f(b)); }
void APIENTRY glSecondaryColor3ubvEXT(const GLubyte *v) { secondary3(ub2f(v[0]), ub2f(v[1]), ub2f(v[2])); }

// glFogCoord (GL 1.4) ------------------------------------------------------------

void APIENTRY glFogCoordf(GLfloat f) { fogcoord(f); }
void APIENTRY glFogCoordfv(const GLfloat *f) { fogcoord(f[0]); }
void APIENTRY glFogCoordd(GLdouble f) { fogcoord((GLfloat)f); }
void APIENTRY glFogCoorddv(const GLdouble *f) { fogcoord((GLfloat)f[0]); }
void APIENTRY glFogCoordfEXT(GLfloat f) { fogcoord(f); }
void APIENTRY glFogCoordfvEXT(const GLfloat *f) { fogcoord(f[0]); }


// GL_ARB_vertex_blend weights (integers convert as normalized colours).
static void weights(GLint size, const GLfloat *w)
{
    Context *c = g_ctx;
    if (size < 1 || size > 4)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (int i = 0; i < 4; i++)
        c->weight[i] = i < size ? w[i] : 0.0f;
    memcpy(c->vattrib[1], c->weight, sizeof(c->weight));   // generic attribute 1 shares the register
    send_weights();
}
void APIENTRY glWeightfvARB(GLint size, const GLfloat *w) { weights(size, w); }
// GL_ARB_matrix_palette: the palette matrices of the vertex units.
static void matrix_indices(GLint size, const GLuint *m)
{
    Context *c = g_ctx;
    if (size < 1 || size > 4)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (int i = 0; i < size; i++)
        c->matrixIndex[i] = m[i];
    vp_send_matrix_index();
}
void APIENTRY glMatrixIndexuivARB(GLint size, const GLuint *m) { matrix_indices(size, m); }
void APIENTRY glMatrixIndexubvARB(GLint size, const GLubyte *m)
{
    GLuint v[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < size && i < 4; i++) v[i] = m[i];
    matrix_indices(size, v);
}
void APIENTRY glMatrixIndexusvARB(GLint size, const GLushort *m)
{
    GLuint v[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < size && i < 4; i++) v[i] = m[i];
    matrix_indices(size, v);
}
// GL_EXT_vertex_weighting: the weight of MODELVIEW0 (MODELVIEW1 gets 1 - w).
void APIENTRY glVertexWeightfEXT(GLfloat w) { weights(1, &w); }
void APIENTRY glVertexWeightfvEXT(const GLfloat *w) { weights(1, w); }
void APIENTRY glWeightdvARB(GLint size, const GLdouble *w)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < size && i < 4; i++) f[i] = (GLfloat)w[i];
    weights(size, f);
}
#define WEIGHTV(name, T, conv) \
    void APIENTRY name(GLint size, const T *w) \
    { \
        GLfloat f[4] = { 0, 0, 0, 0 }; \
        for (int i = 0; i < size && i < 4; i++) f[i] = conv(w[i]); \
        weights(size, f); \
    }
WEIGHTV(glWeightbvARB, GLbyte, b2f)
WEIGHTV(glWeightsvARB, GLshort, s2f)
WEIGHTV(glWeightivARB, GLint, i2f)
WEIGHTV(glWeightubvARB, GLubyte, ub2f)
WEIGHTV(glWeightusvARB, GLushort, us2f)
WEIGHTV(glWeightuivARB, GLuint, ui2f)
#undef WEIGHTV

} // extern "C"
