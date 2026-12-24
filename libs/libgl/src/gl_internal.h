/*
 * libgl internals: the single GL context and the helpers the gl_*.cpp files share.
 *
 * libgl translates OpenGL onto the Xbox D3D8 driver (libd3d8), which is a thin
 * layer over NV2A push buffers, so all transform, rasterisation and texturing
 * runs on the GPU. Notes on how GL maps onto it:
 *
 *  - Matrices: a GL column-major matrix has the same memory layout as the
 *    D3D row-major matrix D3D wants for its row-vector maths, so they are
 *    passed through as-is. The whole modelview goes in WORLD, VIEW is
 *    identity, and the projection gets z' = (z + w) / 2 so GL's [-w, w]
 *    clip depth lands in D3D's [0, w].
 *  - Window coordinates: NDC is y-up in both APIs, so geometry is not
 *    flipped; only rectangles given in window coordinates (viewport,
 *    scissor, read-back) are converted from GL's bottom-left origin.
 *    SetScreenSpaceOffset(-0.5, -0.5) gives GL's pixel-centre rules.
 *  - Immediate mode uses the Xbox Begin/End path: glColor & co. write the
 *    NV2A's persistent vertex attributes and glVertex emits a vertex, which
 *    is exactly GL's current-value model. Vertex arrays are packed into a
 *    scratch buffer and drawn with DrawVerticesUP; attributes without an
 *    array come from the same persistent values.
 *  - Flat shading uses GL's last-vertex rule (NV097_SET_FLAT_SHADE_OP).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#pragma once

#include <xtl.h>
#include <xgraphics.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#define GL_GLEXT_PROTOTYPES 1
// The implementations are compiled under internal names; the public gl*
// symbols are the display-list dispatch (gl_dispatch.cpp, generated).
#ifndef XGL_NO_RENAME
#include "gl_rename.h"
#endif
#include <GL/gl.h>
#include <GL/xgl.h>

// libgl builds with -fno-builtin, which made fabsf and sqrtf calls into libc
// returning through the x87 stack (four of them a vertex in the user clip
// plane test, gl_select.cpp). The instructions themselves (andps, sqrtss),
// with the same results.
#include <math.h>
static inline float xgl_fabsf(float x) { return __builtin_fabsf(x); }
static inline float xgl_sqrtf(float x)
{
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}
#define fabsf(x) xgl_fabsf(x)
#define sqrtf(x) xgl_sqrtf(x)

namespace xgl {

// D3DDevice_SetVertexData4f inline, through D3D's own inline push
// (D3DDevice_BeginState: a compare against the push buffer's threshold and
// no lazy-state flush, as in SetVertexData4f itself): immediate mode sends
// one or more a vertex, and the call, its five stacked arguments and their
// reload cost as much as the write. Register -1 is D3DVSDE_VERTEX
// (NV097_SET_VERTEX4F, which emits the vertex), the others
// NV097_SET_VERTEX_DATA4F_M(reg).
static inline void vertex_data4f(int reg, float a, float b, float c, float d)
{
    DWORD *p = D3DDevice_BeginState(5);
    p[0] = reg < 0 ? D3DPUSH_ENCODE(0x1518, 4) : D3DPUSH_ENCODE(0x1a00 + 16 * (DWORD)reg, 4);
    __builtin_memcpy(p + 1, &a, 4);
    __builtin_memcpy(p + 2, &b, 4);
    __builtin_memcpy(p + 3, &c, 4);
    __builtin_memcpy(p + 4, &d, 4);
    D3DDevice_EndState(p + 5);
}

constexpr int kMaxUnits = 4;          // NV2A texture stages
constexpr int kModelviewDepth = 32;
constexpr int kProjectionDepth = 4;
constexpr int kTextureDepth = 4;
constexpr int kPaletteMatrices = 32;      // GL_ARB_matrix_palette
// GL_ARB_imaging (gl_imaging.cpp)
constexpr int kMaxColorTableWidth = 256;
constexpr int kMaxConvolution = 7;          // MAX_CONVOLUTION_WIDTH/HEIGHT
constexpr int kMaxHistogramWidth = 256;
constexpr int kColorMatrixDepth = 2;

constexpr int kProgramMatrices = 8;       // GL_MATRIX0_ARB..
constexpr int kProgramMatrixDepth = 4;
constexpr int kMaxTextureSize = 4096;
constexpr int kMaxTextureLevels = 13; // 4096 -> 1
constexpr int kMaxPixelMap = 256;     // GL_MAX_PIXEL_MAP_TABLE
constexpr int kNameStackDepth = 64;   // GL_MAX_NAME_STACK_DEPTH
constexpr int kAttribDepth = 16;      // GL_MAX_(CLIENT_)ATTRIB_STACK_DEPTH

// ---------------------------------------------------------------------------
// Small maths
// ---------------------------------------------------------------------------

struct Mat4 {
    float m[16];                      // column-major, as GL stores it
};

struct ColorTable {
    GLint ifmt;
    GLenum base;
    GLsizei width;
    GLfloat scale[4], bias[4];
    GLfloat *data;                          // width x RGBA (L and I spread over RGB)
};

struct ConvFilter {
    GLint ifmt;
    GLenum base;
    GLsizei w, h;
    GLfloat data[kMaxConvolution * kMaxConvolution * 4];   // separable: the row filter
    GLfloat column[kMaxConvolution * 4];                      // separable: the column filter
    GLfloat scale[4], bias[4];
    GLenum borderMode;
    GLfloat borderColor[4];
};

struct ImagingState {
    ColorTable table[3], proxyTable[3];     // COLOR_TABLE, POST_CONVOLUTION_, POST_COLOR_MATRIX_
    bool tableOn[3];
    ConvFilter conv[3];                     // CONVOLUTION_1D, CONVOLUTION_2D, SEPARABLE_2D
    bool convOn[3];
    GLfloat postConvScale[4], postConvBias[4];
    Mat4 colorMatrix[kColorMatrixDepth];
    int colorMatrixDepth;
    GLfloat postCMScale[4], postCMBias[4];
    bool histOn, histSink, proxyHistSink;
    GLsizei histWidth, proxyHistWidth;
    GLenum histFmt, proxyHistFmt;
    GLuint hist[4][kMaxHistogramWidth];
    bool minmaxOn, minmaxSink;
    GLenum minmaxFmt;
    GLfloat minv[4], maxv[4];
};

void mat_identity(Mat4 &r);
bool mat_is_identity(const Mat4 &a);
void mat_mul(Mat4 &r, const Mat4 &a, const Mat4 &b);   // r = a * b
bool mat_invert(Mat4 &r, const Mat4 &a);                // false if singular

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float fsqrt(float v) { return xgl_sqrtf(v); }   // (__builtin_sqrtf is a libc call while errno is kept)

// ---------------------------------------------------------------------------
// Texture objects
// ---------------------------------------------------------------------------

enum TexTarget { TEX_1D, TEX_2D, TEX_3D, TEX_CUBE, TEX_RECT, TEX_TARGETS };

// A colour table (GL_EXT_paletted_texture): a 256-entry D3D palette and
// the RGBA8 entries GL reads back.
struct Palette {
    D3DPalette *pal;                  // NULL until glColorTableEXT
    uint8_t *rgba;                    // 256 entries
    GLsizei width;
    GLint internal;
    GLenum base;                      // GL_RGBA, GL_RGB, GL_LUMINANCE, ...
};

struct TexBorder;                     // gl_texture.cpp

// GL_NV_register_combiners(2): the application's combiner setup.
struct CombinerInput {
    GLenum input, mapping, usage;
};
struct CombinerPortion {
    CombinerInput in[4];              // A, B, C, D
    GLenum abOut, cdOut, sumOut, scale, bias;
    bool abDot, cdDot, muxSum;
};
struct RegisterCombiners {
    CombinerPortion stage[8][2];      // [stage][0 = RGB, 1 = alpha]
    CombinerInput final[7];           // A..G
    GLfloat constColor[2][4];         // CONSTANT_COLOR0/1_NV
    GLfloat stageConst[8][2][4];      // per-stage constants (combiners2)
    GLint numGeneral;
    bool colorSumClamp;
};

struct Texture {
    GLuint name;
    GLenum target;                    // 0 until first bound
    Texture *hashNext;

    D3DBaseTexture *tex;              // NULL until there is an image
    D3DFORMAT fmt;
    UINT bpp;                         // bytes per texel (0 for compressed formats)
    UINT blockBytes;                  // compressed: bytes per 4x4 block
    GLenum baseFormat;                // GL_RGBA, GL_RGB, GL_ALPHA, ..., GL_DEPTH_COMPONENT
    GLint internalFormat;             // as the application asked for it
    GLsizei width, height, depth;     // level 0 of the storage
    int levels;                       // levels in the D3D texture
    uint32_t definedLevels[6];        // bit n = level n specified (per cube face)

    GLenum minFilter, magFilter;
    GLenum wrapS, wrapT, wrapR;
    GLfloat borderColor[4];
    GLfloat priority;
    GLfloat minLod, maxLod, lodBias;
    GLint baseLevel, maxLevel;
    GLfloat maxAnisotropy;
    bool generateMipmap;
    GLenum compareMode, compareFunc, depthMode;

    // GL_EXT_paletted_texture: the colour table of a GL_COLOR_INDEX*
    // texture (an NV2A P8 texture with a D3D palette).
    Palette pal;

    // A depth texture read without comparison: a second header over the
    // same memory with a colour format (gl_texture.cpp, depth_alias).
    D3DBaseTexture *depthAlias;
    bool linearDepth;                 // a 2D depth texture stored linear: drawn into directly (gl_fbo.cpp)
    // ARB_texture_non_power_of_two: a resampled power-of-two copy for what
    // the padded storage cannot sample (repeat, cube maps; gl_texture.cpp).
    D3DBaseTexture *npotView;
    uint32_t npotViewGen;             // contentGen + 1 when it was made
    bool npotViewNearest;             // made for nearest filtering
    // The padding of padded storage depends on the wrap modes and border
    // colour (gl_texture.cpp pad_level): the key it was made for, and
    // whether the GPU has drawn into a level since.
    uint32_t padKey;
    bool padStale;
    uint32_t storageGen;              // changes whenever the D3D storage does (gl_fbo.cpp)
    uint32_t contentGen;              // changes whenever texels do

    // Texture borders: bit n = level n's image has a one-texel border (per
    // cube face); the border texels and the NV2A border texture.
    uint32_t borderLevels[6];
    TexBorder *bdr;

    // Images the storage cannot hold (another format, a size off its
    // chain): kept until it can (gl_texture.cpp, DetachedImage).
    struct DetachedImage *detached;

    // GL_NV_texture_shader formats: D3DTSIGN_* of the signed channels, and
    // GL_HILO_NV / GL_SIGNED_HILO_NV / GL_DSDT_NV / GL_DSDT_MAG_NV /
    // GL_DSDT_MAG_INTENSITY_NV for the non-colour ones (0 for colour).
    DWORD signMask;
    GLenum nvBase;

    // Deleted while attached to a framebuffer object that is not bound:
    // GL keeps the image attached there (EXT_framebuffer_object 4.4.2.3),
    // so the texture lives on without a name until its last attachment
    // goes (gl_fbo.cpp release_if_orphan).
    bool fboOrphan;
};

// ---------------------------------------------------------------------------
// Client vertex arrays
// ---------------------------------------------------------------------------

struct BufferObject;

// Object names (gl_names.cpp): glGen* reserves names in a bitset; objects
// are made on first bind and found through a growable hash table.
struct NameSet {
    uint32_t *bits;
    uint32_t words;
    uint32_t hint;                    // first word that may have a free bit
};
GLuint names_gen(NameSet &s);         // 0 = out of memory
bool names_mark(NameSet &s, GLuint name);
bool names_used(const NameSet &s, GLuint name);
void names_free(NameSet &s, GLuint name);
void names_destroy(NameSet &s);

struct ObjectMap {
    GLuint *keys;
    void **vals;
    uint32_t cap, count, used;        // used = count + tombstones
};
void *objmap_get(const ObjectMap &m, GLuint name);
bool objmap_put(ObjectMap &m, GLuint name, void *obj);
void *objmap_remove(ObjectMap &m, GLuint name);
void objmap_each(const ObjectMap &m, void (*fn)(void *obj));
void objmap_destroy(ObjectMap &m);

struct ClientArray {
    bool enabled;
    GLint size;
    GLenum type;
    GLsizei stride;                   // as given (0 = tightly packed)
    const GLubyte *ptr;               // an offset when `buffer` is set
    BufferObject *buffer;             // GL 1.5: the array buffer bound with the pointer
    GLsizei count;                    // EXT_vertex_array: the count given (*_ARRAY_COUNT_EXT)
};

// Buffer objects (gl_buffer.cpp)
const GLubyte *resolve_pointer(const BufferObject *b, const void *p);
// Its storage is in contiguous memory the GPU reads (GL_ARRAY_BUFFER data):
// arrays in it are fetched by the NV2A itself (gl_arrays.cpp).
bool buffer_on_gpu(const BufferObject *b);
void buffer_mark_used(BufferObject *b);   // a draw fetches from b (gl_arrays.cpp)
// Object-space bounds (min xyzw, max xyzw) of the positions array `a` reads
// from its GPU buffer, per kBoundsChunk vertices, kept until the buffer's
// data changes; *count is the vertices covered. Null when not a GPU buffer.
enum { kBoundsChunk = 16 };
const GLfloat (*buffer_position_bounds(const struct ClientArray &a, GLuint *count))[8];
// A buffer object of libgl's own (no name), its data copied into GPU-readable
// memory; null when that memory runs out. Deleting waits for the GPU.
BufferObject *buffer_new_internal(const void *data, size_t size);
void buffer_delete_internal(BufferObject *b);
GLuint buffer_name(const BufferObject *b);
void buffer_shutdown();

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

enum DirtyBits : uint32_t {
    DIRTY_MODELVIEW  = 1u << 0,
    DIRTY_PROJECTION = 1u << 1,
    DIRTY_VIEWPORT   = 1u << 2,       // viewport, depth range (and projection fold)
    DIRTY_SCISSOR    = 1u << 3,
    DIRTY_TEXTURES   = 1u << 4,       // bindings, enables, env, params, texture matrices
    DIRTY_CULL       = 1u << 5,
    DIRTY_LIGHTING   = 1u << 6,       // lights, materials, light model, colour material
    DIRTY_TEXBIND    = 1u << 7,       // only texture bindings changed (flush_texture_bindings)
    DIRTY_ALL        = 0xFFFFFFFFu,
};

// Lighting state, in GL terms (positions and directions already in eye
// space, as GL stores them).
struct Light {
    GLfloat ambient[4], diffuse[4], specular[4];
    GLfloat position[4];
    GLfloat spotDirection[3];
    GLfloat spotExponent, spotCutoff;
    GLfloat attenuation[3];           // constant, linear, quadratic
};

struct Material {
    GLfloat ambient[4], diffuse[4], specular[4], emission[4];
    GLfloat shininess;
};

struct TexUnit {
    bool enabled[TEX_TARGETS];
    Texture *bound[TEX_TARGETS];      // never NULL (name 0 = the default texture)
    GLfloat lodBias;                  // GL_TEXTURE_FILTER_CONTROL
    GLenum envMode;
    GLfloat envColor[4];
    Mat4 stack[kTextureDepth];
    int depth;
    GLfloat current[4];               // current texture coordinate
    // GL 1.3 GL_COMBINE state.
    GLenum combineRGB, combineAlpha;
    GLenum combineSrcRGB[4], combineSrcAlpha[4];   // [3]: GL_NV_texture_env_combine4
    GLenum combineOpRGB[4], combineOpAlpha[4];
    int rgbScale, alphaScale;
    // Texture coordinate generation, per coordinate S, T, R, Q.
    bool genEnabled[4];
    GLenum genMode[4];
    GLfloat objectPlane[4][4];
    GLfloat eyePlane[4][4];           // in eye space, as GL stores it
    // GL_NV_texture_shader
    GLenum shaderOp, prevInput, dotMapping;
    GLenum cullModes[4];
    GLfloat offsetMatrix[4];          // a1, a2, a3, a4
    GLfloat offsetScale, offsetBias;
    GLfloat constEye[3];
};

// One immediate-mode vertex with the current attributes it was given.
struct VertexSnap {                  // all floats (interpolated as a whole)
    GLfloat pos[4];
    GLfloat color[4];
    GLfloat normal[3];
    GLfloat tex[kMaxUnits][4];
    GLfloat secondary[4];
    GLfloat fog;
    GLfloat edge;                     // GL edge flag (1 or 0)
    // Clipping on the CPU with lighting on (cpu_prelight): the back face's
    // lit colours; color and secondary then hold the front face's.
    GLfloat backColor[4];
    GLfloat backSecondary[4];
    // Generic vertex attributes without a conventional alias (1, 6, 7,
    // 12-15), for vertex programs run on the CPU (vp_cpu_draw); entry 6
    // also carries such a program's point size out.
    GLfloat vattrib[16][4];
};

struct Context {
    bool ownsDevice;
    int width, height;                // GL's window (xglSetWindowSize)
    int surfaceWidth, surfaceHeight;  // back buffer (pixels, not samples)
    int samples;                      // samples per pixel of the back buffer (0 = not multisampled)
    D3DFORMAT colorFormat;
    int depthBits, stencilBits;
    UINT presentInterval;
    D3DPRESENT_PARAMETERS presentParams;  // xglInit's device (xglSwapInterval resets it)
    unsigned flags;

    GLenum error;
    uint32_t dirty;

    // Current vertex attributes
    GLfloat color[4];
    GLfloat normal[3];
    GLfloat secondaryColor[4];        // GL 1.4
    GLfloat fogCoord;                 // GL 1.4
    bool edgeFlag;

    // glBegin/glEnd
    bool inBegin;
    bool discardPrims;                // cull FRONT_AND_BACK: drop polygons
    bool beginSkip;                   // current glBegin block is being dropped
    GLenum beginMode;

    // Transform
    GLenum matrixMode;
    Mat4 modelview[kModelviewDepth];
    int modelviewDepth;
    Mat4 projection[kProjectionDepth];
    int projectionDepth;
    GLint viewport[4];
    GLfloat depthNear, depthFar;
    bool normalize;

    // Texture units
    int activeUnit;
    int clientActiveUnit;
    TexUnit unit[kMaxUnits];

    // Rasterisation
    GLfloat pointSize, lineWidth;
    bool cullEnabled;
    GLenum cullMode, frontFace;
    GLenum polyModeFront, polyModeBack;
    bool offsetFill, offsetLine, offsetPoint;
    GLfloat offsetFactor, offsetUnits;
    GLenum shadeModel;

    // Fragment
    bool scissorTest;
    bool scissorEmpty;                // scissor box has no pixels: draws are dropped
    bool viewportOutside;             // the viewport has no pixel in the window: draws are dropped (flush_viewport)
    GLint scissor[4];
    bool alphaTest;
    GLenum alphaFunc;
    GLfloat alphaRef;
    bool stencilTest;
    GLenum stencilFunc;
    GLint stencilRef;
    GLuint stencilValueMask, stencilWriteMask;
    GLenum stencilFail, stencilZFail, stencilZPass;
    // Back-face stencil (the fields above are the front's), as Mesa keeps
    // it: stencilBack is GL_ATI_separate_stencil's (GL 2.0's) back state,
    // which glStencilFunc/Op/Mask set together with the front;
    // stencilBackExt is GL_EXT_stencil_two_side's, set while the active
    // stencil face is GL_BACK and used instead while two-sided stencil is
    // on. The NV2A has one stencil state: faces whose states differ are
    // drawn in two passes (draw_pass).
    struct StencilFace {
        GLenum func;
        GLint ref;
        GLuint valueMask, writeMask;
        GLenum fail, zfail, zpass;
    } stencilBack, stencilBackExt;
    bool stencilTwoSide;
    bool depthClamp;                  // GL_NV_depth_clamp
    GLenum activeStencilFace;
    int stencilFacePass;
    bool depthTest;
    GLenum depthFunc;
    bool depthWrite;
    bool blend;
    GLenum blendSrc, blendDst;
    GLenum blendSrcAlpha, blendDstAlpha;
    GLenum blendEquation, blendEquationAlpha;
    GLfloat blendColor[4];
    bool multisample, sampleAlphaToCoverage, sampleAlphaToOne, sampleCoverage;
    GLfloat sampleCoverageValue;
    bool sampleCoverageInvert;
    bool colorSum;                    // GL 1.4 GL_COLOR_SUM
    GLenum fogCoordSource;            // GL_FRAGMENT_DEPTH / GL_FOG_COORDINATE
    // Points (GL 1.4 point parameters, ARB_point_sprite)
    GLfloat pointSizeMin, pointSizeMax, pointFadeThreshold;
    GLfloat pointAttenuation[3];
    bool pointSprite;
    bool coordReplace[kMaxUnits];
    bool autoNormal;
    bool dither;
    bool logicOpEnabled;
    GLenum logicOp;
    bool colorMask[4];
    bool fog;
    GLenum fogMode;
    GLfloat fogDensity, fogStart, fogEnd;
    GLfloat fogColor[4];

    // Lighting (gl_light.cpp)
    bool lighting;
    bool lightEnabled[8];
    bool colorMaterial;
    Light lights[8];
    Material material[2];             // front, back
    GLfloat lightModelAmbient[4];
    bool localViewer, twoSide;
    GLenum colorControl;              // GL_SINGLE_COLOR / GL_SEPARATE_SPECULAR_COLOR
    GLenum colorMaterialFace, colorMaterialMode;
    bool rescaleNormal;
    bool backColorNeeded;             // two-sided colour material: mirror glColor to BACKDIFFUSE
    bool lineSmooth, pointSmooth, polygonSmooth;
    bool drawingPoints;               // the primitive being drawn is points (round smooth points)
    GLfloat pointDisc;                // round smooth point's diameter for its coverage table, 0: attenuated (apply_point_line)
    int8_t pointProgram;              // point size source last applied (apply_point_line): 0 fixed, 1 PointSize under a program, 2 the program's
    bool drawingLines;                // ... is lines (the smooth-line offset, set_drawing_mode)
    bool drawingPolys;                // ... is polygons
    bool lineOffset;                  // the screen-space offset has the smooth-line correction
    bool lineStipple, polygonStipple;
    GLint lineStippleFactor;
    GLushort lineStipplePattern;
    GLubyte polygonStippleMask[128];  // as GL returns it (glGetPolygonStipple)
    bool clipPlane[6];
    GLfloat clipEq[6][4];             // eye space, as GL stores it

    // Colour buffers: GL_BACK or GL_FRONT (GL_NONE for drawing too)
    GLenum drawBuffer, readBuffer;

    // Clear values
    GLfloat clearColor[4];
    GLfloat clearDepth;
    GLint clearStencil;
    GLfloat clearAccum[4];
    GLfloat clearIndex;

    // Colour index state (RGBA-only context: kept for queries)
    GLfloat currentIndex;
    GLuint indexMask;

    // Pixel transfer (gl_pixels.cpp)
    bool mapColor, mapStencil;
    GLint indexShift, indexOffset;
    GLfloat transferScale[4], transferBias[4];   // RGBA
    GLfloat depthScale, depthBias;
    GLfloat zoomX, zoomY;
    int pixelMapSize[10];             // GL_PIXEL_MAP_I_TO_I .. A_TO_A
    GLfloat pixelMap[10][kMaxPixelMap];

    // Raster position (gl_raster.cpp)
    bool rasterValid;
    GLfloat rasterPos[4];             // window x, y, z and clip w
    GLfloat rasterDistance;
    GLfloat rasterColor[4];
    GLfloat rasterIndex;
    GLfloat rasterTex[kMaxUnits][4];

    // Accumulation buffer, allocated on first use (gl_raster.cpp)
    int16_t *accum;

    // Render mode (gl_select.cpp)
    GLenum renderMode;
    GLfloat *feedbackBuf;
    GLsizei feedbackSize;
    GLenum feedbackType;
    GLsizei feedbackCount;
    GLuint *selectBuf;
    GLsizei selectSize;
    GLsizei selectCount;              // GLuints written
    GLsizei hitCount;
    bool renderOverflow;
    bool hitFlag;
    GLfloat hitMinZ, hitMaxZ;
    GLuint nameStack[kNameStackDepth];
    int nameDepth;

    // Primitives handled on the CPU (feedback, selection, stippled lines,
    // see gl_select.cpp): glBegin collects the vertices here.
    bool cpuPrim;
    struct VertexSnap *cpuVerts;
    uint8_t texFinal;                 // units whose coordinates are final: identity texture matrix (gl_select.cpp)
    int cpuCount, cpuCap;

    // Evaluators (gl_eval.cpp), allocated on first use
    struct EvalState *eval;

    // Display lists (gl_list.cpp)
    GLuint listBase;

    // Framebuffer objects (gl_fbo.cpp)
    NameSet fboNames, rbNames;
    ObjectMap fboObjects, rbObjects;
    struct Framebuffer *fbo;          // bound one; NULL = the window
    struct Renderbuffer *boundRb;
    bool flipY;                       // the window: GL rows bottom-up on a top-down surface
    bool fboIncomplete;               // drawing and reading give GL_INVALID_FRAMEBUFFER_OPERATION
    int winWidth, winHeight, winDepthBits, winStencilBits;   // the window's, while an FBO is bound
    GLenum winDrawBuffer, winReadBuffer;
    // The window's depth/stencil surface (a reference; NULL without one).
    // D3D's current one is a framebuffer object's while one is bound.
    D3DSurface *winDepth;
    D3DSurface *aux[4];               // GL_AUX0..3, made when first used

    // GL_NV_register_combiners(2)
    bool regCombiners, perStageConstants;
    RegisterCombiners rc;

    // GL_ARB_vertex_program (gl_vprog.cpp)
    bool vertexProgram, vpPointSize, vpTwoSide;
    struct VpProgram *vpCurrent;      // the bound program (object 0: the default one)
    ObjectMap vpObjects;
    NameSet vpNames;
    GLfloat vpEnv[96][4];
    GLint vpErrorPos;
    char vpErrorString[96];
    GLfloat vattrib[16][4];           // generic attributes (those without a conventional alias)
    ClientArray vattribArray[16];
    bool vattribNormalized[16];
    Mat4 progMatrix[kProgramMatrices][kProgramMatrixDepth];
    int progMatrixDepth[kProgramMatrices];
    bool vpWasActive;                 // the last draw ran a program
    GLenum trackMatrix[24][2];        // GL_NV_vertex_program: matrix, transform per 4 parameters
    GLenum fogDistanceMode;           // GL_NV_fog_distance (0 = EYE_PLANE_ABSOLUTE)
    // GL_ARB_vertex_blend
    bool vertexBlend, weightSumUnity;
    int activeUnits;                  // 0 = 1 (the default)
    GLfloat weight[4];
    Mat4 mvBlend[3][kModelviewDepth]; // GL_MODELVIEW1..3_ARB stacks (MODELVIEW1_EXT is the first)
    bool cpuBlendPrim;                // this glBegin's primitive is assembled on the CPU, blending too
    bool fogAbsCpu;                   // this glBegin's fog distances made on the CPU (fog_abs_on_cpu)
    int mvBlendDepth[3];
    ClientArray weightArray;
    // GL_EXT_vertex_weighting: two modelviews blended by one weight, drawn
    // as ARB_vertex_blend with two units summing to one.
    bool vertexWeighting;
    ClientArray vtxWeightArray;
    // GL_ARB_matrix_palette. The NV2A has no indexed matrices: each vertex is
    // blended on the CPU (cpu_blend) and sent in eye space with the
    // modelview at identity.
    ImagingState img;                 // GL_ARB_imaging
    int imagingBypass;                // > 0 while a path runs on an imaged image
    bool matrixPalette;
    int currentPalette;
    Mat4 palette[kPaletteMatrices];
    GLuint matrixIndex[4];
    ClientArray matrixIndexArray;
    uint32_t paletteGen;              // bumped when a palette matrix changes
    Mat4 paletteInvT[kPaletteMatrices];
    uint32_t paletteInvGen[kPaletteMatrices];

    // GL_NV_texture_shader
    bool textureShader;
    GLfloat nvTransferScale[6], nvTransferBias[6];   // HI, LO, DS, DT, MAG, VIB

    // GL_EXT_shared_texture_palette (gl_texture.cpp)
    Palette sharedPalette;
    bool sharedPaletteEnabled;

    // GL_EXT_compiled_vertex_array (gl_arrays.cpp)
    GLint lockFirst;
    GLsizei lockCount;              // 0 = not locked

    // Attribute stacks (gl_attrib.cpp)
    struct AttribFrame *attribStack[kAttribDepth];
    int attribDepth;
    struct ClientAttribFrame *clientAttribStack[kAttribDepth];
    int clientAttribDepth;

    // Hints
    GLenum hintPerspective, hintPointSmooth, hintLineSmooth, hintPolygonSmooth, hintFog;
    GLenum hintGenerateMipmap, hintTextureCompression, hintMultisampleFilter;

    // Pixel store
    GLint unpackAlignment, unpackRowLength, unpackSkipRows, unpackSkipPixels;
    GLint packAlignment, packRowLength, packSkipRows, packSkipPixels;
    GLint unpackImageHeight, unpackSkipImages, packImageHeight, packSkipImages;
    bool unpackSwapBytes, packSwapBytes, unpackLsbFirst, packLsbFirst;

    // Vertex arrays
    ClientArray vertexArray, normalArray, colorArray;
    ClientArray texArray[kMaxUnits];
    ClientArray secondaryColorArray, fogCoordArray;   // GL 1.4
    ClientArray indexArray, edgeFlagArray;            // index: accepted, no effect in RGBA

    // Buffer objects and queries (gl_buffer.cpp, GL 1.5)
    struct BufferObject *arrayBuffer, *elementBuffer;
    NameSet bufNames;
    ObjectMap bufObjects;             // BufferObject*, made on first bind
    ObjectMap fenceObjects;           // GL_NV_fence: Fence*, made by glGenFencesNV
    struct QueryObject *queryHash[32];
    struct QueryObject *activeQuery;

    // Texture objects
    Texture defaultTex[TEX_TARGETS];
    NameSet texNames;
    ObjectMap texObjects;             // Texture*, made on first bind

    // D3D vertex shaders (fixed function with a declaration)
    DWORD immediateShader;
    DWORD currentShader;
    // Per GL unit: how many texcoord components the bound shader declares
    // (2 or 3; 2 when it has none); decides the D3D texture-matrix layout.
    int texInCount[kMaxUnits];
    int stageOfUnit[kMaxUnits];       // D3D stage used by each GL unit, -1 = off
    int texReg[kMaxUnits];            // register TEXCOORD0 + n with unit u's immediate coordinates, -1 none (set_texcoord)
    int texReg2[kMaxUnits];           // a second register with them (a shadow unit's second lookup), -1 none
};

extern Context *g_ctx;

void gpu_idle();                      // wait for the GPU (gl_context.cpp)
void fence_wait(DWORD fence);         // wait for one D3D fence, yielding the CPU

// Cycle counters (RXDK-Libs-Tests/Piglit local/perf-bench prints them): time spent in
// libgl's main per-draw paths, and full GPU waits. Built in only with
// -DXGL_PROFILE (they cost cycles on every draw); otherwise all zero.
extern "C" unsigned long long xgl_prof[18];
enum { PROF_BEGIN, PROF_END, PROF_CLEAR, PROF_VALIDATE, PROF_DRAW, PROF_FLUSHTEX, PROF_IDLES, PROF_IDLE,
       PROF_CPUPRIM, PROF_FASTBIND, PROF_FENCE, PROF_OVERRIDES, PROF_CONVERT, PROF_WRITE,
       // user clip planes on the CPU (local/clip-planes-bench prints these)
       PROF_CLIPSPLIT, PROF_OUTCODE, PROF_SNAPSHOT, PROF_SNAPDRAW };
struct ProfScope {
    int slot;
    unsigned long long t0;
    explicit ProfScope(int s) : slot(s), t0(__builtin_ia32_rdtsc()) {}
    ~ProfScope() { xgl_prof[slot] += __builtin_ia32_rdtsc() - t0; }
};
#ifdef XGL_PROFILE
#define XGL_PROF(s) ProfScope prof_scope_(s)
#define XGL_PROF_START(v) unsigned long long v = __builtin_ia32_rdtsc()
#define XGL_PROF_STOP(s, v) (xgl_prof[s] += __builtin_ia32_rdtsc() - (v))
#else
#define XGL_PROF(s) ((void)0)
#define XGL_PROF_START(v) ((void)0)
#define XGL_PROF_STOP(s, v) ((void)0)
#endif
extern DWORD g_gpuEpoch;              // counts gpu_idle calls
void apply_draw_buffer();             // point the render target at drawBuffer
int aux_buffer_count();               // GL_AUX_BUFFERS (0 on a multisampled window)
D3DSurface *colour_surface(GLenum which);   // FRONT/BACK/AUXi, AddRef'd (or null)
void push_fog_gen_mode();             // gl_state.cpp
bool fog_abs_on_cpu();                // |z_eye| fog distances per vertex on the CPU (gl_state.cpp)
void push_edge_flag(bool on);         // gl_vertex.cpp
// Framebuffer objects (gl_fbo.cpp)
void apply_multisample_state();       // gl_state.cpp
void combiners_defaults(Context *c);  // gl_combine.cpp
// Texture shader program fields for the next flush_combiners (gl_combine.cpp).
struct TexShaderProgram {
    bool active;
    DWORD inputTexture, dotMapping, compareMode;
    uint32_t zeroRegs;                // texture registers GL reads as zero
    bool bump[4];                     // stages with offset texture state
    GLfloat bumpMat[4][4], bumpScale[4], bumpBias[4];
    bool constEye;
    GLfloat eye[3];
};
extern TexShaderProgram g_texShader;
void fbo_init();
void fbo_shutdown();
bool texgen_uses_normals(int u);      // gl_texgen.cpp
void send_weights();                  // gl_vertex.cpp (ARB_vertex_blend)
void fbo_buffers_changed();          // gl_fbo.cpp
void fbo_check();                     // before drawing (validate_state)
void fbo_mark_drawn();
void fbo_reapply();                   // render target of the bound FBO again
D3DSurface *fbo_surface(bool depth);
bool fbo_swizzled();
void fbo_surface_size(GLsizei *w, GLsizei *h);   // its surfaces' size (padded images: larger)                  // the bound framebuffer object's surfaces are swizzled
bool clear_rect_cpu(GLint x, GLint y, GLsizei w, GLsizei h, DWORD d3dClearFlags, GLuint stencilMask);
D3DFORMAT fbo_color_format();         // the bound framebuffer's colour image (UNKNOWN: none)
// gl_texture.cpp: the read buffer's w x h rectangle at window (x, y) drawn on
// the GPU into dst at (dx, dy), dst's row r holding GL row y + r; alphaOne
// writes alpha 1. False (nothing done) when only the CPU can copy it.
bool gpu_copy_read_rect(D3DSurface *dst, bool alphaOne, GLint dx, GLint dy, GLsizei dw, GLsizei dh, bool bilinear,
                        GLint x, GLint y, GLsizei w, GLsizei h);
bool gpu_copy_read_rect(D3DSurface *dst, bool alphaOne, GLint dx, GLint dy, GLint x, GLint y, GLsizei w,
                        GLsizei h);  // bound FBO's colour/depth surface (+1 reference), or NULL
bool fbo_texture_deleted(Texture *t);    // true: still attached to an unbound framebuffer (kept)
void texture_destroy(Texture *t);        // frees a texture object (gl_texture.cpp)
GLuint fbo_binding();
GLuint renderbuffer_binding();
// GL_TEXTURE_2D depth textures with one level are stored linear once a
// framebuffer object draws into them (the NV2A renders depth only into
// linear surfaces); false when t cannot be.
bool texture_make_linear_depth(Texture *t);
// The D3D storage size of a level: power-of-two sides holding a
// non-power-of-two image in their corner (ARB_texture_non_power_of_two).
void texture_store_size(const Texture *t, int level, GLsizei *w, GLsizei *h);
// The storage side of an image side (ARB_texture_non_power_of_two): the next
// power of two up, doubled when that leaves less than two texels of padding
// (the padding needs one past each edge, gl_texture.cpp pad_source).
inline GLsizei xgl_store_side(GLsizei v)
{
    GLsizei p = 1;
    while (p < v)
        p <<= 1;
    return (p == v || p - v >= 2) ? p : 2 * p;
}
// Non-power-of-two repeat on the CPU (gl_select.cpp): the units whose
// texture coordinates may need splitting, and an axis's exact range.
unsigned npot_split_units();
bool npot_axis(int unit, int axis, GLenum *wrap, GLfloat *lo, GLfloat *hi, bool *nearest);
bool npot_cpu_possible();
void texture_gpu_written(Texture *t);  // the GPU drew into one of t's levels (its padding is stale)
void texture_store_level(Texture *t, int face, int level, int z, GLsizei w, GLsizei h,
                         const uint8_t *data, bool depthRaw);   // gl_texture.cpp
void texture_generate_mipmap(GLenum target);                   // gl_texture.cpp
// GL window row <-> surface row (the window is flipped, an FBO is not).
inline int surf_row(int glRow) { return g_ctx->flipY ? g_ctx->height - 1 - glRow : glRow; }
inline int surf_top(int glY, int h) { return g_ctx->flipY ? g_ctx->height - (glY + h) : glY; }
void set_drawing_points(bool points); // gl_state.cpp: before validate_state
void set_drawing_mode(GLenum mode);    // gl_state.cpp: the same, for a GL primitive mode
bool round_points_active();           // round points on a point primitive (stage 3): POINT_SMOOTH, or multisampling
bool multisampling();                 // GL_MULTISAMPLE in effect (enabled, with a multisample buffer)
void combine_point_coverage(int stage); // gl_combine.cpp: alpha *= that stage's alpha
void flush_scissor();                 // gl_state.cpp; after any SetViewport
int blend_passes();                   // 2 for glBlendFuncSeparate (gl_state.cpp)
int draw_passes(GLenum mode);         // blend passes x stencil faces (EXT_stencil_two_side)
void draw_pass(int pass);             // set up a pass of draw_passes; -1 restores
bool clip_planes_on_cpu();            // not enough stages for the clip planes (gl_texture.cpp)
unsigned clip_outcode(const GLfloat pos[4]);   // user planes an object-space position is outside (gl_select.cpp)
// The same for the many vertices of one draw: planes taken to object space
// once, clip_outcode for vertices near a plane (gl_select.cpp).
struct ClipClassify {
    int np;
    unsigned bit[6];
    GLfloat q[6][4], qa[6][4];
};
void clip_classify_setup(ClipClassify &cc);
unsigned clip_classify(const ClipClassify &cc, const GLfloat pos[4]);
// Set while drawing primitives already known to be inside every user clip
// plane (gl_arrays.cpp): the planes are neither cut on the CPU nor tested
// per fragment.
extern bool g_clipSuspended;
void select_raster_hit(GLfloat z);    // a valid raster position in selection mode (gl_select.cpp)
bool flush_texture_bindings();        // DIRTY_TEXBIND alone: false when a full flush is needed
bool spot_lighting_on_cpu();          // spotlights the hardware cannot match: lit on the CPU (gl_light.cpp)
void blend_pass(int pass);            // set up pass 0/1; -1 restores
void immediate_material_change();     // gl_vertex.cpp

// Records a GL error (only the first one sticks until glGetError).
void set_error(GLenum e);
#define GL_ERROR_RETURN(e) do { set_error(e); return; } while (0)
#define CHECK_NOT_IN_BEGIN() do { if (g_ctx->inBegin) GL_ERROR_RETURN(GL_INVALID_OPERATION); } while (0)
// EXT_framebuffer_object 4.4.4: reading or drawing through an incomplete
// framebuffer object is INVALID_FRAMEBUFFER_OPERATION.
#define CHECK_FRAMEBUFFER_COMPLETE()     do { if (g_ctx->fboIncomplete) GL_ERROR_RETURN(GL_INVALID_FRAMEBUFFER_OPERATION_EXT); } while (0)

// State application (gl_state.cpp)
void apply_all_state();               // send every render state to D3D
void apply_blend();
void apply_alpha_test();
void apply_depth();
void apply_stencil();
void apply_color_mask();
void apply_polygon_mode();
void apply_polygon_offset();
void apply_shade_model();
void apply_fog();
void apply_point_line();
bool attenuated_points_cpu();          // attenuated points sized on the CPU (gl_vertex.cpp)
void apply_logic_op();
void apply_dither();
void apply_polygon_stipple();
void apply_smooth();
void validate_state();                // flush dirty state before a draw
GLenum primitive_draw_check(GLenum mode);  // returns 0 if ok, else GL error

// Matrices (gl_matrix.cpp)
void matrix_init();
Mat4 &current_matrix();
bool cpu_blend_active();              // vertices blended on the CPU, arriving in eye space (gl_matrix.cpp)
bool blend_on();                      // vertex blending of any kind on, no vertex program
// GL_ARB_imaging (gl_imaging.cpp)
void imaging_defaults(Context *c);
void imaging_shutdown(Context *c);
bool imaging_active(int dims);
bool imaging_table_target(GLenum target);
void imaging_bypass(bool on);
bool imaging_draw_pixels(GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels);
bool imaging_copy_pixels(GLint x, GLint y, GLsizei w, GLsizei h);
bool imaging_read_pixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels);
// *sink: a histogram or minmax sink consumed the pixels (GL 1.5 3.6.5): no
// texel is written.
GLfloat *imaging_tex_image(int dims, GLsizei &w, GLsizei &h, GLsizei d, GLenum format, GLenum type,
                           const void *pixels, bool *sink);
GLfloat *imaging_copy_tex(int dims, GLint x, GLint y, GLsizei &w, GLsizei &h, bool *sink);
void imaging_color_table(GLenum target, GLenum ifmt, GLsizei width, GLenum format, GLenum type,
                         const void *table);
void imaging_color_sub_table(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                             const void *data);
void imaging_copy_color_sub_table(GLenum target, GLsizei start, GLint x, GLint y, GLsizei width);
void imaging_get_color_table(GLenum target, GLenum format, GLenum type, void *data);
void imaging_get_color_table_param(GLenum target, GLenum pname, GLfloat *fv, GLint *iv);
const Mat4 &eye_modelview();          // the modelview the CPU paths use (identity under a palette)
void cpu_blend(GLfloat x, GLfloat y, GLfloat z, GLfloat w, const GLfloat *n, GLfloat eye[4],
                   GLfloat en[3]);
bool viewport_fold(float *sx, float *sy, float *tx, float *ty);   // gl_state.cpp

// GL_ARB_vertex_program (gl_vprog.cpp)
void vp_init();
void vp_shutdown();
bool vp_active();
int vp_matrix_index_attr();           // generic attribute holding vertex.matrixindex for the bound program, -1 none
void vp_send_matrix_index();          // the current matrix indices to it
// A vertex program over the NV2A's native limits is active: it runs on the
// CPU, per vertex (vp_cpu_draw), from vertices captured as for feedback.
bool vp_cpu();
void vp_cpu_draw(GLenum mode, const VertexSnap *v, int n);
// hw_draw_snaps also sends each snapshot's back colours (registers 7, 8)
// and point size (register 6): vp_cpu_draw's pass-through program reads them.
extern bool g_snapExtras;                     // VERTEX_PROGRAM_ARB on with a loaded program
bool vp_position_invariant();
void apply_screen_offset();           // GL's pixel centres (gl_state.cpp)
void reset_screen_offset();           // after something else set D3D's offset
void vp_cpu_vertex(const VertexSnap &s, GLfloat (*out)[4]);   // the bound program on the CPU (gl_vprog.cpp)
void vp_output_snap(const VertexSnap &s, VertexSnap &d);      // a vertex as the program's outputs
bool vp_pass_through_begin();                                // draw output snaps through the pass-through program
void vp_pass_through_end();
bool vp_current_invariant();
void texture_coord_scale(int unit, GLfloat out[4]);  // what vertex programs' texcoords are scaled by (gl_texture.cpp)
void query_counting(bool on);         // gate occlusion counting while a query is active (gl_buffer.cpp)
bool draw_passes_ordered(GLenum mode); // the passes must go primitive by primitive (gl_state.cpp)         // the bound program is ARB_position_invariant (on the GPU)
GLenum vp_draw_check();               // GL_INVALID_OPERATION: enabled without a valid program
DWORD vp_shader(DWORD fixed);         // the program's shader for immediate draws, else `fixed`
// The active program's microcode when it runs on the hardware (null else),
// and the program it belongs to; the register of generic attribute n.
const DWORD *vp_microcode(const void **program);
int vp_generic_register(int n);
// A program's microcode is going: gl_arrays.cpp drops its shaders.
void arrays_forget_program(const void *program);
void vp_flush();                      // constants and viewport, after D3D's lazy update
void vp_attrib(GLuint n, const GLfloat *v);
void vp_array_element(GLint i);       // generic attribute arrays 1-15
bool vp_position_array(GLint i);      // generic attribute array 0 (the vertex)
bool vp_get(GLenum pname, GLfloat *v, int *n);
void vp_send_attributes();           // the generic attributes' current values to the GPU
const char *vp_error_string();
void fetch_array(const ClientArray &a, GLuint i, int want, float *out, bool normalized);   // gl_arrays.cpp
void flush_transforms(uint32_t dirty);

// Vertex attributes / shaders (gl_vertex.cpp)
void vertex_init();
void vertex_shutdown();
void send_current_attributes();       // re-send persistent attribute values
void send_overwritten_attributes(uint32_t regs);   // after a draw whose streams wrote only these registers (gl_vertex.cpp)
void set_vertex_shader(DWORD handle);

// Textures (gl_texture.cpp)
void texture_init();
void texture_shutdown();
void flush_textures();
Texture *lookup_texture(GLuint name);
bool texture_complete(const Texture *t);
bool unit_textured(int unit);         // any texture target enabled on the unit
bool unit_needs_r(int unit);          // 3D or cube map: the r coordinate matters
void texture_overrides();             // NV2A LOD clamps D3D cannot express
bool texture_overrides_needed();

// Texture coordinate generation (gl_texgen.cpp)
void texgen_init();
bool texgen_active(int unit);
// Texgen on unit u, 3-wide inputs (q = 1): the coordinates it samples with
// come only from generated components through the texture matrix, so the
// input's s, t, r that are not generated can be anything (gl_texture.cpp).
bool texgen_hides_inputs(int unit);
void texgen_push_stage(int unit, DWORD stage);
void texgen_push_clip(DWORD stage, const float planes[16]);
void plane_to_eye(GLfloat out[4], const GLfloat p[4]);

// A pixel rectangle being drawn (gl_raster.cpp): window-space quads whose
// fragment colour is the raster colour or an image on its own stage.
struct RasterDraw {
    bool active;
    D3DTexture *image;                // linear colour image, or null
    int imageStage;                   // set by flush_textures (-1: no free stage)
    int imageCoord;                   // texcoord register the image stage reads
    GLfloat fogFactor;                // fog at the raster distance
};
extern RasterDraw g_raster;
void raster_init();
void raster_shutdown();
void raster_window_changed();         // xglSetWindowSize
void accum_clear();
void pixels_init();

// Fragment pipeline as register combiners (gl_combine.cpp)
void flush_combiners(int nTex, const int *units, const DWORD *stages, const GLenum *bases,
                     const int *depthFix, const DWORD *stageModes);
void combine_shutdown();
void combine_invalidate();

// CPU vertex pipeline (gl_cputnl.cpp). All members are floats: cpu_lerp
// interpolates the whole struct.
struct CpuVertex {
    GLfloat obj[4];                   // object position
    GLfloat eye[4];
    GLfloat clip[4];
    GLfloat color[4];                 // lit colour (or the current colour)
    GLfloat tex[kMaxUnits][4];        // after texgen and the texture matrix
    GLfloat edge;                     // GL edge flag: the edge starting here is a boundary edge (1) or not (0)
};
void cpu_transform(const VertexSnap &v, CpuVertex &o, bool attribs);
void cpu_window(const CpuVertex &v, GLfloat win[4]);    // window x, y, z and clip w
GLfloat cpu_clip_dist(const CpuVertex &v, int plane);  // 0-5 view volume, 6-11 user
bool cpu_plane_active(int plane);
void cpu_lerp(CpuVertex &out, const CpuVertex &a, const CpuVertex &b, GLfloat t);
// Primitives clipped on the CPU: GL interpolates the colours lighting gave
// the original vertices, and their generated texture coordinates, not the
// inputs. True when lighting or texgen is on, so the vertices must be
// prelit; cpu_prelight puts the lit colours (front in color/secondary, back
// in backColor/backSecondary) and the generated coordinates (before the
// texture matrix) into v.
bool cpu_prelight_needed();
void cpu_prelight(VertexSnap &v);

// Render modes and CPU-assembled primitives (gl_select.cpp)
bool cpu_prim_needed(GLenum mode);
bool sprite_quads_needed(GLenum mode);   // point sprites on several units: quads on the CPU (gl_select.cpp)
// Immediate-mode texture coordinates (D3DDevice_SetVertexData4f): D3D
// applies D3DTSS_TEXCOORDINDEX to vertex streams only, and the NV2A's fixed
// function reads stage n's coordinates from register TEXCOORD0 + n (measured:
// unit 1 alone on stage 0 read unit 0's). So unit u's go to the register of
// the stage that reads them (flush_textures sets texReg); a unit on no stage
// is not written (its register can be another stage's). Vertex programs read
// texcoord[u] from register u.
static inline void set_texcoord(int u, GLfloat s, GLfloat t, GLfloat r, GLfloat q)
{
    bool vp = vp_active();
    int reg = vp ? u : g_ctx->texReg[u];
    if (reg >= 0)
        vertex_data4f(D3DVSDE_TEXCOORD0 + (DWORD)reg, s, t, r, q);
    int reg2 = g_ctx->texReg2[u];
    if (reg2 >= 0 && !vp)
        vertex_data4f(D3DVSDE_TEXCOORD0 + (DWORD)reg2, s, t, r, q);
}
bool round_points_possible();         // stage 3 free for the round points' coverage (gl_texture.cpp)
D3DTexture *point_disc_grid_texture(GLfloat d);   // a smooth point's coverage, attenuated sizes (gl_texture.cpp)
static const float kSmoothPointMax = 61.875f;   // the largest smooth point: its sprite is 2 px larger
bool unit_complete(int u);               // unit u's texture (the one it samples) is complete (gl_texture.cpp)
void cpu_prim_vertex(const VertexSnap &v);
VertexSnap *cpu_prim_slot();           // the next captured vertex, to fill in (null: out of memory)
void cpu_prim_begin(GLenum mode);     // glBegin of a captured primitive
void cpu_prim_end(GLenum mode);
void select_flush_hit();
void render_mode_raster(GLenum token);  // glDrawPixels/CopyPixels/Bitmap in feedback/select
void select_shutdown();

// Draws snapshots on the hardware with GL primitive `mode` (gl_vertex.cpp).
void hw_draw_snaps(GLenum mode, const VertexSnap *v, int n);

// Points (gl_state.cpp)
void point_sprite_coord_replace(int unit, bool on);
bool point_sprite_coord_replace_get(int unit);

// Evaluators (gl_eval.cpp)
void eval_init();
void eval_shutdown();
bool eval_set_enable(GLenum cap, bool on);
bool eval_is_enabled(GLenum cap);
bool eval_get(GLenum pname, GLfloat *out, int *count);   // glGet of evaluator state
struct EvalAttrib {                   // GL_EVAL_BIT
    bool enabled1[25], enabled2[25];   // 9 conventional maps, 16 vertex attribute maps (NV)
    GLint grid1n, grid2un, grid2vn;
    GLfloat grid1[2], grid2[4];
};
void eval_save_attrib(EvalAttrib &a);
void eval_restore_attrib(const EvalAttrib &a);

// Attribute stacks (gl_attrib.cpp)
void attrib_shutdown();
void attrib_each_client_saved(void (*fn)(Context &, void *), void *arg);   // glPushClientAttrib frames

// Display lists (gl_list.cpp)
void lists_init();
void lists_shutdown();

// Lighting (gl_light.cpp)
void light_init();
void flush_lighting();
void light_overrides();
bool light_overrides_pending();       // flush_lighting ran since light_overrides               // NV2A registers D3D programs differently from GL
void track_color_material(const GLfloat *color);

// Pixels (gl_pixels.cpp)
GLsizei pixel_row_bytes(GLsizei width, GLenum format, GLenum type, GLint alignment, GLint rowLength);
int components_of(GLenum format);
int bytes_of_type(GLenum type);

// Arrays (gl_arrays.cpp)
void arrays_init();
void arrays_shutdown();
struct ArrayElementValues {
    bool hasNormal, hasColor, hasSecondary, hasFog, hasVertex, hasTex[kMaxUnits];
    GLfloat normal[3], color[4], secondary[3], fog, vertex[4], tex[kMaxUnits][4];
};
void array_element_values(GLint i, ArrayElementValues &v);

// Display lists (gl_list.cpp)
GLuint list_current_index();          // GL_LIST_INDEX
GLenum list_current_mode();           // GL_LIST_MODE

// D3D helpers
D3DCMPFUNC gl_to_d3d_cmp(GLenum func);

} // namespace xgl
