/*
 * libgl: evaluators (glMap1/2, glMapGrid, glEvalCoord, glEvalPoint,
 * glEvalMesh) -- GL 1.5 section 5.1.
 *
 * Evaluators turn Bezier control points into vertices, colours, normals and
 * texture coordinates. The NV2A has no evaluator, so libgl evaluates the
 * Bernstein polynomials on the CPU (de Casteljau) and feeds the results to
 * the ordinary vertex path. As GL says, the evaluated attributes are used
 * for the vertex but do not change the current values.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

static const int kMaxEvalOrder = 30;          // GL_MAX_EVAL_ORDER
// COLOR_4, INDEX, NORMAL, TEX1-4, VERTEX_3, VERTEX_4, then NV_vertex_program's
// MAP1/2_VERTEX_ATTRIB0..15_4_NV (four components each).
static const int kMaps = 25;
static const int kComps[kMaps] = { 4, 1, 3, 1, 2, 3, 4, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 };
enum { M_COLOR, M_INDEX, M_NORMAL, M_TEX1, M_TEX2, M_TEX3, M_TEX4, M_VERTEX3, M_VERTEX4, M_ATTRIB0 };

struct Map1 {
    GLfloat u1, u2;
    int order;
    GLfloat *points;                  // order * comps
};

struct Map2 {
    GLfloat u1, u2, v1, v2;
    int uorder, vorder;
    GLfloat *points;                  // uorder * vorder * comps, u fastest
};

struct EvalState {
    Map1 map1[kMaps];
    Map2 map2[kMaps];
    bool enabled1[kMaps], enabled2[kMaps];
    GLint grid1n;
    GLfloat grid1u1, grid1u2;
    GLint grid2un, grid2vn;
    GLfloat grid2u1, grid2u2, grid2v1, grid2v2;
};

static EvalState *E() { return g_ctx->eval; }

static const GLfloat kDefaults[kMaps][4] = {
    { 1, 1, 1, 1 }, { 1, 0, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
    { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
    { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
    { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
    { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 },
};

void eval_init()
{
    Context *c = g_ctx;
    EvalState *e = (EvalState *)calloc(1, sizeof(EvalState));
    c->eval = e;
    if (!e)
        return;
    for (int m = 0; m < kMaps; m++) {
        e->map1[m].u1 = 0; e->map1[m].u2 = 1; e->map1[m].order = 1;
        e->map1[m].points = (GLfloat *)malloc(sizeof(GLfloat) * 4);
        if (e->map1[m].points)
            memcpy(e->map1[m].points, kDefaults[m], sizeof(GLfloat) * kComps[m]);
        e->map2[m].u1 = 0; e->map2[m].u2 = 1; e->map2[m].v1 = 0; e->map2[m].v2 = 1;
        e->map2[m].uorder = e->map2[m].vorder = 1;
        e->map2[m].points = (GLfloat *)malloc(sizeof(GLfloat) * 4);
        if (e->map2[m].points)
            memcpy(e->map2[m].points, kDefaults[m], sizeof(GLfloat) * kComps[m]);
    }
    e->grid1n = 1; e->grid1u1 = 0; e->grid1u2 = 1;
    e->grid2un = e->grid2vn = 1;
    e->grid2u1 = 0; e->grid2u2 = 1; e->grid2v1 = 0; e->grid2v2 = 1;
}

void eval_shutdown()
{
    Context *c = g_ctx;
    EvalState *e = c->eval;
    if (!e)
        return;
    for (int m = 0; m < kMaps; m++) {
        free(e->map1[m].points);
        free(e->map2[m].points);
    }
    free(e);
    c->eval = nullptr;
}

static int map1_index(GLenum t)
{
    if (t >= GL_MAP1_COLOR_4 && t <= GL_MAP1_VERTEX_4) return (int)(t - GL_MAP1_COLOR_4);
    if (t >= GL_MAP1_VERTEX_ATTRIB0_4_NV && t <= GL_MAP1_VERTEX_ATTRIB15_4_NV)
        return M_ATTRIB0 + (int)(t - GL_MAP1_VERTEX_ATTRIB0_4_NV);
    return -1;
}
static int map2_index(GLenum t)
{
    if (t >= GL_MAP2_COLOR_4 && t <= GL_MAP2_VERTEX_4) return (int)(t - GL_MAP2_COLOR_4);
    if (t >= GL_MAP2_VERTEX_ATTRIB0_4_NV && t <= GL_MAP2_VERTEX_ATTRIB15_4_NV)
        return M_ATTRIB0 + (int)(t - GL_MAP2_VERTEX_ATTRIB0_4_NV);
    return -1;
}

// NV_vertex_program (Evaluators): with vertex program mode on, an enabled
// attribute map is used instead of the conventional map its attribute
// aliases (1 weight, 2 normal, 3 colour, 8+ texture coordinates, 0 the
// vertex); the attribute 0 map makes the vertex.
static bool attrib_maps_on() { return g_ctx->vertexProgram; }
static int conventional_alias(int m)
{
    switch (m) {
    case M_NORMAL: return 2;
    case M_COLOR: return 3;
    case M_TEX1: case M_TEX2: case M_TEX3: case M_TEX4: return 8;
    case M_VERTEX3: case M_VERTEX4: return 0;
    }
    return -1;
}

bool eval_set_enable(GLenum cap, bool on)
{
    EvalState *e = E();
    int m;
    if ((m = map1_index(cap)) >= 0) { if (e) e->enabled1[m] = on; return true; }
    if ((m = map2_index(cap)) >= 0) { if (e) e->enabled2[m] = on; return true; }
    return false;
}

bool eval_is_enabled(GLenum cap)
{
    EvalState *e = E();
    int m;
    if (!e)
        return false;
    if ((m = map1_index(cap)) >= 0) return e->enabled1[m];
    if ((m = map2_index(cap)) >= 0) return e->enabled2[m];
    return false;
}

bool eval_get(GLenum pname, GLfloat *out, int *count)
{
    EvalState *e = E();
    if (!e)
        return false;
    switch (pname) {
    case GL_MAP1_GRID_DOMAIN: out[0] = e->grid1u1; out[1] = e->grid1u2; *count = 2; return true;
    case GL_MAP1_GRID_SEGMENTS: out[0] = (GLfloat)e->grid1n; *count = 1; return true;
    case GL_MAP2_GRID_DOMAIN:
        out[0] = e->grid2u1; out[1] = e->grid2u2; out[2] = e->grid2v1; out[3] = e->grid2v2;
        *count = 4;
        return true;
    case GL_MAP2_GRID_SEGMENTS: out[0] = (GLfloat)e->grid2un; out[1] = (GLfloat)e->grid2vn; *count = 2; return true;
    case GL_MAX_EVAL_ORDER: out[0] = (GLfloat)kMaxEvalOrder; *count = 1; return true;
    }
    int m;
    if ((m = map1_index(pname)) >= 0) { out[0] = e->enabled1[m] ? 1.0f : 0.0f; *count = 1; return true; }
    if ((m = map2_index(pname)) >= 0) { out[0] = e->enabled2[m] ? 1.0f : 0.0f; *count = 1; return true; }
    return false;
}

void eval_save_attrib(EvalAttrib &a)
{
    EvalState *e = E();
    memset(&a, 0, sizeof(a));
    if (!e)
        return;
    memcpy(a.enabled1, e->enabled1, sizeof(a.enabled1));
    memcpy(a.enabled2, e->enabled2, sizeof(a.enabled2));
    a.grid1n = e->grid1n; a.grid1[0] = e->grid1u1; a.grid1[1] = e->grid1u2;
    a.grid2un = e->grid2un; a.grid2vn = e->grid2vn;
    a.grid2[0] = e->grid2u1; a.grid2[1] = e->grid2u2; a.grid2[2] = e->grid2v1; a.grid2[3] = e->grid2v2;
}

void eval_restore_attrib(const EvalAttrib &a)
{
    EvalState *e = E();
    if (!e)
        return;
    memcpy(e->enabled1, a.enabled1, sizeof(a.enabled1));
    memcpy(e->enabled2, a.enabled2, sizeof(a.enabled2));
    e->grid1n = a.grid1n; e->grid1u1 = a.grid1[0]; e->grid1u2 = a.grid1[1];
    e->grid2un = a.grid2un; e->grid2vn = a.grid2vn;
    e->grid2u1 = a.grid2[0]; e->grid2u2 = a.grid2[1]; e->grid2v1 = a.grid2[2]; e->grid2v2 = a.grid2[3];
}

// de Casteljau on `order` points of `comps` floats spaced `stride` apart.
// Also returns the derivative with respect to t when `deriv` is given.
static void casteljau(const GLfloat *pts, int order, int stride, int comps, GLfloat t,
                      GLfloat *out, GLfloat *deriv)
{
    GLfloat tmp[kMaxEvalOrder][4];
    for (int i = 0; i < order; i++)
        for (int k = 0; k < comps; k++)
            tmp[i][k] = pts[i * stride + k];
    if (order == 1) {
        memcpy(out, tmp[0], sizeof(GLfloat) * comps);
        if (deriv)
            for (int k = 0; k < comps; k++) deriv[k] = 0.0f;
        return;
    }
    for (int level = order - 1; level >= 1; level--) {
        if (level == 1 && deriv)
            for (int k = 0; k < comps; k++)
                deriv[k] = (GLfloat)(order - 1) * (tmp[1][k] - tmp[0][k]);
        for (int i = 0; i < level; i++)
            for (int k = 0; k < comps; k++)
                tmp[i][k] = tmp[i][k] + (tmp[i + 1][k] - tmp[i][k]) * t;
    }
    memcpy(out, tmp[0], sizeof(GLfloat) * comps);
}

static void eval1(int m, GLfloat u, GLfloat *out)
{
    const Map1 &mp = E()->map1[m];
    GLfloat t = mp.u2 != mp.u1 ? (u - mp.u1) / (mp.u2 - mp.u1) : 0.0f;
    casteljau(mp.points, mp.order, kComps[m], kComps[m], t, out, nullptr);
}

// Bivariate: first along u for each v row, then along v. With `du`/`dv`,
// the partial derivatives with respect to u and v.
static void eval2(int m, GLfloat u, GLfloat v, GLfloat *out, GLfloat *du, GLfloat *dv)
{
    const Map2 &mp = E()->map2[m];
    int k = kComps[m];
    GLfloat s = mp.u2 != mp.u1 ? (u - mp.u1) / (mp.u2 - mp.u1) : 0.0f;
    GLfloat t = mp.v2 != mp.v1 ? (v - mp.v1) / (mp.v2 - mp.v1) : 0.0f;
    GLfloat rows[kMaxEvalOrder][4], drows[kMaxEvalOrder][4];
    for (int j = 0; j < mp.vorder; j++)
        casteljau(mp.points + (size_t)j * mp.uorder * k, mp.uorder, k, k, s, rows[j],
                  du ? drows[j] : nullptr);
    casteljau(&rows[0][0], mp.vorder, 4, k, t, out, dv);
    if (du) {
        GLfloat tmp[4];
        casteljau(&drows[0][0], mp.vorder, 4, k, t, du, nullptr);
        (void)tmp;
        GLfloat su = mp.u2 != mp.u1 ? 1.0f / (mp.u2 - mp.u1) : 0.0f;
        for (int i = 0; i < k; i++) du[i] *= su;
    }
    if (dv) {
        GLfloat sv = mp.v2 != mp.v1 ? 1.0f / (mp.v2 - mp.v1) : 0.0f;
        for (int i = 0; i < k; i++) dv[i] *= sv;
    }
}

// Applies the evaluated attributes for one vertex, issues it, and puts the
// current values back.
struct Saved {
    GLfloat color[4], normal[3], tex[4], index;
};

static void save_current(Saved &s)
{
    Context *c = g_ctx;
    memcpy(s.color, c->color, sizeof(s.color));
    memcpy(s.normal, c->normal, sizeof(s.normal));
    memcpy(s.tex, c->unit[0].current, sizeof(s.tex));
    s.index = c->currentIndex;
}

static void restore_current(const Saved &s, bool color, bool normal, bool tex)
{
    if (color) glColor4fv(s.color);
    if (normal) glNormal3fv(s.normal);
    if (tex) glMultiTexCoord4fv(GL_TEXTURE0, s.tex);
    g_ctx->currentIndex = s.index;
}

static void issue_tex(int m, const GLfloat *v)
{
    GLfloat t[4] = { 0, 0, 0, 1 };
    for (int k = 0; k < kComps[m]; k++) t[k] = v[k];
    glMultiTexCoord4fv(GL_TEXTURE0, t);
}

static void eval_coord1(GLfloat u)
{
    EvalState *e = E();
    if (!e)
        return;
    Saved s;
    save_current(s);
    bool col = false, nor = false, tex = false;
    GLfloat v[4];
    bool am = attrib_maps_on();
    auto overridden = [&](int m) {
        int a = conventional_alias(m);
        return am && a >= 0 && e->enabled1[M_ATTRIB0 + a];
    };
    if (e->enabled1[M_INDEX]) { eval1(M_INDEX, u, v); g_ctx->currentIndex = v[0]; }
    if (e->enabled1[M_COLOR] && !overridden(M_COLOR)) { eval1(M_COLOR, u, v); glColor4fv(v); col = true; }
    if (e->enabled1[M_NORMAL] && !overridden(M_NORMAL)) { eval1(M_NORMAL, u, v); glNormal3fv(v); nor = true; }
    for (int m = M_TEX4; m >= M_TEX1; m--) {
        if (e->enabled1[m] && !overridden(m)) { eval1(m, u, v); issue_tex(m, v); tex = true; break; }
    }
    GLfloat saved[16][4];
    if (am) {
        memcpy(saved, g_ctx->vattrib, sizeof(saved));
        for (int a = 1; a < 16; a++)
            if (e->enabled1[M_ATTRIB0 + a]) {
                eval1(M_ATTRIB0 + a, u, v);
                glVertexAttrib4fvNV((GLuint)a, v);
                col = col || a == 3; nor = nor || a == 2; tex = tex || a == 8;
            }
    }
    if (am && e->enabled1[M_ATTRIB0]) {
        eval1(M_ATTRIB0, u, v);
        glVertexAttrib4fvNV(0, v);            // provokes the vertex
    } else if (e->enabled1[M_VERTEX4]) {
        eval1(M_VERTEX4, u, v);
        glVertex4fv(v);
    } else if (e->enabled1[M_VERTEX3]) {
        eval1(M_VERTEX3, u, v);
        glVertex3fv(v);
    }
    if (am)
        memcpy(g_ctx->vattrib, saved, sizeof(saved));
    restore_current(s, col, nor, tex);
}

static void eval_coord2(GLfloat u, GLfloat w)
{
    EvalState *e = E();
    if (!e)
        return;
    Context *c = g_ctx;
    Saved s;
    save_current(s);
    bool col = false, nor = false, tex = false;
    GLfloat v[4];
    if (e->enabled2[M_INDEX]) { eval2(M_INDEX, u, w, v, nullptr, nullptr); c->currentIndex = v[0]; }
    if (e->enabled2[M_COLOR]) { eval2(M_COLOR, u, w, v, nullptr, nullptr); glColor4fv(v); col = true; }
    for (int m = M_TEX4; m >= M_TEX1; m--) {
        if (e->enabled2[m]) { eval2(m, u, w, v, nullptr, nullptr); issue_tex(m, v); tex = true; break; }
    }
    int vm = e->enabled2[M_VERTEX4] ? M_VERTEX4 : (e->enabled2[M_VERTEX3] ? M_VERTEX3 : -1);
    GLfloat pos[4] = { 0, 0, 0, 1 }, du[4] = { 0, 0, 0, 0 }, dv[4] = { 0, 0, 0, 0 };
    if (vm >= 0)
        eval2(vm, u, w, pos, c->autoNormal ? du : nullptr, c->autoNormal ? dv : nullptr);
    if (vm >= 0 && c->autoNormal) {
        // n = dP/du x dP/dv; for 4-component vertices the partials of the
        // projected point (x/w, y/w, z/w).
        GLfloat a[3], b[3];
        if (vm == M_VERTEX4 && pos[3] != 0.0f) {
            GLfloat w2 = pos[3] * pos[3];
            for (int k = 0; k < 3; k++) {
                a[k] = (du[k] * pos[3] - pos[k] * du[3]) / w2;
                b[k] = (dv[k] * pos[3] - pos[k] * dv[3]) / w2;
            }
        } else {
            for (int k = 0; k < 3; k++) { a[k] = du[k]; b[k] = dv[k]; }
        }
        GLfloat n[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
        glNormal3fv(n);
        nor = true;
    } else if (e->enabled2[M_NORMAL]) {
        eval2(M_NORMAL, u, w, v, nullptr, nullptr);
        glNormal3fv(v);
        nor = true;
    }
    bool am = attrib_maps_on();
    GLfloat saved[16][4];
    if (am) {
        memcpy(saved, c->vattrib, sizeof(saved));
        for (int a = 1; a < 16; a++)
            if (e->enabled2[M_ATTRIB0 + a]) {
                eval2(M_ATTRIB0 + a, u, w, v, nullptr, nullptr);
                glVertexAttrib4fvNV((GLuint)a, v);
                col = col || a == 3; nor = nor || a == 2; tex = tex || a == 8;
            }
    }
    if (am && e->enabled2[M_ATTRIB0]) {
        eval2(M_ATTRIB0, u, w, v, nullptr, nullptr);
        glVertexAttrib4fvNV(0, v);            // provokes the vertex
    } else if (vm == M_VERTEX4) {
        glVertex4fv(pos);
    } else if (vm == M_VERTEX3) {
        glVertex3fv(pos);
    }
    if (am)
        memcpy(c->vattrib, saved, sizeof(saved));
    restore_current(s, col, nor, tex);
}

static GLfloat grid_u1(int i) {
    EvalState *e = E();
    return i == e->grid1n ? e->grid1u2 : e->grid1u1 + (GLfloat)i * (e->grid1u2 - e->grid1u1) / (GLfloat)e->grid1n;
}
static GLfloat grid_u2(int i) {
    EvalState *e = E();
    return i == e->grid2un ? e->grid2u2 : e->grid2u1 + (GLfloat)i * (e->grid2u2 - e->grid2u1) / (GLfloat)e->grid2un;
}
static GLfloat grid_v2(int j) {
    EvalState *e = E();
    return j == e->grid2vn ? e->grid2v2 : e->grid2v1 + (GLfloat)j * (e->grid2v2 - e->grid2v1) / (GLfloat)e->grid2vn;
}

template <typename T>
static void map1(GLenum target, T u1, T u2, GLint stride, GLint order, const T *points)
{
    CHECK_NOT_IN_BEGIN();
    int m = map1_index(target);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (u1 == u2 || stride < kComps[m] || order < 1 || order > kMaxEvalOrder)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    EvalState *e = E();
    if (!e)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    GLfloat *p = (GLfloat *)malloc(sizeof(GLfloat) * (size_t)order * kComps[m]);
    if (!p)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (int i = 0; i < order; i++)
        for (int k = 0; k < kComps[m]; k++)
            p[i * kComps[m] + k] = (GLfloat)points[i * stride + k];
    Map1 &mp = e->map1[m];
    free(mp.points);
    mp.points = p;
    mp.order = order;
    mp.u1 = (GLfloat)u1;
    mp.u2 = (GLfloat)u2;
}

template <typename T>
static void map2(GLenum target, T u1, T u2, GLint ustride, GLint uorder, T v1, T v2, GLint vstride,
                 GLint vorder, const T *points)
{
    CHECK_NOT_IN_BEGIN();
    int m = map2_index(target);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (u1 == u2 || v1 == v2 || ustride < kComps[m] || vstride < kComps[m] ||
        uorder < 1 || uorder > kMaxEvalOrder || vorder < 1 || vorder > kMaxEvalOrder)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    EvalState *e = E();
    if (!e)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    int k = kComps[m];
    GLfloat *p = (GLfloat *)malloc(sizeof(GLfloat) * (size_t)uorder * vorder * k);
    if (!p)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (int j = 0; j < vorder; j++)
        for (int i = 0; i < uorder; i++)
            for (int c = 0; c < k; c++)
                p[((size_t)j * uorder + i) * k + c] = (GLfloat)points[i * ustride + j * vstride + c];
    Map2 &mp = e->map2[m];
    free(mp.points);
    mp.points = p;
    mp.uorder = uorder;
    mp.vorder = vorder;
    mp.u1 = (GLfloat)u1; mp.u2 = (GLfloat)u2;
    mp.v1 = (GLfloat)v1; mp.v2 = (GLfloat)v2;
}

template <typename T>
static void get_map(GLenum target, GLenum query, T *v)
{
    CHECK_NOT_IN_BEGIN();
    EvalState *e = E();
    if (!e)
        return;
    int m;
    if ((m = map1_index(target)) >= 0) {
        const Map1 &mp = e->map1[m];
        switch (query) {
        case GL_COEFF:
            for (int i = 0; i < mp.order * kComps[m]; i++) v[i] = (T)mp.points[i];
            return;
        case GL_ORDER: v[0] = (T)mp.order; return;
        case GL_DOMAIN: v[0] = (T)mp.u1; v[1] = (T)mp.u2; return;
        }
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    if ((m = map2_index(target)) >= 0) {
        const Map2 &mp = e->map2[m];
        switch (query) {
        case GL_COEFF:
            for (int i = 0; i < mp.uorder * mp.vorder * kComps[m]; i++) v[i] = (T)mp.points[i];
            return;
        case GL_ORDER: v[0] = (T)mp.uorder; v[1] = (T)mp.vorder; return;
        case GL_DOMAIN: v[0] = (T)mp.u1; v[1] = (T)mp.u2; v[2] = (T)mp.v1; v[3] = (T)mp.v2; return;
        }
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    set_error(GL_INVALID_ENUM);
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glMap1f(GLenum t, GLfloat u1, GLfloat u2, GLint s, GLint o, const GLfloat *p) { map1(t, u1, u2, s, o, p); }
void APIENTRY glMap1d(GLenum t, GLdouble u1, GLdouble u2, GLint s, GLint o, const GLdouble *p) { map1(t, u1, u2, s, o, p); }
void APIENTRY glMap2f(GLenum t, GLfloat u1, GLfloat u2, GLint us, GLint uo, GLfloat v1, GLfloat v2,
                      GLint vs, GLint vo, const GLfloat *p) { map2(t, u1, u2, us, uo, v1, v2, vs, vo, p); }
void APIENTRY glMap2d(GLenum t, GLdouble u1, GLdouble u2, GLint us, GLint uo, GLdouble v1, GLdouble v2,
                      GLint vs, GLint vo, const GLdouble *p) { map2(t, u1, u2, us, uo, v1, v2, vs, vo, p); }

void APIENTRY glGetMapfv(GLenum t, GLenum q, GLfloat *v) { get_map(t, q, v); }
void APIENTRY glGetMapdv(GLenum t, GLenum q, GLdouble *v) { get_map(t, q, v); }
void APIENTRY glGetMapiv(GLenum t, GLenum q, GLint *v)
{
    // Integer queries round the floating values.
    GLfloat f[kMaxEvalOrder * kMaxEvalOrder * 4];
    EvalState *e = E();
    int m1 = map1_index(t), m2 = map2_index(t);
    get_map(t, q, f);
    if (!e || (m1 < 0 && m2 < 0))
        return;
    int n = 0;
    if (q == GL_COEFF)
        n = m1 >= 0 ? e->map1[m1].order * kComps[m1] : e->map2[m2].uorder * e->map2[m2].vorder * kComps[m2];
    else if (q == GL_ORDER)
        n = m1 >= 0 ? 1 : 2;
    else if (q == GL_DOMAIN)
        n = m1 >= 0 ? 2 : 4;
    for (int i = 0; i < n; i++)
        v[i] = (GLint)(f[i] + (f[i] >= 0 ? 0.5f : -0.5f));
}

void APIENTRY glMapGrid1f(GLint un, GLfloat u1, GLfloat u2)
{
    CHECK_NOT_IN_BEGIN();
    if (un <= 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    EvalState *e = E();
    if (!e) return;
    e->grid1n = un; e->grid1u1 = u1; e->grid1u2 = u2;
}
void APIENTRY glMapGrid1d(GLint un, GLdouble u1, GLdouble u2) { glMapGrid1f(un, (GLfloat)u1, (GLfloat)u2); }

void APIENTRY glMapGrid2f(GLint un, GLfloat u1, GLfloat u2, GLint vn, GLfloat v1, GLfloat v2)
{
    CHECK_NOT_IN_BEGIN();
    if (un <= 0 || vn <= 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    EvalState *e = E();
    if (!e) return;
    e->grid2un = un; e->grid2u1 = u1; e->grid2u2 = u2;
    e->grid2vn = vn; e->grid2v1 = v1; e->grid2v2 = v2;
}
void APIENTRY glMapGrid2d(GLint un, GLdouble u1, GLdouble u2, GLint vn, GLdouble v1, GLdouble v2)
{
    glMapGrid2f(un, (GLfloat)u1, (GLfloat)u2, vn, (GLfloat)v1, (GLfloat)v2);
}

void APIENTRY glEvalCoord1f(GLfloat u) { eval_coord1(u); }
void APIENTRY glEvalCoord1d(GLdouble u) { eval_coord1((GLfloat)u); }
void APIENTRY glEvalCoord1fv(const GLfloat *u) { eval_coord1(u[0]); }
void APIENTRY glEvalCoord1dv(const GLdouble *u) { eval_coord1((GLfloat)u[0]); }
void APIENTRY glEvalCoord2f(GLfloat u, GLfloat v) { eval_coord2(u, v); }
void APIENTRY glEvalCoord2d(GLdouble u, GLdouble v) { eval_coord2((GLfloat)u, (GLfloat)v); }
void APIENTRY glEvalCoord2fv(const GLfloat *u) { eval_coord2(u[0], u[1]); }
void APIENTRY glEvalCoord2dv(const GLdouble *u) { eval_coord2((GLfloat)u[0], (GLfloat)u[1]); }

void APIENTRY glEvalPoint1(GLint i)
{
    if (!E()) return;
    eval_coord1(grid_u1(i));
}

void APIENTRY glEvalPoint2(GLint i, GLint j)
{
    if (!E()) return;
    eval_coord2(grid_u2(i), grid_v2(j));
}

void APIENTRY glEvalMesh1(GLenum mode, GLint i1, GLint i2)
{
    CHECK_NOT_IN_BEGIN();
    GLenum prim;
    switch (mode) {
    case GL_POINT: prim = GL_POINTS; break;
    case GL_LINE:  prim = GL_LINE_STRIP; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    if (!E() || i2 < i1)
        return;
    glBegin(prim);
    for (GLint i = i1; i <= i2; i++)
        eval_coord1(grid_u1(i));
    glEnd();
}

void APIENTRY glEvalMesh2(GLenum mode, GLint i1, GLint i2, GLint j1, GLint j2)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_POINT && mode != GL_LINE && mode != GL_FILL)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!E() || i2 < i1 || j2 < j1)
        return;
    switch (mode) {
    case GL_POINT:
        glBegin(GL_POINTS);
        for (GLint j = j1; j <= j2; j++)
            for (GLint i = i1; i <= i2; i++)
                eval_coord2(grid_u2(i), grid_v2(j));
        glEnd();
        break;
    case GL_LINE:
        for (GLint j = j1; j <= j2; j++) {
            glBegin(GL_LINE_STRIP);
            for (GLint i = i1; i <= i2; i++)
                eval_coord2(grid_u2(i), grid_v2(j));
            glEnd();
        }
        for (GLint i = i1; i <= i2; i++) {
            glBegin(GL_LINE_STRIP);
            for (GLint j = j1; j <= j2; j++)
                eval_coord2(grid_u2(i), grid_v2(j));
            glEnd();
        }
        break;
    default:
        for (GLint j = j1; j < j2; j++) {
            glBegin(GL_QUAD_STRIP);
            for (GLint i = i1; i <= i2; i++) {
                eval_coord2(grid_u2(i), grid_v2(j));
                eval_coord2(grid_u2(i), grid_v2(j + 1));
            }
            glEnd();
        }
        break;
    }
}

} // extern "C"
