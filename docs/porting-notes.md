# Porting notes — RXDK-Libs greenfield runtime

RXDK-LibsOld is a **reference** for behavior (startup order, printf path, kernel exports). Do not copy MSVC CRT, XDK headers, or shim layers.

## Architecture

```
picolibc (C) + minimal libm
        +
libs/libc/xbox/* (HAL, crt0, kernel, stubs)
        = libc.lib

LLVM libc++ + libcxxabi (freestanding, picolibc locale backend)
        = libcpp.lib
```

| Layer | Location |
|-------|----------|
| First-party Xbox glue | `libs/libc/xbox/`, `libs/libc/c23/` |
| Third-party C | `vendor/picolibc/` |
| Third-party C++ | `vendor/llvm-project/libcxx`, `libcxxabi` |
| Public headers | staged to `build-out/include/` |
| Kernel import lib | `prebuilt/xboxkrnl.lib` (only prebuilt) |
| Kernel headers | `shared/include/xboxkrnl/` — umbrella `xboxkrnl.h`, base `xboxdef.h`, `types/*.h`, `api/*.h`, optional `winnt/{pe,xbe}.h` |

## Symbol / ABI notes (x86-windows-gnu)

- C functions must **not** use a leading underscore in source when targeting the PE ABI layer (e.g. implement `write`, not `_write`; `write` links as `_write`).
- Asm `crt0.S` defines `_start`; link with `-e start` (not `-e _start`).
- Global `operator new`: `libcpp.lib`'s throws `std::bad_alloc`; `libcppnothrow.lib` holds the XDK's, which runs the new handler and then returns NULL. The RXDK toolset links `libcppnothrow` ahead of `libcpp` for titles built without C++ exceptions and compiles their C++ with `-fcheck-new`. Every SDK C++ library except `libcpp` itself is built `-fcheck-new` too, so the XDK code's NULL checks after `new` are kept (clang otherwise assumes `new` never returns NULL and removes them).
- NULL `this`: XDK code built with MSVC may call a member function through a NULL pointer and test `this == NULL` inside it. clang assumes `this` is never NULL and removes such tests. The DirectMusic list classes (`AList`, `TList` x3, `CList`) did this for an empty list (`m_pHead->Cat(pItem)` with a NULL head), so every DirectMusic title that loaded a chord or style crashed. The list classes now check for an empty head themselves. To find more, compile with `-Wtautological-undefined-compare -Wundefined-bool-conversion`.
- C++ exception tables and `--gc-sections`: lld keeps a plain `.eh_frame` whole without following its relocations, and keeps any defined `__gxx_personality_v0`, so every title that loaded a libc++abi object with a `catch` linked the exception runtime (personality, `__cxa_begin_catch`, `std::terminate`, libunwind). `scripts/CoffSectionSplit.cs` now gives every FDE of a function in a COMDAT section its own `.eh_frame` section (a copy of its CIE, then the FDE), an associative COMDAT of the function, so a GC link keeps exactly the FDEs of the functions it keeps, and the personality only for live functions with landing pads. Each moved FDE takes its LSDA along: its piece of `.gcc_except_table` becomes a section of its own, tied to the same function, so the call-site and type tables (and the typeinfo they name) of dropped functions go too. For that the SDK objects call libc++abi's routine `__rxdk_gxx_personality_v0`; `libs/libcpp/gxx_personality.S` makes `__gxx_personality_v0` an alias of it for title objects built with exceptions. libunwind is built `-D_LIBUNWIND_HIDE_SYMBOLS` (otherwise its `_Unwind_*` API is `dllexport`: an export table in every title, and GC roots), and `verbose_abort.cpp` without exceptions (its `noexcept` terminate landing pad brought the runtime into every title using a container). A title linked `--gc-sections` without exceptions now links none of the runtime. RXDK Tools link release configurations `--gc-sections` by default, as the XDK used `/OPT:REF`, and Debug without it (`"gcSections"`, `RXDK_GC_SECTIONS` or the MSBuild `GcSections` property set it either way); without it nothing is dropped, and each library FDE carries its own CIE (about 24 bytes each).
- Zig/lld emits Windows subsystem 3 (CONSOLE); no PE pre-patch is needed — `imagebld` (RXDK-Tools) coerces the subsystem to **14** (`IMAGE_SUBSYSTEM_XBOX`) and resolves the real TLS directory itself when building the XBE.
- `.bss` is merged into `.data` by lld (`VirtualSize > SizeOfRawData`). `imagebld` (RXDK-Tools, build-78+) zero-fills the emitted `.data` so `SizeOfRawData == VirtualSize` in the XBE and the loader copies the zeroed tail — uninitialized globals boot as zero with no runtime fixup. (Historically a per-title `image_init.c` two-pass zeroed this range at startup; removed once the imagebld fix was HW-verified.)
- lld on PE does not honour picolibc `__weak_reference` for `stdin`/`stdout`/`stderr`. Vendor `posixiob_*.c` is excluded; `libs/libc/xbox/posix_stdio_streams.c` defines strong `FILE *const stdin/stdout/stderr` alongside `__posix_*`.
- `___main` comes from C `__main` in `libs/libc/xbox/startup.c`; it walks MinGW/lld `__CTOR_LIST__` so libc++ global ctors (including `std::cout` init) run before C++ `main` body executes.
- `prebuilt/xboxkrnl.lib` with **no** `--whole-archive` (duplicate import descriptors break the kit loader). `DbgPrint` is import ordinal **8** per OpenXDK `xboxkrnl.exe.def`.

## libc++ freestanding profile

Generated site config: `build/generated/libcxx/__config_site`

- Single-threaded: `_LIBCPP_HAS_NO_THREADS`, `_LIBCXXABI_HAS_NO_THREADS`
- picolibc locale backend: `_LIBCPP_LIBC_NEWLIB`, `-U_WIN32`, `-U__MINGW32__` when compiling libc++
- Prerequisite header: `build/generated/libcxx/picolibc_prereq.h` (`_POSIX_C_SOURCE`, `_GNU_SOURCE` for `strtod_l`, etc.)
- Exceptions disabled for now (`_LIBCPP_HAS_NO_EXCEPTIONS`, `cxa_noexception.cpp`); libunwind bring-up tracked separately

## picolibc profile

Generated config: `build/generated/picolibc.h`

- Tiny stdio, single-thread, global errno
- POSIX locale API enabled (`__HAVE_POSIX_LOCALE_API`)
- Excludes: x86 asm fragments, TLS/interrupt, duplicate `posix_locale.c`, heavy libm paths (selective `libm/common` + `libm/ld` instead)

## Linking samples

Internal smokes link picolibc + xbox + (optional) libcxx **objects** via `@build-out/link/<sample>.rsp` plus `prebuilt/xboxkrnl.lib` and `prebuilt/xboxkrnl_xbld.obj` (`.XBLD` / kernel lib version). Do **not** use `--whole-archive` on `xboxkrnl.lib` — it duplicates import descriptors and breaks kit load.

External titles just link the shipped `.lib` files — the two title-link objects are baked into the archives so no loose objects are needed:
- `xboxkrnl_xbld.obj` (`.XBLD` / `_XboxKrnlBuildNumber`) is packed into **libc.lib**; `libs/libc/xbox/startup.c` holds a genuine reference to `XboxKrnlBuildNumber` so the always-linked startup pulls the member (a `#pragma comment(linker,"/include:")` directive does **not** work for archive pull on the x86-windows-gnu toolchain).
- `xapi_start.obj` (`XapiTitleStartup`, title-compiled) is packed into **libxapi.lib**; any title that links libxapi resolves the entry from the archive via `-e XapiTitleStartup`.

## Intentional divergences from RXDK-LibsOld

| RXDK-LibsOld | RXDK-Libs |
|-----------|--------------|
| `libcmt.lib` / MSVC STL | `libc.lib` / `libcpp.lib` |
| `mainCRTStartup`, XAPILIB | `_start` + direct kernel import |
| MSBuild / `cl.exe` | the RXDK engine (clang/lld) |
| Full libm / EH / threads | Minimal libm; no EH yet; single-thread |

## Kit validation

See [kit-runbook.md](kit-runbook.md).
