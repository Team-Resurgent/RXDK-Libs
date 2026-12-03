/*
 * libgl: lighting -- glLight, glLightModel, glMaterial, glColorMaterial --
 * on the NV2A's hardware transform-and-lighting unit.
 *
 * Lights, materials, colour material, local viewer and two-sided lighting go
 * through D3D's light API (SetLight, SetMaterial, SetBackMaterial, render
 * states). Two things D3D programs differently from GL are then set straight
 * in the NV2A after D3D has flushed (light_overrides):
 *
 *  - spotlights: D3D's inner/outer cone model is not GL's cos^exponent with a
 *    hard cutoff; libgl fits the NV2A's spot function to GL's (spot_coeff);
 *  - GL_SINGLE_COLOR (GL's default): specular is added to the colour before
 *    texturing. D3D always keeps specular separate and adds it afterwards.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

// GL's spotlight factor on the NV2A. The hardware (NVIDIA patent
// US6417851B1, as xemu emulates it) computes
//   s = dot(SPOT_DIRECTION.xyz, VP) + SPOT_DIRECTION.w
// with VP the unit vector from the vertex to the light, and gives 0 for
// s <= 0 and (s + L) / (M*s + N) above (the patent's clamp to 1 for
// s >= 1 is not there: measured, local/spot-exact), with
// SPOT_FALLOFF = (L, M, N). GL wants c^e inside the cone (c = cos of the
// angle from the spot direction, cone edge at cos(cutoff) = cc) and 0
// outside. s is mapped to (c - lo) / (1 - lo) for some lo >= cc, and the
// rational function is fitted to c^e there. One rational function cannot
// follow a steep power curve over the whole cone, so lo starts where c^e
// is already small, and (lo, the fit) are chosen by a search that keeps
// the largest error over the cone smallest: about 3% at worst (2% is the
// best this form allows), against more than 25% for a fit over the whole
// cone at exponent 10. Fits are cached by (cutoff, exponent). With exponent
// 0 the cone has a hard edge (s / s).
static bool spot_fit_points(float g0, float gm, float m, float &L, float &M, float &N)
{
    // f(0) = g0, f(1) = 1, f(m) = gm.
    float den = g0 - gm * g0 * m + gm * m - gm;
    if (__builtin_fabsf(den) < 1.0e-12f)
        return false;
    N = (gm * m - m) / den;
    L = g0 * N;
    M = 1.0f + L - N;
    return N > 0.0f && M + N > 0.0f;      // denominator positive on [0, 1]
}

static float spot_fit(float cc, float e, float &lo, float &L, float &M, float &N)
{
    static struct { float cc, e, lo, L, M, N, err; bool valid; } cache[8];
    static unsigned next;
    for (auto &k : cache) {
        if (k.valid && k.cc == cc && k.e == e) {
            lo = k.lo; L = k.L; M = k.M; N = k.N;
            return k.err;
        }
    }
    const int kSamples = 32;
    float cs[kSamples], ts[kSamples];
    for (int i = 0; i < kSamples; i++) {
        cs[i] = cc + (1.0f - cc) * ((float)i + 0.5f) / (float)kSamples;
        ts[i] = __builtin_powf(cs[i], e);
    }
    float bestErr = 1.0e30f;
    lo = cc; L = 0.0f; M = 0.0f; N = 1.0f;   // fallback: linear
    for (int a = 0; a < 12; a++) {
        float l0 = cc + (1.0f - cc) * (float)a / 12.0f;
        float g0 = __builtin_powf(l0, e);
        float inv = 1.0f / (1.0f - l0);
        for (int b = 0; b < 8; b++) {
            float m = 0.40f + 0.07f * (float)b;
            float gm = __builtin_powf(l0 + (1.0f - l0) * m, e);
            float l, mm, n;
            if (!spot_fit_points(g0, gm, m, l, mm, n))
                continue;
            float err = 0.0f;
            for (int i = 0; i < kSamples && err < bestErr; i++) {
                float sv = (cs[i] - l0) * inv;
                float v = sv <= 0.0f ? 0.0f : (sv + l) / (mm * sv + n);
                v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                float d = __builtin_fabsf(v - ts[i]);
                if (d > err)
                    err = d;
            }
            if (err < bestErr) {
                bestErr = err;
                lo = l0; L = l; M = mm; N = n;
            }
        }
    }
    auto &k = cache[next++ & 7];
    k.cc = cc; k.e = e; k.lo = lo; k.L = L; k.M = M; k.N = N; k.err = bestErr; k.valid = true;
    return bestErr;
}

// GL's spot factor is c^e; the NV2A's rational function is at best about
// 2% off for exponents above ~3 (a minimax search over every parameter of
// the hardware form, not only the fit above, finds no better). When the fit
// is more than 1/255 off, the vertices are lit on the processor instead
// (exact, gl_cputnl.cpp), unless the title asked for speed with
// XGL_FLAG_HARDWARE_SPOTLIGHTS. A hard-edged cone (exponent 0) and
// directional spotlights (a constant factor) are exact in hardware.
bool spot_lighting_on_cpu()
{
    Context *c = g_ctx;
    if (!c->lighting || (c->flags & XGL_FLAG_HARDWARE_SPOTLIGHTS) || vp_active())
        return false;
    for (int i = 0; i < 8; i++) {
        const Light &l = c->lights[i];
        if (!c->lightEnabled[i] || l.position[3] == 0.0f || l.spotCutoff == 180.0f || l.spotExponent <= 0.0f)
            continue;
        float cc = __builtin_cosf(l.spotCutoff * (3.14159265358979f / 180.0f));
        if (cc < 0.0f)
            cc = 0.0f;
        float lo, L, M, N;
        if (spot_fit(cc, l.spotExponent, lo, L, M, N) > 1.0f / 255.0f)
            return true;
    }
    return false;
}

// k[0..2] -> NV097_SET_LIGHT_SPOT_FALLOFF, k[3..6] -> _SPOT_DIRECTION.
static void spot_coeff(const Light &l, float k[7])
{
    float d[3] = { l.spotDirection[0], l.spotDirection[1], l.spotDirection[2] };
    float len = fsqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (len > 0) { d[0] /= len; d[1] /= len; d[2] /= len; }
    float cc = __builtin_cosf(l.spotCutoff * (3.14159265358979f / 180.0f));
    if (cc < 0.0f)
        cc = 0.0f;
    float e = l.spotExponent;
    float scale, lo, L, M, N;
    if (e <= 0.0f) {
        // A hard edge: s / s = 1 for any s > 0 (measured: the hardware does
        // not clamp the function to 1 for s >= 1, so (s + 1) / 1 with s
        // scaled up saturated the colour instead).
        scale = 1.0f;
        lo = cc;
        L = 0.0f; M = 1.0f; N = 0.0f;
    } else {
        spot_fit(cc, e, lo, L, M, N);
        float span = 1.0f - lo;
        scale = 1.0f / (span < 1.0e-6f ? 1.0e-6f : span);
    }
    k[0] = L;
    k[1] = M;
    k[2] = N;
    k[3] = -d[0] * scale;
    k[4] = -d[1] * scale;
    k[5] = -d[2] * scale;
    k[6] = -lo * scale;
}

// GL applies the spotlight factor to directional lights too; their
// direction is the same at every vertex, so the factor is a constant.
static float directional_spot(const Light &l)
{
    if (l.spotCutoff == 180.0f)
        return 1.0f;
    float d[3] = { l.spotDirection[0], l.spotDirection[1], l.spotDirection[2] };
    float p[3] = { l.position[0], l.position[1], l.position[2] };
    float ld = fsqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    float lp = fsqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    if (ld == 0.0f || lp == 0.0f)
        return 1.0f;
    // c = dot(-VP, d): VP points towards the light, i.e. along its position.
    float c = -(d[0] * p[0] + d[1] * p[1] + d[2] * p[2]) / (ld * lp);
    float cc = __builtin_cosf(l.spotCutoff * (3.14159265358979f / 180.0f));
    if (c < cc)
        return 0.0f;
    return l.spotExponent > 0.0f ? __builtin_powf(c, l.spotExponent) : 1.0f;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static void set4(GLfloat *d, float a, float b, float c, float e)
{
    d[0] = a; d[1] = b; d[2] = c; d[3] = e;
}

void light_init()
{
    Context *c = g_ctx;
    for (int i = 0; i < 8; i++) {
        Light &l = c->lights[i];
        set4(l.ambient, 0, 0, 0, 1);
        if (i == 0) {
            set4(l.diffuse, 1, 1, 1, 1);
            set4(l.specular, 1, 1, 1, 1);
        } else {
            set4(l.diffuse, 0, 0, 0, 1);
            set4(l.specular, 0, 0, 0, 1);
        }
        set4(l.position, 0, 0, 1, 0);
        l.spotDirection[0] = 0; l.spotDirection[1] = 0; l.spotDirection[2] = -1;
        l.spotExponent = 0;
        l.spotCutoff = 180;
        l.attenuation[0] = 1; l.attenuation[1] = 0; l.attenuation[2] = 0;
    }
    for (int f = 0; f < 2; f++) {
        Material &m = c->material[f];
        set4(m.ambient, 0.2f, 0.2f, 0.2f, 1);
        set4(m.diffuse, 0.8f, 0.8f, 0.8f, 1);
        set4(m.specular, 0, 0, 0, 1);
        set4(m.emission, 0, 0, 0, 1);
        m.shininess = 0;
    }
    set4(c->lightModelAmbient, 0.2f, 0.2f, 0.2f, 1);
    c->localViewer = false;
    c->twoSide = false;
    c->colorControl = GL_SINGLE_COLOR;
    c->colorMaterialFace = GL_FRONT_AND_BACK;
    c->colorMaterialMode = GL_AMBIENT_AND_DIFFUSE;
    c->dirty |= DIRTY_LIGHTING;
}

static D3DCOLORVALUE cv(const GLfloat *v)
{
    D3DCOLORVALUE r = { v[0], v[1], v[2], v[3] };
    return r;
}

static DWORD pack_color(const GLfloat *v)
{
    DWORD r = (DWORD)(clampf(v[0], 0, 1) * 255.0f + 0.5f);
    DWORD g = (DWORD)(clampf(v[1], 0, 1) * 255.0f + 0.5f);
    DWORD b = (DWORD)(clampf(v[2], 0, 1) * 255.0f + 0.5f);
    DWORD a = (DWORD)(clampf(v[3], 0, 1) * 255.0f + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static void material_to_d3d(const Material &m, D3DMATERIAL8 &d)
{
    d.Diffuse = cv(m.diffuse);
    d.Ambient = cv(m.ambient);
    d.Specular = cv(m.specular);
    d.Emissive = cv(m.emission);
    d.Power = m.shininess;
}

// Colour material: which material properties follow the vertex colour.
static void color_material_sources(DWORD front[4], DWORD back[4])
{
    // [0] diffuse, [1] ambient, [2] specular, [3] emissive
    Context *c = g_ctx;
    for (int i = 0; i < 4; i++)
        front[i] = back[i] = D3DMCS_MATERIAL;
    if (!c->colorMaterial)
        return;
    bool f = c->colorMaterialFace != GL_BACK;
    bool b = c->colorMaterialFace != GL_FRONT;
    int which[2] = { -1, -1 };
    switch (c->colorMaterialMode) {
    case GL_DIFFUSE:  which[0] = 0; break;
    case GL_AMBIENT:  which[0] = 1; break;
    case GL_SPECULAR: which[0] = 2; break;
    case GL_EMISSION: which[0] = 3; break;
    default:          which[0] = 0; which[1] = 1; break;   // AMBIENT_AND_DIFFUSE
    }
    for (int k = 0; k < 2; k++) {
        if (which[k] < 0)
            continue;
        if (f) front[which[k]] = D3DMCS_COLOR1;
        if (b) back[which[k]] = D3DMCS_COLOR1;
    }
}

static inline void rs(D3DRENDERSTATETYPE s, DWORD v)
{
    D3DDevice_SetRenderState(s, v);
}

// Set by flush_lighting: D3D's light state is new and libgl's registers go
// in after it even when D3D flushed early (any D3DDevice_BeginPush flushes,
// clearing the dirty flags hardware_overrides looks at).
static bool s_lightPending;
bool light_overrides_pending() { return s_lightPending; }

void flush_lighting()
{
    s_lightPending = true;
    Context *c = g_ctx;
    rs(D3DRS_LIGHTING, c->lighting);
    rs(D3DRS_NORMALIZENORMALS, c->normalize || c->rescaleNormal);
    // Specular must be computed for both colour-control modes; how it is
    // combined is set in light_overrides.
    // unlit: the secondary colour (always readable by register combiners)
    rs(D3DRS_SPECULARENABLE, c->lighting || c->colorSum || c->regCombiners || vp_active());
    rs(D3DRS_LOCALVIEWER, c->localViewer);
    rs(D3DRS_AMBIENT, pack_color(c->lightModelAmbient));

    DWORD front[4], back[4];
    color_material_sources(front, back);
    rs(D3DRS_COLORVERTEX, c->colorMaterial);
    rs(D3DRS_DIFFUSEMATERIALSOURCE, front[0]);
    rs(D3DRS_AMBIENTMATERIALSOURCE, front[1]);
    rs(D3DRS_SPECULARMATERIALSOURCE, front[2]);
    rs(D3DRS_EMISSIVEMATERIALSOURCE, front[3]);
    rs(D3DRS_BACKDIFFUSEMATERIALSOURCE, back[0]);
    rs(D3DRS_BACKAMBIENTMATERIALSOURCE, back[1]);
    rs(D3DRS_BACKSPECULARMATERIALSOURCE, back[2]);
    rs(D3DRS_BACKEMISSIVEMATERIALSOURCE, back[3]);

    bool wasBack = c->backColorNeeded;
    c->backColorNeeded = c->lighting && c->twoSide && c->colorMaterial;
    if (c->backColorNeeded && !wasBack)
        D3DDevice_SetVertexData4f(D3DVSDE_BACKDIFFUSE, c->color[0], c->color[1], c->color[2], c->color[3]);

    D3DMATERIAL8 m;
    material_to_d3d(c->material[0], m);
    D3DDevice_SetMaterial(&m);
    material_to_d3d(c->material[1], m);
    D3DDevice_SetBackMaterial(&m);

    // Two-sided lighting also decides D3D's back polygon mode; that code
    // owns the TWOSIDEDLIGHTING state.
    apply_polygon_mode();

    // Lights. D3D packs enabled lights into hardware slots newest-enabled
    // first, so disabling all and enabling from 7 down to 0 makes slot n
    // the n-th enabled GL light (light_overrides relies on that).
    for (int i = 0; i < 8; i++)
        D3DDevice_LightEnable(i, FALSE);
    if (!c->lighting)
        return;
    for (int i = 7; i >= 0; i--) {
        if (!c->lightEnabled[i])
            continue;
        const Light &l = c->lights[i];
        D3DLIGHT8 d;
        memset(&d, 0, sizeof(d));
        d.Diffuse = cv(l.diffuse);
        d.Specular = cv(l.specular);
        d.Ambient = cv(l.ambient);
        if (l.position[3] == 0.0f && l.spotCutoff != 180.0f) {
            float f = directional_spot(l);
            d.Diffuse.r *= f; d.Diffuse.g *= f; d.Diffuse.b *= f; d.Diffuse.a *= f;
            d.Specular.r *= f; d.Specular.g *= f; d.Specular.b *= f; d.Specular.a *= f;
            d.Ambient.r *= f; d.Ambient.g *= f; d.Ambient.b *= f; d.Ambient.a *= f;
        }
        if (l.position[3] == 0.0f) {
            d.Type = D3DLIGHT_DIRECTIONAL;
            d.Direction.x = -l.position[0];
            d.Direction.y = -l.position[1];
            d.Direction.z = -l.position[2];
        } else {
            float iw = 1.0f / l.position[3];
            d.Position.x = l.position[0] * iw;
            d.Position.y = l.position[1] * iw;
            d.Position.z = l.position[2] * iw;
            d.Range = 1.8e19f;
            d.Attenuation0 = l.attenuation[0];
            d.Attenuation1 = l.attenuation[1];
            d.Attenuation2 = l.attenuation[2];
            if (l.spotCutoff != 180.0f) {
                d.Type = D3DLIGHT_SPOT;
                d.Direction.x = l.spotDirection[0];
                d.Direction.y = l.spotDirection[1];
                d.Direction.z = l.spotDirection[2];
                float phi = 2.0f * l.spotCutoff * (3.14159265358979f / 180.0f);
                d.Phi = phi;
                d.Theta = phi * 0.999f;
                d.Falloff = 1.0f;      // replaced in light_overrides
            } else {
                d.Type = D3DLIGHT_POINT;
            }
        }
        D3DDevice_SetLight(i, &d);
        D3DDevice_LightEnable(i, TRUE);
    }
}

// NV2A methods (nv32.h).
static const DWORD kSetLightControl = 0x00000294;
static inline DWORD light_spot_falloff(int slot) { return 0x00001040 + slot * 128; }
static inline DWORD light_infinite_half_vector(int slot) { return 0x00001028 + slot * 128; }

static inline DWORD method(DWORD m, DWORD count)
{
    return (count << 18) | m;      // subchannel 0 (Kelvin)
}

// Called right after D3D has flushed its light state (see validate_state).
void light_overrides()
{
    Context *c = g_ctx;
    s_lightPending = false;
    if (!c->lighting)
        return;
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (!c->lightEnabled[i])
            continue;
        const Light &l = c->lights[i];
        if (l.position[3] == 0.0f) {
            // D3D forms the infinite half vector with its own (left-handed)
            // eye direction, (0,0,-1). GL's viewer looks down -z, so its
            // half vector is normalize(VP + (0,0,1)) (GL 1.5 section 2.14.1).
            float h[3] = { l.position[0], l.position[1], l.position[2] };
            float lp = fsqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            if (lp > 0.0f) { h[0] /= lp; h[1] /= lp; h[2] /= lp; }
            h[2] += 1.0f;
            float lh = fsqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            if (lh > 0.0f) { h[0] /= lh; h[1] /= lh; h[2] /= lh; }
            DWORD *p = D3DDevice_BeginPush(4);
            p[0] = method(light_infinite_half_vector(slot), 3);
            memcpy(p + 1, h, sizeof(h));
            D3DDevice_EndPush(p + 4);
        }
        if (l.position[3] != 0.0f && l.spotCutoff != 180.0f) {
            float k[7];
            spot_coeff(l, k);
            DWORD *p = D3DDevice_BeginPush(8);
            p[0] = method(light_spot_falloff(slot), 7);
            memcpy(p + 1, k, sizeof(k));
            D3DDevice_EndPush(p + 8);
        }
        slot++;
    }
    if (!c->localViewer) {
        // Local lights with an infinite viewer: the NV2A forms the half
        // vector with NV097_SET_EYE_DIRECTION, which D3D leaves alone. GL's
        // viewer direction in eye space is (0,0,1).
        DWORD *p = D3DDevice_BeginPush(4);
        p[0] = method(0x000017e0, 3);
        const float eye[3] = { 0.0f, 0.0f, 1.0f };
        memcpy(p + 1, eye, sizeof(eye));
        D3DDevice_EndPush(p + 4);
    }
    if (c->colorControl == GL_SINGLE_COLOR) {
        // GL_SINGLE_COLOR: the T&L unit adds specular to the primary colour,
        // before texturing. As Mesa's nouveau NV20 driver programs it:
        // LIGHT_CONTROL = viewer (0x20000 non-local, 0x30000 local), no
        // separate specular; SPECULAR_ENABLE (0x3b8) off. (With D3D's
        // values the specular term is dropped, found with piglit's
        // lighting-state-updates.)
        DWORD control = c->localViewer ? 0x00030000u : 0x00020000u;
        DWORD *p = D3DDevice_BeginPush(4);
        p[0] = method(kSetLightControl, 1);
        p[1] = control;
        p[2] = method(0x000003b8, 1);       // NV097_SET_SPECULAR_ENABLE
        p[3] = 0;
        D3DDevice_EndPush(p + 4);
    }
}

// While GL_COLOR_MATERIAL is on, glColor also updates the tracked material
// properties (they are what glGetMaterial returns, and what applies once
// colour material is turned off again).
void track_color_material(const GLfloat *color)
{
    Context *c = g_ctx;
    if (!c->colorMaterial)
        return;
    for (int f = 0; f < 2; f++) {
        if ((f == 0 && c->colorMaterialFace == GL_BACK) || (f == 1 && c->colorMaterialFace == GL_FRONT))
            continue;
        Material &m = c->material[f];
        switch (c->colorMaterialMode) {
        case GL_AMBIENT:  memcpy(m.ambient, color, 16); break;
        case GL_DIFFUSE:  memcpy(m.diffuse, color, 16); break;
        case GL_SPECULAR: memcpy(m.specular, color, 16); break;
        case GL_EMISSION: memcpy(m.emission, color, 16); break;
        default:          memcpy(m.ambient, color, 16); memcpy(m.diffuse, color, 16); break;
        }
    }
}

// Transforms by the current modelview (GL stores light positions and spot
// directions in eye space at the time they are specified).
static void to_eye(const GLfloat *in, GLfloat *out, bool point)
{
    const float *m = g_ctx->modelview[g_ctx->modelviewDepth].m;
    float w = point ? in[3] : 0.0f;
    for (int r = 0; r < 4; r++)
        out[r] = m[r] * in[0] + m[4 + r] * in[1] + m[8 + r] * in[2] + m[12 + r] * w;
}

static bool light_param(GLenum light, GLenum pname, const GLfloat *p)
{
    int i = (int)light - (int)GL_LIGHT0;
    if (i < 0 || i >= 8) {
        set_error(GL_INVALID_ENUM);
        return false;
    }
    Light &l = g_ctx->lights[i];
    switch (pname) {
    case GL_AMBIENT:  memcpy(l.ambient, p, 16); break;
    case GL_DIFFUSE:  memcpy(l.diffuse, p, 16); break;
    case GL_SPECULAR: memcpy(l.specular, p, 16); break;
    case GL_POSITION: to_eye(p, l.position, true); break;
    case GL_SPOT_DIRECTION: {
        GLfloat in[4] = { p[0], p[1], p[2], 0 }, out[4];
        to_eye(in, out, false);
        memcpy(l.spotDirection, out, 12);
        break;
    }
    case GL_SPOT_EXPONENT:
        if (p[0] < 0 || p[0] > 128) { set_error(GL_INVALID_VALUE); return false; }
        l.spotExponent = p[0];
        break;
    case GL_SPOT_CUTOFF:
        if ((p[0] < 0 || p[0] > 90) && p[0] != 180) { set_error(GL_INVALID_VALUE); return false; }
        l.spotCutoff = p[0];
        break;
    case GL_CONSTANT_ATTENUATION:
    case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION:
        if (p[0] < 0) { set_error(GL_INVALID_VALUE); return false; }
        l.attenuation[pname - GL_CONSTANT_ATTENUATION] = p[0];
        break;
    default:
        set_error(GL_INVALID_ENUM);
        return false;
    }
    g_ctx->dirty |= DIRTY_LIGHTING;
    return true;
}

static bool is_vector_light_param(GLenum p)
{
    return p == GL_AMBIENT || p == GL_DIFFUSE || p == GL_SPECULAR || p == GL_POSITION ||
           p == GL_SPOT_DIRECTION;
}

static void material_param(GLenum face, GLenum pname, const GLfloat *p)
{
    Context *c = g_ctx;
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    immediate_material_change();          // between glBegin/glEnd (gl_vertex.cpp)
    for (int f = 0; f < 2; f++) {
        if ((f == 0 && face == GL_BACK) || (f == 1 && face == GL_FRONT))
            continue;
        Material &m = c->material[f];
        // With colour material on, the tracked coefficients follow the
        // current colour; glMaterial does not change them (as drivers do).
        bool tracked = c->colorMaterial &&
                       (c->colorMaterialFace == GL_FRONT_AND_BACK ||
                        (f == 0 && c->colorMaterialFace == GL_FRONT) ||
                        (f == 1 && c->colorMaterialFace == GL_BACK));
        GLenum cm = tracked ? c->colorMaterialMode : 0;
        bool tAmb = cm == GL_AMBIENT || cm == GL_AMBIENT_AND_DIFFUSE;
        bool tDif = cm == GL_DIFFUSE || cm == GL_AMBIENT_AND_DIFFUSE;
        switch (pname) {
        case GL_AMBIENT:  if (!tAmb) memcpy(m.ambient, p, 16); break;
        case GL_DIFFUSE:  if (!tDif) memcpy(m.diffuse, p, 16); break;
        case GL_SPECULAR: if (cm != GL_SPECULAR) memcpy(m.specular, p, 16); break;
        case GL_EMISSION: if (cm != GL_EMISSION) memcpy(m.emission, p, 16); break;
        case GL_AMBIENT_AND_DIFFUSE:
            if (!tAmb) memcpy(m.ambient, p, 16);
            if (!tDif) memcpy(m.diffuse, p, 16);
            break;
        case GL_SHININESS:
            if (p[0] < 0 || p[0] > 128)
                GL_ERROR_RETURN(GL_INVALID_VALUE);
            m.shininess = p[0];
            break;
        case GL_COLOR_INDEXES:
            break;
        default:
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        }
    }
    c->dirty |= DIRTY_LIGHTING;
}

static int material_param_count(GLenum pname)
{
    return pname == GL_SHININESS ? 1 : (pname == GL_COLOR_INDEXES ? 3 : 4);
}

// Integer colours map [-2^31, 2^31-1] to [-1, 1]; other integers are plain.
static GLfloat int_color(GLint v) { return (GLfloat)((2.0 * v + 1.0) / 4294967295.0); }

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glLightfv(GLenum light, GLenum pname, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    light_param(light, pname, params);
}

void APIENTRY glLightf(GLenum light, GLenum pname, GLfloat param)
{
    CHECK_NOT_IN_BEGIN();
    if (is_vector_light_param(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    light_param(light, pname, &param);
}

void APIENTRY glLightiv(GLenum light, GLenum pname, const GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4];
    bool color = pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR;
    int n = is_vector_light_param(pname) ? (pname == GL_SPOT_DIRECTION ? 3 : 4) : 1;
    for (int i = 0; i < n; i++)
        f[i] = color ? int_color(params[i]) : (GLfloat)params[i];
    light_param(light, pname, f);
}

void APIENTRY glLighti(GLenum light, GLenum pname, GLint param)
{
    CHECK_NOT_IN_BEGIN();
    if (is_vector_light_param(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f = (GLfloat)param;
    light_param(light, pname, &f);
}

void APIENTRY glGetLightfv(GLenum light, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    int i = (int)light - (int)GL_LIGHT0;
    if (i < 0 || i >= 8)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const Light &l = g_ctx->lights[i];
    switch (pname) {
    case GL_AMBIENT:  memcpy(params, l.ambient, 16); break;
    case GL_DIFFUSE:  memcpy(params, l.diffuse, 16); break;
    case GL_SPECULAR: memcpy(params, l.specular, 16); break;
    case GL_POSITION: memcpy(params, l.position, 16); break;
    case GL_SPOT_DIRECTION: memcpy(params, l.spotDirection, 12); break;
    case GL_SPOT_EXPONENT: params[0] = l.spotExponent; break;
    case GL_SPOT_CUTOFF: params[0] = l.spotCutoff; break;
    case GL_CONSTANT_ATTENUATION:
    case GL_LINEAR_ATTENUATION:
    case GL_QUADRATIC_ATTENUATION:
        params[0] = l.attenuation[pname - GL_CONSTANT_ATTENUATION];
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetLightiv(GLenum light, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetLightfv(light, pname, f);
    bool color = pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR;
    int n = is_vector_light_param(pname) ? (pname == GL_SPOT_DIRECTION ? 3 : 4) : 1;
    for (int i = 0; i < n; i++)
        params[i] = color ? (GLint)(f[i] * 2147483647.0) : (GLint)(f[i] >= 0 ? f[i] + 0.5f : f[i] - 0.5f);
}

static void light_model(GLenum pname, const GLfloat *p)
{
    Context *c = g_ctx;
    switch (pname) {
    case GL_LIGHT_MODEL_AMBIENT: memcpy(c->lightModelAmbient, p, 16); break;
    case GL_LIGHT_MODEL_LOCAL_VIEWER: c->localViewer = p[0] != 0; break;
    case GL_LIGHT_MODEL_TWO_SIDE: c->twoSide = p[0] != 0; break;
    case GL_LIGHT_MODEL_COLOR_CONTROL: {
        GLenum m = (GLenum)p[0];
        if (m != GL_SINGLE_COLOR && m != GL_SEPARATE_SPECULAR_COLOR)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        c->colorControl = m;
        break;
    }
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    c->dirty |= DIRTY_LIGHTING | DIRTY_TEXTURES;   // final combiner adds specular
}

void APIENTRY glLightModelfv(GLenum pname, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    light_model(pname, params);
}

void APIENTRY glLightModelf(GLenum pname, GLfloat param)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4] = { param, 0, 0, 0 };
    light_model(pname, f);
}

void APIENTRY glLightModeliv(GLenum pname, const GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4];
    if (pname == GL_LIGHT_MODEL_AMBIENT) {
        for (int i = 0; i < 4; i++)
            f[i] = int_color(params[i]);
    } else {
        f[0] = (GLfloat)params[0];
    }
    light_model(pname, f);
}

void APIENTRY glLightModeli(GLenum pname, GLint param)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4] = { (GLfloat)param, 0, 0, 0 };
    light_model(pname, f);
}

// glMaterial is allowed between glBegin and glEnd. Changing material state
// mid-primitive would need a state change inside the hardware bracket, which
// the NV2A does not allow, so the new values apply from the next primitive.
void APIENTRY glMaterialfv(GLenum face, GLenum pname, const GLfloat *params)
{
    material_param(face, pname, params);
}

void APIENTRY glMaterialf(GLenum face, GLenum pname, GLfloat param)
{
    GLfloat f[4] = { param, 0, 0, 0 };
    material_param(face, pname, f);
}

void APIENTRY glMaterialiv(GLenum face, GLenum pname, const GLint *params)
{
    GLfloat f[4];
    int n = material_param_count(pname);
    for (int i = 0; i < n; i++)
        f[i] = (pname == GL_SHININESS || pname == GL_COLOR_INDEXES) ? (GLfloat)params[i]
                                                                     : int_color(params[i]);
    material_param(face, pname, f);
}

void APIENTRY glMateriali(GLenum face, GLenum pname, GLint param)
{
    GLfloat f[4] = { (GLfloat)param, 0, 0, 0 };
    material_param(face, pname, f);
}

void APIENTRY glGetMaterialfv(GLenum face, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const Material &m = g_ctx->material[face == GL_BACK];
    switch (pname) {
    case GL_AMBIENT:  memcpy(params, m.ambient, 16); break;
    case GL_DIFFUSE:  memcpy(params, m.diffuse, 16); break;
    case GL_SPECULAR: memcpy(params, m.specular, 16); break;
    case GL_EMISSION: memcpy(params, m.emission, 16); break;
    case GL_SHININESS: params[0] = m.shininess; break;
    case GL_COLOR_INDEXES: params[0] = 0; params[1] = 1; params[2] = 1; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetMaterialiv(GLenum face, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetMaterialfv(face, pname, f);
    int n = material_param_count(pname);
    for (int i = 0; i < n; i++)
        params[i] = (pname == GL_SHININESS || pname == GL_COLOR_INDEXES)
                        ? (GLint)(f[i] + 0.5f) : (GLint)(f[i] * 2147483647.0);
}

void APIENTRY glColorMaterial(GLenum face, GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (mode != GL_EMISSION && mode != GL_AMBIENT && mode != GL_DIFFUSE && mode != GL_SPECULAR &&
        mode != GL_AMBIENT_AND_DIFFUSE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->colorMaterialFace = face;
    g_ctx->colorMaterialMode = mode;
    if (g_ctx->colorMaterial)
        track_color_material(g_ctx->color);
    g_ctx->dirty |= DIRTY_LIGHTING;
}

} // extern "C"
