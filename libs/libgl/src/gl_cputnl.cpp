/*
 * libgl: transform, lighting and texture-coordinate generation on the CPU.
 *
 * Drawing runs on the NV2A, but a few GL features need the results of the
 * vertex pipeline back on the CPU: the raster position (glRasterPos),
 * feedback and selection (glRenderMode), and the window-space length of a
 * stippled line. This is GL's per-vertex pipeline written out in C,
 * following the GL 1.5 specification (sections 2.10-2.14) and using the
 * same state the hardware path is programmed from.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

static inline void mat_apply(const Mat4 &m, const GLfloat v[4], GLfloat out[4])
{
    GLfloat r[4];
    for (int i = 0; i < 4; i++)
        r[i] = m.m[i] * v[0] + m.m[4 + i] * v[1] + m.m[8 + i] * v[2] + m.m[12 + i] * v[3];
    memcpy(out, r, sizeof(r));
}

static inline GLfloat dot3(const GLfloat *a, const GLfloat *b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static inline void normalize3(GLfloat *v)
{
    GLfloat l = dot3(v, v);
    if (l > 0.0f) {
        l = 1.0f / fsqrt(l);
        v[0] *= l; v[1] *= l; v[2] *= l;
    }
}

static GLfloat powf_pos(GLfloat b, GLfloat e)
{
    if (e == 0.0f)
        return 1.0f;
    if (b <= 0.0f)
        return 0.0f;
    return __builtin_powf(b, e);
}

// Eye-space normal: n * M^-1 (the inverse transpose of the modelview).
static void eye_normal(const GLfloat *n, GLfloat out[3])
{
    Context *c = g_ctx;
    Mat4 inv;
    if (!mat_invert(inv, eye_modelview()))
        mat_identity(inv);
    for (int j = 0; j < 3; j++)
        out[j] = n[0] * inv.m[j * 4 + 0] + n[1] * inv.m[j * 4 + 1] + n[2] * inv.m[j * 4 + 2];
    // RESCALE_NORMAL: GL 1.5 2.11.3 (and EXT_rescale_normal) lets an
    // implementation normalize instead of rescaling. The NV2A has only
    // normalization, so the CPU paths normalize too: feedback, the raster
    // position and CPU lighting light a vertex as the GPU does.
    if (c->normalize || c->rescaleNormal)
        normalize3(out);
}

struct Material;
static Material face_material(int face, const GLfloat cur[4]);
static void light_face(const GLfloat eye[4], const GLfloat n[3], const Material &m, GLfloat prim[3],
                       GLfloat spec[3]);

// The front face's lit colour of a vertex of colour cur, the specular term
// folded in (what feedback and the raster position report).
static void light_vertex(const GLfloat eye[4], const GLfloat n[3], const GLfloat cur[4], GLfloat out[4])
{
    Material m = face_material(0, cur);
    GLfloat prim[3], spec[3];
    light_face(eye, n, m, prim, spec);
    for (int k = 0; k < 3; k++)
        out[k] = clampf(prim[k] + spec[k], 0.0f, 1.0f);
    out[3] = clampf(m.diffuse[3], 0.0f, 1.0f);
}

// Texture coordinates of one unit after texgen (before the texture matrix).
static void unit_texgen(int u, const GLfloat *cur, const GLfloat obj[4], const GLfloat eye[4],
                        const GLfloat n[3], bool haveNormal, GLfloat tc[4])
{
    Context *c = g_ctx;
    const TexUnit &t = c->unit[u];
    tc[0] = cur[0]; tc[1] = cur[1]; tc[2] = cur[2]; tc[3] = cur[3];
    if (texgen_active(u)) {
        GLfloat en[3] = { 0, 0, 1 };
        if (haveNormal) { en[0] = n[0]; en[1] = n[1]; en[2] = n[2]; }
        GLfloat uvec[3] = { eye[0], eye[1], eye[2] };
        normalize3(uvec);
        GLfloat d = 2.0f * dot3(en, uvec);
        GLfloat r[3] = { uvec[0] - en[0] * d, uvec[1] - en[1] * d, uvec[2] - en[2] * d };
        for (int k = 0; k < 4; k++) {
            if (!t.genEnabled[k])
                continue;
            switch (t.genMode[k]) {
            case GL_OBJECT_LINEAR: {
                if (cpu_blend_active())
                    break;                    // made from the object position already (vertex4)
                const GLfloat *p = t.objectPlane[k];
                tc[k] = p[0] * obj[0] + p[1] * obj[1] + p[2] * obj[2] + p[3] * obj[3];
                break;
            }
            case GL_EYE_LINEAR: {
                const GLfloat *p = t.eyePlane[k];
                tc[k] = p[0] * eye[0] + p[1] * eye[1] + p[2] * eye[2] + p[3] * eye[3];
                break;
            }
            case GL_SPHERE_MAP: {
                GLfloat mm = 2.0f * fsqrt(r[0] * r[0] + r[1] * r[1] + (r[2] + 1.0f) * (r[2] + 1.0f));
                if (mm == 0.0f) mm = 1.0f;
                tc[k] = r[k] / mm + 0.5f;
                break;
            }
            case GL_REFLECTION_MAP: tc[k] = r[k]; break;
            case GL_NORMAL_MAP:     tc[k] = en[k]; break;
            }
        }
    }
}

// Texture coordinates of one unit: texgen, then the texture matrix.
static void unit_texcoord(int u, const GLfloat *cur, const GLfloat obj[4], const GLfloat eye[4],
                          const GLfloat n[3], bool haveNormal, GLfloat out[4])
{
    GLfloat tc[4];
    unit_texgen(u, cur, obj, eye, n, haveNormal, tc);
    mat_apply(g_ctx->unit[u].stack[g_ctx->unit[u].depth], tc, out);
}

void cpu_transform(const VertexSnap &v, CpuVertex &o, bool attribs)
{
    Context *c = g_ctx;
    memcpy(o.obj, v.pos, sizeof(o.obj));
    o.edge = v.edge;
    mat_apply(eye_modelview(), v.pos, o.eye);
    if (vp_active()) {
        // A vertex program: its outputs are the vertex GL sees (feedback,
        // selection, the raster position, stipple lengths). The eye
        // position is the fixed pipeline's: user clip planes apply only to
        // position-invariant programs (cpu_plane_active).
        GLfloat out[16][4];
        for (int r = 0; r < 16; r++) {
            out[r][0] = out[r][1] = out[r][2] = 0.0f;
            out[r][3] = 1.0f;
        }
        vp_cpu_vertex(v, out);
        memcpy(o.clip, out[0], sizeof(o.clip));
        for (int k = 0; k < 4; k++)
            o.color[k] = clampf(out[3][k], 0.0f, 1.0f);
        for (int u = 0; u < kMaxUnits; u++)
            memcpy(o.tex[u], out[9 + u], sizeof(o.tex[u]));
        return;
    }
    mat_apply(c->projection[c->projectionDepth], o.eye, o.clip);
    if (!attribs) {
        memcpy(o.color, v.color, sizeof(o.color));
        for (int u = 0; u < kMaxUnits; u++)
            memcpy(o.tex[u], v.tex[u], sizeof(o.tex[u]));
        return;
    }
    GLfloat n[3];
    bool needNormal = c->lighting;
    for (int u = 0; u < kMaxUnits && !needNormal; u++)
        needNormal = texgen_active(u);
    if (needNormal)
        eye_normal(v.normal, n);
    if (c->lighting)
        light_vertex(o.eye, n, v.color, o.color);
    else
        for (int k = 0; k < 4; k++)
            o.color[k] = clampf(v.color[k], 0.0f, 1.0f);
    for (int u = 0; u < kMaxUnits; u++)
        unit_texcoord(u, v.tex[u], o.obj, o.eye, n, needNormal, o.tex[u]);
}

// The material of a face (0 front, 1 back) as a vertex of colour `cur`
// sees it: GL_COLOR_MATERIAL replaces the tracked components with the
// vertex's colour.
static Material face_material(int face, const GLfloat cur[4])
{
    Context *c = g_ctx;
    Material m = c->material[face];
    GLenum f = c->colorMaterialFace;
    if (c->colorMaterial && (f == GL_FRONT_AND_BACK || f == (face ? GL_BACK : GL_FRONT))) {
        switch (c->colorMaterialMode) {
        case GL_EMISSION: memcpy(m.emission, cur, 16); break;
        case GL_AMBIENT:  memcpy(m.ambient, cur, 16); break;
        case GL_DIFFUSE:  memcpy(m.diffuse, cur, 16); break;
        case GL_SPECULAR: memcpy(m.specular, cur, 16); break;
        case GL_AMBIENT_AND_DIFFUSE:
            memcpy(m.ambient, cur, 16);
            memcpy(m.diffuse, cur, 16);
            break;
        }
    }
    return m;
}

// GL's lighting equation (GL 1.5 section 2.14.1) for one face, with its
// normal n: the primary colour (emission, ambient and diffuse terms) and
// the secondary (specular), each unclamped.
static void light_face(const GLfloat eye[4], const GLfloat n[3], const Material &m, GLfloat prim[3],
                       GLfloat spec[3])
{
    Context *c = g_ctx;
    for (int k = 0; k < 3; k++) {
        prim[k] = m.emission[k] + m.ambient[k] * c->lightModelAmbient[k];
        spec[k] = 0.0f;
    }
    GLfloat V[3] = { eye[0], eye[1], eye[2] };
    if (eye[3] != 0.0f && eye[3] != 1.0f) {
        V[0] /= eye[3]; V[1] /= eye[3]; V[2] /= eye[3];
    }
    for (int i = 0; i < 8; i++) {
        if (!c->lightEnabled[i])
            continue;
        const Light &L = c->lights[i];
        GLfloat VP[3], att = 1.0f, spot = 1.0f;
        if (L.position[3] != 0.0f) {
            for (int k = 0; k < 3; k++)
                VP[k] = L.position[k] / L.position[3] - V[k];
            GLfloat d = fsqrt(dot3(VP, VP));
            normalize3(VP);
            GLfloat den = L.attenuation[0] + L.attenuation[1] * d + L.attenuation[2] * d * d;
            att = den > 0.0f ? 1.0f / den : 1.0f;
        } else {
            VP[0] = L.position[0]; VP[1] = L.position[1]; VP[2] = L.position[2];
            normalize3(VP);
        }
        if (L.spotCutoff != 180.0f) {
            GLfloat sd[3] = { L.spotDirection[0], L.spotDirection[1], L.spotDirection[2] };
            normalize3(sd);
            GLfloat cosang = -dot3(VP, sd);
            GLfloat cutoff = __builtin_cosf(L.spotCutoff * 3.14159265f / 180.0f);
            spot = cosang >= cutoff ? powf_pos(cosang, L.spotExponent) : 0.0f;
        }
        GLfloat ndl = dot3(n, VP);
        GLfloat diff = ndl > 0.0f ? ndl : 0.0f;
        GLfloat sp = 0.0f;
        if (ndl > 0.0f) {
            GLfloat h[3];
            if (c->localViewer) {
                GLfloat e[3] = { -V[0], -V[1], -V[2] };
                normalize3(e);
                h[0] = VP[0] + e[0]; h[1] = VP[1] + e[1]; h[2] = VP[2] + e[2];
            } else {
                h[0] = VP[0]; h[1] = VP[1]; h[2] = VP[2] + 1.0f;
            }
            normalize3(h);
            GLfloat ndh = dot3(n, h);
            sp = ndh > 0.0f ? powf_pos(ndh, m.shininess) : 0.0f;
        }
        GLfloat f = att * spot;
        for (int k = 0; k < 3; k++) {
            prim[k] += f * (m.ambient[k] * L.ambient[k] + diff * m.diffuse[k] * L.diffuse[k]);
            spec[k] += f * sp * m.specular[k] * L.specular[k];
        }
    }
}

bool cpu_prelight_needed()
{
    Context *c = g_ctx;
    if (vp_active())
        return false;                  // a vertex program's outputs are not GL's lighting
    if (c->lighting)
        return true;
    for (int u = 0; u < kMaxUnits; u++)
        if (texgen_active(u))
            return true;
    return false;
}

void cpu_prelight(VertexSnap &v)
{
    Context *c = g_ctx;
    GLfloat obj[4] = { v.pos[0], v.pos[1], v.pos[2], v.pos[3] }, eye[4];
    mat_apply(eye_modelview(), obj, eye);
    GLfloat n[3] = { 0, 0, 1 };
    bool needNormal = c->lighting;
    for (int u = 0; u < kMaxUnits && !needNormal; u++)
        needNormal = texgen_active(u);
    if (needNormal)
        eye_normal(v.normal, n);
    for (int u = 0; u < kMaxUnits; u++) {
        if (texgen_active(u)) {
            GLfloat tc[4];
            unit_texgen(u, v.tex[u], obj, eye, n, true, tc);
            memcpy(v.tex[u], tc, sizeof(tc));
        }
    }
    if (!c->lighting) {
        memcpy(v.backColor, v.color, sizeof(v.backColor));
        memcpy(v.backSecondary, v.secondary, sizeof(v.backSecondary));
        return;
    }
    bool separate = c->colorControl == GL_SEPARATE_SPECULAR_COLOR;
    GLfloat cur[4] = { v.color[0], v.color[1], v.color[2], v.color[3] };
    for (int face = 0; face < 2; face++) {
        // Without two-sided lighting both faces are lit as the front.
        int mf = c->twoSide ? face : 0;
        Material m = face_material(mf, cur);
        GLfloat fn[3] = { n[0], n[1], n[2] };
        if (face && c->twoSide) {
            fn[0] = -fn[0]; fn[1] = -fn[1]; fn[2] = -fn[2];   // the back is lit with -n
        }
        GLfloat prim[3], spec[3];
        light_face(eye, fn, m, prim, spec);
        GLfloat *outP = face ? v.backColor : v.color;
        GLfloat *outS = face ? v.backSecondary : v.secondary;
        for (int k = 0; k < 3; k++) {
            if (separate) {
                outP[k] = clampf(prim[k], 0.0f, 1.0f);
                outS[k] = clampf(spec[k], 0.0f, 1.0f);
            } else {
                outP[k] = clampf(prim[k] + spec[k], 0.0f, 1.0f);
                outS[k] = 0.0f;
            }
        }
        outP[3] = clampf(m.diffuse[3], 0.0f, 1.0f);
        outS[3] = 0.0f;
    }
}

void cpu_window(const CpuVertex &v, GLfloat win[4])
{
    Context *c = g_ctx;
    GLfloat w = v.clip[3];
    GLfloat inv = w != 0.0f ? 1.0f / w : 0.0f;
    GLfloat xn = v.clip[0] * inv, yn = v.clip[1] * inv, zn = v.clip[2] * inv;
    win[0] = (xn + 1.0f) * 0.5f * (GLfloat)c->viewport[2] + (GLfloat)c->viewport[0];
    win[1] = (yn + 1.0f) * 0.5f * (GLfloat)c->viewport[3] + (GLfloat)c->viewport[1];
    win[2] = (zn * (c->depthFar - c->depthNear) + (c->depthFar + c->depthNear)) * 0.5f;
    if (c->depthClamp) {
        // GL_NV_depth_clamp: no near/far clipping; depth clamped to the range.
        GLfloat lo = c->depthNear < c->depthFar ? c->depthNear : c->depthFar;
        GLfloat hi = c->depthNear < c->depthFar ? c->depthFar : c->depthNear;
        win[2] = win[2] < lo ? lo : (win[2] > hi ? hi : win[2]);
    }
    win[3] = w;
}

// Distance of a vertex from clip plane k: 0-5 the view volume
// (x >= -w, x <= w, y..., z...), 6-11 the user clip planes (eye space).
GLfloat cpu_clip_dist(const CpuVertex &v, int k)
{
    const GLfloat *p = v.clip;
    switch (k) {
    case 0: return p[3] + p[0];
    case 1: return p[3] - p[0];
    case 2: return p[3] + p[1];
    case 3: return p[3] - p[1];
    case 4: return p[3] + p[2];
    case 5: return p[3] - p[2];
    }
    const GLfloat *e = g_ctx->clipEq[k - 6];
    return e[0] * v.eye[0] + e[1] * v.eye[1] + e[2] * v.eye[2] + e[3] * v.eye[3];
}

bool cpu_plane_active(int k)
{
    if (k == 4 || k == 5)
        return !g_ctx->depthClamp;   // GL_NV_depth_clamp turns off near/far clipping
    if (k >= 6 && vp_active() && !vp_current_invariant())
        return false;                 // ARB_vertex_program 2.11: ignored for such programs
    return k < 6 || g_ctx->clipPlane[k - 6];
}

void cpu_lerp(CpuVertex &out, const CpuVertex &a, const CpuVertex &b, GLfloat t)
{
    const GLfloat *pa = &a.obj[0], *pb = &b.obj[0];
    GLfloat *po = &out.obj[0];
    const int n = (int)(sizeof(CpuVertex) / sizeof(GLfloat));
    for (int i = 0; i < n; i++)
        po[i] = pa[i] + (pb[i] - pa[i]) * t;
}

} // namespace xgl
