/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

/*
 * Minimal C runtime helpers for the freestanding synthesizer build - a debug
 * _assert stub and optional intrinsic replacements (memcmp and friends) that
 * stand in when the platform CRT is unavailable.
 */

#ifdef XBOX
#include <xtl.h>
#else
#include <windows.h>
#endif // XBOX

#include <stdio.h>

#ifdef _DEBUG
void __cdecl _assert ( void *expr, void *filename, unsigned lineno )
{
    DebugBreak();
}
#endif
#ifdef _DEBUG
#endif
void __cdecl _purecall(
        void
        )
{
}

static long holdrand = 1L;

void __cdecl srand (
        unsigned int seed
        )
{
        holdrand = (long)seed;
}

int __cdecl rand (
        void
        )
{
        return(((holdrand = holdrand * 214013L + 2531011L) >> 16) & 0x7fff);
}


