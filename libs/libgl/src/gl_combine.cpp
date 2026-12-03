/*
 * libgl: the fragment pipeline as NV2A register combiners.
 *
 * GL's texture environment (REPLACE/MODULATE/DECAL/BLEND/ADD and the GL 1.3
 * COMBINE functions), the colour sum (separate specular) and fog become one
 * NV2A combiner program -- an Xbox pixel shader definition, which is the raw
 * register-combiner setup. D3D's fixed-function texture stages cannot express
 * all of GL (per-unit constant colours, COMBINE's operands and scales, DOT3,
 * specular-before-texture), the combiners can: each GL texture unit is one
 * general combiner stage with its own C0 (GL_TEXTURE_ENV_COLOR), and the
 * final combiner is exactly GL's "add secondary colour, then fog".
 *
 * Programs are cached by their definition. The texture shader stages
 * (PSTextureModes) select 2D/3D/cube sampling per stage and implement user
 * clip planes (CLIPPLANE mode, see gl_texture.cpp).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

// Register/mapping shorthands.
static const DWORD ZERO = PS_REGISTER_ZERO;
static const DWORD ONE = PS_REGISTER_ZERO | PS_INPUTMAPPING_UNSIGNED_INVERT;
static const DWORD NEG_ONE = PS_REGISTER_ZERO | PS_INPUTMAPPING_EXPAND_NORMAL;
static const DWORD ALPHA = PS_CHANNEL_ALPHA;
static const DWORD INV = PS_INPUTMAPPING_UNSIGNED_INVERT;

// An operand: register | channel | mapping.
struct Arg {
    DWORD reg;       // PS_REGISTER_*
    bool alpha;      // read the alpha channel (replicated for RGB)
    bool invert;     // 1 - x
};

static DWORD enc(const Arg &a)
{
    return a.reg | (a.alpha ? ALPHA : 0) | (a.invert ? INV : PS_INPUTMAPPING_UNSIGNED_IDENTITY);
}

// For alpha inputs, the "RGB" channel means blue; GL's alpha operands are
// always alpha.
static DWORD enc_alpha(const Arg &a)
{
    Arg b = a;
    b.alpha = true;
    return enc(b);
}

struct Stage {
    DWORD inputs;    // A, B, C, D
    DWORD outputs;   // AB, CD, SUM regs and flags
};

static DWORD s_primary = PS_REGISTER_V0;   // GL's primary colour for this program
static int s_pointCoverage = -1;           // stage whose alpha scales R0.a (round points)

void combine_point_coverage(int stage)
{
    s_pointCoverage = stage;
}

// One portion (RGB or alpha) of a general combiner computing a GL function.
// fn: GL_REPLACE, GL_MODULATE, GL_ADD, GL_ADD_SIGNED, GL_INTERPOLATE,
// GL_SUBTRACT, GL_DOT3_RGB(A). Result goes to R0.
static Stage portion(GLenum fn, const Arg *a, int scale, bool alphaPortion)
{
    DWORD (*e)(const Arg &) = alphaPortion ? enc_alpha : enc;
    DWORD A = ZERO, B = ZERO, C = ZERO, D = ZERO;
    DWORD outFlags = 0;
    DWORD ab = PS_REGISTER_DISCARD, cd = PS_REGISTER_DISCARD, sum = PS_REGISTER_R0;

    switch (fn) {
    case GL_REPLACE:
        A = e(a[0]); B = ONE;
        break;
    case GL_MODULATE:
        A = e(a[0]); B = e(a[1]);
        break;
    case GL_ADD:
        A = e(a[0]); B = ONE; C = e(a[1]); D = ONE;
        break;
    case GL_ADD_SIGNED:
        A = e(a[0]); B = ONE; C = e(a[1]); D = ONE;
        if (scale == 4) {
            // The output mappings have no bias with x4: the -0.5 comes from
            // a1's input mapping instead, (a0 + (a1 - 0.5)) * 4.
            C = a[1].reg | (a[1].alpha || alphaPortion ? ALPHA : 0) |
                (a[1].invert ? PS_INPUTMAPPING_HALFBIAS_NEGATE : PS_INPUTMAPPING_HALFBIAS_NORMAL);
        } else {
            outFlags |= PS_COMBINEROUTPUT_BIAS;
        }
        break;
    case GL_INTERPOLATE: {
        // a0*a2 + a1*(1-a2)
        Arg w = a[2];
        A = e(a[0]); B = e(w);
        w.invert = !w.invert;
        C = e(a[1]); D = e(w);
        break;
    }
    case GL_SUBTRACT:
        A = e(a[0]); B = ONE; C = e(a[1]); D = NEG_ONE;
        break;
    case GL_DOT3_RGB:
    case GL_DOT3_RGBA: {
        // 4 * sum((a0 - 0.5) * (a1 - 0.5)) == dot(2*a0 - 1, 2*a1 - 1).
        DWORD m0 = a[0].invert ? PS_INPUTMAPPING_EXPAND_NEGATE : PS_INPUTMAPPING_EXPAND_NORMAL;
        DWORD m1 = a[1].invert ? PS_INPUTMAPPING_EXPAND_NEGATE : PS_INPUTMAPPING_EXPAND_NORMAL;
        A = a[0].reg | (a[0].alpha ? ALPHA : 0) | m0;
        B = a[1].reg | (a[1].alpha ? ALPHA : 0) | m1;
        ab = PS_REGISTER_R0;
        sum = PS_REGISTER_DISCARD;
        outFlags |= PS_COMBINEROUTPUT_AB_DOT_PRODUCT;
        if (fn == GL_DOT3_RGBA)
            outFlags |= PS_COMBINEROUTPUT_AB_BLUE_TO_ALPHA;
        break;
    }
    }

    // Output mapping (bits 3..5): identity, bias, x2, (x-0.5)*2, x4.
    bool bias = (outFlags & PS_COMBINEROUTPUT_BIAS) != 0;
    outFlags &= ~(DWORD)0x38;
    if (scale == 2)
        outFlags |= bias ? PS_COMBINEROUTPUT_SHIFTLEFT_1_BIAS : PS_COMBINEROUTPUT_SHIFTLEFT_1;
    else if (scale == 4)
        outFlags |= PS_COMBINEROUTPUT_SHIFTLEFT_2;   // ADD_SIGNED x4: biased on the input (above)
    else if (bias)
        outFlags |= PS_COMBINEROUTPUT_BIAS;

    Stage s;
    s.inputs = PS_COMBINERINPUTS(A, B, C, D);
    s.outputs = PS_COMBINEROUTPUTS(ab, cd, sum, outFlags);
    return s;
}

// GL 1.1-1.3 texture environment for one unit, as RGB and alpha portions.
// Cf = previous, Ct = this unit's texture, Cc = C0 (env colour).
static void unit_combiner(const TexUnit &tu, GLenum base, DWORD tex, DWORD prev,
                          Stage &rgb, Stage &alpha)
{
    Arg Cf = { prev, false, false }, Ct = { tex, false, false }, Cc = { PS_REGISTER_C0, false, false };
    Arg Af = { prev, true, false }, At = { tex, true, false }, Ac = { PS_REGISTER_C0, true, false };
    bool texColor = base != GL_ALPHA;
    bool texAlpha = base == GL_ALPHA || base == GL_LUMINANCE_ALPHA || base == GL_INTENSITY ||
                    base == GL_RGBA;

    if (tu.envMode == GL_COMBINE || tu.envMode == GL_COMBINE4_NV) {
        const bool four = tu.envMode == GL_COMBINE4_NV;
        Arg ra[4], aa[4];
        bool disabledRef = false;         // ARB_texture_env_crossbar: a disabled unit referenced
        for (int i = 0; i < (four ? 4 : 3); i++) {
            auto source = [&](GLenum src, bool alphaChan, GLenum operand) {
                Arg x = { prev, alphaChan, false };
                switch (src) {
                case GL_TEXTURE:       x.reg = tex; break;
                case GL_CONSTANT:      x.reg = PS_REGISTER_C0; break;
                case GL_PRIMARY_COLOR: x.reg = s_primary; break;
                case GL_PREVIOUS:      x.reg = prev; break;
                case GL_ZERO:          x.reg = ZERO; break;
                default:
                    if (src >= GL_TEXTURE0 && src < GL_TEXTURE0 + kMaxUnits) {
                        int st = g_ctx->stageOfUnit[src - GL_TEXTURE0];
                        x.reg = st >= 0 ? PS_REGISTER_T0 + st : ZERO;
                        if (st < 0)
                            disabledRef = true;
                    }
                    break;
                }
                if (operand == GL_SRC_ALPHA || operand == GL_ONE_MINUS_SRC_ALPHA)
                    x.alpha = true;
                if (operand == GL_ONE_MINUS_SRC_COLOR || operand == GL_ONE_MINUS_SRC_ALPHA)
                    x.invert = true;
                return x;
            };
            ra[i] = source(tu.combineSrcRGB[i], false, tu.combineOpRGB[i]);
            aa[i] = source(tu.combineSrcAlpha[i], true, tu.combineOpAlpha[i]);
        }
        if (disabledRef) {
            // "as if texture blending is disabled for the given texture unit":
            // the previous colour and alpha go through.
            rgb = portion(GL_REPLACE, &Cf, 1, false);
            alpha = portion(GL_REPLACE, &Af, 1, true);
            return;
        }
        if (four) {
            // GL_NV_texture_env_combine4: a0*a1 + a2*a3 (- 0.5 for ADD_SIGNED),
            // one general combiner exactly.
            GLenum fr = tu.combineRGB == GL_ADD_SIGNED ? GL_ADD_SIGNED : GL_ADD;
            GLenum fa = tu.combineAlpha == GL_ADD_SIGNED ? GL_ADD_SIGNED : GL_ADD;
            rgb = portion(fr, ra, tu.rgbScale, false);
            rgb.inputs = PS_COMBINERINPUTS(enc(ra[0]), enc(ra[1]), enc(ra[2]), enc(ra[3]));
            alpha = portion(fa, aa, tu.alphaScale, true);
            alpha.inputs = PS_COMBINERINPUTS(enc_alpha(aa[0]), enc_alpha(aa[1]), enc_alpha(aa[2]), enc_alpha(aa[3]));
            return;
        }
        // EXT_texture_env_dot3: as ARB's, without the RGB/alpha scale.
        bool extDot = tu.combineRGB == GL_DOT3_RGB_EXT || tu.combineRGB == GL_DOT3_RGBA_EXT;
        GLenum fnRGB = tu.combineRGB == GL_DOT3_RGB_EXT ? GL_DOT3_RGB
                     : tu.combineRGB == GL_DOT3_RGBA_EXT ? GL_DOT3_RGBA : tu.combineRGB;
        rgb = portion(fnRGB, ra, extDot ? 1 : tu.rgbScale, false);
        if (fnRGB == GL_DOT3_RGBA) {
            // The dot product went to RGB and alpha together.
            alpha.inputs = PS_COMBINERINPUTS(ZERO, ZERO, ZERO, ZERO);
            alpha.outputs = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD,
                                               PS_REGISTER_DISCARD, 0);
        } else {
            alpha = portion(tu.combineAlpha, aa, tu.alphaScale, true);
        }
        return;
    }

    // RGB
    switch (tu.envMode) {
    case GL_REPLACE:
        rgb = texColor ? portion(GL_REPLACE, &Ct, 1, false) : portion(GL_REPLACE, &Cf, 1, false);
        break;
    case GL_MODULATE: {
        Arg m[2] = { Cf, Ct };
        rgb = texColor ? portion(GL_MODULATE, m, 1, false) : portion(GL_REPLACE, &Cf, 1, false);
        break;
    }
    case GL_DECAL:
        if (base == GL_RGB) {
            rgb = portion(GL_REPLACE, &Ct, 1, false);
        } else if (base == GL_RGBA) {
            Arg m[3] = { Ct, Cf, At };          // Ct*At + Cf*(1-At)
            rgb = portion(GL_INTERPOLATE, m, 1, false);
        } else {
            rgb = portion(GL_REPLACE, &Cf, 1, false);
        }
        break;
    case GL_BLEND:
        if (texColor) {
            Arg m[3] = { Cc, Cf, Ct };          // Cc*Ct + Cf*(1-Ct)
            rgb = portion(GL_INTERPOLATE, m, 1, false);
        } else {
            rgb = portion(GL_REPLACE, &Cf, 1, false);
        }
        break;
    default: {   // GL_ADD
        Arg m[2] = { Cf, Ct };
        rgb = texColor ? portion(GL_ADD, m, 1, false) : portion(GL_REPLACE, &Cf, 1, false);
        break;
    }
    }

    // Alpha
    Arg m[3];
    switch (tu.envMode) {
    case GL_REPLACE:
        alpha = portion(GL_REPLACE, texAlpha ? &At : &Af, 1, true);
        break;
    case GL_BLEND:
        if (base == GL_INTENSITY) {
            m[0] = Ac; m[1] = Af; m[2] = At;
            alpha = portion(GL_INTERPOLATE, m, 1, true);
            break;
        }
        /* fall through: like MODULATE */
    case GL_MODULATE:
        m[0] = Af; m[1] = At;
        alpha = texAlpha ? portion(GL_MODULATE, m, 1, true) : portion(GL_REPLACE, &Af, 1, true);
        break;
    case GL_ADD:
        m[0] = Af; m[1] = At;
        if (base == GL_INTENSITY)
            alpha = portion(GL_ADD, m, 1, true);
        else
            alpha = texAlpha ? portion(GL_MODULATE, m, 1, true) : portion(GL_REPLACE, &Af, 1, true);
        break;
    default:     // DECAL: alpha unchanged
        alpha = portion(GL_REPLACE, &Af, 1, true);
        break;
    }
}

// ---------------------------------------------------------------------------
// Program cache
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// GL_NV_register_combiners, GL_NV_register_combiners2
// ---------------------------------------------------------------------------
//
// The NV2A's combiners are the hardware these extensions describe: eight
// general combiners and the final combiner, the same registers, input
// mappings, output scales, dot products and mux (on spare0 alpha's top bit,
// >= 0.5 selects CD). The application's setup becomes the program as is;
// texture registers follow libgl's unit -> stage assignment, constants go
// straight to the combiner factor registers (per stage with
// GL_PER_STAGE_CONSTANTS_NV; the final combiner always has the global
// ones).

static void input_default(CombinerInput &in, GLenum input, GLenum mapping, GLenum usage)
{
    in.input = input;
    in.mapping = mapping;
    in.usage = usage;
}

void combiners_defaults(Context *c)
{
    RegisterCombiners &rc = c->rc;
    memset(&rc, 0, sizeof(rc));
    for (int s = 0; s < 8; s++) {
        for (int p = 0; p < 2; p++) {
            CombinerPortion &cp = rc.stage[s][p];
            GLenum u = p ? GL_ALPHA : GL_RGB;
            input_default(cp.in[0], GL_PRIMARY_COLOR_NV, GL_UNSIGNED_IDENTITY_NV, u);
            input_default(cp.in[1], GL_ZERO, GL_UNSIGNED_INVERT_NV, u);
            input_default(cp.in[2], GL_ZERO, GL_UNSIGNED_IDENTITY_NV, u);
            input_default(cp.in[3], GL_ZERO, GL_UNSIGNED_IDENTITY_NV, u);
            cp.abOut = cp.cdOut = GL_DISCARD_NV;
            cp.sumOut = GL_SPARE0_NV;
            cp.scale = cp.bias = GL_NONE;
        }
    }
    input_default(rc.final[0], GL_FOG, GL_UNSIGNED_IDENTITY_NV, GL_ALPHA);
    input_default(rc.final[1], GL_SPARE0_PLUS_SECONDARY_COLOR_NV, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
    input_default(rc.final[2], GL_FOG, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
    for (int v = 3; v < 6; v++)
        input_default(rc.final[v], GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
    input_default(rc.final[6], GL_SPARE0_NV, GL_UNSIGNED_IDENTITY_NV, GL_ALPHA);
    rc.numGeneral = 1;
    rc.colorSumClamp = true;
    c->regCombiners = false;
    c->perStageConstants = false;
}

static bool rc_register(GLenum e)          // readable in a general combiner
{
    switch (e) {
    case GL_ZERO: case GL_CONSTANT_COLOR0_NV: case GL_CONSTANT_COLOR1_NV: case GL_FOG:
    case GL_PRIMARY_COLOR_NV: case GL_SECONDARY_COLOR_NV: case GL_SPARE0_NV: case GL_SPARE1_NV:
        return true;
    }
    return e >= GL_TEXTURE0 && e < GL_TEXTURE0 + (GLenum)kMaxUnits;
}

static bool rc_writable(GLenum e)
{
    switch (e) {
    case GL_DISCARD_NV: case GL_PRIMARY_COLOR_NV: case GL_SECONDARY_COLOR_NV:
    case GL_SPARE0_NV: case GL_SPARE1_NV:
        return true;
    }
    return e >= GL_TEXTURE0 && e < GL_TEXTURE0 + (GLenum)kMaxUnits;
}

static bool rc_mapping(GLenum m)
{
    return m >= GL_UNSIGNED_IDENTITY_NV && m <= GL_SIGNED_NEGATE_NV;
}

static bool rc_stage(GLenum stage, int &s)
{
    if (stage < GL_COMBINER0_NV || stage > GL_COMBINER7_NV)
        return false;
    s = (int)(stage - GL_COMBINER0_NV);
    return true;
}

static bool rc_portion(GLenum portion, int &p)
{
    if (portion == GL_RGB) { p = 0; return true; }
    if (portion == GL_ALPHA) { p = 1; return true; }
    return false;
}

static void rc_parameter(GLenum pname, const GLfloat *f)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    switch (pname) {
    case GL_CONSTANT_COLOR0_NV:
    case GL_CONSTANT_COLOR1_NV:
        for (int i = 0; i < 4; i++)
            c->rc.constColor[pname - GL_CONSTANT_COLOR0_NV][i] = clampf(f[i], 0.0f, 1.0f);
        break;
    case GL_NUM_GENERAL_COMBINERS_NV: {
        GLint n = (GLint)f[0];
        if (n < 1 || n > 8)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
        c->rc.numGeneral = n;
        break;
    }
    case GL_COLOR_SUM_CLAMP_NV:
        c->rc.colorSumClamp = f[0] != 0.0f;
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    c->dirty |= DIRTY_TEXTURES;
}

static bool rc_vector_pname(GLenum pname)
{
    return pname == GL_CONSTANT_COLOR0_NV || pname == GL_CONSTANT_COLOR1_NV;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glCombinerParameterfvNV(GLenum pname, const GLfloat *params)
{
    rc_parameter(pname, params);
}

void APIENTRY glCombinerParameterivNV(GLenum pname, const GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    if (rc_vector_pname(pname)) {
        // Colours as integers map like glColor4i (the largest integer is 1.0).
        for (int i = 0; i < 4; i++)
            f[i] = (GLfloat)((2.0 * params[i] + 1.0) / 4294967295.0);
    } else {
        f[0] = (GLfloat)params[0];
    }
    rc_parameter(pname, f);
}

void APIENTRY glCombinerParameterfNV(GLenum pname, GLfloat param)
{
    if (rc_vector_pname(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f[4] = { param, 0, 0, 0 };
    rc_parameter(pname, f);
}

void APIENTRY glCombinerParameteriNV(GLenum pname, GLint param)
{
    if (rc_vector_pname(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLfloat f[4] = { (GLfloat)param, 0, 0, 0 };
    rc_parameter(pname, f);
}

void APIENTRY glCombinerInputNV(GLenum stage, GLenum portion, GLenum variable, GLenum input, GLenum mapping,
                                GLenum componentUsage)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    int s, p;
    if (!rc_stage(stage, s) || !rc_portion(portion, p) || variable < GL_VARIABLE_A_NV ||
        variable > GL_VARIABLE_D_NV || !rc_register(input) || !rc_mapping(mapping) ||
        (componentUsage != GL_RGB && componentUsage != GL_ALPHA && componentUsage != GL_BLUE))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if ((p == 1 && componentUsage == GL_RGB) || (p == 0 && componentUsage == GL_BLUE) ||
        (componentUsage == GL_ALPHA && input == GL_FOG))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    input_default(c->rc.stage[s][p].in[variable - GL_VARIABLE_A_NV], input, mapping, componentUsage);
    c->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glCombinerOutputNV(GLenum stage, GLenum portion, GLenum abOutput, GLenum cdOutput,
                                 GLenum sumOutput, GLenum scale, GLenum bias, GLboolean abDotProduct,
                                 GLboolean cdDotProduct, GLboolean muxSum)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    int s, p;
    if (!rc_stage(stage, s) || !rc_portion(portion, p) || !rc_writable(abOutput) ||
        !rc_writable(cdOutput) || !rc_writable(sumOutput) ||
        (scale != GL_NONE && scale != GL_SCALE_BY_TWO_NV && scale != GL_SCALE_BY_FOUR_NV &&
         scale != GL_SCALE_BY_ONE_HALF_NV) ||
        (bias != GL_NONE && bias != GL_BIAS_BY_NEGATIVE_ONE_HALF_NV))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (p == 1 && (abDotProduct || cdDotProduct))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (bias != GL_NONE && (scale == GL_SCALE_BY_FOUR_NV || scale == GL_SCALE_BY_ONE_HALF_NV))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if ((abOutput != GL_DISCARD_NV && (abOutput == cdOutput || abOutput == sumOutput)) ||
        (cdOutput != GL_DISCARD_NV && cdOutput == sumOutput))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    CombinerPortion &cp = c->rc.stage[s][p];
    cp.abOut = abOutput;
    cp.cdOut = cdOutput;
    cp.sumOut = sumOutput;
    cp.scale = scale;
    cp.bias = bias;
    cp.abDot = abDotProduct != GL_FALSE;
    cp.cdDot = cdDotProduct != GL_FALSE;
    cp.muxSum = muxSum != GL_FALSE;
    c->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glFinalCombinerInputNV(GLenum variable, GLenum input, GLenum mapping, GLenum componentUsage)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    bool special = input == GL_E_TIMES_F_NV || input == GL_SPARE0_PLUS_SECONDARY_COLOR_NV;
    if (variable < GL_VARIABLE_A_NV || variable > GL_VARIABLE_G_NV || (!rc_register(input) && !special) ||
        (mapping != GL_UNSIGNED_IDENTITY_NV && mapping != GL_UNSIGNED_INVERT_NV) ||
        (componentUsage != GL_RGB && componentUsage != GL_ALPHA && componentUsage != GL_BLUE))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    int v = (int)(variable - GL_VARIABLE_A_NV);
    if ((v >= 4 && special) || (v == 0 && input == GL_SPARE0_PLUS_SECONDARY_COLOR_NV) ||
        (v == 6 && componentUsage == GL_RGB) || (v != 6 && componentUsage == GL_BLUE) ||
        (special && componentUsage != GL_RGB))
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    input_default(c->rc.final[v], input, mapping, componentUsage);
    c->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glCombinerStageParameterfvNV(GLenum stage, GLenum pname, const GLfloat *params)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    int s;
    if (!rc_stage(stage, s) || !rc_vector_pname(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    for (int i = 0; i < 4; i++)
        c->rc.stageConst[s][pname - GL_CONSTANT_COLOR0_NV][i] = clampf(params[i], 0.0f, 1.0f);
    c->dirty |= DIRTY_TEXTURES;
}

void APIENTRY glGetCombinerStageParameterfvNV(GLenum stage, GLenum pname, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    int s;
    if (!rc_stage(stage, s) || !rc_vector_pname(pname))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    memcpy(params, g_ctx->rc.stageConst[s][pname - GL_CONSTANT_COLOR0_NV], 4 * sizeof(GLfloat));
}

static bool input_param(const CombinerInput &in, GLenum pname, GLint &out)
{
    switch (pname) {
    case GL_COMBINER_INPUT_NV: out = (GLint)in.input; return true;
    case GL_COMBINER_MAPPING_NV: out = (GLint)in.mapping; return true;
    case GL_COMBINER_COMPONENT_USAGE_NV: out = (GLint)in.usage; return true;
    }
    set_error(GL_INVALID_ENUM);
    return false;
}

void APIENTRY glGetCombinerInputParameterivNV(GLenum stage, GLenum portion, GLenum variable, GLenum pname,
                                              GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    int s, p;
    if (!rc_stage(stage, s) || !rc_portion(portion, p) || variable < GL_VARIABLE_A_NV ||
        variable > GL_VARIABLE_D_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLint v;
    if (input_param(g_ctx->rc.stage[s][p].in[variable - GL_VARIABLE_A_NV], pname, v))
        params[0] = v;
}

void APIENTRY glGetCombinerInputParameterfvNV(GLenum stage, GLenum portion, GLenum variable, GLenum pname,
                                              GLfloat *params)
{
    GLint v = 0;
    GLenum before = g_ctx->error;
    glGetCombinerInputParameterivNV(stage, portion, variable, pname, &v);
    if (g_ctx->error == before)
        params[0] = (GLfloat)v;
}

void APIENTRY glGetCombinerOutputParameterivNV(GLenum stage, GLenum portion, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    int s, p;
    if (!rc_stage(stage, s) || !rc_portion(portion, p))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const CombinerPortion &cp = g_ctx->rc.stage[s][p];
    switch (pname) {
    case GL_COMBINER_AB_OUTPUT_NV: params[0] = (GLint)cp.abOut; break;
    case GL_COMBINER_CD_OUTPUT_NV: params[0] = (GLint)cp.cdOut; break;
    case GL_COMBINER_SUM_OUTPUT_NV: params[0] = (GLint)cp.sumOut; break;
    case GL_COMBINER_SCALE_NV: params[0] = (GLint)cp.scale; break;
    case GL_COMBINER_BIAS_NV: params[0] = (GLint)cp.bias; break;
    case GL_COMBINER_AB_DOT_PRODUCT_NV: params[0] = cp.abDot; break;
    case GL_COMBINER_CD_DOT_PRODUCT_NV: params[0] = cp.cdDot; break;
    case GL_COMBINER_MUX_SUM_NV: params[0] = cp.muxSum; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetCombinerOutputParameterfvNV(GLenum stage, GLenum portion, GLenum pname, GLfloat *params)
{
    GLint v = 0;
    GLenum before = g_ctx->error;
    glGetCombinerOutputParameterivNV(stage, portion, pname, &v);
    if (g_ctx->error == before)
        params[0] = (GLfloat)v;
}

void APIENTRY glGetFinalCombinerInputParameterivNV(GLenum variable, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (variable < GL_VARIABLE_A_NV || variable > GL_VARIABLE_G_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    GLint v;
    if (input_param(g_ctx->rc.final[variable - GL_VARIABLE_A_NV], pname, v))
        params[0] = v;
}

void APIENTRY glGetFinalCombinerInputParameterfvNV(GLenum variable, GLenum pname, GLfloat *params)
{
    GLint v = 0;
    GLenum before = g_ctx->error;
    glGetFinalCombinerInputParameterivNV(variable, pname, &v);
    if (g_ctx->error == before)
        params[0] = (GLfloat)v;
}

} // extern "C"

namespace xgl {

// The hardware register of a GL combiner register. Texture registers
// follow the unit's stage; a unit without one gets a free stage's register
// (its value is undefined in GL, but writes and reads must meet).
static DWORD rc_reg(GLenum e, const int *unitReg)
{
    switch (e) {
    case GL_ZERO: case GL_DISCARD_NV: return PS_REGISTER_ZERO;
    case GL_CONSTANT_COLOR0_NV: return PS_REGISTER_C0;
    case GL_CONSTANT_COLOR1_NV: return PS_REGISTER_C1;
    case GL_FOG: return PS_REGISTER_FOG;
    case GL_PRIMARY_COLOR_NV: return PS_REGISTER_V0;
    case GL_SECONDARY_COLOR_NV: return PS_REGISTER_V1;
    case GL_SPARE0_NV: return PS_REGISTER_R0;
    case GL_SPARE1_NV: return PS_REGISTER_R1;
    case GL_E_TIMES_F_NV: return PS_REGISTER_EF_PROD;
    case GL_SPARE0_PLUS_SECONDARY_COLOR_NV: return PS_REGISTER_V1R0_SUM;
    }
    return PS_REGISTER_T0 + (DWORD)unitReg[e - GL_TEXTURE0];
}

// One input. GL fog off: the fog register's alpha is 1.0 (the hardware's
// fog factor is not computed then), so an alpha read of FOG becomes ONE.
static DWORD rc_in(const CombinerInput &in, bool alphaPortion, const int *unitReg, bool fogOn)
{
    DWORD map = (DWORD)(in.mapping - GL_UNSIGNED_IDENTITY_NV) << 5;
    bool alpha = in.usage == GL_ALPHA;
    if (in.input == GL_FOG && alpha && !fogOn)
        return PS_REGISTER_ZERO | (map ^ PS_INPUTMAPPING_UNSIGNED_INVERT);   // 1, or 0 inverted
    (void)alphaPortion;                    // alpha portion: BLUE is the "RGB" channel
    return rc_reg(in.input, unitReg) | (alpha ? PS_CHANNEL_ALPHA : 0) | map;
}

// A texture register's GL value when libgl must change what the hardware
// samples (a depth view read through a colour format, a shadow compare the
// hardware's function does not give, DEPTH_TEXTURE_MODE, a texture shader
// stage with no colour): per channel, where it comes from. Instead of a
// combiner stage rewriting the register, each application input reading it
// is rewritten (the input's channel select and mapping can express every
// case but two), so all 8 general combiners stay the application's.
enum { FX_SAME, FX_ALPHA, FX_BLUE, FX_ZERO, FX_ONE };
struct RegFix {
    int8_t rgb, a;      // FX_*: the colour's and the alpha's source
    bool inv;           // 1 - the value (FX_SAME only)
    bool any;
};

// Input mapping m (0..7, GL_UNSIGNED_IDENTITY_NV order) of 1 - x, as a
// mapping of x (x in 0..1); -1: none (SIGNED_NEGATE gives x - 1).
static const int8_t kMapComplement[8] = { 1, 0, 3, 2, 5, 4, 1, -1 };
// The mapping of the ZERO register that gives mapping m of 1.
static const int8_t kMapOfOne[8] = { 1, 0, 1, 2, 5, 4, 1, 2 };

// rc_in, with the register fixes. rgbOrig/aOrig: per hardware texture
// register, whether its colour/alpha still holds the sampled value (no
// combiner stage has written it yet). *bad gets the registers whose read
// cannot be rewritten (they need a pre-stage). *negated: the input is
// 1 - x where GL reads -(1 - x) (a complement under SIGNED_NEGATE, which
// no mapping gives): the product's other input is to be negated
// (negate_input).
static DWORD rc_in_fixed(const CombinerInput &in, bool alphaPortion, const int *unitReg, bool fogOn,
                         const RegFix *fix, const bool *rgbOrig, const bool *aOrig, unsigned *bad,
                         bool *negated)
{
    *negated = false;
    DWORD plain = rc_in(in, alphaPortion, unitReg, fogOn);
    if (in.input < GL_TEXTURE0 || in.input > GL_TEXTURE3)
        return plain;
    int r = unitReg[in.input - GL_TEXTURE0];
    if (r < 0 || r > 3 || !fix[r].any)
        return plain;
    bool alphaUsage = in.usage == GL_ALPHA;
    if (alphaUsage ? !aOrig[r] : !rgbOrig[r])
        return plain;                   // the application wrote the register since
    int src = alphaUsage ? fix[r].a : fix[r].rgb;
    int m = (int)(in.mapping - GL_UNSIGNED_IDENTITY_NV);
    DWORD chan = alphaUsage ? PS_CHANNEL_ALPHA : 0;
    switch (src) {
    case FX_ZERO:
        return PS_REGISTER_ZERO | chan | ((DWORD)m << 5);
    case FX_ONE:
        return PS_REGISTER_ZERO | chan | ((DWORD)kMapOfOne[m] << 5);
    case FX_ALPHA:
        chan = PS_CHANNEL_ALPHA;
        break;
    case FX_BLUE:
        // The 16-bit depth view holds the depth in its colour (replicated)
        // and blue: the colour portion reads it as RGB, the alpha portion
        // as blue (its other channel).
        chan = 0;
        break;
    default:
        break;
    }
    if (fix[r].inv) {
        if (kMapComplement[m] < 0) {
            m = 1;                      // 1 - x (UNSIGNED_INVERT), its sign on the other input
            *negated = true;
        } else {
            m = kMapComplement[m];
        }
    }
    return (PS_REGISTER_T0 + (DWORD)r) | chan | ((DWORD)m << 5);
}

// An input negated through its mapping: -v for the value v the input gives.
// False when no mapping gives it (UNSIGNED_INVERT of a register, or
// UNSIGNED_IDENTITY of one that may hold negative values).
static bool negate_input(DWORD in, const RegFix *fix, DWORD *out)
{
    DWORD reg = in & 0xf, rest = in & ~(DWORD)0xef;     // register and channel kept
    int m = (int)((in >> 5) & 7);
    // ZERO's mappings are the constants 0, 1, -1, 1, -0.5, 0.5, 0, 0.
    static const int8_t kNegZero[8] = { 0, 2, 3, 2, 5, 4, 6, 7 };
    static const int8_t kNeg[8] = { 7, -1, 3, 2, 5, 4, 7, 6 };
    int nm;
    if (reg == PS_REGISTER_ZERO) {
        nm = kNegZero[m];
    } else if (m == 0) {
        // max(0, x) is x for registers that never hold negative values:
        // the colours, constants and fog (clamped to [0, 1]) and fixed
        // texture registers (depth and compare results).
        bool nonneg = reg == PS_REGISTER_C0 || reg == PS_REGISTER_C1 || reg == PS_REGISTER_FOG ||
                      reg == PS_REGISTER_V0 || reg == PS_REGISTER_V1 ||
                      (reg >= PS_REGISTER_T0 && reg <= PS_REGISTER_T3 && fix[reg - PS_REGISTER_T0].any);
        nm = nonneg ? 7 : -1;
    } else {
        nm = kNeg[m];
    }
    if (nm < 0)
        return false;
    *out = reg | rest | ((DWORD)nm << 5);
    return true;
}

static DWORD rc_out_flags(const CombinerPortion &cp)
{
    DWORD f = PS_COMBINEROUTPUT_IDENTITY;
    bool bias = cp.bias == GL_BIAS_BY_NEGATIVE_ONE_HALF_NV;
    switch (cp.scale) {
    case GL_SCALE_BY_TWO_NV: f = bias ? PS_COMBINEROUTPUT_SHIFTLEFT_1_BIAS : PS_COMBINEROUTPUT_SHIFTLEFT_1; break;
    case GL_SCALE_BY_FOUR_NV: f = PS_COMBINEROUTPUT_SHIFTLEFT_2; break;
    case GL_SCALE_BY_ONE_HALF_NV: f = PS_COMBINEROUTPUT_SHIFTRIGHT_1; break;
    default: f = bias ? PS_COMBINEROUTPUT_BIAS : PS_COMBINEROUTPUT_IDENTITY; break;
    }
    if (cp.abDot) f |= PS_COMBINEROUTPUT_AB_DOT_PRODUCT;
    if (cp.cdDot) f |= PS_COMBINEROUTPUT_CD_DOT_PRODUCT;
    if (cp.muxSum) f |= PS_COMBINEROUTPUT_AB_CD_MUX;
    return f;
}

static DWORD pack_ps_color(const GLfloat *v)
{
    auto u8 = [](GLfloat f) { return (DWORD)(clampf(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return u8(v[3]) << 24 | u8(v[0]) << 16 | u8(v[1]) << 8 | u8(v[2]);
}

// The application's combiners as the program (after `n` stages of libgl's
// own: the register fixes rc_in_fixed cannot fold). Returns the general
// combiner count; *bad: registers whose fix could not be folded.
static int build_register_combiners(D3DPIXELSHADERDEF &def, int n, const DWORD *stageModes, const RegFix *fix,
                                    unsigned *bad)
{
    Context *c = g_ctx;
    const RegisterCombiners &rc = c->rc;
    // Unit -> hardware texture register.
    int unitReg[kMaxUnits];
    bool used[4] = { false, false, false, false };
    for (int u = 0; u < kMaxUnits; u++) {
        unitReg[u] = c->stageOfUnit[u];
        if (unitReg[u] >= 0)
            used[unitReg[u]] = true;
    }
    for (int u = 0; u < kMaxUnits; u++) {
        if (unitReg[u] >= 0)
            continue;
        int k = 0;
        while (k < 3 && (used[k] || stageModes[k] != PS_TEXTUREMODES_NONE))
            k++;
        unitReg[u] = k;
        used[k] = true;
    }
    const bool fogOn = c->fog;
    int stages = rc.numGeneral;         // flush_combiners leaves room for all of them
    bool rgbOrig[4] = { true, true, true, true }, aOrig[4] = { true, true, true, true };
    auto texReg = [&](GLenum e) { return e >= GL_TEXTURE0 && e <= GL_TEXTURE3 ? unitReg[e - GL_TEXTURE0] : -1; };
    for (int s = 0; s < stages; s++, n++) {
        for (int p = 0; p < 2; p++) {
            const CombinerPortion &cp = rc.stage[s][p];
            DWORD in[4];
            bool neg[4];
            for (int v = 0; v < 4; v++)
                in[v] = rc_in_fixed(cp.in[v], p == 1, unitReg, fogOn, fix, rgbOrig, aOrig, bad, &neg[v]);
            // A complement read under SIGNED_NEGATE: -(1 - x) * y is
            // (1 - x) * -y (or the dot product), the other input negated;
            // two of them cancel.
            for (int q = 0; q < 4; q += 2) {
                if (neg[q] == neg[q + 1])
                    continue;
                int other = neg[q] ? q + 1 : q, self = neg[q] ? q : q + 1;
                DWORD flipped;
                if (negate_input(in[other], fix, &flipped))
                    in[other] = flipped;
                else
                    *bad |= 1u << ((in[self] & 0xf) - PS_REGISTER_T0);
            }
            DWORD inputs = PS_COMBINERINPUTS(in[0], in[1], in[2], in[3]);
            DWORD outputs = PS_COMBINEROUTPUTS(rc_reg(cp.abOut, unitReg), rc_reg(cp.cdOut, unitReg),
                                               rc_reg(cp.sumOut, unitReg), rc_out_flags(cp));
            if (p == 0) {
                def.PSRGBInputs[n] = inputs;
                def.PSRGBOutputs[n] = outputs;
            } else {
                def.PSAlphaInputs[n] = inputs;
                def.PSAlphaOutputs[n] = outputs;
            }
        }
        // A stage's inputs are read before its outputs are written.
        for (int p = 0; p < 2; p++) {
            const CombinerPortion &cp = rc.stage[s][p];
            GLenum outs[3] = { cp.abOut, cp.cdOut, cp.sumOut };
            for (GLenum o : outs) {
                int r = texReg(o);
                if (r >= 0 && r < 4)
                    (p ? aOrig : rgbOrig)[r] = false;
            }
        }
    }
    DWORD f[7];
    for (int v = 0; v < 7; v++) {
        bool negated;                   // (the final combiner's mappings are unsigned: never)
        f[v] = rc_in_fixed(rc.final[v], v == 6, unitReg, fogOn, fix, rgbOrig, aOrig, bad, &negated);
    }
    def.PSFinalCombinerInputsABCD = PS_COMBINERINPUTS(f[0], f[1], f[2], f[3]);
    def.PSFinalCombinerInputsEFG =
        PS_COMBINERINPUTS(f[4], f[5], f[6], rc.colorSumClamp ? PS_FINALCOMBINERSETTING_CLAMP_SUM : 0);
    return n;
}

// The combiner constants, straight into the factor registers.
static void set_register_combiner_constants(int first, int count)
{
    const Context *c = g_ctx;
    const RegisterCombiners &rc = c->rc;
    for (int s = 0; s < count; s++) {
        int hw = first + s;
        for (int k = 0; k < 2; k++) {
            const GLfloat *v = c->perStageConstants ? rc.stageConst[s][k] : rc.constColor[k];
            D3DDevice_SetRenderState((D3DRENDERSTATETYPE)((k ? D3DRS_PSCONSTANT1_0 : D3DRS_PSCONSTANT0_0) + hw),
                                     pack_ps_color(v));
        }
    }
    D3DDevice_SetRenderState(D3DRS_PSFINALCOMBINERCONSTANT0, pack_ps_color(rc.constColor[0]));
    D3DDevice_SetRenderState(D3DRS_PSFINALCOMBINERCONSTANT1, pack_ps_color(rc.constColor[1]));
}

TexShaderProgram g_texShader;

// After the program is set: the texture shader's raw registers (the bump
// environment per stage, the constant eye vector -- which D3D's constant 0
// also writes).
static void push_texture_shader_state()
{
    const TexShaderProgram &tp = g_texShader;
    if (!tp.active) {
        // D3D's pixel shader constant 0 also writes NV097_SET_EYE_VECTOR,
        // which the fixed-function texgen (sphere map) reads: put back the
        // direction to the viewer, +z in GL eye space.
        static const float eye[3] = { 0.0f, 0.0f, 1.0f };
        DWORD *p = D3DDevice_BeginPush(4);
        p[0] = (3u << 18) | (0u << 13) | 0x181cu;
        memcpy(p + 1, eye, sizeof(eye));
        D3DDevice_EndPush(p + 4);
        return;
    }
    for (int i = 1; i < 4; i++) {
        if (!tp.bump[i])
            continue;
        // NV097_SET_TEXTURE_SET_BUMP_ENV_MAT00..OFFSET: mat00, mat01, mat11,
        // mat10, scale, offset. GL: s' = s + a1 ds + a3 dt, t' = t + a2 ds + a4 dt.
        const GLfloat *a = tp.bumpMat[i];
        GLfloat v[6] = { a[0], a[1], a[3], a[2], tp.bumpScale[i], tp.bumpBias[i] };
        DWORD *p = D3DDevice_BeginPush(7);
        p[0] = (6u << 18) | (0u << 13) | (0x1b28u + (DWORD)i * 64);
        memcpy(p + 1, v, sizeof(v));
        D3DDevice_EndPush(p + 7);
    }
    if (tp.constEye) {
        DWORD *p = D3DDevice_BeginPush(4);
        p[0] = (3u << 18) | (0u << 13) | 0x181cu;     // NV097_SET_EYE_VECTOR
        memcpy(p + 1, tp.eye, 3 * sizeof(GLfloat));
        D3DDevice_EndPush(p + 4);
    }
}

struct CachedProgram {
    D3DPIXELSHADERDEF def;
    DWORD handle;
};
static const int kProgramCache = 64;
static CachedProgram s_programs[kProgramCache];
static int s_programCount, s_programNext;
static DWORD s_current;

void combine_shutdown()
{
    D3DDevice_SetPixelShader(0);
    for (int i = 0; i < s_programCount; i++)
        D3DDevice_DeletePixelShader(s_programs[i].handle);
    s_programCount = 0;
    s_programNext = 0;
    s_current = 0;
}

void combine_invalidate()
{
    s_current = 0;
}

static DWORD program_for(const D3DPIXELSHADERDEF &def)
{
    for (int i = 0; i < s_programCount; i++)
        if (!memcmp(&s_programs[i].def, &def, sizeof(def)))
            return s_programs[i].handle;
    DWORD h = 0;
    D3DDevice_CreatePixelShader(&def, &h);
    int slot;
    if (s_programCount < kProgramCache) {
        slot = s_programCount++;
    } else {
        slot = s_programNext;
        if (s_programs[slot].handle == s_current)
            slot = (slot + 1) % kProgramCache;
        s_programNext = (slot + 1) % kProgramCache;
        D3DDevice_DeletePixelShader(s_programs[slot].handle);
    }
    s_programs[slot].def = def;
    s_programs[slot].handle = h;
    return h;
}

// Builds and sets the program. units/bases: GL unit and base format per
// active texture stage (nTex of them, stages 0..nTex-1); stageModes: the
// PS_TEXTUREMODES value of every hardware stage (texturing and clip planes).
// Whether the application's register combiners read unit `unit`'s texture
// register: its alpha (wantAlpha) or its colour (wantColor). The alpha
// portion's "RGB" usage is the blue channel, a colour.
static bool rc_reads_unit(int unit, bool wantAlpha, bool wantColor)
{
    const RegisterCombiners &rc = g_ctx->rc;
    GLenum reg = GL_TEXTURE0_ARB + (GLenum)unit;
    auto reads = [&](const CombinerInput &in) {
        if (in.input != reg)
            return false;
        bool alpha = in.usage == GL_ALPHA;
        return alpha ? wantAlpha : wantColor;
    };
    for (int s = 0; s < rc.numGeneral && s < 8; s++)
        for (int p = 0; p < 2; p++)
            for (int v = 0; v < 4; v++)
                if (reads(rc.stage[s][p].in[v]))
                    return true;
    for (int v = 0; v < 7; v++)
        if (reads(rc.final[v]))
            return true;
    return false;
}

// Whether a GL_COMBINE (or crossbar) operand of any unit reads unit `unit`'s
// texture: the fixed texture functions expand the base format themselves.
static bool combine_reads_unit(int unit)
{
    Context *c = g_ctx;
    for (int u = 0; u < kMaxUnits; u++) {
        const TexUnit &tu = c->unit[u];
        if (tu.envMode != GL_COMBINE && tu.envMode != GL_COMBINE4_NV)
            continue;
        for (int i = 0; i < 4; i++) {
            GLenum srcs[2] = { tu.combineSrcRGB[i], tu.combineSrcAlpha[i] };
            for (GLenum src : srcs)
                if ((src == GL_TEXTURE && u == unit) || src == GL_TEXTURE0 + (GLenum)unit)
                    return true;
        }
    }
    return false;
}

void flush_combiners(int nTex, const int *units, const DWORD *stages, const GLenum *bases,
                     const int *depthFix, const DWORD *stageModes)
{
    Context *c = g_ctx;
    D3DPIXELSHADERDEF def;
    memset(&def, 0, sizeof(def));

    // A pixel rectangle's image stands in for the primary colour.
    DWORD primary = (g_raster.active && g_raster.image && g_raster.imageStage >= 0)
                        ? PS_REGISTER_T0 + (DWORD)g_raster.imageStage : PS_REGISTER_V0;
    s_primary = primary;
    int n = 0;
    DWORD prev = primary;
    // Depth textures read through a colour view: the depth (alpha, or blue
    // for 16 bits) to all four channels of the texture register first.
    // Depth textures, one pre-stage each, rewriting the texture register to
    // GL's value (gl_texture.cpp sets depthFix):
    //  low bits: a depth view read through a colour format, the depth to all
    //  channels (1: from alpha; 2: from blue, 16 bits); a shadow unit whose
    //  compare function the hardware's one does not give (3: the complement,
    //  1 - the result; 4: GL_ALWAYS, 1; 5: GL_NEVER, 0; 6: EQUAL, the
    //  register minus the second lookup's, on stage bits 8-9; 7: NOTEQUAL,
    //  1 - that: gl_texture.cpp, shadow_plan);
    //  0x10: a depth texture, expanded by DEPTH_TEXTURE_MODE as GL does for
    //  every texture function (LUMINANCE: alpha 1; ALPHA: colour 0;
    //  INTENSITY: as the hardware gives it), so COMBINE and crossbar
    //  operands see the GL value too.
    const bool rcPath = c->regCombiners && !g_raster.active;
    RegFix fix[4];
    DWORD preRgbIn[4], preAlphaIn[4], preOut[4];
    unsigned pairPre = 0;
    int pairK[4] = { -1, -1, -1, -1 };
    memset(fix, 0, sizeof(fix));
    // The pre-stage inputs and output for unit k's register treg: GL's
    // value (code, DEPTH_TEXTURE_MODE) from the texture register(s).
    auto pre_stage = [&](int k, int code, GLenum mode, DWORD treg, DWORD *rgbIn, DWORD *alphaIn, DWORD *out) {
        if (code == 6 || code == 7) {
            // EQUAL: first - second lookup; NOTEQUAL: 1 - first + second
            // (the second is never above the first: exact when filtered).
            DWORD t2 = PS_REGISTER_T0 + (DWORD)((depthFix[k] >> 8) & 3);
            DWORD a = code == 6 ? treg : (treg | INV);
            DWORD d = code == 6 ? NEG_ONE : ONE;
            *rgbIn = mode == GL_ALPHA ? PS_COMBINERINPUTS(ZERO, ZERO, ZERO, ZERO) : PS_COMBINERINPUTS(a, ONE, t2, d);
            *alphaIn = mode == GL_LUMINANCE ? PS_COMBINERINPUTS(ONE | ALPHA, ONE | ALPHA, ZERO | ALPHA, ZERO | ALPHA)
                                            : PS_COMBINERINPUTS(a | ALPHA, ONE | ALPHA, t2 | ALPHA, d | ALPHA);
            *out = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, treg, 0);
            return;
        }
        DWORD v = code == 3 ? (treg | INV) : code == 4 ? ONE : code == 5 ? ZERO : treg;
        DWORD rgb = mode == GL_ALPHA ? ZERO : (code == 1 ? (v | ALPHA) : v);
        DWORD alpha = mode == GL_LUMINANCE ? (ONE | ALPHA) : (code == 2 ? (treg | PS_CHANNEL_BLUE) : (v | ALPHA));
        *rgbIn = PS_COMBINERINPUTS(rgb, ONE, ZERO, ZERO);
        *alphaIn = PS_COMBINERINPUTS(alpha, ONE | ALPHA, ZERO | ALPHA, ZERO | ALPHA);
        *out = PS_COMBINEROUTPUTS(treg, PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, 0);
    };
    auto rc_fix = [&](int k, int code, GLenum mode, int r) {
        RegFix &fx = fix[r];
        fx.any = true;
        fx.rgb = code == 1 ? FX_ALPHA : code == 4 ? FX_ONE : code == 5 ? FX_ZERO : FX_SAME;
        fx.a = code == 2 ? FX_BLUE : code == 4 ? FX_ONE : code == 5 ? FX_ZERO : FX_SAME;
        fx.inv = code == 3;
        if (mode == GL_ALPHA)
            fx.rgb = FX_ZERO;
        if (mode == GL_LUMINANCE)
            fx.a = FX_ONE;
        pre_stage(k, code, mode, PS_REGISTER_T0 + (DWORD)r, &preRgbIn[r], &preAlphaIn[r], &preOut[r]);
    };
    for (int k = 0; k < nTex; k++) {
        int code = depthFix[k] & 0xf;
        bool depth = (depthFix[k] & 0x10) != 0;
        GLenum mode = depth ? bases[k] : GL_INTENSITY;
        if (rcPath) {
            // Register combiners: the fix is folded into the inputs reading
            // the register (build_register_combiners), a pre-stage only
            // where it cannot be.
            if (!code && mode == GL_INTENSITY)
                continue;
            int r = (int)stages[k];
            rc_fix(k, code, mode, r);
            if (code == 6 || code == 7) {
                pairPre |= 1u << r;            // two registers: never folded into the inputs
                pairK[r] = k;
            }
            continue;
        }
        // The mode matters only where something reads the channel it
        // changes (a stage is not spent on it otherwise: the 8 combiners
        // are shared with the application's register combiners).
        if (mode != GL_INTENSITY) {
            bool reads = c->regCombiners && !g_raster.active
                             ? rc_reads_unit(units[k], mode == GL_LUMINANCE, mode == GL_ALPHA)
                             : combine_reads_unit(units[k]);
            if (!reads)
                mode = GL_INTENSITY;
        }
        if (!code && mode == GL_INTENSITY)
            continue;
        DWORD rgbIn, alphaIn, out;
        pre_stage(k, code, mode, PS_REGISTER_T0 + stages[k], &rgbIn, &alphaIn, &out);
        def.PSRGBInputs[n] = rgbIn;
        def.PSRGBOutputs[n] = out;
        def.PSAlphaInputs[n] = alphaIn;
        def.PSAlphaOutputs[n] = out;
        n++;
    }
    if (rcPath) {
        // Texture registers whose GL value is zero (texture shader stages
        // without a colour result; stage k is unit k).
        for (int k = 0; k < 4; k++) {
            if (!(g_texShader.zeroRegs & (1u << k)))
                continue;
            fix[k].any = true;
            fix[k].rgb = fix[k].a = FX_ZERO;
            fix[k].inv = false;
            preRgbIn[k] = PS_COMBINERINPUTS(ZERO, ONE, ZERO, ZERO);
            preAlphaIn[k] = PS_COMBINERINPUTS(ZERO | ALPHA, ONE | ALPHA, ZERO | ALPHA, ZERO | ALPHA);
            preOut[k] = PS_COMBINEROUTPUTS(PS_REGISTER_T0 + (DWORD)k, PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, 0);
            pairPre &= ~(1u << k);
        }
        // Fixes folded into the inputs; a register with a read that cannot
        // be (1 - x under SIGNED_NEGATE with an input that cannot be
        // negated) gets a pre-stage instead, and the program is built
        // again. Pre-stages take two registers each (AB and CD), an EQUAL
        // or NOTEQUAL one (a sum of two registers) a stage of its own. The
        // application's stages are never cut: with no room for the
        // pre-stages, the second shadow lookups go first (those units
        // compare one-sided: q <= texel or q >= texel, gl_texture.cpp
        // shadow_plan), then the reads left take the register as sampled.
        unsigned pre = pairPre, bad = 0, noRoom = 0;
        int first = 0;
        const int appStages = c->rc.numGeneral;
        for (;;) {                      // each pass adds to pre or noRoom, or drops a pair: it ends
            n = 0;
            RegFix use[4];
            int half = -1;
            for (int r = 0; r < 4; r++) {
                use[r] = fix[r];              // (without room: the reads that fold still do)
                if (!(pre & (1u << r)) || !fix[r].any || (noRoom & (1u << r)))
                    continue;
                use[r].any = false;
                if (pairPre & (1u << r)) {
                    def.PSRGBInputs[n] = preRgbIn[r];
                    def.PSRGBOutputs[n] = preOut[r];
                    def.PSAlphaInputs[n] = preAlphaIn[r];
                    def.PSAlphaOutputs[n] = preOut[r];
                    n++;
                } else if (half < 0) {
                    half = r;
                } else {
                    // Two single products: AB to the first register, CD to the second.
                    def.PSRGBInputs[n] = (preRgbIn[half] & 0xffff0000u) | (preRgbIn[r] >> 16);
                    def.PSAlphaInputs[n] = (preAlphaIn[half] & 0xffff0000u) | (preAlphaIn[r] >> 16);
                    def.PSRGBOutputs[n] = def.PSAlphaOutputs[n] =
                        PS_COMBINEROUTPUTS(PS_REGISTER_T0 + (DWORD)half, PS_REGISTER_T0 + (DWORD)r,
                                           PS_REGISTER_DISCARD, 0);
                    n++;
                    half = -1;
                }
            }
            if (half >= 0) {
                def.PSRGBInputs[n] = preRgbIn[half];
                def.PSRGBOutputs[n] = preOut[half];
                def.PSAlphaInputs[n] = preAlphaIn[half];
                def.PSAlphaOutputs[n] = preOut[half];
                n++;
            }
            if (n + appStages > 8) {
                unsigned pairs = pairPre & pre & ~noRoom;
                if (pairs) {
                    for (int r = 0; r < 4; r++) {
                        if (!(pairs & (1u << r)))
                            continue;
                        int k = pairK[r];
                        int code = (depthFix[k] & 0xf) == 7 ? 3 : 0;
                        GLenum mode = (depthFix[k] & 0x10) ? bases[k] : GL_INTENSITY;
                        rc_fix(k, code, mode, r);
                        pairPre &= ~(1u << r);
                        pre &= ~(1u << r);
                    }
                } else {
                    // The last register needing a pre-stage goes without.
                    for (int r = 3; r >= 0; r--)
                        if ((pre & ~noRoom) & (1u << r)) {
                            noRoom |= 1u << r;
                            break;
                        }
                }
                continue;
            }
            first = n;
            bad = 0;
            n = build_register_combiners(def, n, stageModes, use, &bad);
            bad &= ~noRoom;
            if (!(bad & ~pre))
                break;
            pre |= bad;
        }
        def.PSCombinerCount = PS_COMBINERCOUNT(n, PS_COMBINERCOUNT_MUX_MSB | PS_COMBINERCOUNT_UNIQUE_C0 |
                                                  PS_COMBINERCOUNT_UNIQUE_C1);
        def.PSC0Mapping = PS_CONSTANTMAPPING(15, 15, 15, 15, 15, 15, 15, 15);   // set directly below
        def.PSC1Mapping = PS_CONSTANTMAPPING(15, 15, 15, 15, 15, 15, 15, 15);
        def.PSFinalCombinerConstants = PS_FINALCOMBINERCONSTANTS(15, 15, PS_GLOBALFLAGS_NO_TEXMODE_ADJUST);
        def.PSTextureModes = PS_TEXTUREMODES(stageModes[0], stageModes[1], stageModes[2], stageModes[3]);
        def.PSCompareMode = g_texShader.compareMode;
        def.PSDotMapping = g_texShader.dotMapping;
        def.PSInputTexture = g_texShader.inputTexture;
        DWORD h = program_for(def);
        if (h != s_current) {
            D3DDevice_SetPixelShader(h);
            s_current = h;
        }
        set_register_combiner_constants(first, n - first);
        push_texture_shader_state();
        return;
    }
    int unitStage[kMaxUnits] = { 0, 0, 0, 0 };
    for (int k = 0; k < nTex; k++) {
        Stage rgb, alpha;
        unitStage[k] = n;                 // after any pre-stages above
        const TexUnit &tu = c->unit[units[k]];
        unit_combiner(tu, bases[k], PS_REGISTER_T0 + stages[k], prev, rgb, alpha);
        // NV_texture_env_combine4 ADD_SIGNED with scale 4: the four operands
        // leave no input to take the -0.5 and no output mapping has x4 with
        // a bias, so the sum goes to R0 as it is and a second stage makes
        // (R0 - 0.5) * 4 (a sum past 1 is clamped there; the result clamps
        // at 1 from 0.75 on anyway).
        bool fixRgb = tu.envMode == GL_COMBINE4_NV && tu.combineRGB == GL_ADD_SIGNED && tu.rgbScale == 4;
        bool fixAlpha = tu.envMode == GL_COMBINE4_NV && tu.combineAlpha == GL_ADD_SIGNED && tu.alphaScale == 4;
        if (fixRgb)
            rgb.outputs = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        if (fixAlpha)
            alpha.outputs = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        def.PSRGBInputs[n] = rgb.inputs;
        def.PSRGBOutputs[n] = rgb.outputs;
        def.PSAlphaInputs[n] = alpha.inputs;
        def.PSAlphaOutputs[n] = alpha.outputs;
        n++;
        if ((fixRgb || fixAlpha) && n < 8) {
            DWORD rIn = PS_REGISTER_R0 | (fixRgb ? PS_INPUTMAPPING_HALFBIAS_NORMAL : PS_INPUTMAPPING_UNSIGNED_IDENTITY);
            DWORD aIn = PS_REGISTER_R0 | ALPHA |
                        (fixAlpha ? PS_INPUTMAPPING_HALFBIAS_NORMAL : PS_INPUTMAPPING_UNSIGNED_IDENTITY);
            def.PSRGBInputs[n] = PS_COMBINERINPUTS(rIn, ONE, ZERO, ZERO);
            def.PSRGBOutputs[n] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0,
                                                     fixRgb ? PS_COMBINEROUTPUT_SHIFTLEFT_2 : 0);
            def.PSAlphaInputs[n] = PS_COMBINERINPUTS(aIn, ONE | ALPHA, ZERO | ALPHA, ZERO | ALPHA);
            def.PSAlphaOutputs[n] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0,
                                                       fixAlpha ? PS_COMBINEROUTPUT_SHIFTLEFT_2 : 0);
            n++;
        }
        prev = PS_REGISTER_R0;
    }
    if (n == 0) {
        // No texturing: R0 = primary colour.
        def.PSRGBInputs[0] = PS_COMBINERINPUTS(primary, ONE, ZERO, ZERO);
        def.PSRGBOutputs[0] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        def.PSAlphaInputs[0] = PS_COMBINERINPUTS(primary | ALPHA, ONE, ZERO, ZERO);
        def.PSAlphaOutputs[0] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        n = 1;
    }
    if (s_pointCoverage >= 0) {
        // Round smooth points: R0.a *= the disc's coverage.
        DWORD treg = PS_REGISTER_T0 + (DWORD)s_pointCoverage;
        def.PSRGBInputs[n] = PS_COMBINERINPUTS(PS_REGISTER_R0, ONE, ZERO, ZERO);
        def.PSRGBOutputs[n] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        def.PSAlphaInputs[n] = PS_COMBINERINPUTS(PS_REGISTER_R0 | ALPHA, treg | ALPHA, ZERO, ZERO);
        def.PSAlphaOutputs[n] = PS_COMBINEROUTPUTS(PS_REGISTER_DISCARD, PS_REGISTER_DISCARD, PS_REGISTER_R0, 0);
        n++;
    }
    def.PSCombinerCount = PS_COMBINERCOUNT(n, PS_COMBINERCOUNT_MUX_MSB | PS_COMBINERCOUNT_UNIQUE_C0 |
                                              PS_COMBINERCOUNT_UNIQUE_C1);
    def.PSC0Mapping = PS_CONSTANTMAPPING(0, 1, 2, 3, 4, 5, 6, 7);
    def.PSC1Mapping = PS_CONSTANTMAPPING(8, 8, 8, 8, 8, 8, 8, 8);
    def.PSFinalCombinerConstants = PS_FINALCOMBINERCONSTANTS(9, 10, PS_GLOBALFLAGS_NO_TEXMODE_ADJUST);

    // Final combiner: colour = fog ? lerp(fogColour, sum, f) : sum, where
    // sum = R0 (+ V1 when the secondary colour is added). Alpha = R0.a.
    // GL 1.4 colour sum: lit, the separate specular colour; unlit, the
    // secondary colour when GL_COLOR_SUM is on.
    // A vertex program writes the secondary colour itself: GL_COLOR_SUM adds it.
    bool colorSum = g_raster.active ? false
                  : vp_active() ? c->colorSum
                  : c->lighting ? c->colorControl == GL_SEPARATE_SPECULAR_COLOR : c->colorSum;
    DWORD sum = colorSum ? PS_REGISTER_V1R0_SUM : PS_REGISTER_R0;
    // Pixel rectangles are fogged at the raster distance: the factor comes in
    // the final combiner's C0 alpha instead of the interpolated fog value.
    DWORD fogFactor = g_raster.active ? (PS_REGISTER_C0 | ALPHA) : (PS_REGISTER_FOG | ALPHA);
    if (c->fog)
        def.PSFinalCombinerInputsABCD =
            PS_COMBINERINPUTS(fogFactor, sum, PS_REGISTER_FOG, ZERO);
    else
        def.PSFinalCombinerInputsABCD = PS_COMBINERINPUTS(ZERO, ZERO, ZERO, sum);
    def.PSFinalCombinerInputsEFG =
        PS_COMBINERINPUTS(ZERO, ZERO, PS_REGISTER_R0 | ALPHA, PS_FINALCOMBINERSETTING_CLAMP_SUM);

    def.PSTextureModes = PS_TEXTUREMODES(stageModes[0], stageModes[1], stageModes[2], stageModes[3]);
    // CLIPPLANE stages discard where a coordinate < 0 (user clip planes);
    // texture shader cull modes may flip that per coordinate.
    def.PSCompareMode = g_texShader.compareMode;
    def.PSDotMapping = g_texShader.dotMapping;
    def.PSInputTexture = g_texShader.inputTexture;

    DWORD h = program_for(def);
    if (h != s_current) {
        D3DDevice_SetPixelShader(h);
        s_current = h;
    }
    // GL_TEXTURE_ENV_COLOR of each unit -> its combiner stage's C0 (stage i
    // reads constant i: past the depth and shadow pre-stages, not unit k's).
    for (int k = 0; k < nTex; k++) {
        const GLfloat *ec = c->unit[units[k]].envColor;
        D3DDevice_SetPixelShaderConstant((DWORD)unitStage[k], ec, 1);
    }
    if (g_raster.active && c->fog) {
        GLfloat f[4] = { 0.0f, 0.0f, 0.0f, g_raster.fogFactor };
        D3DDevice_SetPixelShaderConstant(9, f, 1);     // final combiner C0
    }
    push_texture_shader_state();
}

} // namespace xgl
