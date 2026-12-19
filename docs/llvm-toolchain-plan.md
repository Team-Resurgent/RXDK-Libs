# RXDK-Libs on the Team-Resurgent LLVM toolchain

Status: **done.** RXDK-Libs builds with the Team-Resurgent LLVM toolchain (clang + llvm-lib + lld), driven
by the RXDK-Tools engine's `build-sdk` from the `build/sdk/*.json` manifests (see `scripts/compile.ps1`).
The earlier migration plan, with its parity measurements, is in this file's git history.

What the move to LLVM changed in this repo:

- **Self-contained headers.** The previous toolchain supplied some Windows/MinGW headers implicitly.
  The ones RXDK actually uses are now vendored (`shared/include/`: `cguid.h`, `initguid.h`, `regstr.h`,
  `share.h`, `windowsx.h`; `libs/libxapi/usb/inc/usb100.h`). Do not rely on a host or toolchain header
  being present.
- **compiler-rt builtins.** A plain clang `-nostdlib` link provides no compiler-rt, so
  `tools/build-rt-builtins.ps1` builds the needed builtins (64-bit integer helpers, `__chkstk_ms`,
  `_alloca`/`__chkstk`) from the vendored compiler-rt source into an archive that titles link.
- **`operator new` / `operator delete`.** clang 23 does not emit libc++abi's base overloads on this
  freestanding target, so `libs/libcpp/operator_new_delete.cpp` provides them as strong, malloc/free-backed
  definitions.
- **libcompat.** Still force-linked whole-archive and ordered before libc (see the link-order comment in
  RXDK-Tools `XboxRecipe.cs`); the LLVM builtins archive defines none of its symbols.
- **PIII safety.** `tools/isa-scan.py` checks the built libraries for instructions newer than a Pentium III
  (SSE2, `popcnt`, ...).
