/*
 * libgl: buffer objects and occlusion queries (GL 1.5).
 *
 * Buffer objects live in main memory, which is also the GPU's memory on the
 * Xbox, so there is nothing to upload: an array that names a buffer object
 * is read from the buffer's storage at draw time, and glMapBuffer hands out
 * that storage directly.
 *
 * Occlusion queries are the NV2A's visibility test, which counts the
 * samples that pass the depth and stencil tests between
 * D3DDevice_BeginVisibilityTest and EndVisibilityTest(index).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

struct BufferObject {
    GLuint name;
    BufferObject *hashNext;
    uint8_t *data;
    GLsizeiptr size;
    GLenum usage, access;
    bool mapped;
    bool gpu;                         // data is contiguous write-combined memory (XPhysicalAlloc)
    DWORD useEpoch;                   // g_gpuEpoch + 1 when a draw last fetched it (0: never)
    struct PosBounds *bounds;         // buffer_position_bounds, until the data changes
};

// Bounds of the positions an array reads from a GPU buffer, per
// kBoundsChunk vertices (user clip planes on the CPU, gl_arrays.cpp). The
// processor reads that write-combined memory uncached, at a few hundred
// nanoseconds a load, so a draw classifies whole chunks by these and reads
// back only the vertices of chunks a plane runs through.
struct PosBounds {
    const GLubyte *offset;            // the array's layout they are for
    GLenum type;
    GLint size;
    GLsizei stride;
    GLuint count;                     // vertices covered
    GLfloat (*box)[8];                // per chunk: min x y z w, max x y z w
};

static void drop_bounds(BufferObject *b)
{
    if (b->bounds) {
        free(b->bounds->box);
        free(b->bounds);
        b->bounds = nullptr;
    }
}

const GLfloat (*buffer_position_bounds(const ClientArray &a, GLuint *count))[8]
{
    BufferObject *b = a.buffer;
    if (!b || !b->gpu || !b->data || b->mapped)
        return nullptr;
    int typeSize = a.type == GL_SHORT ? 2 : a.type == GL_DOUBLE ? 8 : 4;
    GLsizei stride = a.stride ? a.stride : a.size * typeSize;
    size_t off = (size_t)(uintptr_t)a.ptr, elem = (size_t)(a.size * typeSize);
    if (stride <= 0 || off + elem > (size_t)b->size)
        return nullptr;
    PosBounds *pb = b->bounds;
    if (pb && pb->offset == a.ptr && pb->type == a.type && pb->size == a.size && pb->stride == stride) {
        *count = pb->count;
        return pb->box;
    }
    drop_bounds(b);
    GLuint n = (GLuint)(((size_t)b->size - off - elem) / (size_t)stride + 1);
    GLuint chunks = (n + kBoundsChunk - 1) / kBoundsChunk;
    pb = (PosBounds *)malloc(sizeof(PosBounds));
    GLfloat (*box)[8] = (GLfloat (*)[8])malloc(sizeof(GLfloat) * 8 * chunks);
    if (!pb || !box) {
        free(pb);
        free(box);
        return nullptr;
    }
    for (GLuint i = 0; i < n; i++) {
        GLfloat p[4] = { 0.0f, 0.0f, 0.0f, 1.0f };   // fetch writes only the array's components
        fetch_array(a, i, 4, p, false);
        GLfloat *bx = box[i / kBoundsChunk];
        for (int k = 0; k < 4; k++) {
            if (p[k] != p[k]) {
                bx[k] = -__builtin_inff();     // NaN: the chunk is never taken as wholly in or out
                bx[4 + k] = __builtin_inff();
                continue;
            }
            if (i % kBoundsChunk == 0 || p[k] < bx[k])
                bx[k] = p[k];
            if (i % kBoundsChunk == 0 || p[k] > bx[4 + k])
                bx[4 + k] = p[k];
        }
    }
    pb->offset = a.ptr;
    pb->type = a.type;
    pb->size = a.size;
    pb->stride = stride;
    pb->count = n;
    pb->box = box;
    b->bounds = pb;
    *count = n;
    return box;
}

// Storage the GPU may still fetch from (a draw before glBufferData replaced
// it or glDeleteBuffers freed it) is freed once a fence after those draws
// has passed, so neither call waits for the GPU.
struct DeferredFree {
    void *data;
    DWORD fence;
};
static DeferredFree s_deferred[64];
static int s_deferredCount;

static void reap_deferred(bool wait)
{
    int k = 0;
    for (int i = 0; i < s_deferredCount; i++) {
        if (wait || !D3DDevice_IsFencePending(s_deferred[i].fence)) {
            if (wait)
                fence_wait(s_deferred[i].fence);
            XPhysicalFree(s_deferred[i].data);
        } else {
            s_deferred[k++] = s_deferred[i];
        }
    }
    s_deferredCount = k;
}

// A draw since the last full wait for the GPU fetched from b.
static bool buffer_busy(const BufferObject *b)
{
    return b->gpu && b->useEpoch == g_gpuEpoch + 1;
}

void buffer_mark_used(BufferObject *b)
{
    b->useEpoch = g_gpuEpoch + 1;
}

// Waits only when a pending draw may read b.
static void buffer_wait(const BufferObject *b)
{
    if (buffer_busy(b))
        gpu_idle();
}

// Vertex data goes where the NV2A can fetch it: contiguous memory, write-
// combined as D3D's own vertex buffers are (the GPU does not see the
// processor's caches). Index data and buffers of other kinds stay in the
// processor's heap, where D3D reads indices from.
static uint8_t *buffer_alloc(GLenum target, GLsizeiptr size, bool &gpu)
{
    gpu = false;
    if (size <= 0)
        return nullptr;
    if (target == GL_ARRAY_BUFFER) {
        reap_deferred(false);
        void *p = XPhysicalAlloc((SIZE_T)size, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!p && s_deferredCount) {
            reap_deferred(true);         // storage still owed by the GPU: wait for it
            p = XPhysicalAlloc((SIZE_T)size, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        }
        if (p) {
            gpu = true;
            return (uint8_t *)p;
        }
    }
    return (uint8_t *)malloc((size_t)size);
}

static void buffer_free(BufferObject *b)
{
    if (b->data) {
        if (b->gpu && buffer_busy(b)) {
            if (s_deferredCount == (int)(sizeof(s_deferred) / sizeof(s_deferred[0])))
                reap_deferred(true);
            s_deferred[s_deferredCount].data = b->data;
            s_deferred[s_deferredCount].fence = D3DDevice_InsertFence();
            s_deferredCount++;
        } else if (b->gpu) {
            XPhysicalFree(b->data);
        } else {
            free(b->data);
        }
    }
    b->data = nullptr;
    b->gpu = false;
    b->useEpoch = 0;
    drop_bounds(b);
}

// The processor wrote vertex data the NV2A fetches: drain the write-
// combining buffers, and empty the GPU's vertex cache (it caches fetched
// vertices by address, as D3D's vertex buffer Lock does too) before the
// next draw reads the buffer.
static const DWORD kNv097InvalidateVertexCacheFile = 0x00001710;

static void buffer_written(BufferObject *b)
{
    drop_bounds(b);
    if (!b->gpu)
        return;
    __builtin_ia32_sfence();
    DWORD *p = D3DDevice_BeginPush(2);
    p[0] = (1u << 18) | (0u << 13) | kNv097InvalidateVertexCacheFile;   // subchannel 0 = Kelvin
    p[1] = 0;
    D3DDevice_EndPush(p + 2);
}

BufferObject *buffer_new_internal(const void *data, size_t size)
{
    BufferObject *b = (BufferObject *)calloc(1, sizeof(BufferObject));
    if (!b)
        return nullptr;
    bool gpu = false;
    b->data = buffer_alloc(GL_ARRAY_BUFFER, (GLsizeiptr)size, gpu);
    b->gpu = gpu;
    if (!b->data || !gpu) {
        buffer_free(b);
        free(b);
        return nullptr;
    }
    b->size = (GLsizeiptr)size;
    b->usage = GL_STATIC_DRAW;
    memcpy(b->data, data, size);
    buffer_written(b);
    return b;
}

void buffer_delete_internal(BufferObject *b)
{
    if (!b)
        return;
    buffer_free(b);                    // later, if a draw may still read it
    free(b);
}

bool buffer_on_gpu(const BufferObject *b)
{
    return b && b->gpu && b->data;
}

// A query name: reserved by glGenQueries, a query object from its first
// glBeginQuery (GL 1.5 4.1.7).
struct QueryObject {
    GLuint name;
    QueryObject *hashNext;
    DWORD index;                      // visibility-test slot (kNoSlot: none yet)
    GLuint result;
    bool pending, everActive;
    bool object;                      // begun at least once: a query object
};

static const DWORD kVisibilitySlots = 4096;
static const DWORD kNoSlot = 0xffffffffu;
static GLuint s_nextQuery = 1;
// The query whose result each D3D visibility slot holds or will hold: a
// slot is handed to another query only once its result has been read
// back (two queries never share one, whatever their names).
static QueryObject *s_slotOwner[kVisibilitySlots];
static DWORD s_slotCursor;

static BufferObject *find_buffer(GLuint name)
{
    return name ? (BufferObject *)objmap_get(g_ctx->bufObjects, name) : nullptr;
}

static BufferObject *create_buffer(GLuint name)
{
    BufferObject *b = (BufferObject *)calloc(1, sizeof(BufferObject));
    if (!b)
        return nullptr;
    b->name = name;
    b->usage = GL_STATIC_DRAW;
    b->access = GL_READ_WRITE;
    if (!names_mark(g_ctx->bufNames, name) || !objmap_put(g_ctx->bufObjects, name, b)) {
        free(b);
        return nullptr;
    }
    return b;
}

static QueryObject *find_query(GLuint name)
{
    for (QueryObject *q = g_ctx->queryHash[name & 31]; q; q = q->hashNext)
        if (q->name == name)
            return q;
    return nullptr;
}

const uint8_t *buffer_data(const BufferObject *b) { return b ? b->data : nullptr; }
GLsizeiptr buffer_size(const BufferObject *b) { return b ? b->size : 0; }
GLuint buffer_name(const BufferObject *b) { return b ? b->name : 0; }

// The address an array or index pointer stands for: an offset into the
// bound buffer object, or a client pointer.
const GLubyte *resolve_pointer(const BufferObject *b, const void *p)
{
    if (!b)
        return (const GLubyte *)p;
    return b->data ? b->data + (uintptr_t)p : nullptr;
}

void buffer_shutdown()
{
    Context *c = g_ctx;
    gpu_idle();
    objmap_each(c->bufObjects, [](void *o) {
        BufferObject *b = (BufferObject *)o;
        buffer_free(b);
        free(b);
    });
    reap_deferred(true);
    objmap_destroy(c->bufObjects);
    names_destroy(c->bufNames);
    objmap_each(c->fenceObjects, [](void *o) { free(o); });
    objmap_destroy(c->fenceObjects);
    for (int i = 0; i < 32; i++) {
        QueryObject *q = c->queryHash[i];
        while (q) {
            QueryObject *n = q->hashNext;
            free(q);
            q = n;
        }
        c->queryHash[i] = nullptr;
    }
    memset(s_slotOwner, 0, sizeof(s_slotOwner));
    c->arrayBuffer = c->elementBuffer = nullptr;
    c->activeQuery = nullptr;
}

// NV097_SET_ZPASS_PIXEL_COUNT_ENABLE while a query is active: draws that
// are not GL's (the extra pass of a multipass draw, libgl's own blits) are
// not counted.
void query_counting(bool on)
{
    if (!g_ctx->activeQuery)
        return;
    DWORD *p = D3DDevice_BeginPush(2);
    p[0] = (1u << 18) | 0x000017cc;
    p[1] = on ? 1u : 0u;
    D3DDevice_EndPush(p + 2);
}

static BufferObject **binding(GLenum target)
{
    Context *c = g_ctx;
    if (target == GL_ARRAY_BUFFER) return &c->arrayBuffer;
    if (target == GL_ELEMENT_ARRAY_BUFFER) return &c->elementBuffer;
    set_error(GL_INVALID_ENUM);
    return nullptr;
}

static void query_wait(QueryObject *q)
{
    if (!q->pending || q->index == kNoSlot)
        return;
    UINT result = 0;
    D3DDevice_KickPushBuffer();
    while (D3DDevice_GetVisibilityTestResult(q->index, &result, nullptr) == D3DERR_TESTINCOMPLETE) {
    }
    q->result = result;
    q->pending = false;
}

} // namespace xgl

using namespace xgl;

extern "C" {

// Buffer objects ---------------------------------------------------------------

void APIENTRY glGenBuffers(GLsizei n, GLuint *buffers)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    // Names only; the buffer object is made when the name is first bound.
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = names_gen(g_ctx->bufNames);
        if (!name)
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        buffers[i] = name;
    }
}

static void forget_buffer(Context &k, BufferObject *b)
{
    if (k.arrayBuffer == b) k.arrayBuffer = nullptr;
    if (k.elementBuffer == b) k.elementBuffer = nullptr;
    ClientArray *arrays[] = { &k.vertexArray, &k.normalArray, &k.colorArray, &k.secondaryColorArray,
                              &k.fogCoordArray, &k.indexArray, &k.edgeFlagArray, &k.weightArray,
                              &k.vtxWeightArray, &k.matrixIndexArray };
    for (ClientArray *a : arrays)
        if (a->buffer == b)
            a->buffer = nullptr;
    for (int u = 0; u < kMaxUnits; u++)
        if (k.texArray[u].buffer == b)
            k.texArray[u].buffer = nullptr;
    for (int g = 0; g < 16; g++)
        if (k.vattribArray[g].buffer == b)
            k.vattribArray[g].buffer = nullptr;
}

void APIENTRY glDeleteBuffers(GLsizei n, const GLuint *buffers)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = buffers[i];
        if (!name)
            continue;
        BufferObject *b = (BufferObject *)objmap_remove(c->bufObjects, name);
        names_free(c->bufNames, name);
        if (!b)
            continue;
        // Deleting a bound buffer unbinds it, including from the arrays
        // (GL 1.5 2.9); bindings saved by glPushClientAttrib are cleared
        // too, so a later pop cannot bring back a freed buffer.
        forget_buffer(*c, b);
        attrib_each_client_saved([](Context &k, void *arg) { forget_buffer(k, (BufferObject *)arg); }, b);
        buffer_free(b);
        free(b);
    }
}

void APIENTRY glBindBuffer(GLenum target, GLuint buffer)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    BufferObject *b = nullptr;
    if (buffer) {
        b = find_buffer(buffer);
        if (!b && !(b = create_buffer(buffer)))
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    }
    *slot = b;
}

GLboolean APIENTRY glIsBuffer(GLuint buffer)
{
    return buffer && find_buffer(buffer) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glBufferData(GLenum target, GLsizeiptr size, const GLvoid *data, GLenum usage)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    if (size < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    switch (usage) {
    case GL_STREAM_DRAW: case GL_STREAM_READ: case GL_STREAM_COPY:
    case GL_STATIC_DRAW: case GL_STATIC_READ: case GL_STATIC_COPY:
    case GL_DYNAMIC_DRAW: case GL_DYNAMIC_READ: case GL_DYNAMIC_COPY:
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
    BufferObject *b = *slot;
    if (!b)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    // A draw may still read the old storage: it is freed once that draw is
    // done (buffer_free), and the new storage is fresh memory, so nothing
    // waits for the GPU here.
    bool gpu = false;
    uint8_t *nd = buffer_alloc(target, size, gpu);
    if (size && !nd)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    if (data && size)
        memcpy(nd, data, (size_t)size);
    buffer_free(b);
    b->data = nd;
    b->gpu = gpu;
    buffer_written(b);
    b->size = size;
    b->usage = usage;
    b->mapped = false;
}

void APIENTRY glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    BufferObject *b = *slot;
    if (!b || b->mapped)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (offset < 0 || size < 0 || offset + size > b->size)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    buffer_wait(b);                    // earlier draws see the old contents
    if (size) {
        memcpy(b->data + offset, data, (size_t)size);
        buffer_written(b);
    }
}

void APIENTRY glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, GLvoid *data)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    BufferObject *b = *slot;
    if (!b || b->mapped)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (offset < 0 || size < 0 || offset + size > b->size)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    if (size)
        memcpy(data, b->data + offset, (size_t)size);
}

GLvoid *APIENTRY glMapBuffer(GLenum target, GLenum access)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return nullptr;
    }
    BufferObject **slot = binding(target);
    if (!slot)
        return nullptr;
    if (access != GL_READ_ONLY && access != GL_WRITE_ONLY && access != GL_READ_WRITE) {
        set_error(GL_INVALID_ENUM);
        return nullptr;
    }
    BufferObject *b = *slot;
    if (!b || b->mapped) {
        set_error(GL_INVALID_OPERATION);
        return nullptr;
    }
    buffer_wait(b);
    b->mapped = true;
    b->access = access;
    return b->data;
}

GLboolean APIENTRY glUnmapBuffer(GLenum target)
{
    Context *c = g_ctx;
    if (c->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    BufferObject **slot = binding(target);
    if (!slot)
        return GL_FALSE;
    BufferObject *b = *slot;
    if (!b || !b->mapped) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    b->mapped = false;
    if (b->access != GL_READ_ONLY)
        buffer_written(b);
    return GL_TRUE;
}

void APIENTRY glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    BufferObject *b = *slot;
    if (!b)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    switch (pname) {
    case GL_BUFFER_SIZE:   params[0] = (GLint)b->size; break;
    case GL_BUFFER_USAGE:  params[0] = (GLint)b->usage; break;
    case GL_BUFFER_ACCESS: params[0] = (GLint)b->access; break;
    case GL_BUFFER_MAPPED: params[0] = b->mapped ? GL_TRUE : GL_FALSE; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetBufferPointerv(GLenum target, GLenum pname, GLvoid **params)
{
    CHECK_NOT_IN_BEGIN();
    BufferObject **slot = binding(target);
    if (!slot)
        return;
    if (pname != GL_BUFFER_MAP_POINTER)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    BufferObject *b = *slot;
    if (!b)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    params[0] = b->mapped ? b->data : nullptr;
}

// ARB_vertex_buffer_object names
void APIENTRY glGenBuffersARB(GLsizei n, GLuint *b) { glGenBuffers(n, b); }
void APIENTRY glDeleteBuffersARB(GLsizei n, const GLuint *b) { glDeleteBuffers(n, b); }
void APIENTRY glBindBufferARB(GLenum t, GLuint b) { glBindBuffer(t, b); }
GLboolean APIENTRY glIsBufferARB(GLuint b) { return glIsBuffer(b); }
void APIENTRY glBufferDataARB(GLenum t, GLsizeiptrARB s, const GLvoid *d, GLenum u) { glBufferData(t, s, d, u); }
void APIENTRY glBufferSubDataARB(GLenum t, GLintptrARB o, GLsizeiptrARB s, const GLvoid *d) { glBufferSubData(t, o, s, d); }
void APIENTRY glGetBufferSubDataARB(GLenum t, GLintptrARB o, GLsizeiptrARB s, GLvoid *d) { glGetBufferSubData(t, o, s, d); }
GLvoid *APIENTRY glMapBufferARB(GLenum t, GLenum a) { return glMapBuffer(t, a); }
GLboolean APIENTRY glUnmapBufferARB(GLenum t) { return glUnmapBuffer(t); }
void APIENTRY glGetBufferParameterivARB(GLenum t, GLenum p, GLint *v) { glGetBufferParameteriv(t, p, v); }
void APIENTRY glGetBufferPointervARB(GLenum t, GLenum p, GLvoid **v) { glGetBufferPointerv(t, p, v); }

// Occlusion queries --------------------------------------------------------------

static QueryObject *new_query(GLuint name)
{
    Context *c = g_ctx;
    QueryObject *q = (QueryObject *)calloc(1, sizeof(QueryObject));
    if (!q)
        return nullptr;
    q->name = name;
    q->index = kNoSlot;
    q->hashNext = c->queryHash[name & 31];
    c->queryHash[name & 31] = q;
    return q;
}

// A visibility slot for q: its own, or a free one (waiting for the result
// of a query whose slot it was, which that query keeps).
static void query_take_slot(QueryObject *q)
{
    if (q->index != kNoSlot)
        return;
    for (DWORD k = 0; k < kVisibilitySlots; k++) {
        DWORD i = (s_slotCursor + k) % kVisibilitySlots;
        if (!s_slotOwner[i] || !s_slotOwner[i]->pending) {
            if (s_slotOwner[i])
                s_slotOwner[i]->index = kNoSlot;
            s_slotOwner[i] = q;
            q->index = i;
            s_slotCursor = (i + 1) % kVisibilitySlots;
            return;
        }
    }
    // Every slot pending: the oldest result is read back first.
    DWORD i = s_slotCursor;
    query_wait(s_slotOwner[i]);
    s_slotOwner[i]->index = kNoSlot;
    s_slotOwner[i] = q;
    q->index = i;
    s_slotCursor = (i + 1) % kVisibilitySlots;
}

void APIENTRY glGenQueries(GLsizei n, GLuint *ids)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    if (c->activeQuery)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // GL 1.5 4.1.7
    for (GLsizei i = 0; i < n; i++) {
        while (s_nextQuery == 0 || find_query(s_nextQuery))
            s_nextQuery++;
        GLuint name = s_nextQuery++;
        if (!new_query(name))                    // reserved: no object yet
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        ids[i] = name;
    }
}

void APIENTRY glDeleteQueries(GLsizei n, const GLuint *ids)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    if (c->activeQuery)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);   // GL 1.5 4.1.7
    for (GLsizei i = 0; i < n; i++) {
        GLuint name = ids[i];
        QueryObject **pp = &c->queryHash[name & 31];
        while (*pp && (*pp)->name != name)
            pp = &(*pp)->hashNext;
        QueryObject *q = *pp;
        if (!q)
            continue;
        query_wait(q);
        if (q->index != kNoSlot && s_slotOwner[q->index] == q)
            s_slotOwner[q->index] = nullptr;
        *pp = q->hashNext;
        free(q);
    }
}

GLboolean APIENTRY glIsQuery(GLuint id)
{
    QueryObject *q = id ? find_query(id) : nullptr;
    return q && q->object ? GL_TRUE : GL_FALSE;
}

void APIENTRY glBeginQuery(GLenum target, GLuint id)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    if (target != GL_SAMPLES_PASSED)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    if (!id || c->activeQuery)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    QueryObject *q = find_query(id);
    if (!q && !(q = new_query(id)))              // an unused name: a new object
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    q->object = true;
    query_wait(q);          // its slot is reused (the earlier result is lost, as GL allows)
    query_take_slot(q);
    validate_state();       // draws inside count with the current state
    D3DDevice_BeginVisibilityTest();
    q->everActive = true;
    c->activeQuery = q;
}

void APIENTRY glEndQuery(GLenum target)
{
    CHECK_NOT_IN_BEGIN();
    Context *c = g_ctx;
    if (target != GL_SAMPLES_PASSED)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    QueryObject *q = c->activeQuery;
    if (!q)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    D3DDevice_EndVisibilityTest(q->index);
    q->pending = true;
    c->activeQuery = nullptr;
}

void APIENTRY glGetQueryiv(GLenum target, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    if (target != GL_SAMPLES_PASSED)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    switch (pname) {
    case GL_QUERY_COUNTER_BITS: params[0] = 32; break;
    case GL_CURRENT_QUERY: params[0] = g_ctx->activeQuery ? (GLint)g_ctx->activeQuery->name : 0; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetQueryObjectuiv(GLuint id, GLenum pname, GLuint *params)
{
    CHECK_NOT_IN_BEGIN();
    QueryObject *q = find_query(id);
    if (!q || !q->object || q == g_ctx->activeQuery)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    switch (pname) {
    case GL_QUERY_RESULT:
        query_wait(q);
        params[0] = q->result;
        break;
    case GL_QUERY_RESULT_AVAILABLE:
        if (q->pending) {
            UINT result = 0;
            D3DDevice_KickPushBuffer();
            if (D3DDevice_GetVisibilityTestResult(q->index, &result, nullptr) != D3DERR_TESTINCOMPLETE) {
                q->result = result;
                q->pending = false;
            }
        }
        params[0] = q->pending ? GL_FALSE : GL_TRUE;
        break;
    default:
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

void APIENTRY glGetQueryObjectiv(GLuint id, GLenum pname, GLint *params)
{
    GLuint v = 0;
    glGetQueryObjectuiv(id, pname, &v);
    params[0] = (GLint)v;
}

void APIENTRY glGenQueriesARB(GLsizei n, GLuint *ids) { glGenQueries(n, ids); }
void APIENTRY glDeleteQueriesARB(GLsizei n, const GLuint *ids) { glDeleteQueries(n, ids); }
GLboolean APIENTRY glIsQueryARB(GLuint id) { return glIsQuery(id); }
void APIENTRY glBeginQueryARB(GLenum t, GLuint id) { glBeginQuery(t, id); }
void APIENTRY glEndQueryARB(GLenum t) { glEndQuery(t); }
void APIENTRY glGetQueryivARB(GLenum t, GLenum p, GLint *v) { glGetQueryiv(t, p, v); }
void APIENTRY glGetQueryObjectivARB(GLuint id, GLenum p, GLint *v) { glGetQueryObjectiv(id, p, v); }
void APIENTRY glGetQueryObjectuivARB(GLuint id, GLenum p, GLuint *v) { glGetQueryObjectuiv(id, p, v); }

// GL_NV_occlusion_query: the same NV2A visibility counts.
void APIENTRY glGenOcclusionQueriesNV(GLsizei n, GLuint *ids) { glGenQueries(n, ids); }
void APIENTRY glDeleteOcclusionQueriesNV(GLsizei n, const GLuint *ids) { glDeleteQueries(n, ids); }
GLboolean APIENTRY glIsOcclusionQueryNV(GLuint id) { return glIsQuery(id); }
void APIENTRY glBeginOcclusionQueryNV(GLuint id) { glBeginQuery(GL_SAMPLES_PASSED, id); }
void APIENTRY glEndOcclusionQueryNV(void) { glEndQuery(GL_SAMPLES_PASSED); }
void APIENTRY glGetOcclusionQueryuivNV(GLuint id, GLenum pname, GLuint *params)
{
    if (pname != GL_PIXEL_COUNT_NV && pname != GL_PIXEL_COUNT_AVAILABLE_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    glGetQueryObjectuiv(id, pname == GL_PIXEL_COUNT_NV ? GL_QUERY_RESULT : GL_QUERY_RESULT_AVAILABLE, params);
}
void APIENTRY glGetOcclusionQueryivNV(GLuint id, GLenum pname, GLint *params)
{
    GLuint v = 0;
    glGetOcclusionQueryuivNV(id, pname, &v);
    params[0] = (GLint)v;
}

// ---------------------------------------------------------------------------
// GL_NV_fence: D3D fences (D3DDevice_InsertFence). Waiting polls
// IsFencePending after kicking the push buffer, yielding the CPU between
// polls (fence_wait, as gpu_idle does; D3D's BlockOnFence can miss its
// wake-up).
// ---------------------------------------------------------------------------

struct Fence {
    bool set;          // glSetFenceNV has been called: the name is a fence
    GLenum condition;
    DWORD d3d;         // the D3D fence
    bool done;         // seen complete (D3D fence numbers wrap)
};

static Fence *fence_lookup(GLuint name)
{
    return name ? (Fence *)objmap_get(g_ctx->fenceObjects, name) : nullptr;
}

static bool fence_done(Fence *f)
{
    if (!f->done && !D3DDevice_IsFencePending(f->d3d))
        f->done = true;
    return f->done;
}

void APIENTRY glGenFencesNV(GLsizei n, GLuint *fences)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    Context *c = g_ctx;
    GLuint next = 1;
    for (GLsizei i = 0; i < n; i++) {
        while (objmap_get(c->fenceObjects, next))
            next++;
        Fence *f = (Fence *)calloc(1, sizeof(Fence));
        if (!f || !objmap_put(c->fenceObjects, next, f)) {
            free(f);
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
        fences[i] = next++;
    }
}

void APIENTRY glDeleteFencesNV(GLsizei n, const GLuint *fences)
{
    CHECK_NOT_IN_BEGIN();
    if (n < 0)
        GL_ERROR_RETURN(GL_INVALID_VALUE);
    for (GLsizei i = 0; i < n; i++)
        if (fences[i])
            free(objmap_remove(g_ctx->fenceObjects, fences[i]));
}

GLboolean APIENTRY glIsFenceNV(GLuint fence)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    Fence *f = fence_lookup(fence);
    return f && f->set ? GL_TRUE : GL_FALSE;
}

void APIENTRY glSetFenceNV(GLuint fence, GLenum condition)
{
    CHECK_NOT_IN_BEGIN();
    if (condition != GL_ALL_COMPLETED_NV)
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    Context *c = g_ctx;
    Fence *f = fence_lookup(fence);
    if (!f) {
        // Any name not in use becomes a fence (as glBindTexture does).
        if (!fence)
            GL_ERROR_RETURN(GL_INVALID_OPERATION);
        f = (Fence *)calloc(1, sizeof(Fence));
        if (!f || !objmap_put(c->fenceObjects, fence, f)) {
            free(f);
            GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
        }
    }
    f->set = true;
    f->condition = condition;
    f->done = false;
    f->d3d = D3DDevice_InsertFence();
    D3DDevice_KickPushBuffer();      // the commands before it reach the GPU
}

GLboolean APIENTRY glTestFenceNV(GLuint fence)
{
    if (g_ctx->inBegin) {
        set_error(GL_INVALID_OPERATION);
        return GL_TRUE;
    }
    Fence *f = fence_lookup(fence);
    if (!f || !f->set) {
        set_error(GL_INVALID_OPERATION);
        return GL_TRUE;
    }
    return fence_done(f) ? GL_TRUE : GL_FALSE;
}

void APIENTRY glFinishFenceNV(GLuint fence)
{
    CHECK_NOT_IN_BEGIN();
    Fence *f = fence_lookup(fence);
    if (!f || !f->set)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    if (!fence_done(f)) {
        fence_wait(f->d3d);
        f->done = true;
    }
}

void APIENTRY glGetFenceivNV(GLuint fence, GLenum pname, GLint *params)
{
    CHECK_NOT_IN_BEGIN();
    Fence *f = fence_lookup(fence);
    if (!f || !f->set)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    switch (pname) {
    case GL_FENCE_STATUS_NV: params[0] = fence_done(f) ? GL_TRUE : GL_FALSE; break;
    case GL_FENCE_CONDITION_NV: params[0] = (GLint)f->condition; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

} // extern "C"
