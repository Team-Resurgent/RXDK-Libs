/*
 * libgl: display lists (GL 1.5 section 5.4).
 *
 * A display list is a recorded sequence of GL commands. While a list is
 * open, the public entry points (generated in gl_dispatch.cpp) append each
 * command and its arguments to the list instead of (or, for
 * GL_COMPILE_AND_EXECUTE, as well as) running it; glCallList replays the
 * commands through the implementations. Data a command reads through a
 * pointer is copied when it is compiled, as GL requires: images are
 * unpacked with the pixel store state of that moment, and array draws are
 * turned into the glBegin/attribute/glVertex/glEnd calls they stand for.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#define XGL_NO_RENAME 1
#include "gl_internal.h"
#include "gl_pixels.h"
#include "gl_dispatch.h"
#include "gl_list.h"

namespace xgl {

bool g_listRecording;
bool g_listExecute;

static const int kMaxListNesting = 64;        // GL_MAX_LIST_NESTING

struct ListBatch;

struct DisplayList {
    GLuint name;
    DisplayList *next;
    uint8_t *data;
    size_t size, cap;
    ListBatch *batches;               // glBegin/glEnd blocks drawn from `vbo` (see compile_batches)
    int batchCount;
    BufferObject *vbo;
};

static DisplayList *s_lists[256];
static DisplayList *s_building;               // the list being compiled
static GLenum s_buildMode;
static int s_depth;

struct OpHeader {
    uint16_t op;
    uint16_t pad;
    uint32_t bytes;                           // payload bytes (multiple of 4)
};

static DisplayList *find_list(GLuint name)
{
    for (DisplayList *l = s_lists[name & 255]; l; l = l->next)
        if (l->name == name)
            return l;
    return nullptr;
}

static void free_list(DisplayList *l)
{
    buffer_delete_internal(l->vbo);
    free(l->batches);
    free(l->data);
    free(l);
}

static void remove_list(GLuint name)
{
    DisplayList **pp = &s_lists[name & 255];
    while (*pp && (*pp)->name != name)
        pp = &(*pp)->next;
    if (*pp) {
        DisplayList *l = *pp;
        *pp = l->next;
        free_list(l);
    }
}

static DisplayList *new_list(GLuint name)
{
    DisplayList *l = (DisplayList *)calloc(1, sizeof(DisplayList));
    if (l)
        l->name = name;
    return l;
}

void lists_init()
{
    g_listRecording = false;
    g_listExecute = false;
    s_building = nullptr;
    s_depth = 0;
}

void lists_shutdown()
{
    for (int i = 0; i < 256; i++) {
        DisplayList *l = s_lists[i];
        while (l) {
            DisplayList *n = l->next;
            free_list(l);
            l = n;
        }
        s_lists[i] = nullptr;
    }
    if (s_building)
        free_list(s_building);
    s_building = nullptr;
    g_listRecording = g_listExecute = false;
}

GLuint list_current_index() { return s_building ? s_building->name : 0; }
GLenum list_current_mode() { return s_building ? s_buildMode : 0; }

uint8_t *list_alloc(uint16_t op, size_t bytes)
{
    DisplayList *l = s_building;
    if (!l)
        return nullptr;
    size_t pay = (bytes + 3) & ~(size_t)3;
    size_t need = l->size + sizeof(OpHeader) + pay;
    if (need > l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 1024;
        while (cap < need)
            cap *= 2;
        uint8_t *nd = (uint8_t *)realloc(l->data, cap);
        if (!nd) {
            set_error(GL_OUT_OF_MEMORY);
            return nullptr;
        }
        l->data = nd;
        l->cap = cap;
    }
    OpHeader h = { op, 0, (uint32_t)pay };
    memcpy(l->data + l->size, &h, sizeof(h));
    uint8_t *p = l->data + l->size + sizeof(h);
    memset(p, 0, pay);
    l->size = need;
    return p;
}

size_t list_pname_count(GLenum pname)
{
    switch (pname) {
    case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_POSITION: case GL_EMISSION:
    case GL_AMBIENT_AND_DIFFUSE: case GL_LIGHT_MODEL_AMBIENT: case GL_FOG_COLOR:
    case GL_TEXTURE_BORDER_COLOR: case GL_TEXTURE_ENV_COLOR: case GL_OBJECT_PLANE:
    case GL_EYE_PLANE: case GL_CONSTANT_COLOR0_NV: case GL_CONSTANT_COLOR1_NV:
    case GL_CULL_MODES_NV: case GL_OFFSET_TEXTURE_MATRIX_NV: case GL_TEXTURE_BORDER_VALUES_NV:
    case GL_COLOR_TABLE_SCALE: case GL_COLOR_TABLE_BIAS: case GL_CONVOLUTION_BORDER_COLOR:
    case GL_CONVOLUTION_FILTER_SCALE: case GL_CONVOLUTION_FILTER_BIAS:
        return 4;
    case GL_CONST_EYE_NV:
        return 3;
    case GL_SPOT_DIRECTION: case GL_COLOR_INDEXES: case GL_POINT_DISTANCE_ATTENUATION:
        return 3;
    }
    return 1;
}

static void execute_list(GLuint name);
static bool run_batch(const DisplayList *l, int i);
static size_t batch_start(const DisplayList *l, int i);
static size_t batch_end(const DisplayList *l, int i);

static void play_ops(const DisplayList *l)
{
    size_t off = 0;
    int next = 0;                      // the next compiled block
    while (off + sizeof(OpHeader) <= l->size) {
        if (next < l->batchCount && off == batch_start(l, next)) {
            int i = next++;
            if (run_batch(l, i)) {
                off = batch_end(l, i);
                continue;
            }
        }
        OpHeader h;
        memcpy(&h, l->data + off, sizeof(h));
        const uint8_t *p = l->data + off + sizeof(h);
        off += sizeof(h) + h.bytes;
        switch (h.op) {
        case OP_CallList: {
            GLuint n;
            memcpy(&n, p, 4);
            execute_list(n);
            break;
        }
        case OP_ArrayDrawBegin:
            // glDrawArrays & co. are errors between glBegin and glEnd: the
            // whole recorded draw is skipped.
            if (g_ctx->inBegin) {
                set_error(GL_INVALID_OPERATION);
                while (off + sizeof(OpHeader) <= l->size) {
                    OpHeader skip;
                    memcpy(&skip, l->data + off, sizeof(skip));
                    off += sizeof(skip) + skip.bytes;
                    if (skip.op == OP_ArrayDrawEnd)
                        break;
                }
            }
            break;
        case OP_ArrayDrawEnd:
            break;
        case OP_CallLists: {
            GLuint n;
            memcpy(&n, p, 4);
            for (GLuint i = 0; i < n; i++) {
                GLuint id;
                memcpy(&id, p + 4 + 4 * i, 4);
                execute_list(g_ctx->listBase + id);
            }
            break;
        }
        default:
            list_play_generated(h.op, p);
            break;
        }
    }
}

static void execute_list(GLuint name)
{
    if (s_depth >= kMaxListNesting)
        return;
    DisplayList *l = find_list(name);
    if (!l)
        return;
    s_depth++;
    play_ops(l);
    s_depth--;
}

// ---------------------------------------------------------------------------
// Payload helpers
// ---------------------------------------------------------------------------

struct Writer {
    uint8_t *p;
    void i(int32_t v) { memcpy(p, &v, 4); p += 4; }
    void f(float v) { memcpy(p, &v, 4); p += 4; }
    void d(double v) { memcpy(p, &v, 8); p += 8; }
    void bytes(const void *s, size_t n) { if (n) memcpy(p, s, n); p += (n + 3) & ~(size_t)3; }
};

struct Reader {
    const uint8_t *p;
    int32_t i() { int32_t v; memcpy(&v, p, 4); p += 4; return v; }
    float f() { float v; memcpy(&v, p, 4); p += 4; return v; }
    double d() { double v; memcpy(&v, p, 8); p += 8; return v; }
    const uint8_t *bytes(size_t n) { const uint8_t *r = p; p += (n + 3) & ~(size_t)3; return r; }
};

// Images are copied tightly packed (alignment 1, no row length or skips),
// keeping the byte-swap and bit-order flags; replay sets that unpack state.
static size_t tight_row(GLsizei w, GLenum format, GLenum type)
{
    if (w <= 0)
        return 0;
    return type == GL_BITMAP ? (size_t)(w + 7) / 8 : (size_t)w * pixel_bytes(format, type);
}

static bool image_ok(GLenum format, GLenum type)
{
    return pixel_format_type_check(format, type, true, true) == 0;
}

static size_t image_bytes(GLsizei w, GLsizei h, GLsizei d, GLenum format, GLenum type, const void *pixels)
{
    if (!pixels || w <= 0 || h <= 0 || d <= 0 || !image_ok(format, type))
        return 0;
    return tight_row(w, format, type) * (size_t)h * (size_t)d;
}

static void copy_image(uint8_t *dst, GLsizei w, GLsizei h, GLsizei d, GLenum format, GLenum type,
                       const void *pixels, bool threeD)
{
    Context *c = g_ctx;
    PixelStore ps = unpack_store();
    size_t rb = tight_row(w, format, type);
    GLsizei rowBytes = pixel_row_bytes(w, format, type, ps.alignment, ps.rowLength);
    GLsizei imageRows = c->unpackImageHeight > 0 ? c->unpackImageHeight : h;
    for (GLsizei k = 0; k < d; k++) {
        const uint8_t *image = (const uint8_t *)pixels +
                               (threeD ? (size_t)(c->unpackSkipImages + k) * rowBytes * imageRows : 0);
        for (GLsizei y = 0; y < h; y++) {
            int bit;
            const uint8_t *row = pixel_row(image, w, y, format, type, ps, &bit);
            uint8_t *o = dst + ((size_t)k * h + y) * rb;
            if (type != GL_BITMAP) {
                memcpy(o, row, rb);
                continue;
            }
            memset(o, 0, rb);
            for (GLsizei x = 0; x < w; x++) {
                int b = bit + (int)x;
                bool on = ps.lsbFirst ? (row[b >> 3] >> (b & 7)) & 1 : (row[b >> 3] >> (7 - (b & 7))) & 1;
                if (on)
                    o[x >> 3] |= ps.lsbFirst ? (uint8_t)(1u << (x & 7)) : (uint8_t)(0x80u >> (x & 7));
            }
        }
    }
}

struct SavedUnpack {
    GLint alignment, rowLength, skipRows, skipPixels, imageHeight, skipImages;
    bool swap, lsb;
};

static void tight_begin(SavedUnpack &s, bool swap, bool lsb)
{
    Context *c = g_ctx;
    s = { c->unpackAlignment, c->unpackRowLength, c->unpackSkipRows, c->unpackSkipPixels,
          c->unpackImageHeight, c->unpackSkipImages, c->unpackSwapBytes, c->unpackLsbFirst };
    c->unpackAlignment = 1; c->unpackRowLength = 0; c->unpackSkipRows = 0; c->unpackSkipPixels = 0;
    c->unpackImageHeight = 0; c->unpackSkipImages = 0;
    c->unpackSwapBytes = swap; c->unpackLsbFirst = lsb;
}

static void tight_end(const SavedUnpack &s)
{
    Context *c = g_ctx;
    c->unpackAlignment = s.alignment; c->unpackRowLength = s.rowLength;
    c->unpackSkipRows = s.skipRows; c->unpackSkipPixels = s.skipPixels;
    c->unpackImageHeight = s.imageHeight; c->unpackSkipImages = s.skipImages;
    c->unpackSwapBytes = s.swap; c->unpackLsbFirst = s.lsb;
}

// Records [header ints..., hasData, swap, lsb, bytes] for an image call.
static Writer image_record(uint16_t op, const int32_t *ints, int nints, size_t bytes)
{
    uint8_t *p = list_alloc(op, 4 * (size_t)(nints + 3) + bytes);
    Writer w = { p };
    if (!p)
        return w;
    for (int i = 0; i < nints; i++)
        w.i(ints[i]);
    w.i(bytes ? 1 : 0);
    w.i(g_ctx->unpackSwapBytes ? 1 : 0);
    w.i(g_ctx->unpackLsbFirst ? 1 : 0);
    return w;
}

static bool is_proxy(GLenum t)
{
    return t == GL_PROXY_TEXTURE_1D || t == GL_PROXY_TEXTURE_2D || t == GL_PROXY_TEXTURE_3D ||
           t == GL_PROXY_TEXTURE_CUBE_MAP || t == GL_PROXY_TEXTURE_RECTANGLE_ARB;
}

static int map_comps(GLenum target)
{
    static const int k[9] = { 4, 1, 3, 1, 2, 3, 4, 3, 4 };
    if (target >= GL_MAP1_COLOR_4 && target <= GL_MAP1_VERTEX_4) return k[target - GL_MAP1_COLOR_4];
    if (target >= GL_MAP2_COLOR_4 && target <= GL_MAP2_VERTEX_4) return k[target - GL_MAP2_COLOR_4];
    if (target >= GL_MAP1_VERTEX_ATTRIB0_4_NV && target <= GL_MAP2_VERTEX_ATTRIB15_4_NV) return 4;
    return 0;
}

// ---------------------------------------------------------------------------
// Vertex batches
// ---------------------------------------------------------------------------
//
// A glBegin/glEnd block of float vertex attributes (the usual content of a
// display list) is turned into vertices in GPU-readable memory when the list
// is ended, and drawn from there as an array draw: the NV2A fetches them,
// instead of each call being played through the implementation every time
// the list runs. The block's recorded calls stay in the list, for when the
// batch cannot stand in for them (a replay between glBegin and glEnd, where
// they give GL's errors). After the draw the current attributes are left at
// the block's last values, as the calls would leave them.
//
// A block qualifies when it holds only glVertex, glNormal, glColor,
// glSecondaryColor, glFogCoord, glTexCoord and glMultiTexCoord calls in
// float or unsigned byte forms, and each attribute it sets is set before its
// first vertex (otherwise the first vertices would take the current value at
// replay time).

enum { A_POS, A_NORMAL, A_COLOR, A_SECONDARY, A_FOG, A_TEX0, A_COUNT = A_TEX0 + kMaxUnits };

struct ListBatch {
    size_t start, end;                // the block's ops, glBegin to just after glEnd
    GLenum mode;
    GLsizei count;
    UINT stride;                      // bytes a vertex
    UINT base;                        // the block's first byte in the list's buffer
    int size[A_COUNT];                // components stored (0: not streamed)
    UINT offset[A_COUNT];             // bytes into a vertex
    float last[A_COUNT][4];           // the value each attribute is left at
};

static size_t batch_start(const DisplayList *l, int i) { return l->batches[i].start; }
static size_t batch_end(const DisplayList *l, int i) { return l->batches[i].end; }

// The attribute an op sets and its value; A_COUNT for ops a block cannot hold.
static int decode_attr(uint16_t op, const uint8_t *p, float v[4], int &comps)
{
    auto f = [&](int i) { float x; memcpy(&x, p + 4 * i, 4); return x; };
    auto ub = [&](int i) { return (float)p[i] / 255.0f; };
    auto unit = [&]() { int32_t t; memcpy(&t, p, 4); return (int)(t - GL_TEXTURE0); };
    v[0] = v[1] = v[2] = 0.0f;
    v[3] = 1.0f;
    switch (op) {
    case OP_glVertex2f: case OP_glVertex2fv: v[0] = f(0); v[1] = f(1); comps = 2; return A_POS;
    case OP_glVertex3f: case OP_glVertex3fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); comps = 3; return A_POS;
    case OP_glVertex4f: case OP_glVertex4fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); v[3] = f(3); comps = 4; return A_POS;
    case OP_glNormal3f: case OP_glNormal3fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); comps = 3; return A_NORMAL;
    case OP_glColor3f: case OP_glColor3fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); comps = 4; return A_COLOR;
    case OP_glColor4f: case OP_glColor4fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); v[3] = f(3); comps = 4; return A_COLOR;
    case OP_glColor3ub: case OP_glColor3ubv: v[0] = ub(0); v[1] = ub(1); v[2] = ub(2); comps = 4; return A_COLOR;
    case OP_glColor4ub: case OP_glColor4ubv: v[0] = ub(0); v[1] = ub(1); v[2] = ub(2); v[3] = ub(3); comps = 4; return A_COLOR;
    case OP_glSecondaryColor3f: case OP_glSecondaryColor3fv:
    case OP_glSecondaryColor3fEXT: case OP_glSecondaryColor3fvEXT:
        v[0] = f(0); v[1] = f(1); v[2] = f(2); comps = 3; return A_SECONDARY;
    case OP_glFogCoordf: case OP_glFogCoordfv: case OP_glFogCoordfEXT: case OP_glFogCoordfvEXT:
        v[0] = f(0); comps = 1; return A_FOG;
    case OP_glTexCoord1f: case OP_glTexCoord1fv: v[0] = f(0); comps = 1; return A_TEX0;
    case OP_glTexCoord2f: case OP_glTexCoord2fv: v[0] = f(0); v[1] = f(1); comps = 2; return A_TEX0;
    case OP_glTexCoord3f: case OP_glTexCoord3fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); comps = 3; return A_TEX0;
    case OP_glTexCoord4f: case OP_glTexCoord4fv: v[0] = f(0); v[1] = f(1); v[2] = f(2); v[3] = f(3); comps = 4; return A_TEX0;
    default:
        break;
    }
    int n = 0;
    switch (op) {
    case OP_glMultiTexCoord1f: case OP_glMultiTexCoord1fv: n = 1; break;
    case OP_glMultiTexCoord2f: case OP_glMultiTexCoord2fv:
    case OP_glMultiTexCoord2fARB: case OP_glMultiTexCoord2fvARB: n = 2; break;
    case OP_glMultiTexCoord3f: case OP_glMultiTexCoord3fv: case OP_glMultiTexCoord3fARB: n = 3; break;
    case OP_glMultiTexCoord4f: case OP_glMultiTexCoord4fv: case OP_glMultiTexCoord4fARB: n = 4; break;
    default:
        return A_COUNT;
    }
    int u = unit();
    if (u < 0 || u >= kMaxUnits)
        return A_COUNT;
    for (int i = 0; i < n; i++)
        v[i] = f(1 + i);
    comps = n;
    return A_TEX0 + u;
}

// Fewer vertices than this in a whole list: played as recorded (a buffer
// takes at least a page of GPU memory).
static const GLsizei kMinBatchedVertices = 24;

static void compile_batches(DisplayList *l)
{
    struct Pending { ListBatch b; size_t firstFloat; };
    Pending *found = nullptr;
    int nFound = 0, capFound = 0;
    float *verts = nullptr;            // snapshots: A_COUNT x 4 floats a vertex
    size_t nVerts = 0, capVerts = 0;
    size_t off = 0;
    bool failed = false;
    while (!failed && off + sizeof(OpHeader) <= l->size) {
        OpHeader h;
        memcpy(&h, l->data + off, sizeof(h));
        size_t opStart = off;
        off += sizeof(h) + h.bytes;
        if (h.op != OP_glBegin)
            continue;
        ListBatch b;
        memset(&b, 0, sizeof(b));
        int32_t mode;
        memcpy(&mode, l->data + opStart + sizeof(h), 4);
        b.mode = (GLenum)mode;
        b.start = opStart;
        bool set[A_COUNT] = {}, ok = b.mode <= GL_POLYGON, ended = false;
        int maxComps[A_COUNT] = {};
        float cur[A_COUNT][4];
        for (int a = 0; a < A_COUNT; a++) {
            cur[a][0] = cur[a][1] = cur[a][2] = 0.0f;
            cur[a][3] = 1.0f;
        }
        size_t firstVert = nVerts;
        while (ok && off + sizeof(OpHeader) <= l->size) {
            memcpy(&h, l->data + off, sizeof(h));
            const uint8_t *p = l->data + off + sizeof(h);
            off += sizeof(h) + h.bytes;
            if (h.op == OP_glEnd) {
                ended = true;
                break;
            }
            float v[4];
            int comps = 0;
            int a = decode_attr(h.op, p, v, comps);
            if (a == A_COUNT) {
                ok = false;
                break;
            }
            if (comps > maxComps[a])
                maxComps[a] = comps;
            if (a != A_POS) {
                if (!set[a] && nVerts > firstVert)
                    ok = false;        // the earlier vertices would take the replay-time value
                set[a] = true;
                memcpy(cur[a], v, sizeof(v));
                continue;
            }
            if (nVerts == capVerts) {
                size_t cap = capVerts ? capVerts * 2 : 256;
                float *grown = (float *)realloc(verts, cap * A_COUNT * 4 * sizeof(float));
                if (!grown) {
                    failed = true;
                    ok = false;
                    break;
                }
                verts = grown;
                capVerts = cap;
            }
            float *snap = verts + nVerts * A_COUNT * 4;
            memcpy(snap, cur, sizeof(cur));
            memcpy(snap + A_POS * 4, v, sizeof(v));
            nVerts++;
        }
        if (!ok || !ended || nVerts == firstVert) {
            nVerts = firstVert;        // drop this block's vertices
            continue;
        }
        b.end = off;
        b.count = (GLsizei)(nVerts - firstVert);
        // Stored widths: positions 3 or 4, colours 4, texture coordinates at
        // least 2 (the hardware's (s, t, 0, 1) for fewer, as GL's defaults).
        UINT stride = 0;
        for (int a = 0; a < A_COUNT; a++) {
            int n = 0;
            if (a == A_POS)
                n = maxComps[a] == 4 ? 4 : 3;
            else if (set[a])
                n = a == A_NORMAL ? 3 : a == A_COLOR ? 4 : a == A_SECONDARY ? 3 : a == A_FOG ? 1
                  : (maxComps[a] < 2 ? 2 : maxComps[a]);
            b.size[a] = n;
            b.offset[a] = stride;
            stride += 4u * (UINT)n;
            memcpy(b.last[a], cur[a], sizeof(cur[a]));
        }
        b.stride = stride;
        if (nFound == capFound) {
            int cap = capFound ? capFound * 2 : 8;
            Pending *grown = (Pending *)realloc(found, (size_t)cap * sizeof(Pending));
            if (!grown) {
                failed = true;
                break;
            }
            found = grown;
            capFound = cap;
        }
        found[nFound].b = b;
        found[nFound].firstFloat = firstVert;
        nFound++;
    }
    if (!failed && nFound > 0 && (GLsizei)nVerts >= kMinBatchedVertices) {
        size_t bytes = 0;
        for (int i = 0; i < nFound; i++)
            bytes += (size_t)found[i].b.count * found[i].b.stride;
        float *packed = (float *)malloc(bytes);
        ListBatch *batches = (ListBatch *)malloc((size_t)nFound * sizeof(ListBatch));
        if (packed && batches) {
            uint8_t *dst = (uint8_t *)packed;
            for (int i = 0; i < nFound; i++) {
                ListBatch &b = found[i].b;
                b.base = (UINT)(dst - (uint8_t *)packed);
                for (GLsizei k = 0; k < b.count; k++) {
                    const float *snap = verts + (found[i].firstFloat + (size_t)k) * A_COUNT * 4;
                    for (int a = 0; a < A_COUNT; a++)
                        if (b.size[a])
                            memcpy(dst + b.offset[a], snap + a * 4, 4u * (UINT)b.size[a]);
                    dst += b.stride;
                }
                batches[i] = b;
            }
            l->vbo = buffer_new_internal(packed, bytes);
            if (l->vbo) {
                l->batches = batches;
                l->batchCount = nFound;
                batches = nullptr;
            }
        }
        free(packed);
        free(batches);
    }
    free(found);
    free(verts);
}

// Draws a compiled block as an array draw from the list's buffer; false when
// the recorded calls must run instead.
static bool run_batch(const DisplayList *l, int i)
{
    const ListBatch &b = l->batches[i];
    Context *c = g_ctx;
    if (c->inBegin || !l->vbo)
        return false;
    ClientArray saveVertex = c->vertexArray, saveNormal = c->normalArray, saveColor = c->colorArray;
    ClientArray saveSecondary = c->secondaryColorArray, saveFog = c->fogCoordArray;
    ClientArray saveIndex = c->indexArray, saveEdge = c->edgeFlagArray, saveWeight = c->weightArray;
    ClientArray saveTex[kMaxUnits], saveAttrib[16];
    memcpy(saveTex, c->texArray, sizeof(saveTex));
    memcpy(saveAttrib, c->vattribArray, sizeof(saveAttrib));
    GLint saveLockFirst = c->lockFirst;
    GLsizei saveLockCount = c->lockCount;

    auto bind = [&](ClientArray &a, int attr) {
        memset(&a, 0, sizeof(a));
        if (!b.size[attr])
            return;
        a.enabled = true;
        a.size = b.size[attr];
        a.type = GL_FLOAT;
        a.stride = (GLsizei)b.stride;
        a.ptr = (const GLubyte *)(uintptr_t)(b.base + b.offset[attr]);
        a.buffer = l->vbo;
    };
    bind(c->vertexArray, A_POS);
    bind(c->normalArray, A_NORMAL);
    bind(c->colorArray, A_COLOR);
    bind(c->secondaryColorArray, A_SECONDARY);
    bind(c->fogCoordArray, A_FOG);
    for (int u = 0; u < kMaxUnits; u++)
        bind(c->texArray[u], A_TEX0 + u);
    memset(&c->indexArray, 0, sizeof(ClientArray));
    memset(&c->edgeFlagArray, 0, sizeof(ClientArray));
    memset(&c->weightArray, 0, sizeof(ClientArray));
    memset(c->vattribArray, 0, sizeof(c->vattribArray));
    c->lockFirst = 0;
    c->lockCount = 0;

    xgl_impl_glDrawArrays(b.mode, 0, b.count);

    c->vertexArray = saveVertex;
    c->normalArray = saveNormal;
    c->colorArray = saveColor;
    c->secondaryColorArray = saveSecondary;
    c->fogCoordArray = saveFog;
    c->indexArray = saveIndex;
    c->edgeFlagArray = saveEdge;
    c->weightArray = saveWeight;
    memcpy(c->texArray, saveTex, sizeof(saveTex));
    memcpy(c->vattribArray, saveAttrib, sizeof(saveAttrib));
    c->lockFirst = saveLockFirst;
    c->lockCount = saveLockCount;

    // The current attributes the calls would leave.
    if (b.size[A_NORMAL])
        xgl_impl_glNormal3fv(b.last[A_NORMAL]);
    if (b.size[A_COLOR])
        xgl_impl_glColor4fv(b.last[A_COLOR]);
    if (b.size[A_SECONDARY])
        xgl_impl_glSecondaryColor3fv(b.last[A_SECONDARY]);
    if (b.size[A_FOG])
        xgl_impl_glFogCoordf(b.last[A_FOG][0]);
    for (int u = 0; u < kMaxUnits; u++)
        if (b.size[A_TEX0 + u])
            xgl_impl_glMultiTexCoord4fv(GL_TEXTURE0 + u, b.last[A_TEX0 + u]);
    return true;
}

} // namespace xgl

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

void list_rec_glPolygonStipple(const GLubyte *mask)
{
    size_t n = mask ? 128 : 0;
    int32_t none[1] = { 0 };
    Writer w = image_record(OP_glPolygonStipple, none, 0, n);
    if (w.p && n)
        copy_image(w.p, 32, 32, 1, GL_COLOR_INDEX, GL_BITMAP, mask, false);
}

void list_play_glPolygonStipple(const uint8_t *p)
{
    Reader r = { p };
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    if (!has)
        return;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glPolygonStipple(r.bytes(128));
    tight_end(s);
}

void list_rec_glBitmap(GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig, GLfloat xmove,
                       GLfloat ymove, const GLubyte *bitmap)
{
    size_t n = image_bytes(width, height, 1, GL_COLOR_INDEX, GL_BITMAP, bitmap);
    uint8_t *p = list_alloc(OP_glBitmap, 4 * 9 + n);
    if (!p)
        return;
    Writer w = { p };
    w.i(width); w.i(height); w.f(xorig); w.f(yorig); w.f(xmove); w.f(ymove);
    w.i(n ? 1 : 0); w.i(g_ctx->unpackSwapBytes); w.i(g_ctx->unpackLsbFirst);
    if (n)
        copy_image(w.p, width, height, 1, GL_COLOR_INDEX, GL_BITMAP, bitmap, false);
}

void list_play_glBitmap(const uint8_t *p)
{
    Reader r = { p };
    GLsizei w = r.i(), h = r.i();
    GLfloat xo = r.f(), yo = r.f(), xm = r.f(), ym = r.f();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glBitmap(w, h, xo, yo, xm, ym, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glDrawPixels(GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels)
{
    size_t n = image_bytes(width, height, 1, format, type, pixels);
    int32_t ints[4] = { width, height, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glDrawPixels, ints, 4, n);
    if (w.p && n)
        copy_image(w.p, width, height, 1, format, type, pixels, false);
}

void list_play_glDrawPixels(const uint8_t *p)
{
    Reader r = { p };
    GLsizei w = r.i(), h = r.i();
    GLenum f = (GLenum)r.i(), t = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glDrawPixels(w, h, f, t, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexImage1D(GLenum target, GLint level, GLint ifmt, GLsizei width, GLint border,
                           GLenum format, GLenum type, const void *pixels)
{
    if (is_proxy(target)) {
        if (!g_listExecute)
            xgl_impl_glTexImage1D(target, level, ifmt, width, border, format, type, pixels);
        return;
    }
    size_t n = image_bytes(width, 1, 1, format, type, pixels);
    int32_t ints[7] = { (int32_t)target, level, ifmt, width, border, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glTexImage1D, ints, 7, n);
    if (w.p && n)
        copy_image(w.p, width, 1, 1, format, type, pixels, false);
}

void list_play_glTexImage1D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), ifmt = r.i(); GLsizei w = r.i(); GLint b = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexImage1D(t, l, ifmt, w, b, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glColorTableEXT(GLenum target, GLenum ifmt, GLsizei width, GLenum format, GLenum type,
                              const void *table)
{
    if (is_proxy(target)) {
        if (!g_listExecute)
            xgl_impl_glColorTableEXT(target, ifmt, width, format, type, table);
        return;
    }
    size_t n = image_bytes(width, 1, 1, format, type, table);
    int32_t ints[5] = { (int32_t)target, (int32_t)ifmt, width, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glColorTableEXT, ints, 5, n);
    if (w.p && n)
        copy_image(w.p, width, 1, 1, format, type, table, false);
}

void list_play_glColorTableEXT(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(), ifmt = (GLenum)r.i();
    GLsizei w = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glColorTableEXT(t, ifmt, w, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

// GL_ARB_imaging: glColorTable/glColorSubTable record as their EXT forms
// (which take the imaging targets too).
void list_rec_glColorTable(GLenum target, GLenum ifmt, GLsizei width, GLenum format, GLenum type,
                           const void *table)
{
    if (target == GL_PROXY_COLOR_TABLE || target == GL_PROXY_POST_CONVOLUTION_COLOR_TABLE ||
        target == GL_PROXY_POST_COLOR_MATRIX_COLOR_TABLE) {
        if (!g_listExecute)
            xgl_impl_glColorTable(target, ifmt, width, format, type, table);
        return;
    }
    list_rec_glColorTableEXT(target, ifmt, width, format, type, table);
}

void list_play_glColorTable(const uint8_t *p)
{
    list_play_glColorTableEXT(p);
}

void list_rec_glColorSubTable(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                              const void *data)
{
    list_rec_glColorSubTableEXT(target, start, count, format, type, data);
}

void list_play_glColorSubTable(const uint8_t *p)
{
    list_play_glColorSubTableEXT(p);
}

void list_rec_glConvolutionFilter1D(GLenum target, GLenum ifmt, GLsizei width, GLenum format, GLenum type,
                                    const void *image)
{
    size_t n = image_bytes(width, 1, 1, format, type, image);
    int32_t ints[5] = { (int32_t)target, (int32_t)ifmt, width, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glConvolutionFilter1D, ints, 5, n);
    if (w.p && n)
        copy_image(w.p, width, 1, 1, format, type, image, false);
}

void list_play_glConvolutionFilter1D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(), ifmt = (GLenum)r.i();
    GLsizei w = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glConvolutionFilter1D(t, ifmt, w, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glConvolutionFilter2D(GLenum target, GLenum ifmt, GLsizei width, GLsizei height, GLenum format,
                                    GLenum type, const void *image)
{
    size_t n = image_bytes(width, height, 1, format, type, image);
    int32_t ints[6] = { (int32_t)target, (int32_t)ifmt, width, height, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glConvolutionFilter2D, ints, 6, n);
    if (w.p && n)
        copy_image(w.p, width, height, 1, format, type, image, false);
}

void list_play_glConvolutionFilter2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(), ifmt = (GLenum)r.i();
    GLsizei w = r.i(), h = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glConvolutionFilter2D(t, ifmt, w, h, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

// The row filter (width x 1) then the column filter (height x 1).
void list_rec_glSeparableFilter2D(GLenum target, GLenum ifmt, GLsizei width, GLsizei height, GLenum format,
                                  GLenum type, const void *row, const void *column)
{
    size_t n1 = image_bytes(width, 1, 1, format, type, row);
    size_t n2 = image_bytes(height, 1, 1, format, type, column);
    if (!n1 || !n2)
        n1 = n2 = 0;
    int32_t ints[7] = { (int32_t)target, (int32_t)ifmt, width, height, (int32_t)format, (int32_t)type,
                        (int32_t)n1 };
    Writer w = image_record(OP_glSeparableFilter2D, ints, 7, n1 + n2);
    if (w.p && n1) {
        copy_image(w.p, width, 1, 1, format, type, row, false);
        copy_image(w.p + n1, height, 1, 1, format, type, column, false);
    }
}

void list_play_glSeparableFilter2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(), ifmt = (GLenum)r.i();
    GLsizei w = r.i(), h = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    size_t n1 = (size_t)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glSeparableFilter2D(t, ifmt, w, h, f, ty, has ? r.p : nullptr, has ? r.p + n1 : nullptr);
    tight_end(s);
}

void list_rec_glColorSubTableEXT(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                                 const void *data)
{
    size_t n = image_bytes(count, 1, 1, format, type, data);
    int32_t ints[5] = { (int32_t)target, start, count, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glColorSubTableEXT, ints, 5, n);
    if (w.p && n)
        copy_image(w.p, count, 1, 1, format, type, data, false);
}

void list_play_glColorSubTableEXT(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i();
    GLsizei st = r.i(), cnt = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glColorSubTableEXT(t, st, cnt, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei width, GLsizei height,
                           GLint border, GLenum format, GLenum type, const void *pixels)
{
    if (is_proxy(target)) {
        if (!g_listExecute)
            xgl_impl_glTexImage2D(target, level, ifmt, width, height, border, format, type, pixels);
        return;
    }
    size_t n = image_bytes(width, height, 1, format, type, pixels);
    int32_t ints[8] = { (int32_t)target, level, ifmt, width, height, border, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glTexImage2D, ints, 8, n);
    if (w.p && n)
        copy_image(w.p, width, height, 1, format, type, pixels, false);
}

void list_play_glTexImage2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), ifmt = r.i(); GLsizei w = r.i(), h = r.i(); GLint b = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexImage2D(t, l, ifmt, w, h, b, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexImage3D(GLenum target, GLint level, GLint ifmt, GLsizei width, GLsizei height,
                           GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels)
{
    if (is_proxy(target)) {
        if (!g_listExecute)
            xgl_impl_glTexImage3D(target, level, ifmt, width, height, depth, border, format, type, pixels);
        return;
    }
    size_t n = image_bytes(width, height, depth, format, type, pixels);
    int32_t ints[9] = { (int32_t)target, level, ifmt, width, height, depth, border, (int32_t)format,
                        (int32_t)type };
    Writer w = image_record(OP_glTexImage3D, ints, 9, n);
    if (w.p && n)
        copy_image(w.p, width, height, depth, format, type, pixels, true);
}

void list_play_glTexImage3D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), ifmt = r.i();
    GLsizei w = r.i(), h = r.i(), d = r.i(); GLint b = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexImage3D(t, l, ifmt, w, h, d, b, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexSubImage1D(GLenum target, GLint level, GLint xoff, GLsizei width, GLenum format,
                              GLenum type, const void *pixels)
{
    size_t n = image_bytes(width, 1, 1, format, type, pixels);
    int32_t ints[6] = { (int32_t)target, level, xoff, width, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glTexSubImage1D, ints, 6, n);
    if (w.p && n)
        copy_image(w.p, width, 1, 1, format, type, pixels, false);
}

void list_play_glTexSubImage1D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(); GLsizei w = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexSubImage1D(t, l, x, w, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLsizei width,
                              GLsizei height, GLenum format, GLenum type, const void *pixels)
{
    size_t n = image_bytes(width, height, 1, format, type, pixels);
    int32_t ints[8] = { (int32_t)target, level, xoff, yoff, width, height, (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glTexSubImage2D, ints, 8, n);
    if (w.p && n)
        copy_image(w.p, width, height, 1, format, type, pixels, false);
}

void list_play_glTexSubImage2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(), y = r.i(); GLsizei w = r.i(), h = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexSubImage2D(t, l, x, y, w, h, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

void list_rec_glTexSubImage3D(GLenum target, GLint level, GLint xoff, GLint yoff, GLint zoff,
                              GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type,
                              const void *pixels)
{
    size_t n = image_bytes(width, height, depth, format, type, pixels);
    int32_t ints[10] = { (int32_t)target, level, xoff, yoff, zoff, width, height, depth,
                         (int32_t)format, (int32_t)type };
    Writer w = image_record(OP_glTexSubImage3D, ints, 10, n);
    if (w.p && n)
        copy_image(w.p, width, height, depth, format, type, pixels, true);
}

void list_play_glTexSubImage3D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(), y = r.i(), z = r.i();
    GLsizei w = r.i(), h = r.i(), d = r.i();
    GLenum f = (GLenum)r.i(), ty = (GLenum)r.i();
    bool has = r.i() != 0, swap = r.i() != 0, lsb = r.i() != 0;
    SavedUnpack s;
    tight_begin(s, swap, lsb);
    xgl_impl_glTexSubImage3D(t, l, x, y, z, w, h, d, f, ty, has ? r.p : nullptr);
    tight_end(s);
}

// Compressed images are taken as given (no unpacking applies).
static void rec_blob(uint16_t op, const int32_t *ints, int nints, GLsizei size, const void *data)
{
    size_t n = (data && size > 0) ? (size_t)size : 0;
    uint8_t *p = list_alloc(op, 4 * (size_t)(nints + 1) + n);
    if (!p)
        return;
    Writer w = { p };
    for (int i = 0; i < nints; i++)
        w.i(ints[i]);
    w.i(n ? 1 : 0);
    w.bytes(data, n);
}

void list_rec_glCompressedTexImage1D(GLenum target, GLint level, GLenum ifmt, GLsizei width, GLint border,
                                     GLsizei imageSize, const void *data)
{
    int32_t ints[6] = { (int32_t)target, level, (int32_t)ifmt, width, border, imageSize };
    rec_blob(OP_glCompressedTexImage1D, ints, 6, imageSize, data);
}

void list_play_glCompressedTexImage1D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(); GLenum f = (GLenum)r.i(); GLsizei w = r.i();
    GLint b = r.i(); GLsizei sz = r.i(); bool has = r.i() != 0;
    xgl_impl_glCompressedTexImage1D(t, l, f, w, b, sz, has ? r.p : nullptr);
}

void list_rec_glCompressedTexImage2D(GLenum target, GLint level, GLenum ifmt, GLsizei width, GLsizei height,
                                     GLint border, GLsizei imageSize, const void *data)
{
    if (is_proxy(target)) {
        if (!g_listExecute)
            xgl_impl_glCompressedTexImage2D(target, level, ifmt, width, height, border, imageSize, data);
        return;
    }
    int32_t ints[7] = { (int32_t)target, level, (int32_t)ifmt, width, height, border, imageSize };
    rec_blob(OP_glCompressedTexImage2D, ints, 7, imageSize, data);
}

void list_play_glCompressedTexImage2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(); GLenum f = (GLenum)r.i(); GLsizei w = r.i(), h = r.i();
    GLint b = r.i(); GLsizei sz = r.i(); bool has = r.i() != 0;
    xgl_impl_glCompressedTexImage2D(t, l, f, w, h, b, sz, has ? r.p : nullptr);
}

void list_rec_glCompressedTexImage3D(GLenum target, GLint level, GLenum ifmt, GLsizei width, GLsizei height,
                                     GLsizei depth, GLint border, GLsizei imageSize, const void *data)
{
    int32_t ints[8] = { (int32_t)target, level, (int32_t)ifmt, width, height, depth, border, imageSize };
    rec_blob(OP_glCompressedTexImage3D, ints, 8, imageSize, data);
}

void list_play_glCompressedTexImage3D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(); GLenum f = (GLenum)r.i();
    GLsizei w = r.i(), h = r.i(), d = r.i(); GLint b = r.i(); GLsizei sz = r.i(); bool has = r.i() != 0;
    xgl_impl_glCompressedTexImage3D(t, l, f, w, h, d, b, sz, has ? r.p : nullptr);
}

void list_rec_glCompressedTexSubImage1D(GLenum target, GLint level, GLint xoff, GLsizei width, GLenum format,
                                        GLsizei imageSize, const void *data)
{
    int32_t ints[6] = { (int32_t)target, level, xoff, width, (int32_t)format, imageSize };
    rec_blob(OP_glCompressedTexSubImage1D, ints, 6, imageSize, data);
}

void list_play_glCompressedTexSubImage1D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(); GLsizei w = r.i(); GLenum f = (GLenum)r.i();
    GLsizei sz = r.i(); bool has = r.i() != 0;
    xgl_impl_glCompressedTexSubImage1D(t, l, x, w, f, sz, has ? r.p : nullptr);
}

void list_rec_glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLsizei width,
                                        GLsizei height, GLenum format, GLsizei imageSize, const void *data)
{
    int32_t ints[8] = { (int32_t)target, level, xoff, yoff, width, height, (int32_t)format, imageSize };
    rec_blob(OP_glCompressedTexSubImage2D, ints, 8, imageSize, data);
}

void list_play_glCompressedTexSubImage2D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(), y = r.i(); GLsizei w = r.i(), h = r.i();
    GLenum f = (GLenum)r.i(); GLsizei sz = r.i(); bool has = r.i() != 0;
    xgl_impl_glCompressedTexSubImage2D(t, l, x, y, w, h, f, sz, has ? r.p : nullptr);
}

void list_rec_glCompressedTexSubImage3D(GLenum target, GLint level, GLint xoff, GLint yoff, GLint zoff,
                                        GLsizei width, GLsizei height, GLsizei depth, GLenum format,
                                        GLsizei imageSize, const void *data)
{
    int32_t ints[10] = { (int32_t)target, level, xoff, yoff, zoff, width, height, depth, (int32_t)format,
                         imageSize };
    rec_blob(OP_glCompressedTexSubImage3D, ints, 10, imageSize, data);
}

void list_play_glCompressedTexSubImage3D(const uint8_t *p)
{
    Reader r = { p };
    GLenum t = (GLenum)r.i(); GLint l = r.i(), x = r.i(), y = r.i(), z = r.i();
    GLsizei w = r.i(), h = r.i(), d = r.i(); GLenum f = (GLenum)r.i(); GLsizei sz = r.i();
    bool has = r.i() != 0;
    xgl_impl_glCompressedTexSubImage3D(t, l, x, y, z, w, h, d, f, sz, has ? r.p : nullptr);
}

// ---------------------------------------------------------------------------
// Evaluator maps, pixel maps, texture priorities
// ---------------------------------------------------------------------------

template <typename T>
static void rec_map1(uint16_t op, GLenum target, T u1, T u2, GLint stride, GLint order, const T *points)
{
    int k = map_comps(target);
    bool ok = k && points && order >= 1 && order <= 30 && stride >= k;
    size_t n = ok ? (size_t)order * k : 0;
    uint8_t *p = list_alloc(op, 4 * 4 + 2 * sizeof(T) + n * sizeof(T));
    if (!p)
        return;
    Writer w = { p };
    w.i((int32_t)target); w.i(stride); w.i(order); w.i(ok ? 1 : 0);
    w.bytes(&u1, sizeof(T));
    w.bytes(&u2, sizeof(T));
    for (size_t i = 0; ok && i < (size_t)order; i++)
        w.bytes(points + i * stride, sizeof(T) * k);
}

template <typename T, typename F>
static void play_map1(const uint8_t *p, F fn)
{
    Reader r = { p };
    GLenum target = (GLenum)r.i(); GLint stride = r.i(), order = r.i(); bool ok = r.i() != 0;
    T u1, u2;
    memcpy(&u1, r.bytes(sizeof(T)), sizeof(T));
    memcpy(&u2, r.bytes(sizeof(T)), sizeof(T));
    int k = map_comps(target);
    // The points were stored packed: stride = components.
    fn(target, u1, u2, ok ? k : stride, order, (const T *)r.p);
}

void list_rec_glMap1f(GLenum t, GLfloat u1, GLfloat u2, GLint s, GLint o, const GLfloat *pts) { rec_map1(OP_glMap1f, t, u1, u2, s, o, pts); }
void list_rec_glMap1d(GLenum t, GLdouble u1, GLdouble u2, GLint s, GLint o, const GLdouble *pts) { rec_map1(OP_glMap1d, t, u1, u2, s, o, pts); }
void list_play_glMap1f(const uint8_t *p) { play_map1<GLfloat>(p, xgl_impl_glMap1f); }
void list_play_glMap1d(const uint8_t *p) { play_map1<GLdouble>(p, xgl_impl_glMap1d); }

template <typename T>
static void rec_map2(uint16_t op, GLenum target, T u1, T u2, GLint us, GLint uo, T v1, T v2, GLint vs,
                     GLint vo, const T *points)
{
    int k = map_comps(target);
    bool ok = k && points && uo >= 1 && uo <= 30 && vo >= 1 && vo <= 30 && us >= k && vs >= k;
    size_t n = ok ? (size_t)uo * vo * k : 0;
    uint8_t *p = list_alloc(op, 4 * 6 + 4 * sizeof(T) + n * sizeof(T));
    if (!p)
        return;
    Writer w = { p };
    w.i((int32_t)target); w.i(us); w.i(uo); w.i(vs); w.i(vo); w.i(ok ? 1 : 0);
    w.bytes(&u1, sizeof(T)); w.bytes(&u2, sizeof(T)); w.bytes(&v1, sizeof(T)); w.bytes(&v2, sizeof(T));
    // Packed u fastest: point (i, j) at (j * uo + i) * k.
    for (GLint j = 0; ok && j < vo; j++)
        for (GLint i = 0; i < uo; i++)
            w.bytes(points + i * us + j * vs, sizeof(T) * k);
}

template <typename T, typename F>
static void play_map2(const uint8_t *p, F fn)
{
    Reader r = { p };
    GLenum target = (GLenum)r.i(); GLint us = r.i(), uo = r.i(), vs = r.i(), vo = r.i();
    bool ok = r.i() != 0;
    T u1, u2, v1, v2;
    memcpy(&u1, r.bytes(sizeof(T)), sizeof(T));
    memcpy(&u2, r.bytes(sizeof(T)), sizeof(T));
    memcpy(&v1, r.bytes(sizeof(T)), sizeof(T));
    memcpy(&v2, r.bytes(sizeof(T)), sizeof(T));
    int k = map_comps(target);
    if (ok) {
        us = k;
        vs = k * uo;
    }
    fn(target, u1, u2, us, uo, v1, v2, vs, vo, (const T *)r.p);
}

void list_rec_glMap2f(GLenum t, GLfloat u1, GLfloat u2, GLint us, GLint uo, GLfloat v1, GLfloat v2,
                      GLint vs, GLint vo, const GLfloat *pts) { rec_map2(OP_glMap2f, t, u1, u2, us, uo, v1, v2, vs, vo, pts); }
void list_rec_glMap2d(GLenum t, GLdouble u1, GLdouble u2, GLint us, GLint uo, GLdouble v1, GLdouble v2,
                      GLint vs, GLint vo, const GLdouble *pts) { rec_map2(OP_glMap2d, t, u1, u2, us, uo, v1, v2, vs, vo, pts); }
void list_play_glMap2f(const uint8_t *p) { play_map2<GLfloat>(p, xgl_impl_glMap2f); }
void list_play_glMap2d(const uint8_t *p) { play_map2<GLdouble>(p, xgl_impl_glMap2d); }

template <typename T>
static void rec_pixel_map(uint16_t op, GLenum map, GLsizei size, const T *values)
{
    size_t n = (values && size > 0 && size <= kMaxPixelMap) ? (size_t)size : 0;
    uint8_t *p = list_alloc(op, 8 + n * sizeof(T));
    if (!p)
        return;
    Writer w = { p };
    w.i((int32_t)map); w.i(size);
    w.bytes(values, n * sizeof(T));
}

template <typename T, typename F>
static void play_pixel_map(const uint8_t *p, F fn)
{
    Reader r = { p };
    GLenum map = (GLenum)r.i(); GLsizei size = r.i();
    fn(map, size, (const T *)r.p);
}

void list_rec_glPixelMapfv(GLenum m, GLsizei s, const GLfloat *v) { rec_pixel_map(OP_glPixelMapfv, m, s, v); }
void list_rec_glPixelMapuiv(GLenum m, GLsizei s, const GLuint *v) { rec_pixel_map(OP_glPixelMapuiv, m, s, v); }
void list_rec_glPixelMapusv(GLenum m, GLsizei s, const GLushort *v) { rec_pixel_map(OP_glPixelMapusv, m, s, v); }
void list_play_glPixelMapfv(const uint8_t *p) { play_pixel_map<GLfloat>(p, xgl_impl_glPixelMapfv); }
void list_play_glPixelMapuiv(const uint8_t *p) { play_pixel_map<GLuint>(p, xgl_impl_glPixelMapuiv); }
void list_play_glPixelMapusv(const uint8_t *p) { play_pixel_map<GLushort>(p, xgl_impl_glPixelMapusv); }

void list_rec_glPrioritizeTextures(GLsizei n, const GLuint *textures, const GLfloat *priorities)
{
    size_t k = (n > 0 && textures && priorities) ? (size_t)n : 0;
    uint8_t *p = list_alloc(OP_glPrioritizeTextures, 4 + k * 8);
    if (!p)
        return;
    Writer w = { p };
    w.i(n);
    w.bytes(textures, k * 4);
    w.bytes(priorities, k * 4);
}

void list_play_glPrioritizeTextures(const uint8_t *p)
{
    Reader r = { p };
    GLsizei n = r.i();
    size_t k = n > 0 ? (size_t)n : 0;
    const GLuint *names = (const GLuint *)r.bytes(k * 4);
    xgl_impl_glPrioritizeTextures(n, names, (const GLfloat *)r.p);
}

// ---------------------------------------------------------------------------
// Array draws and glRect*v: recorded as the calls they stand for
// ---------------------------------------------------------------------------

void list_expand_glArrayElement(GLint i)
{
    ArrayElementValues v;
    array_element_values(i, v);
    if (v.hasNormal) glNormal3fv(v.normal);
    if (v.hasColor) glColor4fv(v.color);
    if (v.hasSecondary) glSecondaryColor3fv(v.secondary);
    if (v.hasFog) glFogCoordf(v.fog);
    for (int u = 0; u < kMaxUnits; u++)
        if (v.hasTex[u])
            glMultiTexCoord4fv(GL_TEXTURE0 + u, v.tex[u]);
    if (v.hasVertex) glVertex4fv(v.vertex);
}

// Brackets the calls an array draw is compiled into (see play_ops).
struct ArrayDrawMark {
    ArrayDrawMark() { list_alloc(OP_ArrayDrawBegin, 0); }
    ~ArrayDrawMark() { list_alloc(OP_ArrayDrawEnd, 0); }
};

void list_expand_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (count < 0 || first < 0) {
        xgl_impl_glDrawArrays(mode, first, count);    // reports the error
        return;
    }
    ArrayDrawMark mark;
    glBegin(mode);
    for (GLsizei k = 0; k < count; k++)
        list_expand_glArrayElement(first + k);
    glEnd();
}

static GLuint index_at(const void *indices, GLenum type, GLsizei k)
{
    switch (type) {
    case GL_UNSIGNED_BYTE:  return ((const GLubyte *)indices)[k];
    case GL_UNSIGNED_SHORT: return ((const GLushort *)indices)[k];
    default:                return ((const GLuint *)indices)[k];
    }
}

void list_expand_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    if (count < 0 || (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)) {
        xgl_impl_glDrawElements(mode, count, type, indices);
        return;
    }
    indices = resolve_pointer(g_ctx->elementBuffer, indices);
    if (!indices)
        return;
    ArrayDrawMark mark;
    glBegin(mode);
    for (GLsizei k = 0; k < count; k++)
        list_expand_glArrayElement((GLint)index_at(indices, type, k));
    glEnd();
}

void list_expand_glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type,
                                     const void *indices)
{
    (void)start; (void)end;
    list_expand_glDrawElements(mode, count, type, indices);
}

void list_expand_glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei drawcount)
{
    for (GLsizei i = 0; i < drawcount; i++)
        if (count[i] > 0)
            list_expand_glDrawArrays(mode, first[i], count[i]);
}

void list_expand_glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type,
                                     const void *const *indices, GLsizei drawcount)
{
    for (GLsizei i = 0; i < drawcount; i++)
        if (count[i] > 0)
            list_expand_glDrawElements(mode, count[i], type, indices[i]);
}

void list_expand_glRectfv(const GLfloat *a, const GLfloat *b) { glRectf(a[0], a[1], b[0], b[1]); }
void list_expand_glRectdv(const GLdouble *a, const GLdouble *b) { glRectd(a[0], a[1], b[0], b[1]); }
void list_expand_glRectiv(const GLint *a, const GLint *b) { glRecti(a[0], a[1], b[0], b[1]); }
void list_expand_glRectsv(const GLshort *a, const GLshort *b) { glRects(a[0], a[1], b[0], b[1]); }

// ---------------------------------------------------------------------------
// List objects
// ---------------------------------------------------------------------------

extern "C" {

GLuint APIENTRY glGenLists(GLsizei range)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return 0;
    }
    if (range < 0) {
        set_error(GL_INVALID_VALUE);
        return 0;
    }
    if (range == 0)
        return 0;
    // First run of `range` unused names.
    GLuint first = 1;
    for (;;) {
        GLsizei k = 0;
        while (k < range && !find_list(first + (GLuint)k) &&
               !(s_building && s_building->name == first + (GLuint)k))
            k++;
        if (k == range)
            break;
        first += (GLuint)k + 1;
        if (first == 0)
            return 0;
    }
    // Reserve them with empty lists.
    for (GLsizei k = 0; k < range; k++) {
        DisplayList *l = new_list(first + (GLuint)k);
        if (!l) {
            set_error(GL_OUT_OF_MEMORY);
            return 0;
        }
        l->next = s_lists[l->name & 255];
        s_lists[l->name & 255] = l;
    }
    return first;
}

void APIENTRY glDeleteLists(GLuint list, GLsizei range)
{
    CHECK_NOT_IN_BEGIN();
    if (range < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei k = 0; k < range; k++)
        remove_list(list + (GLuint)k);
}

GLboolean APIENTRY glIsList(GLuint list)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    return find_list(list) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glNewList(GLuint list, GLenum mode)
{
    CHECK_NOT_IN_BEGIN();
    if (list == 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (mode != GL_COMPILE && mode != GL_COMPILE_AND_EXECUTE)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (s_building)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    s_building = new_list(list);
    if (!s_building)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    s_buildMode = mode;
    g_listRecording = true;
    g_listExecute = mode == GL_COMPILE_AND_EXECUTE;
}

void APIENTRY glEndList(void)
{
    CHECK_NOT_IN_BEGIN();
    if (!s_building)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    DisplayList *l = s_building;
    s_building = nullptr;
    g_listRecording = false;
    g_listExecute = false;
    compile_batches(l);
    remove_list(l->name);
    l->next = s_lists[l->name & 255];
    s_lists[l->name & 255] = l;
}

void APIENTRY glCallList(GLuint list)
{
    if (g_listRecording) {
        uint8_t *p = list_alloc(OP_CallList, 4);
        if (p)
            memcpy(p, &list, 4);
        if (!g_listExecute)
            return;
    }
    execute_list(list);
}

void APIENTRY glCallLists(GLsizei n, GLenum type, const GLvoid *lists)
{
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    int bytes;
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: bytes = 1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_2_BYTES: bytes = 2; break;
    case GL_3_BYTES: bytes = 3; break;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: case GL_4_BYTES: bytes = 4; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    if (!lists || n == 0)
        return;
    GLuint *names = (GLuint *)malloc(sizeof(GLuint) * (size_t)n);
    if (!names)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    const uint8_t *p = (const uint8_t *)lists;
    for (GLsizei i = 0; i < n; i++, p += bytes) {
        GLuint v = 0;
        switch (type) {
        case GL_BYTE: v = (GLuint)(GLint)(GLbyte)p[0]; break;
        case GL_UNSIGNED_BYTE: v = p[0]; break;
        case GL_SHORT: { GLshort s; memcpy(&s, p, 2); v = (GLuint)(GLint)s; break; }
        case GL_UNSIGNED_SHORT: { GLushort s; memcpy(&s, p, 2); v = s; break; }
        case GL_INT: case GL_UNSIGNED_INT: memcpy(&v, p, 4); break;
        case GL_FLOAT: { GLfloat f; memcpy(&f, p, 4); v = (GLuint)(GLint)f; break; }
        case GL_2_BYTES: v = (GLuint)p[0] << 8 | p[1]; break;
        case GL_3_BYTES: v = (GLuint)p[0] << 16 | (GLuint)p[1] << 8 | p[2]; break;
        case GL_4_BYTES: v = (GLuint)p[0] << 24 | (GLuint)p[1] << 16 | (GLuint)p[2] << 8 | p[3]; break;
        }
        names[i] = v;
    }
    bool run = true;
    if (g_listRecording) {
        uint8_t *q = list_alloc(OP_CallLists, 4 + 4 * (size_t)n);
        if (q) {
            GLuint cnt = (GLuint)n;
            memcpy(q, &cnt, 4);
            memcpy(q + 4, names, 4 * (size_t)n);
        }
        run = g_listExecute;
    }
    if (run)
        for (GLsizei i = 0; i < n; i++)
            execute_list(g_ctx->listBase + names[i]);
    free(names);
}

} // extern "C"
