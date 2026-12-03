/*
 * libgl: the GL 1.2 imaging subset (GL_ARB_imaging) -- colour tables,
 * convolution, the colour matrix, histogram and minmax -- on the CPU (the
 * NV2A has no hardware for any of it).
 *
 * They are pixel-transfer stages (GL 1.5 section 3.6.5, the imaging
 * subset's order): after the scale/bias and maps come the colour table,
 * convolution with the post-convolution scale/bias, the post-convolution
 * colour table, the colour matrix with its scale/bias, the post-colour-
 * matrix colour table, histogram and minmax. While any of them is on, the
 * pixel paths (glDrawPixels, glReadPixels, glCopyPixels, glTexImage*,
 * glTexSubImage*, glCopyTex*) hand their image here first: it becomes
 * float RGBA (with the usual pixel transfer), goes through the stages, and
 * the path then runs on the result as plain GL_RGBA/GL_FLOAT with pixel
 * transfer bypassed (imaging_begin_bypass), so every existing path, GPU
 * ones included, stays as it is.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include "gl_pixels.h"

namespace xgl {

enum { T_COLOR, T_POST_CONV, T_POST_CM };   // colour tables
enum { C_1D, C_2D, C_SEP };                  // convolution filters

static int table_index(GLenum target, bool *proxy)
{
    *proxy = false;
    switch (target) {
    case GL_COLOR_TABLE: return T_COLOR;
    case GL_POST_CONVOLUTION_COLOR_TABLE: return T_POST_CONV;
    case GL_POST_COLOR_MATRIX_COLOR_TABLE: return T_POST_CM;
    case GL_PROXY_COLOR_TABLE: *proxy = true; return T_COLOR;
    case GL_PROXY_POST_CONVOLUTION_COLOR_TABLE: *proxy = true; return T_POST_CONV;
    case GL_PROXY_POST_COLOR_MATRIX_COLOR_TABLE: *proxy = true; return T_POST_CM;
    }
    return -1;
}

bool imaging_table_target(GLenum target)
{
    bool proxy;
    return table_index(target, &proxy) >= 0;
}

static int conv_index(GLenum target)
{
    switch (target) {
    case GL_CONVOLUTION_1D: return C_1D;
    case GL_CONVOLUTION_2D: return C_2D;
    case GL_SEPARABLE_2D: return C_SEP;
    }
    return -1;
}

// The base format of an imaging internal format (tables, filters,
// histogram, minmax), or 0.
static GLenum imaging_base(GLenum f)
{
    switch (f) {
    case GL_ALPHA: case GL_ALPHA4: case GL_ALPHA8: case GL_ALPHA12: case GL_ALPHA16:
        return GL_ALPHA;
    case 1: case GL_LUMINANCE: case GL_LUMINANCE4: case GL_LUMINANCE8: case GL_LUMINANCE12:
    case GL_LUMINANCE16:
        return GL_LUMINANCE;
    case 2: case GL_LUMINANCE_ALPHA: case GL_LUMINANCE4_ALPHA4: case GL_LUMINANCE6_ALPHA2:
    case GL_LUMINANCE8_ALPHA8: case GL_LUMINANCE12_ALPHA4: case GL_LUMINANCE12_ALPHA12:
    case GL_LUMINANCE16_ALPHA16:
        return GL_LUMINANCE_ALPHA;
    case GL_INTENSITY: case GL_INTENSITY4: case GL_INTENSITY8: case GL_INTENSITY12: case GL_INTENSITY16:
        return GL_INTENSITY;
    case 3: case GL_RGB: case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5: case GL_RGB8: case GL_RGB10:
    case GL_RGB12: case GL_RGB16:
        return GL_RGB;
    case 4: case GL_RGBA: case GL_RGBA2: case GL_RGBA4: case GL_RGB5_A1: case GL_RGBA8: case GL_RGB10_A2:
    case GL_RGBA12: case GL_RGBA16:
        return GL_RGBA;
    }
    return 0;
}

// Which of R, G, B, A a base format has (luminance and intensity stand in
// for the colour channels, intensity for alpha too).
static void base_mask(GLenum base, bool m[4])
{
    m[0] = m[1] = m[2] = base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY ||
                         base == GL_RGB || base == GL_RGBA;
    m[3] = base == GL_ALPHA || base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY || base == GL_RGBA;
}

// RGBA to the base format's components, spread back over RGBA (L and I
// from red), as tables and filters keep them.
static void to_base(GLenum base, const GLfloat *in, GLfloat *out)
{
    switch (base) {
    case GL_ALPHA: out[0] = out[1] = out[2] = 0.0f; out[3] = in[3]; break;
    case GL_LUMINANCE: out[0] = out[1] = out[2] = in[0]; out[3] = 1.0f; break;
    case GL_LUMINANCE_ALPHA: out[0] = out[1] = out[2] = in[0]; out[3] = in[3]; break;
    case GL_INTENSITY: out[0] = out[1] = out[2] = out[3] = in[0]; break;
    case GL_RGB: out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; out[3] = 1.0f; break;
    default: memcpy(out, in, 4 * sizeof(GLfloat)); break;
    }
}

static bool is_colour_format(GLenum format)
{
    switch (format) {
    case GL_RED: case GL_GREEN: case GL_BLUE: case GL_ALPHA: case GL_RGB: case GL_RGBA: case GL_BGR:
    case GL_BGRA: case GL_LUMINANCE: case GL_LUMINANCE_ALPHA:
        return true;
    }
    return false;
}

static bool pow2(GLsizei v)
{
    return v > 0 && (v & (v - 1)) == 0;
}

static bool identity4(const Mat4 &m)
{
    for (int i = 0; i < 16; i++)
        if (m.m[i] != ((i % 5) == 0 ? 1.0f : 0.0f))
            return false;
    return true;
}

static bool default_scale_bias(const GLfloat *s, const GLfloat *b)
{
    for (int k = 0; k < 4; k++)
        if (s[k] != 1.0f || b[k] != 0.0f)
            return false;
    return true;
}

// Whether the colour matrix stage changes anything.
static bool colour_matrix_active(const ImagingState &im)
{
    return !identity4(im.colorMatrix[im.colorMatrixDepth]) ||
           !default_scale_bias(im.postCMScale, im.postCMBias);
}

static bool convolution_active(const ImagingState &im, int dims)
{
    if (dims == 1)
        return im.convOn[C_1D];
    if (dims == 2)
        return im.convOn[C_2D] || im.convOn[C_SEP];
    return false;
}

bool imaging_active(int dims)
{
    const Context *c = g_ctx;
    if (c->imagingBypass)
        return false;
    const ImagingState &im = c->img;
    return (im.tableOn[T_COLOR] && im.table[T_COLOR].width) ||
           (im.tableOn[T_POST_CONV] && im.table[T_POST_CONV].width) ||
           (im.tableOn[T_POST_CM] && im.table[T_POST_CM].width) || convolution_active(im, dims) ||
           colour_matrix_active(im) || im.histOn || im.minmaxOn;
}

void imaging_defaults(Context *c)
{
    ImagingState &im = c->img;
    memset(&im, 0, sizeof(im));
    for (int t = 0; t < 3; t++) {
        for (int k = 0; k < 4; k++) {
            im.table[t].scale[k] = 1.0f;
            im.proxyTable[t].scale[k] = 1.0f;
        }
        im.table[t].ifmt = im.proxyTable[t].ifmt = GL_RGBA;
        im.conv[t].ifmt = GL_RGBA;
        im.conv[t].borderMode = GL_REDUCE;
        for (int k = 0; k < 4; k++)
            im.conv[t].scale[k] = 1.0f;
    }
    for (int k = 0; k < 4; k++) {
        im.postConvScale[k] = 1.0f;
        im.postCMScale[k] = 1.0f;
    }
    for (int i = 0; i < kColorMatrixDepth; i++)
        mat_identity(im.colorMatrix[i]);
    im.histFmt = im.proxyHistFmt = GL_RGBA;
    im.minmaxFmt = GL_RGBA;
    for (int k = 0; k < 4; k++) {
        im.minv[k] = 3.402823466e+38f;
        im.maxv[k] = -3.402823466e+38f;
    }
}

// ---------------------------------------------------------------------------
// Getting images in: client data and the read buffer, as float RGBA
// ---------------------------------------------------------------------------

// The client image (w x h x d, the unpack state) as float RGBA, with the
// usual pixel transfer (scale/bias, maps, index to RGBA).
static GLfloat *unpack_float_image(GLsizei w, GLsizei h, GLsizei d, GLenum format, GLenum type,
                                   const void *pixels)
{
    Context *c = g_ctx;
    GLfloat *out = (GLfloat *)malloc((size_t)w * h * d * 4 * sizeof(GLfloat) + 16);
    if (!out)
        return nullptr;
    PixelStore ps = unpack_store();
    GLsizei rows = c->unpackImageHeight > 0 ? c->unpackImageHeight : h;
    int bit0;
    size_t rowBytes = (size_t)(pixel_row(pixels, w, 1, format, type, ps, &bit0) -
                               pixel_row(pixels, w, 0, format, type, ps, &bit0));
    size_t imageBytes = rowBytes * (size_t)rows;
    for (GLsizei k = 0; k < d; k++) {
        const uint8_t *img = (const uint8_t *)pixels + (size_t)(d > 1 ? c->unpackSkipImages + k : 0) * imageBytes;
        for (GLsizei y = 0; y < h; y++) {
            int bit = 0;
            const uint8_t *row = pixel_row(img, w, y, format, type, ps, &bit);
            unpack_rgba_row(row, bit, w, format, type, ps, out + ((size_t)k * h + y) * w * 4, true);
        }
    }
    return out;
}

static GLfloat *read_float_image(GLint x, GLint y, GLsizei w, GLsizei h)
{
    GLfloat *out = (GLfloat *)malloc((size_t)w * h * 4 * sizeof(GLfloat) + 16);
    if (!out)
        return nullptr;
    if (!read_color_float(x, y, w, h, out)) {
        free(out);
        return nullptr;
    }
    transfer_rgba(out, w * h);
    return out;
}

// ---------------------------------------------------------------------------
// The stages
// ---------------------------------------------------------------------------

static inline GLfloat clamp01(GLfloat v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static void table_lookup(const ColorTable &t, GLfloat *px, size_t n)
{
    if (!t.width || !t.data)
        return;
    bool m[4];
    base_mask(t.base, m);
    GLfloat top = (GLfloat)(t.width - 1);
    for (size_t i = 0; i < n; i++, px += 4)
        for (int k = 0; k < 4; k++)
            if (m[k]) {
                int idx = (int)(clamp01(px[k]) * top + 0.5f);
                px[k] = t.data[idx * 4 + k];
            }
}

// One output pixel of a convolution (REDUCE: the filter's corner at (i, j);
// the border modes: its centre).
static GLfloat *convolve(const ConvFilter &f, int which, const GLfloat *src, GLsizei w, GLsizei h,
                         GLsizei *ow, GLsizei *oh)
{
    GLsizei fw = f.w, fh = which == C_1D ? 1 : f.h;
    bool reduce = f.borderMode == GL_REDUCE;
    GLsizei nw = reduce ? w - fw + 1 : w, nh = reduce ? h - fh + 1 : h;
    if (nw < 0) nw = 0;
    if (nh < 0) nh = 0;
    *ow = nw;
    *oh = nh;
    GLfloat *out = (GLfloat *)malloc((size_t)(nw ? nw : 1) * (nh ? nh : 1) * 4 * sizeof(GLfloat));
    if (!out)
        return nullptr;
    bool m[4];
    base_mask(f.base, m);
    GLsizei cw = reduce ? 0 : fw / 2, ch = reduce ? 0 : fh / 2;
    GLsizei kw = reduce ? fw / 2 : 0, kh = reduce ? fh / 2 : 0;   // a reduced image's pass-through pixel
    for (GLsizei j = 0; j < nh; j++)
        for (GLsizei i = 0; i < nw; i++) {
            GLfloat sum[4] = { 0, 0, 0, 0 };
            for (GLsizei n = 0; n < fh; n++)
                for (GLsizei mm = 0; mm < fw; mm++) {
                    GLsizei sx = i + mm - cw, sy = j + n - ch;
                    const GLfloat *s;
                    if (sx < 0 || sy < 0 || sx >= w || sy >= h) {
                        if (f.borderMode == GL_CONSTANT_BORDER) {
                            s = f.borderColor;
                        } else {             // REPLICATE_BORDER
                            sx = sx < 0 ? 0 : (sx >= w ? w - 1 : sx);
                            sy = sy < 0 ? 0 : (sy >= h ? h - 1 : sy);
                            s = src + ((size_t)sy * w + sx) * 4;
                        }
                    } else {
                        s = src + ((size_t)sy * w + sx) * 4;
                    }
                    GLfloat wgt[4];
                    if (which == C_SEP) {
                        for (int k = 0; k < 4; k++)
                            wgt[k] = f.data[mm * 4 + k] * f.column[n * 4 + k];
                    } else {
                        memcpy(wgt, f.data + ((size_t)n * fw + mm) * 4, sizeof(wgt));
                    }
                    for (int k = 0; k < 4; k++)
                        sum[k] += s[k] * wgt[k];
                }
            GLfloat *o = out + ((size_t)j * nw + i) * 4;
            const GLfloat *keep = src + ((size_t)(j + kh) * w + (i + kw)) * 4;
            for (int k = 0; k < 4; k++)
                o[k] = m[k] ? sum[k] : keep[k];
        }
    return out;
}

// Runs the imaging stages on a float RGBA image (in place or into a new
// buffer, which is returned; the input is then freed). *sink: a histogram
// or minmax sink consumed the pixels.
static GLfloat *process(GLfloat *px, GLsizei &w, GLsizei &h, GLsizei d, int dims, bool *sink)
{
    Context *c = g_ctx;
    ImagingState &im = c->img;
    *sink = false;
    size_t n = (size_t)w * h * d;
    if (im.tableOn[T_COLOR])
        table_lookup(im.table[T_COLOR], px, n);
    if (convolution_active(im, dims) && d == 1) {
        int which = dims == 1 ? C_1D : (im.convOn[C_2D] ? C_2D : C_SEP);
        const ConvFilter &f = im.conv[which];
        if (f.w > 0 && (which == C_1D || f.h > 0)) {
            GLsizei nw, nh;
            GLfloat *o = convolve(f, which, px, w, h, &nw, &nh);
            if (o) {
                free(px);
                px = o;
                w = nw;
                h = nh;
                n = (size_t)w * h;
            }
        }
        for (size_t i = 0; i < n; i++)
            for (int k = 0; k < 4; k++)
                px[i * 4 + k] = px[i * 4 + k] * im.postConvScale[k] + im.postConvBias[k];
    }
    if (im.tableOn[T_POST_CONV])
        table_lookup(im.table[T_POST_CONV], px, n);
    if (colour_matrix_active(im)) {
        const Mat4 &m = im.colorMatrix[im.colorMatrixDepth];
        for (size_t i = 0; i < n; i++) {
            GLfloat *p = px + i * 4, v[4];
            for (int k = 0; k < 4; k++)
                v[k] = m.m[k] * p[0] + m.m[4 + k] * p[1] + m.m[8 + k] * p[2] + m.m[12 + k] * p[3];
            for (int k = 0; k < 4; k++)
                p[k] = v[k] * im.postCMScale[k] + im.postCMBias[k];
        }
    }
    if (im.tableOn[T_POST_CM])
        table_lookup(im.table[T_POST_CM], px, n);
    if (im.histOn && im.histWidth) {
        bool m[4];
        base_mask(im.histFmt, m);
        GLfloat top = (GLfloat)(im.histWidth - 1);
        for (size_t i = 0; i < n; i++)
            for (int k = 0; k < 4; k++)
                if (m[k])
                    im.hist[k][(int)(clamp01(px[i * 4 + k]) * top + 0.5f)]++;
        if (im.histSink) {
            *sink = true;
            return px;
        }
    }
    if (im.minmaxOn) {
        bool m[4];
        base_mask(im.minmaxFmt, m);
        for (size_t i = 0; i < n; i++)
            for (int k = 0; k < 4; k++)
                if (m[k]) {
                    GLfloat v = px[i * 4 + k];
                    if (v < im.minv[k]) im.minv[k] = v;
                    if (v > im.maxv[k]) im.maxv[k] = v;
                }
        if (im.minmaxSink)
            *sink = true;
    }
    return px;
}

// ---------------------------------------------------------------------------
// Running a path on the processed image
// ---------------------------------------------------------------------------

struct Bypass {
    GLint align, rowLength, skipRows, skipPixels, imageHeight, skipImages;
    bool swap, lsb;
};

static void bypass_begin(Bypass &b)
{
    Context *c = g_ctx;
    b = { c->unpackAlignment, c->unpackRowLength, c->unpackSkipRows, c->unpackSkipPixels,
          c->unpackImageHeight, c->unpackSkipImages, c->unpackSwapBytes, c->unpackLsbFirst };
    c->unpackAlignment = 4;
    c->unpackRowLength = c->unpackSkipRows = c->unpackSkipPixels = 0;
    c->unpackImageHeight = c->unpackSkipImages = 0;
    c->unpackSwapBytes = c->unpackLsbFirst = false;
    c->imagingBypass++;
}

static void bypass_end(const Bypass &b)
{
    Context *c = g_ctx;
    c->unpackAlignment = b.align;
    c->unpackRowLength = b.rowLength;
    c->unpackSkipRows = b.skipRows;
    c->unpackSkipPixels = b.skipPixels;
    c->unpackImageHeight = b.imageHeight;
    c->unpackSkipImages = b.skipImages;
    c->unpackSwapBytes = b.swap;
    c->unpackLsbFirst = b.lsb;
    c->imagingBypass--;
}

bool imaging_draw_pixels(GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels)
{
    if (!imaging_active(2) || !pixels || w <= 0 || h <= 0)
        return false;
    if (!is_colour_format(format) && format != GL_COLOR_INDEX)
        return false;
    if (pixel_format_type_check(format, type, false, true))
        return false;
    GLfloat *img = unpack_float_image(w, h, 1, format, type, pixels);
    if (!img)
        return false;
    bool sink;
    img = process(img, w, h, 1, 2, &sink);
    if (!sink && w > 0 && h > 0) {
        Bypass b;
        bypass_begin(b);
        glDrawPixels(w, h, GL_RGBA, GL_FLOAT, img);
        bypass_end(b);
    }
    free(img);
    return true;
}

bool imaging_copy_pixels(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (!imaging_active(2) || w <= 0 || h <= 0)
        return false;
    GLfloat *img = read_float_image(x, y, w, h);
    if (!img)
        return false;
    bool sink;
    img = process(img, w, h, 1, 2, &sink);
    if (!sink && w > 0 && h > 0) {
        Bypass b;
        bypass_begin(b);
        glDrawPixels(w, h, GL_RGBA, GL_FLOAT, img);
        bypass_end(b);
    }
    free(img);
    return true;
}

bool imaging_read_pixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels)
{
    if (!imaging_active(2) || !pixels || w <= 0 || h <= 0 || !is_colour_format(format))
        return false;
    GLfloat *img = read_float_image(x, y, w, h);
    if (!img)
        return false;
    bool sink;
    img = process(img, w, h, 1, 2, &sink);
    if (!sink) {
        PixelStore ps = pack_store();
        for (GLsizei r = 0; r < h; r++) {
            int bit;
            uint8_t *dst = (uint8_t *)pixel_row(pixels, w, r, format, type, ps, &bit);
            GLfloat *row = img + (size_t)r * w * 4;
            for (GLsizei i = 0; i < w * 4; i++)
                row[i] = clamp01(row[i]);   // glReadPixels clamps colours
            pack_rgba_row(row, w, format, type, ps, dst, true);
        }
    }
    free(img);
    return true;
}

// Texture images: dims 1, 2 or 3 (convolution only for 1D and 2D images).
GLfloat *imaging_tex_image(int dims, GLsizei &w, GLsizei &h, GLsizei d, GLenum format, GLenum type,
                           const void *pixels, bool *sinkOut)
{
    *sinkOut = false;
    if (!imaging_active(dims) || !pixels || w <= 0 || h <= 0 || d <= 0 || !is_colour_format(format) ||
        pixel_format_type_check(format, type, false, false))
        return nullptr;
    GLfloat *img = unpack_float_image(w, h, d, format, type, pixels);
    if (!img)
        return nullptr;
    return process(img, w, h, d, dims, sinkOut);
}

GLfloat *imaging_copy_tex(int dims, GLint x, GLint y, GLsizei &w, GLsizei &h, bool *sinkOut)
{
    *sinkOut = false;
    if (!imaging_active(dims) || w <= 0 || h <= 0)
        return nullptr;
    GLfloat *img = read_float_image(x, y, w, h);
    if (!img)
        return nullptr;
    return process(img, w, h, 1, dims, sinkOut);
}

void imaging_bypass(bool on)
{
    static Bypass s_b;
    if (on)
        bypass_begin(s_b);
    else
        bypass_end(s_b);
}

// ---------------------------------------------------------------------------
// Colour tables
// ---------------------------------------------------------------------------

static void table_store(ColorTable &t, GLint ifmt, GLenum base, GLsizei width, const GLfloat *rgba)
{
    free(t.data);
    t.data = nullptr;
    t.ifmt = ifmt;
    t.base = base;
    t.width = width;
    if (!width || !rgba)
        return;
    t.data = (GLfloat *)malloc((size_t)width * 4 * sizeof(GLfloat));
    if (!t.data) {
        t.width = 0;
        set_error(GL_OUT_OF_MEMORY);
        return;
    }
    for (GLsizei i = 0; i < width; i++) {
        GLfloat v[4];
        for (int k = 0; k < 4; k++)
            v[k] = clamp01(rgba[i * 4 + k] * t.scale[k] + t.bias[k]);
        to_base(base, v, t.data + i * 4);
    }
}

// Shared by glColorTable and glCopyColorTable once the image is float RGBA.
static void color_table(GLenum target, GLint ifmt, GLsizei width, const GLfloat *rgba)
{
    Context *c = g_ctx;
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum base = imaging_base((GLenum)ifmt);
    if (!base)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (width < 0 || (width && !pow2(width)))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    ColorTable &ct = proxy ? c->img.proxyTable[t] : c->img.table[t];
    if (width > kMaxColorTableWidth) {
        if (proxy) {
            ct.width = 0;
            ct.ifmt = 0;
            ct.base = 0;
            return;
        }
        GL_ERROR_RETURN(GL_TABLE_TOO_LARGE);
    }
    if (proxy) {
        ct.width = width;
        ct.ifmt = ifmt;
        ct.base = base;
        return;
    }
    table_store(ct, ifmt, base, width, rgba);
}

void imaging_color_table(GLenum target, GLenum ifmt, GLsizei width, GLenum format, GLenum type,
                         const void *table)
{
    bool proxy;
    if (table_index(target, &proxy) < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    GLfloat *rgba = nullptr;
    if (!proxy && table && width > 0 && width <= kMaxColorTableWidth) {
        rgba = unpack_float_image(width, 1, 1, format, type, table);
        if (!rgba)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    color_table(target, (GLint)ifmt, width, rgba);
    free(rgba);
}

void imaging_copy_color_table(GLenum target, GLenum ifmt, GLint x, GLint y, GLsizei width)
{
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0 || proxy)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat *rgba = nullptr;
    if (width > 0 && width <= kMaxColorTableWidth) {
        rgba = read_float_image(x, y, width, 1);
        if (!rgba)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    color_table(target, (GLint)ifmt, width, rgba);
    free(rgba);
}

static void color_sub_table(GLenum target, GLsizei start, GLsizei count, const GLfloat *rgba)
{
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0 || proxy)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ColorTable &ct = g_ctx->img.table[t];
    if (start < 0 || count < 0 || start + count > ct.width)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < count; i++) {
        GLfloat v[4];
        for (int k = 0; k < 4; k++)
            v[k] = clamp01(rgba[i * 4 + k] * ct.scale[k] + ct.bias[k]);
        to_base(ct.base, v, ct.data + (start + i) * 4);
    }
}

void imaging_color_sub_table(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                             const void *data)
{
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (count <= 0 || !data)
        return;
    GLfloat *rgba = unpack_float_image(count, 1, 1, format, type, data);
    if (!rgba)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    color_sub_table(target, start, count, rgba);
    free(rgba);
}

void imaging_copy_color_sub_table(GLenum target, GLsizei start, GLint x, GLint y, GLsizei width)
{
    if (width <= 0)
        return;
    GLfloat *rgba = read_float_image(x, y, width, 1);
    if (!rgba)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    color_sub_table(target, start, width, rgba);
    free(rgba);
}

// Packs a 1 x n image of float RGBA with the pack state.
static void pack_line(const GLfloat *rgba, GLsizei n, GLenum format, GLenum type, void *dst)
{
    PixelStore ps = pack_store();
    int bit;
    uint8_t *d = (uint8_t *)pixel_row(dst, n, 0, format, type, ps, &bit);
    pack_rgba_row(rgba, n, format, type, ps, d, false);
}

void imaging_get_color_table(GLenum target, GLenum format, GLenum type, void *data)
{
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0 || proxy)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    const ColorTable &ct = g_ctx->img.table[t];
    if (!ct.width || !data)
        return;
    GLfloat *rgba = (GLfloat *)malloc((size_t)ct.width * 4 * sizeof(GLfloat));
    if (!rgba)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (GLsizei i = 0; i < ct.width; i++)
        to_base(ct.base, ct.data + i * 4, rgba + i * 4);   // absent components: 0 (alpha 1)
    pack_line(rgba, ct.width, format, type, data);
    free(rgba);
}

static int base_size(GLenum base, int which)   // which: 0-3 RGBA, 4 L, 5 I
{
    switch (which) {
    case 0: case 1: case 2: return (base == GL_RGB || base == GL_RGBA) ? 32 : 0;
    case 3: return (base == GL_ALPHA || base == GL_LUMINANCE_ALPHA || base == GL_RGBA) ? 32 : 0;
    case 4: return (base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA) ? 32 : 0;
    case 5: return base == GL_INTENSITY ? 32 : 0;
    }
    return 0;
}

// fv: float results; returns the number of values (0 = error raised).
static int color_table_param(GLenum target, GLenum pname, GLfloat *out)
{
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    const ColorTable &ct = proxy ? g_ctx->img.proxyTable[t] : g_ctx->img.table[t];
    switch (pname) {
    case GL_COLOR_TABLE_SCALE: memcpy(out, ct.scale, 4 * sizeof(GLfloat)); return 4;
    case GL_COLOR_TABLE_BIAS: memcpy(out, ct.bias, 4 * sizeof(GLfloat)); return 4;
    case GL_COLOR_TABLE_FORMAT: out[0] = (GLfloat)ct.ifmt; return 1;
    case GL_COLOR_TABLE_WIDTH: out[0] = (GLfloat)ct.width; return 1;
    case GL_COLOR_TABLE_RED_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 0) : 0); return 1;
    case GL_COLOR_TABLE_GREEN_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 1) : 0); return 1;
    case GL_COLOR_TABLE_BLUE_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 2) : 0); return 1;
    case GL_COLOR_TABLE_ALPHA_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 3) : 0); return 1;
    case GL_COLOR_TABLE_LUMINANCE_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 4) : 0); return 1;
    case GL_COLOR_TABLE_INTENSITY_SIZE: out[0] = (GLfloat)(ct.width ? base_size(ct.base, 5) : 0); return 1;
    }
    set_error(GL_INVALID_ENUM);
    return 0;
}

void imaging_get_color_table_param(GLenum target, GLenum pname, GLfloat *fv, GLint *iv)
{
    GLfloat v[4];
    int n = color_table_param(target, pname, v);
    for (int i = 0; i < n; i++) {
        if (fv) fv[i] = v[i];
        if (iv) iv[i] = (GLint)v[i];
    }
}

void imaging_color_table_param(GLenum target, GLenum pname, const GLfloat *v)
{
    bool proxy;
    int t = table_index(target, &proxy);
    if (t < 0 || proxy)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ColorTable &ct = g_ctx->img.table[t];
    if (pname == GL_COLOR_TABLE_SCALE)
        memcpy(ct.scale, v, 4 * sizeof(GLfloat));
    else if (pname == GL_COLOR_TABLE_BIAS)
        memcpy(ct.bias, v, 4 * sizeof(GLfloat));
    else
        GL_ERROR_RETURN(GL_INVALID_ENUM);
}

// ---------------------------------------------------------------------------
// Convolution filters
// ---------------------------------------------------------------------------

static void filter_store(ConvFilter &f, GLenum ifmt, GLenum base, GLsizei w, GLsizei h, const GLfloat *rgba,
                         const GLfloat *column)
{
    f.ifmt = ifmt;
    f.base = base;
    f.w = w;
    f.h = h;
    GLsizei n = column ? w : w * h;          // separable: w row entries, h column entries
    for (GLsizei i = 0; i < n; i++) {
        GLfloat v[4];
        for (int k = 0; k < 4; k++)
            v[k] = rgba[i * 4 + k] * f.scale[k] + f.bias[k];
        to_base(base, v, f.data + i * 4);
    }
    if (column)
        for (GLsizei i = 0; i < h; i++) {
            GLfloat v[4];
            for (int k = 0; k < 4; k++)
                v[k] = column[i * 4 + k] * f.scale[k] + f.bias[k];
            to_base(base, v, f.column + i * 4);
        }
}

// Checks a filter definition; returns the filter index or -1 (error raised).
static int filter_check(GLenum target, int want, GLenum ifmt, GLsizei w, GLsizei h, GLenum *base)
{
    int which = conv_index(target);
    if (which != want) {
        set_error(GL_INVALID_ENUM);
        return -1;
    }
    *base = imaging_base(ifmt);
    if (!*base) {
        set_error(GL_INVALID_ENUM);
        return -1;
    }
    if (w < 0 || w > kMaxConvolution || h < 0 || h > kMaxConvolution) {
        set_error(GL_INVALID_VALUE);
        return -1;
    }
    return which;
}

void imaging_convolution_filter(GLenum target, int dims, GLenum ifmt, GLsizei w, GLsizei h, GLenum format,
                                GLenum type, const void *image, const void *column)
{
    GLenum base;
    int which = filter_check(target, dims == 1 ? C_1D : (column ? C_SEP : C_2D), ifmt, w, dims == 1 ? 1 : h,
                             &base);
    if (which < 0)
        return;
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (dims == 1)
        h = 1;
    GLfloat *rgba = nullptr, *col = nullptr;
    if (w && h && image) {
        // Separable: the row filter is w x 1, the column filter h x 1.
        rgba = unpack_float_image(w, column ? 1 : h, 1, format, type, image);
        if (column)
            col = unpack_float_image(h, 1, 1, format, type, column);
        if (!rgba || (column && !col)) {
            free(rgba);
            free(col);
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
    }
    ConvFilter &f = g_ctx->img.conv[which];
    if (!rgba) {
        f.w = f.h = 0;
        f.ifmt = ifmt;
        f.base = base;
        return;
    }
    filter_store(f, ifmt, base, w, h, rgba, col);
    free(rgba);
    free(col);
}

void imaging_copy_convolution_filter(GLenum target, int dims, GLenum ifmt, GLint x, GLint y, GLsizei w,
                                     GLsizei h)
{
    GLenum base;
    if (dims == 1)
        h = 1;
    int which = filter_check(target, dims == 1 ? C_1D : C_2D, ifmt, w, h, &base);
    if (which < 0)
        return;
    ConvFilter &f = g_ctx->img.conv[which];
    if (!w || !h) {
        f.w = f.h = 0;
        return;
    }
    GLfloat *rgba = read_float_image(x, y, w, h);
    if (!rgba)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    filter_store(f, ifmt, base, w, h, rgba, nullptr);
    free(rgba);
}

void imaging_get_convolution_filter(GLenum target, GLenum format, GLenum type, void *image, void *row,
                                    void *column)
{
    int which = conv_index(target);
    bool sep = row != nullptr;
    if (which < 0 || (sep != (which == C_SEP)))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    const ConvFilter &f = g_ctx->img.conv[which];
    PixelStore ps = pack_store();
    if (sep) {
        pack_line(f.data, f.w, format, type, row);
        if (column)
            pack_line(f.column, f.h, format, type, column);
        return;
    }
    if (!image)
        return;
    GLsizei h = which == C_1D ? 1 : f.h;
    for (GLsizei r = 0; r < h; r++) {
        int bit;
        uint8_t *d = (uint8_t *)pixel_row(image, f.w, r, format, type, ps, &bit);
        pack_rgba_row(f.data + (size_t)r * f.w * 4, f.w, format, type, ps, d, false);
    }
}

void imaging_convolution_param(GLenum target, GLenum pname, const GLfloat *v, bool vector)
{
    int which = conv_index(target);
    if (which < 0)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ConvFilter &f = g_ctx->img.conv[which];
    switch (pname) {
    case GL_CONVOLUTION_BORDER_MODE: {
        GLenum m = (GLenum)v[0];
        if (m != GL_REDUCE && m != GL_CONSTANT_BORDER && m != GL_REPLICATE_BORDER)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        f.borderMode = m;
        return;
    }
    case GL_CONVOLUTION_BORDER_COLOR:
        if (!vector) GL_ERROR_RETURN(GL_INVALID_ENUM);
        memcpy(f.borderColor, v, 4 * sizeof(GLfloat));
        return;
    case GL_CONVOLUTION_FILTER_SCALE:
        if (!vector) GL_ERROR_RETURN(GL_INVALID_ENUM);
        memcpy(f.scale, v, 4 * sizeof(GLfloat));
        return;
    case GL_CONVOLUTION_FILTER_BIAS:
        if (!vector) GL_ERROR_RETURN(GL_INVALID_ENUM);
        memcpy(f.bias, v, 4 * sizeof(GLfloat));
        return;
    }
    GL_ERROR_RETURN(GL_INVALID_ENUM);
}

int imaging_get_convolution_param(GLenum target, GLenum pname, GLfloat *out)
{
    int which = conv_index(target);
    if (which < 0) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    const ConvFilter &f = g_ctx->img.conv[which];
    switch (pname) {
    case GL_CONVOLUTION_BORDER_MODE: out[0] = (GLfloat)f.borderMode; return 1;
    case GL_CONVOLUTION_BORDER_COLOR: memcpy(out, f.borderColor, 4 * sizeof(GLfloat)); return 4;
    case GL_CONVOLUTION_FILTER_SCALE: memcpy(out, f.scale, 4 * sizeof(GLfloat)); return 4;
    case GL_CONVOLUTION_FILTER_BIAS: memcpy(out, f.bias, 4 * sizeof(GLfloat)); return 4;
    case GL_CONVOLUTION_FORMAT: out[0] = (GLfloat)f.ifmt; return 1;
    case GL_CONVOLUTION_WIDTH: out[0] = (GLfloat)f.w; return 1;
    case GL_CONVOLUTION_HEIGHT: out[0] = (GLfloat)(which == C_1D ? 1 : f.h); return 1;
    case GL_MAX_CONVOLUTION_WIDTH: out[0] = (GLfloat)kMaxConvolution; return 1;
    case GL_MAX_CONVOLUTION_HEIGHT: out[0] = (GLfloat)(which == C_1D ? 1 : kMaxConvolution); return 1;
    }
    set_error(GL_INVALID_ENUM);
    return 0;
}

// ---------------------------------------------------------------------------
// Histogram and minmax
// ---------------------------------------------------------------------------

void imaging_histogram(GLenum target, GLsizei width, GLenum ifmt, GLboolean sink)
{
    ImagingState &im = g_ctx->img;
    bool proxy = target == GL_PROXY_HISTOGRAM;
    if (target != GL_HISTOGRAM && !proxy)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (width < 0 || (width && !pow2(width)))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum base = imaging_base(ifmt);
    if (!base || base == GL_INTENSITY)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (width > kMaxHistogramWidth) {
        if (proxy) {
            im.proxyHistWidth = 0;
            im.proxyHistFmt = 0;
            return;
        }
        GL_ERROR_RETURN(GL_TABLE_TOO_LARGE);
    }
    if (proxy) {
        im.proxyHistWidth = width;
        im.proxyHistFmt = ifmt;
        im.proxyHistSink = sink != GL_FALSE;
        return;
    }
    im.histWidth = width;
    im.histFmt = ifmt;
    im.histSink = sink != GL_FALSE;
    memset(im.hist, 0, sizeof(im.hist));
}

void imaging_reset_histogram(GLenum target)
{
    if (target != GL_HISTOGRAM)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    memset(g_ctx->img.hist, 0, sizeof(g_ctx->img.hist));
}

// Counts go out as they are (not normalized): a float type takes the
// count, an integer type the count clamped to its range.
static void pack_counts(const GLfloat *v, GLsizei n, GLenum format, GLenum type, void *dst)
{
    int ch[4];
    int comps;
    switch (format) {
    case GL_RED: ch[0] = 0; comps = 1; break;
    case GL_GREEN: ch[0] = 1; comps = 1; break;
    case GL_BLUE: ch[0] = 2; comps = 1; break;
    case GL_ALPHA: ch[0] = 3; comps = 1; break;
    case GL_LUMINANCE: ch[0] = 0; comps = 1; break;
    case GL_LUMINANCE_ALPHA: ch[0] = 0; ch[1] = 3; comps = 2; break;
    case GL_RGB: ch[0] = 0; ch[1] = 1; ch[2] = 2; comps = 3; break;
    case GL_BGR: ch[0] = 2; ch[1] = 1; ch[2] = 0; comps = 3; break;
    case GL_RGBA: ch[0] = 0; ch[1] = 1; ch[2] = 2; ch[3] = 3; comps = 4; break;
    case GL_BGRA: ch[0] = 2; ch[1] = 1; ch[2] = 0; ch[3] = 3; comps = 4; break;
    default: return;
    }
    uint8_t *p = (uint8_t *)dst;
    for (GLsizei i = 0; i < n; i++)
        for (int k = 0; k < comps; k++) {
            double x = v[i * 4 + ch[k]];
            switch (type) {
            case GL_UNSIGNED_BYTE: *p = (uint8_t)(x > 255 ? 255 : (x < 0 ? 0 : x)); p += 1; break;
            case GL_BYTE: *(int8_t *)p = (int8_t)(x > 127 ? 127 : (x < -128 ? -128 : x)); p += 1; break;
            case GL_UNSIGNED_SHORT: {
                uint16_t s = (uint16_t)(x > 65535 ? 65535 : (x < 0 ? 0 : x));
                memcpy(p, &s, 2); p += 2; break;
            }
            case GL_SHORT: {
                int16_t s = (int16_t)(x > 32767 ? 32767 : (x < -32768 ? -32768 : x));
                memcpy(p, &s, 2); p += 2; break;
            }
            case GL_UNSIGNED_INT: { uint32_t u = (uint32_t)(x < 0 ? 0 : x); memcpy(p, &u, 4); p += 4; break; }
            case GL_INT: { int32_t s = (int32_t)x; memcpy(p, &s, 4); p += 4; break; }
            default: { float f = (float)x; memcpy(p, &f, 4); p += 4; break; }
            }
        }
}

static bool plain_type(GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_UNSIGNED_INT:
    case GL_INT: case GL_FLOAT:
        return true;
    }
    return false;
}

void imaging_get_histogram(GLenum target, GLboolean reset, GLenum format, GLenum type, void *values)
{
    ImagingState &im = g_ctx->img;
    if (target != GL_HISTOGRAM)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (values && im.histWidth) {
        GLfloat *v = (GLfloat *)malloc((size_t)im.histWidth * 4 * sizeof(GLfloat));
        if (!v)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        for (GLsizei i = 0; i < im.histWidth; i++)
            for (int k = 0; k < 4; k++)
                v[i * 4 + k] = (GLfloat)im.hist[k][i];
        if (plain_type(type))
            pack_counts(v, im.histWidth, format, type, values);
        else
            pack_line(v, im.histWidth, format, type, values);
        free(v);
    }
    if (reset)
        memset(im.hist, 0, sizeof(im.hist));
}

int imaging_get_histogram_param(GLenum target, GLenum pname, GLfloat *out)
{
    const ImagingState &im = g_ctx->img;
    bool proxy = target == GL_PROXY_HISTOGRAM;
    if (target != GL_HISTOGRAM && !proxy) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    GLsizei w = proxy ? im.proxyHistWidth : im.histWidth;
    GLenum f = proxy ? im.proxyHistFmt : im.histFmt;
    GLenum base = imaging_base(f);
    switch (pname) {
    case GL_HISTOGRAM_WIDTH: out[0] = (GLfloat)w; return 1;
    case GL_HISTOGRAM_FORMAT: out[0] = (GLfloat)f; return 1;
    case GL_HISTOGRAM_SINK: out[0] = (proxy ? im.proxyHistSink : im.histSink) ? 1.0f : 0.0f; return 1;
    case GL_HISTOGRAM_RED_SIZE: out[0] = (GLfloat)(w ? base_size(base, 0) : 0); return 1;
    case GL_HISTOGRAM_GREEN_SIZE: out[0] = (GLfloat)(w ? base_size(base, 1) : 0); return 1;
    case GL_HISTOGRAM_BLUE_SIZE: out[0] = (GLfloat)(w ? base_size(base, 2) : 0); return 1;
    case GL_HISTOGRAM_ALPHA_SIZE: out[0] = (GLfloat)(w ? base_size(base, 3) : 0); return 1;
    case GL_HISTOGRAM_LUMINANCE_SIZE: out[0] = (GLfloat)(w ? base_size(base, 4) : 0); return 1;
    }
    set_error(GL_INVALID_ENUM);
    return 0;
}

void imaging_minmax(GLenum target, GLenum ifmt, GLboolean sink)
{
    ImagingState &im = g_ctx->img;
    if (target != GL_MINMAX)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum base = imaging_base(ifmt);
    if (!base || base == GL_INTENSITY)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    im.minmaxFmt = ifmt;
    im.minmaxSink = sink != GL_FALSE;
    for (int k = 0; k < 4; k++) {
        im.minv[k] = 3.402823466e+38f;
        im.maxv[k] = -3.402823466e+38f;
    }
}

void imaging_reset_minmax(GLenum target)
{
    ImagingState &im = g_ctx->img;
    if (target != GL_MINMAX)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    for (int k = 0; k < 4; k++) {
        im.minv[k] = 3.402823466e+38f;
        im.maxv[k] = -3.402823466e+38f;
    }
}

void imaging_get_minmax(GLenum target, GLboolean reset, GLenum format, GLenum type, void *values)
{
    ImagingState &im = g_ctx->img;
    if (target != GL_MINMAX)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!is_colour_format(format))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLenum err = pixel_format_type_check(format, type, false, false);
    if (err)
        GL_ERROR_RETURN(err);
    if (values) {
        // Two pixels, the minimum then the maximum; components the minmax
        // format does not have read as 0.
        bool m[4];
        base_mask(imaging_base(im.minmaxFmt), m);
        GLfloat v[8];
        for (int k = 0; k < 4; k++) {
            v[k] = m[k] ? im.minv[k] : 0.0f;
            v[4 + k] = m[k] ? im.maxv[k] : 0.0f;
        }
        if (type == GL_FLOAT) {
            pack_counts(v, 2, format, type, values);   // floats as they are
        } else {
            for (int i = 0; i < 8; i++)
                v[i] = clamp01(v[i]);
            pack_line(v, 2, format, type, values);
        }
    }
    if (reset)
        imaging_reset_minmax(target);
}

int imaging_get_minmax_param(GLenum target, GLenum pname, GLfloat *out)
{
    const ImagingState &im = g_ctx->img;
    if (target != GL_MINMAX) {
        set_error(GL_INVALID_ENUM);
        return 0;
    }
    switch (pname) {
    case GL_MINMAX_FORMAT: out[0] = (GLfloat)im.minmaxFmt; return 1;
    case GL_MINMAX_SINK: out[0] = im.minmaxSink ? 1.0f : 0.0f; return 1;
    }
    set_error(GL_INVALID_ENUM);
    return 0;
}

void imaging_shutdown(Context *c)
{
    for (int t = 0; t < 3; t++) {
        free(c->img.table[t].data);
        c->img.table[t].data = nullptr;
    }
}

} // namespace xgl

using namespace xgl;

extern "C" {

// Colour tables: GL_COLOR_TABLE and the post-convolution/colour-matrix
// tables here; texture targets (EXT_paletted_texture) go to the
// EXT functions.
void APIENTRY glColorTable(GLenum target, GLenum internalformat, GLsizei width, GLenum format, GLenum type,
                           const GLvoid *table)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_color_table(target, internalformat, width, format, type, table);
    else
        glColorTableEXT(target, internalformat, width, format, type, table);
}

void APIENTRY glColorSubTable(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                              const GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_color_sub_table(target, start, count, format, type, data);
    else
        glColorSubTableEXT(target, start, count, format, type, data);
}

void APIENTRY glCopyColorTable(GLenum target, GLenum internalformat, GLint x, GLint y, GLsizei width)
{
    CHECK_NOT_IN_BEGIN();
    imaging_copy_color_table(target, internalformat, x, y, width);
}

void APIENTRY glCopyColorSubTable(GLenum target, GLsizei start, GLint x, GLint y, GLsizei width)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_copy_color_sub_table(target, start, x, y, width);
    else
        glCopyColorSubTableEXT(target, start, x, y, width);
}

void APIENTRY glGetColorTable(GLenum target, GLenum format, GLenum type, GLvoid *table)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_get_color_table(target, format, type, table);
    else
        glGetColorTableEXT(target, format, type, table);
}

void APIENTRY glColorTableParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    imaging_color_table_param(target, pname, params);
}

void APIENTRY glColorTableParameteriv(GLenum target, GLenum pname, const GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4] = { (GLfloat)params[0], (GLfloat)params[1], (GLfloat)params[2], (GLfloat)params[3] };
    imaging_color_table_param(target, pname, f);
}

void APIENTRY glGetColorTableParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_get_color_table_param(target, pname, params, nullptr);
    else
        glGetColorTableParameterfvEXT(target, pname, params);
}

void APIENTRY glGetColorTableParameteriv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (imaging_table_target(target))
        imaging_get_color_table_param(target, pname, nullptr, params);
    else
        glGetColorTableParameterivEXT(target, pname, params);
}

void APIENTRY glConvolutionFilter1D(GLenum target, GLenum internalformat, GLsizei width, GLenum format,
                                    GLenum type, const GLvoid *image)
{
    CHECK_NOT_IN_BEGIN();
    imaging_convolution_filter(target, 1, internalformat, width, 1, format, type, image, nullptr);
}

void APIENTRY glConvolutionFilter2D(GLenum target, GLenum internalformat, GLsizei width, GLsizei height,
                                    GLenum format, GLenum type, const GLvoid *image)
{
    CHECK_NOT_IN_BEGIN();
    imaging_convolution_filter(target, 2, internalformat, width, height, format, type, image, nullptr);
}

void APIENTRY glSeparableFilter2D(GLenum target, GLenum internalformat, GLsizei width, GLsizei height,
                                  GLenum format, GLenum type, const GLvoid *row, const GLvoid *column)
{
    CHECK_NOT_IN_BEGIN();
    if (conv_index(target) != C_SEP)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    imaging_convolution_filter(target, 2, internalformat, width, height, format, type, row,
                               column ? column : row);
}

void APIENTRY glCopyConvolutionFilter1D(GLenum target, GLenum internalformat, GLint x, GLint y, GLsizei width)
{
    CHECK_NOT_IN_BEGIN();
    imaging_copy_convolution_filter(target, 1, internalformat, x, y, width, 1);
}

void APIENTRY glCopyConvolutionFilter2D(GLenum target, GLenum internalformat, GLint x, GLint y, GLsizei width,
                                        GLsizei height)
{
    CHECK_NOT_IN_BEGIN();
    imaging_copy_convolution_filter(target, 2, internalformat, x, y, width, height);
}

void APIENTRY glGetConvolutionFilter(GLenum target, GLenum format, GLenum type, GLvoid *image)
{
    CHECK_NOT_IN_BEGIN();
    if (conv_index(target) == C_SEP)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    imaging_get_convolution_filter(target, format, type, image, nullptr, nullptr);
}

void APIENTRY glGetSeparableFilter(GLenum target, GLenum format, GLenum type, GLvoid *row, GLvoid *column,
                                   GLvoid *span)
{
    CHECK_NOT_IN_BEGIN();
    (void)span;
    if (conv_index(target) != C_SEP)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    imaging_get_convolution_filter(target, format, type, nullptr, row ? row : column, column);
}

void APIENTRY glConvolutionParameterf(GLenum target, GLenum pname, GLfloat param)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4] = { param, 0, 0, 0 };
    imaging_convolution_param(target, pname, v, false);
}

void APIENTRY glConvolutionParameteri(GLenum target, GLenum pname, GLint param)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4] = { (GLfloat)param, 0, 0, 0 };
    imaging_convolution_param(target, pname, v, false);
}

void APIENTRY glConvolutionParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4] = { params[0], 0, 0, 0 };
    if (pname != GL_CONVOLUTION_BORDER_MODE)
        memcpy(v, params, sizeof(v));
    imaging_convolution_param(target, pname, v, true);
}

void APIENTRY glConvolutionParameteriv(GLenum target, GLenum pname, const GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4] = { (GLfloat)params[0], 0, 0, 0 };
    if (pname == GL_CONVOLUTION_BORDER_COLOR) {
        // Integer colours map 0..2^31-1 to 0..1.
        for (int k = 0; k < 4; k++)
            v[k] = (GLfloat)((double)params[k] / 2147483647.0);
    } else if (pname != GL_CONVOLUTION_BORDER_MODE) {
        for (int k = 0; k < 4; k++)
            v[k] = (GLfloat)params[k];
    }
    imaging_convolution_param(target, pname, v, true);
}

void APIENTRY glGetConvolutionParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4];
    int n = imaging_get_convolution_param(target, pname, v);
    for (int i = 0; i < n; i++)
        params[i] = v[i];
}

void APIENTRY glGetConvolutionParameteriv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[4];
    int n = imaging_get_convolution_param(target, pname, v);
    for (int i = 0; i < n; i++)
        params[i] = pname == GL_CONVOLUTION_BORDER_COLOR ? (GLint)(v[i] * 2147483647.0)
                                                         : (GLint)v[i];
}

void APIENTRY glHistogram(GLenum target, GLsizei width, GLenum internalformat, GLboolean sink)
{
    CHECK_NOT_IN_BEGIN();
    imaging_histogram(target, width, internalformat, sink);
}

void APIENTRY glResetHistogram(GLenum target)
{
    CHECK_NOT_IN_BEGIN();
    imaging_reset_histogram(target);
}

void APIENTRY glGetHistogram(GLenum target, GLboolean reset, GLenum format, GLenum type, GLvoid *values)
{
    CHECK_NOT_IN_BEGIN();
    imaging_get_histogram(target, reset, format, type, values);
}

void APIENTRY glGetHistogramParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[1];
    if (imaging_get_histogram_param(target, pname, v))
        params[0] = v[0];
}

void APIENTRY glGetHistogramParameteriv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[1];
    if (imaging_get_histogram_param(target, pname, v))
        params[0] = (GLint)v[0];
}

void APIENTRY glMinmax(GLenum target, GLenum internalformat, GLboolean sink)
{
    CHECK_NOT_IN_BEGIN();
    imaging_minmax(target, internalformat, sink);
}

void APIENTRY glResetMinmax(GLenum target)
{
    CHECK_NOT_IN_BEGIN();
    imaging_reset_minmax(target);
}

void APIENTRY glGetMinmax(GLenum target, GLboolean reset, GLenum format, GLenum type, GLvoid *values)
{
    CHECK_NOT_IN_BEGIN();
    imaging_get_minmax(target, reset, format, type, values);
}

void APIENTRY glGetMinmaxParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[1];
    if (imaging_get_minmax_param(target, pname, v))
        params[0] = v[0];
}

void APIENTRY glGetMinmaxParameteriv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat v[1];
    if (imaging_get_minmax_param(target, pname, v))
        params[0] = (GLint)v[0];
}

} // extern "C"
