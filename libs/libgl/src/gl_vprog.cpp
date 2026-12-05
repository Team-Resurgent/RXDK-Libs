/*
 * libgl: GL_ARB_vertex_program on the NV2A's vertex shader.
 *
 * A program string is parsed (the ARB grammar: ATTRIB/PARAM/TEMP/ADDRESS/
 * OUTPUT/ALIAS, the 27 instructions, swizzles, masks, relative addressing,
 * state bindings) and compiled straight to NV2A vertex microcode -- the
 * format libxgraphics' assembler produces and D3D's CreateVertexShader
 * takes ("x " header, four dwords an instruction). Most ARB instructions
 * are one hardware instruction (the NV2A is the NV20 the ARB language was
 * modelled on); EX2/LG2/POW are range-reduced polynomials around the
 * hardware's EXP/LOG, FLR/FRC per-component EXP, SWZ one MAD on a
 * (0, 1, -1) constant, XPD a MUL and a MAD. The hardware reads one
 * constant and one input register an instruction: other operands go
 * through spare temporaries first.
 *
 * Program parameters (literals, program.env/local, state bindings) get
 * constant slots (c-96..c95 without c-38/c-37, which are the viewport
 * scale/offset registers); they are uploaded before each draw. Positions
 * end with the assembler's own screen-space epilogue; the viewport
 * registers are then given GL's depth range and orientation.
 *
 * Draws with a program run through the Begin/End path (array draws use
 * glArrayElement), which writes generic attributes straight into the
 * hardware's input registers: generic attribute n aliases GL's
 * conventional attributes as NV_vertex_program does (0 position, 2 normal,
 * 3 colour, 4 secondary colour, 5 fog coordinate, 8-11 texture
 * coordinates 0-3).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

namespace xgl {

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

static const int kVpEnvParams = 96, kVpLocalParams = 96;
static const int kVpMaxInstructions = 128;            // ARB instructions
static const int kVpNativeSlots = 136;                // NV2A instruction slots
static const int kVpTemps = 12;                       // r0..r11
static const int kVpSlots = 192;                      // c-96..c95
static const int kVpMaxParams = 96;
static const int kVpMaxAttribs = 16;

// Hardware input register of generic attribute n (NV_vertex_program's
// aliasing on the NV2A's register layout).
static const uint8_t kGenericReg[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 8 };

// ---------------------------------------------------------------------------
// Microcode
// ---------------------------------------------------------------------------

enum { MAC_NOP, MAC_MOV, MAC_MUL, MAC_ADD, MAC_MAD, MAC_DP3, MAC_DPH, MAC_DP4, MAC_DST, MAC_MIN, MAC_MAX,
       MAC_SLT, MAC_SGE, MAC_ARL };
enum { ILU_NOP, ILU_MOV, ILU_RCP, ILU_RCC, ILU_RSQ, ILU_EXP, ILU_LOG, ILU_LIT };
enum { MX_R = 1, MX_V = 2, MX_C = 3 };
enum { OUT_POS = 0, OUT_D0 = 3, OUT_D1 = 4, OUT_FOG = 5, OUT_PTS = 6, OUT_B0 = 7, OUT_B1 = 8, OUT_T0 = 9 };

// A hardware operand.
struct HOp {
    uint8_t mux;                      // MX_R / MX_V / MX_C
    uint8_t reg;                      // temp, input register, or constant slot (c + 96)
    uint8_t swz[4];
    bool neg;
    bool rel;                         // constant: + a0.x
};

// libxgraphics' standard epilogue: oPos = r12 * c-38 / r12.w + c-37
// (the NV2A viewport scale and offset), as {x, y, z, w} dwords.
static const DWORD kEpilogue[8] = {
    0x00000000, 0x0647401b, 0xc4361bff, 0x1078e800,
    0x00000000, 0x0087601b, 0xc400286c, 0x3070e800
};

// ---------------------------------------------------------------------------
// Programs
// ---------------------------------------------------------------------------

enum ParamKind : uint8_t { P_LITERAL, P_ENV, P_LOCAL, P_STATE };

enum StateKind : uint8_t {
    S_MATERIAL, S_LIGHT, S_LIGHTMODEL_AMBIENT, S_LIGHTMODEL_SCENE, S_LIGHTPROD, S_TEXGEN, S_FOG_COLOR,
    S_FOG_PARAMS, S_CLIP, S_POINT_SIZE, S_POINT_ATTEN, S_MATRIX,
    S_TEXSCALE                        // libgl's own: unit a's coordinate scale (texture_coord_scale)
};
// Matrices: which, its index, the modifier and the row.
enum { MX_MODELVIEW, MX_PROJECTION, MX_MVP, MX_TEXTURE, MX_PROGRAM, MX_PALETTE };
enum { MOD_NONE, MOD_INVERSE, MOD_TRANSPOSE, MOD_INVTRANS };

struct VpParam {
    ParamKind kind;
    StateKind state;
    int8_t a, b, c, d;                // state arguments (see param_value)
    int16_t index;                    // env/local index
    GLfloat v[4];                     // literal
};

struct VpProgram {
    GLuint name;
    char *source;
    GLsizei length;
    GLfloat local[kVpLocalParams][4];
    bool loaded;                      // a program string was accepted
    bool pointSize;                   // compiled with GL_VERTEX_PROGRAM_POINT_SIZE
    char *arbSource;                  // the ARB text it was compiled from
    int arbLength;
    struct VspCode *vsp;              // a vertex state program (run on the CPU)
    bool native;                      // it fits the hardware
    bool texScaled;                   // its microcode applies the texture coordinate scaling
    struct VInsn *cpuInsn;            // !native: the instructions, run on the CPU (vp_cpu_draw)
    int cpuCount;
    bool positionInvariant;
    uint8_t matrixIndexAttr;          // vertex.matrixindex: 1 + the generic attribute whose register it takes, 0 none
    DWORD *ucode;                     // header + microcode
    int ucodeInstr;
    VpParam slot[kVpSlots];
    uint8_t slotUsed[kVpSlots];
    int instructions, nativeInstructions, temporaries, nativeTemporaries;
    int parameters, attribs, addressRegs;
    DWORD handle;                     // the shader (immediate-mode declaration)
};

static VpProgram *s_default;          // program object 0

static void program_release(VpProgram *p)
{
    arrays_forget_program(p);
    if (p->handle) {
        if (g_ctx->currentShader == p->handle) {
            g_ctx->currentShader = 0;
            D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        }
        D3DDevice_DeleteVertexShader(p->handle);
        p->handle = 0;
    }
    free(p->ucode);
    p->ucode = nullptr;
    free(p->cpuInsn);
    p->cpuInsn = nullptr;
    p->cpuCount = 0;
}

static VpProgram *program_new(GLuint name)
{
    VpProgram *p = (VpProgram *)calloc(1, sizeof(VpProgram));
    if (p)
        p->name = name;
    return p;
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

enum TokKind { T_EOF, T_IDENT, T_NUM, T_PUNCT, T_BAD };

struct Token {
    TokKind kind;
    int pos, len;
    double num;
    bool integer;                     // a number with no fraction or exponent
    char ch;                          // T_PUNCT
};

struct Build;
static void fail(Build &b, int pos, const char *msg);

struct Sym {
    char name[48];
    enum Kind { ATTRIB, PARAM, TEMP, ADDRESS, OUTPUT } kind;
    int reg;                          // input/output register, temp, first constant slot
    int count;                        // PARAM arrays: elements (0: a single parameter)
};

struct VSrc {
    uint8_t file;                     // F_TEMP, F_ATTR, F_CONST
    uint8_t reg;
    uint8_t swz[4];
    bool neg;
    bool rel;
    uint8_t swzCount;                 // 1 (scalar suffix) or 4
};
struct VDst {
    uint8_t file;                     // F_TEMP, F_OUT, F_ADDR, F_CONST (state programs)
    uint8_t reg;
    uint8_t mask;                     // x = 8, y = 4, z = 2, w = 1
    bool rel;
};
enum { F_TEMP = 1, F_ATTR, F_CONST, F_OUT, F_ADDR };

enum Op {
    OP_ABS, OP_ADD, OP_ARL, OP_DP3, OP_DP4, OP_DPH, OP_DST, OP_EX2, OP_EXP, OP_FLR, OP_FRC, OP_LG2,
    OP_LIT, OP_LOG, OP_MAD, OP_MAX, OP_MIN, OP_MOV, OP_MUL, OP_POW, OP_RCP, OP_RSQ, OP_SGE, OP_SLT,
    OP_SUB, OP_SWZ, OP_XPD, OP_RCC, OP_COUNT
};
static const struct {
    const char *name;
    uint8_t nsrc;
    bool scalar;                      // sources take a scalar suffix
} kOps[OP_COUNT] = {
    { "ABS", 1, false }, { "ADD", 2, false }, { "ARL", 1, true }, { "DP3", 2, false }, { "DP4", 2, false },
    { "DPH", 2, false }, { "DST", 2, false }, { "EX2", 1, true }, { "EXP", 1, true }, { "FLR", 1, false },
    { "FRC", 1, false }, { "LG2", 1, true }, { "LIT", 1, false }, { "LOG", 1, true }, { "MAD", 3, false },
    { "MAX", 2, false }, { "MIN", 2, false }, { "MOV", 1, false }, { "MUL", 2, false }, { "POW", 2, true },
    { "RCP", 1, true }, { "RSQ", 1, true }, { "SGE", 2, false }, { "SLT", 2, false }, { "SUB", 2, false },
    { "SWZ", 1, false }, { "XPD", 2, false },
    { "RCC", 1, true },               // NV_vertex_program1_1 only (s_allowRcc)
};

// NV_vertex_program1_1's RCC: translated NV programs only (an ARB program
// has no such instruction).
static bool s_allowRcc;

struct VInsn {
    uint8_t op;
    VDst d;
    VSrc s[3];
    int8_t ext[4];                    // SWZ: 0..3 = x..w, 4 = zero, 5 = one
    bool extNeg[4];
};

struct Build {
    VpProgram *prog;
    const char *src;
    int n, pos;
    Token tok;
    bool err;
    int errPos;
    char msg[96];
    Sym syms[160];
    int nsyms;
    int temps, addressRegs, attribCount;
    uint16_t attribRegs;              // input registers read
    uint16_t genericUsed, conventionalUsed;   // aliasing check (generic index bits)
    bool positionInvariant;
    bool writesPosition;
    VInsn insn[kVpMaxInstructions];
    int ninsn;
    // code
    DWORD code[kVpNativeSlots * 4];
    int ncode;
    int scratchNext, scratchFirst, scratchMax;
    bool pointSize;                   // GL_VERTEX_PROGRAM_POINT_SIZE: result.pointsize is used
    bool stateProgram;                // NV vertex state program: c[] are destinations
    bool overNative;                  // needs more temporaries than the NV2A has
    // Texture coordinates scaled for the storage libgl gives the bound
    // texture (padded, linear, shadow r): result.texcoord[u] goes to
    // temporary texTemp[u], multiplied into the output at the end.
    bool texScale;
    int8_t texTemp[4];
    uint8_t matrixIndexAttr;          // as VpProgram's
};

static void fail(Build &b, int pos, const char *msg)
{
    if (b.err)
        return;
    b.err = true;
    b.errPos = pos;
    snprintf(b.msg, sizeof(b.msg), "%s", msg);
}

static bool is_id0(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$'; }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static void next(Build &b)
{
    const char *s = b.src;
    // whitespace and comments
    for (;;) {
        while (b.pos < b.n && (s[b.pos] == ' ' || s[b.pos] == '\t' || s[b.pos] == '\n' || s[b.pos] == '\r'))
            b.pos++;
        if (b.pos < b.n && s[b.pos] == '#') {
            while (b.pos < b.n && s[b.pos] != '\n')
                b.pos++;
            continue;
        }
        break;
    }
    Token &t = b.tok;
    t.pos = b.pos;
    if (b.pos >= b.n) {
        t.kind = T_EOF;
        t.len = 0;
        return;
    }
    char c = s[b.pos];
    if (is_id0(c)) {
        int e = b.pos + 1;
        while (e < b.n && (is_id0(s[e]) || is_digit(s[e])))
            e++;
        t.kind = T_IDENT;
        t.len = e - b.pos;
        b.pos = e;
        return;
    }
    if (is_digit(c) ||
        (c == '.' && b.pos + 1 < b.n && is_digit(s[b.pos + 1]) && !(b.pos > 0 && s[b.pos - 1] == '.'))) {
        int e = b.pos;
        bool integer = true;
        while (e < b.n && is_digit(s[e]))
            e++;
        if (e < b.n && s[e] == '.' && !(e + 1 < b.n && s[e + 1] == '.')) {   // not "0..3"
            integer = false;
            e++;
            while (e < b.n && is_digit(s[e]))
                e++;
        }
        if (e < b.n && (s[e] == 'e' || s[e] == 'E')) {
            int f = e + 1;
            if (f < b.n && (s[f] == '+' || s[f] == '-'))
                f++;
            if (f < b.n && is_digit(s[f])) {
                integer = false;
                e = f;
                while (e < b.n && is_digit(s[e]))
                    e++;
            }
        }
        char buf[64];
        int len = e - b.pos < 63 ? e - b.pos : 63;
        memcpy(buf, s + b.pos, len);
        buf[len] = 0;
        t.kind = T_NUM;
        t.num = strtod(buf, nullptr);
        t.integer = integer;
        t.len = e - b.pos;
        b.pos = e;
        return;
    }
    t.kind = T_PUNCT;
    t.ch = c;
    t.len = 1;
    b.pos++;
}

static bool is(const Build &b, const char *word)
{
    return b.tok.kind == T_IDENT && (int)strlen(word) == b.tok.len && !memcmp(b.src + b.tok.pos, word, b.tok.len);
}
static bool punct(const Build &b, char c) { return b.tok.kind == T_PUNCT && b.tok.ch == c; }

static bool accept(Build &b, char c)
{
    if (!punct(b, c))
        return false;
    next(b);
    return true;
}
static void expect(Build &b, char c)
{
    if (!accept(b, c)) {
        char m[32];
        snprintf(m, sizeof(m), "'%c' expected", c);
        fail(b, b.tok.pos, m);
    }
}
static bool accept_word(Build &b, const char *w)
{
    if (!is(b, w))
        return false;
    next(b);
    return true;
}
static void expect_word(Build &b, const char *w)
{
    if (!accept_word(b, w)) {
        char m[64];
        snprintf(m, sizeof(m), "'%s' expected", w);
        fail(b, b.tok.pos, m);
    }
}

static bool accept_dot_word(Build &b, const char *const *words, int n, int *which)
{
    if (!punct(b, '.'))
        return false;
    int savePos = b.pos;
    Token saveTok = b.tok;
    next(b);
    for (int i = 0; i < n; i++) {
        if (is(b, words[i])) {
            next(b);
            *which = i;
            return true;
        }
    }
    b.pos = savePos;
    b.tok = saveTok;
    return false;
}

static int expect_int(Build &b)
{
    if (b.tok.kind != T_NUM || !b.tok.integer) {
        fail(b, b.tok.pos, "integer expected");
        return 0;
    }
    int v = (int)b.tok.num;
    next(b);
    return v;
}

static int bracket_int(Build &b)
{
    expect(b, '[');
    int v = expect_int(b);
    expect(b, ']');
    return v;
}

// ---------------------------------------------------------------------------
// Symbols
// ---------------------------------------------------------------------------

static Sym *find_sym(Build &b, int pos, int len)
{
    for (int i = 0; i < b.nsyms; i++)
        if ((int)strlen(b.syms[i].name) == len && !memcmp(b.syms[i].name, b.src + pos, len))
            return &b.syms[i];
    return nullptr;
}

// "undeclared name 'x'": the message names the token.
static void fail_undeclared(Build &b, int pos, int namePos, int nameLen)
{
    if (b.err)
        return;
    char m[96];
    if (nameLen > 48) nameLen = 48;
    snprintf(m, sizeof(m), "undeclared name '%.*s'", nameLen, b.src + namePos);
    fail(b, pos, m);
}

static bool reserved(const char *w, int len)
{
    static const char *words[] = { "ABS", "ADD", "ADDRESS", "ALIAS", "ARL", "ATTRIB", "DP3", "DP4", "DPH",
                                   "DST", "END", "EX2", "EXP", "FLR", "FRC", "LG2", "LIT", "LOG", "MAD",
                                   "MAX", "MIN", "MOV", "MUL", "OPTION", "OUTPUT", "PARAM", "POW", "RCP",
                                   "RSQ", "SGE", "SLT", "SUB", "SWZ", "TEMP", "XPD", "program", "result",
                                   "state", "vertex" };
    for (const char *r : words)
        if ((int)strlen(r) == len && !memcmp(r, w, len))
            return true;
    return false;
}

static Sym *new_sym(Build &b, Sym::Kind kind)
{
    if (b.tok.kind != T_IDENT) {
        fail(b, b.tok.pos, "identifier expected");
        return nullptr;
    }
    if (reserved(b.src + b.tok.pos, b.tok.len)) {
        fail(b, b.tok.pos, "reserved word");
        return nullptr;
    }
    if (find_sym(b, b.tok.pos, b.tok.len)) {
        fail(b, b.tok.pos, "name already declared");
        return nullptr;
    }
    if (b.nsyms >= (int)(sizeof(b.syms) / sizeof(b.syms[0])) || b.tok.len >= (int)sizeof(b.syms[0].name)) {
        fail(b, b.tok.pos, "too many names");
        return nullptr;
    }
    Sym &s = b.syms[b.nsyms++];
    memcpy(s.name, b.src + b.tok.pos, b.tok.len);
    s.name[b.tok.len] = 0;
    s.kind = kind;
    s.reg = 0;
    s.count = 0;
    next(b);
    return &s;
}

// ---------------------------------------------------------------------------
// Parameters
// ---------------------------------------------------------------------------

static bool same_param(const VpParam &x, const VpParam &y)
{
    if (x.kind != y.kind)
        return false;
    switch (x.kind) {
    case P_LITERAL: return !memcmp(x.v, y.v, sizeof(x.v));
    case P_ENV: case P_LOCAL: return x.index == y.index;
    default: return x.state == y.state && x.a == y.a && x.b == y.b && x.c == y.c && x.d == y.d;
    }
}

// Constant slots: c-36..c95 first, then c-96..c-39 (c-38, c-37 are the
// viewport registers).
static bool slot_free_run(const Build &b, int first, int count)
{
    for (int i = first; i < first + count; i++)
        if (i >= kVpSlots || i == 58 || i == 59 || b.prog->slotUsed[i] || (b.positionInvariant && i < 4))
            return false;
    return true;
}

static int alloc_slots(Build &b, int count, int pos)
{
    // c0..c95 first: the fixed-function pipeline keeps state in the
    // negative constants that D3D writes only once.
    for (int first = 96; first + count <= kVpSlots; first++)
        if (slot_free_run(b, first, count))
            return first;
    for (int first = 60; first + count <= kVpSlots; first++)
        if (slot_free_run(b, first, count))
            return first;
    for (int first = 0; first + count <= 58; first++)
        if (slot_free_run(b, first, count))
            return first;
    fail(b, pos, "too many program parameters");
    return -1;
}

// A slot holding `p` (shared with an equal single parameter).
static int param_slot(Build &b, const VpParam &p, int pos)
{
    for (int i = 0; i < kVpSlots; i++)
        if (b.prog->slotUsed[i] == 1 && same_param(b.prog->slot[i], p))
            return i;
    int s = alloc_slots(b, 1, pos);
    if (s < 0)
        return 0;
    b.prog->slot[s] = p;
    b.prog->slotUsed[s] = 1;
    return s;
}

static VpParam literal(GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    VpParam p;
    memset(&p, 0, sizeof(p));
    p.kind = P_LITERAL;
    p.v[0] = x; p.v[1] = y; p.v[2] = z; p.v[3] = w;
    return p;
}

static double signed_float(Build &b)
{
    double sign = 1.0;
    if (accept(b, '-'))
        sign = -1.0;
    else
        accept(b, '+');
    if (b.tok.kind != T_NUM) {
        fail(b, b.tok.pos, "number expected");
        return 0.0;
    }
    double v = b.tok.num * sign;
    next(b);
    return v;
}

// {x[, y[, z[, w]]]} (missing: 0, 0, 1) or a scalar (replicated).
static VpParam constant(Build &b, bool scalarReplicates)
{
    if (accept(b, '{')) {
        GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        int n = 0;
        do {
            if (n >= 4) {
                fail(b, b.tok.pos, "too many components");
                break;
            }
            v[n++] = (GLfloat)signed_float(b);
        } while (accept(b, ','));
        expect(b, '}');
        return literal(v[0], v[1], v[2], v[3]);
    }
    GLfloat x = (GLfloat)signed_float(b);
    return scalarReplicates ? literal(x, x, x, x) : literal(x, 0.0f, 0.0f, 1.0f);
}

// state.matrix.<name>[.modifier][.row[a]|.row[a..b]] -> rows [first, last]
static void parse_matrix(Build &b, VpParam &p, int &first, int &last)
{
    p.kind = P_STATE;
    p.state = S_MATRIX;
    expect(b, '.');
    int which = 0, index = 0;
    if (accept_word(b, "modelview")) {
        which = MX_MODELVIEW;
        if (punct(b, '[')) {
            // ARB_vertex_blend: modelview[1..3] are the blend modelviews
            // (MAX_VERTEX_UNITS_ARB 4).
            int pos = b.tok.pos;
            index = bracket_int(b);
            if (index < 0 || index > 3)
                fail(b, pos, "modelview matrix index out of range");
        }
    } else if (accept_word(b, "projection")) {
        which = MX_PROJECTION;
    } else if (accept_word(b, "mvp")) {
        which = MX_MVP;
    } else if (accept_word(b, "texture")) {
        which = MX_TEXTURE;
        if (punct(b, '[')) {
            int pos = b.tok.pos;
            index = bracket_int(b);
            if (index < 0 || index >= kMaxUnits)
                fail(b, pos, "texture matrix index out of range");
        }
    } else if (accept_word(b, "program")) {
        which = MX_PROGRAM;
        int pos = b.tok.pos;
        index = bracket_int(b);
        if (index < 0 || index >= kProgramMatrices)
            fail(b, pos, "program matrix index out of range");
    } else if (accept_word(b, "palette")) {
        // ARB_matrix_palette: palette[n], n < MAX_PALETTE_MATRICES_ARB.
        which = MX_PALETTE;
        int pos = b.tok.pos;
        index = bracket_int(b);
        if (index < 0 || index >= kPaletteMatrices)
            fail(b, pos, "palette matrix index out of range");
    } else {
        fail(b, b.tok.pos, "matrix name expected");
    }
    int mod = MOD_NONE;
    first = 0;
    last = 3;
    while (!b.err && accept(b, '.')) {
        if (accept_word(b, "inverse")) mod = MOD_INVERSE;
        else if (accept_word(b, "transpose")) mod = MOD_TRANSPOSE;
        else if (accept_word(b, "invtrans")) mod = MOD_INVTRANS;
        else if (accept_word(b, "row")) {
            expect(b, '[');
            first = last = expect_int(b);
            if (accept(b, '.')) {
                expect(b, '.');
                last = expect_int(b);
            }
            expect(b, ']');
            if (first < 0 || last > 3 || last < first)
                fail(b, b.tok.pos, "bad matrix row range");
            break;
        } else {
            fail(b, b.tok.pos, "matrix modifier or row expected");
        }
    }
    p.a = (int8_t)which;
    p.b = (int8_t)index;
    p.c = (int8_t)mod;
}

static int face_suffix(Build &b)
{
    if (accept_word(b, "front")) { expect(b, '.'); return 0; }
    if (accept_word(b, "back")) { expect(b, '.'); return 1; }
    return 0;
}

// The binding after "state": one parameter, or (matrices) rows.
static int parse_state(Build &b, VpParam *out, int max)
{
    VpParam p;
    memset(&p, 0, sizeof(p));
    p.kind = P_STATE;
    expect(b, '.');
    if (b.err)
        return 0;
    if (accept_word(b, "material")) {
        p.state = S_MATERIAL;
        expect(b, '.');
        p.a = (int8_t)face_suffix(b);
        static const char *props[] = { "ambient", "diffuse", "specular", "emission", "shininess" };
        int k = -1;
        for (int i = 0; i < 5; i++)
            if (accept_word(b, props[i])) { k = i; break; }
        if (k < 0)
            fail(b, b.tok.pos, "material property expected");
        p.b = (int8_t)k;
    } else if (accept_word(b, "light")) {
        p.state = S_LIGHT;
        int pos = b.tok.pos;
        p.a = (int8_t)bracket_int(b);
        if (p.a < 0 || p.a > 7)
            fail(b, pos, "light index out of range");
        expect(b, '.');
        static const char *props[] = { "ambient", "diffuse", "specular", "position", "attenuation", "spot", "half" };
        int k = -1;
        for (int i = 0; i < 7; i++)
            if (accept_word(b, props[i])) { k = i; break; }
        if (k == 5) {
            expect(b, '.');
            expect_word(b, "direction");
        }
        if (k < 0)
            fail(b, b.tok.pos, "light property expected");
        p.b = (int8_t)k;
    } else if (accept_word(b, "lightmodel")) {
        expect(b, '.');
        if (accept_word(b, "ambient")) {
            p.state = S_LIGHTMODEL_AMBIENT;
        } else {
            p.state = S_LIGHTMODEL_SCENE;
            p.a = (int8_t)face_suffix(b);
            expect_word(b, "scenecolor");
        }
    } else if (accept_word(b, "lightprod")) {
        p.state = S_LIGHTPROD;
        int pos = b.tok.pos;
        p.a = (int8_t)bracket_int(b);
        if (p.a < 0 || p.a > 7)
            fail(b, pos, "light index out of range");
        expect(b, '.');
        p.b = (int8_t)face_suffix(b);
        static const char *props[] = { "ambient", "diffuse", "specular" };
        int k = -1;
        for (int i = 0; i < 3; i++)
            if (accept_word(b, props[i])) { k = i; break; }
        if (k < 0)
            fail(b, b.tok.pos, "light product property expected");
        p.c = (int8_t)k;
    } else if (accept_word(b, "texgen")) {
        p.state = S_TEXGEN;
        if (punct(b, '[')) {
            int pos = b.tok.pos;
            p.a = (int8_t)bracket_int(b);
            if (p.a < 0 || p.a >= kMaxUnits)
                fail(b, pos, "texture unit out of range");
        }
        expect(b, '.');
        if (accept_word(b, "eye")) p.b = 0;
        else if (accept_word(b, "object")) p.b = 1;
        else fail(b, b.tok.pos, "eye or object expected");
        expect(b, '.');
        static const char *coords[] = { "s", "t", "r", "q" };
        int k = -1;
        for (int i = 0; i < 4; i++)
            if (accept_word(b, coords[i])) { k = i; break; }
        if (k < 0)
            fail(b, b.tok.pos, "s, t, r or q expected");
        p.c = (int8_t)k;
    } else if (accept_word(b, "fog")) {
        expect(b, '.');
        if (accept_word(b, "color")) p.state = S_FOG_COLOR;
        else if (accept_word(b, "params")) p.state = S_FOG_PARAMS;
        else fail(b, b.tok.pos, "color or params expected");
    } else if (accept_word(b, "clip")) {
        p.state = S_CLIP;
        int pos = b.tok.pos;
        p.a = (int8_t)bracket_int(b);
        if (p.a < 0 || p.a >= 6)
            fail(b, pos, "clip plane index out of range");
        expect(b, '.');
        expect_word(b, "plane");
    } else if (accept_word(b, "point")) {
        expect(b, '.');
        if (accept_word(b, "size")) p.state = S_POINT_SIZE;
        else if (accept_word(b, "attenuation")) p.state = S_POINT_ATTEN;
        else fail(b, b.tok.pos, "size or attenuation expected");
    } else if (accept_word(b, "matrix")) {
        int first, last;
        parse_matrix(b, p, first, last);
        int n = 0;
        for (int r = first; r <= last && n < max; r++) {
            out[n] = p;
            out[n].d = (int8_t)r;
            n++;
        }
        return n;
    } else {
        fail(b, b.tok.pos, "state binding expected");
    }
    out[0] = p;
    return 1;
}

// program.env[a] / program.env[a..b] / program.local[...]
static int parse_program_param(Build &b, VpParam *out, int max)
{
    expect(b, '.');
    VpParam p;
    memset(&p, 0, sizeof(p));
    int limit = 0;
    if (accept_word(b, "env")) { p.kind = P_ENV; limit = kVpEnvParams; }
    else if (accept_word(b, "local")) { p.kind = P_LOCAL; limit = kVpLocalParams; }
    else { fail(b, b.tok.pos, "env or local expected"); return 0; }
    expect(b, '[');
    int pos = b.tok.pos;
    int first = expect_int(b), last = first;
    if (accept(b, '.')) {
        expect(b, '.');
        last = expect_int(b);
    }
    expect(b, ']');
    if (first < 0 || last >= limit || last < first) {
        fail(b, pos, "program parameter index out of range");
        return 0;
    }
    int n = 0;
    for (int i = first; i <= last && n < max; i++) {
        out[n] = p;
        out[n].index = (int16_t)i;
        n++;
    }
    return n;
}

// One item of a parameter binding: rows/ranges allowed when `multi`.
static int parse_param_item(Build &b, VpParam *out, int max, bool multi, bool scalarReplicates)
{
    int pos = b.tok.pos;
    int n = 0;
    if (accept_word(b, "state"))
        n = parse_state(b, out, max);
    else if (accept_word(b, "program"))
        n = parse_program_param(b, out, max);
    else {
        out[0] = constant(b, scalarReplicates);
        n = 1;
    }
    if (!multi && n > 1)
        fail(b, pos, "a single parameter expected");
    return n;
}

// ---------------------------------------------------------------------------
// Attributes and results
// ---------------------------------------------------------------------------

// vertex.<attribute> -> input register.
static int parse_vertex_attrib(Build &b)
{
    expect(b, '.');
    int pos = b.tok.pos;
    int reg = -1, generic = -1;   // generic: the generic index it aliases
    if (accept_word(b, "position")) { reg = 0; generic = 0; }
    else if (accept_word(b, "weight")) {
        // weight[n]: weights n..n+3, n a multiple of four below
        // MAX_VERTEX_UNITS_ARB (4): only 0.
        if (punct(b, '[') && bracket_int(b) != 0)
            fail(b, pos, "vertex.weight[n]: n must be 0 (MAX_VERTEX_UNITS_ARB is 4)");
        reg = 1; generic = 1;
    } else if (accept_word(b, "normal")) { reg = 2; generic = 2; }
    else if (accept_word(b, "color")) {
        reg = 3; generic = 3;
        static const char *const q[2] = { "primary", "secondary" };
        int k;
        if (accept_dot_word(b, q, 2, &k) && k == 1) { reg = 4; generic = 4; }
    } else if (accept_word(b, "fogcoord")) { reg = 5; generic = 5; }
    else if (accept_word(b, "texcoord")) {
        int u = 0;
        if (punct(b, '['))
            u = bracket_int(b);
        if (u < 0 || u >= kMaxUnits)
            fail(b, pos, "texture coordinate set out of range");
        reg = 9 + u; generic = 8 + u;
    } else if (accept_word(b, "matrixindex")) {
        // ARB_matrix_palette's current matrix indices (as floats). No
        // conventional register holds them: they take the register of a
        // generic attribute the program does not read (12-15, which alias
        // nothing here), fed at glMatrixIndex (vp_send_matrix_index); a
        // later attrib[] of that index is refused as an alias.
        if (punct(b, '[') && bracket_int(b) != 0)
            fail(b, pos, "vertex.matrixindex[n]: n must be 0 (MAX_VERTEX_UNITS_ARB is 4)");
        if (!b.matrixIndexAttr) {
            static const int cand[4] = { 14, 13, 12, 15 };   // registers 15, 14, 13 first (15 is register 8, back specular)
            for (int g : cand)
                if (!(b.genericUsed & (1u << g))) {
                    b.matrixIndexAttr = (uint8_t)(g + 1);
                    break;
                }
            if (!b.matrixIndexAttr) {
                fail(b, pos, "no attribute register left for vertex.matrixindex");
                return 0;
            }
        }
        generic = b.matrixIndexAttr - 1;
        reg = kGenericReg[generic];
    } else if (accept_word(b, "attrib")) {
        int n = bracket_int(b);
        if (n < 0 || n >= kVpMaxAttribs) {
            fail(b, pos, "generic attribute index out of range");
            return 0;
        }
        reg = kGenericReg[n];
        if (b.conventionalUsed & (1u << n))
            fail(b, pos, "generic attribute aliases a conventional attribute in use");
        b.genericUsed |= (uint16_t)(1u << n);
        if (!(b.attribRegs & (1u << reg)))
            b.attribCount++;
        b.attribRegs |= (uint16_t)(1u << reg);
        return reg;
    } else {
        fail(b, pos, "vertex attribute expected");
    }
    if (reg < 0)
        return 0;
    if (generic >= 0) {
        if (b.genericUsed & (1u << generic))
            fail(b, pos, "conventional attribute aliases a generic attribute in use");
        b.conventionalUsed |= (uint16_t)(1u << generic);
    }
    if (!(b.attribRegs & (1u << reg)))
        b.attribCount++;
    b.attribRegs |= (uint16_t)(1u << reg);
    return reg;
}

// result.<output> -> output register.
static int parse_result(Build &b)
{
    expect(b, '.');
    int pos = b.tok.pos;
    if (accept_word(b, "position")) {
        if (b.positionInvariant)
            fail(b, pos, "position is invariant (ARB_position_invariant)");
        return OUT_POS;
    }
    if (accept_word(b, "fogcoord")) return OUT_FOG;
    if (accept_word(b, "pointsize")) return OUT_PTS;
    if (accept_word(b, "texcoord")) {
        int u = 0;
        if (punct(b, '['))
            u = bracket_int(b);
        if (u < 0 || u >= kMaxUnits)
            fail(b, pos, "texture coordinate set out of range");
        return OUT_T0 + u;
    }
    if (accept_word(b, "color")) {
        bool back = false, secondary = false;
        static const char *const faces[2] = { "front", "back" }, *const kinds[2] = { "primary", "secondary" };
        int k;
        if (accept_dot_word(b, faces, 2, &k))
            back = k == 1;
        if (accept_dot_word(b, kinds, 2, &k))
            secondary = k == 1;
        return back ? (secondary ? OUT_B1 : OUT_B0) : (secondary ? OUT_D1 : OUT_D0);
    }
    fail(b, pos, "result binding expected");
    return 0;
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

static void decl_attrib(Build &b)
{
    Sym *s = new_sym(b, Sym::ATTRIB);
    expect(b, '=');
    expect_word(b, "vertex");
    int reg = parse_vertex_attrib(b);
    if (s)
        s->reg = reg;
}

static void decl_param(Build &b)
{
    Sym *s = new_sym(b, Sym::PARAM);
    if (!s)
        return;
    int pos = b.tok.pos;
    bool array = false;
    int declared = -1;
    if (accept(b, '[')) {
        array = true;
        if (!punct(b, ']')) {
            declared = expect_int(b);
            if (declared <= 0 || declared > kVpMaxParams)
                fail(b, pos, "bad array size");
        }
        expect(b, ']');
    }
    expect(b, '=');
    if (b.err)
        return;
    VpParam items[kVpMaxParams];
    int n = 0;
    if (array) {
        expect(b, '{');
        do {
            if (n >= kVpMaxParams) {
                fail(b, b.tok.pos, "too many parameters");
                return;
            }
            n += parse_param_item(b, items + n, kVpMaxParams - n, true, true);
        } while (!b.err && accept(b, ','));
        expect(b, '}');
        if (declared >= 0 && declared != n)
            fail(b, pos, "array size does not match its initializer");
    } else {
        n = parse_param_item(b, items, 1, false, true);
    }
    if (b.err || n <= 0)
        return;
    if (!array) {
        s->reg = param_slot(b, items[0], pos);
        return;
    }
    int first = alloc_slots(b, n, pos);
    if (first < 0)
        return;
    for (int i = 0; i < n; i++) {
        b.prog->slot[first + i] = items[i];
        b.prog->slotUsed[first + i] = 2;          // an array element (not shared)
    }
    s->reg = first;
    s->count = n;
}

static void decl_list(Build &b, Sym::Kind kind)
{
    do {
        Sym *s = new_sym(b, kind);
        if (!s)
            return;
        if (kind == Sym::TEMP) {
            if (b.temps >= kVpTemps) {
                fail(b, b.tok.pos, "too many temporaries");
                return;
            }
            s->reg = b.temps++;
        } else {
            if (b.addressRegs >= 1) {
                fail(b, b.tok.pos, "too many address registers");
                return;
            }
            s->reg = b.addressRegs++;
        }
    } while (accept(b, ','));
}

static void decl_output(Build &b)
{
    Sym *s = new_sym(b, Sym::OUTPUT);
    expect(b, '=');
    expect_word(b, "result");
    int reg = parse_result(b);
    if (s)
        s->reg = reg;
}

static void decl_alias(Build &b)
{
    if (b.tok.kind != T_IDENT || reserved(b.src + b.tok.pos, b.tok.len) ||
        find_sym(b, b.tok.pos, b.tok.len)) {
        fail(b, b.tok.pos, "new name expected");
        return;
    }
    int npos = b.tok.pos, nlen = b.tok.len;
    next(b);
    expect(b, '=');
    if (b.tok.kind != T_IDENT) {
        fail(b, b.tok.pos, "name expected");
        return;
    }
    Sym *t = find_sym(b, b.tok.pos, b.tok.len);
    if (!t) {
        fail_undeclared(b, b.tok.pos, b.tok.pos, b.tok.len);
        return;
    }
    next(b);
    if (b.nsyms >= (int)(sizeof(b.syms) / sizeof(b.syms[0])) || nlen >= (int)sizeof(b.syms[0].name)) {
        fail(b, npos, "too many names");
        return;
    }
    Sym &s = b.syms[b.nsyms++];
    s = *t;
    memcpy(s.name, b.src + npos, nlen);
    s.name[nlen] = 0;
}

// ---------------------------------------------------------------------------
// Instructions
// ---------------------------------------------------------------------------

static int component(char c)
{
    switch (c) {
    case 'x': return 0;
    case 'y': return 1;
    case 'z': return 2;
    case 'w': return 3;
    }
    return -1;
}

static uint8_t parse_mask(Build &b)
{
    if (!punct(b, '.'))
        return 0xF;
    next(b);
    if (b.tok.kind != T_IDENT || b.tok.len > 4) {
        fail(b, b.tok.pos, "write mask expected");
        return 0xF;
    }
    uint8_t m = 0;
    int last = -1;
    for (int i = 0; i < b.tok.len; i++) {
        int c = component(b.src[b.tok.pos + i]);
        if (c < 0 || c <= last) {
            fail(b, b.tok.pos, "bad write mask");
            return 0xF;
        }
        last = c;
        m |= (uint8_t)(8 >> c);
    }
    next(b);
    return m;
}

static void parse_swizzle(Build &b, VSrc &s)
{
    for (int i = 0; i < 4; i++)
        s.swz[i] = (uint8_t)i;
    s.swzCount = 4;
    if (!punct(b, '.'))
        return;
    next(b);
    if (b.tok.kind != T_IDENT || (b.tok.len != 1 && b.tok.len != 4)) {
        fail(b, b.tok.pos, "swizzle expected");
        return;
    }
    int c[4];
    for (int i = 0; i < b.tok.len; i++) {
        c[i] = component(b.src[b.tok.pos + i]);
        if (c[i] < 0) {
            fail(b, b.tok.pos, "bad swizzle");
            return;
        }
    }
    for (int i = 0; i < 4; i++)
        s.swz[i] = (uint8_t)(b.tok.len == 1 ? c[0] : c[i]);
    s.swzCount = (uint8_t)b.tok.len;
    next(b);
}

// A source register (no sign, no swizzle).
static void parse_src_reg(Build &b, VSrc &s)
{
    int pos = b.tok.pos;
    s.rel = false;
    if (accept_word(b, "vertex")) {
        s.file = F_ATTR;
        s.reg = (uint8_t)parse_vertex_attrib(b);
        return;
    }
    if (is(b, "state") || is(b, "program") || punct(b, '{') || b.tok.kind == T_NUM) {
        VpParam p[1];
        int n = parse_param_item(b, p, 1, false, true);
        if (n == 1) {
            s.file = F_CONST;
            s.reg = (uint8_t)param_slot(b, p[0], pos);
        }
        return;
    }
    if (b.tok.kind != T_IDENT) {
        fail(b, pos, "source register expected");
        return;
    }
    Sym *sym = find_sym(b, b.tok.pos, b.tok.len);
    if (!sym) {
        fail_undeclared(b, pos, b.tok.pos, b.tok.len);
        return;
    }
    next(b);
    switch (sym->kind) {
    case Sym::ATTRIB: s.file = F_ATTR; s.reg = (uint8_t)sym->reg; return;
    case Sym::TEMP: s.file = F_TEMP; s.reg = (uint8_t)sym->reg; return;
    case Sym::PARAM:
        s.file = F_CONST;
        if (!sym->count) {
            s.reg = (uint8_t)sym->reg;
            return;
        }
        expect(b, '[');
        if (b.tok.kind == T_NUM) {
            int ipos = b.tok.pos;
            int i = expect_int(b);
            if (i < 0 || i >= sym->count)
                fail(b, ipos, "array index out of range");
            s.reg = (uint8_t)(sym->reg + i);
        } else {
            // A0.x [+|- offset]
            Sym *a = b.tok.kind == T_IDENT ? find_sym(b, b.tok.pos, b.tok.len) : nullptr;
            if (!a || a->kind != Sym::ADDRESS) {
                fail(b, b.tok.pos, "address register expected");
                return;
            }
            next(b);
            expect(b, '.');
            if (!is(b, "x")) {
                fail(b, b.tok.pos, "address register component must be x");
                return;
            }
            next(b);
            int off = 0;
            if (accept(b, '+'))
                off = expect_int(b);
            else if (accept(b, '-'))
                off = -expect_int(b);
            if (off < -64 || off > 63)
                fail(b, pos, "relative offset out of range");
            s.reg = (uint8_t)(sym->reg + off < 0 ? 0 : sym->reg + off);
            s.rel = true;
        }
        expect(b, ']');
        return;
    default:
        fail(b, pos, "not a source register");
        return;
    }
}

static void parse_src(Build &b, VSrc &s, bool scalar)
{
    s.neg = false;
    if (accept(b, '-'))
        s.neg = true;
    else
        accept(b, '+');
    bool number = b.tok.kind == T_NUM;      // a scalar constant: (v, v, v, v)
    parse_src_reg(b, s);
    int pos = b.tok.pos;
    parse_swizzle(b, s);
    // A scalar operand is one component, or a bare scalar constant
    // ("RCP t.x, 2.0;", as the grammar's paramConstScalarUse allows).
    if (scalar && number && s.swzCount == 4 && !punct(b, '.')) {
        s.swzCount = 1;
        for (int i = 0; i < 4; i++)
            s.swz[i] = 0;
    }
    if (scalar && s.swzCount != 1)
        fail(b, pos, "scalar source (one component) expected");
}

static void parse_dst(Build &b, VDst &d)
{
    int pos = b.tok.pos;
    if (accept_word(b, "result")) {
        d.file = F_OUT;
        d.reg = (uint8_t)parse_result(b);
    } else {
        Sym *sym = b.tok.kind == T_IDENT ? find_sym(b, b.tok.pos, b.tok.len) : nullptr;
        if (!sym) {
            fail(b, pos, "destination register expected");
            return;
        }
        next(b);
        if (sym->kind == Sym::TEMP) {
            d.file = F_TEMP;
            d.reg = (uint8_t)sym->reg;
        } else if (b.stateProgram && sym->kind == Sym::PARAM && sym->count) {
            // A vertex state program writes program parameters c[n] / c[A0.x + n].
            VSrc t;
            memset(&t, 0, sizeof(t));
            expect(b, '[');
            if (b.tok.kind == T_NUM) {
                t.reg = (uint8_t)(sym->reg + expect_int(b));
            } else {
                next(b);                      // A0
                expect(b, '.');
                next(b);                      // x
                int off = 0;
                if (accept(b, '+')) off = expect_int(b);
                else if (accept(b, '-')) off = -expect_int(b);
                t.reg = (uint8_t)(sym->reg + off);
                t.rel = true;
            }
            expect(b, ']');
            d.file = F_CONST;
            d.reg = t.reg;
            d.rel = t.rel;
        } else if (sym->kind == Sym::OUTPUT) {
            d.file = F_OUT;
            d.reg = (uint8_t)sym->reg;
        } else {
            fail(b, pos, "temporary or result expected");
            return;
        }
    }
    if (d.file == F_OUT && d.reg == OUT_POS)
        b.writesPosition = true;
    d.mask = parse_mask(b);
}

static void parse_instruction(Build &b, int op)
{
    int pos = b.tok.pos;
    next(b);
    if (b.ninsn >= kVpMaxInstructions) {
        fail(b, pos, "too many instructions");
        return;
    }
    VInsn &in = b.insn[b.ninsn];
    memset(&in, 0, sizeof(in));
    in.op = (uint8_t)op;
    if (op == OP_ARL) {
        Sym *a = b.tok.kind == T_IDENT ? find_sym(b, b.tok.pos, b.tok.len) : nullptr;
        if (!a || a->kind != Sym::ADDRESS) {
            fail(b, b.tok.pos, "address register expected");
            return;
        }
        next(b);
        in.d.file = F_ADDR;
        in.d.mask = 8;
        expect(b, '.');
        if (!is(b, "x"))
            fail(b, b.tok.pos, "address register mask must be x");
        next(b);
    } else {
        parse_dst(b, in.d);
    }
    for (int i = 0; i < kOps[op].nsrc && !b.err; i++) {
        expect(b, ',');
        parse_src(b, in.s[i], kOps[op].scalar);
    }
    if (op == OP_SWZ && !b.err) {
        for (int i = 0; i < 4; i++) {
            expect(b, ',');
            in.extNeg[i] = false;
            if (accept(b, '-'))
                in.extNeg[i] = true;
            else
                accept(b, '+');
            int cpos = b.tok.pos;
            if (b.tok.kind == T_NUM && b.tok.integer && (b.tok.num == 0.0 || b.tok.num == 1.0)) {
                in.ext[i] = b.tok.num == 0.0 ? 4 : 5;
                next(b);
            } else if (b.tok.kind == T_IDENT && b.tok.len == 1 && component(b.src[b.tok.pos]) >= 0) {
                in.ext[i] = (int8_t)component(b.src[b.tok.pos]);
                next(b);
            } else {
                fail(b, cpos, "0, 1, x, y, z or w expected");
            }
        }
    }
    // The hardware reads one relative constant at a time.
    if (!b.err)
        b.ninsn++;
}

static int opcode(const Build &b)
{
    if (b.tok.kind != T_IDENT)
        return -1;
    for (int i = 0; i < OP_COUNT; i++)
        if ((int)strlen(kOps[i].name) == b.tok.len && !memcmp(kOps[i].name, b.src + b.tok.pos, b.tok.len))
            return i == OP_RCC && !s_allowRcc ? -1 : i;
    return -1;
}

static void parse_program(Build &b)
{
    static const char header[] = "!!ARBvp1.0";
    if (b.n < (int)sizeof(header) - 1 || memcmp(b.src, header, sizeof(header) - 1)) {
        fail(b, 0, "!!ARBvp1.0 expected");
        return;
    }
    b.pos = (int)sizeof(header) - 1;
    next(b);
    while (!b.err && accept_word(b, "OPTION")) {
        if (accept_word(b, "ARB_position_invariant"))
            b.positionInvariant = true;
        else
            fail(b, b.tok.pos, "unknown option");
        expect(b, ';');
    }
    while (!b.err) {
        if (accept_word(b, "END")) {
            // GL: anything after END is ignored.
            return;
        }
        if (b.tok.kind == T_EOF) {
            fail(b, b.tok.pos, "END expected");
            return;
        }
        int op = opcode(b);
        if (op >= 0) parse_instruction(b, op);
        else if (accept_word(b, "ATTRIB")) decl_attrib(b);
        else if (accept_word(b, "PARAM")) decl_param(b);
        else if (accept_word(b, "TEMP")) decl_list(b, Sym::TEMP);
        else if (accept_word(b, "ADDRESS")) decl_list(b, Sym::ADDRESS);
        else if (accept_word(b, "OUTPUT")) decl_output(b);
        else if (accept_word(b, "ALIAS")) decl_alias(b);
        else fail(b, b.tok.pos, "instruction or declaration expected");
        expect(b, ';');
    }
}

// ---------------------------------------------------------------------------
// Code generation
// ---------------------------------------------------------------------------

static void emit(Build &b, int mac, int ilu, const HOp *A, const HOp *B, const HOp *C,
                 int rw, int rwm, int swm, int oc, int owm, int om)
{
    if (b.ncode >= kVpNativeSlots - 2) {      // the epilogue takes two
        b.ncode++;
        return;
    }
    static const HOp none = { MX_R, 0, { 0, 1, 2, 3 }, false, false };
    const HOp *ops[3] = { A ? A : &none, B ? B : &none, C ? C : &none };
    DWORD va = 0, ca = 0, cin = 0;
    for (const HOp *o : ops) {
        if (o->mux == MX_V) va = o->reg;
        if (o->mux == MX_C) { ca = o->reg; cin = o->rel ? 1 : 0; }
    }
    auto rreg = [](const HOp *o) { return o->mux == MX_R ? (DWORD)o->reg : 0u; };
    const HOp *a = ops[0], *bb = ops[1], *c = ops[2];
    DWORD y = (DWORD)a->swz[3] | (DWORD)a->swz[2] << 2 | (DWORD)a->swz[1] << 4 | (DWORD)a->swz[0] << 6 |
              (DWORD)a->neg << 8 | va << 9 | ca << 13 | (DWORD)mac << 21 | (DWORD)ilu << 25;
    DWORD crr = rreg(c);
    DWORD z = (crr >> 2) | (DWORD)c->swz[3] << 2 | (DWORD)c->swz[2] << 4 | (DWORD)c->swz[1] << 6 |
              (DWORD)c->swz[0] << 8 | (DWORD)c->neg << 10 | (DWORD)bb->mux << 11 | rreg(bb) << 13 |
              (DWORD)bb->swz[3] << 17 | (DWORD)bb->swz[2] << 19 | (DWORD)bb->swz[1] << 21 |
              (DWORD)bb->swz[0] << 23 | (DWORD)bb->neg << 25 | (DWORD)a->mux << 26 | rreg(a) << 28;
    DWORD w = cin << 1 | (DWORD)om << 2 | (DWORD)oc << 3 | (DWORD)owm << 12 | (DWORD)swm << 16 |
              (DWORD)rw << 20 | (DWORD)rwm << 24 | (DWORD)c->mux << 28 | (crr & 3) << 30;
    DWORD *o = b.code + b.ncode * 4;
    o[0] = 0;
    o[1] = y;
    o[2] = z;
    o[3] = w;
    b.ncode++;
}

// Destinations of an instruction.
struct HDst {
    bool temp;                        // r# (else an output, or nothing)
    int reg;
    int mask;
};
static HDst dst_temp(int r, int mask) { return { true, r, mask }; }

static HDst dst_of(const Build &b, const VDst &d)
{
    HDst h;
    h.temp = d.file == F_TEMP;
    h.reg = d.reg;
    h.mask = d.mask;
    if (b.texScale && d.file == F_OUT && d.reg >= OUT_T0 && d.reg < OUT_T0 + 4 && b.texTemp[d.reg - OUT_T0] >= 0) {
        h.temp = true;
        h.reg = (uint8_t)b.texTemp[d.reg - OUT_T0];
    }
    return h;
}

static void mac(Build &b, int op, const HDst &d, const HOp *A, const HOp *B, const HOp *C)
{
    if (d.temp)
        emit(b, op, ILU_NOP, A, B, C, d.reg, d.mask, 0, 0x1ff, 0, 0);
    else
        emit(b, op, ILU_NOP, A, B, C, 0, 0, 0, 0x100 | d.reg, d.mask, 0);
}

static void ilu(Build &b, int op, const HDst &d, const HOp *C)
{
    if (d.temp)
        emit(b, MAC_NOP, op, nullptr, nullptr, C, d.reg, 0, d.mask, 0x1ff, 0, 0);
    else
        emit(b, MAC_NOP, op, nullptr, nullptr, C, 0, 0, 0, 0x100 | d.reg, d.mask, 1);
}

static int scratch(Build &b)
{
    if (b.scratchNext >= kVpTemps) {
        // Over the native limit, not the program's: it loads and runs on
        // the CPU (ARB_vertex_program 2.14.3.7: programs within the
        // MAX_PROGRAM_* limits "are guaranteed to load").
        b.overNative = true;
        return 0;
    }
    int r = b.scratchNext++;
    if (b.scratchNext > b.scratchMax)
        b.scratchMax = b.scratchNext;
    return r;
}

static HOp hop(const VSrc &s)
{
    HOp h;
    h.mux = s.file == F_TEMP ? MX_R : s.file == F_ATTR ? MX_V : MX_C;
    h.reg = s.reg;
    memcpy(h.swz, s.swz, 4);
    h.neg = s.neg;
    h.rel = s.rel;
    return h;
}
static HOp hop_temp(int r, int x = 0, int y = 1, int z = 2, int w = 3)
{
    HOp h = { MX_R, (uint8_t)r, { (uint8_t)x, (uint8_t)y, (uint8_t)z, (uint8_t)w }, false, false };
    return h;
}
static HOp hop_const(int slot, int x, int y, int z, int w)
{
    HOp h = { MX_C, (uint8_t)slot, { (uint8_t)x, (uint8_t)y, (uint8_t)z, (uint8_t)w }, false, false };
    return h;
}
static HOp replicate(HOp h, int comp)
{
    uint8_t c = h.swz[comp];
    h.swz[0] = h.swz[1] = h.swz[2] = h.swz[3] = c;
    return h;
}

// One input register and one constant (address) an instruction: other
// operands are first copied to spare temporaries.
static void fix_ports(Build &b, HOp **ops, int n)
{
    int vreg = -1, creg = -1;
    bool crel = false;
    for (int i = 0; i < n; i++) {
        HOp *o = ops[i];
        if (!o)
            continue;
        bool move = false;
        if (o->mux == MX_V) {
            if (vreg < 0) vreg = o->reg;
            else move = o->reg != vreg;
        } else if (o->mux == MX_C) {
            if (creg < 0) { creg = o->reg; crel = o->rel; }
            else move = o->reg != creg || o->rel != crel;
        }
        if (!move)
            continue;
        int t = scratch(b);
        HOp src = *o;
        src.swz[0] = 0; src.swz[1] = 1; src.swz[2] = 2; src.swz[3] = 3;
        src.neg = false;
        mac(b, MAC_MOV, dst_temp(t, 0xF), &src, nullptr, nullptr);
        o->mux = MX_R;
        o->reg = (uint8_t)t;
        o->rel = false;
    }
}

static int literal_slot(Build &b, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    return param_slot(b, literal(x, y, z, w), 0);
}

// EX2 of `s` (a scalar operand) into d, with temporary t:
// 2^x = 2^floor(x) * 2^(f - 0.5) * sqrt(2), f = frac(x); the last factor
// a degree-6 polynomial on [-0.5, 0.5) (error ~1e-7).
static void gen_ex2(Build &b, const HDst &d, const HOp &s, int t)
{
    static const double ln2 = 0.69314718055994530942, r2 = 1.41421356237309504880;
    double c[7];
    double f = 1.0, p = 1.0;
    for (int k = 0; k < 7; k++) {
        c[k] = r2 * p / f;
        p *= ln2;
        f *= (k + 1);
    }
    int K1 = literal_slot(b, (GLfloat)c[6], (GLfloat)c[5], (GLfloat)c[4], (GLfloat)c[3]);
    int K2 = literal_slot(b, (GLfloat)c[2], (GLfloat)c[1], (GLfloat)c[0], -0.5f);
    HOp in = s;
    ilu(b, ILU_EXP, dst_temp(t, 0xF), &in);                         // (2^fl, f, ~, 1)
    HOp ty = hop_temp(t, 1, 1, 1, 1), tz = hop_temp(t, 2, 2, 2, 2), tx = hop_temp(t, 0, 0, 0, 0);
    HOp k2w = hop_const(K2, 3, 3, 3, 3);
    mac(b, MAC_ADD, dst_temp(t, 4), &ty, nullptr, &k2w);              // f - 0.5
    HOp k1x = hop_const(K1, 0, 0, 0, 0), k1y = hop_const(K1, 1, 1, 1, 1);
    mac(b, MAC_MAD, dst_temp(t, 2), &ty, &k1x, &k1y);
    static const int order[5][2] = { { 0, 2 }, { 0, 3 }, { 1, 0 }, { 1, 1 }, { 1, 2 } };   // K1.z K1.w K2.x K2.y K2.z
    for (int i = 0; i < 5; i++) {
        int slot = order[i][0] ? K2 : K1, comp = order[i][1];
        HOp k = hop_const(slot, comp, comp, comp, comp);
        mac(b, MAC_MAD, dst_temp(t, 2), &tz, &ty, &k);
    }
    mac(b, MAC_MUL, d, &tz, &tx, nullptr);
}

// LG2 of `s` into d (or, intoTemp, into t.x): e + log2(m), m in [1, 2),
// log2(m) = 2/ln2 atanh((m-1)/(m+1)) as an odd series (error ~1e-6).
static void gen_lg2(Build &b, const HDst &d, const HOp &s, int t)
{
    static const double ln2 = 0.69314718055994530942;
    double dk[5];
    for (int k = 0; k < 5; k++)
        dk[k] = 2.0 / ((2 * k + 1) * ln2);
    int Ka = literal_slot(b, -1.0f, 1.0f, (GLfloat)dk[4], (GLfloat)dk[3]);
    int Kb = literal_slot(b, (GLfloat)dk[2], (GLfloat)dk[1], (GLfloat)dk[0], 0.0f);
    HOp in = s;
    ilu(b, ILU_LOG, dst_temp(t, 0xF), &in);                          // (e, m, ~, 1)
    HOp ty = hop_temp(t, 1, 1, 1, 1), tz = hop_temp(t, 2, 2, 2, 2), tw = hop_temp(t, 3, 3, 3, 3),
        tx = hop_temp(t, 0, 0, 0, 0);
    HOp kax = hop_const(Ka, 0, 0, 0, 0), kay = hop_const(Ka, 1, 1, 1, 1);
    mac(b, MAC_ADD, dst_temp(t, 2), &ty, nullptr, &kax);              // m - 1
    mac(b, MAC_ADD, dst_temp(t, 1), &ty, nullptr, &kay);              // m + 1
    ilu(b, ILU_RCP, dst_temp(t, 1), &tw);                             // 1/(m+1)
    mac(b, MAC_MUL, dst_temp(t, 2), &tz, &tw, nullptr);               // y
    mac(b, MAC_MUL, dst_temp(t, 1), &tz, &tz, nullptr);               // y^2
    HOp kaz = hop_const(Ka, 2, 2, 2, 2), kaw = hop_const(Ka, 3, 3, 3, 3);
    mac(b, MAC_MAD, dst_temp(t, 4), &tw, &kaz, &kaw);
    for (int i = 0; i < 3; i++) {
        HOp k = hop_const(Kb, i, i, i, i);
        mac(b, MAC_MAD, dst_temp(t, 4), &ty, &tw, &k);
    }
    mac(b, MAC_MAD, d, &ty, &tz, &tx);                                // poly*y + e
}

static void gen_insn(Build &b, const VInsn &in)
{
    b.scratchNext = b.scratchFirst;
    if (!b.pointSize && in.d.file == F_OUT && in.d.reg == OUT_PTS)
        return;                       // the point size is GL's (glPointSize)
    HDst d = dst_of(b, in.d);
    HOp s0 = hop(in.s[0]), s1 = hop(in.s[1]), s2 = hop(in.s[2]);
    switch (in.op) {
    case OP_MOV: {
        HOp *o[1] = { &s0 };
        fix_ports(b, o, 1);
        mac(b, MAC_MOV, d, &s0, nullptr, nullptr);
        break;
    }
    case OP_ABS: {
        HOp n = s0;
        n.neg = !n.neg;
        mac(b, MAC_MAX, d, &s0, &n, nullptr);
        break;
    }
    case OP_ADD: case OP_SUB: {
        if (in.op == OP_SUB)
            s1.neg = !s1.neg;
        HOp *o[2] = { &s0, &s1 };
        fix_ports(b, o, 2);
        mac(b, MAC_ADD, d, &s0, nullptr, &s1);
        break;
    }
    case OP_MUL: case OP_DP3: case OP_DP4: case OP_DPH: case OP_DST: case OP_MIN: case OP_MAX:
    case OP_SLT: case OP_SGE: {
        int m = in.op == OP_DP3 ? MAC_DP3 : in.op == OP_DP4 ? MAC_DP4 : in.op == OP_DPH ? MAC_DPH
              : in.op == OP_DST ? MAC_DST : in.op == OP_MAX ? MAC_MAX : in.op == OP_MIN ? MAC_MIN
              : in.op == OP_MUL ? MAC_MUL : in.op == OP_SGE ? MAC_SGE : MAC_SLT;
        HOp *o[2] = { &s0, &s1 };
        fix_ports(b, o, 2);
        mac(b, m, d, &s0, &s1, nullptr);
        break;
    }
    case OP_MAD: {
        HOp *o[3] = { &s0, &s1, &s2 };
        fix_ports(b, o, 3);
        mac(b, MAC_MAD, d, &s0, &s1, &s2);
        break;
    }
    case OP_ARL: {
        HOp a = replicate(s0, 0);
        emit(b, MAC_ARL, ILU_NOP, &a, nullptr, nullptr, 0, 0, 0, 0x1ff, 0, 0);
        break;
    }
    case OP_RCP: case OP_RCC: case OP_RSQ: case OP_EXP: case OP_LOG: {
        int m = in.op == OP_EXP ? ILU_EXP : in.op == OP_LOG ? ILU_LOG : in.op == OP_RCP ? ILU_RCP
              : in.op == OP_RCC ? ILU_RCC : ILU_RSQ;
        HOp c = replicate(s0, 0);
        ilu(b, m, d, &c);
        break;
    }
    case OP_LIT:
        ilu(b, ILU_LIT, d, &s0);
        break;
    case OP_EX2: {
        int t = scratch(b);
        gen_ex2(b, d, replicate(s0, 0), t);
        break;
    }
    case OP_LG2: {
        int t = scratch(b);
        gen_lg2(b, d, replicate(s0, 0), t);
        break;
    }
    case OP_POW: {
        int t = scratch(b);
        gen_lg2(b, dst_temp(t, 8), replicate(s0, 0), t);              // t.x = log2 a
        HOp tx = hop_temp(t, 0, 0, 0, 0), e = replicate(s1, 0);
        mac(b, MAC_MUL, dst_temp(t, 8), &tx, &e, nullptr);            // t.x = b log2 a
        gen_ex2(b, d, tx, t);
        break;
    }
    case OP_FRC: case OP_FLR: {
        HOp src = s0;
        if (in.d.file == F_TEMP && in.s[0].file == F_TEMP && in.s[0].reg == in.d.reg) {
            int u = scratch(b);                                       // dst overlaps src
            HOp all = src;
            all.swz[0] = 0; all.swz[1] = 1; all.swz[2] = 2; all.swz[3] = 3;
            all.neg = false;
            mac(b, MAC_MOV, dst_temp(u, 0xF), &all, nullptr, nullptr);
            src.mux = MX_R;
            src.reg = (uint8_t)u;
            src.rel = false;
        }
        int t = scratch(b);
        for (int c = 0; c < 4; c++) {
            int bit = 8 >> c;
            if (!(in.d.mask & bit))
                continue;
            HOp sc = replicate(src, c);
            ilu(b, ILU_EXP, dst_temp(t, 4), &sc);                     // t.y = frac
            HOp ty = hop_temp(t, 1, 1, 1, 1);
            HDst dc = d;
            dc.mask = bit;
            if (in.op == OP_FRC) {
                mac(b, MAC_MOV, dc, &ty, nullptr, nullptr);
            } else {
                ty.neg = true;
                mac(b, MAC_ADD, dc, &sc, nullptr, &ty);               // x - frac(x)
            }
        }
        break;
    }
    case OP_SWZ: {
        // dst = src.sel * K.mul + K.add, K = (0, 1, -1, 0).
        int K = literal_slot(b, 0.0f, 1.0f, -1.0f, 0.0f);
        HOp a = s0, m = hop_const(K, 0, 0, 0, 0), add = hop_const(K, 0, 0, 0, 0);
        for (int c = 0; c < 4; c++) {
            int e = in.ext[c];
            if (e < 4) {
                a.swz[c] = s0.swz[e];
                m.swz[c] = in.extNeg[c] ? 2 : 1;
                add.swz[c] = 0;
            } else {
                a.swz[c] = s0.swz[0];
                m.swz[c] = 0;
                add.swz[c] = e == 5 ? (in.extNeg[c] ? 2 : 1) : 0;
            }
        }
        HOp *o[3] = { &a, &m, &add };
        fix_ports(b, o, 3);
        mac(b, MAC_MAD, d, &a, &m, &add);
        break;
    }
    case OP_XPD: {
        HOp *o[2] = { &s0, &s1 };
        fix_ports(b, o, 2);
        int t = scratch(b);
        HOp a1 = s0, b1 = s1, a2 = s0, b2 = s1;
        static const int yzx[4] = { 1, 2, 0, 3 }, zxy[4] = { 2, 0, 1, 3 };
        for (int c = 0; c < 4; c++) {
            a1.swz[c] = s0.swz[yzx[c]]; b1.swz[c] = s1.swz[zxy[c]];
            a2.swz[c] = s0.swz[zxy[c]]; b2.swz[c] = s1.swz[yzx[c]];
        }
        a2.neg = !a2.neg;
        mac(b, MAC_MUL, dst_temp(t, 0xF), &a1, &b1, nullptr);
        HOp tt = hop_temp(t);
        HDst dx = d;
        dx.mask = in.d.mask & 0xE;
        if (dx.mask)
            mac(b, MAC_MAD, dx, &a2, &b2, &tt);
        break;
    }
    }
}

// ---------------------------------------------------------------------------
// The XDK's microcode optimizer (libxgraphics, XGOptimizeVertexShader)
// ---------------------------------------------------------------------------
//
// The translation above emits one hardware instruction (or a few) per ARB
// instruction, in program order. The NV2A runs a vertex program at its
// dependencies' pace: an instruction that reads a result of the one before
// waits for it, and a MAC and an ILU operation can issue together. The
// XDK's optimizer (the one XGAssembleShader and XGSpliceVertexShaders run)
// strips dead code, renames temporaries, reorders independent instructions
// into the stalls and pairs MAC with ILU operations, then checks that the
// result computes what the input did. libgl keeps its own code when that
// check fails.

// D3DVsInstruction (libxgraphics shadeasm/microcodeformat.h): the fields of
// one instruction, which the optimizer works on.
struct XgVsInstruction {
    unsigned long eos:1, cin:1, om:1, oc:9, owm:4, swm:4, rw:4, rwm:4, cmx:2;
    unsigned long crr:4, cws:2, czs:2, cys:2, cxs:2, cne:1, bmx:2, brr:4, bws:2, bzs:2, bys:2, bxs:2, bne:1,
        amx:2;
    unsigned long arr:4, aws:2, azs:2, ays:2, axs:2, ane:1, va:4, ca:8, mac:4, ilu:3;
};
static_assert(sizeof(XgVsInstruction) == 12, "D3DVsInstruction is three words");

struct XgVsProgram {                  // D3DVertexShaderProgram
    long length;
    XgVsInstruction ucode[136 * 3];
};

extern "C" HRESULT XGOptimizeVertexShader(bool optimize, bool globalOptimize, bool verifyOptimizer,
                                          DWORD shaderType, XgVsProgram *ucode);

// Nonzero: programs keep the translation's code as it is (tests and
// benches compare the two).
extern "C" int xgl_vp_unoptimized;
int xgl_vp_unoptimized = 0;

// From {x, y, z, w} dwords (libxgraphics' ConvertPackedDWordsToUCode).
static void ucode_unpack(const DWORD *in, XgVsInstruction *u)
{
    memset(u, 0, sizeof(*u));
    DWORD y = in[1], z = in[2], w = in[3];
    u->aws = y >> 0; u->azs = y >> 2; u->ays = y >> 4; u->axs = y >> 6; u->ane = y >> 8;
    u->va = y >> 9; u->ca = y >> 13; u->mac = y >> 21; u->ilu = y >> 25;
    u->crr = (0xc & (z << 2)) | ((w >> 30) & 0x3);
    u->cws = z >> 2; u->czs = z >> 4; u->cys = z >> 6; u->cxs = z >> 8; u->cne = z >> 10;
    u->bmx = z >> 11; u->brr = z >> 13; u->bws = z >> 17; u->bzs = z >> 19; u->bys = z >> 21; u->bxs = z >> 23;
    u->bne = z >> 25; u->amx = z >> 26; u->arr = z >> 28;
    u->eos = w >> 0; u->cin = w >> 1; u->om = w >> 2; u->oc = w >> 3; u->owm = w >> 12; u->swm = w >> 16;
    u->rw = w >> 20; u->rwm = w >> 24; u->cmx = w >> 28;
}

// To {x, y, z, w} dwords (microcodeformat.h's PGM_UWORD*).
static void ucode_pack(const XgVsInstruction *u, DWORD *out)
{
    out[0] = 0;
    out[1] = (DWORD)u->aws | (DWORD)u->azs << 2 | (DWORD)u->ays << 4 | (DWORD)u->axs << 6 | (DWORD)u->ane << 8 |
             (DWORD)u->va << 9 | (DWORD)u->ca << 13 | (DWORD)u->mac << 21 | (DWORD)u->ilu << 25;
    out[2] = (DWORD)u->crr >> 2 | (DWORD)u->cws << 2 | (DWORD)u->czs << 4 | (DWORD)u->cys << 6 |
             (DWORD)u->cxs << 8 | (DWORD)u->cne << 10 | (DWORD)u->bmx << 11 | (DWORD)u->brr << 13 |
             (DWORD)u->bws << 17 | (DWORD)u->bzs << 19 | (DWORD)u->bys << 21 | (DWORD)u->bxs << 23 |
             (DWORD)u->bne << 25 | (DWORD)u->amx << 26 | (DWORD)u->arr << 28;
    out[3] = (DWORD)u->eos | (DWORD)u->cin << 1 | (DWORD)u->om << 2 | (DWORD)u->oc << 3 | (DWORD)u->owm << 12 |
             (DWORD)u->swm << 16 | (DWORD)u->rw << 20 | (DWORD)u->rwm << 24 | (DWORD)u->cmx << 28 |
             (DWORD)u->crr << 30;
}

// Optimizes b.code (b.ncode instructions, the epilogue included, no end
// flag) in place when the optimizer makes it shorter and vouches for it.
static void optimize_ucode(Build &b)
{
    if (xgl_vp_unoptimized || b.ncode <= 2)
        return;
    XgVsProgram *prog = (XgVsProgram *)malloc(sizeof(XgVsProgram));
    if (!prog)
        return;
    prog->length = b.ncode;
    for (int i = 0; i < b.ncode; i++)
        ucode_unpack(b.code + i * 4, &prog->ucode[i]);
    HRESULT hr = XGOptimizeVertexShader(true, true, true, SASMT_VERTEXSHADER, prog);
    if (SUCCEEDED(hr) && prog->length > 0 && prog->length <= b.ncode) {
        for (int i = 0; i < prog->length; i++) {
            prog->ucode[i].eos = 0;
            ucode_pack(&prog->ucode[i], b.code + i * 4);
        }
        b.ncode = (int)prog->length;
    }
    free(prog);
}

static void generate(Build &b)
{
    VpProgram *p = b.prog;
    b.scratchFirst = b.temps;
    b.ncode = 0;
    b.overNative = false;
    for (int u = 0; u < 4; u++)
        b.texTemp[u] = -1;
    if (b.texScale) {
        for (int i = 0; i < b.ninsn; i++) {
            const VDst &d = b.insn[i].d;
            if (d.file == F_OUT && d.reg >= OUT_T0 && d.reg < OUT_T0 + 4 && b.texTemp[d.reg - OUT_T0] < 0)
                b.texTemp[d.reg - OUT_T0] = (int8_t)b.scratchFirst++;
        }
    }
    b.scratchMax = b.scratchFirst;
    if (b.scratchFirst > kVpTemps)
        b.overNative = true;
    if (b.positionInvariant) {
        // The position as the fixed pipeline computes it, bit for bit: the
        // same composite matrix (modelview x projection x viewport, D3D's
        // own, which it keeps in c-96..c-93 of the transform engine; written
        // before each draw, gl_state.cpp hardware_overrides), then the
        // epilogue's divide by w plus the fixed pipeline's viewport offset
        // (vp_flush gives it scale 1).
        for (int r = 0; r < 4; r++) {
            HOp v = { MX_V, 0, { 0, 1, 2, 3 }, false, false }, m = hop_const(r, 0, 1, 2, 3);
            HDst o = { false, OUT_POS, 8 >> r };
            mac(b, MAC_DP4, o, &v, &m, nullptr);
        }
        b.attribRegs |= 1;
    }
    for (int i = 0; i < b.ninsn && !b.err; i++)
        gen_insn(b, b.insn[i]);
    if (b.err)
        return;
    bool writesPts = false;
    for (int i = 0; i < b.ninsn; i++)
        writesPts = writesPts || (b.insn[i].d.file == F_OUT && b.insn[i].d.reg == OUT_PTS);
    for (int u = 0; u < 4 && b.texScale; u++) {
        if (b.texTemp[u] < 0)
            continue;
        VpParam ts;
        memset(&ts, 0, sizeof(ts));
        ts.kind = P_STATE;
        ts.state = S_TEXSCALE;
        ts.a = (int8_t)u;
        int slot = param_slot(b, ts, 0);
        HOp t = hop_temp(b.texTemp[u]), m = hop_const(slot, 0, 1, 2, 3);
        mac(b, MAC_MUL, HDst{ false, (uint8_t)(OUT_T0 + u), 0xF }, &t, &m, nullptr);
    }
    if (!b.pointSize && writesPts) {
        // Without GL_VERTEX_PROGRAM_POINT_SIZE, GL's point size.
        VpParam ps;
        memset(&ps, 0, sizeof(ps));
        ps.kind = P_STATE;
        ps.state = S_POINT_SIZE;
        int slot = param_slot(b, ps, 0);
        HOp m = hop_const(slot, 0, 0, 0, 0);
        mac(b, MAC_MOV, HDst{ false, OUT_PTS, 8 }, &m, nullptr, nullptr);
    }
    int total = b.ncode + 2;
    p->nativeInstructions = total;
    p->native = total <= kVpNativeSlots && !b.overNative;
    if (!p->native)
        return;
    memcpy(b.code + b.ncode * 4, kEpilogue, sizeof(kEpilogue));
    b.ncode += 2;
    optimize_ucode(b);
    p->nativeInstructions = b.ncode;
    b.code[(b.ncode - 1) * 4 + 3] |= 1;                               // end of shader
    free(p->ucode);
    p->ucode = (DWORD *)malloc(4 + (size_t)b.ncode * 16);
    if (!p->ucode) {
        p->native = false;
        return;
    }
    WORD hdr[2] = { 0x2078, (WORD)b.ncode };                          // "x ", instructions
    memcpy(p->ucode, hdr, 4);
    memcpy((uint8_t *)p->ucode + 4, b.code, (size_t)b.ncode * 16);
    p->ucodeInstr = b.ncode;
}

// Compiles `src` into p. False with the error position and message set.
static bool compile(VpProgram *p, const char *src, int len, int *errPos, char *msg, size_t msgSize,
                    bool pointSize)
{
    Build *b = (Build *)calloc(1, sizeof(Build));
    if (!b) {
        *errPos = 0;
        snprintf(msg, msgSize, "out of memory");
        return false;
    }
    // Parse into a scratch copy of the slot table: a failed load keeps the
    // program as it was.
    VpProgram *work = (VpProgram *)calloc(1, sizeof(VpProgram));
    if (!work) {
        free(b);
        *errPos = 0;
        snprintf(msg, msgSize, "out of memory");
        return false;
    }
    b->prog = work;
    b->src = src;
    b->n = len;
    b->pointSize = pointSize;
    parse_program(*b);
    if (!b->err) {
        // With the texture coordinate scaling first; a program it would
        // take over the native limits is made without it, and runs on the
        // CPU (vp_cpu) while a unit needs the scale.
        b->texScale = true;
        generate(*b);
        if (!b->err && !work->native) {
            b->texScale = false;
            generate(*b);
        }
    }
    bool ok = !b->err;
    if (!ok) {
        *errPos = b->errPos;
        snprintf(msg, msgSize, "%s", b->msg);
    } else {
        program_release(p);
        memcpy(p->slot, work->slot, sizeof(p->slot));
        memcpy(p->slotUsed, work->slotUsed, sizeof(p->slotUsed));
        p->ucode = work->ucode;
        p->ucodeInstr = work->ucodeInstr;
        p->native = work->native;
        p->texScaled = b->texScale;
        // Kept for every program: feedback, selection, the raster
        // position, stipple and user clipping run it on the CPU.
        if (b->ninsn > 0) {
            p->cpuInsn = (VInsn *)malloc(sizeof(VInsn) * (size_t)b->ninsn);
            if (p->cpuInsn) {
                memcpy(p->cpuInsn, b->insn, sizeof(VInsn) * (size_t)b->ninsn);
                p->cpuCount = b->ninsn;
            }
        }
        p->nativeInstructions = work->nativeInstructions;
        p->nativeTemporaries = b->scratchMax > b->temps ? b->scratchMax : b->temps;
        p->instructions = b->ninsn;
        p->temporaries = b->temps;
        p->attribs = b->attribCount;
        p->addressRegs = b->addressRegs;
        p->positionInvariant = b->positionInvariant;
        p->matrixIndexAttr = b->matrixIndexAttr;
        p->pointSize = pointSize;
        int params = 0;
        for (int i = 0; i < kVpSlots; i++)
            params += p->slotUsed[i] ? 1 : 0;
        p->parameters = params;
        p->loaded = true;
        *errPos = -1;
        msg[0] = 0;
    }
    if (!ok)
        free(work->ucode);
    free(work);
    free(b);
    return ok;
}

// ---------------------------------------------------------------------------
// Parameter values
// ---------------------------------------------------------------------------

static void matrix_of(int which, int index, Mat4 &m)
{
    Context *c = g_ctx;
    switch (which) {
    case MX_MODELVIEW:
        if (index > 0)
            m = c->mvBlend[index - 1][c->mvBlendDepth[index - 1]];
        else
            m = c->modelview[c->modelviewDepth];
        break;
    case MX_PALETTE: m = c->palette[index]; break;
    case MX_PROJECTION: m = c->projection[c->projectionDepth]; break;
    case MX_MVP: mat_mul(m, c->projection[c->projectionDepth], c->modelview[c->modelviewDepth]); break;
    case MX_TEXTURE: { const TexUnit &u = c->unit[index]; m = u.stack[u.depth]; break; }
    default: m = c->progMatrix[index][c->progMatrixDepth[index]]; break;
    }
}

// The last matrix a state binding made (vp_flush): a matrix binding's rows
// are consecutive parameters, so its product or inverse is made once.
struct MatMemo {
    int key;                          // matrix, index and modifier; -1: none
    Mat4 m;
};

static void param_value(const VpProgram *p, const VpParam &q, GLfloat *v, MatMemo *memo = nullptr)
{
    Context *c = g_ctx;
    switch (q.kind) {
    case P_LITERAL: memcpy(v, q.v, 16); return;
    case P_ENV: memcpy(v, c->vpEnv[q.index], 16); return;
    case P_LOCAL: memcpy(v, p->local[q.index], 16); return;
    case P_STATE: break;
    }
    v[0] = v[1] = v[2] = 0.0f;
    v[3] = 1.0f;
    switch (q.state) {
    case S_MATERIAL: {
        const Material &m = c->material[q.a];
        const GLfloat *src[4] = { m.ambient, m.diffuse, m.specular, m.emission };
        if (q.b < 4) {
            memcpy(v, src[q.b], 16);
        } else {
            v[0] = m.shininess;
        }
        return;
    }
    case S_LIGHT: {
        const Light &l = c->lights[q.a];
        switch (q.b) {
        case 0: memcpy(v, l.ambient, 16); return;
        case 1: memcpy(v, l.diffuse, 16); return;
        case 2: memcpy(v, l.specular, 16); return;
        case 3: memcpy(v, l.position, 16); return;
        case 4: v[0] = l.attenuation[0]; v[1] = l.attenuation[1]; v[2] = l.attenuation[2];
                v[3] = l.spotExponent; return;
        case 5: memcpy(v, l.spotDirection, 12); v[3] = cosf(l.spotCutoff * 3.14159265f / 180.0f); return;
        case 6: {
            // The infinite half-angle vector: normalize(normalize(P) + (0,0,1)).
            GLfloat x = l.position[0], y = l.position[1], z = l.position[2];
            GLfloat n = sqrtf(x * x + y * y + z * z);
            if (n > 0.0f) { x /= n; y /= n; z /= n; }
            z += 1.0f;
            n = sqrtf(x * x + y * y + z * z);
            if (n > 0.0f) { x /= n; y /= n; z /= n; }
            v[0] = x; v[1] = y; v[2] = z; v[3] = 1.0f;
            return;
        }
        }
        return;
    }
    case S_LIGHTMODEL_AMBIENT: memcpy(v, c->lightModelAmbient, 16); return;
    case S_LIGHTMODEL_SCENE: {
        const Material &m = c->material[q.a];
        for (int i = 0; i < 3; i++)
            v[i] = m.emission[i] + m.ambient[i] * c->lightModelAmbient[i];
        v[3] = m.diffuse[3];
        return;
    }
    case S_LIGHTPROD: {
        const Light &l = c->lights[q.a];
        const Material &m = c->material[q.b];
        const GLfloat *lc = q.c == 0 ? l.ambient : q.c == 1 ? l.diffuse : l.specular;
        const GLfloat *mc = q.c == 0 ? m.ambient : q.c == 1 ? m.diffuse : m.specular;
        for (int i = 0; i < 3; i++)
            v[i] = lc[i] * mc[i];
        v[3] = mc[3];                     // the material property's alpha
        return;
    }
    case S_TEXGEN: {
        const TexUnit &u = c->unit[q.a];
        memcpy(v, q.b == 0 ? u.eyePlane[q.c] : u.objectPlane[q.c], 16);
        return;
    }
    case S_FOG_COLOR: memcpy(v, c->fogColor, 16); return;
    case S_FOG_PARAMS:
        v[0] = c->fogDensity; v[1] = c->fogStart; v[2] = c->fogEnd;
        v[3] = c->fogEnd != c->fogStart ? 1.0f / (c->fogEnd - c->fogStart) : 0.0f;
        return;
    case S_CLIP: memcpy(v, c->clipEq[q.a], 16); return;
    case S_POINT_SIZE:
        v[0] = c->pointSize; v[1] = c->pointSizeMin; v[2] = c->pointSizeMax; v[3] = c->pointFadeThreshold;
        return;
    case S_POINT_ATTEN:
        memcpy(v, c->pointAttenuation, 12); v[3] = 1.0f;
        return;
    case S_TEXSCALE:
        texture_coord_scale(q.a, v);
        return;
    case S_MATRIX: {
        Mat4 m, r;
        int key = (uint8_t)q.a | (uint8_t)q.b << 8 | (uint8_t)q.c << 16;
        if (memo && memo->key == key) {
            m = memo->m;                             // another row of the matrix just made
        } else {
            matrix_of(q.a, q.b, m);
            if (q.c == MOD_INVERSE || q.c == MOD_INVTRANS) {
                if (!mat_invert(r, m))
                    mat_identity(r);
                m = r;
            }
            if (memo) {
                memo->key = key;
                memo->m = m;
            }
        }
        bool transpose = q.c == MOD_TRANSPOSE || q.c == MOD_INVTRANS;
        for (int k = 0; k < 4; k++)                  // row d: m[k*4 + d] (column-major)
            v[k] = transpose ? m.m[q.d * 4 + k] : m.m[k * 4 + q.d];
        return;
    }
    }
}


// ---------------------------------------------------------------------------
// GL_NV_vertex_program (1.0, 1.1): NV programs are rewritten into the ARB
// language (c[] = program.env, v[n] = vertex.attrib[n], o[...] = result.*,
// R0-R11, A0.x) and compiled the same way. Tracked matrices are written
// into the program parameters before each draw.
// ---------------------------------------------------------------------------

static bool nv_name(const char *s, int n, const char *w)
{
    return (int)strlen(w) == n && !memcmp(s, w, n);
}

// The ARB text of an NV program (malloc'd), or NULL if it is not one.
static char *nv_translate(const char *src, int len, int *outLen)
{
    bool v11 = len >= 7 && !memcmp(src, "!!VP1.1", 7);
    bool vsp = len >= 8 && !memcmp(src, "!!VSP1.0", 8);
    if (!v11 && !vsp && !(len >= 7 && !memcmp(src, "!!VP1.0", 7)))
        return nullptr;
    size_t cap = (size_t)len * 3 + 512;
    char *o = (char *)malloc(cap);
    if (!o)
        return nullptr;
    int n = snprintf(o, cap, "!!ARBvp1.0\n");
    int i = vsp ? 8 : 7;
    // NV 1.1 options come first in ARB.
    for (int k = i; k + 6 <= len; k++)
        if (!memcmp(src + k, "OPTION", 6)) {
            n += snprintf(o + n, cap - n, "OPTION ARB_position_invariant;\n");
            break;
        }
    n += snprintf(o + n, cap - n, "PARAM c[96] = { program.env[0..95] };\n"
                                  "TEMP R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11;\nADDRESS A0;\n");
    static const char *in[16] = { "OPOS", "WGHT", "NRML", "COL0", "COL1", "FOGC", "6", "7",
                                  "TEX0", "TEX1", "TEX2", "TEX3", "TEX4", "TEX5", "TEX6", "TEX7" };
    while (i < len) {
        char ch = src[i];
        if (ch == '#') {                                  // comment
            while (i < len && src[i] != '\n')
                i++;
            continue;
        }
        if (!memcmp(src + i, "OPTION", 6) && i + 6 <= len) {   // already emitted
            while (i < len && src[i] != ';')
                i++;
            i++;
            continue;
        }
        if ((ch == 'v' || ch == 'o') && i + 1 < len && src[i + 1] == '[' &&
            (i == 0 || !(isalnum((unsigned char)src[i - 1]) || src[i - 1] == '_'))) {
            int e = i + 2;
            while (e < len && src[e] != ']')
                e++;
            const char *name = src + i + 2;
            int nl = e - (i + 2);
            while (nl && name[0] == ' ') { name++; nl--; }
            while (nl && name[nl - 1] == ' ') nl--;
            if (ch == 'v') {
                int idx = -1;
                if (nl && isdigit((unsigned char)name[0])) idx = atoi(name);
                for (int k = 0; k < 16 && idx < 0; k++)
                    if (nv_name(name, nl, in[k])) idx = k;
                n += snprintf(o + n, cap - n, "vertex.attrib[%d]", idx < 0 ? 99 : idx);
            } else {
                const char *r = "result.position";
                char buf[24];
                if (nv_name(name, nl, "COL0")) r = "result.color.primary";
                else if (nv_name(name, nl, "COL1")) r = "result.color.secondary";
                else if (nv_name(name, nl, "BFC0")) r = "result.color.back.primary";
                else if (nv_name(name, nl, "BFC1")) r = "result.color.back.secondary";
                else if (nv_name(name, nl, "FOGC")) r = "result.fogcoord";
                else if (nv_name(name, nl, "PSIZ")) r = "result.pointsize";
                else if (nl == 4 && !memcmp(name, "TEX", 3)) {
                    snprintf(buf, sizeof(buf), "result.texcoord[%c]", name[3]);
                    r = buf;
                } else if (!nv_name(name, nl, "HPOS")) r = "result.unknown";
                n += snprintf(o + n, cap - n, "%s", r);
            }
            i = e + 1;
            continue;
        }
        if (v11 && !memcmp(src + i, "RCC", 3) && (i == 0 || !isalnum((unsigned char)src[i - 1])) &&
            i + 3 < len && !isalnum((unsigned char)src[i + 3])) {
            n += snprintf(o + n, cap - n, "RCC");     // the native clamped reciprocal (ILU_RCC)
            i += 3;
            continue;
        }
        if ((size_t)n + 2 < cap)
            o[n++] = ch;
        i++;
    }
    o[n] = 0;
    *outLen = n;
    return o;
}


// ---------------------------------------------------------------------------
// NV vertex state programs (!!VSP1.0, glExecuteProgramNV): run on the CPU
// once per call, v[0] = the parameters, writing program parameters.
// ---------------------------------------------------------------------------

struct VspCode {
    VInsn insn[kVpMaxInstructions];
    int n;
    VpParam slot[kVpSlots];
    uint8_t slotUsed[kVpSlots];
};

static void vsp_read(const VspCode &k, const VSrc &s, const GLfloat (*R)[4], const GLfloat *v0, int a0,
                     GLfloat *out)
{
    GLfloat v[4] = { 0, 0, 0, 1 };
    if (s.file == F_TEMP) memcpy(v, R[s.reg], 16);
    else if (s.file == F_ATTR) { if (s.reg == 0) memcpy(v, v0, 16); }
    else {
        int slot = s.reg + (s.rel ? a0 : 0);
        if (slot >= 0 && slot < kVpSlots && k.slotUsed[slot])
            param_value(g_ctx->vpCurrent, k.slot[slot], v);
    }
    for (int i = 0; i < 4; i++)
        out[i] = s.neg ? -v[s.swz[i]] : v[s.swz[i]];
}

// One instruction's result r from its operands; false for ARL (which sets
// a0 and writes nothing).
static bool eval_insn(const VInsn &in, const GLfloat *x, const GLfloat *y, const GLfloat *z, GLfloat *r,
                      int &a0)
{
    r[0] = r[1] = r[2] = r[3] = 0.0f;
    switch (in.op) {
    case OP_MOV: memcpy(r, x, 16); break;
    case OP_ABS: for (int i = 0; i < 4; i++) r[i] = fabsf(x[i]); break;
    case OP_ADD: for (int i = 0; i < 4; i++) r[i] = x[i] + y[i]; break;
    case OP_SUB: for (int i = 0; i < 4; i++) r[i] = x[i] - y[i]; break;
    case OP_MUL: for (int i = 0; i < 4; i++) r[i] = x[i] * y[i]; break;
    case OP_MAD: for (int i = 0; i < 4; i++) r[i] = x[i] * y[i] + z[i]; break;
    case OP_MIN: for (int i = 0; i < 4; i++) r[i] = x[i] < y[i] ? x[i] : y[i]; break;
    case OP_MAX: for (int i = 0; i < 4; i++) r[i] = x[i] > y[i] ? x[i] : y[i]; break;
    case OP_SLT: for (int i = 0; i < 4; i++) r[i] = x[i] < y[i] ? 1.0f : 0.0f; break;
    case OP_SGE: for (int i = 0; i < 4; i++) r[i] = x[i] >= y[i] ? 1.0f : 0.0f; break;
    case OP_DP3: r[0] = r[1] = r[2] = r[3] = x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; break;
    case OP_DP4: r[0] = r[1] = r[2] = r[3] = x[0] * y[0] + x[1] * y[1] + x[2] * y[2] + x[3] * y[3]; break;
    case OP_DPH: r[0] = r[1] = r[2] = r[3] = x[0] * y[0] + x[1] * y[1] + x[2] * y[2] + y[3]; break;
    case OP_DST: r[0] = 1; r[1] = x[1] * y[1]; r[2] = x[2]; r[3] = y[3]; break;
    case OP_RCP: r[0] = r[1] = r[2] = r[3] = x[0] == 1.0f ? 1.0f : 1.0f / x[0]; break;
    case OP_RCC: {                    // NV_vertex_program1_1: |1/x| clamped to [2^-64, 2^64]
        float v = x[0] == 1.0f ? 1.0f : 1.0f / x[0];
        float m = fabsf(v), lo = 5.42101086e-20f, hi = 1.84467441e+19f;
        if (!(m >= lo)) m = lo;       // (0 -> 1/0 = inf is clamped to the top below)
        if (m > hi) m = hi;
        r[0] = r[1] = r[2] = r[3] = (v < 0.0f || (v == 0.0f && __builtin_signbit(v))) ? -m : m;
        break;
    }
    case OP_RSQ: r[0] = r[1] = r[2] = r[3] = 1.0f / sqrtf(fabsf(x[0])); break;
    case OP_EX2: r[0] = r[1] = r[2] = r[3] = powf(2.0f, x[0]); break;
    case OP_LG2: r[0] = r[1] = r[2] = r[3] = logf(fabsf(x[0])) * 1.44269504f; break;
    case OP_POW: r[0] = r[1] = r[2] = r[3] = powf(x[0], y[0]); break;
    case OP_EXP: { float f = floorf(x[0]); r[0] = powf(2.0f, f); r[1] = x[0] - f; r[2] = powf(2.0f, x[0]); r[3] = 1; break; }
    case OP_LOG: {
        float a = fabsf(x[0]);
        float e = a > 0.0f ? floorf(logf(a) * 1.44269504f) : -1e30f;
        r[0] = e; r[1] = a > 0.0f ? a / powf(2.0f, e) : 0.0f; r[2] = a > 0.0f ? logf(a) * 1.44269504f : -1e30f; r[3] = 1;
        break;
    }
    case OP_LIT: {
        float d = x[0] > 0 ? x[0] : 0, s = x[1] > 0 ? x[1] : 0, p = clampf(x[3], -128.0f, 128.0f);
        r[0] = 1; r[1] = d; r[2] = x[0] > 0 && s > 0 ? powf(s, p) : (x[0] > 0 && p == 0 ? 1.0f : 0.0f); r[3] = 1;
        break;
    }
    case OP_FRC: for (int i = 0; i < 4; i++) r[i] = x[i] - floorf(x[i]); break;
    case OP_FLR: for (int i = 0; i < 4; i++) r[i] = floorf(x[i]); break;
    case OP_XPD: r[0] = x[1] * y[2] - x[2] * y[1]; r[1] = x[2] * y[0] - x[0] * y[2]; r[2] = x[0] * y[1] - x[1] * y[0]; break;
    case OP_ARL: a0 = (int)floorf(x[0]); return false;
    case OP_SWZ:
        for (int i = 0; i < 4; i++) {
            int e = in.ext[i];
            float val = e < 4 ? x[e] : (e == 5 ? 1.0f : 0.0f);
            r[i] = in.extNeg[i] ? -val : val;
        }
        break;
    }
    return true;
}

static void vsp_run(const VspCode &k, const GLfloat *params)
{
    Context *c = g_ctx;
    GLfloat R[kVpTemps][4];
    memset(R, 0, sizeof(R));
    int a0 = 0;
    for (int n = 0; n < k.n; n++) {
        const VInsn &in = k.insn[n];
        GLfloat x[4], y[4], z[4], r[4] = { 0, 0, 0, 0 };
        vsp_read(k, in.s[0], R, params, a0, x);
        if (kOps[in.op].nsrc > 1) vsp_read(k, in.s[1], R, params, a0, y);
        if (kOps[in.op].nsrc > 2) vsp_read(k, in.s[2], R, params, a0, z);
        if (!eval_insn(in, x, y, z, r, a0))
            continue;
        GLfloat *dst = nullptr;
        if (in.d.file == F_TEMP) {
            dst = R[in.d.reg];
        } else if (in.d.file == F_CONST) {
            int slot = in.d.reg + (in.d.rel ? a0 : 0);
            if (slot >= 0 && slot < kVpSlots && k.slotUsed[slot] && k.slot[slot].kind == P_ENV)
                dst = c->vpEnv[k.slot[slot].index];
        }
        if (dst)
            for (int i = 0; i < 4; i++)
                if (in.d.mask & (8 >> i))
                    dst[i] = r[i];
    }
}

// ---------------------------------------------------------------------------
// Programs over the native limits (more instruction slots or temporaries
// than the NV2A has): ARB_vertex_program guarantees they load, and they must
// run as written. They run here, on the CPU, per vertex, and their results
// reach the GPU through a pass-through program.
// ---------------------------------------------------------------------------

// Nonzero: every program runs on the CPU (a reference for the GPU's
// translation; tests and benches set it, as xgl_fbo_force_linear).
extern "C" int xgl_vp_force_cpu;
int xgl_vp_force_cpu = 0;

bool vp_cpu()
{
    if (!vp_active())
        return false;
    const VpProgram *p = g_ctx->vpCurrent;
    if (!p->cpuInsn)
        return false;
    if (!p->native || xgl_vp_force_cpu)
        return true;
    // Native only without the texture coordinate scaling: on the CPU while
    // a unit's texture needs it (the pass-through program applies it).
    if (!p->texScaled)
        for (int u = 0; u < kMaxUnits; u++) {
            GLfloat s[4];
            texture_coord_scale(u, s);
            if (s[0] != 1.0f || s[1] != 1.0f || s[2] != 1.0f || s[3] != 1.0f)
                return true;
        }
    return false;
}

// in: the 16 input registers; out: the output registers (OUT_*).
static void vp_cpu_run(const VpProgram *p, const GLfloat (*in)[4], GLfloat (*out)[4])
{
    GLfloat R[kVpTemps][4];
    memset(R, 0, sizeof(R));
    int a0 = 0;
    auto read = [&](const VSrc &src, GLfloat *o) {
        GLfloat v[4] = { 0, 0, 0, 1 };
        if (src.file == F_TEMP) {
            memcpy(v, R[src.reg], 16);
        } else if (src.file == F_ATTR) {
            if (src.reg < 16)
                memcpy(v, in[src.reg], 16);
        } else {
            int slot = src.reg + (src.rel ? a0 : 0);
            if (slot >= 0 && slot < kVpSlots && p->slotUsed[slot])
                param_value(p, p->slot[slot], v);
        }
        for (int i = 0; i < 4; i++)
            o[i] = src.neg ? -v[src.swz[i]] : v[src.swz[i]];
    };
    for (int n = 0; n < p->cpuCount; n++) {
        const VInsn &ins = p->cpuInsn[n];
        GLfloat x[4], y[4] = { 0, 0, 0, 0 }, z[4] = { 0, 0, 0, 0 }, r[4];
        read(ins.s[0], x);
        if (kOps[ins.op].nsrc > 1) read(ins.s[1], y);
        if (kOps[ins.op].nsrc > 2) read(ins.s[2], z);
        if (!eval_insn(ins, x, y, z, r, a0))
            continue;
        GLfloat *dst = nullptr;
        if (ins.d.file == F_TEMP && ins.d.reg < kVpTemps)
            dst = R[ins.d.reg];
        else if (ins.d.file == F_OUT && ins.d.reg < 16)
            dst = out[ins.d.reg];
        if (dst)
            for (int i = 0; i < 4; i++)
                if (ins.d.mask & (8 >> i))
                    dst[i] = r[i];
    }
}

// What the GPU draws a CPU-run program's results with: each output in an
// input register (clip-space position, colours, fog, point size, texture
// coordinates), moved to its result.
static const char kPassThrough[] =
    "!!ARBvp1.0\n"
    "MOV result.position, vertex.position;\n"
    "MOV result.color.front.primary, vertex.color;\n"
    "MOV result.color.front.secondary, vertex.color.secondary;\n"
    "MOV result.color.back.primary, vertex.attrib[7];\n"
    "MOV result.color.back.secondary, vertex.attrib[15];\n"
    "MOV result.fogcoord, vertex.fogcoord;\n"
    "MOV result.pointsize, vertex.attrib[6];\n"
    "MOV result.texcoord[0], vertex.texcoord[0];\n"
    "MOV result.texcoord[1], vertex.texcoord[1];\n"
    "MOV result.texcoord[2], vertex.texcoord[2];\n"
    "MOV result.texcoord[3], vertex.texcoord[3];\n"
    "END\n";
static VpProgram *s_passThrough;

static VpProgram *pass_through()
{
    if (s_passThrough)
        return s_passThrough;
    VpProgram *p = program_new(0);
    if (!p)
        return nullptr;
    int len = (int)sizeof(kPassThrough) - 1, pos;
    char msg[96];
    p->arbSource = (char *)malloc((size_t)len + 1);
    if (!p->arbSource || !compile(p, kPassThrough, len, &pos, msg, sizeof(msg), g_ctx->vpPointSize) ||
        !p->native) {
        program_release(p);
        free(p->arbSource);
        free(p);
        return nullptr;
    }
    memcpy(p->arbSource, kPassThrough, (size_t)len + 1);
    p->arbLength = len;
    s_passThrough = p;
    return p;
}

// The bound program run on the CPU for one vertex: its outputs (OUT_*).
void vp_cpu_vertex(const VertexSnap &s, GLfloat (*out)[4])
{
    Context *c = g_ctx;
    VpProgram *prog = c->vpCurrent;
    static const uint8_t kOwnGeneric[] = { 1, 6, 7, 12, 13, 14, 15 };
    {
        GLfloat in[16][4];
        for (int r = 0; r < 16; r++) {
            in[r][0] = in[r][1] = in[r][2] = 0.0f; in[r][3] = 1.0f;
            out[r][0] = out[r][1] = out[r][2] = 0.0f; out[r][3] = 1.0f;
        }
        memcpy(in[0], s.pos, 16);
        in[2][0] = s.normal[0]; in[2][1] = s.normal[1]; in[2][2] = s.normal[2];
        memcpy(in[3], s.color, 16);
        memcpy(in[4], s.secondary, 16);
        in[5][0] = s.fog;
        for (int u = 0; u < kMaxUnits; u++)
            memcpy(in[9 + u], s.tex[u], 16);
        for (uint8_t g : kOwnGeneric)
            memcpy(in[kGenericReg[g]], s.vattrib[g], 16);
        if (prog->cpuInsn)
            vp_cpu_run(prog, in, out);
        if (prog->positionInvariant) {
            // As the fixed-function pipeline computes it.
            const Mat4 &mv = c->modelview[c->modelviewDepth], &pr = c->projection[c->projectionDepth];
            GLfloat e[4];
            for (int r = 0; r < 4; r++)
                e[r] = mv.m[r] * s.pos[0] + mv.m[4 + r] * s.pos[1] + mv.m[8 + r] * s.pos[2] + mv.m[12 + r] * s.pos[3];
            for (int r = 0; r < 4; r++)
                out[OUT_POS][r] = pr.m[r] * e[0] + pr.m[4 + r] * e[1] + pr.m[8 + r] * e[2] + pr.m[12 + r] * e[3];
        }
    }
}

// A vertex as the program's outputs, drawn by the pass-through program: the
// clip-space position in pos, the object position kept in generic
// attribute 13 (user clip planes, gl_select.cpp).
void vp_output_snap(const VertexSnap &s, VertexSnap &d)
{
    GLfloat out[16][4];
    vp_cpu_vertex(s, out);
    d = s;
    memcpy(d.vattrib[13], s.pos, 16);
    memcpy(d.pos, out[OUT_POS], 16);
    memcpy(d.color, out[OUT_D0], 16);
    memcpy(d.secondary, out[OUT_D1], 16);
    memcpy(d.backColor, out[OUT_B0], 16);
    memcpy(d.backSecondary, out[OUT_B1], 16);
    d.fog = out[OUT_FOG][0];
    memcpy(d.vattrib[6], out[OUT_PTS], 16);
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(d.tex[u], out[OUT_T0 + u], 16);
}

// The pass-through program in place of the bound one (vertices made by
// vp_output_snap); false when it cannot be made.
static VpProgram *s_saved;
bool vp_pass_through_begin()
{
    Context *c = g_ctx;
    VpProgram *pt = pass_through();
    if (!pt)
        return false;
    s_saved = c->vpCurrent;
    c->vpCurrent = pt;
    g_snapExtras = true;
    c->dirty |= DIRTY_VIEWPORT | DIRTY_LIGHTING;
    return true;
}

void vp_pass_through_end()
{
    Context *c = g_ctx;
    c->vpCurrent = s_saved;
    g_snapExtras = false;
    c->dirty |= DIRTY_VIEWPORT | DIRTY_LIGHTING;
}

bool vp_current_invariant()
{
    return vp_active() && g_ctx->vpCurrent->positionInvariant;
}

void vp_cpu_draw(GLenum mode, const VertexSnap *v, int n)
{
    VertexSnap *o = (VertexSnap *)malloc(sizeof(VertexSnap) * (size_t)(n > 0 ? n : 1));
    if (!o)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    for (int i = 0; i < n; i++)
        vp_output_snap(v[i], o[i]);
    if (vp_pass_through_begin()) {
        validate_state();
        hw_draw_snaps(mode, o, n);
        vp_pass_through_end();
    }
    free(o);
}

static void track_matrices()
{
    Context *c = g_ctx;
    for (int a = 0; a < 24; a++) {
        GLenum which = c->trackMatrix[a][0], how = c->trackMatrix[a][1];
        if (!which)
            continue;
        Mat4 m, r;
        switch (which) {
        case GL_MODELVIEW: m = c->modelview[c->modelviewDepth]; break;
        case GL_PROJECTION: m = c->projection[c->projectionDepth]; break;
        case GL_MODELVIEW_PROJECTION_NV:
            mat_mul(m, c->projection[c->projectionDepth], c->modelview[c->modelviewDepth]); break;
        case GL_TEXTURE: { const TexUnit &u = c->unit[c->activeUnit]; m = u.stack[u.depth]; break; }
        case GL_COLOR: m = c->img.colorMatrix[c->img.colorMatrixDepth]; break;
        default: {
            if (which >= GL_TEXTURE0_ARB && which < GL_TEXTURE0_ARB + (GLenum)kMaxUnits) {
                const TexUnit &u = c->unit[which - GL_TEXTURE0_ARB];
                m = u.stack[u.depth];
                break;
            }
            int k = (int)(which - GL_MATRIX0_NV);
            m = c->progMatrix[k][c->progMatrixDepth[k]];
            break;
        }
        }
        if (how == GL_INVERSE_NV || how == GL_INVERSE_TRANSPOSE_NV) {
            if (!mat_invert(r, m))
                mat_identity(r);
            m = r;
        }
        bool tr = how == GL_TRANSPOSE_NV || how == GL_INVERSE_TRANSPOSE_NV;
        for (int row = 0; row < 4; row++)
            for (int k = 0; k < 4; k++)
                c->vpEnv[a * 4 + row][k] = tr ? m.m[row * 4 + k] : m.m[k * 4 + row];
    }
}

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

static VpProgram *lookup(GLuint name)
{
    return name ? (VpProgram *)objmap_get(g_ctx->vpObjects, name) : s_default;
}

void vp_init()
{
    Context *c = g_ctx;
    s_default = program_new(0);
    c->vpCurrent = s_default;
    c->vertexProgram = c->vpPointSize = c->vpTwoSide = false;
    c->vpErrorPos = -1;
    c->vpErrorString[0] = 0;
    for (int i = 0; i < 16; i++) {
        c->vattrib[i][0] = c->vattrib[i][1] = c->vattrib[i][2] = 0.0f;
        c->vattrib[i][3] = 1.0f;
    }
    for (int m = 0; m < kProgramMatrices; m++) {
        mat_identity(c->progMatrix[m][0]);
        c->progMatrixDepth[m] = 0;
    }
}

void vp_shutdown()
{
    Context *c = g_ctx;
    objmap_each(c->vpObjects, [](void *o) {
        VpProgram *p = (VpProgram *)o;
        program_release(p);
        free(p->source);
        free(p->arbSource);
        free(p->vsp);
        free(p);
    });
    objmap_destroy(c->vpObjects);
    names_destroy(c->vpNames);
    if (s_passThrough) {
        program_release(s_passThrough);
        free(s_passThrough->arbSource);
        free(s_passThrough);
        s_passThrough = nullptr;
    }
    if (s_default) {
        program_release(s_default);
        free(s_default->source);
        free(s_default);
        s_default = nullptr;
    }
    c->vpCurrent = nullptr;
}

bool vp_position_invariant()
{
    const Context *c = g_ctx;
    return c->vertexProgram && c->vpCurrent && c->vpCurrent->loaded && c->vpCurrent->positionInvariant &&
           c->vpCurrent->native;
}

bool vp_active()
{
    const Context *c = g_ctx;
    return c->vertexProgram && c->vpCurrent && c->vpCurrent->loaded;
}

GLenum vp_draw_check()
{
    const Context *c = g_ctx;
    if (c->vertexProgram && (!c->vpCurrent || !c->vpCurrent->loaded))
        return GL_INVALID_OPERATION;
    return 0;
}

static const DWORD kImmediateDecl[] = {
    D3DVSD_STREAM(0),
    D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT4),
    D3DVSD_END()
};

// The shader for immediate-mode draws: the program's when one is active
// and fits the hardware, else `fixed`.
DWORD vp_shader(DWORD fixed)
{
    if (!vp_active())
        return fixed;
    VpProgram *p = g_ctx->vpCurrent;
    if (p->pointSize != g_ctx->vpPointSize && p->arbSource) {
        // GL_VERTEX_PROGRAM_POINT_SIZE changed: recompile (the shader writes
        // oPts either way).
        int pos;
        char msg[96];
        compile(p, p->arbSource, p->arbLength, &pos, msg, sizeof(msg), g_ctx->vpPointSize);
    }
    if (!p->native || !p->ucode)
        return fixed;
    if (!p->handle) {
        static const DWORD kPersistent = D3DUSAGE_PERSISTENTDIFFUSE | D3DUSAGE_PERSISTENTSPECULAR |
                                         D3DUSAGE_PERSISTENTBACKDIFFUSE | D3DUSAGE_PERSISTENTBACKSPECULAR;
        if (D3DDevice_CreateVertexShader(kImmediateDecl, p->ucode, &p->handle, kPersistent) != S_OK)
            p->handle = 0;
    }
    return p->handle ? p->handle : fixed;
}

const DWORD *vp_microcode(const void **program)
{
    if (!vp_active())
        return nullptr;
    vp_shader(0);                      // recompiles for a point-size change
    VpProgram *p = g_ctx->vpCurrent;
    if (!p->native || !p->ucode)
        return nullptr;
    *program = p;
    return p->ucode;
}

int vp_generic_register(int n)
{
    return kGenericReg[n];
}

// After D3D's lazy update (gl_state.cpp hardware_overrides): the program's
// constants and GL's viewport transform in the NV2A viewport registers.
static void track_matrices();

void vp_flush()
{
    Context *c = g_ctx;
    VpProgram *p = c->vpCurrent;
    track_matrices();
    vp_send_matrix_index();
    // The parameters, each run of consecutive slots in one upload.
    static GLfloat values[kVpSlots][4];
    MatMemo memo;
    memo.key = -1;
    int run = -1;
    for (int i = 0; i <= kVpSlots; i++) {
        if (i < kVpSlots && p->slotUsed[i]) {
            param_value(p, p->slot[i], values[i], &memo);
            if (run < 0)
                run = i;
        } else if (run >= 0) {
            D3DDevice_SetVertexShaderConstant(run - 96, values[run], (DWORD)(i - run));
            run = -1;
        }
    }
    // D3D's programmable-shader viewport maps z from [0, w]; GL's clip z
    // is [-w, w]. The GL viewport may also be folded into a clamped D3D one
    // (gl_state.cpp), and framebuffer objects keep GL's row order.
    D3DVECTOR4 off, scale;
    D3DDevice_GetViewportOffsetAndScale(&off, &scale);
    float sx = 1, sy = 1, tx = 0, ty = 0;
    viewport_fold(&sx, &sy, &tx, &ty);
    float ys = c->flipY ? scale.y : -scale.y;
    float o[4] = { off.x + tx * scale.x, off.y + ty * ys, off.z + 0.5f * scale.z, 0.0f };
    float s[4] = { sx * scale.x, sy * ys, 0.5f * scale.z, 0.0f };
    if (p->positionInvariant) {
        // The composite matrix holds the viewport: scale 1, and the fixed
        // pipeline's offset (D3D's x and y viewport origin, z 0).
        o[0] = off.x - scale.x;
        o[1] = off.y + scale.y;
        o[2] = 0.0f;
        s[0] = s[1] = s[2] = 1.0f;
    }
    DWORD *q = D3DDevice_BeginPush(10);
    q[0] = (4u << 18) | 0x00000a20;           // NV097_SET_VIEWPORT_OFFSET
    memcpy(q + 1, o, 16);
    q[5] = (4u << 18) | 0x00000af0;           // NV097_SET_VIEWPORT_SCALE
    memcpy(q + 6, s, 16);
    D3DDevice_EndPush(q + 10);
    D3DDevice_SetRenderState(D3DRS_TWOSIDEDLIGHTING, c->vpTwoSide);
}

// Generic attribute n's current value (aliases go to the conventional
// state).
void vp_attrib(GLuint n, const GLfloat *v)
{
    Context *c = g_ctx;
    switch (n) {
    case 0: glVertex4fv(v); return;
    case 2: glNormal3fv(v); return;
    case 3: glColor4fv(v); return;
    case 4: glSecondaryColor3fv(v); return;
    case 5: glFogCoordf(v[0]); return;
    case 8: case 9: case 10: case 11: glMultiTexCoord4fv(GL_TEXTURE0 + (n - 8), v); return;
    case 1: memcpy(c->weight, v, 16); break;   // the vertex weights share register 1
    }
    memcpy(c->vattrib[n], v, 16);
    D3DDevice_SetVertexData4f(kGenericReg[n], v[0], v[1], v[2], v[3]);
}

// Generic attribute arrays for glArrayElement.
void vp_array_element(GLint i)
{
    Context *c = g_ctx;
    for (int n = 1; n < 16; n++) {
        const ClientArray &a = c->vattribArray[n];
        if (!a.enabled)
            continue;
        GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        fetch_array(a, (GLuint)i, 4, v, c->vattribNormalized[n]);
        vp_attrib((GLuint)n, v);
    }
}

bool vp_position_array(GLint i)
{
    Context *c = g_ctx;
    const ClientArray &a = c->vattribArray[0];
    if (!a.enabled)
        return false;
    GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    fetch_array(a, (GLuint)i, 4, v, c->vattribNormalized[0]);
    glVertex4fv(v);
    return true;
}

// Re-sends the generic attributes without conventional aliases (after
// something else used their registers).
void vp_send_attributes()
{
    Context *c = g_ctx;
    static const int own[6] = { 1, 6, 7, 12, 13, 14 };
    for (int k = 0; k < 6; k++) {
        int n = own[k];
        D3DDevice_SetVertexData4f(kGenericReg[n], c->vattrib[n][0], c->vattrib[n][1], c->vattrib[n][2],
                                  c->vattrib[n][3]);
    }
    D3DDevice_SetVertexData4f(kGenericReg[15], c->vattrib[15][0], c->vattrib[15][1], c->vattrib[15][2],
                              c->vattrib[15][3]);
    vp_send_matrix_index();
}

// The generic attribute whose register the bound program reads
// vertex.matrixindex from, -1 none.
int vp_matrix_index_attr()
{
    Context *c = g_ctx;
    if (!vp_active())
        return -1;
    return c->vpCurrent->matrixIndexAttr - 1;
}

// The current matrix indices to that register.
void vp_send_matrix_index()
{
    int g = vp_matrix_index_attr();
    if (g < 0)
        return;
    const GLuint *m = g_ctx->matrixIndex;
    D3DDevice_SetVertexData4f(kGenericReg[g], (GLfloat)m[0], (GLfloat)m[1], (GLfloat)m[2], (GLfloat)m[3]);
}

bool vp_get(GLenum pname, GLfloat *v, int *n)
{
    Context *c = g_ctx;
    *n = 1;
    switch (pname) {
    case GL_VERTEX_PROGRAM_ARB: v[0] = c->vertexProgram; return true;
    case GL_VERTEX_PROGRAM_POINT_SIZE_ARB: v[0] = c->vpPointSize; return true;
    case GL_VERTEX_PROGRAM_TWO_SIDE_ARB: v[0] = c->vpTwoSide; return true;
    case GL_PROGRAM_ERROR_POSITION_ARB: v[0] = (GLfloat)c->vpErrorPos; return true;
    case GL_VERTEX_PROGRAM_BINDING_NV: v[0] = c->vpCurrent ? (GLfloat)c->vpCurrent->name : 0.0f; return true;
    case GL_MAX_PROGRAM_MATRICES_ARB: v[0] = kProgramMatrices; return true;
    case GL_MAX_PROGRAM_MATRIX_STACK_DEPTH_ARB: v[0] = kProgramMatrixDepth; return true;
    case GL_MAX_VERTEX_ATTRIBS_ARB: v[0] = kVpMaxAttribs; return true;
    case GL_CURRENT_MATRIX_STACK_DEPTH_ARB:
    case GL_CURRENT_MATRIX_ARB:
    case GL_TRANSPOSE_CURRENT_MATRIX_ARB: {
        Mat4 m = current_matrix();
        int depth = 1;
        switch (c->matrixMode) {
        case GL_PROJECTION: depth = c->projectionDepth + 1; break;
        case GL_TEXTURE: depth = c->unit[c->activeUnit].depth + 1; break;
        case GL_MODELVIEW: depth = c->modelviewDepth + 1; break;
        case GL_MATRIX_PALETTE_ARB: depth = 1; break;
        case GL_COLOR: depth = c->img.colorMatrixDepth + 1; break;
        case GL_MODELVIEW1_ARB: depth = c->mvBlendDepth[0] + 1; break;
        case GL_MODELVIEW2_ARB: depth = c->mvBlendDepth[1] + 1; break;
        case GL_MODELVIEW3_ARB: depth = c->mvBlendDepth[2] + 1; break;
        default: depth = c->progMatrixDepth[c->matrixMode - GL_MATRIX0_ARB] + 1; break;
        }
        if (pname == GL_CURRENT_MATRIX_STACK_DEPTH_ARB) {
            v[0] = (GLfloat)depth;
            return true;
        }
        *n = 16;
        for (int i = 0; i < 16; i++)
            v[i] = pname == GL_CURRENT_MATRIX_ARB ? m.m[i] : m.m[(i % 4) * 4 + i / 4];
        return true;
    }
    }
    return false;
}

const char *vp_error_string()
{
    return g_ctx->vpErrorString;
}

} // namespace xgl

using namespace xgl;

extern "C" {

// ---------------------------------------------------------------------------
// Program objects
// ---------------------------------------------------------------------------

void APIENTRY glGenProgramsARB(GLsizei n, GLuint *programs)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++) {
        programs[i] = names_gen(g_ctx->vpNames);
        if (!programs[i])
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
}

void APIENTRY glDeleteProgramsARB(GLsizei n, const GLuint *programs)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = programs[i];
        if (!name)
            continue;
        VpProgram *p = (VpProgram *)objmap_remove(c->vpObjects, name);
        names_free(c->vpNames, name);
        if (!p)
            continue;
        if (c->vpCurrent == p)
            c->vpCurrent = s_default;
        program_release(p);
        free(p->source);
        free(p->arbSource);
        free(p->vsp);
        free(p);
    }
}

GLboolean APIENTRY glIsProgramARB(GLuint program)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    return program && objmap_get(g_ctx->vpObjects, program) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glBindProgramARB(GLenum target, GLuint program)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    VpProgram *p = lookup(program);
    if (!p) {
        p = program_new(program);
        if (!p || !names_mark(c->vpNames, program) || !objmap_put(c->vpObjects, program, p)) {
            free(p);
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
    }
    c->vpCurrent = p;
    c->dirty |= DIRTY_VIEWPORT | DIRTY_LIGHTING;
}

void APIENTRY glProgramStringARB(GLenum target, GLenum format, GLsizei len, const GLvoid *string)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_ARB || format != GL_PROGRAM_FORMAT_ASCII_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (len < 0 || (!string && len))
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    VpProgram *p = c->vpCurrent;
    int pos = -1;
    if (!compile(p, (const char *)string, (int)len, &pos, c->vpErrorString, sizeof(c->vpErrorString),
                 c->vpPointSize)) {
        c->vpErrorPos = pos;
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    }
    free(p->arbSource);
    p->arbSource = (char *)malloc((size_t)len + 1);
    if (p->arbSource) {
        memcpy(p->arbSource, string, (size_t)len);
        p->arbSource[len] = 0;
    }
    p->arbLength = p->arbSource ? (int)len : 0;
    c->vpErrorPos = -1;
    char *copy = (char *)malloc((size_t)len + 1);
    if (copy) {
        memcpy(copy, string, (size_t)len);
        copy[len] = 0;
    }
    free(p->source);
    p->source = copy;
    p->length = copy ? len : 0;
    c->dirty |= DIRTY_VIEWPORT | DIRTY_LIGHTING;
}

void APIENTRY glGetProgramStringARB(GLenum target, GLenum pname, GLvoid *string)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_ARB || pname != GL_PROGRAM_STRING_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const VpProgram *p = g_ctx->vpCurrent;
    if (p->source && string)
        memcpy(string, p->source, (size_t)p->length);
}

void APIENTRY glGetProgramivARB(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    const VpProgram *p = g_ctx->vpCurrent;
    GLint v;
    switch (pname) {
    case GL_PROGRAM_LENGTH_ARB: v = p->length; break;
    case GL_PROGRAM_FORMAT_ARB: v = GL_PROGRAM_FORMAT_ASCII_ARB; break;
    case GL_PROGRAM_BINDING_ARB: v = (GLint)p->name; break;
    case GL_PROGRAM_INSTRUCTIONS_ARB: v = p->instructions; break;
    case GL_MAX_PROGRAM_INSTRUCTIONS_ARB: v = kVpMaxInstructions; break;
    case GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB: v = p->nativeInstructions; break;
    case GL_MAX_PROGRAM_NATIVE_INSTRUCTIONS_ARB: v = kVpNativeSlots; break;
    case GL_PROGRAM_TEMPORARIES_ARB: v = p->temporaries; break;
    case GL_MAX_PROGRAM_TEMPORARIES_ARB: v = kVpTemps; break;
    case GL_PROGRAM_NATIVE_TEMPORARIES_ARB: v = p->nativeTemporaries; break;
    case GL_MAX_PROGRAM_NATIVE_TEMPORARIES_ARB: v = kVpTemps; break;
    case GL_PROGRAM_PARAMETERS_ARB: v = p->parameters; break;
    case GL_MAX_PROGRAM_PARAMETERS_ARB: v = kVpMaxParams; break;
    case GL_PROGRAM_NATIVE_PARAMETERS_ARB: v = p->parameters; break;
    case GL_MAX_PROGRAM_NATIVE_PARAMETERS_ARB: v = kVpSlots - 2; break;
    case GL_PROGRAM_ATTRIBS_ARB: v = p->attribs; break;
    case GL_MAX_PROGRAM_ATTRIBS_ARB: v = kVpMaxAttribs; break;
    case GL_PROGRAM_NATIVE_ATTRIBS_ARB: v = p->attribs; break;
    case GL_MAX_PROGRAM_NATIVE_ATTRIBS_ARB: v = kVpMaxAttribs; break;
    case GL_PROGRAM_ADDRESS_REGISTERS_ARB: v = p->addressRegs; break;
    case GL_MAX_PROGRAM_ADDRESS_REGISTERS_ARB: v = 1; break;
    case GL_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB: v = p->addressRegs; break;
    case GL_MAX_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB: v = 1; break;
    case GL_MAX_PROGRAM_LOCAL_PARAMETERS_ARB: v = kVpLocalParams; break;
    case GL_MAX_PROGRAM_ENV_PARAMETERS_ARB: v = kVpEnvParams; break;
    case GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB: v = p->loaded ? (p->native ? 1 : 0) : 1; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    params[0] = v;
}

// ---------------------------------------------------------------------------
// Parameters
// ---------------------------------------------------------------------------

static GLfloat *param_ptr(GLenum target, GLuint index, bool env)
{
    if (target != GL_VERTEX_PROGRAM_ARB) {
        set_error(GL_INVALID_ENUM);
        return nullptr;
    }
    if (index >= (GLuint)(env ? kVpEnvParams : kVpLocalParams)) {
        set_error(GL_INVALID_VALUE);
        return nullptr;
    }
    return env ? g_ctx->vpEnv[index] : g_ctx->vpCurrent->local[index];
}

void APIENTRY glProgramEnvParameter4fARB(GLenum target, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, true);
    if (p) { p[0] = x; p[1] = y; p[2] = z; p[3] = w; }
}
void APIENTRY glProgramEnvParameter4fvARB(GLenum target, GLuint index, const GLfloat *v)
{
    glProgramEnvParameter4fARB(target, index, v[0], v[1], v[2], v[3]);
}
void APIENTRY glProgramEnvParameter4dARB(GLenum target, GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w)
{
    glProgramEnvParameter4fARB(target, index, (GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w);
}
void APIENTRY glProgramEnvParameter4dvARB(GLenum target, GLuint index, const GLdouble *v)
{
    glProgramEnvParameter4fARB(target, index, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
void APIENTRY glProgramLocalParameter4fARB(GLenum target, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, false);
    if (p) { p[0] = x; p[1] = y; p[2] = z; p[3] = w; }
}
void APIENTRY glProgramLocalParameter4fvARB(GLenum target, GLuint index, const GLfloat *v)
{
    glProgramLocalParameter4fARB(target, index, v[0], v[1], v[2], v[3]);
}
void APIENTRY glProgramLocalParameter4dARB(GLenum target, GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w)
{
    glProgramLocalParameter4fARB(target, index, (GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w);
}
void APIENTRY glProgramLocalParameter4dvARB(GLenum target, GLuint index, const GLdouble *v)
{
    glProgramLocalParameter4fARB(target, index, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
void APIENTRY glGetProgramEnvParameterfvARB(GLenum target, GLuint index, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, true);
    if (p) memcpy(params, p, 16);
}
void APIENTRY glGetProgramEnvParameterdvARB(GLenum target, GLuint index, GLdouble *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, true);
    if (p) { memcpy(f, p, 16); for (int i = 0; i < 4; i++) params[i] = f[i]; }
}
void APIENTRY glGetProgramLocalParameterfvARB(GLenum target, GLuint index, GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, false);
    if (p) memcpy(params, p, 16);
}
void APIENTRY glGetProgramLocalParameterdvARB(GLenum target, GLuint index, GLdouble *params)
{
    CHECK_NOT_IN_BEGIN();
    GLfloat *p = param_ptr(target, index, false);
    if (p) for (int i = 0; i < 4; i++) params[i] = p[i];
}

// ---------------------------------------------------------------------------
// Generic attributes
// ---------------------------------------------------------------------------

#define ATTRIB_INDEX_CHECK(i) \
    if ((i) >= 16) GL_ERROR_RETURN(GL_INVALID_VALUE)

void APIENTRY glVertexAttrib4fARB(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    ATTRIB_INDEX_CHECK(i);
    GLfloat v[4] = { x, y, z, w };
    vp_attrib(i, v);
}
void APIENTRY glVertexAttrib1fARB(GLuint i, GLfloat x) { glVertexAttrib4fARB(i, x, 0, 0, 1); }
void APIENTRY glVertexAttrib2fARB(GLuint i, GLfloat x, GLfloat y) { glVertexAttrib4fARB(i, x, y, 0, 1); }
void APIENTRY glVertexAttrib3fARB(GLuint i, GLfloat x, GLfloat y, GLfloat z) { glVertexAttrib4fARB(i, x, y, z, 1); }
void APIENTRY glVertexAttrib1dARB(GLuint i, GLdouble x) { glVertexAttrib4fARB(i, (GLfloat)x, 0, 0, 1); }
void APIENTRY glVertexAttrib2dARB(GLuint i, GLdouble x, GLdouble y) { glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, 0, 1); }
void APIENTRY glVertexAttrib3dARB(GLuint i, GLdouble x, GLdouble y, GLdouble z)
{
    glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, (GLfloat)z, 1);
}
void APIENTRY glVertexAttrib4dARB(GLuint i, GLdouble x, GLdouble y, GLdouble z, GLdouble w)
{
    glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w);
}
void APIENTRY glVertexAttrib1sARB(GLuint i, GLshort x) { glVertexAttrib4fARB(i, x, 0, 0, 1); }
void APIENTRY glVertexAttrib2sARB(GLuint i, GLshort x, GLshort y) { glVertexAttrib4fARB(i, x, y, 0, 1); }
void APIENTRY glVertexAttrib3sARB(GLuint i, GLshort x, GLshort y, GLshort z) { glVertexAttrib4fARB(i, x, y, z, 1); }
void APIENTRY glVertexAttrib4sARB(GLuint i, GLshort x, GLshort y, GLshort z, GLshort w) { glVertexAttrib4fARB(i, x, y, z, w); }
void APIENTRY glVertexAttrib1fvARB(GLuint i, const GLfloat *v) { glVertexAttrib4fARB(i, v[0], 0, 0, 1); }
void APIENTRY glVertexAttrib2fvARB(GLuint i, const GLfloat *v) { glVertexAttrib4fARB(i, v[0], v[1], 0, 1); }
void APIENTRY glVertexAttrib3fvARB(GLuint i, const GLfloat *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], 1); }
void APIENTRY glVertexAttrib4fvARB(GLuint i, const GLfloat *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], v[3]); }
void APIENTRY glVertexAttrib1dvARB(GLuint i, const GLdouble *v) { glVertexAttrib4fARB(i, (GLfloat)v[0], 0, 0, 1); }
void APIENTRY glVertexAttrib2dvARB(GLuint i, const GLdouble *v) { glVertexAttrib4fARB(i, (GLfloat)v[0], (GLfloat)v[1], 0, 1); }
void APIENTRY glVertexAttrib3dvARB(GLuint i, const GLdouble *v)
{
    glVertexAttrib4fARB(i, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], 1);
}
void APIENTRY glVertexAttrib4dvARB(GLuint i, const GLdouble *v)
{
    glVertexAttrib4fARB(i, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
void APIENTRY glVertexAttrib1svARB(GLuint i, const GLshort *v) { glVertexAttrib4fARB(i, v[0], 0, 0, 1); }
void APIENTRY glVertexAttrib2svARB(GLuint i, const GLshort *v) { glVertexAttrib4fARB(i, v[0], v[1], 0, 1); }
void APIENTRY glVertexAttrib3svARB(GLuint i, const GLshort *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], 1); }
void APIENTRY glVertexAttrib4svARB(GLuint i, const GLshort *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], v[3]); }
void APIENTRY glVertexAttrib4bvARB(GLuint i, const GLbyte *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], v[3]); }
void APIENTRY glVertexAttrib4ivARB(GLuint i, const GLint *v)
{
    glVertexAttrib4fARB(i, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
void APIENTRY glVertexAttrib4ubvARB(GLuint i, const GLubyte *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], v[3]); }
void APIENTRY glVertexAttrib4usvARB(GLuint i, const GLushort *v) { glVertexAttrib4fARB(i, v[0], v[1], v[2], v[3]); }
void APIENTRY glVertexAttrib4uivARB(GLuint i, const GLuint *v)
{
    glVertexAttrib4fARB(i, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
// Normalized: GL's integer -> [0, 1] / [-1, 1] rules.
static inline GLfloat nb(GLbyte x) { return (2.0f * x + 1.0f) / 255.0f; }
static inline GLfloat ns(GLshort x) { return (2.0f * x + 1.0f) / 65535.0f; }
static inline GLfloat ni(GLint x) { return (GLfloat)((2.0 * x + 1.0) / 4294967295.0); }
void APIENTRY glVertexAttrib4NbvARB(GLuint i, const GLbyte *v) { glVertexAttrib4fARB(i, nb(v[0]), nb(v[1]), nb(v[2]), nb(v[3])); }
void APIENTRY glVertexAttrib4NsvARB(GLuint i, const GLshort *v) { glVertexAttrib4fARB(i, ns(v[0]), ns(v[1]), ns(v[2]), ns(v[3])); }
void APIENTRY glVertexAttrib4NivARB(GLuint i, const GLint *v) { glVertexAttrib4fARB(i, ni(v[0]), ni(v[1]), ni(v[2]), ni(v[3])); }
void APIENTRY glVertexAttrib4NubARB(GLuint i, GLubyte x, GLubyte y, GLubyte z, GLubyte w)
{
    glVertexAttrib4fARB(i, x / 255.0f, y / 255.0f, z / 255.0f, w / 255.0f);
}
void APIENTRY glVertexAttrib4NubvARB(GLuint i, const GLubyte *v)
{
    glVertexAttrib4fARB(i, v[0] / 255.0f, v[1] / 255.0f, v[2] / 255.0f, v[3] / 255.0f);
}
void APIENTRY glVertexAttrib4NusvARB(GLuint i, const GLushort *v)
{
    glVertexAttrib4fARB(i, v[0] / 65535.0f, v[1] / 65535.0f, v[2] / 65535.0f, v[3] / 65535.0f);
}
void APIENTRY glVertexAttrib4NuivARB(GLuint i, const GLuint *v)
{
    glVertexAttrib4fARB(i, (GLfloat)(v[0] / 4294967295.0), (GLfloat)(v[1] / 4294967295.0),
                        (GLfloat)(v[2] / 4294967295.0), (GLfloat)(v[3] / 4294967295.0));
}

void APIENTRY glVertexAttribPointerARB(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                                       const GLvoid *pointer)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (index >= 16 || size < 1 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_INT:
    case GL_UNSIGNED_INT: case GL_FLOAT: case GL_DOUBLE:
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    ClientArray &a = c->vattribArray[index];
    a.size = size;
    a.type = type;
    a.stride = stride;
    a.ptr = (const GLubyte *)pointer;
    a.buffer = c->arrayBuffer;
    c->vattribNormalized[index] = normalized != GL_FALSE;
}

void APIENTRY glEnableVertexAttribArrayARB(GLuint index)
{
    CHECK_NOT_IN_BEGIN();
    if (index >= 16)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->vattribArray[index].enabled = true;
}

void APIENTRY glDisableVertexAttribArrayARB(GLuint index)
{
    CHECK_NOT_IN_BEGIN();
    if (index >= 16)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    g_ctx->vattribArray[index].enabled = false;
}

void APIENTRY glGetVertexAttribfvARB(GLuint index, GLenum pname, GLfloat *params)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (index >= 16)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    const ClientArray &a = c->vattribArray[index];
    switch (pname) {
    case GL_VERTEX_ATTRIB_ARRAY_ENABLED_ARB: params[0] = a.enabled; break;
    case GL_VERTEX_ATTRIB_ARRAY_SIZE_ARB: params[0] = (GLfloat)(a.size ? a.size : 4); break;
    case GL_VERTEX_ATTRIB_ARRAY_STRIDE_ARB: params[0] = (GLfloat)a.stride; break;
    case GL_VERTEX_ATTRIB_ARRAY_TYPE_ARB: params[0] = (GLfloat)(a.type ? a.type : GL_FLOAT); break;
    case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED_ARB: params[0] = c->vattribNormalized[index]; break;
    case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING_ARB: params[0] = (GLfloat)buffer_name(a.buffer); break;
    case GL_CURRENT_VERTEX_ATTRIB_ARB: {
        if (index == 0)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        switch (index) {
        case 2: params[0] = c->normal[0]; params[1] = c->normal[1]; params[2] = c->normal[2]; params[3] = 1; break;
        case 3: memcpy(params, c->color, 16); break;
        case 4: memcpy(params, c->secondaryColor, 16); break;
        case 5: params[0] = c->fogCoord; params[1] = 0; params[2] = 0; params[3] = 1; break;
        case 8: case 9: case 10: case 11: memcpy(params, c->unit[index - 8].current, 16); break;
        default: memcpy(params, c->vattrib[index], 16); break;
        }
        break;
    }
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetVertexAttribivARB(GLuint index, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    GLenum before = g_ctx->error;
    glGetVertexAttribfvARB(index, pname, f);
    if (g_ctx->error != before)
        return;
    int n = pname == GL_CURRENT_VERTEX_ATTRIB_ARB ? 4 : 1;
    for (int i = 0; i < n; i++)
        params[i] = (GLint)f[i];
}

void APIENTRY glGetVertexAttribdvARB(GLuint index, GLenum pname, GLdouble *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    GLenum before = g_ctx->error;
    glGetVertexAttribfvARB(index, pname, f);
    if (g_ctx->error != before)
        return;
    int n = pname == GL_CURRENT_VERTEX_ATTRIB_ARB ? 4 : 1;
    for (int i = 0; i < n; i++)
        params[i] = f[i];
}

void APIENTRY glGetVertexAttribPointervARB(GLuint index, GLenum pname, GLvoid **pointer)
{
    CHECK_NOT_IN_BEGIN();
    if (index >= 16)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (pname != GL_VERTEX_ATTRIB_ARRAY_POINTER_ARB)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    *pointer = (GLvoid *)g_ctx->vattribArray[index].ptr;
}


// ---------------------------------------------------------------------------
// GL_NV_vertex_program
// ---------------------------------------------------------------------------

void APIENTRY glGenProgramsNV(GLsizei n, GLuint *ids) { glGenProgramsARB(n, ids); }
void APIENTRY glDeleteProgramsNV(GLsizei n, const GLuint *ids) { glDeleteProgramsARB(n, ids); }
GLboolean APIENTRY glIsProgramNV(GLuint id) { return glIsProgramARB(id); }
void APIENTRY glBindProgramNV(GLenum target, GLuint id)
{
    CHECK_NOT_IN_BEGIN();
    // 2.14.1.8: target VERTEX_PROGRAM_NV only; a state program's name cannot
    // be bound (INVALID_OPERATION); a name with no program binds without error.
    if (target != GL_VERTEX_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    VpProgram *p = id ? (VpProgram *)objmap_get(g_ctx->vpObjects, id) : nullptr;
    if (p && p->vsp)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    glBindProgramARB(target, id);
}

void APIENTRY glLoadProgramNV(GLenum target, GLuint id, GLsizei len, const GLubyte *program)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_NV && target != GL_VERTEX_STATE_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (id == 0 || len < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    {
        // 2.14.1.7: a name holding a program of the other target cannot be
        // loaded with this one.
        VpProgram *was = (VpProgram *)objmap_get(c->vpObjects, id);
        bool wasState = was && was->vsp, wasVertex = was && was->length > 0 && !was->vsp;
        if ((target == GL_VERTEX_STATE_PROGRAM_NV && wasVertex) || (target == GL_VERTEX_PROGRAM_NV && wasState))
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
    }
    if (target == GL_VERTEX_STATE_PROGRAM_NV) {
        // Parsed only: glExecuteProgramNV runs it on the CPU.
        int alen = 0;
        char *arb = nv_translate((const char *)program, (int)len, &alen);
        if (!arb || len < 8 || memcmp(program, "!!VSP1.0", 8)) {
            free(arb);
            c->vpErrorPos = 0;
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        }
        Build *b = (Build *)calloc(1, sizeof(Build));
        VpProgram *work = (VpProgram *)calloc(1, sizeof(VpProgram));
        VspCode *code = (VspCode *)calloc(1, sizeof(VspCode));
        if (!b || !work || !code) {
            free(b); free(work); free(code); free(arb);
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
        b->prog = work;
        b->src = arb;
        b->n = alen;
        b->stateProgram = true;
        s_allowRcc = true;
        parse_program(*b);
        s_allowRcc = false;
        bool ok = !b->err;
        if (ok) {
            memcpy(code->insn, b->insn, sizeof(code->insn));
            code->n = b->ninsn;
            memcpy(code->slot, work->slot, sizeof(code->slot));
            memcpy(code->slotUsed, work->slotUsed, sizeof(code->slotUsed));
        } else {
            c->vpErrorPos = b->errPos;
            snprintf(c->vpErrorString, sizeof(c->vpErrorString), "%s", b->msg);
        }
        free(b); free(work); free(arb);
        if (!ok) {
            free(code);
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        }
        VpProgram *p = (VpProgram *)objmap_get(c->vpObjects, id);
        if (!p) {
            p = program_new(id);
            if (!p || !names_mark(c->vpNames, id) || !objmap_put(c->vpObjects, id, p)) {
                free(p); free(code);
                GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
            }
        }
        free(p->vsp);
        p->vsp = code;
        char *copy = (char *)malloc((size_t)len + 1);
        if (copy) {
            memcpy(copy, program, (size_t)len);
            copy[len] = 0;
            free(p->source);
            p->source = copy;
            p->length = len;
        }
        return;
    }
    if (target != GL_VERTEX_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!id || len < 0)
        GL_ERROR_RETURN(id ? GL_INVALID_VALUE : GL_INVALID_OPERATION);
    int alen = 0;
    char *arb = nv_translate((const char *)program, (int)len, &alen);
    if (!arb) {
        c->vpErrorPos = 0;
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    }
    VpProgram *keep = c->vpCurrent;
    glBindProgramARB(GL_VERTEX_PROGRAM_ARB, id);
    if (c->vpCurrent->name == id) {
        s_allowRcc = true;            // (the translation keeps VP1.1's RCC)
        glProgramStringARB(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, alen, arb);
        s_allowRcc = false;
        VpProgram *p = c->vpCurrent;
        char *copy = (char *)malloc((size_t)len + 1);   // GetProgramString gives the NV text
        if (copy) {
            memcpy(copy, program, (size_t)len);
            copy[len] = 0;
            free(p->source);
            p->source = copy;
            p->length = len;
        }
    }
    c->vpCurrent = keep;
    free(arb);
}

void APIENTRY glExecuteProgramNV(GLenum target, GLuint id, const GLfloat *params)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_STATE_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    VpProgram *p = id ? (VpProgram *)objmap_get(g_ctx->vpObjects, id) : nullptr;
    if (!p || !p->vsp)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    track_matrices();
    vsp_run(*p->vsp, params);
}

void APIENTRY glProgramParameter4fNV(GLenum target, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    glProgramEnvParameter4fARB(target, index, x, y, z, w);
}
void APIENTRY glProgramParameter4fvNV(GLenum target, GLuint index, const GLfloat *v)
{
    glProgramEnvParameter4fARB(target, index, v[0], v[1], v[2], v[3]);
}
void APIENTRY glProgramParameter4dNV(GLenum target, GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w)
{
    glProgramEnvParameter4fARB(target, index, (GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w);
}
void APIENTRY glProgramParameter4dvNV(GLenum target, GLuint index, const GLdouble *v)
{
    glProgramEnvParameter4fARB(target, index, (GLfloat)v[0], (GLfloat)v[1], (GLfloat)v[2], (GLfloat)v[3]);
}
void APIENTRY glProgramParameters4fvNV(GLenum target, GLuint index, GLsizei count, const GLfloat *v)
{
    for (GLsizei i = 0; i < count; i++)
        glProgramEnvParameter4fARB(target, index + i, v[4 * i], v[4 * i + 1], v[4 * i + 2], v[4 * i + 3]);
}
void APIENTRY glProgramParameters4dvNV(GLenum target, GLuint index, GLsizei count, const GLdouble *v)
{
    for (GLsizei i = 0; i < count; i++)
        glProgramEnvParameter4fARB(target, index + i, (GLfloat)v[4 * i], (GLfloat)v[4 * i + 1],
                                   (GLfloat)v[4 * i + 2], (GLfloat)v[4 * i + 3]);
}
void APIENTRY glGetProgramParameterfvNV(GLenum target, GLuint index, GLenum pname, GLfloat *params)
{
    if (pname != GL_PROGRAM_PARAMETER_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    glGetProgramEnvParameterfvARB(target, index, params);
}
void APIENTRY glGetProgramParameterdvNV(GLenum target, GLuint index, GLenum pname, GLdouble *params)
{
    if (pname != GL_PROGRAM_PARAMETER_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    glGetProgramEnvParameterdvARB(target, index, params);
}

void APIENTRY glTrackMatrixNV(GLenum target, GLuint address, GLenum matrix, GLenum transform)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (address & 3 || address >= 96)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    // 2.14.5: NONE, MODELVIEW, PROJECTION, TEXTURE, TEXTUREi_ARB, COLOR (the
    // imaging subset), MODELVIEW_PROJECTION_NV, MATRIXi_NV.
    bool okm = matrix == GL_NONE || matrix == GL_MODELVIEW || matrix == GL_PROJECTION || matrix == GL_TEXTURE ||
               matrix == GL_MODELVIEW_PROJECTION_NV || matrix == GL_COLOR ||
               (matrix >= GL_TEXTURE0_ARB && matrix < GL_TEXTURE0_ARB + (GLenum)kMaxUnits) ||
               (matrix >= GL_MATRIX0_NV && matrix < GL_MATRIX0_NV + (GLenum)kProgramMatrices);
    bool okt = transform == GL_IDENTITY_NV || transform == GL_INVERSE_NV || transform == GL_TRANSPOSE_NV ||
               transform == GL_INVERSE_TRANSPOSE_NV;
    if (!okm || !okt)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    c->trackMatrix[address / 4][0] = matrix == GL_NONE ? 0 : matrix;
    c->trackMatrix[address / 4][1] = transform;
}
void APIENTRY glGetTrackMatrixivNV(GLenum target, GLuint address, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_VERTEX_PROGRAM_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (address & 3 || address >= 96)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    const GLenum *t = g_ctx->trackMatrix[address / 4];
    if (pname == GL_TRACK_MATRIX_NV) params[0] = t[0] ? (GLint)t[0] : GL_NONE;
    else if (pname == GL_TRACK_MATRIX_TRANSFORM_NV) params[0] = t[0] ? (GLint)t[1] : GL_IDENTITY_NV;
    else GL_ERROR_RETURN(GL_INVALID_ENUM);
}

void APIENTRY glGetProgramivNV(GLuint id, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    VpProgram *p = id ? (VpProgram *)objmap_get(g_ctx->vpObjects, id) : nullptr;
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    switch (pname) {
    case GL_PROGRAM_TARGET_NV: params[0] = p->vsp ? GL_VERTEX_STATE_PROGRAM_NV : GL_VERTEX_PROGRAM_NV; break;
    case GL_PROGRAM_LENGTH_NV: params[0] = p->length; break;
    case GL_PROGRAM_RESIDENT_NV: params[0] = GL_TRUE; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}
void APIENTRY glGetProgramStringNV(GLuint id, GLenum pname, GLubyte *program)
{
    CHECK_NOT_IN_BEGIN();
    VpProgram *p = id ? (VpProgram *)objmap_get(g_ctx->vpObjects, id) : nullptr;
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (pname != GL_PROGRAM_STRING_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (p->source)
        memcpy(program, p->source, (size_t)p->length);
}
void APIENTRY glRequestResidentProgramsNV(GLsizei n, const GLuint *ids)
{
    (void)ids;                          // every program is resident; unknown names are ignored
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
}
GLboolean APIENTRY glAreProgramsResidentNV(GLsizei n, const GLuint *ids, GLboolean *residences)
{
    if (n < 0) {
        set_error(GL_INVALID_VALUE);
        return GL_FALSE;
    }
    // 2.14.1.8: a zero or unknown name is INVALID_VALUE (and FALSE).
    for (GLsizei i = 0; i < n; i++) {
        if (!ids[i] || !objmap_get(g_ctx->vpObjects, ids[i])) {
            set_error(GL_INVALID_VALUE);
            return GL_FALSE;
        }
    }
    for (GLsizei i = 0; i < n; i++)
        residences[i] = GL_TRUE;
    return GL_TRUE;
}

void APIENTRY glVertexAttribPointerNV(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    if (type != GL_UNSIGNED_BYTE && type != GL_SHORT && type != GL_FLOAT && type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (type == GL_UNSIGNED_BYTE && size != 4)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    glVertexAttribPointerARB(index, size, type, type == GL_UNSIGNED_BYTE, stride, ptr);
}

void APIENTRY glVertexAttrib1fNV(GLuint i, GLfloat x) { glVertexAttrib4fARB(i, x, 0, 0, 1); }
void APIENTRY glVertexAttrib2fNV(GLuint i, GLfloat x, GLfloat y) { glVertexAttrib4fARB(i, x, y, 0, 1); }
void APIENTRY glVertexAttrib3fNV(GLuint i, GLfloat x, GLfloat y, GLfloat z) { glVertexAttrib4fARB(i, x, y, z, 1); }
void APIENTRY glVertexAttrib4fNV(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { glVertexAttrib4fARB(i, x, y, z, w); }
void APIENTRY glVertexAttrib1dNV(GLuint i, GLdouble x) { glVertexAttrib4fARB(i, (GLfloat)x, 0, 0, 1); }
void APIENTRY glVertexAttrib2dNV(GLuint i, GLdouble x, GLdouble y) { glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, 0, 1); }
void APIENTRY glVertexAttrib3dNV(GLuint i, GLdouble x, GLdouble y, GLdouble z) { glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, (GLfloat)z, 1); }
void APIENTRY glVertexAttrib4dNV(GLuint i, GLdouble x, GLdouble y, GLdouble z, GLdouble w) { glVertexAttrib4fARB(i, (GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)w); }
void APIENTRY glVertexAttrib1sNV(GLuint i, GLshort x) { glVertexAttrib4fARB(i, x, 0, 0, 1); }
void APIENTRY glVertexAttrib2sNV(GLuint i, GLshort x, GLshort y) { glVertexAttrib4fARB(i, x, y, 0, 1); }
void APIENTRY glVertexAttrib3sNV(GLuint i, GLshort x, GLshort y, GLshort z) { glVertexAttrib4fARB(i, x, y, z, 1); }
void APIENTRY glVertexAttrib4sNV(GLuint i, GLshort x, GLshort y, GLshort z, GLshort w) { glVertexAttrib4fARB(i, x, y, z, w); }
void APIENTRY glVertexAttrib4ubNV(GLuint i, GLubyte x, GLubyte y, GLubyte z, GLubyte w) { glVertexAttrib4NubARB(i, x, y, z, w); }
void APIENTRY glVertexAttrib1fvNV(GLuint i, const GLfloat *v) { glVertexAttrib1fvARB(i, v); }
void APIENTRY glVertexAttrib2fvNV(GLuint i, const GLfloat *v) { glVertexAttrib2fvARB(i, v); }
void APIENTRY glVertexAttrib3fvNV(GLuint i, const GLfloat *v) { glVertexAttrib3fvARB(i, v); }
void APIENTRY glVertexAttrib4fvNV(GLuint i, const GLfloat *v) { glVertexAttrib4fvARB(i, v); }
void APIENTRY glVertexAttrib1dvNV(GLuint i, const GLdouble *v) { glVertexAttrib1dvARB(i, v); }
void APIENTRY glVertexAttrib2dvNV(GLuint i, const GLdouble *v) { glVertexAttrib2dvARB(i, v); }
void APIENTRY glVertexAttrib3dvNV(GLuint i, const GLdouble *v) { glVertexAttrib3dvARB(i, v); }
void APIENTRY glVertexAttrib4dvNV(GLuint i, const GLdouble *v) { glVertexAttrib4dvARB(i, v); }
void APIENTRY glVertexAttrib1svNV(GLuint i, const GLshort *v) { glVertexAttrib1svARB(i, v); }
void APIENTRY glVertexAttrib2svNV(GLuint i, const GLshort *v) { glVertexAttrib2svARB(i, v); }
void APIENTRY glVertexAttrib3svNV(GLuint i, const GLshort *v) { glVertexAttrib3svARB(i, v); }
void APIENTRY glVertexAttrib4svNV(GLuint i, const GLshort *v) { glVertexAttrib4svARB(i, v); }
void APIENTRY glVertexAttrib4ubvNV(GLuint i, const GLubyte *v) { glVertexAttrib4NubvARB(i, v); }

#define ATTRIBS(name, T, k, call) \
    void APIENTRY name(GLuint index, GLsizei n, const T *v) \
    { \
        for (GLsizei j = n - 1; j >= 0; j--) /* the vertex (attribute 0) last */ \
            call(index + (GLuint)j, v + (size_t)j * k); \
    }
ATTRIBS(glVertexAttribs1fvNV, GLfloat, 1, glVertexAttrib1fvARB)
ATTRIBS(glVertexAttribs2fvNV, GLfloat, 2, glVertexAttrib2fvARB)
ATTRIBS(glVertexAttribs3fvNV, GLfloat, 3, glVertexAttrib3fvARB)
ATTRIBS(glVertexAttribs4fvNV, GLfloat, 4, glVertexAttrib4fvARB)
ATTRIBS(glVertexAttribs1dvNV, GLdouble, 1, glVertexAttrib1dvARB)
ATTRIBS(glVertexAttribs2dvNV, GLdouble, 2, glVertexAttrib2dvARB)
ATTRIBS(glVertexAttribs3dvNV, GLdouble, 3, glVertexAttrib3dvARB)
ATTRIBS(glVertexAttribs4dvNV, GLdouble, 4, glVertexAttrib4dvARB)
ATTRIBS(glVertexAttribs1svNV, GLshort, 1, glVertexAttrib1svARB)
ATTRIBS(glVertexAttribs2svNV, GLshort, 2, glVertexAttrib2svARB)
ATTRIBS(glVertexAttribs3svNV, GLshort, 3, glVertexAttrib3svARB)
ATTRIBS(glVertexAttribs4svNV, GLshort, 4, glVertexAttrib4svARB)
ATTRIBS(glVertexAttribs4ubvNV, GLubyte, 4, glVertexAttrib4NubvARB)
#undef ATTRIBS

void APIENTRY glGetVertexAttribfvNV(GLuint index, GLenum pname, GLfloat *params)
{
    GLenum p = pname == GL_ATTRIB_ARRAY_SIZE_NV ? GL_VERTEX_ATTRIB_ARRAY_SIZE_ARB
             : pname == GL_ATTRIB_ARRAY_STRIDE_NV ? GL_VERTEX_ATTRIB_ARRAY_STRIDE_ARB
             : pname == GL_ATTRIB_ARRAY_TYPE_NV ? GL_VERTEX_ATTRIB_ARRAY_TYPE_ARB
             : pname == GL_CURRENT_ATTRIB_NV ? GL_CURRENT_VERTEX_ATTRIB_ARB : 0;
    if (!p)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    glGetVertexAttribfvARB(index, p, params);
}
void APIENTRY glGetVertexAttribivNV(GLuint index, GLenum pname, GLint *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    GLenum before = g_ctx->error;
    glGetVertexAttribfvNV(index, pname, f);
    if (g_ctx->error != before)
        return;
    for (int i = 0; i < (pname == GL_CURRENT_ATTRIB_NV ? 4 : 1); i++)
        params[i] = (GLint)f[i];
}
void APIENTRY glGetVertexAttribdvNV(GLuint index, GLenum pname, GLdouble *params)
{
    GLfloat f[4] = { 0, 0, 0, 0 };
    GLenum before = g_ctx->error;
    glGetVertexAttribfvNV(index, pname, f);
    if (g_ctx->error != before)
        return;
    for (int i = 0; i < (pname == GL_CURRENT_ATTRIB_NV ? 4 : 1); i++)
        params[i] = f[i];
}
void APIENTRY glGetVertexAttribPointervNV(GLuint index, GLenum pname, GLvoid **pointer)
{
    if (pname != GL_ATTRIB_ARRAY_POINTER_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    glGetVertexAttribPointervARB(index, GL_VERTEX_ATTRIB_ARRAY_POINTER_ARB, pointer);
}

} // extern "C"
