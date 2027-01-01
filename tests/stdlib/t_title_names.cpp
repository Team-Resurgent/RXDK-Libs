/*
 * 2026 - Team Resurgent
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Part of RXDK - see LICENSE.md for the full GNU GPL v3.
 */

// Microsoft names a title gets from <xtl.h> alone. Titles compile C++ with _WIN32
// undefined, so a declaration that picolibc makes only under _WIN32 never reaches
// them: v1.3.28 first shipped without _wtol for that reason.
#include <xtl.h>
#include "rxdk_test.h"

int main(void)
{
    wchar_t text[32];
    CHECK(_wtol(L" -42x") == -42, "_wtol is declared and reads a long");
    CHECK(wcscmp(_i64tow(-5000000000LL, text, 10), L"-5000000000") == 0,
          "_i64tow is declared and writes 64 bits");
    CHECK_DONE("title_names");
    return 0;
}
