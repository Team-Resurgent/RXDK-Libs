/*
 * libgl: framebuffer objects (GL_EXT_framebuffer_object,
 * GL_EXT_packed_depth_stencil).
 *
 * The NV2A draws into a colour and a depth/stencil surface that are both
 * swizzled (power-of-two sides, rows of at least 64 bytes, pixels of the
 * same size: A8R8G8B8/X8R8G8B8 with D24S8, R5G6B5 with D16) or both linear.
 * (The XDK says it cannot render into a swizzled depth buffer; it can,
 * measured on the console with RXDK-Libs-Tests/HwProbe. With a swizzled colour
 * surface the depth goes into the swizzled layout whatever its format says,
 * so the two must agree.) fbo_validate picks a layout for the pair and draws
 * each attachment directly when it can be drawn in that layout: levels of
 * power-of-two colour and depth textures stay swizzled, with their mipmaps
 * and normalized coordinates; rectangles are linear; renderbuffers are
 * swizzled when their size allows and are converted when a pairing needs
 * the other layout. An attachment that cannot be drawn directly is drawn
 * into a stand-in surface of the chosen layout that is copied into the
 * texture when drawing to it ends (the framebuffer is unbound, changed or
 * deleted, or glGenerateMipmapEXT reads it): colour formats the NV2A cannot
 * render (luminance, alpha, 4444, 1555, ...), slices of 3D textures, rows
 * under 64 bytes, and partners of the wrong layout or pixel size.
 *
 * GL's window is drawn bottom-up on a top-down surface (the viewport flips
 * it), but a texture keeps GL row 0 in its first row. So while a
 * framebuffer object is bound libgl draws without the flip (flipY false):
 * the projection's y is negated instead, which also swaps the winding the
 * front face is judged by, and every CPU path addresses rows directly.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include <stdio.h>
#include <xgraphics.h>

namespace xgl {

struct Renderbuffer {
    GLuint name;
    GLenum internal;
    GLsizei width, height;
    D3DSurface *surf;                 // colour or depth/stencil
    bool swz;                         // surf is swizzled (power-of-two, rows >= 64 bytes)
    bool color, depth, stencil;
    int r, g, b, a, d, s;             // bits
    bool orphan;                      // deleted, still attached to an unbound framebuffer
};

struct Attachment {
    GLenum type;                      // GL_NONE, GL_TEXTURE, GL_RENDERBUFFER_EXT
    GLuint name;
    Texture *tex;
    Renderbuffer *rb;
    GLint level, face, zoffset;
};

struct Framebuffer {
    GLuint name;
    Attachment color, depth, stencil;
    GLenum drawBuffer, readBuffer;
    // Set up by fbo_validate:
    bool valid;                       // the surfaces below match the attachments
    GLenum status;
    GLsizei width, height;
    int depthBits, stencilBits;
    uint32_t colorGen, depthGen;      // storage generations they were taken from
    D3DSurface *rtColor, *rtDepth;    // what D3D draws into (owned references)
    D3DSurface *ownColor, *ownDepth;  // stand-ins libgl made (also in rt*)
    bool colorProxy, depthProxy;      // rt* is a stand-in to copy from
    bool swizzled;                    // the pair is swizzled (else linear)
    bool drawn;                       // drawn into since the last copy
};

static Framebuffer *lookup_fbo(GLuint name)
{
    return name ? (Framebuffer *)objmap_get(g_ctx->fboObjects, name) : nullptr;
}

static Renderbuffer *lookup_rb(GLuint name)
{
    return name ? (Renderbuffer *)objmap_get(g_ctx->rbObjects, name) : nullptr;
}

static void release_surface(D3DSurface *&s)
{
    if (s) {
        D3DResource_Release((D3DResource *)s);
        s = nullptr;
    }
}

static void fbo_release_surfaces(Framebuffer *f)
{
    // The GPU may still be drawing into them: their memory must not be
    // reused before it is done.
    if (f->rtColor || f->rtDepth || f->ownColor || f->ownDepth)
        gpu_idle();
    release_surface(f->rtColor);
    release_surface(f->rtDepth);
    release_surface(f->ownColor);
    release_surface(f->ownDepth);
    f->valid = false;
}

} // namespace xgl

// Not part of the API: set by RXDK-Libs-Tests/Piglit local/fbo-depth-bench to time
// the linear and stand-in paths against swizzled targets.
extern "C" int xgl_fbo_force_linear;
int xgl_fbo_force_linear = 0;

namespace xgl {

static void release_all_fbo_surfaces()
{
    objmap_each(g_ctx->fboObjects, [](void *o) { fbo_release_surfaces((Framebuffer *)o); });
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

static bool hw_color_format(D3DFORMAT f)
{
    return f == D3DFMT_A8R8G8B8 || f == D3DFMT_X8R8G8B8 || f == D3DFMT_R5G6B5;
}

static int format_bpp(D3DFORMAT f)
{
    return f == D3DFMT_R5G6B5 || f == D3DFMT_D16 ? 2 : 4;
}

static bool texture_level_defined(const Attachment &a)
{
    Texture *t = a.tex;
    if (!t || !t->tex || a.level >= t->levels)
        return false;
    return (t->definedLevels[a.face] & (1u << a.level)) != 0;
}

static void attachment_size(const Attachment &a, GLsizei &w, GLsizei &h)
{
    if (a.type == GL_RENDERBUFFER_EXT) {
        w = a.rb->width;
        h = a.rb->height;
    } else {
        w = a.tex->width >> a.level; if (w < 1) w = 1;
        h = a.tex->height >> a.level; if (h < 1) h = 1;
    }
}

static GLenum attachment_complete(const Attachment &a, bool wantColor)
{
    if (a.type == GL_NONE)
        return GL_FRAMEBUFFER_COMPLETE_EXT;
    if (a.type == GL_RENDERBUFFER_EXT) {
        if (!a.rb || !a.rb->surf)
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
        if (wantColor ? !a.rb->color : a.rb->color)
            return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
        return GL_FRAMEBUFFER_COMPLETE_EXT;
    }
    if (!texture_level_defined(a))
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    GLenum base = a.tex->baseFormat;
    if (wantColor ? (base != GL_RGB && base != GL_RGBA) : base != GL_DEPTH_COMPONENT)
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    if (a.tex->blockBytes)
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;   // compressed
    return GL_FRAMEBUFFER_COMPLETE_EXT;
}

static GLenum fbo_status(Framebuffer *f)
{
    GLenum st;
    if ((st = attachment_complete(f->color, true)) != GL_FRAMEBUFFER_COMPLETE_EXT ||
        (st = attachment_complete(f->depth, false)) != GL_FRAMEBUFFER_COMPLETE_EXT ||
        (st = attachment_complete(f->stencil, false)) != GL_FRAMEBUFFER_COMPLETE_EXT)
        return st;
    // A stencil texture is a packed depth/stencil one (GL_EXT_packed_depth_stencil).
    if (f->stencil.type == GL_TEXTURE && f->stencil.tex->internalFormat != GL_DEPTH_STENCIL_EXT &&
        f->stencil.tex->internalFormat != GL_DEPTH24_STENCIL8_EXT)
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    if (f->stencil.type == GL_RENDERBUFFER_EXT && !f->stencil.rb->stencil)
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    if (f->depth.type == GL_RENDERBUFFER_EXT && !f->depth.rb->depth)
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_EXT;
    const Attachment *all[3] = { &f->color, &f->depth, &f->stencil };
    GLsizei w = -1, h = -1;
    bool any = false;
    for (const Attachment *a : all) {
        if (a->type == GL_NONE)
            continue;
        GLsizei aw, ah;
        attachment_size(*a, aw, ah);
        if (any && (aw != w || ah != h))
            return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_EXT;
        w = aw; h = ah;
        any = true;
    }
    if (!any)
        return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_EXT;
    // The bound framebuffer's buffers are the context's (f's are saved
    // when it is unbound).
    bool bound = g_ctx->fbo == f;
    GLenum drawBuffer = bound ? g_ctx->drawBuffer : f->drawBuffer;
    GLenum readBuffer = bound ? g_ctx->readBuffer : f->readBuffer;
    if (drawBuffer != GL_NONE && f->color.type == GL_NONE)
        return GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER_EXT;
    if (readBuffer != GL_NONE && f->color.type == GL_NONE)
        return GL_FRAMEBUFFER_INCOMPLETE_READ_BUFFER_EXT;
    // The NV2A has one depth/stencil surface: separate depth and stencil
    // images cannot both be drawn.
    if (f->depth.type != GL_NONE && f->stencil.type != GL_NONE) {
        const Attachment &d = f->depth, &s = f->stencil;
        bool same = d.type == s.type &&
                    (d.type == GL_RENDERBUFFER_EXT
                         ? d.rb == s.rb
                         : d.tex == s.tex && d.level == s.level && d.face == s.face && d.zoffset == s.zoffset);
        if (!same)
            return GL_FRAMEBUFFER_UNSUPPORTED_EXT;
    }
    return GL_FRAMEBUFFER_COMPLETE_EXT;
}

static uint32_t attachment_gen(const Attachment &a)
{
    if (a.type == GL_TEXTURE && a.tex)
        return a.tex->storageGen;
    return 0;
}

// Takes the D3D surfaces for f's attachments (status must be complete).
// Stand-in surfaces are at least 16x16: a 1x1 linear render target gives the
// NV2A a surface pitch it rejects (NV097_SET_SURFACE_PITCH data error,
// measured). Drawing is clipped to the framebuffer's own size and only that
// part is copied back.
static UINT standin_dim(GLsizei v) { return v < 16 ? 16u : (UINT)v; }

static bool pot(GLsizei v)
{
    return v > 0 && (v & (v - 1)) == 0;
}

// A swizzled render target: power-of-two sides, rows of at least 64 bytes.
static bool swz_ok(GLsizei w, GLsizei h, int bpp)
{
    return pot(w) && pot(h) && w * bpp >= 64;
}

// The next power of two up. Swizzled surfaces of an image whose sides are
// not powers of two are this size, the image in their corner (as padded
// textures, ARB_texture_non_power_of_two); drawing is clipped to the image.
static GLsizei np2(GLsizei v)
{
    return xgl_store_side(v);           // as textures store such images
}

// The w x h image in the corner of a swizzled sw x sh surface, unswizzled
// into `out` (tight rows).
static void unswizzle_corner(const void *bits, GLsizei sw, GLsizei sh, GLsizei w, GLsizei h, int bpp, uint8_t *out)
{
    if (sw == w && sh == h) {
        XGUnswizzleRect(bits, w, h, nullptr, out, 0, nullptr, bpp);
        return;
    }
    uint8_t *all = (uint8_t *)malloc((size_t)sw * sh * bpp);
    if (!all)
        return;
    XGUnswizzleRect(bits, sw, sh, nullptr, all, 0, nullptr, bpp);
    for (GLsizei y = 0; y < h; y++)
        memcpy(out + (size_t)y * w * bpp, all + (size_t)y * sw * bpp, (size_t)w * bpp);
    free(all);
}

static D3DFORMAT swz_format(D3DFORMAT f)
{
    switch (f) {
    case D3DFMT_LIN_A8R8G8B8: return D3DFMT_A8R8G8B8;
    case D3DFMT_LIN_X8R8G8B8: return D3DFMT_X8R8G8B8;
    case D3DFMT_LIN_R5G6B5: return D3DFMT_R5G6B5;
    case D3DFMT_LIN_D24S8: return D3DFMT_D24S8;
    case D3DFMT_LIN_D16: return D3DFMT_D16;
    default: return f;
    }
}

static D3DFORMAT lin_format(D3DFORMAT f)
{
    switch (f) {
    case D3DFMT_A8R8G8B8: return D3DFMT_LIN_A8R8G8B8;
    case D3DFMT_X8R8G8B8: return D3DFMT_LIN_X8R8G8B8;
    case D3DFMT_R5G6B5: return D3DFMT_LIN_R5G6B5;
    case D3DFMT_D24S8: return D3DFMT_LIN_D24S8;
    case D3DFMT_D16: return D3DFMT_LIN_D16;
    default: return f;
    }
}

static int rb_bpp(const Renderbuffer *r)
{
    return (r->depth || r->stencil) ? (r->d == 16 ? 2 : 4) : 4;
}

// Puts a renderbuffer's surface in the other layout, keeping its contents.
// The framebuffer objects holding the old surface take the new one.
static void release_all_fbo_surfaces();
static bool rb_relayout(Renderbuffer *r, bool swz)
{
    if (!r->surf)
        return false;
    if (r->swz == swz)
        return true;
    int bpp = rb_bpp(r);
    GLsizei w = r->width, h = r->height, sw = np2(w), sh = np2(h);
    if (swz && !swz_ok(sw, sh, bpp))
        return false;
    D3DSURFACE_DESC d;
    D3DSurface_GetDesc(r->surf, &d);
    bool zs = r->depth || r->stencil;
    D3DSurface *ns = D3DDevice_CreateSurface2(swz ? sw : w, swz ? sh : h,
                                              zs ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET,
                                              swz ? swz_format(d.Format) : lin_format(d.Format));
    if (!ns)
        return false;
    gpu_idle();
    // Swizzled: the image in the corner of a power-of-two surface.
    uint8_t *tight = (uint8_t *)calloc((size_t)sw * sh, bpp);
    if (tight) {
        DWORD tiled = zs ? D3DLOCK_TILED : 0;
        D3DLOCKED_RECT a, b;
        D3DSurface_LockRect(r->surf, &a, nullptr, D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE | tiled);
        D3DSurface_LockRect(ns, &b, nullptr, D3DLOCK_NOOVERWRITE | tiled);
        if (swz) {
            for (GLsizei y = 0; y < h; y++)
                memcpy(tight + (size_t)y * sw * bpp, (const uint8_t *)a.pBits + (size_t)y * a.Pitch, (size_t)w * bpp);
            XGSwizzleRect(tight, 0, nullptr, b.pBits, sw, sh, nullptr, bpp);
        } else {
            unswizzle_corner(a.pBits, (GLsizei)d.Width, (GLsizei)d.Height, w, h, bpp, tight);
            for (GLsizei y = 0; y < h; y++)
                memcpy((uint8_t *)b.pBits + (size_t)y * b.Pitch, tight + (size_t)y * w * bpp, (size_t)w * bpp);
        }
        D3DSurface_UnlockRect(ns);
        D3DSurface_UnlockRect(r->surf);
        free(tight);
    }
    release_all_fbo_surfaces();          // they hold references to the old surface
    D3DResource_Release((D3DResource *)r->surf);
    r->surf = ns;
    r->swz = swz;
    return true;
}

// How a framebuffer's surfaces are set up (fbo_validate).
struct Plan {
    bool swz;                 // the layout of both surfaces
    bool colorDirect, depthDirect;
    bool linearize;           // make the depth texture linear first (texture_make_linear_depth)
};

static void fbo_validate(Framebuffer *f)
{
    fbo_release_surfaces(f);
    f->status = fbo_status(f);
    if (f->status != GL_FRAMEBUFFER_COMPLETE_EXT)
        return;
    const Attachment &ca = f->color;
    const Attachment &za = f->depth.type != GL_NONE ? f->depth : f->stencil;
    GLsizei w = 0, h = 0;
    attachment_size(ca.type != GL_NONE ? ca : za, w, h);
    f->width = w;
    f->height = h;
    f->colorProxy = f->depthProxy = false;

    // What each attachment can be drawn as, directly, and the size of its
    // swizzled surface (power-of-two sides: an image whose sides are not
    // powers of two is in the corner, ARB_texture_non_power_of_two).
    int cbpp = 0, zbpp = 0;
    GLsizei csw = np2(w), csh = np2(h), zsw = np2(w), zsh = np2(h);
    bool cSwz = false, cLin = false, cTex = ca.type == GL_TEXTURE;
    if (ca.type == GL_RENDERBUFFER_EXT) {
        cbpp = 4;
        cLin = true;
        cSwz = swz_ok(csw, csh, cbpp);
    } else if (cTex) {
        Texture *t = ca.tex;
        cbpp = format_bpp(t->fmt);
        bool hw = hw_color_format(t->fmt) && t->target != GL_TEXTURE_3D && t->target != GL_TEXTURE_1D;
        if (t->target == GL_TEXTURE_RECTANGLE_ARB) {
            cLin = hw;
        } else {
            texture_store_size(t, ca.level, &csw, &csh);
            cSwz = hw && swz_ok(csw, csh, cbpp);
        }
    }
    bool zSwz = false, zLin = false, zCanLinearize = false, zTex = za.type == GL_TEXTURE;
    f->depthBits = f->stencilBits = 0;
    if (za.type == GL_RENDERBUFFER_EXT) {
        zbpp = za.rb->d == 16 ? 2 : 4;
        zLin = true;
        zSwz = swz_ok(zsw, zsh, zbpp);
        f->depthBits = f->depth.type != GL_NONE ? za.rb->d : 0;
        f->stencilBits = f->stencil.type != GL_NONE ? za.rb->s : 0;
    } else if (zTex) {
        Texture *t = za.tex;
        zbpp = t->fmt == D3DFMT_D16 ? 2 : 4;
        f->depthBits = f->depth.type != GL_NONE ? (zbpp == 2 ? 16 : 24) : 0;
        // A packed depth/stencil texture attached as the stencil image too
        // (GL_EXT_packed_depth_stencil) has 8 stencil bits.
        f->stencilBits = (f->stencil.type == GL_TEXTURE && zbpp == 4) ? 8 : 0;
        if (t->target == GL_TEXTURE_RECTANGLE_ARB || t->linearDepth) {
            zLin = true;
        } else if (t->target == GL_TEXTURE_2D) {
            texture_store_size(t, za.level, &zsw, &zsh);
            zSwz = swz_ok(zsw, zsh, zbpp);
        }
        zCanLinearize = !zLin && t->target == GL_TEXTURE_2D && za.level == 0 && t->levels == 1 && !t->bdr &&
                        w * zbpp >= 64;
    }
    bool noC = ca.type == GL_NONE, noZ = za.type == GL_NONE;
    if (xgl_fbo_force_linear) {
        // Benchmarks: the linear and stand-in paths only, as before swizzled
        // depth targets.
        cSwz = zSwz = false;
    }

    // The first plan that works: everything direct (swizzled, then linear),
    // then the depth texture direct with a colour stand-in, then the colour
    // direct with a depth stand-in, then both stand-ins (linear). A
    // renderbuffer is never a stand-in (it has no texture to copy into).
    Plan plan;
    bool found = false;
    auto try_plan = [&](bool swz, bool cd, bool zd, bool lin) {
        if (found)
            return;
        if (!noC) {
            if (cd ? !(swz ? cSwz : cLin) : !cTex)
                return;
        }
        if (!noZ) {
            if (zd ? !(swz ? zSwz : (zLin || (lin && zCanLinearize))) : !zTex)
                return;
        }
        if (swz) {
            // Pixel sizes agree; stand-ins (and a missing colour surface)
            // take the partner's size and must be swizzle-able too.
            int cb = noC ? zbpp : cbpp, zb = noZ ? cb : zbpp;
            if (!noC && !cd && !noZ) cb = zb;
            if (!noZ && !zd && !noC) zb = cb;
            if (cb != zb && !noZ && !noC)
                return;
            // One surface size for the pair: the directly drawn images'.
            if (!noC && cd && !noZ && zd && (csw != zsw || csh != zsh))
                return;
            GLsizei sw = (!noC && cd) ? csw : (!noZ && zd) ? zsw : np2(w);
            GLsizei sh = (!noC && cd) ? csh : (!noZ && zd) ? zsh : np2(h);
            if (!swz_ok(sw, sh, cb ? cb : 4))
                return;
        }
        // Making the depth texture linear only applies to a depth texture
        // drawn directly that is not linear already.
        plan = { swz, !noC && cd, !noZ && zd, lin && zTex && zd && !zLin };
        found = true;
    };
    try_plan(true, true, true, false);
    try_plan(false, true, true, false);
    try_plan(false, true, true, true);
    // A swizzled pair with one stand-in: the stand-in takes the other
    // attachment's pixel size, so it goes on the side with fewer bits per
    // pixel (nothing is lost copying it back).
    if (cbpp > zbpp) {
        try_plan(true, true, false, false);  // swizzled colour, depth stand-in
        try_plan(true, false, true, false);  // swizzled depth texture, colour stand-in
    } else {
        try_plan(true, false, true, false);
        try_plan(true, true, false, false);
    }
    try_plan(false, false, true, true);
    try_plan(false, true, false, false);
    try_plan(false, false, false, false);
    if (!found) {
        f->status = GL_FRAMEBUFFER_UNSUPPORTED_EXT;
        return;
    }

    // The pixel size and surface size of a swizzled pair.
    int pairBpp = plan.colorDirect ? cbpp : (plan.depthDirect ? zbpp : (cbpp ? cbpp : 4));
    GLsizei pairW = plan.colorDirect ? csw : plan.depthDirect ? zsw : np2(w);
    GLsizei pairH = plan.colorDirect ? csh : plan.depthDirect ? zsh : np2(h);
    if (plan.linearize && !texture_make_linear_depth(za.tex))
        plan.depthDirect = false;            // a linear stand-in instead

    // Renderbuffers into the plan's layout first: a conversion releases
    // every framebuffer's surfaces (this one's included).
    bool zrbOk = za.type != GL_RENDERBUFFER_EXT || rb_relayout(za.rb, plan.swz);
    bool crbOk = ca.type != GL_RENDERBUFFER_EXT || rb_relayout(ca.rb, plan.swz);

    // Depth/stencil.
    if (za.type == GL_RENDERBUFFER_EXT) {
        if (zrbOk) {
            f->rtDepth = za.rb->surf;
            D3DResource_AddRef((D3DResource *)f->rtDepth);
        }
    } else if (zTex) {
        Texture *t = za.tex;
        if (plan.depthDirect) {
            f->rtDepth = D3DTexture_GetSurfaceLevel2((D3DTexture *)t->tex, t->linearDepth ? 0 : za.level);
        } else {
            D3DFORMAT sf = plan.swz ? (pairBpp == 2 ? D3DFMT_D16 : D3DFMT_D24S8)
                                    : (zbpp == 2 ? D3DFMT_LIN_D16 : D3DFMT_LIN_D24S8);
            f->ownDepth = plan.swz ? D3DDevice_CreateSurface2(pairW, pairH, D3DUSAGE_DEPTHSTENCIL, sf)
                                   : D3DDevice_CreateSurface2(standin_dim(w), standin_dim(h), D3DUSAGE_DEPTHSTENCIL, sf);
            f->rtDepth = f->ownDepth;
            if (f->rtDepth)
                D3DResource_AddRef((D3DResource *)f->rtDepth);
            f->depthProxy = true;
        }
    }

    // Colour.
    if (ca.type == GL_RENDERBUFFER_EXT) {
        if (crbOk) {
            f->rtColor = ca.rb->surf;
            D3DResource_AddRef((D3DResource *)f->rtColor);
        }
    } else if (cTex && plan.colorDirect) {
        Texture *t = ca.tex;
        if (t->target == GL_TEXTURE_CUBE_MAP)
            f->rtColor = D3DCubeTexture_GetCubeMapSurface2((D3DCubeTexture *)t->tex,
                                                           (D3DCUBEMAP_FACES)ca.face, ca.level);
        else
            f->rtColor = D3DTexture_GetSurfaceLevel2((D3DTexture *)t->tex, ca.level);
    } else {
        // A stand-in to copy into the texture, or (no colour image) a target
        // D3D needs but nothing is written to (draw buffer GL_NONE). In a
        // swizzled pair it is swizzled with the depth's pixel size.
        D3DFORMAT sf;
        if (plan.swz)
            sf = pairBpp == 2 ? D3DFMT_R5G6B5 : D3DFMT_A8R8G8B8;
        else
            sf = (noC && zbpp == 2) ? D3DFMT_LIN_R5G6B5 : D3DFMT_LIN_A8R8G8B8;
        f->ownColor = plan.swz ? D3DDevice_CreateSurface2(pairW, pairH, D3DUSAGE_RENDERTARGET, sf)
                               : D3DDevice_CreateSurface2(standin_dim(w), standin_dim(h), D3DUSAGE_RENDERTARGET, sf);
        f->rtColor = f->ownColor;
        if (f->rtColor)
            D3DResource_AddRef((D3DResource *)f->rtColor);
        f->colorProxy = cTex;
    }
    f->swizzled = plan.swz;
    if (!f->rtColor || (za.type != GL_NONE && !f->rtDepth)) {
        fbo_release_surfaces(f);
        f->status = GL_FRAMEBUFFER_UNSUPPORTED_EXT;      // out of memory
        return;
    }
    f->colorGen = attachment_gen(ca);
    f->depthGen = attachment_gen(za);
    f->valid = true;
}

// ---------------------------------------------------------------------------
// Copying stand-ins into their textures
// ---------------------------------------------------------------------------

static void copy_back(Framebuffer *f)
{
    if (!f->valid || !f->drawn)
        return;
    f->drawn = false;
    // Attachments drawn into directly need nothing: no wait for the GPU
    // (the texture is read later in the same push buffer, in order).
    if (!f->colorProxy && !f->depthProxy)
        return;
    gpu_idle();
    if (f->colorProxy && f->color.type == GL_TEXTURE && f->ownColor) {
        const Attachment &a = f->color;
        D3DSURFACE_DESC d;
        D3DSurface_GetDesc(f->ownColor, &d);
        bool swz = XGIsSwizzledFormat(d.Format) != FALSE;
        bool r565 = d.Format == D3DFMT_R5G6B5 || d.Format == D3DFMT_LIN_R5G6B5;
        int bpp = r565 ? 2 : 4;
        size_t n = (size_t)f->width * f->height;
        uint8_t *rgba = (uint8_t *)malloc(n * 4);
        uint8_t *raw = swz ? (uint8_t *)malloc(n * bpp) : nullptr;
        if (rgba && (!swz || raw)) {
            D3DLOCKED_RECT lr;
            D3DSurface_LockRect(f->ownColor, &lr, nullptr, D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE);
            if (swz)
                unswizzle_corner(lr.pBits, (GLsizei)d.Width, (GLsizei)d.Height, f->width, f->height, bpp, raw);
            for (GLsizei y = 0; y < f->height; y++) {
                const uint8_t *row = swz ? raw + (size_t)y * f->width * bpp : (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch;
                uint8_t *o = rgba + (size_t)y * f->width * 4;
                for (GLsizei x = 0; x < f->width; x++, o += 4) {
                    if (r565) {
                        uint16_t v;
                        memcpy(&v, row + x * 2, 2);
                        o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
                        o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
                        o[2] = (uint8_t)((v & 31) * 255 / 31);
                        o[3] = 255;
                    } else {
                        uint32_t v;
                        memcpy(&v, row + x * 4, 4);
                        o[0] = (uint8_t)(v >> 16); o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)v; o[3] = (uint8_t)(v >> 24);
                    }
                }
            }
            D3DSurface_UnlockRect(f->ownColor);
            texture_store_level(a.tex, a.face, a.level, a.zoffset, f->width, f->height, rgba, false);
        }
        free(rgba);
        free(raw);
    }
    if (f->depthProxy && f->ownDepth) {
        const Attachment &a = f->depth.type != GL_NONE ? f->depth : f->stencil;
        if (a.type == GL_TEXTURE) {
            // The stand-in may be swizzled, and of the other depth format
            // (a swizzled pair takes the colour's pixel size).
            D3DSURFACE_DESC d;
            D3DSurface_GetDesc(f->ownDepth, &d);
            bool swz = XGIsSwizzledFormat(d.Format) != FALSE;
            int sb = (d.Format == D3DFMT_D16 || d.Format == D3DFMT_LIN_D16) ? 2 : 4;
            int tb = a.tex->fmt == D3DFMT_D16 ? 2 : 4;
            size_t n = (size_t)f->width * f->height;
            uint8_t *src = (uint8_t *)malloc(n * sb);
            uint8_t *raw = (uint8_t *)malloc(n * tb);
            if (src && raw) {
                D3DLOCKED_RECT lr;
                D3DSurface_LockRect(f->ownDepth, &lr, nullptr,
                                    D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE | D3DLOCK_TILED);
                if (swz) {
                    unswizzle_corner(lr.pBits, (GLsizei)d.Width, (GLsizei)d.Height, f->width, f->height, sb, src);
                } else {
                    for (GLsizei y = 0; y < f->height; y++)
                        memcpy(src + (size_t)y * f->width * sb, (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch,
                               (size_t)f->width * sb);
                }
                D3DSurface_UnlockRect(f->ownDepth);
                if (sb == tb) {
                    memcpy(raw, src, n * tb);
                } else if (sb == 4) {            // D24S8 -> D16
                    for (size_t i = 0; i < n; i++) {
                        uint32_t v;
                        memcpy(&v, src + i * 4, 4);
                        uint16_t d16 = (uint16_t)(v >> 16);
                        memcpy(raw + i * 2, &d16, 2);
                    }
                } else {                         // D16 -> D24S8 (stencil 0)
                    for (size_t i = 0; i < n; i++) {
                        uint16_t d16;
                        memcpy(&d16, src + i * 2, 2);
                        uint32_t d24 = ((uint32_t)d16 << 8) | (d16 >> 8);
                        uint32_t v = d24 << 8;
                        memcpy(raw + i * 4, &v, 4);
                    }
                }
                texture_store_level(a.tex, a.face, a.level, 0, f->width, f->height, raw, true);
            }
            free(src);
            free(raw);
        }
    }
}

// ---------------------------------------------------------------------------
// Binding
// ---------------------------------------------------------------------------

// Points D3D at the bound framebuffer object's surfaces (or the window's).
static void framebuffer_apply()
{
    Context *c = g_ctx;
    Framebuffer *f = c->fbo;
    if (!f) {
        c->fboIncomplete = false;
        c->flipY = true;
        c->width = c->winWidth;
        c->height = c->winHeight;
        c->depthBits = c->winDepthBits;
        c->stencilBits = c->winStencilBits;
        apply_draw_buffer();
    } else {
        if (!f->valid || f->colorGen != attachment_gen(f->color) ||
            f->depthGen != attachment_gen(f->depth.type != GL_NONE ? f->depth : f->stencil))
            fbo_validate(f);
        c->fboIncomplete = !f->valid;
        c->flipY = false;
        if (f->valid) {
            D3DDevice_SetRenderTarget(f->rtColor, f->rtDepth);
            c->width = f->width;
            c->height = f->height;
            c->depthBits = f->depthBits;
            c->stencilBits = f->stencilBits;
        }
        c->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR;
    }
    raster_window_changed();
    c->dirty |= DIRTY_PROJECTION | DIRTY_CULL | DIRTY_TEXTURES;
    apply_polygon_stipple();
    apply_polygon_offset();             // its units are steps of this depth buffer
    apply_depth();
    apply_stencil();
    apply_blend();
    apply_multisample_state();
}

// glDrawBuffer/glReadBuffer changed the bound framebuffer's buffers, which
// can make it complete or incomplete.
void fbo_buffers_changed()
{
    Context *c = g_ctx;
    Framebuffer *f = c->fbo;
    if (!f)
        return;
    GLenum st = fbo_status(f);
    if (st != GL_FRAMEBUFFER_COMPLETE_EXT) {
        f->status = st;
        c->fboIncomplete = true;
    } else if (!f->valid) {
        framebuffer_apply();
    } else {
        f->status = st;
        c->fboIncomplete = false;
    }
}

void fbo_reapply()
{
    Framebuffer *f = g_ctx->fbo;
    if (f && f->valid)
        D3DDevice_SetRenderTarget(f->rtColor, f->rtDepth);
    g_ctx->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR;
}

// Before drawing: a texture an attachment uses may have new storage.
void fbo_check()
{
    Context *c = g_ctx;
    Framebuffer *f = c->fbo;
    if (!f)
        return;
    if (!f->valid || f->colorGen != attachment_gen(f->color) ||
        f->depthGen != attachment_gen(f->depth.type != GL_NONE ? f->depth : f->stencil))
        framebuffer_apply();
    f->drawn = true;
    if (f->color.type == GL_TEXTURE && f->color.tex) {
        f->color.tex->contentGen++;
        texture_gpu_written(f->color.tex);
    }
    const Attachment &za = f->depth.type != GL_NONE ? f->depth : f->stencil;
    if (za.type == GL_TEXTURE && za.tex) {
        za.tex->contentGen++;
        texture_gpu_written(za.tex);
    }
}

// The surface CPU pixel paths read or write (an added reference), or NULL
// for the window's.
D3DSurface *fbo_surface(bool depth)
{
    Framebuffer *f = g_ctx->fbo;
    if (!f || !f->valid)
        return nullptr;
    D3DSurface *s = depth ? f->rtDepth : f->rtColor;
    if (s)
        D3DResource_AddRef((D3DResource *)s);
    return s;
}

// The storage format of the bound framebuffer object's colour image, for
// the GL_*_BITS queries (a stand-in's format is not the image's).
D3DFORMAT fbo_color_format()
{
    Framebuffer *f = g_ctx->fbo;
    if (!f || f->color.type == GL_NONE)
        return D3DFMT_UNKNOWN;
    if (f->color.type == GL_TEXTURE)
        return f->color.tex ? f->color.tex->fmt : D3DFMT_UNKNOWN;
    if (!f->color.rb || !f->color.rb->surf)
        return D3DFMT_UNKNOWN;
    D3DSURFACE_DESC d;
    D3DSurface_GetDesc(f->color.rb->surf, &d);
    return d.Format;
}

// Whether the bound framebuffer object draws into swizzled surfaces (the
// NV2A clears those only whole).
bool fbo_swizzled()
{
    Framebuffer *f = g_ctx->fbo;
    return f && f->valid && f->swizzled;
}

// The size of the bound framebuffer object's surfaces (larger than the
// framebuffer when a padded image is drawn into, see np2).
void fbo_surface_size(GLsizei *w, GLsizei *h)
{
    Framebuffer *f = g_ctx->fbo;
    *w = g_ctx->width;
    *h = g_ctx->height;
    if (!f || !f->valid || !f->rtColor)
        return;
    D3DSURFACE_DESC d;
    D3DSurface_GetDesc(f->rtColor, &d);
    *w = (GLsizei)d.Width;
    *h = (GLsizei)d.Height;
}

GLuint fbo_binding() { return g_ctx->fbo ? g_ctx->fbo->name : 0; }
GLuint renderbuffer_binding() { return g_ctx->boundRb ? g_ctx->boundRb->name : 0; }

void fbo_mark_drawn()
{
    Framebuffer *f = g_ctx->fbo;
    if (!f)
        return;
    f->drawn = true;
    // A clear or CPU write into a padded texture level leaves its padding
    // to be made again before the texture is sampled.
    if (f->color.type == GL_TEXTURE)
        texture_gpu_written(f->color.tex);
    const Attachment &za = f->depth.type != GL_NONE ? f->depth : f->stencil;
    if (za.type == GL_TEXTURE)
        texture_gpu_written(za.tex);
}

static void detach_all(Framebuffer *f, Texture *t, Renderbuffer *rb)
{
    Attachment *as[3] = { &f->color, &f->depth, &f->stencil };
    bool changed = false;
    for (Attachment *a : as) {
        if ((t && a->type == GL_TEXTURE && a->tex == t) || (rb && a->type == GL_RENDERBUFFER_EXT && a->rb == rb)) {
            memset(a, 0, sizeof(*a));
            changed = true;
        }
    }
    if (changed) {
        fbo_release_surfaces(f);
        if (g_ctx->fbo == f)
            framebuffer_apply();
    }
}

// Whether any framebuffer object has t (or rb) attached.
static bool attached_anywhere(const Texture *t, const Renderbuffer *rb)
{
    static const Texture *s_t;
    static const Renderbuffer *s_rb;
    static bool s_found;
    s_t = t;
    s_rb = rb;
    s_found = false;
    objmap_each(g_ctx->fboObjects, [](void *o) {
        Framebuffer *f = (Framebuffer *)o;
        const Attachment *as[3] = { &f->color, &f->depth, &f->stencil };
        for (const Attachment *a : as)
            if ((s_t && a->type == GL_TEXTURE && a->tex == s_t) ||
                (s_rb && a->type == GL_RENDERBUFFER_EXT && a->rb == s_rb))
                s_found = true;
    });
    return s_found;
}

static void rb_destroy(Renderbuffer *r)
{
    gpu_idle();
    release_surface(r->surf);
    free(r);
}

// An attachment went: a deleted image no framebuffer object has any more
// is freed.
static void release_if_orphan(const Attachment &old)
{
    if (old.type == GL_TEXTURE && old.tex && old.tex->fboOrphan && !attached_anywhere(old.tex, nullptr))
        texture_destroy(old.tex);
    else if (old.type == GL_RENDERBUFFER_EXT && old.rb && old.rb->orphan && !attached_anywhere(nullptr, old.rb))
        rb_destroy(old.rb);
}

// A texture is being deleted (EXT_framebuffer_object 4.4.2.3): it is
// detached from the bound framebuffer object; framebuffer objects that are
// not bound keep it attached. True when one does: the texture is then kept,
// nameless, until its last attachment goes.
bool fbo_texture_deleted(Texture *t)
{
    Context *c = g_ctx;
    if (c->fbo) {
        copy_back(c->fbo);
        detach_all(c->fbo, t, nullptr);
    }
    if (!attached_anywhere(t, nullptr))
        return false;
    t->fboOrphan = true;
    return true;
}

void fbo_init()
{
    Context *c = g_ctx;
    c->flipY = true;
    c->winWidth = c->width;
    c->winHeight = c->height;
    c->winDepthBits = c->depthBits;
    c->winStencilBits = c->stencilBits;
}

void fbo_shutdown()
{
    Context *c = g_ctx;
    if (c->fbo) {
        // D3D draws to the window again (not to surfaces freed below).
        c->fbo = nullptr;
        c->drawBuffer = c->winDrawBuffer;
        apply_draw_buffer();
    }
    // Orphans (deleted, still attached) are freed once each.
    static Texture *s_orphanTex[16];
    static Renderbuffer *s_orphanRb[16];
    static int s_nt, s_nr;
    s_nt = s_nr = 0;
    objmap_each(c->fboObjects, [](void *o) {
        Framebuffer *f = (Framebuffer *)o;
        const Attachment *as[3] = { &f->color, &f->depth, &f->stencil };
        for (const Attachment *a : as) {
            if (a->type == GL_TEXTURE && a->tex && a->tex->fboOrphan) {
                bool seen = false;
                for (int i = 0; i < s_nt; i++)
                    seen = seen || s_orphanTex[i] == a->tex;
                if (!seen && s_nt < 16)
                    s_orphanTex[s_nt++] = a->tex;
            } else if (a->type == GL_RENDERBUFFER_EXT && a->rb && a->rb->orphan) {
                bool seen = false;
                for (int i = 0; i < s_nr; i++)
                    seen = seen || s_orphanRb[i] == a->rb;
                if (!seen && s_nr < 16)
                    s_orphanRb[s_nr++] = a->rb;
            }
        }
        fbo_release_surfaces(f);
        free(f);
    });
    objmap_destroy(c->fboObjects);
    for (int i = 0; i < s_nt; i++)
        texture_destroy(s_orphanTex[i]);
    for (int i = 0; i < s_nr; i++)
        rb_destroy(s_orphanRb[i]);
    names_destroy(c->fboNames);
    objmap_each(c->rbObjects, [](void *o) {
        Renderbuffer *r = (Renderbuffer *)o;
        release_surface(r->surf);
        free(r);
    });
    objmap_destroy(c->rbObjects);
    names_destroy(c->rbNames);
}

static bool attachment_enum(GLenum a, Attachment *&out, Framebuffer *f)
{
    switch (a) {
    case GL_COLOR_ATTACHMENT0_EXT:  out = &f->color; return true;
    case GL_DEPTH_ATTACHMENT_EXT:   out = &f->depth; return true;
    case GL_STENCIL_ATTACHMENT_EXT: out = &f->stencil; return true;
    }
    return false;
}

static void attach(Framebuffer *f, Attachment *a, const Attachment &v)
{
    if (g_ctx->fbo == f)
        copy_back(f);                  // what was drawn into the old image
    Attachment old = *a;
    *a = v;
    fbo_release_surfaces(f);
    if (g_ctx->fbo == f)
        framebuffer_apply();
    release_if_orphan(old);
}

static void framebuffer_texture(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                GLint level, GLint zoffset, int dims)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_FRAMEBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Framebuffer *f = c->fbo;
    Attachment *a;
    if (!f)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (!attachment_enum(attachment, a, f))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Attachment v;
    memset(&v, 0, sizeof(v));
    if (texture != 0) {
        Texture *t = lookup_texture(texture);
        if (!t)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        bool cubeFace = textarget >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && textarget <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
        GLenum want = cubeFace ? GL_TEXTURE_CUBE_MAP : textarget;
        bool okTarget = dims == 1 ? textarget == GL_TEXTURE_1D
                      : dims == 3 ? textarget == GL_TEXTURE_3D
                      : (textarget == GL_TEXTURE_2D || textarget == GL_TEXTURE_RECTANGLE_ARB || cubeFace);
        if (!okTarget)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if (t->target != want)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        // Levels up to log2 of the target's largest size (3D: 512).
        int maxLevels = dims == 3 ? 10 : kMaxTextureLevels;
        if (level < 0 || level >= maxLevels || (textarget == GL_TEXTURE_RECTANGLE_ARB && level != 0))
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        if (dims == 3 && (zoffset < 0 || zoffset >= 512))
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        v.type = GL_TEXTURE;
        v.name = texture;
        v.tex = t;
        v.level = level;
        v.face = cubeFace ? (GLint)(textarget - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
        v.zoffset = zoffset;
    }
    attach(f, a, v);
}

static bool rb_format(GLenum f, Renderbuffer &r, D3DFORMAT &fmt)
{
    r.r = r.g = r.b = r.a = r.d = r.s = 0;
    r.color = r.depth = r.stencil = false;
    switch (f) {
    case GL_RGB: case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5: case GL_RGB8: case GL_RGB10:
    case GL_RGB12: case GL_RGB16:
        fmt = D3DFMT_LIN_X8R8G8B8; r.color = true; r.r = r.g = r.b = 8;
        return true;
    case GL_RGBA: case GL_RGBA2: case GL_RGBA4: case GL_RGB5_A1: case GL_RGBA8: case GL_RGB10_A2:
    case GL_RGBA12: case GL_RGBA16:
        fmt = D3DFMT_LIN_A8R8G8B8; r.color = true; r.r = r.g = r.b = r.a = 8;
        return true;
    case GL_DEPTH_COMPONENT16:
        fmt = D3DFMT_LIN_D16; r.depth = true; r.d = 16;
        return true;
    case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32:
        fmt = D3DFMT_LIN_D24S8; r.depth = true; r.d = 24;
        return true;
    case GL_STENCIL_INDEX: case GL_STENCIL_INDEX1_EXT: case GL_STENCIL_INDEX4_EXT:
    case GL_STENCIL_INDEX8_EXT: case GL_STENCIL_INDEX16_EXT:
        fmt = D3DFMT_LIN_D24S8; r.stencil = true; r.s = 8;
        return true;
    case GL_DEPTH_STENCIL_EXT: case GL_DEPTH24_STENCIL8_EXT:
        fmt = D3DFMT_LIN_D24S8; r.depth = r.stencil = true; r.d = 24; r.s = 8;
        return true;
    }
    return false;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glGenFramebuffersEXT(GLsizei n, GLuint *ids)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++)
        ids[i] = names_gen(g_ctx->fboNames);
}

void APIENTRY glDeleteFramebuffersEXT(GLsizei n, const GLuint *ids)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++) {
        Framebuffer *f = lookup_fbo(ids[i]);
        if (f) {
            if (c->fbo == f)
                glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
            objmap_remove(c->fboObjects, ids[i]);
            fbo_release_surfaces(f);
            Attachment as[3] = { f->color, f->depth, f->stencil };
            free(f);
            // One image can be attached twice (a packed depth/stencil
            // texture as depth and stencil): each is let go once.
            for (int k = 0; k < 3; k++) {
                bool seen = false;
                for (int j = 0; j < k; j++)
                    seen = seen || (as[j].type == as[k].type && as[j].tex == as[k].tex && as[j].rb == as[k].rb);
                if (!seen)
                    release_if_orphan(as[k]);
            }
        }
        if (ids[i])
            names_free(c->fboNames, ids[i]);
    }
}

GLboolean APIENTRY glIsFramebufferEXT(GLuint id)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    return lookup_fbo(id) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glBindFramebufferEXT(GLenum target, GLuint id)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_FRAMEBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Framebuffer *f = nullptr;
    if (id) {
        f = lookup_fbo(id);
        if (!f) {
            f = (Framebuffer *)calloc(1, sizeof(Framebuffer));
            if (!f || !names_mark(c->fboNames, id) || !objmap_put(c->fboObjects, id, f)) {
                free(f);
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            }
            f->name = id;
            f->drawBuffer = f->readBuffer = GL_COLOR_ATTACHMENT0_EXT;
        }
    }
    if (c->fbo == f)
        return;
    // Leave the old one: copy stand-ins back, keep its draw/read buffers.
    if (c->fbo) {
        copy_back(c->fbo);
        c->fbo->drawBuffer = c->drawBuffer;
        c->fbo->readBuffer = c->readBuffer;
    } else {
        c->winDrawBuffer = c->drawBuffer;
        c->winReadBuffer = c->readBuffer;
        c->winWidth = c->width;
        c->winHeight = c->height;
        c->winDepthBits = c->depthBits;
        c->winStencilBits = c->stencilBits;
    }
    c->fbo = f;
    if (f) {
        c->drawBuffer = f->drawBuffer;
        c->readBuffer = f->readBuffer;
    } else {
        c->drawBuffer = c->winDrawBuffer;
        c->readBuffer = c->winReadBuffer;
    }
    framebuffer_apply();
}

GLenum APIENTRY glCheckFramebufferStatusEXT(GLenum target)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return 0;
    }
    if (target != GL_FRAMEBUFFER_EXT) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    if (!c->fbo)
        return GL_FRAMEBUFFER_COMPLETE_EXT;
    Framebuffer *f = c->fbo;
    f->drawBuffer = c->drawBuffer;
    f->readBuffer = c->readBuffer;
    GLenum st = fbo_status(f);
    if (st == GL_FRAMEBUFFER_COMPLETE_EXT && !f->valid) {
        framebuffer_apply();
        st = f->status;
    }
    return st;
}

void APIENTRY glFramebufferTexture1DEXT(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                        GLint level)
{
    framebuffer_texture(target, attachment, textarget, texture, level, 0, 1);
}

void APIENTRY glFramebufferTexture2DEXT(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                        GLint level)
{
    framebuffer_texture(target, attachment, textarget, texture, level, 0, 2);
}

void APIENTRY glFramebufferTexture3DEXT(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                        GLint level, GLint zoffset)
{
    framebuffer_texture(target, attachment, textarget, texture, level, zoffset, 3);
}

void APIENTRY glFramebufferRenderbufferEXT(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_FRAMEBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Framebuffer *f = c->fbo;
    if (!f)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    Attachment *a;
    if (!attachment_enum(attachment, a, f))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Attachment v;
    memset(&v, 0, sizeof(v));
    if (rb != 0) {
        if (rbtarget != GL_RENDERBUFFER_EXT)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        Renderbuffer *r = lookup_rb(rb);
        if (!r)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        v.type = GL_RENDERBUFFER_EXT;
        v.name = rb;
        v.rb = r;
    }
    attach(f, a, v);
}

void APIENTRY glGetFramebufferAttachmentParameterivEXT(GLenum target, GLenum attachment, GLenum pname,
                                                       GLint *params)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_FRAMEBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Framebuffer *f = c->fbo;
    if (!f)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    Attachment *a;
    if (!attachment_enum(attachment, a, f))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    switch (pname) {
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT:
        params[0] = (GLint)a->type;
        return;
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT:
        if (a->type == GL_NONE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = (GLint)a->name;
        return;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_EXT:
        if (a->type != GL_TEXTURE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = a->level;
        return;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE_EXT:
        if (a->type != GL_TEXTURE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = a->tex->target == GL_TEXTURE_CUBE_MAP ? (GLint)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + a->face) : 0;
        return;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_3D_ZOFFSET_EXT:
        if (a->type != GL_TEXTURE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = a->zoffset;
        return;
    }
    GL_ERROR_RETURN(GL_INVALID_ENUM);
}

void APIENTRY glGenerateMipmapEXT(GLenum target)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_TEXTURE_1D && target != GL_TEXTURE_2D && target != GL_TEXTURE_3D &&
        target != GL_TEXTURE_CUBE_MAP)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (c->fbo)
        copy_back(c->fbo);                // a stand-in may hold the newest image
    texture_generate_mipmap(target);
}

void APIENTRY glGenRenderbuffersEXT(GLsizei n, GLuint *ids)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++)
        ids[i] = names_gen(g_ctx->rbNames);
}

void APIENTRY glDeleteRenderbuffersEXT(GLsizei n, const GLuint *ids)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++) {
        Renderbuffer *r = lookup_rb(ids[i]);
        if (r) {
            // Detached from the bound framebuffer object only; one that is
            // not bound keeps it (EXT_framebuffer_object 4.4.2.1), nameless.
            if (c->fbo)
                detach_all(c->fbo, nullptr, r);
            if (c->boundRb == r)
                c->boundRb = nullptr;
            objmap_remove(c->rbObjects, ids[i]);
            if (attached_anywhere(nullptr, r))
                r->orphan = true;
            else
                rb_destroy(r);
        }
        if (ids[i])
            names_free(c->rbNames, ids[i]);
    }
}

GLboolean APIENTRY glIsRenderbufferEXT(GLuint id)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    return lookup_rb(id) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glBindRenderbufferEXT(GLenum target, GLuint id)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_RENDERBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Renderbuffer *r = nullptr;
    if (id) {
        r = lookup_rb(id);
        if (!r) {
            r = (Renderbuffer *)calloc(1, sizeof(Renderbuffer));
            if (!r || !names_mark(c->rbNames, id) || !objmap_put(c->rbObjects, id, r)) {
                free(r);
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            }
            r->name = id;
            r->internal = GL_RGBA;
        }
    }
    c->boundRb = r;
}

void APIENTRY glRenderbufferStorageEXT(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_RENDERBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Renderbuffer tmp;
    memset(&tmp, 0, sizeof(tmp));       // copied whole into the renderbuffer below
    D3DFORMAT fmt;
    if (!rb_format(internalformat, tmp, fmt))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (width < 0 || height < 0 || width > kMaxTextureSize || height > kMaxTextureSize)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Renderbuffer *r = c->boundRb;
    if (!r)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    gpu_idle();
    release_surface(r->surf);
    GLuint name = r->name;
    *r = tmp;
    r->name = name;
    r->internal = internalformat;
    r->width = width;
    r->height = height;
    if (width > 0 && height > 0) {
        // Swizzled when the size allows (it then pairs with power-of-two
        // texture levels); fbo_validate converts it if a pairing needs the
        // other layout.
        r->swz = swz_ok(np2(width), np2(height), rb_bpp(r));
        r->surf = D3DDevice_CreateSurface2(r->swz ? np2(width) : width, r->swz ? np2(height) : height,
                                           r->color ? D3DUSAGE_RENDERTARGET : D3DUSAGE_DEPTHSTENCIL,
                                           r->swz ? swz_format(fmt) : fmt);
        if (!r->surf) {
            r->width = r->height = 0;
            set_error(GL_OUT_OF_MEMORY);
        }
    }
    // Framebuffer objects using it take the new surface.
    objmap_each(c->fboObjects, [](void *o) {
        Framebuffer *f = (Framebuffer *)o;
        fbo_release_surfaces(f);
    });
    if (c->fbo)
        framebuffer_apply();
}

void APIENTRY glGetRenderbufferParameterivEXT(GLenum target, GLenum pname, GLint *params)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_RENDERBUFFER_EXT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Renderbuffer *r = c->boundRb;
    if (!r)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    switch (pname) {
    case GL_RENDERBUFFER_WIDTH_EXT: params[0] = r->width; return;
    case GL_RENDERBUFFER_HEIGHT_EXT: params[0] = r->height; return;
    case GL_RENDERBUFFER_INTERNAL_FORMAT_EXT: params[0] = (GLint)r->internal; return;
    case GL_RENDERBUFFER_RED_SIZE_EXT: params[0] = r->r; return;
    case GL_RENDERBUFFER_GREEN_SIZE_EXT: params[0] = r->g; return;
    case GL_RENDERBUFFER_BLUE_SIZE_EXT: params[0] = r->b; return;
    case GL_RENDERBUFFER_ALPHA_SIZE_EXT: params[0] = r->a; return;
    case GL_RENDERBUFFER_DEPTH_SIZE_EXT: params[0] = r->d; return;
    case GL_RENDERBUFFER_STENCIL_SIZE_EXT: params[0] = r->s; return;
    }
    GL_ERROR_RETURN(GL_INVALID_ENUM);
}

} // extern "C"
