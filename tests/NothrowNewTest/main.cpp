/*
 * 2026 - Team Resurgent
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Part of RXDK - see LICENSE.md for the full GNU GPL v3.
 */

/*
 * Operator new in a title built without C++ exceptions ("exceptions": false).
 *
 * RXDK links such a title with the XDK's operator new (libcppnothrow) and
 * compiles it -fcheck-new: a failed allocation runs the new handler, if one is
 * set, and then returns NULL; the NULL check after new is kept and the
 * constructor does not run. Prints a PASS/FAIL line per check and a total; read
 * it on xbWatson or the debug serial; the total repeats every 5 seconds.
 */

#include <new>
#include <vector>

#include <stddef.h>
#include <stdint.h>
#include <time.h>

extern "C" void DbgPrint(const char *format, ...);

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char *name)
{
    DbgPrint(cond ? "  PASS  %s\n" : "  FAIL  %s\n", name);
    if (cond)
        g_pass++;
    else
        g_fail++;
}

/* Hands a pointer to code the compiler cannot see through, so it may not
   assume anything about an allocation or remove it. */
static void *volatile g_escape;
static void *escape(void *p)
{
    g_escape = p;
    return g_escape;
}

/* Far more than the console's memory: allocating it always fails. */
static const size_t kHuge = 0x40000000;

static int g_constructed = 0;

struct Small {
    int value;
    Small() : value(42) {}
};

struct Huge {
    char bytes[kHuge];
    Huge() { g_constructed++; bytes[0] = 1; }
};

struct alignas(64) Aligned {
    char bytes[64];
    Aligned() { bytes[0] = 1; }
};

struct alignas(64) HugeAligned {
    char bytes[kHuge];
    HugeAligned() { g_constructed++; bytes[0] = 1; }
};

static void section_success()
{
    Small *s = (Small *)escape(new Small);
    check(s != NULL && s->value == 42, "new of a small object succeeds and runs its constructor");
    delete s;

    int *a = (int *)escape(new int[1000]);
    check(a != NULL, "new[] of a small array succeeds");
    if (a != NULL) {
        a[0] = 1;
        a[999] = 2;
        check(a[0] + a[999] == 3, "the array is usable");
    }
    delete[] a;

    Aligned *al = (Aligned *)escape(new Aligned);
    check(al != NULL && ((uintptr_t)al & 63) == 0, "aligned new returns 64-byte aligned memory");
    delete al;

    std::vector<int> v;
    for (int i = 0; i < 1000; i++)
        v.push_back(i);
    long sum = 0;
    for (int x : v)
        sum += x;
    check(v.size() == 1000 && sum == 499500, "std::vector grows through operator new");
}

static void section_failure()
{
    g_constructed = 0;

    Huge *h = (Huge *)escape(new Huge);
    check(h == NULL, "a failed new returns NULL");
    check(g_constructed == 0, "the constructor does not run when new returns NULL");

    char *c = (char *)escape(new char[kHuge]);
    check(c == NULL, "a failed new[] returns NULL");

    Huge *n = (Huge *)escape(new (std::nothrow) Huge);
    check(n == NULL, "a failed new (std::nothrow) returns NULL");

    HugeAligned *ha = (HugeAligned *)escape(new HugeAligned);
    check(ha == NULL, "a failed aligned new returns NULL");
    check(g_constructed == 0, "no constructor ran for any failed new");

    void *raw = escape(::operator new(kHuge));
    check(raw == NULL, "operator new(size) called directly returns NULL");

    Small *s = (Small *)escape(new Small);
    check(s != NULL && s->value == 42, "new still succeeds after failed allocations");
    delete s;
}

static int g_handler_calls = 0;

/* Gives up on its second call: removing itself makes new return NULL. */
static void handler_gives_up()
{
    if (++g_handler_calls == 2)
        std::set_new_handler(nullptr);
}

static void section_new_handler()
{
    std::set_new_handler(handler_gives_up);
    Huge *h = (Huge *)escape(new Huge);
    check(g_handler_calls == 2, "a failed new runs the new handler until it is removed");
    check(h == NULL, "new returns NULL once there is no new handler");
    check(std::get_new_handler() == nullptr, "the handler removed itself");
}

int main()
{
    DbgPrint("========== RXDK nothrow operator new test ==========\n");

    DbgPrint("-- allocations that succeed --\n");
    section_success();
    DbgPrint("-- allocations that fail --\n");
    section_failure();
    DbgPrint("-- new handler --\n");
    section_new_handler();

    DbgPrint("========== RESULT  pass=%d fail=%d ==========\n", g_pass, g_fail);

    /* Repeat the total so a debugger or listener that attaches late still sees it. */
    for (;;) {
        struct timespec d = {5, 0};
        nanosleep(&d, NULL);
        DbgPrint("RESULT  pass=%d fail=%d\n", g_pass, g_fail);
    }
    return 0;
}
