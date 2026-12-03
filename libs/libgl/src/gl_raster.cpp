/*
 * libgl: the raster position and the pixel-rectangle operations --
 * glRasterPos, glWindowPos, glBitmap, glDrawPixels, glCopyPixels -- and the
 * accumulation buffer.
 *
 * Fragments from glDrawPixels/glBitmap/glCopyPixels go through the whole GL
 * fragment pipeline (texturing with the raster texture coordinates, fog at
 * the raster distance, then the per-fragment tests, blending and masks), so
 * they are drawn on the NV2A as window-space quads:
 *  - colour images become a linear texture on a spare stage, sampled with
 *    point filtering at texel coordinates (which gives GL's pixel zoom),
 *    and the combiners use it in place of the primary colour;
 *  - bitmaps become one quad per run of set bits, in the raster colour;
 *  - depth images become one quad per pixel at that pixel's depth.
 * Stencil images write the stencil buffer directly: GL applies only the
 * scissor test and the stencil write mask to them.
 *
 * The NV2A has no accumulation buffer; libgl keeps one in main memory
 * (16 bits per channel, allocated on first use) and runs glAccum on the CPU.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include "gl_pixels.h"

namespace xgl {

RasterDraw g_raster;

// ---------------------------------------------------------------------------
// Raster position
// ---------------------------------------------------------------------------

void raster_init()
{
    Context *c = g_ctx;
    c->rasterValid = true;
    c->rasterPos[0] = c->rasterPos[1] = c->rasterPos[2] = 0.0f;
    c->rasterPos[3] = 1.0f;
    c->rasterDistance = 0.0f;
    c->rasterColor[0] = c->rasterColor[1] = c->rasterColor[2] = c->rasterColor[3] = 1.0f;
    for (int u = 0; u < kMaxUnits; u++) {
        c->rasterTex[u][0] = c->rasterTex[u][1] = c->rasterTex[u][2] = 0.0f;
        c->rasterTex[u][3] = 1.0f;
    }
}

static void raster_pos(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    // ARB_vertex_program 2.14.4: the raster position goes through the
    // program (cpu_transform runs it); none loaded is an error.
    if (GLenum e = vp_draw_check())
        GL_ERROR_RETURN(e);
    CHECK_FRAMEBUFFER_COMPLETE();
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    VertexSnap v;
    v.pos[0] = x; v.pos[1] = y; v.pos[2] = z; v.pos[3] = w;
    memcpy(v.color, c->color, sizeof(v.color));
    memcpy(v.normal, c->normal, sizeof(v.normal));
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(v.tex[u], c->unit[u].current, sizeof(v.tex[u]));
    memcpy(v.secondary, c->secondaryColor, sizeof(v.secondary));
    v.fog = c->fogCoord;
    v.edge = 1.0f;
    memcpy(v.vattrib, c->vattrib, sizeof(v.vattrib));   // a vertex program's generic attributes
    CpuVertex cv;
    cpu_transform(v, cv, true);
    for (int k = 0; k < 12; k++) {
        if (cpu_plane_active(k) && cpu_clip_dist(cv, k) < 0.0f) {
            c->rasterValid = false;
            return;
        }
    }
    cpu_window(cv, c->rasterPos);
    // GL 1.4 2.13: the raster distance is the eye distance, or the current
    // fog coordinate when that is the fog source.
    c->rasterDistance = c->fogCoordSource == GL_FOG_COORDINATE ? c->fogCoord : __builtin_fabsf(cv.eye[2]);
    memcpy(c->rasterColor, cv.color, sizeof(cv.color));
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(c->rasterTex[u], cv.tex[u], sizeof(cv.tex[u]));
    c->rasterValid = true;
    select_raster_hit(c->rasterPos[2]);
}

static void window_pos(GLfloat x, GLfloat y, GLfloat z)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    c->rasterPos[0] = x;
    c->rasterPos[1] = y;
    z = clampf(z, 0.0f, 1.0f);
    c->rasterPos[2] = c->depthNear + z * (c->depthFar - c->depthNear);
    c->rasterPos[3] = 1.0f;
    // ARB_window_pos: the raster distance is 0, or the current fog
    // coordinate when that is the fog source.
    c->rasterDistance = c->fogCoordSource == GL_FOG_COORDINATE ? c->fogCoord : 0.0f;
    for (int k = 0; k < 4; k++)
        c->rasterColor[k] = clampf(c->color[k], 0.0f, 1.0f);
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(c->rasterTex[u], c->unit[u].current, sizeof(c->rasterTex[u]));
    c->rasterValid = true;
    select_raster_hit(c->rasterPos[2]);
}

// ---------------------------------------------------------------------------
// Window-space drawing
// ---------------------------------------------------------------------------

struct SavedState {
    bool lighting, cullEnabled, offsetFill, offsetLine, offsetPoint, polygonStipple, polygonSmooth;
    bool clipPlane[6];
    GLenum polyModeFront, polyModeBack;
};

static GLfloat fog_factor(GLfloat d)
{
    Context *c = g_ctx;
    GLfloat f;
    switch (c->fogMode) {
    case GL_LINEAR:
        f = c->fogEnd != c->fogStart ? (c->fogEnd - d) / (c->fogEnd - c->fogStart) : 1.0f;
        break;
    case GL_EXP2: {
        GLfloat t = c->fogDensity * d;
        f = __builtin_expf(-t * t);
        break;
    }
    default:
        f = __builtin_expf(-c->fogDensity * d);
        break;
    }
    return clampf(f, 0.0f, 1.0f);
}

// Switches to window-space drawing of a pixel rectangle: state that does not
// apply to pixel rectangles (lighting, culling, polygon mode/offset/stipple/
// smoothing, clip planes, texgen) is set aside, the transforms map window coordinates
// straight to the surface, and texture units use the raster texture
// coordinates (already transformed).
static void begin_window_draw(SavedState &s, D3DTexture *image)
{
    Context *c = g_ctx;
    s.lighting = c->lighting;
    s.cullEnabled = c->cullEnabled;
    s.offsetFill = c->offsetFill; s.offsetLine = c->offsetLine; s.offsetPoint = c->offsetPoint;
    s.polygonStipple = c->polygonStipple;
    s.polygonSmooth = c->polygonSmooth;
    memcpy(s.clipPlane, c->clipPlane, sizeof(s.clipPlane));
    s.polyModeFront = c->polyModeFront; s.polyModeBack = c->polyModeBack;

    c->lighting = false;
    c->cullEnabled = false;
    c->offsetFill = c->offsetLine = c->offsetPoint = false;
    c->polygonStipple = false;
    memset(c->clipPlane, 0, sizeof(c->clipPlane));
    c->polyModeFront = c->polyModeBack = GL_FILL;
    apply_polygon_offset();
    apply_polygon_mode();
    apply_polygon_stipple();
    if (s.polygonSmooth) {
        c->polygonSmooth = false;     // the quads' edges are not antialiased (GL 3.6)
        apply_smooth();
    }

    g_raster.active = true;
    g_raster.image = image;
    g_raster.fogFactor = c->fog ? fog_factor(c->rasterDistance) : 1.0f;
    c->dirty |= DIRTY_LIGHTING | DIRTY_TEXTURES | DIRTY_CULL;
    set_drawing_mode(GL_QUADS);
    set_vertex_shader(c->immediateShader);
    for (int u = 0; u < kMaxUnits; u++) {
        if (c->texInCount[u] != 3) {
            c->texInCount[u] = 3;
            c->dirty |= DIRTY_TEXTURES;
        }
    }
    validate_state();

    D3DVIEWPORT8 vp = { 0, 0, (DWORD)c->width, (DWORD)c->height, 0.0f, 1.0f };
    D3DDevice_SetViewport(&vp);
    flush_scissor();                  // SetViewport dropped it
    D3DMATRIX id, proj;
    memset(&id, 0, sizeof(id));
    id._11 = id._22 = id._33 = id._44 = 1.0f;
    D3DDevice_SetTransform(D3DTS_WORLD, &id);
    // Window (x, y, z) -> clip: x' = 2x/W - 1, y' = 2y/H - 1, z' = z (D3D depth).
    memset(&proj, 0, sizeof(proj));
    proj._11 = 2.0f / (GLfloat)c->width;
    proj._22 = 2.0f / (GLfloat)c->height;
    proj._33 = 1.0f;
    proj._41 = -1.0f;
    proj._42 = -1.0f;
    if (!c->flipY) {
        proj._22 = -proj._22;
        proj._42 = -proj._42;
    }
    proj._44 = 1.0f;
    D3DDevice_SetTransform(D3DTS_PROJECTION, &proj);

    D3DDevice_SetVertexData4f(D3DVSDE_DIFFUSE, c->rasterColor[0], c->rasterColor[1],
                              c->rasterColor[2], c->rasterColor[3]);
    for (int u = 0; u < kMaxUnits; u++)
        set_texcoord(u, c->rasterTex[u][0], c->rasterTex[u][1], c->rasterTex[u][2], c->rasterTex[u][3]);
}

static void end_window_draw(const SavedState &s)
{
    Context *c = g_ctx;
    g_raster.active = false;
    g_raster.image = nullptr;
    c->lighting = s.lighting;
    c->cullEnabled = s.cullEnabled;
    c->offsetFill = s.offsetFill; c->offsetLine = s.offsetLine; c->offsetPoint = s.offsetPoint;
    c->polygonStipple = s.polygonStipple;
    memcpy(c->clipPlane, s.clipPlane, sizeof(s.clipPlane));
    c->polyModeFront = s.polyModeFront; c->polyModeBack = s.polyModeBack;
    apply_polygon_offset();
    apply_polygon_mode();
    apply_polygon_stipple();
    if (s.polygonSmooth) {
        c->polygonSmooth = true;
        apply_smooth();
    }
    c->dirty |= DIRTY_LIGHTING | DIRTY_TEXTURES | DIRTY_CULL | DIRTY_VIEWPORT |
                DIRTY_MODELVIEW | DIRTY_PROJECTION;
    send_current_attributes();
}

// Quads are drawn in brackets well under the push-buffer limit.
static const int kQuadsPerBracket = 256;

struct QuadBatch {
    int n;
};

static inline void quad_begin(QuadBatch &q)
{
    q.n = 0;
    D3DDevice_Begin(D3DPT_QUADLIST);
}

static inline void quad_vertex(GLfloat x, GLfloat y, GLfloat z)
{
    D3DDevice_SetVertexData4f(D3DVSDE_VERTEX, x, y, z, 1.0f);
}

static inline void quad_add(QuadBatch &q, GLfloat x0, GLfloat y0, GLfloat x1, GLfloat y1, GLfloat z)
{
    if (q.n == kQuadsPerBracket) {
        D3DDevice_End();
        D3DDevice_Begin(D3DPT_QUADLIST);
        q.n = 0;
    }
    quad_vertex(x0, y0, z);
    quad_vertex(x1, y0, z);
    quad_vertex(x1, y1, z);
    quad_vertex(x0, y1, z);
    q.n++;
}

static inline void quad_end(QuadBatch &q)
{
    (void)q;
    D3DDevice_End();
}

// ---------------------------------------------------------------------------
// Colour images
// ---------------------------------------------------------------------------

static D3DTexture *s_image;
static UINT s_imageW, s_imageH;

static D3DTexture *image_texture(UINT w, UINT h)
{
    if (s_image && (s_imageW < w || s_imageH < h)) {
        gpu_idle();
        D3DResource_Release((D3DResource *)s_image);
        s_image = nullptr;
    }
    if (!s_image) {
        UINT aw = w < 64 ? 64 : w, ah = h < 64 ? 64 : h;
        if (D3DDevice_CreateTexture(aw, ah, 1, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &s_image) != S_OK) {
            s_image = nullptr;
            return nullptr;
        }
        s_imageW = aw;
        s_imageH = ah;
    }
    return s_image;
}

void raster_shutdown()
{
    Context *c = g_ctx;
    if (s_image) {
        gpu_idle();
        D3DResource_Release((D3DResource *)s_image);
        s_image = nullptr;
    }
    free(c->accum);
    c->accum = nullptr;
}

// Draws a float RGBA image (rows bottom-up) at the raster position with the
// pixel zoom.
static void draw_image_texture(D3DTexture *tex, GLsizei w, GLsizei h);

// glCopyPixels of colour on the GPU: the read buffer's rectangle drawn into
// the image texture (rows in GL order, as draw_rgba_image fills it), then
// drawn as a pixel rectangle. The copy goes through the image texture, so
// overlapping source and destination rectangles copy as GL says, as if the
// whole source were read first. False for the CPU path (pixel transfer, a
// multisampled or swizzled read buffer, pixels outside the window).
static bool gpu_copy_pixels(GLint x, GLint y, GLsizei w, GLsizei h)
{
    D3DTexture *tex = image_texture((UINT)w, (UINT)h);
    if (!tex)
        return false;
    D3DSurface *dst = D3DTexture_GetSurfaceLevel2(tex, 0);
    if (!dst)
        return false;
    bool ok = gpu_copy_read_rect(dst, false, 0, 0, x, y, w, h);
    D3DResource_Release((D3DResource *)dst);
    if (ok)
        draw_image_texture(tex, w, h);
    return ok;
}

static void draw_rgba_image(const GLfloat *rgba, GLsizei w, GLsizei h)
{
    D3DTexture *tex = image_texture((UINT)w, (UINT)h);
    if (!tex)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    D3DLOCKED_RECT lr;
    gpu_idle();
    D3DTexture_LockRect(tex, 0, &lr, nullptr, D3DLOCK_NOOVERWRITE);
    for (GLsizei y = 0; y < h; y++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)lr.pBits + (size_t)y * lr.Pitch);
        const GLfloat *s = rgba + (size_t)y * w * 4;
        for (GLsizei x = 0; x < w; x++, s += 4) {
            uint32_t r = (uint32_t)(clampf(s[0], 0, 1) * 255.0f + 0.5f);
            uint32_t g = (uint32_t)(clampf(s[1], 0, 1) * 255.0f + 0.5f);
            uint32_t b = (uint32_t)(clampf(s[2], 0, 1) * 255.0f + 0.5f);
            uint32_t a = (uint32_t)(clampf(s[3], 0, 1) * 255.0f + 0.5f);
            dst[x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    D3DTexture_UnlockRect(tex, 0);
    draw_image_texture(tex, w, h);
}

// The image texture's w x h texels drawn at the raster position, as a pixel
// rectangle through the fragment pipeline.
static void draw_image_texture(D3DTexture *tex, GLsizei w, GLsizei h)
{
    Context *c = g_ctx;
    SavedState s;
    begin_window_draw(s, tex);
    if (g_raster.imageStage >= 0 && !c->scissorEmpty) {
        GLfloat x0 = c->rasterPos[0], y0 = c->rasterPos[1];
        GLfloat x1 = x0 + (GLfloat)w * c->zoomX, y1 = y0 + (GLfloat)h * c->zoomY;
        GLfloat z = c->rasterPos[2];
        DWORD tc = D3DVSDE_TEXCOORD0 + (DWORD)g_raster.imageCoord;
        int passes = blend_passes();
        for (int p = 0; p < passes; p++) {
            if (passes > 1)
                blend_pass(p);
            D3DDevice_Begin(D3DPT_QUADLIST);
            D3DDevice_SetVertexData4f(tc, 0.0f, 0.0f, 0.0f, 1.0f);
            quad_vertex(x0, y0, z);
            D3DDevice_SetVertexData4f(tc, (GLfloat)w, 0.0f, 0.0f, 1.0f);
            quad_vertex(x1, y0, z);
            D3DDevice_SetVertexData4f(tc, (GLfloat)w, (GLfloat)h, 0.0f, 1.0f);
            quad_vertex(x1, y1, z);
            D3DDevice_SetVertexData4f(tc, 0.0f, (GLfloat)h, 0.0f, 1.0f);
            quad_vertex(x0, y1, z);
            D3DDevice_End();
        }
        if (passes > 1)
            blend_pass(-1);
    }
    end_window_draw(s);
}

// One quad per pixel at its own depth, in the raster colour.
static void draw_depth_image(const GLfloat *d, GLsizei w, GLsizei h)
{
    Context *c = g_ctx;
    SavedState s;
    begin_window_draw(s, nullptr);
    int passes = c->scissorEmpty ? 0 : blend_passes();
    for (int p = 0; p < passes; p++) {
        if (passes > 1)
            blend_pass(p);
        QuadBatch q;
        quad_begin(q);
        GLfloat zx = c->zoomX, zy = c->zoomY;
        for (GLsizei y = 0; y < h; y++) {
            GLfloat y0 = c->rasterPos[1] + y * zy, y1 = y0 + zy;
            for (GLsizei x = 0; x < w; x++) {
                GLfloat x0 = c->rasterPos[0] + x * zx;
                quad_add(q, x0, y0, x0 + zx, y1, d[(size_t)y * w + x]);
            }
        }
        quad_end(q);
    }
    if (passes > 1)
        blend_pass(-1);
    end_window_draw(s);
}

// Stencil values written straight into the stencil buffer (zoomed); with
// `dep`, the depths go in with them (DEPTH_STENCIL bypasses the tests).
static void write_stencil_image(const GLuint *st, GLsizei w, GLsizei h, const GLfloat *dep = nullptr)
{
    Context *c = g_ctx;
    GLfloat zx = c->zoomX, zy = c->zoomY;
    GLfloat ax = c->rasterPos[0], bx = ax + w * zx;
    GLfloat ay = c->rasterPos[1], by = ay + h * zy;
    if (ax > bx) { GLfloat t = ax; ax = bx; bx = t; }
    if (ay > by) { GLfloat t = ay; ay = by; by = t; }
    // Destination pixels whose centres fall inside the zoomed rectangle.
    GLint x = (GLint)__builtin_ceilf(ax - 0.5f), y = (GLint)__builtin_ceilf(ay - 0.5f);
    GLint x1 = (GLint)__builtin_ceilf(bx - 0.5f), y1 = (GLint)__builtin_ceilf(by - 0.5f);
    GLsizei dw = x1 - x, dh = y1 - y;
    if (dw <= 0 || dh <= 0 || !clip_to_buffer(x, y, dw, dh, true))
        return;
    GLuint *dst = (GLuint *)malloc(sizeof(GLuint) * (size_t)dw * dh);
    if (!dst)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (GLsizei j = 0; j < dh; j++) {
        GLfloat cy = (GLfloat)(y + j) + 0.5f;
        int sy = (int)__builtin_floorf((cy - c->rasterPos[1]) / zy);
        for (GLsizei i = 0; i < dw; i++) {
            GLfloat cx = (GLfloat)(x + i) + 0.5f;
            int sx = (int)__builtin_floorf((cx - c->rasterPos[0]) / zx);
            sx = sx < 0 ? 0 : (sx >= w ? w - 1 : sx);
            int syc = sy < 0 ? 0 : (sy >= h ? h - 1 : sy);
            size_t k = (size_t)syc * w + sx;
            dst[(size_t)j * dw + i] = dep ? (GLuint)((double)clampf(dep[k], 0.0f, 1.0f) * 16777215.0 + 0.5) << 8 |
                                                (st[k] & 0xff)
                                          : st[k];
        }
    }
    if (dep)
        write_depth_stencil(x, y, dw, dh, (const uint32_t *)dst, c->depthWrite, c->stencilWriteMask);
    else
        write_stencil(x, y, dw, dh, dst, c->stencilWriteMask);
    free(dst);
}

// ---------------------------------------------------------------------------
// Accumulation buffer
// ---------------------------------------------------------------------------

void raster_window_changed()
{
    Context *c = g_ctx;
    free(c->accum);
    c->accum = nullptr;
}

static bool accum_alloc()
{
    Context *c = g_ctx;
    if (c->accum)
        return true;
    c->accum = (int16_t *)calloc((size_t)c->width * c->height * 4, sizeof(int16_t));
    return c->accum != nullptr;
}

static inline int16_t accum_store(GLfloat v)
{
    v = clampf(v, -1.0f, 1.0f) * 32767.0f;
    return (int16_t)(v < 0 ? v - 0.5f : v + 0.5f);
}

static inline GLfloat accum_load(int16_t v)
{
    return v * (1.0f / 32767.0f);
}

void accum_clear()
{
    Context *c = g_ctx;
    if (!accum_alloc())
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    GLint x = 0, y = 0;
    GLsizei w = c->width, h = c->height;
    if (!clip_to_buffer(x, y, w, h, true))
        return;
    int16_t v[4];
    for (int k = 0; k < 4; k++)
        v[k] = accum_store(c->clearAccum[k]);
    for (GLsizei j = 0; j < h; j++) {
        int16_t *p = c->accum + ((size_t)(y + j) * c->width + x) * 4;
        for (GLsizei i = 0; i < w; i++, p += 4)
            memcpy(p, v, sizeof(v));
    }
}

} // namespace xgl

using namespace xgl;

extern "C" {

// glRasterPos ----------------------------------------------------------------

void APIENTRY glRasterPos4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { raster_pos(x, y, z, w); }
void APIENTRY glRasterPos2f(GLfloat x, GLfloat y) { raster_pos(x, y, 0, 1); }
void APIENTRY glRasterPos3f(GLfloat x, GLfloat y, GLfloat z) { raster_pos(x, y, z, 1); }
void APIENTRY glRasterPos2d(GLdouble x, GLdouble y) { raster_pos((GLfloat)x, (GLfloat)y, 0, 1); }
void APIENTRY glRasterPos3d(GLdouble x, GLdouble y, GLdouble z) { raster_pos((GLfloat)x, (GLfloat)y, (GLfloat)z, 1); }
void APIENTRY glRasterPos4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { raster_pos((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w); }
void APIENTRY glRasterPos2i(GLint x, GLint y) { raster_pos((GLfloat)x, (GLfloat)y, 0, 1); }
void APIENTRY glRasterPos3i(GLint x, GLint y, GLint z) { raster_pos((GLfloat)x, (GLfloat)y, (GLfloat)z, 1); }
void APIENTRY glRasterPos4i(GLint x, GLint y, GLint z, GLint w) { raster_pos((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w); }
void APIENTRY glRasterPos2s(GLshort x, GLshort y) { raster_pos(x, y, 0, 1); }
void APIENTRY glRasterPos3s(GLshort x, GLshort y, GLshort z) { raster_pos(x, y, z, 1); }
void APIENTRY glRasterPos4s(GLshort x, GLshort y, GLshort z, GLshort w) { raster_pos(x, y, z, w); }
void APIENTRY glRasterPos2fv(const GLfloat *v) { raster_pos(v[0], v[1], 0, 1); }
void APIENTRY glRasterPos3fv(const GLfloat *v) { raster_pos(v[0], v[1], v[2], 1); }
void APIENTRY glRasterPos4fv(const GLfloat *v) { raster_pos(v[0], v[1], v[2], v[3]); }
void APIENTRY glRasterPos2dv(const GLdouble *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], 0, 1); }
void APIENTRY glRasterPos3dv(const GLdouble *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1); }
void APIENTRY glRasterPos4dv(const GLdouble *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glRasterPos2iv(const GLint *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], 0, 1); }
void APIENTRY glRasterPos3iv(const GLint *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1); }
void APIENTRY glRasterPos4iv(const GLint *v) { raster_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]); }
void APIENTRY glRasterPos2sv(const GLshort *v) { raster_pos(v[0], v[1], 0, 1); }
void APIENTRY glRasterPos3sv(const GLshort *v) { raster_pos(v[0], v[1], v[2], 1); }
void APIENTRY glRasterPos4sv(const GLshort *v) { raster_pos(v[0], v[1], v[2], v[3]); }

// glWindowPos (GL 1.4) ---------------------------------------------------------

void APIENTRY glWindowPos2f(GLfloat x, GLfloat y) { window_pos(x, y, 0); }
void APIENTRY glWindowPos3f(GLfloat x, GLfloat y, GLfloat z) { window_pos(x, y, z); }
void APIENTRY glWindowPos2d(GLdouble x, GLdouble y) { window_pos((GLfloat)x, (GLfloat)y, 0); }
void APIENTRY glWindowPos3d(GLdouble x, GLdouble y, GLdouble z) { window_pos((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void APIENTRY glWindowPos2i(GLint x, GLint y) { window_pos((GLfloat)x, (GLfloat)y, 0); }
void APIENTRY glWindowPos3i(GLint x, GLint y, GLint z) { window_pos((GLfloat)x, (GLfloat)y, (GLfloat)z); }
void APIENTRY glWindowPos2s(GLshort x, GLshort y) { window_pos(x, y, 0); }
void APIENTRY glWindowPos3s(GLshort x, GLshort y, GLshort z) { window_pos(x, y, z); }
void APIENTRY glWindowPos2fv(const GLfloat *v) { window_pos(v[0], v[1], 0); }
void APIENTRY glWindowPos3fv(const GLfloat *v) { window_pos(v[0], v[1], v[2]); }
void APIENTRY glWindowPos2dv(const GLdouble *v) { window_pos((GLfloat)v[0], (GLfloat)v[1], 0); }
void APIENTRY glWindowPos3dv(const GLdouble *v) { window_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void APIENTRY glWindowPos2iv(const GLint *v) { window_pos((GLfloat)v[0], (GLfloat)v[1], 0); }
void APIENTRY glWindowPos3iv(const GLint *v) { window_pos((GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2]); }
void APIENTRY glWindowPos2sv(const GLshort *v) { window_pos(v[0], v[1], 0); }
void APIENTRY glWindowPos3sv(const GLshort *v) { window_pos(v[0], v[1], v[2]); }

// glBitmap -------------------------------------------------------------------

void APIENTRY glBitmap(GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig,
                       GLfloat xmove, GLfloat ymove, const GLubyte *bitmap)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!c->rasterValid)
        return;
    if (c->renderMode != GL_RENDER) {
        render_mode_raster(GL_BITMAP_TOKEN);
    } else if (bitmap && width > 0 && height > 0) {
        PixelStore ps = unpack_store();
        // GL: the bitmap's lower-left pixel is at floor(raster - origin).
        // The raster position comes out of a float transform; a value a
        // rounding error under an integer (255.99997 for 256) must not
        // drop a whole pixel, so it is snapped first.
        auto snap_floor = [](GLfloat v) {
            GLfloat r = __builtin_floorf(v + 0.5f);
            return __builtin_fabsf(v - r) < 1.0f / 256.0f ? r : __builtin_floorf(v);
        };
        GLfloat bx = snap_floor(c->rasterPos[0] - xorig);
        GLfloat by = snap_floor(c->rasterPos[1] - yorig);
        SavedState s;
        begin_window_draw(s, nullptr);
        int passes = c->scissorEmpty ? 0 : blend_passes();     // two-pass blending
        for (int pass = 0; pass < passes; pass++) {
            if (passes > 1)
                blend_pass(pass);
            // Runs of set bits; a run identical to the one below it grows
            // that rectangle instead of starting a new one.
            struct Run { GLsizei x0, x1, y0; };
            Run *open = (Run *)malloc(sizeof(Run) * (size_t)(width / 2 + 2) * 2);
            Run *next = open ? open + (width / 2 + 2) : nullptr;
            int nOpen = 0;
            QuadBatch q;
            quad_begin(q);
            GLfloat z = c->rasterPos[2];
            for (GLsizei y = 0; y <= height && open; y++) {
                int nNext = 0;
                if (y < height) {
                    int bit;
                    const uint8_t *row = pixel_row(bitmap, width, y, GL_COLOR_INDEX, GL_BITMAP, ps, &bit);
                    GLsizei x = 0;
                    while (x < width) {
                        auto on = [&](GLsizei i) {
                            int b = bit + (int)i;
                            uint8_t byte = row[b >> 3];
                            return ps.lsbFirst ? ((byte >> (b & 7)) & 1) : ((byte >> (7 - (b & 7))) & 1);
                        };
                        while (x < width && !on(x)) x++;
                        if (x >= width) break;
                        GLsizei x0 = x;
                        while (x < width && on(x)) x++;
                        Run r = { x0, x, y };
                        for (int i = 0; i < nOpen; i++) {
                            if (open[i].x0 == x0 && open[i].x1 == x) {
                                r.y0 = open[i].y0;
                                open[i].x0 = -1;      // carried on
                                break;
                            }
                        }
                        next[nNext++] = r;
                    }
                }
                for (int i = 0; i < nOpen; i++) {
                    if (open[i].x0 < 0)
                        continue;
                    quad_add(q, bx + open[i].x0, by + open[i].y0, bx + open[i].x1, by + y, z);
                }
                memcpy(open, next, sizeof(Run) * (size_t)nNext);
                nOpen = nNext;
            }
            quad_end(q);
            free(open);
        }
        if (passes > 1)
            blend_pass(-1);
        end_window_draw(s);
    }
    c->rasterPos[0] += xmove;
    c->rasterPos[1] += ymove;
}

// glDrawPixels / glCopyPixels --------------------------------------------------

void APIENTRY glDrawPixels(GLsizei width, GLsizei height, GLenum format, GLenum type,
                           const GLvoid *pixels)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum err = pixel_format_type_check(format, type, true, true);
    if (err)
        GL_ERROR_RETURN(err);
    if ((format == GL_DEPTH_COMPONENT && c->depthBits == 0) ||
        (format == GL_STENCIL_INDEX && c->stencilBits == 0) ||
        (format == GL_DEPTH_STENCIL_EXT && (c->depthBits == 0 || c->stencilBits == 0)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (!c->rasterValid)
        return;
    if (c->renderMode != GL_RENDER) {
        render_mode_raster(GL_DRAW_PIXEL_TOKEN);
        return;
    }
    if (width == 0 || height == 0 || !pixels)
        return;
    if (imaging_draw_pixels(width, height, format, type, pixels))
        return;                         // GL_ARB_imaging
    PixelStore ps = unpack_store();
    size_t n = (size_t)width * height;
    if (format == GL_DEPTH_STENCIL_EXT) {
        // GL_EXT_packed_depth_stencil: the depth and the stencil halves.
        uint32_t *p = (uint32_t *)malloc(n * 4);
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        GLuint *s = (GLuint *)malloc(n * sizeof(GLuint));
        if (!p || !d || !s) { free(p); free(d); free(s); GL_ERROR_RETURN(GL_OUT_OF_MEMORY); }
        for (GLsizei y = 0; y < height; y++) {
            int bit;
            const uint8_t *row = pixel_row(pixels, width, y, format, type, ps, &bit);
            unpack_24_8_row(row, width, ps, p + (size_t)y * width);
        }
        for (size_t i = 0; i < n; i++) {
            d[i] = (GLfloat)(p[i] >> 8) / 16777215.0f;
            s[i] = p[i] & 0xff;
        }
        transfer_depth(d, (GLsizei)n);
        transfer_stencil(s, (GLsizei)n);
        write_stencil_image(s, width, height, d);
        free(p); free(d); free(s);
        return;
    }
    if (format == GL_STENCIL_INDEX) {
        GLuint *s = (GLuint *)malloc(n * sizeof(GLuint));
        if (!s) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        for (GLsizei y = 0; y < height; y++) {
            int bit;
            const uint8_t *row = pixel_row(pixels, width, y, format, type, ps, &bit);
            unpack_stencil_row(row, bit, width, type, ps, s + (size_t)y * width);
        }
        write_stencil_image(s, width, height);
        free(s);
        return;
    }
    if (format == GL_DEPTH_COMPONENT) {
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        if (!d) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        for (GLsizei y = 0; y < height; y++) {
            int bit;
            const uint8_t *row = pixel_row(pixels, width, y, format, type, ps, &bit);
            unpack_depth_row(row, width, type, ps, d + (size_t)y * width);
        }
        draw_depth_image(d, width, height);
        free(d);
        return;
    }
    GLfloat *rgba = (GLfloat *)malloc(n * 4 * sizeof(GLfloat));
    if (!rgba) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (GLsizei y = 0; y < height; y++) {
        int bit;
        const uint8_t *row = pixel_row(pixels, width, y, format, type, ps, &bit);
        unpack_rgba_row(row, bit, width, format, type, ps, rgba + (size_t)y * width * 4, true);
    }
    draw_rgba_image(rgba, width, height);
    free(rgba);
}

void APIENTRY glCopyPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum type)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type == GL_DEPTH_STENCIL_EXT) {
        // Both halves (GL_EXT_packed_depth_stencil).
        if (c->depthBits == 0 || c->stencilBits == 0)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        glCopyPixels(x, y, width, height, GL_DEPTH);
        glCopyPixels(x, y, width, height, GL_STENCIL);
        return;
    }
    if (type != GL_COLOR && type != GL_DEPTH && type != GL_STENCIL)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if ((type == GL_DEPTH && c->depthBits == 0) || (type == GL_STENCIL && c->stencilBits == 0))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (!c->rasterValid)
        return;
    if (c->renderMode != GL_RENDER) {
        render_mode_raster(GL_COPY_PIXEL_TOKEN);
        return;
    }
    if (width == 0 || height == 0)
        return;
    if (type == GL_COLOR && imaging_copy_pixels(x, y, width, height))
        return;                         // GL_ARB_imaging
    size_t n = (size_t)width * height;
    if (type == GL_STENCIL) {
        GLuint *s = (GLuint *)malloc(n * sizeof(GLuint));
        if (!s) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        read_stencil(x, y, width, height, s);
        transfer_stencil(s, (GLsizei)n);
        write_stencil_image(s, width, height);
        free(s);
        return;
    }
    if (type == GL_DEPTH) {
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        if (!d) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        read_depth(x, y, width, height, d);
        transfer_depth(d, (GLsizei)n);
        draw_depth_image(d, width, height);
        free(d);
        return;
    }
    if (gpu_copy_pixels(x, y, width, height))
        return;
    GLfloat *rgba = (GLfloat *)malloc(n * 4 * sizeof(GLfloat));
    if (!rgba) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    read_color_float(x, y, width, height, rgba);
    transfer_rgba(rgba, (GLsizei)n);
    draw_rgba_image(rgba, width, height);
    free(rgba);
}

// Accumulation buffer ----------------------------------------------------------

void APIENTRY glClearAccum(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    c->clearAccum[0] = clampf(r, -1.0f, 1.0f);
    c->clearAccum[1] = clampf(g, -1.0f, 1.0f);
    c->clearAccum[2] = clampf(b, -1.0f, 1.0f);
    c->clearAccum[3] = clampf(a, -1.0f, 1.0f);
}

void APIENTRY glAccum(GLenum op, GLfloat value)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (op != GL_ACCUM && op != GL_LOAD && op != GL_RETURN && op != GL_MULT && op != GL_ADD)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (c->fbo)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // a framebuffer object has no accumulation buffer
    if (!accum_alloc())
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    GLint x = 0, y = 0;
    GLsizei w = c->width, h = c->height;
    if (!clip_to_buffer(x, y, w, h, true))
        return;
    GLfloat *rgba = nullptr;
    if (op == GL_ACCUM || op == GL_LOAD || op == GL_RETURN) {
        rgba = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)w * h);
        if (!rgba)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    if (op == GL_ACCUM || op == GL_LOAD)
        read_color_float(x, y, w, h, rgba);
    for (GLsizei j = 0; j < h; j++) {
        int16_t *p = c->accum + ((size_t)(y + j) * c->width + x) * 4;
        GLfloat *s = rgba ? rgba + (size_t)j * w * 4 : nullptr;
        for (GLsizei i = 0; i < w * 4; i++) {
            GLfloat a = accum_load(p[i]);
            switch (op) {
            case GL_ACCUM:  p[i] = accum_store(a + value * s[i]); break;
            case GL_LOAD:   p[i] = accum_store(value * s[i]); break;
            case GL_ADD:    p[i] = accum_store(a + value); break;
            case GL_MULT:   p[i] = accum_store(a * value); break;
            case GL_RETURN: s[i] = clampf(a * value, 0.0f, 1.0f); break;
            }
        }
    }
    if (op == GL_RETURN)
        write_color_float(x, y, w, h, rgba, c->colorMask);
    free(rgba);
}

// Colour index state (an RGBA context keeps it for queries only) ---------------

void APIENTRY glIndexf(GLfloat c) { g_ctx->currentIndex = c; }
void APIENTRY glIndexd(GLdouble c) { g_ctx->currentIndex = (GLfloat)c; }
void APIENTRY glIndexi(GLint c) { g_ctx->currentIndex = (GLfloat)c; }
void APIENTRY glIndexs(GLshort c) { g_ctx->currentIndex = c; }
void APIENTRY glIndexub(GLubyte c) { g_ctx->currentIndex = c; }
void APIENTRY glIndexfv(const GLfloat *c) { g_ctx->currentIndex = c[0]; }
void APIENTRY glIndexdv(const GLdouble *c) { g_ctx->currentIndex = (GLfloat)c[0]; }
void APIENTRY glIndexiv(const GLint *c) { g_ctx->currentIndex = (GLfloat)c[0]; }
void APIENTRY glIndexsv(const GLshort *c) { g_ctx->currentIndex = c[0]; }
void APIENTRY glIndexubv(const GLubyte *c) { g_ctx->currentIndex = c[0]; }

void APIENTRY glIndexMask(GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->indexMask = mask;
}

void APIENTRY glClearIndex(GLfloat c)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->clearIndex = c;
}

} // extern "C"
