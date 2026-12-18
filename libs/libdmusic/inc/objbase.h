/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

#ifndef _RXDK_DMUSIC_OBJBASE_H_
#define _RXDK_DMUSIC_OBJBASE_H_
/*
 * objbase.h shim for the Xbox DirectMusic port. The DirectMusic sources
 * `#include <objbase.h>` for the base OLE/COM surface (IUnknown/IClassFactory/
 * IStream/IPersistStream + the HRESULT/GUID/STDMETHOD machinery). On Xbox that
 * surface is xobjbase.h, which site/bridge_dmusic.h already force-includes; this
 * shim supplies <objbase.h> (the build is -nostdinc, so there is no host copy,
 * and the Win32 one's rpc.h chain does not apply here) so the include resolves to
 * the Xbox COM headers instead. COM_NO_WINDOWS_H is set by the callers.
 */
#include <xobjbase.h>

/* CoTaskMem* / apartment helpers the loader + scripting reference. The Xbox
   retail exports live in libxapi/libkernel; declare the prototypes the callers
   need (extern-C, __stdcall) so they resolve at title link. */
#ifdef __cplusplus
extern "C" {
#endif
#ifndef _RXDK_DMUSIC_COTASKMEM_
#define _RXDK_DMUSIC_COTASKMEM_
void   __stdcall CoTaskMemFree(void *pv);
void * __stdcall CoTaskMemAlloc(unsigned long cb);
void * __stdcall CoTaskMemRealloc(void *pv, unsigned long cb);
#endif
#ifdef __cplusplus
}
#endif

#endif /* _RXDK_DMUSIC_OBJBASE_H_ */
