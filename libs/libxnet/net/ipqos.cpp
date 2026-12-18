/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

/*
 * XNet stack -- Quality of Service (compiled only under XNET_FEATURE_QOS).
 *
 * Implements the XNetQos* probe protocol Live titles use to measure round-trip
 * latency and bandwidth to a set of peers and to serve QoS data back to
 * probers, feeding matchmaking and host-selection decisions.
 */

#include "xnp.h"
#include "xnver.h"

#if defined(XNET_FEATURE_QOS) && !defined(XNET_FEATURE_IPCFG)

// ---------------------------------------------------------------------------------------
// Trace Tags
// ---------------------------------------------------------------------------------------

DefineTag(qosInfo, 0);
DefineTag(qosWarn, TAG_ENABLE);

// ---------------------------------------------------------------------------------------
// CXnIp (IpQos)
// ---------------------------------------------------------------------------------------

INT CXnIp::IpQosListen(const XNKID * pxnkid, const BYTE * pb, UINT cb, DWORD dwBitsPerSec, DWORD dwFlags)
{
    ICHECK(IP, USER);

    RaiseToDpc();

#if 0
    CKeyReg * pKeyReg = KeyRegLookup(pxnkid);

    if (pKeyReg == NULL)
    {
        TraceSz1(qosWarn, "IpQosListen - XNKID %s is not registered",
                 HexStr(pxnkid->ab, sizeof(pxnkid->ab)));
        return(WSAEINVAL);
    }

    if (dwFlags & XNET_QOS_LISTEN_SET_DATA)
    {
        if (cb > (UINT)(cfgQosDataLimitDiv4 * 4))
        {
            TraceSz3(qosWarn, "IpQosListen - cb is %d bytes but cfgQosDataLimit is %d (%d bytes)",
                     cb, cfgQosDataLimitDiv4, cfgQosDataLimitDiv4 * 4);
            return(WSAEMSGSIZE);
        }

        BYTE * pbQos = NULL;

        if (cb > 0)
        {
            pbQos = (BYTE *)SysAlloc(cb, PTAG_QosData);

            if (pbQos == NULL)
            {
                TraceSz1(qosWarn, "IpSetListen - Out of memory allocating QosData (%d bytes)", cb);
                return(WSAENOBUFS);
            }

            memcpy(pbQos, pb, cb);
        }

        SysFree(pKeyReg->_pbQos);

        pKeyReg->_pbQos = pbQos;
        pKeyReg->_cbQos = cb;
    }

    if (dwFlags & XNET_QOS_LISTEN_SET_BITSPERSEC)
    {
        //@@@ Implement me
    }

    if (dwFlags & XNET_QOS_LISTEN_ENABLE)
    {
        //@@@ Implement me
    }

    if (dwFlags & XNET_QOS_LISTEN_DISABLE)
    {
        //@@@ Implement me
    }
#endif

    return(0);
}

INT CXnIp::IpQosXnAddr(UINT cxnqos, const XNADDR * apxna[], const XNKID * apxnkid[], const XNKEY * apxnkey[], DWORD dwFlags, WSAEVENT hEvent, XNQOS ** ppxnqos)
{
    ICHECK(IP, USER);

    if (cxnqos == 0)
    {
        TraceSz(qosWarn, "IpQosXnAddr - Must specify one or more addresses");
        return(WSAEFAULT);
    }

    //@@@ Implement me

    return(WSAEACCES);
}

#ifdef XNET_FEATURE_SG

INT CXnIp::IpQosServer(UINT cxnqos, const IN_ADDR aina[], const DWORD adwServiceId[], DWORD dwFlags, WSAEVENT hEvent, XNQOS ** ppxnqos)
{
    ICHECK(IP, USER);

    if (cxnqos == 0)
    {
        TraceSz(qosWarn, "IpQosServer - Must specify one or more addresses");
        return(WSAEFAULT);
    }

    //@@@ Implement me

    return(WSAEACCES);
}

#endif

INT CXnIp::IpQosRelease(XNQOS * pxnqos)
{
    ICHECK(IP, USER);

    //@@@ Implement me

    return(WSAEACCES);
}

#endif

// ---------------------------------------------------------------------------------------
// 5849 QoS (ipqos.obj)
//
// Ported from the 5849 stack's ipqos.obj (CQosSrv / CQosCli, the KeyExQosInit /
// KeyExQosResp wire protocol, probe-pair RTT and bandwidth estimation).
// ---------------------------------------------------------------------------------------

#ifdef XNET_FEATURE_IPCFG

#ifndef XSP_PORT
#define XSP_PORT                HTONS(3074)     // stored on the wire as 0x020C
#endif
#ifndef KEYEX5_IPA_SECURE
#define KEYEX5_IPA_SECURE       0x01000000
#endif

DefineTag(qosInfo, 0);
DefineTag(qosWarn, TAG_ENABLE);
DefineTag(qosTime, 0);
DefineTag(qosDump, 0);

// IpQosQciStateStr -----------------------------------------------------------------------

const char * CXnIp::IpQosQciStateStr(BYTE bState)
{
    switch (bState)
    {
        case QCI_STATE_IDLE:    return("QCI_STATE_IDLE");
        case QCI_STATE_CONNECT: return("QCI_STATE_CONNECT");
        case QCI_STATE_NATOPEN: return("QCI_STATE_NATOPEN");
        case QCI_STATE_SGKEYEX: return("QCI_STATE_SGKEYEX");
        case QCI_STATE_PROBING: return("QCI_STATE_PROBING");
        case QCI_STATE_GETDATA: return("QCI_STATE_GETDATA");
        case QCI_STATE_DONE:    return("QCI_STATE_DONE");
    }

    return("QCI_STATE_???");
}

// IpQosCliSignal -------------------------------------------------------------------------

void CXnIp::IpQosCliSignal(CQosCli * pQosCli)
{
    if (pQosCli->_pEvent != NULL)
    {
        EvtSet(pQosCli->_pEvent, EVENT_INCREMENT);
    }
}

// IpQosPktFree ---------------------------------------------------------------------------

void CXnIp::IpQosPktFree(CQosPkt * pQosPkt)
{
    if (pQosPkt != NULL)
    {
        if (!pQosPkt->_fInXmit)
        {
            PacketFree(pQosPkt);
        }
        else
        {
            // The transmit path still owns the packet; have it come back through
            // PacketFree when the NIC is done with it.

            pQosPkt->_pvQos = NULL;
            pQosPkt->SetPfn((PFNPKTFREE)&CXnBase::PacketFree);
        }
    }
}

// IpQosQueryTsc, IpQosTscToUsec ----------------------------------------------------------

void CXnIp::IpQosQueryTsc(LARGE_INTEGER * pli)
{
    HalQueryTsc(pli);

    if (pli->QuadPart == 0)
    {
        pli->QuadPart = 1;
    }
}

DWORD CXnIp::IpQosTscToUsec(LARGE_INTEGER * pliNow, LARGE_INTEGER * pliThen)
{
    LARGE_INTEGER li;

    li.QuadPart = pliNow->QuadPart - pliThen->QuadPart;

    return(HalTscToUsec(&li));
}

// IpQosMedian, IpQosShellSort ------------------------------------------------------------

UINT CXnIp::IpQosMedian(UINT * pdw, UINT cdw)
{
    // RXDK: the 5849 code has no cdw == 0 guard (it would read pdw[-1]); callers never
    // pass 0 there, so this only keeps a defensive return value.

    if (cdw == 0)
    {
        return(0);
    }

    UINT * pdwMid = pdw + (cdw >> 1);

    if ((cdw & 1) == 0)
    {
        return((pdwMid[-1] + pdwMid[0]) >> 1);
    }

    return(pdwMid[0]);
}

void CXnIp::IpQosShellSort(UINT * pdw, UINT cdw)
{
    UINT h = 1;

    while (h <= cdw / 9)
    {
        h = 3 * h + 1;
    }

    for (; h > 0; h /= 3)
    {
        for (UINT i = h; i < cdw; ++i)
        {
            UINT dw = pdw[i];
            UINT j  = i;

            while (j >= h && pdw[j - h] > dw)
            {
                pdw[j] = pdw[j - h];
                j -= h;
            }

            pdw[j] = dw;
        }
    }

#ifdef XNET_FEATURE_ASSERT
    for (UINT i = 1; i < cdw; ++i)
    {
        Assert(pdw[i - 1] <= pdw[i]);
    }
#endif
}

// IpQosBandwidth -------------------------------------------------------------------------
//
// Estimates the bandwidth (bits/sec) in one direction from the per-probe packet gaps:
// each gap yields a sample, the samples are sorted and clustered into buckets 5000 bps
// wide, the bucket with the smallest summed distance to all others is kept, and the
// median of its samples is returned.

DWORD CXnIp::IpQosBandwidth(CQosCli * pQosCli, CQosCliInfo * pQosCliInfo, BOOL fDown)
{
    UINT     cProbes   = pQosCli->_cProbes;
    UINT *   pdwSample = pQosCli->_pdwSamples;
    UINT     cBitsBase;

    if (pQosCliInfo->_pSecReg == NULL)
        cBitsBase = fDown ? 0x308 : 0x440;
    else
        cBitsBase = fDown ? 0x2f0 : 0x2b0;

    for (UINT i = 0; i < cProbes; ++i)
    {
        CQosProbe * pQosProbe = &pQosCliInfo->_pQosProbe[i];
        UINT        dwGap     = fDown ? pQosProbe->_dwGapL : pQosProbe->_dwGapR;

        if (dwGap != 0)
        {
            UINT cBits = cBitsBase;

            if (!fDown && (pQosCli->_dwFlags & 0x80000000) && pQosCliInfo->_pSecReg != NULL && (i & 1))
            {
                cBits += 0x2000;
            }

            UINT dwBps = (UINT)(((ULONGLONG)cBits * 1000000ULL) / dwGap);

            if (dwBps > 9999999)
            {
                dwBps = 10000000;
            }

            *pdwSample++ = dwBps;
        }
    }

    UINT * pdwFirst = pQosCli->_pdwSamples;
    UINT   cdwSamples = (UINT)(pdwSample - pdwFirst);

    IpQosShellSort(pdwFirst, cdwSamples);

    if (cdwSamples > 2)
    {
        UINT         cQosBucket  = 0;
        CQosBucket * pQosBucket  = pQosCli->_pQosBucket - 1;
        UINT         dwThreshold = 0;

        for (UINT i = 0; i < cdwSamples; ++i)
        {
            UINT dw = pdwFirst[i];

            if (dw < dwThreshold)
            {
                pQosBucket->_dwAvg += dw;
                pQosBucket->_cSamples += 1;
            }
            else
            {
                if (cQosBucket != 0)
                {
                    pQosBucket->_dwAvg = pQosBucket->_dwAvg / pQosBucket->_cSamples;
                }

                ++pQosBucket;
                ++cQosBucket;
                pQosBucket->_dwAvg      = dw;
                pQosBucket->_cSamples   = 1;
                pQosBucket->_dwScoreLo  = 0;
                pQosBucket->_dwScoreHi  = 0;
                dwThreshold = dw + 5000;
            }
        }

        pQosBucket->_dwAvg = pQosBucket->_dwAvg / pQosBucket->_cSamples;

        Assert(cQosBucket >= 1);

        CQosBucket * pQosBucketBase = pQosCli->_pQosBucket;

        if (cQosBucket == 1)
        {
            return(pQosBucketBase->_dwAvg);
        }

        ULONGLONG ullBest = ~(ULONGLONG)0;

        for (UINT i = 0; i < cQosBucket; ++i)
        {
            ULONGLONG ullScore = 0;
            UINT      dwAvg    = pQosBucketBase[i]._dwAvg;

            for (UINT j = 0; j < cQosBucket; ++j)
            {
                UINT dwDiff = pQosBucketBase[j]._dwAvg;

                dwDiff = (dwDiff < dwAvg) ? (dwAvg - dwDiff) : (dwDiff - dwAvg);
                ullScore += (ULONGLONG)pQosBucketBase[j]._cSamples * (ULONGLONG)dwDiff;
            }

            pQosBucketBase[i]._dwScoreLo = (DWORD)ullScore;
            pQosBucketBase[i]._dwScoreHi = (DWORD)(ullScore >> 32);

            if (ullScore < ullBest)
            {
                ullBest = ullScore;
            }
        }

        UINT * pdwOut = pdwFirst;

        for (UINT i = 0; i < cQosBucket; ++i)
        {
            if (pQosBucketBase[i]._dwScoreLo == (DWORD)ullBest && pQosBucketBase[i]._dwScoreHi == (DWORD)(ullBest >> 32))
            {
                *pdwOut++ = pQosBucketBase[i]._dwAvg;
            }
        }

        cdwSamples = (UINT)(pdwOut - pdwFirst);

        Assert(cdwSamples > 0);
    }

    return(IpQosMedian(pdwFirst, cdwSamples));
}

// IpQosSrvXmitKeyExQosResp ---------------------------------------------------------------

void CXnIp::IpQosSrvXmitKeyExQosResp(CQosSrv * pQosSrv, CQosSrvInfo * pQosSrvInfo)
{
    ICHECK(IP, UDPC|SDPC);

    CQosPkt * pQosPkt1 = pQosSrv->_pQosPkt1;
    CQosPkt * pQosPkt2 = pQosSrv->_pQosPkt2;

    Assert(!pQosPkt1->_fInXmit);
    Assert(!pQosPkt2->_fInXmit);

    pQosPkt1->ClearFlags(PKTF_PPP|PKTF_XMIT_FRAME);

    CKeyReg * pKeyReg = pQosSrv->_pKeyReg;

    Assert(pQosPkt1->IsIp());

    BYTE * pb = (BYTE *)pQosPkt1->GetIpHdr();

    BOOL fData;
    UINT cbData;

    if (!pQosSrv->_fPair || pQosSrvInfo->_bState == QSI_STATE_XMIT_DATA)
    {
        cbData = pQosSrv->_cbQos;
        fData  = TRUE;
    }
    else
    {
        cbData = 0;
        fData  = FALSE;
    }

    UINT cbData8 = ROUNDUP8(cbData);
    UINT cbEnt   = cbData8 + KEYEX5_CB_QOSRESP;
    UINT cbPkt   = cbData8 + 0x47;

    pQosPkt1->SetCb(cbPkt);

    if (XNetXnKidIsSystemLink(&pKeyReg->_xnkid))
    {
        pQosPkt1->SetFlags(PKTF_XMIT_FRAME);

        CEnetHdr * pEnetHdr = pQosPkt1->GetEnetHdr();

        memcpy(&pEnetHdr->_eaDst, pQosSrvInfo->_abEnet, sizeof(pEnetHdr->_eaDst));
        pEnetHdr->_eaSrc = _ea;
        pEnetHdr->_wType = ENET_TYPE_IP;
        *(WORD *)(pb + 0x14) = XSP_PORT;
    }
    else
    {
        *(WORD *)(pb + 0x14) = _ipportXsp._w;
    }

    IpFillHdr(pQosPkt1, pQosSrvInfo->_ipaSrc, IPPROTOCOL_UDP);

    *(DWORD *)(pb + 0x0C) = (pQosSrvInfo->_ipaSrc._dw == KEYEX5_IPA_SECURE) ? KEYEX5_IPA_SECURE : _ipa._dw;
    *(DWORD *)(pb + 0x1C) = 0;                              // SPI = 0 identifies a KeyEx packet
    *(WORD  *)(pb + 0x16) = pQosSrvInfo->_ipportSrc._w;

    CKeyExQosResp * pResp = (CKeyExQosResp *)(pb + 0x20);

    pResp->_wReserved = 0;
    pResp->_cbEnt     = (WORD)cbEnt;
    pResp->_wType     = KEYEX5_TYPE_QOS_RESP;
    memcpy(pResp->_abNonce, pQosSrvInfo->_abNonce, sizeof(pResp->_abNonce));
    pResp->_wId       = pQosSrvInfo->_wId;
    pResp->_bSeq      = pQosSrvInfo->_bSeq;
    pResp->_bFlags    = (BYTE)((pQosSrv->_fPair ? 0 : 0x10) | (fData ? 4 : 0));
    pResp->_bPadLen   = (BYTE)(cbData8 - cbData);

    if (cbData8 != 0)
    {
        memcpy(pb + 0x47, pQosSrv->_pbQos, cbData);

        Assert((cbData8 % XC_SERVICE_DES_BLOCKLEN) == 0);

        CryptDes(XC_SERVICE_ENCRYPT, pKeyReg->_abKeyDes, sizeof(pKeyReg->_abKeyDes),
                 pResp->_abNonce, pb + 0x47, cbData8);
    }

    LARGE_INTEGER liNow;

    IpQosQueryTsc(&liNow);

    pResp->_dwUsec1 = IpQosTscToUsec(&liNow, &pQosSrvInfo->_liTsc1);
    pResp->_dwUsec2 = 0;

    XnHmac(pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha), (BYTE *)pResp, 0x1b,
           pb + 0x47, cbData8, pResp->_abHmac, sizeof(pResp->_abHmac));

    if (!fData)
    {
        // Packet pair: the second packet is a copy of the first, stamped with the gap

        pQosPkt2->ClearFlags(PKTF_PPP|PKTF_XMIT_FRAME);
        pQosPkt2->SetCb(cbPkt);

        if (pQosPkt1->TestFlags(PKTF_XMIT_FRAME))
        {
            pQosPkt2->SetFlags(PKTF_XMIT_FRAME);

            memcpy(pQosPkt2->GetEnetHdr(), pQosPkt1->GetEnetHdr(), sizeof(CEnetHdr));
        }

        Assert(pQosPkt2->IsIp());

        BYTE * pb2 = (BYTE *)pQosPkt2->GetIpHdr();

        memcpy(pb2, pb, cbPkt);

        CKeyExQosResp * pResp2 = (CKeyExQosResp *)(pb2 + 0x20);

        pResp2->_bFlags |= (BYTE)((pQosSrv->_cbQos != 0 ? 0 : 8) | 1);
        pResp2->_dwUsec1 = IpQosTscToUsec(&liNow, &pQosSrvInfo->_liTsc2);
        pResp2->_dwUsec2 = IpQosTscToUsec(&pQosSrvInfo->_liTsc2, &pQosSrvInfo->_liTsc1);

        Assert(cbData == 0 && cbData8 == 0);

        XnHmac(pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha), (BYTE *)pResp2, 0x1b,
               NULL, 0, pResp2->_abHmac, sizeof(pResp2->_abHmac));
    }

    TraceSz5(qosInfo, "%s/%d #%d: Sending KeyExQosResp %s to %s",
             HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
             fData ? "Data" : "Pair", pQosSrvInfo->_ipaSrc.Str());

    pQosPkt1->_fInXmit = TRUE;
    IpXmitIp(pQosPkt1, NULL);

    if (!fData)
    {
        pQosPkt2->_fInXmit = TRUE;
        IpXmitIp(pQosPkt2, NULL);
    }
}

// IpQosSrvContinue -----------------------------------------------------------------------

void CXnIp::IpQosSrvContinue(CQosSrv * pQosSrv)
{
    ICHECK(IP, UDPC|SDPC);

    DWORD dwTickNext = TIMER_INFINITE;
    LIST_ENTRY * ple = pQosSrv->_leXmit.Flink;

    if (ple != &pQosSrv->_leXmit && !pQosSrv->_pQosPkt1->_fInXmit && !pQosSrv->_pQosPkt2->_fInXmit)
    {
        CQosSrvInfo * pQosSrvInfo = (CQosSrvInfo *)ple;

        Assert(pQosSrvInfo->_bState == QSI_STATE_XMIT_PAIR || pQosSrvInfo->_bState == QSI_STATE_XMIT_DATA);

        UINT cBitsXmit;

        if (!pQosSrv->_fPair || pQosSrvInfo->_bState == QSI_STATE_XMIT_DATA)
            cBitsXmit = ROUNDUP8(pQosSrv->_cbQos) * 8 + 0x308;
        else
            cBitsXmit = 0x610;

        DWORD dwTickKe   = KeQueryTickCount();
        DWORD dwTickBase = pQosSrv->_dwTickNext;

        if ((int)(dwTickBase - dwTickKe) < 0)
        {
            dwTickBase = dwTickKe;
        }

        if ((int)((_dwTickKe + 200) - dwTickBase) < 0)
        {
            dwTickNext = TimerTick() + 1;

            TraceSz7(qosTime, "%s/%d #%d: Listen %d: cBitsXmit %d @ %08lX stalling until %08lX",
                     HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                     pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo), cBitsXmit, dwTickBase, dwTickNext);
        }
        else
        {
            pQosSrv->_dwTickNext = dwTickBase + (cBitsXmit * 1000) / pQosSrv->_dwKbps;

            TraceSz10(qosTime, "%s/%d #%d: Listen %d: cBitsXmit %d @ %08lX [%08lX ... %08lX] (%d ms @ %d Kbps)",
                      HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                      pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo), cBitsXmit, dwTickKe,
                      dwTickBase, pQosSrv->_dwTickNext, (cBitsXmit * 1000) / pQosSrv->_dwKbps, pQosSrv->_dwKbps);

            RemoveEntryList(&pQosSrvInfo->_le);
            pQosSrvInfo->_le.Flink = NULL;

            IpQosSrvXmitKeyExQosResp(pQosSrv, pQosSrvInfo);

            pQosSrvInfo->_bState = QSI_STATE_IDLE;

            TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_IDLE",
                     HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                     pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));
        }
    }

    TimerSet(&pQosSrv->_timer, dwTickNext);
}

// IpQosSrvFree ---------------------------------------------------------------------------

void CXnIp::IpQosSrvFree(CQosSrv * pQosSrv)
{
    ICHECK(IP, UDPC|SDPC);

    if (pQosSrv == NULL)
    {
        return;
    }

    IpQosPktFree(pQosSrv->_pQosPkt1);
    IpQosPktFree(pQosSrv->_pQosPkt2);
    TimerSet(&pQosSrv->_timer, TIMER_INFINITE);
    SysFree(pQosSrv);
}

// IpQosSrvRecvKeyExQosInit ---------------------------------------------------------------

#define QOSSRV_DISCARD(sz) \
    TraceSz5(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosInit from %s:%d " sz, \
             HexStr(pInit->_abNonce, sizeof(pInit->_abNonce)), pInit->_wId, pInit->_bSeq, \
             ipaSrc.Str(), NTOHS(ipportSrc))

void CXnIp::IpQosSrvRecvKeyExQosInit(CPacket * ppkt, CIpAddr ipaSrc, CIpPort ipportSrc, CKeyExHdr * pKeyExHdr, UINT cbKeyEx)
{
    ICHECK(IP, UDPC|SDPC);

    LARGE_INTEGER liNow;

    IpQosQueryTsc(&liNow);

    CKeyExQosInit * pInit = (CKeyExQosInit *)pKeyExHdr;

    if (pKeyExHdr->_cbEnt < KEYEX5_CB_QOSINIT || cbKeyEx < KEYEX5_CB_QOSINIT)
    {
        TraceSz2(qosWarn, "[DISCARD] KeyExQosInit from %s:%d has incorrect size", ipaSrc.Str(), NTOHS(ipportSrc));
        return;
    }

    CKeyReg * pKeyReg = KeyRegLookup(&pInit->_xnkid);

    if (pKeyReg == NULL)
    {
        TraceSz6(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosInit from %s:%d to unregistered XNKID %s",
                 HexStr(pInit->_abNonce, sizeof(pInit->_abNonce)), pInit->_wId, pInit->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), HexStr(&pInit->_xnkid, sizeof(pInit->_xnkid)));
        return;
    }

    CQosSrv * pQosSrv = pKeyReg->_pQosSrv;

    if (pQosSrv == NULL)
    {
        TraceSz6(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosInit from %s:%d to XNKID %s that isn't listening",
                 HexStr(pInit->_abNonce, sizeof(pInit->_abNonce)), pInit->_wId, pInit->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), HexStr(&pInit->_xnkid, sizeof(pInit->_xnkid)));
        return;
    }

    if (!XnHmacVerify(pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha), (BYTE *)pInit, 0x42,
                      (BYTE *)pInit + KEYEX5_CB_QOSINIT, pInit->_cbEnt - KEYEX5_CB_QOSINIT,
                      pInit->_abHmac, sizeof(pInit->_abHmac)))
    {
        QOSSRV_DISCARD("failed to authenticate");
        return;
    }

    // The XNADDR is DES encrypted with the IV set to the nonce

    CryptDes(XC_SERVICE_DECRYPT, pKeyReg->_abKeyDes, sizeof(pKeyReg->_abKeyDes),
             pInit->_abNonce, pInit->_abXnaddrEnc, sizeof(pInit->_abXnaddrEnc));

    if (*(DWORD *)&pInit->_abXnaddrEnc[sizeof(XNADDR)] != 0)
    {
        QOSSRV_DISCARD("failed to decrypt");
        return;
    }

    // The XNADDR must be ours (system link only compares the Ethernet address)

    XNADDR xnaddr;

    IpGetXnAddr(&xnaddr);

    if (memcmp(&xnaddr, pInit->_abXnaddrEnc, sizeof(XNADDR)) != 0)
    {
        if ((pInit->_xnkid.ab[0] & 0xE0) != 0 ||
            memcmp(xnaddr.abEnet, ((XNADDR *)pInit->_abXnaddrEnc)->abEnet, sizeof(xnaddr.abEnet)) != 0)
        {
            QOSSRV_DISCARD("target XNADDR mismatch;");
            TraceSz1(qosWarn, "[DISCARD]    got %s", XnAddrStr((XNADDR *)pInit->_abXnaddrEnc));
            TraceSz1(qosWarn, "[DISCARD]    expected %s", XnAddrStr(&xnaddr));
            return;
        }
    }

    UINT          cQosSrvInfo   = pQosSrv->_cQosSrvInfo;
    DWORD         dwTickExpire  = TimerTick() - cfgQosSrvInfoTimeoutInSeconds * 5;
    CQosSrvInfo * pQosSrvInfo   = pQosSrv->_aQosSrvInfo;
    CQosSrvInfo * pQosSrvInfoFree = NULL;
    CQosSrvInfo * pQosSrvInfoReuse = NULL;
    BOOL          fXmit = TRUE;

    if (pInit->_bFlags & 1)
    {
        // Second packet of a probe pair: find the slot the first packet left in WAIT

        BOOL fFound = FALSE;

        for (UINT i = cQosSrvInfo; i > 0; --i, ++pQosSrvInfo)
        {
            if (pInit->_bSeq <= pQosSrvInfo->_bSeq && pQosSrvInfo->_wId == pInit->_wId &&
                memcmp(pQosSrvInfo->_abNonce, pInit->_abNonce, sizeof(pInit->_abNonce)) == 0)
            {
                if (pQosSrvInfo->_bSeq == pInit->_bSeq && pQosSrvInfo->_bState == QSI_STATE_WAIT &&
                    dwTickExpire <= pQosSrvInfo->_dwTickRecv)
                {
                    pQosSrvInfo->_liTsc2 = liNow;
                    pQosSrvInfo->_bState = QSI_STATE_XMIT_PAIR;

                    TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_XMIT_PAIR",
                             HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pInit->_wId,
                             pInit->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));

                    fFound = TRUE;
                }

                break;
            }
        }

        if (!fFound)
        {
            QOSSRV_DISCARD("second packet failed to find match");
            return;
        }
    }
    else
    {
        for (UINT i = cQosSrvInfo; i > 0; --i, ++pQosSrvInfo)
        {
            if (pQosSrvInfo->_bState == QSI_STATE_WAIT && pQosSrvInfo->_dwTickRecv < dwTickExpire)
            {
                pQosSrvInfo->_bState = QSI_STATE_IDLE;

                TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_IDLE",
                         HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                         pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));
            }

            if (pQosSrvInfo->_bState == QSI_STATE_IDLE &&
                (pQosSrvInfoFree == NULL || pQosSrvInfo->_dwTickRecv < pQosSrvInfoFree->_dwTickRecv))
            {
                pQosSrvInfoFree = pQosSrvInfo;
            }

            if (pQosSrvInfo->_wId == pInit->_wId &&
                memcmp(pQosSrvInfo->_abNonce, pInit->_abNonce, sizeof(pInit->_abNonce)) == 0)
            {
                if (pInit->_bSeq <= pQosSrvInfo->_bSeq)
                {
                    QOSSRV_DISCARD("is out of order, duplicate, or replayed");
                    return;
                }

                if (pQosSrvInfo->_bState == QSI_STATE_WAIT)
                {
                    pQosSrvInfo->_bState = QSI_STATE_IDLE;

                    TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_IDLE",
                             HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                             pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));
                }

                if (pQosSrvInfo->_bState == QSI_STATE_IDLE)
                {
                    pQosSrvInfoReuse = pQosSrvInfo;
                }
            }
        }

        pQosSrvInfo = pQosSrvInfoReuse;

        if (pQosSrvInfo == NULL)
        {
            pQosSrvInfo = pQosSrvInfoFree;

            if (pQosSrvInfo == NULL)
            {
                QOSSRV_DISCARD("all Qos listener slots in use");
                return;
            }
        }

        memcpy(pQosSrvInfo->_abNonce, pInit->_abNonce, sizeof(pQosSrvInfo->_abNonce));
        pQosSrvInfo->_dwTickRecv = TimerTick();
        pQosSrvInfo->_wId        = pInit->_wId;
        pQosSrvInfo->_bSeq       = pInit->_bSeq;

        if ((pInit->_bFlags & 2) == 0)
        {
            // First packet of a pair: remember when it arrived and wait for the second

            pQosSrvInfo->_bState = QSI_STATE_WAIT;
            pQosSrvInfo->_liTsc1 = liNow;

            TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_WAIT",
                     HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                     pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));

            fXmit = FALSE;
        }
        else
        {
            pQosSrvInfo->_bState = QSI_STATE_XMIT_DATA;

            TraceSz4(qosInfo, "%s/%d #%d: Listen %d: QSI_STATE_XMIT_DATA",
                     HexStr(pQosSrvInfo->_abNonce, sizeof(pQosSrvInfo->_abNonce)), pQosSrvInfo->_wId,
                     pQosSrvInfo->_bSeq, (int)(pQosSrvInfo - pQosSrv->_aQosSrvInfo));
        }
    }

    if (fXmit)
    {
        pQosSrvInfo->_ipaSrc    = ipaSrc;
        pQosSrvInfo->_ipportSrc = ipportSrc;

        CEnetHdr * pEnetHdr = ppkt->GetEnetHdr();

        memcpy(pQosSrvInfo->_abEnet, &pEnetHdr->_eaSrc, sizeof(pQosSrvInfo->_abEnet));

        Assert(pQosSrvInfo->_le.Flink == NULL);

        InsertTailList(&pQosSrv->_leXmit, &pQosSrvInfo->_le);

        IpQosSrvContinue(pQosSrv);
    }
}

#undef QOSSRV_DISCARD

// IpQosCliXmitKeyExQosInit ---------------------------------------------------------------

void CXnIp::IpQosCliXmitKeyExQosInit(CQosCli * pQosCli, CQosCliInfo * pQosCliInfo)
{
    ICHECK(IP, UDPC|SDPC);

    CQosPkt * pQosPkt1 = pQosCli->_pQosPkt1;
    CQosPkt * pQosPkt2 = pQosCli->_pQosPkt2;

    Assert(!pQosPkt1->_fInXmit);
    Assert(!pQosPkt2->_fInXmit);

    pQosPkt1->ClearFlags(~0xFBF4000BUL);    // flags = (flags & 0xFBF4000B) | 3
    pQosPkt1->SetType(PKTF_TYPE_UDP);

    BYTE * pb = (BYTE *)pQosPkt1->GetPv();

    BOOL fPair = (pQosCli->_cProbes != 0 && pQosCliInfo->_bState != QCI_STATE_GETDATA);

    pQosPkt1->SetCb(0x6E);

    IpFillHdr(pQosPkt1, 0, IPPROTOCOL_UDP);

    Assert(XNetXnKidIsSystemLink(&pQosCliInfo->_xnkid));

    pQosPkt1->SetFlags(PKTF_XMIT_FRAME);

    CEnetHdr * pEnetHdr = pQosPkt1->GetEnetHdr();

    memcpy(&pEnetHdr->_eaDst, pQosCliInfo->_xnaddr.abEnet, sizeof(pEnetHdr->_eaDst));
    pEnetHdr->_eaSrc = _ea;
    pEnetHdr->_wType = ENET_TYPE_IP;

    *(DWORD *)(pb + 0x10) = KEYEX5_IPA_SECURE;      // ipaDst
    *(DWORD *)(pb + 0x0C) = KEYEX5_IPA_SECURE;      // ipaSrc
    *(DWORD *)(pb + 0x1C) = 0;                      // SPI = 0 identifies a KeyEx packet
    *(WORD  *)(pb + 0x14) = XSP_PORT;               // ipportSrc
    *(WORD  *)(pb + 0x16) = XSP_PORT;               // ipportDst

    CKeyExQosInit * pInit = (CKeyExQosInit *)(pb + 0x20);

    pInit->_wReserved = 0;
    pInit->_cbEnt     = KEYEX5_CB_QOSINIT;
    pInit->_wType     = KEYEX5_TYPE_QOS_INIT;
    memcpy(pInit->_abNonce, pQosCli->_abNonce, sizeof(pInit->_abNonce));
    pInit->_wId       = (WORD)(pQosCliInfo - pQosCli->_pQosCliInfo);
    pInit->_bSeq      = (BYTE)pQosCliInfo->_cQosProbeXmit;
    pQosCliInfo->_cQosProbeXmit += 1;
    pInit->_bFlags    = (BYTE)(fPair ? 0 : 2);
    pInit->_xnkid     = pQosCliInfo->_xnkid;
    memcpy(pInit->_abXnaddrEnc, pQosCliInfo->_abXnaddrEnc, sizeof(pInit->_abXnaddrEnc));

    pQosCli->_xnqos.axnqosinfo[pInit->_wId].cProbesXmit = (WORD)pQosCliInfo->_cQosProbeXmit;

    XnHmac(pQosCliInfo->_abKeySha, sizeof(pQosCliInfo->_abKeySha), (BYTE *)pInit, 0x42,
           pb + 0x20 + KEYEX5_CB_QOSINIT, pInit->_cbEnt - KEYEX5_CB_QOSINIT, pInit->_abHmac, sizeof(pInit->_abHmac));

    if (fPair)
    {
        pQosPkt2->ClearFlags(~0xFBF4000BUL);
        pQosPkt2->SetType(PKTF_TYPE_UDP);
        pQosPkt2->SetCb(0x6E);

        if (pQosPkt1->TestFlags(PKTF_XMIT_FRAME))
        {
            pQosPkt2->SetFlags(PKTF_XMIT_FRAME);

            memcpy(pQosPkt2->GetEnetHdr(), pQosPkt1->GetEnetHdr(), sizeof(CEnetHdr));
        }

        Assert(pQosPkt2->IsIp());

        BYTE * pb2 = (BYTE *)pQosPkt2->GetIpHdr();

        memcpy(pb2, pb, 0x6E);

        CKeyExQosInit * pInit2 = (CKeyExQosInit *)(pb2 + 0x20);

        pInit2->_bFlags = 1;

        XnHmac(pQosCliInfo->_abKeySha, sizeof(pQosCliInfo->_abKeySha), (BYTE *)pInit2, 0x42,
               pb2 + 0x20 + KEYEX5_CB_QOSINIT, pInit2->_cbEnt - KEYEX5_CB_QOSINIT, pInit2->_abHmac, sizeof(pInit2->_abHmac));

        IpQosQueryTsc(&pQosCliInfo->_pQosProbe[pInit->_bSeq]._liXmit);
    }

    TraceSz5(qosInfo, "%s/%d #%d: Sending KeyExQosInit %s to %s",
             HexStr(pInit->_abNonce, sizeof(pInit->_abNonce)), pInit->_wId, pInit->_bSeq,
             fPair ? "Pair" : "Data", "system link");

    pQosPkt1->_fInXmit = TRUE;
    IpXmitIp(pQosPkt1, NULL);

    if (fPair)
    {
        pQosPkt2->_fInXmit = TRUE;
        IpXmitIp(pQosPkt2, NULL);
    }
}

// IpQosCliInfoCompute --------------------------------------------------------------------

void CXnIp::IpQosCliInfoCompute(CQosCli * pQosCli, CQosCliInfo * pQosCliInfo)
{
    ICHECK(IP, UDPC|SDPC);

    XNQOSINFO * pxnqosinfo = &pQosCli->_xnqos.axnqosinfo[pQosCliInfo - pQosCli->_pQosCliInfo];

    pxnqosinfo->wRttMinInMsecs = 0xFFFF;
    pxnqosinfo->wRttMedInMsecs = 0xFFFF;

    if (pQosCliInfo->_cQosProbeRecv != 0)
    {
        UINT * pdwSample = pQosCli->_pdwSamples;
        CQosProbe * pQosProbe = pQosCliInfo->_pQosProbe;

        for (UINT i = pQosCli->_cProbes; i > 0; --i, ++pQosProbe)
        {
            if (pQosProbe->_dwRtt1 != 0)
            {
                *pdwSample++ = pQosProbe->_dwRtt1;
            }

            if (pQosProbe->_dwRtt2 != 0)
            {
                *pdwSample++ = pQosProbe->_dwRtt2;
            }
        }

        UINT cdwSamples = (UINT)(pdwSample - pQosCli->_pdwSamples);

        if (cdwSamples != 0)
        {
            if (cdwSamples > 1)
            {
                IpQosShellSort(pQosCli->_pdwSamples, cdwSamples);
            }

            UINT uiRtt = (IpQosMedian(pQosCli->_pdwSamples, cdwSamples) + 500) / 1000;

            if (uiRtt > 0xFFFE)
                uiRtt = 0xFFFF;

            pxnqosinfo->wRttMedInMsecs = (WORD)uiRtt;

            uiRtt = (pQosCli->_pdwSamples[0] + 500) / 1000;

            if (uiRtt > 0xFFFE)
                uiRtt = 0xFFFF;

            pxnqosinfo->wRttMinInMsecs = (WORD)uiRtt;
        }

        pxnqosinfo->dwUpBitsPerSec = IpQosBandwidth(pQosCli, pQosCliInfo, FALSE);
        pxnqosinfo->dwDnBitsPerSec = IpQosBandwidth(pQosCli, pQosCliInfo, TRUE);
    }
}

// IpQosCliInfoSetDone --------------------------------------------------------------------

void CXnIp::IpQosCliInfoSetDone(CQosCli * pQosCli, CQosCliInfo * pQosCliInfo)
{
    ICHECK(IP, UDPC|SDPC);

    XNQOSINFO * pxnqosinfo = &pQosCli->_xnqos.axnqosinfo[pQosCliInfo - pQosCli->_pQosCliInfo];

    if ((pxnqosinfo->bFlags & XNET_XNQOSINFO_COMPLETE) == 0)
    {
        IpQosCliInfoCompute(pQosCli, pQosCliInfo);
        pxnqosinfo->bFlags |= XNET_XNQOSINFO_COMPLETE;
    }

    Assert(pQosCli->_xnqos.cxnqosPending > 0);

    pQosCli->_xnqos.cxnqosPending -= 1;

    IpQosCliSignal(pQosCli);

#if defined(XNET_FEATURE_TRACE) || defined(XNET_FEATURE_ASSERT) || DBG
    if (pQosCli->_xnqos.cxnqosPending == 0)
    {
        for (UINT iInfo = 0; iInfo < pQosCli->_cQosCliInfo; ++iInfo)
        {
            CQosCliInfo * pInfo = &pQosCli->_pQosCliInfo[iInfo];
            XNQOSINFO *   pxni  = &pQosCli->_xnqos.axnqosinfo[iInfo];

            for (UINT iProbe = 0; iProbe < pQosCli->_cProbes; ++iProbe)
            {
                CQosProbe * pQosProbe = &pInfo->_pQosProbe[iProbe];

                TraceSz7(qosDump, "%s/%d #%d: QosProbe { Rtt1 %d Rtt2 %d GapR %d GapL %d }",
                         HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)), iInfo, iProbe,
                         pQosProbe->_dwRtt1, pQosProbe->_dwRtt2, pQosProbe->_dwGapR, pQosProbe->_dwGapL);
            }

            TraceSz10(qosDump, "%s/%d: QosInfo { %02X X/R=%d/%d cb=%d wRttMin=%d wRttMed=%d dwUp=%d dwDn=%d }",
                      HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)), iInfo, pxni->bFlags,
                      pxni->cProbesXmit, pxni->cProbesRecv, pxni->cbData, pxni->wRttMinInMsecs,
                      pxni->wRttMedInMsecs, pxni->dwUpBitsPerSec, pxni->dwDnBitsPerSec);
        }
    }
#endif
}

// IpQosCliInfoSetState -------------------------------------------------------------------

void CXnIp::IpQosCliInfoSetState(CQosCli * pQosCli, CQosCliInfo * pQosCliInfo, BYTE bState)
{
    ICHECK(IP, UDPC|SDPC);

    BYTE bStatePrev = pQosCliInfo->_bState;
    BYTE bRetryPrev = pQosCliInfo->_bRetry;

    pQosCliInfo->_bState = bState;
    pQosCliInfo->_bRetry = (BYTE)((bStatePrev != bState) ? 0 : (pQosCliInfo->_bRetry + 1));

    if (pQosCliInfo->_le.Flink != NULL)
    {
        RemoveEntryList(&pQosCliInfo->_le);
        pQosCliInfo->_le.Flink = NULL;
    }

    switch (bState)
    {
        case QCI_STATE_CONNECT:
        case QCI_STATE_NATOPEN:
        case QCI_STATE_PROBING:
        case QCI_STATE_GETDATA:
            InsertTailList(&pQosCli->_leXmit, &pQosCliInfo->_le);
            break;

        case QCI_STATE_SGKEYEX:
            break;

        case QCI_STATE_DONE:
            if (bStatePrev != QCI_STATE_DONE)
            {
                IpQosCliInfoSetDone(pQosCli, pQosCliInfo);
            }
            break;

        default:
            AssertSz1(FALSE, "IpQosCliInfoSetState - Invalid state %d", bState);
            break;
    }

    TraceSz7(qosInfo, "%s/%d #%d: %s (try %d) --> %s (try %d)",
             HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)),
             (int)(pQosCliInfo - pQosCli->_pQosCliInfo), pQosCliInfo->_cQosProbeXmit,
             IpQosQciStateStr(bStatePrev), bRetryPrev, IpQosQciStateStr(bState), pQosCliInfo->_bRetry);
}

// IpQosCliContinue -----------------------------------------------------------------------

void CXnIp::IpQosCliContinue(CQosCli * pQosCli)
{
    ICHECK(IP, UDPC|SDPC);

    DWORD dwTick     = TimerTick();
    DWORD dwTickNext = TIMER_INFINITE;

    // Time out anything in the wait queue whose deadline has passed

    for (;;)
    {
        LIST_ENTRY * ple = pQosCli->_leWait.Flink;

        if (ple == &pQosCli->_leWait)
            break;

        CQosCliInfo * pQosCliInfo = (CQosCliInfo *)ple;

        if (dwTick < pQosCliInfo->_dwTickNext)
            break;

        RemoveEntryList(&pQosCliInfo->_le);
        pQosCliInfo->_le.Flink = NULL;

        BYTE bState;

        switch (pQosCliInfo->_bState)
        {
            case QCI_STATE_CONNECT:
                bState = QCI_STATE_NATOPEN;
                break;

            case QCI_STATE_NATOPEN:
                bState = (pQosCliInfo->_bRetry < cfgQosCliNatOpenRetries) ? QCI_STATE_NATOPEN : QCI_STATE_DONE;
                break;

            case QCI_STATE_PROBING:
                if (pQosCliInfo->_cQosProbeXmit < pQosCli->_cProbes &&
                    (pQosCliInfo->_cQosProbeRecv != 0 || pQosCliInfo->_bRetry < cfgQosCliProbeRetries))
                    bState = QCI_STATE_PROBING;
                else
                    bState = QCI_STATE_DONE;
                break;

            case QCI_STATE_GETDATA:
                bState = (cfgQosCliGetDataRetries <= pQosCliInfo->_bRetry) ? QCI_STATE_DONE : QCI_STATE_GETDATA;
                break;

            default:
                AssertSz1(FALSE, "IpQosCliContinue - Invalid state %d", pQosCliInfo->_bState);
                bState = QCI_STATE_DONE;
                break;
        }

        IpQosCliInfoSetState(pQosCli, pQosCliInfo, bState);
    }

    // Transmit the next request if the packets are free

    LIST_ENTRY * pleXmit = pQosCli->_leXmit.Flink;

    if (pleXmit != &pQosCli->_leXmit &&
        (pQosCli->_pQosPktOnline == NULL || !pQosCli->_pQosPktOnline->_fInXmit) &&
        !pQosCli->_pQosPkt1->_fInXmit && !pQosCli->_pQosPkt2->_fInXmit)
    {
        CQosCliInfo * pQosCliInfo = (CQosCliInfo *)pleXmit;

        BOOL  fPair      = (pQosCli->_cProbes != 0 && pQosCliInfo->_bState != QCI_STATE_GETDATA);
        BYTE  bWait      = cfgQosCliProbeTimeoutInSeconds;
        DWORD dwTickKe   = KeQueryTickCount();
        DWORD dwTickBase = pQosCli->_dwTickNext;

        if ((int)(dwTickBase - dwTickKe) < 0)
        {
            dwTickBase = dwTickKe;
        }

        if ((int)((_dwTickKe + 200) - dwTickBase) < 0)
        {
            dwTickNext = dwTick + 1;

            TraceSz6(qosTime, "%s/%d #%d: cBitsXmit %d @ %08lX stalling until %08lX",
                     HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)),
                     (int)(pQosCliInfo - pQosCli->_pQosCliInfo), pQosCliInfo->_cQosProbeXmit,
                     fPair ? 0x880 : 0x440, dwTickBase, dwTickNext);
        }
        else
        {
            UINT cBitsXmit = fPair ? 0x880 : 0x440;

            pQosCli->_dwTickNext = (cBitsXmit * 1000) / pQosCli->_dwKbps + dwTickBase;

            TraceSz9(qosTime, "%s/%d #%d: cBitsXmit %d @ %08lX [%08lX ... %08lX] (%d ms @ %d Kbps)",
                      HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)),
                      (int)(pQosCliInfo - pQosCli->_pQosCliInfo), pQosCliInfo->_cQosProbeXmit,
                      cBitsXmit, dwTickKe, dwTickBase, pQosCli->_dwTickNext,
                      (cBitsXmit * 1000) / pQosCli->_dwKbps, pQosCli->_dwKbps);

            IpQosCliXmitKeyExQosInit(pQosCli, pQosCliInfo);

            RemoveEntryList(&pQosCliInfo->_le);
            pQosCliInfo->_le.Flink = NULL;

            pQosCliInfo->_dwTickNext = dwTick + bWait * 5;

            // Insert into the wait queue ordered by timeout

            LIST_ENTRY * pleWait = &pQosCli->_leWait;

            if (IsListEmpty(pleWait) || pQosCliInfo->_dwTickNext <= ((CQosCliInfo *)pleWait->Flink)->_dwTickNext)
            {
                InsertHeadList(pleWait, &pQosCliInfo->_le);
            }
            else
            {
                LIST_ENTRY * pleBefore = pleWait->Blink;

                while (pQosCliInfo->_dwTickNext < ((CQosCliInfo *)pleBefore)->_dwTickNext)
                {
                    pleBefore = pleBefore->Blink;

                    Assert(pleBefore != pleWait);
                }

                // Insert after pleBefore
                pQosCliInfo->_le.Flink = pleBefore->Flink;
                pQosCliInfo->_le.Blink = pleBefore;
                pleBefore->Flink->Blink = &pQosCliInfo->_le;
                pleBefore->Flink = &pQosCliInfo->_le;
            }
        }
    }

    LIST_ENTRY * pleFirst = pQosCli->_leWait.Flink;

    if (pleFirst != &pQosCli->_leWait)
    {
        DWORD dwTickFirst = ((CQosCliInfo *)pleFirst)->_dwTickNext;

        if (dwTickFirst < dwTickNext)
        {
            dwTickNext = dwTickFirst;
        }
    }

    Assert(pQosCli->_xnqos.cxnqosPending > 0 || dwTickNext == TIMER_INFINITE);

    TimerSet(&pQosCli->_timer, dwTickNext);
}

// IpQosCliRecvKeyExQosResp ---------------------------------------------------------------

#define QOSCLI_DISCARD(sz) \
    TraceSz5(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d " sz, \
             HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq, \
             ipaSrc.Str(), NTOHS(ipportSrc))

void CXnIp::IpQosCliRecvKeyExQosResp(CPacket * ppkt, CIpAddr ipaSrc, CIpPort ipportSrc, CKeyExHdr * pKeyExHdr, UINT cbKeyEx)
{
    ICHECK(IP, UDPC|SDPC);

    LARGE_INTEGER liNow;

    IpQosQueryTsc(&liNow);

    CKeyExQosResp * pResp = (CKeyExQosResp *)pKeyExHdr;

    if (pKeyExHdr->_cbEnt < KEYEX5_CB_QOSRESP)
    {
        TraceSz4(qosWarn, "[DISCARD] KeyExQosResp from %s:%d first entry is too small (%d,%d)",
                 ipaSrc.Str(), NTOHS(ipportSrc), pKeyExHdr->_cbEnt, KEYEX5_CB_QOSRESP);
        return;
    }

    CQosCli * pQosCli;

    for (pQosCli = _pQosCliHead; pQosCli != NULL; pQosCli = pQosCli->_pQosCliNext)
    {
        if (memcmp(pQosCli->_abNonce, pResp->_abNonce, sizeof(pResp->_abNonce)) == 0)
            break;
    }

    if (pQosCli == NULL)
    {
        QOSCLI_DISCARD("cannot find CQosCli");
        return;
    }

    if (pResp->_wId >= pQosCli->_cQosCliInfo)
    {
        TraceSz7(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d has wQosIdx (%d) out of bounds (%d)",
                 HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), pResp->_wId, pQosCli->_cQosCliInfo);
        return;
    }

    CQosCliInfo * pQosCliInfo = &pQosCli->_pQosCliInfo[pResp->_wId];

    if (pQosCliInfo->_bState == QCI_STATE_IDLE || pQosCliInfo->_bState == QCI_STATE_DONE)
    {
        TraceSz6(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d to CQosCliInfo that is %s",
                 HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), IpQosQciStateStr(pQosCliInfo->_bState));
        return;
    }

    if (pQosCliInfo->_pSecReg != NULL)
    {
        QOSCLI_DISCARD("to CQosCliInfo that is OnlineServer");
        return;
    }

    BYTE bFlags = pResp->_bFlags;
    BOOL fData  = (bFlags & 4) != 0;

    if (pQosCli->_cProbes == 0 && !fData)
    {
        QOSCLI_DISCARD("does not contain requested data");
        return;
    }

    UINT cbPad = pResp->_bPadLen;

    if (cbPad > (fData ? 7u : 0u))
    {
        TraceSz7(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d has bPadLen (%d) out of bounds (%d)",
                 HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), cbPad, fData ? 7 : 0);
        return;
    }

    UINT cbData8 = pResp->_cbEnt - KEYEX5_CB_QOSRESP;
    UINT cbData  = cbData8 - cbPad;

    if (!fData)
    {
        if (cbData8 != 0)
        {
            QOSCLI_DISCARD("contains unexpected data");
            return;
        }
    }
    else
    {
        if (cbData8 < cbPad || (cbData8 & 7) != 0)
        {
            TraceSz7(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d has bad cbData8/bPadLen (%d/%d)",
                     HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                     ipaSrc.Str(), NTOHS(ipportSrc), cbData8, cbPad);
            return;
        }

        if (cbData > (UINT)(cfgQosDataLimitDiv4 * 4))
        {
            TraceSz7(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d sent more data (%d bytes) than allowed (%d bytes)",
                     HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                     ipaSrc.Str(), NTOHS(ipportSrc), cbData, cfgQosDataLimitDiv4 * 4);
            return;
        }
    }

    BYTE * pbData = (BYTE *)pResp + KEYEX5_CB_QOSRESP;

    if (!XnHmacVerify(pQosCliInfo->_abKeySha, sizeof(pQosCliInfo->_abKeySha), (BYTE *)pResp, 0x1b,
                      pbData, cbData8, pResp->_abHmac, sizeof(pResp->_abHmac)))
    {
        QOSCLI_DISCARD("failed to authenticate");
        return;
    }

    if (cbData8 != 0)
    {
        Assert((cbData8 % XC_SERVICE_DES_BLOCKLEN) == 0);

        CryptDes(XC_SERVICE_DECRYPT, pQosCliInfo->_abKeyDes, sizeof(pQosCliInfo->_abKeyDes),
                 pResp->_abNonce, pbData, cbData8);
    }

    XNQOSINFO * pxnqosinfo = &pQosCli->_xnqos.axnqosinfo[pResp->_wId];

    if (fData)
    {
        pxnqosinfo->bFlags |= XNET_XNQOSINFO_TARGET_CONTACTED;

        if (bFlags & 0x10)
        {
            pxnqosinfo->bFlags |= XNET_XNQOSINFO_TARGET_DISABLED;
        }

        if (cbData != 0)
        {
            memcpy(pQosCliInfo->_pbQos, pbData, cbData);
            pxnqosinfo->bFlags |= XNET_XNQOSINFO_DATA_RECEIVED;
        }

        IpQosCliSignal(pQosCli);

        pxnqosinfo->pbData = pQosCliInfo->_pbQos;
        pxnqosinfo->cbData = (WORD)cbData;

        IpQosCliInfoSetState(pQosCli, pQosCliInfo, QCI_STATE_DONE);
        return;
    }

    // Probe response

    UINT cProbesMax = pQosCli->_cProbes;

    if (pQosCliInfo->_cQosProbeXmit < cProbesMax)
    {
        cProbesMax = pQosCliInfo->_cQosProbeXmit;
    }

    if (pResp->_bSeq >= cProbesMax)
    {
        TraceSz7(qosWarn, "[DISCARD] %s/%d #%d: KeyExQosResp from %s:%d has bPktIdx (%d) out of bounds (%d)",
                 HexStr(pResp->_abNonce, sizeof(pResp->_abNonce)), pResp->_wId, pResp->_bSeq,
                 ipaSrc.Str(), NTOHS(ipportSrc), pResp->_bSeq, cProbesMax);
        return;
    }

    CQosProbe * pQosProbe = &pQosCliInfo->_pQosProbe[pResp->_bSeq];

    if ((bFlags & 1) == 0)
    {
        // First packet of the response pair

        if (pQosProbe->_liRecv1.QuadPart != 0)
        {
            QOSCLI_DISCARD("probe response pkt1 duplicated");
            return;
        }

        if (pQosProbe->_liRecv2.QuadPart != 0)
        {
            QOSCLI_DISCARD("probe response pkt1 after pkt2");
            return;
        }

        pQosProbe->_liRecv1 = liNow;

        DWORD dwRtt = IpQosTscToUsec(&liNow, &pQosProbe->_liXmit);
        DWORD dwSub = pResp->_dwUsec1;

        if (dwRtt < dwSub)
            dwSub = dwRtt;

        pQosProbe->_dwRtt1 = dwRtt - dwSub;
        return;
    }

    // Second packet of the response pair

    if (pQosProbe->_liRecv2.QuadPart != 0)
    {
        QOSCLI_DISCARD("probe response pkt2 duplicated");
        return;
    }

    pQosProbe->_liRecv2 = liNow;

    DWORD dwRtt = IpQosTscToUsec(&liNow, &pQosProbe->_liXmit);
    DWORD dwSub = pResp->_dwUsec1;

    if (dwRtt < dwSub)
        dwSub = dwRtt;

    dwRtt -= dwSub;

    dwSub = pResp->_dwUsec2;
    pQosProbe->_dwGapR = dwSub;

    if (dwRtt < dwSub)
        dwSub = dwRtt;

    pQosProbe->_dwRtt2 = dwRtt - dwSub;

    if (pQosProbe->_liRecv1.QuadPart == 0)
    {
        QOSCLI_DISCARD("probe response pkt2 without pkt1");
        return;
    }

    DWORD dwGapL = IpQosTscToUsec(&liNow, &pQosProbe->_liRecv1);

    pQosProbe->_dwGapL = dwGapL;

    dwSub = pQosProbe->_dwRtt2;

    if (dwGapL <= dwSub)
        dwSub = dwGapL;

    pQosProbe->_dwRtt2 -= dwSub;

    TraceSz7(qosTime, "%s/%d #%d: { Rtt1 %d Rtt2 %d GapR %d GapL %d }",
             HexStr(pQosCli->_abNonce, sizeof(pQosCli->_abNonce)), pResp->_wId, pResp->_bSeq,
             pQosProbe->_dwRtt1, pQosProbe->_dwRtt2, pQosProbe->_dwGapR, pQosProbe->_dwGapL);

    pQosCliInfo->_ipaDst    = ipaSrc;
    pQosCliInfo->_ipportDst = ipportSrc;

    Assert(pQosCliInfo->_cQosProbeRecv < pQosCliInfo->_cQosProbeXmit);

    pQosCliInfo->_cQosProbeRecv += 1;

    pxnqosinfo->bFlags |= XNET_XNQOSINFO_TARGET_CONTACTED;

    IpQosCliSignal(pQosCli);

    pxnqosinfo->cProbesRecv = (WORD)(BYTE)pQosCliInfo->_cQosProbeRecv;

    BYTE bState;

    if (pQosCliInfo->_cQosProbeRecv < pQosCli->_cProbeRecvReq && pQosCliInfo->_cQosProbeXmit < pQosCli->_cProbes)
        bState = QCI_STATE_PROBING;
    else
        bState = (BYTE)(((bFlags & 8) != 0) + QCI_STATE_GETDATA);

    IpQosCliInfoSetState(pQosCli, pQosCliInfo, bState);
    IpQosCliContinue(pQosCli);
}

#undef QOSCLI_DISCARD

#endif  // XNET_FEATURE_IPCFG
