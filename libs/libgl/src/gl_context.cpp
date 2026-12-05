/*
 * libgl: context creation, swap, errors, glGetString, glFlush/glFinish.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

Context *g_ctx = nullptr;

// Waits until the GPU has done everything pushed so far, by spinning on a
// fence. D3D's own waits (BlockUntilIdle, and the one inside Lock) put a
// new fence at the end of the push buffer, then patch a wake-up interrupt
// into it and sleep. When the GPU is idle it can run past the fence before
// the patch lands, the interrupt never comes and the thread sleeps for good
// (seen on hardware in piglit's blend, after thousands of readbacks). So
// libgl waits here and locks with D3DLOCK_NOOVERWRITE.
// Aux buffers: offscreen colour surfaces of the window's size and format,
// sharing its depth/stencil buffer (as GL's aux buffers do), made the first
// time one is drawn to or read. Not on a multisampled window, whose depth
// buffer is a larger surface than a render target D3D makes.
int aux_buffer_count()
{
    D3DSurface *bb = D3DDevice_GetBackBuffer2(0);
    if (!bb)
        return 0;
    D3DSURFACE_DESC d;
    D3DSurface_GetDesc(bb, &d);
    D3DResource_Release((D3DResource *)bb);
    DWORD ms = (DWORD)d.MultiSampleType;
    return (ms == 0 || ms == 0x11) ? 4 : 0;
}

D3DSurface *colour_surface(GLenum which)
{
    Context *c = g_ctx;
    if (which >= GL_AUX0 && which < GL_AUX0 + 4) {
        int i = (int)(which - GL_AUX0);
        if (!c->aux[i]) {
            D3DSurface *bb = D3DDevice_GetBackBuffer2(0);
            if (!bb)
                return nullptr;
            D3DSURFACE_DESC d;
            D3DSurface_GetDesc(bb, &d);
            D3DResource_Release((D3DResource *)bb);
            if (D3DDevice_CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, FALSE,
                                             &c->aux[i]) != S_OK) {
                c->aux[i] = nullptr;
                return nullptr;
            }
            // GL leaves a new buffer's contents undefined; start it black.
            D3DSurface *rt = D3DDevice_GetRenderTarget2();
            D3DSurface *zs = D3DDevice_GetDepthStencilSurface2();
            D3DDevice_SetRenderTarget(c->aux[i], zs);
            D3DDevice_Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
            D3DDevice_SetRenderTarget(rt, zs);
            if (rt) D3DResource_Release((D3DResource *)rt);
            if (zs) D3DResource_Release((D3DResource *)zs);
            c->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR;
        }
        D3DResource_AddRef((D3DResource *)c->aux[i]);
        return c->aux[i];
    }
    return D3DDevice_GetBackBuffer2(which == GL_FRONT ? -1 : 0);
}

// GL_FRONT draws into the buffer on screen (D3D's back buffer -1).
void apply_draw_buffer()
{
    Context *c = g_ctx;
    if (c->fbo) {
        fbo_reapply();
        return;
    }
    // The window's own depth buffer: D3D's current one may be a framebuffer
    // object's (smaller than the window; drawing past it faults the GPU).
    D3DSurface *rt = colour_surface(c->drawBuffer);
    if (rt) {
        D3DDevice_SetRenderTarget(rt, c->winDepth);
        D3DResource_Release((D3DResource *)rt);
    }
    c->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR;
}

DWORD g_gpuEpoch;

// Memory xglInit took (RXDK-Libs-Tests/Piglit local/memory-budget): the D3D device
// (frame buffers, push buffer) and libgl's context.
extern "C" unsigned xgl_mem_device_kb, xgl_mem_context_kb;
unsigned xgl_mem_device_kb, xgl_mem_context_kb;

static unsigned avail_kb()
{
    MEMORYSTATUS ms;
    GlobalMemoryStatus(&ms);
    return (unsigned)(ms.dwAvailPhys / 1024);
}

extern "C" unsigned long long xgl_prof[18];
unsigned long long xgl_prof[18];

// Waits for a fence without D3D's sleep (see above). The console has one CPU,
// so how the wait gives it up decides what the title's other threads (a
// loader, a sound bank build, a streamer) get and how late the drawing thread
// comes back:
// - a bare spin holds the CPU for as long as the GPU is busy, starving them;
// - yielding (SwitchToThread) hands over the rest of the quantum, and a busy
//   thread of the same priority keeps it all, 20 ms, which is a whole frame
//   and more at 60 Hz (measured: every libgl wait came back 20 ms late while
//   a loader ran);
// - sleeping one timer tick releases the CPU to any thread at any priority
//   and returns within about a millisecond, before a thread of lower priority
//   can hold it up.
// So a short wait (most of them: a draw or two still in flight) is spun out,
// and a long one sleeps a tick at a time. A title that keeps worker threads
// busy should still run its drawing thread above their priority, so that it
// takes the CPU back as soon as it wakes.
static const unsigned long long kFenceSpinCycles = 100000; // ~0.14 ms at 733 MHz

// The kernel's delay (xboxkrnl ordinal 99). Sleep(1) asks for a whole
// millisecond; the shortest relative interval asks only for the next clock
// tick.
extern "C" LONG __stdcall KeDelayExecutionThread(CHAR WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval);

// Performance counter ticks spent in fence_wait (xglGetGpuWaitMicroseconds).
static unsigned long long s_waitTicks;

void fence_wait(DWORD fence)
{
    if (!D3DDevice_IsFencePending(fence))
        return;
    D3DDevice_KickPushBuffer();
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    unsigned long long until = __builtin_ia32_rdtsc() + kFenceSpinCycles;
    while (D3DDevice_IsFencePending(fence)) {
        if (__builtin_ia32_rdtsc() < until) {
            __asm__ __volatile__("rep; nop");   // PAUSE (a plain NOP on the Pentium III)
        } else {
            LARGE_INTEGER tick;
            tick.QuadPart = -1;                 // 100 ns, relative: up to the next tick
            KeDelayExecutionThread(1 /* UserMode */, FALSE, &tick);
        }
    }
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    s_waitTicks += (unsigned long long)(end.QuadPart - start.QuadPart);
}

} // namespace xgl

extern "C" unsigned int xglGetGpuWaitMicroseconds(int reset)
{
    static unsigned long long frequency;
    if (!frequency) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        frequency = f.QuadPart > 0 ? (unsigned long long)f.QuadPart : 1;
    }
    unsigned long long ticks = xgl::s_waitTicks;
    unsigned long long us = ticks / frequency * 1000000ull + ticks % frequency * 1000000ull / frequency;
    if (reset)
        xgl::s_waitTicks = 0;
    return us > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)us;
}

namespace xgl {

// Display pacing (xglGetDisplayFrameMicroseconds). D3D calls the swap
// callback from the GPU's interrupt when it reaches a swap, with the
// vertical blank the frame goes on screen at: kept here, with its distance
// from the one before (whole numbers only; the interrupt has no FPU state).
static volatile DWORD s_flipVBlank, s_flipInterval, s_flipSeen;

static void __cdecl swap_reached(D3DSWAPDATA *data)
{
    if (s_flipSeen)
        s_flipInterval = data->SwapVBlank - s_flipVBlank;
    s_flipVBlank = data->SwapVBlank;
    s_flipSeen = 1;
}

} // namespace xgl

extern "C" unsigned int xglGetDisplayFrameMicroseconds(void)
{
    using namespace xgl;
    if (!g_ctx || !g_ctx->ownsDevice || g_ctx->presentInterval == D3DPRESENT_INTERVAL_IMMEDIATE)
        return 0;
    DWORD blanks = s_flipInterval;
    if (blanks == 0)
        return 0;
    static UINT hz;
    if (!hz) {
        D3DDISPLAYMODE mode;
        memset(&mode, 0, sizeof(mode));
        D3DDevice_GetDisplayMode(&mode);
        hz = mode.RefreshRate ? mode.RefreshRate : 60;
    }
    unsigned long long us = ((unsigned long long)blanks * 1000000ull + hz / 2) / hz;
    return us > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)us;
}

namespace xgl {

void gpu_idle()
{
    XGL_PROF(PROF_IDLE);
#ifdef XGL_PROFILE
    xgl_prof[PROF_IDLES]++;
#endif
    DWORD f = D3DDevice_InsertFence();
    D3DDevice_KickPushBuffer();
    fence_wait(f);
    g_gpuEpoch++;                     // every draw so far is done (buffer_busy)
}

void set_error(GLenum e)
{
    if (g_ctx && g_ctx->error == GL_NO_ERROR)
        g_ctx->error = e;
}

// NV2A method NV097_SET_FLAT_SHADE_OP: D3D picks the first vertex of a
// primitive for flat shading, GL the last one.
static const DWORD kNv097SetFlatShadeOp = 0x000009fc;

static void push_flat_shade_last_vertex()
{
    DWORD *p = D3DDevice_BeginPush(2);
    p[0] = (1u << 18) | (0u << 13) | kNv097SetFlatShadeOp;   // subchannel 0 = Kelvin
    p[1] = 0;                                               // LAST_VTX
    D3DDevice_EndPush(p + 2);
}

static void context_defaults(Context *c)
{
    c->error = GL_NO_ERROR;
    c->dirty = DIRTY_ALL;

    c->color[0] = c->color[1] = c->color[2] = c->color[3] = 1.0f;
    c->normal[0] = 0.0f; c->normal[1] = 0.0f; c->normal[2] = 1.0f;

    c->viewport[0] = 0; c->viewport[1] = 0;
    c->viewport[2] = c->width; c->viewport[3] = c->height;
    c->depthNear = 0.0f; c->depthFar = 1.0f;

    c->pointSize = 1.0f; c->lineWidth = 1.0f;
    c->cullMode = GL_BACK; c->frontFace = GL_CCW;
    c->polyModeFront = c->polyModeBack = GL_FILL;
    c->shadeModel = GL_SMOOTH;

    c->scissor[0] = 0; c->scissor[1] = 0;
    c->scissor[2] = c->width; c->scissor[3] = c->height;
    c->alphaFunc = GL_ALWAYS; c->alphaRef = 0.0f;
    c->stencilFunc = GL_ALWAYS; c->stencilRef = 0;
    c->stencilValueMask = 0xFFFFFFFFu; c->stencilWriteMask = 0xFFFFFFFFu;
    c->stencilFail = c->stencilZFail = c->stencilZPass = GL_KEEP;
    c->stencilBack = { GL_ALWAYS, 0, 0xFFFFFFFFu, 0xFFFFFFFFu, GL_KEEP, GL_KEEP, GL_KEEP };
    c->stencilBackExt = c->stencilBack;
    c->activeStencilFace = GL_FRONT;
    imaging_defaults(c);
    c->depthFunc = GL_LESS; c->depthWrite = true;
    c->blendSrc = GL_ONE; c->blendDst = GL_ZERO;
    c->dither = true;
    c->logicOp = GL_COPY;
    c->colorMask[0] = c->colorMask[1] = c->colorMask[2] = c->colorMask[3] = true;
    c->fogMode = GL_EXP; c->fogDensity = 1.0f; c->fogStart = 0.0f; c->fogEnd = 1.0f;

    c->clearDepth = 1.0f;
    c->drawBuffer = c->readBuffer = GL_BACK;

    // GL 1.2-1.5 and the rest of GL 1.1's defaults
    c->blendSrcAlpha = GL_ONE; c->blendDstAlpha = GL_ZERO;
    c->blendEquation = c->blendEquationAlpha = GL_FUNC_ADD;
    c->multisample = true;
    c->sampleCoverageValue = 1.0f;
    c->fogCoordSource = GL_FRAGMENT_DEPTH;
    c->pointSizeMin = 0.0f; c->pointSizeMax = 63.875f; c->pointFadeThreshold = 1.0f;
    c->pointAttenuation[0] = 1.0f;
    c->edgeFlag = true;
    c->indexMask = 0xFFFFFFFFu;
    c->currentIndex = 1.0f;
    c->lineStippleFactor = 1;
    c->lineStipplePattern = 0xFFFF;
    memset(c->polygonStippleMask, 0xFF, sizeof(c->polygonStippleMask));
    c->renderMode = GL_RENDER;
    c->secondaryColor[3] = 1.0f;
    c->unpackImageHeight = c->unpackSkipImages = 0;
    c->packImageHeight = c->packSkipImages = 0;

    c->hintPerspective = c->hintPointSmooth = c->hintLineSmooth =
        c->hintPolygonSmooth = c->hintFog = GL_DONT_CARE;
    c->hintGenerateMipmap = c->hintTextureCompression = c->hintMultisampleFilter = GL_DONT_CARE;

    c->unpackAlignment = 4; c->packAlignment = 4;

    c->vertexArray.size = 4;  c->vertexArray.type = GL_FLOAT;
    c->normalArray.size = 3;  c->normalArray.type = GL_FLOAT;
    c->colorArray.size = 4;   c->colorArray.type = GL_FLOAT;
    c->secondaryColorArray.size = 3; c->secondaryColorArray.type = GL_FLOAT;
    c->fogCoordArray.size = 1; c->fogCoordArray.type = GL_FLOAT;
    c->indexArray.size = 1;   c->indexArray.type = GL_FLOAT;
    c->edgeFlagArray.size = 1; c->edgeFlagArray.type = GL_UNSIGNED_BYTE;
    for (int i = 0; i < kMaxUnits; i++) {
        c->texArray[i].size = 4;
        c->texArray[i].type = GL_FLOAT;
    }
}

static bool create_context()
{
    Context *c = (Context *)calloc(1, sizeof(Context));
    if (!c)
        return false;
    g_ctx = c;

    D3DSurface *bb = D3DDevice_GetBackBuffer2(0);
    if (bb) {
        D3DSURFACE_DESC d;
        D3DSurface_GetDesc(bb, &d);
        // A multisampled back buffer: samples per pixel across and down.
        DWORD ms = (DWORD)d.MultiSampleType;
        int sx = ms ? (int)((ms >> 4) & 15) : 1, sy = ms ? (int)(ms & 15) : 1;
        if (sx < 1) sx = 1;
        if (sy < 1) sy = 1;
        c->samples = sx * sy > 1 ? sx * sy : 0;
        c->width = c->surfaceWidth = (int)d.Width / sx;
        c->height = c->surfaceHeight = (int)d.Height / sy;
        c->colorFormat = d.Format;
        D3DResource_Release((D3DResource *)bb);
    }
    D3DSurface *zs = D3DDevice_GetDepthStencilSurface2();
    if (zs) {
        D3DSURFACE_DESC d;
        D3DSurface_GetDesc(zs, &d);
        switch (d.Format) {
        case D3DFMT_D16: case D3DFMT_LIN_D16: case D3DFMT_F16: case D3DFMT_LIN_F16:
            c->depthBits = 16; c->stencilBits = 0; break;
        default:
            c->depthBits = 24; c->stencilBits = 8; break;
        }
        c->winDepth = zs;              // keeps the reference until xglShutdown
    }

    context_defaults(c);
    combiners_defaults(c);
    vp_init();
    matrix_init();
    light_init();
    texture_init();
    fbo_init();
    texgen_init();
    vertex_init();
    arrays_init();
    pixels_init();
    raster_init();
    eval_init();
    lists_init();

    g_ctx->lineOffset = false;         // GL's pixel centres (set_drawing_mode)
    reset_screen_offset();
    push_flat_shade_last_vertex();
    apply_all_state();
    send_current_attributes();
    return true;
}

} // namespace xgl

using namespace xgl;

extern "C" {

// D3D throttles a swap on the one two swaps before it (SWAP_THROTTLE_QUEUE_SIZE
// in libd3d8's device.hpp) and waits with BlockOnTime, which either spins with
// the CPU held or sleeps on the patched-in interrupt that can be missed (see
// gpu_idle): measured, a 720p title's loading screen stood still for 1.7 s in
// one such swap. So libgl waits for that swap itself first, with a fence put in
// just after it (never earlier than D3D's own), and D3D finds nothing to wait
// for. The fences belong to the device: a new device numbers its fences from
// the start again, so one kept from the last would not be reached for as many
// fences as the old device had put in (measured: piglit's next test hung in its
// first swap). xglShutdown forgets them.
static DWORD s_swapFence[2];
static bool s_swapFenced[2];
static unsigned s_swapCount;

int xglInit(const XGLConfig *cfg)
{
    if (g_ctx)
        return 1;

    XGLConfig def = {};
    if (cfg)
        def = *cfg;

    // Size 0 = the mode the console's video settings ask for (the usual XDK
    // rule): 720p, then 480p on the HDTV pack, 720x480 when widescreen is
    // on, else 640x480. 1080i is not picked: its buffers alone are ~24 MB.
    DWORD vflags = XGetVideoFlags();
    bool hdtv = XGetAVPack() == XC_AV_PACK_HDTV;
    bool wide = (vflags & XC_VIDEO_FLAGS_WIDESCREEN) != 0;
    UINT w = def.width, h = def.height;
    DWORD presentFlags = 0;
    if (!w || !h) {
        if (hdtv && (vflags & XC_VIDEO_FLAGS_HDTV_720p) && !(def.flags & XGL_FLAG_SD_ONLY)) {
            w = 1280; h = 720;
            presentFlags = D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN;
        } else if (hdtv && (vflags & XC_VIDEO_FLAGS_HDTV_480p)) {
            w = 720; h = 480;
            presentFlags = D3DPRESENTFLAG_PROGRESSIVE | (wide ? D3DPRESENTFLAG_WIDESCREEN : 0);
        } else if (wide) {
            w = 720; h = 480;
            presentFlags = D3DPRESENTFLAG_WIDESCREEN;
        } else {
            w = 640; h = 480;
        }
    } else {
        // An explicit size: progressive when the console allows it; 1080
        // lines are 1080i.
        if (h >= 1080)
            presentFlags = D3DPRESENTFLAG_INTERLACED | D3DPRESENTFLAG_WIDESCREEN;
        else if (h >= 720)
            presentFlags = D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN;
        else if (hdtv && (vflags & XC_VIDEO_FLAGS_HDTV_480p))
            presentFlags = D3DPRESENTFLAG_PROGRESSIVE;
        if (wide && h < 720)
            presentFlags |= D3DPRESENTFLAG_WIDESCREEN;
    }

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.BackBufferFormat = (def.colorBits == 16) ? D3DFMT_R5G6B5
                          : (def.flags & XGL_FLAG_NO_ALPHA) ? D3DFMT_X8R8G8B8 : D3DFMT_A8R8G8B8;
    pp.BackBufferCount = (def.flags & XGL_FLAG_TRIPLE_BUFFER) ? 2 : 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    if (def.depthBits != XGL_NO_DEPTH) {
        pp.EnableAutoDepthStencil = TRUE;
        bool want16 = def.depthBits == 16;
        pp.AutoDepthStencilFormat = want16 ? D3DFMT_D16 : D3DFMT_D24S8;
    }
    pp.Flags = presentFlags;
    if (def.flags & XGL_FLAG_MULTISAMPLE_4)
        pp.MultiSampleType = D3DMULTISAMPLE_4_SAMPLES_MULTISAMPLE_LINEAR;
    else if (def.flags & XGL_FLAG_MULTISAMPLE_2)
        pp.MultiSampleType = D3DMULTISAMPLE_2_SAMPLES_MULTISAMPLE_LINEAR;
    pp.FullScreen_PresentationInterval =
        (def.swapInterval == XGL_SWAP_IMMEDIATE) ? D3DPRESENT_INTERVAL_IMMEDIATE
                                                 : D3DPRESENT_INTERVAL_ONE;

    D3DDevice *dev = nullptr;
    unsigned kb0 = avail_kb();
    if (Direct3D_CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, nullptr,
                              D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev) != S_OK) {
        // Triple buffering asked for and the device not made so (memory):
        // double buffered, as XGL_FLAG_TRIPLE_BUFFER promises.
        if (pp.BackBufferCount < 2)
            return 0;
        pp.BackBufferCount = 1;
        if (Direct3D_CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, nullptr,
                                  D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev) != S_OK)
            return 0;
    }
    unsigned kb1 = avail_kb();
    if (!create_context())
        return 0;
    xgl_mem_device_kb = kb0 - kb1;
    xgl_mem_context_kb = kb1 - avail_kb();
    g_ctx->ownsDevice = true;
    // The window is the size asked for (a multisampled surface is larger).
    g_ctx->width = g_ctx->surfaceWidth = g_ctx->winWidth = (int)w;
    g_ctx->height = g_ctx->surfaceHeight = g_ctx->winHeight = (int)h;
    g_ctx->viewport[2] = g_ctx->scissor[2] = (GLint)w;
    g_ctx->viewport[3] = g_ctx->scissor[3] = (GLint)h;
    g_ctx->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR;
    g_ctx->flags = def.flags;
    g_ctx->presentInterval = pp.FullScreen_PresentationInterval;
    g_ctx->presentParams = pp;
    if (def.depthBits == XGL_NO_DEPTH) {
        g_ctx->depthBits = 0;
        g_ctx->stencilBits = 0;
    }
    // The device is libgl's, so is its swap callback (display pacing).
    s_flipSeen = 0;
    s_flipInterval = 0;
    D3DDevice_SetSwapCallback(swap_reached);
    return 1;
}

int xglInitWithDevice(void)
{
    if (g_ctx)
        return 1;
    return create_context() ? 1 : 0;
}

void xglShutdown(void)
{
    if (!g_ctx)
        return;
    lists_shutdown();
    eval_shutdown();
    attrib_shutdown();
    select_shutdown();
    raster_shutdown();
    buffer_shutdown();
    arrays_shutdown();
    vertex_shutdown();
    fbo_shutdown();
    vp_shutdown();
    texture_shutdown();
    combine_shutdown();
    if (g_ctx->winDepth)
        D3DResource_Release((D3DResource *)g_ctx->winDepth);
    imaging_shutdown(g_ctx);
    for (int i = 0; i < 4; i++)
        if (g_ctx->aux[i]) {
            gpu_idle();
            D3DResource_Release((D3DResource *)g_ctx->aux[i]);
        }
    bool owns = g_ctx->ownsDevice;
    free(g_ctx);
    g_ctx = nullptr;
    s_swapFenced[0] = s_swapFenced[1] = false;
    s_swapCount = 0;
    if (owns) {
        gpu_idle();
        D3DDevice_SetSwapCallback(nullptr);
        s_flipSeen = 0;
        s_flipInterval = 0;
        D3DDevice_Release();
    }
}

void xglSwapBuffers(void)
{
    if (!g_ctx)
        return;
    unsigned slot = s_swapCount & 1;  // holds the fence of the swap two back
    if (s_swapFenced[slot])
        fence_wait(s_swapFence[slot]);
    // A multisampled back buffer is resolved by D3D drawing it as a quad
    // through texture stage 0 (present.cpp's copy), which leaves
    // D3DRS_POINTSPRITEENABLE alone; while it is on, D3D's fixed-function
    // combiner reads stage 0's texture from stage 3 (the sprite stage):
    // measured, a frame ending with point sprites enabled resolved to white
    // (local/msaa-coverage). Off for the swap, back after it.
    bool sprite = g_ctx->samples > 0 && D3D__RenderState[D3DRS_POINTSPRITEENABLE];
    if (sprite)
        D3DDevice_SetRenderState(D3DRS_POINTSPRITEENABLE, FALSE);
    D3DDevice_Swap(D3DSWAP_DEFAULT);
    s_swapFence[slot] = D3DDevice_InsertFence();
    s_swapFenced[slot] = true;
    s_swapCount++;
    if (sprite)
        apply_point_line();
    if (g_ctx->fbo) {
        apply_draw_buffer();
        return;
    }
    // The swap turned the front buffer into the back one: keep drawing to
    // whichever GL asked for.
    if (g_ctx->drawBuffer == GL_FRONT)
        apply_draw_buffer();
}

void xglSwapInterval(unsigned int interval)
{
    if (!g_ctx)
        return;
    Context *c = g_ctx;
    DWORD v = (interval == XGL_SWAP_IMMEDIATE || interval == 0)
                  ? D3DPRESENT_INTERVAL_IMMEDIATE : D3DPRESENT_INTERVAL_ONE;
    if (v == c->presentInterval || c->inBegin)
        return;
    c->presentInterval = v;
    D3DDevice_SetRenderState(D3DRS_PRESENTATIONINTERVAL, v);
    // This libd3d8 copies the interval from the present parameters when it
    // makes the frame buffers and Swap reads only that copy, never
    // D3DRS_PRESENTATIONINTERVAL (changing it alone left the frame rate capped at
    // 60 fps). Reset with the new interval:
    // on Xbox it only remakes the frame buffers and keeps all other state.
    // The window's depth buffer is one of them, so libgl's reference to the
    // old one is dropped first and the new one taken after.
    if (!c->ownsDevice)
        return;
    gpu_idle();
    if (c->winDepth) {
        D3DResource_Release((D3DResource *)c->winDepth);
        c->winDepth = nullptr;
    }
    c->presentParams.FullScreen_PresentationInterval = v;
    D3DDevice_Reset(&c->presentParams);
    c->winDepth = D3DDevice_GetDepthStencilSurface2();
    apply_draw_buffer();                 // the new back buffer, or the bound FBO
}

void xglInvalidateState(void)
{
    if (!g_ctx)
        return;
    g_ctx->lineOffset = false;         // GL's pixel centres (set_drawing_mode)
    reset_screen_offset();
    push_flat_shade_last_vertex();
    g_ctx->currentShader = 0;
    combine_invalidate();
    g_ctx->dirty = DIRTY_ALL;
    apply_all_state();
    send_current_attributes();
}

void xglGetDrawableSize(int *width, int *height)
{
    if (width) *width = g_ctx ? g_ctx->surfaceWidth : 0;
    if (height) *height = g_ctx ? g_ctx->surfaceHeight : 0;
}

void xglSetWindowSize(int width, int height)
{
    Context *c = g_ctx;
    if (!c || c->inBegin)
        return;
    if (width <= 0 || height <= 0) {
        width = c->surfaceWidth;
        height = c->surfaceHeight;
    }
    if (width > c->surfaceWidth) width = c->surfaceWidth;
    if (height > c->surfaceHeight) height = c->surfaceHeight;
    c->winWidth = width;
    c->winHeight = height;
    if (c->fbo)
        return;                          // the window's size applies once it is bound again
    if (width == c->width && height == c->height)
        return;
    c->width = width;
    c->height = height;
    raster_window_changed();             // the accumulation buffer is window-sized
    apply_polygon_stipple();             // its rows are aligned to the window
    c->dirty |= DIRTY_VIEWPORT | DIRTY_SCISSOR | DIRTY_PROJECTION;
}

GLenum APIENTRY glGetError(void)
{
    if (!g_ctx)
        return GL_INVALID_OPERATION;
    if (g_ctx->inBegin) {
        // GL: calling glGetError between glBegin/glEnd is itself an error;
        // it returns 0 and records GL_INVALID_OPERATION for later.
        set_error(GL_INVALID_OPERATION);
        return GL_NO_ERROR;
    }
    GLenum e = g_ctx->error;
    g_ctx->error = GL_NO_ERROR;
    return e;
}

const GLubyte *APIENTRY glGetString(GLenum name)
{
    if (!g_ctx || g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return nullptr;
    }
    switch (name) {
    case GL_VENDOR:     return (const GLubyte *)"Team Resurgent";
    case GL_RENDERER:   return (const GLubyte *)"RXDK libgl on NV2A (Direct3D 8)";
    case GL_PROGRAM_ERROR_STRING_ARB: return (const GLubyte *)vp_error_string();
    case GL_VERSION:    return (const GLubyte *)"1.5 RXDK libgl";
    case GL_EXTENSIONS:
        return (const GLubyte *)
            "GL_ARB_depth_clamp GL_ARB_depth_texture GL_ARB_imaging GL_ARB_matrix_palette GL_ARB_multisample GL_ARB_multitexture GL_ARB_occlusion_query "
            "GL_ARB_point_parameters GL_ARB_point_sprite GL_ARB_shadow "
            "GL_ARB_texture_border_clamp GL_ARB_texture_compression GL_ARB_texture_cube_map "
            "GL_ARB_texture_env_add GL_ARB_texture_env_combine GL_ARB_texture_env_crossbar "
            "GL_ARB_texture_env_dot3 GL_ARB_texture_mirrored_repeat GL_ARB_texture_non_power_of_two GL_ARB_texture_rectangle GL_ARB_transpose_matrix "
            "GL_ARB_vertex_blend GL_ARB_vertex_buffer_object GL_ARB_vertex_program GL_ARB_window_pos "
            "GL_EXT_bgra GL_EXT_blend_color GL_EXT_blend_equation_separate GL_EXT_blend_func_separate GL_EXT_blend_minmax GL_EXT_blend_subtract GL_EXT_color_subtable GL_EXT_compiled_vertex_array "
            "GL_EXT_copy_texture GL_EXT_draw_range_elements GL_EXT_fog_coord GL_EXT_framebuffer_object GL_EXT_multi_draw_arrays "
            "GL_EXT_packed_depth_stencil GL_EXT_packed_pixels GL_EXT_paletted_texture GL_EXT_point_parameters GL_EXT_polygon_offset GL_EXT_rescale_normal GL_EXT_secondary_color "
            "GL_EXT_separate_specular_color GL_EXT_shared_texture_palette GL_EXT_stencil_two_side GL_EXT_stencil_wrap GL_EXT_subtexture GL_EXT_texture3D "
            "GL_EXT_texture_compression_s3tc GL_EXT_texture_cube_map GL_EXT_texture_edge_clamp "
            "GL_EXT_texture_env_add GL_EXT_texture_env_combine GL_EXT_texture_env_dot3 "
            "GL_EXT_texture_filter_anisotropic GL_EXT_texture_lod_bias GL_EXT_texture_object GL_EXT_texture_rectangle GL_EXT_vertex_array GL_EXT_vertex_weighting "
            "GL_ATI_separate_stencil GL_IBM_texture_mirrored_repeat GL_NV_blend_square GL_NV_depth_clamp "
            "GL_NV_fence GL_NV_fog_distance GL_NV_multisample_filter_hint GL_NV_occlusion_query GL_NV_register_combiners GL_NV_register_combiners2 "
            "GL_NV_texgen_reflection GL_NV_texture_env_combine4 GL_NV_vertex_program GL_NV_vertex_program1_1 "
            "GL_NV_texture_rectangle GL_NV_texture_shader GL_NV_texture_shader2 GL_SGIS_generate_mipmap GL_SGIS_texture_edge_clamp GL_SGIS_texture_lod";
    }
    set_error(GL_INVALID_ENUM);
    return nullptr;
}

void APIENTRY glFlush(void)
{
    if (!g_ctx) return;
    CHECK_NOT_IN_BEGIN();
    D3DDevice_KickPushBuffer();
}

void APIENTRY glFinish(void)
{
    if (!g_ctx) return;
    CHECK_NOT_IN_BEGIN();
    gpu_idle();
}

} // extern "C"
