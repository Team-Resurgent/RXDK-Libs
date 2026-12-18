/*
 * Portions Copyright (c) Microsoft Corporation - Xbox XDK.
 * Reworked / modified 2026 - Team Resurgent.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Team Resurgent's modifications are licensed GPL-3.0-or-later (see LICENSE.md);
 * original Microsoft-authored portions remain (c) Microsoft Corporation.
 */

/*
 * XNet stack -- the UDP protocol implementation.
 *
 * Handles datagram send and receive for SOCK_DGRAM sockets: port binding and
 * demultiplexing of incoming datagrams to the right socket, the UDP header and
 * checksum, and the per-socket receive queue.
 */

#include "xnp.h"
#include "xnver.h"

// ---------------------------------------------------------------------------------------
// Trace Tags
// ---------------------------------------------------------------------------------------

DefineTag(udpWarn, TAG_ENABLE);

// ---------------------------------------------------------------------------------------
// UdpShutdown
// ---------------------------------------------------------------------------------------

NTSTATUS CXnSock::UdpShutdown(CSocket* pSocket, DWORD dwFlags)
{
    RaiseToDpc();

    if (dwFlags & SOCKF_NOMORE_RECV)
    {
        SockReqComplete(pSocket, pSocket->GetRecvReq(), NETERR(WSAESHUTDOWN));
        SockFlushRecvBuffers(pSocket);
    }

    if (dwFlags & SOCKF_NOMORE_XMIT)
    {
        SockReqComplete(pSocket, pSocket->GetSendReq(), NETERR(WSAESHUTDOWN));
    }

    pSocket->SetFlags(dwFlags);

    return(NETERR_OK);
}

NTSTATUS CXnSock::UdpConnect(CSocket* pSocket, CIpAddr dstaddr, CIpPort dstport)
{
    if (    dstaddr == 0 && dstport != 0
        ||  dstaddr != 0 && dstport == 0
        ||  dstaddr.IsMulticast()
        || (dstaddr.IsLoopback() && dstaddr != IPADDR_LOOPBACK))
    {
        return(NETERR(WSAEADDRNOTAVAIL));
    }

    // Destination hasn't changed, no need to do anything
    if (dstaddr == pSocket->_ipaDst && dstport == pSocket->_ipportDst)
    {
        return(NETERR_OK);
    }

    // Is this socket allowed to send broadcast
    // datagrams on this socket?
    if (dstaddr.IsBroadcast() && !pSocket->TestFlags(SOCKF_OPT_BROADCAST))
    {
        return(NETERR(WSAEACCES));
    }

    RaiseToDpc();

    // If the socket is currently connected,
    // we need to disconnect it first.
    if (pSocket->TestFlags(SOCKF_CONNECTED))
    {
        pSocket->_ipaDst = 0;
        pSocket->_ipportDst = 0;

        if (pSocket->_prte)
        {
            RouteRelease(pSocket->_prte);
            pSocket->_prte = NULL;
        }

        pSocket->ClearFlags(SOCKF_CONNECTED);
    }

    // Discard any received packets that have been
    // queued up but not yet processed
    SockFlushRecvBuffers(pSocket);

    if (dstaddr != 0)
    {
        // Bind to a local address if necessary
        if (!pSocket->TestFlags(SOCKF_BOUND))
        {
            NTSTATUS status = SockBind(pSocket, 0);
            if (!NT_SUCCESS(status))
                return(status);
        }

        pSocket->_ipaDst = dstaddr;
        pSocket->_ipportDst = dstport;
        pSocket->SetFlags(SOCKF_CONNECTED);
    }

    return(NETERR_OK);
}

// ---------------------------------------------------------------------------------------
// UdpRead
// ---------------------------------------------------------------------------------------

NTSTATUS CXnSock::UdpRead(CSocket * pSocket, CRecvReq * pRecvReq)
{
    CUdpRecvBuf *   pUdpRecvBuf;
    UINT            cbCopy;
    NTSTATUS        status;

    {
        RaiseToDpc();

        if (pSocket->IsUdpRecvBufEmpty())
        {
            return(RecvReqEnqueue(pSocket, pRecvReq));
        }

        //
        // If there is unprocessed datagram,
        // we must not have any pending recv requests.
        // So we can satisfy the request immediately.
        //
        pUdpRecvBuf = (CUdpRecvBuf *)pSocket->DequeueRecvBuf();
        pSocket->SetCbRecvBuf(pSocket->GetCbRecvBuf() - pUdpRecvBuf->GetCbBuf());
    }

    pRecvReq->SetFromAddrPort(pUdpRecvBuf->fromaddr, pUdpRecvBuf->fromport);
#ifndef XNET_FEATURE_IPCFG
    SecRegSetOwned(pUdpRecvBuf->fromaddr);
#endif

    if (pUdpRecvBuf->GetCbBuf() <= pRecvReq->buflen)
    {
        cbCopy = pUdpRecvBuf->GetCbBuf();
        pRecvReq->flags = 0;
        status = NETERR_OK;
    }
    else
    {
        cbCopy = pRecvReq->buflen;
        pRecvReq->flags = MSG_PARTIAL;
        status = NETERR_MSGSIZE;
    }

    *pRecvReq->bytesRecv = cbCopy;
    memcpy(pRecvReq->buf, pUdpRecvBuf+1, cbCopy);
    PoolFree(pUdpRecvBuf);

    return(status);
}

// ---------------------------------------------------------------------------------------
// UdpRecv
// ---------------------------------------------------------------------------------------

#ifdef XNET_FEATURE_IPCFG

// Copy cb bytes starting at offset from a WSABUF vector (5849 helper at 0x45e9d2)

static void UdpCopyFromBufs(WSABUF * pbufs, UINT cbufs, UINT uiOffset, BYTE * pbDst, UINT cb)
{
    while (cbufs > 0 && uiOffset >= pbufs->len)
    {
        uiOffset -= pbufs->len;
        pbufs++;
        cbufs--;
    }

    while (cb > 0 && cbufs > 0)
    {
        UINT n = min(cb, (UINT)pbufs->len - uiOffset);
        memcpy(pbDst, (BYTE *)pbufs->buf + uiOffset, n);
        pbDst    += n;
        cb       -= n;
        uiOffset  = 0;
        pbufs++;
        cbufs--;
    }
}


// ---------------------------------------------------------------------------------------
// UdpRecv (5849)
// ---------------------------------------------------------------------------------------

void CXnSock::UdpRecv(CPacket * ppkt, CIpHdr * pIpHdr, CIpPort ipportSrc, CIpPort ipportDst,
                      BYTE * pbDat, UINT cbDat, BYTE * pbVoi, UINT cbVoi)
{
    TCHECK(SDPC);

    BOOL        fDelivered  = FALSE;
    CIpAddr     ipaSrc      = pIpHdr->_ipaSrc;
    CIpAddr     ipaDst      = pIpHdr->_ipaDst;
    BOOL        fVdp        = (ppkt->GetType() == PKTF_TYPE_VDP);
    CSocket *   pSocket;

    Assert(ipportDst != 0);
    Assert(ipportSrc != 0);

    if (ipaDst.IsBroadcast())
    {
        for (pSocket = GetFirstSocket(); pSocket; pSocket = GetNextSocket(pSocket))
        {
            if (    pSocket->GetFlags(SOCKF_TCP|SOCKF_BOUND|SOCKF_NOMORE_RECV|SOCKF_VDP) == SOCKF_BOUND
                &&  (pSocket->_ipportSrc == ipportDst)
                &&  (pSocket->_ipaDst == ipaSrc || !pSocket->_ipaDst)
                &&  (pSocket->_ipportDst == ipportSrc || !pSocket->_ipportDst))
            {
                if (pSocket->TestFlags(SOCKF_OPT_BROADCAST) || (cfgFlags & XNET_STARTUP_BYPASS_SECURITY))
                {
                    UdpRecvData(pSocket, ipaSrc, ipportSrc, pbDat, cbDat, NULL, 0, FALSE);
                    fDelivered = TRUE;
                }
            }
        }
    }
    else
    {
        pSocket = SockFindMatch(ipportDst, ipaSrc, ipportSrc, SOCK_DGRAM);

        if (pSocket == NULL || !pSocket->TestFlags(SOCKF_BOUND) || pSocket->TestFlags(SOCKF_NOMORE_RECV))
        {
            goto discard;
        }

        if (!pSocket->TestFlags(SOCKF_VDP) && fVdp)
        {
            goto discard;
        }

        UdpRecvData(pSocket, ipaSrc, ipportSrc, pbDat, cbDat, pbVoi, cbVoi, fVdp);
        fDelivered = TRUE;
    }

    if (fDelivered)
    {
        return;
    }

discard:
    TraceSz4(pktRecv, "[DISCARD] No UDP socket found for packet from %s:%d to %s:%d",
             ipaSrc.Str(), NTOHS(ipportSrc), ipaDst.Str(), NTOHS(ipportDst));
}

void CXnSock::UdpRecvData(CSocket* pSocket, CIpAddr fromaddr, CIpPort fromport,
                          BYTE * pbDat, UINT cbDat, BYTE * pbVoi, UINT cbVoi, BOOL fVdp)
{
    TCHECK(SDPC);

    WSABUF  abuf[3];
    UINT    cbuf;
    UINT    cbTotal;
    DWORD   dwDat = cbDat;

    Assert(fVdp || cbVoi == 0);

    if (!fVdp)
    {
        Assert(cbVoi == 0);
        abuf[0].len = cbDat;
        abuf[0].buf = (CHAR *)pbDat;
        cbuf        = 1;
        cbTotal     = cbDat;
    }
    else
    {
        // VDP receive buffers are { WORD cbDat, data, voice }

        abuf[0].len = 2;
        abuf[0].buf = (CHAR *)&dwDat;
        abuf[1].len = cbDat;
        abuf[1].buf = (CHAR *)pbDat;
        abuf[2].len = cbVoi;
        abuf[2].buf = (CHAR *)pbVoi;
        cbuf        = 3;
        cbTotal     = cbDat + 2 + cbVoi;
    }

    if (!pSocket->HasRecvReq())
    {
        if (pSocket->IsRecvBufFull())
        {
            TraceSz3(udpWarn, "[%X] Receive buffer is full (%ld bytes).  UDP packet plus %ld data bytes lost.",
                     pSocket, pSocket->GetCbRecvBuf(), cbTotal);
            return;
        }

        CUdpRecvBuf * pUdpRecvBuf = (CUdpRecvBuf *)PoolAlloc(sizeof(CUdpRecvBuf) + cbTotal, PTAG_CUdpRecvBuf);

        if (pUdpRecvBuf == NULL)
        {
            TraceSz2(udpWarn, "[%X] Out of memory allocating receive buffer.  Packet and %ld data bytes lost.",
                     pSocket, cbTotal);
            return;
        }

        pUdpRecvBuf->Init(this);

        UdpCopyFromBufs(abuf, cbuf, 0, (BYTE *)(pUdpRecvBuf + 1), cbTotal);
        pUdpRecvBuf->SetCbBuf(cbTotal);
        pUdpRecvBuf->fromaddr = fromaddr;
        pUdpRecvBuf->fromport = fromport;

        pSocket->SetCbRecvBuf(pSocket->GetCbRecvBuf() + cbTotal);
        pSocket->EnqueueRecvBuf(pUdpRecvBuf);
        pSocket->SignalEvent(SOCKF_EVENT_READ);

        TraceSz3(pktRecv, "[%X.u] Buffered %ld bytes (%ld available)",
                 pSocket, cbTotal, pSocket->GetCbRecvBuf());
        return;
    }

    // A receive request is pending: copy straight into it

    CRecvReq *      pRecvReq        = pSocket->GetRecvReq();
    WSAOVERLAPPED * pWsaOverlapped  = pRecvReq->_pWsaOverlapped;
    UINT            cbCopy;
    NTSTATUS        status;

    Assert(pSocket->IsUdpRecvBufEmpty());

    pRecvReq->SetFromAddrPort(fromaddr, fromport);

    cbCopy = min(cbTotal, pRecvReq->GetCbBuf());

    UdpCopyFromBufs(abuf, cbuf, 0, pRecvReq->GetPbBuf(), cbCopy);

    pWsaOverlapped->_ioxfercnt = cbCopy;

    if (cbCopy < cbTotal)
    {
        pWsaOverlapped->_ioflags = MSG_PARTIAL;
        status = NETERR_MSGSIZE;
        TraceSz3(udpWarn, "[%X] Copied %ld bytes (%ld lost) into overlapped request",
                 pSocket, cbCopy, cbTotal - cbCopy);
    }
    else
    {
        pWsaOverlapped->_ioflags = 0;
        status = NETERR_OK;
        TraceSz2(pktRecv, "[%X] Copied %ld bytes directly into overlapped request",
                 pSocket, cbCopy);
    }

    SockReqComplete(pSocket, pRecvReq, status);
}

#endif // XNET_FEATURE_IPCFG

#ifndef XNET_FEATURE_IPCFG

#define PktIsSecure(p)  ((p)->IsEsp())

void CXnSock::UdpRecv(CPacket * ppkt, CIpHdr * pIpHdr, CUdpHdr * pUdpHdr, UINT cbData)
{
    TCHECK(SDPC);

    CIpAddr     ipaDst      = pIpHdr->_ipaDst;
    CIpAddr     ipaSrc      = pIpHdr->_ipaSrc;
    CIpPort     ipportDst   = pUdpHdr->_ipportDst;
    CIpPort     ipportSrc   = pUdpHdr->_ipportSrc;
    BYTE *      pbData      = (BYTE *)pUdpHdr + sizeof(CUdpHdr);

    BOOL        fDelivered  = FALSE;
    CSocket *   pSocket;

    Assert(ipportDst != 0);
    Assert(ipportSrc != 0);

    if (ipaDst.IsBroadcast())
    {
        // Insecure broadcast UDP packets in the secure online stack are discarded. 

    #if defined(XNET_FEATURE_ONLINE) && !defined(XNET_FEATURE_INSECURE)
        if (PktIsSecure(ppkt))
    #endif
        {
            for (pSocket = GetFirstSocket(); pSocket; pSocket = GetNextSocket(pSocket))
            {
                if (    pSocket->GetFlags(SOCKF_TCP|SOCKF_BOUND|SOCKF_NOMORE_RECV) == SOCKF_BOUND
                    &&  (pSocket->_ipportSrc == ipportDst)
                    &&  (pSocket->_ipaDst == ipaSrc || !pSocket->_ipaDst)
                    &&  (pSocket->_ipportDst == ipportSrc || !pSocket->_ipportDst))
                {
                    #ifdef XNET_FEATURE_IPCFG
                    TraceSz3(pktRecv, "[%X.u] [UDP %d %d]", pSocket, NTOHS(ipportDst), NTOHS(ipportSrc));
#else
                    TraceUdpHdr(pktRecv, pSocket, pUdpHdr, cbData);
#endif
                    UdpRecvData(pSocket, ipaSrc, ipportSrc, pbData, cbData);
                    fDelivered = TRUE;
                }
            }
        }
    }
    else
    {
        pSocket = SockFindMatch(ipportDst, ipaSrc, ipportSrc, SOCK_DGRAM);

        if (pSocket && pSocket->TestFlags(SOCKF_BOUND) && !pSocket->TestFlags(SOCKF_NOMORE_RECV))
        {
            // An insecure, non-loopback UDP packet will only be sent to a socket in the
            // secure online stack if the socket has explicitly allowed insecure packets.

        #if defined(XNET_FEATURE_ONLINE) && !defined(XNET_FEATURE_INSECURE)
            if (PktIsSecure(ppkt) || ppkt->TestFlags(PKTF_RECV_LOOPBACK) || pSocket->TestFlags(SOCKF_INSECURE))
        #endif
            {
                #ifdef XNET_FEATURE_IPCFG
                    TraceSz3(pktRecv, "[%X.u] [UDP %d %d]", pSocket, NTOHS(ipportDst), NTOHS(ipportSrc));
#else
                    TraceUdpHdr(pktRecv, pSocket, pUdpHdr, cbData);
#endif
                UdpRecvData(pSocket, ipaSrc, ipportSrc, pbData, cbData);
                fDelivered = TRUE;
            }
        }
    }

#ifdef XNET_FEATURE_TRACE
    if (!fDelivered)
    {
        if (!PktIsSecure(ppkt) || ipaDst.IsBroadcast())
            TraceSz4(pktRecv, "[DISCARD] No UDP socket listening on port %d from %s:%d%s",
                     NTOHS(ipportDst), ipaSrc.Str(), NTOHS(ipportSrc),
                     ipaDst.IsBroadcast() ? " (via broadcast)" : "");
        else
            TraceSz3(pktWarn, "[DISCARD] No UDP socket listening on port %d from %s:%d",
                     NTOHS(ipportDst), ipaSrc.Str(), NTOHS(ipportSrc));
    }
#endif
}

void CXnSock::UdpRecvData(CSocket* pSocket, CIpAddr fromaddr, CIpPort fromport, BYTE * pbData, UINT cbData)
{
    if (pSocket->HasRecvReq())
    {
        CRecvReq *      pRecvReq;
        WSAOVERLAPPED * pWsaOverlapped;
        UINT            cbCopy;
        NTSTATUS        status;

        // If there is a pending receive request, then there must not be any receive buffers
        // enqueued on this socket (because they would have been consumed by the receive
        // request already).

        Assert(pSocket->IsUdpRecvBufEmpty());

        pRecvReq        = pSocket->GetRecvReq();
        pWsaOverlapped  = pRecvReq->_pWsaOverlapped;

        pRecvReq->SetFromAddrPort(fromaddr, fromport);
        SecRegSetOwned(fromaddr);

        cbCopy = min(cbData, pRecvReq->GetCbBuf());

        memcpy(pRecvReq->GetPbBuf(), pbData, cbCopy);

        pWsaOverlapped->_ioxfercnt = cbCopy;

        if (cbCopy < cbData)
        {
            pWsaOverlapped->_ioflags = MSG_PARTIAL;
            status = NETERR_MSGSIZE;
            TraceSz3(udpWarn, "[%X] Copied %ld bytes (%ld lost) into overlapped request",
                     pSocket, cbCopy, cbData - cbCopy);
        }
        else
        {
            pWsaOverlapped->_ioflags = 0;
            status = NETERR_OK;
            TraceSz2(pktRecv, "[%X] Copied %ld bytes directly into overlapped request",
                     pSocket, cbCopy);
        }

        SockReqComplete(pSocket, pRecvReq, status);
        return;
    }

    if (pSocket->IsRecvBufFull())
    {
        TraceSz3(udpWarn, "[%X] Receive buffer is full (%ld bytes).  UDP packet plus %ld data bytes lost.",
                 pSocket, pSocket->GetCbRecvBuf(), cbData);
        return;
    }

    // Copy the data into a receive buffer for later reading.
    
    CUdpRecvBuf * pUdpRecvBuf = (CUdpRecvBuf *)PoolAlloc(sizeof(CUdpRecvBuf) + cbData, PTAG_CUdpRecvBuf);

    if (pUdpRecvBuf == NULL)
    {
        TraceSz2(udpWarn, "[%X] Out of memory allocating receive buffer.  Packet and %ld data bytes lost.",
                 pSocket, cbData);
        return;
    }

    pUdpRecvBuf->Init(this);

    memcpy(pUdpRecvBuf + 1, pbData, cbData);
    pUdpRecvBuf->SetCbBuf(cbData);
    pUdpRecvBuf->fromaddr = fromaddr;
    pUdpRecvBuf->fromport = fromport;

    pSocket->SetCbRecvBuf(pSocket->GetCbRecvBuf() + cbData);
    pSocket->EnqueueRecvBuf(pUdpRecvBuf);
    pSocket->SignalEvent(SOCKF_EVENT_READ);

    TraceSz3(pktRecv, "[%X.u] Buffered %ld bytes (%ld available)",
             pSocket, cbData, pSocket->GetCbRecvBuf());
}

#endif // !XNET_FEATURE_IPCFG

// ---------------------------------------------------------------------------------------
// UdpSend
// ---------------------------------------------------------------------------------------

#ifdef XNET_FEATURE_IPCFG

#define UDP_MAXIMUM_XSP_SEND    0x518
#define UDP_MAXIMUM_NONXSP_SEND 0x554

NTSTATUS CXnSock::UdpSend(CSocket* pSocket, CSendReq * pSendReq, UINT uiFlags)
{
    CIpAddr         ipaDst;
    CIpPort         ipportDst;
    CRouteEntry **  pprte;
    BYTE            abVoi[8];

    Assert((uiFlags & ~(PKTF_POOLALLOC)) == 0);

    if (pSendReq->toaddr)
    {
        ipaDst    = (CIpAddr)pSendReq->toaddr->sin_addr.s_addr;
        ipportDst = pSendReq->toaddr->sin_port;
        pprte     = NULL;
    }
    else
    {
        ipaDst    = pSocket->_ipaDst;
        ipportDst = pSocket->_ipportDst;
        pprte     = &pSocket->_prte;
    }

    if (IpSecureAddrUnreachable(ipaDst))
    {
        return(NETERR(WSAEHOSTUNREACH));
    }

    UINT    cbSend  = pSendReq->sendtotal;
    UINT    cbDat   = cbSend;       // bytes of data
    UINT    cbVoi   = 0;            // bytes of voice
    UINT    cbSkip  = 0;            // bytes of the message prefix to skip
    BOOL    fVdp    = pSocket->TestFlags(SOCKF_VDP);

    {
        if (fVdp)
        {
            WORD wcbDat;

            if (cbSend < 2)
            {
                TraceSz3(udpWarn, "[%08lX] VDP socket message is too small (%d bytes).  Minimum is %d bytes",
                         pSocket, cbSend, 2);
                return(NETERR_MSGSIZE);
            }

            UdpCopyFromBufs(pSendReq->bufs, pSendReq->bufcnt, 0, (BYTE *)&wcbDat, 2);

            if (cbSend < (UINT)wcbDat + 2)
            {
                TraceSz3(udpWarn, "[%08lX] VDP socket message cbData prefix (%d) is too large for a message of %d bytes",
                         pSocket, wcbDat, cbSend);
                return(NETERR_MSGSIZE);
            }

            cbVoi  = cbSend - wcbDat - 2;
            cbSkip = 2;
            cbDat  = wcbDat;
        }
    }

    BOOL fBroadcastVoi = FALSE;

    if (!ipaDst.IsSecure())
    {
        if (ipaDst.IsBroadcast())
        {
            Assert(!fVdp);

            if ((cfgFlags & XNET_STARTUP_BYPASS_SECURITY) == 0)
            {
                // Secure broadcast: voice header carries the title ID and version

                PXBEIMAGE_CERTIFICATE pCert = XeImageHeader()->Certificate;
                ((DWORD *)abVoi)[0] = pCert->TitleID;
                ((DWORD *)abVoi)[1] = pCert->Version;
                uiFlags |= PKTF_TYPE_VDP;
                cbVoi = sizeof(abVoi);
                fBroadcastVoi = TRUE;
                goto checksize;
            }
        }

        uiFlags |= PKTF_TYPE_UDP;
    }
    else
    {
        uiFlags |= fVdp ? PKTF_TYPE_VDP : PKTF_TYPE_XSP_6;
    }

checksize:

    UINT cbMaxSend = ipaDst.IsSecure() ? UDP_MAXIMUM_XSP_SEND : UDP_MAXIMUM_NONXSP_SEND;

    if (cbVoi + cbDat > cbMaxSend)
    {
        if (ipaDst.IsSecure())
        {
            TraceSz4(udpWarn, "S:[%08lX] %s socket can't send %ld bytes.  Maximum is %ld bytes.",
                     pSocket, fVdp ? "VDP" : "UDP", cbSend, cbMaxSend);
        }
        else
        {
            TraceSz4(udpWarn, "NS:[%08lX] %s socket can't send %ld bytes.  Maximum is %ld bytes.",
                     pSocket, fVdp ? "VDP" : "UDP", cbSend, cbMaxSend);
        }
        return(NETERR_MSGSIZE);
    }

    if ((uiFlags & PKTF_TYPE_MASK) < PKTF_TYPE_XSP_6)
    {
        if (fVdp)
        {
            cbDat  = cbSend;
            cbSkip = 0;
            cbVoi  = 0;
        }
    }
    else
    {
        uiFlags |= CPacket::GetCbBpp(pSocket->_ipportSrc, ipportDst) << PKTF_TVO_SHIFT;
    }

    CSendBuf * pSendBuf = (CSendBuf *)PacketAlloc(PTAG_CUdpPacket, uiFlags, cbDat, cbVoi,
                                                  sizeof(CSendBuf), (PFNPKTFREE)&CXnSock::UdpPacketFree);

    if (pSendBuf == NULL)
    {
        TraceSz1(udpWarn, "[%X] Out of memory allocating UDP packet", pSocket);
        return(NETERR_MEMORY);
    }

    pSendBuf->Init(pSocket, cbSend, 2);
    pSendBuf->SetPorts(pSocket->_ipportSrc, ipportDst);

    if (cbDat != 0)
    {
        UdpCopyFromBufs(pSendReq->bufs, pSendReq->bufcnt, cbSkip, pSendBuf->GetPbDat(), cbDat);
    }

    if (cbVoi != 0)
    {
        if (fBroadcastVoi)
            memcpy(pSendBuf->GetPbVoi(), abVoi, cbVoi);
        else
            UdpCopyFromBufs(pSendReq->bufs, pSendReq->bufcnt, cbDat + cbSkip, pSendBuf->GetPbVoi(), cbVoi);
    }

    {
        RaiseToDpc();
        pSocket->IncCbSendBuf(cbSend);
        pSocket->EnqueueSendBuf(pSendBuf);
        IpFillAndXmit(pSendBuf, ipaDst, IPPROTOCOL_UDP, pprte);
    }

    return(NETERR_OK);
}

#else

NTSTATUS CXnSock::UdpSend(CSocket* pSocket, CSendReq * pSendReq, UINT uiFlags)
{
    CSendBuf *      pSendBuf;
    CUdpHdr *       pUdpHdr;
    CIpAddr         ipaDst;
    CRouteEntry **  pprte;

    if (pSendReq->sendtotal > UDP_MAXIMUM_MSS)
    {
        TraceSz3(udpWarn, "[%X] Can't send %ld bytes.  Maximum is %ld bytes.",
                 pSocket, pSendReq->sendtotal, UDP_MAXIMUM_MSS);
        return(NETERR_MSGSIZE);
    }

    Assert((uiFlags & ~(PKTF_POOLALLOC)) == 0);

    uiFlags |= PKTF_TYPE_UDP;

    ipaDst = pSendReq->toaddr ? (CIpAddr)pSendReq->toaddr->sin_addr.s_addr : pSocket->_ipaDst;  /* RXDK: both ternary arms CIpAddr (clang ambiguity) */

#ifdef XNET_FEATURE_IPCFG
    // RXDK: secure (XSP) UDP send is not ported yet; the packet is built as plain UDP and
    // IpXmit will discard it unless the socket is insecure.
    if (ipaDst.IsSecure() || ipaDst.IsBroadcast())
    {
    }
    else
#else
    if (ipaDst.IsSecure())
    {
        uiFlags |= PKTF_TYPE_ESP|PKTF_CRYPT;
    }
    else if (ipaDst.IsBroadcast())
    {
        uiFlags |= PKTF_TYPE_ESP|PKTF_CRYPT;

    #ifdef XNET_FEATURE_INSECURE
        if (cfgFlags & XNET_STARTUP_BYPASS_SECURITY)
        {
            uiFlags &= ~(PKTF_TYPE_ESP|PKTF_CRYPT);
        }
    #endif
    }
    else
#endif
    {
    #ifdef XNET_FEATURE_ONLINE
        if (pSocket->TestFlags(SOCKF_INSECURE))
        {
            uiFlags |= PKTF_XMIT_INSECURE;
        }
    #endif
    }

#ifdef XNET_FEATURE_IPCFG
    pSendBuf = (CSendBuf *)PacketAlloc(PTAG_CUdpPacket, uiFlags, pSendReq->sendtotal, 0,
                                       sizeof(CSendBuf), (PFNPKTFREE)&CXnSock::UdpPacketFree);
#else
    pSendBuf = (CSendBuf *)PacketAlloc(PTAG_CUdpPacket, uiFlags, pSendReq->sendtotal,
                                       sizeof(CSendBuf), (PFNPKTFREE)&CXnSock::UdpPacketFree);
#endif

    if (pSendBuf == NULL)
    {
        TraceSz1(udpWarn, "[%X] Out of memory allocating UDP packet", pSocket);
        return(NETERR_MEMORY);
    }

    pSendBuf->Init(pSocket, pSendReq->sendtotal, 2);

    pUdpHdr = pSendBuf->GetUdpHdr();

    // Make a copy of the user data that's passed in

    if (pSendReq->bufcnt == 1)
    {
        memcpy(pUdpHdr + 1, pSendReq->bufs->buf, pSendReq->sendtotal);
    }
    else
    {
        BYTE *      p      = (BYTE *)(pUdpHdr + 1);
        WSABUF *    bufs   = pSendReq->bufs;
        UINT        bufcnt = pSendReq->bufcnt;

        while (bufcnt--)
        {
            memcpy(p, bufs->buf, bufs->len);
            p += bufs->len;
            bufs++;
        }
    }

    if (pSendReq->toaddr)
    {
        pUdpHdr->_ipportSrc = pSocket->_ipportSrc;
        pUdpHdr->_ipportDst = pSendReq->toaddr->sin_port;
        pprte               = NULL;
    }
    else
    {
        pUdpHdr->_ipportSrc = pSocket->_ipportSrc;
        pUdpHdr->_ipportDst = pSocket->_ipportDst;
        pprte               = &pSocket->_prte;
    }

    pUdpHdr->_wLen = HTONS(sizeof(CUdpHdr) + pSendReq->sendtotal);
    pUdpHdr->_wChecksum = 0;

    {
        RaiseToDpc();
        pSocket->IncCbSendBuf(pSendReq->sendtotal);
        pSocket->EnqueueSendBuf(pSendBuf);
        TraceUdpHdr(pktXmit, pSocket, pUdpHdr, pSendReq->sendtotal);
        IpFillAndXmit(pSendBuf, ipaDst, IPPROTOCOL_UDP, pprte);
    }

    return(NETERR_OK);
}

#endif // XNET_FEATURE_IPCFG

void CXnSock::UdpPacketFree(CPacket * ppkt)
{
    ICHECK(SOCK, UDPC|SDPC);

    CSendBuf * pSendBuf = (CSendBuf *)ppkt;

    if (pSendBuf->Release() > 0)
    {
        CSocket * pSocket = pSendBuf->GetSocket();
        pSocket->DequeueSendBuf(pSendBuf);
        pSocket->DecCbSendBuf(pSendBuf->GetCbBuf());

        if (!pSocket->IsSendBufFull())
        {
            if (pSocket->HasSendReq())
            {
                CSendReq * pSendReq = pSocket->GetSendReq();
                NTSTATUS status = UdpSend(pSocket, pSendReq, PKTF_POOLALLOC);
                pSendReq->_pWsaOverlapped->_ioxfercnt = pSendReq->sendtotal;
                SockReqComplete(pSocket, pSendReq, status);
            }
            else
            {
                pSocket->SignalEvent(SOCKF_EVENT_WRITE);
            }
        }
    }

    PacketFree(ppkt);
}
