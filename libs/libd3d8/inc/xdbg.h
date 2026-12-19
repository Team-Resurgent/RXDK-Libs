/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

/*
 * Internal debug header for Xbox OS and library components: ASSERT and related
 * debug-build macros.
 */

#ifndef _XDBG_H
#define _XDBG_H

#ifndef ASSERT
#if DBG
    #define ASSERT( exp ) \
        if (!(exp)) \
            RtlAssert( #exp, __FILE__, __LINE__, NULL )
#else
    #define ASSERT( exp )
#endif // DBG
#endif // ! ASSERT

#ifndef ASSERTMSG
#if DBG
    #define ASSERTMSG( msg, exp ) \
        if (!(exp)) \
            RtlAssert( #exp, __FILE__, __LINE__, msg )
#else
    #define ASSERTMSG( msg, exp )
#endif // DBG
#endif // ! ASSERTMSG


#define XDBG_ERROR   1
#define XDBG_WARNING 2
#define XDBG_TRACE   3
#define XDBG_ENTRY   4
#define XDBG_EXIT    5

#ifndef XDBG_COMPILE_LEVEL
#define XDBG_COMPILE_LEVEL XDBG_WARNING
#endif // ! XDBG_COMPILE_LEVEL

#ifndef XDBGPRINT
#if DBG
#define XDBGPRINT XDebugPrint
#else
#define XDBGPRINT 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGPRINT

#ifndef XDBGERR
#if DBG && (XDBG_COMPILE_LEVEL >= XDBG_ERROR)
#define XDBGERR XDebugError
#else
#define XDBGERR 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGERR

#ifndef XDBGWRN
#if DBG && (XDBG_COMPILE_LEVEL >= XDBG_WARNING)
#define XDBGWRN XDebugWarning
#else
#define XDBGWRN 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGWRN

#ifndef XDBGTRC
#if DBG && (XDBG_COMPILE_LEVEL >= XDBG_TRACE)
#define XDBGTRC XDebugTrace
#else
#define XDBGTRC 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGTRC

#ifndef XDBGENT
#if DBG && (XDBG_COMPILE_LEVEL >= XDBG_ENTRY)
#define XDBGENT XDebugEntry
#else
#define XDBGENT 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGENT

#ifndef XDBGEXT
#if DBG && (XDBG_COMPILE_LEVEL >= XDBG_EXIT)
#define XDBGEXT XDebugExit
#else
#define XDBGEXT 1 ? (void)0 : (void)
#endif // DBG
#endif // ! XDBGEXT

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _NTSYSTEM_
#define XKERNELAPI
#else
#define XKERNELAPI     DECLSPEC_IMPORT
#endif // _NTSYSTEM_

#if (_MSC_VER >= 800) || defined(_STDCALL_SUPPORTED)
#define XDBGAPI      __stdcall
#define XDBGAPIV     __cdecl
#else
#define XDBGAPI
#define XDBGAPIV
#endif

XKERNELAPI
VOID
XDBGAPI
RtlAssert(
    PVOID FailedAssertion,
    PVOID FileName,
    ULONG LineNumber,
    PCHAR Message
    );

/* RXDK: libd3d8 links xboxkrnl.lib, which already declares DbgPrint
   (shared/include/xboxkrnl/api/dbg.h). Skip xdbg's conflicting redeclaration. */
#ifndef RXDK_D3D8_LINK
ULONG
_cdecl
DbgPrint(
    PCH Format,
    ...
    );
#endif

#if DBG
VOID
XDBGAPI
vXDebugPrint(
    ULONG Level,
    PCHAR Module,
    PCHAR Format,
    va_list arglist
    );

VOID
XDBGAPIV
XDebugPrint(
    ULONG Level,
    PCHAR Module,
    PCHAR Format,
    ...
    );

VOID
XDBGAPIV
XDebugError(
    PCHAR Module,
    PCHAR Format,
    ...
    );

VOID
XDBGAPIV
XDebugWarning(
    PCHAR Module,
    PCHAR Format,
    ...
    );

VOID
XDBGAPIV
XDebugTrace(
    PCHAR Module,
    PCHAR Format,
    ...
    );

VOID
XDBGAPIV
XDebugEntry(
    PCHAR Module,
    PCHAR Format,
    ...
    );

VOID
XDBGAPIV
XDebugExit(
    PCHAR Module,
    PCHAR Format,
    ...
    );
#endif // DBG

#ifdef __cplusplus
}   // extern "C"
#endif

#endif // _XDBG_H
