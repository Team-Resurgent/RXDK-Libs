/*
 * Written 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef _XN_MD5_H_
#define _XN_MD5_H_

typedef struct _XnMd5Ctx
{
    DWORD       adwState[4];
    ULONGLONG   cbTotal;
    BYTE        abBuf[64];
} XnMd5Ctx;

void XnMd5Init(XnMd5Ctx * pctx);
void XnMd5Update(XnMd5Ctx * pctx, const BYTE * pb, UINT cb);
void XnMd5Final(XnMd5Ctx * pctx, BYTE * pbDigest);

#endif
