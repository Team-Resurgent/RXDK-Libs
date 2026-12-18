/*
 * Copyright (c) 2026 Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * XDK-style global operator new/delete for titles built without C++ exceptions
 * (libcppnothrow[d].lib).
 *
 * libcpp's operator new reports failure by throwing std::bad_alloc, so every
 * title that calls new links __cxa_throw, the personality routine and all of
 * libunwind -- even one built -fno-exceptions, where nothing can catch it and
 * the throw only ends in std::terminate. The XDK's operator new did what
 * MSVC's did without exceptions: run the new handler while malloc fails, and
 * return NULL when there is none. This lib is that operator new.
 *
 * The RXDK toolset links it, ahead of libcpp, only when no C++ source of the
 * title is compiled with exceptions, and compiles those sources -fcheck-new:
 * without that flag clang assumes a plain new never returns NULL, drops the
 * title's own NULL checks and runs the constructor on NULL. A title with
 * exceptions on never sees this lib and keeps the throwing operator new.
 *
 * Every operator new/delete libcpp defines is defined here, plus the
 * MSVC-mangled names libs/libcpp/operator_new_delete.cpp provides for
 * cl.exe-built code, so the linker takes none of libcpp's: each pair below
 * allocates and frees with the same allocator. Aligned forms use aligned_alloc
 * and free, as libcpp's do on this target.
 */
#include <new>
#include <cstddef>
#include <cstdlib>

// The new handler std::set_new_handler stores (libc++abi's
// cxa_default_handlers.cpp). Referenced weakly, rather than through
// std::get_new_handler: the objects that hold those two keep std::terminate,
// the personality routine and libunwind alive through their .eh_frame, which is
// the code this lib exists to leave out. A title that calls
// std::set_new_handler links the variable and its handler runs as usual; in one
// that never does, the handler is always null, and so is this address.
extern "C" __attribute__((weak)) void (*__cxa_new_handler)();

namespace {

std::new_handler rxdk_get_new_handler() noexcept {
    if (&__cxa_new_handler == nullptr)
        return nullptr;
    return __atomic_load_n(&__cxa_new_handler, __ATOMIC_ACQUIRE);
}

// Out of memory: run the new handler until the allocation succeeds, or return
// NULL when there is none. Kept out of line so a successful new is malloc and
// a test, as in libcpp.
__attribute__((noinline, cold)) void *rxdk_new_retry(std::size_t size) noexcept {
    for (;;) {
        std::new_handler handler = rxdk_get_new_handler();
        if (handler == nullptr)
            return nullptr;
        handler();
        if (void *p = std::malloc(size))
            return p;
    }
}

__attribute__((noinline, cold)) void *rxdk_new_aligned_retry(std::size_t align, std::size_t size) noexcept {
    for (;;) {
        std::new_handler handler = rxdk_get_new_handler();
        if (handler == nullptr)
            return nullptr;
        handler();
        if (void *p = std::aligned_alloc(align, size))
            return p;
    }
}

inline void *rxdk_new(std::size_t size) noexcept {
    if (size == 0)
        size = 1;
    if (void *p = std::malloc(size))
        return p;
    return rxdk_new_retry(size);
}

inline void *rxdk_new_aligned(std::size_t size, std::align_val_t alignment) noexcept {
    if (size == 0)
        size = 1;
    std::size_t align = static_cast<std::size_t>(alignment);
    if (align < sizeof(void *))
        align = sizeof(void *);
    // aligned_alloc wants a multiple of the alignment; a size that wraps
    // around stays as it is, so the allocation fails instead.
    std::size_t rounded = (size + align - 1) & ~(align - 1);
    if (rounded < size)
        rounded = size;
    if (void *p = std::aligned_alloc(align, rounded))
        return p;
    return rxdk_new_aligned_retry(align, rounded);
}

} // namespace

// Weak, as libc++abi's are: a title that replaces some of these keeps its own,
// and pulling this object for the rest never clashes with them.
#define RXDK_WEAK __attribute__((weak))

RXDK_WEAK void *operator new(std::size_t size) { return rxdk_new(size); }
RXDK_WEAK void *operator new[](std::size_t size) { return rxdk_new(size); }
RXDK_WEAK void *operator new(std::size_t size, const std::nothrow_t &) noexcept { return rxdk_new(size); }
RXDK_WEAK void *operator new[](std::size_t size, const std::nothrow_t &) noexcept { return rxdk_new(size); }

RXDK_WEAK void operator delete(void *ptr) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete(void *ptr, std::size_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr, std::size_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete(void *ptr, const std::nothrow_t &) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr, const std::nothrow_t &) noexcept { std::free(ptr); }

RXDK_WEAK void *operator new(std::size_t size, std::align_val_t alignment) { return rxdk_new_aligned(size, alignment); }
RXDK_WEAK void *operator new[](std::size_t size, std::align_val_t alignment) { return rxdk_new_aligned(size, alignment); }
RXDK_WEAK void *operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    return rxdk_new_aligned(size, alignment);
}
RXDK_WEAK void *operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    return rxdk_new_aligned(size, alignment);
}

RXDK_WEAK void operator delete(void *ptr, std::align_val_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr, std::align_val_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete(void *ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete(void *ptr, std::align_val_t, const std::nothrow_t &) noexcept { std::free(ptr); }
RXDK_WEAK void operator delete[](void *ptr, std::align_val_t, const std::nothrow_t &) noexcept { std::free(ptr); }

// MSVC-mangled names, as in operator_new_delete.cpp (name aliasing only).
extern "C++" {
void *rxdk_msvc_new(std::size_t n) asm("??2@YAPAXI@Z");
RXDK_WEAK void *rxdk_msvc_new(std::size_t n) { return rxdk_new(n); }

void *rxdk_msvc_new_nothrow(std::size_t n, const void *) asm("??2@YAPAXIABUnothrow_t@std@@@Z");
RXDK_WEAK void *rxdk_msvc_new_nothrow(std::size_t n, const void *) { return rxdk_new(n); }

void *rxdk_msvc_newa(std::size_t n) asm("??_U@YAPAXI@Z");
RXDK_WEAK void *rxdk_msvc_newa(std::size_t n) { return rxdk_new(n); }

void rxdk_msvc_del(void *p) noexcept asm("??3@YAXPAX@Z");
RXDK_WEAK void rxdk_msvc_del(void *p) noexcept { std::free(p); }

void rxdk_msvc_dela(void *p) noexcept asm("??_V@YAXPAX@Z");
RXDK_WEAK void rxdk_msvc_dela(void *p) noexcept { std::free(p); }
}
