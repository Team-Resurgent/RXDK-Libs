/*
 * libgl: the pixel pipeline -- pixel store, unpacking, pixel transfer
 * (scale/bias, index shift/offset, pixel maps), packing -- plus glReadPixels
 * and CPU access to the colour, depth and stencil buffers.
 *
 * Follows GL 1.5 sections 3.6 (pixel rectangles) and 4.3 (reading pixels).
 * The frame buffer is read and written through the tiled aperture
 * (D3DLOCK_TILED), which is how the CPU sees tiled and Z-compressed
 * surfaces correctly.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include <xgraphics.h>
#include "gl_pixels.h"

namespace xgl {

int components_of(GLenum format)
{
    switch (format) {
    case GL_RED: case GL_GREEN: case GL_BLUE: case GL_ALPHA: case GL_LUMINANCE:
    case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX: case GL_COLOR_INDEX:
    case GL_DEPTH_STENCIL_EXT:
        return 1;
    case GL_LUMINANCE_ALPHA: return 2;
    case GL_RGB: case GL_BGR: return 3;
    case GL_RGBA: case GL_BGRA: return 4;
    // GL_NV_texture_shader (texture images only)
    case GL_HILO_NV: case GL_DSDT_NV: return 2;
    case GL_DSDT_MAG_NV: return 3;
    case GL_DSDT_MAG_VIB_NV: return 4;
    }
    return 0;
}

bool nv_pixel_format(GLenum format)
{
    return format == GL_HILO_NV || format == GL_DSDT_NV || format == GL_DSDT_MAG_NV ||
           format == GL_DSDT_MAG_VIB_NV;
}

static bool nv_packed_type(GLenum type)
{
    return type == GL_UNSIGNED_INT_S8_S8_8_8_NV || type == GL_UNSIGNED_INT_8_8_S8_S8_REV_NV;
}

// Bytes of one element of `type`, or for packed types the bytes of a pixel.
int bytes_of_type(GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: case GL_UNSIGNED_BYTE_3_3_2:
    case GL_UNSIGNED_BYTE_2_3_3_REV:
        return 1;
    case GL_UNSIGNED_SHORT: case GL_SHORT:
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV:
    case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_4_4_4_4_REV:
    case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_1_5_5_5_REV:
        return 2;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT:
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV:
    case GL_UNSIGNED_INT_10_10_10_2: case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_S8_S8_8_8_NV: case GL_UNSIGNED_INT_8_8_S8_S8_REV_NV:
    case GL_UNSIGNED_INT_24_8_EXT:
        return 4;
    }
    return 0;
}

static bool is_packed(GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE_3_3_2: case GL_UNSIGNED_BYTE_2_3_3_REV:
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV:
    case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_4_4_4_4_REV:
    case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_1_5_5_5_REV:
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV:
    case GL_UNSIGNED_INT_10_10_10_2: case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_S8_S8_8_8_NV: case GL_UNSIGNED_INT_8_8_S8_S8_REV_NV:
        return true;
    }
    return false;
}

static int packed_components(GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE_3_3_2: case GL_UNSIGNED_BYTE_2_3_3_REV:
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV:
        return 3;
    }
    return 4;
}

GLenum pixel_format_type_check(GLenum format, GLenum type, bool depthStencil, bool index)
{
    // The NV_texture_shader formats and types are for texture images only
    // (nv_format_type_check).
    if (nv_pixel_format(format) || nv_packed_type(type))
        return GL_INVALID_ENUM;
    // GL_EXT_packed_depth_stencil: DEPTH_STENCIL only with 24_8 and back.
    if (format == GL_DEPTH_STENCIL_EXT || type == GL_UNSIGNED_INT_24_8_EXT) {
        if (!bytes_of_type(type) && type != GL_BITMAP)
            return GL_INVALID_ENUM;
        if (format == GL_DEPTH_STENCIL_EXT && type == GL_UNSIGNED_INT_24_8_EXT)
            return depthStencil ? 0 : GL_INVALID_ENUM;
        if (format == GL_DEPTH_STENCIL_EXT)
            return GL_INVALID_ENUM;              // only 24_8 holds both
        return components_of(format) ? GL_INVALID_OPERATION : GL_INVALID_ENUM;
    }
    int comps = components_of(format);
    // A packed type with a format it cannot hold is INVALID_OPERATION, as
    // drivers report it (whatever the format).
    if (is_packed(type)) {
        bool three = packed_components(type) == 3;
        if (three ? format != GL_RGB : (format != GL_RGBA && format != GL_BGRA))
            return GL_INVALID_OPERATION;
    }
    if (!comps || (type != GL_BITMAP && !bytes_of_type(type)))
        return GL_INVALID_ENUM;
    bool isIndex = format == GL_COLOR_INDEX || format == GL_STENCIL_INDEX;
    if (type == GL_BITMAP && !isIndex)
        return GL_INVALID_ENUM;
    if ((format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX) && !depthStencil)
        return GL_INVALID_ENUM;
    if (format == GL_COLOR_INDEX && !index)
        return GL_INVALID_ENUM;
    if (is_packed(type) && (packed_components(type) != comps ||
                            (comps == 3 && format != GL_RGB) ||
                            (comps == 4 && format != GL_RGBA && format != GL_BGRA)))
        return GL_INVALID_OPERATION;
    return 0;
}

bool pixel_format_type_ok(GLenum format, GLenum type)
{
    return pixel_format_type_check(format, type, false, false) == 0;
}

GLsizei pixel_bytes(GLenum format, GLenum type)
{
    if (type == GL_BITMAP)
        return 0;
    return is_packed(type) ? bytes_of_type(type) : components_of(format) * bytes_of_type(type);
}

GLsizei pixel_row_bytes(GLsizei width, GLenum format, GLenum type, GLint alignment, GLint rowLength)
{
    GLsizei len = rowLength > 0 ? rowLength : width;
    GLsizei a = alignment;
    if (type == GL_BITMAP)
        return ((len + 7) / 8 + a - 1) / a * a;
    GLsizei px = pixel_bytes(format, type);
    GLsizei n = len * px;
    // GL: rows of elements smaller than the alignment are padded to it.
    int elem = is_packed(type) ? px : bytes_of_type(type);
    if (elem < a)
        n = (n + a - 1) / a * a;
    return n;
}

PixelStore unpack_store()
{
    Context *c = g_ctx;
    PixelStore p = { c->unpackAlignment, c->unpackRowLength, c->unpackSkipRows,
                     c->unpackSkipPixels, c->unpackSwapBytes, c->unpackLsbFirst };
    return p;
}

PixelStore pack_store()
{
    Context *c = g_ctx;
    PixelStore p = { c->packAlignment, c->packRowLength, c->packSkipRows,
                     c->packSkipPixels, c->packSwapBytes, c->packLsbFirst };
    return p;
}

const uint8_t *pixel_row(const void *base, GLsizei width, GLint row, GLenum format, GLenum type,
                         const PixelStore &ps, int *bit)
{
    GLsizei rb = pixel_row_bytes(width, format, type, ps.alignment, ps.rowLength);
    const uint8_t *p = (const uint8_t *)base + (size_t)(ps.skipRows + row) * rb;
    if (type == GL_BITMAP) {
        p += ps.skipPixels / 8;
        *bit = ps.skipPixels % 8;
    } else {
        p += (size_t)ps.skipPixels * pixel_bytes(format, type);
        *bit = 0;
    }
    return p;
}

// NV_texture_shader texture image formats (HILO_NV, DSDT_NV, DSDT_MAG_NV,
// DSDT_MAG_VIB_NV) and the S8_S8_8_8 packed types.
GLenum nv_format_type_check(GLenum format, GLenum type)
{
    if (nv_packed_type(type))
        return format == GL_DSDT_MAG_VIB_NV ? 0 : GL_INVALID_OPERATION;
    if (is_packed(type))
        return GL_INVALID_OPERATION;
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: case GL_UNSIGNED_SHORT: case GL_SHORT:
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT:
        return 0;
    }
    return GL_INVALID_ENUM;
}

// ---------------------------------------------------------------------------
// Element access
// ---------------------------------------------------------------------------

static inline uint32_t load_elem(const uint8_t *p, int size, bool swap)
{
    uint32_t v = 0;
    if (!swap) {
        memcpy(&v, p, size);
    } else {
        for (int i = 0; i < size; i++)
            v |= (uint32_t)p[i] << (8 * (size - 1 - i));
    }
    return v;
}

static inline void store_elem(uint8_t *p, int size, bool swap, uint32_t v)
{
    if (!swap) {
        memcpy(p, &v, size);
    } else {
        for (int i = 0; i < size; i++)
            p[i] = (uint8_t)(v >> (8 * (size - 1 - i)));
    }
}

// A component as a normalised colour value (GL 1.5 table 2.9).
static inline GLfloat elem_to_float(uint32_t v, GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE:  return (GLfloat)v * (1.0f / 255.0f);
    case GL_BYTE:           return (2.0f * (GLbyte)v + 1.0f) * (1.0f / 255.0f);
    case GL_UNSIGNED_SHORT: return (GLfloat)v * (1.0f / 65535.0f);
    case GL_SHORT:          return (2.0f * (GLshort)v + 1.0f) * (1.0f / 65535.0f);
    case GL_UNSIGNED_INT:   return (GLfloat)(v * (1.0 / 4294967295.0));
    case GL_INT:            return (GLfloat)((2.0 * (GLint)v + 1.0) * (1.0 / 4294967295.0));
    }
    GLfloat f;
    memcpy(&f, &v, 4);
    return f;
}

// A component as an index value (colour or stencil index).
static inline GLint elem_to_index(uint32_t v, GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_UNSIGNED_SHORT: case GL_UNSIGNED_INT: return (GLint)v;
    case GL_BYTE:  return (GLbyte)v;
    case GL_SHORT: return (GLshort)v;
    case GL_INT:   return (GLint)v;
    }
    GLfloat f;
    memcpy(&f, &v, 4);
    return (GLint)f;
}

// A normalised value as a component (GL 1.5 table 4.7).
static inline uint32_t float_to_elem(GLfloat f, GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE:  return (uint32_t)(clampf(f, 0.0f, 1.0f) * 255.0f + 0.5f);
    case GL_BYTE:           return (uint32_t)(GLint)(GLbyte)(__builtin_floorf((clampf(f, -1.0f, 1.0f) * 255.0f - 1.0f) * 0.5f + 0.5f));
    case GL_UNSIGNED_SHORT: return (uint32_t)(clampf(f, 0.0f, 1.0f) * 65535.0f + 0.5f);
    case GL_SHORT:          return (uint32_t)(GLint)(GLshort)(__builtin_floorf((clampf(f, -1.0f, 1.0f) * 65535.0f - 1.0f) * 0.5f + 0.5f));
    case GL_UNSIGNED_INT:   return (uint32_t)((double)clampf(f, 0.0f, 1.0f) * 4294967295.0 + 0.5);
    case GL_INT:            return (uint32_t)(GLint)__builtin_floor(((double)clampf(f, -1.0f, 1.0f) * 4294967295.0 - 1.0) * 0.5 + 0.5);
    }
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

static inline uint32_t index_to_elem(GLint v, GLenum type)
{
    if (type == GL_FLOAT) {
        GLfloat f = (GLfloat)v;
        uint32_t u;
        memcpy(&u, &f, 4);
        return u;
    }
    return (uint32_t)v;
}

struct PackedLayout {
    int shift[4], bits[4];            // per component in the packed order
};

// Bit layout of the packed types: components in format order (R,G,B,A or
// B,G,R,A), most significant first for the plain types, least significant
// first for _REV.
static bool packed_layout(GLenum type, PackedLayout &L)
{
    static const struct { GLenum t; int n; int b[4]; bool rev; } k[] = {
        { GL_UNSIGNED_BYTE_3_3_2, 3, { 3, 3, 2, 0 }, false },
        { GL_UNSIGNED_BYTE_2_3_3_REV, 3, { 3, 3, 2, 0 }, true },
        { GL_UNSIGNED_SHORT_5_6_5, 3, { 5, 6, 5, 0 }, false },
        { GL_UNSIGNED_SHORT_5_6_5_REV, 3, { 5, 6, 5, 0 }, true },
        { GL_UNSIGNED_SHORT_4_4_4_4, 4, { 4, 4, 4, 4 }, false },
        { GL_UNSIGNED_SHORT_4_4_4_4_REV, 4, { 4, 4, 4, 4 }, true },
        { GL_UNSIGNED_SHORT_5_5_5_1, 4, { 5, 5, 5, 1 }, false },
        { GL_UNSIGNED_SHORT_1_5_5_5_REV, 4, { 5, 5, 5, 1 }, true },
        { GL_UNSIGNED_INT_8_8_8_8, 4, { 8, 8, 8, 8 }, false },
        { GL_UNSIGNED_INT_8_8_8_8_REV, 4, { 8, 8, 8, 8 }, true },
        { GL_UNSIGNED_INT_10_10_10_2, 4, { 10, 10, 10, 2 }, false },
        { GL_UNSIGNED_INT_2_10_10_10_REV, 4, { 10, 10, 10, 2 }, true },
    };
    for (const auto &e : k) {
        if (e.t != type)
            continue;
        int total = bytes_of_type(type) * 8, pos = e.rev ? 0 : total;
        for (int i = 0; i < 4; i++) {
            L.bits[i] = i < e.n ? e.b[i] : 0;
            if (i >= e.n) { L.shift[i] = 0; continue; }
            if (e.rev) { L.shift[i] = pos; pos += e.b[i]; }
            else { pos -= e.b[i]; L.shift[i] = pos; }
        }
        return true;
    }
    return false;
}

// Component slots of a format: which RGBA channel each component is
// (-1 = luminance, which fills R, G and B).
static int format_channels(GLenum format, int ch[4])
{
    switch (format) {
    case GL_RED:   ch[0] = 0; return 1;
    case GL_GREEN: ch[0] = 1; return 1;
    case GL_BLUE:  ch[0] = 2; return 1;
    case GL_ALPHA: ch[0] = 3; return 1;
    case GL_LUMINANCE: ch[0] = -1; return 1;
    case GL_LUMINANCE_ALPHA: ch[0] = -1; ch[1] = 3; return 2;
    case GL_RGB:  ch[0] = 0; ch[1] = 1; ch[2] = 2; return 3;
    case GL_BGR:  ch[0] = 2; ch[1] = 1; ch[2] = 0; return 3;
    case GL_RGBA: ch[0] = 0; ch[1] = 1; ch[2] = 2; ch[3] = 3; return 4;
    case GL_BGRA: ch[0] = 2; ch[1] = 1; ch[2] = 0; ch[3] = 3; return 4;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Pixel transfer (GL 1.5 section 3.6.5)
// ---------------------------------------------------------------------------

enum { MAP_I_TO_I, MAP_S_TO_S, MAP_I_TO_R, MAP_I_TO_G, MAP_I_TO_B, MAP_I_TO_A,
       MAP_R_TO_R, MAP_G_TO_G, MAP_B_TO_B, MAP_A_TO_A };

bool transfer_rgba_active()
{
    Context *c = g_ctx;
    if (c->imagingBypass)
        return false;                 // the image went through pixel transfer already
    for (int k = 0; k < 4; k++)
        if (c->transferScale[k] != 1.0f || c->transferBias[k] != 0.0f)
            return true;
    return c->mapColor;
}

void transfer_rgba(GLfloat *rgba, GLsizei n)
{
    Context *c = g_ctx;
    if (!transfer_rgba_active())
        return;
    for (GLsizei i = 0; i < n; i++, rgba += 4) {
        for (int k = 0; k < 4; k++) {
            GLfloat v = rgba[k] * c->transferScale[k] + c->transferBias[k];
            if (c->mapColor) {
                int m = MAP_R_TO_R + k;
                int size = c->pixelMapSize[m];
                int idx = (int)(clampf(v, 0.0f, 1.0f) * (GLfloat)(size - 1) + 0.5f);
                v = c->pixelMap[m][idx];
            }
            rgba[k] = v;
        }
    }
}

static inline GLint shift_offset(GLint v)
{
    Context *c = g_ctx;
    if (c->indexShift > 0)
        v = (GLint)((GLuint)v << c->indexShift);
    else if (c->indexShift < 0)
        v >>= -c->indexShift;
    return v + c->indexOffset;
}

// Colour indices always become RGBA through the I_TO_x maps in an RGBA
// context.
static void index_to_rgba(GLint idx, GLfloat *out)
{
    Context *c = g_ctx;
    idx = shift_offset(idx);
    for (int k = 0; k < 4; k++) {
        int m = MAP_I_TO_R + k;
        out[k] = c->pixelMap[m][idx & (c->pixelMapSize[m] - 1)];
    }
}

void transfer_depth(GLfloat *d, GLsizei n)
{
    Context *c = g_ctx;
    for (GLsizei i = 0; i < n; i++)
        d[i] = clampf(d[i] * c->depthScale + c->depthBias, 0.0f, 1.0f);
}

void transfer_stencil(GLuint *s, GLsizei n)
{
    Context *c = g_ctx;
    for (GLsizei i = 0; i < n; i++) {
        GLint v = shift_offset((GLint)s[i]);
        if (c->mapStencil)
            v = (GLint)c->pixelMap[MAP_S_TO_S][v & (c->pixelMapSize[MAP_S_TO_S] - 1)];
        s[i] = (GLuint)v;
    }
}

// ---------------------------------------------------------------------------
// Unpacking
// ---------------------------------------------------------------------------

static inline bool bitmap_bit(const uint8_t *src, int bit, GLsizei x, bool lsbFirst)
{
    int b = bit + (int)x;
    uint8_t byte = src[b >> 3];
    int k = b & 7;
    return lsbFirst ? (byte >> k) & 1 : (byte >> (7 - k)) & 1;
}

void unpack_rgba_row(const uint8_t *src, int bit, GLsizei w, GLenum format, GLenum type,
                     const PixelStore &ps, GLfloat *out, bool transfer)
{
    if (format == GL_COLOR_INDEX) {
        int es = bytes_of_type(type);
        for (GLsizei x = 0; x < w; x++) {
            GLint idx;
            if (type == GL_BITMAP)
                idx = bitmap_bit(src, bit, x, ps.lsbFirst) ? 1 : 0;
            else
                idx = elem_to_index(load_elem(src + (size_t)x * es, es, ps.swapBytes), type);
            index_to_rgba(idx, out + 4 * x);
        }
        return;   // index maps are the transfer for colour indices
    }
    if (is_packed(type)) {
        PackedLayout L;
        packed_layout(type, L);
        int px = bytes_of_type(type);
        bool bgr = format == GL_BGRA;
        int n = packed_components(type);
        for (GLsizei x = 0; x < w; x++, src += px) {
            uint32_t v = load_elem(src, px, ps.swapBytes);
            GLfloat comp[4];
            for (int i = 0; i < n; i++) {
                uint32_t m = (L.bits[i] >= 32) ? 0xFFFFFFFFu : ((1u << L.bits[i]) - 1u);
                comp[i] = (GLfloat)((v >> L.shift[i]) & m) / (GLfloat)m;
            }
            GLfloat *o = out + 4 * x;
            o[0] = bgr ? comp[2] : comp[0];
            o[1] = comp[1];
            o[2] = bgr ? comp[0] : comp[2];
            o[3] = n == 4 ? comp[3] : 1.0f;
        }
    } else {
        int ch[4];
        int n = format_channels(format, ch);
        int es = bytes_of_type(type);
        for (GLsizei x = 0; x < w; x++) {
            GLfloat *o = out + 4 * x;
            o[0] = o[1] = o[2] = 0.0f;
            o[3] = 1.0f;
            for (int i = 0; i < n; i++, src += es) {
                GLfloat f = elem_to_float(load_elem(src, es, ps.swapBytes), type);
                if (ch[i] < 0)
                    o[0] = o[1] = o[2] = f;
                else
                    o[ch[i]] = f;
            }
        }
    }
    if (transfer)
        transfer_rgba(out, w);
}

void unpack_depth_row(const uint8_t *src, GLsizei w, GLenum type, const PixelStore &ps, GLfloat *out)
{
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++)
        out[x] = elem_to_float(load_elem(src + (size_t)x * es, es, ps.swapBytes), type);
    transfer_depth(out, w);
}

// Colour indices for an index texture: GL's index shift and offset, then
// the I-to-I map with GL_MAP_COLOR.
void unpack_index_row(const uint8_t *src, int bit, GLsizei w, GLenum type, const PixelStore &ps,
                      GLuint *out)
{
    Context *c = g_ctx;
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++) {
        GLint v;
        if (type == GL_BITMAP)
            v = bitmap_bit(src, bit, x, ps.lsbFirst) ? 1 : 0;
        else
            v = elem_to_index(load_elem(src + (size_t)x * es, es, ps.swapBytes), type);
        v = shift_offset(v);
        if (c->mapColor)
            v = (GLint)c->pixelMap[MAP_I_TO_I][v & (c->pixelMapSize[MAP_I_TO_I] - 1)];
        out[x] = (GLuint)v;
    }
}

void unpack_stencil_row(const uint8_t *src, int bit, GLsizei w, GLenum type, const PixelStore &ps,
                        GLuint *out)
{
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++) {
        if (type == GL_BITMAP)
            out[x] = bitmap_bit(src, bit, x, ps.lsbFirst) ? 1u : 0u;
        else
            out[x] = (GLuint)elem_to_index(load_elem(src + (size_t)x * es, es, ps.swapBytes), type);
    }
    transfer_stencil(out, w);
}

// ---------------------------------------------------------------------------
// Packing
// ---------------------------------------------------------------------------

void pack_rgba_row(const GLfloat *rgba, GLsizei w, GLenum format, GLenum type, const PixelStore &ps,
                   uint8_t *dst, bool sumLuminance)
{
    if (is_packed(type)) {
        PackedLayout L;
        packed_layout(type, L);
        int px = bytes_of_type(type);
        bool bgr = format == GL_BGRA;
        int n = packed_components(type);
        for (GLsizei x = 0; x < w; x++, dst += px) {
            const GLfloat *s = rgba + 4 * x;
            GLfloat comp[4] = { bgr ? s[2] : s[0], s[1], bgr ? s[0] : s[2], s[3] };
            uint32_t v = 0;
            for (int i = 0; i < n; i++) {
                uint32_t m = (1u << L.bits[i]) - 1u;
                v |= ((uint32_t)(clampf(comp[i], 0.0f, 1.0f) * (GLfloat)m + 0.5f) & m) << L.shift[i];
            }
            store_elem(dst, px, ps.swapBytes, v);
        }
        return;
    }
    int ch[4];
    int n = format_channels(format, ch);
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++) {
        const GLfloat *s = rgba + 4 * x;
        for (int i = 0; i < n; i++, dst += es) {
            GLfloat f;
            if (ch[i] < 0)
                f = sumLuminance ? clampf(s[0] + s[1] + s[2], 0.0f, 1.0f) : s[0];
            else
                f = s[ch[i]];
            store_elem(dst, es, ps.swapBytes, float_to_elem(f, type));
        }
    }
}

void pack_depth_row(const GLfloat *d, GLsizei w, GLenum type, const PixelStore &ps, uint8_t *dst)
{
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++, dst += es)
        store_elem(dst, es, ps.swapBytes, float_to_elem(d[x], type));
}

void pack_stencil_row(const GLuint *s, int bit, GLsizei w, GLenum type, const PixelStore &ps, uint8_t *dst)
{
    if (type == GL_BITMAP) {
        for (GLsizei x = 0; x < w; x++) {
            int b = bit + (int)x;
            uint8_t mask = ps.lsbFirst ? (uint8_t)(1u << (b & 7)) : (uint8_t)(0x80u >> (b & 7));
            if (s[x] & 1)
                dst[b >> 3] |= mask;
            else
                dst[b >> 3] &= (uint8_t)~mask;
        }
        return;
    }
    int es = bytes_of_type(type);
    for (GLsizei x = 0; x < w; x++, dst += es)
        store_elem(dst, es, ps.swapBytes, index_to_elem((GLint)s[x], type));
}

// ---------------------------------------------------------------------------
// RGBA8 fast path (texture upload)
// ---------------------------------------------------------------------------

static inline uint8_t f2u8(float f)
{
    f = clampf(f, 0.0f, 1.0f);
    return (uint8_t)(f * 255.0f + 0.5f);
}

bool unpack_needs_float(GLenum format, GLenum type)
{
    Context *c = g_ctx;
    return c->unpackSwapBytes || format == GL_COLOR_INDEX || transfer_rgba_active();
}

void decode_row_rgba8(const uint8_t *src, GLsizei width, GLenum format, GLenum type, uint8_t *out)
{
    if (type == GL_UNSIGNED_BYTE) {
        switch (format) {
        case GL_RGBA:
            memcpy(out, src, (size_t)width * 4);
            return;
        case GL_RGB:
            for (GLsizei x = 0; x < width; x++, src += 3, out += 4) {
                out[0] = src[0]; out[1] = src[1]; out[2] = src[2]; out[3] = 255;
            }
            return;
        case GL_BGRA:
            for (GLsizei x = 0; x < width; x++, src += 4, out += 4) {
                out[0] = src[2]; out[1] = src[1]; out[2] = src[0]; out[3] = src[3];
            }
            return;
        case GL_LUMINANCE:
            for (GLsizei x = 0; x < width; x++, out += 4) {
                out[0] = out[1] = out[2] = src[x]; out[3] = 255;
            }
            return;
        case GL_ALPHA:
            for (GLsizei x = 0; x < width; x++, out += 4) {
                out[0] = out[1] = out[2] = 0; out[3] = src[x];
            }
            return;
        case GL_LUMINANCE_ALPHA:
            for (GLsizei x = 0; x < width; x++, src += 2, out += 4) {
                out[0] = out[1] = out[2] = src[0]; out[3] = src[1];
            }
            return;
        }
    }
    // General case through float, in chunks.
    PixelStore ps = { 1, 0, 0, 0, false, false };
    GLfloat tmp[64 * 4];
    GLsizei px = pixel_bytes(format, type);
    for (GLsizei x0 = 0; x0 < width; x0 += 64) {
        GLsizei n = width - x0 < 64 ? width - x0 : 64;
        unpack_rgba_row(src + (size_t)x0 * px, 0, n, format, type, ps, tmp, false);
        for (GLsizei i = 0; i < n * 4; i++)
            out[x0 * 4 + i] = f2u8(tmp[i]);
    }
}

// ---------------------------------------------------------------------------
// Frame-buffer access
// ---------------------------------------------------------------------------

bool clip_to_buffer(GLint &x, GLint &y, GLsizei &w, GLsizei &h, bool scissor)
{
    Context *c = g_ctx;
    GLint x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    if (scissor && c->scissorTest) {
        if (x0 < c->scissor[0]) x0 = c->scissor[0];
        if (y0 < c->scissor[1]) y0 = c->scissor[1];
        if (x1 > c->scissor[0] + c->scissor[2]) x1 = c->scissor[0] + c->scissor[2];
        if (y1 > c->scissor[1] + c->scissor[3]) y1 = c->scissor[1] + c->scissor[3];
    }
    if (x1 <= x0 || y1 <= y0)
        return false;
    x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    return true;
}

struct Locked {
    D3DSurface *surf;
    D3DLOCKED_RECT lr;
    D3DFORMAT fmt;
    bool swizzled;                    // a texture level drawn by a framebuffer object
    uint32_t mx, my;                  // swizzle bit masks for x and y
    int msx, msy;                     // samples per pixel across and down (multisampled)
};

// The NV2A's swizzle: x and y bits interleaved, x first, while both last.
static uint32_t swz_spread(uint32_t mask, uint32_t v)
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

static void swz_masks(uint32_t w, uint32_t h, uint32_t &mx, uint32_t &my)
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

// Byte offset of surface pixel (sx, sy): its first sample when the surface
// is multisampled (sample (i, j) with texel_off_sample).
static inline size_t texel_off_sample(const Locked &L, int sx, int sy, int i, int j, int bpp);
static inline size_t texel_off(const Locked &L, int sx, int sy, int bpp)
{
    if (L.msx > 1 || L.msy > 1)
        return texel_off_sample(L, sx, sy, 0, 0, bpp);
    if (L.swizzled)
        return (size_t)(swz_spread(L.mx, (uint32_t)sx) | swz_spread(L.my, (uint32_t)sy)) * bpp;
    return (size_t)sy * L.lr.Pitch + (size_t)sx * bpp;
}

static inline size_t texel_off_sample(const Locked &L, int sx, int sy, int i, int j, int bpp)
{
    if (L.swizzled)                       // swizzled surfaces have one sample
        return (size_t)(swz_spread(L.mx, (uint32_t)sx) | swz_spread(L.my, (uint32_t)sy)) * bpp;
    return (size_t)(sy * L.msy + j) * L.lr.Pitch + (size_t)(sx * L.msx + i) * bpp;
}

static bool lock_surface(Locked &L, bool depth, bool write)
{
    // Reads come from glReadBuffer's buffer, writes go to glDrawBuffer's.
    GLenum which = write ? g_ctx->drawBuffer : g_ctx->readBuffer;
    if (g_ctx->fbo) {
        L.surf = fbo_surface(depth);
    } else if (depth) {
        L.surf = g_ctx->winDepth;
        if (L.surf)
            D3DResource_AddRef((D3DResource *)L.surf);
    } else {
        L.surf = colour_surface(which);
    }
    if (!L.surf)
        return false;
    D3DSURFACE_DESC d;
    D3DSurface_GetDesc(L.surf, &d);
    L.fmt = d.Format;
    L.swizzled = XGIsSwizzledFormat(d.Format) != FALSE;
    DWORD ms = (DWORD)d.MultiSampleType;
    L.msx = ms ? (int)((ms >> 4) & 15) : 1;
    L.msy = ms ? (int)(ms & 15) : 1;
    if (L.msx < 1) L.msx = 1;
    if (L.msy < 1) L.msy = 1;
    if (L.swizzled)
        swz_masks(d.Width, d.Height, L.mx, L.my);
    if (write)
        fbo_mark_drawn();
    gpu_idle();
    D3DSurface_LockRect(L.surf, &L.lr, nullptr, D3DLOCK_TILED | D3DLOCK_NOOVERWRITE |
                                                 (write ? 0 : D3DLOCK_READONLY));
    return true;
}

static void unlock_surface(Locked &L)
{
    D3DSurface_UnlockRect(L.surf);
    D3DResource_Release((D3DResource *)L.surf);
}

static inline bool inside(int sx, int sy)
{
    return sx >= 0 && sy >= 0 && sx < g_ctx->width && sy < g_ctx->height;
}

static inline void color_from_texel(D3DFORMAT f, const uint8_t *p, GLfloat *o)
{
    switch (f) {
    case D3DFMT_R5G6B5: case D3DFMT_LIN_R5G6B5: {
        uint16_t v;
        memcpy(&v, p, 2);
        o[0] = ((v >> 11) & 31) / 31.0f; o[1] = ((v >> 5) & 63) / 63.0f; o[2] = (v & 31) / 31.0f;
        o[3] = 1.0f;
        return;
    }
    default: {
        uint32_t v;
        memcpy(&v, p, 4);
        o[0] = ((v >> 16) & 255) / 255.0f; o[1] = ((v >> 8) & 255) / 255.0f; o[2] = (v & 255) / 255.0f;
        bool x8 = f == D3DFMT_X8R8G8B8 || f == D3DFMT_LIN_X8R8G8B8;
        o[3] = x8 ? 1.0f : (v >> 24) / 255.0f;
        return;
    }
    }
}

bool read_color_float(GLint x, GLint y, GLsizei w, GLsizei h, GLfloat *out)
{
    Locked L;
    if (!lock_surface(L, false, false))
        return false;
    bool sixteen = L.fmt == D3DFMT_R5G6B5 || L.fmt == D3DFMT_LIN_R5G6B5;
    int bpp = sixteen ? 2 : 4;
    const uint8_t *base = (const uint8_t *)L.lr.pBits;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        GLfloat *o = out + (size_t)row * w * 4;
        for (GLsizei col = 0; col < w; col++, o += 4) {
            int sx = x + col;
            if (!inside(sx, sy)) {
                o[0] = o[1] = o[2] = o[3] = 0.0f;
                continue;
            }
            if (L.msx * L.msy > 1) {
                // A multisampled pixel is the average of its samples.
                GLfloat acc[4] = { 0, 0, 0, 0 }, t[4];
                for (int j = 0; j < L.msy; j++)
                    for (int i = 0; i < L.msx; i++) {
                        color_from_texel(L.fmt, base + texel_off_sample(L, sx, sy, i, j, bpp), t);
                        for (int k = 0; k < 4; k++)
                            acc[k] += t[k];
                    }
                GLfloat inv = 1.0f / (GLfloat)(L.msx * L.msy);
                for (int k = 0; k < 4; k++)
                    o[k] = acc[k] * inv;
            } else {
                color_from_texel(L.fmt, base + texel_off(L, sx, sy, bpp), o);
            }
        }
    }
    unlock_surface(L);
    return true;
}

// glReadPixels of 8-bit RGBA, BGRA or RGB from a 32-bit colour buffer with
// no pixel transfer: straight from the locked surface into the client's
// rows, no temporary. Returns false when the case is not one of these.
static bool read_color_bytes_fast(GLint x, GLint y, GLsizei w, GLsizei h, GLint dstX, GLint dstY,
                                  GLsizei width, GLenum format, GLenum type, const PixelStore &ps,
                                  void *pixels)
{
    if (type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_BGRA && format != GL_RGB) ||
        transfer_rgba_active())
        return false;
    Locked L;
    if (!lock_surface(L, false, false))
        return false;
    if (L.fmt == D3DFMT_R5G6B5 || L.fmt == D3DFMT_LIN_R5G6B5 || L.swizzled || L.msx * L.msy > 1) {
        unlock_surface(L);
        return false;
    }
    bool opaque = L.fmt == D3DFMT_X8R8G8B8 || L.fmt == D3DFMT_LIN_X8R8G8B8;
    const uint8_t *base = (const uint8_t *)L.lr.pBits;
    int px = format == GL_RGB ? 3 : 4;
    for (GLsizei row = 0; row < h; row++) {
        int bit;
        uint8_t *d = (uint8_t *)pixel_row(pixels, width, dstY + row, format, type, ps, &bit);
        d += (size_t)dstX * px;
        const uint32_t *s = (const uint32_t *)(base + (size_t)surf_row(y + row) * L.lr.Pitch) + x;
        if (format == GL_BGRA) {
            for (GLsizei i = 0; i < w; i++, d += 4) {
                uint32_t v = s[i];
                if (opaque) v |= 0xFF000000u;
                memcpy(d, &v, 4);                   // B, G, R, A in memory
            }
        } else if (format == GL_RGBA) {
            for (GLsizei i = 0; i < w; i++, d += 4) {
                uint32_t v = s[i];
                d[0] = (uint8_t)(v >> 16); d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)v;
                d[3] = opaque ? 0xFF : (uint8_t)(v >> 24);
            }
        } else {
            for (GLsizei i = 0; i < w; i++, d += 3) {
                uint32_t v = s[i];
                d[0] = (uint8_t)(v >> 16); d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)v;
            }
        }
    }
    unlock_surface(L);
    return true;
}

bool read_back_buffer(GLint x, GLint y, GLsizei w, GLsizei h, uint8_t *out)
{
    // Row by row through float keeps the temporary small.
    GLfloat *row = (GLfloat *)malloc(sizeof(GLfloat) * 4 * (size_t)w * h);
    if (!row)
        return false;
    bool ok = read_color_float(x, y, w, h, row);
    for (size_t i = 0; ok && i < (size_t)w * h * 4; i++)
        out[i] = f2u8(row[i]);
    free(row);
    return ok;
}

bool write_color_float(GLint x, GLint y, GLsizei w, GLsizei h, const GLfloat *rgba, const bool *mask)
{
    Locked L;
    if (!lock_surface(L, false, true))
        return false;
    bool sixteen = L.fmt == D3DFMT_R5G6B5 || L.fmt == D3DFMT_LIN_R5G6B5;
    int bpp = sixteen ? 2 : 4;
    uint8_t *base = (uint8_t *)L.lr.pBits;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        const GLfloat *s = rgba + (size_t)row * w * 4;
        for (GLsizei col = 0; col < w; col++, s += 4) {
            int sx = x + col;
            if (!inside(sx, sy))
                continue;
            for (int smp = 0; smp < L.msx * L.msy; smp++) {
            uint8_t *p = base + texel_off_sample(L, sx, sy, smp % L.msx, smp / L.msx, bpp);
            if (sixteen) {
                uint16_t v;
                memcpy(&v, p, 2);
                uint32_t r = (uint32_t)(clampf(s[0], 0, 1) * 31.0f + 0.5f);
                uint32_t g = (uint32_t)(clampf(s[1], 0, 1) * 63.0f + 0.5f);
                uint32_t b = (uint32_t)(clampf(s[2], 0, 1) * 31.0f + 0.5f);
                if (mask[0]) v = (uint16_t)((v & ~0xF800u) | (r << 11));
                if (mask[1]) v = (uint16_t)((v & ~0x07E0u) | (g << 5));
                if (mask[2]) v = (uint16_t)((v & ~0x001Fu) | b);
                memcpy(p, &v, 2);
            } else {
                uint32_t v;
                memcpy(&v, p, 4);
                static const int sh[4] = { 16, 8, 0, 24 };
                for (int k = 0; k < 4; k++) {
                    if (!mask[k])
                        continue;
                    uint32_t q = (uint32_t)(clampf(s[k], 0, 1) * 255.0f + 0.5f);
                    v = (v & ~(255u << sh[k])) | (q << sh[k]);
                }
                memcpy(p, &v, 4);
            }
            }
        }
    }
    unlock_surface(L);
    return true;
}

static bool depth_is16(D3DFORMAT f)
{
    return f == D3DFMT_D16 || f == D3DFMT_LIN_D16 || f == D3DFMT_F16 || f == D3DFMT_LIN_F16;
}

bool read_depth(GLint x, GLint y, GLsizei w, GLsizei h, GLfloat *out)
{
    Locked L;
    if (!lock_surface(L, true, false))
        return false;
    bool d16 = depth_is16(L.fmt);
    const uint8_t *base = (const uint8_t *)L.lr.pBits;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        GLfloat *o = out + (size_t)row * w;
        for (GLsizei col = 0; col < w; col++) {
            int sx = x + col;
            if (!inside(sx, sy)) {
                o[col] = 0.0f;
                continue;
            }
            if (d16) {
                uint16_t v;
                memcpy(&v, base + texel_off(L, sx, sy, 2), 2);
                o[col] = v / 65535.0f;
            } else {
                uint32_t v;
                memcpy(&v, base + texel_off(L, sx, sy, 4), 4);
                o[col] = (GLfloat)((v >> 8) / 16777215.0);
            }
        }
    }
    unlock_surface(L);
    return true;
}

bool read_stencil(GLint x, GLint y, GLsizei w, GLsizei h, GLuint *out)
{
    Locked L;
    if (!lock_surface(L, true, false))
        return false;
    bool d16 = depth_is16(L.fmt);
    const uint8_t *base = (const uint8_t *)L.lr.pBits;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        GLuint *o = out + (size_t)row * w;
        for (GLsizei col = 0; col < w; col++) {
            int sx = x + col;
            o[col] = (!d16 && inside(sx, sy)) ? base[texel_off(L, sx, sy, 4)] : 0u;
        }
    }
    unlock_surface(L);
    return true;
}

bool write_stencil(GLint x, GLint y, GLsizei w, GLsizei h, const GLuint *s, GLuint writeMask)
{
    Locked L;
    if (!lock_surface(L, true, true))
        return false;
    if (depth_is16(L.fmt)) {
        unlock_surface(L);
        return false;
    }
    uint8_t *base = (uint8_t *)L.lr.pBits;
    uint8_t m = (uint8_t)writeMask;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        for (GLsizei col = 0; col < w; col++) {
            int sx = x + col;
            if (!inside(sx, sy))
                continue;
            for (int smp = 0; smp < L.msx * L.msy; smp++) {
                uint8_t *p = base + texel_off_sample(L, sx, sy, smp % L.msx, smp / L.msx, 4);
                *p = (uint8_t)((*p & ~m) | ((uint8_t)s[(size_t)row * w + col] & m));
            }
        }
    }
    unlock_surface(L);
    return true;
}

// GL_EXT_packed_depth_stencil DrawPixels: 24_8 values (depth << 8 | stencil)
// written straight into a D24S8 surface, past the depth and stencil tests.
bool write_depth_stencil(GLint x, GLint y, GLsizei w, GLsizei h, const uint32_t *v,
                         bool depthWrite, GLuint stencilMask)
{
    Locked L;
    if (!lock_surface(L, true, true))
        return false;
    if (depth_is16(L.fmt)) {
        unlock_surface(L);
        return false;
    }
    uint32_t m = (depthWrite ? 0xffffff00u : 0u) | (stencilMask & 0xffu);
    uint8_t *base = (uint8_t *)L.lr.pBits;
    for (GLsizei row = 0; row < h; row++) {
        int sy = surf_row(y + row);
        for (GLsizei col = 0; col < w; col++) {
            int sx = x + col;
            if (!inside(sx, sy))
                continue;
            uint32_t s = v[(size_t)row * w + col];
            for (int smp = 0; smp < L.msx * L.msy; smp++) {
                uint32_t *p = (uint32_t *)(base + texel_off_sample(L, sx, sy, smp % L.msx, smp / L.msx, 4));
                *p = (*p & ~m) | (s & m);
            }
        }
    }
    unlock_surface(L);
    return true;
}

// glClear of the rectangle (x, y, w, h) on the CPU, for the bound
// framebuffer object's swizzled surfaces: the NV2A clears a swizzled
// surface only whole (D3D clears a rectangle of one as if it were linear).
// d3dClearFlags: the colour channels (D3DCLEAR_TARGET_*), D3DCLEAR_ZBUFFER,
// D3DCLEAR_STENCIL; stencilMask: the stencil bits written.
bool clear_rect_cpu(GLint x, GLint y, GLsizei w, GLsizei h, DWORD d3dClearFlags, GLuint stencilMask)
{
    Context *c = g_ctx;
    if (d3dClearFlags & D3DCLEAR_TARGET) {
        Locked L;
        if (!lock_surface(L, false, true))
            return false;
        bool sixteen = L.fmt == D3DFMT_R5G6B5 || L.fmt == D3DFMT_LIN_R5G6B5;
        int bpp = sixteen ? 2 : 4;
        uint32_t r8 = (uint32_t)(clampf(c->clearColor[0], 0, 1) * 255.0f + 0.5f);
        uint32_t g8 = (uint32_t)(clampf(c->clearColor[1], 0, 1) * 255.0f + 0.5f);
        uint32_t b8 = (uint32_t)(clampf(c->clearColor[2], 0, 1) * 255.0f + 0.5f);
        uint32_t a8 = (uint32_t)(clampf(c->clearColor[3], 0, 1) * 255.0f + 0.5f);
        uint32_t value, keep;
        if (sixteen) {
            value = ((r8 >> 3) << 11) | ((g8 >> 2) << 5) | (b8 >> 3);
            keep = 0xFFFFu;
            if (d3dClearFlags & D3DCLEAR_TARGET_R) keep &= ~0xF800u;
            if (d3dClearFlags & D3DCLEAR_TARGET_G) keep &= ~0x07E0u;
            if (d3dClearFlags & D3DCLEAR_TARGET_B) keep &= ~0x001Fu;
        } else {
            value = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
            keep = 0xFFFFFFFFu;
            if (d3dClearFlags & D3DCLEAR_TARGET_A) keep &= ~0xFF000000u;
            if (d3dClearFlags & D3DCLEAR_TARGET_R) keep &= ~0x00FF0000u;
            if (d3dClearFlags & D3DCLEAR_TARGET_G) keep &= ~0x0000FF00u;
            if (d3dClearFlags & D3DCLEAR_TARGET_B) keep &= ~0x000000FFu;
        }
        value &= ~keep;
        uint8_t *base = (uint8_t *)L.lr.pBits;
        for (GLsizei row = 0; row < h; row++) {
            int sy = surf_row(y + row);
            for (GLsizei col = 0; col < w; col++) {
                int sx = x + col;
                if (!inside(sx, sy))
                    continue;
                for (int smp = 0; smp < L.msx * L.msy; smp++) {
                    uint8_t *p = base + texel_off_sample(L, sx, sy, smp % L.msx, smp / L.msx, bpp);
                    if (sixteen) {
                        uint16_t v;
                        memcpy(&v, p, 2);
                        v = (uint16_t)((v & keep) | value);
                        memcpy(p, &v, 2);
                    } else {
                        uint32_t v;
                        memcpy(&v, p, 4);
                        v = (v & keep) | value;
                        memcpy(p, &v, 4);
                    }
                }
            }
        }
        unlock_surface(L);
    }
    if (d3dClearFlags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
        Locked L;
        if (!lock_surface(L, true, true))
            return false;
        bool d16 = depth_is16(L.fmt);
        uint8_t *base = (uint8_t *)L.lr.pBits;
        double z = clampf(c->clearDepth, 0, 1);
        uint32_t value = 0, keep = 0xFFFFFFFFu;
        if (d16) {
            if (d3dClearFlags & D3DCLEAR_ZBUFFER) {
                value = (uint32_t)(z * 65535.0 + 0.5);
                keep = 0;
            }
        } else {
            if (d3dClearFlags & D3DCLEAR_ZBUFFER) {
                value |= (uint32_t)(z * 16777215.0 + 0.5) << 8;
                keep &= ~0xFFFFFF00u;
            }
            if (d3dClearFlags & D3DCLEAR_STENCIL) {
                uint32_t m = stencilMask & 0xFFu;
                value |= (uint32_t)c->clearStencil & m;
                keep &= ~m;
            }
        }
        for (GLsizei row = 0; row < h; row++) {
            int sy = surf_row(y + row);
            for (GLsizei col = 0; col < w; col++) {
                int sx = x + col;
                if (!inside(sx, sy))
                    continue;
                for (int smp = 0; smp < L.msx * L.msy; smp++) {
                    uint8_t *p = base + texel_off_sample(L, sx, sy, smp % L.msx, smp / L.msx, d16 ? 2 : 4);
                    if (d16) {
                        if (!keep) {
                            uint16_t v = (uint16_t)value;
                            memcpy(p, &v, 2);
                        }
                    } else {
                        uint32_t v;
                        memcpy(&v, p, 4);
                        v = (v & keep) | value;
                        memcpy(p, &v, 4);
                    }
                }
            }
        }
        unlock_surface(L);
    }
    return true;
}

void pixels_init()
{
    Context *c = g_ctx;
    for (int k = 0; k < 4; k++) {
        c->transferScale[k] = 1.0f;
        c->transferBias[k] = 0.0f;
    }
    for (int k = 0; k < 6; k++) {               // HI, LO, DS, DT, MAG, VIB
        c->nvTransferScale[k] = 1.0f;
        c->nvTransferBias[k] = 0.0f;
    }
    c->depthScale = 1.0f;
    c->depthBias = 0.0f;
    c->zoomX = c->zoomY = 1.0f;
    for (int m = 0; m < 10; m++) {
        c->pixelMapSize[m] = 1;
        c->pixelMap[m][0] = 0.0f;
    }
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glPixelStorei(GLenum pname, GLint param)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    switch (pname) {
    case GL_UNPACK_ALIGNMENT:
    case GL_PACK_ALIGNMENT:
        if (param != 1 && param != 2 && param != 4 && param != 8)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        if (pname == GL_UNPACK_ALIGNMENT) c->unpackAlignment = param;
        else c->packAlignment = param;
        return;
    }
    if (param < 0 && pname != GL_UNPACK_SWAP_BYTES && pname != GL_PACK_SWAP_BYTES &&
        pname != GL_UNPACK_LSB_FIRST && pname != GL_PACK_LSB_FIRST)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    switch (pname) {
    case GL_UNPACK_ROW_LENGTH:  c->unpackRowLength = param; break;
    case GL_UNPACK_SKIP_ROWS:   c->unpackSkipRows = param; break;
    case GL_UNPACK_SKIP_PIXELS: c->unpackSkipPixels = param; break;
    case GL_UNPACK_SWAP_BYTES:  c->unpackSwapBytes = param != 0; break;
    case GL_UNPACK_LSB_FIRST:   c->unpackLsbFirst = param != 0; break;
    case GL_PACK_ROW_LENGTH:    c->packRowLength = param; break;
    case GL_PACK_SKIP_ROWS:     c->packSkipRows = param; break;
    case GL_PACK_SKIP_PIXELS:   c->packSkipPixels = param; break;
    case GL_PACK_SWAP_BYTES:    c->packSwapBytes = param != 0; break;
    case GL_PACK_LSB_FIRST:     c->packLsbFirst = param != 0; break;
    case GL_UNPACK_IMAGE_HEIGHT: c->unpackImageHeight = param; break;
    case GL_UNPACK_SKIP_IMAGES:  c->unpackSkipImages = param; break;
    case GL_PACK_IMAGE_HEIGHT:   c->packImageHeight = param; break;
    case GL_PACK_SKIP_IMAGES:    c->packSkipImages = param; break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glPixelStoref(GLenum pname, GLfloat param)
{
    glPixelStorei(pname, (GLint)(param + (param >= 0 ? 0.5f : -0.5f)));
}

// A double-buffered, mono context: the back buffer and the front one (the
// one on screen, D3D's back buffer -1). GL_FRONT_AND_BACK draws to the back
// buffer only (the NV2A writes one colour surface at a time).
static GLenum colour_buffer(GLenum mode, bool draw)
{
    switch (mode) {
    case GL_BACK: case GL_BACK_LEFT: case GL_LEFT: return GL_BACK;
    case GL_FRONT: case GL_FRONT_LEFT: return GL_FRONT;
    case GL_FRONT_AND_BACK: return draw ? GL_BACK : 0;
    case GL_NONE: return draw ? GL_NONE : 0;
    }
    if (mode >= GL_AUX0 && mode < GL_AUX0 + (GLenum)aux_buffer_count())
        return mode;
    return 0;
}

static bool buffer_enum(GLenum mode)
{
    return mode == GL_NONE || mode == GL_FRONT_LEFT || mode == GL_FRONT_RIGHT ||
           mode == GL_BACK_LEFT || mode == GL_BACK_RIGHT || mode == GL_FRONT ||
           mode == GL_BACK || mode == GL_LEFT || mode == GL_RIGHT ||
           mode == GL_FRONT_AND_BACK || (mode >= GL_AUX0 && mode <= GL_AUX3);
}

void APIENTRY glDrawBuffer(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (g_ctx->fbo) {
        // A framebuffer object: its one colour attachment, or none.
        // EXT_framebuffer_object: INVALID_OPERATION for anything but NONE and
        // COLOR_ATTACHMENT0..MAX_COLOR_ATTACHMENTS-1 (here only 0).
        if (mode != GL_NONE && mode != GL_COLOR_ATTACHMENT0_EXT)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        g_ctx->drawBuffer = mode;
        fbo_buffers_changed();
        apply_color_mask();
        return;
    }
    GLenum b = colour_buffer(mode, true);
    if (!b)
        GL_ERROR_RETURN(buffer_enum(mode) ? GL_INVALID_OPERATION : GL_INVALID_ENUM);
    Context *c = g_ctx;
    // A different surface (front, back or an aux buffer); GL_NONE and
    // GL_BACK draw into the back buffer.
    GLenum oldSurf = c->drawBuffer == GL_NONE ? GL_BACK : c->drawBuffer;
    bool retarget = (b == GL_NONE ? GL_BACK : b) != oldSurf;
    c->drawBuffer = b;
    if (retarget)
        apply_draw_buffer();
    apply_color_mask();                 // GL_NONE writes no colour
}

void APIENTRY glReadBuffer(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (g_ctx->fbo) {
        // EXT_framebuffer_object: INVALID_OPERATION for anything but NONE and
        // COLOR_ATTACHMENT0..MAX_COLOR_ATTACHMENTS-1 (here only 0).
        if (mode != GL_NONE && mode != GL_COLOR_ATTACHMENT0_EXT)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        g_ctx->readBuffer = mode;
        fbo_buffers_changed();
        return;
    }
    GLenum b = colour_buffer(mode, false);
    if (!b)
        GL_ERROR_RETURN(buffer_enum(mode) ? GL_INVALID_OPERATION : GL_INVALID_ENUM);
    g_ctx->readBuffer = b;
}

void APIENTRY glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                           GLenum format, GLenum type, GLvoid *pixels)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    if (c->fboIncomplete)
        GL_ERROR_RETURN(GL_INVALID_FRAMEBUFFER_OPERATION_EXT);
    GLenum err = pixel_format_type_check(format, type, true, true);
    if (err)
        GL_ERROR_RETURN(err);
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (format == GL_COLOR_INDEX)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // RGBA context
    if ((format == GL_DEPTH_COMPONENT && c->depthBits == 0) ||
        (format == GL_STENCIL_INDEX && c->stencilBits == 0) ||
        (format == GL_DEPTH_STENCIL_EXT && (c->depthBits == 0 || c->stencilBits == 0)))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    // Colour with no colour buffer to read (glReadBuffer(GL_NONE)).
    if (format != GL_DEPTH_COMPONENT && format != GL_STENCIL_INDEX && format != GL_DEPTH_STENCIL_EXT &&
        c->readBuffer == GL_NONE)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (width == 0 || height == 0)
        return;
    if (imaging_read_pixels(x, y, width, height, format, type, pixels))
        return;                         // GL_ARB_imaging
    PixelStore ps = pack_store();
    // Pixels outside the window are undefined in GL; they are left as they
    // are in the client buffer, so only the part on the surface is read.
    GLint cx = x, cy = y;
    GLsizei cw = width, ch = height;
    if (!clip_to_buffer(cx, cy, cw, ch, false))
        return;
    size_t n = (size_t)cw * ch;
    if (format == GL_DEPTH_STENCIL_EXT) {
        // 24 bits of depth over 8 of stencil.
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        GLuint *s = (GLuint *)malloc(n * sizeof(GLuint));
        if (!d || !s) { free(d); free(s); GL_ERROR_RETURN(GL_OUT_OF_MEMORY); }
        read_depth(cx, cy, cw, ch, d);
        transfer_depth(d, (GLsizei)n);
        read_stencil(cx, cy, cw, ch, s);
        transfer_stencil(s, (GLsizei)n);
        for (GLsizei r = 0; r < ch; r++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(pixels, width, cy - y + r, format, type, ps, &bit);
            dst += (size_t)(cx - x) * 4;
            for (GLsizei i = 0; i < cw; i++) {
                size_t k = (size_t)r * cw + i;
                uint32_t v = (uint32_t)((double)clampf(d[k], 0.0f, 1.0f) * 16777215.0 + 0.5) << 8 | (s[k] & 0xff);
                store_elem(dst + (size_t)i * 4, 4, ps.swapBytes, v);
            }
        }
        free(d);
        free(s);
        return;
    }
    if (format == GL_DEPTH_COMPONENT) {
        GLfloat *d = (GLfloat *)malloc(n * sizeof(GLfloat));
        if (!d) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        read_depth(cx, cy, cw, ch, d);
        transfer_depth(d, (GLsizei)n);
        for (GLsizei r = 0; r < ch; r++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(pixels, width, cy - y + r, format, type, ps, &bit);
            dst += (size_t)(cx - x) * pixel_bytes(format, type);
            pack_depth_row(d + (size_t)r * cw, cw, type, ps, dst);
        }
        free(d);
        return;
    }
    if (format == GL_STENCIL_INDEX) {
        GLuint *s = (GLuint *)malloc(n * sizeof(GLuint));
        if (!s) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        read_stencil(cx, cy, cw, ch, s);
        transfer_stencil(s, (GLsizei)n);
        for (GLsizei r = 0; r < ch; r++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(pixels, width, cy - y + r, format, type, ps, &bit);
            if (type == GL_BITMAP)
                bit += cx - x;
            else
                dst += (size_t)(cx - x) * pixel_bytes(format, type);
            pack_stencil_row(s + (size_t)r * cw, bit, cw, type, ps, dst);
        }
        free(s);
        return;
    }
    if (read_color_bytes_fast(cx, cy, cw, ch, cx - x, cy - y, width, format, type, ps, pixels))
        return;
    // Everything else goes through float RGBA, a strip of rows at a time so
    // the temporary stays small however large the read.
    GLsizei strip = (GLsizei)(65536 / ((size_t)cw * 4 * sizeof(GLfloat)));
    if (strip < 1) strip = 1;
    if (strip > ch) strip = ch;
    GLfloat *rgba = (GLfloat *)malloc((size_t)cw * strip * 4 * sizeof(GLfloat));
    if (!rgba) GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (GLsizei r0 = 0; r0 < ch; r0 += strip) {
        GLsizei rows = ch - r0 < strip ? ch - r0 : strip;
        read_color_float(cx, cy + r0, cw, rows, rgba);
        transfer_rgba(rgba, cw * rows);
        for (GLsizei r = 0; r < rows; r++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(pixels, width, cy - y + r0 + r, format, type, ps, &bit);
            dst += (size_t)(cx - x) * pixel_bytes(format, type);
            pack_rgba_row(rgba + (size_t)r * cw * 4, cw, format, type, ps, dst, true);
        }
    }
    free(rgba);
}

// ---------------------------------------------------------------------------
// Pixel transfer state
// ---------------------------------------------------------------------------

} // extern "C"

namespace xgl {

static inline int iround(float f) { return (int)(f < 0.0f ? f - 0.5f : f + 0.5f); }

// GL_EXT_packed_depth_stencil: `w` 24_8 pixels as uint32 (depth high, stencil low).
void unpack_24_8_row(const uint8_t *src, GLsizei w, const PixelStore &ps, uint32_t *out)
{
    for (GLsizei i = 0; i < w; i++)
        out[i] = load_elem(src + (size_t)i * 4, 4, ps.swapBytes);
}
void pack_24_8_row(const uint32_t *in, GLsizei w, const PixelStore &ps, uint8_t *dst)
{
    for (GLsizei i = 0; i < w; i++)
        store_elem(dst + (size_t)i * 4, 4, ps.swapBytes, in[i]);
}

// NV_texture_shader images: the components of `w` pixels (hi, lo / ds, dt
// [, mag [, vib]]) as floats, 4 per pixel, after the HI/LO/DS/DT/MAG/VIB
// scale and bias. Signed types convert as GL's signed colour components.
void nv_unpack_row(const uint8_t *src, GLsizei w, GLenum format, GLenum type, const PixelStore &ps,
                   GLfloat *out)
{
    Context *c = g_ctx;
    int n = components_of(format);
    int kind[4];                                      // transfer slots
    if (format == GL_HILO_NV) { kind[0] = 0; kind[1] = 1; }
    else { kind[0] = 2; kind[1] = 3; kind[2] = 4; kind[3] = 5; }
    for (GLsizei i = 0; i < w; i++) {
        GLfloat v[4] = { 0, 0, 0, 0 };
        if (nv_packed_type(type)) {
            uint32_t p = load_elem(src + (size_t)i * 4, 4, ps.swapBytes);
            int8_t c1, c2;
            uint8_t c3, c4;
            if (type == GL_UNSIGNED_INT_S8_S8_8_8_NV) {
                c1 = (int8_t)(p >> 24); c2 = (int8_t)(p >> 16); c3 = (uint8_t)(p >> 8); c4 = (uint8_t)p;
            } else {
                c4 = (uint8_t)(p >> 24); c3 = (uint8_t)(p >> 16); c2 = (int8_t)(p >> 8); c1 = (int8_t)p;
            }
            v[0] = (2.0f * c1 + 1.0f) / 255.0f;
            v[1] = (2.0f * c2 + 1.0f) / 255.0f;
            v[2] = c3 / 255.0f;
            v[3] = c4 / 255.0f;
        } else {
            int size = bytes_of_type(type);
            for (int k = 0; k < n; k++)
                v[k] = elem_to_float(load_elem(src + ((size_t)i * n + k) * size, size, ps.swapBytes), type);
        }
        for (int k = 0; k < n; k++)
            v[k] = v[k] * c->nvTransferScale[kind[k]] + c->nvTransferBias[kind[k]];
        memcpy(out + (size_t)i * 4, v, sizeof(v));
    }
}

// The inverse, for glGetTexImage.
void nv_pack_row(const GLfloat *in, GLsizei w, GLenum format, GLenum type, const PixelStore &ps, uint8_t *dst)
{
    int n = components_of(format);
    for (GLsizei i = 0; i < w; i++) {
        const GLfloat *v = in + (size_t)i * 4;
        if (nv_packed_type(type)) {
            auto s8 = [](GLfloat f) { return (uint32_t)(uint8_t)(int8_t)iround(clampf((255.0f * f - 1.0f) * 0.5f, -128.0f, 127.0f)); };
            auto u8 = [](GLfloat f) { return (uint32_t)iround(clampf(f, 0.0f, 1.0f) * 255.0f); };
            uint32_t p = type == GL_UNSIGNED_INT_S8_S8_8_8_NV
                             ? s8(v[0]) << 24 | s8(v[1]) << 16 | u8(v[2]) << 8 | u8(v[3])
                             : u8(v[3]) << 24 | u8(v[2]) << 16 | s8(v[1]) << 8 | s8(v[0]);
            store_elem(dst + (size_t)i * 4, 4, ps.swapBytes, p);
            continue;
        }
        int size = bytes_of_type(type);
        for (int k = 0; k < n; k++) {
            GLfloat f = v[k];
            uint32_t e;
            switch (type) {
            case GL_UNSIGNED_BYTE:  e = (uint32_t)iround(clampf(f, 0.0f, 1.0f) * 255.0f); break;
            case GL_BYTE:           e = (uint32_t)(uint8_t)(int8_t)iround(clampf((255.0f * f - 1.0f) * 0.5f, -128.0f, 127.0f)); break;
            case GL_UNSIGNED_SHORT: e = (uint32_t)iround(clampf(f, 0.0f, 1.0f) * 65535.0f); break;
            case GL_SHORT:          e = (uint32_t)(uint16_t)(int16_t)iround(clampf((65535.0f * f - 1.0f) * 0.5f, -32768.0f, 32767.0f)); break;
            case GL_UNSIGNED_INT:   e = (uint32_t)(clampf(f, 0.0f, 1.0f) * 4294967295.0); break;
            case GL_INT:            e = (uint32_t)(int32_t)((clampf(f, -1.0f, 1.0f) * 4294967295.0 - 1.0) * 0.5); break;
            default:                memcpy(&e, &f, 4); break;
            }
            store_elem(dst + ((size_t)i * n + k) * size, size, ps.swapBytes, e);
        }
    }
}

} // namespace xgl

extern "C" {

void APIENTRY glPixelTransferf(GLenum pname, GLfloat param)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    switch (pname) {
    case GL_MAP_COLOR:    c->mapColor = param != 0.0f; break;
    case GL_MAP_STENCIL:  c->mapStencil = param != 0.0f; break;
    case GL_INDEX_SHIFT:  c->indexShift = (GLint)param; break;
    case GL_INDEX_OFFSET: c->indexOffset = (GLint)param; break;
    case GL_RED_SCALE:    c->transferScale[0] = param; break;
    case GL_GREEN_SCALE:  c->transferScale[1] = param; break;
    case GL_BLUE_SCALE:   c->transferScale[2] = param; break;
    case GL_ALPHA_SCALE:  c->transferScale[3] = param; break;
    case GL_RED_BIAS:     c->transferBias[0] = param; break;
    case GL_GREEN_BIAS:   c->transferBias[1] = param; break;
    case GL_BLUE_BIAS:    c->transferBias[2] = param; break;
    case GL_ALPHA_BIAS:   c->transferBias[3] = param; break;
    case GL_DEPTH_SCALE:  c->depthScale = param; break;
    case GL_DEPTH_BIAS:   c->depthBias = param; break;
    // GL_ARB_imaging
    case GL_POST_CONVOLUTION_RED_SCALE: case GL_POST_CONVOLUTION_GREEN_SCALE:
    case GL_POST_CONVOLUTION_BLUE_SCALE: case GL_POST_CONVOLUTION_ALPHA_SCALE:
        c->img.postConvScale[pname - GL_POST_CONVOLUTION_RED_SCALE] = param; break;
    case GL_POST_CONVOLUTION_RED_BIAS: case GL_POST_CONVOLUTION_GREEN_BIAS:
    case GL_POST_CONVOLUTION_BLUE_BIAS: case GL_POST_CONVOLUTION_ALPHA_BIAS:
        c->img.postConvBias[pname - GL_POST_CONVOLUTION_RED_BIAS] = param; break;
    case GL_POST_COLOR_MATRIX_RED_SCALE: case GL_POST_COLOR_MATRIX_GREEN_SCALE:
    case GL_POST_COLOR_MATRIX_BLUE_SCALE: case GL_POST_COLOR_MATRIX_ALPHA_SCALE:
        c->img.postCMScale[pname - GL_POST_COLOR_MATRIX_RED_SCALE] = param; break;
    case GL_POST_COLOR_MATRIX_RED_BIAS: case GL_POST_COLOR_MATRIX_GREEN_BIAS:
    case GL_POST_COLOR_MATRIX_BLUE_BIAS: case GL_POST_COLOR_MATRIX_ALPHA_BIAS:
        c->img.postCMBias[pname - GL_POST_COLOR_MATRIX_RED_BIAS] = param; break;
    case GL_HI_SCALE_NV: case GL_LO_SCALE_NV: case GL_DS_SCALE_NV: case GL_DT_SCALE_NV:
    case GL_MAGNITUDE_SCALE_NV: case GL_VIBRANCE_SCALE_NV:
        c->nvTransferScale[pname - GL_HI_SCALE_NV] = param; break;
    case GL_HI_BIAS_NV: case GL_LO_BIAS_NV: case GL_DS_BIAS_NV: case GL_DT_BIAS_NV:
    case GL_MAGNITUDE_BIAS_NV: case GL_VIBRANCE_BIAS_NV:
        c->nvTransferBias[pname - GL_HI_BIAS_NV] = param; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glPixelTransferi(GLenum pname, GLint param)
{
    glPixelTransferf(pname, (GLfloat)param);
}

void APIENTRY glPixelZoom(GLfloat xfactor, GLfloat yfactor)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->zoomX = xfactor;
    g_ctx->zoomY = yfactor;
}

static int map_index(GLenum map)
{
    if (map < GL_PIXEL_MAP_I_TO_I || map > GL_PIXEL_MAP_A_TO_A)
        return -1;
    return (int)(map - GL_PIXEL_MAP_I_TO_I);
}

static bool map_is_index(int m) { return m == MAP_I_TO_I || m == MAP_S_TO_S; }

static void pixel_map(GLenum map, GLsizei size, const GLfloat *values)
{
    CHECK_NOT_IN_BEGIN();
    int m = map_index(map);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (size < 1 || size > kMaxPixelMap)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (m <= MAP_I_TO_A && (size & (size - 1)))
        GL_ERROR_RETURN(GL_INVALID_VALUE);       // index maps: power of two
    Context *c = g_ctx;
    c->pixelMapSize[m] = size;
    for (GLsizei i = 0; i < size; i++)
        c->pixelMap[m][i] = map_is_index(m) ? values[i] : clampf(values[i], 0.0f, 1.0f);
}

void APIENTRY glPixelMapfv(GLenum map, GLsizei mapsize, const GLfloat *values)
{
    pixel_map(map, mapsize, values);
}

void APIENTRY glPixelMapuiv(GLenum map, GLsizei mapsize, const GLuint *values)
{
    GLfloat f[kMaxPixelMap];
    int m = map_index(map);
    GLsizei n = mapsize < 0 ? 0 : (mapsize > kMaxPixelMap ? kMaxPixelMap : mapsize);
    for (GLsizei i = 0; i < n; i++)
        f[i] = (m >= 0 && map_is_index(m)) ? (GLfloat)values[i] : (GLfloat)(values[i] / 4294967295.0);
    pixel_map(map, mapsize, f);
}

void APIENTRY glPixelMapusv(GLenum map, GLsizei mapsize, const GLushort *values)
{
    GLfloat f[kMaxPixelMap];
    int m = map_index(map);
    GLsizei n = mapsize < 0 ? 0 : (mapsize > kMaxPixelMap ? kMaxPixelMap : mapsize);
    for (GLsizei i = 0; i < n; i++)
        f[i] = (m >= 0 && map_is_index(m)) ? (GLfloat)values[i] : values[i] / 65535.0f;
    pixel_map(map, mapsize, f);
}

void APIENTRY glGetPixelMapfv(GLenum map, GLfloat *values)
{
    CHECK_NOT_IN_BEGIN();
    int m = map_index(map);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    memcpy(values, g_ctx->pixelMap[m], sizeof(GLfloat) * (size_t)g_ctx->pixelMapSize[m]);
}

void APIENTRY glGetPixelMapuiv(GLenum map, GLuint *values)
{
    CHECK_NOT_IN_BEGIN();
    int m = map_index(map);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    for (int i = 0; i < g_ctx->pixelMapSize[m]; i++) {
        GLfloat f = g_ctx->pixelMap[m][i];
        values[i] = map_is_index(m) ? (GLuint)f : (GLuint)((double)f * 4294967295.0 + 0.5);
    }
}

void APIENTRY glGetPixelMapusv(GLenum map, GLushort *values)
{
    CHECK_NOT_IN_BEGIN();
    int m = map_index(map);
    if (m < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    for (int i = 0; i < g_ctx->pixelMapSize[m]; i++) {
        GLfloat f = g_ctx->pixelMap[m][i];
        values[i] = map_is_index(m) ? (GLushort)f : (GLushort)(f * 65535.0f + 0.5f);
    }
}

} // extern "C"
