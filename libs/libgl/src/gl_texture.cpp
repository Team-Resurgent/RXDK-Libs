/*
 * libgl: texture objects (1D, 2D, 3D, cube maps; uncompressed, S3TC and
 * depth formats), image specification and readback, and the per-draw
 * texture-stage setup.
 *
 * GL textures become NV2A textures: swizzled for the uncompressed and depth
 * formats (the GPU's native layout), 4x4 blocks for S3TC. Images go through
 * GL's pixel pipeline (unpack and pixel transfer) into the storage format
 * and are swizzled straight into the locked level, so libgl keeps no
 * CPU-side copy. A texture is created with the levels it needs and grows to
 * a full mip chain the first time a level beyond them is given.
 *
 * Hardware mapping:
 *  - 1D textures are 2D textures one texel high.
 *  - Addressing is the NV2A's own, which has GL's modes: GL_CLAMP is the
 *    real GL_CLAMP (CLAMP_OGL), plus edge, border and mirrored repeat.
 *  - 3D textures sample with PROJECT3D, cube maps with CUBEMAP; GL and the
 *    NV2A pick cube faces the same way, so face images are stored as given.
 *  - Rectangle textures (GL_ARB/NV_texture_rectangle) are the NV2A's
 *    linear textures, which take texel coordinates as GL does for them:
 *    one level, clamp modes only, uploaded row by row (no swizzling).
 *  - Paletted textures (GL_EXT_paletted_texture) are the NV2A's P8
 *    textures: 8-bit indices and a 256-entry D3D palette per texture (a
 *    smaller colour table repeats, as GL masks the index with its size).
 *  - A depth texture with GL_TEXTURE_COMPARE_MODE GL_NONE is read through a
 *    second texture header over the same memory with a colour format (the
 *    NV2A compares every depth-format texture): 16-bit depth as A8L8, 24-bit
 *    as A8R8G8B8 (the top 8 bits of the depth in alpha). A combiner stage
 *    copies that channel to all four before the unit's own stage.
 *  - Depth textures (GL 1.4) use the NV2A shadow-map lookup in PROJECT3D
 *    mode: the texel's depth is compared with r/q by
 *    NV097_SET_SHADOW_DEPTH_FUNC (D3DRS_SHADOWFUNC, operands texel first).
 *    The texture matrix scales r to the depth format's range.
 *  - BASE_LEVEL/MIN_LOD/MAX_LOD/MAX_LEVEL become the NV2A's LOD clamps
 *    (NV097_SET_TEXTURE_CONTROL0), which D3D only exposes as a whole
 *    "max mip level"; libgl writes the register after D3D (see
 *    texture_overrides).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include "gl_pixels.h"
#include "gl_s3tc.h"

namespace xgl {

static const int kMax3DSize = 512;

// A texture stage state, set only when it changes. D3D marks the stage dirty
// for every write, even of the value it already has, and then sends the
// stage's whole state (and, for COLOROP, the combiners) to the GPU again
// before the next draw. The deferred states are kept in D3D__TextureState,
// so they are compared with what D3D has; the others are written through.
static inline void tss(DWORD s, D3DTEXTURESTAGESTATETYPE type, DWORD v)
{
    D3DDevice_SetTextureStageState(s, type, v);
}


static int target_index(GLenum target)
{
    switch (target) {
    case GL_TEXTURE_1D: return TEX_1D;
    case GL_TEXTURE_2D: return TEX_2D;
    case GL_TEXTURE_3D: return TEX_3D;
    case GL_TEXTURE_CUBE_MAP: return TEX_CUBE;
    case GL_TEXTURE_RECTANGLE_ARB: return TEX_RECT;
    }
    return -1;
}

static GLenum target_enum(int ti)
{
    static const GLenum e[TEX_TARGETS] = { GL_TEXTURE_1D, GL_TEXTURE_2D, GL_TEXTURE_3D, GL_TEXTURE_CUBE_MAP,
                                           GL_TEXTURE_RECTANGLE_ARB };
    return e[ti];
}

static inline bool is_rect(GLenum target)
{
    return target == GL_TEXTURE_RECTANGLE_ARB || target == GL_PROXY_TEXTURE_RECTANGLE_ARB;
}

// Rows in memory one after another (rectangles, and 2D depth textures a
// framebuffer object draws into), not swizzled.
static inline bool linear_storage(const Texture *t)
{
    return t->target == GL_TEXTURE_RECTANGLE_ARB || t->linearDepth;
}

static uint8_t *read_level_linear(Texture *t, int face, int level);
static void write_level(Texture *t, int face, int level, GLint x, GLint y, GLint z,
                        GLsizei w, GLsizei h, GLsizei d, const uint8_t *lin);

// The NV2A's 2D swizzle: the bits of x and y interleaved, x first, while
// both last (as gl_pixels.cpp reads swizzled surfaces).
static void swizzle_masks(uint32_t w, uint32_t h, uint32_t &mx, uint32_t &my)
{
    mx = my = 0;
    uint32_t bit = 1, m = 1;
    bool more = true;
    while (more) {
        more = false;
        if (bit < w) { mx |= m; m <<= 1; more = true; }
        if (bit < h) { my |= m; m <<= 1; more = true; }
        bit <<= 1;
    }
}

static uint32_t swizzle_spread(uint32_t mask, uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = 1; v && bit; bit <<= 1) {
        if (mask & bit) {
            if (v & 1)
                r |= bit;
            v >>= 1;
        }
    }
    return r;
}

// The even bits of v, packed together (the x of a Morton index).
static inline uint32_t morton_even(uint32_t v)
{
    v &= 0x55555555u;
    v = (v ^ (v >> 1)) & 0x33333333u;
    v = (v ^ (v >> 2)) & 0x0f0f0f0fu;
    v = (v ^ (v >> 4)) & 0x00ff00ffu;
    return (v ^ (v >> 8)) & 0x0000ffffu;
}

template <unsigned B> static inline void swz_texel(uint8_t *d, const uint8_t *s)
{
    if (B == 4)
        *(uint32_t *)d = *(const uint32_t *)s;
    else if (B == 2)
        *(uint16_t *)d = *(const uint16_t *)s;
    else
        memcpy(d, s, B);
}

// A 4x4 block of linear texels at `a` (rows `pitch` bytes apart) into the 16
// consecutive texels of a swizzled level that hold it. With both sides of
// the level at least 4, an index's low bits are x0 y0 x1 y1.
template <unsigned B>
static inline void swizzle_block(uint8_t *dst, const uint8_t *a, size_t pitch)
{
    for (uint32_t q = 0; q < 4; q++) {
        const uint8_t *p = a + (size_t)(q >> 1) * 2 * pitch + (size_t)(q & 1) * 2 * B;
        swz_texel<B>(dst, p);
        swz_texel<B>(dst + B, p + B);
        swz_texel<B>(dst + 2 * B, p + pitch);
        swz_texel<B>(dst + 3 * B, p + pitch + B);
        dst += 4 * B;
    }
}

// A whole w x h level (powers of two, both at least 4) from linear rows into
// swizzled order: the layout of swizzle_masks. The low bits of a texel's
// index interleave x and y up to the smaller side s; the bits above belong to
// the longer side. So the level is a row (or column) of s x s Morton tiles,
// copied here in 4x4 blocks of 16 consecutive texels, writing the
// destination in order (texture memory is write-combined).
template <unsigned B>
static void swizzle_level(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h)
{
    const uint32_t s = w < h ? w : h;
    const uint32_t tiles = (w > h ? w : h) / s, blocks = (s / 4) * (s / 4);
    const size_t pitch = (size_t)w * B;
    for (uint32_t t = 0; t < tiles; t++) {
        const uint8_t *tile = w > h ? src + (size_t)t * s * B : src + (size_t)t * s * pitch;
        for (uint32_t j = 0; j < blocks; j++, dst += 16 * B)
            swizzle_block<B>(dst, tile + (size_t)morton_even(j >> 1) * 4 * pitch + (size_t)morton_even(j) * 4 * B,
                             pitch);
    }
}

// A w x h rectangle at (x, y), all multiples of 4, of linear texels (rows
// `pitch` bytes apart) into a swizzled level with masks mx, my (both sides
// at least 4): block by block. A block's first index is the x and y parts
// spread by the masks; stepping x (or y) by 4 is a masked add.
template <unsigned B>
static void swizzle_rect(uint8_t *dst, uint32_t mx, uint32_t my, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         const uint8_t *src, size_t pitch)
{
    const uint32_t sx4 = swizzle_spread(mx, 4), sy4 = swizzle_spread(my, 4), ox0 = swizzle_spread(mx, x);
    uint32_t oy = swizzle_spread(my, y);
    for (uint32_t r = 0; r < h; r += 4, src += 4 * pitch) {
        uint32_t ox = ox0;
        for (uint32_t q = 0; q < w; q += 4) {
            swizzle_block<B>(dst + (size_t)(ox | oy) * B, src + (size_t)q * B, pitch);
            ox = ((ox | ~mx) + sx4) & mx;
        }
        oy = ((oy | ~my) + sy4) & my;
    }
}

// swizzle_rect for `bpp`-byte texels; false if this path does not take the
// rectangle (not 4-aligned, or a side of the level under 4).
static bool swizzle_rect_bpp(uint8_t *dst, uint32_t sw, uint32_t sh, uint32_t x, uint32_t y, uint32_t w,
                             uint32_t h, const uint8_t *src, size_t pitch, uint32_t bpp)
{
    if (sw < 4 || sh < 4 || ((x | y | w | h) & 3))
        return false;
    uint32_t mx, my;
    swizzle_masks(sw, sh, mx, my);
    switch (bpp) {
    case 1: swizzle_rect<1>(dst, mx, my, x, y, w, h, src, pitch); return true;
    case 2: swizzle_rect<2>(dst, mx, my, x, y, w, h, src, pitch); return true;
    case 4: swizzle_rect<4>(dst, mx, my, x, y, w, h, src, pitch); return true;
    case 8: swizzle_rect<8>(dst, mx, my, x, y, w, h, src, pitch); return true;
    case 16: swizzle_rect<16>(dst, mx, my, x, y, w, h, src, pitch); return true;
    }
    return false;
}

// Swizzles a whole level of `bpp`-byte texels; false if this path does not
// take it (the caller uses XGSwizzleRect).
static bool swizzle_whole_level(uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t bpp)
{
    if (w < 4 || h < 4 || (w & (w - 1)) || (h & (h - 1)))
        return false;
    switch (bpp) {
    case 1: swizzle_level<1>(dst, src, w, h); return true;
    case 2: swizzle_level<2>(dst, src, w, h); return true;
    case 4: swizzle_level<4>(dst, src, w, h); return true;
    }   // XGSwizzleRect lays 8- and 16-byte texels out otherwise
    return false;
}

// A rectangle texture starts out clamped to the edge with linear filtering.
static void target_defaults(Texture *t)
{
    if (t->target == GL_TEXTURE_RECTANGLE_ARB) {
        t->wrapS = t->wrapT = t->wrapR = GL_CLAMP_TO_EDGE;
        t->minFilter = GL_LINEAR;
    }
}

// The NV2A's linear (unswizzled) counterpart of a storage format.
static D3DFORMAT lin_fmt(D3DFORMAT f)
{
    switch (f) {
    case D3DFMT_A8R8G8B8: return D3DFMT_LIN_A8R8G8B8;
    case D3DFMT_X8R8G8B8: return D3DFMT_LIN_X8R8G8B8;
    case D3DFMT_R5G6B5:   return D3DFMT_LIN_R5G6B5;
    case D3DFMT_A1R5G5B5: return D3DFMT_LIN_A1R5G5B5;
    case D3DFMT_A4R4G4B4: return D3DFMT_LIN_A4R4G4B4;
    case D3DFMT_A8:       return D3DFMT_LIN_A8;
    case D3DFMT_L8:       return D3DFMT_LIN_L8;
    case D3DFMT_A8L8:     return D3DFMT_LIN_A8L8;
    case D3DFMT_AL8:      return D3DFMT_LIN_AL8;
    case D3DFMT_D24S8:    return D3DFMT_LIN_D24S8;
    case D3DFMT_D16:      return D3DFMT_LIN_D16;
    default:              return f;
    }
}

static void palette_release(Palette &p);
static inline const Palette &texture_palette(const Texture *t)
{
    return g_ctx->sharedPaletteEnabled ? g_ctx->sharedPalette : t->pal;
}
static void decode_texels(const uint8_t *s, size_t n, D3DFORMAT fmt, GLenum base, uint8_t *o);

static bool is_cube_face(GLenum target)
{
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
}

// ---------------------------------------------------------------------------
// Object table
// ---------------------------------------------------------------------------

static void tex_defaults(Texture *t, GLuint name)
{
    memset(t, 0, sizeof(*t));
    t->name = name;
    t->minFilter = GL_NEAREST_MIPMAP_LINEAR;
    t->magFilter = GL_LINEAR;
    t->wrapS = t->wrapT = t->wrapR = GL_REPEAT;
    t->priority = 1.0f;
    t->internalFormat = 1;
    t->minLod = -1000.0f;
    t->maxLod = 1000.0f;
    t->maxLevel = 1000;
    t->maxAnisotropy = 1.0f;
    t->compareMode = GL_NONE;
    t->compareFunc = GL_LEQUAL;
    t->depthMode = GL_LUMINANCE;
}

void texture_init()
{
    Context *c = g_ctx;
    for (int ti = 0; ti < TEX_TARGETS; ti++) {
        tex_defaults(&c->defaultTex[ti], 0);
        c->defaultTex[ti].target = target_enum(ti);
        target_defaults(&c->defaultTex[ti]);
    }
    for (int u = 0; u < kMaxUnits; u++) {
        TexUnit &tu = c->unit[u];
        for (int ti = 0; ti < TEX_TARGETS; ti++) {
            tu.enabled[ti] = false;
            tu.bound[ti] = &c->defaultTex[ti];
        }
        tu.lodBias = 0.0f;
        tu.shaderOp = GL_NONE;
        tu.prevInput = GL_TEXTURE0;
        tu.dotMapping = GL_UNSIGNED_IDENTITY_NV;
        for (int k = 0; k < 4; k++)
            tu.cullModes[k] = GL_GEQUAL;
        tu.offsetMatrix[0] = 1.0f; tu.offsetMatrix[1] = 0.0f;
        tu.offsetMatrix[2] = 0.0f; tu.offsetMatrix[3] = 1.0f;
        tu.offsetScale = 1.0f;
        tu.offsetBias = 0.0f;
        tu.constEye[0] = 0.0f; tu.constEye[1] = 0.0f; tu.constEye[2] = -1.0f;
        tu.envMode = GL_MODULATE;
        memset(tu.envColor, 0, sizeof(tu.envColor));
        tu.combineRGB = tu.combineAlpha = GL_MODULATE;
        tu.combineSrcRGB[0] = tu.combineSrcAlpha[0] = GL_TEXTURE;
        tu.combineSrcRGB[1] = tu.combineSrcAlpha[1] = GL_PREVIOUS;
        tu.combineSrcRGB[2] = tu.combineSrcAlpha[2] = GL_CONSTANT;
        tu.combineSrcRGB[3] = tu.combineSrcAlpha[3] = GL_ZERO;
        tu.combineOpRGB[3] = GL_ONE_MINUS_SRC_COLOR;
        tu.combineOpAlpha[3] = GL_ONE_MINUS_SRC_ALPHA;
        tu.combineOpRGB[0] = tu.combineOpRGB[1] = GL_SRC_COLOR;
        tu.combineOpRGB[2] = GL_SRC_ALPHA;
        tu.combineOpAlpha[0] = tu.combineOpAlpha[1] = tu.combineOpAlpha[2] = GL_SRC_ALPHA;
        tu.rgbScale = tu.alphaScale = 1;
        c->stageOfUnit[u] = -1;
        c->texReg[u] = u;
        c->texReg2[u] = -1;
        c->texInCount[u] = 0;
    }
}

static void border_free_hw(Texture *t);
static void border_free_level(Texture *t, int face, int level);
static void border_free_all(Texture *t);
static void free_all_detached(Texture *t);

static void tex_forget(D3DBaseTexture *x);   // texture storage use tracking (lock_level)
static void convert_shutdown();               // convert_image's buffers
static void tex_use_reset();
static void tex_bind_reset();                 // flush_texture_bindings' record

static void release_npot_view(Texture *t)
{
    if (!t->npotView)
        return;
    gpu_idle();
    for (int s = 0; s < kMaxUnits; s++)
        D3DDevice_SetTexture(s, nullptr);
    g_ctx->dirty |= DIRTY_TEXTURES;
    D3DResource_Release((D3DResource *)t->npotView);
    t->npotView = nullptr;
    t->npotViewGen = 0;
}

static void release_storage(Texture *t)
{
    t->storageGen++;
    t->linearDepth = false;
    release_npot_view(t);
    border_free_hw(t);
    if (t->depthAlias) {
        gpu_idle();
        for (int s = 0; s < kMaxUnits; s++)
            D3DDevice_SetTexture(s, nullptr);
        free(t->depthAlias);
        t->depthAlias = nullptr;
    }
    if (t->tex) {
        gpu_idle();
        tex_forget(t->tex);
        // Make sure no stage still points at it.
        for (int s = 0; s < kMaxUnits; s++)
            D3DDevice_SetTexture(s, nullptr);
        g_ctx->dirty |= DIRTY_TEXTURES;
        D3DResource_Release((D3DResource *)t->tex);
        t->tex = nullptr;
    }
    t->levels = 0;
    memset(t->definedLevels, 0, sizeof(t->definedLevels));
}

// A 1x1 texture bound to user clip-plane stages. CLIPPLANE never samples
// it, but a stage with no texture is a disabled texture unit
// (NV097_SET_TEXTURE_CONTROL0), and its coordinates do not reach the test.
static D3DTexture *s_clipTex;

// GL_POINT_SMOOTH: a 64x64 disc, alpha = coverage with a one-texel ramp at
// the edge, white colour (see round_points_active). For attenuated points,
// whose sprite is the point itself.
static D3DTexture *s_discTex;

// A round point of diameter d (apply_point_line): its sprite is d + 2 pixels
// wide; texel (i, j) holds the area of the pixel square centred there that
// the circle covers (GL 1.5 3.3.2: the fragment's coverage), integrated
// along x. Linear filtering reads it at the pixel centres: 64x64, 128x128
// for sprites over 32 pixels (a texel under 0.5 pixel). Filtering between
// the last covered texel and a zero one would carry coverage up to a texel
// past the squares the circle reaches (8/255 a pixel out, measured): every
// texel next to a zero one (of its 3x3) is made zero too. The squares the
// circle touches make a convex region; a pixel centre outside it has a
// corner of its texel cell outside, so all four texels it reads are zero.
// The texels given up are the faintest (under 0.2% of the area). Cached by
// diameter, the least recently used replaced.
static const int kDiscSlots = 8;
static struct {
    D3DTexture *tex;
    GLfloat d;
    int n;
    unsigned used;
} s_discs[kDiscSlots];

static int disc_texels(GLfloat d)
{
    return d + 2.0f > 32.0f ? 128 : 64;
}
static unsigned s_discClock;

static GLfloat square_coverage(GLfloat cx, GLfloat cy, GLfloat r)
{
    const int kSteps = 16;
    GLfloat area = 0.0f;
    for (int k = 0; k < kSteps; k++) {
        GLfloat x = cx - 0.5f + ((GLfloat)k + 0.5f) / (GLfloat)kSteps;
        GLfloat h2 = r * r - x * x;
        if (h2 <= 0.0f)
            continue;
        GLfloat h = fsqrt(h2);
        GLfloat lo = cy - 0.5f > -h ? cy - 0.5f : -h, hi = cy + 0.5f < h ? cy + 0.5f : h;
        if (hi > lo)
            area += hi - lo;
    }
    return area / (GLfloat)kSteps;
}

// The table of a point of diameter d into tex (n x n A8, disc_texels).
// Squares wholly inside the circle (their far corner within r) are 1, those
// wholly outside (their near point past r) 0; only the edge is integrated.
static void fill_disc(D3DTexture *tex, GLfloat d, int n)
{
    static uint8_t raw[128 * 128], lin[128 * 128];
    GLfloat size = d + 2.0f, r = d * 0.5f;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            GLfloat cx = ((GLfloat)x + 0.5f) / (GLfloat)n * size - size * 0.5f;
            GLfloat cy = ((GLfloat)y + 0.5f) / (GLfloat)n * size - size * 0.5f;
            GLfloat ax = cx < 0.0f ? -cx : cx, ay = cy < 0.0f ? -cy : cy;
            GLfloat fx = ax + 0.5f, fy = ay + 0.5f;
            GLfloat nx = ax > 0.5f ? ax - 0.5f : 0.0f, ny = ay > 0.5f ? ay - 0.5f : 0.0f;
            uint8_t v;
            if (fx * fx + fy * fy <= r * r)
                v = 255;
            else if (nx * nx + ny * ny >= r * r)
                v = 0;
            else
                v = (uint8_t)(clampf(square_coverage(cx, cy, r), 0.0f, 1.0f) * 255.0f + 0.5f);
            raw[y * n + x] = v;
        }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            uint8_t v = raw[y * n + x];
            for (int j = y - 1; j <= y + 1 && v; j++)
                for (int i = x - 1; i <= x + 1 && v; i++)
                    if (j < 0 || i < 0 || j >= n || i >= n || !raw[j * n + i])
                        v = 0;
            lin[y * n + x] = v;
        }
    D3DLOCKED_RECT lr;
    D3DTexture_LockRect(tex, 0, &lr, nullptr, D3DLOCK_NOOVERWRITE);
    XGSwizzleRect(lin, 0, nullptr, lr.pBits, n, n, nullptr, 1);
    D3DTexture_UnlockRect(tex, 0);
}

// Smooth attenuated points (gl_vertex.cpp, draw_points_sized): every point
// has its own size, so tables made per size would be made again and again.
// These are on a grid of sprite widths w = d + 2, 3 * 1.05^k, each made once
// (at most 64, 4 or 16 KB each, only those used). A point's sprite is its own
// width w (to the NV2A's 1/8), its table the grid's nearest, w_k: the
// table's circle, of radius (w_k - 2) / 2 scaled by w / w_k, is off the
// point's by w / w_k - 1, under 0.025 px (the ratio is within 1.05^0.5).
static const int kDiscGrid = 64;
static D3DTexture *s_discGrid[kDiscGrid];

D3DTexture *point_disc_grid_texture(GLfloat d)
{
    int k = (int)__builtin_floorf(__builtin_logf((d + 2.0f) / 3.0f) / __builtin_logf(1.05f) + 0.5f);
    k = k < 0 ? 0 : k >= kDiscGrid ? kDiscGrid - 1 : k;
    if (!s_discGrid[k]) {
        GLfloat dk = 3.0f * __builtin_expf((GLfloat)k * __builtin_logf(1.05f)) - 2.0f;
        int n = disc_texels(dk);
        if (D3DDevice_CreateTexture(n, n, 1, 0, D3DFMT_A8, D3DPOOL_DEFAULT, &s_discGrid[k]) != S_OK) {
            s_discGrid[k] = nullptr;
            return nullptr;
        }
        fill_disc(s_discGrid[k], dk, n);
    }
    return s_discGrid[k];
}

static D3DTexture *point_disc_texture(GLfloat d)
{
    int slot = 0;
    for (int i = 0; i < kDiscSlots; i++) {
        if (s_discs[i].tex && s_discs[i].d == d) {
            s_discs[i].used = ++s_discClock;
            return s_discs[i].tex;
        }
        if (!s_discs[i].tex || (s_discs[slot].tex && s_discs[i].used < s_discs[slot].used))
            slot = i;
    }
    int n = disc_texels(d);
    if (s_discs[slot].tex && s_discs[slot].n != n) {
        gpu_idle();
        D3DResource_Release((D3DResource *)s_discs[slot].tex);
        s_discs[slot].tex = nullptr;
    }
    if (!s_discs[slot].tex) {
        if (D3DDevice_CreateTexture(n, n, 1, 0, D3DFMT_A8, D3DPOOL_DEFAULT, &s_discs[slot].tex) != S_OK) {
            s_discs[slot].tex = nullptr;
            return nullptr;
        }
        s_discs[slot].n = n;
    } else {
        gpu_idle();                     // the slot may be in use
    }
    fill_disc(s_discs[slot].tex, d, n);
    s_discs[slot].d = d;
    s_discs[slot].used = ++s_discClock;
    return s_discs[slot].tex;
}

static D3DTexture *disc_texture()
{
    if (g_ctx->pointDisc > 0.0f)
        if (D3DTexture *t = point_disc_texture(g_ctx->pointDisc))
            return t;
    if (s_discTex)
        return s_discTex;
    if (D3DDevice_CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_discTex) != S_OK) {
        s_discTex = nullptr;
        return nullptr;
    }
    static uint32_t lin[64 * 64];
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            GLfloat dx = (GLfloat)x + 0.5f - 32.0f, dy = (GLfloat)y + 0.5f - 32.0f;
            GLfloat a = clampf(32.0f - fsqrt(dx * dx + dy * dy), 0.0f, 1.0f);
            lin[y * 64 + x] = ((uint32_t)(a * 255.0f + 0.5f) << 24) | 0x00FFFFFFu;
        }
    D3DLOCKED_RECT lr;
    gpu_idle();
    D3DTexture_LockRect(s_discTex, 0, &lr, nullptr, D3DLOCK_NOOVERWRITE);
    XGSwizzleRect(lin, 0, nullptr, lr.pBits, 64, 64, nullptr, 4);
    D3DTexture_UnlockRect(s_discTex, 0);
    return s_discTex;
}

static D3DTexture *clip_texture()
{
    if (!s_clipTex &&
        D3DDevice_CreateTexture(1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s_clipTex) != S_OK)
        s_clipTex = nullptr;
    return s_clipTex;
}

void texture_shutdown()
{
    Context *c = g_ctx;
    convert_shutdown();
    for (int s = 0; s < kMaxUnits; s++)
        D3DDevice_SetTexture(s, nullptr);
    // Fences belong to this device: the next one counts from the start
    // again, and an old fence would read as pending for ever.
    gpu_idle();
    tex_use_reset();
    tex_bind_reset();
    if (s_clipTex) {
        gpu_idle();
        D3DResource_Release((D3DResource *)s_clipTex);
        s_clipTex = nullptr;
    }
    if (s_discTex) {
        gpu_idle();
        D3DResource_Release((D3DResource *)s_discTex);
        s_discTex = nullptr;
    }
    for (int i = 0; i < kDiscSlots; i++)
        if (s_discs[i].tex) {
            gpu_idle();
            D3DResource_Release((D3DResource *)s_discs[i].tex);
            s_discs[i].tex = nullptr;
        }
    for (int i = 0; i < kDiscGrid; i++)
        if (s_discGrid[i]) {
            gpu_idle();
            D3DResource_Release((D3DResource *)s_discGrid[i]);
            s_discGrid[i] = nullptr;
        }
    objmap_each(c->texObjects, [](void *o) {
        Texture *t = (Texture *)o;
        free_all_detached(t);
        border_free_all(t);
        release_storage(t);
        palette_release(t->pal);
        free(t);
    });
    objmap_destroy(c->texObjects);
    names_destroy(c->texNames);
    for (int ti = 0; ti < TEX_TARGETS; ti++) {
        free_all_detached(&c->defaultTex[ti]);
        border_free_all(&c->defaultTex[ti]);
        release_storage(&c->defaultTex[ti]);
        palette_release(c->defaultTex[ti].pal);
    }
    palette_release(c->sharedPalette);
}

Texture *lookup_texture(GLuint name)
{
    Context *c = g_ctx;
    if (name == 0)
        return nullptr;
    return (Texture *)objmap_get(c->texObjects, name);
}

static Texture *create_texture(GLuint name)
{
    Context *c = g_ctx;
    Texture *t = (Texture *)malloc(sizeof(Texture));
    if (!t)
        return nullptr;
    tex_defaults(t, name);
    if (!names_mark(c->texNames, name) || !objmap_put(c->texObjects, name, t)) {
        free(t);
        return nullptr;
    }
    return t;
}

static inline bool shader_on();

bool unit_textured(int u)
{
    if (shader_on())                    // every stage with an operation uses its coordinates
        return g_ctx->unit[u].shaderOp != GL_NONE;
    const TexUnit &tu = g_ctx->unit[u];
    return tu.enabled[TEX_1D] || tu.enabled[TEX_2D] || tu.enabled[TEX_3D] || tu.enabled[TEX_CUBE] ||
           tu.enabled[TEX_RECT];
}

bool unit_needs_r(int u)
{
    if (shader_on())
        return g_ctx->unit[u].shaderOp != GL_NONE;
    const TexUnit &tu = g_ctx->unit[u];
    return tu.enabled[TEX_3D] || tu.enabled[TEX_CUBE];
}

// ---------------------------------------------------------------------------
// Formats
// ---------------------------------------------------------------------------

struct StorageFormat {
    GLenum base;
    D3DFORMAT fmt;
    UINT bpp;
    UINT blockBytes;                  // nonzero: S3TC
    DWORD sign;                       // NV_texture_shader: D3DTSIGN_* of signed channels
    GLenum nv;                        // NV_texture_shader: non-colour base (Texture::nvBase)
};

static bool is_depth_internal(GLint f)
{
    return f == GL_DEPTH_COMPONENT || f == GL_DEPTH_COMPONENT16 ||
           f == GL_DEPTH_COMPONENT24 || f == GL_DEPTH_COMPONENT32;
}

static const DWORD kSignRGB = D3DTSIGN_RSIGNED | D3DTSIGN_GSIGNED | D3DTSIGN_BSIGNED;
static const DWORD kSignRGBA = kSignRGB | D3DTSIGN_ASIGNED;
static const DWORD kSignDSDT = D3DTSIGN_GSIGNED | D3DTSIGN_BSIGNED;

static bool choose_format(GLint internalFormat, StorageFormat &out)
{
    bool prefer16 = (g_ctx->flags & XGL_FLAG_PREFER_16BIT_TEXTURES) != 0;
    switch (internalFormat) {
    case GL_ALPHA: case GL_ALPHA4: case GL_ALPHA8: case GL_ALPHA12: case GL_ALPHA16:
    case GL_COMPRESSED_ALPHA:
        out = { GL_ALPHA, D3DFMT_A8, 1, 0 };
        return true;
    case 1: case GL_LUMINANCE: case GL_LUMINANCE4: case GL_LUMINANCE8:
    case GL_LUMINANCE12: case GL_LUMINANCE16: case GL_COMPRESSED_LUMINANCE:
        out = { GL_LUMINANCE, D3DFMT_L8, 1, 0 };
        return true;
    case 2: case GL_LUMINANCE_ALPHA: case GL_LUMINANCE4_ALPHA4: case GL_LUMINANCE6_ALPHA2:
    case GL_LUMINANCE8_ALPHA8: case GL_LUMINANCE12_ALPHA4: case GL_LUMINANCE12_ALPHA12:
    case GL_LUMINANCE16_ALPHA16: case GL_COMPRESSED_LUMINANCE_ALPHA:
        out = { GL_LUMINANCE_ALPHA, D3DFMT_A8L8, 2, 0 };
        return true;
    case GL_INTENSITY: case GL_INTENSITY4: case GL_INTENSITY8: case GL_INTENSITY12:
    case GL_INTENSITY16: case GL_COMPRESSED_INTENSITY:
        // AL8: one byte read as both luminance and alpha.
        out = { GL_INTENSITY, D3DFMT_AL8, 1, 0 };
        return true;
    case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5:
        out = { GL_RGB, D3DFMT_R5G6B5, 2, 0 };
        return true;
    case 3: case GL_RGB: case GL_COMPRESSED_RGB:
        out = prefer16 ? StorageFormat{ GL_RGB, D3DFMT_R5G6B5, 2, 0 }
                       : StorageFormat{ GL_RGB, D3DFMT_X8R8G8B8, 4, 0 };
        return true;
    case GL_RGB8: case GL_RGB10: case GL_RGB12: case GL_RGB16:
        out = { GL_RGB, D3DFMT_X8R8G8B8, 4, 0 };
        return true;
    case GL_RGBA2: case GL_RGBA4:
        out = { GL_RGBA, D3DFMT_A4R4G4B4, 2, 0 };
        return true;
    case GL_RGB5_A1:
        out = { GL_RGBA, D3DFMT_A1R5G5B5, 2, 0 };
        return true;
    case 4: case GL_RGBA: case GL_COMPRESSED_RGBA:
        out = prefer16 ? StorageFormat{ GL_RGBA, D3DFMT_A4R4G4B4, 2, 0 }
                       : StorageFormat{ GL_RGBA, D3DFMT_A8R8G8B8, 4, 0 };
        return true;
    case GL_RGBA8: case GL_RGB10_A2: case GL_RGBA12: case GL_RGBA16:
        out = { GL_RGBA, D3DFMT_A8R8G8B8, 4, 0 };
        return true;
    case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
        out = { GL_RGB, D3DFMT_DXT1, 0, 8 };
        return true;
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
        out = { GL_RGBA, D3DFMT_DXT1, 0, 8 };
        return true;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
        out = { GL_RGBA, D3DFMT_DXT3, 0, 16 };
        return true;
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        out = { GL_RGBA, D3DFMT_DXT5, 0, 16 };
        return true;
    case GL_DEPTH_COMPONENT16:
        out = { GL_DEPTH_COMPONENT, D3DFMT_D16, 2, 0 };
        return true;
    case GL_COLOR_INDEX1_EXT: case GL_COLOR_INDEX2_EXT: case GL_COLOR_INDEX4_EXT:
    case GL_COLOR_INDEX8_EXT: case GL_COLOR_INDEX12_EXT: case GL_COLOR_INDEX16_EXT:
        out = { GL_COLOR_INDEX, D3DFMT_P8, 1, 0 };
        return true;
    case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32:
    case GL_DEPTH_STENCIL_EXT: case GL_DEPTH24_STENCIL8_EXT:     // packed: D24S8 is GL's 24_8
        out = { GL_DEPTH_COMPONENT, D3DFMT_D24S8, 4, 0 };
        return true;
    // GL_NV_texture_shader: signed colour formats are the unsigned ones read
    // with the sampler's per-channel sign bits; DSDT go in the bump formats
    // (DS in blue, DT in green, MAG in red: the NV2A's U, V, L), HILO in V16U16
    // (HI in the high half).
    case GL_SIGNED_RGBA_NV: case GL_SIGNED_RGBA8_NV:
        out = { GL_RGBA, D3DFMT_A8R8G8B8, 4, 0, kSignRGBA, 0 };
        return true;
    case GL_SIGNED_RGB_NV: case GL_SIGNED_RGB8_NV:
        out = { GL_RGB, D3DFMT_X8R8G8B8, 4, 0, kSignRGB, 0 };
        return true;
    case GL_SIGNED_RGB_UNSIGNED_ALPHA_NV: case GL_SIGNED_RGB8_UNSIGNED_ALPHA8_NV:
        out = { GL_RGBA, D3DFMT_A8R8G8B8, 4, 0, kSignRGB, 0 };
        return true;
    case GL_SIGNED_LUMINANCE_NV: case GL_SIGNED_LUMINANCE8_NV:
        out = { GL_LUMINANCE, D3DFMT_L8, 1, 0, kSignRGB, 0 };
        return true;
    case GL_SIGNED_LUMINANCE_ALPHA_NV: case GL_SIGNED_LUMINANCE8_ALPHA8_NV:
        out = { GL_LUMINANCE_ALPHA, D3DFMT_A8L8, 2, 0, kSignRGBA, 0 };
        return true;
    case GL_SIGNED_ALPHA_NV: case GL_SIGNED_ALPHA8_NV:
        out = { GL_ALPHA, D3DFMT_A8, 1, 0, D3DTSIGN_ASIGNED, 0 };
        return true;
    case GL_SIGNED_INTENSITY_NV: case GL_SIGNED_INTENSITY8_NV:
        out = { GL_INTENSITY, D3DFMT_AL8, 1, 0, kSignRGBA, 0 };
        return true;
    case GL_HILO_NV: case GL_HILO16_NV:
        out = { GL_HILO_NV, D3DFMT_V16U16, 4, 0, 0, GL_HILO_NV };
        return true;
    case GL_SIGNED_HILO_NV: case GL_SIGNED_HILO16_NV:
        out = { GL_HILO_NV, D3DFMT_V16U16, 4, 0, 0, GL_SIGNED_HILO_NV };
        return true;
    case GL_DSDT_NV: case GL_DSDT8_NV:
        out = { GL_DSDT_NV, D3DFMT_V8U8, 2, 0, kSignDSDT, GL_DSDT_NV };
        return true;
    case GL_DSDT_MAG_NV: case GL_DSDT8_MAG8_NV:
        out = { GL_DSDT_MAG_NV, D3DFMT_X8L8V8U8, 4, 0, kSignDSDT, GL_DSDT_MAG_NV };
        return true;
    case GL_DSDT_MAG_INTENSITY_NV: case GL_DSDT8_MAG8_INTENSITY8_NV:
        out = { GL_DSDT_MAG_INTENSITY_NV, D3DFMT_A8R8G8B8, 4, 0, kSignDSDT, GL_DSDT_MAG_INTENSITY_NV };
        return true;
    }
    return false;
}

static inline bool compressed(const Texture *t) { return t->blockBytes != 0; }
static inline bool is_depth(const Texture *t) { return t->baseFormat == GL_DEPTH_COMPONENT; }
static inline bool is_index(const Texture *t) { return t->baseFormat == GL_COLOR_INDEX; }

// Texels of one level as RGBA8 (index textures through their palette).
static void decode_rgba(const Texture *t, const uint8_t *s, size_t n, uint8_t *o)
{
    if (is_index(t)) {
        const uint8_t *table = texture_palette(t).rgba;
        for (size_t i = 0; i < n; i++, o += 4) {
            if (table)
                memcpy(o, table + (size_t)s[i] * 4, 4);
            else
                o[0] = o[1] = o[2] = 0, o[3] = 255;
        }
        return;
    }
    decode_texels(s, n, t->fmt, t->baseFormat, o);
}

// ---------------------------------------------------------------------------
// NV_texture_shader texels
// ---------------------------------------------------------------------------

static inline bool nv_texels(const Texture *t) { return t->signMask || t->nvBase; }
static inline int iround(float f) { return (int)(f < 0.0f ? f - 0.5f : f + 0.5f); }
static void encode_texels(const uint8_t *rgba, size_t n, D3DFORMAT fmt, uint8_t *dst);

static inline int s8_of(GLfloat f)          // GL signed byte: (2c + 1) / 255
{
    return (int)iround(clampf((255.0f * f - 1.0f) * 0.5f, -128.0f, 127.0f));
}
static inline GLfloat f_of_s8(int8_t c) { return (2.0f * c + 1.0f) / 255.0f; }
static inline int s16_of(GLfloat f)
{
    return (int)iround(clampf((65535.0f * f - 1.0f) * 0.5f, -32768.0f, 32767.0f));
}
static inline GLfloat f_of_s16(int16_t c) { return (2.0f * c + 1.0f) / 65535.0f; }

// Storage texels from components (RGBA for the colour formats; hi, lo / ds,
// dt, mag, vib for the others), 4 floats per texel.
static void nv_encode(const Texture *t, const GLfloat *v, size_t n, uint8_t *dst)
{
    if (t->nvBase == GL_HILO_NV || t->nvBase == GL_SIGNED_HILO_NV) {
        bool sg = t->nvBase == GL_SIGNED_HILO_NV;
        for (size_t i = 0; i < n; i++, v += 4) {
            uint32_t hi = sg ? (uint16_t)s16_of(v[0]) : (uint32_t)iround(clampf(v[0], 0.0f, 1.0f) * 65535.0f);
            uint32_t lo = sg ? (uint16_t)s16_of(v[1]) : (uint32_t)iround(clampf(v[1], 0.0f, 1.0f) * 65535.0f);
            uint32_t w = hi << 16 | lo;
            memcpy(dst + i * 4, &w, 4);
        }
        return;
    }
    if (t->nvBase) {
        for (size_t i = 0; i < n; i++, v += 4) {
            uint8_t b[4] = { (uint8_t)(int8_t)s8_of(v[0]), (uint8_t)(int8_t)s8_of(v[1]),
                             (uint8_t)iround(clampf(v[2], 0.0f, 1.0f) * 255.0f),
                             (uint8_t)iround(clampf(v[3], 0.0f, 1.0f) * 255.0f) };
            if (t->nvBase == GL_DSDT_MAG_NV)
                b[3] = 0;
            memcpy(dst + i * t->bpp, b, t->bpp);
        }
        return;
    }
    // Signed colour: two's complement bytes in the signed channels.
    uint8_t *rgba = (uint8_t *)malloc(n * 4);
    if (!rgba)
        return;
    static const DWORD bit[4] = { D3DTSIGN_RSIGNED, D3DTSIGN_GSIGNED, D3DTSIGN_BSIGNED, D3DTSIGN_ASIGNED };
    for (size_t i = 0; i < n * 4; i++) {
        GLfloat f = v[i];
        rgba[i] = (t->signMask & bit[i & 3]) ? (uint8_t)(int8_t)s8_of(f)
                                             : (uint8_t)iround(clampf(f, 0.0f, 1.0f) * 255.0f);
    }
    encode_texels(rgba, n, t->fmt, dst);
    free(rgba);
}

// The inverse: components from storage texels.
static void nv_decode(const Texture *t, const uint8_t *s, size_t n, GLfloat *v)
{
    if (t->nvBase == GL_HILO_NV || t->nvBase == GL_SIGNED_HILO_NV) {
        bool sg = t->nvBase == GL_SIGNED_HILO_NV;
        for (size_t i = 0; i < n; i++, v += 4) {
            uint32_t w;
            memcpy(&w, s + i * 4, 4);
            v[0] = sg ? f_of_s16((int16_t)(w >> 16)) : (GLfloat)(w >> 16) / 65535.0f;
            v[1] = sg ? f_of_s16((int16_t)w) : (GLfloat)(w & 0xffff) / 65535.0f;
            v[2] = v[3] = 0.0f;
        }
        return;
    }
    if (t->nvBase) {
        for (size_t i = 0; i < n; i++, v += 4) {
            const uint8_t *b = s + i * t->bpp;
            v[0] = f_of_s8((int8_t)b[0]);
            v[1] = f_of_s8((int8_t)b[1]);
            v[2] = t->bpp > 2 ? b[2] / 255.0f : 0.0f;
            v[3] = t->nvBase == GL_DSDT_MAG_INTENSITY_NV ? b[3] / 255.0f : 0.0f;
        }
        return;
    }
    uint8_t *rgba = (uint8_t *)malloc(n * 4);
    if (!rgba)
        return;
    decode_texels(s, n, t->fmt, t->baseFormat, rgba);
    static const DWORD bit[4] = { D3DTSIGN_RSIGNED, D3DTSIGN_GSIGNED, D3DTSIGN_BSIGNED, D3DTSIGN_ASIGNED };
    for (size_t i = 0; i < n * 4; i++) {
        // A component the format does not store (alpha 1, RGB 0 of an
        // alpha texture) keeps its unsigned value.
        bool stored = (i & 3) == 3 ? t->baseFormat != GL_RGB && t->baseFormat != GL_LUMINANCE
                                   : t->baseFormat != GL_ALPHA;
        v[i] = (stored && (t->signMask & bit[i & 3])) ? f_of_s8((int8_t)rgba[i]) : rgba[i] / 255.0f;
    }
    free(rgba);
}

static void palette_release(Palette &p)
{
    if (p.pal) {
        gpu_idle();
        for (int s = 0; s < kMaxUnits; s++)
            D3DDevice_SetPalette(s, nullptr);
        D3DResource_Release((D3DResource *)p.pal);
        p.pal = nullptr;
        tex_bind_reset();                 // no stage has a palette now: a full flush sets them again
        if (g_ctx)
            g_ctx->dirty |= DIRTY_TEXTURES;
    }
    free(p.rgba);
    p.rgba = nullptr;
    p.width = 0;
}

static inline uint32_t q5(uint8_t v) { return ((uint32_t)v * 31u + 127u) / 255u; }
static inline uint32_t q6(uint8_t v) { return ((uint32_t)v * 63u + 127u) / 255u; }
static inline uint32_t q4(uint8_t v) { return ((uint32_t)v * 15u + 127u) / 255u; }

// RGBA8 -> storage texels. Luminance/intensity take R (GL's RGBA-to-L rule).
static void encode_texels(const uint8_t *rgba, size_t n, D3DFORMAT fmt, uint8_t *dst)
{
    switch (fmt) {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
    case D3DFMT_LIN_A8R8G8B8:
        for (size_t i = 0; i < n; i++, rgba += 4, dst += 4) {
            uint32_t v = ((uint32_t)rgba[3] << 24) | ((uint32_t)rgba[0] << 16) |
                         ((uint32_t)rgba[1] << 8) | rgba[2];
            memcpy(dst, &v, 4);
        }
        break;
    case D3DFMT_R5G6B5:
        for (size_t i = 0; i < n; i++, rgba += 4, dst += 2) {
            uint16_t v = (uint16_t)(q5(rgba[0]) << 11 | q6(rgba[1]) << 5 | q5(rgba[2]));
            memcpy(dst, &v, 2);
        }
        break;
    case D3DFMT_A1R5G5B5:
        for (size_t i = 0; i < n; i++, rgba += 4, dst += 2) {
            uint16_t v = (uint16_t)((rgba[3] >= 128 ? 0x8000u : 0u) | q5(rgba[0]) << 10 |
                                    q5(rgba[1]) << 5 | q5(rgba[2]));
            memcpy(dst, &v, 2);
        }
        break;
    case D3DFMT_A4R4G4B4:
        for (size_t i = 0; i < n; i++, rgba += 4, dst += 2) {
            uint16_t v = (uint16_t)(q4(rgba[3]) << 12 | q4(rgba[0]) << 8 | q4(rgba[1]) << 4 |
                                    q4(rgba[2]));
            memcpy(dst, &v, 2);
        }
        break;
    case D3DFMT_A8L8:
        for (size_t i = 0; i < n; i++, rgba += 4, dst += 2) {
            dst[0] = rgba[0];
            dst[1] = rgba[3];
        }
        break;
    case D3DFMT_A8:
        for (size_t i = 0; i < n; i++, rgba += 4)
            *dst++ = rgba[3];
        break;
    default:   // L8, AL8
        for (size_t i = 0; i < n; i++, rgba += 4)
            *dst++ = rgba[0];
        break;
    }
}

// Storage texels -> RGBA8 (GL's rules for the missing components).
static void decode_texels(const uint8_t *s, size_t n, D3DFORMAT fmt, GLenum base, uint8_t *o)
{
    for (size_t i = 0; i < n; i++, o += 4) {
        uint32_t v = 0;
        switch (fmt) {
        case D3DFMT_A8R8G8B8: memcpy(&v, s, 4); s += 4;
            o[0] = (uint8_t)(v >> 16); o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)v; o[3] = (uint8_t)(v >> 24); break;
        case D3DFMT_X8R8G8B8: memcpy(&v, s, 4); s += 4;
            o[0] = (uint8_t)(v >> 16); o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)v; o[3] = 255; break;
        case D3DFMT_R5G6B5: memcpy(&v, s, 2); s += 2;
            o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
            o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
        case D3DFMT_A1R5G5B5: memcpy(&v, s, 2); s += 2;
            o[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31);
            o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = (v & 0x8000) ? 255 : 0; break;
        case D3DFMT_A4R4G4B4: memcpy(&v, s, 2); s += 2;
            o[0] = (uint8_t)(((v >> 8) & 15) * 17); o[1] = (uint8_t)(((v >> 4) & 15) * 17);
            o[2] = (uint8_t)((v & 15) * 17); o[3] = (uint8_t)(((v >> 12) & 15) * 17); break;
        case D3DFMT_A8L8: o[0] = o[1] = o[2] = s[0]; o[3] = s[1]; s += 2; break;
        case D3DFMT_A8: o[0] = o[1] = o[2] = 0; o[3] = *s++; break;
        case D3DFMT_AL8: o[0] = o[1] = o[2] = o[3] = *s++; break;
        default: o[0] = o[1] = o[2] = *s++; o[3] = 255; break;   // L8
        }
        (void)base;
    }
}

static void encode_depth(const GLfloat *d, size_t n, D3DFORMAT fmt, uint8_t *dst)
{
    for (size_t i = 0; i < n; i++) {
        GLfloat v = clampf(d[i], 0.0f, 1.0f);
        if (fmt == D3DFMT_D16) {
            uint16_t x = (uint16_t)(v * 65535.0f + 0.5f);
            memcpy(dst + 2 * i, &x, 2);
        } else {
            uint32_t x = (uint32_t)((double)v * 16777215.0 + 0.5) << 8;
            memcpy(dst + 4 * i, &x, 4);
        }
    }
}

static void decode_depth(const uint8_t *s, size_t n, D3DFORMAT fmt, GLfloat *d)
{
    for (size_t i = 0; i < n; i++) {
        if (fmt == D3DFMT_D16) {
            uint16_t x;
            memcpy(&x, s + 2 * i, 2);
            d[i] = x / 65535.0f;
        } else {
            uint32_t x;
            memcpy(&x, s + 4 * i, 4);
            d[i] = (GLfloat)((x >> 8) / 16777215.0);
        }
    }
}

// S3TC decoding (for glGetTexImage, sub-image updates and mipmap generation).
static void rgb565(uint16_t c, int *o)
{
    o[0] = ((c >> 11) & 31) * 255 / 31;
    o[1] = ((c >> 5) & 63) * 255 / 63;
    o[2] = (c & 31) * 255 / 31;
}

static void decode_color_block(const uint8_t *b, bool dxt1, uint8_t out[16][4])
{
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    int p[4][4];
    rgb565(c0, p[0]);
    rgb565(c1, p[1]);
    p[0][3] = p[1][3] = 255;
    if (!dxt1 || c0 > c1) {
        for (int k = 0; k < 3; k++) {
            p[2][k] = (2 * p[0][k] + p[1][k]) / 3;
            p[3][k] = (p[0][k] + 2 * p[1][k]) / 3;
        }
        p[2][3] = p[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) {
            p[2][k] = (p[0][k] + p[1][k]) / 2;
            p[3][k] = 0;
        }
        p[2][3] = 255;
        p[3][3] = 0;
    }
    uint32_t bits = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) {
        int k = (bits >> (2 * i)) & 3;
        for (int ch = 0; ch < 4; ch++)
            out[i][ch] = (uint8_t)p[k][ch];
    }
}

static void decode_block(const uint8_t *b, D3DFORMAT fmt, uint8_t out[16][4])
{
    if (fmt == D3DFMT_DXT1) {
        decode_color_block(b, true, out);
        return;
    }
    decode_color_block(b + 8, false, out);
    if (fmt == D3DFMT_DXT3) {
        for (int i = 0; i < 16; i++) {
            int a = (b[i / 2] >> (4 * (i & 1))) & 15;
            out[i][3] = (uint8_t)(a * 17);
        }
        return;
    }
    int a0 = b[0], a1 = b[1], a[8];
    a[0] = a0; a[1] = a1;
    if (a0 > a1) {
        for (int k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a0 + k * a1) / 7;
    } else {
        for (int k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a0 + k * a1) / 5;
        a[6] = 0; a[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++)
        bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++)
        out[i][3] = (uint8_t)a[(bits >> (3 * i)) & 7];
}

// ---------------------------------------------------------------------------
// Storage
// ---------------------------------------------------------------------------

static inline GLsizei level_dim(GLsizei d, int level)
{
    d >>= level;
    return d ? d : 1;
}

static bool is_pot(GLsizei v) { return v > 0 && (v & (v - 1)) == 0; }

// ---------------------------------------------------------------------------
// Non-power-of-two textures (ARB_texture_non_power_of_two)
// ---------------------------------------------------------------------------
//
// The NV2A samples swizzled textures of power-of-two sides only (linear ones
// have no mipmaps, no repeat and texel coordinates). A texture with other
// sides is stored swizzled at the next power of two up, GL's image of each
// level in the corner of the storage level (texel (0, 0) first), and the
// rest of the storage level the image's last column and row repeated, so
// that filtering at the image's edge reads the edge texels. Drawing scales
// s, t (and r) by image / storage size; the hardware then works out the
// LOD from the storage size times that scale, which is GL's. Repeat and
// mirrored repeat (which must wrap at the image's edge) and cube maps
// (whose coordinates address whole faces) sample a copy resampled to the
// storage size instead (npotView, made again when the texels change).
// Framebuffer objects draw into the storage levels as they are.

static inline GLsizei np2(GLsizei v)
{
    return xgl_store_side(v);
}

// Rows in memory one after another (rectangles, and 2D depth textures a
// framebuffer object draws into), not swizzled.
static inline bool linear_storage(const Texture *t);

// Storage size of `level` along a side whose base size is `base`.
static inline GLsizei store_dim(const Texture *t, GLsizei base, int level)
{
    if (linear_storage(t))
        return level_dim(base, level);
    GLsizei v = np2(base) >> level;
    return v ? v : 1;
}

static inline bool padded(const Texture *t)
{
    return !linear_storage(t) &&
           (np2(t->width) != t->width || np2(t->height) != t->height ||
            (t->target == GL_TEXTURE_3D && np2(t->depth) != t->depth));
}

void texture_store_size(const Texture *t, int level, GLsizei *w, GLsizei *h)
{
    *w = store_dim(t, t->width, level);
    *h = store_dim(t, t->height, level);
}

static int full_levels(GLsizei w, GLsizei h, GLsizei d)
{
    int n = 1;
    GLsizei m = w > h ? w : h;
    if (d > m) m = d;
    while (m > 1) {
        m >>= 1;
        n++;
    }
    return n;
}

static inline int face_count(const Texture *t) { return t->target == GL_TEXTURE_CUBE_MAP ? 6 : 1; }

// Last level GL samples from (for completeness and the LOD clamp).
static int last_level(const Texture *t)
{
    int p = t->baseLevel + full_levels(level_dim(t->width, t->baseLevel),
                                       level_dim(t->height, t->baseLevel),
                                       level_dim(t->depth, t->baseLevel)) - 1;
    return p < t->maxLevel ? p : t->maxLevel;
}

static bool mip_filter(GLenum f)
{
    return f != GL_NEAREST && f != GL_LINEAR;
}

static bool borders_consistent(const Texture *t, int first, int last);

bool texture_complete(const Texture *t)
{
    if (!t->tex || t->baseLevel >= t->levels)
        return false;
    if (t->baseFormat == GL_COLOR_INDEX && !texture_palette(t).pal)
        return false;
    int faces = face_count(t);
    for (int f = 0; f < faces; f++)
        if (!(t->definedLevels[f] & (1u << t->baseLevel)))
            return false;
    if (!mip_filter(t->minFilter))
        return borders_consistent(t, t->baseLevel, t->baseLevel);
    int last = last_level(t);
    if (last < t->baseLevel)
        return false;
    if (last >= t->levels)
        return false;
    uint32_t mask = 0;
    for (int l = t->baseLevel; l <= last; l++)
        mask |= 1u << l;
    for (int f = 0; f < faces; f++)
        if ((t->definedLevels[f] & mask) != mask)
            return false;
    return borders_consistent(t, t->baseLevel, last);
}

static D3DBaseTexture *create_storage(GLenum target, GLsizei w, GLsizei h, GLsizei d, int levels, D3DFORMAT fmt)
{
    D3DRESOURCETYPE type = D3DRTYPE_TEXTURE;
    if (target == GL_TEXTURE_3D) type = D3DRTYPE_VOLUMETEXTURE;
    else if (target == GL_TEXTURE_CUBE_MAP) type = D3DRTYPE_CUBETEXTURE;
    if (target == GL_TEXTURE_RECTANGLE_ARB) {
        fmt = lin_fmt(fmt);
    } else {
        w = np2(w);                     // non-power-of-two images go in the corner
        h = np2(h);
        d = np2(d);
    }
    return (D3DBaseTexture *)D3DDevice_CreateTexture2(w, h, target == GL_TEXTURE_3D ? d : 1,
                                                      levels, 0, fmt, type);
}

struct LevelMap {
    uint8_t *bits;
    UINT pitch;
};

// Texture storage the GPU may still use. Storage on a stage (or drawn
// into through a framebuffer object) is in use by the draws to come; when
// a flush takes it off its stage, a fence after the draws so far marks the
// end of its use. A CPU write or read of texels waits for that fence only,
// or not at all for storage no pending draw uses (glTexSubImage of a
// texture drawn a while ago, uploads of new textures). libgl's own GPU
// copies (gpu_blit) mark every storage until the next full wait.
struct TexUse {
    D3DBaseTexture *tex;
    DWORD leftSeq;                    // the stage reset that took it off (onStage false)
    DWORD leftEpoch;                  // g_gpuEpoch then (a full wait since: its use is over)
    bool onStage;
    DWORD drawnEpoch;                 // g_gpuEpoch + 1 when drawn into through a framebuffer object
};
// A fence after stage reset `seq` marks the end of the use of everything
// taken off a stage up to then. A fence costs a few microseconds, so one is
// put in every 16 resets (a texture bind between draws is a reset), and
// another only when a CPU access needs it sooner.
struct TexFence {
    DWORD seq, fence;
};
static TexFence s_texFences[32];
static int s_texFenceCount;
static DWORD s_resetSeq, s_fencedSeq;

static void tex_fence_now()
{
    if (s_fencedSeq == s_resetSeq)
        return;
    if (s_texFenceCount == (int)(sizeof(s_texFences) / sizeof(s_texFences[0]))) {
        memmove(s_texFences, s_texFences + 1, sizeof(s_texFences) - sizeof(s_texFences[0]));
        s_texFenceCount--;               // the oldest: its use is over long since, or waited for
    }
    s_texFences[s_texFenceCount].seq = s_resetSeq;
    s_texFences[s_texFenceCount].fence = D3DDevice_InsertFence();
    s_texFenceCount++;
    s_fencedSeq = s_resetSeq;
}

// The fence covering a use that ended at reset `seq` (put in now if none
// covers it yet), or 0 when there is none to wait for any more.
static DWORD tex_cover(DWORD seq, bool insert)
{
    for (int i = 0; i < s_texFenceCount; i++)
        if ((int)(s_texFences[i].seq - seq) >= 0)
            return s_texFences[i].fence;
    if (!insert)
        return 0xffffffffu;               // not covered yet: still in use
    tex_fence_now();
    return s_texFences[s_texFenceCount - 1].fence;
}
// The table holds more storages than the draws of a frame or two use (the
// GPU may be that far behind): an entry is free again only once a fence
// after its use has passed, and a full table has to wait for one.
static const int kUses = 256;
static TexUse s_use[kUses];
static int s_useCount;                    // entries below this are used (or free: tex null)
static uint16_t s_useHint[256];           // a storage's likely entry, by its address (tex_find)
static uint16_t s_onStage[32];            // the entries on a stage (tex_stage_reset)
static int s_onStageCount;
static bool s_onStageAll;                 // s_onStage overflowed: every entry is looked at
static DWORD s_allEpoch = 0xffffffffu;   // g_gpuEpoch when gpu_blit last ran
static DWORD s_doneSeq;                   // a fence after this stage reset has passed

static inline unsigned use_hash(const D3DBaseTexture *x)
{
    uintptr_t p = (uintptr_t)x;
    return (unsigned)((p >> 4) ^ (p >> 12)) & 255u;
}

// x's entry, or -1.
static int tex_find(const D3DBaseTexture *x)
{
    unsigned h = use_hash(x);
    int i = s_useHint[h];
    if (i < s_useCount && s_use[i].tex == x)
        return i;
    for (i = 0; i < s_useCount; i++)
        if (s_use[i].tex == x) {
            s_useHint[h] = (uint16_t)i;
            return i;
        }
    return -1;
}

static void tex_on_stage(int i)
{
    if (s_use[i].onStage)
        return;
    s_use[i].onStage = true;
    if (s_onStageCount < (int)(sizeof(s_onStage) / sizeof(s_onStage[0])))
        s_onStage[s_onStageCount++] = (uint16_t)i;
    else
        s_onStageAll = true;
}

// The newest fence the GPU has passed (they pass in order: a binary
// search, as each query is an uncached read of a few hundred cycles).
static void tex_fences_poll()
{
    int lo = -1, hi = s_texFenceCount;    // [0, lo] passed, [hi, count) pending
    while (hi - lo > 1) {
        int m = (lo + hi) / 2;
        if (D3DDevice_IsFencePending(s_texFences[m].fence))
            hi = m;
        else
            lo = m;
    }
    if (lo >= 0 && (int)(s_texFences[lo].seq - s_doneSeq) > 0)
        s_doneSeq = s_texFences[lo].seq;
}

// A use known to be over without asking the GPU.
static bool tex_use_over(const TexUse &u)
{
    return !u.onStage && u.drawnEpoch != g_gpuEpoch + 1 &&
           (u.leftEpoch != g_gpuEpoch || (int)(s_doneSeq - u.leftSeq) >= 0);
}

// Storage leaving the stages: its use ends with the draws so far.
static bool tex_use_live(const TexUse &u)
{
    if (u.onStage || u.drawnEpoch == g_gpuEpoch + 1)
        return true;
    if (u.leftEpoch != g_gpuEpoch)
        return false;                     // a full wait since it left its stage
    if ((int)(s_doneSeq - u.leftSeq) >= 0)
        return false;                     // a fence after it has passed
    DWORD f = tex_cover(u.leftSeq, false);
    return f == 0xffffffffu || D3DDevice_IsFencePending(f);
}

static void tex_stage_reset()
{
    XGL_PROF(PROF_FENCE);
    bool any = false;
    int n = s_onStageAll ? s_useCount : s_onStageCount;
    for (int k = 0; k < n; k++) {
        TexUse &u = s_use[s_onStageAll ? k : s_onStage[k]];
        if (u.onStage) {                  // (an entry freed and used again may be listed twice)
            if (!any)
                s_resetSeq++;
            any = true;
            u.onStage = false;
            u.leftSeq = s_resetSeq;
            u.leftEpoch = g_gpuEpoch;
        }
    }
    s_onStageCount = 0;
    s_onStageAll = false;
    if (any && s_resetSeq - s_fencedSeq >= 16)
        tex_fence_now();
}

static int tex_over_entry()
{
    for (int i = 0; i < s_useCount; i++)
        if (!s_use[i].tex || tex_use_over(s_use[i]))
            return i;
    return -1;
}

// An entry for new storage: a free one or one whose use is known to be
// over, else a new one, else one found over once the fences are asked (a
// bind per draw would otherwise ask the GPU about every entry), else the
// one whose use ended first, once the GPU is past it.
static int tex_new_entry()
{
    int i = tex_over_entry();
    if (i >= 0)
        return i;
    if (s_useCount < kUses)
        return s_useCount++;
    tex_fences_poll();
    i = tex_over_entry();
    if (i >= 0)
        return i;
    int oldest = -1;
    for (i = 0; i < s_useCount; i++) {
        const TexUse &u = s_use[i];
        if (!u.onStage && u.drawnEpoch != g_gpuEpoch + 1 &&
            (oldest < 0 || (int)(u.leftSeq - s_use[oldest].leftSeq) < 0))
            oldest = i;
    }
    if (oldest >= 0) {
        DWORD f = tex_cover(s_use[oldest].leftSeq, true);
        fence_wait(f);
        tex_fences_poll();                // (s_doneSeq: past the oldest use and maybe more)
        return oldest;
    }
    gpu_idle();                           // every entry on a stage or drawn into: cannot happen
    for (i = 0; i < s_useCount; i++)
        if (!tex_use_live(s_use[i]))
            return i;
    return -1;
}

static void tex_busy(D3DBaseTexture *x)
{
    if (!x)
        return;
    int i = tex_find(x);
    if (i < 0) {
        i = tex_new_entry();
        if (i < 0)
            return;
        s_use[i].tex = x;
        s_use[i].onStage = false;
        s_use[i].leftSeq = 0;
        s_use[i].leftEpoch = 0;
        s_use[i].drawnEpoch = 0;
        s_useHint[use_hash(x)] = (uint16_t)i;
    }
    tex_on_stage(i);
}

// x is drawn into (a framebuffer object attachment): in use until the next
// full wait, whatever the stages do (fbo_check marks it before every draw,
// ahead of the texture flush).
static void tex_drawn(D3DBaseTexture *x)
{
    if (!x)
        return;
    int i = tex_find(x);
    if (i < 0) {
        tex_busy(x);                    // a new entry, on a stage until the next flush ...
        i = tex_find(x);
        if (i < 0)
            return;
    }
    s_use[i].drawnEpoch = g_gpuEpoch + 1;   // ... and drawn into until a full wait
}

static void tex_busy_all()
{
    s_allEpoch = g_gpuEpoch;
}

// Before the CPU touches x's texels: wait while a pending draw may use it.
static void tex_wait(D3DBaseTexture *x)
{
    if (s_allEpoch == g_gpuEpoch) {
        gpu_idle();
        return;
    }
    int i = tex_find(x);
    if (i < 0)
        return;
    if (s_use[i].onStage || s_use[i].drawnEpoch == g_gpuEpoch + 1) {
        gpu_idle();
    } else if (s_use[i].leftEpoch == g_gpuEpoch) {
        fence_wait(tex_cover(s_use[i].leftSeq, true));
    }
}

static void tex_use_reset()
{
    s_useCount = 0;
    s_onStageCount = 0;
    s_onStageAll = false;
    s_allEpoch = 0xffffffffu;
    s_texFenceCount = 0;
    s_resetSeq = s_fencedSeq = s_doneSeq = 0;
}

// Storage being freed: no longer tracked (its entry is free).
static void tex_forget(D3DBaseTexture *x)
{
    int i = tex_find(x);
    if (i < 0)
        return;
    s_use[i].tex = nullptr;
    s_use[i].onStage = false;
    s_use[i].drawnEpoch = 0;
}

static void lock_level(D3DBaseTexture *tex, GLenum target, int face, int level, LevelMap &m, bool readOnly)
{
    // Wait here while a pending draw may use this storage (D3D's own wait
    // in Lock can miss its wake-up, see gpu_idle; NOOVERWRITE skips it).
    tex_wait(tex);
    DWORD flags = D3DLOCK_NOOVERWRITE | (readOnly ? D3DLOCK_READONLY : 0);
    if (target == GL_TEXTURE_3D) {
        D3DLOCKED_BOX lb;
        D3DVolumeTexture_LockBox((D3DVolumeTexture *)tex, level, &lb, nullptr, flags);
        m.bits = (uint8_t *)lb.pBits;
        m.pitch = lb.RowPitch;
    } else if (target == GL_TEXTURE_CUBE_MAP) {
        D3DLOCKED_RECT lr;
        D3DCubeTexture_LockRect((D3DCubeTexture *)tex, (D3DCUBEMAP_FACES)face, level, &lr, nullptr, flags);
        m.bits = (uint8_t *)lr.pBits;
        m.pitch = lr.Pitch;
    } else {
        D3DLOCKED_RECT lr;
        D3DTexture_LockRect((D3DTexture *)tex, level, &lr, nullptr, flags);
        m.bits = (uint8_t *)lr.pBits;
        m.pitch = lr.Pitch;
    }
}

static void unlock_level(D3DBaseTexture *tex, GLenum target, int face, int level)
{
    if (target == GL_TEXTURE_3D)
        D3DVolumeTexture_UnlockBox((D3DVolumeTexture *)tex, level);
    else if (target == GL_TEXTURE_CUBE_MAP)
        D3DCubeTexture_UnlockRect((D3DCubeTexture *)tex, (D3DCUBEMAP_FACES)face, level);
    else
        D3DTexture_UnlockRect((D3DTexture *)tex, level);
}

// Bytes of a storage level (padded to power-of-two sides).
static size_t level_bytes(const Texture *t, int level)
{
    GLsizei w = store_dim(t, t->width, level), h = store_dim(t, t->height, level);
    GLsizei d = t->target == GL_TEXTURE_3D ? store_dim(t, t->depth, level) : 1;
    if (compressed(t))
        return (size_t)((w + 3) / 4) * ((h + 3) / 4) * t->blockBytes;
    return (size_t)w * h * d * t->bpp;
}

// Ensures t has storage for an image of (w, h, d) at `level`. Returns false
// (with the error set) when that is impossible, and drops images that do
// not fit the storage (GL allows them, but the texture is then incomplete
// and there is nowhere to keep them).
// ---------------------------------------------------------------------------
// Images the storage cannot hold
// ---------------------------------------------------------------------------
//
// An NV2A texture has one format and one mipmap chain. GL keeps every image
// as it was given (3.8.1), the texture being incomplete while they disagree
// (3.8.10), so an image that does not fit the storage (another format, or a
// size off its chain) is kept here, as linear texels of its own format
// (RGBA8 for S3TC, as read_level_linear gives them), and goes into the
// storage once that changes to one it fits (attach_detached). The level
// queries, glGetTexImage and glTexSubImage see it. A border it had is not
// kept.
struct DetachedImage {
    DetachedImage *next;
    int face, level;
    GLsizei w, h, d;
    StorageFormat sf;
    GLint internalFormat;
    uint8_t *texels;
};

static DetachedImage *find_detached(const Texture *t, int face, int level)
{
    for (DetachedImage *e = t->detached; e; e = e->next)
        if (e->face == face && e->level == level)
            return e;
    return nullptr;
}

static void free_detached(Texture *t, int face, int level)
{
    for (DetachedImage **pp = &t->detached; *pp; pp = &(*pp)->next)
        if ((*pp)->face == face && (*pp)->level == level) {
            DetachedImage *e = *pp;
            *pp = e->next;
            free(e->texels);
            free(e);
            return;
        }
}

static void free_all_detached(Texture *t)
{
    while (t->detached) {
        DetachedImage *e = t->detached;
        t->detached = e->next;
        free(e->texels);
        free(e);
    }
}

// Takes texels (malloc'd); false without memory (they are freed).
static bool add_detached(Texture *t, int face, int level, GLsizei w, GLsizei h, GLsizei d,
                         const StorageFormat &sf, GLint internalFormat, uint8_t *texels)
{
    free_detached(t, face, level);
    DetachedImage *e = (DetachedImage *)malloc(sizeof(DetachedImage));
    if (!e) {
        free(texels);
        return false;
    }
    *e = { t->detached, face, level, w, h, d, sf, internalFormat, texels };
    t->detached = e;
    return true;
}

static StorageFormat storage_format_of(const Texture *t)
{
    return { t->baseFormat, t->fmt, t->bpp, t->blockBytes, t->signMask, t->nvBase };
}

// t as it would be with format sf: for converting and decoding a detached
// image's texels (convert_image, decode_rgba and the like read these).
static Texture texture_as(const Texture *t, const StorageFormat &sf, GLint internalFormat)
{
    Texture o = *t;
    o.fmt = sf.fmt; o.bpp = sf.bpp; o.blockBytes = sf.blockBytes; o.baseFormat = sf.base;
    o.signMask = sf.sign; o.nvBase = sf.nv; o.internalFormat = internalFormat;
    o.linearDepth = false;
    return o;
}

// The storage is about to be replaced: its images other than (face,
// level), the one being given, are kept aside.
static void detach_all_but(Texture *t, int face, int level)
{
    StorageFormat sf = storage_format_of(t);
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < t->levels && l < kMaxTextureLevels; l++) {
            if (!(t->definedLevels[f] & (1u << l)) || (f == face && l == level))
                continue;
            uint8_t *lin = read_level_linear(t, f, l);
            if (lin)
                add_detached(t, f, l, level_dim(t->width, l), level_dim(t->height, l),
                             t->target == GL_TEXTURE_3D ? level_dim(t->depth, l) : 1, sf, t->internalFormat, lin);
        }
}

static bool s_attaching;          // attach_detached is growing the storage
static bool s_detachWanted;       // ensure_storage: the image does not fit; keep it aside

static bool ensure_storage(Texture *t, int level, GLsizei w, GLsizei h, GLsizei d,
                           const StorageFormat &sf, GLint internalFormat, int face);

// Detached images the storage now fits go into it (growing its chain when
// they are levels past it).
static void attach_detached(Texture *t)
{
    if (s_attaching || !t->tex || !t->detached)
        return;
    s_attaching = true;
    for (DetachedImage **pp = &t->detached; *pp;) {
        DetachedImage *e = *pp;
        // An S3TC image kept decoded goes back into S3TC storage of its
        // format (write_level compresses it again).
        bool recompress = compressed(t) && !e->sf.blockBytes && e->internalFormat == t->internalFormat &&
                          e->sf.base == t->baseFormat;
        bool same = e->sf.fmt == t->fmt && e->sf.nv == t->nvBase && e->sf.sign == t->signMask &&
                    e->sf.base == t->baseFormat;
        bool fit = (same || recompress) && e->face < face_count(t) &&
                   level_dim(t->width, e->level) == e->w && level_dim(t->height, e->level) == e->h &&
                   (t->target != GL_TEXTURE_3D || level_dim(t->depth, e->level) == e->d) &&
                   !(t->definedLevels[e->face] & (1u << e->level));
        if (fit && e->level >= t->levels)
            fit = ensure_storage(t, e->level, e->w, e->h, e->d, storage_format_of(t), t->internalFormat, e->face);
        uint8_t *rgba = nullptr;
        if (fit && recompress && !same) {
            Texture as = texture_as(t, e->sf, e->internalFormat);
            rgba = (uint8_t *)malloc((size_t)e->w * e->h * 4);
            if (rgba)
                decode_rgba(&as, e->texels, (size_t)e->w * e->h, rgba);
            fit = rgba != nullptr;
        }
        if (!fit) {
            pp = &e->next;
            continue;
        }
        write_level(t, e->face, e->level, 0, 0, 0, e->w, e->h, e->d, rgba ? rgba : e->texels);
        free(rgba);
        t->definedLevels[e->face] |= 1u << e->level;
        *pp = e->next;
        free(e->texels);
        free(e);
        g_ctx->dirty |= DIRTY_TEXTURES;
    }
    s_attaching = false;
}

static bool ensure_storage(Texture *t, int level, GLsizei w, GLsizei h, GLsizei d,
                           const StorageFormat &sf, GLint internalFormat, int face)
{
    s_detachWanted = false;
    if (!s_attaching)
        free_detached(t, face, level);      // this image is being given anew
    GLsizei bw = w << level, bh = h << level, bd = t->target == GL_TEXTURE_3D ? d << level : 1;
    bool sameFormat = t->tex && t->fmt == sf.fmt && t->nvBase == sf.nv;
    auto fits = [&]() {
        return level_dim(t->width, level) == w && level_dim(t->height, level) == h &&
               (t->target != GL_TEXTURE_3D || level_dim(t->depth, level) == d);
    };
    if (t->tex && sameFormat && fits() && level < t->levels) {
        t->internalFormat = internalFormat;
        t->signMask = sf.sign;
        t->nvBase = sf.nv;
        t->baseFormat = sf.base;
        return true;
    }
    if (t->tex && (!sameFormat || !fits())) {
        // Replacing level 0, or the only image there is, starts the storage
        // over; any other image that does not fit is dropped.
        bool onlyThis = true;
        for (int f = 0; f < 6; f++)
            if (t->definedLevels[f] & ~((f == face) ? (1u << level) : 0u))
                onlyThis = false;
        if (level != 0 && !onlyThis) {
            // Kept aside by the caller (s_detachWanted).
            t->definedLevels[face] &= ~(1u << level);
            border_free_level(t, face, level);
            s_detachWanted = !s_attaching;
            return false;
        }
        detach_all_but(t, face, level);
        border_free_all(t);
        release_storage(t);
    }
    int want = t->target == GL_TEXTURE_RECTANGLE_ARB ? 1 : full_levels(bw, bh, bd);
    if (t->tex && t->linearDepth) {
        // Mipmaps cannot be linear: back to a swizzled level 0 first.
        uint8_t *lin = (t->definedLevels[0] & 1u) ? read_level_linear(t, 0, 0) : nullptr;
        GLsizei tw = t->width, th = t->height;
        uint32_t keep = t->definedLevels[0];
        release_storage(t);
        t->tex = create_storage(t->target, tw, th, 1, 1, t->fmt);
        if (!t->tex) {
            free(lin);
            set_error(GL_OUT_OF_MEMORY);
            return false;
        }
        t->levels = 1;
        t->width = tw; t->height = th;
        t->definedLevels[0] = keep & 1u;
        if (lin)
            write_level(t, 0, 0, 0, 0, 0, tw, th, 1, lin);
        free(lin);
    }
    if (t->tex) {
        // Grow to a full chain and copy what is there.
        D3DBaseTexture *nt = create_storage(t->target, t->width, t->height, t->depth, want, t->fmt);
        if (!nt) {
            set_error(GL_OUT_OF_MEMORY);
            return false;
        }
        gpu_idle();
        for (int f = 0; f < face_count(t); f++) {
            for (int l = 0; l < t->levels; l++) {
                if (!(t->definedLevels[f] & (1u << l)))
                    continue;
                LevelMap src, dst;
                lock_level(t->tex, t->target, f, l, src, true);
                lock_level(nt, t->target, f, l, dst, false);
                memcpy(dst.bits, src.bits, level_bytes(t, l));
                unlock_level(nt, t->target, f, l);
                unlock_level(t->tex, t->target, f, l);
            }
        }
        uint32_t keep[6];
        memcpy(keep, t->definedLevels, sizeof(keep));
        GLsizei tw = t->width, th = t->height, td = t->depth;
        release_storage(t);
        t->storageGen++;
        t->tex = nt;
        t->levels = want;
        memcpy(t->definedLevels, keep, sizeof(keep));
        t->width = tw; t->height = th; t->depth = td;
        g_ctx->dirty |= DIRTY_TEXTURES;
        attach_detached(t);
        return true;
    }
    // New storage, sized from this image. A level-0 image with plain
    // filtering and no mipmap generation gets just one level.
    int levels = (level == 0 && !mip_filter(t->minFilter) && !t->generateMipmap) ? 1 : want;
    t->tex = create_storage(t->target, bw, bh, bd, levels, sf.fmt);
    if (!t->tex) {
        set_error(GL_OUT_OF_MEMORY);
        return false;
    }
    t->storageGen++;
    t->fmt = sf.fmt; t->bpp = sf.bpp; t->blockBytes = sf.blockBytes; t->baseFormat = sf.base;
    t->signMask = sf.sign; t->nvBase = sf.nv;
    t->internalFormat = internalFormat;
    t->width = bw; t->height = bh; t->depth = bd;
    t->levels = levels;
    memset(t->definedLevels, 0, sizeof(t->definedLevels));
    g_ctx->dirty |= DIRTY_TEXTURES;
    attach_detached(t);
    return true;
}

// Reads a whole level back as linear storage texels (or RGBA8 for S3TC).
static uint8_t *read_level_linear(Texture *t, int face, int level)
{
    GLsizei w = level_dim(t->width, level), h = level_dim(t->height, level);
    GLsizei d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
    size_t n = (size_t)w * h * d;
    uint8_t *out = (uint8_t *)malloc(compressed(t) ? n * 4 : n * t->bpp);
    if (!out)
        return nullptr;
    tex_wait(t->tex);
    LevelMap m;
    lock_level(t->tex, t->target, face, level, m, true);
    if (compressed(t)) {
        GLsizei bw = (w + 3) / 4, bh = (h + 3) / 4;
        for (GLsizei by = 0; by < bh; by++) {
            for (GLsizei bx = 0; bx < bw; bx++) {
                uint8_t px[16][4];
                decode_block(m.bits + ((size_t)by * bw + bx) * t->blockBytes, t->fmt, px);
                for (int i = 0; i < 16; i++) {
                    GLsizei x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h)
                        memcpy(out + ((size_t)y * w + x) * 4, px[i], 4);
                }
            }
        }
    } else if (t->target == GL_TEXTURE_3D) {
        GLsizei sw = store_dim(t, t->width, level), sh = store_dim(t, t->height, level);
        GLsizei sd = store_dim(t, t->depth, level);
        if (sw == w && sh == h && sd == d) {
            // pBox, pPoint and both pitches are all given or all zero (zero:
            // the whole volume, tightly packed); NULL with pitches
            // dereferences pPoint.
            XGUnswizzleBox(m.bits, w, h, d, nullptr, out, 0, 0, nullptr, t->bpp);
        } else {
            D3DBOX box = { 0, 0, (UINT)w, (UINT)h, 0, (UINT)d };
            XGPOINT3D p = { 0, 0, 0 };
            XGUnswizzleBox(m.bits, sw, sh, sd, &box, out, w * t->bpp, w * h * t->bpp, &p, t->bpp);
        }
    } else if (!linear_storage(t) && padded(t)) {
        // The image in the corner of a power-of-two level.
        GLsizei sw = store_dim(t, t->width, level), sh = store_dim(t, t->height, level);
        uint32_t mx, my;
        swizzle_masks((uint32_t)sw, (uint32_t)sh, mx, my);
        const UINT bpp = t->bpp;
        for (GLsizei r = 0; r < h; r++) {
            uint32_t oy = swizzle_spread(my, (uint32_t)r);
            uint8_t *dst = out + (size_t)r * w * bpp;
            for (GLsizei q = 0; q < w; q++)
                memcpy(dst + (size_t)q * bpp, m.bits + (size_t)(swizzle_spread(mx, (uint32_t)q) | oy) * bpp, bpp);
        }
    } else if (linear_storage(t)) {
        for (GLsizei r = 0; r < h; r++)
            memcpy(out + (size_t)r * w * t->bpp, m.bits + (size_t)r * m.pitch, (size_t)w * t->bpp);
    } else {
        XGUnswizzleRect(m.bits, w, h, nullptr, out, 0, nullptr, t->bpp);
    }
    unlock_level(t->tex, t->target, face, level);
    return out;
}

// The padding of a padded level, per axis: storage index x (n <= x < sn)
// stands for an image index past the image's end (the first part) or
// before its start (the rest: the storage's end, which the hardware's WRAP
// reaches from coordinates just below 0). It holds what GL's wrap mode
// samples there: the image repeated or mirrored, its edge, or (-1) the
// border colour. Coordinates within the padding's reach therefore sample
// exactly as GL says, filtering across the image's edge included.
static int pad_source(int x, int n, int sn, GLenum wrap)
{
    // Only repeat and mirror wrap the storage (lin_address): under the
    // clamps every padding texel is past the image's end.
    if (wrap != GL_REPEAT && wrap != GL_MIRRORED_REPEAT)
        return (wrap == GL_CLAMP_TO_BORDER || wrap == GL_CLAMP) ? -1 : n - 1;
    int after = sn - n - (sn - n) / 2;
    int v = x < n + after ? x : x - sn;
    switch (wrap) {
    case GL_REPEAT:
        return ((v % n) + n) % n;
    case GL_MIRRORED_REPEAT: {
        int p = 2 * n, m = ((v % p) + p) % p;
        return m < n ? m : p - 1 - m;
    }
    case GL_CLAMP_TO_BORDER:
    case GL_CLAMP:
        return -1;
    default:
        return v < 0 ? 0 : (v >= n ? n - 1 : v);
    }
}

// How far past 0..1 (in image texels) the padding reaches on each side.
static void pad_reach(GLsizei n, GLsizei sn, int *before, int *after)
{
    *after = sn - n - (sn - n) / 2;
    *before = (sn - n) / 2;
}

// The padding's key: what it depends on.
static uint32_t pad_key(const Texture *t)
{
    uint32_t k = (uint32_t)(t->wrapS & 0xffff) * 31u + (uint32_t)(t->wrapT & 0xffff);
    k = k * 31u + (uint32_t)(t->wrapR & 0xffff);
    for (int i = 0; i < 4; i++) {
        uint32_t b;
        memcpy(&b, &t->borderColor[i], 4);
        k = k * 31u + b;
    }
    return k;
}

// The border colour as one storage texel; false for formats without one
// (depth, index, NV and compressed texels: their border padding holds the
// edge texels).
static bool pad_border_texel(const Texture *t, uint8_t out[4])
{
    if (is_depth(t) || is_index(t) || nv_texels(t) || compressed(t))
        return false;
    uint8_t rgba[4];
    for (int i = 0; i < 4; i++)
        rgba[i] = (uint8_t)(clampf(t->borderColor[i], 0.0f, 1.0f) * 255.0f + 0.5f);
    encode_texels(rgba, 1, t->fmt, out);
    return true;
}

// Fills the padding of a 2D level (lw x lh image in the corner of its
// storage) from the image, by the wrap modes (pad_source).
static void pad_level(const Texture *t, const LevelMap &m, int level, GLsizei lw, GLsizei lh)
{
    GLsizei sw = store_dim(t, t->width, level), sh = store_dim(t, t->height, level);
    uint8_t border[4];
    bool hasBorder = pad_border_texel(t, border);
    GLenum ws = t->wrapS, wt = t->target == GL_TEXTURE_1D ? GL_CLAMP_TO_EDGE : t->wrapT;
    if (!hasBorder) {
        if (ws == GL_CLAMP || ws == GL_CLAMP_TO_BORDER) ws = GL_CLAMP_TO_EDGE;
        if (wt == GL_CLAMP || wt == GL_CLAMP_TO_BORDER) wt = GL_CLAMP_TO_EDGE;
    }
    const UINT bpp = t->bpp;
    // Levels this small are linear in memory (see write_level).
    bool lin = sw <= 2 || sh <= 1;
    uint32_t mx = 0, my = 0;
    if (!lin)
        swizzle_masks((uint32_t)sw, (uint32_t)sh, mx, my);
    auto at = [&](GLsizei q, GLsizei r) -> uint8_t * {
        return m.bits + (lin ? ((size_t)r * sw + q) : (size_t)(swizzle_spread(mx, (uint32_t)q) |
                                                              swizzle_spread(my, (uint32_t)r))) * bpp;
    };
    for (GLsizei r = 0; r < sh; r++) {
        int sr = r < lh ? r : pad_source(r, lh, sh, wt);
        for (GLsizei q = r < lh ? lw : 0; q < sw; q++) {
            int sq = q < lw ? q : pad_source(q, lw, sw, ws);
            if (sr < 0 || sq < 0)
                memcpy(at(q, r), border, bpp);
            else
                memcpy(at(q, r), at(sq, sr), bpp);
        }
    }
}

// The same for a 3D level (r by wrapR too), through a linear copy.
static void pad_level_3d(const Texture *t, const LevelMap &m, int level, GLsizei lw, GLsizei lh, GLsizei ld)
{
    GLsizei sw = store_dim(t, t->width, level), sh = store_dim(t, t->height, level);
    GLsizei sd = store_dim(t, t->depth, level);
    const UINT bpp = t->bpp;
    uint8_t *v = (uint8_t *)malloc((size_t)sw * sh * sd * bpp);
    if (!v)
        return;
    XGUnswizzleBox(m.bits, sw, sh, sd, nullptr, v, 0, 0, nullptr, bpp);
    uint8_t border[4];
    bool hasBorder = pad_border_texel(t, border);
    GLenum wrap[3] = { t->wrapS, t->wrapT, t->wrapR };
    for (GLenum &w : wrap)
        if (!hasBorder && (w == GL_CLAMP || w == GL_CLAMP_TO_BORDER))
            w = GL_CLAMP_TO_EDGE;
    for (GLsizei z = 0; z < sd; z++) {
        int sz = z < ld ? z : pad_source(z, ld, sd, wrap[2]);
        for (GLsizei y = 0; y < sh; y++) {
            int sy = y < lh ? y : pad_source(y, lh, sh, wrap[1]);
            for (GLsizei x = (z < ld && y < lh) ? lw : 0; x < sw; x++) {
                int sx = x < lw ? x : pad_source(x, lw, sw, wrap[0]);
                uint8_t *d = v + (((size_t)z * sh + y) * sw + x) * bpp;
                if (sx < 0 || sy < 0 || sz < 0)
                    memcpy(d, border, bpp);
                else
                    memcpy(d, v + (((size_t)sz * sh + sy) * sw + sx) * bpp, bpp);
            }
        }
    }
    XGSwizzleBox(v, 0, 0, nullptr, m.bits, sw, sh, sd, nullptr, bpp);
    free(v);
}

// Every level's padding again (the wrap modes or border colour changed, or
// the GPU drew into a level). Cube maps are sampled from npot_view instead.
static void pad_refresh(Texture *t)
{
    t->padKey = pad_key(t);
    t->padStale = false;
    if (!t->tex || !padded(t) || t->target == GL_TEXTURE_CUBE_MAP || compressed(t))
        return;
    for (int l = 0; l < t->levels; l++) {
        if (!(t->definedLevels[0] & (1u << l)))
            continue;
        LevelMap m;
        lock_level(t->tex, t->target, 0, l, m, false);
        if (t->target == GL_TEXTURE_3D)
            pad_level_3d(t, m, l, level_dim(t->width, l), level_dim(t->height, l), level_dim(t->depth, l));
        else
            pad_level(t, m, l, level_dim(t->width, l), level_dim(t->height, l));
        unlock_level(t->tex, t->target, 0, l);
    }
}

void texture_gpu_written(Texture *t)
{
    if (t && padded(t))
        t->padStale = true;
    if (t)
        tex_drawn(t->tex);
}


// Writes linear data into a region of a level. `lin` holds storage texels,
// or RGBA8 for S3TC (compressed here, a whole level at a time).
static void write_level(Texture *t, int face, int level, GLint x, GLint y, GLint z,
                        GLsizei w, GLsizei h, GLsizei d, const uint8_t *lin)
{
    t->contentGen++;
    GLsizei lw = level_dim(t->width, level), lh = level_dim(t->height, level);
    GLsizei ld = t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
    if (compressed(t)) {
        // The whole level is compressed again: the new texels, patched into
        // the decoded level when they are only part of it.
        const uint8_t *rgba = lin;
        uint8_t *patched = nullptr;
        if (!(x == 0 && y == 0 && w == lw && h == lh)) {
            patched = (t->definedLevels[face] & (1u << level)) ? read_level_linear(t, face, level)
                                                                : (uint8_t *)calloc((size_t)lw * lh, 4);
            if (!patched)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            for (GLsizei r = 0; r < h; r++)
                memcpy(patched + ((size_t)(y + r) * lw + x) * 4, lin + (size_t)r * w * 4, (size_t)w * 4);
            rgba = patched;
        }
        // GL_COMPRESSED_RGB_S3TC_DXT1 has no alpha: every texel is opaque
        // (the source's alpha would make DXT1 blocks transparent black).
        S3tcMode mode = t->fmt == D3DFMT_DXT1 ? (t->baseFormat == GL_RGB ? S3TC_DXT1_OPAQUE : S3TC_DXT1_PUNCH)
                        : t->fmt == D3DFMT_DXT3 ? S3TC_DXT3 : S3TC_DXT5;
        GLsizei bw = (lw + 3) / 4, bh = (lh + 3) / 4;
        LevelMap m;
        lock_level(t->tex, t->target, face, level, m, false);
        uint8_t block[64];
        for (GLsizei by = 0; by < bh; by++) {
            for (GLsizei bx = 0; bx < bw; bx++) {
                // A block past the level's edge repeats its last row and column.
                for (int r = 0; r < 4; r++) {
                    GLsizei sy = by * 4 + r < lh ? by * 4 + r : lh - 1;
                    const uint8_t *row = rgba + (size_t)sy * lw * 4;
                    if (bx * 4 + 4 <= lw) {
                        memcpy(block + r * 16, row + (size_t)bx * 16, 16);
                    } else {
                        for (int c = 0; c < 4; c++) {
                            GLsizei sx = bx * 4 + c < lw ? bx * 4 + c : lw - 1;
                            memcpy(block + r * 16 + c * 4, row + (size_t)sx * 4, 4);
                        }
                    }
                }
                s3tc_compress_block(block, mode, m.bits + ((size_t)by * bw + bx) * t->blockBytes);
            }
        }
        unlock_level(t->tex, t->target, face, level);
        free(patched);
        return;
    }
    LevelMap m;
    lock_level(t->tex, t->target, face, level, m, false);   // waits for the GPU
    if (linear_storage(t)) {
        for (GLsizei r = 0; r < h; r++)
            memcpy(m.bits + (size_t)(y + r) * m.pitch + (size_t)x * t->bpp,
                   lin + (size_t)r * w * t->bpp, (size_t)w * t->bpp);
    } else if (t->target == GL_TEXTURE_3D) {
        D3DBOX box = { 0, 0, (UINT)w, (UINT)h, 0, (UINT)d };
        XGPOINT3D p = { (UINT)x, (UINT)y, (UINT)z };
        XGSwizzleBox(lin, w * t->bpp, w * h * t->bpp, &box, m.bits, store_dim(t, t->width, level),
                     store_dim(t, t->height, level), store_dim(t, t->depth, level), &p, t->bpp);
    } else if (x == 0 && y == 0 && w == lw && h == lh && !padded(t)) {
        if (!swizzle_whole_level(m.bits, lin, (uint32_t)lw, (uint32_t)lh, t->bpp))
            XGSwizzleRect(lin, 0, nullptr, m.bits, lw, lh, nullptr, t->bpp);
    } else if (store_dim(t, t->width, level) <= 2 || store_dim(t, t->height, level) <= 1) {
        // XGSwizzleRect copies levels this small whole, ignoring the
        // rectangle and point; their swizzled order is the linear one.
        GLsizei sw = store_dim(t, t->width, level);
        for (GLsizei r = 0; r < h; r++)
            memcpy(m.bits + ((size_t)(y + r) * sw + x) * t->bpp,
                   lin + (size_t)r * w * t->bpp, (size_t)w * t->bpp);
    } else if (swizzle_rect_bpp(m.bits, (uint32_t)store_dim(t, t->width, level),
                                (uint32_t)store_dim(t, t->height, level), (uint32_t)x, (uint32_t)y, (uint32_t)w,
                                (uint32_t)h, lin, (size_t)w * t->bpp, t->bpp)) {
        // Part of a swizzled level in 4x4 blocks.
    } else {
        // Part of a swizzled level, texel by texel. XGSwizzleRect's
        // sub-rectangle path misplaces rows (measured on the console: 16x16
        // quadrants of a 32x32 RGBA8 level, RXDK-Libs-Tests/Piglit
        // local/copytexsub-diag), so it is only used for whole levels.
        uint32_t mx, my;
        swizzle_masks((uint32_t)store_dim(t, t->width, level), (uint32_t)store_dim(t, t->height, level), mx, my);
        const UINT bpp = t->bpp;
        for (GLsizei r = 0; r < h; r++) {
            uint32_t oy = swizzle_spread(my, (uint32_t)(y + r));
            const uint8_t *src = lin + (size_t)r * w * bpp;
            for (GLsizei q = 0; q < w; q++)
                memcpy(m.bits + (size_t)(swizzle_spread(mx, (uint32_t)(x + q)) | oy) * bpp, src + (size_t)q * bpp,
                       bpp);
        }
    }
    if (padded(t) && t->target != GL_TEXTURE_CUBE_MAP) {
        // The padding continues the image (by the wrap modes): it may read
        // any texel near the image's edges. With other wrap modes than it
        // was made for, every level is made again before the next draw.
        if (t->target == GL_TEXTURE_3D)
            pad_level_3d(t, m, level, lw, lh, ld);
        else
            pad_level(t, m, level, lw, lh);
        if (t->padKey != pad_key(t))
            t->padStale = true;
    }
    unlock_level(t->tex, t->target, face, level);
}

// ---------------------------------------------------------------------------
// Texture borders
// ---------------------------------------------------------------------------
//
// A GL image can have a one-texel border. The NV2A has border textures: a
// four-texel fringe around every level (texel (-4, -4) comes first), each
// level padded to POT(size + 8) in every dimension, read by the BORDER and
// CLAMPTOEDGE (GL_CLAMP) address modes, and flagged by a clear
// D3DFORMAT_BORDERSOURCE_COLOR bit (XDK, texture addressing whitepaper).
// D3D does not lay them out, so libgl builds them itself.
//
// The border texels of each image (its "shell") are kept beside the normal
// storage, which the other wrap modes and every CPU path use; the fringed
// copy is built when a GL_CLAMP or GL_CLAMP_TO_BORDER wrap mode needs it,
// and rebuilt when the texels change. The fringe repeats the GL border
// texel outward; past it (more than four texels off the image) the
// hardware samples the border colour, which libgl sets to the base level's
// corner border texel (exact when the border is one colour).
//
// A padded image (ARB_texture_non_power_of_two) is fringed around its
// power-of-two storage: on an axis that clamps, the padding past the image
// and the fringe hold the border texels (the image's edge texels under
// GL_CLAMP_TO_EDGE), and the low fringe sits next to the image's first
// texel; on an axis that repeats or mirrors, the padding is the wrapped
// image as usual (pad_source). Depth images keep their border too (a format
// alias of the copy when sampled without compare, as depth_alias).

struct TexBorder {
    uint8_t *shell[6][kMaxTextureLevels];   // border texels (storage texels)
    D3DBaseTexture *hw;                     // the fringed copy (a registered header)
    D3DBaseTexture *depthAlias;             // hw read as colour (depth images without compare)
    void *mem;
    uint32_t builtContent, builtStorage, builtPad;
    DWORD color;                            // the hardware border colour
};

struct ShellDims {
    GLsizei w, h, d;                        // the image inside the border
    int bx, by, bz;                         // border width on each axis (0 or 1)
};

static ShellDims shell_dims(const Texture *t, int level)
{
    ShellDims s;
    s.w = level_dim(t->width, level);
    s.h = level_dim(t->height, level);
    s.d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
    s.bx = 1;
    s.by = t->target == GL_TEXTURE_1D ? 0 : 1;
    s.bz = t->target == GL_TEXTURE_3D ? 1 : 0;
    return s;
}

// The shell, in order: the plane before the image (3D), then for each plane
// of the image the row above it, two texels for each row, the row below,
// then the plane after it.
static size_t shell_count(const ShellDims &s)
{
    size_t W2 = (size_t)s.w + 2 * s.bx, H2 = (size_t)s.h + 2 * s.by;
    size_t P = 2 * s.by * W2 + (size_t)s.h * 2 * s.bx;
    return (s.bz ? 2 * W2 * H2 : 0) + (size_t)s.d * P;
}

// Index of border texel (x, y, z) in the shell; -1 inside the image.
static long shell_index(const ShellDims &s, GLint x, GLint y, GLint z)
{
    if (x >= 0 && x < s.w && y >= 0 && y < s.h && z >= 0 && z < s.d)
        return -1;
    long W2 = s.w + 2 * s.bx, H2 = s.h + 2 * s.by;
    long P = 2L * s.by * W2 + (long)s.h * 2 * s.bx;
    long xi = x + s.bx, yi = y + s.by;
    if (z < 0)
        return yi * W2 + xi;
    long base = s.bz ? W2 * H2 : 0;
    if (z >= s.d)
        return base + (long)s.d * P + yi * W2 + xi;
    base += (long)z * P;
    if (y < 0)
        return base + xi;
    if (y >= s.h)
        return base + s.by * W2 + (long)s.h * 2 * s.bx + xi;
    return base + s.by * W2 + (long)y * 2 * s.bx + (x < 0 ? 0 : 1);
}

static inline bool level_has_border(const Texture *t, int face, int level)
{
    return ((t->borderLevels[face] >> level) & 1u) != 0;
}

// Images that keep their border: every uncompressed image (S3TC images with
// a border are stored uncompressed, GL 1.5 3.8.3) but a linear depth
// texture's and a padded cube map's (sampled from its resampled copy,
// npot_view).
static bool border_supported(const Texture *t)
{
    return !compressed(t) && !is_rect(t->target) && !t->linearDepth &&
           !(padded(t) && t->target == GL_TEXTURE_CUBE_MAP);
}

static void border_free_hw(Texture *t)
{
    TexBorder *b = t->bdr;
    if (!b || !b->hw)
        return;
    gpu_idle();
    for (int s = 0; s < kMaxUnits; s++)
        D3DDevice_SetTexture(s, nullptr);
    g_ctx->dirty |= DIRTY_TEXTURES;
    free(b->hw);
    free(b->depthAlias);
    D3D_FreeContiguousMemory(b->mem);
    b->hw = nullptr;
    b->depthAlias = nullptr;
    b->mem = nullptr;
}

static void border_free_level(Texture *t, int face, int level)
{
    t->borderLevels[face] &= ~(1u << level);
    if (t->bdr) {
        free(t->bdr->shell[face][level]);
        t->bdr->shell[face][level] = nullptr;
    }
}

static void border_free_all(Texture *t)
{
    memset(t->borderLevels, 0, sizeof(t->borderLevels));
    if (!t->bdr)
        return;
    border_free_hw(t);
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < kMaxTextureLevels; l++)
            free(t->bdr->shell[f][l]);
    free(t->bdr);
    t->bdr = nullptr;
}

// Gives (face, level) a border (texels zero until stored).
static bool border_alloc_level(Texture *t, int face, int level)
{
    if (!t->bdr) {
        t->bdr = (TexBorder *)calloc(1, sizeof(TexBorder));
        if (!t->bdr)
            return false;
    }
    uint8_t *&sh = t->bdr->shell[face][level];
    free(sh);
    sh = (uint8_t *)calloc(shell_count(shell_dims(t, level)), t->bpp);
    if (!sh) {
        t->borderLevels[face] &= ~(1u << level);
        return false;
    }
    t->borderLevels[face] |= 1u << level;
    t->contentGen++;
    return true;
}

// Stores the border texels of a linear region of storage texels whose first
// texel is image texel (ox, oy, oz).
static void border_store(Texture *t, int face, int level, const uint8_t *src,
                         GLint ox, GLint oy, GLint oz, GLsizei w, GLsizei h, GLsizei d)
{
    uint8_t *sh = t->bdr ? t->bdr->shell[face][level] : nullptr;
    if (!sh)
        return;
    ShellDims s = shell_dims(t, level);
    UINT bpp = t->bpp;
    for (GLsizei k = 0; k < d; k++)
        for (GLsizei j = 0; j < h; j++)
            for (GLsizei i = 0; i < w; i++) {
                long n = shell_index(s, ox + i, oy + j, oz + k);
                if (n >= 0)
                    memcpy(sh + (size_t)n * bpp, src + (((size_t)k * h + j) * w + i) * bpp, bpp);
            }
    t->contentGen++;
}

// The part of a linear region (first texel at image texel (ox, oy, oz))
// inside the image, as a new buffer with its origin and size; NULL when
// the region has none of it (or memory ran out).
static uint8_t *crop_interior(const Texture *t, int level, const uint8_t *src, GLint ox, GLint oy, GLint oz,
                              GLsizei w, GLsizei h, GLsizei d, GLint &ix, GLint &iy, GLint &iz,
                              GLsizei &iw, GLsizei &ih, GLsizei &id)
{
    ShellDims s = shell_dims(t, level);
    GLint x0 = ox < 0 ? 0 : ox, y0 = oy < 0 ? 0 : oy, z0 = oz < 0 ? 0 : oz;
    GLint x1 = ox + w < s.w ? ox + w : s.w;
    GLint y1 = oy + h < s.h ? oy + h : s.h;
    GLint z1 = oz + d < s.d ? oz + d : s.d;
    if (x1 <= x0 || y1 <= y0 || z1 <= z0)
        return nullptr;
    ix = x0; iy = y0; iz = z0;
    iw = x1 - x0; ih = y1 - y0; id = z1 - z0;
    UINT bpp = t->bpp;
    uint8_t *o = (uint8_t *)malloc((size_t)iw * ih * id * bpp);
    if (!o)
        return nullptr;
    for (GLsizei k = 0; k < id; k++)
        for (GLsizei j = 0; j < ih; j++)
            memcpy(o + ((size_t)k * ih + j) * iw * bpp,
                   src + (((size_t)(z0 - oz + k) * h + (y0 - oy + j)) * w + (x0 - ox)) * bpp,
                   (size_t)iw * bpp);
    return o;
}

// Writes a linear region of storage texels whose first texel is image
// texel (x, y, z): its border texels to the shell, the rest to the level.
static void write_region(Texture *t, int face, int level, GLint x, GLint y, GLint z,
                         GLsizei w, GLsizei h, GLsizei d, const uint8_t *lin)
{
    ShellDims s = shell_dims(t, level);
    if (x >= 0 && y >= 0 && z >= 0 && x + w <= s.w && y + h <= s.h && z + d <= s.d) {
        write_level(t, face, level, x, y, z, w, h, d, lin);
        return;
    }
    border_store(t, face, level, lin, x, y, z, w, h, d);
    GLint ix = 0, iy = 0, iz = 0;
    GLsizei iw = 0, ih = 0, id = 0;
    uint8_t *in = crop_interior(t, level, lin, x, y, z, w, h, d, ix, iy, iz, iw, ih, id);
    if (in) {
        write_level(t, face, level, ix, iy, iz, iw, ih, id, in);
        free(in);
    }
}

// A generated mipmap level's border: each border texel point-sampled from
// the level above (which works for every storage format).
static void border_from_parent(Texture *t, int face, int level, const uint8_t *parentLin)
{
    if (!level_has_border(t, face, level - 1) || !border_alloc_level(t, face, level))
        return;
    ShellDims s = shell_dims(t, level), p = shell_dims(t, level - 1);
    const uint8_t *psh = t->bdr->shell[face][level - 1];
    uint8_t *sh = t->bdr->shell[face][level];
    UINT bpp = t->bpp;
    auto up = [](GLint c, GLsizei n, GLsizei pn) -> GLint {
        return c < 0 ? -1 : c >= n ? pn : (2 * c < pn ? 2 * c : pn - 1);
    };
    for (GLint z = -s.bz; z < s.d + s.bz; z++)
        for (GLint y = -s.by; y < s.h + s.by; y++)
            for (GLint x = -s.bx; x < s.w + s.bx; x++) {
                long n = shell_index(s, x, y, z);
                if (n < 0)
                    continue;
                GLint px = up(x, s.w, p.w), py = up(y, s.h, p.h), pz = up(z, s.d, p.d);
                long pn = shell_index(p, px, py, pz);
                const uint8_t *src = pn >= 0 ? psh + (size_t)pn * bpp
                                             : parentLin + (((size_t)pz * p.h + py) * p.w + px) * bpp;
                memcpy(sh + (size_t)n * bpp, src, bpp);
            }
    t->contentGen++;
}

// GL: every image the texture uses has the base image's border width.
static bool borders_consistent(const Texture *t, int first, int last)
{
    uint32_t want = (t->borderLevels[0] >> t->baseLevel) & 1u;
    for (int f = 0; f < face_count(t); f++)
        for (int l = first; l <= last; l++)
            if (((t->borderLevels[f] >> l) & 1u) != want)
                return false;
    return true;
}

static GLsizei pot_at_least(GLsizei v)
{
    GLsizei p = 1;
    while (p < v)
        p <<= 1;
    return p;
}

// Whether the texture is drawn from its fringed copy: it has borders and a
// wrap mode that reads them, within the NV2A's border texture sizes.
static bool border_hw_needed(const Texture *t)
{
    if (!t->bdr || !t->tex || !border_supported(t) || !level_has_border(t, 0, t->baseLevel))
        return false;
    GLsizei limit = t->target == GL_TEXTURE_3D ? 256 : 2048;
    if (store_dim(t, t->width, 0) > limit || store_dim(t, t->height, 0) > limit ||
        (t->target == GL_TEXTURE_3D && store_dim(t, t->depth, 0) > limit))
        return false;
    auto reads = [](GLenum w) { return w == GL_CLAMP || w == GL_CLAMP_TO_BORDER; };
    return reads(t->wrapS) || (t->target != GL_TEXTURE_1D && reads(t->wrapT)) ||
           (t->target == GL_TEXTURE_3D && reads(t->wrapR));
}

// The fringed copy of t (built or rebuilt as needed); NULL without memory.
static D3DBaseTexture *border_texture(Texture *t)
{
    TexBorder *b = t->bdr;
    const bool pad = padded(t);
    const uint32_t padKey = pad ? pad_key(t) : 0;
    if (b->hw && b->builtContent == t->contentGen && b->builtStorage == t->storageGen && b->builtPad == padKey)
        return b->hw;
    border_free_hw(t);
    const bool vol = t->target == GL_TEXTURE_3D;
    const UINT bpp = t->bpp;
    const int faces = face_count(t);
    const GLenum wraps[3] = { t->wrapS, t->target == GL_TEXTURE_1D ? GL_CLAMP_TO_EDGE : t->wrapT, t->wrapR };
    // The image texel (or border texel, -1 or n) storage index q (-4 ..
    // sn + 3) of an axis holds: n image texels in sn of storage.
    auto source = [](GLint q, GLsizei n, GLsizei sn, GLenum wrap, int bw) -> GLint {
        if (q < 0)
            return -bw;
        if (q < n)
            return q;
        if (q < sn && (wrap == GL_REPEAT || wrap == GL_MIRRORED_REPEAT))
            return pad_source(q, n, sn, wrap);
        if (q < sn && wrap == GL_CLAMP_TO_EDGE)
            return n - 1;
        return n - 1 + bw;
    };
    size_t off[kMaxTextureLevels], faceBytes = 0;
    for (int l = 0; l < t->levels; l++) {
        off[l] = faceBytes;
        faceBytes += (size_t)pot_at_least(store_dim(t, t->width, l) + 8) *
                     pot_at_least(store_dim(t, t->height, l) + 8) *
                     (vol ? pot_at_least(store_dim(t, t->depth, l) + 8) : 1) * bpp;
    }
    if (faces > 1)
        faceBytes = (faceBytes + D3DTEXTURE_CUBEFACE_ALIGNMENT - 1) & ~(size_t)(D3DTEXTURE_CUBEFACE_ALIGNMENT - 1);
    uint8_t *mem = (uint8_t *)D3D_AllocContiguousMemory((DWORD)(faceBytes * faces), D3DTEXTURE_ALIGNMENT);
    D3DBaseTexture *hdr = (D3DBaseTexture *)malloc(sizeof(D3DTexture));
    if (!mem || !hdr) {
        if (mem)
            D3D_FreeContiguousMemory(mem);
        free(hdr);
        return nullptr;
    }
    for (int f = 0; f < faces; f++) {
        for (int l = 0; l < t->levels; l++) {
            ShellDims s = shell_dims(t, l);
            GLsizei sw = store_dim(t, t->width, l), shh = store_dim(t, t->height, l);
            GLsizei sd = vol ? store_dim(t, t->depth, l) : 1;
            GLsizei pw = pot_at_least(sw + 8), ph = pot_at_least(shh + 8), pd = vol ? pot_at_least(sd + 8) : 1;
            uint8_t *pad = (uint8_t *)calloc((size_t)pw * ph * pd, bpp);
            uint8_t *lin = (t->definedLevels[f] >> l) & 1u ? read_level_linear(t, f, l) : nullptr;
            const uint8_t *sh = level_has_border(t, f, l) ? b->shell[f][l] : nullptr;
            if (pad && lin) {
                // Storage texel (x, y, z) at (x + 4, y + 4, z + 4); the
                // fringe repeats the nearest border texel.
                int bx = sh ? s.bx : 0, by = sh ? s.by : 0, bz = sh ? s.bz : 0;
                for (GLsizei pz = 0; pz < pd && pz < sd + 8; pz++) {
                    GLint z = vol ? source(pz - 4, s.d, sd, wraps[2], bz) : 0;
                    for (GLsizei py = 0; py < ph && py < shh + 8; py++) {
                        GLint y = source(py - 4, s.h, shh, wraps[1], by);
                        for (GLsizei px = 0; px < pw && px < sw + 8; px++) {
                            GLint x = source(px - 4, s.w, sw, wraps[0], bx);
                            long n = sh ? shell_index(s, x, y, z) : -1;
                            const uint8_t *src = n >= 0 ? sh + (size_t)n * bpp
                                                        : lin + (((size_t)z * s.h + y) * s.w + x) * bpp;
                            memcpy(pad + (((size_t)pz * ph + py) * pw + px) * bpp, src, bpp);
                        }
                    }
                }
            }
            uint8_t *dst = mem + (size_t)f * faceBytes + off[l];
            if (pad) {
                if (vol)
                    XGSwizzleBox(pad, 0, 0, nullptr, dst, pw, ph, pd, nullptr, bpp);   // all zero: whole volume
                else
                    XGSwizzleRect(pad, 0, nullptr, dst, pw, ph, nullptr, bpp);
            }
            free(pad);
            free(lin);
        }
    }
    // The same texture (format, sizes, levels) over the fringed memory,
    // flagged as a border texture.
    memcpy(hdr, t->tex, sizeof(D3DTexture));
    hdr->Common = 1 | (t->tex->Common & D3DCOMMON_TYPE_MASK);
    hdr->Data = 0;
    hdr->Lock = 0;
    ((D3DPixelContainer *)hdr)->Format &= ~(DWORD)D3DFORMAT_BORDERSOURCE_COLOR;
    D3DResource_Register((D3DResource *)hdr, mem);
    b->hw = hdr;
    b->mem = mem;
    b->builtContent = t->contentGen;
    b->builtStorage = t->storageGen;
    b->builtPad = padKey;
    uint8_t rgba[4] = { 0, 0, 0, 0 };
    const uint8_t *corner = b->shell[0][t->baseLevel];
    if (corner && !is_depth(t))
        decode_rgba(t, corner, 1, rgba);
    b->color = (DWORD)rgba[3] << 24 | (DWORD)rgba[0] << 16 | (DWORD)rgba[1] << 8 | rgba[2];
    return hdr;
}

// Mipmap generation (GL_GENERATE_MIPMAP): box-filters each level from the
// one above it.
static int gpu_generate_mipmaps(Texture *t, int face, int base, int last);

static void generate_mipmaps(Texture *t, int face);

// SGIS_generate_mipmap: the levels below the base level are made from it
// whenever it changes. Storage made with one level (a filter without
// mipmaps when level 0 was specified) gets its levels first, as
// glGenerateMipmapEXT does.
static bool ensure_storage(Texture *t, int level, GLsizei w, GLsizei h, GLsizei d,
                           const StorageFormat &sf, GLint internalFormat, int face);
static void auto_mipmaps(Texture *t, int face)
{
    if (t->levels < 2 && t->target != GL_TEXTURE_RECTANGLE_ARB &&
        (t->width > 1 || t->height > 1 || (t->target == GL_TEXTURE_3D && t->depth > 1))) {
        GLsizei w = level_dim(t->width, 1), h = level_dim(t->height, 1);
        GLsizei d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, 1) : 1;
        StorageFormat sf = { t->baseFormat, t->fmt, t->bpp, t->blockBytes, t->signMask, t->nvBase };
        if (!ensure_storage(t, 1, w, h, d, sf, t->internalFormat, face))
            return;
    }
    generate_mipmaps(t, face);
}

static void generate_mipmaps(Texture *t, int face)
{
    int base = t->baseLevel;
    int last = last_level(t);
    if (last >= t->levels)
        last = t->levels - 1;
    if (base >= last || !(t->definedLevels[face] & (1u << base)))
        return;
    // As many levels as the GPU can draw into, then the rest here from the
    // last of those.
    base = gpu_generate_mipmaps(t, face, base, last);
    if (base >= last)
        return;
    uint8_t *src = read_level_linear(t, face, base);
    if (!src)
        return;
    // Point-sampled: averages of depths, indices or signed bytes mean nothing.
    bool dep = is_depth(t) || is_index(t) || nv_texels(t);
    UINT texel = compressed(t) ? 4 : t->bpp;
    for (int l = base + 1; l <= last; l++) {
        GLsizei sw = level_dim(t->width, l - 1), sh = level_dim(t->height, l - 1);
        GLsizei sd = t->target == GL_TEXTURE_3D ? level_dim(t->depth, l - 1) : 1;
        GLsizei w = level_dim(t->width, l), h = level_dim(t->height, l);
        GLsizei d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, l) : 1;
        // Work in RGBA8 (or depth floats).
        size_t sn = (size_t)sw * sh * sd, n = (size_t)w * h * d;
        uint8_t *srgba = (uint8_t *)malloc(sn * 4);
        uint8_t *drgba = (uint8_t *)malloc(n * 4);
        uint8_t *dst = (uint8_t *)malloc(n * texel);
        if (!srgba || !drgba || !dst) {
            free(srgba); free(drgba); free(dst);
            break;
        }
        if (dep) {
            // Depth: point-sample (averaging depths has no meaning for a
            // shadow map).
            for (GLsizei k = 0; k < d; k++)
                for (GLsizei j = 0; j < h; j++)
                    for (GLsizei i = 0; i < w; i++) {
                        size_t si = ((size_t)(k * 2 < sd ? k * 2 : 0) * sh + (j * 2 < sh ? j * 2 : 0)) * sw +
                                    (i * 2 < sw ? i * 2 : 0);
                        memcpy(dst + ((size_t)k * h * w + (size_t)j * w + i) * texel, src + si * texel, texel);
                    }
        } else {
            if (compressed(t))
                memcpy(srgba, src, sn * 4);
            else
                decode_rgba(t, src, sn, srgba);
            for (GLsizei k = 0; k < d; k++) {
                for (GLsizei j = 0; j < h; j++) {
                    for (GLsizei i = 0; i < w; i++) {
                        unsigned sum[4] = { 0, 0, 0, 0 }, cnt = 0;
                        for (int dz = 0; dz < (sd > 1 ? 2 : 1); dz++)
                            for (int dy = 0; dy < (sh > 1 ? 2 : 1); dy++)
                                for (int dx = 0; dx < (sw > 1 ? 2 : 1); dx++) {
                                    size_t si = ((size_t)(k * 2 + dz) * sh + (j * 2 + dy)) * sw + (i * 2 + dx);
                                    for (int ch = 0; ch < 4; ch++)
                                        sum[ch] += srgba[si * 4 + ch];
                                    cnt++;
                                }
                        uint8_t *o = drgba + (((size_t)k * h + j) * w + i) * 4;
                        for (int ch = 0; ch < 4; ch++)
                            o[ch] = (uint8_t)((sum[ch] + cnt / 2) / cnt);
                    }
                }
            }
            if (compressed(t))
                memcpy(dst, drgba, n * 4);
            else
                encode_texels(drgba, n, t->fmt, dst);
        }
        write_level(t, face, l, 0, 0, 0, w, h, d, dst);
        t->definedLevels[face] |= 1u << l;
        if (level_has_border(t, face, l - 1))
            border_from_parent(t, face, l, src);
        else
            border_free_level(t, face, l);
        free(src);
        src = dst;
        free(srgba);
        free(drgba);
    }
    free(src);
}

// ---------------------------------------------------------------------------
// Client images -> storage
// ---------------------------------------------------------------------------

static inline uint8_t f2u8(GLfloat f)
{
    return (uint8_t)(clampf(f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// Converts a client image (with the unpack state and pixel transfer) into
// linear storage texels (RGBA8 for S3TC storage, depth texels for depth).
// Small images (sub-image updates, mostly) are converted in buffers kept
// from one upload to the next: allocating and freeing them each time was
// most of a 64x64 glTexSubImage2D (perf-bench subimage). Larger images are
// allocated as needed, so the kept buffers stay small on a 64 MB console.
static const size_t kConvScratch = 256 * 1024;
static uint8_t *s_convOut;
static GLfloat *s_convTmp;
static uint8_t *s_convRgba;
static GLsizei s_convRow;             // row room of s_convTmp / s_convRgba, in texels

static void convert_release(uint8_t *out)
{
    if (out != s_convOut)
        free(out);
}

static void convert_shutdown()
{
    free(s_convOut);
    free(s_convTmp);
    free(s_convRgba);
    s_convOut = nullptr;
    s_convTmp = nullptr;
    s_convRgba = nullptr;
    s_convRow = 0;
}

// convert_image's row buffers, for rows of at least w pixels.
static bool convert_rows(GLsizei w)
{
    if (w > s_convRow) {
        free(s_convTmp);
        free(s_convRgba);
        s_convTmp = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)w);
        s_convRgba = (uint8_t *)malloc((size_t)w * 4);
        s_convRow = s_convTmp && s_convRgba ? w : 0;
    }
    return s_convTmp && s_convRgba;
}

// The common uploads go straight into 32-bit storage: RGBA, BGRA and RGB
// bytes, no pixel transfer (decoding and encoding each texel through the
// general paths cost ~45 ns a texel, perf-bench subimage). *alphaOr is what
// each texel is ORed with (opaque alpha for X8R8G8B8).
static bool direct_format(const Texture *t, GLenum format, GLenum type, uint32_t *alphaOr)
{
    bool argb = t->fmt == D3DFMT_A8R8G8B8 || t->fmt == D3DFMT_LIN_A8R8G8B8;
    bool xrgb = t->fmt == D3DFMT_X8R8G8B8 || t->fmt == D3DFMT_LIN_X8R8G8B8;
    *alphaOr = xrgb ? 0xff000000u : 0u;
    return !unpack_needs_float(format, type) && !is_depth(t) && !is_index(t) && !nv_texels(t) &&
           !compressed(t) && type == GL_UNSIGNED_BYTE &&
           (format == GL_RGBA || format == GL_BGRA || format == GL_RGB) &&
           ((argb && t->baseFormat == GL_RGBA) || xrgb);
}

// One row of a direct_format upload.
static void direct_row(const uint8_t *row, GLsizei w, GLenum format, uint32_t alphaOr, uint32_t *o)
{
    if (format == GL_BGRA) {
        for (GLsizei i = 0; i < w; i++) {
            uint32_t v;
            __builtin_memcpy(&v, row + 4 * i, 4);   // B, G, R, A: A8R8G8B8 in memory order
            o[i] = v | alphaOr;
        }
    } else if (format == GL_RGBA) {
        for (GLsizei i = 0; i < w; i++) {
            uint32_t v;
            __builtin_memcpy(&v, row + 4 * i, 4);   // R, G, B, A: swap R and B
                                                     // (a load: libgl builds with -fno-builtin)
            o[i] = ((v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu)) | alphaOr;
        }
    } else {
        for (GLsizei i = 0; i < w; i++) {
            const uint8_t *q = row + 3 * i;
            o[i] = 0xff000000u | ((uint32_t)q[0] << 16) | ((uint32_t)q[1] << 8) | q[2];
        }
    }
}

static uint8_t *convert_image(const Texture *t, GLsizei w, GLsizei h, GLsizei d,
                              GLenum format, GLenum type, const void *pixels)
{
    Context *c = g_ctx;
    size_t n = (size_t)w * h * d;
    UINT texel = compressed(t) ? 4 : t->bpp;
    uint8_t *out;
    if (n * texel <= kConvScratch) {
        if (!s_convOut)
            s_convOut = (uint8_t *)malloc(kConvScratch);
        out = s_convOut;
    } else {
        out = (uint8_t *)malloc(n * texel);
    }
    if (!out)
        return nullptr;
    PixelStore ps = unpack_store();
    GLsizei rowBytes = pixel_row_bytes(w, format, type, ps.alignment, ps.rowLength);
    GLsizei imageRows = c->unpackImageHeight > 0 ? c->unpackImageHeight : h;
    size_t imageBytes = (size_t)rowBytes * imageRows;
    bool fast = !unpack_needs_float(format, type) && !is_depth(t) && !is_index(t) && !nv_texels(t);
    uint32_t alphaOr;
    bool direct = direct_format(t, format, type, &alphaOr);
    if (!convert_rows(w)) {
        convert_release(out);
        return nullptr;
    }
    GLfloat *tmp = s_convTmp;
    uint8_t *rgba = s_convRgba;
    for (GLsizei k = 0; k < d; k++) {
        const uint8_t *image = (const uint8_t *)pixels +
                               (size_t)(t->target == GL_TEXTURE_3D ? c->unpackSkipImages + k : 0) * imageBytes;
        for (GLsizei y = 0; y < h; y++) {
            int bit;
            const uint8_t *row = pixel_row(image, w, y, format, type, ps, &bit);
            uint8_t *dst = out + ((size_t)k * h + y) * w * texel;
            if (is_depth(t) && format == GL_DEPTH_STENCIL_EXT) {
                unpack_24_8_row(row, w, ps, (uint32_t *)dst);   // D24S8 = depth << 8 | stencil
                continue;
            }
            if (is_depth(t)) {
                unpack_depth_row(row, w, type, ps, tmp);
                encode_depth(tmp, (size_t)w, t->fmt, dst);
                continue;
            }
            if (is_index(t)) {
                GLuint *idx = (GLuint *)tmp;               // w <= 4 * w floats of room
                unpack_index_row(row, bit, w, type, ps, idx);
                for (GLsizei i = 0; i < w; i++)
                    dst[i] = (uint8_t)idx[i];
                continue;
            }
            if (nv_texels(t)) {
                if (nv_pixel_format(format))
                    nv_unpack_row(row, w, format, type, ps, tmp);
                else
                    unpack_rgba_row(row, bit, w, format, type, ps, tmp, true);
                nv_encode(t, tmp, (size_t)w, dst);
                continue;
            }
            if (direct) {
                direct_row(row, w, format, alphaOr, (uint32_t *)dst);
                continue;
            }
            if (fast) {
                decode_row_rgba8(row, w, format, type, rgba);
            } else {
                unpack_rgba_row(row, bit, w, format, type, ps, tmp, true);
                for (GLsizei i = 0; i < w * 4; i++)
                    rgba[i] = f2u8(tmp[i]);
            }
            if (compressed(t))
                memcpy(dst, rgba, (size_t)w * 4);
            else
                encode_texels(rgba, (size_t)w, t->fmt, dst);
        }
    }
    return out;
}

// From the frame buffer (glCopyTex*): colour through the RGBA transfer
// operations, depth through the depth ones.
static uint8_t *convert_framebuffer(const Texture *t, GLint x, GLint y, GLsizei w, GLsizei h)
{
    size_t n = (size_t)w * h;
    UINT texel = compressed(t) ? 4 : t->bpp;
    uint8_t *out = (uint8_t *)malloc(n * texel);
    if (!out)
        return nullptr;
    if (is_depth(t)) {
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        if (!d) { free(out); return nullptr; }
        read_depth(x, y, w, h, d);
        transfer_depth(d, (GLsizei)n);
        encode_depth(d, n, t->fmt, out);
        free(d);
        return out;
    }
    GLfloat *f = (GLfloat *)malloc(n * 4 * sizeof(GLfloat));
    uint8_t *rgba = (uint8_t *)malloc(n * 4);
    if (!f || !rgba) { free(f); free(rgba); free(out); return nullptr; }
    read_color_float(x, y, w, h, f);
    transfer_rgba(f, (GLsizei)n);
    if (nv_texels(t)) {
        nv_encode(t, f, n, out);
        free(f);
        free(rgba);
        return out;
    }
    for (size_t i = 0; i < n * 4; i++)
        rgba[i] = f2u8(f[i]);
    if (compressed(t))
        memcpy(out, rgba, n * 4);
    else
        encode_texels(rgba, n, t->fmt, out);
    free(f);
    free(rgba);
    return out;
}

// ---------------------------------------------------------------------------
// Per-draw stage setup
// ---------------------------------------------------------------------------

static DWORD d3d_address(GLenum wrap)
{
    // NV2A addressing: D3DTADDRESS_CLAMPTOEDGE is the NV2A's CLAMP_OGL
    // (GL_CLAMP); D3DTADDRESS_CLAMP is clamp-to-edge.
    switch (wrap) {
    case GL_CLAMP:            return D3DTADDRESS_CLAMPTOEDGE;
    case GL_CLAMP_TO_EDGE:    return D3DTADDRESS_CLAMP;
    case GL_CLAMP_TO_BORDER:  return D3DTADDRESS_BORDER;
    case GL_MIRRORED_REPEAT:  return D3DTADDRESS_MIRROR;
    default:                  return D3DTADDRESS_WRAP;
    }
}

static DWORD pack_color(const GLfloat *v)
{
    DWORD r = (DWORD)(clampf(v[0], 0, 1) * 255.0f + 0.5f);
    DWORD g = (DWORD)(clampf(v[1], 0, 1) * 255.0f + 0.5f);
    DWORD b = (DWORD)(clampf(v[2], 0, 1) * 255.0f + 0.5f);
    DWORD a = (DWORD)(clampf(v[3], 0, 1) * 255.0f + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline DWORD f2dw(GLfloat f)
{
    DWORD d;
    memcpy(&d, &f, 4);
    return d;
}

// D3D's fixed-function texture transform takes the matrix in a layout that
// depends on how many coordinates the vertex declaration supplies:
//  3 or 4: the matrix as given (row-vector maths == our column-major GL matrix);
//  2:      D3D treats the 3rd row as the translation, so the GL q column
//          (m[12..15]) goes there.
static void set_texture_matrix(DWORD stage, const Mat4 &g, int inCount)
{
    D3DMATRIX m;
    float *d = &m._11;
    if (inCount >= 3) {
        memcpy(d, g.m, sizeof(g.m));
    } else {
        memcpy(d + 0, g.m + 0, 16);
        memcpy(d + 4, g.m + 4, 16);
        memcpy(d + 8, g.m + 12, 16);
        memcpy(d + 12, g.m + 8, 16);
    }
    D3DDevice_SetTransform((D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + stage), &m);
}

// The texture each unit samples (GL precedence: cube, 3D, 2D, 1D), or null.
// ---------------------------------------------------------------------------
// GL_NV_texture_shader(2)
// ---------------------------------------------------------------------------
//
// The NV2A's texture shader stages are the hardware this extension
// describes, stage i = GL unit i: each GL operation is one PS_TEXTUREMODES
// mode, the previous-texture input is PSInputTexture, the dot product
// mapping PSDotMapping, cull modes PSCompareMode, the offset texture matrix
// the bump environment registers. Inconsistent stages run as NONE.

enum TsKind {
    TK_INVALID, TK_FLOAT, TK_RGBA_U, TK_RGBA_S, TK_RGBA_MIXED,
    TK_HILO_U, TK_HILO_S, TK_DSDT, TK_DSDT_MAG, TK_DSDT_MAG_INT
};

struct TsStage {
    GLenum op;
    bool consistent;
    DWORD mode;                       // PS_TEXTUREMODES_*
    Texture *tex;                     // the texture it samples (NULL: coordinates only)
    TsKind kind;                      // its shader result
    bool zero;                        // its texture-unit RGBA result is (0,0,0,0)
};

static TsKind texture_kind(const Texture *t)
{
    switch (t->nvBase) {
    case GL_HILO_NV: return TK_HILO_U;
    case GL_SIGNED_HILO_NV: return TK_HILO_S;
    case GL_DSDT_NV: return TK_DSDT;
    case GL_DSDT_MAG_NV: return TK_DSDT_MAG;
    case GL_DSDT_MAG_INTENSITY_NV: return TK_DSDT_MAG_INT;
    }
    if (!t->signMask)
        return TK_RGBA_U;
    bool hasColor = t->baseFormat != GL_ALPHA, hasAlpha = t->baseFormat == GL_RGBA ||
                    t->baseFormat == GL_LUMINANCE_ALPHA || t->baseFormat == GL_ALPHA ||
                    t->baseFormat == GL_INTENSITY;
    bool rgbSigned = (t->signMask & D3DTSIGN_RSIGNED) != 0, aSigned = (t->signMask & D3DTSIGN_ASIGNED) != 0;
    if (hasColor && hasAlpha && rgbSigned != aSigned)
        return TK_RGBA_MIXED;
    return TK_RGBA_S;
}

static Texture *shader_target_texture(const TexUnit &tu, GLenum op)
{
    switch (op) {
    case GL_TEXTURE_1D:
        return tu.bound[TEX_1D];
    case GL_TEXTURE_2D: case GL_OFFSET_TEXTURE_2D_NV: case GL_OFFSET_TEXTURE_2D_SCALE_NV:
    case GL_DEPENDENT_AR_TEXTURE_2D_NV: case GL_DEPENDENT_GB_TEXTURE_2D_NV: case GL_DOT_PRODUCT_TEXTURE_2D_NV:
        return tu.bound[TEX_2D];
    case GL_TEXTURE_RECTANGLE_NV: case GL_OFFSET_TEXTURE_RECTANGLE_NV:
    case GL_OFFSET_TEXTURE_RECTANGLE_SCALE_NV: case GL_DOT_PRODUCT_TEXTURE_RECTANGLE_NV:
        return tu.bound[TEX_RECT];
    case GL_TEXTURE_3D: case GL_DOT_PRODUCT_TEXTURE_3D_NV:
        return tu.bound[TEX_3D];
    case GL_TEXTURE_CUBE_MAP: case GL_DOT_PRODUCT_TEXTURE_CUBE_MAP_NV: case GL_DOT_PRODUCT_DIFFUSE_CUBE_MAP_NV:
    case GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV: case GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV:
        return tu.bound[TEX_CUBE];
    }
    return nullptr;
}

static void shader_evaluate(TsStage st[kMaxUnits])
{
    const Context *c = g_ctx;
    bool depthReplaced = false;
    for (int u = 0; u < kMaxUnits; u++) {
        const TexUnit &tu = c->unit[u];
        TsStage &s = st[u];
        s.op = tu.shaderOp;
        s.consistent = true;
        s.mode = PS_TEXTUREMODES_NONE;
        s.tex = nullptr;
        s.kind = TK_INVALID;
        Texture *t = shader_target_texture(tu, s.op);
        bool texOk = t && texture_complete(t);
        int p = (int)tu.prevInput - (int)GL_TEXTURE0;
        const TsStage *P = p >= 0 && p < u ? &st[p] : nullptr;
        // A dot product's input: RGBA (not mixed) or HILO, consistent.
        bool dotIn = P && P->consistent &&
                     (P->kind == TK_RGBA_U || P->kind == TK_RGBA_S || P->kind == TK_HILO_U || P->kind == TK_HILO_S);
        auto dotAt = [&](int i) { return i >= 0 && st[i].op == GL_DOT_PRODUCT_NV && st[i].consistent; };
        bool ok = true;
        switch (s.op) {
        case GL_NONE:
            break;
        case GL_TEXTURE_1D: case GL_TEXTURE_2D: case GL_TEXTURE_RECTANGLE_NV:
            ok = texOk; s.mode = PS_TEXTUREMODES_PROJECT2D; break;
        case GL_TEXTURE_3D:
            ok = texOk; s.mode = PS_TEXTUREMODES_PROJECT3D; break;
        case GL_TEXTURE_CUBE_MAP:
            ok = texOk; s.mode = PS_TEXTUREMODES_CUBEMAP; break;
        case GL_PASS_THROUGH_NV:
            s.mode = PS_TEXTUREMODES_PASSTHRU; s.kind = TK_RGBA_U; break;
        case GL_CULL_FRAGMENT_NV:
            s.mode = PS_TEXTUREMODES_CLIPPLANE; break;
        case GL_OFFSET_TEXTURE_2D_NV: case GL_OFFSET_TEXTURE_RECTANGLE_NV:
            ok = texOk && P && P->consistent &&
                 (P->kind == TK_DSDT || P->kind == TK_DSDT_MAG || P->kind == TK_DSDT_MAG_INT);
            s.mode = PS_TEXTUREMODES_BUMPENVMAP; break;
        case GL_OFFSET_TEXTURE_2D_SCALE_NV: case GL_OFFSET_TEXTURE_RECTANGLE_SCALE_NV:
            ok = texOk && texture_kind(t) == TK_RGBA_U && P && P->consistent &&
                 (P->kind == TK_DSDT_MAG || P->kind == TK_DSDT_MAG_INT);
            s.mode = PS_TEXTUREMODES_BUMPENVMAP_LUM; break;
        case GL_DEPENDENT_AR_TEXTURE_2D_NV: case GL_DEPENDENT_GB_TEXTURE_2D_NV:
            ok = texOk && P && P->consistent && P->kind == TK_RGBA_U;
            s.mode = s.op == GL_DEPENDENT_AR_TEXTURE_2D_NV ? PS_TEXTUREMODES_DPNDNT_AR : PS_TEXTUREMODES_DPNDNT_GB;
            break;
        case GL_DOT_PRODUCT_NV:
            ok = dotIn; s.mode = PS_TEXTUREMODES_DOTPRODUCT; s.kind = TK_FLOAT; break;
        case GL_DOT_PRODUCT_TEXTURE_2D_NV: case GL_DOT_PRODUCT_TEXTURE_RECTANGLE_NV:
            ok = texOk && dotIn && dotAt(u - 1); s.mode = PS_TEXTUREMODES_DOT_ST; break;
        case GL_DOT_PRODUCT_TEXTURE_CUBE_MAP_NV: case GL_DOT_PRODUCT_TEXTURE_3D_NV:
            ok = texOk && dotIn && dotAt(u - 1) && dotAt(u - 2);
            s.mode = s.op == GL_DOT_PRODUCT_TEXTURE_3D_NV ? PS_TEXTUREMODES_DOT_STR_3D : PS_TEXTUREMODES_DOT_STR_CUBE;
            break;
        case GL_DOT_PRODUCT_DEPTH_REPLACE_NV:
            ok = dotIn && dotAt(u - 1) && !depthReplaced; s.mode = PS_TEXTUREMODES_DOT_ZW; break;
        case GL_DOT_PRODUCT_DIFFUSE_CUBE_MAP_NV:
            ok = texOk && dotIn && dotAt(u - 1) && u + 1 < kMaxUnits &&
                 (c->unit[u + 1].shaderOp == GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV ||
                  c->unit[u + 1].shaderOp == GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV);
            s.mode = PS_TEXTUREMODES_DOT_RFLCT_DIFF; break;
        case GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV: case GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV:
            ok = texOk && dotIn && p != u - 1 && p != u - 2 && dotAt(u - 2) && u >= 1 && st[u - 1].consistent &&
                 (st[u - 1].op == GL_DOT_PRODUCT_NV || st[u - 1].op == GL_DOT_PRODUCT_DIFFUSE_CUBE_MAP_NV);
            s.mode = s.op == GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV ? PS_TEXTUREMODES_DOT_RFLCT_SPEC
                                                               : PS_TEXTUREMODES_DOT_RFLCT_SPEC_CONST;
            break;
        default:
            ok = false; break;
        }
        if (!ok) {
            s.consistent = false;
            s.mode = PS_TEXTUREMODES_NONE;
            s.kind = TK_INVALID;
        } else if (s.mode != PS_TEXTUREMODES_NONE && t && s.kind == TK_INVALID) {
            s.tex = t;
            s.kind = s.mode == PS_TEXTUREMODES_BUMPENVMAP_LUM ? TK_RGBA_U : texture_kind(t);
        }
        if (s.consistent && s.op == GL_DOT_PRODUCT_DEPTH_REPLACE_NV)
            depthReplaced = true;
        s.zero = s.mode == PS_TEXTUREMODES_NONE || s.mode == PS_TEXTUREMODES_CLIPPLANE ||
                 s.mode == PS_TEXTUREMODES_DOTPRODUCT || s.mode == PS_TEXTUREMODES_DOT_ZW ||
                 s.kind == TK_HILO_U || s.kind == TK_HILO_S || s.kind == TK_DSDT || s.kind == TK_DSDT_MAG;
    }
}

static inline bool shader_on()
{
    return g_ctx->textureShader && !g_raster.active;
}

static Texture *unit_texture(int u);

// ARB_shadow on the NV2A: one compare function for every stage
// (D3DRS_SHADOWFUNC), applied as floor(r * range) FUNC texel with r * range
// computed in float (measured, local/shadow-r-probe; range 2^n - 1 for
// n-bit depth). So every unit's function is made from the one hardware
// function and an offset k added to r * range in the texture matrix,
// comparing q = floor(r * range + b) with the texel (b = kShadowBias, a
// small part of a step that keeps r = texel / range on its texel through
// the float rounding):
//   hardware LEQUAL (floor(x + k) <= D is x < D + 1 - k):
//     LEQUAL k = b, LESS k = 1 + b, GREATER and GEQUAL their complements;
//   hardware GEQUAL (floor(x + k) >= D is x >= D - k):
//     GEQUAL k = b, GREATER k = b - 1, LESS and LEQUAL their complements;
//   EQUAL and NOTEQUAL: with hardware EQUAL k = b (NOTEQUAL the
//     complement); next to an ordered function, two lookups of the same
//     texture on two stages, (q <= D) - (q < D) or (q >= D) - (q > D).
// The hardware function is the family of the first compare unit's
// (LEQUAL/GREATER, GEQUAL/LESS, EQUAL/NOTEQUAL when no ordered one), so its
// own functions keep the hardware's clamp of r to [0, 1] exactly; the
// complements (1 - the result) are combiner pre-stages (flush_combiners).
static const GLfloat kShadowBias = 1.0f / 32.0f;

static int shadow_family(GLenum f)      // 1: LEQUAL/GREATER, 2: GEQUAL/LESS, 3: EQUAL/NOTEQUAL
{
    switch (f) {
    case GL_LEQUAL: case GL_GREATER: return 1;
    case GL_GEQUAL: case GL_LESS:    return 2;
    case GL_EQUAL:  case GL_NOTEQUAL: return 3;
    }
    return 0;
}

static bool shadow_compares(const Texture *t)
{
    return t && is_depth(t) && t->compareMode != GL_NONE;
}

// The hardware function for the units' compare functions (0: none).
static GLenum shadow_hw_function(Texture *const *tex)
{
    GLenum hw = 0;
    for (int u = 0; u < kMaxUnits; u++) {
        if (!shadow_compares(tex[u]))
            continue;
        int fam = shadow_family(tex[u]->compareFunc);
        if (fam == 1 || fam == 2)
            return fam == 1 ? GL_LEQUAL : GL_GEQUAL;
        if (fam == 3)
            hw = GL_EQUAL;
    }
    return hw;
}

// A unit's offset k and pre-stage code (flush_combiners: 0 as it is, 3 the
// complement, 4 ALWAYS, 5 NEVER, 6 EQUAL and 7 NOTEQUAL from two lookups,
// the second at offset *k2).
static int shadow_plan(GLenum f, GLenum hw, GLfloat *k, bool *pair, GLfloat *k2)
{
    const GLfloat b = kShadowBias;
    *k = b;
    *pair = false;
    switch (f) {
    case GL_ALWAYS: return 4;
    case GL_NEVER:  return 5;
    case GL_LEQUAL:
    case GL_GREATER:
        if (hw == GL_GEQUAL)
            *k = b - 1.0f;                     // q > D
        return (f == GL_GREATER) == (hw == GL_LEQUAL) ? 3 : 0;
    case GL_LESS:
    case GL_GEQUAL:
        if (hw == GL_LEQUAL)
            *k = b + 1.0f;                     // q < D
        return (f == GL_GEQUAL) == (hw == GL_LEQUAL) ? 3 : 0;
    case GL_EQUAL:
    case GL_NOTEQUAL:
        if (hw == GL_EQUAL)
            return f == GL_NOTEQUAL ? 3 : 0;
        *pair = true;
        *k2 = hw == GL_LEQUAL ? b + 1.0f : b - 1.0f;
        return f == GL_NOTEQUAL ? 7 : 6;
    }
    return 0;
}

// The extra stages EQUAL/NOTEQUAL units take next to ordered ones.
static int shadow_pair_stages()
{
    if (shader_on())
        return 0;
    Texture *tex[kMaxUnits];
    for (int u = 0; u < kMaxUnits; u++) {
        tex[u] = unit_texture(u);
        if (tex[u] && !texture_complete(tex[u]))
            tex[u] = nullptr;
    }
    GLenum hw = shadow_hw_function(tex);
    if (hw != GL_LEQUAL && hw != GL_GEQUAL)
        return 0;
    int n = 0;
    for (int u = 0; u < kMaxUnits; u++)
        n += shadow_compares(tex[u]) && shadow_family(tex[u]->compareFunc) == 3;
    return n;
}

// The round points' coverage is on stage 3, the units (and second shadow
// lookups) packed onto stages 0-2 (flush_textures).
bool round_points_possible()
{
    if (shader_on())
        return false;
    int used = shadow_pair_stages();
    for (int u = 0; u < kMaxUnits; u++)
        used += unit_complete(u) ? 1 : 0;
    return used < kMaxUnits;
}

bool unit_complete(int u)
{
    Texture *t = unit_texture(u);
    return t && texture_complete(t);
}

static Texture *unit_texture(int u)
{
    if (shader_on()) {
        TsStage st[kMaxUnits];
        shader_evaluate(st);
        return st[u].tex;
    }
    const TexUnit &tu = g_ctx->unit[u];
    // ARB_texture_rectangle (issue 10): from highest priority, cube map,
    // 3D, rectangle, 2D, 1D.
    static const int order[5] = { TEX_CUBE, TEX_3D, TEX_RECT, TEX_2D, TEX_1D };
    for (int i = 0; i < 5; i++)
        if (tu.enabled[order[i]])
            return tu.bound[order[i]];
    return nullptr;
}

bool texgen_hides_inputs(int u)
{
    const TexUnit &tu = g_ctx->unit[u];
    // The coordinates the unit samples with: s, t and q always (1D textures
    // are one texel high, but t still picks border texels with GL_CLAMP);
    // r for 3D and cube maps, shadow compares, and texture shader stages.
    bool row[4] = { true, true, true, true };
    if (!shader_on())
        row[2] = unit_needs_r(u) || shadow_compares(unit_texture(u));
    const Mat4 &m = tu.stack[tu.depth];
    for (int k = 0; k < 3; k++) {
        if (tu.genEnabled[k])
            continue;
        for (int r = 0; r < 4; r++)
            if (row[r] && m.m[k * 4 + r] != 0.0f)
                return false;
    }
    return true;
}

// Tests and benchmarks: 1 = clip on the CPU, 2 = per fragment where the
// stages allow (as XGL_FLAG_FAST_CLIP_PLANES), 0 = as the flags say.
extern "C" int xgl_clip_mode;
int xgl_clip_mode = 0;
bool g_clipSuspended;

// User clip planes take texture stages (four planes each) that textures
// leave free. When there are not enough, the clipping is done on the CPU
// instead (gl_select.cpp): drawing goes through the captured-primitive path.
bool clip_planes_on_cpu()
{
    Context *c = g_ctx;
    int ne = 0;
    for (int i = 0; i < 6; i++)
        ne += c->clipPlane[i] ? 1 : 0;
    if (ne == 0 || g_raster.active || g_clipSuspended)
        return false;
    if (xgl_clip_mode == 1)
        return true;
    // Vertex programs (ARB_vertex_program 2.11): user planes are ignored,
    // except for position-invariant programs, which clip on the CPU (the
    // texgen the clip stages use does not run under a program).
    if (vp_active())
        return vp_current_invariant();
    if (shader_on())
        return true;                    // the texture shader has every stage
    // GL clips geometrically (2.12): the cut edge is rasterized like any
    // polygon edge. The per-fragment test reads the plane distance the GPU
    // interpolates, which near zero does not agree with the rasterizer's
    // edge rule (piglit user-clip-all-planes: 57 pixels of the 500x250
    // window on the wrong side; local/user-clip-planes-count): so the CPU
    // clips unless the title asks for speed (XGL_FLAG_FAST_CLIP_PLANES).
    // Draws wholly inside the planes still go to the GPU unchanged
    // (clip_draw_primitive).
    if (!(c->flags & XGL_FLAG_FAST_CLIP_PLANES) && xgl_clip_mode != 2)
        return true;
    // GL clips a point whole, a line before it is widened, and gives a
    // polygon drawn as lines or points new edges along the plane (2.12);
    // the per-fragment clip would cut through wide points, sprites and wide
    // lines and draw no such edges: these are clipped geometrically.
    bool attenuated = c->pointAttenuation[1] != 0.0f || c->pointAttenuation[2] != 0.0f;
    if (c->drawingPoints && (c->pointSize > 1.0f || c->pointSmooth || c->pointSprite || attenuated))
        return true;
    if (c->drawingLines && (c->lineWidth > 1.0f || c->lineSmooth))
        return true;
    if (!c->drawingPoints && !c->drawingLines && (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL))
        return true;
    int used = 0, limit = kMaxUnits;
    bool sprite = false;
    for (int u = 0; u < kMaxUnits; u++) {
        Texture *t = unit_texture(u);
        if (!t || !texture_complete(t))
            continue;
        if (c->pointSprite && c->drawingPoints && c->coordReplace[u] && !sprite)
            sprite = true;                  // stage 3 (see flush_textures)
        else
            used++;
    }
    if (sprite || round_points_active())
        limit = 3;
    int free = limit - used - shadow_pair_stages();
    return free * 4 < ne;
}

// Per stage: the GL LOD clamps when D3D's own setting cannot express them.
static struct {
    bool needed;
    DWORD control0;
} s_lod[kMaxUnits];
// Clamps planned since they were last written. D3D writes its own
// TEXTURE_CONTROL0 whenever it flushes texture state, and it can flush
// before hardware_overrides sees the dirty flag (any D3DDevice_BeginPush
// flushes, e.g. libgl's texgen and texture matrix pushes): the planned
// clamps are written after the draw's own flush whatever the flag says.
static bool s_lodPending;

static void plan_lod(DWORD stage, const Texture *t, GLfloat maxAniso, bool baseOnly)
{
    // Absolute levels: [base + max(minLod, 0), base + min(maxLod, last - base)];
    // only the base level when GL's filter does not mipmap (baseOnly).
    GLfloat lo = (GLfloat)t->baseLevel + (t->minLod > 0.0f ? t->minLod : 0.0f);
    GLfloat hi = (GLfloat)t->baseLevel + t->maxLod;
    if (baseOnly)
        lo = hi = (GLfloat)t->baseLevel;
    GLfloat last = (GLfloat)last_level(t);
    if (hi > last) hi = last;
    if (hi > (GLfloat)(t->levels - 1)) hi = (GLfloat)(t->levels - 1);
    if (lo > hi) lo = hi;
    // D3D's "max mip level" is the hardware's minimum LOD clamp in whole
    // levels: GL's lowest level when it is whole. A fractional minimum or
    // a maximum below the last level goes in texture_overrides.
    tss(stage, D3DTSS_MAXMIPLEVEL, (DWORD)lo);
    bool fractional = lo != (GLfloat)(int)lo;
    bool full = hi >= (GLfloat)(t->levels - 1);
    s_lod[stage].needed = fractional || !full;
    if (s_lod[stage].needed)
        s_lodPending = true;
    DWORD minc = (DWORD)(lo * 256.0f + 0.5f), maxc = (DWORD)(hi * 256.0f + 0.5f);
    if (minc > 0xfff) minc = 0xfff;
    if (maxc > 0xfff) maxc = 0xfff;
    DWORD aniso = 0;
    if (maxAniso >= 4.0f) aniso = 2;        // LOG_MAX_ANISO: 1 << n samples, D3D caps at 4
    else if (maxAniso >= 2.0f) aniso = 1;
    s_lod[stage].control0 = (1u << 30) | (minc << 18) | (maxc << 6) | (aniso << 4);
}

bool texture_overrides_needed()
{
    if (!s_lodPending && !(D3D__DirtyFlags & D3DDIRTYFLAG_TEXTURE_STATE))
        return false;
    for (int s = 0; s < kMaxUnits; s++)
        if (s_lod[s].needed)
            return true;
    return false;
}

// Debug counters (RXDK-Libs-Tests/Piglit local/tex-lod-clamp): LOD clamp pushes and
// the last value pushed.
extern "C" unsigned xgl_lod_pushes, xgl_lod_last;
unsigned xgl_lod_pushes, xgl_lod_last;

void texture_overrides()
{
    s_lodPending = false;
    for (DWORD s = 0; s < (DWORD)kMaxUnits; s++) {
        if (!s_lod[s].needed)
            continue;
        xgl_lod_pushes++;
        xgl_lod_last = s_lod[s].control0;
        DWORD *p = D3DDevice_BeginPush(2);
        p[0] = (1u << 18) | (0x00001b0c + s * 64);     // NV097_SET_TEXTURE_CONTROL0(s)
        p[1] = s_lod[s].control0;
        D3DDevice_EndPush(p + 2);
    }
}

// The colour view of a depth texture (see the header comment). The header is
// a copy of the texture's own with another format; D3D never frees it (its
// reference count never reaches zero), libgl does with the storage.
// Returns the channel holding the depth (1 = alpha).
static D3DBaseTexture *depth_alias(Texture *t, int &channel, D3DBaseTexture *border)
{
    bool d16 = t->fmt == D3DFMT_D16;
    channel = 1;                           // the depth's top 8 bits are in alpha
    D3DBaseTexture *&cached = border ? t->bdr->depthAlias : t->depthAlias;
    if (cached)
        return cached;
    D3DBaseTexture *a = (D3DBaseTexture *)malloc(sizeof(D3DTexture));
    if (!a)
        return nullptr;
    memcpy(a, border ? border : t->tex, sizeof(D3DTexture));
    bool lin = linear_storage(t);
    // L16 does not read 16-bit depth as its value (measured), A8L8 puts its
    // high byte in alpha as A8R8G8B8 does for 24-bit depth.
    D3DFORMAT f = d16 ? (lin ? D3DFMT_LIN_A8L8 : D3DFMT_A8L8)
                      : (lin ? D3DFMT_LIN_A8R8G8B8 : D3DFMT_A8R8G8B8);
    DWORD *fmt = &((D3DPixelContainer *)a)->Format;
    *fmt = (*fmt & ~(DWORD)D3DFORMAT_FORMAT_MASK) | ((DWORD)f << D3DFORMAT_FORMAT_SHIFT);
    cached = a;
    return a;
}

// The scale the fixed pipeline's texture matrix applies for the storage
// libgl gives unit `unit`'s texture (flush_textures), as (s, t, r, q)
// factors for vertex programs' texture coordinates: a padded image's
// corner, a linear depth texture's texels, a shadow map's r in the depth
// format's range.
void texture_coord_scale(int unit, GLfloat out[4])
{
    out[0] = out[1] = out[2] = out[3] = 1.0f;
    Texture *t = unit_texture(unit);
    if (!t || !texture_complete(t))
        return;
    if (t->linearDepth) {
        out[0] = (GLfloat)t->width;
        out[1] = (GLfloat)t->height;
    } else if (padded(t) && t->target != GL_TEXTURE_CUBE_MAP) {
        out[0] = (GLfloat)t->width / (GLfloat)np2(t->width);
        out[1] = (GLfloat)t->height / (GLfloat)np2(t->height);
        if (t->target == GL_TEXTURE_3D)
            out[2] = (GLfloat)t->depth / (GLfloat)np2(t->depth);
    }
    if (is_depth(t))
        out[2] *= t->fmt == D3DFMT_D16 ? 65535.0f : 16777215.0f;
}

static bool border_hw_needed(const Texture *t);

// Units whose texture (padded, not a cube map) repeats, mirrors or
// GL_CLAMPs on some axis: their coordinates past the padding's reach are
// split on the CPU (gl_select.cpp).
// npot_split_units is asked at every glBegin and array draw; the answer
// only changes with texture state, so the one worked out when the textures
// were last flushed is kept until texture state is dirty again.
static unsigned s_npotCache;
static bool s_npotCacheValid;

static unsigned npot_split_units_now();

unsigned npot_split_units()
{
    Context *c = g_ctx;
    if (s_npotCacheValid && !(c->dirty & (DIRTY_TEXTURES | DIRTY_TEXBIND)))
        return s_npotCache;
    return npot_split_units_now();
}

static void npot_cache_refresh()
{
    s_npotCache = npot_split_units_now();
    s_npotCacheValid = true;
}

static unsigned npot_split_units_now()
{
    Context *c = g_ctx;
    unsigned mask = 0;
    for (int u = 0; u < kMaxUnits; u++) {
        Texture *t = unit_texture(u);
        if (!t || !texture_complete(t) || (!padded(t) && !border_hw_needed(t)) ||
            t->target == GL_TEXTURE_CUBE_MAP)
            continue;
        if (c->pointSprite && c->coordReplace[u])
            continue;
        for (int a = 0; a < 3; a++) {
            GLenum lo;
            GLfloat l, h;
            if (npot_axis(u, a, &lo, &l, &h, nullptr))
                mask |= 1u << u;
        }
    }
    return mask;
}

// Axis `axis` (s, t, r) of unit `unit`: its wrap mode and the coordinate
// range the hardware samples exactly (the padding's reach less half a
// texel for filtering); false when the axis needs no splitting.
bool npot_axis(int unit, int axis, GLenum *wrap, GLfloat *lo, GLfloat *hi, bool *nearest)
{
    Texture *t = unit_texture(unit);
    if (!t)
        return false;
    if (border_hw_needed(t)) {
        // A bordered image under GL_CLAMP_TO_BORDER: the fringe repeats each
        // row's border texel four texels out (past a padded image's
        // padding, which holds them too), then the hardware gives one
        // border colour. GL clamps to the border texel (3.8.7), so
        // coordinates past 3.5 texels are held there (gl_select.cpp).
        GLsizei n, sn;
        GLenum w;
        switch (axis) {
        case 0: n = t->width; sn = store_dim(t, t->width, 0); w = t->wrapS; break;
        case 1:
            if (t->target == GL_TEXTURE_1D)
                return false;
            n = t->height; sn = store_dim(t, t->height, 0); w = t->wrapT; break;
        default:
            if (t->target != GL_TEXTURE_3D)
                return false;
            n = t->depth; sn = store_dim(t, t->depth, 0); w = t->wrapR; break;
        }
        if (w == GL_CLAMP_TO_BORDER) {
            *wrap = w;
            *lo = -3.5f / (GLfloat)n;
            *hi = 1.0f + ((GLfloat)(sn - n) + 3.5f) / (GLfloat)n;
            if (nearest)
                *nearest = false;
            return true;
        }
        if (!padded(t))
            return false;
    }
    if (!padded(t))
        return false;
    if (nearest)
        *nearest = t->magFilter == GL_NEAREST &&
                   (t->minFilter == GL_NEAREST || t->minFilter == GL_NEAREST_MIPMAP_NEAREST ||
                    t->minFilter == GL_NEAREST_MIPMAP_LINEAR);
    GLsizei n, sn;
    switch (axis) {
    case 0: n = t->width; sn = np2(t->width); *wrap = t->wrapS; break;
    case 1:
        if (t->target == GL_TEXTURE_1D)
            return false;
        n = t->height; sn = np2(t->height); *wrap = t->wrapT; break;
    default:
        if (t->target != GL_TEXTURE_3D)
            return false;
        n = t->depth; sn = np2(t->depth); *wrap = t->wrapR; break;
    }
    if (n == sn)
        return false;
    int before, after;
    pad_reach(n, sn, &before, &after);
    switch (*wrap) {
    case GL_REPEAT:
    case GL_MIRRORED_REPEAT:
        *lo = (0.5f - (GLfloat)before) / (GLfloat)n;
        *hi = 1.0f + ((GLfloat)after - 0.5f) / (GLfloat)n;
        return true;
    case GL_CLAMP:
        *lo = -1e30f;                 // the hardware clamps below 0 as GL does
        *hi = 1.0f;
        return true;
    default:
        return false;                 // clamp-to-edge and border: exact everywhere
    }
}

// A padded texture resampled to its power-of-two storage size (bilinear;
// depth, index and NV texels nearest): for cube maps, whose coordinates
// address whole faces. Made again when the texels change.
static D3DBaseTexture *npot_view(Texture *t)
{
    // Nearest filtering samples whole texels: the copy keeps them whole too.
    bool nearest = is_depth(t) || is_index(t) || nv_texels(t) || compressed(t) ||
                   (t->magFilter == GL_NEAREST && !(t->minFilter == GL_LINEAR || t->minFilter == GL_LINEAR_MIPMAP_NEAREST ||
                                                    t->minFilter == GL_LINEAR_MIPMAP_LINEAR));
    if (t->npotView && t->npotViewGen == t->contentGen + 1 && t->npotViewNearest == nearest)
        return t->npotView;
    if (t->npotView) {
        // D3D keeps its own reference while a stage holds it; the GPU is
        // done with it before it goes.
        gpu_idle();
        D3DResource_Release((D3DResource *)t->npotView);
        t->npotView = nullptr;
    }
    // The plain next power of two (not the padded storage's size, which
    // may be doubled for padding the copy does not need).
    GLsizei vw = 1, vh = 1;
    while (vw < t->width) vw <<= 1;
    while (vh < t->height) vh <<= 1;
    D3DBaseTexture *v = (D3DBaseTexture *)D3DDevice_CreateTexture2(vw, vh, 1, t->levels, 0, t->fmt,
                                                                   t->target == GL_TEXTURE_CUBE_MAP ? D3DRTYPE_CUBETEXTURE
                                                                                                    : D3DRTYPE_TEXTURE);
    if (!v)
        return nullptr;
    const UINT bpp = t->bpp;
    for (int f = 0; f < face_count(t); f++) {
        for (int l = 0; l < t->levels; l++) {
            if (!(t->definedLevels[f] & (1u << l)))
                continue;
            GLsizei w = level_dim(t->width, l), h = level_dim(t->height, l);
            GLsizei sw = level_dim(vw, l), sh = level_dim(vh, l);
            uint8_t *src = read_level_linear(t, f, l);
            uint8_t *dst = (uint8_t *)malloc((size_t)sw * sh * bpp);
            uint8_t *srgba = nearest ? nullptr : (uint8_t *)malloc((size_t)w * h * 4);
            uint8_t *drgba = nearest ? nullptr : (uint8_t *)malloc((size_t)sw * sh * 4);
            if (!src || !dst || (!nearest && (!srgba || !drgba))) {
                free(src); free(dst); free(srgba); free(drgba);
                continue;
            }
            if (nearest) {
                for (GLsizei r = 0; r < sh; r++)
                    for (GLsizei q = 0; q < sw; q++)
                        memcpy(dst + ((size_t)r * sw + q) * bpp,
                               src + ((size_t)(r * h / sh) * w + (size_t)(q * w / sw)) * bpp, bpp);
            } else {
                decode_rgba(t, src, (size_t)w * h, srgba);
                for (GLsizei r = 0; r < sh; r++) {
                    float fy = ((float)r + 0.5f) * (float)h / (float)sh - 0.5f;
                    if (fy < 0) fy = 0;
                    int y0 = (int)fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
                    float ay = fy - (float)y0;
                    for (GLsizei q = 0; q < sw; q++) {
                        float fx = ((float)q + 0.5f) * (float)w / (float)sw - 0.5f;
                        if (fx < 0) fx = 0;
                        int x0 = (int)fx, x1 = x0 + 1 < w ? x0 + 1 : x0;
                        float ax = fx - (float)x0;
                        const uint8_t *a = srgba + ((size_t)y0 * w + x0) * 4, *b = srgba + ((size_t)y0 * w + x1) * 4;
                        const uint8_t *c = srgba + ((size_t)y1 * w + x0) * 4, *d = srgba + ((size_t)y1 * w + x1) * 4;
                        uint8_t *o = drgba + ((size_t)r * sw + q) * 4;
                        for (int k = 0; k < 4; k++) {
                            float top = a[k] + (b[k] - a[k]) * ax, bot = c[k] + (d[k] - c[k]) * ax;
                            o[k] = (uint8_t)(top + (bot - top) * ay + 0.5f);
                        }
                    }
                }
                encode_texels(drgba, (size_t)sw * sh, t->fmt, dst);
            }
            LevelMap m;
            lock_level(v, t->target, f, l, m, false);
            if (sw <= 2 || sh <= 1)
                memcpy(m.bits, dst, (size_t)sw * sh * bpp);
            else
                XGSwizzleRect(dst, 0, nullptr, m.bits, sw, sh, nullptr, bpp);
            unlock_level(v, t->target, f, l);
            free(src); free(dst); free(srgba); free(drgba);
        }
    }
    t->npotView = v;
    t->npotViewGen = t->contentGen + 1;
    t->npotViewNearest = nearest;
    return v;
}

// What a texture gives its stage in flush_textures apart from the storage
// pointer, for textures whose stage is set up from these alone
// (rebind_simple): flush_texture_bindings compares a newly bound texture
// with this snapshot of the one the last full flush set up. The storage
// format is not in it: the stage reads it from the texture itself, and the
// combiners read only the base format (an index texture's is its palette's).
struct StageSig {
    GLenum target, base, minFilter, magFilter, wrapS, wrapT, wrapR, compareMode;
    int levels, lastLevel;
    GLint baseLevel, maxLevel;
    GLfloat minLod, maxLod, lodBias, maxAnisotropy, borderColor[4];
};
static struct {
    bool valid;                       // the unit's stage was set up from a StageSig alone
    StageSig sig;
    D3DBaseTexture *tex;              // the storage on the stage
    D3DPalette *pal;                  // an index texture's palette on the stage
} s_flushed[kMaxUnits];
static bool s_flushedPlain;           // no texture shader, sprites, round points, raster image, CPU coordinates

static void tex_bind_reset()
{
    s_npotCacheValid = false;
    s_flushedPlain = false;
    for (int u = 0; u < kMaxUnits; u++)
        s_flushed[u].valid = false;
}

static bool rebind_simple(const Texture *t)
{
    return t && t->tex && texture_complete(t) && !is_depth(t) && !padded(t) &&
           !t->linearDepth && !border_hw_needed(t) && !t->signMask && !t->nvBase;
}

static void stage_sig(const Texture *t, StageSig &s)
{
    memset(&s, 0, sizeof(s));
    s.target = t->target; s.base = is_index(t) ? texture_palette(t).base : t->baseFormat;   // bases[] in flush_textures
    s.minFilter = t->minFilter; s.magFilter = t->magFilter;
    s.wrapS = t->wrapS; s.wrapT = t->wrapT; s.wrapR = t->wrapR; s.compareMode = t->compareMode;
    s.levels = t->levels; s.lastLevel = last_level(t); s.baseLevel = t->baseLevel; s.maxLevel = t->maxLevel;
    s.minLod = t->minLod; s.maxLod = t->maxLod; s.lodBias = t->lodBias; s.maxAnisotropy = t->maxAnisotropy;
    memcpy(s.borderColor, t->borderColor, sizeof(s.borderColor));
    // The level count reaches the stage only through the LOD clamps
    // (plan_lod): a 2D texture whose clamps take in every level it has sets
    // the stage up as any other such texture, whatever its size (a model
    // per draw, each with a skin of its own size, rebinds only the storage).
    int top = t->levels - 1;
    if (t->target == GL_TEXTURE_2D && t->baseLevel == 0 && t->minLod <= 0.0f && t->maxLod >= (GLfloat)top &&
        s.lastLevel >= top)
        s.levels = s.lastLevel = -1;
}

// Only bindings changed since the last full flush (texture state, unit
// state and everything else as they were): when every unit's texture sets
// its stage up as the one there did, only the storage pointers change.
// Binding a texture per object between draws is the common case.
bool flush_texture_bindings()
{
    XGL_PROF(PROF_FASTBIND);
    s_npotCacheValid = false;
    Context *c = g_ctx;
    if (!s_flushedPlain)
        return false;
    for (int u = 0; u < kMaxUnits; u++) {
        const Texture *t = unit_texture(u);
        if (c->stageOfUnit[u] < 0) {
            if (t && texture_complete(t))
                return false;           // a unit comes on
            continue;
        }
        if (!s_flushed[u].valid || !rebind_simple(t))
            return false;
        StageSig sig;
        stage_sig(t, sig);
        if (memcmp(&sig, &s_flushed[u].sig, sizeof(sig)))
            return false;
    }
    bool changed = false;
    for (int u = 0; u < kMaxUnits; u++)
        changed = changed || (c->stageOfUnit[u] >= 0 && unit_texture(u)->tex != s_flushed[u].tex);
    // Every texture on a stage is a plain one (rebind_simple): none needs
    // NPOT splitting.
    s_npotCache = 0;
    s_npotCacheValid = true;
    if (!changed)
        return true;
    // Everything leaves the stages, then what is on them now goes back on
    // (fbo attachments, marked per draw, are marked again by fbo_check).
    tex_stage_reset();
    for (int u = 0; u < kMaxUnits; u++) {
        const Texture *t = unit_texture(u);
        if (c->stageOfUnit[u] < 0)
            continue;
        if (t->tex != s_flushed[u].tex)
            D3DDevice_SetTexture((DWORD)c->stageOfUnit[u], t->tex);
        s_flushed[u].tex = t->tex;
        if (is_index(t) && texture_palette(t).pal != s_flushed[u].pal) {
            s_flushed[u].pal = texture_palette(t).pal;
            D3DDevice_SetPalette((DWORD)c->stageOfUnit[u], s_flushed[u].pal);
        }
        tex_busy(t->tex);
    }
    for (int s = 0; s < kMaxUnits; s++)
        if (s_lod[s].needed)
            s_lodPending = true;          // D3D writes its own LOD clamps with the new texture
    return true;
}

void flush_textures()
{
    XGL_PROF(PROF_FLUSHTEX);
    npot_cache_refresh();
    Context *c = g_ctx;
    DWORD stage = 0;
    int units[kMaxUnits];
    GLenum bases[kMaxUnits];
    DWORD modes[kMaxUnits] = { PS_TEXTUREMODES_NONE, PS_TEXTUREMODES_NONE,
                               PS_TEXTUREMODES_NONE, PS_TEXTUREMODES_NONE };
    for (int s = 0; s < kMaxUnits; s++)
        s_lod[s].needed = false;

    // Point sprites: the NV2A generates sprite coordinates for texture stage
    // 3 only (as D3D notes), so a unit with GL_COORD_REPLACE goes to stage 3
    // and the other units fill stages 0-2. (Only one unit can have them.)
    int spriteUnit = -1;
    if (c->pointSprite && c->drawingPoints) {
        for (int u = 0; u < kMaxUnits && spriteUnit < 0; u++) {
            Texture *t = unit_texture(u);
            if (c->coordReplace[u] && t && texture_complete(t))
                spriteUnit = u;
        }
    }
    const bool ts = shader_on();
    TsStage tsStage[kMaxUnits];
    if (ts) {
        shader_evaluate(tsStage);
        spriteUnit = -1;                // stage i is unit i
    }
    memset(&g_texShader, 0, sizeof(g_texShader));
    tex_stage_reset();
    if (c->pointSmooth && c->drawingPoints)
        apply_point_line();             // round or square: unit 3 may have changed (round_points_possible)
    bool roundPoints = !ts && spriteUnit < 0 && round_points_active();
    s_flushedPlain = !ts && spriteUnit < 0 && !roundPoints && !g_raster.active && !c->texFinal;
    for (int u = 0; u < kMaxUnits; u++)
        s_flushed[u].valid = false;
    const DWORD stageLimit = (spriteUnit >= 0 || roundPoints) ? 3 : (DWORD)kMaxUnits;   // for the extra stages
    DWORD hwStage[kMaxUnits];
    int depthFix[kMaxUnits] = { 0, 0, 0, 0 };
    int nTex = 0;
    D3DBaseTexture *borderTex[kMaxUnits] = { nullptr, nullptr, nullptr, nullptr };
    for (int u = 0; u < kMaxUnits; u++) {
        Texture *t = unit_texture(u);
        if (t && texture_complete(t) && border_hw_needed(t))
            borderTex[u] = border_texture(t);
    }
    // ARB_shadow: the hardware function (shadow_plan), and the units that
    // need a second lookup.
    GLenum hwShadow = 0;
    {
        Texture *tex[kMaxUnits];
        for (int u = 0; u < kMaxUnits; u++) {
            tex[u] = ts ? tsStage[u].tex : unit_texture(u);
            if (tex[u] && !texture_complete(tex[u]))
                tex[u] = nullptr;
        }
        hwShadow = shadow_hw_function(tex);
    }
    struct ShadowPair {
        int k, u;
        DWORD st;
        Mat4 m;
        int in;
    } pairs[kMaxUnits];
    int nPairs = 0;
    D3DBaseTexture *stageTex[kMaxUnits] = { nullptr, nullptr, nullptr, nullptr };

    for (int u = 0; u < kMaxUnits; u++) {
        TexUnit &tu = c->unit[u];
        c->stageOfUnit[u] = -1;
        // An incomplete texture on the highest enabled target disables the unit.
        Texture *t = ts ? tsStage[u].tex : unit_texture(u);
        if (ts && tsStage[u].mode != PS_TEXTUREMODES_NONE && !t) {
            // A texture shader stage on coordinates only (pass through,
            // cull, dot products): a stand-in texture enables the unit.
            DWORD st = (DWORD)u;
            stage = st + 1;
            c->stageOfUnit[u] = (int)st;
            D3DDevice_SetTexture(st, (D3DBaseTexture *)clip_texture());
            tss(st, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            tss(st, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            tss(st, D3DTSS_TEXCOORDINDEX, (DWORD)u);
            tss(st, D3DTSS_COLORSIGN, 0);
            tss(st, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT4 | D3DTTFF_PROJECTED);
            set_texture_matrix(st, tu.stack[tu.depth], c->texInCount[u] ? c->texInCount[u] : 2);
            texgen_push_stage(u, st);
            modes[st] = tsStage[u].mode;
            if (!tsStage[u].zero) {          // pass through: (s,t,r,q) is a colour
                int k = nTex++;
                units[k] = u;
                hwStage[k] = st;
                bases[k] = GL_RGBA;
            }
            continue;
        }
        if (!t || !texture_complete(t))
            continue;
        if (u != spriteUnit && stage >= stageLimit)
            continue;                       // stage 3 is the sprite unit's

        DWORD st = ts ? (DWORD)u : (u == spriteUnit ? 3 : stage++);
        if (ts)
            stage = st + 1;
        int k = nTex++;
        c->stageOfUnit[u] = (int)st;
        units[k] = u;
        hwStage[k] = st;
        bases[k] = is_depth(t) ? t->depthMode : is_index(t) ? texture_palette(t).base
                 : t->nvBase == GL_DSDT_MAG_INTENSITY_NV ? GL_INTENSITY   // its environment base (NV_texture_shader)
                 : t->baseFormat;
        if (is_index(t))
            D3DDevice_SetPalette(st, texture_palette(t).pal);
        // A depth texture is looked up in PROJECT3D mode, as D3D's texture-
        // mode adjustment does: only then is r interpolated, and the shadow
        // compare takes r/q from it (in PROJECT2D it sees 0, measured).
        bool depthView = is_depth(t) && t->compareMode == GL_NONE;
        modes[st] = t->target == GL_TEXTURE_3D || (is_depth(t) && !depthView) ? PS_TEXTUREMODES_PROJECT3D
                     : t->target == GL_TEXTURE_CUBE_MAP ? PS_TEXTUREMODES_CUBEMAP
                     : PS_TEXTUREMODES_PROJECT2D;
        if (depthView) {
            D3DBaseTexture *view = depth_alias(t, depthFix[k], borderTex[u]);
            D3DDevice_SetTexture(st, view ? view : borderTex[u] ? borderTex[u] : t->tex);
            tex_busy(t->tex);                // the alias shares its memory
        } else {
            D3DBaseTexture *bt = borderTex[u] ? borderTex[u] : t->tex;
            if (padded(t) && t->target == GL_TEXTURE_CUBE_MAP) {
                if (D3DBaseTexture *v = npot_view(t))
                    bt = v;
            } else if (padded(t) && (t->padStale || t->padKey != pad_key(t))) {
                pad_refresh(t);
            }
            D3DDevice_SetTexture(st, bt);
            stageTex[st] = bt;
            tex_busy(bt);
            tex_busy(t->tex);
        }
        if (ts)
            modes[st] = tsStage[u].mode;
        if (is_depth(t))
            depthFix[k] |= 0x10;               // DEPTH_TEXTURE_MODE pre-stage (flush_combiners)
        // NV_texture_shader: a DSDT_MAG_INTENSITY texture's colour result is
        // (I, I, I, I); I is stored in alpha (the same pre-stage as a depth
        // view's: alpha to every channel).
        if (t->nvBase == GL_DSDT_MAG_INTENSITY_NV)
            depthFix[k] = (depthFix[k] & ~0xf) | 1;
        tss(st, D3DTSS_COLOROP, D3DTOP_SELECTARG1);    // stage in use; the
        tss(st, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);    // maths is in the combiners
        // Texgen modes that read the eye-space normal: D3D only transforms
        // normals when a stage asks for them, so ask (libgl's texgen
        // registers then replace D3D's mode, texgen_push_stage).
        tss(st, D3DTSS_TEXCOORDINDEX,
            (DWORD)u | (texgen_uses_normals(u) ? D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR : 0));
        tss(st, D3DTSS_COLORSIGN, t->signMask);        // NV_texture_shader signed formats
        // Linear storage cannot repeat: clamped (a linear depth texture's
        // GL_REPEAT and GL_MIRRORED_REPEAT read as GL_CLAMP_TO_EDGE).
        // A padded image (ARB_texture_non_power_of_two) repeats and mirrors
        // through its padding (pad_source): the storage wraps, so that
        // coordinates just below 0 reach the padding at its end.
        bool padAddr = padded(t) && t->target != GL_TEXTURE_CUBE_MAP;
        auto lin_address = [&](GLenum wrap) -> DWORD {
            DWORD a = d3d_address(wrap);
            if (padAddr)
                return a == D3DTADDRESS_MIRROR ? D3DTADDRESS_WRAP : a;
            return t->linearDepth && (a == D3DTADDRESS_WRAP || a == D3DTADDRESS_MIRROR) ? D3DTADDRESS_CLAMP : a;
        };
        tss(st, D3DTSS_ADDRESSU, lin_address(t->wrapS));
        tss(st, D3DTSS_ADDRESSV, t->target == GL_TEXTURE_1D ? D3DTADDRESS_CLAMP : lin_address(t->wrapT));
        tss(st, D3DTSS_ADDRESSW, lin_address(t->wrapR));
        // A border texture's border colour is its border texels' (past the
        // four-texel fringe).
        tss(st, D3DTSS_BORDERCOLOR, borderTex[u] ? t->bdr->color : pack_color(t->borderColor));

        DWORD mag = t->magFilter == GL_NEAREST ? D3DTEXF_POINT : D3DTEXF_LINEAR;
        DWORD mn = D3DTEXF_LINEAR, mip = D3DTEXF_NONE;
        switch (t->minFilter) {
        case GL_NEAREST:                mn = D3DTEXF_POINT;  mip = D3DTEXF_NONE; break;
        case GL_LINEAR:                 mn = D3DTEXF_LINEAR; mip = D3DTEXF_NONE; break;
        case GL_NEAREST_MIPMAP_NEAREST: mn = D3DTEXF_POINT;  mip = D3DTEXF_POINT; break;
        case GL_LINEAR_MIPMAP_NEAREST:  mn = D3DTEXF_LINEAR; mip = D3DTEXF_POINT; break;
        case GL_NEAREST_MIPMAP_LINEAR:  mn = D3DTEXF_POINT;  mip = D3DTEXF_LINEAR; break;
        case GL_LINEAR_MIPMAP_LINEAR:   mn = D3DTEXF_LINEAR; mip = D3DTEXF_LINEAR; break;
        }
        // A filter without mipmaps samples GL's base level. With mip
        // filtering off the NV2A samples the texture's first level whatever
        // the LOD clamps say (measured, local/depth-tex-levels), so for a
        // base level above 0 the mip filter is POINT with the LOD clamped
        // to the base level.
        bool baseOnly = mip == D3DTEXF_NONE && t->baseLevel > 0 && t->baseLevel < t->levels;
        if (baseOnly)
            mip = D3DTEXF_POINT;
        GLfloat aniso = t->maxAnisotropy;
        if (aniso > 1.0f && mn == D3DTEXF_LINEAR) {
            mn = D3DTEXF_ANISOTROPIC;
            // D3D passes its value less one to a register that holds a power of two: 1, 2, 3, 4 give 1, 2, 4, 8 samples
            tss(st, D3DTSS_MAXANISOTROPY, aniso >= 8.0f ? 4 : aniso >= 4.0f ? 3 : aniso >= 2.0f ? 2 : 1);
        }
        tss(st, D3DTSS_MAGFILTER, mag);
        tss(st, D3DTSS_MINFILTER, mn);
        tss(st, D3DTSS_MIPFILTER, mip);
        tss(st, D3DTSS_MIPMAPLODBIAS, f2dw(clampf(tu.lodBias + t->lodBias, -15.0f, 15.0f)));   // +-MAX_TEXTURE_LOD_BIAS (GL 1.4 3.8.8)
        plan_lod(st, t, aniso, baseOnly);

        // ARB_shadow: the unit's function from the hardware one
        // (shadow_plan): an offset to r in the texture matrix below, and a
        // pre-stage (flush_combiners).
        GLfloat rOffset = 0.0f, rOffset2 = 0.0f;
        bool pair = false;
        if (is_depth(t) && !depthView)
            depthFix[k] = (depthFix[k] & ~0xf) | shadow_plan(t->compareFunc, hwShadow, &rOffset, &pair, &rOffset2);

        if (!ts && rebind_simple(t)) {        // (complete: an index texture has its palette)
            s_flushed[u].valid = true;
            stage_sig(t, s_flushed[u].sig);
            s_flushed[u].tex = t->tex;
            s_flushed[u].pal = is_index(t) ? texture_palette(t).pal : nullptr;
        }
        tss(st, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT4 | D3DTTFF_PROJECTED);
        Mat4 m;
        if (g_raster.active || (c->texFinal & (1u << u)))
            mat_identity(m);                // raster coordinates, or ones made on the CPU, are already transformed
        else
            m = tu.stack[tu.depth];
        if (is_depth(t)) {
            // The shadow lookup compares r/q with depth texels in the
            // format's integer range, offset by the unit's k (shadow_plan).
            GLfloat zmax = t->fmt == D3DFMT_D16 ? 65535.0f : 16777215.0f;
            for (int j = 0; j < 4; j++)
                m.m[j * 4 + 2] = m.m[j * 4 + 2] * zmax + rOffset * m.m[j * 4 + 3];
        }
        if (t->linearDepth) {
            // Linear storage is addressed in texels: s and t scaled to them.
            for (int j = 0; j < 4; j++) {
                m.m[j * 4 + 0] *= (GLfloat)t->width;
                m.m[j * 4 + 1] *= (GLfloat)t->height;
            }
        } else if (padded(t) && t->target != GL_TEXTURE_CUBE_MAP) {
            // The image fills the corner of its power-of-two storage: s, t
            // (and r) scaled to it. Clamping is then at the storage's edge,
            // past the padding (the image's edge texels): GL_REPEAT and
            // GL_MIRRORED_REPEAT read as GL_CLAMP_TO_EDGE outside 0..1.
            GLfloat sx = (GLfloat)t->width / (GLfloat)np2(t->width);
            GLfloat sy = (GLfloat)t->height / (GLfloat)np2(t->height);
            GLfloat sz = t->target == GL_TEXTURE_3D ? (GLfloat)t->depth / (GLfloat)np2(t->depth) : 1.0f;
            for (int j = 0; j < 4; j++) {
                m.m[j * 4 + 0] *= sx;
                m.m[j * 4 + 1] *= sy;
                m.m[j * 4 + 2] *= sz;
            }
        }
        if (g_raster.active) {
            set_texture_matrix(st, m, 3);
            texgen_push_stage(-1, st);
        } else {
            int in = c->texInCount[u] ? c->texInCount[u] : 2;
            set_texture_matrix(st, m, in);
            texgen_push_stage(u, st);
            if (pair) {
                ShadowPair &p = pairs[nPairs++];
                p.k = k;
                p.u = u;
                p.st = st;
                p.m = m;
                for (int j = 0; j < 4; j++)
                    p.m.m[j * 4 + 2] += (rOffset2 - rOffset) * m.m[j * 4 + 3];
                p.in = in;
            }
        }
    }
    // Second lookups (EQUAL/NOTEQUAL next to an ordered function): the
    // unit's stage again on the next free one, at the second offset
    // (shadow_pair_stages counts them). With no stage free (four units)
    // the unit gets its first lookup alone: q <= D or q >= D (NOTEQUAL
    // its complement).
    for (int u = 0; u < kMaxUnits; u++)
        c->texReg2[u] = -1;
    for (int i = 0; i < nPairs; i++) {
        const ShadowPair &p = pairs[i];
        int code = depthFix[p.k] & 0xf;
        if (ts || stage >= stageLimit || !stageTex[p.st]) {
            depthFix[p.k] = (depthFix[p.k] & ~0xf) | (code == 7 ? 3 : 0);
            continue;
        }
        DWORD s2 = stage++;
        D3DDevice_SetTexture(s2, stageTex[p.st]);
        for (DWORD type = 0; type < (DWORD)D3DTSS_COLORKEYCOLOR + 1; type++) {
            DWORD v = 0;
            D3DDevice_GetTextureStageState(p.st, (D3DTEXTURESTAGESTATETYPE)type, &v);
            tss(s2, (D3DTEXTURESTAGESTATETYPE)type, v);
        }
        set_texture_matrix(s2, p.m, p.in);
        texgen_push_stage(p.u, s2);
        modes[s2] = modes[p.st];
        s_lod[s2] = s_lod[p.st];
        depthFix[p.k] |= (int)s2 << 8;
        c->texReg2[p.u] = (int)s2;
        s_flushedPlain = false;                // flush_texture_bindings rebinds units' stages only
    }
    if (ts) {
        // The texture shader program: inputs, dot mappings, cull modes and
        // offset texture state per stage; units whose GL result is not a
        // colour leave the texture environment (they read as zero).
        TexShaderProgram &tp = g_texShader;
        tp.active = true;
        DWORD dots[4] = { 0, 0, 0, 0 }, cmp[4] = { 0, 0, 0, 0 };
        for (int u = 0; u < kMaxUnits; u++) {
            const TexUnit &tu = c->unit[u];
            const TsStage &s = tsStage[u];
            if (s.zero)
                tp.zeroRegs |= 1u << u;
            int p = (int)tu.prevInput - (int)GL_TEXTURE0;
            if (u == 2) tp.inputTexture |= (DWORD)(p & 1) << 16;
            if (u == 3) tp.inputTexture |= (DWORD)(p & 3) << 20;
            if (p >= 0 && p < u) {
                switch (tsStage[p].kind) {
                case TK_RGBA_S: dots[u] = PS_DOTMAPPING_MINUS1_TO_1_GL; break;
                case TK_HILO_U: dots[u] = PS_DOTMAPPING_HILO_1; break;
                case TK_HILO_S: dots[u] = PS_DOTMAPPING_HILO_HEMISPHERE_GL; break;
                default:
                    dots[u] = tu.dotMapping == GL_EXPAND_NORMAL_NV ? PS_DOTMAPPING_MINUS1_TO_1_D3D
                                                                   : PS_DOTMAPPING_ZERO_TO_ONE;
                    break;
                }
            }
            if (s.mode == PS_TEXTUREMODES_CLIPPLANE)
                for (int k = 0; k < 4; k++)
                    if (tu.cullModes[k] == GL_LESS)
                        cmp[u] |= 1u << k;          // GE bit: cull where >= 0
            if (s.mode == PS_TEXTUREMODES_BUMPENVMAP || s.mode == PS_TEXTUREMODES_BUMPENVMAP_LUM) {
                // D3D's copy too (its lazy state must not hold stale values).
                tss((DWORD)u, D3DTSS_BUMPENVMAT00, f2dw(tu.offsetMatrix[0]));
                tss((DWORD)u, D3DTSS_BUMPENVMAT01, f2dw(tu.offsetMatrix[1]));
                tss((DWORD)u, D3DTSS_BUMPENVMAT10, f2dw(tu.offsetMatrix[2]));
                tss((DWORD)u, D3DTSS_BUMPENVMAT11, f2dw(tu.offsetMatrix[3]));
                tss((DWORD)u, D3DTSS_BUMPENVLSCALE, f2dw(tu.offsetScale));
                tss((DWORD)u, D3DTSS_BUMPENVLOFFSET, f2dw(tu.offsetBias));
                tp.bump[u] = true;
                memcpy(tp.bumpMat[u], tu.offsetMatrix, sizeof(tu.offsetMatrix));
                tp.bumpScale[u] = tu.offsetScale;
                tp.bumpBias[u] = tu.offsetBias;
            }
            if (s.mode == PS_TEXTUREMODES_DOT_RFLCT_SPEC_CONST) {
                tp.constEye = true;
                memcpy(tp.eye, tu.constEye, sizeof(tp.eye));
            }
        }
        tp.dotMapping = PS_DOTMAPPING(0, dots[1], dots[2], dots[3]);
        tp.compareMode = PS_COMPAREMODE(cmp[0], cmp[1], cmp[2], cmp[3]);
        // Only colour results go through the texture environment.
        int keep = 0;
        for (int k = 0; k < nTex; k++) {
            if (tsStage[units[k]].zero)
                continue;
            units[keep] = units[k]; hwStage[keep] = hwStage[k]; bases[keep] = bases[k];
            depthFix[keep] = depthFix[k];
            keep++;
        }
        nTex = keep;
    }
    {
        // GL_NONE texture function (NV_texture_shader): the unit passes the
        // colour through.
        int keep = 0;
        for (int k = 0; k < nTex; k++) {
            if (c->unit[units[k]].envMode == GL_NONE && !c->regCombiners)
                continue;
            units[keep] = units[k]; hwStage[keep] = hwStage[k]; bases[keep] = bases[k];
            depthFix[keep] = depthFix[k];
            keep++;
        }
        nTex = keep;
    }
    if (hwShadow) {
        // The NV2A compares texel FUNC r (measured); GL compares r FUNC
        // texel, so the ordered functions are mirrored.
        GLenum f = hwShadow;
        switch (f) {
        case GL_LESS:    f = GL_GREATER; break;
        case GL_GREATER: f = GL_LESS;    break;
        case GL_LEQUAL:  f = GL_GEQUAL;  break;
        case GL_GEQUAL:  f = GL_LEQUAL;  break;
        default: break;
        }
        D3DDevice_SetRenderState(D3DRS_SHADOWFUNC, gl_to_d3d_cmp(f));
    }

    // Round smooth points: the disc on stage 3, from the sprite coordinates.
    combine_point_coverage(-1);
    if (roundPoints) {
        D3DDevice_SetTexture(3, (D3DBaseTexture *)disc_texture());
        tss(3, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        tss(3, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        tss(3, D3DTSS_TEXCOORDINDEX, 3);
        tss(3, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
        tss(3, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
        tss(3, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
        tss(3, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
        tss(3, D3DTSS_MIPFILTER, D3DTEXF_NONE);
        tss(3, D3DTSS_MAXMIPLEVEL, 0);
        tss(3, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        texgen_push_stage(-1, 3);
        modes[3] = PS_TEXTUREMODES_PROJECT2D;
        combine_point_coverage(3);
    }

    // A pixel rectangle's colour image goes on the next free stage, read with
    // texel coordinates (a linear texture) and point sampling.
    g_raster.imageStage = -1;
    if (g_raster.active && g_raster.image && stage < stageLimit) {
        int coord = (int)stage;             // stage n reads register TEXCOORD0 + n (set_texcoord)
        D3DDevice_SetTexture(stage, (D3DBaseTexture *)g_raster.image);
        tss(stage, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        tss(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        tss(stage, D3DTSS_TEXCOORDINDEX, (DWORD)coord);
        tss(stage, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
        tss(stage, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
        tss(stage, D3DTSS_ADDRESSW, D3DTADDRESS_CLAMP);
        tss(stage, D3DTSS_MAGFILTER, D3DTEXF_POINT);
        tss(stage, D3DTSS_MINFILTER, D3DTEXF_POINT);
        tss(stage, D3DTSS_MIPFILTER, D3DTEXF_NONE);
        tss(stage, D3DTSS_MAXMIPLEVEL, 0);
        tss(stage, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        texgen_push_stage(-1, stage);
        modes[stage] = PS_TEXTUREMODES_PROJECT2D;
        g_raster.imageStage = (int)stage;
        g_raster.imageCoord = coord;
        stage++;
    }

    // User clip planes: each free stage tests up to four planes. Texgen puts
    // the eye-space plane distances in (s,t,r,q) and the stage's CLIPPLANE
    // texture mode discards the fragment where any is negative. A plane of
    // (0,0,0,1) never clips, so unused slots get that. With all four stages
    // holding textures there is no room for clip planes.
    int enabled[6], ne = 0;
    if (!clip_planes_on_cpu() && !vp_active() && !g_clipSuspended) {
        for (int i = 0; i < 6; i++)
            if (c->clipPlane[i])
                enabled[ne++] = i;
    }
    for (int first = 0; first < ne && stage < stageLimit && !g_raster.active; first += 4) {
        float planes[16];
        for (int k = 0; k < 4; k++) {
            if (first + k < ne) {
                memcpy(planes + 4 * k, c->clipEq[enabled[first + k]], 16);
                // The stage discards d < 0 (keeps d = 0). For the planes
                // whose first non-zero coefficient is negative it keeps
                // d > 0 instead (the plane negated, discarding >= 0), so a
                // pixel exactly on a plane goes to one side of p and -p,
                // never both (GL 2.12's complementary clipping).
                const float *e = planes + 4 * k;
                float lead = e[0] != 0.0f ? e[0] : e[1] != 0.0f ? e[1] : e[2] != 0.0f ? e[2] : e[3];
                if (lead < 0.0f) {
                    for (int j = 0; j < 4; j++)
                        planes[4 * k + j] = -planes[4 * k + j];
                    g_texShader.compareMode |= (DWORD)(1u << k) << (4 * stage);
                }
            } else {
                planes[4 * k + 0] = planes[4 * k + 1] = planes[4 * k + 2] = 0.0f;
                planes[4 * k + 3] = 1.0f;
            }
        }
        D3DDevice_SetTexture(stage, (D3DBaseTexture *)clip_texture());
        tss(stage, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        tss(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
        tss(stage, D3DTSS_TEXCOORDINDEX, 0);
        tss(stage, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        texgen_push_clip(stage, planes);
        modes[stage] = PS_TEXTUREMODES_CLIPPLANE;
        stage++;
    }

    for (DWORD s = stage; s < stageLimit; s++) {
        texgen_push_stage(-1, s);
        D3DDevice_SetTexture(s, nullptr);
        tss(s, D3DTSS_COLOROP, D3DTOP_DISABLE);
        tss(s, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        tss(s, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    }
    // Immediate coordinates to the registers of the stages now reading them
    // (set_texcoord); the current ones moved when that changed.
    bool moved = nPairs > 0;
    for (int u = 0; u < kMaxUnits; u++) {
        int reg = ts ? u : c->stageOfUnit[u];
        moved = moved || reg != c->texReg[u];
        c->texReg[u] = reg;
    }
    if (moved && !g_raster.active)
        for (int u = 0; u < kMaxUnits; u++) {
            const GLfloat *t = c->unit[u].current;
            set_texcoord(u, t[0], t[1], t[2], t[3]);
        }
    flush_combiners(nTex, units, hwStage, bases, depthFix, modes);
}

// A rendered image (gl_fbo.cpp) into a level: RGBA8 texels, or raw depth
// texels of the texture's own format.
bool texture_make_linear_depth(Texture *t)
{
    if (t->linearDepth)
        return true;
    // One level (linear storage has no mipmaps), rows of at least 64 bytes
    // (the NV2A's surface pitch), no border.
    if (t->target != GL_TEXTURE_2D || !is_depth(t) || !t->tex || t->levels != 1 || t->bdr ||
        t->width * (GLsizei)t->bpp < 64 || padded(t))
        return false;
    D3DBaseTexture *nt = create_storage(GL_TEXTURE_RECTANGLE_ARB, t->width, t->height, 1, 1, t->fmt);
    if (!nt)
        return false;
    uint8_t *lin = (t->definedLevels[0] & 1u) ? read_level_linear(t, 0, 0) : nullptr;
    GLsizei w = t->width, h = t->height;
    uint32_t keep = t->definedLevels[0];
    release_storage(t);
    t->tex = nt;
    t->linearDepth = true;
    t->levels = 1;
    t->width = w; t->height = h;
    t->definedLevels[0] = keep & 1u;
    if (lin)
        write_level(t, 0, 0, 0, 0, 0, w, h, 1, lin);
    free(lin);
    g_ctx->dirty |= DIRTY_TEXTURES;
    return true;
}

void texture_store_level(Texture *t, int face, int level, int z, GLsizei w, GLsizei h,
                         const uint8_t *data, bool depthRaw)
{
    if (!t->tex || level >= t->levels)
        return;
    if (depthRaw) {
        write_level(t, face, level, 0, 0, z, w, h, 1, data);
    } else {
        uint8_t *enc = (uint8_t *)malloc((size_t)w * h * (compressed(t) ? 4 : t->bpp));
        if (!enc)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        if (compressed(t))
            memcpy(enc, data, (size_t)w * h * 4);
        else
            encode_texels(data, (size_t)w * h, t->fmt, enc);
        write_level(t, face, level, 0, 0, z, w, h, 1, enc);
        free(enc);
    }
    t->definedLevels[face] |= 1u << level;
    g_ctx->dirty |= DIRTY_TEXTURES;
}

// glGenerateMipmapEXT: a full chain from the base level.
void texture_generate_mipmap(GLenum target)
{
    Texture *t = g_ctx->unit[g_ctx->activeUnit].bound[target_index(target)];
    if (!t->tex || !(t->definedLevels[0] & (1u << t->baseLevel)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (t->target == GL_TEXTURE_RECTANGLE_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    // EXT_framebuffer_object 3.8.8: a cube map must be cube complete (every
    // face's base level specified; libgl's faces share one size and format).
    if (t->target == GL_TEXTURE_CUBE_MAP)
        for (int f = 0; f < 6; f++)
            if (!(t->definedLevels[f] & (1u << t->baseLevel)))
                GL_ERROR_RETURN(GL_INVALID_OPERATION);
    GLsizei w = level_dim(t->width, 1), h = level_dim(t->height, 1);
    GLsizei d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, 1) : 1;
    StorageFormat sf = { t->baseFormat, t->fmt, t->bpp, t->blockBytes };
    int faces = face_count(t);
    if (t->levels < 2 && !ensure_storage(t, 1, w, h, d, sf, t->internalFormat, 0))
        return;
    for (int f = 0; f < faces; f++)
        generate_mipmaps(t, f);
}

// ---------------------------------------------------------------------------
// Proxy textures
// ---------------------------------------------------------------------------

static struct {
    GLsizei width, height, depth;
    GLint internalFormat;
} s_proxy[TEX_TARGETS][kMaxTextureLevels];

static int proxy_index(GLenum target)
{
    switch (target) {
    case GL_PROXY_TEXTURE_1D: return TEX_1D;
    case GL_PROXY_TEXTURE_2D: return TEX_2D;
    case GL_PROXY_TEXTURE_3D: return TEX_3D;
    case GL_PROXY_TEXTURE_CUBE_MAP: return TEX_CUBE;
    case GL_PROXY_TEXTURE_RECTANGLE_ARB: return TEX_RECT;
    }
    return -1;
}

// The texture object an image call addresses (cube faces -> the cube map).
static Texture *bound_texture(GLenum target)
{
    TexUnit &tu = g_ctx->unit[g_ctx->activeUnit];
    if (is_cube_face(target))
        return tu.bound[TEX_CUBE];
    int ti = target_index(target);
    if (ti < 0) {
        set_error(GL_INVALID_ENUM);
        return nullptr;
    }
    return tu.bound[ti];
}

// ---------------------------------------------------------------------------
// Image specification shared by the 1D/2D/3D entry points
// ---------------------------------------------------------------------------

// dims: 1, 2 or 3. Valid image targets for each.
static bool image_target_ok(GLenum target, int dims, bool sub)
{
    switch (dims) {
    case 1: return target == GL_TEXTURE_1D || (!sub && target == GL_PROXY_TEXTURE_1D);
    case 2: return target == GL_TEXTURE_2D || is_cube_face(target) || target == GL_TEXTURE_RECTANGLE_ARB ||
                   (!sub && (target == GL_PROXY_TEXTURE_2D || target == GL_PROXY_TEXTURE_CUBE_MAP ||
                             target == GL_PROXY_TEXTURE_RECTANGLE_ARB));
    case 3: return target == GL_TEXTURE_3D || (!sub && target == GL_PROXY_TEXTURE_3D);
    }
    return false;
}

static int max_size(GLenum target)
{
    return (target == GL_TEXTURE_3D || target == GL_PROXY_TEXTURE_3D) ? kMax3DSize : kMaxTextureSize;
}

// Size rules for an image; border texels are accepted and dropped (the
// NV2A samples GL_TEXTURE_BORDER_COLOR at the border instead).
static bool image_size_ok(GLenum target, int dims, GLint level, GLsizei &w, GLsizei &h, GLsizei &d, GLint border)
{
    if (border != 0 && border != 1)
        return false;
    if (is_rect(target)) {
        // One level, no border, any size up to the maximum.
        if (level != 0 || border != 0)
            return false;
        return w >= 0 && h >= 0 && w <= kMaxTextureSize && h <= kMaxTextureSize;
    }
    w -= 2 * border;
    if (dims > 1) h -= 2 * border;
    if (dims > 2) d -= 2 * border;
    if (w < 0 || h < 0 || d < 0)
        return false;
    int ms = max_size(target);
    // Any size (ARB_texture_non_power_of_two), up to the maximum at level 0.
    auto dim_ok = [&](GLsizei v) { return v == 0 || (v << level) <= ms; };
    if (!dim_ok(w) || (dims > 1 && !dim_ok(h)) || (dims > 2 && !dim_ok(d)))
        return false;
    if ((is_cube_face(target) || target == GL_PROXY_TEXTURE_CUBE_MAP) && w != h)
        return false;
    return true;
}

// Skips the border texels of a client image (unpack skip pixels/rows).
struct BorderSkip {
    GLint skipPixels, skipRows, skipImages, rowLength, imageHeight;
    bool active;
};

static void border_begin(BorderSkip &b, GLint border, int dims, GLsizei w, GLsizei h)
{
    Context *c = g_ctx;
    b.active = border != 0;
    if (!b.active)
        return;
    b.skipPixels = c->unpackSkipPixels; b.skipRows = c->unpackSkipRows;
    b.skipImages = c->unpackSkipImages; b.rowLength = c->unpackRowLength;
    b.imageHeight = c->unpackImageHeight;
    if (c->unpackRowLength == 0) c->unpackRowLength = w + 2 * border;
    if (dims > 2 && c->unpackImageHeight == 0) c->unpackImageHeight = h + 2 * border;
    c->unpackSkipPixels += border;
    if (dims > 1) c->unpackSkipRows += border;
    if (dims > 2) c->unpackSkipImages += border;
}

static void border_end(BorderSkip &b)
{
    if (!b.active)
        return;
    Context *c = g_ctx;
    c->unpackSkipPixels = b.skipPixels; c->unpackSkipRows = b.skipRows;
    c->unpackSkipImages = b.skipImages; c->unpackRowLength = b.rowLength;
    c->unpackImageHeight = b.imageHeight;
}

// NV_texture_shader: HILO, DSDT, DSDT_MAG and DSDT_MAG_INTENSITY images
// come only in their own formats, and those formats only go to them.
static GLenum nv_format_compatible(GLenum nvBase, GLenum format)
{
    GLenum want = 0;
    switch (nvBase) {
    case GL_HILO_NV: case GL_SIGNED_HILO_NV: want = GL_HILO_NV; break;
    case GL_DSDT_NV: want = GL_DSDT_NV; break;
    case GL_DSDT_MAG_NV: want = GL_DSDT_MAG_NV; break;
    case GL_DSDT_MAG_INTENSITY_NV: want = GL_DSDT_MAG_VIB_NV; break;
    }
    if (want ? format != want : nv_pixel_format(format))
        return GL_INVALID_OPERATION;
    return 0;
}

static inline bool ds_internal(GLint f) { return f == GL_DEPTH_STENCIL_EXT || f == GL_DEPTH24_STENCIL8_EXT; }

static GLenum format_compatible(const StorageFormat &sf, GLenum format)
{
    if (sf.nv || nv_pixel_format(format))
        return nv_format_compatible(sf.nv, format);
    bool depthImage = format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL_EXT;
    bool depthTex = sf.base == GL_DEPTH_COMPONENT;
    if (depthImage != depthTex)
        return GL_INVALID_OPERATION;
    if (format == GL_STENCIL_INDEX)
        return GL_INVALID_ENUM;
    return 0;
}

static bool imaging_base_colour(GLint internalformat)
{
    StorageFormat sf;
    return choose_format(internalformat, sf) && !sf.nv && sf.base != GL_DEPTH_COMPONENT &&
           sf.base != GL_COLOR_INDEX;
}

static void tex_image(GLenum target, int dims, GLint level, GLint internalformat, GLsizei width,
                      GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type,
                      const GLvoid *pixels)
{
    CHECK_NOT_IN_BEGIN();
    if (pixels && imaging_active(dims)) {
        // GL_ARB_imaging: the image goes through the imaging stages first
        // (convolution may make it smaller).
        GLsizei w = width, h = dims > 1 ? height : 1;
        bool sink;
        GLfloat *img = imaging_tex_image(dims, w, h, dims > 2 ? depth : 1, format, type, pixels, &sink);
        if (img) {
            imaging_bypass(true);
            // A sink took the pixels: the image is defined, its texels not.
            tex_image(target, dims, level, internalformat, w, h, depth, border, GL_RGBA, GL_FLOAT,
                      sink ? nullptr : img);
            imaging_bypass(false);
            free(img);
            return;
        }
    }
    if (!image_target_ok(target, dims, false))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (level < 0 || level >= kMaxTextureLevels)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    StorageFormat sf;
    if (!choose_format(internalformat, sf))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum err = nv_pixel_format(format) ? nv_format_type_check(format, type)
                                         : pixel_format_type_check(format, type, true, true);
    if (err)
        GL_ERROR_RETURN(err);
    err = format_compatible(sf, format);
    if (!err && ds_internal(internalformat) != (format == GL_DEPTH_STENCIL_EXT))
        err = GL_INVALID_OPERATION;       // packed depth/stencil images only as such
    if (err)
        GL_ERROR_RETURN(err);
    // GL 1.5 section 3.8.1: depth textures are 1D and 2D only (and
    // rectangles, ARB_texture_rectangle); other targets are INVALID_OPERATION.
    if (sf.base == GL_DEPTH_COMPONENT &&
        (dims == 3 || is_cube_face(target) || target == GL_PROXY_TEXTURE_CUBE_MAP))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    GLsizei w = width, h = dims > 1 ? height : 1, d = dims > 2 ? depth : 1;
    if (dims == 1) height = 1;
    bool sizeOk = image_size_ok(target, dims, level, w, h, d, border);
    if (dims < 2) h = 1;
    if (dims < 3) d = 1;
    if (sf.blockBytes && dims == 3)
        sizeOk = false;
    if (sf.blockBytes && is_rect(target))
        GL_ERROR_RETURN(GL_INVALID_ENUM);         // no compressed rectangles
    if (sf.base == GL_COLOR_INDEX && (format != GL_COLOR_INDEX || is_rect(target)))
        GL_ERROR_RETURN(format != GL_COLOR_INDEX ? GL_INVALID_OPERATION : GL_INVALID_ENUM);
    int pi = proxy_index(target);
    if (pi >= 0) {
        bool ok = sizeOk && (pi != TEX_CUBE || w == h);
        s_proxy[pi][level].width = ok ? w : 0;
        s_proxy[pi][level].height = ok ? h : 0;
        s_proxy[pi][level].depth = ok ? d : 0;
        s_proxy[pi][level].internalFormat = ok ? internalformat : 0;
        return;
    }
    if (!sizeOk)
        GL_ERROR_RETURN(GL_INVALID_VALUE);

    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (w == 0 || h == 0 || d == 0) {
        t->definedLevels[face] &= ~(1u << level);
        border_free_level(t, face, level);
        free_detached(t, face, level);
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    // S3TC blocks do not fit the corner of padded storage: an image whose
    // sides are not powers of two (or a level of such a texture) is stored
    // uncompressed (GL_TEXTURE_COMPRESSED is then false).
    // A border, too: S3TC images have no border texels, so GL stores such
    // an image in its base format (GL 1.5 3.8.3).
    if (sf.blockBytes && (border || !is_pot(w << level) || !is_pot(h << level) || (t->tex && padded(t))))
        choose_format(sf.base == GL_RGB ? GL_RGB8 : GL_RGBA8, sf);
    if (!ensure_storage(t, level, w, h, d, sf, internalformat, face)) {
        if (s_detachWanted) {
            // Another format or a size off the chain: kept aside, as GL
            // keeps it (its border texels are not). An S3TC one is kept
            // uncompressed, as images off the storage's blocks are.
            if (sf.blockBytes)
                choose_format(sf.base == GL_RGB ? GL_RGB8 : GL_RGBA8, sf);
            Texture as = texture_as(t, sf, internalformat);
            size_t bytes = (size_t)w * h * d * sf.bpp;
            uint8_t *keep = (uint8_t *)calloc(1, bytes ? bytes : 1);
            if (keep && pixels) {
                BorderSkip bs;
                border_begin(bs, border, dims, w, h);
                uint8_t *lin = convert_image(&as, w, h, d, format, type, pixels);
                border_end(bs);
                if (lin) {
                    memcpy(keep, lin, bytes);
                    convert_release(lin);
                }
            }
            if (!keep || !add_detached(t, face, level, w, h, d, sf, internalformat, keep))
                set_error(GL_OUT_OF_MEMORY);
            g_ctx->dirty |= DIRTY_TEXTURES;
        }
        return;
    }
    bool bordered = border != 0 && border_supported(t);
    if (!bordered)
        border_free_level(t, face, level);
    else if (!border_alloc_level(t, face, level))
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    if (pixels && bordered) {
        // The whole image, border included.
        int by = dims > 1 ? 1 : 0, bz = dims > 2 ? 1 : 0;
        uint8_t *full = convert_image(t, w + 2, h + 2 * by, d + 2 * bz, format, type, pixels);
        if (!full)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        write_region(t, face, level, -1, -by, -bz, w + 2, h + 2 * by, d + 2 * bz, full);
        convert_release(full);
    } else if (pixels) {
        BorderSkip bs;
        border_begin(bs, border, dims, w, h);
        uint8_t *lin = convert_image(t, w, h, d, format, type, pixels);
        border_end(bs);
        if (!lin)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        write_level(t, face, level, 0, 0, 0, w, h, d, lin);
        convert_release(lin);
    }
    t->definedLevels[face] |= 1u << level;
    if (t->generateMipmap && level == t->baseLevel)
        auto_mipmaps(t, face);
    g_ctx->dirty |= DIRTY_TEXTURES;
}

static bool sub_region_ok(Texture *t, int face, GLint level, GLint x, GLint y, GLint z,
                          GLsizei w, GLsizei h, GLsizei d)
{
    if (level < 0 || level >= kMaxTextureLevels) {
        set_error(GL_INVALID_VALUE);
        return false;
    }
    if (!t->tex || !(t->definedLevels[face] & (1u << level))) {
        set_error(GL_INVALID_OPERATION);
        return false;
    }
    GLsizei lw = level_dim(t->width, level), lh = level_dim(t->height, level);
    GLsizei ld = t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
    int bx = 0, by = 0, bz = 0;               // offsets may reach into a border
    if (level_has_border(t, face, level)) {
        ShellDims sd = shell_dims(t, level);
        bx = sd.bx; by = sd.by; bz = sd.bz;
    }
    if (x < -bx || y < -by || z < -bz || w < 0 || h < 0 || d < 0 ||
        x + w > lw + bx || y + h > lh + by || z + d > ld + bz) {
        set_error(GL_INVALID_VALUE);
        return false;
    }
    // S3TC levels change in whole 4x4 blocks (EXT_texture_compression_s3tc).
    if (compressed(t) && ((x & 3) || (y & 3) || ((w & 3) && x + w != lw) || ((h & 3) && y + h != lh))) {
        set_error(GL_INVALID_OPERATION);
        return false;
    }
    return true;
}

// A direct_format sub-image straight into a swizzled level: converted four
// rows at a time (they stay in the cache) and written in 4x4 blocks, instead
// of converting the whole image into a buffer and swizzling that (memory
// traffic, not arithmetic, is what an upload costs). Same texels as
// convert_image + write_level. False if the upload does not qualify.
static bool write_direct(Texture *t, int face, int level, GLint x, GLint y, GLsizei w, GLsizei h, GLsizei d,
                         GLenum format, GLenum type, const void *pixels)
{
    uint32_t alphaOr;
    if (d != 1 || t->target == GL_TEXTURE_3D || linear_storage(t) || padded(t) ||
        level_has_border(t, face, level) || !direct_format(t, format, type, &alphaOr))
        return false;
    GLsizei sw = store_dim(t, t->width, level), sh = store_dim(t, t->height, level);
    if (sw < 4 || sh < 4 || ((x | y | w | h) & 3) || !convert_rows(w))
        return false;
    PixelStore ps = unpack_store();
    uint32_t mx, my;
    swizzle_masks((uint32_t)sw, (uint32_t)sh, mx, my);
    uint32_t *band = (uint32_t *)s_convTmp;   // four rows of w texels (16 w bytes)
    t->contentGen++;
    LevelMap m;
    lock_level(t->tex, t->target, face, level, m, false);   // waits for the GPU
    for (GLsizei r = 0; r < h; r += 4) {
        for (int k = 0; k < 4; k++) {
            int bit;
            direct_row(pixel_row(pixels, w, r + k, format, type, ps, &bit), w, format, alphaOr, band + (size_t)k * w);
        }
        swizzle_rect<4>(m.bits, mx, my, (uint32_t)x, (uint32_t)(y + r), (uint32_t)w, 4, (const uint8_t *)band,
                        (size_t)w * 4);
    }
    unlock_level(t->tex, t->target, face, level);
    return true;
}

// After a sub-image's texels are in.
static void sub_image_done(Texture *t, int face, GLint level)
{
    if (t->generateMipmap && level == t->baseLevel)
        auto_mipmaps(t, face);
    // New texels in the same storage: the stages stay as they are, except
    // where what is sampled is made from the texels (NPOT padding and cube
    // copies, border textures), which the flush brings up to date.
    if (!rebind_simple(t))
        g_ctx->dirty |= DIRTY_TEXTURES;
}

static void tex_sub_image(GLenum target, int dims, GLint level, GLint x, GLint y, GLint z,
                          GLsizei w, GLsizei h, GLsizei d, GLenum format, GLenum type,
                          const GLvoid *pixels)
{
    CHECK_NOT_IN_BEGIN();
    if (pixels && imaging_active(dims)) {
        GLsizei iw = w, ih = h;
        bool sink;
        GLfloat *img = imaging_tex_image(dims, iw, ih, d, format, type, pixels, &sink);
        if (img) {
            imaging_bypass(true);
            if (!sink)                       // a sink took the pixels: no texel changes
                tex_sub_image(target, dims, level, x, y, z, iw, ih, d, GL_RGBA, GL_FLOAT, img);
            imaging_bypass(false);
            free(img);
            return;
        }
    }
    if (!image_target_ok(target, dims, true))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = nv_pixel_format(format) ? nv_format_type_check(format, type)
                                         : pixel_format_type_check(format, type, true, true);
    if (err)
        GL_ERROR_RETURN(err);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (level >= 0 && level < kMaxTextureLevels && !(t->tex && (t->definedLevels[face] & (1u << level))))
        if (DetachedImage *e = find_detached(t, face, level)) {
            // An image kept aside: its texels change there.
            if (x < 0 || y < 0 || z < 0 || w < 0 || h < 0 || d < 0 || x + w > e->w || y + h > e->h ||
                z + d > e->d)
                GL_ERROR_RETURN(GL_INVALID_VALUE);
            Texture as = texture_as(t, e->sf, e->internalFormat);
            if ((format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL_EXT) != is_depth(&as))
                GL_ERROR_RETURN(GL_INVALID_OPERATION);
            if (w == 0 || h == 0 || d == 0 || !pixels)
                return;
            uint8_t *lin = convert_image(&as, w, h, d, format, type, pixels);
            if (!lin)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            UINT tb = e->sf.blockBytes ? 4 : e->sf.bpp;
            for (GLsizei k = 0; k < d; k++)
                for (GLsizei j = 0; j < h; j++)
                    memcpy(e->texels + (((size_t)(z + k) * e->h + (y + j)) * e->w + x) * tb,
                           lin + ((size_t)k * h + j) * w * tb, (size_t)w * tb);
            convert_release(lin);
            return;
        }
    if (!sub_region_ok(t, face, level, x, y, z, w, h, d))
        return;
    if (nv_format_compatible(t->nvBase, format))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if ((format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL_EXT) != is_depth(t) ||
        (format == GL_DEPTH_STENCIL_EXT && !ds_internal(t->internalFormat)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (t->tex && is_index(t) && format != GL_COLOR_INDEX)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // EXT_paletted_texture: COLOR_INDEX only
    if (w == 0 || h == 0 || d == 0 || !pixels)
        return;
    if (write_direct(t, face, level, x, y, w, h, d, format, type, pixels)) {
        sub_image_done(t, face, level);
        return;
    }
    uint8_t *lin;
    {
        XGL_PROF(PROF_CONVERT);
        lin = convert_image(t, w, h, d, format, type, pixels);
    }
    if (!lin)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    {
        XGL_PROF(PROF_WRITE);
        write_region(t, face, level, x, y, z, w, h, d, lin);
    }
    convert_release(lin);
    sub_image_done(t, face, level);
}

// ---------------------------------------------------------------------------
// glCopyTexImage / glCopyTexSubImage on the GPU
// ---------------------------------------------------------------------------
//
// The read buffer becomes a linear texture header over its own memory (the
// GPU reads tiled memory through the tiles, as for any texture), and a
// point-sampled quad draws the rectangle into the texture level's surface:
// no readback, no swizzling on the CPU, no wait for the GPU. GL's window
// rows run bottom-up on the surface; the texture coordinates turn them over.
// Cases the quad cannot reproduce exactly keep the CPU path: storage the
// NV2A does not render to, pixel transfer, a multisampled or swizzled read
// buffer, texels outside the window, border texels, an occlusion query
// counting, or the read buffer being the destination image itself.

static bool gpu_copy_format(D3DFORMAT f, bool *linear)
{
    switch (f) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_R5G6B5:
        *linear = false;
        return true;
    case D3DFMT_LIN_A8R8G8B8: case D3DFMT_LIN_X8R8G8B8: case D3DFMT_LIN_R5G6B5:
        *linear = true;
        return true;
    default:
        return false;
    }
}

// The linear texture format reading a colour buffer of format f.
static D3DFORMAT linear_source_format(D3DFORMAT f)
{
    switch (f) {
    case D3DFMT_X8R8G8B8: case D3DFMT_LIN_X8R8G8B8: return D3DFMT_LIN_X8R8G8B8;
    case D3DFMT_A8R8G8B8: case D3DFMT_LIN_A8R8G8B8: return D3DFMT_LIN_A8R8G8B8;
    case D3DFMT_R5G6B5: case D3DFMT_LIN_R5G6B5: return D3DFMT_LIN_R5G6B5;
    default: return D3DFMT_UNKNOWN;
    }
}

// Draws srcView (one texture stage, point or bilinear sampled) into dst as
// the quad (X0, Y0)-(X1, Y1) in dst's pixels with texture coordinates
// (u0, v0)-(u1, v1), nothing else of GL's pipeline applying; alphaOne writes
// alpha 1. libgl's render target, viewport and state come back afterwards
// (as after a title's own D3D drawing, xglInvalidateState).
static void gpu_blit(D3DSurface *dst, D3DBaseTexture *srcView, bool bilinear, bool alphaOne, float X0, float Y0,
                     float X1, float Y1, float u0, float v0, float u1, float v1)
{
    tex_busy_all();                     // a GPU read and write of texture memory
    D3DSurface *oldColor = D3DDevice_GetRenderTarget2();
    D3DSurface *oldDepth = D3DDevice_GetDepthStencilSurface2();
    D3DVIEWPORT8 oldVp;
    D3DDevice_GetViewport(&oldVp);
    // Single-sampled blit (MULTISAMPLEANTIALIAS off below): D3D pixel
    // centres to GL's. xglInvalidateState puts libgl's offset back.
    D3DDevice_SetScreenSpaceOffset(-0.5f, -0.5f);
    D3DDevice_SetRenderTarget(dst, nullptr);
    D3DSURFACE_DESC dd;
    D3DSurface_GetDesc(dst, &dd);
    D3DVIEWPORT8 vp = { 0, 0, dd.Width, dd.Height, 0.0f, 1.0f };
    D3DDevice_SetViewport(&vp);
    D3DDevice_SetScissors(0, FALSE, nullptr);

    D3DDevice_SetPixelShader(0);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_STENCILENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
    D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    D3DDevice_SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    D3DDevice_SetRenderState(D3DRS_BACKFILLMODE, D3DFILL_SOLID);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetRenderState(D3DRS_DITHERENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, FALSE);
    D3DDevice_SetRenderState(D3DRS_EDGEANTIALIAS, FALSE);
    D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
    // GL's fragment state libgl keeps in D3D that would change what is
    // written (found: a GL_XOR logic op left on made glCopyPixels XOR into
    // its image texture).
    D3DDevice_SetRenderState(D3DRS_LOGICOP, D3DLOGICOP_NONE);
    D3DDevice_SetRenderState(D3DRS_STIPPLEENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_MULTISAMPLEMASK, 0xFFFFFFFFu);
    D3DDevice_SetRenderState(D3DRS_POINTSPRITEENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_SAMPLEALPHA, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORSIGN, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_MIPMAPLODBIAS, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_MAXMIPLEVEL, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_MAXANISOTROPY, 1);
    D3DDevice_SetTexture(0, srcView);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, alphaOne ? D3DTA_TFACTOR : D3DTA_TEXTURE);
    DWORD filter = bilinear ? D3DTEXF_LINEAR : D3DTEXF_POINT;
    D3DDevice_SetTextureStageState(0, D3DTSS_MINFILTER, filter);
    D3DDevice_SetTextureStageState(0, D3DTSS_MAGFILTER, filter);
    D3DDevice_SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    D3DDevice_SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    for (DWORD st = 1; st < 4; st++) {
        D3DDevice_SetTexture(st, nullptr);
        D3DDevice_SetTextureStageState(st, D3DTSS_COLOROP, D3DTOP_DISABLE);
        D3DDevice_SetTextureStageState(st, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    D3D__DirtyFlags |= 0x00ffffffu;      // D3D sends all of its state with this draw
    D3DDevice_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_TEX1);
    struct { float x, y, z, rhw, u, v; } q[4] = {
        { X0, Y0, 0.0f, 1.0f, u0, v0 }, { X1, Y0, 0.0f, 1.0f, u1, v0 },
        { X1, Y1, 0.0f, 1.0f, u1, v1 }, { X0, Y1, 0.0f, 1.0f, u0, v1 },
    };
    query_counting(false);              // not GL's fragments (an active occlusion query)
    D3DDevice_DrawVerticesUP(D3DPT_QUADLIST, 4, q, sizeof(q[0]));
    query_counting(true);
    D3DDevice_SetTexture(0, nullptr);

    D3DDevice_SetRenderTarget(oldColor, oldDepth);
    D3DDevice_SetViewport(&oldVp);
    if (oldColor)
        D3DResource_Release((D3DResource *)oldColor);
    if (oldDepth)
        D3DResource_Release((D3DResource *)oldDepth);
    xglInvalidateState();               // libgl's state over what the blit set
}

bool gpu_copy_read_rect(D3DSurface *dst, bool alphaOne, GLint dx, GLint dy, GLint x, GLint y, GLsizei w, GLsizei h)
{
    return gpu_copy_read_rect(dst, alphaOne, dx, dy, w, h, false, x, y, w, h);
}

// The same into a dw x dh rectangle, point or bilinear sampled.
bool gpu_copy_read_rect(D3DSurface *dst, bool alphaOne, GLint dx, GLint dy, GLsizei dw, GLsizei dh, bool bilinear,
                        GLint x, GLint y, GLsizei w, GLsizei h)
{
    Context *c = g_ctx;
    if (transfer_rgba_active() || c->activeQuery)
        return false;
    if (x < 0 || y < 0 || x + w > c->width || y + h > c->height || w <= 0 || h <= 0)
        return false;
    D3DSurface *src = c->fbo ? fbo_surface(false) : colour_surface(c->readBuffer);
    if (!src)
        return false;
    D3DSURFACE_DESC sd;
    D3DSurface_GetDesc(src, &sd);
    D3DFORMAT srcFmt = linear_source_format(sd.Format);
    // The sample grid, x in bits 4-7 and y in bits 0-3 (single-sampled is
    // 0x11, or 0).
    DWORD ms = (DWORD)sd.MultiSampleType;
    bool multisampled = ms != 0 && (((ms >> 4) & 15) > 1 || (ms & 15) > 1);
    if (srcFmt == D3DFMT_UNKNOWN || XGIsSwizzledFormat(sd.Format) || multisampled || dst->Data == src->Data) {
        // (copying an image onto itself: GL leaves it undefined)
        D3DResource_Release((D3DResource *)src);
        return false;
    }
    // The read buffer as a linear texture over the same memory.
    D3DTexture view;
    memset(&view, 0, sizeof(view));
    UINT pitch = (((src->Size & D3DSIZE_PITCH_MASK) >> D3DSIZE_PITCH_SHIFT) + 1) * D3DTEXTURE_PITCH_ALIGNMENT;
    XGSetTextureHeader(sd.Width, sd.Height, 1, 0, srcFmt, D3DPOOL_DEFAULT, (IDirect3DTexture8 *)&view, 0, pitch);
    view.Data = src->Data;
    // Unscaled, dst pixel (dx + i, dy + j) takes window pixel (x + i, y + j): linear
    // textures take texel coordinates; the window's GL rows run bottom-up
    // on its surface.
    float v0 = c->flipY ? (float)(c->height - y) : (float)y;
    float v1 = c->flipY ? (float)(c->height - y - h) : (float)(y + h);
    gpu_blit(dst, (D3DBaseTexture *)&view, bilinear, alphaOne, (float)dx, (float)dy, (float)(dx + dw), (float)(dy + dh),
             (float)x, v0, (float)(x + w), v1);
    D3DResource_Release((D3DResource *)src);
    return true;
}

// The surface of level `level` (cube face `face`) of t, +1 reference.
static D3DSurface *level_surface(Texture *t, int face, int level)
{
    return t->target == GL_TEXTURE_CUBE_MAP
               ? D3DCubeTexture_GetCubeMapSurface2((D3DCubeTexture *)t->tex, (D3DCUBEMAP_FACES)face, level)
               : D3DTexture_GetSurfaceLevel2((D3DTexture *)t->tex, level);
}

// Whether level `level` of t can be drawn into: storage the NV2A renders
// to, and a swizzled row of at least 64 bytes.
static bool gpu_level_ok(const Texture *t, int level)
{
    bool linear;
    if (!t->tex || !gpu_copy_format(t->fmt, &linear) || compressed(t) || is_depth(t) || nv_texels(t))
        return false;
    if (t->target != GL_TEXTURE_2D && t->target != GL_TEXTURE_CUBE_MAP && t->target != GL_TEXTURE_RECTANGLE_ARB)
        return false;
    if (t->baseFormat != GL_RGB && t->baseFormat != GL_RGBA)
        return false;
    return linear || store_dim(t, t->width, level) * (GLsizei)t->bpp >= 64;
}

// Copies the w x h window rectangle at (x, y) into level `level` (cube face
// `face`) of t at (xoff, yoff); false when it must be done on the CPU.
static bool gpu_copy_tex(Texture *t, int face, GLint level, GLint xoff, GLint yoff, GLint x, GLint y,
                         GLsizei w, GLsizei h)
{
    if (!gpu_level_ok(t, level) || level_has_border(t, face, level))
        return false;
    D3DSurface *dst = level_surface(t, face, level);
    if (!dst)
        return false;
    // An RGB texture reads alpha 1: its stored alpha is kept at 1.
    bool ok = gpu_copy_read_rect(dst, t->baseFormat == GL_RGB, xoff, yoff, x, y, w, h);
    D3DResource_Release((D3DResource *)dst);
    if (ok) {
        t->contentGen++;
        texture_gpu_written(t);
    }
    return ok;
}

// Mipmap generation on the GPU: each level drawn from the one above with
// one bilinear sample at the shared corner of each 2x2 block, which is
// their average (GL leaves the filter to the implementation; the CPU path
// is a box filter too). Returns the last level written (the base when
// none): levels too small to draw into are left to the CPU, from there.
static int gpu_generate_mipmaps(Texture *t, int face, int base, int last)
{
    if (t->target == GL_TEXTURE_RECTANGLE_ARB || level_has_border(t, face, base))
        return base;
    int l = base + 1;
    for (; l <= last && gpu_level_ok(t, l) && gpu_level_ok(t, l - 1); l++) {
        D3DSurface *src = level_surface(t, face, l - 1);
        D3DSurface *dst = level_surface(t, face, l);
        if (!src || !dst) {
            if (src) D3DResource_Release((D3DResource *)src);
            if (dst) D3DResource_Release((D3DResource *)dst);
            break;
        }
        // Level l - 1 as a one-level texture of its own (swizzled:
        // normalized coordinates).
        D3DTexture view;
        memset(&view, 0, sizeof(view));
        GLsizei sw = store_dim(t, t->width, l - 1), sh = store_dim(t, t->height, l - 1);
        XGSetTextureHeader((UINT)sw, (UINT)sh, 1, 0, t->fmt, D3DPOOL_DEFAULT, (IDirect3DTexture8 *)&view, 0, 0);
        view.Data = src->Data;
        float w = (float)level_dim(t->width, l), h = (float)level_dim(t->height, l);
        // The 2w x 2h texels the level averages, in the corner of a padded
        // source level.
        float pw = (float)level_dim(t->width, l - 1), ph = (float)level_dim(t->height, l - 1);
        float ew = 2.0f * w < pw ? 2.0f * w : pw, eh = 2.0f * h < ph ? 2.0f * h : ph;
        gpu_blit(dst, (D3DBaseTexture *)&view, true, t->baseFormat == GL_RGB, 0.0f, 0.0f, w, h, 0.0f, 0.0f,
                 ew / (float)sw, eh / (float)sh);
        D3DResource_Release((D3DResource *)src);
        D3DResource_Release((D3DResource *)dst);
        t->definedLevels[face] |= 1u << l;
        border_free_level(t, face, l);
    }
    if (l > base + 1) {
        t->contentGen++;
        texture_gpu_written(t);
    }
    return l - 1;
}

static void copy_tex_image(GLenum target, int dims, GLint level, GLenum internalformat,
                           GLint x, GLint y, GLsizei width, GLsizei height, GLint border)
{
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (imaging_active(dims) && imaging_base_colour((GLint)internalformat)) {
        GLsizei w = width, h = dims > 1 ? height : 1;
        bool sink;
        GLfloat *img = imaging_copy_tex(dims, x, y, w, h, &sink);
        if (img) {
            imaging_bypass(true);
            tex_image(target, dims, level, (GLint)internalformat, w, h, 1, border, GL_RGBA, GL_FLOAT,
                      sink ? nullptr : img);
            imaging_bypass(false);
            free(img);
            return;
        }
    }
    if (internalformat >= GL_COLOR_INDEX1_EXT && internalformat <= GL_COLOR_INDEX16_EXT)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // an RGBA framebuffer has no indices
    {
        StorageFormat nf;
        if (choose_format((GLint)internalformat, nf) && nf.nv)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);   // no HILO/DSDT from the framebuffer
    }
    if (!image_target_ok(target, dims, true))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (level < 0 || level >= kMaxTextureLevels)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    // GL 1.1 section 3.8: internalformat may not be 1, 2, 3 or 4 here (an
    // unaccepted enum, as other implementations and piglit take it).
    if (internalformat >= 1 && internalformat <= 4)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    StorageFormat sf;
    if (!choose_format((GLint)internalformat, sf))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (sf.base == GL_DEPTH_COMPONENT && (g_ctx->depthBits == 0 || is_cube_face(target)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // no depth buffer; depth cube maps (GL 1.5 3.8.1)
    GLsizei w = width, h = dims > 1 ? height : 1, d = 1;
    if (!image_size_ok(target, dims, level, w, h, d, border))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (dims < 2) h = 1;
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (w == 0 || h == 0) {
        t->definedLevels[face] &= ~(1u << level);
        border_free_level(t, face, level);
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    // As for glTexImage (tex_image): S3TC images whose sides are not powers
    // of two, or with a border, are stored uncompressed (the blocks do not
    // fit padded storage; a copy into compressed padded storage scrambled
    // the image, local/copytex-s3tc-npot).
    if (sf.blockBytes && (border || !is_pot(w << level) || !is_pot(h << level) || (t->tex && padded(t))))
        choose_format(sf.base == GL_RGB ? GL_RGB8 : GL_RGBA8, sf);
    if (!ensure_storage(t, level, w, h, 1, sf, (GLint)internalformat, face))
        return;
    bool bordered = border != 0 && border_supported(t);
    if (!bordered)
        border_free_level(t, face, level);
    else if (!border_alloc_level(t, face, level))
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    uint8_t *lin;
    if (bordered) {
        int by = dims > 1 ? 1 : 0;
        lin = convert_framebuffer(t, x, y, w + 2, h + 2 * by);
        if (!lin)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        write_region(t, face, level, -1, -by, 0, w + 2, h + 2 * by, 1, lin);
    } else if (dims == 2 && gpu_copy_tex(t, face, level, 0, 0, x + border, y + border, w, h)) {
        lin = nullptr;
    } else {
        lin = convert_framebuffer(t, x + border, y + (dims > 1 ? border : 0), w, h);
        if (!lin)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        write_level(t, face, level, 0, 0, 0, w, h, 1, lin);
    }
    free(lin);
    t->definedLevels[face] |= 1u << level;
    if (t->generateMipmap && level == t->baseLevel)
        auto_mipmaps(t, face);
    g_ctx->dirty |= DIRTY_TEXTURES;
}

static void copy_tex_sub_image(GLenum target, int dims, GLint level, GLint xoff, GLint yoff,
                               GLint zoff, GLint x, GLint y, GLsizei w, GLsizei h)
{
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if (imaging_active(dims > 2 ? 2 : dims)) {
        Texture *t = bound_texture(target);
        if (t && t->tex && !is_depth(t) && !is_index(t) && !t->nvBase) {
            GLsizei iw = w, ih = h;
            bool sink;
            GLfloat *img = imaging_copy_tex(dims > 2 ? 2 : dims, x, y, iw, ih, &sink);
            if (img) {
                imaging_bypass(true);
                if (!sink)
                    tex_sub_image(target, dims, level, xoff, yoff, zoff, iw, ih, 1, GL_RGBA, GL_FLOAT, img);
                imaging_bypass(false);
                free(img);
                return;
            }
        }
    }
    if (!image_target_ok(target, dims, true))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (!sub_region_ok(t, face, level, xoff, yoff, zoff, w, h, 1))
        return;
    if (t->nvBase || (t->tex && is_index(t)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // (EXT_paletted_texture: no copies into paletted images)
    if (w == 0 || h == 0)
        return;
    if (dims == 2 && gpu_copy_tex(t, face, level, xoff, yoff, x, y, w, h)) {
        if (t->generateMipmap && level == t->baseLevel)
            auto_mipmaps(t, face);
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    uint8_t *lin = convert_framebuffer(t, x, y, w, h);
    if (!lin)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    write_region(t, face, level, xoff, yoff, zoff, w, h, 1, lin);
    free(lin);
    if (t->generateMipmap && level == t->baseLevel)
        auto_mipmaps(t, face);
    g_ctx->dirty |= DIRTY_TEXTURES;
}

static GLsizei compressed_size(GLenum internalformat, GLsizei w, GLsizei h)
{
    StorageFormat sf;
    if (!choose_format((GLint)internalformat, sf) || !sf.blockBytes)
        return -1;
    return (GLsizei)(((w + 3) / 4) * ((h + 3) / 4) * (GLsizei)sf.blockBytes);
}

// Compressed images are stored as given: the NV2A's S3TC blocks are the
// standard ones, unswizzled.
static void compressed_image(GLenum target, int dims, GLint level, GLenum internalformat,
                             GLsizei width, GLsizei height, GLint border, GLsizei imageSize,
                             const GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    if (is_rect(target))
        GL_ERROR_RETURN(GL_INVALID_ENUM);      // no compressed rectangles
    if (!image_target_ok(target, dims, false) || dims != 2)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    StorageFormat sf;
    if (!choose_format((GLint)internalformat, sf) || !sf.blockBytes)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (level < 0 || level >= kMaxTextureLevels || (border != 0 && border != 1))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (border != 0)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // EXT_texture_compression_s3tc: S3TC has no border
    GLsizei w = width, h = height, d = 1;
    bool sizeOk = image_size_ok(target, dims, level, w, h, d, 0);
    int pi = proxy_index(target);
    if (pi >= 0) {
        s_proxy[pi][level].width = sizeOk ? w : 0;
        s_proxy[pi][level].height = sizeOk ? h : 0;
        s_proxy[pi][level].depth = sizeOk ? 1 : 0;
        s_proxy[pi][level].internalFormat = sizeOk ? (GLint)internalformat : 0;
        return;
    }
    if (!sizeOk || imageSize != compressed_size(internalformat, w, h))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (w == 0 || h == 0)
        return;
    StorageFormat un;
    choose_format(sf.base == GL_RGB ? GL_RGB8 : GL_RGBA8, un);
    // The image decoded into un's texels (malloc'd; zeros without data).
    auto decoded = [&]() -> uint8_t * {
        uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4);
        uint8_t *enc = (uint8_t *)calloc((size_t)w * h, un.bpp);
        if (!rgba || !enc) {
            free(rgba);
            free(enc);
            return nullptr;
        }
        if (data) {
            GLsizei bw = (w + 3) / 4, bh = (h + 3) / 4;
            for (GLsizei by = 0; by < bh; by++)
                for (GLsizei bx = 0; bx < bw; bx++) {
                    uint8_t px[16][4];
                    decode_block((const uint8_t *)data + ((size_t)by * bw + bx) * sf.blockBytes, sf.fmt, px);
                    for (int i = 0; i < 16; i++) {
                        GLsizei x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                        if (x < w && y < h)
                            memcpy(rgba + ((size_t)y * w + x) * 4, px[i], 4);
                    }
                }
            encode_texels(rgba, (size_t)w * h, un.fmt, enc);
        }
        free(rgba);
        return enc;
    };
    // An image the storage can't hold: kept aside, decoded (see tex_image).
    auto detach = [&]() {
        if (!s_detachWanted)
            return;
        uint8_t *enc = decoded();
        if (!enc || !add_detached(t, face, level, w, h, 1, un, (GLint)internalformat, enc))
            set_error(GL_OUT_OF_MEMORY);
        g_ctx->dirty |= DIRTY_TEXTURES;
    };
    if (!is_pot(w << level) || !is_pot(h << level) || (t->tex && padded(t) && !compressed(t))) {
        // Sides that are not powers of two: decoded and stored uncompressed
        // (as glTexImage2D does with an S3TC format).
        if (!ensure_storage(t, level, w, h, 1, un, (GLint)internalformat, face))
            return detach();
        if (data) {
            uint8_t *enc = decoded();
            if (!enc)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            write_level(t, face, level, 0, 0, 0, w, h, 1, enc);
            free(enc);
        }
        t->definedLevels[face] |= 1u << level;
        if (t->generateMipmap && level == t->baseLevel)
            auto_mipmaps(t, face);
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    if (!ensure_storage(t, level, w, h, 1, sf, (GLint)internalformat, face))
        return detach();
    if (data) {
        LevelMap m;
        lock_level(t->tex, t->target, face, level, m, false);
        memcpy(m.bits, data, (size_t)imageSize);
        unlock_level(t->tex, t->target, face, level);
    }
    t->definedLevels[face] |= 1u << level;
    if (t->generateMipmap && level == t->baseLevel)
        auto_mipmaps(t, face);               // SGIS_generate_mipmap: compressed images too
    g_ctx->dirty |= DIRTY_TEXTURES;
}

static void compressed_sub_image(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                 GLenum format, GLsizei imageSize, const GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    if (!image_target_ok(target, 2, true))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (!sub_region_ok(t, face, level, x, y, 0, w, h, 1))
        return;
    if (!compressed(t) || (GLint)format != t->internalFormat)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    GLsizei lw = level_dim(t->width, level), lh = level_dim(t->height, level);
    if ((x & 3) || (y & 3) || ((w & 3) && x + w != lw) || ((h & 3) && y + h != lh))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (imageSize != compressed_size(format, w, h))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!data || w == 0 || h == 0)
        return;
    LevelMap m;
    lock_level(t->tex, t->target, face, level, m, false);
    GLsizei bw = (lw + 3) / 4, sbw = (w + 3) / 4, sbh = (h + 3) / 4;
    for (GLsizei r = 0; r < sbh; r++)
        memcpy(m.bits + ((size_t)(y / 4 + r) * bw + x / 4) * t->blockBytes,
               (const uint8_t *)data + (size_t)r * sbw * t->blockBytes, (size_t)sbw * t->blockBytes);
    unlock_level(t->tex, t->target, face, level);
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glGenTextures(GLsizei n, GLuint *textures)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    // Names only; the texture object is made when the name is first bound.
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = names_gen(c->texNames);
        if (!name)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        textures[i] = name;
    }
}

void APIENTRY glDeleteTextures(GLsizei n, const GLuint *textures)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = textures[i];
        if (name == 0)
            continue;
        Texture *t = (Texture *)objmap_remove(c->texObjects, name);
        names_free(c->texNames, name);
        if (!t)
            continue;
        for (int u = 0; u < kMaxUnits; u++) {
            for (int ti = 0; ti < TEX_TARGETS; ti++) {
                if (c->unit[u].bound[ti] == t) {
                    c->unit[u].bound[ti] = &c->defaultTex[ti];
                    c->dirty |= DIRTY_TEXTURES;
                }
            }
        }
        if (fbo_texture_deleted(t))
            continue;                   // kept for an unbound framebuffer object
        texture_destroy(t);
    }
}

} // extern "C"

namespace xgl {
void texture_destroy(Texture *t)
{
    free_all_detached(t);
    border_free_all(t);
    release_storage(t);
    palette_release(t->pal);
    free(t);
}
} // namespace xgl

extern "C" {

void APIENTRY glBindTexture(GLenum target, GLuint texture)
{
    CHECK_NOT_IN_BEGIN();
    int ti = target_index(target);
    if (ti < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    Texture *t;
    if (texture == 0) {
        t = &c->defaultTex[ti];
    } else {
        t = lookup_texture(texture);
        if (!t) {
            t = create_texture(texture);
            if (!t)
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
        if (t->target && t->target != target)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        if (!t->target) {
            t->target = target;
            target_defaults(t);
        }
    }
    if (c->unit[c->activeUnit].bound[ti] != t) {
        c->unit[c->activeUnit].bound[ti] = t;
        c->dirty |= DIRTY_TEXBIND;       // flush_texture_bindings, or a full flush
    }
}

GLboolean APIENTRY glIsTexture(GLuint texture)
{
    if (texture == 0)
        return GL_FALSE;
    Texture *t = lookup_texture(texture);
    return (t && t->target) ? GL_TRUE : GL_FALSE;
}

GLboolean APIENTRY glAreTexturesResident(GLsizei n, const GLuint *textures, GLboolean *residences)
{
    // Unified memory: every texture is always resident.
    if (n < 0) {
        set_error(GL_INVALID_VALUE);
        return GL_FALSE;
    }
    for (GLsizei i = 0; i < n; i++)
        if (!lookup_texture(textures[i])) {
            set_error(GL_INVALID_VALUE);
            return GL_FALSE;
        }
    (void)residences;
    return GL_TRUE;
}

void APIENTRY glPrioritizeTextures(GLsizei n, const GLuint *textures, const GLclampf *priorities)
{
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++) {
        Texture *t = lookup_texture(textures[i]);
        if (t)
            t->priority = clampf(priorities[i], 0.0f, 1.0f);
    }
}

void APIENTRY glActiveTexture(GLenum texture)
{
    CHECK_NOT_IN_BEGIN();
    int u = (int)texture - (int)GL_TEXTURE0;
    if (u < 0 || u >= kMaxUnits)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->activeUnit = u;
}

void APIENTRY glActiveTextureARB(GLenum texture) { glActiveTexture(texture); }

// Images -----------------------------------------------------------------------

void APIENTRY glTexImage1D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                           GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
    tex_image(target, 1, level, internalformat, width, 1, 1, border, format, type, pixels);
}

void APIENTRY glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                           GLsizei height, GLint border, GLenum format, GLenum type,
                           const GLvoid *pixels)
{
    tex_image(target, 2, level, internalformat, width, height, 1, border, format, type, pixels);
}

void APIENTRY glTexImage3D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                           GLsizei height, GLsizei depth, GLint border, GLenum format,
                           GLenum type, const GLvoid *pixels)
{
    tex_image(target, 3, level, internalformat, width, height, depth, border, format, type, pixels);
}

void APIENTRY glTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width,
                              GLenum format, GLenum type, const GLvoid *pixels)
{
    tex_sub_image(target, 1, level, xoffset, 0, 0, width, 1, 1, format, type, pixels);
}

void APIENTRY glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                              GLsizei width, GLsizei height, GLenum format, GLenum type,
                              const GLvoid *pixels)
{
    tex_sub_image(target, 2, level, xoffset, yoffset, 0, width, height, 1, format, type, pixels);
}

void APIENTRY glTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                              GLint zoffset, GLsizei width, GLsizei height, GLsizei depth,
                              GLenum format, GLenum type, const GLvoid *pixels)
{
    tex_sub_image(target, 3, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}

void APIENTRY glCopyTexImage1D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y,
                               GLsizei width, GLint border)
{
    copy_tex_image(target, 1, level, internalformat, x, y, width, 1, border);
}

void APIENTRY glCopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y,
                               GLsizei width, GLsizei height, GLint border)
{
    copy_tex_image(target, 2, level, internalformat, x, y, width, height, border);
}

void APIENTRY glCopyTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLint x, GLint y,
                                  GLsizei width)
{
    copy_tex_sub_image(target, 1, level, xoffset, 0, 0, x, y, width, 1);
}

void APIENTRY glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                  GLint x, GLint y, GLsizei width, GLsizei height)
{
    copy_tex_sub_image(target, 2, level, xoffset, yoffset, 0, x, y, width, height);
}

// xgl.h: glCopyTexSubImage2D with scaling, by the GPU only.
void xglCopyTexSubImage2DScaled(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei texWidth,
                                GLsizei texHeight, GLint x, GLint y, GLsizei width, GLsizei height, GLenum filter)
{
    CHECK_NOT_IN_BEGIN();
    CHECK_FRAMEBUFFER_COMPLETE();
    if ((target != GL_TEXTURE_2D && target != GL_TEXTURE_RECTANGLE_ARB && !is_cube_face(target)) ||
        (filter != GL_NEAREST && filter != GL_LINEAR))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (level < 0 || level >= kMaxTextureLevels)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!t || !t->tex || !(t->definedLevels[face] & (1u << level)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (xoffset < 0 || yoffset < 0 || texWidth < 0 || texHeight < 0 || width < 0 || height < 0 ||
        xoffset + texWidth > level_dim(t->width, level) || yoffset + texHeight > level_dim(t->height, level))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!texWidth || !texHeight || !width || !height)
        return;
    if (!gpu_level_ok(t, level) || level_has_border(t, face, level))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    D3DSurface *dst = level_surface(t, face, level);
    bool ok = dst && gpu_copy_read_rect(dst, t->baseFormat == GL_RGB, xoffset, yoffset, texWidth, texHeight,
                                        filter == GL_LINEAR, x, y, width, height);
    if (dst)
        D3DResource_Release((D3DResource *)dst);
    if (!ok)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    t->contentGen++;
    texture_gpu_written(t);
}

void APIENTRY glCopyTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                  GLint zoffset, GLint x, GLint y, GLsizei width, GLsizei height)
{
    copy_tex_sub_image(target, 3, level, xoffset, yoffset, zoffset, x, y, width, height);
}

void APIENTRY glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                                     GLsizei width, GLsizei height, GLint border,
                                     GLsizei imageSize, const GLvoid *data)
{
    compressed_image(target, 2, level, internalformat, width, height, border, imageSize, data);
}

void APIENTRY glCompressedTexImage1D(GLenum target, GLint level, GLenum internalformat,
                                     GLsizei width, GLint border, GLsizei imageSize,
                                     const GLvoid *data)
{
    (void)target; (void)level; (void)internalformat; (void)width; (void)border; (void)imageSize;
    (void)data;
    CHECK_NOT_IN_BEGIN();
    set_error(GL_INVALID_ENUM);   // S3TC has no 1D form
}

void APIENTRY glCompressedTexImage3D(GLenum target, GLint level, GLenum internalformat,
                                     GLsizei width, GLsizei height, GLsizei depth, GLint border,
                                     GLsizei imageSize, const GLvoid *data)
{
    (void)target; (void)level; (void)internalformat; (void)width; (void)height; (void)depth;
    (void)border; (void)imageSize; (void)data;
    CHECK_NOT_IN_BEGIN();
    set_error(GL_INVALID_ENUM);   // S3TC has no 3D form on the NV2A
}

void APIENTRY glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                        GLsizei width, GLsizei height, GLenum format,
                                        GLsizei imageSize, const GLvoid *data)
{
    compressed_sub_image(target, level, xoffset, yoffset, width, height, format, imageSize, data);
}

void APIENTRY glCompressedTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width,
                                        GLenum format, GLsizei imageSize, const GLvoid *data)
{
    (void)target; (void)level; (void)xoffset; (void)width; (void)format; (void)imageSize; (void)data;
    CHECK_NOT_IN_BEGIN();
    set_error(GL_INVALID_ENUM);
}

void APIENTRY glCompressedTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                        GLint zoffset, GLsizei width, GLsizei height, GLsizei depth,
                                        GLenum format, GLsizei imageSize, const GLvoid *data)
{
    (void)target; (void)level; (void)xoffset; (void)yoffset; (void)zoffset; (void)width;
    (void)height; (void)depth; (void)format; (void)imageSize; (void)data;
    CHECK_NOT_IN_BEGIN();
    set_error(GL_INVALID_ENUM);
}

void APIENTRY glGetCompressedTexImage(GLenum target, GLint level, GLvoid *img)
{
    CHECK_NOT_IN_BEGIN();
    if (!image_target_ok(target, 2, true) && target != GL_TEXTURE_1D && target != GL_TEXTURE_3D)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    if (level < 0 || level >= kMaxTextureLevels)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!t->tex || !compressed(t) || !(t->definedLevels[face] & (1u << level)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    gpu_idle();
    LevelMap m;
    lock_level(t->tex, t->target, face, level, m, true);
    memcpy(img, m.bits, level_bytes(t, level));
    unlock_level(t->tex, t->target, face, level);
}

void APIENTRY glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_TEXTURE_1D && target != GL_TEXTURE_2D && target != GL_TEXTURE_3D &&
        target != GL_TEXTURE_RECTANGLE_ARB && !is_cube_face(target))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    if (level < 0 || level >= kMaxTextureLevels || (target == GL_TEXTURE_RECTANGLE_ARB && level != 0))
        GL_ERROR_RETURN(GL_INVALID_VALUE);   // ARB_texture_rectangle 6.1.4: level 0 only
    // (COLOR_INDEX passes the index formats' check; paletted textures only, below.)
    GLenum err = nv_pixel_format(format) ? nv_format_type_check(format, type)
                                         : pixel_format_type_check(format, type, true, format == GL_COLOR_INDEX);
    if (err)
        GL_ERROR_RETURN(err);
    if (format == GL_STENCIL_INDEX)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    // EXT_paletted_texture 6.1.4: COLOR_INDEX returns a paletted texture's
    // indices; for other textures it is INVALID_ENUM.
    if (format == GL_COLOR_INDEX && !(t->tex && is_index(t)))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    // An image kept aside (DetachedImage) reads from its own texels.
    Texture as;
    const DetachedImage *det = nullptr;
    if (!(t->tex && (t->definedLevels[face] & (1u << level)))) {
        det = find_detached(t, face, level);
        if (!det)
            return;
        as = texture_as(t, det->sf, det->internalFormat);
        t = &as;
    }
    if (nv_format_compatible(t->nvBase, format))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (!pixels)
        return;
    if ((format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL_EXT) != is_depth(t) ||
        (format == GL_DEPTH_STENCIL_EXT && !ds_internal(t->internalFormat)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    GLsizei w = det ? det->w : level_dim(t->width, level), h = det ? det->h : level_dim(t->height, level);
    GLsizei d = det ? det->d : t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
    uint8_t *lin;
    if (det) {
        size_t bytes = (size_t)w * h * d * (det->sf.blockBytes ? 4 : det->sf.bpp);
        lin = (uint8_t *)malloc(bytes);
        if (lin)
            memcpy(lin, det->texels, bytes);
    } else {
        lin = read_level_linear(t, face, level);
    }
    if (!lin)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    Context *c = g_ctx;
    PixelStore ps = pack_store();
    GLsizei rowBytes = pixel_row_bytes(w, format, type, ps.alignment, ps.rowLength);
    GLsizei imageRows = c->packImageHeight > 0 ? c->packImageHeight : h;
    GLfloat *row = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)w);
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * 4);
    if (!row || !rgba) {
        free(row); free(rgba); free(lin);
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    for (GLsizei k = 0; k < d; k++) {
        uint8_t *image = (uint8_t *)pixels +
                         (size_t)(t->target == GL_TEXTURE_3D ? c->packSkipImages + k : 0) * rowBytes * imageRows;
        for (GLsizei y = 0; y < h; y++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(image, w, y, format, type, ps, &bit);
            size_t first = ((size_t)k * h + y) * w;
            if (is_depth(t) && format == GL_DEPTH_STENCIL_EXT) {
                pack_24_8_row((const uint32_t *)(lin + first * 4), w, ps, dst);
                continue;
            }
            if (is_depth(t)) {
                decode_depth(lin + first * t->bpp, (size_t)w, t->fmt, row);
                pack_depth_row(row, w, type, ps, dst);
                continue;
            }
            if (nv_texels(t)) {
                nv_decode(t, lin + first * t->bpp, (size_t)w, row);
                if (t->nvBase) {
                    nv_pack_row(row, w, format, type, ps, dst);
                    continue;
                }
                transfer_rgba(row, w);
                pack_rgba_row(row, w, format, type, ps, dst, false);
                continue;
            }
            if (format == GL_COLOR_INDEX) {
                GLuint *idx = (GLuint *)row;           // 4 * w floats of room
                for (GLsizei i = 0; i < w; i++)
                    idx[i] = lin[first + (size_t)i];   // P8: one byte a texel
                pack_stencil_row(idx, bit, w, type, ps, dst);
                continue;
            }
            if (compressed(t))
                memcpy(rgba, lin + first * 4, (size_t)w * 4);
            else
                decode_rgba(t, lin + first * t->bpp, (size_t)w, rgba);
            for (GLsizei i = 0; i < w * 4; i++)
                row[i] = rgba[i] * (1.0f / 255.0f);
            // A texture's luminance is its R (the texture image has no
            // separate G and B to sum).
            transfer_rgba(row, w);
            pack_rgba_row(row, w, format, type, ps, dst, false);
        }
    }
    free(row);
    free(rgba);
    free(lin);
}

// Parameters -------------------------------------------------------------------

static bool wrap_ok(GLenum e)
{
    return e == GL_REPEAT || e == GL_CLAMP || e == GL_CLAMP_TO_EDGE ||
           e == GL_CLAMP_TO_BORDER || e == GL_MIRRORED_REPEAT;
}

static void tex_parameter(GLenum target, GLenum pname, const GLfloat *p)
{
    CHECK_NOT_IN_BEGIN();
    if (target_index(target) < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    GLenum e = (GLenum)p[0];
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
        if (e != GL_NEAREST && e != GL_LINEAR && e != GL_NEAREST_MIPMAP_NEAREST &&
            e != GL_LINEAR_MIPMAP_NEAREST && e != GL_NEAREST_MIPMAP_LINEAR &&
            e != GL_LINEAR_MIPMAP_LINEAR)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if (is_rect(target) && e != GL_NEAREST && e != GL_LINEAR)
            GL_ERROR_RETURN(GL_INVALID_ENUM);     // rectangles have one level
        t->minFilter = e;
        break;
    case GL_TEXTURE_MAG_FILTER:
        if (e != GL_NEAREST && e != GL_LINEAR)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        t->magFilter = e;
        break;
    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T:
    case GL_TEXTURE_WRAP_R:
        if (!wrap_ok(e))
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if (is_rect(target) && (e == GL_REPEAT || e == GL_MIRRORED_REPEAT))
            GL_ERROR_RETURN(GL_INVALID_ENUM);     // linear textures only clamp
        if (pname == GL_TEXTURE_WRAP_S) t->wrapS = e;
        else if (pname == GL_TEXTURE_WRAP_T) t->wrapT = e;
        else t->wrapR = e;
        break;
    case GL_TEXTURE_BORDER_COLOR:
        for (int i = 0; i < 4; i++)
            t->borderColor[i] = clampf(p[i], 0.0f, 1.0f);
        break;
    case GL_TEXTURE_BORDER_VALUES_NV:            // the border colour, unclamped
        memcpy(t->borderColor, p, sizeof(t->borderColor));
        break;
    case GL_TEXTURE_PRIORITY:
        t->priority = clampf(p[0], 0.0f, 1.0f);
        return;
    case GL_TEXTURE_MIN_LOD: t->minLod = p[0]; break;
    case GL_TEXTURE_MAX_LOD: t->maxLod = p[0]; break;
    case GL_TEXTURE_BASE_LEVEL:
        if (p[0] < 0.0f)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        if (is_rect(target) && p[0] != 0.0f)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);   // level 0 only: the extension says ENUM in 3.8.4 and
                                                     // VALUE in its errors; GL 3.1+ (and piglit) OPERATION
        t->baseLevel = (GLint)p[0];
        break;
    case GL_TEXTURE_MAX_LEVEL:
        if (p[0] < 0.0f)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        t->maxLevel = (GLint)p[0];
        break;
    case GL_TEXTURE_LOD_BIAS: t->lodBias = p[0]; break;
    case GL_GENERATE_MIPMAP: t->generateMipmap = p[0] != 0.0f; return;
    case GL_TEXTURE_MAX_ANISOTROPY_EXT:
        if (p[0] < 1.0f)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        t->maxAnisotropy = p[0];
        break;
    case GL_TEXTURE_COMPARE_MODE:
        if (e != GL_NONE && e != GL_COMPARE_R_TO_TEXTURE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        t->compareMode = e;
        break;
    case GL_TEXTURE_COMPARE_FUNC:
        if (e < GL_NEVER || e > GL_ALWAYS)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        t->compareFunc = e;
        break;
    case GL_DEPTH_TEXTURE_MODE:
        if (e != GL_LUMINANCE && e != GL_INTENSITY && e != GL_ALPHA)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        t->depthMode = e;
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    g_ctx->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glTexParameterf(GLenum target, GLenum pname, GLfloat param)
{
    GLfloat f[4] = { param, 0, 0, 0 };
    tex_parameter(target, pname, f);
}

void APIENTRY glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    GLfloat f[4] = { (GLfloat)param, 0, 0, 0 };
    tex_parameter(target, pname, f);
}

void APIENTRY glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
    tex_parameter(target, pname, params);
}

void APIENTRY glTexParameteriv(GLenum target, GLenum pname, const GLint *params)
{
    GLfloat f[4];
    if (pname == GL_TEXTURE_BORDER_COLOR) {
        for (int i = 0; i < 4; i++)
            f[i] = (GLfloat)((2.0 * params[i] + 1.0) / 4294967295.0);
    } else if (pname == GL_TEXTURE_BORDER_VALUES_NV) {
        for (int i = 0; i < 4; i++)
            f[i] = (GLfloat)params[i];
    } else {
        f[0] = (GLfloat)params[0];
    }
    tex_parameter(target, pname, f);
}

void APIENTRY glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    if (target_index(target) < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Texture *t = bound_texture(target);
    if (!t)
        return;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: params[0] = (GLfloat)t->minFilter; break;
    case GL_TEXTURE_MAG_FILTER: params[0] = (GLfloat)t->magFilter; break;
    case GL_TEXTURE_WRAP_S:     params[0] = (GLfloat)t->wrapS; break;
    case GL_TEXTURE_WRAP_T:     params[0] = (GLfloat)t->wrapT; break;
    case GL_TEXTURE_WRAP_R:     params[0] = (GLfloat)t->wrapR; break;
    case GL_TEXTURE_BORDER_COLOR:
        for (int i = 0; i < 4; i++)
            params[i] = clampf(t->borderColor[i], 0.0f, 1.0f);
        break;
    case GL_TEXTURE_BORDER_VALUES_NV: memcpy(params, t->borderColor, sizeof(t->borderColor)); break;
    case GL_TEXTURE_PRIORITY:   params[0] = t->priority; break;
    case GL_TEXTURE_RESIDENT:   params[0] = 1.0f; break;
    case GL_TEXTURE_MIN_LOD:    params[0] = t->minLod; break;
    case GL_TEXTURE_MAX_LOD:    params[0] = t->maxLod; break;
    case GL_TEXTURE_BASE_LEVEL: params[0] = (GLfloat)t->baseLevel; break;
    case GL_TEXTURE_MAX_LEVEL:  params[0] = (GLfloat)t->maxLevel; break;
    case GL_TEXTURE_LOD_BIAS:   params[0] = t->lodBias; break;
    case GL_GENERATE_MIPMAP:    params[0] = t->generateMipmap ? 1.0f : 0.0f; break;
    case GL_TEXTURE_MAX_ANISOTROPY_EXT: params[0] = t->maxAnisotropy; break;
    case GL_TEXTURE_COMPARE_MODE: params[0] = (GLfloat)t->compareMode; break;
    case GL_TEXTURE_COMPARE_FUNC: params[0] = (GLfloat)t->compareFunc; break;
    case GL_DEPTH_TEXTURE_MODE: params[0] = (GLfloat)t->depthMode; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetTexParameteriv(GLenum target, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetTexParameterfv(target, pname, f);
    if (pname == GL_TEXTURE_BORDER_COLOR) {
        for (int i = 0; i < 4; i++)
            params[i] = (GLint)(f[i] * 2147483647.0);
    } else if (pname == GL_TEXTURE_BORDER_VALUES_NV) {
        for (int i = 0; i < 4; i++)
            params[i] = (GLint)f[i];
    } else if (pname == GL_TEXTURE_PRIORITY) {
        params[0] = (GLint)(f[0] * 2147483647.0);
    } else {
        params[0] = (GLint)f[0];
    }
}

void APIENTRY glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (level < 0 || level >= kMaxTextureLevels)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLsizei w = 0, h = 0, d = 0;
    GLint ifmt = 1, border = 0;
    StorageFormat sf = { 0, D3DFMT_UNKNOWN, 0, 0 };
    bool have = false;
    int pi = proxy_index(target);
    if (pi >= 0) {
        w = s_proxy[pi][level].width;
        h = s_proxy[pi][level].height;
        d = s_proxy[pi][level].depth;
        ifmt = w ? s_proxy[pi][level].internalFormat : 1;
        have = w && choose_format(ifmt, sf);
    } else {
        if (target != GL_TEXTURE_1D && target != GL_TEXTURE_2D && target != GL_TEXTURE_3D &&
            target != GL_TEXTURE_RECTANGLE_ARB && !is_cube_face(target))
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        Texture *t = bound_texture(target);
        if (!t)
            return;
        int face = is_cube_face(target) ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
        if (t->tex && (t->definedLevels[face] & (1u << level))) {
            w = level_dim(t->width, level);
            h = level_dim(t->height, level);
            d = t->target == GL_TEXTURE_3D ? level_dim(t->depth, level) : 1;
            ifmt = t->internalFormat;
            sf = { t->baseFormat, t->fmt, t->bpp, t->blockBytes, t->signMask, t->nvBase };
            have = true;
            if (level_has_border(t, face, level)) {
                ShellDims sd = shell_dims(t, level);
                w += 2 * sd.bx; h += 2 * sd.by; d += 2 * sd.bz;
                border = 1;
            }
        } else if (const DetachedImage *e = find_detached(t, face, level)) {
            w = e->w; h = e->h; d = e->d;
            ifmt = e->internalFormat;
            sf = e->sf;
            have = true;
        }
    }
    // ARB_texture_compression 3.8.1: a generic compressed format is replaced
    // by the specific one the GL chose, or by its base format when the image
    // is not compressed (libgl never compresses generic formats); a specific
    // S3TC format stored uncompressed (NPOT sides, a border) also reads as
    // its base format.
    if (have) {
        bool generic = ifmt == GL_COMPRESSED_ALPHA || ifmt == GL_COMPRESSED_LUMINANCE ||
                       ifmt == GL_COMPRESSED_LUMINANCE_ALPHA || ifmt == GL_COMPRESSED_INTENSITY ||
                       ifmt == GL_COMPRESSED_RGB || ifmt == GL_COMPRESSED_RGBA;
        bool s3tc = ifmt == GL_COMPRESSED_RGB_S3TC_DXT1_EXT || ifmt == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ||
                    ifmt == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT || ifmt == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
        if ((generic || s3tc) && !sf.blockBytes)
            ifmt = (GLint)sf.base;
        else if (generic)
            ifmt = sf.fmt == D3DFMT_DXT1 ? (sf.base == GL_RGB ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT
                                                              : GL_COMPRESSED_RGBA_S3TC_DXT1_EXT)
                 : sf.fmt == D3DFMT_DXT3 ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    }
    int r = 0, g = 0, b = 0, a = 0, l = 0, in = 0, dep = 0;
    if (have) {
        switch (sf.fmt) {
        case D3DFMT_R5G6B5: r = 5; g = 6; b = 5; break;
        case D3DFMT_A1R5G5B5: r = g = b = 5; a = 1; break;
        case D3DFMT_A4R4G4B4: r = g = b = a = 4; break;
        case D3DFMT_D16: dep = 16; break;
        case D3DFMT_D24S8: dep = 24; break;
        default:
            switch (sf.base) {
            case GL_ALPHA: a = 8; break;
            case GL_LUMINANCE: l = 8; break;
            case GL_LUMINANCE_ALPHA: l = 8; a = 8; break;
            case GL_INTENSITY: in = 8; break;
            case GL_RGB: r = g = b = 8; break;
            case GL_RGBA: r = g = b = a = 8; break;
            }
        }
        if (sf.blockBytes) {
            r = g = b = 5;   // S3TC endpoints are 565
            a = sf.base == GL_RGBA ? (sf.fmt == D3DFMT_DXT1 ? 1 : (sf.fmt == D3DFMT_DXT3 ? 4 : 8)) : 0;
        }
    }
    switch (pname) {
    case GL_TEXTURE_WIDTH:  params[0] = w; break;
    case GL_TEXTURE_HEIGHT: params[0] = h; break;
    case GL_TEXTURE_DEPTH:  params[0] = d; break;
    case GL_TEXTURE_BORDER: params[0] = border; break;
    case GL_TEXTURE_HI_SIZE_NV: case GL_TEXTURE_LO_SIZE_NV:
        params[0] = have && sf.nv && (sf.nv == GL_HILO_NV || sf.nv == GL_SIGNED_HILO_NV) ? 16 : 0; break;
    case GL_TEXTURE_DS_SIZE_NV: case GL_TEXTURE_DT_SIZE_NV:
        params[0] = have && sf.nv && sf.nv != GL_HILO_NV && sf.nv != GL_SIGNED_HILO_NV ? 8 : 0; break;
    case GL_TEXTURE_MAG_SIZE_NV:
        params[0] = have && (sf.nv == GL_DSDT_MAG_NV || sf.nv == GL_DSDT_MAG_INTENSITY_NV) ? 8 : 0; break;
    case GL_TEXTURE_INTERNAL_FORMAT: params[0] = have ? ifmt : 1; break;
    case GL_TEXTURE_RED_SIZE: params[0] = r; break;
    case GL_TEXTURE_GREEN_SIZE: params[0] = g; break;
    case GL_TEXTURE_BLUE_SIZE: params[0] = b; break;
    case GL_TEXTURE_ALPHA_SIZE: params[0] = a; break;
    case GL_TEXTURE_LUMINANCE_SIZE: params[0] = l; break;
    case GL_TEXTURE_INTENSITY_SIZE: params[0] = in; break;
    case GL_TEXTURE_DEPTH_SIZE: params[0] = dep; break;
    case GL_TEXTURE_STENCIL_SIZE_EXT:   // EXT_packed_depth_stencil: D24S8 storage
        params[0] = have && (ifmt == GL_DEPTH_STENCIL_EXT || ifmt == GL_DEPTH24_STENCIL8_EXT) ? 8 : 0; break;
    case GL_TEXTURE_INDEX_SIZE_EXT: params[0] = have && sf.base == GL_COLOR_INDEX ? 8 : 0; break;
    case GL_TEXTURE_COMPRESSED: params[0] = have && sf.blockBytes ? GL_TRUE : GL_FALSE; break;
    case GL_TEXTURE_COMPRESSED_IMAGE_SIZE:
        if (!have || !sf.blockBytes || pi >= 0)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);   // uncompressed, or a proxy (ARB_texture_compression)
        params[0] = (GLint)(((w + 3) / 4) * ((h + 3) / 4) * (GLsizei)sf.blockBytes);
        break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetTexLevelParameterfv(GLenum target, GLint level, GLenum pname, GLfloat *params)
{
    GLint i = 0;
    glGetTexLevelParameteriv(target, level, pname, &i);
    params[0] = (GLfloat)i;
}

// Texture environment ------------------------------------------------------------

// glTexEnv(GL_TEXTURE_SHADER_NV, ...) for unit `u`.
static void shader_env(TexUnit &tu, int u, GLenum pname, const GLfloat *p)
{
    GLenum v = (GLenum)p[0];
    switch (pname) {
    case GL_SHADER_OPERATION_NV: {
        switch (v) {
        case GL_NONE: case GL_TEXTURE_1D: case GL_TEXTURE_2D: case GL_TEXTURE_RECTANGLE_NV:
        case GL_TEXTURE_3D: case GL_TEXTURE_CUBE_MAP: case GL_PASS_THROUGH_NV: case GL_CULL_FRAGMENT_NV:
        case GL_OFFSET_TEXTURE_2D_NV: case GL_OFFSET_TEXTURE_2D_SCALE_NV: case GL_OFFSET_TEXTURE_RECTANGLE_NV:
        case GL_OFFSET_TEXTURE_RECTANGLE_SCALE_NV: case GL_DEPENDENT_AR_TEXTURE_2D_NV:
        case GL_DEPENDENT_GB_TEXTURE_2D_NV: case GL_DOT_PRODUCT_NV: case GL_DOT_PRODUCT_DEPTH_REPLACE_NV:
        case GL_DOT_PRODUCT_TEXTURE_2D_NV: case GL_DOT_PRODUCT_TEXTURE_RECTANGLE_NV:
        case GL_DOT_PRODUCT_TEXTURE_CUBE_MAP_NV: case GL_DOT_PRODUCT_TEXTURE_3D_NV:
        case GL_DOT_PRODUCT_DIFFUSE_CUBE_MAP_NV: case GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV:
        case GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV:
            break;
        default:
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        }
        // Which units each operation can run on (the NV2A's stages).
        bool dependent = v == GL_OFFSET_TEXTURE_2D_NV || v == GL_OFFSET_TEXTURE_2D_SCALE_NV ||
                         v == GL_OFFSET_TEXTURE_RECTANGLE_NV || v == GL_OFFSET_TEXTURE_RECTANGLE_SCALE_NV ||
                         v == GL_DEPENDENT_AR_TEXTURE_2D_NV || v == GL_DEPENDENT_GB_TEXTURE_2D_NV;
        bool dot = (v >= GL_DOT_PRODUCT_NV && v <= GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV) ||
                   v == GL_DOT_PRODUCT_TEXTURE_RECTANGLE_NV;
        bool bad = (u == 0 && (dependent || dot)) ||
                   (u == 1 && dot && v != GL_DOT_PRODUCT_NV) ||
                   (u == 2 && (v == GL_DOT_PRODUCT_TEXTURE_CUBE_MAP_NV || v == GL_DOT_PRODUCT_TEXTURE_3D_NV ||
                               v == GL_DOT_PRODUCT_REFLECT_CUBE_MAP_NV ||
                               v == GL_DOT_PRODUCT_CONST_EYE_REFLECT_CUBE_MAP_NV)) ||
                   (u == kMaxUnits - 1 && (v == GL_DOT_PRODUCT_NV || v == GL_DOT_PRODUCT_DIFFUSE_CUBE_MAP_NV));
        if (bad)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        tu.shaderOp = v;
        break;
    }
    case GL_CULL_MODES_NV:
        for (int k = 0; k < 4; k++)
            if ((GLenum)p[k] != GL_LESS && (GLenum)p[k] != GL_GEQUAL)
                GL_ERROR_RETURN(GL_INVALID_ENUM);
        for (int k = 0; k < 4; k++)
            tu.cullModes[k] = (GLenum)p[k];
        break;
    case GL_RGBA_UNSIGNED_DOT_PRODUCT_MAPPING_NV:
        if (v != GL_UNSIGNED_IDENTITY_NV && v != GL_EXPAND_NORMAL_NV)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        tu.dotMapping = v;
        break;
    case GL_PREVIOUS_TEXTURE_INPUT_NV:
        if (v < GL_TEXTURE0 || v >= GL_TEXTURE0 + (GLenum)kMaxUnits)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if ((int)(v - GL_TEXTURE0) >= u)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        tu.prevInput = v;
        break;
    case GL_OFFSET_TEXTURE_MATRIX_NV:
        memcpy(tu.offsetMatrix, p, 4 * sizeof(GLfloat));
        break;
    case GL_OFFSET_TEXTURE_SCALE_NV:
        tu.offsetScale = p[0];
        break;
    case GL_OFFSET_TEXTURE_BIAS_NV:
        tu.offsetBias = p[0];
        break;
    case GL_CONST_EYE_NV:
        memcpy(tu.constEye, p, 3 * sizeof(GLfloat));
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    g_ctx->dirty |= DIRTY_TEXTURES;
}

static void tex_env(GLenum target, GLenum pname, const GLfloat *p)
{
    CHECK_NOT_IN_BEGIN();
    TexUnit &tu = g_ctx->unit[g_ctx->activeUnit];
    if (target == GL_TEXTURE_FILTER_CONTROL) {
        if (pname != GL_TEXTURE_LOD_BIAS)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        tu.lodBias = p[0];
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    if (target == GL_POINT_SPRITE) {
        if (pname != GL_COORD_REPLACE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        point_sprite_coord_replace(g_ctx->activeUnit, p[0] != 0.0f);
        return;
    }
    if (target == GL_TEXTURE_SHADER_NV) {
        shader_env(tu, g_ctx->activeUnit, pname, p);
        return;
    }
    if (target != GL_TEXTURE_ENV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum v = (GLenum)p[0];
    // Setting what is set already leaves the stages as they are.
    bool changed = false;
    auto set = [&changed](GLenum &to, GLenum value) {
        changed = to != value;
        to = value;
    };
    switch (pname) {
    case GL_TEXTURE_ENV_MODE:
        if (v != GL_MODULATE && v != GL_DECAL && v != GL_BLEND && v != GL_REPLACE &&
            v != GL_ADD && v != GL_COMBINE && v != GL_NONE && v != GL_COMBINE4_NV)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        set(tu.envMode, v);
        break;
    case GL_TEXTURE_ENV_COLOR:
        for (int i = 0; i < 4; i++) {
            GLfloat f = clampf(p[i], 0.0f, 1.0f);
            changed = changed || !(tu.envColor[i] == f);
            tu.envColor[i] = f;
        }
        break;
    case GL_COMBINE_RGB:
    case GL_COMBINE_ALPHA: {
        bool ok = v == GL_REPLACE || v == GL_MODULATE || v == GL_ADD || v == GL_ADD_SIGNED ||
                  v == GL_INTERPOLATE || v == GL_SUBTRACT;
        if (pname == GL_COMBINE_RGB)
            ok = ok || v == GL_DOT3_RGB || v == GL_DOT3_RGBA || v == GL_DOT3_RGB_EXT || v == GL_DOT3_RGBA_EXT;
        if (!ok)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        set(pname == GL_COMBINE_RGB ? tu.combineRGB : tu.combineAlpha, v);
        break;
    }
    case GL_SOURCE0_RGB: case GL_SOURCE1_RGB: case GL_SOURCE2_RGB: case GL_SOURCE3_RGB_NV:
    case GL_SOURCE0_ALPHA: case GL_SOURCE1_ALPHA: case GL_SOURCE2_ALPHA: case GL_SOURCE3_ALPHA_NV: {
        // GL_TEXTUREn (ARB_texture_env_crossbar, core in 1.4) is accepted too,
        // GL_ZERO for GL_NV_texture_env_combine4.
        bool ok = v == GL_TEXTURE || v == GL_CONSTANT || v == GL_PRIMARY_COLOR || v == GL_ZERO ||
                  v == GL_PREVIOUS || (v >= GL_TEXTURE0 && v < GL_TEXTURE0 + kMaxUnits);
        if (!ok)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        if (pname <= GL_SOURCE3_RGB_NV)
            set(tu.combineSrcRGB[pname - GL_SOURCE0_RGB], v);
        else
            set(tu.combineSrcAlpha[pname - GL_SOURCE0_ALPHA], v);
        break;
    }
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB: case GL_OPERAND3_RGB_NV:
        if (v != GL_SRC_COLOR && v != GL_ONE_MINUS_SRC_COLOR &&
            v != GL_SRC_ALPHA && v != GL_ONE_MINUS_SRC_ALPHA)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        set(tu.combineOpRGB[pname - GL_OPERAND0_RGB], v);
        break;
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA: case GL_OPERAND3_ALPHA_NV:
        if (v != GL_SRC_ALPHA && v != GL_ONE_MINUS_SRC_ALPHA)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        set(tu.combineOpAlpha[pname - GL_OPERAND0_ALPHA], v);
        break;
    case GL_RGB_SCALE:
    case GL_ALPHA_SCALE:
        if (p[0] != 1.0f && p[0] != 2.0f && p[0] != 4.0f)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        {
            int &scale = pname == GL_RGB_SCALE ? tu.rgbScale : tu.alphaScale;
            changed = scale != (int)p[0];
            scale = (int)p[0];
        }
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    if (changed)
        g_ctx->dirty |= DIRTY_TEXTURES;
}

static bool env_vector(GLenum pname) { return pname == GL_TEXTURE_ENV_COLOR; }

void APIENTRY glTexEnvf(GLenum target, GLenum pname, GLfloat param)
{
    if (env_vector(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    tex_env(target, pname, &param);
}

void APIENTRY glTexEnvi(GLenum target, GLenum pname, GLint param)
{
    if (env_vector(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f = (GLfloat)param;
    tex_env(target, pname, &f);
}

void APIENTRY glTexEnvfv(GLenum target, GLenum pname, const GLfloat *params)
{
    tex_env(target, pname, params);
}

void APIENTRY glTexEnviv(GLenum target, GLenum pname, const GLint *params)
{
    GLfloat f[4];
    if (pname == GL_TEXTURE_ENV_COLOR) {
        for (int i = 0; i < 4; i++)
            f[i] = (GLfloat)((2.0 * params[i] + 1.0) / 4294967295.0);
    } else if (pname == GL_CULL_MODES_NV || pname == GL_OFFSET_TEXTURE_MATRIX_NV || pname == GL_CONST_EYE_NV) {
        for (int i = 0; i < (pname == GL_CONST_EYE_NV ? 3 : 4); i++)
            f[i] = (GLfloat)params[i];
    } else {
        f[0] = (GLfloat)params[0];
    }
    tex_env(target, pname, f);
}

void APIENTRY glGetTexEnvfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    TexUnit &tu = g_ctx->unit[g_ctx->activeUnit];
    if (target == GL_TEXTURE_FILTER_CONTROL) {
        if (pname != GL_TEXTURE_LOD_BIAS)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = tu.lodBias;
        return;
    }
    if (target == GL_POINT_SPRITE) {
        if (pname != GL_COORD_REPLACE)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        params[0] = point_sprite_coord_replace_get(g_ctx->activeUnit) ? 1.0f : 0.0f;
        return;
    }
    if (target == GL_TEXTURE_SHADER_NV) {
        switch (pname) {
        case GL_SHADER_OPERATION_NV: params[0] = (GLfloat)tu.shaderOp; break;
        case GL_CULL_MODES_NV:
            for (int k = 0; k < 4; k++)
                params[k] = (GLfloat)tu.cullModes[k];
            break;
        case GL_RGBA_UNSIGNED_DOT_PRODUCT_MAPPING_NV: params[0] = (GLfloat)tu.dotMapping; break;
        case GL_PREVIOUS_TEXTURE_INPUT_NV: params[0] = (GLfloat)tu.prevInput; break;
        case GL_OFFSET_TEXTURE_MATRIX_NV: memcpy(params, tu.offsetMatrix, sizeof(tu.offsetMatrix)); break;
        case GL_OFFSET_TEXTURE_SCALE_NV: params[0] = tu.offsetScale; break;
        case GL_OFFSET_TEXTURE_BIAS_NV: params[0] = tu.offsetBias; break;
        case GL_CONST_EYE_NV: memcpy(params, tu.constEye, sizeof(tu.constEye)); break;
        case GL_SHADER_CONSISTENT_NV: {
            TsStage st[kMaxUnits];
            shader_evaluate(st);
            params[0] = st[g_ctx->activeUnit].consistent ? 1.0f : 0.0f;
            break;
        }
        default: GL_ERROR_RETURN(GL_INVALID_ENUM);
        }
        return;
    }
    if (target != GL_TEXTURE_ENV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    switch (pname) {
    case GL_TEXTURE_ENV_MODE:  params[0] = (GLfloat)tu.envMode; break;
    case GL_TEXTURE_ENV_COLOR: memcpy(params, tu.envColor, sizeof(tu.envColor)); break;
    case GL_COMBINE_RGB:       params[0] = (GLfloat)tu.combineRGB; break;
    case GL_COMBINE_ALPHA:     params[0] = (GLfloat)tu.combineAlpha; break;
    case GL_SOURCE0_RGB: case GL_SOURCE1_RGB: case GL_SOURCE2_RGB: case GL_SOURCE3_RGB_NV:
        params[0] = (GLfloat)tu.combineSrcRGB[pname - GL_SOURCE0_RGB]; break;
    case GL_SOURCE0_ALPHA: case GL_SOURCE1_ALPHA: case GL_SOURCE2_ALPHA: case GL_SOURCE3_ALPHA_NV:
        params[0] = (GLfloat)tu.combineSrcAlpha[pname - GL_SOURCE0_ALPHA]; break;
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB: case GL_OPERAND3_RGB_NV:
        params[0] = (GLfloat)tu.combineOpRGB[pname - GL_OPERAND0_RGB]; break;
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA: case GL_OPERAND3_ALPHA_NV:
        params[0] = (GLfloat)tu.combineOpAlpha[pname - GL_OPERAND0_ALPHA]; break;
    case GL_RGB_SCALE:         params[0] = (GLfloat)tu.rgbScale; break;
    case GL_ALPHA_SCALE:       params[0] = (GLfloat)tu.alphaScale; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetTexEnviv(GLenum target, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    glGetTexEnvfv(target, pname, f);
    if (pname == GL_TEXTURE_ENV_COLOR) {
        for (int i = 0; i < 4; i++)
            params[i] = (GLint)(f[i] * 2147483647.0);
    } else if (target == GL_TEXTURE_SHADER_NV &&
               (pname == GL_CULL_MODES_NV || pname == GL_OFFSET_TEXTURE_MATRIX_NV || pname == GL_CONST_EYE_NV)) {
        int n = pname == GL_CONST_EYE_NV ? 3 : 4;
        for (int i = 0; i < n; i++)
            params[i] = (GLint)f[i];
    } else {
        params[0] = (GLint)f[0];
    }
}

} // extern "C"

// ---------------------------------------------------------------------------
// GL_EXT_paletted_texture, GL_EXT_shared_texture_palette, GL_EXT_color_subtable
// ---------------------------------------------------------------------------

namespace xgl {

static struct {
    GLsizei width;
    GLint internalFormat;
} s_proxyPalette[TEX_TARGETS];

// The colour table a target names (the bound texture's, or the shared
// one); proxy targets give nullptr and their index in `proxy`.
static Palette *palette_for(GLenum target, int &proxy)
{
    proxy = -1;
    switch (target) {
    case GL_PROXY_TEXTURE_1D: case GL_PROXY_TEXTURE_2D: case GL_PROXY_TEXTURE_3D:
    case GL_PROXY_TEXTURE_CUBE_MAP:
        proxy = proxy_index(target);
        return nullptr;
    case GL_TEXTURE_1D: case GL_TEXTURE_2D: case GL_TEXTURE_3D: case GL_TEXTURE_CUBE_MAP:
        return &g_ctx->unit[g_ctx->activeUnit].bound[target_index(target)]->pal;
    case GL_SHARED_TEXTURE_PALETTE_EXT:
        return &g_ctx->sharedPalette;
    }
    return nullptr;
}

// Table entries through GL's pixel pipeline, as the colours of the table's
// base format (L -> (L,L,L,1), A -> (0,0,0,A), ...).
static void table_entries(GLenum base, const GLfloat *f, GLsizei n, uint8_t *out)
{
    for (GLsizei i = 0; i < n; i++) {
        const GLfloat *p = f + 4 * i;
        GLfloat r = p[0], g = p[1], b = p[2], a = p[3];
        switch (base) {
        case GL_ALPHA:           r = g = b = 0.0f; break;
        case GL_LUMINANCE:       g = b = r; a = 1.0f; break;
        case GL_LUMINANCE_ALPHA: g = b = r; break;
        case GL_INTENSITY:       g = b = a = r; break;
        case GL_RGB:             a = 1.0f; break;
        default: break;
        }
        uint8_t *o = out + (size_t)i * 4;
        o[0] = (uint8_t)(clampf(r, 0, 1) * 255.0f + 0.5f);
        o[1] = (uint8_t)(clampf(g, 0, 1) * 255.0f + 0.5f);
        o[2] = (uint8_t)(clampf(b, 0, 1) * 255.0f + 0.5f);
        o[3] = (uint8_t)(clampf(a, 0, 1) * 255.0f + 0.5f);
    }
}

// GL masks an index with the table size: the table is repeated to 256
// entries, and the D3D palette updated.
static bool palette_upload(Palette &p)
{
    for (GLsizei i = p.width; i < 256; i++)
        memcpy(p.rgba + (size_t)i * 4, p.rgba + (size_t)(i & (p.width - 1)) * 4, 4);
    if (!p.pal) {
        p.pal = D3DDevice_CreatePalette2(D3DPALETTE_256);
        if (!p.pal)
            return false;
    } else {
        gpu_idle();                          // it may be in use
    }
    D3DCOLOR *pc = D3DPalette_Lock2(p.pal, D3DLOCK_NOOVERWRITE);
    for (int i = 0; i < 256; i++) {
        const uint8_t *o = p.rgba + (size_t)i * 4;
        pc[i] = ((D3DCOLOR)o[3] << 24) | ((D3DCOLOR)o[0] << 16) | ((D3DCOLOR)o[1] << 8) | o[2];
    }
    D3DPalette_Unlock(p.pal);
    g_ctx->dirty |= DIRTY_TEXTURES;
    return true;
}

static void sub_table(Palette &p, GLsizei start, GLsizei count, const GLfloat *f)
{
    table_entries(p.base, f, count, p.rgba + (size_t)start * 4);
    if (!palette_upload(p))
        set_error(GL_OUT_OF_MEMORY);
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glColorTableEXT(GLenum target, GLenum internalFormat, GLsizei width, GLenum format,
                              GLenum type, const GLvoid *table)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target)) {
        imaging_color_table(target, internalFormat, width, format, type, table);
        return;
    }
    int proxy;
    Palette *p = palette_for(target, proxy);
    if (!p && proxy < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    StorageFormat sf;
    if (!choose_format((GLint)internalFormat, sf) || sf.blockBytes ||
        sf.base == GL_DEPTH_COMPONENT || sf.base == GL_COLOR_INDEX)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (width < 1 || (width & (width - 1)) != 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);   // EXT_paletted_texture: a power of two >= 1
    if (proxy >= 0) {
        bool ok = width <= 256;
        s_proxyPalette[proxy].width = ok ? width : 0;
        s_proxyPalette[proxy].internalFormat = ok ? (GLint)internalFormat : 0;
        return;
    }
    if (width > 256)
        GL_ERROR_RETURN(GL_TABLE_TOO_LARGE);
    if (width == 0) {
        palette_release(*p);
        p->internal = (GLint)internalFormat;
        g_ctx->dirty |= DIRTY_TEXTURES;
        return;
    }
    GLfloat *f = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)width);
    if (!p->rgba)
        p->rgba = (uint8_t *)malloc(256 * 4);
    if (!f || !p->rgba) {
        free(f);
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    if (table) {
        PixelStore ps = unpack_store();
        int bit;
        const uint8_t *row = pixel_row(table, width, 0, format, type, ps, &bit);
        unpack_rgba_row(row, bit, width, format, type, ps, f, true);
    } else {
        for (GLsizei i = 0; i < width * 4; i++)
            f[i] = 0.0f;
    }
    p->width = width;
    p->internal = (GLint)internalFormat;
    p->base = sf.base;
    sub_table(*p, 0, width, f);
    free(f);
}

// GL_EXT_color_subtable
void APIENTRY glColorSubTableEXT(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                                 const GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target)) {
        imaging_color_sub_table(target, start, count, format, type, data);
        return;
    }
    int proxy;
    Palette *p = palette_for(target, proxy);
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (start < 0 || count < 0 || start + count > p->width)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (count == 0 || !data)
        return;
    GLfloat *f = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)count);
    if (!f)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    PixelStore ps = unpack_store();
    int bit;
    const uint8_t *row = pixel_row(data, count, 0, format, type, ps, &bit);
    unpack_rgba_row(row, bit, count, format, type, ps, f, true);
    sub_table(*p, start, count, f);
    free(f);
}

void APIENTRY glCopyColorSubTableEXT(GLenum target, GLsizei start, GLint x, GLint y, GLsizei width)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target)) {
        imaging_copy_color_sub_table(target, start, x, y, width);
        return;
    }
    int proxy;
    Palette *p = palette_for(target, proxy);
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (start < 0 || width < 0 || start + width > p->width)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (width == 0)
        return;
    GLfloat *f = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)width);
    if (!f)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    read_color_float(x, y, width, 1, f);
    transfer_rgba(f, width);
    sub_table(*p, start, width, f);
    free(f);
}

void APIENTRY glGetColorTableEXT(GLenum target, GLenum format, GLenum type, GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target)) {
        imaging_get_color_table(target, format, type, data);
        return;
    }
    int proxy;
    Palette *p = palette_for(target, proxy);
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (!p->rgba || !p->width || !data)
        return;
    GLsizei w = p->width;
    GLfloat *f = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)w);
    if (!f)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (GLsizei i = 0; i < w * 4; i++)
        f[i] = p->rgba[i] * (1.0f / 255.0f);
    PixelStore ps = pack_store();
    int bit;
    uint8_t *dst = (uint8_t *)pixel_row(data, w, 0, format, type, ps, &bit);
    pack_rgba_row(f, w, format, type, ps, dst, false);
    free(f);
}

void APIENTRY glGetColorTableParameterivEXT(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target)) {
        imaging_get_color_table_param(target, pname, nullptr, params);
        return;
    }
    int proxy;
    Palette *p = palette_for(target, proxy);
    if (!p && proxy < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLsizei width = p ? p->width : s_proxyPalette[proxy].width;
    GLint ifmt = p ? (p->internal ? p->internal : GL_RGBA) : s_proxyPalette[proxy].internalFormat;
    StorageFormat sf;
    GLenum base = width && choose_format(ifmt, sf) ? sf.base : 0;
    int r = 0, g = 0, b = 0, a = 0, l = 0, in = 0;
    switch (base) {
    case GL_ALPHA: a = 8; break;
    case GL_LUMINANCE: l = 8; break;
    case GL_LUMINANCE_ALPHA: l = a = 8; break;
    case GL_INTENSITY: in = 8; break;
    case GL_RGB: r = g = b = 8; break;
    case GL_RGBA: r = g = b = a = 8; break;
    }
    switch (pname) {
    case GL_COLOR_TABLE_FORMAT: params[0] = ifmt ? ifmt : GL_RGBA; break;
    case GL_COLOR_TABLE_WIDTH: params[0] = width; break;
    case GL_COLOR_TABLE_RED_SIZE: params[0] = r; break;
    case GL_COLOR_TABLE_GREEN_SIZE: params[0] = g; break;
    case GL_COLOR_TABLE_BLUE_SIZE: params[0] = b; break;
    case GL_COLOR_TABLE_ALPHA_SIZE: params[0] = a; break;
    case GL_COLOR_TABLE_LUMINANCE_SIZE: params[0] = l; break;
    case GL_COLOR_TABLE_INTENSITY_SIZE: params[0] = in; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetColorTableParameterfvEXT(GLenum target, GLenum pname, GLfloat *params)
{
    if (imaging_table_target(target)) {
        CHECK_NOT_IN_BEGIN();
        imaging_get_color_table_param(target, pname, params, nullptr);
        return;
    }
    GLint v = 0;
    GLenum before = g_ctx->error;
    glGetColorTableParameterivEXT(target, pname, &v);
    if (g_ctx->error == before)
        params[0] = (GLfloat)v;
}

} // extern "C"
