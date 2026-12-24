/*
 * GL/xgl.h -- context setup for RXDK libgl (the Xbox stand-in for WGL/GLX).
 *
 * Typical use:
 *
 *     #include <GL/gl.h>
 *     #include <GL/xgl.h>
 *
 *     xglInit(NULL);               // 640x480, 32-bit colour, 24-bit depth + 8 stencil, vsync
 *     for (;;) {
 *         glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
 *         ... draw ...
 *         xglSwapBuffers();
 *     }
 *
 * libgl drives the Xbox Direct3D 8 device. A title that also draws with D3D
 * directly can create the device itself and call xglInitWithDevice(), and must
 * call xglInvalidateState() after its own D3D calls so libgl re-sends its state.
 *
 * Link: libgl.lib + libd3d8.lib + libxgraphics.lib (+ the usual xapi/libc set).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#ifndef __xgl_h_
#define __xgl_h_

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XGLConfig {
    /* Back buffer size. 0 (or a NULL config) = the mode the console's video
     * settings ask for: 1280x720 when 720p is enabled on the HDTV pack,
     * 720x480 progressive for 480p, 720x480 when widescreen is on, else
     * 640x480. Read the result with xglGetDrawableSize. */
    unsigned int width;
    unsigned int height;
    unsigned int colorBits;       /* 32 (default) or 16 */
    unsigned int depthBits;       /* 24 (default), 16, or XGL_NO_DEPTH */
    unsigned int stencilBits;     /* 8 (default, needs 24-bit depth) or XGL_NO_STENCIL */
    unsigned int swapInterval;    /* 1 = wait for vblank (default); XGL_SWAP_IMMEDIATE = don't wait */
    unsigned int flags;           /* XGL_FLAG_* */
} XGLConfig;

#define XGL_NO_DEPTH          0xFFFFFFFFu
#define XGL_NO_STENCIL        0xFFFFFFFFu
#define XGL_SWAP_IMMEDIATE    0xFFFFFFFFu

/* Ask for 16-bit storage for textures whose internal format is a plain
 * GL_RGB / GL_RGBA / 3 / 4 (sized formats like GL_RGBA8 still get 32 bits).
 * Halves texture memory on a 64 MB console. */
#define XGL_FLAG_PREFER_16BIT_TEXTURES  0x00000001u

/* With an automatic size, never pick 720p (stay at 480 lines) to save the
 * ~3 MB of extra frame buffer memory. */
#define XGL_FLAG_SD_ONLY                0x00000002u

/* A multisampled (antialiased) back buffer, 2 or 4 samples a pixel
 * (GL_SAMPLE_BUFFERS 1, GL_SAMPLES 2/4; GL_MULTISAMPLE turns it on and off).
 * The back buffer is 2x (4x) the size in memory. */
#define XGL_FLAG_MULTISAMPLE_2          0x00000004u
#define XGL_FLAG_MULTISAMPLE_4          0x00000008u

/* A 32-bit back buffer without alpha (X8R8G8B8, GL_ALPHA_BITS 0): GL's RGB
 * visual, where destination alpha reads as 1. */
#define XGL_FLAG_NO_ALPHA               0x00000010u

/* Light spotlights on the GPU even when its spot falloff cannot match GL's
 * cos^exponent (up to about 2% off for exponents above ~3). By default such
 * spotlights are lit on the processor, exactly, which is slower. */
#define XGL_FLAG_HARDWARE_SPOTLIGHTS    0x00000020u

/* Clip by user clip planes per fragment on the GPU (in free texture stages)
 * instead of cutting primitives on the CPU. Faster for draws that cross a
 * plane, but pixels whose centres lie within about 1/100 pixel of a plane
 * can fall on the wrong side (GL clips geometrically: the cut edge is
 * rasterized like any polygon edge). By default libgl clips exactly on the
 * CPU and draws primitives wholly inside the planes unchanged on the GPU. */
#define XGL_FLAG_FAST_CLIP_PLANES       0x00000040u

/* Triple buffering: two back buffers, so the GPU starts the next frame while
 * a finished one waits for the vertical blank. A frame a little over the
 * refresh period then costs one late frame instead of halving the frame
 * rate (30 fps on a 60 Hz display). One more back buffer of memory; double
 * buffered when the device cannot be made with two. */
#define XGL_FLAG_TRIPLE_BUFFER          0x00000080u

/* Create the D3D device and the GL context. cfg may be NULL for the defaults.
 * Returns 1 on success, 0 on failure. */
int  xglInit(const XGLConfig *cfg);

/* Create the GL context on a D3D device the title already created. */
int  xglInitWithDevice(void);

/* Destroy the context (and the device, if xglInit created it). */
void xglShutdown(void);

/* Present the back buffer. */
void xglSwapBuffers(void);

/* Change the swap interval (1 = vsync, XGL_SWAP_IMMEDIATE = none). */
void xglSwapInterval(unsigned int interval);

/* Address of a GL entry point by name (for code that loads extensions). */
void *xglGetProcAddress(const char *name);

/* Tell libgl the title changed D3D state behind its back. */
void xglInvalidateState(void);

/* Back-buffer size in pixels. */
void xglGetDrawableSize(int *width, int *height);

/* Make GL's window smaller than the back buffer: a width x height window
 * in the top-left corner of the screen. Nothing is drawn, cleared, read or
 * copied outside it, as with a desktop window of that size. The GL
 * viewport and scissor box are left as they are. 0 x 0 = the whole back
 * buffer (the default). */
void xglSetWindowSize(int width, int height);

/* glCopyTexSubImage2D with scaling: the width x height rectangle of the read
 * buffer at (x, y) fills the texWidth x texHeight texels at (xoffset,
 * yoffset) of the bound texture. filter GL_LINEAR blends the four nearest
 * pixels: at exactly half size each texel is the average of a 2 x 2 block,
 * which costs far less than a full copy for a post effect that shrinks the
 * picture anyway. GL_NEAREST takes one pixel. The GPU does it, always:
 * GL_INVALID_OPERATION where it cannot (a texture it does not render to, a
 * multisampled read buffer, pixels outside the window, pixel transfer or an
 * occlusion query on). */
void xglCopyTexSubImage2DScaled(unsigned int target, int level, int xoffset, int yoffset, int texWidth, int texHeight,
                                int x, int y, int width, int height, unsigned int filter);

/* Time libgl has spent waiting for the GPU since the last call that reset it,
 * in microseconds: glFinish, readbacks, buffer and texture updates that had to
 * wait for draws still in flight, and the swap holding a frame back for the
 * display (vsync). Read it once a frame, with reset 1: a frame whose wait is
 * near zero is limited by the processor, one that waits several milliseconds
 * is limited by the GPU (or by vsync). While libgl waits it gives the
 * processor to the title's other threads. */
unsigned int xglGetGpuWaitMicroseconds(int reset);

/* Display pacing: how long the display showed the last frame it moved on
 * from, in microseconds -- the refresh period times the vertical blanks
 * between the two swaps (16667 at 60 Hz while every frame is ready for its
 * vertical blank, 33333 for a frame that was late).
 *
 * Step a frame's animation by this rather than by a clock read at the top of
 * the loop. A title whose GPU is busy most of the frame has its processor
 * wait for the GPU at a different point in each frame, so the clock reads
 * 8 ms one frame and 25 ms the next while the display shows a new frame
 * every 16.7 ms: motion stepped by the clock stutters, motion stepped by this
 * is even. 0 when it is not known (before the second swap, with
 * XGL_SWAP_IMMEDIATE, or on a device made by the title, xglInitWithDevice,
 * whose swap callback is the title's): use a clock then. */
unsigned int xglGetDisplayFrameMicroseconds(void);

/* Compresses an image to S3TC with libgl's encoder: the same blocks
 * glTexImage2D stores when it is given uncompressed pixels and an S3TC
 * internal format. Compressing is processor work (on the order of 100 ms
 * for a 512x512 image with its mipmaps): call this on a loading thread, any
 * thread (it touches no GL state), and hand the result to
 * glCompressedTexImage2DARB, which only copies it. Then the thread that
 * draws never stalls on it.
 *
 * pixels: width x height texels of 4 bytes, rows tightly packed, in GL's
 *   row order; format GL_RGBA or GL_BGRA (GL_UNSIGNED_BYTE).
 * internalFormat: GL_COMPRESSED_RGB_S3TC_DXT1_EXT (alpha ignored),
 *   GL_COMPRESSED_RGBA_S3TC_DXT1_EXT (alpha below 128 transparent),
 *   GL_COMPRESSED_RGBA_S3TC_DXT3_EXT or GL_COMPRESSED_RGBA_S3TC_DXT5_EXT.
 * out: room for the compressed image; NULL to ask for its size.
 * Returns the compressed size in bytes (the imageSize to pass to
 * glCompressedTexImage2DARB), 0 for an argument it does not take. */
unsigned int xglCompressS3TC(const void *pixels, int width, int height, unsigned int format,
                             unsigned int internalFormat, void *out);

#ifdef __cplusplus
}
#endif

#endif /* __xgl_h_ */
