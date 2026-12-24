/*
 * libgl: texture coordinate generation (glTexGen) on the NV2A's texgen unit.
 *
 * The NV2A generates texture coordinates per coordinate, with GL's own modes
 * (its register values are the GL enums: EYE_LINEAR 0x2400, OBJECT_LINEAR,
 * SPHERE_MAP, NORMAL_MAP, REFLECTION_MAP) and GL-style eye and object
 * planes. D3D only reaches it through its camera-space texcoord-index modes
 * (identity planes, all of S/T/R alike), so libgl writes the registers
 * itself. D3D writes NV097_SET_TEXGEN_S/T/R(stage) whenever a stage's
 * D3DTSS_TEXCOORDINDEX is set, which flush_textures does before calling
 * texgen_push_stage, so libgl's values come after D3D's in the push buffer.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

// NV2A methods (nv32.h).
static inline DWORD texgen_s(DWORD stage) { return 0x000003c0 + stage * 16; }
static inline DWORD texgen_plane_s(DWORD stage) { return 0x00000840 + stage * 64; }
static const DWORD kTexgenViewModel = 0x000009cc;   // LOCAL_VIEWER = 0

static bool s_stageTouched[kMaxUnits];

bool texgen_uses_normals(int u)
{
    const TexUnit &t = g_ctx->unit[u];
    for (int k = 0; k < 4; k++)
        if (t.genEnabled[k] && (t.genMode[k] == GL_SPHERE_MAP || t.genMode[k] == GL_NORMAL_MAP ||
                                t.genMode[k] == GL_REFLECTION_MAP))
            return true;
    return false;
}

void texgen_init()
{
    Context *c = g_ctx;
    for (int u = 0; u < kMaxUnits; u++) {
        TexUnit &t = c->unit[u];
        for (int k = 0; k < 4; k++) {
            t.genEnabled[k] = false;
            t.genMode[k] = GL_EYE_LINEAR;
            for (int j = 0; j < 4; j++) {
                float v = (k < 2 && j == k) ? 1.0f : 0.0f;   // S=(1,0,0,0), T=(0,1,0,0), R=Q=0
                t.objectPlane[k][j] = v;
                t.eyePlane[k][j] = v;
            }
        }
    }
    for (int s = 0; s < kMaxUnits; s++)
        s_stageTouched[s] = false;
}

bool texgen_active(int unit)
{
    const TexUnit &t = g_ctx->unit[unit];
    return t.genEnabled[0] || t.genEnabled[1] || t.genEnabled[2] || t.genEnabled[3];
}

static inline DWORD method(DWORD m, DWORD count)
{
    return (count << 18) | m;
}

void texgen_push_stage(int unit, DWORD stage)
{
    if (unit < 0 || !texgen_active(unit)) {
        if (!s_stageTouched[stage])
            return;
        // Back to what D3D expects: Q not generated, identity planes.
        DWORD *p = D3DDevice_BeginPush(2 + 17);
        p[0] = method(texgen_s(stage) + 12, 1);
        p[1] = 0;
        p[2] = method(texgen_plane_s(stage), 16);
        float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        memcpy(p + 3, id, sizeof(id));
        D3DDevice_EndPush(p + 19);
        s_stageTouched[stage] = false;
        return;
    }
    const TexUnit &t = g_ctx->unit[unit];
    DWORD modes[4];
    float planes[16];
    // ARB_matrix_palette: vertices arrive in eye space, so OBJECT_LINEAR
    // coordinates are made on the CPU from the object position (vertex4)
    // and come in as the vertex's own.
    bool palette = cpu_blend_active();
    for (int k = 0; k < 4; k++) {
        modes[k] = t.genEnabled[k] ? t.genMode[k] : 0;   // 0 = DISABLE: the vertex's own coordinate
        if (palette && t.genMode[k] == GL_OBJECT_LINEAR)
            modes[k] = 0;
        const GLfloat *pl = t.genMode[k] == GL_OBJECT_LINEAR ? t.objectPlane[k] : t.eyePlane[k];
        memcpy(planes + 4 * k, pl, 16);
    }
    DWORD *p = D3DDevice_BeginPush(5 + 17 + 2);
    p[0] = method(texgen_s(stage), 4);
    memcpy(p + 1, modes, 16);
    p[5] = method(texgen_plane_s(stage), 16);
    memcpy(p + 6, planes, sizeof(planes));
    p[22] = method(kTexgenViewModel, 1);
    p[23] = 0;      // GL's sphere and reflection maps use the local eye vector
    D3DDevice_EndPush(p + 24);
    s_stageTouched[stage] = true;
}

// A user clip-plane stage: EYE_LINEAR on S, T, R and Q with the clip planes
// (already in eye space) as the eye planes, so each coordinate is a plane
// distance for the stage's CLIPPLANE test.
void texgen_push_clip(DWORD stage, const float planes[16])
{
    DWORD *p = D3DDevice_BeginPush(5 + 17 + 2);
    p[0] = method(texgen_s(stage), 4);
    p[1] = p[2] = p[3] = p[4] = GL_EYE_LINEAR;
    p[5] = method(texgen_plane_s(stage), 16);
    memcpy(p + 6, planes, 64);
    p[22] = method(kTexgenViewModel, 1);
    p[23] = 0;
    D3DDevice_EndPush(p + 24);
    s_stageTouched[stage] = true;
}

// GL stores an eye-space plane as p * M^-1, M = the modelview when it is
// given (glTexGen GL_EYE_PLANE and glClipPlane).
void plane_to_eye(GLfloat out[4], const GLfloat p[4])
{
    Context *c = g_ctx;
    Mat4 inv;
    if (!mat_invert(inv, c->modelview[c->modelviewDepth]))
        mat_identity(inv);
    for (int j = 0; j < 4; j++)
        out[j] = p[0] * inv.m[j * 4 + 0] + p[1] * inv.m[j * 4 + 1] +
                 p[2] * inv.m[j * 4 + 2] + p[3] * inv.m[j * 4 + 3];
}

static int coord_index(GLenum coord)
{
    switch (coord) {
    case GL_S: return 0;
    case GL_T: return 1;
    case GL_R: return 2;
    case GL_Q: return 3;
    }
    return -1;
}

static void texgen(GLenum coord, GLenum pname, const GLfloat *p)
{
    Context *c = g_ctx;
    if (c->inBegin)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    int k = coord_index(coord);
    if (k < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    TexUnit &t = c->unit[c->activeUnit];
    switch (pname) {
    case GL_TEXTURE_GEN_MODE: {
        GLenum m = (GLenum)p[0];
        bool ok = m == GL_OBJECT_LINEAR || m == GL_EYE_LINEAR ||
                  (k < 2 && m == GL_SPHERE_MAP) ||
                  (k < 3 && (m == GL_NORMAL_MAP || m == GL_REFLECTION_MAP));
        if (!ok)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if (t.genMode[k] == m)
            return;                    // as it is: nothing to send again
        t.genMode[k] = m;
        break;
    }
    case GL_OBJECT_PLANE:
        memcpy(t.objectPlane[k], p, 16);
        break;
    case GL_EYE_PLANE:
        plane_to_eye(t.eyePlane[k], p);
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    c->dirty |= DIRTY_TEXTURES;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glTexGenfv(GLenum coord, GLenum pname, const GLfloat *params) { texgen(coord, pname, params); }
void APIENTRY glTexGenf(GLenum coord, GLenum pname, GLfloat param)
{
    GLfloat f[4] = { param, 0, 0, 0 };
    texgen(coord, pname, f);
}
void APIENTRY glTexGeni(GLenum coord, GLenum pname, GLint param) { glTexGenf(coord, pname, (GLfloat)param); }
void APIENTRY glTexGend(GLenum coord, GLenum pname, GLdouble param) { glTexGenf(coord, pname, (GLfloat)param); }
void APIENTRY glTexGeniv(GLenum coord, GLenum pname, const GLint *params)
{
    GLfloat f[4] = { (GLfloat)params[0], 0, 0, 0 };
    if (pname != GL_TEXTURE_GEN_MODE)
        for (int i = 1; i < 4; i++) f[i] = (GLfloat)params[i];
    texgen(coord, pname, f);
}
void APIENTRY glTexGendv(GLenum coord, GLenum pname, const GLdouble *params)
{
    GLfloat f[4] = { (GLfloat)params[0], 0, 0, 0 };
    if (pname != GL_TEXTURE_GEN_MODE)
        for (int i = 1; i < 4; i++) f[i] = (GLfloat)params[i];
    texgen(coord, pname, f);
}

void APIENTRY glClipPlane(GLenum plane, const GLdouble *equation)
{
    CHECK_NOT_IN_BEGIN();
    if (plane < GL_CLIP_PLANE0 || plane > GL_CLIP_PLANE5)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat p[4] = { (GLfloat)equation[0], (GLfloat)equation[1],
                     (GLfloat)equation[2], (GLfloat)equation[3] };
    plane_to_eye(g_ctx->clipEq[plane - GL_CLIP_PLANE0], p);
    g_ctx->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glGetClipPlane(GLenum plane, GLdouble *equation)
{
    CHECK_NOT_IN_BEGIN();
    if (plane < GL_CLIP_PLANE0 || plane > GL_CLIP_PLANE5)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const GLfloat *e = g_ctx->clipEq[plane - GL_CLIP_PLANE0];
    for (int i = 0; i < 4; i++)
        equation[i] = e[i];
}

void APIENTRY glGetTexGenfv(GLenum coord, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    int k = coord_index(coord);
    if (k < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const TexUnit &t = g_ctx->unit[g_ctx->activeUnit];
    switch (pname) {
    case GL_TEXTURE_GEN_MODE: params[0] = (GLfloat)t.genMode[k]; break;
    case GL_OBJECT_PLANE: memcpy(params, t.objectPlane[k], 16); break;
    case GL_EYE_PLANE: memcpy(params, t.eyePlane[k], 16); break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetTexGeniv(GLenum coord, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetTexGenfv(coord, pname, f);
    int n = pname == GL_TEXTURE_GEN_MODE ? 1 : 4;
    for (int i = 0; i < n; i++)
        params[i] = (GLint)f[i];
}

void APIENTRY glGetTexGendv(GLenum coord, GLenum pname, GLdouble *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetTexGenfv(coord, pname, f);
    int n = pname == GL_TEXTURE_GEN_MODE ? 1 : 4;
    for (int i = 0; i < n; i++)
        params[i] = f[i];
}

} // extern "C"
