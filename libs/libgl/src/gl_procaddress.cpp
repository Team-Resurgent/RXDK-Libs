/*
 * libgl: xglGetProcAddress.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#define XGL_NO_RENAME 1   // the table holds the public (dispatch) entry points
#include "gl_internal.h"

namespace {

struct ProcEntry {
    const char *name;
    void *addr;
};

#define PROC(n, f) { n, (void *)&f },
const ProcEntry kProcs[] = {
#include "gl_procs.inc"
};
#undef PROC

} // namespace

static void *find_proc(const char *name)
{
    size_t lo = 0, hi = sizeof(kProcs) / sizeof(kProcs[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(name, kProcs[mid].name);
        if (c == 0)
            return kProcs[mid].addr;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return nullptr;
}

// An ARB/EXT name of a function that became core in GL 1.2-1.5 is the core
// function (glMultiTexCoord3fARB -> glMultiTexCoord3f).
extern "C" void *xglGetProcAddress(const char *name)
{
    if (!name)
        return nullptr;
    void *p = find_proc(name);
    if (p)
        return p;
    size_t n = strlen(name);
    if (n > 3 && n < 96 && (!strcmp(name + n - 3, "ARB") || !strcmp(name + n - 3, "EXT"))) {
        char core[96];
        memcpy(core, name, n - 3);
        core[n - 3] = 0;
        return find_proc(core);
    }
    return nullptr;
}
