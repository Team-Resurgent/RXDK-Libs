/*
 * libgl: client vertex arrays (glDrawArrays, glDrawElements, glArrayElement,
 * glInterleavedArrays).
 *
 * The GPU cannot read the application's arrays directly (they live in
 * ordinary virtual memory), and D3D's own "UP" draws copy the vertices into
 * the push buffer anyway. So each draw packs the enabled arrays into one
 * interleaved stream in the layout the matching D3D vertex declaration
 * describes, and hands it to DrawVerticesUP. Attributes without an array use
 * the persistent current values (see gl_vertex.cpp). Large draws are split on
 * primitive boundaries.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"
#include <xgraphics.h>

namespace xgl {

// Scratch space for one packed chunk.
// Kept under half of the smallest push buffer D3D allows (64 KB): DrawVerticesUP
// copies the chunk into one push-buffer bracket (see gl_vertex.cpp).
static const UINT kScratchBytes = 24 * 1024;
static uint8_t *s_scratch;

// Vertex layout of the packed stream.
struct Layout {
    uint32_t key;
    UINT stride;
    int posSize;                      // 2, 3, 4
    bool normal;
    bool color;
    bool backColor;                   // colour also feeds BACKDIFFUSE (two-sided colour material)
    bool secondary;                   // GL 1.4 secondary colour -> SPECULAR
    bool fog;                         // GL 1.4 fog coordinate -> FOG
    int texSize[kMaxUnits];           // 0 = no stream (current value), 2 or 3
    UINT texOffset[kMaxUnits];
    UINT normalOffset, colorOffset, backColorOffset, secondaryOffset, fogOffset;
};

// An array's data: an offset into its buffer object, or a client pointer.
static inline const GLubyte *aptr(const ClientArray &a)
{
    return resolve_pointer(a.buffer, a.ptr);
}

struct ShaderCacheEntry {
    uint32_t key;
    DWORD handle;
};
static const int kShaderCache = 48;
static ShaderCacheEntry s_shaders[kShaderCache];
static int s_shaderCount;
static int s_shaderNext;

static const DWORD kPersistent = D3DUSAGE_PERSISTENTDIFFUSE | D3DUSAGE_PERSISTENTSPECULAR |
                                 D3DUSAGE_PERSISTENTBACKDIFFUSE | D3DUSAGE_PERSISTENTBACKSPECULAR;

void arrays_init()
{
    s_scratch = (uint8_t *)malloc(kScratchBytes);
    s_shaderCount = 0;
    s_shaderNext = 0;
}

static void hw_shutdown();

void arrays_shutdown()
{
    hw_shutdown();
    D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    for (int i = 0; i < s_shaderCount; i++)
        D3DDevice_DeleteVertexShader(s_shaders[i].handle);
    s_shaderCount = 0;
    free(s_scratch);
    s_scratch = nullptr;
}

static DWORD shader_for(const Layout &L)
{
    for (int i = 0; i < s_shaderCount; i++)
        if (s_shaders[i].key == L.key)
            return s_shaders[i].handle;

    DWORD decl[16];
    int n = 0;
    decl[n++] = D3DVSD_STREAM(0);
    static const DWORD posType[5] = { 0, 0, D3DVSDT_FLOAT2, D3DVSDT_FLOAT3, D3DVSDT_FLOAT4 };
    decl[n++] = D3DVSD_REG(D3DVSDE_POSITION, posType[L.posSize]);
    if (L.normal)
        decl[n++] = D3DVSD_REG(D3DVSDE_NORMAL, D3DVSDT_FLOAT3);
    if (L.color)
        decl[n++] = D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR);
    if (L.backColor)
        decl[n++] = D3DVSD_REG(D3DVSDE_BACKDIFFUSE, D3DVSDT_D3DCOLOR);
    if (L.secondary)
        decl[n++] = D3DVSD_REG(D3DVSDE_SPECULAR, D3DVSDT_D3DCOLOR);
    if (L.fog)
        decl[n++] = D3DVSD_REG(D3DVSDE_FOG, D3DVSDT_FLOAT1);
    static const DWORD texType[5] = { 0, 0, D3DVSDT_FLOAT2, D3DVSDT_FLOAT3, D3DVSDT_FLOAT4 };
    for (int u = 0; u < kMaxUnits; u++)
        if (L.texSize[u])
            decl[n++] = D3DVSD_REG(D3DVSDE_TEXCOORD0 + u, texType[L.texSize[u]]);
    decl[n++] = D3DVSD_END();

    DWORD handle = 0;
    if (D3DDevice_CreateVertexShader(decl, nullptr, &handle, kPersistent) != S_OK)
        return 0;

    if (s_shaderCount < kShaderCache) {
        s_shaders[s_shaderCount].key = L.key;
        s_shaders[s_shaderCount].handle = handle;
        s_shaderCount++;
    } else {
        // Replace round-robin; never the one currently set.
        int slot = s_shaderNext;
        if (s_shaders[slot].handle == g_ctx->currentShader)
            slot = (slot + 1) % kShaderCache;
        s_shaderNext = (slot + 1) % kShaderCache;
        D3DDevice_DeleteVertexShader(s_shaders[slot].handle);
        s_shaders[slot].key = L.key;
        s_shaders[slot].handle = handle;
    }
    return handle;
}

static bool build_layout(Layout &L)
{
    Context *c = g_ctx;
    memset(&L, 0, sizeof(L));
    if (!c->vertexArray.enabled)
        return false;
    L.posSize = c->vertexArray.size;
    UINT off = 4u * L.posSize;
    if (c->normalArray.enabled) {
        L.normal = true;
        L.normalOffset = off;
        off += 12;
    }
    if (c->colorArray.enabled) {
        L.color = true;
        L.colorOffset = off;
        off += 4;
        if (c->backColorNeeded) {
            L.backColor = true;
            L.backColorOffset = off;
            off += 4;
        }
    }
    if (c->secondaryColorArray.enabled) {
        L.secondary = true;
        L.secondaryOffset = off;
        off += 4;
    }
    if (c->fogCoordArray.enabled) {
        L.fog = true;
        L.fogOffset = off;
        off += 4;
    }
    for (int u = 0; u < kMaxUnits; u++) {
        // Only units that texture need coordinates; a unit without an array
        // uses the current coordinate.
        if (!unit_textured(u))
            continue;
        if (texgen_active(u)) {
            // 3 wide so D3D loads the full texture matrix for the generated
            // (s,t,r,q); the values come from the array or the current one.
            L.texSize[u] = 3;
        } else if (c->texArray[u].enabled) {
            // 2 or 3 wide: D3D's fixed-function texture transform has no
            // case for 4 (4-wide arrays are drawn by draw_immediate instead).
            L.texSize[u] = c->texArray[u].size <= 2 ? 2 : 3;
        } else {
            continue;
        }
        L.texOffset[u] = off;
        off += 4u * L.texSize[u];
    }
    L.stride = off;
    L.key = (uint32_t)L.posSize | (L.normal ? 8u : 0u) | (L.color ? 16u : 0u) |
            (L.backColor ? (1u << 20) : 0u) | (L.secondary ? (1u << 21) : 0u) |
            (L.fog ? (1u << 22) : 0u);
    for (int u = 0; u < kMaxUnits; u++)
        L.key |= (uint32_t)L.texSize[u] << (5 + 3 * u);
    return true;
}

// Reads element i of an array as floats. normalized: GL's integer->float
// rule for colours and normals.
static void fetch(const ClientArray &a, GLuint i, int want, float *out, bool normalized)
{
    int typeSize;
    switch (a.type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: typeSize = 1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: typeSize = 2; break;
    case GL_DOUBLE: typeSize = 8; break;
    default: typeSize = 4; break;
    }
    GLsizei stride = a.stride ? a.stride : a.size * typeSize;
    const GLubyte *base = aptr(a);
    if (!base) {
        for (int k = 0; k < want; k++)
            out[k] = 0.0f;
        return;
    }
    const GLubyte *p = base + (size_t)i * stride;
    int n = a.size < want ? a.size : want;
    for (int k = 0; k < n; k++) {
        float v;
        switch (a.type) {
        case GL_FLOAT:  __builtin_memcpy(&v, p + 4 * k, 4); break;
        case GL_DOUBLE: { double d; __builtin_memcpy(&d, p + 8 * k, 8); v = (float)d; break; }
        case GL_BYTE: {
            GLbyte b = ((const GLbyte *)p)[k];
            v = normalized ? (2.0f * b + 1.0f) / 255.0f : (float)b;
            break;
        }
        case GL_UNSIGNED_BYTE: {
            GLubyte b = p[k];
            v = normalized ? b / 255.0f : (float)b;
            break;
        }
        case GL_SHORT: {
            GLshort s; __builtin_memcpy(&s, p + 2 * k, 2);
            v = normalized ? (2.0f * s + 1.0f) / 65535.0f : (float)s;
            break;
        }
        case GL_UNSIGNED_SHORT: {
            GLushort s; __builtin_memcpy(&s, p + 2 * k, 2);
            v = normalized ? s / 65535.0f : (float)s;
            break;
        }
        case GL_INT: {
            GLint s; __builtin_memcpy(&s, p + 4 * k, 4);
            v = normalized ? (float)((2.0 * s + 1.0) / 4294967295.0) : (float)s;
            break;
        }
        case GL_UNSIGNED_INT: {
            GLuint s; __builtin_memcpy(&s, p + 4 * k, 4);
            v = normalized ? (float)(s / 4294967295.0) : (float)s;
            break;
        }
        default: v = 0.0f; break;
        }
        out[k] = v;
    }
}

void fetch_array(const ClientArray &a, GLuint i, int want, float *out, bool normalized)
{
    fetch(a, i, want, out, normalized);
}

static inline uint8_t to_u8(float v)
{
    v = clampf(v, 0.0f, 1.0f);
    return (uint8_t)(v * 255.0f + 0.5f);
}

static void pack_vertex(const Layout &L, uint8_t *dst, GLuint i)
{
    Context *c = g_ctx;
    float v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    const ClientArray &va = c->vertexArray;
    if (va.type == GL_FLOAT && aptr(va)) {
        GLsizei stride = va.stride ? va.stride : va.size * 4;
        memcpy(dst, aptr(va) + (size_t)i * stride, 4u * L.posSize);
    } else {
        fetch(va, i, L.posSize, v, false);
        memcpy(dst, v, 4u * L.posSize);
    }

    if (L.normal) {
        float n[3] = { 0.0f, 0.0f, 1.0f };
        fetch(c->normalArray, i, 3, n, true);
        memcpy(dst + L.normalOffset, n, 12);
    }

    if (L.color) {
        const ClientArray &ca = c->colorArray;
        uint32_t argb;
        if (ca.type == GL_UNSIGNED_BYTE && aptr(ca)) {
            GLsizei stride = ca.stride ? ca.stride : ca.size;
            const GLubyte *p = aptr(ca) + (size_t)i * stride;
            uint32_t a = ca.size == 4 ? p[3] : 255u;
            argb = (a << 24) | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        } else {
            float col[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            fetch(ca, i, 4, col, true);
            argb = ((uint32_t)to_u8(col[3]) << 24) | ((uint32_t)to_u8(col[0]) << 16) |
                   ((uint32_t)to_u8(col[1]) << 8) | to_u8(col[2]);
        }
        memcpy(dst + L.colorOffset, &argb, 4);
        if (L.backColor)
            memcpy(dst + L.backColorOffset, &argb, 4);
    }

    if (L.secondary) {
        float col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        fetch(c->secondaryColorArray, i, 3, col, true);
        uint32_t argb = ((uint32_t)to_u8(col[0]) << 16) | ((uint32_t)to_u8(col[1]) << 8) | to_u8(col[2]);
        memcpy(dst + L.secondaryOffset, &argb, 4);
    }
    if (L.fog) {
        float f = 0.0f;
        fetch(c->fogCoordArray, i, 1, &f, false);
        memcpy(dst + L.fogOffset, &f, 4);
    }

    for (int u = 0; u < kMaxUnits; u++) {
        if (!L.texSize[u])
            continue;
        float t[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        if (c->texArray[u].enabled)
            fetch(c->texArray[u], i, 4, t, false);
        else
            memcpy(t, c->unit[u].current, sizeof(t));
        memcpy(dst + L.texOffset[u], t, 4u * L.texSize[u]);
    }
}

// Source-index providers for the chunker.
struct IndexSource {
    GLint first;                      // DrawArrays
    const void *indices;              // DrawElements (NULL for DrawArrays)
    GLenum type;
    bool ranged = false;              // DrawRangeElements: every index is in start..end
    GLuint start = 0, end = 0;
    inline GLuint get(GLsizei k) const
    {
        if (!indices)
            return (GLuint)(first + k);
        switch (type) {
        case GL_UNSIGNED_BYTE:  return ((const GLubyte *)indices)[k];
        case GL_UNSIGNED_SHORT: return ((const GLushort *)indices)[k];
        default:                return ((const GLuint *)indices)[k];
        }
    }
};

static void draw_packed(const Layout &L, D3DPRIMITIVETYPE pt, const IndexSource &src,
                        const GLsizei *seq, GLsizei n)
{
    uint8_t *d = s_scratch;
    for (GLsizei k = 0; k < n; k++, d += L.stride)
        pack_vertex(L, d, src.get(seq[k]));
    D3DDevice_DrawVerticesUP(pt, (UINT)n, s_scratch, L.stride);
}

// Trims a vertex count to whole primitives.
static GLsizei usable_count(GLenum mode, GLsizei count)
{
    switch (mode) {
    case GL_POINTS:         return count;
    case GL_LINES:          return count & ~1;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:      return count >= 2 ? count : 0;
    case GL_TRIANGLES:      return count - count % 3;
    case GL_TRIANGLE_STRIP:
    case GL_TRIANGLE_FAN:
    case GL_POLYGON:        return count >= 3 ? count : 0;
    case GL_QUADS:          return count & ~3;
    case GL_QUAD_STRIP:     return count >= 4 ? (count & ~1) : 0;
    }
    return 0;
}

// Arrays carrying 4-component texture coordinates need the real q at the
// GPU: the perspective divide happens per pixel after interpolation, so
// dividing by q per vertex would warp the texture. D3D's fixed-function
// declarations stop at 3 components, so these draws go through the Xbox
// Begin/End path (glArrayElement), which writes the whole (s,t,r,q).
// Feedback, selection and stippled lines are assembled on the CPU from the
// glBegin/glEnd path as well.
// GL 1.4 point fade: with multisampling, the alpha of points below the
// threshold size is scaled per vertex (gl_vertex.cpp point_fade), which
// only the immediate path does.
static bool point_fade_possible(GLenum mode)
{
    Context *c = g_ctx;
    if (mode != GL_POINTS || !c->samples || !c->multisample || c->fbo || c->pointFadeThreshold <= 0.0f ||
        vp_active())
        return false;
    const GLfloat *a = c->pointAttenuation;
    bool attenuated = a[0] != 1.0f || a[1] != 0.0f || a[2] != 0.0f;
    GLfloat size = clampf(c->pointSize, c->pointSizeMin, c->pointSizeMax);
    return attenuated || size < c->pointFadeThreshold;
}

static bool needs_immediate(GLenum mode)
{
    Context *c = g_ctx;
    set_drawing_mode(mode);                   // what clip_planes_on_cpu decides by
    if (cpu_prim_needed(mode) || vp_active())   // vertex programs: generic attributes per vertex
        return true;
    if (point_fade_possible(mode))
        return true;
    if (mode >= GL_TRIANGLES && draw_passes(mode) > 1 && draw_passes_ordered(mode))
        return true;                          // multipass primitive by primitive (hw_draw_snaps)
    if ((c->vertexBlend && c->weightArray.enabled) || (c->vertexWeighting && c->vtxWeightArray.enabled) ||
        cpu_blend_active())
        return true;                          // blend weights per vertex (a palette: blended on the CPU)
    if (c->edgeFlagArray.enabled && mode >= GL_TRIANGLES &&
        (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL))
        return true;                          // per-vertex edge flags (glArrayElement)
    for (int u = 0; u < kMaxUnits; u++)
        if (c->texArray[u].enabled && unit_textured(u) &&
            c->texArray[u].size == 4)
            return true;
    return false;
}

// Array draws leave the current attributes as they were (drivers do not
// update them from the arrays); the hardware's persistent registers are
// put back after a draw that streamed them.
struct SavedCurrent {
    GLfloat color[4], normal[3], secondary[4], fog, tex[kMaxUnits][4];
};

static void save_current(SavedCurrent &s)
{
    Context *c = g_ctx;
    memcpy(s.color, c->color, sizeof(s.color));
    memcpy(s.normal, c->normal, sizeof(s.normal));
    memcpy(s.secondary, c->secondaryColor, sizeof(s.secondary));
    s.fog = c->fogCoord;
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(s.tex[u], c->unit[u].current, sizeof(s.tex[u]));
}

static void restore_current(const SavedCurrent &s)
{
    Context *c = g_ctx;
    memcpy(c->color, s.color, sizeof(s.color));
    memcpy(c->normal, s.normal, sizeof(s.normal));
    memcpy(c->secondaryColor, s.secondary, sizeof(s.secondary));
    c->fogCoord = s.fog;
    for (int u = 0; u < kMaxUnits; u++)
        memcpy(c->unit[u].current, s.tex[u], sizeof(s.tex[u]));
    if (c->colorMaterial)
        track_color_material(c->color);
    send_current_attributes();
}

static void draw_immediate(GLenum mode, GLsizei count, const IndexSource &src)
{
    SavedCurrent s;
    save_current(s);
    glBegin(mode);
    for (GLsizei k = 0; k < count; k++)
        glArrayElement((GLint)src.get(k));
    glEnd();
    restore_current(s);
}

static void draw_arrays_chunks(GLenum mode, GLsizei count, const IndexSource &src, const Layout &L);

// ---------------------------------------------------------------------------
// Arrays the NV2A fetches itself
// ---------------------------------------------------------------------------
//
// When every array a draw reads is in a buffer object (which lives in
// GPU-readable memory, gl_buffer.cpp) in a format the NV2A reads (floats,
// normalized unsigned bytes, shorts: hw_format), each array becomes a vertex
// stream pointing into the buffer and D3D draws them with DrawVertices or
// DrawIndexedVertices: no vertex is touched by the processor. Under a vertex
// program the streams go to the registers the program reads (the
// conventional arrays at D3D's input registers, generic ones at theirs);
// under the fixed pipeline to D3D's fixed-function inputs. Anything else
// (client memory, other types, texgen whose non-generated components come
// from a 1/2/4-wide array or the current coordinate, 4-wide coordinates
// under the fixed pipeline) takes the packed path below.

static int type_size(GLenum type);

struct HwStream {
    const uint8_t *base;              // the array's first element
    UINT stride;
    DWORD reg, type;                  // D3DVSDE_* register, D3DVSDT_FLOAT*
};

static UINT array_stride(const ClientArray &a)
{
    return a.stride ? (UINT)a.stride : (UINT)(a.size * type_size(a.type));
}

// The NV2A vertex format that reads a's elements as GL does, 0 when there is
// none. normalized: GL maps the integers to [0, 1] / [-1, 1] (colours,
// normals, generic attributes set so); otherwise they are taken as they are.
// The NV2A reads unsigned bytes only normalized (UB_OGL, in R, G, B, A
// order) and signed shorts either way (S32K, S1); it has no signed byte,
// int or double formats.
static DWORD hw_format(const ClientArray &a, bool normalized)
{
    static const DWORD kFloat[5] = { 0, D3DVSDT_FLOAT1, D3DVSDT_FLOAT2, D3DVSDT_FLOAT3, D3DVSDT_FLOAT4 };
    static const DWORD kUbyte[5] = { 0, D3DVSDT_PBYTE1, D3DVSDT_PBYTE2, D3DVSDT_PBYTE3, D3DVSDT_PBYTE4 };
    static const DWORD kShort[5] = { 0, D3DVSDT_SHORT1, D3DVSDT_SHORT2, D3DVSDT_SHORT3, D3DVSDT_SHORT4 };
    static const DWORD kNormShort[5] = { 0, D3DVSDT_NORMSHORT1, D3DVSDT_NORMSHORT2, D3DVSDT_NORMSHORT3,
                                         D3DVSDT_NORMSHORT4 };
    if (a.size < 1 || a.size > 4)
        return 0;
    switch (a.type) {
    case GL_FLOAT: return kFloat[a.size];
    case GL_UNSIGNED_BYTE: return normalized ? kUbyte[a.size] : 0;
    case GL_SHORT: return normalized ? kNormShort[a.size] : kShort[a.size];
    }
    return 0;
}

static const uint8_t *staged_base(const ClientArray &a);

// Adds a as a stream into reg; false when the hardware cannot fetch it.
// An array in client memory is read from its copy in the staging ring when
// the draw staged it (stage_client_arrays).
static bool hw_add(HwStream *s, int &n, const ClientArray &a, DWORD reg, int minSize, int maxSize,
                   bool normalized = false)
{
    bool onGpu = buffer_on_gpu(a.buffer);
    const uint8_t *staged = onGpu ? nullptr : staged_base(a);
    if ((!onGpu && !staged) || a.size < minSize || a.size > maxSize || n >= 16)
        return false;
    DWORD format = hw_format(a, normalized);
    if (!format)
        return false;
    UINT stride = array_stride(a);
    uintptr_t off = onGpu ? (uintptr_t)a.ptr : (uintptr_t)staged;
    if (stride > 255 || (stride & 3) || (off & 3))
        return false;
    s[n].base = onGpu ? resolve_pointer(a.buffer, a.ptr) : staged;
    if (onGpu)
        buffer_mark_used(a.buffer);
    s[n].stride = stride;
    s[n].reg = reg;
    s[n].type = format;
    n++;
    return true;
}

// The streams of the draw, or -1 when it cannot be fetched by the hardware.
// texSize gets the fixed pipeline's texture coordinate widths (2 or 3).
static int hw_streams(GLenum mode, HwStream *s, int texSize[kMaxUnits], const void **program, const DWORD **ucode)
{
    Context *c = g_ctx;
    *program = nullptr;
    *ucode = nullptr;
    if (cpu_prim_needed(mode) || (c->vertexBlend && c->weightArray.enabled) ||
        (c->vertexWeighting && c->vtxWeightArray.enabled) || cpu_blend_active())
        return -1;
    if (c->edgeFlagArray.enabled && mode >= GL_TRIANGLES &&
        (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL))
        return -1;
    // A program's vertex.weight and vertex.matrixindex arrays: per vertex
    // (glArrayElement), they have no stream here.
    if (vp_active() && (c->weightArray.enabled || (c->matrixIndexArray.enabled && vp_matrix_index_attr() >= 0)))
        return -1;
    int n = 0;
    if (vp_active()) {
        *ucode = vp_microcode(program);
        if (!*ucode)
            return -1;
        // Generic arrays take their registers; a conventional array whose
        // register a generic one has is left out (they alias).
        uint32_t used = 0;
        for (int g = 0; g < 16; g++) {
            const ClientArray &a = c->vattribArray[g];
            if (!a.enabled)
                continue;
            DWORD reg = (DWORD)vp_generic_register(g);
            if (!hw_add(s, n, a, reg, 1, 4, c->vattribNormalized[g]))
                return -1;
            used |= 1u << reg;
        }
        struct { const ClientArray *a; DWORD reg; bool normalized; } conv[] = {
            { &c->vertexArray, D3DVSDE_POSITION, false }, { &c->normalArray, D3DVSDE_NORMAL, true },
            { &c->colorArray, D3DVSDE_DIFFUSE, true }, { &c->secondaryColorArray, D3DVSDE_SPECULAR, true },
            { &c->fogCoordArray, D3DVSDE_FOG, false },
        };
        for (auto &k : conv)
            if (k.a->enabled && !(used & (1u << k.reg)) && !hw_add(s, n, *k.a, k.reg, 1, 4, k.normalized))
                return -1;
        for (int u = 0; u < kMaxUnits; u++) {
            DWORD reg = D3DVSDE_TEXCOORD0 + (DWORD)u;
            if (c->texArray[u].enabled && !(used & (1u << reg)) && !hw_add(s, n, c->texArray[u], reg, 1, 4))
                return -1;
        }
        if (!(used & 1u) && !c->vertexArray.enabled)
            return -1;
        for (int u = 0; u < kMaxUnits; u++)
            texSize[u] = 2;
        return n;
    }
    if (!c->vertexArray.enabled || !hw_add(s, n, c->vertexArray, D3DVSDE_POSITION, 2, 4))
        return -1;
    if (c->normalArray.enabled && !hw_add(s, n, c->normalArray, D3DVSDE_NORMAL, 3, 3, true))
        return -1;
    if (c->colorArray.enabled) {
        if (!hw_add(s, n, c->colorArray, D3DVSDE_DIFFUSE, 3, 4, true))
            return -1;
        if (c->backColorNeeded && !hw_add(s, n, c->colorArray, D3DVSDE_BACKDIFFUSE, 3, 4, true))
            return -1;
    }
    if (c->secondaryColorArray.enabled && !hw_add(s, n, c->secondaryColorArray, D3DVSDE_SPECULAR, 3, 4, true))
        return -1;
    if (c->fogCoordArray.enabled && !hw_add(s, n, c->fogCoordArray, D3DVSDE_FOG, 1, 1))
        return -1;
    for (int u = 0; u < kMaxUnits; u++) {
        texSize[u] = 2;
        if (!unit_textured(u))
            continue;
        if (texgen_active(u)) {
            // D3D sets a unit's texture transform up only for a coordinate
            // its declaration has, 3 wide (measured, local/texgen-vbo: with
            // none, or 2 wide, the coordinates came out constant). A 3-wide
            // array is that input. Without an array, when the components
            // not generated do not reach the sampled coordinates, any 3-float
            // stream will do (the generator replaces the rest): the position
            // or normal one. Anything else takes the packed path.
            texSize[u] = 3;
            const ClientArray &ta = c->texArray[u];
            if (ta.enabled) {
                if (ta.size != 3 || !hw_add(s, n, ta, D3DVSDE_TEXCOORD0 + (DWORD)u, 3, 3))
                    return -1;
                continue;
            }
            if (!texgen_hides_inputs(u) || n >= 16)
                return -1;
            int k = 0;
            while (k < n && !((s[k].reg == D3DVSDE_POSITION || s[k].reg == D3DVSDE_NORMAL) &&
                              (s[k].type == D3DVSDT_FLOAT3 || s[k].type == D3DVSDT_FLOAT4)))
                k++;
            if (k == n)
                return -1;
            s[n] = s[k];
            s[n].reg = D3DVSDE_TEXCOORD0 + (DWORD)u;
            s[n].type = D3DVSDT_FLOAT3;
            n++;
            continue;
        }
        if (!c->texArray[u].enabled)
            continue;                  // the current coordinate
        if (!hw_add(s, n, c->texArray[u], D3DVSDE_TEXCOORD0 + (DWORD)u, 2, 3))
            return -1;
        texSize[u] = c->texArray[u].size;
    }
    return n;
}

// Vertex shaders for stream layouts: the declaration (and the program's
// microcode under a vertex program) to its D3D handle.
struct HwShader {
    const void *program;              // null: fixed function
    DWORD decl[2 * 16 + 1];
    int declLength;
    DWORD handle;
};
static const int kHwShaders = 32;
static HwShader s_hwShaders[kHwShaders];
static int s_hwShaderCount, s_hwShaderNext;

static void hw_shader_delete(HwShader &h)
{
    if (g_ctx->currentShader == h.handle) {
        g_ctx->currentShader = 0;
        D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    }
    D3DDevice_DeleteVertexShader(h.handle);
    h.handle = 0;
}

void arrays_forget_program(const void *program)
{
    for (int i = 0; i < s_hwShaderCount; i++)
        if (s_hwShaders[i].program == program && s_hwShaders[i].handle) {
            hw_shader_delete(s_hwShaders[i]);
            s_hwShaders[i].program = nullptr;
            s_hwShaders[i].declLength = 0;    // free for reuse
        }
}

static DWORD hw_shader(const HwStream *s, int n, const void *program, const DWORD *ucode)
{
    DWORD decl[2 * 16 + 1];
    int len = 0;
    for (int k = 0; k < n; k++) {
        decl[len++] = D3DVSD_STREAM(k);
        decl[len++] = D3DVSD_REG(s[k].reg, s[k].type);
    }
    decl[len++] = D3DVSD_END();
    int freeSlot = -1;
    for (int i = 0; i < s_hwShaderCount; i++) {
        HwShader &h = s_hwShaders[i];
        if (!h.handle) {
            if (freeSlot < 0)
                freeSlot = i;
            continue;
        }
        if (h.program == program && h.declLength == len && !memcmp(h.decl, decl, (size_t)len * sizeof(DWORD)))
            return h.handle;
    }
    DWORD handle = 0;
    if (D3DDevice_CreateVertexShader(decl, ucode, &handle, kPersistent) != S_OK)
        return 0;
    int slot = freeSlot;
    if (slot < 0 && s_hwShaderCount < kHwShaders)
        slot = s_hwShaderCount++;
    if (slot < 0) {
        slot = s_hwShaderNext;
        if (s_hwShaders[slot].handle == g_ctx->currentShader)
            slot = (slot + 1) % kHwShaders;
        s_hwShaderNext = (slot + 1) % kHwShaders;
        hw_shader_delete(s_hwShaders[slot]);
    }
    HwShader &h = s_hwShaders[slot];
    h.program = program;
    memcpy(h.decl, decl, (size_t)len * sizeof(DWORD));
    h.declLength = len;
    h.handle = handle;
    return handle;
}

// Headers for the streams, pointed at the buffers before each draw (D3D
// puts the GPU addresses in the push buffer as it draws).
static D3DVertexBuffer s_streamHeaders[16];

// 16-bit indices for DrawIndexedVertices (the NV2A's index size).
static WORD *s_indices;
static GLsizei s_indexRoom;

// ---------------------------------------------------------------------------
// Staging ring for client-memory arrays
// ---------------------------------------------------------------------------
//
// A draw from arrays in client memory copies the range of vertices it
// reads (lowest to highest index) into a ring of write-combined memory and
// draws from there through the hardware streams, as from buffer objects,
// with the indices rebased to that range: the processor copies bytes
// instead of converting every vertex, indexed draws stay indexed (the GPU's
// vertex cache works), and vertex programs read the copy too. Interleaved
// arrays are copied once. The ring has four segments; a fence is set when
// drawing leaves one, and it is waited for before the segment is reused.
// Draws larger than a segment take the packed path.

static const size_t kStageBytes = 512 * 1024;
static const int kStageSegments = 4;
static const size_t kSegmentBytes = kStageBytes / kStageSegments;
static uint8_t *s_stage;
static size_t s_stagePos;
static size_t s_stageSeg;                // the segment s_stagePos allocates from
static DWORD s_segFence[kStageSegments];
static bool s_segFenced[kStageSegments];

// The copies of the current draw: client byte range -> ring address.
struct StageSpan {
    const uint8_t *lo, *hi;           // the client bytes copied
    UINT stride;
    uint8_t *dst;
};
static StageSpan s_spans[16];
static int s_spanCount;
static GLuint s_stageFirst;          // the index the copies start at

// GL_EXT_compiled_vertex_array: the application promises not to change the
// locked vertices until it unlocks them, so the locked range of the vertex
// (position) array is copied into the ring at the first draw of a lock and
// later draws in the lock read that copy (an engine drawing the same
// vertices once per shader pass copies them once). Only the position
// array: engines change colours and texture coordinates between passes of
// a lock (Quake III does), so the others are copied per draw as before. The
// copy is taken only while the array is in client memory, not interleaved
// with another enabled array, and the same pointer, stride, size and type;
// it goes on unlock, on a new lock, and before the ring reuses its segment.
struct LockCache {
    bool valid;
    const GLubyte *ptr;
    GLint size;
    GLenum type;
    UINT stride;
    GLint first;
    GLsizei count;
    uint8_t *dst;                     // the copy of vertex `first`
    size_t seg;                       // its ring segment
};
static LockCache s_lock;
// A segment holding a locked copy that draws read after the segment's
// fence was set: fenced again before the ring reuses it.
static bool s_segReread[kStageSegments];
static bool s_lockDraw;              // the current draw reads the vertex array from s_lock

static uint8_t *stage_alloc(size_t bytes)
{
    if (!s_stage) {
        s_stage = (uint8_t *)XPhysicalAlloc(kStageBytes, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!s_stage)
            return nullptr;
        s_stagePos = 0;
        s_stageSeg = 0;
    }
    bytes = (bytes + 15) & ~(size_t)15;
    if (bytes > kSegmentBytes)
        return nullptr;
    // The segment in use is tracked, not derived from the position: an
    // allocation that ends exactly on a segment's end leaves the position on
    // the next segment's start (and at the ring's end, past it: that read
    // memory beyond the ring once 64-byte draws had filled it exactly,
    // piglit draw-sync).
    size_t seg = s_stageSeg;
    if (s_stagePos + bytes > (seg + 1) * kSegmentBytes) {
        // Leaving this segment: fence it, and take the next one once the
        // GPU is done with what was drawn from it last time.
        DWORD fence = D3DDevice_InsertFence();
        s_segFence[seg] = fence;
        s_segFenced[seg] = true;
        // Segments whose locked copy draws read since they were left: the
        // same fence covers those draws.
        for (int k = 0; k < kStageSegments; k++)
            if (s_segReread[k]) {
                s_segFence[k] = fence;
                s_segFenced[k] = true;
                s_segReread[k] = false;
            }
        size_t next = (seg + 1) % kStageSegments;
        if (s_lock.seg == next)
            s_lock.valid = false;              // the locked copy is about to be overwritten
        if (s_segFenced[next]) {
            fence_wait(s_segFence[next]);
            s_segFenced[next] = false;
        }
        s_stagePos = next * kSegmentBytes;
        s_stageSeg = next;
    }
    uint8_t *p = s_stage + s_stagePos;
    s_stagePos += bytes;
    return p;
}

static void stage_shutdown()
{
    if (s_stage) {
        gpu_idle();
        XPhysicalFree(s_stage);
        s_stage = nullptr;
    }
    memset(s_segFenced, 0, sizeof(s_segFenced));
    memset(s_segReread, 0, sizeof(s_segReread));
    s_lock = LockCache();
    s_lockDraw = false;
}

static const uint8_t *staged_base(const ClientArray &a)
{
    UINT stride = array_stride(a);
    if (s_lockDraw && &a == &g_ctx->vertexArray)
        return s_lock.dst + (size_t)(s_stageFirst - (GLuint)s_lock.first) * stride;
    const uint8_t *first = a.ptr + (size_t)s_stageFirst * stride;
    for (int i = 0; i < s_spanCount; i++) {
        const StageSpan &sp = s_spans[i];
        if (sp.stride == stride && first >= sp.lo && first < sp.hi)
            return sp.dst + (first - sp.lo);
    }
    return nullptr;
}

// Copies the client arrays a draw of indices lo..hi reads into the ring.
// False when there is nothing to stage or it does not fit.
static bool stage_client_arrays(GLuint lo, GLuint hi)
{
    Context *c = g_ctx;
    s_spanCount = 0;
    s_stageFirst = lo;
    const ClientArray *arrays[8 + kMaxUnits + 16];
    int na = 0;
    const ClientArray *conv[] = { &c->vertexArray, &c->normalArray, &c->colorArray, &c->secondaryColorArray,
                                  &c->fogCoordArray };
    for (const ClientArray *a : conv)
        arrays[na++] = a;
    for (int u = 0; u < kMaxUnits; u++)
        arrays[na++] = &c->texArray[u];
    if (vp_active())
        for (int g = 0; g < 16; g++)
            arrays[na++] = &c->vattribArray[g];
    // The locked vertex array: from its copy when this draw stays in the
    // locked range (see LockCache). Decided first, so the array is left out
    // of the draw's copies; the copy itself is made after them (making
    // those can move the ring onto the old copy's segment).
    s_lockDraw = false;
    const ClientArray &va = c->vertexArray;
    UINT lockStride = 0;
    const uint8_t *lockLo = nullptr, *lockHi = nullptr;
    if (c->lockCount && va.enabled && va.ptr && !va.buffer && (GLint)lo >= c->lockFirst &&
        (long long)hi < (long long)c->lockFirst + c->lockCount) {
        lockStride = array_stride(va);
        UINT elem = (UINT)(va.size * type_size(va.type));
        lockLo = va.ptr + (size_t)c->lockFirst * lockStride;
        lockHi = va.ptr + (size_t)(c->lockFirst + c->lockCount - 1) * lockStride + elem;
        bool alone = elem && lockStride <= 255 && (size_t)(lockHi - lockLo) + 16 <= kSegmentBytes;
        for (int i = 1; i < na && alone; i++) {     // arrays[0] is the vertex array
            const ClientArray &a = *arrays[i];
            if (!a.enabled || !a.ptr || a.buffer || array_stride(a) != lockStride)
                continue;
            const uint8_t *alo = a.ptr + (size_t)c->lockFirst * lockStride;
            const uint8_t *ahi = a.ptr + (size_t)(c->lockFirst + c->lockCount) * lockStride;
            if (alo < lockHi + lockStride && ahi > lockLo - lockStride)
                alone = false;                    // interleaved with it
        }
        s_lockDraw = alone;
    }
    // Group the client arrays: same stride and less than a stride apart
    // (an interleaved block) share one copy.
    size_t total = 0;
    for (int i = 0; i < na; i++) {
        const ClientArray &a = *arrays[i];
        if (!a.enabled || buffer_on_gpu(a.buffer) || !a.ptr)
            continue;
        if (s_lockDraw && i == 0)
            continue;                          // read from the locked copy
        if (a.buffer)
            return false;              // a buffer object not in GPU memory
        UINT stride = array_stride(a);
        UINT elem = (UINT)(a.size * type_size(a.type));
        if (!elem || stride > 255)
            return false;
        const uint8_t *lb = a.ptr + (size_t)lo * stride, *hb = a.ptr + (size_t)hi * stride + elem;
        int g = 0;
        for (; g < s_spanCount; g++) {
            StageSpan &sp = s_spans[g];
            if (sp.stride == stride && lb < sp.hi + stride && hb > sp.lo - stride) {
                if (lb < sp.lo) sp.lo = lb;
                if (hb > sp.hi) sp.hi = hb;
                break;
            }
        }
        if (g == s_spanCount) {
            if (s_spanCount == 16)
                return false;
            s_spans[s_spanCount++] = { lb, hb, stride, nullptr };
        }
    }
    if (!s_spanCount && !s_lockDraw)
        return false;
    for (int g = 0; g < s_spanCount; g++)
        total += ((size_t)(s_spans[g].hi - s_spans[g].lo) + 15) & ~(size_t)15;
    if (total > kSegmentBytes)
        return false;
    if (s_spanCount) {
        // All of the draw's copies in one segment.
        uint8_t *block = stage_alloc(total);
        if (!block)
            return false;
        for (int g = 0; g < s_spanCount; g++) {
            StageSpan &sp = s_spans[g];
            size_t len = (size_t)(sp.hi - sp.lo);
            // The copy keeps the source's alignment within 4 bytes.
            sp.dst = block + ((uintptr_t)sp.lo & 3);
            memcpy(sp.dst, sp.lo, len);
            block += (len + ((uintptr_t)sp.lo & 3) + 15) & ~(size_t)15;
        }
    }
    if (s_lockDraw) {
        bool same = s_lock.valid && s_lock.ptr == va.ptr && s_lock.size == va.size && s_lock.type == va.type &&
                    s_lock.stride == lockStride && s_lock.first == c->lockFirst && s_lock.count == c->lockCount;
        if (!same) {
            s_lock.valid = false;
            size_t len = (size_t)(lockHi - lockLo);
            uint8_t *dst = stage_alloc(len + 16);
            if (!dst)
                return false;
            dst += (uintptr_t)lockLo & 3;       // the source's alignment within 4 bytes
            memcpy(dst, lockLo, len);
            s_lock = { true, va.ptr, va.size, va.type, lockStride, c->lockFirst, c->lockCount, dst, s_stageSeg };
        }
        s_segReread[s_lock.seg] = true;
    }
    // As for buffer objects (buffer_written): the copies out of the
    // write-combining buffers, and the NV2A's vertex cache invalidated (it
    // keeps vertices by address, and ring addresses are reused).
    __builtin_ia32_sfence();
    DWORD *p = D3DDevice_BeginPush(2);
    p[0] = (1u << 18) | (0u << 13) | 0x00001710;   // NV097_INVALIDATE_VERTEX_CACHE_FILE, subchannel 0
    p[1] = 0;
    D3DDevice_EndPush(p + 2);
    return true;
}

static void hw_shutdown()
{
    stage_shutdown();
    for (int i = 0; i < s_hwShaderCount; i++)
        if (s_hwShaders[i].handle)
            hw_shader_delete(s_hwShaders[i]);
    s_hwShaderCount = s_hwShaderNext = 0;
    free(s_indices);
    s_indices = nullptr;
    s_indexRoom = 0;
}

// Index loops with the type decided once (IndexSource::get switches on it
// for every index).
template <typename T>
static void index_bounds_t(const T *ix, GLsizei n, GLuint &lo, GLuint &hi)
{
    GLuint l = 0xffffffffu, h = 0;
    for (GLsizei k = 0; k < n; k++) {
        GLuint i = ix[k];
        l = i < l ? i : l;
        h = i > h ? i : h;
    }
    lo = l;
    hi = h;
}

static void index_bounds(const IndexSource &src, GLsizei n, GLuint &lo, GLuint &hi)
{
    switch (src.type) {
    case GL_UNSIGNED_BYTE:  index_bounds_t((const GLubyte *)src.indices, n, lo, hi); break;
    case GL_UNSIGNED_SHORT: index_bounds_t((const GLushort *)src.indices, n, lo, hi); break;
    default:                index_bounds_t((const GLuint *)src.indices, n, lo, hi); break;
    }
}

// The indices less lo, as the NV2A's 16-bit ones (hi - lo < 65536).
template <typename T>
static void index_rebase_t(const T *ix, GLsizei n, GLuint lo, WORD *out)
{
    for (GLsizei k = 0; k < n; k++)
        out[k] = (WORD)(ix[k] - lo);
}

static void index_rebase(const IndexSource &src, GLsizei n, GLuint lo, WORD *out)
{
    switch (src.type) {
    case GL_UNSIGNED_BYTE:  index_rebase_t((const GLubyte *)src.indices, n, lo, out); break;
    case GL_UNSIGNED_SHORT: index_rebase_t((const GLushort *)src.indices, n, lo, out); break;
    default:                index_rebase_t((const GLuint *)src.indices, n, lo, out); break;
    }
}

// The attribute registers the last draw_hw wrote through its streams (bits by
// D3DVSDE_* register); all of them under a vertex program, whose generic
// arrays share registers with the conventional attributes.
static uint32_t s_hwRegs;
static const uint32_t kAllRegs = 0xffffffffu;

static bool draw_hw(GLenum mode, GLsizei count, const IndexSource &src)
{
    Context *c = g_ctx;
    s_hwRegs = 0;
    HwStream s[16];
    int texSize[kMaxUnits];
    const void *program;
    const DWORD *ucode;
    count = usable_count(mode, count);
    // Client-memory arrays: their vertices lo..hi into the staging ring.
    GLuint lo = 0, hi = 0;
    bool staged = false;
    s_spanCount = 0;
    s_lockDraw = false;
    if (count > 0 && !cpu_prim_needed(mode)) {
        if (src.ranged) {
            lo = src.start;              // the application's promise (GL 1.2 2.8): no scan
            hi = src.end;
        } else if (src.indices) {
            index_bounds(src, count, lo, hi);
        } else {
            lo = (GLuint)src.first;
            hi = lo + (GLuint)count - 1;
        }
        staged = hi - lo < 0x10000 && stage_client_arrays(lo, hi);
        if (!staged) {
            s_spanCount = 0;             // nothing copied: client arrays are not fetchable
            s_lockDraw = false;
        }
    }
    int n = hw_streams(mode, s, texSize, &program, &ucode);
    s_spanCount = 0;
    s_lockDraw = false;
    if (n <= 0)
        return false;
    if (count == 0)
        return true;
    // The NV2A draws at most 65535 vertices at a time (a 70000-vertex
    // glDrawArrays from a buffer object hung the console, the GL title
    // gl_buffers): longer non-indexed draws go in runs below; fans, polygons
    // and line loops, which come back to their first vertex, take the
    // packed path, which splits them.
    if (!src.indices && count > 0xFFFF &&
        (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON || mode == GL_LINE_LOOP))
        return false;
    const WORD *indices = nullptr;
    // 16-bit indices from 0 (the copies start at vertex lo) go as they are.
    bool asIs = src.indices && src.type == GL_UNSIGNED_SHORT && !((uintptr_t)src.indices & 1) &&
                (!staged || lo == 0);
    if (staged && !src.indices) {
        // The copies start at vertex lo: draw from 0.
    } else if (asIs) {
        indices = (const WORD *)src.indices;
    } else if (staged) {
        if (count > s_indexRoom) {
            WORD *grown = (WORD *)realloc(s_indices, (size_t)count * sizeof(WORD));
            if (!grown)
                return false;
            s_indices = grown;
            s_indexRoom = count;
        }
        index_rebase(src, count, lo, s_indices);
        indices = s_indices;
    } else if (src.indices) {
        GLuint ilo, ihi;
        index_bounds(src, count, ilo, ihi);
        if (ihi > 0xffff)
            return false;                 // the NV2A's indices are 16-bit
        if (count > s_indexRoom) {
            WORD *grown = (WORD *)realloc(s_indices, (size_t)count * sizeof(WORD));
            if (!grown)
                return false;
            s_indices = grown;
            s_indexRoom = count;
        }
        index_rebase(src, count, 0, s_indices);
        indices = s_indices;
    }
    DWORD shader = hw_shader(s, n, program, ucode);
    if (!shader)
        return false;
    set_vertex_shader(shader);
    for (int u = 0; u < kMaxUnits; u++) {
        if (c->texInCount[u] != texSize[u]) {
            c->texInCount[u] = texSize[u];
            c->dirty |= DIRTY_TEXTURES;
        }
    }
    set_drawing_mode(mode);
    validate_state();
    if (c->scissorEmpty || (c->discardPrims && mode >= GL_TRIANGLES))
        return true;
    // A non-indexed draw starts at vertex 0 of streams moved to its first
    // vertex: the hardware's start index is 16 bits (a buffer-object draw
    // from vertex 65536 hung the console, found by the GL title suite's gl_buffers).
    if (!indices && !staged && src.first > 0)
        for (int k = 0; k < n; k++)
            s[k].base += (size_t)src.first * s[k].stride;
    auto set_streams = [&](size_t firstVertex) {
        for (int k = 0; k < n; k++) {
            XGSetVertexBufferHeader(0, 0, 0, (D3DPOOL)0, &s_streamHeaders[k], 0);
            D3DResource_Register((D3DResource *)&s_streamHeaders[k],
                                 (void *)(s[k].base + firstVertex * s[k].stride));
            D3DDevice_SetStreamSource((UINT)k, &s_streamHeaders[k], s[k].stride);
        }
    };
    set_streams(0);
    if (program || vp_active())
        s_hwRegs = kAllRegs;
    else
        for (int k = 0; k < n; k++)
            s_hwRegs |= 1u << s[k].reg;
    D3DPRIMITIVETYPE pt = (D3DPRIMITIVETYPE)(mode + 1);
    // Runs of at most 65535 vertices: whole primitives for lists; strips
    // overlap by the vertices their next primitive shares (two for
    // triangle and quad strips, starting on an even vertex to keep the
    // winding; one for line strips).
    GLsizei run = count, step = count;
    if (!indices && count > 0xFFFF) {
        switch (mode) {
        case GL_LINES:          run = step = 65534; break;
        case GL_QUADS:          run = step = 65532; break;
        case GL_LINE_STRIP:     run = 65535; step = run - 1; break;
        case GL_TRIANGLE_STRIP:
        case GL_QUAD_STRIP:     run = 65534; step = run - 2; break;
        default:                run = step = 65535; break;     // points, triangles
        }
    }
    int passes = draw_passes(mode);
    for (int p = 0; p < passes; p++) {
        draw_pass(p);
        if (indices) {
            D3DDevice_DrawIndexedVertices(pt, (UINT)count, indices);
            continue;
        }
        for (GLsizei first = 0; first < count; first += step) {
            GLsizei m = count - first < run ? count - first : run;
            if (first > 0) {
                if (usable_count(mode, m) == 0 || (step < run && m <= run - step))
                    break;                      // only the overlap of the last run is left
                set_streams((size_t)first);
            }
            D3DDevice_DrawVertices(pt, 0u, (UINT)usable_count(mode, m));
            if (first + m >= count)
                break;
        }
        if (count > run)
            set_streams(0);
    }
    draw_pass(-1);
    for (int k = 0; k < n; k++)
        D3DDevice_SetStreamSource((UINT)k, nullptr, 0);
    return true;
}

static void draw_arrays_packed(GLenum mode, GLsizei count, const IndexSource &src)
{
    Context *c = g_ctx;
    count = usable_count(mode, count);
    if (count == 0)
        return;
    if (needs_immediate(mode)) {
        draw_immediate(mode, count, src);
        return;
    }
    Layout L;
    if (!build_layout(L))
        return;
    DWORD shader = shader_for(L);
    if (!shader)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    set_vertex_shader(shader);
    for (int u = 0; u < kMaxUnits; u++) {
        int in = L.texSize[u] ? L.texSize[u] : 2;
        if (c->texInCount[u] != in) {
            c->texInCount[u] = in;
            c->dirty |= DIRTY_TEXTURES;
        }
    }
    set_drawing_mode(mode);
    validate_state();                  // also brings discardPrims up to date
    if (c->scissorEmpty || (c->discardPrims && mode >= GL_TRIANGLES))
        return;
    int passes = draw_passes(mode);
    for (int p = 0; p < passes; p++) {
        draw_pass(p);
        draw_arrays_chunks(mode, count, src, L);
    }
    draw_pass(-1);
}

// The draw itself, in chunks that fit the scratch buffer.
static void draw_arrays_chunks(GLenum mode, GLsizei count, const IndexSource &src, const Layout &L)
{
    D3DPRIMITIVETYPE pt = (D3DPRIMITIVETYPE)(mode + 1);
    GLsizei maxVerts = (GLsizei)(kScratchBytes / L.stride);

    // Sequence of logical vertex numbers for the current chunk.
    static GLsizei seq[kScratchBytes / 12];
    if (maxVerts > (GLsizei)(sizeof(seq) / sizeof(seq[0])))
        maxVerts = (GLsizei)(sizeof(seq) / sizeof(seq[0]));

    if (count <= maxVerts) {
        for (GLsizei k = 0; k < count; k++)
            seq[k] = k;
        draw_packed(L, pt, src, seq, count);
        return;
    }

    switch (mode) {
    case GL_POINTS:
    case GL_LINES:
    case GL_TRIANGLES:
    case GL_QUADS: {
        GLsizei per = mode == GL_POINTS ? 1 : (mode == GL_LINES ? 2 : (mode == GL_TRIANGLES ? 3 : 4));
        GLsizei chunk = maxVerts - maxVerts % per;
        for (GLsizei start = 0; start < count; start += chunk) {
            GLsizei n = count - start < chunk ? count - start : chunk;
            for (GLsizei k = 0; k < n; k++)
                seq[k] = start + k;
            draw_packed(L, pt, src, seq, n);
        }
        break;
    }
    case GL_LINE_STRIP:
    case GL_LINE_LOOP: {
        // Strips that share one vertex; a loop gets its closing segment last.
        GLsizei chunk = maxVerts - 1;
        GLsizei start = 0;
        while (start < count - 1) {
            GLsizei n = count - start < chunk ? count - start : chunk;
            for (GLsizei k = 0; k < n; k++)
                seq[k] = start + k;
            draw_packed(L, D3DPT_LINESTRIP, src, seq, n);
            start += n - 1;
        }
        if (mode == GL_LINE_LOOP) {
            seq[0] = count - 1;
            seq[1] = 0;
            draw_packed(L, D3DPT_LINESTRIP, src, seq, 2);
        }
        break;
    }
    case GL_TRIANGLE_STRIP:
    case GL_QUAD_STRIP: {
        // Chunks restart on an even vertex so the strip winding is kept.
        GLsizei chunk = maxVerts & ~1;
        GLsizei start = 0;
        while (start < count - 2) {
            GLsizei n = count - start < chunk ? count - start : chunk;
            if (mode == GL_QUAD_STRIP)
                n &= ~1;
            for (GLsizei k = 0; k < n; k++)
                seq[k] = start + k;
            draw_packed(L, pt, src, seq, n);
            start += n - 2;
        }
        break;
    }
    case GL_TRIANGLE_FAN:
    case GL_POLYGON: {
        // Every chunk starts with the fan centre.
        GLsizei chunk = maxVerts;
        GLsizei start = 1;
        while (start < count - 1) {
            GLsizei n = count - start < chunk - 1 ? count - start : chunk - 1;
            seq[0] = 0;
            for (GLsizei k = 0; k < n; k++)
                seq[1 + k] = start + k;
            draw_packed(L, D3DPT_TRIANGLEFAN, src, seq, n + 1);
            start += n - 1;
        }
        break;
    }
    }
}

// Streamed attributes overwrite the NV2A's persistent attribute registers
// (the last vertex's value stays); GL leaves the current values alone, so
// they are sent again after such a draw.
// Non-power-of-two repeat (gl_select.cpp): whether some texture coordinate
// of the draw, through its unit's texture matrix, leaves the range a padded
// texture samples exactly; such draws go through glArrayElement, whose
// primitives are cut on the CPU. Texgen and projective matrices are left to
// the CPU path to decide.
static bool npot_arrays_out_of_reach(GLsizei count, const IndexSource &src)
{
    Context *c = g_ctx;
    unsigned units = npot_split_units();
    if (!units || count <= 0)
        return false;
    GLuint lo = 0, hi = 0;
    if (src.indices) {
        lo = 0xffffffffu;
        for (GLsizei k = 0; k < count; k++) {
            GLuint i = src.get(k);
            lo = i < lo ? i : lo;
            hi = i > hi ? i : hi;
        }
    } else {
        lo = (GLuint)src.first;
        hi = lo + (GLuint)count - 1;
    }
    for (int u = 0; u < kMaxUnits; u++) {
        if (!(units & (1u << u)))
            continue;
        if (texgen_active(u))
            return true;
        GLfloat mn[4], mx[4];
        const ClientArray &a = c->texArray[u];
        if (a.enabled) {
            for (GLuint i = lo; i <= hi; i++) {
                GLfloat v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                fetch(a, i, a.size < 4 ? a.size : 4, v, false);
                for (int k = 0; k < 4; k++) {
                    if (i == lo || v[k] < mn[k]) mn[k] = v[k];
                    if (i == lo || v[k] > mx[k]) mx[k] = v[k];
                }
            }
        } else {
            memcpy(mn, c->unit[u].current, sizeof(mn));
            memcpy(mx, c->unit[u].current, sizeof(mx));
        }
        // Through the texture matrix, as intervals.
        const Mat4 &m = c->unit[u].stack[c->unit[u].depth];
        GLfloat olo[4], ohi[4];
        for (int r = 0; r < 4; r++) {
            olo[r] = ohi[r] = 0.0f;
            for (int k = 0; k < 4; k++) {
                GLfloat x = m.m[k * 4 + r] * mn[k], y = m.m[k * 4 + r] * mx[k];
                olo[r] += x < y ? x : y;
                ohi[r] += x < y ? y : x;
            }
        }
        if (fabsf(olo[3] - 1.0f) > 1e-5f || fabsf(ohi[3] - 1.0f) > 1e-5f)
            return true;
        for (int axis = 0; axis < 3; axis++) {
            GLenum w;
            GLfloat l, h;
            if (npot_axis(u, axis, &w, &l, &h, nullptr) && (olo[axis] < l || ohi[axis] > h))
                return true;
        }
    }
    return false;
}

static void draw(GLenum mode, GLsizei count, const IndexSource &src);

// User clip planes, clipped geometrically (clip_planes_on_cpu): an array
// draw is taken apart by the planes before anything is captured, only
// the positions classified. In submission order, runs of
// primitives wholly inside every plane are drawn by the GPU as separate
// primitives of the same kind (strips and fans as triangles, quad strips as
// quads, line strips and loops as lines, each with GL's winding and flat
// shading vertex), primitives wholly outside one plane are dropped, and
// those crossing a plane are cut on the CPU (draw_immediate). False when
// something else needs the CPU path anyway; then the draw goes there whole.
static bool draw_split_by_planes(GLenum mode, GLsizei count, const IndexSource &src)
{
    Context *c = g_ctx;
    if (!clip_planes_on_cpu() || count <= 0)
        return false;
    if (mode >= GL_TRIANGLES && (c->polyModeFront != GL_FILL || c->polyModeBack != GL_FILL))
        return false;                    // edge flags and the cut edges of LINE/POINT faces
    if (!c->vertexArray.enabled || !aptr(c->vertexArray))   // a buffer offset may be 0
        return false;
    g_clipSuspended = true;
    bool other = needs_immediate(mode) || point_fade_possible(mode) ||
                 (npot_cpu_possible() && npot_arrays_out_of_reach(count, src));
    g_clipSuspended = false;
    set_drawing_mode(mode);
    if (other)
        return false;
    (void)0;
    XGL_PROF_START(tSplit);
    // Outcodes of the vertices the draw reads.
    GLuint lo = 0xffffffffu, hi = 0;
    auto range = [&](auto *ix) {
        for (GLsizei k = 0; k < count; k++) {
            GLuint i = ix[k];
            if (i < lo) lo = i;
            if (i > hi) hi = i;
        }
    };
    if (!src.indices) {
        lo = (GLuint)src.first;
        hi = lo + (GLuint)count - 1;
    } else if (src.type == GL_UNSIGNED_BYTE) {
        range((const GLubyte *)src.indices);
    } else if (src.type == GL_UNSIGNED_SHORT) {
        range((const GLushort *)src.indices);
    } else {
        range((const GLuint *)src.indices);
    }
    size_t nv = (size_t)(hi - lo) + 1;
    uint8_t *out = (uint8_t *)malloc(nv);
    GLuint *run = nullptr;               // (only when a plane cuts the draw: below)
    if (!out)
        return false;
    ClipClassify cc;
    clip_classify_setup(cc);
    // Client float positions are read in place (fetch_array converts any
    // type, a call a vertex).
    const ClientArray &va = c->vertexArray;
    const GLubyte *fp = nullptr;
    size_t fstride = 0;
    if (!va.buffer && va.type == GL_FLOAT) {
        fp = aptr(va);
        fstride = va.stride ? (size_t)va.stride : (size_t)va.size * sizeof(GLfloat);
    }
    auto classify = [&](GLuint i) -> uint8_t {
        GLfloat p[4];
        if (fp) {
            const GLfloat *s = (const GLfloat *)(fp + (size_t)i * fstride);
            p[0] = s[0];
            p[1] = va.size > 1 ? s[1] : 0.0f;
            p[2] = va.size > 2 ? s[2] : 0.0f;
            p[3] = va.size > 3 ? s[3] : 1.0f;
        } else {
            // fetch writes the array's own components: GL's defaults first
            p[0] = p[1] = p[2] = 0.0f;
            p[3] = 1.0f;
            fetch_array(va, i, 4, p, false);
        }
        return (uint8_t)clip_classify(cc, p);
    };
    // (Eye space, as the clipper finds them: clip_outcode.) From a GPU
    // buffer, whole chunks are classified by their bounds first, the planes
    // taken to object space (d = plane . (MV v) = (plane MV) . v) with a
    // margin well over the rounding of either form; only the vertices of
    // chunks a plane may run through are read back.
    GLuint bn = 0;
    const GLfloat (*box)[8] = buffer_on_gpu(c->vertexArray.buffer)
                            ? buffer_position_bounds(c->vertexArray, &bn) : nullptr;
    if (box && hi >= bn)
        box = nullptr;
    for (size_t j = 0; j < nv;) {
        GLuint i = lo + (GLuint)j;
        if (box) {
            GLuint ch = i / kBoundsChunk, end = (ch + 1) * kBoundsChunk;
            if (end > hi + 1)
                end = hi + 1;
            const GLfloat *bx = box[ch];
            unsigned o = 0;
            bool known = true;
            for (int k = 0; k < cc.np && known; k++) {
                GLfloat dmin = 0.0f, dmax = 0.0f, mag = 0.0f;
                for (int col = 0; col < 4; col++) {
                    GLfloat a = cc.q[k][col] * bx[col], b = cc.q[k][col] * bx[4 + col];
                    dmin += a < b ? a : b;
                    dmax += a < b ? b : a;
                    GLfloat l = fabsf(bx[col]), h = fabsf(bx[4 + col]);
                    mag += cc.qa[k][col] * (l > h ? l : h);
                }
                GLfloat tol = mag * 1e-5f + 1e-30f;
                if (dmax < -tol)
                    o |= cc.bit[k];
                else if (!(dmin > tol))
                    known = false;           // (NaN bounds: never known)
            }
            if (known) {
                for (; i < end; i++, j++)
                    out[j] = (uint8_t)o;
                continue;
            }
            for (; i < end; i++, j++)
                out[j] = classify(i);
            continue;
        }
        out[j] = classify(i);
        j++;
    }
    unsigned any = 0, all = 0xff;
    for (size_t j = 0; j < nv; j++) {
        any |= out[j];
        all &= out[j];
    }
    XGL_PROF_STOP(PROF_CLIPSPLIT, tSplit);
    if (!any || all) {
        // Inside every plane whole: the usual draw. Outside one: nothing.
        free(out);
        free(run);
        if (!any) {
            g_clipSuspended = true;
            draw(mode, count, src);
            g_clipSuspended = false;
            set_drawing_mode(mode);
        }
        return true;
    }
    run = (GLuint *)malloc(sizeof(GLuint) * ((size_t)count * 3 + 8));   // strips and fans: 3 a vertex
    if (!run) {
        free(out);
        return false;
    }
    GLenum runMode = mode == GL_LINE_STRIP || mode == GL_LINE_LOOP ? GL_LINES
                   : mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN ? GL_TRIANGLES
                   : mode == GL_QUAD_STRIP ? GL_QUADS : mode;
    // `run` holds the pending batch, in submission order: primitives inside
    // every plane (drawn by the GPU) or consecutive primitives a plane
    // crosses (cut on the CPU together: one switch to and from the CPU's
    // lighting a batch, not a primitive). Primitives outside a plane draw
    // nothing and end neither.
    GLsizei runN = 0;
    bool runCut = false;
    GLenum cutMode = GL_TRIANGLES;
    auto flush_run = [&]() {
        if (!runN)
            return;
        IndexSource rs = { 0, run, GL_UNSIGNED_INT };
        if (runCut) {
            set_drawing_mode(cutMode);
            draw_immediate(cutMode, runN, rs);      // cut on the CPU
        } else {
            g_clipSuspended = true;
            set_drawing_mode(runMode);
            if (!draw_hw(runMode, runN, rs))
                draw_arrays_packed(runMode, runN, rs);
            g_clipSuspended = false;
        }
        set_drawing_mode(mode);
        runN = 0;
    };
    // One primitive: its indices (into the arrays) in the order drawn.
    auto prim = [&](const GLuint *ix, int n) {
        unsigned all = 0xff, any = 0;
        for (int j = 0; j < n; j++) {
            unsigned o = out[ix[j] - lo];
            all &= o;
            any |= o;
        }
        if (all)
            return;                              // outside one plane: nothing
        bool cut = any != 0;
        GLenum pm = n == 1 ? GL_POINTS : n == 2 ? GL_LINES : n == 3 ? GL_TRIANGLES : n == 4 ? GL_QUADS : GL_POLYGON;
        if (runN && (cut != runCut || (cut && pm != cutMode)))
            flush_run();
        runCut = cut;
        if (cut)
            cutMode = pm;
        for (int j = 0; j < n; j++)
            run[runN++] = ix[j];
    };
    GLsizei n = usable_count(mode, count);
    GLuint ix[4];
    switch (mode) {
    case GL_POINTS:
        for (GLsizei i = 0; i < n; i++) { ix[0] = src.get(i); prim(ix, 1); }
        break;
    case GL_LINES:
        for (GLsizei i = 0; i + 1 < n; i += 2) { ix[0] = src.get(i); ix[1] = src.get(i + 1); prim(ix, 2); }
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        for (GLsizei i = 0; i + 1 < n; i++) { ix[0] = src.get(i); ix[1] = src.get(i + 1); prim(ix, 2); }
        if (mode == GL_LINE_LOOP && n >= 2) { ix[0] = src.get(n - 1); ix[1] = src.get(0); prim(ix, 2); }
        break;
    case GL_TRIANGLES:
        for (GLsizei i = 0; i + 2 < n; i += 3) {
            ix[0] = src.get(i); ix[1] = src.get(i + 1); ix[2] = src.get(i + 2);
            prim(ix, 3);
        }
        break;
    case GL_TRIANGLE_STRIP:
        for (GLsizei i = 0; i + 2 < n; i++) {
            // Odd triangles are wound the other way round; the last vertex
            // stays last (flat shading, 2.14.7).
            ix[0] = src.get((i & 1) ? i + 1 : i); ix[1] = src.get((i & 1) ? i : i + 1); ix[2] = src.get(i + 2);
            prim(ix, 3);
        }
        break;
    case GL_TRIANGLE_FAN:
        for (GLsizei i = 1; i + 1 < n; i++) { ix[0] = src.get(0); ix[1] = src.get(i); ix[2] = src.get(i + 1); prim(ix, 3); }
        break;
    case GL_QUADS:
        for (GLsizei i = 0; i + 3 < n; i += 4) {
            for (int j = 0; j < 4; j++)
                ix[j] = src.get(i + j);
            prim(ix, 4);
        }
        break;
    case GL_QUAD_STRIP:
        for (GLsizei i = 0; i + 3 < n; i += 2) {
            // Vertices 2j..2j+3 as a quad going round from 2j+2, so its
            // last vertex is 2j+3, the strip's flat shading vertex.
            ix[0] = src.get(i + 2); ix[1] = src.get(i); ix[2] = src.get(i + 1); ix[3] = src.get(i + 3);
            prim(ix, 4);
        }
        break;
    case GL_POLYGON: {
        unsigned all = 0xff, any = 0;
        for (GLsizei i = 0; i < n; i++) {
            unsigned o = out[src.get(i) - lo];
            all &= o;
            any |= o;
        }
        if (!all && n >= 3) {
            if (!any) {
                g_clipSuspended = true;
                if (!draw_hw(mode, n, src))
                    draw_arrays_packed(mode, n, src);
                g_clipSuspended = false;
                set_drawing_mode(mode);
            } else {
                draw_immediate(mode, n, src);
            }
        }
        break;
    }
    }
    flush_run();
    free(out);
    free(run);
    return true;
}

static void draw(GLenum mode, GLsizei count, const IndexSource &src)
{
    XGL_PROF(PROF_DRAW);
    Context *c = g_ctx;
    // The primitive type first: whether user planes clip on the CPU
    // (clip_planes_on_cpu) depends on it, and draw_hw asks before drawing.
    set_drawing_mode(mode);
    if (draw_split_by_planes(mode, count, src)) {
        if (!c->inBegin)
            send_current_attributes();
        return;
    }
    if ((npot_cpu_possible() && npot_arrays_out_of_reach(count, src)) || point_fade_possible(mode)) {
        draw_immediate(mode, usable_count(mode, count), src);   // cut or faded on the CPU
        return;
    }
    bool streamed = c->colorArray.enabled || c->normalArray.enabled ||
                    c->secondaryColorArray.enabled || c->fogCoordArray.enabled;
    for (int u = 0; u < kMaxUnits; u++)
        streamed = streamed || c->texArray[u].enabled;
    for (int g = 0; g < 16; g++)
        streamed = streamed || c->vattribArray[g].enabled;
    // A long non-indexed draw of separate primitives from client arrays is
    // staged in pieces that fit a ring segment (whole primitives each).
    if (!src.indices && (mode == GL_POINTS || mode == GL_LINES || mode == GL_TRIANGLES || mode == GL_QUADS)) {
        size_t perVertex = 0;
        const ClientArray *conv[] = { &c->vertexArray, &c->normalArray, &c->colorArray,
                                      &c->secondaryColorArray, &c->fogCoordArray };
        for (const ClientArray *a : conv)
            if (a->enabled && !buffer_on_gpu(a->buffer))
                perVertex += array_stride(*a);
        for (int u = 0; u < kMaxUnits; u++)
            if (c->texArray[u].enabled && !buffer_on_gpu(c->texArray[u].buffer))
                perVertex += array_stride(c->texArray[u]);
        int prim = mode == GL_POINTS ? 1 : mode == GL_LINES ? 2 : mode == GL_TRIANGLES ? 3 : 4;
        GLsizei piece = perVertex ? (GLsizei)(kSegmentBytes / 2 / perVertex) / prim * prim : 0;
        if (piece >= prim && count > piece) {
            for (GLsizei k = 0; k < count; k += piece) {
                IndexSource part = src;
                part.first = src.first + k;
                GLsizei n = count - k < piece ? count - k : piece;
                if (!draw_hw(mode, n, part))
                    draw_arrays_packed(mode, n, part);
            }
            if (streamed && !c->inBegin)
                send_current_attributes();
            return;
        }
    }
    if (!draw_hw(mode, count, src)) {
        draw_arrays_packed(mode, count, src);
        s_hwRegs = kAllRegs;
    }
    if (streamed && !c->inBegin) {
        if (s_hwRegs == kAllRegs)
            send_current_attributes();
        else
            send_overwritten_attributes(s_hwRegs);
    }
}

static bool valid_mode(GLenum mode) { return mode <= GL_POLYGON; }

// Values of array element i (for compiling array draws into display lists,
// which GL says dereference the arrays at compile time).
void array_element_values(GLint i, ArrayElementValues &v)
{
    Context *c = g_ctx;
    memset(&v, 0, sizeof(v));
    if ((v.hasNormal = c->normalArray.enabled)) {
        v.normal[2] = 1.0f;
        fetch(c->normalArray, (GLuint)i, 3, v.normal, true);
    }
    if ((v.hasColor = c->colorArray.enabled)) {
        v.color[3] = 1.0f;
        fetch(c->colorArray, (GLuint)i, 4, v.color, true);
    }
    if ((v.hasSecondary = c->secondaryColorArray.enabled))
        fetch(c->secondaryColorArray, (GLuint)i, 3, v.secondary, true);
    if ((v.hasFog = c->fogCoordArray.enabled))
        fetch(c->fogCoordArray, (GLuint)i, 1, &v.fog, false);
    for (int u = 0; u < kMaxUnits; u++) {
        if ((v.hasTex[u] = c->texArray[u].enabled)) {
            v.tex[u][3] = 1.0f;
            fetch(c->texArray[u], (GLuint)i, 4, v.tex[u], false);
        }
    }
    if ((v.hasVertex = c->vertexArray.enabled)) {
        v.vertex[3] = 1.0f;
        fetch(c->vertexArray, (GLuint)i, 4, v.vertex, false);
    }
}

static int type_size(GLenum type)
{
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: return 4;
    case GL_DOUBLE: return 8;
    }
    return 0;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (size < 2 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_SHORT && type != GL_INT && type != GL_FLOAT && type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->vertexArray;
    a.size = size; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glNormalPointer(GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_BYTE && type != GL_SHORT && type != GL_INT && type != GL_FLOAT &&
        type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->normalArray;
    a.size = 3; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (size < 3 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!type_size(type))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->colorArray;
    a.size = size; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (size < 1 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_SHORT && type != GL_INT && type != GL_FLOAT && type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->texArray[g_ctx->clientActiveUnit];
    a.size = size; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

// Colour-index arrays have no effect on an RGBA context, and the NV2A has
// no per-edge flags; both are kept for queries.
void APIENTRY glIndexPointer(GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_UNSIGNED_BYTE && type != GL_SHORT && type != GL_INT && type != GL_FLOAT &&
        type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->indexArray;
    a.size = 1; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glEdgeFlagPointer(GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    ClientArray &a = g_ctx->edgeFlagArray;
    a.size = 1; a.type = GL_UNSIGNED_BYTE; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glSecondaryColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (size != 3 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (!type_size(type))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->secondaryColorArray;
    a.size = size; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

void APIENTRY glFogCoordPointer(GLenum type, GLsizei stride, const GLvoid *ptr)
{
    CHECK_NOT_IN_BEGIN();
    if (stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_FLOAT && type != GL_DOUBLE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    ClientArray &a = g_ctx->fogCoordArray;
    a.size = 1; a.type = type; a.stride = stride; a.ptr = (const GLubyte *)ptr;
    a.buffer = g_ctx->arrayBuffer;
}

// GL_EXT_vertex_array (the pre-1.1 form: a count argument, otherwise the same).
void APIENTRY glVertexPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const void *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glVertexPointer(size, type, stride, ptr);
    if (g_ctx->error == before)
        g_ctx->vertexArray.count = count;
}
void APIENTRY glNormalPointerEXT(GLenum type, GLsizei stride, GLsizei count, const void *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glNormalPointer(type, stride, ptr);
    if (g_ctx->error == before)
        g_ctx->normalArray.count = count;
}
void APIENTRY glColorPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const void *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glColorPointer(size, type, stride, ptr);
    if (g_ctx->error == before)
        g_ctx->colorArray.count = count;
}
void APIENTRY glIndexPointerEXT(GLenum type, GLsizei stride, GLsizei count, const void *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glIndexPointer(type, stride, ptr);
    if (g_ctx->error == before)
        g_ctx->indexArray.count = count;
}
void APIENTRY glTexCoordPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const void *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glTexCoordPointer(size, type, stride, ptr);
    if (g_ctx->error == before)
        g_ctx->texArray[g_ctx->clientActiveUnit].count = count;
}
void APIENTRY glEdgeFlagPointerEXT(GLsizei stride, GLsizei count, const GLboolean *ptr)
{
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    GLenum before = g_ctx->error;
    glEdgeFlagPointer(stride, ptr);
    if (g_ctx->error == before)
        g_ctx->edgeFlagArray.count = count;
}

// GL_EXT_compiled_vertex_array: the application promises not to change the
// locked part of the arrays until it unlocks them. The locked vertex array
// is copied once for the draws of the lock (LockCache, stage_client_arrays).
void APIENTRY glLockArraysEXT(GLint first, GLsizei count)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (first < 0 || count <= 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (c->lockCount)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    c->lockFirst = first;
    c->lockCount = count;
    s_lock.valid = false;
}

void APIENTRY glUnlockArraysEXT(void)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (!c->lockCount)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    c->lockFirst = 0;
    c->lockCount = 0;
    s_lock.valid = false;
}
void APIENTRY glGetPointervEXT(GLenum pname, void **params) { glGetPointerv(pname, params); }

void APIENTRY glSecondaryColorPointerEXT(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    glSecondaryColorPointer(size, type, stride, ptr);
}

void APIENTRY glFogCoordPointerEXT(GLenum type, GLsizei stride, const GLvoid *ptr)
{
    glFogCoordPointer(type, stride, ptr);
}

static ClientArray *client_array(GLenum array)
{
    Context *c = g_ctx;
    if (array == GL_WEIGHT_ARRAY_ARB)
        return &c->weightArray;
    if (array == GL_VERTEX_WEIGHT_ARRAY_EXT)
        return &c->vtxWeightArray;
    if (array == GL_MATRIX_INDEX_ARRAY_ARB)
        return &c->matrixIndexArray;
    if (array >= GL_VERTEX_ATTRIB_ARRAY0_NV && array < GL_VERTEX_ATTRIB_ARRAY0_NV + 16)
        return &c->vattribArray[array - GL_VERTEX_ATTRIB_ARRAY0_NV];   // GL_NV_vertex_program
    switch (array) {
    case GL_VERTEX_ARRAY:        return &c->vertexArray;
    case GL_NORMAL_ARRAY:        return &c->normalArray;
    case GL_COLOR_ARRAY:         return &c->colorArray;
    case GL_TEXTURE_COORD_ARRAY: return &c->texArray[c->clientActiveUnit];
    case GL_SECONDARY_COLOR_ARRAY: return &c->secondaryColorArray;
    case GL_FOG_COORDINATE_ARRAY: return &c->fogCoordArray;
    case GL_INDEX_ARRAY:         return &c->indexArray;
    case GL_EDGE_FLAG_ARRAY:     return &c->edgeFlagArray;
    }
    return nullptr;
}

void APIENTRY glEnableClientState(GLenum array)
{
    CHECK_NOT_IN_BEGIN();
    ClientArray *a = client_array(array);
    if (!a)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    a->enabled = true;
}

void APIENTRY glDisableClientState(GLenum array)
{
    CHECK_NOT_IN_BEGIN();
    ClientArray *a = client_array(array);
    if (!a)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    a->enabled = false;
}

void APIENTRY glClientActiveTexture(GLenum texture)
{
    CHECK_NOT_IN_BEGIN();
    int u = (int)texture - (int)GL_TEXTURE0;
    if (u < 0 || u >= kMaxUnits)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    g_ctx->clientActiveUnit = u;
}

void APIENTRY glClientActiveTextureARB(GLenum texture) { glClientActiveTexture(texture); }

void APIENTRY glArrayElement(GLint i)
{
    Context *c = g_ctx;
    float v[4];
    if (c->normalArray.enabled) {
        v[0] = 0; v[1] = 0; v[2] = 1;
        fetch(c->normalArray, (GLuint)i, 3, v, true);
        glNormal3fv(v);
    }
    if (c->colorArray.enabled) {
        v[0] = v[1] = v[2] = 0; v[3] = 1;
        fetch(c->colorArray, (GLuint)i, 4, v, true);
        glColor4fv(v);
    }
    if (c->secondaryColorArray.enabled) {
        v[0] = v[1] = v[2] = 0;
        fetch(c->secondaryColorArray, (GLuint)i, 3, v, true);
        glSecondaryColor3fv(v);
    }
    if (c->fogCoordArray.enabled) {
        v[0] = 0;
        fetch(c->fogCoordArray, (GLuint)i, 1, v, false);
        glFogCoordf(v[0]);
    }
    for (int u = 0; u < kMaxUnits; u++) {
        if (!c->texArray[u].enabled)
            continue;
        v[0] = v[1] = v[2] = 0; v[3] = 1;
        fetch(c->texArray[u], (GLuint)i, 4, v, false);
        glMultiTexCoord4fv(GL_TEXTURE0 + u, v);
    }
    if (c->edgeFlagArray.enabled) {
        const GLubyte *base = aptr(c->edgeFlagArray);
        GLsizei stride = c->edgeFlagArray.stride ? c->edgeFlagArray.stride : 1;
        if (base)
            glEdgeFlag(base[(size_t)i * stride] ? GL_TRUE : GL_FALSE);
    }
    if (c->weightArray.enabled) {
        v[0] = v[1] = v[2] = v[3] = 0;
        fetch(c->weightArray, (GLuint)i, 4, v, true);
        glWeightfvARB(c->weightArray.size ? c->weightArray.size : 1, v);
    }
    if (c->matrixIndexArray.enabled) {
        v[0] = v[1] = v[2] = v[3] = 0;
        fetch(c->matrixIndexArray, (GLuint)i, 4, v, false);
        GLuint m[4] = { (GLuint)v[0], (GLuint)v[1], (GLuint)v[2], (GLuint)v[3] };
        glMatrixIndexuivARB(c->matrixIndexArray.size ? c->matrixIndexArray.size : 1, m);
    }
    if (c->vtxWeightArray.enabled) {
        v[0] = 0;
        fetch(c->vtxWeightArray, (GLuint)i, 1, v, false);
        glVertexWeightfEXT(v[0]);
    }
    if (vp_active()) {
        vp_array_element(i);
        if (vp_position_array(i))          // generic attribute 0 is the vertex
            return;
    }
    if (c->vertexArray.enabled) {
        v[0] = v[1] = v[2] = 0; v[3] = 1;
        fetch(c->vertexArray, (GLuint)i, 4, v, false);
        glVertex4fv(v);
    }
}

void APIENTRY glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (!valid_mode(mode))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (count < 0 || first < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    CHECK_NOT_IN_BEGIN();
    if (GLenum e = primitive_draw_check(mode))     // incomplete framebuffer, program not loaded
        GL_ERROR_RETURN(e);
    IndexSource src = { first, nullptr, 0 };
    draw(mode, count, src);
}

void APIENTRY glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{
    if (!valid_mode(mode))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (count < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    CHECK_NOT_IN_BEGIN();
    if (GLenum e = primitive_draw_check(mode))
        GL_ERROR_RETURN(e);
    // With an element buffer bound, `indices` is an offset into it.
    indices = resolve_pointer(g_ctx->elementBuffer, indices);
    if (!indices)
        return;
    IndexSource src = { 0, indices, type };
    draw(mode, count, src);
}

void APIENTRY glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei primcount)
{
    // The mode and Begin/End are checked even when nothing is drawn.
    if (!valid_mode(mode))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    CHECK_NOT_IN_BEGIN();
    if (primcount < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    // Any negative count is an error and nothing is drawn.
    for (GLsizei i = 0; i < primcount; i++)
        if (count[i] < 0)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < primcount; i++)
        if (count[i] > 0)
            glDrawArrays(mode, first[i], count[i]);
}

void APIENTRY glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type,
                                  const GLvoid *const *indices, GLsizei primcount)
{
    if (!valid_mode(mode) || (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    CHECK_NOT_IN_BEGIN();
    if (primcount < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < primcount; i++)
        if (count[i] < 0)
            GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < primcount; i++)
        if (count[i] > 0)
            glDrawElements(mode, count[i], type, indices[i]);
}

void APIENTRY glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count,
                                  GLenum type, const GLvoid *indices)
{
    if (!valid_mode(mode))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (count < 0 || end < start)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    CHECK_NOT_IN_BEGIN();
    if (GLenum e = primitive_draw_check(mode))
        GL_ERROR_RETURN(e);
    indices = resolve_pointer(g_ctx->elementBuffer, indices);
    if (!indices)
        return;
    // The range bounds the vertices the draw reads, so the client arrays
    // are staged from it without scanning the indices. Indices outside it
    // are an application error with implementation-dependent results (GL
    // 1.2 2.8): here they read other staged data.
    IndexSource src = { 0, indices, type };
    src.ranged = true;
    src.start = start;
    src.end = end;
    draw(mode, count, src);
}

void APIENTRY glInterleavedArrays(GLenum format, GLsizei stride, const GLvoid *pointer)
{
    CHECK_NOT_IN_BEGIN();
    if (stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);

    // et, ec, en: texcoord/colour/normal present; st, sc, sv: sizes; tc: colour type;
    // offsets pc, pn, pv; s: default stride (GL spec table 2.5).
    bool et = false, ec = false, en = false;
    int st = 0, sc = 0, sv = 0;
    GLenum tc = GL_FLOAT;
    int pc = 0, pn = 0, pv = 0, s = 0;
    const int f = 4;
    switch (format) {
    case GL_V2F:  sv = 2; pv = 0; s = 2 * f; break;
    case GL_V3F:  sv = 3; pv = 0; s = 3 * f; break;
    case GL_C4UB_V2F: ec = true; sc = 4; tc = GL_UNSIGNED_BYTE; sv = 2; pc = 0; pv = 4; s = 4 + 2 * f; break;
    case GL_C4UB_V3F: ec = true; sc = 4; tc = GL_UNSIGNED_BYTE; sv = 3; pc = 0; pv = 4; s = 4 + 3 * f; break;
    case GL_C3F_V3F:  ec = true; sc = 3; sv = 3; pc = 0; pv = 3 * f; s = 6 * f; break;
    case GL_N3F_V3F:  en = true; sv = 3; pn = 0; pv = 3 * f; s = 6 * f; break;
    case GL_C4F_N3F_V3F: ec = true; en = true; sc = 4; sv = 3; pc = 0; pn = 4 * f; pv = 7 * f; s = 10 * f; break;
    case GL_T2F_V3F: et = true; st = 2; sv = 3; pv = 2 * f; s = 5 * f; break;
    case GL_T4F_V4F: et = true; st = 4; sv = 4; pv = 4 * f; s = 8 * f; break;
    case GL_T2F_C4UB_V3F: et = true; ec = true; st = 2; sc = 4; tc = GL_UNSIGNED_BYTE; sv = 3;
        pc = 2 * f; pv = 2 * f + 4; s = 4 + 5 * f; break;
    case GL_T2F_C3F_V3F: et = true; ec = true; st = 2; sc = 3; sv = 3; pc = 2 * f; pv = 5 * f; s = 8 * f; break;
    case GL_T2F_N3F_V3F: et = true; en = true; st = 2; sv = 3; pn = 2 * f; pv = 5 * f; s = 8 * f; break;
    case GL_T2F_C4F_N3F_V3F: et = true; ec = true; en = true; st = 2; sc = 4; sv = 3;
        pc = 2 * f; pn = 6 * f; pv = 9 * f; s = 12 * f; break;
    case GL_T4F_C4F_N3F_V4F: et = true; ec = true; en = true; st = 4; sc = 4; sv = 4;
        pc = 4 * f; pn = 8 * f; pv = 11 * f; s = 15 * f; break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    if (stride == 0)
        stride = s;
    const GLubyte *p = (const GLubyte *)pointer;

    glDisableClientState(GL_EDGE_FLAG_ARRAY);
    glDisableClientState(GL_INDEX_ARRAY);
    if (et) {
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glTexCoordPointer(st, GL_FLOAT, stride, p);
    } else {
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    }
    if (ec) {
        glEnableClientState(GL_COLOR_ARRAY);
        glColorPointer(sc, tc, stride, p + pc);
    } else {
        glDisableClientState(GL_COLOR_ARRAY);
    }
    if (en) {
        glEnableClientState(GL_NORMAL_ARRAY);
        glNormalPointer(GL_FLOAT, stride, p + pn);
    } else {
        glDisableClientState(GL_NORMAL_ARRAY);
    }
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(sv, GL_FLOAT, stride, p + pv);
}


// GL_ARB_matrix_palette: unsigned byte, short or int indices.
void APIENTRY glMatrixIndexPointerARB(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (size < 1 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    c->matrixIndexArray.size = size;
    c->matrixIndexArray.type = type;
    c->matrixIndexArray.stride = stride;
    c->matrixIndexArray.ptr = (const GLubyte *)ptr;
    c->matrixIndexArray.buffer = c->arrayBuffer;
}

// GL_EXT_vertex_weighting: one float weight per vertex.
void APIENTRY glVertexWeightPointerEXT(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (size != 1 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (type != GL_FLOAT)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    c->vtxWeightArray.size = 1;
    c->vtxWeightArray.type = GL_FLOAT;
    c->vtxWeightArray.stride = stride;
    c->vtxWeightArray.ptr = (const GLubyte *)ptr;
    c->vtxWeightArray.buffer = c->arrayBuffer;
}

void APIENTRY glWeightPointerARB(GLint size, GLenum type, GLsizei stride, const GLvoid *ptr)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (size < 1 || size > 4 || stride < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_INT:
    case GL_UNSIGNED_INT: case GL_FLOAT: case GL_DOUBLE: break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    c->weightArray.size = size;
    c->weightArray.type = type;
    c->weightArray.stride = stride;
    c->weightArray.ptr = (const GLubyte *)ptr;
    c->weightArray.buffer = c->arrayBuffer;
}

} // extern "C"
