/*
 * Written 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * XNet stack -- MD5 message digest (RFC 1321), used by the PPPoE CHAP authentication.
 * The 5849 xnet library carries its own copy (md5.obj); this is a straightforward
 * implementation of the published algorithm.
 */

#include "xnp.h"
#include "xnver.h"

#ifdef XNET_FEATURE_IPCFG

#include "md5.h"

#define MD5_ROL(x, n)   (((x) << (n)) | ((x) >> (32 - (n))))

static const DWORD s_adwK[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
};

static const BYTE s_abS[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};

static void XnMd5Block(DWORD * pdwState, const BYTE * pb)
{
    DWORD adw[16];

    for (UINT i = 0; i < 16; ++i)
    {
        adw[i] = (DWORD)pb[i * 4] | ((DWORD)pb[i * 4 + 1] << 8) | ((DWORD)pb[i * 4 + 2] << 16) | ((DWORD)pb[i * 4 + 3] << 24);
    }

    DWORD a = pdwState[0], b = pdwState[1], c = pdwState[2], d = pdwState[3];

    for (UINT i = 0; i < 64; ++i)
    {
        DWORD f;
        UINT  g;

        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }

        DWORD t = d;
        d = c;
        c = b;
        b = b + MD5_ROL(a + f + s_adwK[i] + adw[g], s_abS[i]);
        a = t;
    }

    pdwState[0] += a;
    pdwState[1] += b;
    pdwState[2] += c;
    pdwState[3] += d;
}

void XnMd5Init(XnMd5Ctx * pctx)
{
    pctx->adwState[0] = 0x67452301;
    pctx->adwState[1] = 0xefcdab89;
    pctx->adwState[2] = 0x98badcfe;
    pctx->adwState[3] = 0x10325476;
    pctx->cbTotal = 0;
}

void XnMd5Update(XnMd5Ctx * pctx, const BYTE * pb, UINT cb)
{
    UINT cbHave = (UINT)(pctx->cbTotal & 63);

    pctx->cbTotal += cb;

    if (cbHave != 0)
    {
        UINT cbFill = 64 - cbHave;

        if (cb < cbFill)
        {
            memcpy(pctx->abBuf + cbHave, pb, cb);
            return;
        }

        memcpy(pctx->abBuf + cbHave, pb, cbFill);
        XnMd5Block(pctx->adwState, pctx->abBuf);
        pb += cbFill;
        cb -= cbFill;
    }

    for (; cb >= 64; pb += 64, cb -= 64)
    {
        XnMd5Block(pctx->adwState, pb);
    }

    if (cb != 0)
    {
        memcpy(pctx->abBuf, pb, cb);
    }
}

void XnMd5Final(XnMd5Ctx * pctx, BYTE * pbDigest)
{
    UINT      cbHave = (UINT)(pctx->cbTotal & 63);
    ULONGLONG cbits  = pctx->cbTotal * 8;

    pctx->abBuf[cbHave++] = 0x80;

    if (cbHave > 56)
    {
        memset(pctx->abBuf + cbHave, 0, 64 - cbHave);
        XnMd5Block(pctx->adwState, pctx->abBuf);
        cbHave = 0;
    }

    memset(pctx->abBuf + cbHave, 0, 56 - cbHave);

    for (UINT i = 0; i < 8; ++i)
    {
        pctx->abBuf[56 + i] = (BYTE)(cbits >> (8 * i));
    }

    XnMd5Block(pctx->adwState, pctx->abBuf);

    for (UINT i = 0; i < 16; ++i)
    {
        pbDigest[i] = (BYTE)(pctx->adwState[i / 4] >> (8 * (i & 3)));
    }
}

#endif // XNET_FEATURE_IPCFG
