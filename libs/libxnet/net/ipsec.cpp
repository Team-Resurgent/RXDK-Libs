/*
 * Written 2026 - Team Resurgent, from analysis of the shipped Xbox debug monitor
 * (xbdm.dll 5849) networking stack.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Portions of the declarations this file depends on remain
 * Copyright (c) Microsoft Corporation - Xbox XDK (see xnp.h).
 */

/*
 * XNet stack -- 5849 secure-address registry (CSecReg state machine).
 *
 * Replaces the 4400-era SecReg* routines of ip.cpp when XNET_FEATURE_IPCFG is
 * defined: the 5849 CSecReg layout (240 bytes), the FREE/TERM/IDLE/ISENT/RSENT/
 * CHAL/IWAIT/READY/CUSER state numbering, terminate-and-recycle allocation and
 * the probe/timeout logic.
 */

#include "xnp.h"

#ifdef XNET_FEATURE_IPCFG

ExternTag(secStat);

// ---------------------------------------------------------------------------------------
// State names
// ---------------------------------------------------------------------------------------

char * XnSecRegStateStr(BYTE bState)
{
    switch (bState)
    {
        case SR_STATE_FREE:      return(" FREE");
        case SR_STATE_TERM:      return(" TERM");
        case SR_STATE_IDLE:      return(" IDLE");
        case SR_STATE_INITSENT:  return(" ISENT");
        case SR_STATE_RESPSENT:  return(" RSENT");
        case SR_STATE_CHALLENGE: return(" CHAL");
        case SR_STATE_INITWAIT:  return(" IWAIT");
        case SR_STATE_READY:     return(" READY");
        case SR_STATE_CUSER:     return(" CUSER");
    }

    return(" ?");
}

#ifdef XNET_FEATURE_TRACE

// The argument order of the two longer formats was inferred from the 5849 format strings.
char * CXnIp::CSecReg::Str()
{
    #define SECREG_STR_BUFFS    16
    #define SECREG_BUF_SIZE     0x40
    static char g_chBufSecReg[SECREG_STR_BUFFS * SECREG_BUF_SIZE];
    static LONG g_lBufIndexSecReg = 0;

    LONG  lIndex = g_lBufIndexSecReg + 1;
    char * pch   = &g_chBufSecReg[(lIndex % SECREG_STR_BUFFS) * SECREG_BUF_SIZE];

    const char * pchType = (_wFlags & SRF_ONLINEPEER)   ? "XB" :
                           (_wFlags & SRF_ONLINESERVER) ? "SG" :
                           (_wFlags & SRF_TC)           ? "TC" :
                           (_wFlags & SRF_TS)           ? "TS" : "??";

    g_lBufIndexSecReg = lIndex;

    if (_bState == SR_STATE_FREE)
    {
        _snprintf(pch, SECREG_BUF_SIZE - 1, "[SecReg Free]");
    }
    else if (!(_wFlags & SRF_SYSTEMLINK))
    {
        _snprintf(pch, SECREG_BUF_SIZE - 1, "[%s <%s %s> %s:%d%s]",
                  pchType, CIpAddr(_dwSpiRecv).Str(), CIpAddr(_dwSpiXmit).Str(),
                  _ipaDst.Str(), NTOHS(_ipportDst), XnSecRegStateStr(_bState));
    }
    else
    {
        _snprintf(pch, SECREG_BUF_SIZE - 1, "[SL <%s %s> %s%s]",
                  CIpAddr(_dwSpiRecv).Str(), CIpAddr(_dwSpiXmit).Str(),
                  _ipaDst.Str(), XnSecRegStateStr(_bState));
    }

    return(pch);
}

#else

char * CXnIp::CSecReg::Str()
{
    return("");
}

#endif

// ---------------------------------------------------------------------------------------
// Lookup / allocation
// ---------------------------------------------------------------------------------------

CXnIp::CSecReg * CXnIp::SecRegLookup(const XNADDR * pxna, const XNKID * pxnkid)
{
    ICHECK(IP, UDPC|SDPC);

    CSecReg *   pSecReg = _pSecReg;
    UINT        cSecReg = cfgSecRegMax;

    for (; cSecReg > 0; ++pSecReg, --cSecReg)
    {
        if (pSecReg->IsFree() || pSecReg->TestFlags(SRF_ONLINESERVER))
            continue;

        if (memcmp(pSecReg->_xnaddr.abEnet, pxna->abEnet, sizeof(CEnetAddr)) != 0)
            continue;

        if (memcmp(&pSecReg->_pKeyReg->_xnkid, pxnkid, sizeof(XNKID)) != 0)
            continue;

        return(pSecReg);
    }

    return(NULL);
}

CXnIp::CSecReg * CXnIp::SecRegLookup(DWORD dwSpiRecv)
{
    ICHECK(IP, UDPC|SDPC);

    CSecReg * pSecReg = NULL;

    if (_pSecReg && CIpAddr(dwSpiRecv).IsSecure())
    {
        UINT uiSlot = CIpAddr(dwSpiRecv).SecureSlot();

        if (uiSlot < cfgSecRegMax)
        {
            pSecReg = &_pSecReg[uiSlot];

            if (pSecReg->_dwSpiRecv != dwSpiRecv)
            {
                pSecReg = NULL;
            }
        }
    }

    return(pSecReg);
}

// Takes a free CSecReg or, failing that, recycles the least recently active terminated
// one that belongs to a peer (system link / online peer).
CXnIp::CSecReg * CXnIp::SecRegAlloc()
{
    ICHECK(IP, UDPC|SDPC);

    CSecReg *   pSecReg = _pSecReg;
    UINT        cSecReg = cfgSecRegMax;

    for (; cSecReg > 0; ++pSecReg, --cSecReg)
    {
        if (pSecReg->IsFree())
            break;
    }

    if (cSecReg == 0)
    {
        CSecReg * pSecRegOld = NULL;

        pSecReg = _pSecReg;

        for (cSecReg = cfgSecRegMax; cSecReg > 0; ++pSecReg, --cSecReg)
        {
            if (    pSecReg->IsTerm()
                &&  pSecReg->TestFlags(SRF_SYSTEMLINK|SRF_ONLINEPEER)
                &&  (pSecRegOld == NULL || pSecReg->_dwTickRecv < pSecRegOld->_dwTickRecv))
            {
                pSecRegOld = pSecReg;
            }
        }

        if (pSecRegOld == NULL)
        {
            TraceSz1(Warning, "Reached config limit for secure address registrations (%d)", cfgSecRegMax);
            return(NULL);
        }

        SecRegSetFree(pSecRegOld, 0);
        pSecReg = pSecRegOld;
    }

    pSecReg->_timer.Init((PFNTIMER)&CXnIp::SecRegTimer);

    if (++_wSecRegUniq == 0)
        _wSecRegUniq = 1;

    CIpAddr ipa(_wSecRegUniq, (BYTE)(pSecReg - _pSecReg));

    Assert(ipa.IsSecure());

    pSecReg->_bState    = SR_STATE_IDLE;
    pSecReg->_dwSpiRecv = ipa;

    SecRegSetTicks(pSecReg);

    return(pSecReg);
}

CXnIp::CSecReg * CXnIp::SecRegAlloc(const XNADDR * pxna, CKeyReg * pKeyReg)
{
    ICHECK(IP, UDPC|SDPC);

    CSecReg * pSecReg = SecRegAlloc();

    if (pSecReg != NULL)
    {
        pSecReg->_wFlags       = SRF_SYSTEMLINK;
        pSecReg->_xnaddr       = *pxna;
        pSecReg->_pKeyReg      = pKeyReg;
        pSecReg->_cbKeyDesRecv = XC_SERVICE_DES_KEYSIZE;
        pSecReg->_cbKeyDesXmit = XC_SERVICE_DES_KEYSIZE;
        pSecReg->_ipaDst       = IPADDR_SECURE_DEFAULT;
        pSecReg->_ipportDst    = ESPUDP_CLIENT_PORT;

        TraceSz1(secStat, "Allocated %s", pSecReg->Str());
    }

    return(pSecReg);
}

// ---------------------------------------------------------------------------------------
// Termination
// ---------------------------------------------------------------------------------------

// Terminates a registration: tells the peer (if the exchange had completed), resets sockets
// to the address and parks the entry in the TERM state.  The CSecReg stays allocated so the
// address survives a quick re-connect; SecRegSetFree releases it.
void CXnIp::SecRegSetTerm(CSecReg * pSecReg, DWORD dwReason)
{
    ICHECK(IP, UDPC|SDPC);

    if (pSecReg->IsFree() || pSecReg->IsTerm())
    {
        return;
    }

    if (pSecReg->_bState > SR_STATE_CHALLENGE && !pSecReg->TestFlags(SRF_SECMSG_DELETE))
    {
        pSecReg->SetFlags(SRF_SECMSG_DELETE);
        IpXmitSecMsgDelete(pSecReg, dwReason);
    }

    SockReset(CIpAddr(pSecReg->_dwSpiRecv));

    TraceSz1(secStat, "Terminated %s", pSecReg->Str());

    pSecReg->_wFlags    &= SRF_SYSTEMLINK|SRF_ONLINEPEER|SRF_ONLINESERVER|SRF_OWNED;
    pSecReg->_dwSeqRecv  = 0;
    pSecReg->_dwSeqXmit  = 0;
    pSecReg->_dwSeqMask  = 0;
    pSecReg->_bState     = SR_STATE_TERM;
    pSecReg->_bRetry     = 0;

    memset(pSecReg->_abNonceInit, 0, sizeof(pSecReg->_abNonceInit));
    memset(pSecReg->_abNonceResp, 0, sizeof(pSecReg->_abNonceResp));

    TimerSet(&pSecReg->_timer, TIMER_INFINITE);
    pSecReg->_pqWait.Complete(this);
}

void CXnIp::SecRegSetFree(CSecReg * pSecReg, DWORD dwReason)
{
    ICHECK(IP, UDPC|SDPC);

    if (!pSecReg->IsFree())
    {
        SecRegSetTerm(pSecReg, dwReason);

        TraceSz1(secStat, "Deallocated %s", pSecReg->Str());

        memset(pSecReg, 0, sizeof(CSecReg));
    }
}

// ---------------------------------------------------------------------------------------
// State machine helpers
// ---------------------------------------------------------------------------------------

void CXnIp::SecRegEnqueue(CSecReg * pSecReg, CPacket * ppkt)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(     pSecReg->_bState == SR_STATE_IDLE
           ||   pSecReg->_bState == SR_STATE_INITSENT
           ||   pSecReg->_bState == SR_STATE_RESPSENT
           ||   pSecReg->_bState == SR_STATE_CHALLENGE);

    if (pSecReg->_bState == SR_STATE_IDLE)
    {
        IpXmitKeyEx(pSecReg);
    }

    // Insert the packet into the wait queue until we make it into the ready state

    pSecReg->_pqWait.InsertTail(ppkt);

    TraceSz2(secStat, "Packet enqueued to %s (%d waiting)", pSecReg->Str(), pSecReg->_pqWait.Count());
}

void CXnIp::SecRegXmitQueue(CSecReg * pSecReg)
{
    if (!pSecReg->_pqWait.IsEmpty())
    {
        TraceSz3(secStat, "Sending %d waiting packet%s to %s",
                 pSecReg->_pqWait.Count(), pSecReg->_pqWait.Count() == 1 ? "" : "s", pSecReg->Str());

        do
        {
            CPacket * ppkt = pSecReg->_pqWait.RemoveHead();
            IpXmit(ppkt, NULL);
        }
        while (!pSecReg->_pqWait.IsEmpty());
    }
}

// Key exchange is complete on our side; wait for the peer to confirm (a pulse is sent if
// requested and nothing is queued, otherwise the queued packets go out and confirm it).
void CXnIp::SecRegSetInitWait(CSecReg * pSecReg, BOOL fPulse)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(pSecReg->_bState <= SR_STATE_INITWAIT);

    pSecReg->_bState = SR_STATE_INITWAIT;

    if (pSecReg->_pqWait.IsEmpty())
    {
        if (fPulse)
        {
            IpXmitSecMsg(pSecReg, SECMSG_TYPE_PULSE);
        }
    }
    else
    {
        SecRegXmitQueue(pSecReg);
    }
}

void CXnIp::SecRegSetTicks(CSecReg * pSecReg)
{
    ICHECK(IP, UDPC|SDPC);

    pSecReg->_dwTickRecv         = TimerTick();
    pSecReg->_dwTickXmit         = TimerTick();
    pSecReg->_dwTickPulse        = TimerTick();
    pSecReg->_dwTickPulseTimeout = cfgSecRegPulseTimeoutInSeconds * TICKS_PER_SECOND;
    pSecReg->_dwTickTimeout      = cfgSecRegTimeoutInSecondsDiv10 * 10 * TICKS_PER_SECOND;
}

// Derives the session keys.  The five HMAC outputs are laid out as: 40 bytes of SHA+DES
// key material for one direction, 40 bytes for the other, then 20 bytes of which the first
// two 8-byte blocks seed the two initialization vectors.
void CXnIp::SecRegSetKey(CSecReg * pSecReg, XNADDR * pxna, BYTE * pbKeyHmac, UINT cbKeyHmac,
                         BYTE * pbDhX, BYTE * pbDhGX, BYTE * pbDhGY, BOOL fInitiator)
{
    ICHECK(IP, UDPC|SDPC);

    BYTE abDhGXY[CBDHG1];
    BYTE abIv[XC_SERVICE_DIGEST_SIZE];

    // Generate the diffie-hellman g^XY mod p = (g^Y)^X mod p.  If the peer's value is the
    // group generator then g^XY is simply our g^X.

    if (memcmp(pbDhGY, g_abOakleyGroup1BaseIntel, CBDHG1) == 0)
    {
        memcpy(abDhGXY, pbDhGX, CBDHG1);
    }
    else
    {
        XcModExp((DWORD *)abDhGXY, (DWORD *)pbDhGY, (DWORD *)pbDhX, (DWORD *)g_abOakleyGroup1ModIntel, CBDHG1 / sizeof(DWORD));
    }

    BYTE * pbKeyOut = fInitiator ? pSecReg->_abKeyShaXmit : pSecReg->_abKeyShaRecv;

    for (int i = 0; i < 5; ++i)
    {
        XcHMAC(pbKeyHmac, cbKeyHmac, abDhGXY, sizeof(abDhGXY), pSecReg->_abNonceInit,
               sizeof(pSecReg->_abNonceInit) + sizeof(pSecReg->_abNonceResp), pbKeyOut);
        pbKeyOut += XC_SERVICE_DIGEST_SIZE;
        abDhGXY[0] += 1;

        if (i == 3)
        {
            pbKeyOut = abIv;
        }
        else if (i & 1)
        {
            pbKeyOut = fInitiator ? pSecReg->_abKeyShaRecv : pSecReg->_abKeyShaXmit;
        }
    }

    XcDESKeyParity(pSecReg->_abKeyDesXmit, sizeof(pSecReg->_abKeyDesXmit));
    XcDESKeyParity(pSecReg->_abKeyDesRecv, sizeof(pSecReg->_abKeyDesRecv));

    memcpy(pSecReg->_abIvXmit, fInitiator ? &abIv[0] : &abIv[8], sizeof(pSecReg->_abIvXmit));
    memcpy(pSecReg->_abIvRecv, fInitiator ? &abIv[8] : &abIv[0], sizeof(pSecReg->_abIvRecv));
}

void CXnIp::SecRegTimer(CTimer * pt)
{
    ICHECK(IP, SDPC);

    CSecReg * pSecReg = (CSecReg *)((BYTE *)pt - offsetof(CSecReg, _timer));

    Assert(     pSecReg->_bState == SR_STATE_INITSENT
           ||   pSecReg->_bState == SR_STATE_RESPSENT
           ||   pSecReg->_bState == SR_STATE_CHALLENGE
           ||   pSecReg->_bState == SR_STATE_CUSER);

    TraceSz2(secStat, "KeyEx timeout to %s (bRetry %d)", pSecReg->Str(), pSecReg->_bRetry);

    if (pSecReg->_bRetry == 0)
    {
        TraceSz3(Warning, "Failed KeyEx to %s (%d packet%s flushed)",
                 pSecReg->Str(), pSecReg->_pqWait.Count(),
                 pSecReg->_pqWait.Count() == 1 ? "" : "s");

        SecRegSetTerm(pSecReg, 0);
    }
    else
    {
        pSecReg->_bRetry -= 1;
        TimerSet(&pSecReg->_timer, TimerTick() + SecRegRexmitTimeoutInSeconds(pSecReg) * TICKS_PER_SECOND);
        IpXmitKeyEx(pSecReg);
    }
}

void CXnIp::SecRegProbe()
{
    ICHECK(IP, SDPC);

    _cSecRegProbeNumer += cfgSecRegMax;

    if (_cSecRegProbeNumer < _cSecRegProbeDenom)
        return;

    DWORD dwTickNow = TimerTick();

    UINT cSecReg = _cSecRegProbeNumer / _cSecRegProbeDenom;
    _cSecRegProbeNumer -= cSecReg * _cSecRegProbeDenom;
    Assert(_cSecRegProbeNumer < _cSecRegProbeDenom);

    CSecReg * pSecReg     = _pSecRegProbe ? _pSecRegProbe : _pSecReg;
    CSecReg * pSecRegLast = _pSecReg + cfgSecRegMax;

    for (; cSecReg > 0; --cSecReg, ++pSecReg)
    {
        if (pSecReg == pSecRegLast)
        {
            // We've run off the end of the CSecReg vector.  Start back at the beginning.

            pSecReg = _pSecReg;
        }

        // Entries that are free, terminated or still in key exchange are not probed
        // (key exchange handles its own timeouts).

        if (pSecReg->IsFree() || pSecReg->_bState <= SR_STATE_CHALLENGE)
            continue;

        if (dwTickNow - pSecReg->_dwTickTimeout < pSecReg->_dwTickRecv)
        {
            // The other side is still talking.  Send a pulse if we've been quiet.

            DWORD dwTickPulse = dwTickNow - pSecReg->_dwTickPulseTimeout;

            if (pSecReg->_dwTickPulse <= dwTickPulse && pSecReg->_dwTickXmit <= dwTickPulse)
            {
                TraceSz3(secStat, "Sending pulse to %s (last xmit/pulse %d/%d secs ago)",
                         pSecReg->Str(), (dwTickNow - pSecReg->_dwTickXmit) / TICKS_PER_SECOND,
                         (dwTickNow - pSecReg->_dwTickPulse) / TICKS_PER_SECOND);
                IpXmitSecMsg(pSecReg, SECMSG_TYPE_PULSE);
                pSecReg->_dwTickPulse = dwTickNow;
            }
        }
        else
        {
            TraceSz2(Warning, "Timeout after %d secs of no inbound packets from %s",
                     (dwTickNow - pSecReg->_dwTickRecv) / TICKS_PER_SECOND, pSecReg->Str());

            SecRegSetTerm(pSecReg, 0);
        }
    }

    _pSecRegProbe = pSecReg;
}

void CXnIp::SecRegShutdown(BOOL fFree)
{
    ICHECK(IP, UDPC|SDPC);

    CSecReg *   pSecReg = _pSecReg;
    UINT        cSecReg = cfgSecRegMax;

    for (; cSecReg > 0; ++pSecReg, --cSecReg)
    {
        if (pSecReg->IsFree())
            continue;

        if (fFree && !pSecReg->TestFlags(SRF_ONLINEPEER|SRF_ONLINESERVER))
            continue;

        if (pSecReg->_bState > SR_STATE_CHALLENGE && !pSecReg->TestFlags(SRF_SECMSG_DELETE))
        {
            pSecReg->SetFlags(SRF_SECMSG_DELETE);
            IpXmitSecMsgDelete(pSecReg, 0);
        }

        if (fFree)
        {
            SecRegSetFree(pSecReg, 0);
        }
    }
}

#endif  // XNET_FEATURE_IPCFG
