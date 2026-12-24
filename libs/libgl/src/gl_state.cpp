/*
 * libgl: fixed-function render state (enables, blending, depth, stencil, fog,
 * polygon modes, viewport, scissor, clear).
 *
 * On Xbox, D3D's blend factors, compare functions, stencil ops, fill modes,
 * shade modes and logic ops use the GL enum values (the NV2A is a GL-shaped
 * chip), so most of these pass straight through.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include "gl_pixels.h"

namespace xgl {

static inline DWORD f2dw(float f)
{
    DWORD d;
    memcpy(&d, &f, 4);
    return d;
}

static inline void rs(D3DRENDERSTATETYPE s, DWORD v)
{
    D3DDevice_SetRenderState(s, v);
}

D3DCMPFUNC gl_to_d3d_cmp(GLenum func)
{
    return (D3DCMPFUNC)func;   // D3DCMP_* == GL_NEVER..GL_ALWAYS on Xbox
}

static bool valid_cmp(GLenum f) { return f >= GL_NEVER && f <= GL_ALWAYS; }

// GL 1.4 factors (the NV2A's blend factors are the GL enums).
static bool valid_blend_src(GLenum f)
{
    switch (f) {
    case GL_ZERO: case GL_ONE: case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR:
    case GL_DST_COLOR: case GL_ONE_MINUS_DST_COLOR: case GL_SRC_ALPHA:
    case GL_ONE_MINUS_SRC_ALPHA: case GL_DST_ALPHA: case GL_ONE_MINUS_DST_ALPHA:
    case GL_SRC_ALPHA_SATURATE:
    case GL_CONSTANT_COLOR: case GL_ONE_MINUS_CONSTANT_COLOR:
    case GL_CONSTANT_ALPHA: case GL_ONE_MINUS_CONSTANT_ALPHA:
        return true;
    }
    return false;
}

static bool valid_blend_equation(GLenum e)
{
    return e == GL_FUNC_ADD || e == GL_FUNC_SUBTRACT || e == GL_FUNC_REVERSE_SUBTRACT ||
           e == GL_MIN || e == GL_MAX;
}

static bool valid_blend_dst(GLenum f)
{
    return f != GL_SRC_ALPHA_SATURATE && valid_blend_src(f);
}

static bool valid_stencil_op(GLenum op)
{
    switch (op) {
    case GL_KEEP: case GL_ZERO: case GL_REPLACE: case GL_INCR: case GL_DECR:
    case GL_INVERT: case GL_INCR_WRAP: case GL_DECR_WRAP:
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// apply_*: push the GL state for one group into D3D
// ---------------------------------------------------------------------------

// The NV2A raises a colour/zeta surface-limit error (and stops) when it
// draws with a colour write mask of 0 (found on hardware with piglit's
// no-op-paths). So with every channel masked, libgl keeps the hardware mask
// on and blends with (ZERO, ONE) instead, which leaves the colour buffer
// exactly as it was while depth and stencil still update.
static DWORD pack_color(const GLfloat *v)
{
    DWORD r = (DWORD)(clampf(v[0], 0, 1) * 255.0f + 0.5f);
    DWORD g = (DWORD)(clampf(v[1], 0, 1) * 255.0f + 0.5f);
    DWORD b = (DWORD)(clampf(v[2], 0, 1) * 255.0f + 0.5f);
    DWORD a = (DWORD)(clampf(v[3], 0, 1) * 255.0f + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static bool all_channels_masked()
{
    const Context *c = g_ctx;
    return c->drawBuffer == GL_NONE ||
           (!c->colorMask[0] && !c->colorMask[1] && !c->colorMask[2] && !c->colorMask[3]);
}

static bool rgb_writable()
{
    const Context *c = g_ctx;
    return c->colorMask[0] || c->colorMask[1] || c->colorMask[2];
}

void apply_blend()
{
    Context *c = g_ctx;
    if (all_channels_masked()) {
        rs(D3DRS_ALPHABLENDENABLE, TRUE);
        rs(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        rs(D3DRS_DESTBLEND, D3DBLEND_ONE);
    } else if (c->logicOpEnabled) {
        // GL: a colour logic op replaces blending. The blend unit stays on
        // as a pass-through (ONE, ZERO) so the ROP sees the fragment.
        rs(D3DRS_ALPHABLENDENABLE, TRUE);
        rs(D3DRS_SRCBLEND, D3DBLEND_ONE);
        rs(D3DRS_DESTBLEND, D3DBLEND_ZERO);
    } else {
        // The NV2A has one set of factors for colour and alpha (bits 31:16
        // of the factor methods are ignored, measured). Differing
        // glBlendFuncSeparate factors are drawn in two passes (blend_pass);
        // with only alpha writable the alpha factors are the ones in effect.
        bool alphaOnly = !rgb_writable();
        rs(D3DRS_ALPHABLENDENABLE, c->blend);
        rs(D3DRS_SRCBLEND, alphaOnly ? c->blendSrcAlpha : c->blendSrc);
        rs(D3DRS_DESTBLEND, alphaOnly ? c->blendDstAlpha : c->blendDst);
        // D3DBLENDOP_* == GL_FUNC_*/MIN/MAX
        rs(D3DRS_BLENDOP, alphaOnly ? c->blendEquationAlpha : c->blendEquation);
        rs(D3DRS_BLENDCOLOR, pack_color(c->blendColor));
        return;
    }
    rs(D3DRS_BLENDOP, D3DBLENDOP_ADD);
}

// glBlendFuncSeparate / glBlendEquationSeparate with colour and alpha
// settings that differ: every
// draw goes to the hardware twice, once writing only alpha with the alpha
// factors and once writing only RGB with the RGB factors.
//  - Alpha first when the RGB factors do not read the destination alpha:
//    that pass leaves depth and stencil alone, so the RGB pass sees the
//    buffers (and the depth/stencil tests) exactly as one pass would.
//  - Otherwise RGB first (it must see the old destination alpha), then the
//    alpha pass with depth writes off and depth test EQUAL, so it lands on
//    the fragments the first pass kept. (A stencil test whose operations
//    changed the stencil in the first pass can then differ.)
static bool reads_dst_alpha(GLenum f)
{
    return f == GL_DST_ALPHA || f == GL_ONE_MINUS_DST_ALPHA || f == GL_SRC_ALPHA_SATURATE;
}

int blend_passes()
{
    const Context *c = g_ctx;
    if (!c->blend || c->logicOpEnabled || all_channels_masked() || !c->colorMask[3] || !rgb_writable())
        return 1;
    return (c->blendSrcAlpha != c->blendSrc || c->blendDstAlpha != c->blendDst ||
            c->blendEquationAlpha != c->blendEquation) ? 2 : 1;
}

// Sets up pass 0 or 1 of a two-pass draw; -1 puts the GL state back.
// Pass 0 writes one set of channels with GL's tests but no depth or
// stencil writes; pass 1 the other set with GL's whole state. Drawn
// primitive by primitive when that matters (draw_passes_ordered), both
// passes then see the same buffers, so the result is GL's single blend
// exactly. The RGB channels go first when their factors read the
// destination alpha (the alpha pass would change it).
static bool rgb_reads_dst_alpha()
{
    const Context *c = g_ctx;
    return reads_dst_alpha(c->blendSrc) || reads_dst_alpha(c->blendDst);
}

void blend_pass(int pass)
{
    Context *c = g_ctx;
    if (pass < 0) {
        apply_color_mask();               // also re-applies the blend
        apply_depth();
        apply_stencil();
        return;
    }
    bool alphaPass = (pass == 0) != rgb_reads_dst_alpha();
    if (alphaPass) {
        rs(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA);
        rs(D3DRS_SRCBLEND, c->blendSrcAlpha);
        rs(D3DRS_DESTBLEND, c->blendDstAlpha);
        rs(D3DRS_BLENDOP, c->blendEquationAlpha);
    } else {
        DWORD m = 0;
        if (c->colorMask[0]) m |= D3DCOLORWRITEENABLE_RED;
        if (c->colorMask[1]) m |= D3DCOLORWRITEENABLE_GREEN;
        if (c->colorMask[2]) m |= D3DCOLORWRITEENABLE_BLUE;
        rs(D3DRS_COLORWRITEENABLE, m);
        rs(D3DRS_SRCBLEND, c->blendSrc);
        rs(D3DRS_DESTBLEND, c->blendDst);
        rs(D3DRS_BLENDOP, c->blendEquation);
    }
    apply_depth();
    apply_stencil();
    if (pass == 0) {
        rs(D3DRS_ZWRITEENABLE, FALSE);
        rs(D3DRS_STENCILWRITEMASK, 0);
    }
}

void apply_alpha_test()
{
    Context *c = g_ctx;
    rs(D3DRS_ALPHATESTENABLE, c->alphaTest);
    rs(D3DRS_ALPHAFUNC, gl_to_d3d_cmp(c->alphaFunc));
    // The reference is 8-bit; the NV2A compares the fragment alpha at higher
    // precision (measured on hardware), so the nearest 8-bit value is the
    // closest match to GL's reference.
    rs(D3DRS_ALPHAREF, (DWORD)(clampf(c->alphaRef, 0.0f, 1.0f) * 255.0f + 0.5f));
}

void apply_depth()
{
    Context *c = g_ctx;
    bool hasDepth = c->depthBits > 0;
    // GL: with the depth test disabled the depth buffer is not written either.
    rs(D3DRS_ZENABLE, (hasDepth && c->depthTest) ? D3DZB_TRUE : D3DZB_FALSE);
    // GL_NV_depth_clamp: NV097_SET_ZMIN_MAX_CONTROL's ZCLAMP (measured on the
    // console: geometry past the far or in front of the near plane is drawn
    // at the clamped depth instead of being culled). D3D's ZENABLE rewrites
    // the method to cull, so this follows it every time.
    rs(D3DRS_DEPTHCLIPCONTROL, c->depthClamp ? D3DDCC_CLAMP : D3DDCC_CULLPRIMITIVE);
    rs(D3DRS_ZWRITEENABLE, hasDepth && c->depthTest && c->depthWrite);
    rs(D3DRS_ZFUNC, gl_to_d3d_cmp(c->depthFunc));
}

static Context::StencilFace front_stencil(const Context *c)
{
    return { c->stencilFunc, c->stencilRef, c->stencilValueMask, c->stencilWriteMask,
             c->stencilFail, c->stencilZFail, c->stencilZPass };
}

// The state back faces use: EXT_stencil_two_side's while it is on,
// otherwise ATI_separate_stencil's (equal to the front unless set apart).
static const Context::StencilFace &back_stencil(const Context *c)
{
    return c->stencilTwoSide ? c->stencilBackExt : c->stencilBack;
}

void apply_stencil()
{
    Context *c = g_ctx;
    bool on = c->stencilTest && c->stencilBits > 0;
    // The face the current draw pass draws (EXT_stencil_two_side).
    Context::StencilFace f = c->stencilFacePass == 1 ? back_stencil(c) : front_stencil(c);
    rs(D3DRS_STENCILENABLE, on);
    rs(D3DRS_STENCILFUNC, gl_to_d3d_cmp(f.func));
    GLint maxv = (1 << (c->stencilBits ? c->stencilBits : 8)) - 1;
    GLint ref = f.ref < 0 ? 0 : (f.ref > maxv ? maxv : f.ref);
    rs(D3DRS_STENCILREF, (DWORD)ref);
    rs(D3DRS_STENCILMASK, f.valueMask & 0xFF);
    rs(D3DRS_STENCILWRITEMASK, f.writeMask & 0xFF);
    rs(D3DRS_STENCILFAIL, f.fail);
    rs(D3DRS_STENCILZFAIL, f.zfail);
    rs(D3DRS_STENCILPASS, f.zpass);
}

void apply_color_mask()
{
    Context *c = g_ctx;
    DWORD m = 0;
    if (c->colorMask[0]) m |= D3DCOLORWRITEENABLE_RED;
    if (c->colorMask[1]) m |= D3DCOLORWRITEENABLE_GREEN;
    if (c->colorMask[2]) m |= D3DCOLORWRITEENABLE_BLUE;
    if (c->colorMask[3]) m |= D3DCOLORWRITEENABLE_ALPHA;
    if (!m)
        m = D3DCOLORWRITEENABLE_ALL;   // never 0 on the NV2A; see all_channels_masked
    rs(D3DRS_COLORWRITEENABLE, m);
    apply_logic_op();                  // also re-applies the blend state
}

// Both APIs name windings as the viewer sees them on screen, so GL's CCW is
// D3D's CCW (the enum values are even the same).
static D3DFRONT d3d_front()
{
    // Drawing without the window's flip (a framebuffer object) mirrors the
    // winding on the surface.
    bool ccw = (g_ctx->frontFace == GL_CCW) == g_ctx->flipY;
    return ccw ? D3DFRONT_CCW : D3DFRONT_CW;
}

static void apply_cull();

// --- Draw passes ----------------------------------------------------------
//
// A draw goes to the hardware once per blend pass (blend_passes) and, with
// EXT_stencil_two_side, once per face whose stencil state differs: the
// NV2A has one stencil state (the NV097 class has one set of stencil
// methods), so front faces are drawn with the back ones culled and the
// front state, then back faces with the front ones culled and the back
// state. Points, lines and pixel rectangles are front-facing (one pass).

static int s_faces[2], s_faceCount = 1, s_blendCount = 1;

static bool same_stencil(const Context::StencilFace &a, const Context::StencilFace &b)
{
    return a.func == b.func && a.ref == b.ref && ((a.valueMask ^ b.valueMask) & 0xFF) == 0 &&
           ((a.writeMask ^ b.writeMask) & 0xFF) == 0 && a.fail == b.fail && a.zfail == b.zfail &&
           a.zpass == b.zpass;
}

static bool stencil_writes(const Context::StencilFace &f)
{
    if ((f.writeMask & 0xFF) == 0)
        return false;
    return f.fail != GL_KEEP || f.zfail != GL_KEEP || f.zpass != GL_KEEP;
}

static bool commuting_op(GLenum op)
{
    return op == GL_KEEP || op == GL_INCR_WRAP || op == GL_DECR_WRAP;
}

// Whether a multipass draw must go primitive by primitive to give GL's
// result: when one pass's writes (depth, stencil, or the destination alpha
// the RGB blend reads) would reach a later primitive of the other pass.
// Two-sided stencil batches are exact when nothing depends on the order
// the faces are drawn in (shadow volumes: wrapping counts, no depth or
// colour writes).
bool draw_passes_ordered(GLenum mode)
{
    Context *c = g_ctx;
    draw_passes(mode);
    bool depthWrites = c->depthTest && c->depthWrite && c->depthBits > 0;
    bool stencilOn = c->stencilTest && c->stencilBits > 0;
    if (s_blendCount > 1) {
        bool sw = stencilOn && (stencil_writes(front_stencil(c)) || stencil_writes(back_stencil(c)));
        if (depthWrites || sw || rgb_reads_dst_alpha())
            return true;
    }
    if (s_faceCount > 1) {
        const Context::StencilFace f = front_stencil(c), &b = back_stencil(c);
        bool commute = commuting_op(f.fail) && commuting_op(f.zfail) && commuting_op(f.zpass) &&
                       commuting_op(b.fail) && commuting_op(b.zfail) && commuting_op(b.zpass) &&
                       (f.func == GL_ALWAYS || f.func == GL_NEVER) && (b.func == GL_ALWAYS || b.func == GL_NEVER);
        if (depthWrites || !all_channels_masked() || !commute)
            return true;
    }
    return false;
}

int draw_passes(GLenum mode)
{
    Context *c = g_ctx;
    s_blendCount = blend_passes();
    s_faces[0] = 0;
    s_faceCount = 1;
    if (c->stencilTest && c->stencilBits > 0 && mode >= GL_TRIANGLES) {
        bool cullFront = c->cullEnabled && c->cullMode != GL_BACK;
        bool cullBack = c->cullEnabled && c->cullMode != GL_FRONT;
        if (cullFront && !cullBack) {
            s_faces[0] = 1;                      // only back faces are drawn
        } else if (!cullFront && !cullBack && !same_stencil(front_stencil(c), back_stencil(c))) {
            s_faces[1] = 1;
            s_faceCount = 2;
        }
    }
    return s_faceCount * s_blendCount;
}

void draw_pass(int pass)
{
    Context *c = g_ctx;
    if (s_blendCount > 1) {
        // Occlusion queries count GL's fragments once: in the pass with
        // GL's whole state (pass 1 of each blend pair).
        query_counting(pass < 0 || pass % s_blendCount == 1);
    }
    if (pass < 0) {
        if (c->stencilFacePass == 0 && s_faceCount == 1 && s_blendCount == 1)
            return;                              // a plain single pass changed nothing
        bool faces = c->stencilFacePass != 0 || s_faceCount > 1;
        c->stencilFacePass = 0;
        if (s_blendCount > 1)
            blend_pass(-1);                      // also re-applies the stencil
        else
            apply_stencil();
        if (faces)
            apply_cull();
        return;
    }
    int face = s_faces[pass / s_blendCount];
    if (face != c->stencilFacePass || s_faceCount > 1) {
        c->stencilFacePass = face;
        apply_stencil();
        if (s_faceCount > 1) {
            // Cull the other face (D3D culls by winding; d3d_front is GL's front).
            D3DFRONT front = d3d_front();
            DWORD frontW = (front == D3DFRONT_CW) ? D3DCULL_CW : D3DCULL_CCW;
            DWORD backW = (front == D3DFRONT_CW) ? D3DCULL_CCW : D3DCULL_CW;
            rs(D3DRS_CULLMODE, face == 0 ? backW : frontW);
        }
    }
    if (s_blendCount > 1)
        blend_pass(pass % s_blendCount);
}

static void apply_cull()
{
    Context *c = g_ctx;
    D3DFRONT front = d3d_front();
    rs(D3DRS_FRONTFACE, front);
    DWORD cull = D3DCULL_NONE;
    c->discardPrims = false;
    if (c->cullEnabled) {
        DWORD frontW = (front == D3DFRONT_CW) ? D3DCULL_CW : D3DCULL_CCW;
        DWORD backW = (front == D3DFRONT_CW) ? D3DCULL_CCW : D3DCULL_CW;
        if (c->cullMode == GL_BACK)
            cull = backW;
        else if (c->cullMode == GL_FRONT)
            cull = frontW;
        else
            c->discardPrims = true;   // FRONT_AND_BACK: no polygon survives
    }
    rs(D3DRS_CULLMODE, cull);
}

// NV2A method NV097_SET_BACK_POLYGON_MODE (front is 0x38c).
static const DWORD kNv097SetBackPolygonMode = 0x00000390;

void apply_polygon_mode()
{
    Context *c = g_ctx;
    // D3D only honours BACKFILLMODE while two-sided lighting is on and
    // otherwise copies the front mode to the back. The NV2A has separate
    // front and back modes, so libgl lets D3D write both and then sets the
    // back one itself. D3D rewrites it only from its FillMode,
    // BackFillMode and TwoSidedLighting states, so anything in libgl that
    // sets one of those must call this function afterwards.
    rs(D3DRS_TWOSIDEDLIGHTING, g_ctx->lighting && g_ctx->twoSide);
    rs(D3DRS_BACKFILLMODE, c->polyModeBack);
    rs(D3DRS_FILLMODE, c->polyModeFront);         // D3DFILL_* == GL_POINT/LINE/FILL
    DWORD *p = D3DDevice_BeginPush(2);
    p[0] = (1u << 18) | kNv097SetBackPolygonMode;
    p[1] = c->polyModeBack;
    D3DDevice_EndPush(p + 2);
}

void apply_polygon_offset()
{
    Context *c = g_ctx;
    rs(D3DRS_SOLIDOFFSETENABLE, c->offsetFill);
    rs(D3DRS_WIREFRAMEOFFSETENABLE, c->offsetLine);
    rs(D3DRS_POINTOFFSETENABLE, c->offsetPoint);
    rs(D3DRS_POLYGONOFFSETZSLOPESCALE, f2dw(c->offsetFactor));
    // GL's r (the minimum resolvable difference), in steps of the bound
    // depth buffer (the NV2A's units): 2 for 24 bits, where depth computed
    // in fp32 cannot tell 1 step apart near the near plane (piglit's gl-1.4
    // polygon-offset measures this); 1 for 16 bits, which fp32 resolves
    // with bits to spare (measured, local/polygon-offset-steps).
    rs(D3DRS_POLYGONOFFSETZOFFSET, f2dw(c->offsetUnits * (c->depthBits == 16 ? 1.0f : 2.0f)));
}

void apply_shade_model()
{
    rs(D3DRS_SHADEMODE, g_ctx->shadeModel);       // D3DSHADE_* == GL_FLAT/GL_SMOOTH
}

void apply_fog()
{
    Context *c = g_ctx;
    rs(D3DRS_FOGENABLE, c->fog);
    DWORD mode = D3DFOG_EXP;
    if (c->fogMode == GL_LINEAR) mode = D3DFOG_LINEAR;
    else if (c->fogMode == GL_EXP2) mode = D3DFOG_EXP2;
    rs(D3DRS_FOGTABLEMODE, mode);
    // GL's fog distance is |z_eye|. D3D programs the NV2A's PLANAR mode
    // (signed z); libgl switches it to ABS_PLANAR after D3D's flush (see
    // fixup_fog_distance), so the parameters are GL's own.
    rs(D3DRS_FOGSTART, f2dw(c->fogStart));
    rs(D3DRS_FOGEND, f2dw(c->fogEnd));
    rs(D3DRS_FOGDENSITY, f2dw(c->fogDensity));
    rs(D3DRS_FOGCOLOR, pack_color(c->fogColor));
    rs(D3DRS_RANGEFOGENABLE, FALSE);              // GL: eye-plane distance
}

// Point size (GL 1.4 point parameters): GL's derived size is
//   size * sqrt(1 / (a + b*d + c*d^2)), clamped to [min, max];
// D3D's is viewport height * size * sqrt(1 / (A + B*d + C*d^2)), so the
// coefficients are scaled by the viewport height squared. (The fade
// threshold's alpha fade has no NV2A equivalent.)
void apply_point_line()
{
    Context *c = g_ctx;
    const GLfloat *a = c->pointAttenuation;
    // Under a vertex program (ARB_vertex_program issue 42, 3.3): with
    // VERTEX_PROGRAM_POINT_SIZE the size is result.pointsize, which the
    // NV2A takes from oPts only while its point params are enabled
    // (D3DRS_POINTSCALEENABLE); otherwise the PointSize state. Neither is
    // attenuated nor clamped to POINT_SIZE_MIN/MAX (point parameters apply
    // to the fixed pipeline).
    int prog = vp_active() ? (c->vpPointSize ? 2 : 1) : 0;
    c->pointProgram = (int8_t)prog;
    bool scale = prog == 2 || (prog == 0 && (a[0] != 1.0f || a[1] != 0.0f || a[2] != 0.0f));
    // Point sprites apply to points only (ARB_point_sprite): the NV2A's
    // sprite enable replaces stage 3's coordinates for every primitive
    // (measured: a triangle's read as 0), so it is on only while points are
    // drawn (set_drawing_points).
    bool sprite = false;
    if (c->pointSprite && c->drawingPoints)
        for (int u = 0; u < kMaxUnits; u++)
            sprite = sprite || c->coordReplace[u];
    // Non-antialiased points and lines are drawn with their size rounded to
    // the nearest integer, at least 1 (GL 1.5 3.3, 3.4.2); not while
    // multisampling (3.2.1), not for derived (attenuated) point sizes,
    // which the NV2A computes per vertex, and not for point sprites (squares
    // of the current size, ARB_point_sprite).
    bool ms = c->samples && c->multisample;
    GLfloat ps = c->pointSize, lw = c->lineWidth;
    if (!c->pointSmooth && !scale && !c->pointSprite && !ms)
        ps = ps < 1.5f ? 1.0f : __builtin_floorf(ps + 0.5f);
    // A round smooth point of diameter d covers fragments up to half a pixel
    // past its circle: its sprite is d + 2 wide, the coverage table made for
    // d (gl_texture.cpp, disc_texture). The size is clamped here, to
    // POINT_SIZE_MIN/MAX and then the smooth point range (GL 1.5 3.3).
    // Attenuated sizes are per vertex: their sprite is the point itself.
    GLfloat disc = 0.0f;
    if (round_points_active() && !scale) {
        disc = clampf(clampf(ps, c->pointSizeMin, c->pointSizeMax), 1.0f, kSmoothPointMax);
        disc = __builtin_floorf(disc * 8.0f + 0.5f) * 0.125f;     // the size granularity
        ps = disc + 2.0f;
    }
    if (disc != c->pointDisc) {
        c->pointDisc = disc;
        c->dirty |= DIRTY_TEXTURES;
    }
    if (!c->lineSmooth && !ms)
        lw = lw < 1.5f ? 1.0f : __builtin_floorf(lw + 0.5f);
    rs(D3DRS_POINTSIZE, f2dw(ps));
    if (prog || disc > 0.0f) {
        rs(D3DRS_POINTSIZE_MIN, f2dw(0.0f));
        rs(D3DRS_POINTSIZE_MAX, f2dw(63.875f));
    } else {
        rs(D3DRS_POINTSIZE_MIN, f2dw(c->samples && c->multisample && c->pointFadeThreshold > c->pointSizeMin
                                         ? c->pointFadeThreshold : c->pointSizeMin));
        rs(D3DRS_POINTSIZE_MAX, f2dw(c->pointSizeMax < 63.875f ? c->pointSizeMax : 63.875f));
    }
    rs(D3DRS_POINTSCALEENABLE, scale);
    if (prog == 2) {
        rs(D3DRS_POINTSCALE_A, f2dw(1.0f));
        rs(D3DRS_POINTSCALE_B, f2dw(0.0f));
        rs(D3DRS_POINTSCALE_C, f2dw(0.0f));
    } else if (scale) {
        GLfloat h = (GLfloat)(c->viewport[3] < c->height ? c->viewport[3] : c->height);
        GLfloat h2 = h * h;
        rs(D3DRS_POINTSCALE_A, f2dw(a[0] * h2));
        rs(D3DRS_POINTSCALE_B, f2dw(a[1] * h2));
        rs(D3DRS_POINTSCALE_C, f2dw(a[2] * h2));
    }
    rs(D3DRS_POINTSPRITEENABLE, sprite || round_points_active());
    rs(D3DRS_LINEWIDTH, f2dw(lw));
}

// GL_POINT_SMOOTH: the NV2A has no round points, so smooth points are
// drawn as sprites whose stage-3 coordinates look up an antialiased disc
// (gl_texture.cpp) that scales the fragment's alpha (gl_combine.cpp). Only
// while points are drawn, and when point sprites are not already in use.
bool round_points_active()
{
    Context *c = g_ctx;
    // While point sprites are enabled POINT_SMOOTH is ignored: sprites are
    // squares (ARB_point_sprite), with or without COORD_REPLACE. Not while
    // multisampling: the NV2A ignores its point smooth (sprite) enable then,
    // and multisampled points are drawn as discs on the CPU
    // (sprite_quads_needed).
    // Nor when unit 3 samples a texture (the coverage needs the stage; such
    // points are drawn square) or texture shaders are on.
    return c->pointSmooth && c->drawingPoints && !c->pointSprite && !multisampling() &&
           round_points_possible();
}

void set_drawing_points(bool points)
{
    Context *c = g_ctx;
    if (c->drawingPoints == points)
        return;
    c->drawingPoints = points;
    if (c->pointSmooth || c->pointSprite) {
        c->dirty |= DIRTY_TEXTURES;          // the sprite unit's stage 3 (flush_textures)
        apply_point_line();
    }
}

// GL_LINE_SMOOTH: the NV2A draws antialiased lines 1/8 pixel to the right
// of where GL puts them. Measured on the console (RXDK-Libs-Tests/Piglit
// local/line-smooth-measure): a 3-wide line, horizontal in either direction
// or vertical, has 0.878 of its first column covered and 0.125 of the
// column past its end, where GL covers all of the first and none past the
// end; nothing moves in y. While smooth lines are drawn, the screen-space
// offset (GL's pixel centres, -0.5) takes the 1/8 back in x.
//
// GL's pixel centres are at half-integer window coordinates, D3D's at whole
// ones: the screen-space offset is -0.5. While multisampling, D3D already
// moves the viewport half a sample left and up (CommonSetViewport, "the
// implicit 0.5 offset that the hardware multisampling applies"); libgl's
// -0.5 on top put everything half a pixel left of GL's centres (measured:
// local/msaa-alignment). So the offset is 0 then.
bool multisampling()
{
    const Context *c = g_ctx;
    return c->samples > 0 && !c->fbo && c->multisample;   // D3DRS_MULTISAMPLEANTIALIAS (apply_multisample)
}

static bool d3d_multisample_offset()
{
    return multisampling();
}

static float s_offsetX = -0.5f, s_offsetY = -0.5f;

void apply_screen_offset()
{
    Context *c = g_ctx;
    float base = d3d_multisample_offset() ? 0.0f : -0.5f;
    float x = base + (c->lineOffset ? -0.125f : 0.0f), y = base;
    if (x == s_offsetX && y == s_offsetY)
        return;
    s_offsetX = x;
    s_offsetY = y;
    D3DDevice_SetScreenSpaceOffset(x, y);
    c->dirty |= DIRTY_VIEWPORT;        // D3D sent its viewport again
}

void reset_screen_offset()
{
    s_offsetX = s_offsetY = 1e30f;     // unknown: sent again by apply_screen_offset
    apply_screen_offset();
}

static void apply_line_offset()
{
    Context *c = g_ctx;
    // Not while multisampling: LINE_SMOOTH is ignored then (GL 3.2.1; the
    // NV2A ignores its smooth enables too).
    bool want = c->lineSmooth && c->drawingLines && !multisampling();
    if (want == c->lineOffset)
        return;
    c->lineOffset = want;
    apply_screen_offset();
}

void set_drawing_mode(GLenum mode)
{
    Context *c = g_ctx;
    bool planes = c->clipPlane[0] || c->clipPlane[1] || c->clipPlane[2] || c->clipPlane[3] || c->clipPlane[4] ||
                  c->clipPlane[5];
    bool cpuBefore = planes && clip_planes_on_cpu();
    set_drawing_points(mode == GL_POINTS);
    c->drawingLines = mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
    c->drawingPolys = mode >= GL_TRIANGLES;
    apply_line_offset();
    if (planes && clip_planes_on_cpu() != cpuBefore)
        c->dirty |= DIRTY_TEXTURES;     // the clip stages come and go with the primitive type
}

void point_sprite_coord_replace(int unit, bool on)
{
    g_ctx->coordReplace[unit] = on;
    g_ctx->dirty |= DIRTY_TEXTURES;     // the sprite unit goes to stage 3 (flush_textures)
    apply_point_line();
}

bool point_sprite_coord_replace_get(int unit)
{
    return g_ctx->coordReplace[unit];
}

void apply_logic_op()
{
    Context *c = g_ctx;
    bool on = c->logicOpEnabled && !all_channels_masked();
    rs(D3DRS_LOGICOP, on ? c->logicOp : D3DLOGICOP_NONE);
    apply_blend();
}

void apply_dither()
{
    rs(D3DRS_DITHERENABLE, g_ctx->dither);
}

// Polygon stipple: the NV2A's own (D3DRS_STIPPLEENABLE, SetStipple).
// Measured on hardware (GLTests polygon_stipple, every pixel matched): a
// pattern word holds a row exactly as GL stores it (4 bytes in order, the
// leftmost pixel in each byte's MSB), and the pixel on surface row sy (from
// the top) uses word 31 - (sy & 31). GL row r of the 32-row tile covers
// window rows y with (y & 31) == r, window row y being surface row
// height - 1 - y, so word k is GL row (height + k) & 31.
void apply_polygon_stipple()
{
    Context *c = g_ctx;
    rs(D3DRS_STIPPLEENABLE, c->polygonStipple);
    if (!c->polygonStipple)
        return;
    DWORD hw[32];
    for (int k = 0; k < 32; k++)
        memcpy(&hw[k], c->polygonStippleMask + ((c->flipY ? c->height + k : 31 - k) & 31) * 4, 4);
    D3DDevice_SetStipple(hw);
}

// Line and polygon antialiasing: separate NV2A enables, which D3D only sets
// together (D3DRS_EDGEANTIALIAS) and otherwise leaves alone. Off while
// multisampling: GL ignores LINE_SMOOTH and POLYGON_SMOOTH then (3.2.1), and
// the NV2A still widens smooth lines (measured: a 1-wide line lit the rows
// either side, local/msaa-coverage).
void apply_smooth()
{
    Context *c = g_ctx;
    bool ms = multisampling();
    DWORD *p = D3DDevice_BeginPush(3);
    p[0] = (2u << 18) | 0x00000320;      // NV097_SET_LINE_SMOOTH_ENABLE, POLY_SMOOTH_ENABLE
    p[1] = c->lineSmooth && !ms ? 1 : 0;
    p[2] = c->polygonSmooth && !ms ? 1 : 0;
    D3DDevice_EndPush(p + 3);
    apply_line_offset();
}

static void apply_multisample();
void apply_multisample_state() { apply_multisample(); }

static void apply_multisample()
{
    Context *c = g_ctx;
    // GL: GL_MULTISAMPLE only takes effect with a multisample buffer
    // (GL_SAMPLE_BUFFERS = 1); libgl's back buffer has none, so it is off
    // whatever the enable says. That matters beyond MSAA: the NV2A's line
    // and polygon smoothing (edge antialiasing) only works while
    // MULTISAMPLEANTIALIAS is FALSE (XDK, D3DRS_EDGEANTIALIAS).
    const bool sampleBuffers = c->samples > 0 && !c->fbo;   // framebuffer objects are not multisampled
    bool ms = c->multisample && sampleBuffers;
    rs(D3DRS_MULTISAMPLEANTIALIAS, ms);
    apply_screen_offset();             // D3D's own multisample offset follows MULTISAMPLEANTIALIAS
    apply_smooth();                    // no smooth lines or polygons, nor their offset, while multisampling
    c->dirty |= DIRTY_TEXTURES;        // round points (round_points_active)
    apply_point_line();
    DWORD sa = 0;
    if (ms && c->sampleAlphaToCoverage) sa |= D3DSAMPLEALPHA_TOCOVERAGE;
    if (ms && c->sampleAlphaToOne) sa |= D3DSAMPLEALPHA_TOONE;
    rs(D3DRS_SAMPLEALPHA, sa);
    // SAMPLE_COVERAGE: the NV2A's sample mask has a nibble per pixel of each
    // 2x2 block (top left, top right, bottom left, bottom right), a bit per
    // sample in it: bits 0-1 with 2 samples (left, right), 0-3 with 4. The
    // value keeps that fraction of the block's samples (ARB_multisample
    // allows the mask to be dithered spatially): each pixel gets the same
    // share, the remainder going to the top left, bottom right, top right
    // and bottom left pixels in turn. INVERT is the exact complement.
    DWORD mask = 0xFFFFFFFFu;
    if (ms && c->sampleCoverage) {
        int per = c->samples >= 4 ? 4 : 2;
        int total = (int)(c->sampleCoverageValue * (GLfloat)(4 * per) + 0.5f);
        static const int order[4] = { 0, 3, 1, 2 };   // nibbles: TL, BR, TR, BL
        DWORD full = (DWORD)((1u << per) - 1u);
        mask = 0;
        for (int k = 0; k < 4; k++) {
            int n = total / 4 + (k < total % 4 ? 1 : 0);
            DWORD m = (DWORD)((1u << n) - 1u);
            if (c->sampleCoverageInvert)
                m = ~m & full;
            mask |= m << (4 * order[k]);
        }
    }
    rs(D3DRS_MULTISAMPLEMASK, mask);
}

static void apply_misc()
{
    // The whole GL modelview goes in WORLD; VIEW stays identity.
    Mat4 id;
    mat_identity(id);
    D3DDevice_SetTransform(D3DTS_VIEW, (const D3DMATRIX *)id.m);
    g_ctx->dirty |= DIRTY_LIGHTING;    // lighting render states: flush_lighting
    rs(D3DRS_EDGEANTIALIAS, FALSE);
    apply_smooth();
    apply_multisample();
}

void apply_all_state()
{
    apply_blend();
    apply_alpha_test();
    apply_depth();
    apply_stencil();
    apply_color_mask();
    apply_cull();
    apply_polygon_mode();
    apply_polygon_offset();
    apply_shade_model();
    apply_fog();
    apply_point_line();
    apply_logic_op();
    apply_dither();
    apply_polygon_stipple();
    apply_misc();
    g_ctx->dirty = DIRTY_ALL;
}

// ---------------------------------------------------------------------------
// Viewport and scissor
// ---------------------------------------------------------------------------

// The D3D viewport must lie inside the render target. GL viewports may not,
// so in that case the part outside is folded into the projection matrix
// (gl_matrix.cpp reads the fold from here).
struct ViewportFold {
    bool active;
    float sx, sy, tx, ty;     // NDC' = s * NDC + t
};
static ViewportFold s_fold;

bool viewport_fold(float *sx, float *sy, float *tx, float *ty)
{
    if (!s_fold.active)
        return false;
    *sx = s_fold.sx; *sy = s_fold.sy; *tx = s_fold.tx; *ty = s_fold.ty;
    return true;
}

static void flush_viewport()
{
    Context *c = g_ctx;
    int x = c->viewport[0], y = c->viewport[1];
    int w = c->viewport[2], h = c->viewport[3];
    int W = c->width, H = c->height;

    D3DVIEWPORT8 vp;
    vp.MinZ = c->depthNear;
    vp.MaxZ = c->depthFar;

    // A viewport with no pixel in the window (2.11.1 allows any position):
    // nothing it maps can reach the window, so its draws are dropped
    // (flush_scissor, scissorEmpty), and D3D gets a one-pixel viewport inside
    // the window. Clamped as below, its rows went negative (a viewport above
    // the window) and reached D3D as a huge DWORD, which hung the GPU.
    c->viewportOutside = w <= 0 || h <= 0 || x >= W || y >= H || x + w <= 0 || y + h <= 0;
    if (c->viewportOutside) {
        s_fold.active = false;
        vp.X = 0;
        vp.Y = (DWORD)surf_top(0, 1);
        vp.Width = 1;
        vp.Height = 1;
        D3DDevice_SetViewport(&vp);
        c->dirty |= DIRTY_PROJECTION;
        return;
    }
    if (x >= 0 && y >= 0 && x + w <= W && y + h <= H) {
        s_fold.active = false;
        vp.X = (DWORD)x;
        vp.Y = (DWORD)surf_top(y, h);
        vp.Width = (DWORD)w;
        vp.Height = (DWORD)h;
    } else {
        // Clamp the D3D viewport to the surface and map the GL viewport
        // into it: x_ndc' = (x_ndc * w/2 + (x + w/2) - (cx)) / (cw/2).
        int cx0 = x < 0 ? 0 : x;
        int cy0 = y < 0 ? 0 : y;
        int cx1 = x + w > W ? W : x + w;
        int cy1 = y + h > H ? H : y + h;
        if (cx1 <= cx0) cx1 = cx0 + 1;
        if (cy1 <= cy0) cy1 = cy0 + 1;
        float cw = (float)(cx1 - cx0), ch = (float)(cy1 - cy0);
        s_fold.active = true;
        s_fold.sx = (float)w / cw;
        s_fold.sy = (float)h / ch;
        s_fold.tx = (2.0f * x + w - 2.0f * cx0 - cw) / cw;
        s_fold.ty = (2.0f * y + h - 2.0f * cy0 - ch) / ch;
        vp.X = (DWORD)cx0;
        vp.Y = (DWORD)surf_top(cy0, cy1 - cy0);
        vp.Width = (DWORD)(cx1 - cx0);
        vp.Height = (DWORD)(cy1 - cy0);
    }
    D3DDevice_SetViewport(&vp);
    // The fold changes the projection we hand to D3D.
    c->dirty |= DIRTY_PROJECTION;
}

// D3DDevice_SetViewport also clears D3D's scissor rectangles, so this runs
// after every viewport change (see validate_state, and gl_raster.cpp).
void flush_scissor()
{
    // The NV2A does not clip triangles to the viewport (it has a guard
    // band): D3D relies on the window clip, which with no scissor rectangle
    // it sets to the viewport, and which a scissor rectangle replaces. So
    // libgl's rectangle is always the viewport (as D3D has it now)
    // intersected with GL's window (xglSetWindowSize) and, when the test is
    // on, the scissor box.
    Context *c = g_ctx;
    c->scissorEmpty = false;
    if (c->viewportOutside && !g_raster.active) {
        // the GL viewport has no pixel in the window (flush_viewport);
        // pixel rectangles use the whole window's
        c->scissorEmpty = true;
        D3DDevice_SetScissors(0, FALSE, nullptr);
        return;
    }
    D3DVIEWPORT8 vp;
    D3DDevice_GetViewport(&vp);
    int x0 = (int)vp.X, y0 = (int)vp.Y;                // surface rows from the top
    int x1 = x0 + (int)vp.Width, y1 = y0 + (int)vp.Height;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    if (c->scissorTest) {
        int sx0 = c->scissor[0], sx1 = c->scissor[0] + c->scissor[2];
        int sy0 = surf_top(c->scissor[1], c->scissor[3]);
        int sy1 = sy0 + c->scissor[3];
        if (sx0 > x0) x0 = sx0;
        if (sx1 < x1) x1 = sx1;
        if (sy0 > y0) y0 = sy0;
        if (sy1 < y1) y1 = sy1;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    // An empty or inside-out rectangle must never reach the NV2A (it can
    // hang the GPU), so an empty box makes libgl drop the draws instead
    // (see scissorEmpty).
    if (x1 <= x0 || y1 <= y0) {
        c->scissorEmpty = true;
        D3DDevice_SetScissors(0, FALSE, nullptr);
        return;
    }
    D3DRECT r = { x0, y0, x1, y1 };
    D3DDevice_SetScissors(1, FALSE, &r);
}

// Hardware overrides. Some NV2A registers D3D programs with D3D semantics
// where GL needs something else (and D3D has no setting for it):
//  - NV097_SET_FOG_GEN_MODE: GL's fog distance is |z_eye| (ABS_PLANAR = 3,
//    as Mesa's nouveau NV20 driver programs it); D3D offers PLANAR/RADIAL;
//  - lighting: GL spotlights and GL_SINGLE_COLOR (light_overrides).
// D3D rewrites these only when the matching dirty flag is set, which its own
// lazy update clears. So when one is set: let D3D flush (an empty Begin/End
// runs the lazy update), then write the GL values. They then stay until the
// next state change that dirties them again.
// GL's fog distance. D3D programs NV097_SET_FOG_GEN_MODE = PLANAR with the
// fog plane (0,0,1,0): +z_eye, D3D's eye space looking down +z. GL looks
// down -z, so libgl sets the plane to (0,0,-1,0) (or (0,0,1,0) for an
// orthographic volume behind the eye): the distance is GL's |z_eye| for
// everything in the view volume. (Measured on
// hardware: ABS_PLANAR, mode 3, does not fog at all.) With
// GL_FOG_COORDINATE the vertex's fog coordinate is used (FOG_X). Valid
// right after D3D's lazy update, which rewrites the mode.
// GL's EYE_PLANE_ABSOLUTE distance |z_eye| for an orthographic volume
// reaching both sides of the eye plane: no plane sign gives it (and the
// NV2A's absolute mode does not fog), so the primitives are captured and
// each vertex gets |z_eye| as its fog coordinate (snapshot), the fog read
// from it (FOG_X). GL lets the fog factor be computed per vertex and
// interpolated (GL 1.5 section 3.10).
static bool ortho_straddles_eye(const Mat4 &pm)
{
    if (pm.m[3] != 0.0f || pm.m[7] != 0.0f || pm.m[11] != 0.0f || pm.m[10] == 0.0f)
        return false;
    float zn = (-1.0f - pm.m[14]) / pm.m[10], zf = (1.0f - pm.m[14]) / pm.m[10];
    return (zn < 0.0f && zf > 0.0f) || (zn > 0.0f && zf < 0.0f);
}

bool fog_abs_on_cpu()
{
    const Context *c = g_ctx;
    if (!c->fog || c->fogCoordSource == GL_FOG_COORDINATE || vp_active())
        return false;
    if (c->fogDistanceMode == GL_EYE_PLANE || c->fogDistanceMode == GL_EYE_RADIAL_NV)
        return false;
    return ortho_straddles_eye(c->projection[c->projectionDepth]);
}

static DWORD fog_gen_mode()
{
    // A vertex program's fog coordinate (result.fogcoord) is FOG_X too.
    if (g_ctx->fogCoordSource == GL_FOG_COORDINATE || vp_active() || fog_abs_on_cpu())
        return 6;                                           // FOG_X
    return g_ctx->fogDistanceMode == GL_EYE_RADIAL_NV ? 1 : 2;   // RADIAL : PLANAR
}

void push_fog_gen_mode()
{
    Context *c = g_ctx;
    if (!c->fog)
        return;
    DWORD *p = D3DDevice_BeginPush(7);
    p[0] = (1u << 18) | 0x000002a0;           // NV097_SET_FOG_GEN_MODE
    p[1] = fog_gen_mode();
    p[2] = (4u << 18) | 0x000009d0;           // NV097_SET_FOG_PLANE
    // GL's distance is |z_eye|; the NV2A has no working absolute value, so
    // the sign comes from the side of the eye the view volume lies on:
    // behind (z < 0) for GL's perspective projections, and for orthographic
    // ones wherever its near and far planes are.
    const Mat4 &pm = c->projection[c->projectionDepth];
    float sign = -1.0f;
    if (c->fogDistanceMode == GL_EYE_PLANE) {
        // GL_NV_fog_distance EYE_PLANE: the signed distance -z_eye.
    } else if (pm.m[3] == 0.0f && pm.m[7] == 0.0f && pm.m[11] == 0.0f && pm.m[10] != 0.0f) {
        float zn = (-1.0f - pm.m[14]) / pm.m[10], zf = (1.0f - pm.m[14]) / pm.m[10];
        if (zn >= 0.0f && zf >= 0.0f)
            sign = 1.0f;
    } else if (pm.m[11] > 0.0f) {
        sign = 1.0f;                          // a projection looking down +z
    }
    const float plane[4] = { 0.0f, 0.0f, sign, 0.0f };
    memcpy(p + 3, plane, sizeof(plane));
    D3DDevice_EndPush(p + 7);
}

// NV097_SET_CLIP_MIN/MAX: the window depth range the NV2A culls to (or,
// with GL_NV_depth_clamp, clamps to). D3D programs viewport MinZ..MaxZ for
// the fixed pipeline, which is backwards for a reversed glDepthRange
// (near > far), and 0..1 for vertex programs. GL wants min(n, f)..max(n, f):
// a vertex program's primitives are clipped at its near and far planes
// (2.11), which after the viewport transform is the depth range, so a
// program under a partial glDepthRange needs it whether or not depth clamp
// is on (left at 0..1, what lies past the far plane of a glDepthRange(0,
// 0.5) pass was drawn into the depth range's other half).
static bool clip_range_needed()
{
    const Context *c = g_ctx;
    if (c->depthNear > c->depthFar)
        return true;
    return vp_active() && (c->depthNear != 0.0f || c->depthFar != 1.0f);
}

static void push_clip_range()
{
    const Context *c = g_ctx;
    float zmax = c->depthBits == 16 ? 65535.0f : 16777215.0f;
    float lo = c->depthNear < c->depthFar ? c->depthNear : c->depthFar;
    float hi = c->depthNear < c->depthFar ? c->depthFar : c->depthNear;
    float v[2] = { lo * zmax, hi * zmax };
    DWORD *p = D3DDevice_BeginPush(3);
    p[0] = (2u << 18) | 0x00000394;           // NV097_SET_CLIP_MIN, CLIP_MAX
    memcpy(p + 1, v, sizeof(v));
    D3DDevice_EndPush(p + 3);
}

static void hardware_overrides()
{
    XGL_PROF(PROF_OVERRIDES);
    Context *c = g_ctx;
    DWORD df = D3D__DirtyFlags;
    // Fog: D3D's own fog plane and mode come back without D3D's fog state
    // being dirty (measured: the plane was found reset between draws with
    // nothing marked), so with fog on every draw ends D3D's lazy update and
    // then writes GL's mode and plane (an empty bracket and 7 dwords).
    bool fog = c->fog;
    bool light = c->lighting && (light_overrides_pending() ||
                                 (df & (D3DDIRTYFLAG_LIGHTS | D3DDIRTYFLAG_LIGHT_MATERIAL |
                                        D3DDIRTYFLAG_LIGHT_SLOTS | D3DDIRTYFLAG_SPECFOG_COMBINER)));
    bool tex = texture_overrides_needed();    // D3D's texture flush rewrites the clamps
    // A vertex program: its constants and GL's viewport transform go in
    // after D3D's own viewport registers, every draw.
    bool vp = vp_active();
    bool clip = clip_range_needed();
    if (!fog && !light && !tex && !vp && !clip)
        return;
    if (vp && vp_position_invariant()) {
        // ARB_position_invariant: D3D writes its composite matrix (into
        // c-96..c-93) only under the fixed pipeline, so a fixed-function
        // shader is bound for one empty bracket with the transform marked
        // new, then the program again (gl_vprog.cpp generate).
        D3DDevice_SetVertexShader(c->immediateShader);
        D3D__DirtyFlags |= D3DDIRTYFLAG_TRANSFORM;
        D3DDevice_Begin(D3DPT_POINTLIST);
        D3DDevice_End();
        D3DDevice_SetVertexShader(c->currentShader);
    }
    D3DDevice_Begin(D3DPT_POINTLIST);
    D3DDevice_End();
    if (vp)
        vp_flush();
    if (clip)
        push_clip_range();
    push_fog_gen_mode();
    if (c->lighting)
        light_overrides();
    texture_overrides();
}

void validate_state()
{
    XGL_PROF(PROF_VALIDATE);
    Context *c = g_ctx;
    fbo_check();                      // an attached texture may have new storage
    bool vp = vp_active();
    if ((vp ? (c->vpPointSize ? 2 : 1) : 0) != c->pointProgram)
        apply_point_line();               // the point size's source
    if (vp != c->vpWasActive) {
        c->vpWasActive = vp;
        c->dirty |= DIRTY_VIEWPORT | DIRTY_PROJECTION | DIRTY_MODELVIEW | DIRTY_LIGHTING | DIRTY_TEXTURES;
        if (!vp) {
            // Back to the fixed pipeline: the program used the transform
            // engine's context, so everything D3D and libgl wrote there
            // goes in again.
            apply_all_state();
            D3D__DirtyFlags |= 0x00ffffffu;
        }
    }
    uint32_t d = c->dirty;
    if (d) {
        if (d & DIRTY_VIEWPORT) {
            flush_viewport();
            d |= DIRTY_SCISSOR;           // SetViewport dropped the scissor
        }
        if (d & DIRTY_SCISSOR)
            flush_scissor();
        if (d & DIRTY_CULL)
            apply_cull();
        d = c->dirty;                 // flush_viewport may have added PROJECTION
        if (d & (DIRTY_MODELVIEW | DIRTY_PROJECTION))
            flush_transforms(d);
        if (d & DIRTY_TEXTURES)
            flush_textures();
        else if ((d & DIRTY_TEXBIND) && !flush_texture_bindings())
            flush_textures();
        if (d & DIRTY_LIGHTING)
            flush_lighting();
        c->dirty = 0;
    }
    hardware_overrides();
}

// Checks a primitive mode; returns a GL error code or 0.
GLenum primitive_draw_check(GLenum mode)
{
    if (mode > GL_POLYGON)
        return GL_INVALID_ENUM;
    if (g_ctx->inBegin)
        return GL_INVALID_OPERATION;
    if (g_ctx->fboIncomplete)
        return GL_INVALID_FRAMEBUFFER_OPERATION_EXT;
    return vp_draw_check();
}

// Whether glEnable/glDisable(cap) would leave a capability as it is, for the
// ones games set around every object: setting one of these again changes
// nothing, and marking its state dirty would send whole stages again.
// Everything else is left to set_cap.
static bool cap_unchanged(const Context *c, GLenum cap, bool on)
{
    const TexUnit &tu = c->unit[c->activeUnit];
    switch (cap) {
    case GL_ALPHA_TEST:   return c->alphaTest == on;
    case GL_BLEND:        return c->blend == on;
    case GL_CULL_FACE:    return c->cullEnabled == on;
    case GL_DEPTH_TEST:   return c->depthTest == on;
    case GL_FOG:          return c->fog == on;
    case GL_SCISSOR_TEST: return c->scissorTest == on;
    case GL_STENCIL_TEST: return c->stencilTest == on;
    case GL_NORMALIZE:    return c->normalize == on;
    case GL_LIGHTING:     return c->lighting == on;
    case GL_TEXTURE_1D:   return tu.enabled[TEX_1D] == on;
    case GL_TEXTURE_2D:   return tu.enabled[TEX_2D] == on;
    case GL_TEXTURE_3D:   return tu.enabled[TEX_3D] == on;
    case GL_TEXTURE_CUBE_MAP: return tu.enabled[TEX_CUBE] == on;
    case GL_TEXTURE_RECTANGLE_ARB: return tu.enabled[TEX_RECT] == on;
    }
    if (cap >= GL_LIGHT0 && cap <= GL_LIGHT7)
        return c->lightEnabled[cap - GL_LIGHT0] == on;
    if (cap >= GL_TEXTURE_GEN_S && cap <= GL_TEXTURE_GEN_Q)
        return tu.genEnabled[cap - GL_TEXTURE_GEN_S] == on;
    return false;
}

static bool set_cap(GLenum cap, bool on)
{
    Context *c = g_ctx;
    if (cap_unchanged(c, cap, on))
        return true;
    switch (cap) {
    case GL_ALPHA_TEST:     c->alphaTest = on; apply_alpha_test(); return true;
    case GL_BLEND:          c->blend = on; apply_blend(); return true;
    case GL_COLOR_LOGIC_OP: c->logicOpEnabled = on; apply_logic_op(); return true;
    case GL_CULL_FACE:      c->cullEnabled = on; c->dirty |= DIRTY_CULL; return true;
    case GL_DEPTH_TEST:     c->depthTest = on; apply_depth(); return true;
    case GL_DITHER:         c->dither = on; apply_dither(); return true;
    case GL_FOG:            c->fog = on; apply_fog(); c->dirty |= DIRTY_TEXTURES; return true;
    case GL_POLYGON_OFFSET_FILL:  c->offsetFill = on; apply_polygon_offset(); return true;
    case GL_POLYGON_OFFSET_LINE:  c->offsetLine = on; apply_polygon_offset(); return true;
    case GL_POLYGON_OFFSET_POINT: c->offsetPoint = on; apply_polygon_offset(); return true;
    case GL_SCISSOR_TEST:   c->scissorTest = on; c->dirty |= DIRTY_SCISSOR; return true;
    case GL_STENCIL_TEST:   c->stencilTest = on; apply_stencil(); return true;
    case GL_STENCIL_TEST_TWO_SIDE_EXT: c->stencilTwoSide = on; apply_stencil(); return true;
    case GL_DEPTH_CLAMP_NV: c->depthClamp = on; apply_depth(); return true;
    // GL_ARB_imaging
    case GL_COLOR_TABLE: c->img.tableOn[0] = on; return true;
    case GL_POST_CONVOLUTION_COLOR_TABLE: c->img.tableOn[1] = on; return true;
    case GL_POST_COLOR_MATRIX_COLOR_TABLE: c->img.tableOn[2] = on; return true;
    case GL_CONVOLUTION_1D: c->img.convOn[0] = on; return true;
    case GL_CONVOLUTION_2D: c->img.convOn[1] = on; return true;
    case GL_SEPARABLE_2D: c->img.convOn[2] = on; return true;
    case GL_HISTOGRAM: c->img.histOn = on; return true;
    case GL_MINMAX: c->img.minmaxOn = on; return true;
    case GL_TEXTURE_1D:
    case GL_TEXTURE_2D:
    case GL_TEXTURE_3D:
    case GL_TEXTURE_CUBE_MAP:
    case GL_TEXTURE_RECTANGLE_ARB: {
        int ti = cap == GL_TEXTURE_1D ? TEX_1D : cap == GL_TEXTURE_2D ? TEX_2D
               : cap == GL_TEXTURE_3D ? TEX_3D : cap == GL_TEXTURE_RECTANGLE_ARB ? TEX_RECT : TEX_CUBE;
        c->unit[c->activeUnit].enabled[ti] = on;
        c->dirty |= DIRTY_TEXTURES;
        return true;
    }
    case GL_NORMALIZE:      c->normalize = on; c->dirty |= DIRTY_LIGHTING; return true;
    case GL_RESCALE_NORMAL: c->rescaleNormal = on; c->dirty |= DIRTY_LIGHTING; return true;
    case GL_LIGHTING:       c->lighting = on; c->dirty |= DIRTY_LIGHTING | DIRTY_TEXTURES; return true;
    case GL_COLOR_MATERIAL:
        c->colorMaterial = on;
        if (on)
            track_color_material(c->color);
        c->dirty |= DIRTY_LIGHTING;
        return true;
    case GL_LINE_SMOOTH:    c->lineSmooth = on; apply_smooth(); apply_point_line(); return true;
    case GL_POLYGON_SMOOTH: c->polygonSmooth = on; apply_smooth(); return true;
    case GL_POINT_SMOOTH:   c->pointSmooth = on; c->dirty |= DIRTY_TEXTURES; apply_point_line(); return true;
    case GL_LINE_STIPPLE:   c->lineStipple = on; return true;   // lines are cut on the CPU (gl_select.cpp)
    case GL_POLYGON_STIPPLE: c->polygonStipple = on; apply_polygon_stipple(); return true;
    case GL_MULTISAMPLE:    c->multisample = on; apply_multisample(); apply_point_line(); return true;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: c->sampleAlphaToCoverage = on; apply_multisample(); return true;
    case GL_SAMPLE_ALPHA_TO_ONE: c->sampleAlphaToOne = on; apply_multisample(); return true;
    case GL_SAMPLE_COVERAGE: c->sampleCoverage = on; apply_multisample(); return true;
    case GL_COLOR_SUM:      c->colorSum = on; c->dirty |= DIRTY_TEXTURES | DIRTY_LIGHTING; return true;
    case GL_REGISTER_COMBINERS_NV:
        c->regCombiners = on; c->dirty |= DIRTY_TEXTURES | DIRTY_LIGHTING; return true;
    case GL_PER_STAGE_CONSTANTS_NV: c->perStageConstants = on; c->dirty |= DIRTY_TEXTURES; return true;
    case GL_TEXTURE_SHADER_NV: c->textureShader = on; c->dirty |= DIRTY_TEXTURES; return true;
    case GL_VERTEX_BLEND_ARB: c->vertexBlend = on; c->dirty |= DIRTY_MODELVIEW | DIRTY_TEXTURES; return true;   // (palette texgen)
    case GL_VERTEX_WEIGHTING_EXT: c->vertexWeighting = on; c->dirty |= DIRTY_MODELVIEW; return true;
    case GL_MATRIX_PALETTE_ARB:
        c->matrixPalette = on;
        c->dirty |= DIRTY_MODELVIEW | DIRTY_TEXTURES;   // OBJECT_LINEAR texgen moves to the CPU (texgen_push_stage)
        send_current_attributes();            // the latched normal was a blended one
        return true;
    case GL_WEIGHT_SUM_UNITY_ARB: c->weightSumUnity = on; c->dirty |= DIRTY_MODELVIEW; return true;
    case GL_VERTEX_PROGRAM_ARB:
        c->vertexProgram = on; c->dirty |= DIRTY_TEXTURES | DIRTY_LIGHTING | DIRTY_VIEWPORT; return true;
    case GL_VERTEX_PROGRAM_POINT_SIZE_ARB: c->vpPointSize = on; return true;
    case GL_VERTEX_PROGRAM_TWO_SIDE_ARB: c->vpTwoSide = on; c->dirty |= DIRTY_LIGHTING; return true;
    case GL_POINT_SPRITE:   c->pointSprite = on; c->dirty |= DIRTY_TEXTURES; apply_point_line(); return true;
    case GL_SHARED_TEXTURE_PALETTE_EXT: c->sharedPaletteEnabled = on; c->dirty |= DIRTY_TEXTURES; return true;
    case GL_AUTO_NORMAL:    c->autoNormal = on; return true;
    // Client arrays through glEnable: not in the GL spec, but accepted by
    // compatibility drivers and used by applications (and piglit).
    case GL_VERTEX_ARRAY:   c->vertexArray.enabled = on; return true;
    case GL_NORMAL_ARRAY:   c->normalArray.enabled = on; return true;
    case GL_COLOR_ARRAY:    c->colorArray.enabled = on; return true;
    case GL_INDEX_ARRAY:    c->indexArray.enabled = on; return true;
    case GL_EDGE_FLAG_ARRAY: c->edgeFlagArray.enabled = on; return true;
    case GL_TEXTURE_COORD_ARRAY: c->texArray[c->clientActiveUnit].enabled = on; return true;
    case GL_SECONDARY_COLOR_ARRAY: c->secondaryColorArray.enabled = on; return true;
    case GL_FOG_COORDINATE_ARRAY: c->fogCoordArray.enabled = on; return true;
    }
    if (cap >= GL_LIGHT0 && cap <= GL_LIGHT7) {
        c->lightEnabled[cap - GL_LIGHT0] = on;
        c->dirty |= DIRTY_LIGHTING;
        return true;
    }
    if (cap >= GL_CLIP_PLANE0 && cap <= GL_CLIP_PLANE5) {
        c->clipPlane[cap - GL_CLIP_PLANE0] = on;
        c->dirty |= DIRTY_TEXTURES;
        return true;
    }
    if (cap >= GL_TEXTURE_GEN_S && cap <= GL_TEXTURE_GEN_Q) {
        c->unit[c->activeUnit].genEnabled[cap - GL_TEXTURE_GEN_S] = on;
        c->dirty |= DIRTY_TEXTURES;
        return true;
    }
    if ((cap >= GL_MAP1_COLOR_4 && cap <= GL_MAP1_VERTEX_4) ||
        (cap >= GL_MAP2_COLOR_4 && cap <= GL_MAP2_VERTEX_4) ||
        (cap >= GL_MAP1_VERTEX_ATTRIB0_4_NV && cap <= GL_MAP2_VERTEX_ATTRIB15_4_NV))
        return eval_set_enable(cap, on);
    return false;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glEnable(GLenum cap)
{
    CHECK_NOT_IN_BEGIN();
    if (!set_cap(cap, true))
        set_error(GL_INVALID_ENUM);
}

void APIENTRY glDisable(GLenum cap)
{
    CHECK_NOT_IN_BEGIN();
    if (!set_cap(cap, false))
        set_error(GL_INVALID_ENUM);
}

GLboolean APIENTRY glIsEnabled(GLenum cap)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    switch (cap) {
    case GL_ALPHA_TEST:     return c->alphaTest;
    case GL_BLEND:          return c->blend;
    case GL_COLOR_LOGIC_OP: return c->logicOpEnabled;
    case GL_CULL_FACE:      return c->cullEnabled;
    case GL_DEPTH_TEST:     return c->depthTest;
    case GL_DITHER:         return c->dither;
    case GL_FOG:            return c->fog;
    case GL_POLYGON_OFFSET_FILL:  return c->offsetFill;
    case GL_POLYGON_OFFSET_LINE:  return c->offsetLine;
    case GL_POLYGON_OFFSET_POINT: return c->offsetPoint;
    case GL_SCISSOR_TEST:   return c->scissorTest;
    case GL_STENCIL_TEST:   return c->stencilTest;
    case GL_STENCIL_TEST_TWO_SIDE_EXT: return c->stencilTwoSide;
    case GL_DEPTH_CLAMP_NV: return c->depthClamp;
    case GL_COLOR_TABLE: return c->img.tableOn[0];
    case GL_POST_CONVOLUTION_COLOR_TABLE: return c->img.tableOn[1];
    case GL_POST_COLOR_MATRIX_COLOR_TABLE: return c->img.tableOn[2];
    case GL_CONVOLUTION_1D: return c->img.convOn[0];
    case GL_CONVOLUTION_2D: return c->img.convOn[1];
    case GL_SEPARABLE_2D: return c->img.convOn[2];
    case GL_HISTOGRAM: return c->img.histOn;
    case GL_MINMAX: return c->img.minmaxOn;
    case GL_TEXTURE_1D:     return c->unit[c->activeUnit].enabled[TEX_1D];
    case GL_TEXTURE_2D:     return c->unit[c->activeUnit].enabled[TEX_2D];
    case GL_TEXTURE_3D:     return c->unit[c->activeUnit].enabled[TEX_3D];
    case GL_TEXTURE_CUBE_MAP: return c->unit[c->activeUnit].enabled[TEX_CUBE];
    case GL_TEXTURE_RECTANGLE_ARB: return c->unit[c->activeUnit].enabled[TEX_RECT];
    case GL_MULTISAMPLE:    return c->multisample;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: return c->sampleAlphaToCoverage;
    case GL_SAMPLE_ALPHA_TO_ONE: return c->sampleAlphaToOne;
    case GL_SAMPLE_COVERAGE: return c->sampleCoverage;
    case GL_COLOR_SUM:      return c->colorSum;
    case GL_REGISTER_COMBINERS_NV: return c->regCombiners;
    case GL_PER_STAGE_CONSTANTS_NV: return c->perStageConstants;
    case GL_TEXTURE_SHADER_NV: return c->textureShader;
    case GL_VERTEX_BLEND_ARB: return c->vertexBlend;
    case GL_VERTEX_WEIGHTING_EXT: return c->vertexWeighting;
    case GL_MATRIX_PALETTE_ARB: return c->matrixPalette;
    case GL_WEIGHT_SUM_UNITY_ARB: return c->weightSumUnity;
    case GL_VERTEX_PROGRAM_ARB: return c->vertexProgram;
    case GL_VERTEX_PROGRAM_POINT_SIZE_ARB: return c->vpPointSize;
    case GL_VERTEX_PROGRAM_TWO_SIDE_ARB: return c->vpTwoSide;
    case GL_POINT_SPRITE:   return c->pointSprite;
    case GL_SHARED_TEXTURE_PALETTE_EXT: return c->sharedPaletteEnabled;
    case GL_SECONDARY_COLOR_ARRAY: return c->secondaryColorArray.enabled;
    case GL_FOG_COORDINATE_ARRAY: return c->fogCoordArray.enabled;
    case GL_NORMALIZE:      return c->normalize;
    case GL_RESCALE_NORMAL: return c->rescaleNormal;
    case GL_LIGHTING:       return c->lighting;
    case GL_COLOR_MATERIAL: return c->colorMaterial;
    case GL_LINE_SMOOTH:    return c->lineSmooth;
    case GL_POINT_SMOOTH:   return c->pointSmooth;
    case GL_POLYGON_SMOOTH: return c->polygonSmooth;
    case GL_LINE_STIPPLE:   return c->lineStipple;
    case GL_POLYGON_STIPPLE: return c->polygonStipple;
    case GL_AUTO_NORMAL:    return c->autoNormal;
    case GL_VERTEX_ARRAY:   return c->vertexArray.enabled;
    case GL_NORMAL_ARRAY:   return c->normalArray.enabled;
    case GL_COLOR_ARRAY:    return c->colorArray.enabled;
    case GL_TEXTURE_COORD_ARRAY: return c->texArray[c->clientActiveUnit].enabled;
    case GL_INDEX_ARRAY:    return c->indexArray.enabled;
    case GL_EDGE_FLAG_ARRAY: return c->edgeFlagArray.enabled;
    }
    if (cap >= GL_LIGHT0 && cap <= GL_LIGHT7)
        return c->lightEnabled[cap - GL_LIGHT0];
    if (cap >= GL_CLIP_PLANE0 && cap <= GL_CLIP_PLANE5)
        return c->clipPlane[cap - GL_CLIP_PLANE0];
    if (cap >= GL_TEXTURE_GEN_S && cap <= GL_TEXTURE_GEN_Q)
        return c->unit[c->activeUnit].genEnabled[cap - GL_TEXTURE_GEN_S];
    if ((cap >= GL_MAP1_COLOR_4 && cap <= GL_MAP1_VERTEX_4) ||
        (cap >= GL_MAP2_COLOR_4 && cap <= GL_MAP2_VERTEX_4) ||
        (cap >= GL_MAP1_VERTEX_ATTRIB0_4_NV && cap <= GL_MAP2_VERTEX_ATTRIB15_4_NV))
        return eval_is_enabled(cap) ? GL_TRUE : GL_FALSE;
    set_error(GL_INVALID_ENUM);
    return GL_FALSE;
}

void APIENTRY glBlendFunc(GLenum sfactor, GLenum dfactor)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_blend_src(sfactor) || !valid_blend_dst(dfactor))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->blendSrc = g_ctx->blendSrcAlpha = sfactor;
    g_ctx->blendDst = g_ctx->blendDstAlpha = dfactor;
    apply_blend();
}

void APIENTRY glBlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_blend_src(srcRGB) || !valid_blend_dst(dstRGB) ||
        !valid_blend_src(srcAlpha) || !valid_blend_dst(dstAlpha))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->blendSrc = srcRGB;
    g_ctx->blendDst = dstRGB;
    g_ctx->blendSrcAlpha = srcAlpha;
    g_ctx->blendDstAlpha = dstAlpha;
    apply_blend();
}

void APIENTRY glBlendEquation(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_blend_equation(mode))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->blendEquation = g_ctx->blendEquationAlpha = mode;
    apply_blend();
}

// GL_EXT_blend_equation_separate (core in GL 2.0): drawn in two passes,
// see blend_pass.
void APIENTRY glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_blend_equation(modeRGB) || !valid_blend_equation(modeAlpha))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->blendEquation = modeRGB;
    g_ctx->blendEquationAlpha = modeAlpha;
    apply_blend();
}

void APIENTRY glBlendEquationSeparateEXT(GLenum modeRGB, GLenum modeAlpha)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_blend_equation(modeRGB) || !valid_blend_equation(modeAlpha))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->blendEquation = modeRGB;
    g_ctx->blendEquationAlpha = modeAlpha;
    apply_blend();
}

void APIENTRY glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    c->blendColor[0] = clampf(r, 0, 1);
    c->blendColor[1] = clampf(g, 0, 1);
    c->blendColor[2] = clampf(b, 0, 1);
    c->blendColor[3] = clampf(a, 0, 1);
    apply_blend();
}

void APIENTRY glSampleCoverage(GLclampf value, GLboolean invert)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->sampleCoverageValue = clampf(value, 0, 1);
    g_ctx->sampleCoverageInvert = invert != GL_FALSE;
    apply_multisample();
}

void APIENTRY glPolygonStipple(const GLubyte *mask)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    // Unpacked like a 32x32 bitmap with the pixel store state, then kept in
    // GL's own layout (row 0 at the bottom, MSB first).
    PixelStore ps = unpack_store();
    for (int y = 0; y < 32; y++) {
        int bit;
        const uint8_t *row = pixel_row(mask, 32, y, GL_COLOR_INDEX, GL_BITMAP, ps, &bit);
        GLubyte *out = c->polygonStippleMask + y * 4;
        memset(out, 0, 4);
        for (int x = 0; x < 32; x++) {
            int b = bit + x;
            uint8_t byte = row[b >> 3];
            bool on = ps.lsbFirst ? (byte >> (b & 7)) & 1 : (byte >> (7 - (b & 7))) & 1;
            if (on)
                out[x >> 3] |= (GLubyte)(0x80u >> (x & 7));
        }
    }
    apply_polygon_stipple();
}

void APIENTRY glGetPolygonStipple(GLubyte *mask)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    PixelStore ps = pack_store();
    for (int y = 0; y < 32; y++) {
        int bit;
        uint8_t *row = (uint8_t *)pixel_row(mask, 32, y, GL_COLOR_INDEX, GL_BITMAP, ps, &bit);
        const GLubyte *in = c->polygonStippleMask + y * 4;
        for (int x = 0; x < 32; x++) {
            int b = bit + x;
            uint8_t m = ps.lsbFirst ? (uint8_t)(1u << (b & 7)) : (uint8_t)(0x80u >> (b & 7));
            if (in[x >> 3] & (0x80u >> (x & 7)))
                row[b >> 3] |= m;
            else
                row[b >> 3] &= (uint8_t)~m;
        }
    }
}

void APIENTRY glAlphaFunc(GLenum func, GLclampf ref)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_cmp(func))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->alphaFunc = func;
    g_ctx->alphaRef = clampf(ref, 0.0f, 1.0f);
    apply_alpha_test();
}

void APIENTRY glDepthFunc(GLenum func)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_cmp(func))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->depthFunc = func;
    apply_depth();
}

void APIENTRY glDepthMask(GLboolean flag)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->depthWrite = flag != GL_FALSE;
    apply_depth();
}

void APIENTRY glDepthRange(GLclampd zNear, GLclampd zFar)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->depthNear = clampf((float)zNear, 0.0f, 1.0f);
    g_ctx->depthFar = clampf((float)zFar, 0.0f, 1.0f);
    g_ctx->dirty |= DIRTY_VIEWPORT;
}

void APIENTRY glStencilFunc(GLenum func, GLint ref, GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_cmp(func))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    if (c->activeStencilFace == GL_BACK) {
        c->stencilBackExt.func = func;
        c->stencilBackExt.ref = ref;
        c->stencilBackExt.valueMask = mask;
    } else {
        c->stencilFunc = c->stencilBack.func = func;
        c->stencilRef = c->stencilBack.ref = ref;
        c->stencilValueMask = c->stencilBack.valueMask = mask;
    }
    apply_stencil();
}

void APIENTRY glStencilMask(GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    if (g_ctx->activeStencilFace == GL_BACK)
        g_ctx->stencilBackExt.writeMask = mask;
    else
        g_ctx->stencilWriteMask = g_ctx->stencilBack.writeMask = mask;
    apply_stencil();
}

void APIENTRY glStencilOp(GLenum fail, GLenum zfail, GLenum zpass)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_stencil_op(fail) || !valid_stencil_op(zfail) || !valid_stencil_op(zpass))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    if (c->activeStencilFace == GL_BACK) {
        c->stencilBackExt.fail = fail;
        c->stencilBackExt.zfail = zfail;
        c->stencilBackExt.zpass = zpass;
    } else {
        c->stencilFail = c->stencilBack.fail = fail;
        c->stencilZFail = c->stencilBack.zfail = zfail;
        c->stencilZPass = c->stencilBack.zpass = zpass;
    }
    apply_stencil();
}

// GL_ATI_separate_stencil
void APIENTRY glStencilOpSeparateATI(GLenum face, GLenum fail, GLenum zfail, GLenum zpass)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!valid_stencil_op(fail) || !valid_stencil_op(zfail) || !valid_stencil_op(zpass))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    if (face != GL_BACK) {
        c->stencilFail = fail;
        c->stencilZFail = zfail;
        c->stencilZPass = zpass;
    }
    if (face != GL_FRONT) {
        c->stencilBack.fail = fail;
        c->stencilBack.zfail = zfail;
        c->stencilBack.zpass = zpass;
    }
    apply_stencil();
}

void APIENTRY glStencilFuncSeparateATI(GLenum frontfunc, GLenum backfunc, GLint ref, GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    if (!valid_cmp(frontfunc) || !valid_cmp(backfunc))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    c->stencilFunc = frontfunc;
    c->stencilBack.func = backfunc;
    c->stencilRef = c->stencilBack.ref = ref;
    c->stencilValueMask = c->stencilBack.valueMask = mask;
    apply_stencil();
}

// GL 2.0's separate stencil (the same state as GL_ATI_separate_stencil's,
// with a reference value and masks per face), for code written against
// GL 2.0 that uses nothing else of it.
void APIENTRY glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!valid_cmp(func))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    if (face != GL_BACK) {
        c->stencilFunc = func;
        c->stencilRef = ref;
        c->stencilValueMask = mask;
    }
    if (face != GL_FRONT) {
        c->stencilBack.func = func;
        c->stencilBack.ref = ref;
        c->stencilBack.valueMask = mask;
    }
    apply_stencil();
}

void APIENTRY glStencilOpSeparate(GLenum face, GLenum fail, GLenum zfail, GLenum zpass)
{
    glStencilOpSeparateATI(face, fail, zfail, zpass);
}

void APIENTRY glStencilMaskSeparate(GLenum face, GLuint mask)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    if (face != GL_BACK)
        c->stencilWriteMask = mask;
    if (face != GL_FRONT)
        c->stencilBack.writeMask = mask;
    apply_stencil();
}

// GL_EXT_stencil_two_side: which face glStencilFunc/Op/Mask set and the
// stencil queries return.
void APIENTRY glActiveStencilFaceEXT(GLenum face)
{
    CHECK_NOT_IN_BEGIN();
    if (face != GL_FRONT && face != GL_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->activeStencilFace = face;
}

void APIENTRY glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->colorMask[0] = r != GL_FALSE;
    g_ctx->colorMask[1] = g != GL_FALSE;
    g_ctx->colorMask[2] = b != GL_FALSE;
    g_ctx->colorMask[3] = a != GL_FALSE;
    apply_color_mask();
}

void APIENTRY glCullFace(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->cullMode = mode;
    g_ctx->dirty |= DIRTY_CULL;
}

void APIENTRY glFrontFace(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_CW && mode != GL_CCW)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->frontFace = mode;
    g_ctx->dirty |= DIRTY_CULL;
}

void APIENTRY glPolygonMode(GLenum face, GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_POINT && mode != GL_LINE && mode != GL_FILL)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    switch (face) {
    case GL_FRONT: g_ctx->polyModeFront = mode; break;
    case GL_BACK:  g_ctx->polyModeBack = mode; break;
    case GL_FRONT_AND_BACK: g_ctx->polyModeFront = g_ctx->polyModeBack = mode; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    apply_polygon_mode();
}

void APIENTRY glPolygonOffset(GLfloat factor, GLfloat units)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->offsetFactor = factor;
    g_ctx->offsetUnits = units;
    apply_polygon_offset();
}

void APIENTRY glShadeModel(GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_FLAT && mode != GL_SMOOTH)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->shadeModel = mode;
    apply_shade_model();
}

void APIENTRY glLineWidth(GLfloat width)
{
    CHECK_NOT_IN_BEGIN();
    if (width <= 0.0f)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->lineWidth = width;
    apply_point_line();
}

void APIENTRY glPointSize(GLfloat size)
{
    CHECK_NOT_IN_BEGIN();
    if (size <= 0.0f)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->pointSize = size;
    apply_point_line();
}

static void point_parameter(GLenum pname, const GLfloat *p)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    switch (pname) {
    case GL_POINT_SIZE_MIN:
        if (p[0] < 0.0f) GL_ERROR_RETURN(GL_INVALID_VALUE);
        c->pointSizeMin = p[0];
        break;
    case GL_POINT_SIZE_MAX:
        if (p[0] < 0.0f) GL_ERROR_RETURN(GL_INVALID_VALUE);
        c->pointSizeMax = p[0];
        break;
    case GL_POINT_FADE_THRESHOLD_SIZE:
        if (p[0] < 0.0f) GL_ERROR_RETURN(GL_INVALID_VALUE);
        c->pointFadeThreshold = p[0];
        break;
    case GL_POINT_DISTANCE_ATTENUATION:
        memcpy(c->pointAttenuation, p, sizeof(c->pointAttenuation));
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    apply_point_line();
}

void APIENTRY glPointParameterf(GLenum pname, GLfloat param)
{
    if (pname == GL_POINT_DISTANCE_ATTENUATION)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    point_parameter(pname, &param);
}

void APIENTRY glPointParameterfv(GLenum pname, const GLfloat *params) { point_parameter(pname, params); }

void APIENTRY glPointParameteri(GLenum pname, GLint param)
{
    if (pname == GL_POINT_DISTANCE_ATTENUATION)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f = (GLfloat)param;
    point_parameter(pname, &f);
}

void APIENTRY glPointParameteriv(GLenum pname, const GLint *params)
{
    GLfloat f[3] = { (GLfloat)params[0], 0.0f, 0.0f };
    if (pname == GL_POINT_DISTANCE_ATTENUATION) {
        f[1] = (GLfloat)params[1];
        f[2] = (GLfloat)params[2];
    }
    point_parameter(pname, f);
}

void APIENTRY glPointParameterfARB(GLenum pname, GLfloat param) { glPointParameterf(pname, param); }
void APIENTRY glPointParameterfvARB(GLenum pname, const GLfloat *params) { glPointParameterfv(pname, params); }
void APIENTRY glPointParameterfEXT(GLenum pname, GLfloat param) { glPointParameterf(pname, param); }
void APIENTRY glPointParameterfvEXT(GLenum pname, const GLfloat *params) { glPointParameterfv(pname, params); }

void APIENTRY glLogicOp(GLenum opcode)
{
    CHECK_NOT_IN_BEGIN();
    if (opcode < GL_CLEAR || opcode > GL_SET)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->logicOp = opcode;
    apply_logic_op();
}

static void fogv(GLenum pname, const GLfloat *p)
{
    Context *c = g_ctx;
    switch (pname) {
    case GL_FOG_MODE: {
        GLenum m = (GLenum)p[0];
        if (m != GL_LINEAR && m != GL_EXP && m != GL_EXP2)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        c->fogMode = m;
        break;
    }
    case GL_FOG_DENSITY:
        if (p[0] < 0.0f)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        c->fogDensity = p[0];
        break;
    case GL_FOG_START: c->fogStart = p[0]; break;
    case GL_FOG_END:   c->fogEnd = p[0]; break;
    case GL_FOG_COLOR:
        for (int i = 0; i < 4; i++)
            c->fogColor[i] = clampf(p[i], 0.0f, 1.0f);
        break;
    case GL_FOG_INDEX:
        return;
    case GL_FOG_COORDINATE_SOURCE: {
        GLenum m = (GLenum)p[0];
        if (m != GL_FOG_COORDINATE && m != GL_FRAGMENT_DEPTH)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        c->fogCoordSource = m;
        break;
    }
    case GL_FOG_DISTANCE_MODE_NV: {
        GLenum m = (GLenum)p[0];
        if (m != GL_EYE_RADIAL_NV && m != GL_EYE_PLANE && m != GL_EYE_PLANE_ABSOLUTE_NV)
            GL_ERROR_RETURN(GL_INVALID_ENUM);
        c->fogDistanceMode = m;
        break;
    }
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    apply_fog();
}

void APIENTRY glFogf(GLenum pname, GLfloat param)
{
    CHECK_NOT_IN_BEGIN();
    if (pname == GL_FOG_COLOR)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    fogv(pname, &param);
}

void APIENTRY glFogi(GLenum pname, GLint param)
{
    CHECK_NOT_IN_BEGIN();
    if (pname == GL_FOG_COLOR)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f = (GLfloat)param;
    fogv(pname, &f);
}

void APIENTRY glFogfv(GLenum pname, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    fogv(pname, params);
}

void APIENTRY glFogiv(GLenum pname, const GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat f[4];
    if (pname == GL_FOG_COLOR) {
        for (int i = 0; i < 4; i++)   // integer colours map [-2^31, 2^31-1] to [-1, 1]
            f[i] = (GLfloat)((2.0 * params[i] + 1.0) / 4294967295.0);
    } else {
        f[0] = (GLfloat)params[0];
    }
    fogv(pname, f);
}

void APIENTRY glHint(GLenum target, GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (mode != GL_DONT_CARE && mode != GL_FASTEST && mode != GL_NICEST)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    switch (target) {
    case GL_PERSPECTIVE_CORRECTION_HINT: c->hintPerspective = mode; break;
    case GL_POINT_SMOOTH_HINT:   c->hintPointSmooth = mode; break;
    case GL_LINE_SMOOTH_HINT:    c->hintLineSmooth = mode; break;
    case GL_POLYGON_SMOOTH_HINT: c->hintPolygonSmooth = mode; break;
    case GL_FOG_HINT:            c->hintFog = mode; break;
    case GL_GENERATE_MIPMAP_HINT: c->hintGenerateMipmap = mode; break;
    case GL_MULTISAMPLE_FILTER_HINT_NV:
        // GL_NV_multisample_filter_hint: the filter that resolves the
        // multisampled back buffer at each swap (D3DRS_SWAPFILTER): NICEST
        // is the NV2A's quincunx (2 samples) or 3x3 gaussian (4 samples)
        // kernel, which also reads neighbouring pixels' samples; otherwise
        // a box filter of the pixel's own samples.
        c->hintMultisampleFilter = mode;
        if (c->samples > 1)
            D3DDevice_SetRenderState(D3DRS_SWAPFILTER, mode != GL_NICEST ? D3DTEXF_LINEAR
                                     : c->samples == 2 ? D3DTEXF_QUINCUNX : D3DTEXF_GAUSSIANCUBIC);
        break;
    case GL_TEXTURE_COMPRESSION_HINT: c->hintTextureCompression = mode; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    CHECK_NOT_IN_BEGIN();
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    c->viewport[0] = x;
    c->viewport[1] = y;
    c->viewport[2] = width > 4096 ? 4096 : width;
    c->viewport[3] = height > 4096 ? 4096 : height;
    c->dirty |= DIRTY_VIEWPORT;
    if (c->pointAttenuation[0] != 1.0f || c->pointAttenuation[1] != 0.0f || c->pointAttenuation[2] != 0.0f)
        apply_point_line();          // attenuation is scaled by the viewport height
}

void APIENTRY glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
    CHECK_NOT_IN_BEGIN();
    if (width < 0 || height < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    c->scissor[0] = x;
    c->scissor[1] = y;
    c->scissor[2] = width;
    c->scissor[3] = height;
    c->dirty |= DIRTY_SCISSOR;
}

void APIENTRY glListBase(GLuint base)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->listBase = base;
}

void APIENTRY glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    c->clearColor[0] = clampf(r, 0, 1);
    c->clearColor[1] = clampf(g, 0, 1);
    c->clearColor[2] = clampf(b, 0, 1);
    c->clearColor[3] = clampf(a, 0, 1);
}

void APIENTRY glClearDepth(GLclampd depth)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->clearDepth = clampf((float)depth, 0.0f, 1.0f);
}

void APIENTRY glClearStencil(GLint s)
{
    CHECK_NOT_IN_BEGIN();
    g_ctx->clearStencil = s;
}

void APIENTRY glClear(GLbitfield mask)
{
    XGL_PROF(PROF_CLEAR);
    CHECK_NOT_IN_BEGIN();
    if (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT |
                 GL_ACCUM_BUFFER_BIT))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    if (c->fboIncomplete)
        GL_ERROR_RETURN(GL_INVALID_FRAMEBUFFER_OPERATION_EXT);

    DWORD flags = 0;
    if (mask & GL_COLOR_BUFFER_BIT) {
        if (c->colorMask[0]) flags |= D3DCLEAR_TARGET_R;
        if (c->colorMask[1]) flags |= D3DCLEAR_TARGET_G;
        if (c->colorMask[2]) flags |= D3DCLEAR_TARGET_B;
        if (c->colorMask[3]) flags |= D3DCLEAR_TARGET_A;
    }
    if ((mask & GL_DEPTH_BUFFER_BIT) && c->depthWrite && c->depthBits)
        flags |= D3DCLEAR_ZBUFFER;
    // The stencil write mask applies to clears; D3D clears all 8 bits, so a
    // partial mask is cleared through the CPU instead.
    bool stencilPartial = false;
    if ((mask & GL_STENCIL_BUFFER_BIT) && c->stencilBits && (c->stencilWriteMask & 0xFF)) {
        if ((c->stencilWriteMask & 0xFF) == 0xFF)
            flags |= D3DCLEAR_STENCIL;
        else
            stencilPartial = true;
    }
    if ((mask & GL_ACCUM_BUFFER_BIT) && !c->fbo)   // framebuffer objects have no accumulation buffer
        accum_clear();
    if (!flags && !stencilPartial)
        return;

    // GL clears the scissor box when the scissor test is on, otherwise the
    // whole surface (not the viewport).
    int x0 = 0, y0 = 0, x1 = c->width, y1 = c->height;
    if (c->scissorTest) {
        x0 = c->scissor[0]; y0 = c->scissor[1];
        x1 = x0 + c->scissor[2]; y1 = y0 + c->scissor[3];
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > c->width) x1 = c->width;
        if (y1 > c->height) y1 = c->height;
        if (x1 <= x0 || y1 <= y0)
            return;
    }
    if (stencilPartial)
        clear_rect_cpu(x0, y0, x1 - x0, y1 - y0, D3DCLEAR_STENCIL, c->stencilWriteMask);
    if (!flags)
        return;
    // The NV2A clears a swizzled surface only whole: a smaller rectangle of
    // a framebuffer object's swizzled pair is cleared on the CPU.
    GLsizei sw = c->width, sh = c->height;
    if (fbo_swizzled()) {
        if (x0 > 0 || y0 > 0 || x1 < c->width || y1 < c->height) {
            clear_rect_cpu(x0, y0, x1 - x0, y1 - y0, flags, 0xFFu);
            return;
        }
        // The whole image: the whole surface (a padded image's surface is
        // larger, and only a whole swizzled surface can be cleared).
        fbo_surface_size(&sw, &sh);
        x1 = sw;
        y1 = sh;
    }
    D3DRECT r;
    r.x1 = x0;
    r.x2 = x1;
    r.y1 = surf_top(y0, y1 - y0);
    r.y2 = r.y1 + (y1 - y0);
    fbo_mark_drawn();

    // D3D clips clears to the viewport; GL does not.
    D3DVIEWPORT8 full = { 0, 0, (DWORD)sw, (DWORD)sh, 0.0f, 1.0f };
    D3DDevice_SetViewport(&full);
    c->dirty |= DIRTY_VIEWPORT;

    DWORD stencil = (DWORD)(c->clearStencil & 0xFF);
    D3DDevice_Clear(1, &r, flags, pack_color(c->clearColor), c->clearDepth, stencil);
}

} // extern "C"
