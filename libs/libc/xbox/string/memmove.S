/*
 * Team Resurgent 2026.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* picolibc's memmove goes a byte at a time when it is built for size, as libc is. This is its full version, a dword at
 * a time: integer registers only, so it is as safe in DPCs and interrupt service routines. */
#undef __OPTIMIZE_SIZE__
#include "../../../../vendor/picolibc/libc/machine/x86/memmove.S"
