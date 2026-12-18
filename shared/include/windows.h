/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

#pragma once
/*
 * RXDK compatibility umbrella.
 *
 * The Xbox XDK's canonical umbrella header is <xtl.h>, but a lot of legacy / ported code
 * (and the SDK's own winsockx.h) does `#include <windows.h>`. Without this shim that
 * include would not resolve: RXDK compiles -nostdinc with no host Windows/MinGW headers
 * (and the full Win32 <windows.h>, with wingdi/winuser, does not apply to the Xbox).
 *
 * Map <windows.h> onto <xtl.h> and define the classic Platform SDK include guard
 * (_INC_WINDOWS) so headers guarded on it (winsockx.h) see it as already satisfied.
 */
#ifndef _INC_WINDOWS
#define _INC_WINDOWS
#include <xtl.h>
#endif /* _INC_WINDOWS */
