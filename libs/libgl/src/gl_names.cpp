/*
 * libgl: object names and name -> object tables.
 *
 * glGen* only reserves names, as GL drivers do: a name is one bit in a
 * growable bitset, so a few million names cost a few hundred KB and finding
 * a free one is a word scan from a moving hint. The object itself is made
 * on first bind and found through an open-addressing hash table that grows
 * with the number of objects.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

// ---------------------------------------------------------------------------
// NameSet
// ---------------------------------------------------------------------------

static bool names_grow(NameSet &s, uint32_t needWords)
{
    uint32_t words = s.words ? s.words : 64;
    while (words < needWords)
        words *= 2;
    uint32_t *nb = (uint32_t *)realloc(s.bits, sizeof(uint32_t) * words);
    if (!nb)
        return false;
    memset(nb + s.words, 0, sizeof(uint32_t) * (words - s.words));
    s.bits = nb;
    s.words = words;
    return true;
}

bool names_used(const NameSet &s, GLuint name)
{
    uint32_t w = name >> 5;
    return w < s.words && (s.bits[w] >> (name & 31)) & 1;
}

bool names_mark(NameSet &s, GLuint name)
{
    uint32_t w = name >> 5;
    if (w >= s.words && !names_grow(s, w + 1))
        return false;
    s.bits[w] |= 1u << (name & 31);
    return true;
}

void names_free(NameSet &s, GLuint name)
{
    uint32_t w = name >> 5;
    if (w < s.words) {
        s.bits[w] &= ~(1u << (name & 31));
        if (w < s.hint)
            s.hint = w;
    }
}

// A free name (never 0), marked as used; 0 if out of memory.
GLuint names_gen(NameSet &s)
{
    if (!s.words && !names_grow(s, 64))
        return 0;
    if (s.words)
        s.bits[0] |= 1u;                  // name 0 is never handed out
    for (;;) {
        for (uint32_t w = s.hint; w < s.words; w++) {
            if (s.bits[w] == 0xFFFFFFFFu)
                continue;
            uint32_t b = (uint32_t)__builtin_ctz(~s.bits[w]);
            s.bits[w] |= 1u << b;
            s.hint = w;
            return (w << 5) | b;
        }
        uint32_t old = s.words;
        if (!names_grow(s, old * 2))
            return 0;
        s.hint = old;
    }
}

void names_destroy(NameSet &s)
{
    free(s.bits);
    s.bits = nullptr;
    s.words = s.hint = 0;
}

// ---------------------------------------------------------------------------
// ObjectMap: open addressing, linear probing, tombstones
// ---------------------------------------------------------------------------

static const GLuint kEmpty = 0;           // name 0 is never an object here
static const GLuint kTomb = 0xFFFFFFFFu;

static inline uint32_t hash_name(GLuint n)
{
    n ^= n >> 16;
    n *= 0x7feb352du;
    n ^= n >> 15;
    return n;
}

void *objmap_get(const ObjectMap &m, GLuint name)
{
    if (!m.cap || name == kEmpty || name == kTomb)
        return nullptr;
    uint32_t mask = m.cap - 1;
    for (uint32_t i = hash_name(name) & mask;; i = (i + 1) & mask) {
        GLuint k = m.keys[i];
        if (k == name)
            return m.vals[i];
        if (k == kEmpty)
            return nullptr;
    }
}

static bool objmap_rehash(ObjectMap &m, uint32_t cap)
{
    GLuint *keys = (GLuint *)calloc(cap, sizeof(GLuint));
    void **vals = (void **)calloc(cap, sizeof(void *));
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return false;
    }
    uint32_t mask = cap - 1;
    for (uint32_t j = 0; j < m.cap; j++) {
        GLuint k = m.keys[j];
        if (k == kEmpty || k == kTomb)
            continue;
        uint32_t i = hash_name(k) & mask;
        while (keys[i] != kEmpty)
            i = (i + 1) & mask;
        keys[i] = k;
        vals[i] = m.vals[j];
    }
    free(m.keys);
    free(m.vals);
    m.keys = keys;
    m.vals = vals;
    m.cap = cap;
    m.used = m.count;
    return true;
}

bool objmap_put(ObjectMap &m, GLuint name, void *obj)
{
    if (name == kEmpty || name == kTomb)
        return false;
    if ((m.used + 1) * 2 > m.cap && !objmap_rehash(m, m.cap ? (m.count * 4 > m.cap ? m.cap * 2 : m.cap) : 64))
        return false;
    uint32_t mask = m.cap - 1;
    uint32_t tomb = 0xFFFFFFFFu;
    for (uint32_t i = hash_name(name) & mask;; i = (i + 1) & mask) {
        GLuint k = m.keys[i];
        if (k == name) {
            m.vals[i] = obj;
            return true;
        }
        if (k == kTomb && tomb == 0xFFFFFFFFu)
            tomb = i;
        if (k == kEmpty) {
            if (tomb != 0xFFFFFFFFu) {
                i = tomb;
            } else {
                m.used++;
            }
            m.keys[i] = name;
            m.vals[i] = obj;
            m.count++;
            return true;
        }
    }
}

void *objmap_remove(ObjectMap &m, GLuint name)
{
    if (!m.cap || name == kEmpty || name == kTomb)
        return nullptr;
    uint32_t mask = m.cap - 1;
    for (uint32_t i = hash_name(name) & mask;; i = (i + 1) & mask) {
        GLuint k = m.keys[i];
        if (k == name) {
            void *v = m.vals[i];
            m.keys[i] = kTomb;
            m.vals[i] = nullptr;
            m.count--;
            return v;
        }
        if (k == kEmpty)
            return nullptr;
    }
}

void objmap_each(const ObjectMap &m, void (*fn)(void *obj))
{
    for (uint32_t i = 0; i < m.cap; i++)
        if (m.keys[i] != kEmpty && m.keys[i] != kTomb)
            fn(m.vals[i]);
}

void objmap_destroy(ObjectMap &m)
{
    free(m.keys);
    free(m.vals);
    m.keys = nullptr;
    m.vals = nullptr;
    m.cap = m.count = m.used = 0;
}

} // namespace xgl
