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
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

// Compiles only if each of these is declared. The list is picolibc's.
static const void *const kNames[] = {
#ifndef _isctype
    (const void *)&_isctype,
#endif
#ifndef is_wctype
    (const void *)&is_wctype,
#endif
#ifndef _errno
    (const void *)&_errno,
#endif
#ifndef _fdopen
    (const void *)&_fdopen,
#endif
#ifndef _fsopen
    (const void *)&_fsopen,
#endif
#ifndef _wfopen
    (const void *)&_wfopen,
#endif
#ifndef _wfsopen
    (const void *)&_wfsopen,
#endif
#ifndef _wfopen_s
    (const void *)&_wfopen_s,
#endif
#ifndef fopen_s
    (const void *)&fopen_s,
#endif
#ifndef _fseeki64
    (const void *)&_fseeki64,
#endif
#ifndef _scprintf
    (const void *)&_scprintf,
#endif
#ifndef _vscprintf
    (const void *)&_vscprintf,
#endif
#ifndef _snprintf
    (const void *)&_snprintf,
#endif
#ifndef _vsnprintf
    (const void *)&_vsnprintf,
#endif
#ifndef _vsnprintf_s
    (const void *)&_vsnprintf_s,
#endif
#ifndef _snwprintf
    (const void *)&_snwprintf,
#endif
#ifndef _vsnwprintf
    (const void *)&_vsnwprintf,
#endif
#ifndef _swprintf
    (const void *)&_swprintf,
#endif
#ifndef _vswprintf
    (const void *)&_vswprintf,
#endif
#ifndef _vswprintf_c_l
    (const void *)&_vswprintf_c_l,
#endif
#ifndef sscanf_s
    (const void *)&sscanf_s,
#endif
#ifndef swscanf_s
    (const void *)&swscanf_s,
#endif
#ifndef swprintf_s
    (const void *)&swprintf_s,
#endif
#ifndef vsprintf_s
    (const void *)&vsprintf_s,
#endif
#ifndef vswprintf_s
    (const void *)&vswprintf_s,
#endif
#ifndef _abs64
    (const void *)&_abs64,
#endif
#ifndef _atoi64
    (const void *)&_atoi64,
#endif
#ifndef _gcvt
    (const void *)&_gcvt,
#endif
#ifndef _i64toa
    (const void *)&_i64toa,
#endif
#ifndef _itoa
    (const void *)&_itoa,
#endif
#ifndef _itoa_s
    (const void *)&_itoa_s,
#endif
#ifndef _ltoa
    (const void *)&_ltoa,
#endif
#ifndef _ui64toa
    (const void *)&_ui64toa,
#endif
#ifndef _ui64toa_s
    (const void *)&_ui64toa_s,
#endif
#ifndef _ultoa
    (const void *)&_ultoa,
#endif
#ifndef _i64tow
    (const void *)&_i64tow,
#endif
#ifndef _itow_s
    (const void *)&_itow_s,
#endif
#ifndef _ltow
    (const void *)&_ltow,
#endif
#ifndef _ui64tow
    (const void *)&_ui64tow,
#endif
#ifndef _ultow
    (const void *)&_ultow,
#endif
#ifndef _ultow_s
    (const void *)&_ultow_s,
#endif
#ifndef _strtoi64
    (const void *)&_strtoi64,
#endif
#ifndef _strtoui64
    (const void *)&_strtoui64,
#endif
#ifndef _wcstoi64
    (const void *)&_wcstoi64,
#endif
#ifndef _wcstoui64
    (const void *)&_wcstoui64,
#endif
#ifndef _wtof
    (const void *)&_wtof,
#endif
#ifndef _wtoi
    (const void *)&_wtoi,
#endif
#ifndef _wtoi64
    (const void *)&_wtoi64,
#endif
#ifndef _wtol
    (const void *)&_wtol,
#endif
#ifndef qsort_s
    (const void *)&qsort_s,
#endif
#ifndef rand_s
    (const void *)&rand_s,
#endif
#ifndef _swab
    (const void *)&_swab,
#endif
#ifndef _mbstrlen
    (const void *)&_mbstrlen,
#endif
#ifndef _wsplitpath
    (const void *)&_wsplitpath,
#endif
#ifndef _aligned_malloc
    (const void *)&_aligned_malloc,
#endif
#ifndef _aligned_free
    (const void *)&_aligned_free,
#endif
#ifndef ltoa
    (const void *)&ltoa,
#endif
#ifndef ultoa
    (const void *)&ultoa,
#endif
#ifndef _stricmp
    (const void *)&_stricmp,
#endif
#ifndef _strnicmp
    (const void *)&_strnicmp,
#endif
#ifndef _strcmpi
    (const void *)&_strcmpi,
#endif
#ifndef _memicmp
    (const void *)&_memicmp,
#endif
#ifndef _strdup
    (const void *)&_strdup,
#endif
#ifndef strtok_s
    (const void *)&strtok_s,
#endif
#ifndef _wcsicmp
    (const void *)&_wcsicmp,
#endif
#ifndef _wcsnicmp
    (const void *)&_wcsnicmp,
#endif
#ifndef _wcslwr
    (const void *)&_wcslwr,
#endif
#ifndef _wcslwr_s
    (const void *)&_wcslwr_s,
#endif
#ifndef wcscat_s
    (const void *)&wcscat_s,
#endif
#ifndef wcscpy_s
    (const void *)&wcscpy_s,
#endif
#ifndef wcsncpy_s
    (const void *)&wcsncpy_s,
#endif
#ifndef wcstok_s
    (const void *)&wcstok_s,
#endif
#ifndef _wcstok
    (const void *)&_wcstok,
#endif
#ifndef stricmp
    (const void *)&stricmp,
#endif
#ifndef strnicmp
    (const void *)&strnicmp,
#endif
#ifndef strcmpi
    (const void *)&strcmpi,
#endif
#ifndef memicmp
    (const void *)&memicmp,
#endif
#ifndef wcsicmp
    (const void *)&wcsicmp,
#endif
#ifndef wcsnicmp
    (const void *)&wcsnicmp,
#endif
#ifndef wcslwr
    (const void *)&wcslwr,
#endif
#ifndef _time64
    (const void *)&_time64,
#endif
#ifndef _localtime64
    (const void *)&_localtime64,
#endif
#ifndef _gmtime64
    (const void *)&_gmtime64,
#endif
#ifndef _localtime64_s
    (const void *)&_localtime64_s,
#endif
#ifndef _strdate
    (const void *)&_strdate,
#endif
#ifndef _strtime
    (const void *)&_strtime,
#endif
};

int main(void)
{
    wchar_t text[32];
    CHECK(_wtol(L" -42x") == -42, "_wtol is declared and reads a long");
    CHECK(wcscmp(_i64tow(-5000000000LL, text, 10), L"-5000000000") == 0,
          "_i64tow is declared and writes 64 bits");
    int missing = 0;
    for (const void *name : kNames)
        missing += name == nullptr;
    CHECK(!missing, "Microsoft's CRT names are declared and linked");
    CHECK(_snwprintf(text, 32, L"%S %d", "ab", 7) == 4 && wcscmp(text, L"ab 7") == 0,
          "_snwprintf formats as Microsoft's does");
    CHECK_DONE("title_names");
    return 0;
}
