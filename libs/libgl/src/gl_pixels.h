/*
 * libgl: the GL pixel pipeline (unpack, pixel transfer, pack) and CPU access
 * to the frame buffer, shared by glDrawPixels/glReadPixels/glCopyPixels,
 * glBitmap, the accumulation buffer and texture image upload/readback.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#pragma once

namespace xgl {

struct PixelStore {
    GLint alignment, rowLength, skipRows, skipPixels;
    bool swapBytes, lsbFirst;
};
PixelStore unpack_store();
PixelStore pack_store();

// 0 if format/type are a valid pair for pixel transfer, else the GL error.
// `depthStencil` allows DEPTH_COMPONENT/STENCIL_INDEX, `index` COLOR_INDEX.
GLenum pixel_format_type_check(GLenum format, GLenum type, bool depthStencil, bool index);
bool pixel_format_type_ok(GLenum format, GLenum type);    // colour formats only
GLsizei pixel_bytes(GLenum format, GLenum type);          // 0 for GL_BITMAP

// Start of row `row` of an image `width` wide; *bit is the bit offset for
// GL_BITMAP data (else 0).
const uint8_t *pixel_row(const void *base, GLsizei width, GLint row, GLenum format, GLenum type,
                         const PixelStore &ps, int *bit);

// Whether any RGBA pixel-transfer operation is active.
bool transfer_rgba_active();

// Unpacks `w` pixels to float RGBA (colour formats and COLOR_INDEX); applies
// the pixel-transfer operations when `transfer`.
void unpack_rgba_row(const uint8_t *src, int bit, GLsizei w, GLenum format, GLenum type,
                     const PixelStore &ps, GLfloat *out, bool transfer);
void unpack_depth_row(const uint8_t *src, GLsizei w, GLenum type, const PixelStore &ps, GLfloat *out);
void unpack_index_row(const uint8_t *src, int bit, GLsizei w, GLenum type, const PixelStore &ps,
                      GLuint *out);   // colour indices, GL's index transfer
void unpack_stencil_row(const uint8_t *src, int bit, GLsizei w, GLenum type, const PixelStore &ps,
                        GLuint *out);

void transfer_rgba(GLfloat *rgba, GLsizei n);
void transfer_depth(GLfloat *d, GLsizei n);
void transfer_stencil(GLuint *s, GLsizei n);

// Packs `w` pixels. `sumLuminance`: L = R+G+B (glReadPixels) instead of
// L = R (glGetTexImage).
void pack_rgba_row(const GLfloat *rgba, GLsizei w, GLenum format, GLenum type, const PixelStore &ps,
                   uint8_t *dst, bool sumLuminance);
void pack_depth_row(const GLfloat *d, GLsizei w, GLenum type, const PixelStore &ps, uint8_t *dst);
void pack_stencil_row(const GLuint *s, int bit, GLsizei w, GLenum type, const PixelStore &ps, uint8_t *dst);

// RGBA8 fast path for texture upload (no transfer, no byte swapping).
void decode_row_rgba8(const uint8_t *src, GLsizei width, GLenum format, GLenum type, uint8_t *out);
bool unpack_needs_float(GLenum format, GLenum type);

// GL_NV_texture_shader texture image formats.
bool nv_pixel_format(GLenum format);
void unpack_24_8_row(const uint8_t *src, GLsizei w, const PixelStore &ps, uint32_t *out);
void pack_24_8_row(const uint32_t *in, GLsizei w, const PixelStore &ps, uint8_t *dst);
GLenum nv_format_type_check(GLenum format, GLenum type);
void nv_unpack_row(const uint8_t *src, GLsizei w, GLenum format, GLenum type, const PixelStore &ps,
                   GLfloat *out);
void nv_pack_row(const GLfloat *in, GLsizei w, GLenum format, GLenum type, const PixelStore &ps, uint8_t *dst);

// Frame-buffer access through the tiled aperture. Rows are bottom-up (GL
// order); pixels outside the surface read as 0 and are not written.
bool read_back_buffer(GLint x, GLint y, GLsizei w, GLsizei h, uint8_t *rgba8);
bool read_color_float(GLint x, GLint y, GLsizei w, GLsizei h, GLfloat *rgba);
bool write_color_float(GLint x, GLint y, GLsizei w, GLsizei h, const GLfloat *rgba,
                       const bool *mask /* RGBA */);
bool read_depth(GLint x, GLint y, GLsizei w, GLsizei h, GLfloat *out);
bool read_stencil(GLint x, GLint y, GLsizei w, GLsizei h, GLuint *out);
bool write_stencil(GLint x, GLint y, GLsizei w, GLsizei h, const GLuint *s, GLuint writeMask);
bool write_depth_stencil(GLint x, GLint y, GLsizei w, GLsizei h, const uint32_t *v,
                         bool depthWrite, GLuint stencilMask);

// Clamps (x, y, w, h) to the surface and, when the scissor test is on, the
// scissor box. Returns false if nothing is left.
bool clip_to_buffer(GLint &x, GLint &y, GLsizei &w, GLsizei &h, bool scissor);

} // namespace xgl
