// The ARB/EXT names of functions libgl implements under their core names
// (and other thin forwards), for code written against the extensions.
//
// Each one calls the public entry point, so a call made while a display list
// is being compiled is recorded by the function that does the work (the
// forwards themselves are never recorded: gen_dispatch.py lists the
// xgl_impl_ definitions here as not compiled). This file defines the
// implementations under their internal names itself, with the public names
// left as they are.
//
// Generated once from glext.h; edit by hand (gen_dispatch.py and
// gen_procs.py pick the definitions up).
#define XGL_NO_RENAME 1
#include "gl_internal.h"
#include "gl_dispatch.h"

extern "C" {

void APIENTRY xgl_impl_glDrawArraysEXT(GLenum mode, GLint first, GLsizei count)
{
    glDrawArrays((GLenum)mode, (GLint)first, (GLsizei)count);
}

void APIENTRY xgl_impl_glArrayElementEXT(GLint i)
{
    glArrayElement((GLint)i);
}

GLboolean APIENTRY xgl_impl_glAreTexturesResidentEXT(GLsizei n, const GLuint *textures, GLboolean *residences)
{
    return glAreTexturesResident((GLsizei)n, (const GLuint *)textures, (GLboolean *)residences);
}

void APIENTRY xgl_impl_glBindTextureEXT(GLenum target, GLuint texture)
{
    glBindTexture((GLenum)target, (GLuint)texture);
}

void APIENTRY xgl_impl_glBlendColorEXT(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    glBlendColor((GLfloat)red, (GLfloat)green, (GLfloat)blue, (GLfloat)alpha);
}

void APIENTRY xgl_impl_glBlendEquationEXT(GLenum mode)
{
    glBlendEquation((GLenum)mode);
}

void APIENTRY xgl_impl_glBlendFuncSeparateEXT(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha)
{
    glBlendFuncSeparate((GLenum)sfactorRGB, (GLenum)dfactorRGB, (GLenum)sfactorAlpha, (GLenum)dfactorAlpha);
}

void APIENTRY xgl_impl_glCompressedTexImage1DARB(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLint border, GLsizei imageSize, const void *data)
{
    glCompressedTexImage1D((GLenum)target, (GLint)level, (GLenum)internalformat, (GLsizei)width, (GLint)border, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCompressedTexImage2DARB(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const void *data)
{
    glCompressedTexImage2D((GLenum)target, (GLint)level, (GLenum)internalformat, (GLsizei)width, (GLsizei)height, (GLint)border, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCompressedTexImage3DARB(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLsizei imageSize, const void *data)
{
    glCompressedTexImage3D((GLenum)target, (GLint)level, (GLenum)internalformat, (GLsizei)width, (GLsizei)height, (GLsizei)depth, (GLint)border, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCompressedTexSubImage1DARB(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const void *data)
{
    glCompressedTexSubImage1D((GLenum)target, (GLint)level, (GLint)xoffset, (GLsizei)width, (GLenum)format, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCompressedTexSubImage2DARB(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const void *data)
{
    glCompressedTexSubImage2D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLsizei)width, (GLsizei)height, (GLenum)format, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCompressedTexSubImage3DARB(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const void *data)
{
    glCompressedTexSubImage3D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLint)zoffset, (GLsizei)width, (GLsizei)height, (GLsizei)depth, (GLenum)format, (GLsizei)imageSize, (const void *)data);
}

void APIENTRY xgl_impl_glCopyTexImage1DEXT(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLint border)
{
    glCopyTexImage1D((GLenum)target, (GLint)level, (GLenum)internalformat, (GLint)x, (GLint)y, (GLsizei)width, (GLint)border);
}

void APIENTRY xgl_impl_glCopyTexImage2DEXT(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border)
{
    glCopyTexImage2D((GLenum)target, (GLint)level, (GLenum)internalformat, (GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height, (GLint)border);
}

void APIENTRY xgl_impl_glCopyTexSubImage1DEXT(GLenum target, GLint level, GLint xoffset, GLint x, GLint y, GLsizei width)
{
    glCopyTexSubImage1D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)x, (GLint)y, (GLsizei)width);
}

void APIENTRY xgl_impl_glCopyTexSubImage2DEXT(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height)
{
    glCopyTexSubImage2D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height);
}

void APIENTRY xgl_impl_glCopyTexSubImage3DEXT(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLint x, GLint y, GLsizei width, GLsizei height)
{
    glCopyTexSubImage3D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLint)zoffset, (GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height);
}

void APIENTRY xgl_impl_glDeleteTexturesEXT(GLsizei n, const GLuint *textures)
{
    glDeleteTextures((GLsizei)n, (const GLuint *)textures);
}

void APIENTRY xgl_impl_glDrawRangeElementsEXT(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *indices)
{
    glDrawRangeElements((GLenum)mode, (GLuint)start, (GLuint)end, (GLsizei)count, (GLenum)type, (const void *)indices);
}

void APIENTRY xgl_impl_glFogCoorddEXT(GLdouble coord)
{
    glFogCoordd((GLdouble)coord);
}

void APIENTRY xgl_impl_glFogCoorddvEXT(const GLdouble *coord)
{
    glFogCoorddv((const GLdouble *)coord);
}

void APIENTRY xgl_impl_glGenTexturesEXT(GLsizei n, GLuint *textures)
{
    glGenTextures((GLsizei)n, (GLuint *)textures);
}

void APIENTRY xgl_impl_glGetCompressedTexImageARB(GLenum target, GLint level, void *img)
{
    glGetCompressedTexImage((GLenum)target, (GLint)level, (void *)img);
}

GLboolean APIENTRY xgl_impl_glIsTextureEXT(GLuint texture)
{
    return glIsTexture((GLuint)texture);
}

void APIENTRY xgl_impl_glLoadTransposeMatrixdARB(const GLdouble *m)
{
    glLoadTransposeMatrixd((const GLdouble *)m);
}

void APIENTRY xgl_impl_glLoadTransposeMatrixfARB(const GLfloat *m)
{
    glLoadTransposeMatrixf((const GLfloat *)m);
}

void APIENTRY xgl_impl_glMultTransposeMatrixdARB(const GLdouble *m)
{
    glMultTransposeMatrixd((const GLdouble *)m);
}

void APIENTRY xgl_impl_glMultTransposeMatrixfARB(const GLfloat *m)
{
    glMultTransposeMatrixf((const GLfloat *)m);
}

void APIENTRY xgl_impl_glMultiDrawArraysEXT(GLenum mode, const GLint *first, const GLsizei *count, GLsizei primcount)
{
    glMultiDrawArrays((GLenum)mode, (const GLint *)first, (const GLsizei *)count, (GLsizei)primcount);
}

void APIENTRY xgl_impl_glMultiDrawElementsEXT(GLenum mode, const GLsizei *count, GLenum type, const void *const*indices, GLsizei primcount)
{
    glMultiDrawElements((GLenum)mode, (const GLsizei *)count, (GLenum)type, (const void *const*)indices, (GLsizei)primcount);
}

void APIENTRY xgl_impl_glMultiTexCoord1dARB(GLenum target, GLdouble s)
{
    glMultiTexCoord1d((GLenum)target, (GLdouble)s);
}

void APIENTRY xgl_impl_glMultiTexCoord1dvARB(GLenum target, const GLdouble *v)
{
    glMultiTexCoord1dv((GLenum)target, (const GLdouble *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord1fARB(GLenum target, GLfloat s)
{
    glMultiTexCoord1f((GLenum)target, (GLfloat)s);
}

void APIENTRY xgl_impl_glMultiTexCoord1fvARB(GLenum target, const GLfloat *v)
{
    glMultiTexCoord1fv((GLenum)target, (const GLfloat *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord1iARB(GLenum target, GLint s)
{
    glMultiTexCoord1i((GLenum)target, (GLint)s);
}

void APIENTRY xgl_impl_glMultiTexCoord1ivARB(GLenum target, const GLint *v)
{
    glMultiTexCoord1iv((GLenum)target, (const GLint *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord1sARB(GLenum target, GLshort s)
{
    glMultiTexCoord1s((GLenum)target, (GLshort)s);
}

void APIENTRY xgl_impl_glMultiTexCoord1svARB(GLenum target, const GLshort *v)
{
    glMultiTexCoord1sv((GLenum)target, (const GLshort *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord2dARB(GLenum target, GLdouble s, GLdouble t)
{
    glMultiTexCoord2d((GLenum)target, (GLdouble)s, (GLdouble)t);
}

void APIENTRY xgl_impl_glMultiTexCoord2dvARB(GLenum target, const GLdouble *v)
{
    glMultiTexCoord2dv((GLenum)target, (const GLdouble *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord2iARB(GLenum target, GLint s, GLint t)
{
    glMultiTexCoord2i((GLenum)target, (GLint)s, (GLint)t);
}

void APIENTRY xgl_impl_glMultiTexCoord2ivARB(GLenum target, const GLint *v)
{
    glMultiTexCoord2iv((GLenum)target, (const GLint *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord2sARB(GLenum target, GLshort s, GLshort t)
{
    glMultiTexCoord2s((GLenum)target, (GLshort)s, (GLshort)t);
}

void APIENTRY xgl_impl_glMultiTexCoord2svARB(GLenum target, const GLshort *v)
{
    glMultiTexCoord2sv((GLenum)target, (const GLshort *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord3dARB(GLenum target, GLdouble s, GLdouble t, GLdouble r)
{
    glMultiTexCoord3d((GLenum)target, (GLdouble)s, (GLdouble)t, (GLdouble)r);
}

void APIENTRY xgl_impl_glMultiTexCoord3dvARB(GLenum target, const GLdouble *v)
{
    glMultiTexCoord3dv((GLenum)target, (const GLdouble *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord3fvARB(GLenum target, const GLfloat *v)
{
    glMultiTexCoord3fv((GLenum)target, (const GLfloat *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord3iARB(GLenum target, GLint s, GLint t, GLint r)
{
    glMultiTexCoord3i((GLenum)target, (GLint)s, (GLint)t, (GLint)r);
}

void APIENTRY xgl_impl_glMultiTexCoord3ivARB(GLenum target, const GLint *v)
{
    glMultiTexCoord3iv((GLenum)target, (const GLint *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord3sARB(GLenum target, GLshort s, GLshort t, GLshort r)
{
    glMultiTexCoord3s((GLenum)target, (GLshort)s, (GLshort)t, (GLshort)r);
}

void APIENTRY xgl_impl_glMultiTexCoord3svARB(GLenum target, const GLshort *v)
{
    glMultiTexCoord3sv((GLenum)target, (const GLshort *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord4dARB(GLenum target, GLdouble s, GLdouble t, GLdouble r, GLdouble q)
{
    glMultiTexCoord4d((GLenum)target, (GLdouble)s, (GLdouble)t, (GLdouble)r, (GLdouble)q);
}

void APIENTRY xgl_impl_glMultiTexCoord4dvARB(GLenum target, const GLdouble *v)
{
    glMultiTexCoord4dv((GLenum)target, (const GLdouble *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord4fvARB(GLenum target, const GLfloat *v)
{
    glMultiTexCoord4fv((GLenum)target, (const GLfloat *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord4iARB(GLenum target, GLint s, GLint t, GLint r, GLint q)
{
    glMultiTexCoord4i((GLenum)target, (GLint)s, (GLint)t, (GLint)r, (GLint)q);
}

void APIENTRY xgl_impl_glMultiTexCoord4ivARB(GLenum target, const GLint *v)
{
    glMultiTexCoord4iv((GLenum)target, (const GLint *)v);
}

void APIENTRY xgl_impl_glMultiTexCoord4sARB(GLenum target, GLshort s, GLshort t, GLshort r, GLshort q)
{
    glMultiTexCoord4s((GLenum)target, (GLshort)s, (GLshort)t, (GLshort)r, (GLshort)q);
}

void APIENTRY xgl_impl_glMultiTexCoord4svARB(GLenum target, const GLshort *v)
{
    glMultiTexCoord4sv((GLenum)target, (const GLshort *)v);
}

// GL_EXT_polygon_offset's bias is a fraction of the depth range; the core
// units are multiples of r, which libgl takes as 2 depth-buffer steps.
void APIENTRY xgl_impl_glPolygonOffsetEXT(GLfloat factor, GLfloat bias)
{
    int bits = xgl::g_ctx && xgl::g_ctx->depthBits > 0 ? xgl::g_ctx->depthBits : 24;
    glPolygonOffset(factor, bias * (GLfloat)((1u << bits) - 1u) * 0.5f);
}

void APIENTRY xgl_impl_glPrioritizeTexturesEXT(GLsizei n, const GLuint *textures, const GLclampf *priorities)
{
    glPrioritizeTextures((GLsizei)n, (const GLuint *)textures, (const GLclampf *)priorities);
}

void APIENTRY xgl_impl_glSampleCoverageARB(GLfloat value, GLboolean invert)
{
    glSampleCoverage((GLfloat)value, (GLboolean)invert);
}

void APIENTRY xgl_impl_glSecondaryColor3bEXT(GLbyte red, GLbyte green, GLbyte blue)
{
    glSecondaryColor3b((GLbyte)red, (GLbyte)green, (GLbyte)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3bvEXT(const GLbyte *v)
{
    glSecondaryColor3bv((const GLbyte *)v);
}

void APIENTRY xgl_impl_glSecondaryColor3dEXT(GLdouble red, GLdouble green, GLdouble blue)
{
    glSecondaryColor3d((GLdouble)red, (GLdouble)green, (GLdouble)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3dvEXT(const GLdouble *v)
{
    glSecondaryColor3dv((const GLdouble *)v);
}

void APIENTRY xgl_impl_glSecondaryColor3iEXT(GLint red, GLint green, GLint blue)
{
    glSecondaryColor3i((GLint)red, (GLint)green, (GLint)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3ivEXT(const GLint *v)
{
    glSecondaryColor3iv((const GLint *)v);
}

void APIENTRY xgl_impl_glSecondaryColor3sEXT(GLshort red, GLshort green, GLshort blue)
{
    glSecondaryColor3s((GLshort)red, (GLshort)green, (GLshort)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3svEXT(const GLshort *v)
{
    glSecondaryColor3sv((const GLshort *)v);
}

void APIENTRY xgl_impl_glSecondaryColor3uiEXT(GLuint red, GLuint green, GLuint blue)
{
    glSecondaryColor3ui((GLuint)red, (GLuint)green, (GLuint)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3uivEXT(const GLuint *v)
{
    glSecondaryColor3uiv((const GLuint *)v);
}

void APIENTRY xgl_impl_glSecondaryColor3usEXT(GLushort red, GLushort green, GLushort blue)
{
    glSecondaryColor3us((GLushort)red, (GLushort)green, (GLushort)blue);
}

void APIENTRY xgl_impl_glSecondaryColor3usvEXT(const GLushort *v)
{
    glSecondaryColor3usv((const GLushort *)v);
}

void APIENTRY xgl_impl_glTexImage3DEXT(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels)
{
    glTexImage3D((GLenum)target, (GLint)level, (GLint)internalformat, (GLsizei)width, (GLsizei)height, (GLsizei)depth, (GLint)border, (GLenum)format, (GLenum)type, (const void *)pixels);
}

void APIENTRY xgl_impl_glTexSubImage1DEXT(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const void *pixels)
{
    glTexSubImage1D((GLenum)target, (GLint)level, (GLint)xoffset, (GLsizei)width, (GLenum)format, (GLenum)type, (const GLvoid *)pixels);
}

void APIENTRY xgl_impl_glTexSubImage2DEXT(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels)
{
    glTexSubImage2D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLsizei)width, (GLsizei)height, (GLenum)format, (GLenum)type, (const GLvoid *)pixels);
}

void APIENTRY xgl_impl_glTexSubImage3DEXT(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const void *pixels)
{
    glTexSubImage3D((GLenum)target, (GLint)level, (GLint)xoffset, (GLint)yoffset, (GLint)zoffset, (GLsizei)width, (GLsizei)height, (GLsizei)depth, (GLenum)format, (GLenum)type, (const void *)pixels);
}

void APIENTRY xgl_impl_glWindowPos2dARB(GLdouble x, GLdouble y)
{
    glWindowPos2d((GLdouble)x, (GLdouble)y);
}

void APIENTRY xgl_impl_glWindowPos2dvARB(const GLdouble *v)
{
    glWindowPos2dv((const GLdouble *)v);
}

void APIENTRY xgl_impl_glWindowPos2fARB(GLfloat x, GLfloat y)
{
    glWindowPos2f((GLfloat)x, (GLfloat)y);
}

void APIENTRY xgl_impl_glWindowPos2fvARB(const GLfloat *v)
{
    glWindowPos2fv((const GLfloat *)v);
}

void APIENTRY xgl_impl_glWindowPos2iARB(GLint x, GLint y)
{
    glWindowPos2i((GLint)x, (GLint)y);
}

void APIENTRY xgl_impl_glWindowPos2ivARB(const GLint *v)
{
    glWindowPos2iv((const GLint *)v);
}

void APIENTRY xgl_impl_glWindowPos2sARB(GLshort x, GLshort y)
{
    glWindowPos2s((GLshort)x, (GLshort)y);
}

void APIENTRY xgl_impl_glWindowPos2svARB(const GLshort *v)
{
    glWindowPos2sv((const GLshort *)v);
}

void APIENTRY xgl_impl_glWindowPos3dARB(GLdouble x, GLdouble y, GLdouble z)
{
    glWindowPos3d((GLdouble)x, (GLdouble)y, (GLdouble)z);
}

void APIENTRY xgl_impl_glWindowPos3dvARB(const GLdouble *v)
{
    glWindowPos3dv((const GLdouble *)v);
}

void APIENTRY xgl_impl_glWindowPos3fARB(GLfloat x, GLfloat y, GLfloat z)
{
    glWindowPos3f((GLfloat)x, (GLfloat)y, (GLfloat)z);
}

void APIENTRY xgl_impl_glWindowPos3fvARB(const GLfloat *v)
{
    glWindowPos3fv((const GLfloat *)v);
}

void APIENTRY xgl_impl_glWindowPos3iARB(GLint x, GLint y, GLint z)
{
    glWindowPos3i((GLint)x, (GLint)y, (GLint)z);
}

void APIENTRY xgl_impl_glWindowPos3ivARB(const GLint *v)
{
    glWindowPos3iv((const GLint *)v);
}

void APIENTRY xgl_impl_glWindowPos3sARB(GLshort x, GLshort y, GLshort z)
{
    glWindowPos3s((GLshort)x, (GLshort)y, (GLshort)z);
}

void APIENTRY xgl_impl_glWindowPos3svARB(const GLshort *v)
{
    glWindowPos3sv((const GLshort *)v);
}

} // extern "C"
