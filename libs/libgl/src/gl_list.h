/*
 * libgl: display-list recording interface shared by gl_list.cpp and the
 * generated dispatch (gl_dispatch.cpp).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#pragma once

namespace xgl {

extern bool g_listRecording;          // a glNewList is open
extern bool g_listExecute;            // ... in GL_COMPILE_AND_EXECUTE mode

uint8_t *list_alloc(uint16_t op, size_t bytes);   // payload space in the open list
size_t list_pname_count(GLenum pname);            // values a *v state call reads
void list_play_generated(uint16_t op, const uint8_t *p);

} // namespace xgl

using namespace xgl;

// Handwritten record (list_rec_*), replay (list_play_*) and expansion
// (list_expand_*) for the commands that take images, maps or arrays.
#define LIST_SPECIAL(name, params) \
    void list_rec_##name params;   \
    void list_play_##name(const uint8_t *p);

LIST_SPECIAL(glPolygonStipple, (const GLubyte *mask))
LIST_SPECIAL(glColorSubTableEXT, (GLenum target, GLsizei start, GLsizei count, GLenum format,
                                  GLenum type, const void *data))
LIST_SPECIAL(glColorTableEXT, (GLenum target, GLenum internalFormat, GLsizei width, GLenum format,
                               GLenum type, const void *table))
LIST_SPECIAL(glColorTable, (GLenum target, GLenum internalformat, GLsizei width, GLenum format, GLenum type,
                            const void *table))
LIST_SPECIAL(glColorSubTable, (GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                               const void *data))
LIST_SPECIAL(glConvolutionFilter1D, (GLenum target, GLenum internalformat, GLsizei width, GLenum format,
                                     GLenum type, const void *image))
LIST_SPECIAL(glConvolutionFilter2D, (GLenum target, GLenum internalformat, GLsizei width, GLsizei height,
                                     GLenum format, GLenum type, const void *image))
LIST_SPECIAL(glSeparableFilter2D, (GLenum target, GLenum internalformat, GLsizei width, GLsizei height,
                                   GLenum format, GLenum type, const void *row, const void *column))
LIST_SPECIAL(glBitmap, (GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig, GLfloat xmove,
                        GLfloat ymove, const GLubyte *bitmap))
LIST_SPECIAL(glDrawPixels, (GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels))
LIST_SPECIAL(glTexImage1D, (GLenum target, GLint level, GLint internalformat, GLsizei width, GLint border,
                            GLenum format, GLenum type, const void *pixels))
LIST_SPECIAL(glTexImage2D, (GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                            GLint border, GLenum format, GLenum type, const void *pixels))
LIST_SPECIAL(glTexImage3D, (GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                            GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels))
LIST_SPECIAL(glTexSubImage1D, (GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format,
                               GLenum type, const void *pixels))
LIST_SPECIAL(glTexSubImage2D, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                               GLsizei height, GLenum format, GLenum type, const void *pixels))
LIST_SPECIAL(glTexSubImage3D, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
                               GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type,
                               const void *pixels))
LIST_SPECIAL(glCompressedTexImage1D, (GLenum target, GLint level, GLenum internalformat, GLsizei width,
                                      GLint border, GLsizei imageSize, const void *data))
LIST_SPECIAL(glCompressedTexImage2D, (GLenum target, GLint level, GLenum internalformat, GLsizei width,
                                      GLsizei height, GLint border, GLsizei imageSize, const void *data))
LIST_SPECIAL(glCompressedTexImage3D, (GLenum target, GLint level, GLenum internalformat, GLsizei width,
                                      GLsizei height, GLsizei depth, GLint border, GLsizei imageSize,
                                      const void *data))
LIST_SPECIAL(glCompressedTexSubImage1D, (GLenum target, GLint level, GLint xoffset, GLsizei width,
                                         GLenum format, GLsizei imageSize, const void *data))
LIST_SPECIAL(glCompressedTexSubImage2D, (GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                         GLsizei width, GLsizei height, GLenum format, GLsizei imageSize,
                                         const void *data))
LIST_SPECIAL(glCompressedTexSubImage3D, (GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                         GLint zoffset, GLsizei width, GLsizei height, GLsizei depth,
                                         GLenum format, GLsizei imageSize, const void *data))
LIST_SPECIAL(glMap1f, (GLenum target, GLfloat u1, GLfloat u2, GLint stride, GLint order, const GLfloat *points))
LIST_SPECIAL(glMap1d, (GLenum target, GLdouble u1, GLdouble u2, GLint stride, GLint order, const GLdouble *points))
LIST_SPECIAL(glMap2f, (GLenum target, GLfloat u1, GLfloat u2, GLint ustride, GLint uorder, GLfloat v1,
                       GLfloat v2, GLint vstride, GLint vorder, const GLfloat *points))
LIST_SPECIAL(glMap2d, (GLenum target, GLdouble u1, GLdouble u2, GLint ustride, GLint uorder, GLdouble v1,
                       GLdouble v2, GLint vstride, GLint vorder, const GLdouble *points))
LIST_SPECIAL(glPrioritizeTextures, (GLsizei n, const GLuint *textures, const GLfloat *priorities))
LIST_SPECIAL(glPixelMapfv, (GLenum map, GLsizei mapsize, const GLfloat *values))
LIST_SPECIAL(glPixelMapuiv, (GLenum map, GLsizei mapsize, const GLuint *values))
LIST_SPECIAL(glPixelMapusv, (GLenum map, GLsizei mapsize, const GLushort *values))
#undef LIST_SPECIAL

void list_expand_glDrawArrays(GLenum mode, GLint first, GLsizei count);
void list_expand_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices);
void list_expand_glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type,
                                     const void *indices);
void list_expand_glArrayElement(GLint i);
void list_expand_glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei drawcount);
void list_expand_glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type,
                                     const void *const *indices, GLsizei drawcount);
void list_expand_glRectfv(const GLfloat *v1, const GLfloat *v2);
void list_expand_glRectdv(const GLdouble *v1, const GLdouble *v2);
void list_expand_glRectiv(const GLint *v1, const GLint *v2);
void list_expand_glRectsv(const GLshort *v1, const GLshort *v2);
