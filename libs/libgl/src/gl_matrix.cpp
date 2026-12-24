/*
 * libgl: matrix stacks and their hand-off to the D3D fixed-function pipeline.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

bool viewport_fold(float *sx, float *sy, float *tx, float *ty);   // gl_state.cpp

void mat_identity(Mat4 &r)
{
    memset(r.m, 0, sizeof(r.m));
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
}

bool mat_is_identity(const Mat4 &a)
{
    for (int i = 0; i < 16; i++) {
        float want = (i % 5 == 0) ? 1.0f : 0.0f;
        if (a.m[i] != want)
            return false;
    }
    return true;
}

void mat_mul(Mat4 &r, const Mat4 &a, const Mat4 &b)
{
    Mat4 t;
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            t.m[col * 4 + row] =
                a.m[0 * 4 + row] * b.m[col * 4 + 0] +
                a.m[1 * 4 + row] * b.m[col * 4 + 1] +
                a.m[2 * 4 + row] * b.m[col * 4 + 2] +
                a.m[3 * 4 + row] * b.m[col * 4 + 3];
        }
    }
    r = t;
}

bool mat_invert(Mat4 &r, const Mat4 &a)
{
    // Gauss-Jordan with partial pivoting on [a | I], column-major storage.
    float m[4][8];
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 4; col++) {
            m[row][col] = a.m[col * 4 + row];
            m[row][col + 4] = row == col ? 1.0f : 0.0f;
        }
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int row = col + 1; row < 4; row++)
            if (__builtin_fabsf(m[row][col]) > __builtin_fabsf(m[piv][col]))
                piv = row;
        if (m[piv][col] == 0.0f)
            return false;
        if (piv != col)
            for (int k = 0; k < 8; k++) {
                float t = m[col][k]; m[col][k] = m[piv][k]; m[piv][k] = t;
            }
        float inv = 1.0f / m[col][col];
        for (int k = 0; k < 8; k++)
            m[col][k] *= inv;
        for (int row = 0; row < 4; row++) {
            if (row == col)
                continue;
            float f = m[row][col];
            for (int k = 0; k < 8; k++)
                m[row][k] -= f * m[col][k];
        }
    }
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 4; col++)
            r.m[col * 4 + row] = m[row][col + 4];
    return true;
}

void matrix_init()
{
    Context *c = g_ctx;
    c->matrixMode = GL_MODELVIEW;
    mat_identity(c->modelview[0]);
    mat_identity(c->projection[0]);
    c->modelviewDepth = 0;
    for (int i = 0; i < 3; i++) {
        mat_identity(c->mvBlend[i][0]);
        c->mvBlendDepth[i] = 0;
    }
    c->weight[0] = 1.0f;
    for (int i = 0; i < kPaletteMatrices; i++)
        mat_identity(c->palette[i]);
    c->projectionDepth = 0;
    for (int u = 0; u < kMaxUnits; u++) {
        mat_identity(c->unit[u].stack[0]);
        c->unit[u].depth = 0;
    }
}

// Vertex blending without a vertex program: ARB_vertex_blend (several
// units, or one with a free weight), EXT_vertex_weighting, ARB_matrix_palette.
bool blend_on()
{
    const Context *c = g_ctx;
    if (vp_active())
        return false;
    if (c->vertexBlend)
        return c->matrixPalette || c->activeUnits > 1 || !c->weightSumUnity;
    return c->vertexWeighting;
}

// Blended on the CPU at glVertex (cpu_blend), the vertices then drawn in eye
// space through an identity modelview: always for a matrix palette, and for
// a primitive assembled on the CPU (feedback, selection, CPU clipping,
// stipple: they see eye positions). Otherwise the NV2A blends.
bool cpu_blend_active()
{
    const Context *c = g_ctx;
    if (!blend_on())
        return false;
    if (c->vertexBlend && c->matrixPalette)
        return true;
    return c->cpuBlendPrim;
}

const Mat4 &eye_modelview()
{
    static Mat4 id;
    static bool init = false;
    if (!init) {
        mat_identity(id);
        init = true;
    }
    const Context *c = g_ctx;
    return cpu_blend_active() ? id : c->modelview[c->modelviewDepth];
}

// eye = sum w_i M_i v, normal = sum w_i M_i^-T n. ARB_matrix_palette: M_i
// the palette matrix of unit i's index; ARB_vertex_blend: MODELVIEWi; both
// over ACTIVE_VERTEX_UNITS units, the last weight 1 - the others with
// WEIGHT_SUM_UNITY. EXT_vertex_weighting: MODELVIEW0 * w + MODELVIEW1 * (1 - w).
void cpu_blend(GLfloat x, GLfloat y, GLfloat z, GLfloat w, const GLfloat *n, GLfloat eye[4], GLfloat en[3])
{
    Context *c = g_ctx;
    bool palette = c->vertexBlend && c->matrixPalette;
    int units = c->vertexBlend ? (c->activeUnits ? c->activeUnits : 1) : 2;
    GLfloat wt[4], sum = 0.0f;
    if (c->vertexBlend) {
        for (int i = 0; i < units; i++) {
            wt[i] = c->weight[i];
            if (i < units - 1)
                sum += wt[i];
        }
        if (c->weightSumUnity)
            wt[units - 1] = 1.0f - sum;
    } else {
        wt[0] = c->weight[0];
        wt[1] = 1.0f - c->weight[0];
    }
    // Inverses of the modelviews, kept while the matrices stay the same.
    static Mat4 s_src[4], s_invT[4];
    static bool s_have[4];
    eye[0] = eye[1] = eye[2] = eye[3] = 0.0f;
    en[0] = en[1] = en[2] = 0.0f;
    const GLfloat v[4] = { x, y, z, w };
    for (int i = 0; i < units; i++) {
        const Mat4 *m;
        const Mat4 *invT;
        if (palette) {
            GLuint k = c->matrixIndex[i] < (GLuint)kPaletteMatrices ? c->matrixIndex[i] : kPaletteMatrices - 1;
            m = &c->palette[k];
            if (c->paletteInvGen[k] != c->paletteGen + 1) {
                Mat4 inv;
                if (!mat_invert(inv, *m))
                    mat_identity(inv);
                c->paletteInvT[k] = inv;      // used transposed below
                c->paletteInvGen[k] = c->paletteGen + 1;
            }
            invT = &c->paletteInvT[k];
        } else {
            m = i == 0 ? &c->modelview[c->modelviewDepth] : &c->mvBlend[i - 1][c->mvBlendDepth[i - 1]];
            if (!s_have[i] || memcmp(&s_src[i], m, sizeof(Mat4)) != 0) {
                if (!mat_invert(s_invT[i], *m))
                    mat_identity(s_invT[i]);
                s_src[i] = *m;
                s_have[i] = true;
            }
            invT = &s_invT[i];
        }
        GLfloat e[4];
        for (int j = 0; j < 4; j++)
            e[j] = m->m[j] * v[0] + m->m[4 + j] * v[1] + m->m[8 + j] * v[2] + m->m[12 + j] * v[3];
        for (int j = 0; j < 4; j++)
            eye[j] += wt[i] * e[j];
        for (int j = 0; j < 3; j++)
            en[j] += wt[i] * (n[0] * invT->m[j * 4 + 0] + n[1] * invT->m[j * 4 + 1] + n[2] * invT->m[j * 4 + 2]);
    }
}

Mat4 &current_matrix()
{
    Context *c = g_ctx;
    switch (c->matrixMode) {
    case GL_MATRIX_PALETTE_ARB: return c->palette[c->currentPalette];
    case GL_COLOR: return c->img.colorMatrix[c->img.colorMatrixDepth];   // ARB_imaging
    case GL_PROJECTION: return c->projection[c->projectionDepth];
    case GL_TEXTURE:    return c->unit[c->activeUnit].stack[c->unit[c->activeUnit].depth];
    case GL_MODELVIEW:  return c->modelview[c->modelviewDepth];
    case GL_MODELVIEW1_ARB: case GL_MODELVIEW2_ARB: case GL_MODELVIEW3_ARB: {   // ARB_vertex_blend
        int i = (c->matrixMode == GL_MODELVIEW1_ARB ? 0 : c->matrixMode == GL_MODELVIEW2_ARB ? 1 : 2);
        return c->mvBlend[i][c->mvBlendDepth[i]];
    }
    default: {                        // GL_MATRIXi_ARB (vertex program matrices)
        int i = (int)(c->matrixMode - GL_MATRIX0_ARB);
        return c->progMatrix[i][c->progMatrixDepth[i]];
    }
    }
}

static void mark_current_dirty()
{
    Context *c = g_ctx;
    switch (c->matrixMode) {
    case GL_PROJECTION: c->dirty |= DIRTY_PROJECTION; break;
    case GL_TEXTURE:    c->dirty |= DIRTY_TEXTURES; break;
    case GL_MATRIX_PALETTE_ARB: c->paletteGen += 2; break;   // cached inverses go stale
    case GL_COLOR: break;                                     // used by the pixel paths as it is
    default:            c->dirty |= DIRTY_MODELVIEW; break;
    }
}

void flush_transforms(uint32_t dirty)
{
    Context *c = g_ctx;
    if ((dirty & DIRTY_MODELVIEW) && cpu_blend_active()) {
        // Blended on the CPU: vertices arrive in eye space.
        Mat4 id;
        mat_identity(id);
        D3DDevice_SetTransform(D3DTS_WORLD, (const D3DMATRIX *)id.m);
        D3DDevice_SetRenderState(D3DRS_VERTEXBLEND, D3DVBF_DISABLE);
    } else if (dirty & DIRTY_MODELVIEW) {
        D3DDevice_SetTransform(D3DTS_WORLD, (const D3DMATRIX *)c->modelview[c->modelviewDepth].m);
        // ARB_vertex_blend: the NV2A blends up to four modelviews. With
        // WEIGHT_SUM_UNITY the last weight is 1 - the others (D3DVBF_nWEIGHTS);
        // free weights use the Xbox's skin modes with as many weights as
        // matrices (D3DVBF_nWEIGHTSnMATRICES, NV097_SET_SKIN_MODE 2/4/6). One
        // unit with a free weight w (it scales the vertex and the normal) is
        // two units of MODELVIEW0 weighted w and 0 (send_weights): a second
        // matrix of zeros would light through D3D's inverse of it (measured:
        // lit black, local/vertex-blend-cpu).
        int n = 1;
        bool unity = true;
        if (c->vertexBlend) {
            n = c->activeUnits ? c->activeUnits : 1;
            unity = c->weightSumUnity;
        } else if (c->vertexWeighting) {
            n = 2;                            // EXT_vertex_weighting: MODELVIEW0 * w + MODELVIEW1 * (1 - w)
        }
        bool oneFree = !unity && n == 1;
        DWORD vb;
        if (oneFree)
            vb = D3DVBF_2WEIGHTS2MATRICES;
        else if (unity)
            vb = n <= 1 ? D3DVBF_DISABLE : n == 2 ? D3DVBF_1WEIGHTS : n == 3 ? D3DVBF_2WEIGHTS : D3DVBF_3WEIGHTS;
        else
            vb = n == 2 ? D3DVBF_2WEIGHTS2MATRICES : n == 3 ? D3DVBF_3WEIGHTS3MATRICES : D3DVBF_4WEIGHTS4MATRICES;
        for (int i = 0; i < 3; i++) {
            const Mat4 &m = (oneFree && i == 0) ? c->modelview[c->modelviewDepth] : c->mvBlend[i][c->mvBlendDepth[i]];
            D3DDevice_SetTransform(D3DTS_WORLDMATRIX(i + 1), (const D3DMATRIX *)m.m);
        }
        D3DDevice_SetRenderState(D3DRS_VERTEXBLEND, vb);
        if (!vp_active())
            send_weights();                   // the second weight follows the mode
    }
    if (dirty & DIRTY_PROJECTION) {
        // clip' = F * clip, where F remaps z from [-w, w] to [0, w] and, if
        // the viewport had to be clamped, folds the GL viewport into the
        // D3D one (x' = sx*x + tx*w, y' = sy*y + ty*w).
        float sx = 1, sy = 1, tx = 0, ty = 0;
        viewport_fold(&sx, &sy, &tx, &ty);
        Mat4 f;
        mat_identity(f);
        f.m[0] = sx;  f.m[12] = tx;
        f.m[5] = sy;  f.m[13] = ty;
        f.m[10] = 0.5f; f.m[14] = 0.5f;
        if (!c->flipY) {
            // A framebuffer object keeps GL row 0 in its first row.
            f.m[5] = -f.m[5];
            f.m[13] = -f.m[13];
        }
        Mat4 p;
        mat_mul(p, f, c->projection[c->projectionDepth]);
        D3DDevice_SetTransform(D3DTS_PROJECTION, (const D3DMATRIX *)p.m);
    }
}

static void load(const Mat4 &m)
{
    Mat4 &cur = current_matrix();
    if (!memcmp(&cur, &m, sizeof(m)))
        return;                        // the same matrix: nothing to send again
    cur = m;
    mark_current_dirty();
}

static void mult(const Mat4 &m)
{
    Mat4 &cur = current_matrix();
    mat_mul(cur, cur, m);
    mark_current_dirty();
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glMatrixMode(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode >= GL_MATRIX0_NV && mode < GL_MATRIX0_NV + (GLenum)kProgramMatrices)
        mode = GL_MATRIX0_ARB + (mode - GL_MATRIX0_NV);   // the same program matrices
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE && mode != GL_MODELVIEW1_ARB &&
        mode != GL_MODELVIEW2_ARB && mode != GL_MODELVIEW3_ARB && mode != GL_MATRIX_PALETTE_ARB && mode != GL_COLOR &&
        !(mode >= GL_MATRIX0_ARB && mode < GL_MATRIX0_ARB + (GLenum)kProgramMatrices))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->matrixMode = mode;
}

void APIENTRY glLoadIdentity(void)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 m;
    mat_identity(m);
    load(m);
}

void APIENTRY glLoadMatrixf(const GLfloat *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    memcpy(t.m, m, sizeof(t.m));
    load(t);
}

void APIENTRY glLoadMatrixd(const GLdouble *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int i = 0; i < 16; i++)
        t.m[i] = (float)m[i];
    load(t);
}

void APIENTRY glMultMatrixf(const GLfloat *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    memcpy(t.m, m, sizeof(t.m));
    mult(t);
}

void APIENTRY glMultMatrixd(const GLdouble *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int i = 0; i < 16; i++)
        t.m[i] = (float)m[i];
    mult(t);
}

void APIENTRY glLoadTransposeMatrixf(const GLfloat *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t.m[c * 4 + r] = m[r * 4 + c];
    load(t);
}

void APIENTRY glLoadTransposeMatrixd(const GLdouble *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t.m[c * 4 + r] = (float)m[r * 4 + c];
    load(t);
}

void APIENTRY glMultTransposeMatrixf(const GLfloat *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t.m[c * 4 + r] = m[r * 4 + c];
    mult(t);
}

void APIENTRY glMultTransposeMatrixd(const GLdouble *m)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 t;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t.m[c * 4 + r] = (float)m[r * 4 + c];
    mult(t);
}

void APIENTRY glPushMatrix(void)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    switch (c->matrixMode) {
    case GL_PROJECTION:
        if (c->projectionDepth + 1 >= kProjectionDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        c->projection[c->projectionDepth + 1] = c->projection[c->projectionDepth];
        c->projectionDepth++;
        break;
    case GL_TEXTURE: {
        TexUnit &u = c->unit[c->activeUnit];
        if (u.depth + 1 >= kTextureDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        u.stack[u.depth + 1] = u.stack[u.depth];
        u.depth++;
        break;
    }
    case GL_MODELVIEW:
        if (c->modelviewDepth + 1 >= kModelviewDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        c->modelview[c->modelviewDepth + 1] = c->modelview[c->modelviewDepth];
        c->modelviewDepth++;
        break;
    case GL_MATRIX_PALETTE_ARB:
        GL_ERROR_RETURN(GL_STACK_OVERFLOW);   // MAX_MATRIX_PALETTE_STACK_DEPTH_ARB is 1
    case GL_COLOR: {
        ImagingState &im = c->img;
        if (im.colorMatrixDepth + 1 >= kColorMatrixDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        im.colorMatrix[im.colorMatrixDepth + 1] = im.colorMatrix[im.colorMatrixDepth];
        im.colorMatrixDepth++;
        break;
    }
    case GL_MODELVIEW1_ARB: case GL_MODELVIEW2_ARB: case GL_MODELVIEW3_ARB: {
        int i = (c->matrixMode == GL_MODELVIEW1_ARB ? 0 : c->matrixMode == GL_MODELVIEW2_ARB ? 1 : 2);
        if (c->mvBlendDepth[i] + 1 >= kModelviewDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        c->mvBlend[i][c->mvBlendDepth[i] + 1] = c->mvBlend[i][c->mvBlendDepth[i]];
        c->mvBlendDepth[i]++;
        break;
    }
    default: {
        int i = (int)(c->matrixMode - GL_MATRIX0_ARB);
        if (c->progMatrixDepth[i] + 1 >= kProgramMatrixDepth)
            GL_ERROR_RETURN(GL_STACK_OVERFLOW);
        c->progMatrix[i][c->progMatrixDepth[i] + 1] = c->progMatrix[i][c->progMatrixDepth[i]];
        c->progMatrixDepth[i]++;
        break;
    }
    }
}

void APIENTRY glPopMatrix(void)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    switch (c->matrixMode) {
    case GL_PROJECTION:
        if (c->projectionDepth == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        c->projectionDepth--;
        break;
    case GL_TEXTURE: {
        TexUnit &u = c->unit[c->activeUnit];
        if (u.depth == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        u.depth--;
        break;
    }
    case GL_MODELVIEW:
        if (c->modelviewDepth == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        c->modelviewDepth--;
        break;
    case GL_MATRIX_PALETTE_ARB:
        GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
    case GL_COLOR:
        if (c->img.colorMatrixDepth == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        c->img.colorMatrixDepth--;
        break;
    case GL_MODELVIEW1_ARB: case GL_MODELVIEW2_ARB: case GL_MODELVIEW3_ARB: {
        int i = (c->matrixMode == GL_MODELVIEW1_ARB ? 0 : c->matrixMode == GL_MODELVIEW2_ARB ? 1 : 2);
        if (c->mvBlendDepth[i] == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        c->mvBlendDepth[i]--;
        break;
    }
    default: {
        int i = (int)(c->matrixMode - GL_MATRIX0_ARB);
        if (c->progMatrixDepth[i] == 0)
            GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
        c->progMatrixDepth[i]--;
        break;
    }
    }
    mark_current_dirty();
}

void APIENTRY glTranslatef(GLfloat x, GLfloat y, GLfloat z)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 &m = current_matrix();
    // m = m * T: only the last column changes.
    for (int r = 0; r < 4; r++)
        m.m[12 + r] += m.m[r] * x + m.m[4 + r] * y + m.m[8 + r] * z;
    mark_current_dirty();
}

void APIENTRY glTranslated(GLdouble x, GLdouble y, GLdouble z)
{
    glTranslatef((GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void APIENTRY glScalef(GLfloat x, GLfloat y, GLfloat z)
{
    CHECK_NOT_IN_BEGIN();
    Mat4 &m = current_matrix();
    for (int r = 0; r < 4; r++) {
        m.m[r] *= x;
        m.m[4 + r] *= y;
        m.m[8 + r] *= z;
    }
    mark_current_dirty();
}

void APIENTRY glScaled(GLdouble x, GLdouble y, GLdouble z)
{
    glScalef((GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void APIENTRY glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
    CHECK_NOT_IN_BEGIN();
    float len = fsqrt(x * x + y * y + z * z);
    if (len == 0.0f)
        return;
    x /= len; y /= len; z /= len;
    float rad = angle * (3.14159265358979323846f / 180.0f);
    float s = __builtin_sinf(rad), c = __builtin_cosf(rad), ic = 1.0f - c;
    Mat4 r;
    mat_identity(r);
    r.m[0] = x * x * ic + c;     r.m[4] = x * y * ic - z * s; r.m[8] = x * z * ic + y * s;
    r.m[1] = y * x * ic + z * s; r.m[5] = y * y * ic + c;     r.m[9] = y * z * ic - x * s;
    r.m[2] = x * z * ic - y * s; r.m[6] = y * z * ic + x * s; r.m[10] = z * z * ic + c;
    mult(r);
}

void APIENTRY glRotated(GLdouble angle, GLdouble x, GLdouble y, GLdouble z)
{
    glRotatef((GLfloat)angle, (GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void APIENTRY glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
    CHECK_NOT_IN_BEGIN();
    if (l == r || b == t || n == f)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Mat4 m;
    mat_identity(m);
    m.m[0] = (float)(2.0 / (r - l));
    m.m[5] = (float)(2.0 / (t - b));
    m.m[10] = (float)(-2.0 / (f - n));
    m.m[12] = (float)(-(r + l) / (r - l));
    m.m[13] = (float)(-(t + b) / (t - b));
    m.m[14] = (float)(-(f + n) / (f - n));
    mult(m);
}

void APIENTRY glFrustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
    CHECK_NOT_IN_BEGIN();
    if (n <= 0.0 || f <= 0.0 || l == r || b == t || n == f)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Mat4 m;
    memset(m.m, 0, sizeof(m.m));
    m.m[0] = (float)(2.0 * n / (r - l));
    m.m[5] = (float)(2.0 * n / (t - b));
    m.m[8] = (float)((r + l) / (r - l));
    m.m[9] = (float)((t + b) / (t - b));
    m.m[10] = (float)(-(f + n) / (f - n));
    m.m[11] = -1.0f;
    m.m[14] = (float)(-2.0 * f * n / (f - n));
    mult(m);
}


// GL_ARB_matrix_palette
void APIENTRY glCurrentPaletteMatrixARB(GLint index)
{
    CHECK_NOT_IN_BEGIN();
    if (index < 0 || index >= kPaletteMatrices)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->currentPalette = index;
}

// GL_ARB_vertex_blend
void APIENTRY glVertexBlendARB(GLint count)
{
    CHECK_NOT_IN_BEGIN();
    if (count < 1 || count > 4)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->activeUnits = count;
    g_ctx->dirty |= DIRTY_MODELVIEW;
}

} // extern "C"
