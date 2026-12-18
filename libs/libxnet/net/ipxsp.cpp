// ---------------------------------------------------------------------------
// ipxsp.cpp
//
// XSP-layer helpers for the 5849 network stack: truncated HMAC, KeyEx
// attribute-chain verification and lookup, Diffie-Hellman g^X validity and
// per-packet IV derivation.
//
// Written 2026 - Team Resurgent
// SPDX-License-Identifier: GPL-3.0-or-later
// ---------------------------------------------------------------------------

#include "xnp.h"

#ifdef XNET_FEATURE_IPCFG

// ---------------------------------------------------------------------------
// XnHmac / XnHmacVerify
//
// HMAC-SHA1 over two buffers, truncated to cbHash bytes (10 on the wire).
// ---------------------------------------------------------------------------

void WINAPI CXnIp::XnHmac(const BYTE * pbKey, UINT cbKey, const BYTE * pbData1, UINT cbData1,
                   const BYTE * pbData2, UINT cbData2, BYTE * pbHash, UINT cbHash)
{
    BYTE abHash[XC_SERVICE_DIGEST_SIZE];

    Assert(cbHash <= sizeof(abHash));

    XcHMAC((BYTE *)pbKey, cbKey, (BYTE *)pbData1, cbData1, (BYTE *)pbData2, cbData2, abHash);

    memcpy(pbHash, abHash, cbHash);
}

BOOL WINAPI CXnIp::XnHmacVerify(const BYTE * pbKey, UINT cbKey, const BYTE * pbData1, UINT cbData1,
                         const BYTE * pbData2, UINT cbData2, const BYTE * pbHash, UINT cbHash)
{
    BYTE abHash[XC_SERVICE_DIGEST_SIZE];

    XcHMAC((BYTE *)pbKey, cbKey, (BYTE *)pbData1, cbData1, (BYTE *)pbData2, cbData2, abHash);

    Assert(cbHash >= 10);
    Assert(cbHash <= sizeof(abHash));

    return(memcmp(abHash, pbHash, cbHash) == 0);
}

// ---------------------------------------------------------------------------
// XnKeyExVerify / XnKeyExLookup
//
// A KeyEx payload is a chain of { _wType, _cbEnt, ... } entries.
// ---------------------------------------------------------------------------

BOOL WINAPI CXnIp::XnKeyExVerify(CKeyExHdr * pKeyExHdr, UINT cbKeyEx)
{
    while (cbKeyEx > 0)
    {
        if (cbKeyEx < sizeof(CKeyExHdr) || pKeyExHdr->_cbEnt < sizeof(CKeyExHdr) || cbKeyEx < pKeyExHdr->_cbEnt)
        {
            return(FALSE);
        }

        cbKeyEx    -= pKeyExHdr->_cbEnt;
        pKeyExHdr   = (CKeyExHdr *)((BYTE *)pKeyExHdr + pKeyExHdr->_cbEnt);
    }

    return(TRUE);
}

CKeyExHdr * WINAPI CXnIp::XnKeyExLookup(CKeyExHdr * pKeyExHdr, UINT cbKeyEx, WORD wType)
{
    Assert(XnKeyExVerify(pKeyExHdr, cbKeyEx));

    while (cbKeyEx > 0)
    {
        if (pKeyExHdr->_wType == wType)
        {
            return(pKeyExHdr);
        }

        cbKeyEx    -= pKeyExHdr->_cbEnt;
        pKeyExHdr   = (CKeyExHdr *)((BYTE *)pKeyExHdr + pKeyExHdr->_cbEnt);
    }

    return(NULL);
}

// ---------------------------------------------------------------------------
// XnKeyExDhGXIsInvalid
//
// A peer's g^X is rejected if it is 0 or 1, or if it is >= (p - 1).
// ---------------------------------------------------------------------------

BOOL WINAPI CXnIp::XnKeyExDhGXIsInvalid(const BYTE * pbDhGX)
{
    UINT i;

    if (pbDhGX[0] < 2)
    {
        for (i = 1; i < CBDHG1; ++i)
        {
            if (pbDhGX[i] != 0)
            {
                break;
            }
        }

        if (i == CBDHG1)
        {
            return(TRUE);
        }
    }

    const DWORD * pdwMod = (const DWORD *)g_abOakleyGroup1ModIntel;
    const DWORD * pdwGX  = (const DWORD *)pbDhGX;
    UINT          idw    = CBDHG1 / sizeof(DWORD) - 1;

    while (idw > 0)
    {
        if (pdwMod[idw] != pdwGX[idw])
        {
            return(pdwMod[idw] < pdwGX[idw]);
        }

        --idw;
    }

    Assert(pdwMod[0] > 0);

    return(pdwMod[0] - 1 <= pdwGX[0]);
}

// ---------------------------------------------------------------------------
// CXnIp::IpCalcIvAtSeq
//
// Derives the DES CBC IV for a packet from the base IV and its sequence number.
// ---------------------------------------------------------------------------

void CXnIp::IpCalcIvAtSeq(const BYTE * pbIv, DWORD dwSeq, BYTE * pbIvOut)
{
    const DWORD * pdwIv  = (const DWORD *)pbIv;
    DWORD *       pdwOut = (DWORD *)pbIvOut;
    ULONGLONG     ullLo  = (ULONGLONG)pdwIv[0] * dwSeq;
    ULONGLONG     ullHi  = (ULONGLONG)pdwIv[1] * dwSeq;

    pdwOut[0] = (DWORD)(ullHi >> 32) ^ (DWORD)ullLo;
    pdwOut[1] = (DWORD)ullHi         ^ (DWORD)(ullLo >> 32);
}


// ---------------------------------------------------------------------------
// XSP transmit / receive
//
// 5849 secures a packet by wrapping it in XSP: a UDP-shaped packet on port 3074
// whose payload is DES encrypted and whose 12 byte tail carries the low
// sequence word and a truncated HMAC.  The security parameters index of the
// peer doubles as its secure IP address.
// ---------------------------------------------------------------------------

#define XSP_PORT                HTONS(3074)     // stored on the wire as 0x020C
#define XSP_BROADCAST_SRC       0x01000000      // 0.0.0.1: source address of every XSP packet

#ifndef IPCS_PPPOE_BOUND
#define IPCS_PPPOE_BOUND        0x16
#endif

#define TICKS_NONE              0xFFFFFFFF

// ---------------------------------------------------------------------------
// CXnIp::IpFillHdr / IpFillAndXmit
// ---------------------------------------------------------------------------

void CXnIp::IpFillHdr(CPacket * ppkt, CIpAddr ipaDst, BYTE bProtocol)
{
    ICHECK(IP, USER|UDPC|SDPC);
    Assert(ppkt->IsIp());
    Assert(ppkt->GetHdrOptLen() == 0);

    CIpHdr * pIpHdr = ppkt->GetIpHdr();
    pIpHdr->SetHdrLen(sizeof(CIpHdr));
    pIpHdr->_bTos       = cfgIpDefaultTos;
    pIpHdr->_wLen       = 0;
    pIpHdr->_wId        = HTONS(GetNextDgramId());
    pIpHdr->_wFragOff   = 0;
    pIpHdr->_bTtl       = cfgIpDefaultTtl;
    pIpHdr->_ipaSrc     = 0;
    pIpHdr->_bProtocol  = bProtocol;
    pIpHdr->_ipaDst     = ipaDst;
}

void CXnIp::IpFillAndXmit(CPacket * ppkt, CIpAddr ipaDst, BYTE bProtocol, CRouteEntry ** pprte)
{
    IpFillHdr(ppkt, ipaDst, bProtocol);
    RaiseToDpc();
    IpXmit(ppkt, pprte);
}

// ---------------------------------------------------------------------------
// CXnIp::IpXmit
// ---------------------------------------------------------------------------

void CXnIp::IpXmit(CPacket * ppkt, CRouteEntry ** pprte)
{
    ICHECK(IP, UDPC|SDPC);
    Assert(ppkt->IsIp());

    CIpHdr * pIpHdr = ppkt->GetIpHdr();
    CIpAddr  ipaDst = pIpHdr->_ipaDst;

    if (ipaDst.IsLoopback() || ipaDst == _ipa)
    {
        Assert(!ppkt->IsXsp());
        pIpHdr->_ipaSrc = ipaDst;
        IpXmitIp(ppkt, pprte);
        return;
    }

    if (!ppkt->IsXsp())
    {
        if (cfgFlags & XNET_STARTUP_BYPASS_SECURITY)
        {
            ppkt->SetFlags(PKTF_XMIT_INSECURE);
        }

        if (ppkt->TestFlags(PKTF_XMIT_INSECURE))
        {
            pIpHdr->_ipaSrc = _ipa;
            IpXmitIp(ppkt, pprte);
            return;
        }

        TraceSz1(pktWarn, "[DISCARD] %s is not a registered secure address", ipaDst.Str());
    }
    else
    {
        if (ipaDst.IsBroadcast())
        {
            IpXmitXsp(ppkt, NULL, NULL);
            return;
        }

        CSecReg * pSecReg = SecRegLookup(ipaDst);

        if (pSecReg != NULL && !pSecReg->IsTerm())
        {
            if (!pSecReg->IsXmitReady())
            {
                SecRegEnqueue(pSecReg, ppkt);
                return;
            }

            IpXmitXsp(ppkt, pSecReg, pprte);
            return;
        }

        TraceSz1(pktWarn, "[DISCARD] %s is not a registered secure address", ipaDst.Str());
    }

    EnetXmit(ppkt, 0);
}

// ---------------------------------------------------------------------------
// CXnIp::IpXmitXsp
//
// Builds the XSP header and tail around a packet allocated with an XSP type,
// encrypts the data and signs it.  pSecReg == NULL means LAN broadcast.
// ---------------------------------------------------------------------------

void CXnIp::IpXmitXsp(CPacket * ppkt, CSecReg * pSecReg, CRouteEntry ** pprte)
{
    ICHECK(IP, UDPC|SDPC);
    Assert(ppkt->IsIp() && ppkt->IsXsp());

    CIpHdr *    pIpHdr    = ppkt->GetIpHdr();
    CXspHdr *   pXspHdr   = (CXspHdr *)ppkt->GetIpHdrNext();
    CXspTail *  pXspTail  = ppkt->GetXspTail();
    CEnetHdr *  pEnetHdr  = ppkt->GetEnetHdr();
    BYTE *      pbKeySha;
    BYTE *      pbKeyDes;
    BYTE *      pbIv;
    UINT        cbKeyDes;
    DWORD       dwSeq;
    UINT        cbDat, cbTex, cbTov, cbTvo, cbVoi;
    BYTE        abIv[8];

    if (pSecReg == NULL)
    {
        ppkt->SetFlags(PKTF_XMIT_FRAME);
        pEnetHdr->_eaSrc    = _ea;
        memset(&pEnetHdr->_eaDst, 0xFF, sizeof(pEnetHdr->_eaDst));
        pEnetHdr->_wType    = ENET_TYPE_IP;
        pIpHdr->_ipaSrc     = XSP_BROADCAST_SRC;

        Assert(pIpHdr->_ipaDst.IsBroadcast());

        pXspHdr->_ipportSrc      = XSP_PORT;
        pXspHdr->_ipportDst      = XSP_PORT;
        pXspHdr->_dwSpiAndFlags  = 0;

        Rand((BYTE *)&dwSeq, sizeof(dwSeq));
        dwSeq = (dwSeq << 16) | (dwSeq & 0xFFFF);

        pbKeySha = _abKeyShaLan;
        pbKeyDes = _abKeyDesLan;
        pbIv     = _abIvLan;
        cbKeyDes = sizeof(_abKeyDesLan);
    }
    else
    {
        pIpHdr->_ipaSrc     = XSP_BROADCAST_SRC;
        pXspHdr->_ipportSrc = XSP_PORT;
        ppkt->SetFlags(PKTF_XMIT_FRAME);
        memcpy(&pEnetHdr->_eaDst, pSecReg->_xnaddr.abEnet, sizeof(pEnetHdr->_eaDst));
        pEnetHdr->_eaSrc    = _ea;
        pEnetHdr->_wType    = ENET_TYPE_IP;

        Assert(pSecReg->_ipaDst != 0 && pSecReg->_ipportDst != 0);

        pSecReg->_dwSeqXmit += 1;
        pSecReg->_dwTickXmit = TimerTick();
        dwSeq                = pSecReg->_dwSeqXmit;

        pIpHdr->_ipaDst          = pSecReg->_ipaDst;
        pXspHdr->_ipportDst      = pSecReg->_ipportDst;
        pXspHdr->_dwSpiAndFlags  = pSecReg->_dwSpiXmit;

        pbKeySha = pSecReg->_abKeyShaXmit;
        pbKeyDes = pSecReg->_abKeyDesXmit;
        cbKeyDes = pSecReg->_cbKeyDesXmit;
        pbIv     = pSecReg->_abIvXmit;
    }

    pXspTail->_wSeqLo = (WORD)dwSeq;
    ppkt->SetSeqHi(dwSeq >> 16);

    Assert(pIpHdr->GetHdrLen() == sizeof(CIpHdr));

    // GetXspInfo records the flag byte in the low byte of the SPI word and, for packets
    // carrying both data and voice, the data length in the byte before the tail.

    ppkt->GetXspInfo(&cbDat, &cbTex, &cbTov, &cbTvo, &cbVoi, (BYTE *)&pXspHdr->_dwSpiAndFlags, (BYTE *)pXspTail - 1);

    Assert(pXspHdr->_dwSpiAndFlags != 0);
    Assert(ppkt->GetCb() == sizeof(CIpHdr) + sizeof(CXspHdr) + cbDat + (cbVoi - cbTov) + cbTvo + sizeof(CXspTail));

    pIpHdr->_bProtocol = IPPROTOCOL_UDP;

    BYTE * pbDat = (BYTE *)pXspHdr + sizeof(CXspHdr);

    // Zero the part of the pad which is not occupied by the port bytes

    if (cbTov < cbTex)
    {
        memset(pbDat + (cbDat - cbTex), 0, cbTex - cbTov);
    }

    if (cbDat != 0)
    {
        IpCalcIvAtSeq(pbIv, dwSeq, abIv);
        Assert(cbDat == ROUNDUP8(cbDat));
        CryptDes(XC_SERVICE_ENCRYPT, pbKeyDes, cbKeyDes, abIv, pbDat, cbDat);
    }

    pXspTail->_wSeqHi         = (WORD)(dwSeq >> 16);
    pXspTail->_dwSpiAndFlags  = pXspHdr->_dwSpiAndFlags;
    pXspTail->_dwZero         = 0;

    XnHmac(pbKeySha, 16, pbDat + cbDat, ((cbTvo - cbTov) + 11 + cbVoi) & ~3,
           pbDat, cbDat, pXspTail->_abHash, XSP_HASH_LEN);

    IpXmitIp(ppkt, pprte);
}

// ---------------------------------------------------------------------------
// CXnIp::IpXmitIp
// ---------------------------------------------------------------------------

void CXnIp::IpXmitIp(CPacket * ppkt, CRouteEntry ** pprte)
{
    ICHECK(IP, UDPC|SDPC);
    Assert(ppkt->IsIp());

    CIpHdr *        pIpHdr   = ppkt->GetIpHdr();
    CIpAddr         ipaDst   = pIpHdr->_ipaDst;
    UINT            cbHdrLen = pIpHdr->GetHdrLen();
    UINT            cbLen    = ppkt->GetCb();
    UINT            uiType;
    UINT            uiChecksum;
    CPseudoHeader   ph;

    Assert(pIpHdr->_ipaSrc != 0 || _ipa == 0);
    Assert(pIpHdr->_ipaDst != 0);
    Assert(cbLen >= cbHdrLen);

    pIpHdr->_wChecksum = 0;
    pIpHdr->_wLen      = HTONS(cbLen);
    pIpHdr->_wChecksum = (WORD)~tcpipxsum(0, pIpHdr, cbHdrLen);

    uiType = ppkt->GetType();

    if (uiType >= PKTF_TYPE_UDP)
    {
        CUdpHdr * pUdpHdr   = (CUdpHdr *)((BYTE *)pIpHdr + cbHdrLen);
        ph._ipaSrc          = pIpHdr->_ipaSrc;
        ph._ipaDst          = ipaDst;
        ph._bZero           = 0;
        ph._bProtocol       = IPPROTOCOL_UDP;
        ph._wLen            = HTONS(cbLen - cbHdrLen);
        pUdpHdr->_wChecksum = 0;
        pUdpHdr->_wLen      = ph._wLen;
        uiChecksum          = ~tcpipxsum(tcpipxsum(0, &ph, sizeof(ph)), pUdpHdr, cbLen - cbHdrLen);
        pUdpHdr->_wChecksum = uiChecksum - (uiChecksum == 0);
    }
    else if (uiType == PKTF_TYPE_TCP)
    {
        CTcpHdr * pTcpHdr   = (CTcpHdr *)((BYTE *)pIpHdr + cbHdrLen);
        ph._ipaSrc          = pIpHdr->_ipaSrc;
        ph._ipaDst          = ipaDst;
        ph._bZero           = 0;
        ph._bProtocol       = IPPROTOCOL_TCP;
        ph._wLen            = HTONS(cbLen - cbHdrLen);
        pTcpHdr->_wUrgent   = 0;        // RXDK: CTcpInfo does not cover the urgent pointer
        pTcpHdr->_wChecksum = 0;
        pTcpHdr->_wChecksum = ~tcpipxsum(tcpipxsum(0, &ph, sizeof(ph)), pTcpHdr, cbLen - cbHdrLen);
    }

    if (    !ppkt->TestFlags(PKTF_XMIT_FRAME)
        &&   ipaDst != _ipa
        &&  !ipaDst.IsLoopback()
        &&  !ipaDst.IsBroadcast()
        &&  !ipaDst.IsMulticast())
    {
        if (_bConfigState == IPCS_PPPOE_BOUND)
        {
            // Carry the packet in the PPPoE session: [ENET][PPPoE 6][PPP protocol 2][IP]

            ppkt->SetFlags(PKTF_PPP);

            BYTE * pbLink = (BYTE *)ppkt->GetEnetHdr();
            CEnetHdr * pEnetHdr = (CEnetHdr *)pbLink;

            pEnetHdr->_eaDst    = _eaPppoeServer;
            pEnetHdr->_eaSrc    = _ea;
            pEnetHdr->_wType    = _wPppoeSessionType;

            pbLink[14] = 0x11;                                  // PPPoE version / type
            pbLink[15] = 0x00;                                  // PPPoE code (session data)
            *(WORD *)&pbLink[16] = _wPppoeSessionId;
            *(WORD *)&pbLink[18] = HTONS(ppkt->GetCb() + 2);    // PPPoE length includes the protocol word
            *(WORD *)&pbLink[20] = HTONS(0x0021);               // PPP protocol: IP
        }
        else
        {
            CRouteEntry * prte = pprte ? *pprte : NULL;

            if (prte != NULL)
            {
                Assert(prte->_ipaDst == (ipaDst & prte->_ipaMask));
            }

            if (prte == NULL || prte->IsOrphan())
            {
                if (prte)
                {
                    RouteRelease(prte);
                }

                prte = RouteLookup(ipaDst);

                if (pprte)
                {
                    *pprte = prte;
                }

                if (prte == NULL)
                {
                    TraceSz1(pktWarn, "[DISCARD] No route found to %s", ipaDst.Str());
                    EnetXmit(ppkt, 0);
                    return;
                }
            }

            if (!prte->IsLocal())
            {
                ipaDst = prte->_ipaNext;
            }

            if (pprte == NULL)
            {
                RouteRelease(prte);
            }
        }
    }

    EnetXmit(ppkt, ipaDst);
}

// ---------------------------------------------------------------------------
// CXnIp::IpDecrypt
//
// Authenticates and decrypts an XSP packet we transmitted ourselves (using the
// transmit keys) so that it can be retransmitted or inspected.
// ---------------------------------------------------------------------------

BOOL CXnIp::IpDecrypt(CPacket * ppkt, CIpAddr ipaDst)
{
    Assert(ppkt->IsXsp());

    CSecReg * pSecReg = SecRegLookup(ipaDst);

    if (pSecReg == NULL)
    {
        TraceSz1(pktWarn, "IpDecrypt: %s is not a registered secure address", ipaDst.Str());
        return(FALSE);
    }

    if (!pSecReg->IsXmitReady())
    {
        TraceSz1(pktWarn, "IpDecrypt: %s is not ready for transmit", ipaDst.Str());
        return(FALSE);
    }

    BYTE *      pbIpHdrNext = ppkt->GetIpHdrNext();
    CXspHdr *   pXspHdr     = (CXspHdr *)pbIpHdrNext;
    CXspTail *  pXspTail    = ppkt->GetXspTail();
    UINT        cbDat, cbTex, cbTov, cbTvo, cbVoi;
    BYTE        abIv[8];
    BYTE        abHash[XSP_HASH_LEN];

    ppkt->GetXspInfo(&cbDat, &cbTex, &cbTov, &cbTvo, &cbVoi, NULL, NULL);

    DWORD   dwSeq = MAKELONG(pXspTail->_wSeqLo, ppkt->GetSeqHi());
    BYTE *  pbDat = pbIpHdrNext + sizeof(CXspHdr);

    memcpy(abHash, pXspTail->_abHash, sizeof(abHash));

    pXspTail->_wSeqHi        = (WORD)ppkt->GetSeqHi();
    pXspTail->_dwSpiAndFlags = pXspHdr->_dwSpiAndFlags;
    pXspTail->_dwZero        = 0;

    if (!XnHmacVerify(pSecReg->_abKeyShaXmit, 16, pbDat + cbDat, ((cbTvo - cbTov) + 11 + cbVoi) & ~3,
                      pbDat, cbDat, abHash, XSP_HASH_LEN))
    {
        TraceSz(pktWarn, "IpDecrypt: packet failed to authenticate");
        return(FALSE);
    }

    if (cbDat != 0)
    {
        if ((cbDat & 7) != 0)
        {
            return(FALSE);
        }

        IpCalcIvAtSeq(pSecReg->_abIvXmit, dwSeq, abIv);
        CryptDes(XC_SERVICE_DECRYPT, pSecReg->_abKeyDesXmit, pSecReg->_cbKeyDesXmit, abIv, pbDat, cbDat);
    }

    return(TRUE);
}

// ---------------------------------------------------------------------------
// CXnIp::IpRecvXsp
//
// Handles a UDP packet received on the XSP port.  A zero SPI marks a key
// exchange packet; otherwise the packet is authenticated, decrypted and
// dispatched to the security message layer or to the UDP / TCP sockets.
// The low byte of the SPI word describes how the payload is laid out:
//
//   bits 5-7  padding bytes at the end of the data
//   bits 0-4  0 = security message, 1 = TCP, 4 = UDP, 7 / 10 / 13 = voice variants,
//             plus 0..2 selecting 0, 2 or 4 bytes of port information
// ---------------------------------------------------------------------------

void CXnIp::IpRecvXsp(CPacket * ppkt, CIpHdr * pIpHdr, CXspHdr * pXspHdr, UINT cbLen)
{
    Assert(ppkt->IsIp() && ppkt->IsUdp() && !ppkt->IsXsp());
    Assert(!ppkt->TestFlags(PKTF_PAD_MASK|PKTF_VDPBOTH|PKTF_DAT_MASK|PKTF_TVO_MASK));

    if (pIpHdr->_ipaSrc == 0)
        return;

    if (cbLen < sizeof(CXspHdr))
        return;

    cbLen -= sizeof(CXspHdr);

    if (pXspHdr->_dwSpiAndFlags == 0)
    {
        if (!ppkt->TestFlags(PKTF_RECV_BROADCAST|PKTF_RECV_LOOPBACK))
        {
            IpRecvKeyEx(ppkt, pIpHdr->_ipaSrc, pXspHdr->_ipportSrc, (CKeyExHdr *)((BYTE *)pXspHdr + sizeof(CXspHdr)), cbLen);
            return;
        }

        TraceSz1(pktWarn, "[DISCARD] KeyEx packet received via %s",
                 ppkt->TestFlags(PKTF_RECV_BROADCAST) ? "broadcast" : "loopback");
        return;
    }

    ppkt->SetType(PKTF_TYPE_XSP);

    DWORD   dwSpi = pXspHdr->_dwSpiAndFlags & 0xFFFFFF00;

    if (cbLen < sizeof(CXspTail))
        return;

    CSecReg *   pSecReg     = NULL;
    BOOL        fBroadcast  = (pIpHdr->_ipaDst == 0xFFFFFFFF);
    DWORD       dwSeqDelta  = 0;
    CXspTail *  pXspTail    = ppkt->GetXspTail();
    DWORD       dwSeq;
    BYTE *      pbDat       = (BYTE *)pXspHdr + sizeof(CXspHdr);
    BYTE *      pbKeySha;
    BYTE *      pbKeyDes;
    BYTE *      pbIv;
    UINT        cbKeyDes;

    if (!fBroadcast)
    {
        pSecReg = SecRegLookup(dwSpi);

        if (pSecReg == NULL || pSecReg->_bState < SR_STATE_RESPSENT)
            return;

        // Extend the 16-bit sequence number received to 32 bits relative to the window

        DWORD dwSeqLo = pXspTail->_wSeqLo;

        if (dwSeqLo < (WORD)pSecReg->_dwSeqRecv)
            dwSeqLo += 0x10000;

        dwSeq      = dwSeqLo + (pSecReg->_dwSeqRecv & 0xFFFF0000);
        dwSeqDelta = dwSeq - pSecReg->_dwSeqRecv;

        if (dwSeqDelta > 0x1000)
            return;

        if (dwSeqDelta < 32 && (pSecReg->_dwSeqMask & (1 << dwSeqDelta)) != 0)
            return;

        pbKeySha = pSecReg->_abKeyShaRecv;
        pbKeyDes = pSecReg->_abKeyDesRecv;
        cbKeyDes = pSecReg->_cbKeyDesRecv;
        pbIv     = pSecReg->_abIvRecv;
    }
    else
    {
        if (dwSpi != 0)
            return;

        pbKeySha = _abKeyShaLan;
        pbKeyDes = _abKeyDesLan;
        pbIv     = _abIvLan;
        dwSeq    = MAKELONG(pXspTail->_wSeqLo, pXspTail->_wSeqLo);
        cbKeyDes = sizeof(_abKeyDesLan);
    }

    ppkt->SetSeqHi(dwSeq >> 16);

    // Decode the layout of the packet from the flag byte

    BYTE    bFlags      = pXspHdr->_bFlags;
    BYTE    bKind       = bFlags & 0x1F;
    UINT    cbTex       = bFlags >> 5;
    UINT    cbDat;
    UINT    cbTov       = 0;
    UINT    cbTvo       = 0;
    UINT    cbVoi       = 0;
    UINT    uiTvoCode   = 0;
    DWORD   dwNewFlags;

    if (bKind > 15)
        return;

    if (bKind == 0)
    {
        dwNewFlags  = (cbTex << PKTF_PAD_SHIFT) | PKTF_TYPE_XSP;
        cbDat       = cbLen - sizeof(CXspTail);
    }
    else
    {
        uiTvoCode   = (bKind - 1) % 3;
        bKind      -= uiTvoCode;
        dwNewFlags  = (cbTex << PKTF_PAD_SHIFT) | (uiTvoCode << PKTF_TVO_SHIFT);
        cbTvo       = uiTvoCode * 2;

        if (bKind == 1)
        {
            dwNewFlags |= PKTF_TYPE_XSP_5;
            cbTvo      += 12;
        }

        cbTov = (cbTex < cbTvo) ? cbTex : cbTvo;

        if (cbLen < (cbTvo - cbTov) + sizeof(CXspTail) + cbTex)
            return;

        cbDat = (cbTov - cbTvo) - sizeof(CXspTail) + cbLen;

        if (bKind == 4)
        {
            dwNewFlags |= PKTF_TYPE_XSP_6;
        }
        else if (bKind > 6)
        {
            dwNewFlags |= PKTF_TYPE_VDP;

            if (bKind == 7)
            {
                UINT cbDatQuads = *((BYTE *)pXspTail - 1);
                UINT cbDatBytes = cbDatQuads * 8;

                dwNewFlags |= (cbDatQuads << 8) | PKTF_VDPBOTH;

                if (cbLen < (cbTvo - cbTov) + sizeof(CXspTail) + 1 + cbDatBytes)
                    return;

                cbVoi = (cbTov - cbTvo) - cbDatBytes - sizeof(CXspTail) + cbLen;
                cbDat = cbDatBytes;
            }
            else if (bKind == 10)
            {
                cbVoi = cbDat;
                cbDat = 0;
            }
            else if (bKind != 13)
            {
                // unreachable for valid flag bytes (kinds are 1, 4, 7, 10 or 13 here)
            }
        }
    }

    UINT cbRest = (cbVoi - cbTov) + cbTvo;

    if ((cbDat & 7) != 0 || cbTex > cbDat || cbLen != cbRest + sizeof(CXspTail) + cbDat)
    {
        TraceSz(pktWarn, "[DISCARD] Secure packet is malformed");
        return;
    }

    ppkt->SetFlags(dwNewFlags);

    if (fBroadcast && (cbVoi - ((dwNewFlags & PKTF_VDPBOTH) ? 1 : 0)) != 8)
    {
        TraceSz3(pktWarn, "[DISCARD] Secure broadcast packet is malformed (%d,%d,%d)", bKind, cbDat, cbVoi);
        return;
    }

    // Authenticate the packet.  The tail is signed with the sequence number, SPI and flags
    // in place of the hash, so restore those before verifying.

    BYTE abHash[XSP_HASH_LEN];

    memcpy(abHash, pXspTail->_abHash, sizeof(abHash));

    pXspTail->_wSeqHi        = (WORD)(dwSeq >> 16);
    pXspTail->_dwSpiAndFlags = pXspHdr->_dwSpiAndFlags;
    pXspTail->_dwZero        = 0;

    if (!XnHmacVerify(pbKeySha, 16, pbDat + cbDat, (cbRest + 11) & ~3, pbDat, cbDat, abHash, XSP_HASH_LEN))
    {
        if (fBroadcast)
        {
            // Note whether the broadcasting title is older or newer than we are

            DWORD * pdwVer = (DWORD *)(pbDat + (cbTvo - cbTov) + cbDat);
            PXBEIMAGE_CERTIFICATE pCert = XeImageHeader()->Certificate;

            if (pdwVer[0] == pCert->TitleID)
            {
                if (pdwVer[1] < pCert->Version)
                    _dwBroadcastVersionStatus |= 1;
                else if (pdwVer[1] > pCert->Version)
                    _dwBroadcastVersionStatus |= 2;
            }
        }

        TraceSz(pktWarn, "[DISCARD] Secure packet failed to authenticate");
        return;
    }

    if (cbDat != 0)
    {
        BYTE abIv[8];

        IpCalcIvAtSeq(pbIv, dwSeq, abIv);
        CryptDes(XC_SERVICE_DECRYPT, pbKeyDes, cbKeyDes, abIv, pbDat, cbDat);

        // The padding which is not occupied by port bytes must be zero

        if (cbTov < cbTex)
        {
            BYTE * pbPad = pbDat + cbDat - cbTov;
            UINT   cbPad = cbTex - cbTov;

            while (cbPad > 0 && *--pbPad == 0)
                cbPad--;

            if (cbPad != 0)
                return;
        }
    }

    if (!fBroadcast)
    {
        // Record the sequence number in the replay window

        if (dwSeqDelta < 32)
        {
            DWORD dwBit = 1 << dwSeqDelta;
            Assert((pSecReg->_dwSeqMask & dwBit) == 0);
            pSecReg->_dwSeqMask |= dwBit;
        }
        else
        {
            if (dwSeqDelta < 63)
                pSecReg->_dwSeqMask = (pSecReg->_dwSeqMask >> (dwSeqDelta - 31)) | 0x80000000;
            else
                pSecReg->_dwSeqMask = 0x80000000;

            pSecReg->_dwSeqRecv += dwSeqDelta - 31;
        }

        if (pSecReg->_bState < SR_STATE_READY)
        {
            Assert(pSecReg->_bState == SR_STATE_INITWAIT || pSecReg->_bState == SR_STATE_RESPSENT);
            pSecReg->_bState = SR_STATE_READY;
            TimerSet(&pSecReg->_timer, TIMER_INFINITE);
            SecRegXmitQueue(pSecReg);
        }

        pIpHdr->_ipaSrc       = pSecReg->_dwSpiRecv;
        pSecReg->_dwTickRecv  = TimerTick();
    }

    if (bKind == 0)
    {
        IpRecvSecMsg(ppkt, pSecReg, dwSeq, (CSecMsgHdr *)pbDat, cbDat - cbTex);
        return;
    }

    // Recover the ports: none (both 1000), one byte each relative to 1000, or two full words

    CIpPort ipportSrc, ipportDst;

    if (uiTvoCode == 0)
    {
        ipportSrc = ipportDst = HTONS(1000);
    }
    else
    {
        BYTE * pbPorts = pbDat + cbDat - cbTov;

        if (uiTvoCode == 1)
        {
            ipportSrc = HTONS(pbPorts[0] + 1000);
            ipportDst = HTONS(pbPorts[1] + 1000);
        }
        else
        {
            Assert(uiTvoCode == 2);
            ipportSrc = *(CIpPort *)&pbPorts[0];
            ipportDst = *(CIpPort *)&pbPorts[2];
        }
    }

    if (ipportSrc == 0 || ipportDst == 0)
    {
        TraceSz1(pktWarn, "[DISCARD] Secure inbound %s packet has a zero port",
                 (ppkt->GetType() == PKTF_TYPE_UDP || ppkt->GetType() == PKTF_TYPE_XSP_6) ? "UDP" : "TCP");
        return;
    }

    UINT uiType = ppkt->GetType();

    if (uiType == PKTF_TYPE_TCP || uiType == PKTF_TYPE_XSP_5)
    {
        // The 12 bytes before the tail are TCP header bytes 4..15; options follow in the data.

        BYTE * pbTcp    = (BYTE *)pXspTail - 12;
        UINT   cbHdrLen = (pbTcp[8] >> 2) & 0x3C;

        if (cbHdrLen < sizeof(CTcpHdr) || (cbDat - cbTex) + sizeof(CTcpHdr) < cbHdrLen)
        {
            TraceSz2(pktWarn, "[DISCARD] Secure inbound TCP header is invalid (%d,%d)",
                     cbHdrLen < sizeof(CTcpHdr), (cbDat - cbTex) + sizeof(CTcpHdr) < cbHdrLen);
            return;
        }

        UINT cbOpt = cbHdrLen - sizeof(CTcpHdr);

        TcpRecv(ppkt, pIpHdr, ipportSrc, ipportDst, pbTcp, pbDat + cbOpt, (cbDat - cbOpt) - cbTex);
        return;
    }

    Assert(uiType == PKTF_TYPE_XSP_6 || uiType == PKTF_TYPE_UDP || uiType == PKTF_TYPE_VDP);

    UdpRecv(ppkt, pIpHdr, ipportSrc, ipportDst, pbDat, cbDat - cbTex, pbDat + (cbTvo - cbTov) + cbDat,
            cbVoi - ((dwNewFlags & PKTF_VDPBOTH) ? 1 : 0));
}


// ---------------------------------------------------------------------------
// CXnIp::IpRecvUdp / IpRecvTcp
//
// Plain (non-XSP) transport receive.  UDP packets for the XSP port are handed to
// IpRecvXsp; everything else must be DHCP, DNS or (if security is bypassed) data
// for a socket.
// ---------------------------------------------------------------------------

void CXnIp::IpRecvUdp(CPacket * ppkt, CIpHdr * pIpHdr, CUdpHdr * pUdpHdr, UINT cbLen)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(ppkt->IsIp() && ppkt->IsUdp() && !ppkt->IsXsp());

    if (    cbLen < sizeof(CUdpHdr)
        ||  pUdpHdr->GetLen() != cbLen
        ||  pUdpHdr->_ipportDst == 0
        ||  pUdpHdr->_ipportSrc == 0)
    {
        TraceSz4(pktWarn, "[DISCARD] UDP header is invalid (%d,%d,%d,%d)",
                 cbLen < sizeof(CUdpHdr), pUdpHdr->GetLen() != cbLen,
                 pUdpHdr->_ipportDst == 0, pUdpHdr->_ipportSrc == 0);
        return;
    }

    if (pUdpHdr->_ipportDst == XSP_PORT || pUdpHdr->_ipportDst == _ipportXsp)
    {
        IpRecvXsp(ppkt, pIpHdr, (CXspHdr *)pUdpHdr, cbLen);
        return;
    }

    if (pIpHdr->_ipaDst == IPADDR_SECURE_DEFAULT)
    {
        TraceSz5(pktWarn, "[DISCARD] UDP packet from %s:%d to %s:%d but my IP is %s",
                 pIpHdr->_ipaSrc.Str(), NTOHS(pUdpHdr->_ipportSrc),
                 pIpHdr->_ipaDst.Str(), NTOHS(pUdpHdr->_ipportDst),
                 _ipa ? _ipa.Str() : "not yet acquired");
        return;
    }

    if (!ppkt->TestFlags(PKTF_RECV_LOOPBACK))
    {
        if (pUdpHdr->_wChecksum)
        {
            CPseudoHeader ph;
            ph._ipaSrc    = pIpHdr->_ipaSrc;
            ph._ipaDst    = pIpHdr->_ipaDst;
            ph._bZero     = 0;
            ph._bProtocol = IPPROTOCOL_UDP;
            ph._wLen      = pUdpHdr->_wLen;

            Assert(cbLen == NTOHS(ph._wLen));

            if (tcpipxsum(tcpipxsum(0, &ph, sizeof(CPseudoHeader)), pUdpHdr, cbLen) != 0xFFFF)
            {
                TraceSz(pktWarn, "[DISCARD] UDP header checksum failed");
                return;
            }
        }

        if (pUdpHdr->_ipportDst == DHCP_CLIENT_PORT)
        {
            TraceSz(pktRecv, "[DHCPRECV]");
            IpRecvDhcp(ppkt, pUdpHdr, cbLen - sizeof(CUdpHdr));
            return;
        }

        if (pUdpHdr->_ipportDst == DNS_CLIENT_PORT)
        {
            TraceSz(pktRecv, "[DNSRECV]");
            IpRecvDns(ppkt, pUdpHdr, cbLen - sizeof(CUdpHdr));
            return;
        }

        if (!(cfgFlags & XNET_STARTUP_BYPASS_SECURITY))
        {
            TraceSz3(pktRecv, "[DISCARD] Insecure inbound UDP packet from %s:%d to %s:%d",
                     pIpHdr->_ipaSrc.Str(), NTOHS(pUdpHdr->_ipportSrc), pIpHdr->_ipaDst.Str());
            return;
        }
    }

    if (pIpHdr->_ipaSrc == 0)
    {
        TraceSz1(pktWarn, "[DISCARD] Insecure inbound UDP packet has source address %s", pIpHdr->_ipaSrc.Str());
        return;
    }

    UdpRecv(ppkt, pIpHdr, pUdpHdr->_ipportSrc, pUdpHdr->_ipportDst, (BYTE *)(pUdpHdr + 1),
            cbLen - sizeof(CUdpHdr), NULL, 0);
}

void CXnIp::IpRecvTcp(CPacket * ppkt, CIpHdr * pIpHdr, CTcpHdr * pTcpHdr, UINT cbLen)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(ppkt->IsIp() && ppkt->IsTcp() && !ppkt->IsXsp());

    if (ppkt->TestFlags(PKTF_RECV_BROADCAST) || pIpHdr->_ipaDst.IsBroadcast())
    {
        TraceSz(pktRecv, "[DISCARD] Insecure inbound TCP packet with broadcast destination address");
        return;
    }

    UINT cbHdrLen;

    if (    cbLen < sizeof(CTcpHdr)
        || (cbHdrLen = pTcpHdr->GetHdrLen()) < sizeof(CTcpHdr)
        ||  cbHdrLen > cbLen
        ||  pTcpHdr->_ipportDst == 0
        ||  pTcpHdr->_ipportSrc == 0)
    {
        TraceSz5(pktWarn, "[DISCARD] Insecure inbound TCP header is invalid (%d,%d,%d,%d,%d)",
                 cbLen < sizeof(CTcpHdr), cbHdrLen < sizeof(CTcpHdr),
                 cbHdrLen > cbLen, pTcpHdr->_ipportDst == 0, pTcpHdr->_ipportSrc == 0);
        return;
    }

    if (!ppkt->TestFlags(PKTF_RECV_LOOPBACK))
    {
        CPseudoHeader ph;
        ph._ipaSrc    = pIpHdr->_ipaSrc;
        ph._ipaDst    = pIpHdr->_ipaDst;
        ph._bZero     = 0;
        ph._bProtocol = IPPROTOCOL_TCP;
        ph._wLen      = HTONS((WORD)cbLen);

        if (tcpipxsum(tcpipxsum(0, &ph, sizeof(CPseudoHeader)), pTcpHdr, cbLen) != 0xFFFF)
        {
            TraceSz(pktWarn, "[DISCARD] Insecure inbound TCP header checksum failed");
            return;
        }

        if (!(cfgFlags & XNET_STARTUP_BYPASS_SECURITY))
        {
            TraceSz3(pktRecv, "[DISCARD] Insecure inbound TCP packet from %s:%d to %s:%d",
                     pIpHdr->_ipaSrc.Str(), NTOHS(pTcpHdr->_ipportSrc), pIpHdr->_ipaDst.Str());
            return;
        }
    }

    if (pIpHdr->_ipaSrc == 0)
    {
        TraceSz1(pktWarn, "[DISCARD] Insecure inbound TCP packet has source address %s", pIpHdr->_ipaSrc.Str());
        return;
    }

    // The 12 bytes from the sequence number to the window travel as a block

    TcpRecv(ppkt, pIpHdr, pTcpHdr->_ipportSrc, pTcpHdr->_ipportDst, (BYTE *)pTcpHdr + 4,
            (BYTE *)pTcpHdr + cbHdrLen, cbLen - cbHdrLen);
}


// ---------------------------------------------------------------------------
// Security messages (SecMsg)
//
// Small control messages carried inside XSP data: [wType][cbEnt][payload].
// ---------------------------------------------------------------------------

void CXnIp::IpXmitSecMsg(CSecReg * pSecReg, WORD wType, void * pv1, UINT cb1, void * pv2, UINT cb2)
{
    ICHECK(IP, UDPC|SDPC);

    TraceSz3(secStat, "Sending SecMsg packet to %s (%04X, cb=%d)", pSecReg->Str(), wType, cb1+cb2);

    CPacket * ppkt = PacketAlloc(PTAG_CSecMsgPacket, PKTF_POOLALLOC|PKTF_TYPE_XSP, sizeof(CSecMsgHdr) + cb1 + cb2);

    if (ppkt == NULL)
    {
        TraceSz(Warning, "IpXmitSecMsg - Out of memory allocating packet");
        return;
    }

    // Fill in the IP header

    IpFillHdr(ppkt, pSecReg->_dwSpiRecv, 0);

    // Fill in the payload

    CSecMsgHdr * pSecMsgHdr = (CSecMsgHdr *)ppkt->GetPbDat();

    pSecMsgHdr->_wType = wType;
    pSecMsgHdr->_cbEnt = (WORD)(sizeof(CSecMsgHdr) + cb1 + cb2);

    if (cb1 > 0)
    {
        memcpy(pSecMsgHdr + 1, pv1, cb1);
    }

    if (cb2 > 0)
    {
        memcpy((BYTE *)(pSecMsgHdr + 1) + cb1, pv2, cb2);
    }

    TraceSz2(pktXmit, "[SecMsg %04X]{+%d}", wType, cb1 + cb2);

    IpXmitXsp(ppkt, pSecReg, NULL);
}

void CXnIp::IpXmitSecMsgDelete(CSecReg * pSecReg, DWORD dwReason)
{
    ICHECK(IP, UDPC|SDPC);

    IpXmitSecMsg(pSecReg, SECMSG_TYPE_DELETE, &dwReason, sizeof(dwReason));
}

void CXnIp::IpRecvSecMsg(CPacket * ppkt, CSecReg * pSecReg, DWORD dwSeq, CSecMsgHdr * pSecMsgHdr, UINT cb)
{
    ICHECK(IP, UDPC|SDPC);

    if (cb < sizeof(CSecMsgHdr) || cb != pSecMsgHdr->_cbEnt)
    {
        TraceSz3(pktWarn, "[DISCARD] SecMsg to %s has wrong size (%d,%d)",
                 pSecReg->Str(), cb < sizeof(CSecMsgHdr),
                 cb >= sizeof(CSecMsgHdr) && cb != pSecMsgHdr->_cbEnt);
        return;
    }

    TraceSz3(pktRecv, "[SecMsg %s %04X]{+%d}", pSecReg->Str(), pSecMsgHdr->_wType, pSecMsgHdr->_cbEnt - sizeof(CSecMsgHdr));

    if (pSecMsgHdr->_wType == SECMSG_TYPE_DELETE)
    {
        if (cb != sizeof(CSecMsgDelete))
        {
            TraceSz2(pktWarn, "[DISCARD] SecMsg SECMSG_TYPE_DELETE to %s has incorrect payload size (%d)",
                     pSecReg->Str(), cb);
            return;
        }

        // The other side has disconnected from us.  Terminate the CSecReg without telling them
        // so; KeyEx is reinitiated the next time a packet is transmitted.

        pSecReg->_wFlags |= SRF_SECMSG_DELETE;
        SecRegSetTerm(pSecReg, 0);
        return;
    }

    if (pSecMsgHdr->_wType == SECMSG_TYPE_PULSE)
    {
        if (cb != sizeof(CSecMsgPulse))
        {
            TraceSz2(pktWarn, "[DISCARD] SecMsg SECMSG_TYPE_PULSE to %s has incorrect payload size (%d)",
                     pSecReg->Str(), cb);
        }

        return;
    }

    TraceSz2(pktWarn, "[DISCARD] SecMsg to %s has unknown type %04X", pSecReg->Str(), pSecMsgHdr->_wType);
}


// ---------------------------------------------------------------------------
// KeyEx (XbToXb) on XSP
//
// 5849 KeyEx rides in an XSP packet whose SPI word is zero.  The payload is
//
//      CKeyExXbToXb (0x80)  | DH g^X entry (4 + 96) | HMAC-SHA entry (4 + 20)
//
// transmitted in a type-3 (UDP shaped) pool packet with 0x100 bytes of data
// (SPI word + 0xFC of KeyEx).  The initiator and responder XNADDR structures
// are 3DES-CBC encrypted with the 24-byte key-exchange key.
// ---------------------------------------------------------------------------

#if DBG
ExternTag(keyExDrop);
#endif

#define KEYEX5_CB_XBTOXB    0x80
#define KEYEX5_CB_DH        (sizeof(CKeyExHdr) + CBDHG1)
#define KEYEX5_CB_SHA       (sizeof(CKeyExHdr) + XC_SERVICE_DIGEST_SIZE)
#define KEYEX5_CB_MAX       0xFC
#define KEYEX5_CB_XNADDR    sizeof(XNADDR)
#define KEYEX5_CB_ENCRYPTED 0x48
#define KEYEX5_IPA_SECURE   0x01000000

void CXnIp::IpXmitKeyEx(CSecReg * pSecReg)
{
    if (pSecReg->_bState == SR_STATE_IDLE)
    {
        pSecReg->_bState = SR_STATE_INITSENT;
        pSecReg->_bRetry = SecRegRexmitRetries(pSecReg);
        SecRegSetTicks(pSecReg);
        Rand(pSecReg->_abNonceInit, sizeof(pSecReg->_abNonceInit));
        TimerSet(&pSecReg->_timer, TimerTick() + SecRegRexmitTimeoutInSeconds(pSecReg) * TICKS_PER_SECOND);
    }

    IpXmitKeyExXbToXb(pSecReg);
}

void CXnIp::IpXmitKeyExXbToXb(CSecReg * pSecReg)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(pSecReg->_bState == SR_STATE_INITSENT || pSecReg->_bState == SR_STATE_RESPSENT);

    CPacket * ppkt = PacketAlloc(PTAG_CKeyExPacket, PKTF_TYPE_UDP|PKTF_POOLALLOC, 0x100);

    if (ppkt == NULL)
    {
        TraceSz(Warning, "IpXmitKeyExXbToXb - Out of memory allocating packet");
        return;
    }

    Assert(ppkt->IsIp());

    BYTE * pb = (BYTE *)ppkt->GetIpHdr();

    IpFillHdr(ppkt, 0, IPPROTOCOL_UDP);
    ppkt->SetFlags(PKTF_XMIT_FRAME);

    CEnetHdr * pEnetHdr = ppkt->GetEnetHdr();
    CKeyReg *  pKeyReg  = pSecReg->_pKeyReg;

    pEnetHdr->_eaDst = *(CEnetAddr *)pSecReg->_xnaddr.abEnet;
    pEnetHdr->_eaSrc = _ea;
    pEnetHdr->_wType = ENET_TYPE_IP;

    *(DWORD *)(pb + 0x0C) = KEYEX5_IPA_SECURE;      // ipaSrc
    *(DWORD *)(pb + 0x10) = KEYEX5_IPA_SECURE;      // ipaDst
    *(WORD  *)(pb + 0x14) = XSP_PORT;               // ipportSrc
    *(WORD  *)(pb + 0x16) = XSP_PORT;               // ipportDst
    *(DWORD *)(pb + 0x1C) = 0;                      // SPI = 0 identifies a KeyEx packet

    CKeyExXbToXb * pKeyEx = (CKeyExXbToXb *)(pb + 0x20);

    memset(pKeyEx, 0, KEYEX5_CB_XBTOXB);

    pKeyEx->_cbEnt = KEYEX5_CB_XBTOXB;
    pKeyEx->_xnkid = pKeyReg->_xnkid;
    pKeyEx->_liTime = _liTime;
    _liTime.QuadPart += 1;

    if (pSecReg->_bState == SR_STATE_INITSENT)
    {
        pKeyEx->_wType     = KEYEX5_TYPE_XBTOXB_INIT;
        pKeyEx->_dwSpiInit = pSecReg->_dwSpiRecv;
        memcpy(pKeyEx->_abNonceInit, pSecReg->_abNonceInit, sizeof(pKeyEx->_abNonceInit));
        IpGetXnAddr(&pKeyEx->_xnaddrInit);
        pKeyEx->_xnaddrResp = pSecReg->_xnaddr;
    }
    else
    {
        pKeyEx->_wType     = KEYEX5_TYPE_XBTOXB_RESP;
        pKeyEx->_dwSpiInit = pSecReg->_dwSpiXmit;
        pKeyEx->_dwSpiResp = pSecReg->_dwSpiRecv;
        memcpy(pKeyEx->_abNonceInit, pSecReg->_abNonceInit, sizeof(pKeyEx->_abNonceInit));
        memcpy(pKeyEx->_abNonceResp, pSecReg->_abNonceResp, sizeof(pKeyEx->_abNonceResp));
        pKeyEx->_xnaddrInit = pSecReg->_xnaddr;
        IpGetXnAddr(&pKeyEx->_xnaddrResp);
    }

    // Encrypt the two XNADDR structures so observers can't see addressing information

    Rand(pKeyEx->_abIv, sizeof(pKeyEx->_abIv));
    CryptDes(XC_SERVICE_ENCRYPT, pKeyReg->_abKeyDes, sizeof(pKeyReg->_abKeyDes),
             pKeyEx->_abIv, (BYTE *)&pKeyEx->_xnaddrInit, KEYEX5_CB_ENCRYPTED);

    // DH g^X entry

    CKeyExHdr * pKeyExDh = (CKeyExHdr *)((BYTE *)pKeyEx + pKeyEx->_cbEnt);

    pKeyExDh->_wType = KEYEX5_TYPE_DH_GX;
    pKeyExDh->_cbEnt = (WORD)KEYEX5_CB_DH;
    memcpy(pKeyExDh + 1, pKeyReg->_abDhGX, CBDHG1);

    // HMAC-SHA entry covering everything before it

    CKeyExHdr * pKeyExSha = (CKeyExHdr *)((BYTE *)pKeyExDh + KEYEX5_CB_DH);

    pKeyExSha->_wType = KEYEX5_TYPE_HMAC_SHA;
    pKeyExSha->_cbEnt = (WORD)KEYEX5_CB_SHA;
    XnHmac(pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha), (BYTE *)pKeyEx,
           (BYTE *)pKeyExSha - (BYTE *)pKeyEx, NULL, 0, (BYTE *)(pKeyExSha + 1), XC_SERVICE_DIGEST_SIZE);

    TraceSz2(secStat, "Sending KeyExXbToXb%s packet to %s",
             pSecReg->_bState == SR_STATE_INITSENT ? "Init" : "Resp", pSecReg->Str());

    IpXmitIp(ppkt, NULL);
}

void CXnIp::IpRecvKeyEx(CPacket * ppkt, CIpAddr ipaSrc, CIpPort ipportSrc, CKeyExHdr * pKeyExHdr, UINT cbKeyEx)
{
    ICHECK(IP, UDPC|SDPC);

    if (cbKeyEx < sizeof(CKeyExHdr) || !XnKeyExVerify(pKeyExHdr, cbKeyEx))
    {
        TraceSz2(pktWarn, "[DISCARD] KeyEx from %s:%d has an invalid entry chain",
                 ipaSrc.Str(), NTOHS(ipportSrc));
        return;
    }

    if (pKeyExHdr->_wType == KEYEX5_TYPE_XBTOXB_INIT || pKeyExHdr->_wType == KEYEX5_TYPE_XBTOXB_RESP)
    {
        IpRecvKeyExXbToXb(ppkt, ipaSrc, ipportSrc, (CKeyExXbToXb *)pKeyExHdr, cbKeyEx);
        return;
    }

    if (ipaSrc != 0 && ipportSrc != 0)
    {
        if (pKeyExHdr->_wType == KEYEX5_TYPE_QOS_INIT)
        {
            IpQosSrvRecvKeyExQosInit(ppkt, ipaSrc, ipportSrc, pKeyExHdr, cbKeyEx);
            return;
        }

        if (pKeyExHdr->_wType == KEYEX5_TYPE_QOS_RESP)
        {
            IpQosCliRecvKeyExQosResp(ppkt, ipaSrc, ipportSrc, pKeyExHdr, cbKeyEx);
            return;
        }
    }

    TraceSz3(pktWarn, "[DISCARD] KeyEx from %s:%d header type (%04X) is invalid",
             ipaSrc.Str(), NTOHS(ipportSrc), pKeyExHdr->_wType);
}

void CXnIp::IpRecvKeyExXbToXb(CPacket * ppkt, CIpAddr ipaSrc, CIpPort ipportSrc, CKeyExXbToXb * pKeyExXbToXb, UINT cbKeyEx)
{
    ICHECK(IP, UDPC|SDPC);
    Assert(cbKeyEx >= pKeyExXbToXb->_cbEnt);

    if (pKeyExXbToXb->_cbEnt < sizeof(CKeyExXbToXb))
    {
        TraceSz4(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d entry has an incorrect size (%d,%d)",
                 ipaSrc.Str(), NTOHS(ipportSrc), pKeyExXbToXb->_cbEnt, sizeof(CKeyExXbToXb));
        return;
    }

    CKeyReg * pKeyReg = NULL;
    CSecReg * pSecReg = NULL;

    if (pKeyExXbToXb->_wType == KEYEX5_TYPE_XBTOXB_INIT)
    {
        pKeyReg = KeyRegLookup(&pKeyExXbToXb->_xnkid);

        if (pKeyReg == NULL)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbInit from %s:%d to unregistered XNKID %s",
                     ipaSrc.Str(), NTOHS(ipportSrc), HexStr(pKeyExXbToXb->_xnkid.ab, sizeof(pKeyExXbToXb->_xnkid.ab)));
            return;
        }

        // The initiator's SPI is a secure address: upper 24 bits non-zero, low byte zero

        if ((pKeyExXbToXb->_dwSpiInit & 0xFFFFFF00) == 0 || (BYTE)pKeyExXbToXb->_dwSpiInit != 0)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbInit from %s:%d has invalid SPI %08X",
                     ipaSrc.Str(), NTOHS(ipportSrc), pKeyExXbToXb->_dwSpiInit);
            return;
        }
    }
    else
    {
        pSecReg = SecRegLookup(pKeyExXbToXb->_dwSpiInit);

        if (pSecReg == NULL)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d to unregistered address %s",
                     ipaSrc.Str(), NTOHS(ipportSrc), CIpAddr(pKeyExXbToXb->_dwSpiInit).Str());
            return;
        }

        if (pKeyExXbToXb->_liTime.QuadPart <= pSecReg->_liTime.QuadPart)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d to %s was replayed",
                     ipaSrc.Str(), NTOHS(ipportSrc), pSecReg->Str());
            return;
        }

        if (pSecReg->_bState != SR_STATE_INITSENT && pSecReg->_bState != SR_STATE_INITWAIT)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d to %s while not in ISENT or IWAIT state",
                     ipaSrc.Str(), NTOHS(ipportSrc), pSecReg->Str());
            return;
        }

        if (memcmp(pSecReg->_abNonceInit, pKeyExXbToXb->_abNonceInit, sizeof(pSecReg->_abNonceInit)) != 0)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d to %s has incorrect nonce",
                     ipaSrc.Str(), NTOHS(ipportSrc), pSecReg->Str());
            return;
        }

        pKeyReg = pSecReg->_pKeyReg;

        if (memcmp(pKeyReg->_xnkid.ab, pKeyExXbToXb->_xnkid.ab, sizeof(pKeyReg->_xnkid.ab)) != 0)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d to %s has incorrect xnkid",
                     ipaSrc.Str(), NTOHS(ipportSrc), pSecReg->Str());
            return;
        }

        if ((pKeyExXbToXb->_dwSpiResp & 0xFFFFFF00) == 0 || (BYTE)pKeyExXbToXb->_dwSpiResp != 0)
        {
            TraceSz3(pktWarn, "[DISCARD] KeyExXbToXbResp from %s:%d has invalid SPI %08X",
                     ipaSrc.Str(), NTOHS(ipportSrc), pKeyExXbToXb->_dwSpiResp);
            return;
        }
    }

    // Locate the DH g^X entry and the trailing HMAC-SHA entry anywhere in the chain

    CKeyExHdr * pKeyExDh = XnKeyExLookup(pKeyExXbToXb, cbKeyEx, KEYEX5_TYPE_DH_GX);

    if (pKeyExDh == NULL || pKeyExDh->_cbEnt != KEYEX5_CB_DH || XnKeyExDhGXIsInvalid((BYTE *)(pKeyExDh + 1)))
    {
        TraceSz2(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d DH entry is invalid",
                 ipaSrc.Str(), NTOHS(ipportSrc));
        return;
    }

    CKeyExHdr * pKeyExSha = XnKeyExLookup(pKeyExXbToXb, cbKeyEx, KEYEX5_TYPE_HMAC_SHA);

    if (    pKeyExSha == NULL
        ||  pKeyExSha->_cbEnt != KEYEX5_CB_SHA
        ||  (BYTE *)pKeyExSha + KEYEX5_CB_SHA != (BYTE *)pKeyExXbToXb + cbKeyEx)
    {
        TraceSz2(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d SHA entry is invalid",
                 ipaSrc.Str(), NTOHS(ipportSrc));
        return;
    }

    // Authenticate everything before the HMAC-SHA entry with the key-exchange key

    if (!XnHmacVerify(pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha), (BYTE *)pKeyExXbToXb,
                      (BYTE *)pKeyExSha - (BYTE *)pKeyExXbToXb, NULL, 0,
                      (BYTE *)(pKeyExSha + 1), XC_SERVICE_DIGEST_SIZE))
    {
        TraceSz2(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d failed to authenticate",
                 ipaSrc.Str(), NTOHS(ipportSrc));
        return;
    }

    // Decrypt the portion of the first entry which contains the XNADDR structures

    CryptDes(XC_SERVICE_DECRYPT, pKeyReg->_abKeyDes, sizeof(pKeyReg->_abKeyDes),
             pKeyExXbToXb->_abIv, (BYTE *)&pKeyExXbToXb->_xnaddrInit, KEYEX5_CB_ENCRYPTED);

    // Verify that the sender knows the current XNADDR of this stack

    XNADDR xnaddr;
    IpGetXnAddr(&xnaddr);

    XNADDR * pxnaddr = (pKeyExXbToXb->_wType == KEYEX5_TYPE_XBTOXB_INIT) ? &pKeyExXbToXb->_xnaddrResp : &pKeyExXbToXb->_xnaddrInit;

    // RXDK: 5849 tests the XNKID flag bits with mask 0xE0 here (not the 0xC0 of
    // XNetXnKidIsSystemLink).
    BOOL fSystemLink = (pKeyExXbToXb->_xnkid.ab[0] & 0xE0) == 0;

    if (memcmp(&xnaddr, pxnaddr, sizeof(XNADDR)) != 0)
    {
        if (!fSystemLink || memcmp(xnaddr.abEnet, pxnaddr->abEnet, sizeof(xnaddr.abEnet)) != 0)
        {
            TraceSz4(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d target XNADDR mismatch; got %s expected %s",
                     ipaSrc.Str(), NTOHS(ipportSrc), XnAddrStr(pxnaddr), XnAddrStr(&xnaddr));
            return;
        }
    }

    // Verify that the sender's XNADDR is valid

    pxnaddr = (pKeyExXbToXb->_wType == KEYEX5_TYPE_XBTOXB_INIT) ? &pKeyExXbToXb->_xnaddrInit : &pKeyExXbToXb->_xnaddrResp;

    if (fSystemLink)
    {
        CEnetHdr * pEnetHdr = ppkt->GetEnetHdr();

        if (memcmp(&pEnetHdr->_eaSrc, pxnaddr->abEnet, sizeof(CEnetAddr)) != 0)
        {
            TraceSz2(pktWarn, "[DISCARD] KeyExXbToXb from %s:%d source XNADDR failed system-link test",
                     ipaSrc.Str(), NTOHS(ipportSrc));
            return;
        }
    }

    if (pKeyExXbToXb->_wType == KEYEX5_TYPE_XBTOXB_INIT)
    {
        // Try to find an existing CSecReg given the XNADDR of the initiator and the XNKID

        pSecReg = SecRegLookup(&pKeyExXbToXb->_xnaddrInit, &pKeyExXbToXb->_xnkid);

        if (pSecReg != NULL)
        {
            if (pKeyExXbToXb->_liTime.QuadPart <= pSecReg->_liTime.QuadPart)
            {
                TraceSz2(pktWarn, "[DISCARD] KeyExXbToXbInit from %s:%d is obsolete or replayed",
                         ipaSrc.Str(), NTOHS(ipportSrc));
                return;
            }

            // Simultaneous initiators: the side with the highest ethernet address wins

            if (pSecReg->_bState == SR_STATE_INITSENT)
            {
                if (memcmp(_ea._ab, pKeyExXbToXb->_xnaddrInit.abEnet, sizeof(CEnetAddr)) > 0)
                {
                    TraceSz2(pktRecv, "[DISCARD] KeyExXbToXbInit from %s:%d simultaneous initiators",
                             ipaSrc.Str(), NTOHS(ipportSrc));
                    return;
                }
            }

            if (pSecReg->_bState != SR_STATE_IDLE && pSecReg->_bState != SR_STATE_INITSENT)
            {
                // A retransmit of the initiator packet we already answered keeps the association

                if (    pSecReg->_bState != SR_STATE_RESPSENT
                    ||  memcmp(pSecReg->_abNonceInit, pKeyExXbToXb->_abNonceInit, sizeof(pSecReg->_abNonceInit)) != 0)
                {
                    pSecReg->_wFlags |= SRF_SECMSG_DELETE;
                    SecRegSetTerm(pSecReg, 0);
                }
            }

            if (pSecReg->_bState == SR_STATE_TERM)
            {
                SecRegSetFree(pSecReg, 0);
                pSecReg = NULL;
            }
        }

        if (pSecReg == NULL)
        {
            pSecReg = SecRegAlloc(&pKeyExXbToXb->_xnaddrInit, pKeyReg);

            if (pSecReg == NULL)
            {
                TraceSz2(pktWarn, "[DISCARD] KeyExXbToXbInit from %s:%d reached CSecReg limit",
                         ipaSrc.Str(), NTOHS(ipportSrc));
                return;
            }
        }

        Assert(pSecReg->IsIdle() || pSecReg->_bState == SR_STATE_INITSENT || pSecReg->_bState == SR_STATE_RESPSENT);

        if (pSecReg->_bState != SR_STATE_RESPSENT)
        {
            pSecReg->_bState    = SR_STATE_RESPSENT;
            pSecReg->_bRetry    = SecRegRexmitRetries(pSecReg);
            pSecReg->_dwSpiXmit = pKeyExXbToXb->_dwSpiInit;
            SecRegSetTicks(pSecReg);
            memcpy(pSecReg->_abNonceInit, pKeyExXbToXb->_abNonceInit, sizeof(pSecReg->_abNonceInit));
            Rand(pSecReg->_abNonceResp, sizeof(pSecReg->_abNonceResp));

            SecRegSetKey(pSecReg, &xnaddr, pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha),
                         pKeyReg->_abDhX, pKeyReg->_abDhGX, (BYTE *)(pKeyExDh + 1), FALSE);

            TimerSet(&pSecReg->_timer, TimerTick() + SecRegRexmitTimeoutInSeconds(pSecReg) * TICKS_PER_SECOND);
        }

        pSecReg->_liTime = pKeyExXbToXb->_liTime;

        IpXmitKeyExXbToXb(pSecReg);
    }
    else
    {
#if DBG
        if (Tag(keyExDrop) && pSecReg->_bRetry == SecRegRexmitRetries(pSecReg))
        {
            TraceSz(pktWarn, "[DISCARD] Dropping first KeyExXbToXbResp (debug only)");
            return;
        }
#endif

        pSecReg->_liTime = pKeyExXbToXb->_liTime;

        // In INITWAIT this may be a retransmit of the responder packet; the responder
        // nonce tells us whether we've already derived keys from it.

        if (    pSecReg->_bState != SR_STATE_INITWAIT
            ||  memcmp(pSecReg->_abNonceResp, pKeyExXbToXb->_abNonceResp, sizeof(pSecReg->_abNonceResp)) != 0)
        {
            memcpy(pSecReg->_abNonceResp, pKeyExXbToXb->_abNonceResp, sizeof(pSecReg->_abNonceResp));
            pSecReg->_dwSpiXmit = pKeyExXbToXb->_dwSpiResp;

            SecRegSetKey(pSecReg, &xnaddr, pKeyReg->_abKeySha, sizeof(pKeyReg->_abKeySha),
                         pKeyReg->_abDhX, pKeyReg->_abDhGX, (BYTE *)(pKeyExDh + 1), TRUE);

            TimerSet(&pSecReg->_timer, TIMER_INFINITE);
        }

        SecRegSetInitWait(pSecReg, TRUE);
    }
}


// ---------------------------------------------------------------------------
// IpSecureAddrUnreachable
//
// TRUE when ipa is a secure (0.x.y.z) address that has no live CSecReg.
// ---------------------------------------------------------------------------

BOOL CXnIp::IpSecureAddrUnreachable(CIpAddr ipa)
{
    ICHECK(IP, USER|UDPC|SDPC);

    if (!ipa.IsSecure())
    {
        return(FALSE);
    }

    BOOL fUnreachable;

    {
        RaiseToDpc();
        CSecReg * pSecReg = SecRegLookup((DWORD)ipa);
        fUnreachable = (pSecReg == NULL || pSecReg->IsTerm());
    }

    return(fUnreachable);
}

#endif // XNET_FEATURE_IPCFG
