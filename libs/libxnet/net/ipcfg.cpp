/*
 * Reconstructed 2026 - Team Resurgent, from the behaviour of ipcfg.obj in the
 * 5849 XDK xnet library (member functions of CXnIp), laid onto the libxnet
 * class structure.  Portions of the surrounding stack remain
 * Copyright (c) Microsoft Corporation - Xbox XDK.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * XNet stack -- 5849 IP configuration engine (ipcfg).
 *
 * Replaces the old DHCP-only client with the 5849 28-state configuration machine:
 * static / DHCP / PPPoE / AutoIP, saved lease handling, the XNetConfigParams ->
 * state plumbing and XNetConfigStatus reporting.
 *
 * STAGE 2 of the port: configuration entry points, state machine and timer.
 * The packet-level halves (IpXmitDhcp/IpRecvDhcp, PPPoE discovery, LCP, PAP/CHAP)
 * are stage 3/4; until they land they are provided as clearly marked stubs under
 * XNET_IPCFG_STUBS.  The whole file is compiled only with XNET_FEATURE_IPCFG, which
 * is OFF in the default build (the legacy ipdhcp.cpp is still active there).
 */

#include "xnp.h"
#include "xnver.h"

#ifdef XNET_FEATURE_IPCFG

#include "phy.h"
#include "md5.h"

ExternTag(ArpWarn);
DefineTag(cfgInfo, 0);
DefineTag(cfgDump, 0);
DefineTag(cfgWarn, 0);

// ---------------------------------------------------------------------------------------
// Configuration state (IpConfigSetState) and flags
// ---------------------------------------------------------------------------------------

#define IPCS_ETHERNET_BOUND         0x00
#define IPCS_STATIC_INIT            0x01
#define IPCS_STATIC_CHECK_IPADDR    0x02
#define IPCS_STATIC_CHECK_GATEWAY   0x03
#define IPCS_STATIC_DHCPINFORM      0x04
#define IPCS_STATIC_BOUND           0x05
#define IPCS_DHCP_INIT              0x06
#define IPCS_DHCP_CHECK_SAVED_IPADDR 0x07
#define IPCS_DHCP_REBOOTING         0x08
#define IPCS_DHCP_DISCOVERING       0x09
#define IPCS_DHCP_REQUESTING        0x0a
#define IPCS_DHCP_CHECK_IPADDR      0x0b
#define IPCS_DHCP_BOUND             0x0c
#define IPCS_DHCP_RENEWING          0x0d
#define IPCS_DHCP_REBINDING         0x0e
#define IPCS_DHCP_DECLINING         0x0f
#define IPCS_PPPOE_INIT             0x10
#define IPCS_PPPOE_DISCOVERING      0x11
#define IPCS_PPPOE_REQUESTING       0x12
#define IPCS_PPPOE_LCP              0x13
#define IPCS_PPPOE_AUTH             0x14
#define IPCS_PPPOE_IPCP             0x15
#define IPCS_PPPOE_BOUND            0x16
#define IPCS_AUTOIP_INIT            0x17
#define IPCS_AUTOIP_DISCOVERING     0x18
#define IPCS_AUTOIP_CHECK_IPADDR    0x19
#define IPCS_AUTOIP_DECLINING       0x1a
#define IPCS_AUTOIP_BOUND           0x1b

// _wConfigFlags
#define CFGF_MANUAL         0x0001  // caller supplied the config (XNetConfig with dwFlags & 1)
#define CFGF_TROUBLESHOOT   0x0002  // troubleshooter mode
#define CFGF_PPPOE_BUFFER   0x0004  // _pbPppoe is allocated (discover concentrators)
#define CFGF_PARAMS_DIRTY   0x0008  // XNetConfigParams needs to be saved (lease / session changed)
#define CFGF_SAVED_LEASE    0x0010  // a valid saved lease was loaded
#define CFGF_DNS_PARAMS     0x0040  // DNS servers came from the params
#define CFGF_UPNP           0x0100  // UPnP gateway data was handed to the caller

// XNetConfigParams.wFlags are XNET_CONFIG_PARAMS_FLAG_* (winsockp.h)

// Error marker OR'd into _dwConfigStatus
#define CFGS_ERROR          0x80000000

// XNET_STARTUP_* as bits of cfgFlags (winsockx.h): 1 bypass security, 2 bypass DHCP, 4 allow AutoIP
#define CFG_FLAG_BYPASS_SECURITY    0x01
#define CFG_FLAG_BYPASS_DHCP        0x02
#define CFG_FLAG_ALLOW_AUTOIP       0x04

// Earliest FILETIME a saved lease may carry (a lease older than the 5849 XDK era is bogus)
#define CFG_FILETIME_MIN    0x01C1925741648000i64

#define CFG_PORT_XSP_DEFAULT        HTONS_(3074)

// XnUnkStr: formats an unknown value into one of four rotating 32-byte buffers (5849 ipcfg.obj)
static char * WINAPI XnUnkStr(const char * pszFmt, UINT uiVal)
{
    static char s_chStaticBufferXnUnkStr[4 * 32];
    static LONG s_lStaticBufferXnUnkStr = 0;

    LONG  l  = ++s_lStaticBufferXnUnkStr;
    char * pch = &s_chStaticBufferXnUnkStr[(l % 4) * 32];

    _snprintf(pch, 32, pszFmt, uiVal);

    return(pch);
}

static const char * XnIpcsStr(BYTE bState)
{
    switch (bState)
    {
        case IPCS_ETHERNET_BOUND:           return("ETHERNET_BOUND");
        case IPCS_STATIC_INIT:              return("STATIC_INIT");
        case IPCS_STATIC_CHECK_IPADDR:      return("STATIC_CHECK_IPADDR");
        case IPCS_STATIC_CHECK_GATEWAY:     return("STATIC_CHECK_GATEWAY");
        case IPCS_STATIC_DHCPINFORM:        return("STATIC_DHCPINFORM");
        case IPCS_STATIC_BOUND:             return("STATIC_BOUND");
        case IPCS_DHCP_INIT:                return("DHCP_INIT");
        case IPCS_DHCP_CHECK_SAVED_IPADDR:  return("DHCP_CHECK_SAVED_IPADDR");
        case IPCS_DHCP_REBOOTING:           return("DHCP_REBOOTING");
        case IPCS_DHCP_DISCOVERING:         return("DHCP_DISCOVERING");
        case IPCS_DHCP_REQUESTING:          return("DHCP_REQUESTING");
        case IPCS_DHCP_CHECK_IPADDR:        return("DHCP_CHECK_IPADDR");
        case IPCS_DHCP_BOUND:               return("DHCP_BOUND");
        case IPCS_DHCP_RENEWING:            return("DHCP_RENEWING");
        case IPCS_DHCP_REBINDING:           return("DHCP_REBINDING");
        case IPCS_DHCP_DECLINING:           return("DHCP_DECLINING");
        case IPCS_PPPOE_INIT:               return("PPPOE_INIT");
        case IPCS_PPPOE_DISCOVERING:        return("PPPOE_DISCOVERING");
        case IPCS_PPPOE_REQUESTING:         return("PPPOE_REQUESTING");
        case IPCS_PPPOE_LCP:                return("PPPOE_LCP");
        case IPCS_PPPOE_AUTH:               return("PPPOE_AUTH");
        case IPCS_PPPOE_IPCP:               return("PPPOE_IPCP");
        case IPCS_PPPOE_BOUND:              return("PPPOE_BOUND");
        case IPCS_AUTOIP_INIT:              return("AUTOIP_INIT");
        case IPCS_AUTOIP_DISCOVERING:       return("AUTOIP_DISCOVERING");
        case IPCS_AUTOIP_CHECK_IPADDR:      return("AUTOIP_CHECK_IPADDR");
        case IPCS_AUTOIP_DECLINING:         return("AUTOIP_DECLINING");
        case IPCS_AUTOIP_BOUND:             return("AUTOIP_BOUND");
    }
    return(XnUnkStr("IPCS_%d", bState));
}

static const char * XnLcpsStr(BYTE bState)
{
    switch (bState)
    {
        case 0: return("LCPS_CLOSED");
        case 1: return("LCPS_REQ_SENT");
        case 2: return("LCPS_ACK_RECV");
        case 3: return("LCPS_ACK_SENT");
        case 4: return("LCPS_OPENED");
    }
    return(XnUnkStr("LCPS_%d", bState));
}

// Protocol numbers are in network byte order here (0x21c0 == PPP_LCP 0xC021, 0x2180 == IPCP 0x8021,
// 0x23c0 == PAP 0xC023, 0x23c2 == CHAP 0xC223, 0x2100 == IP 0x0021).
static const char * XnLcpCodeStr(BYTE bCode, WORD wProt)
{
    if (wProt == 0x21c0 || wProt == 0x2180)
    {
        switch (bCode)
        {
            case 1:    return("CONFIGURE_REQUEST");
            case 2:    return("CONFIGURE_ACK");
            case 3:    return("CONFIGURE_NAK");
            case 4:    return("CONFIGURE_REJECT");
            case 5:    return("TERMINATE_REQUEST");
            case 6:    return("TERMINATE_ACK");
            case 7:    return("CODE_REJECT");
            case 8:    return("PROTOCOL_REJECT");
            case 9:    return("ECHO_REQUEST");
            case 10:   return("ECHO_REPLY");
            case 0xb:  return("DISCARD_REQUEST");
        }
    }
    else if (wProt == 0x23c2)
    {
        if (bCode == 1) return("CHALLENGE");
        if (bCode == 2) return("RESPONSE");
        if (bCode == 3) return("SUCCESS");
        if (bCode == 4) return("FAILURE");
    }
    else if (wProt == 0x23c0)
    {
        if (bCode == 1) return("AUTH_REQ");
        if (bCode == 2) return("AUTH_ACK");
        if (bCode == 3) return("AUTH_NAK");
    }

    return(XnUnkStr("LCP_CODE_%d", bCode));
}

static const char * XnLcpOptStr(BYTE bOpt, WORD wProt)
{
    if (wProt == 0x21c0)
    {
        switch (bOpt)
        {
            case 1:    return("LCP_OPT_MRU");
            case 3:    return("LCP_OPT_AUTH_PROT");
            case 4:    return("LCP_OPT_QUAL_PROT");
            case 5:    return("LCP_OPT_MAGIC_NUMBER");
            case 7:    return("LCP_OPT_PFC");
            case 8:    return("LCP_OPT_ACFC");
            case 0xd:  return("LCP_OPT_CALLBACK");
            case 0x11: return("LCP_OPT_MULTILINK_MRRU");
            case 0x13: return("LCP_OPT_MULTILINK_DISC");
            case 0x17: return("LCP_OPT_LINK_DISC_BACP");
        }
    }
    else if (wProt == 0x2180)
    {
        switch (bOpt)
        {
            case 1:    return("IPCP_OPT_IP_ADDRESSES");
            case 2:    return("IPCP_OPT_IP_COMPRESSION");
            case 3:    return("IPCP_OPT_IP_ADDRESS");
            case 0x81: return("IPCP_OPT_DNS_PRIMARY");
            case 0x82: return("IPCP_OPT_NBNS_PRIMARY");
            case 0x83: return("IPCP_OPT_DNS_SECONDARY");
            case 0x84: return("IPCP_OPT_NBNS_SECONDARY");
        }
    }

    return(XnUnkStr("LCP_OPT_%d", bOpt));
}

static const char * XnPppProtStr(WORD wProt)
{
    switch (wProt)
    {
        case 0x2100: return("PPP_IP");
        case 0x2180: return("PPP_IPCP");
        case 0x21c0: return("PPP_LCP");
        case 0x23c0: return("PPP_PAP");
        case 0x23c2: return("PPP_CHAP");
    }
    return(XnUnkStr("PPP_%04X", wProt));
}

// ---------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------

// Copies a (possibly unterminated) string of at most cchSrc chars into a buffer of cchDst.
// Returns 1 if the whole string fit; otherwise the destination is zeroed and 0 is returned.
INT CXnIp::IpConfigCopyString(char * pchDst, UINT cchDst, const char * pchSrc, UINT cchSrc)
{
    TCHECK(UDPC|SDPC);
    Assert(cchDst > 0 && cchDst >= cchSrc);

    char * pch = pchDst;
    UINT   cch = cchDst;

    for (; cch > 1 && cchSrc != 0 && *pchSrc != '\0'; ++pchSrc)
    {
        *pch++ = *pchSrc;
        --cch;
        --cchSrc;
    }

    *pch = '\0';

    if (cchSrc == 0 || *pchSrc == '\0')
    {
        return(1);
    }

    memset(pchDst, 0, cchDst);
    return(0);
}

extern "C" int __cdecl _wcsnicmp(const WCHAR * pwA, const WCHAR * pwB, size_t cw);

// Case-insensitive string compare of two UTF-8 strings (<= 64 UTF-16 units).
INT CXnIp::IpConfigEqualString(const char * pchA, UINT cchA, const char * pchB, UINT cchB)
{
    ICHECK(IP, USER|UDPC|SDPC);

    WCHAR   awA[64];
    WCHAR   awB[64];

    if (cchA == 0 || cchB == 0)
    {
        return(cchA == cchB);
    }

    UINT cwA = MultiByteToWideChar(CP_UTF8, 0, pchA, cchA, awA, 64) >> 1;
    UINT cwB = MultiByteToWideChar(CP_UTF8, 0, pchB, cchB, awB, 64) >> 1;

    return(cwA == cwB && cwA <= 64 && _wcsnicmp(awA, awB, cwA) == 0);
}

// ---------------------------------------------------------------------------------------
// CXnEnet / CXnIp helpers (live in enet.cpp / ip.cpp in 5849; kept with the ipcfg port)
// ---------------------------------------------------------------------------------------

// Flushes the ARP cache.  fAll == FALSE: the waiting packets are failed (destination
// unreachable); fAll == TRUE: the stack is shutting down and they are discarded.
void CXnEnet::EnetArpFlush(BOOL fAll)
{
    ICHECK(ENET, UDPC|SDPC);

#ifdef XNET_FEATURE_ARP
    CArpEntry * pae = _aae;
    UINT        cae = dimensionof(_aae);

    for (; cae > 0; --cae, ++pae)
    {
        if (!pae->_pqWait.IsEmpty())
        {
            if (!fAll)
            {
                TraceSz3(ArpWarn, "EnetArpFlush: %s is unreachable.  Discarding %d waiting packet%s.",
                         pae->_ipa.Str(), pae->_pqWait.Count(), pae->_pqWait.Count() == 1 ? "" : "s");
                pae->_pqWait.Complete(this);
            }
            else
            {
                TraceSz2(Warning, "EnetArpFlush: Enet shutdown with %d packet(s) queued for ARP %s",
                         pae->_pqWait.Count(), pae->_ipa.Str());
                pae->_pqWait.Discard(this);
            }
        }
    }

    _ipaCheck    = 0;
    _fCheckProbe = FALSE;
    _paeLast     = _aae;

    memset(_aae, 0, sizeof(_aae));

    TimerSet(&_timerArp, TIMER_INFINITE);
#endif
}

// ipaTarget == 0xFFFFFFFF announces our own address (gratuitous ARP reply); otherwise sends
// an ARP request from ipaSender for ipaTarget (a probe when ipaSender is zero) and arms the
// conflict check in ArpRecv.
void CXnEnet::EnetXmitArp(CIpAddr ipaSender, CIpAddr ipaTarget, BOOL fProbe)
{
    ICHECK(ENET, UDPC|SDPC);

#ifdef XNET_FEATURE_ARP
    WORD wOp;

    if (ipaTarget == 0xFFFFFFFF)
    {
        ipaSender = _ipa;
        ipaTarget = _ipa;
        wOp       = ARP_OP_REPLY;
    }
    else
    {
        _ipaCheck    = ipaTarget;
        _fCheckProbe = fProbe;

        if (ipaTarget == 0)
        {
            return;
        }

        wOp = ARP_OP_REQUEST;
    }

    ArpXmit(wOp, ipaTarget, ipaSender, NULL);
#endif
}

// ---------------------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------------------

// Fills the XNetConfigStatus for XNetGetConfigStatus.
INT CXnIp::IpConfigStatus(XNetConfigStatus * pxncs)
{
    TCHECK(USER);

    memset(pxncs, 0, sizeof(XNetConfigStatus));

    CRaiseToDpc irql(this);

    pxncs->dwFlags = _dwConfigStatus;
    pxncs->ina.s_addr = _ipa._dw;
    pxncs->inaMask.s_addr = _ipaMask._dw;

    for (UINT i = 0; i < 4; ++i)
    {
        pxncs->ainaGateways[i].s_addr = _aipaGateways[i]._dw;
        pxncs->ainaDnsServers[i].s_addr = _aipaDnsServers[i]._dw;
    }

    if (_wConfigFlags & CFGF_PPPOE_BUFFER)
    {
        Assert(_pbPppoe != NULL);
        pxncs->cConfigPppoe = *(DWORD *)_pbPppoe;
        pxncs->pConfigPppoe = (XNetConfigPppoe *)(_pbPppoe + 4);
    }

    if (_bConfigState > IPCS_DHCP_BOUND - 1 && _bConfigState < IPCS_DHCP_DECLINING &&
        (!_eaDhcpServer.IsZero()))
    {
        BOOL fSame = _eaDhcpServer.IsEqual(_eaConfigUPnP);

        if (!fSame || (_ipportConfigUPnP._w != 0 && !(_wConfigFlags & CFGF_UPNP)))
        {
            pxncs->fConfigUPnP = TRUE;
            WORD wPort = fSame ? _ipportConfigUPnP._w : CFG_PORT_XSP_DEFAULT;
            pxncs->wPortUPnP = NTOHS(wPort);
        }
    }

    return(0);
}

// Called by XNetConfig when the saved XNetConfigParams should be updated from the live
// state (returns whether an update is wanted when pxncp is NULL).
INT CXnIp::IpConfigParamsUpdate(XNetConfigParams * pxncp)
{
    TCHECK(USER);

    CRaiseToDpc irql(this);
    if (pxncp == NULL)
    {
        return((_wConfigFlags & CFGF_PARAMS_DIRTY) >> 3);
    }

    _wConfigFlags &= ~CFGF_PARAMS_DIRTY;

    memcpy(pxncp->abEnetPppoeServer, _eaPppoeServer._ab, sizeof(pxncp->abEnetPppoeServer));
    pxncp->wPppoeSessionId = _wPppoeSessionId;
    pxncp->liTimeOfLease.QuadPart = 0;

    if (_bConfigState == IPCS_DHCP_BOUND || _bConfigState == IPCS_DHCP_RENEWING ||
        _bConfigState == IPCS_DHCP_REBINDING)
    {
        LARGE_INTEGER liNow;
        KeQuerySystemTime(&liNow);

        if (liNow.QuadPart >= CFG_FILETIME_MIN)
        {
            UINT uiElapsed = (_dwTick - _dwDhcpLeaseAcqTick) / TICKS_PER_SECOND;

            if (uiElapsed <= _dwDhcpLeaseExp)
            {
                UINT uiRemain = _dwDhcpLeaseExp - uiElapsed;
                UINT uiMax    = cfgDhcpMaxSavedLeaseTimeInDays * 86400;

                if (uiRemain > uiMax)
                {
                    uiRemain = uiMax;
                }

                if (uiRemain >= (UINT)cfgDhcpMinSavedLeaseTimeInHours * 3600)
                {
                    pxncp->liTimeOfLease      = liNow;
                    pxncp->dwSecsInLease      = uiRemain;
                    pxncp->inaLease.s_addr    = _ipaConfig._dw;
                    pxncp->inaMaskLease.s_addr = _ipaConfigMask._dw;
                    pxncp->inaServerLease.s_addr = _ipaDhcpServer._dw;

                    for (UINT i = 0; i < 4; ++i)
                    {
                        pxncp->ainaGatewaysLease[i].s_addr   = _aipaConfigGateways[i]._dw;
                        pxncp->ainaDnsServersLease[i].s_addr = _aipaConfigDnsServers[i]._dw;
                    }
                }
            }
        }
    }

    return(1);
}

// Records the UPnP gateway (and our XSP port) for the config params.
INT CXnIp::IpConfigUPnPUpdate(XNetConfigParams * pxncp, WORD wPort)
{
    CRaiseToDpc irql(this);
    INT         ret = 0;

    _ipportXsp = wPort ? CIpPort(HTONS_(wPort)) : CIpPort(CFG_PORT_XSP_DEFAULT);

    if (_bConfigState > IPCS_DHCP_REQUESTING + 1 && _bConfigState < IPCS_DHCP_DECLINING &&
        !_eaDhcpServer.IsZero())
    {
        memcpy(pxncp->abEnetUPnP, _eaDhcpServer._ab, sizeof(pxncp->abEnetUPnP));
        pxncp->wPortUPnP = wPort;

        _wConfigFlags |= CFGF_UPNP;
        _eaConfigUPnP = _eaDhcpServer;
        _ipportConfigUPnP = CIpPort(HTONS_(wPort));
        ret = 1;
    }

    return(ret);
}

// ---------------------------------------------------------------------------------------
// IpConfig: start (or stop) configuring the interface from an XNetConfigParams
// ---------------------------------------------------------------------------------------

INT CXnIp::IpConfig(const XNetConfigParams * pxncp, DWORD dwFlags)
{
    TraceSz2(cfgInfo, "IpConfig - pxncp %08lX dwFlags %08lX", (DWORD)pxncp, dwFlags);

    CRaiseToDpc irql(this);
    INT         err = 0;
    BYTE        bState;

    if (pxncp == NULL)
    {
        _wConfigFlags &= ~CFGF_TROUBLESHOOT;
        return(0);
    }

    IpConfigReset();
    _dwConfigStatus = 0;

    if (dwFlags & XNET_CONFIG_TROUBLESHOOT)
    {
        _wConfigFlags |= CFGF_MANUAL;

        if (dwFlags & XNET_CONFIG_TROUBLESHOOT_PPPOE)
        {
            _wConfigFlags |= CFGF_TROUBLESHOOT;
        }

        if (dwFlags & 4)
        {
            _pbPppoe = (BYTE *)PoolAllocZ((UINT)cfgPppoeDiscoverServerLimit * sizeof(XNetConfigPppoe) + 4, 0x4a54454e);

            if (_pbPppoe == NULL)
            {
                IpConfigSetState(IPCS_ETHERNET_BOUND, FALSE);
                return(WSAENOBUFS);
            }

            _wConfigFlags |= CFGF_PPPOE_BUFFER;
        }
    }

    if (!(cfgFlags & CFG_FLAG_BYPASS_SECURITY))
    {
        IpConfigSetState(IPCS_ETHERNET_BOUND, FALSE);
        return(0);
    }

    if (!(_wConfigFlags & CFGF_MANUAL))
    {
        memcpy(_eaConfigUPnP._ab, pxncp->abEnetUPnP, sizeof(_eaConfigUPnP._ab));
        _ipportConfigUPnP = CIpPort(HTONS_(pxncp->wPortUPnP));
    }

    if (!(PhyGetLinkState(0) & 1))
    {
        _dwConfigStatus |= CFGS_ERROR | 0x10;
        IpConfigSetState(IPCS_ETHERNET_BOUND, FALSE);
        return(0);
    }

    if (pxncp->wFlags & XNET_CONFIG_PARAMS_FLAG_ENET)
    {
        const BYTE * pbEa = pxncp->abEnet;
        BOOL         fZero = (*(DWORD *)pbEa == 0 && *(WORD *)(pbEa + 4) == 0);

        if (fZero || (pbEa[0] & 1))
        {
            _dwConfigStatus |= CFGS_ERROR | 0x40;
        }
        else
        {
            _dwConfigStatus |= 0x20;
            NicSetEa(pbEa);
        }
    }

    if (pxncp->wFlags & XNET_CONFIG_PARAMS_FLAG_DNS)
    {
        _dwConfigStatus |= 0x08;
        _wConfigFlags |= CFGF_DNS_PARAMS;

        CIpAddr * pipaDns = _aipaConfigDnsServers;

        for (UINT i = 0; i < 2; ++i)
        {
            CIpAddr ipa = pxncp->ainaDnsServers[i].s_addr;

            if (ipa._dw != 0)
            {
                if (!ipa.IsValidUnicast())
                {
                    _dwConfigStatus |= CFGS_ERROR | 0x80;
                }
                else
                {
                    *pipaDns++ = ipa;
                }
            }
        }
    }

    if (pxncp->wFlags & XNET_CONFIG_PARAMS_FLAG_PPPOE)
    {
        _dwConfigStatus |= 0x02;

        if (!(_wConfigFlags & CFGF_PPPOE_BUFFER))
        {
            if (!IpConfigCopyString(_achPppoeUserName, sizeof(_achPppoeUserName), pxncp->achPppoeUserName, sizeof(pxncp->achPppoeUserName)))
                _dwConfigStatus |= CFGS_ERROR | 0x100;
            if (!IpConfigCopyString(_achPppoePassword, sizeof(_achPppoePassword), pxncp->achPppoePassword, sizeof(pxncp->achPppoePassword)))
                _dwConfigStatus |= CFGS_ERROR | 0x200;
            if (!IpConfigCopyString(_achPppoeServer, sizeof(_achPppoeServer), pxncp->achPppoeServer, sizeof(pxncp->achPppoeServer)))
                _dwConfigStatus |= CFGS_ERROR | 0x400;
            if (!IpConfigCopyString(_achPppoeService, sizeof(_achPppoeService), pxncp->achPppoeService, sizeof(pxncp->achPppoeService)))
                _dwConfigStatus |= CFGS_ERROR | 0x800;
        }

        memcpy(_eaPppoeServerConfig._ab, pxncp->abEnetPppoeServer, sizeof(_eaPppoeServerConfig._ab));
        _wPppoeSessionIdConfig = pxncp->wPppoeSessionId;
        _dwTickPppoeRecv = _dwTick;

        bState = (_dwConfigStatus & 0x08000000) ? IPCS_ETHERNET_BOUND : IPCS_PPPOE_INIT;
        IpConfigSetState(bState, FALSE);
        return(0);
    }

    if (pxncp->wFlags & XNET_CONFIG_PARAMS_FLAG_STATIC)
    {
        _dwConfigStatus |= 0x04;

        _ipaConfig = pxncp->ina.s_addr;
        _ipaConfigMask = pxncp->inaMask.s_addr;
        _aipaConfigGateways[0] = pxncp->inaGateway.s_addr;

        if (!_ipaConfig.IsValidUnicast())
        {
            _ipaConfig = 0;
            _dwConfigStatus |= CFGS_ERROR | 0x100;
        }

        if (_ipaConfigMask._dw == 0 || !_ipaConfigMask.IsValidMask())
        {
            _ipaConfigMask = _ipaConfig.DefaultMask();
            _dwConfigStatus |= CFGS_ERROR | 0x200;
        }

        if (!_aipaConfigGateways[0].IsValidUnicast() ||
            (_ipaConfig._dw != 0 &&
             (_ipaConfig._dw & _ipaConfigMask._dw) != (_ipaConfigMask._dw & _aipaConfigGateways[0]._dw)))
        {
            _aipaConfigGateways[0] = 0;
            _dwConfigStatus |= CFGS_ERROR | 0x400;
        }

        IpConfigSetState(_ipaConfig._dw != 0 ? IPCS_STATIC_INIT : IPCS_ETHERNET_BOUND, FALSE);
        return(0);
    }

    if (cfgFlags & CFG_FLAG_BYPASS_DHCP)
    {
        IpConfigSetState(IPCS_AUTOIP_INIT, FALSE);
        return(0);
    }

    // DHCP (optionally with a saved lease)

    if (!IpConfigCopyString(_achDhcpHostName, sizeof(_achDhcpHostName), pxncp->achDhcpHostName, sizeof(pxncp->achDhcpHostName)))
    {
        _dwConfigStatus |= CFGS_ERROR | 0x100;
    }

    if (!(_wConfigFlags & CFGF_MANUAL))
    {
        BOOL fInvalid = FALSE;

        _ipaConfig = pxncp->inaLease.s_addr;

        if (_ipaConfig._dw != 0 && !_ipaConfig.IsValidUnicast())
        {
            _ipaConfig = 0;
            fInvalid = TRUE;
        }
        else if (pxncp->liTimeOfLease.QuadPart != 0)
        {
            DWORD dwMask = pxncp->inaMaskLease.s_addr;
            DWORD dwTmp  = ~NTOHL(dwMask);
            CIpAddr ipaServer = pxncp->inaServerLease.s_addr;

            if (pxncp->liTimeOfLease.QuadPart >= CFG_FILETIME_MIN &&
                pxncp->dwSecsInLease >= (DWORD)cfgDhcpMinSavedLeaseTimeInHours * 3600 &&
                pxncp->dwSecsInLease <= (DWORD)cfgDhcpMaxSavedLeaseTimeInDays * 86400 &&
                _ipaConfig.IsValidUnicast() &&
                (dwTmp & (dwTmp + 1)) == 0 &&
                ipaServer.IsValidUnicast())
            {
                BOOL fOk = TRUE;

                // gateways, then DNS servers: non-zero entries must be valid unicast, zero ends a list
                for (UINT i = 0; i < 2 && fOk; ++i)
                {
                    const IN_ADDR * pina  = i == 0 ? pxncp->ainaGatewaysLease : pxncp->ainaDnsServersLease;
                    for (UINT j = 0; j < 4; ++j)
                    {
                        CIpAddr ipa = pina[j].s_addr;
                        if (ipa._dw == 0)
                            break;
                        if (!ipa.IsValidUnicast())
                        {
                            fOk = FALSE;
                            break;
                        }
                    }
                }

                if (fOk)
                {
                    LARGE_INTEGER liNow;
                    KeQuerySystemTime(&liNow);

                    LONGLONG llEnd = pxncp->liTimeOfLease.QuadPart + (LONGLONG)pxncp->dwSecsInLease * 10000000;

                    if (liNow.QuadPart >= pxncp->liTimeOfLease.QuadPart && liNow.QuadPart < llEnd)
                    {
                        UINT uiRemain = pxncp->dwSecsInLease - (UINT)((liNow.QuadPart - pxncp->liTimeOfLease.QuadPart) / 10000000);

                        if (uiRemain >= (UINT)cfgDhcpMinSavedLeaseTimeInHours * 3600)
                        {
                            _dwDhcpLeaseAcqTick = _dwTick;
                            _dwDhcpLeaseT1  = uiRemain >> 1;
                            _dwDhcpLeaseT2  = (uiRemain * 7) >> 3;
                            _dwDhcpLeaseExp = uiRemain;
                            _ipaConfig      = pxncp->inaLease.s_addr;
                            _ipaConfigMask  = pxncp->inaMaskLease.s_addr;
                            _ipaDhcpServer  = ipaServer;

                            for (UINT i = 0; i < 4; ++i)
                            {
                                _aipaConfigGateways[i] = pxncp->ainaGatewaysLease[i].s_addr;
                            }

                            if (!(_wConfigFlags & CFGF_DNS_PARAMS))
                            {
                                for (UINT i = 0; i < 4; ++i)
                                {
                                    _aipaConfigDnsServers[i] = pxncp->ainaDnsServersLease[i].s_addr;
                                }
                            }

                            _wConfigFlags |= CFGF_SAVED_LEASE;
                            IpConfigSetState(IPCS_DHCP_INIT, FALSE);
                            return(0);
                        }
                    }

                    TraceSz(cfgInfo, "DHCP saved lease is expired (or about to expire) and is being ignored.");
                    _dwConfigStatus |= 0x200;
                    IpConfigSetState(IPCS_DHCP_INIT, FALSE);
                    return(0);
                }
            }

            fInvalid = TRUE;
        }
        else
        {
            // no saved lease
            IpConfigSetState(IPCS_DHCP_INIT, FALSE);
            return(0);
        }

        if (fInvalid)
        {
            TraceSz(cfgWarn, "DHCP saved lease is invalid and is being ignored.");
            _dwConfigStatus |= 0x400;
        }
    }

    IpConfigSetState(IPCS_DHCP_INIT, FALSE);
    return(0);
}

// ---------------------------------------------------------------------------------------
// Lifetime: Init / Term / Reset
// ---------------------------------------------------------------------------------------

// XNADDR flags for IpGetXnAddr, derived from the configuration state (5849 0x42f6cc).
DWORD CXnIp::IpConfigXnAddrFlags()
{
    DWORD dwStatus = _dwConfigStatus;
    DWORD dwFlags  = 0;

    if (dwStatus & XNET_STATUS_PENDING)
    {
        BYTE bState = _bConfigState;

        if (bState == IPCS_STATIC_BOUND)
            dwFlags = XNET_GET_XNADDR_STATIC;
        else if (bState == IPCS_DHCP_BOUND || bState == IPCS_DHCP_RENEWING || bState == IPCS_DHCP_REBINDING)
            dwFlags = XNET_GET_XNADDR_DHCP;
        else
            dwFlags = XNET_GET_XNADDR_ETHERNET;

        if (_aipaGateways[0]._dw != 0)
            dwFlags |= XNET_GET_XNADDR_GATEWAY;

        if (_aipaDnsServers[0]._dw != 0)
            dwFlags |= XNET_GET_XNADDR_DNS;

        if ((LONG)dwStatus < 0)
            dwFlags |= XNET_GET_XNADDR_TROUBLESHOOT;
    }

    return dwFlags;
}

LONG CXnIp::IpConfigInit()
{
    _timerConfig.Init((PFNTIMER)&CXnIp::IpConfigTimer);
    _dwConfigXid = RandLong();
    return(0);
}

void CXnIp::IpConfigTerm()
{
    TimerSet(&_timerConfig, TIMER_INFINITE);
    PoolFree(_pbPppoe);
    _pbPppoe = NULL;
}

void CXnIp::IpConfigReset()
{
    TCHECK(UDPC|SDPC);

    IpConfigResetPppoe(NULL, 0, 0);
    TimerSet(&_timerConfig, TIMER_INFINITE);
    EnetArpFlush(FALSE);
    RouteListOrphan();

    if (_pSecReg != NULL)
    {
        CSecReg * psr  = _pSecReg;
        CSecReg * psrE = _pSecReg + cfgSecRegMax;

        for (; psr < psrE; ++psr)
        {
            if (psr->_dwSpiRecv != 0 && !psr->TestFlags(SRF_SYSTEMLINK))
            {
                SecRegSetTerm(psr, 0);
            }
        }
    }

    SockReset(0);
    NicSetEa(NULL);
    PoolFree(_pbPppoe);

    // zero everything from _bConfigState up to (not including) _timerConfig
    memset(&_bConfigState, 0, (BYTE *)&_timerConfig - (BYTE *)&_bConfigState);

    _ipa     = 0;
    _ipaMask = 0;
    _bConfigState = IPCS_ETHERNET_BOUND;

    for (UINT i = 0; i < 4; ++i)
    {
        _aipaGateways[i]   = 0;
        _aipaDnsServers[i] = 0;
    }

    _ipportXsp = CIpPort(CFG_PORT_XSP_DEFAULT);
}

// ---------------------------------------------------------------------------------------
// Failure / completion
// ---------------------------------------------------------------------------------------

void CXnIp::IpConfigFailed(DWORD dwStatus)
{
    TCHECK(UDPC|SDPC);

    BYTE bState = _bConfigState;

    if (bState == IPCS_STATIC_BOUND || bState == IPCS_DHCP_BOUND ||
        bState == IPCS_DHCP_REBINDING || bState == IPCS_PPPOE_BOUND)
    {
        IpConfigReset();
    }
    else
    {
        _dwConfigStatus |= dwStatus;

        if (bState == IPCS_PPPOE_AUTH)
        {
            _dwConfigStatus |= 0x80010000;
        }
    }

    IpConfigSetState(IPCS_ETHERNET_BOUND, FALSE);
}

void CXnIp::IpConfigComplete()
{
    TCHECK(UDPC|SDPC);

    TraceSz1(cfgInfo, "IpConfigComplete - %s", XnIpcsStr(_bConfigState));

    if (!(_dwConfigStatus & XNET_STATUS_PENDING))
    {
        _dwConfigStatus |= XNET_STATUS_PENDING;

        if (_bConfigState != IPCS_ETHERNET_BOUND)
        {
            for (UINT i = 0; i < 4; ++i)
            {
                _aipaGateways[i]   = _aipaConfigGateways[i];
                _aipaDnsServers[i] = _aipaConfigDnsServers[i];
            }

            _ipa     = _ipaConfig;
            _ipaMask = _ipaConfigMask;
        }

        if (_ipa._dw != 0 && _bConfigState != IPCS_PPPOE_BOUND)
        {
            Assert(_ipa.IsValidUnicast());
            Assert(_ipaMask.IsValidMask());

            RouteAdd(CIpAddr(_ipaMask._dw & _ipa._dw), _ipaMask, _ipa, 8, 1);

            for (UINT i = 0; i < 4; ++i)
            {
                CIpAddr * pipa = &_aipaGateways[i];

                if (pipa->_dw == 0)
                {
                    break;
                }

                Assert(pipa->IsValidUnicast());
                RouteAdd(CIpAddr(0), CIpAddr(0), *pipa, 4, (WORD)(i + 1));
            }

            EnetXmitArp(CIpAddr(0xFFFFFFFF), CIpAddr(0xFFFFFFFF), FALSE);
        }
    }

#ifdef XNET_FEATURE_TRACE
    {
        const char * pszType;

        switch (_bConfigState)
        {
            case IPCS_STATIC_BOUND: pszType = "--[Static]";  break;
            case IPCS_DHCP_BOUND:   pszType = "----[DHCP]";  break;
            case IPCS_PPPOE_BOUND:  pszType = "---[PPPoE]";  break;
            case IPCS_AUTOIP_BOUND: pszType = "--[AutoIP]";  break;
            default:                pszType = "[Ethernet]";  break;
        }

        TraceSz1(Warning, "+\n-------------------------------------------------------------------%s--", pszType);
        TraceSz4(Warning, "+XBOX %s IP: %s / %s [%s]", "DEBUG", _ipa.Str(), _ipaMask.Str(), ((CXnNic *)this)->_ea.Str());

        if (_aipaGateways[0]._dw != 0)
        {
            TraceSz7(Warning, "+      Routers: %s%s%s%s%s%s%s", _aipaGateways[0].Str(),
                     _aipaGateways[1]._dw ? " / " : "", _aipaGateways[1]._dw ? _aipaGateways[1].Str() : "",
                     _aipaGateways[2]._dw ? " / " : "", _aipaGateways[2]._dw ? _aipaGateways[2].Str() : "",
                     _aipaGateways[3]._dw ? " / " : "", _aipaGateways[3]._dw ? _aipaGateways[3].Str() : "");
        }

        if (_aipaDnsServers[0]._dw != 0)
        {
            TraceSz7(Warning, "+  DNS Servers: %s%s%s%s%s%s%s", _aipaDnsServers[0].Str(),
                     _aipaDnsServers[1]._dw ? " / " : "", _aipaDnsServers[1]._dw ? _aipaDnsServers[1].Str() : "",
                     _aipaDnsServers[2]._dw ? " / " : "", _aipaDnsServers[2]._dw ? _aipaDnsServers[2].Str() : "",
                     _aipaDnsServers[3]._dw ? " / " : "", _aipaDnsServers[3]._dw ? _aipaDnsServers[3].Str() : "");
        }

        if (_bConfigState == IPCS_DHCP_BOUND)
        {
            DWORD dwLease = _dwDhcpLeaseExp;
            TraceSz5(Warning, "+   DHCP Lease: %d days %d hours %d mins %d secs %s",
                     dwLease / 86400, (dwLease % 86400) / 3600, (dwLease % 3600) / 60, dwLease % 60,
                     (_dwConfigStatus & 0x0800) ? "(Cached)" : "");
        }

        if (_ipaDhcpServer._dw != 0)
        {
            TraceSz1(Warning, "+  DHCP Server: %s", _ipaDhcpServer.Str());
        }

        if (_bConfigState == IPCS_PPPOE_BOUND)
        {
            TraceSz3(Warning, "+ PPPoE Server: %s session %04X etype %04X", _eaPppoeServer.Str(),
                     NTOHS(_wPppoeSessionId), NTOHS(_wPppoeSessionType));
        }

        TraceSz3(Warning, "+--%s-----------------%s-----------------------[%08lX]--\n", "[xbdm.dll]-----",
                 (cfgFlags & XNET_STARTUP_BYPASS_SECURITY) ? "[Insecure]" : "-[Secure]-", _dwConfigStatus);
    }
#endif
}

// ---------------------------------------------------------------------------------------
// PPPoE session helpers
// ---------------------------------------------------------------------------------------

// Tears down a PPPoE session (default: the current one): LCP terminate-request, then PADT.
void CXnIp::IpConfigResetPppoe(CEnetAddr * pea, WORD wSessionType, WORD wSessionId)
{
    if (pea == NULL)
    {
        pea           = &_eaPppoeServer;
        wSessionType  = _wPppoeSessionType;
        wSessionId    = _wPppoeSessionId;
        _wPppoeSessionId = 0;
    }

    if (wSessionId != 0)
    {
        IpXmitLcp(HTONS_(0xC021), 5, _bPppoeLcpIdentNxt++, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                  pea, wSessionType, wSessionId);

        // discovery ethertype is the session ethertype minus one (0x8864 -> 0x8863)
        IpXmitPppoePadt(pea, HTONS_(NTOHS(wSessionType) - 1), wSessionId);
    }
}

// Moves the PPPoE negotiation into the given phase (LCP, AUTH, IPCP, BOUND).
void CXnIp::IpConfigSetPppoePhase(BYTE bPhase)
{
    TCHECK(UDPC|SDPC);

    if (bPhase == IPCS_PPPOE_LCP)
    {
        _bPppoeLcpIdentReq = _bPppoeLcpIdentNxt++;
        _bPppoeLcpState    = 1;
        _wPppoeLcpMruThis  = 0x5d4;

        if (_dwPppoeLcpMagicNumberThis == 0)
        {
            _dwPppoeLcpMagicNumberThis = RandLong();
        }

        _bPppoeLcpFlags   &= 0xf0;
        _bPppoeAuthState   = 0;
        _dwConfigStatus    = (_dwConfigStatus & 0xf0001fff) | 0x1000;
    }

    if (bPhase == IPCS_PPPOE_AUTH)
    {
        if (_bPppoeLcpFlags & 0x0c)
        {
            BYTE bChap = _bPppoeLcpFlags & 4;

            _bPppoeAuthState = (bChap == 0) + 1;
            _dwConfigStatus  = ((bChap != 0 ? 0xffffc000 : 0) + 0x8000) |
                               (_dwConfigStatus & 0xf0002fff) | 0x2000;
        }
        else
        {
            _bPppoeAuthState = 3;
            bPhase = IPCS_PPPOE_IPCP;
        }
    }

    if (bPhase == IPCS_PPPOE_IPCP)
    {
        _bPppoeLcpIdentReq = _bPppoeLcpIdentNxt++;
        _bPppoeIpcpState   = 1;
        _dwConfigStatus    = (_dwConfigStatus & 0xf0003fff) | 0x3000;

        if (_wConfigFlags & CFGF_DNS_PARAMS)
        {
            _bPppoeLcpFlags |= 0x60;
        }
    }
    else if (bPhase == IPCS_PPPOE_BOUND)
    {
        if (_ipaConfig._dw == 0)
        {
            TraceSz(cfgWarn, "PPPoE configuration failed to negotiate an IP address");
            _dwConfigStatus |= 0x80800000;
            bPhase = IPCS_ETHERNET_BOUND;
        }

        if (_aipaConfigDnsServers[0]._dw == 0)
        {
            _aipaConfigDnsServers[0] = _aipaConfigDnsServers[1];
            _aipaConfigDnsServers[1] = 0;

            if (_aipaConfigDnsServers[0]._dw == 0)
            {
                TraceSz(cfgWarn, "PPPoE configuration failed to negotiate DNS servers");
                _dwConfigStatus |= 0x01000000;
            }
        }
    }

    IpConfigSetState(bPhase, FALSE);
}

// Called periodically while PPPoE-bound: sends an LCP echo-request after a quiet period and
// gives up on the session after a longer one.
void CXnIp::IpConfigProbe()
{
    if (_bConfigState != IPCS_PPPOE_BOUND)
    {
        return;
    }

    DWORD dwTick  = _dwTick;
    DWORD dwQuiet = (DWORD)cfgPppoePulseTimeoutInSeconds * TICKS_PER_SECOND;

    if (_dwTickPppoeRecv + dwQuiet < dwTick)
    {
        if ((DWORD)cfgPppoeTimeoutInSecondsDiv10 * 10 * TICKS_PER_SECOND + _dwTickPppoeRecv < dwTick)
        {
            TraceSz1(Warning, "PPPoE connection reset after %d secs of no inbound packets from concentrator",
                     (dwTick - _dwTickPppoeRecv) / TICKS_PER_SECOND);
            IpConfigFailed(0);
        }
        else if (_dwTickPppoePulse + dwQuiet < dwTick)
        {
            TraceSz1(cfgInfo, "Sending LCP echo-request to PPPoE concentrator after %d secs of no inbound packets",
                     (dwTick - _dwTickPppoeRecv) / TICKS_PER_SECOND);

            IpXmitLcp(HTONS_(0xC021), 9, _bPppoeLcpIdentNxt++,
                      (const BYTE *)&_dwPppoeLcpMagicNumberThis, 4, NULL, 0, NULL, 0, NULL, 0,
                      NULL, 0, 0);

            _dwTickPppoePulse = dwTick;
        }
    }
}

// ---------------------------------------------------------------------------------------
// The state machine
// ---------------------------------------------------------------------------------------

void CXnIp::IpConfigSetState(BYTE bState, BOOL fRetry)
{
    ICHECK(IP, UDPC|SDPC);

    CIpAddr ipaSender;
    CIpAddr ipaTarget;
    BOOL    fProbe;
    BYTE    bOld;
    DWORD   dwTick;
    BOOL    fArp;

again:

    bOld = _bConfigState;
    _bConfigState = bState;
    _dwConfigXid += (bState != bOld);

    if (!fRetry)
    {
        _cConfigRetry = 0;
    }
    else if (_cConfigRetry != 0xff)
    {
        ++_cConfigRetry;
    }

    TraceSz2(cfgInfo, "IpConfigSetState - %s #%d", XnIpcsStr(bState), _cConfigRetry);

    EnetXmitArp(CIpAddr(0), CIpAddr(0), FALSE);

    fArp = FALSE;
    fProbe = FALSE;

    switch (_bConfigState)
    {
    default:
        break;

    case IPCS_STATIC_CHECK_IPADDR:
    case IPCS_DHCP_CHECK_SAVED_IPADDR:
    case IPCS_DHCP_CHECK_IPADDR:
    case IPCS_AUTOIP_CHECK_IPADDR:
        ipaSender = _ipaConfig;
        ipaTarget = _ipaConfig;
        fProbe    = (_bConfigState == IPCS_AUTOIP_CHECK_IPADDR);
        fArp      = TRUE;
        break;

    case IPCS_STATIC_CHECK_GATEWAY:
        ipaSender = _ipaConfig;
        ipaTarget = _aipaConfigGateways[0];
        fArp      = TRUE;
        break;

    case IPCS_STATIC_DHCPINFORM:
    case IPCS_DHCP_REBOOTING:
    case IPCS_DHCP_REQUESTING:
    case IPCS_DHCP_RENEWING:
    case IPCS_DHCP_REBINDING:
    case IPCS_DHCP_DECLINING:
        IpXmitDhcp();
        break;

    case IPCS_DHCP_DISCOVERING:
        if (_cConfigRetry != 0 || _cConfigDiscover++ < cfgDhcpDiscoverLoopLimit)
        {
            IpXmitDhcp();
            break;
        }

        if (!(cfgFlags & CFG_FLAG_ALLOW_AUTOIP))
        {
            _dwConfigStatus |= 0xc0000000;
            bState = IPCS_ETHERNET_BOUND;
        }
        else
        {
            bState = IPCS_AUTOIP_INIT;
        }

        fRetry = FALSE;
        goto again;

    case IPCS_DHCP_BOUND:
        if (!(_dwConfigStatus & 0x800))
        {
            _wConfigFlags |= CFGF_PARAMS_DIRTY;
        }
        // fall through
    case IPCS_ETHERNET_BOUND:
    case IPCS_STATIC_BOUND:
    case IPCS_PPPOE_BOUND:
    case IPCS_AUTOIP_BOUND:
        IpConfigComplete();
        break;

    case IPCS_PPPOE_DISCOVERING:
        if (_cConfigRetry == 0 && _cConfigDiscover++ >= cfgPppoeDiscoverLoopLimit)
        {
            IpConfigFailed(0xc0000000);
            return;
        }
        // fall through
    case IPCS_PPPOE_REQUESTING:
        IpXmitPppoe();
        break;

    case IPCS_PPPOE_LCP:
    case IPCS_PPPOE_IPCP:
        IpXmitLcp();
        break;

    case IPCS_PPPOE_AUTH:
        IpXmitAuth();
        break;

    case IPCS_AUTOIP_DISCOVERING:
        fProbe = TRUE;
        fArp   = TRUE;

        if (_cConfigRetry == 0)
        {
            BYTE bTry = _cConfigDiscover++;

            if (bTry >= cfgAutoIPDiscoverLoopLimit)
            {
                _dwConfigStatus |= 0x80000000;
                bState = IPCS_ETHERNET_BOUND;
                fRetry = FALSE;
                goto again;
            }

            // 169.254.x.y
            _ipaConfig._ab[0] = 0xa9;
            _ipaConfig._ab[1] = 0xfe;

            if (bTry + 1 == 1)
            {
                // first attempt is derived from our Ethernet address so it is stable
                const BYTE * pbEa = ((CXnNic *)this)->_ea._ab;
                _ipaConfig._ab[2] = (BYTE)((pbEa[4] ^ pbEa[2] ^ pbEa[0]) % 0xfe + 1);
                _ipaConfig._ab[3] = (BYTE)((pbEa[5] ^ pbEa[3] ^ pbEa[1]) % 0xfe + 1);
            }
            else
            {
                _ipaConfig._ab[2] = (BYTE)(RandLong() % 0xfe + 1);
                _ipaConfig._ab[3] = (BYTE)(RandLong() % 0xfe + 1);
            }
        }

        ipaSender = 0;
        ipaTarget = _ipaConfig;
        break;
    }

    if (fArp)
    {
        EnetXmitArp(ipaSender, ipaTarget, fProbe);
    }

    // Arm the timer for this state

    dwTick = _dwTick;

    DWORD dwWhen = TIMER_INFINITE;

    switch (_bConfigState)
    {
    case IPCS_STATIC_INIT:
    case IPCS_DHCP_INIT:
    case IPCS_PPPOE_INIT:
    case IPCS_AUTOIP_INIT:
        dwWhen = dwTick;
        break;

    case IPCS_STATIC_CHECK_IPADDR:
    case IPCS_STATIC_CHECK_GATEWAY:
    case IPCS_DHCP_CHECK_SAVED_IPADDR:
    case IPCS_DHCP_CHECK_IPADDR:
    case IPCS_AUTOIP_CHECK_IPADDR:
        dwWhen = dwTick + (DWORD)cfgEnetArpRexmitTimeoutInSeconds * TICKS_PER_SECOND;
        break;

    case IPCS_STATIC_DHCPINFORM:
    case IPCS_DHCP_REBOOTING:
    case IPCS_DHCP_DISCOVERING:
    case IPCS_DHCP_REQUESTING:
        dwWhen = dwTick + (DWORD)cfgDhcpRexmitTimeoutInSeconds * TICKS_PER_SECOND;
        break;

    case IPCS_DHCP_BOUND:
        dwWhen = _dwDhcpLeaseT1 * TICKS_PER_SECOND + _dwDhcpLeaseAcqTick;
        break;

    case IPCS_DHCP_RENEWING:
    case IPCS_DHCP_REBINDING:
    {
        DWORD dwEnd = (_bConfigState == IPCS_DHCP_RENEWING ? _dwDhcpLeaseT2 : _dwDhcpLeaseExp) * TICKS_PER_SECOND + _dwDhcpLeaseAcqTick;

        dwWhen = dwTick;

        if (dwTick < dwEnd)
        {
            DWORD dwStep = (dwEnd - dwTick) >> 1;
            DWORD dwMin  = (DWORD)cfgDhcpRenewMinTimeoutInSeconds * TICKS_PER_SECOND;

            if (dwStep < dwMin)
            {
                dwStep = dwMin;
            }

            dwWhen = dwTick + dwStep;

            if (dwEnd < dwWhen)
            {
                dwWhen = dwEnd;
            }
        }
        break;
    }

    case IPCS_DHCP_DECLINING:
        dwWhen = dwTick + (DWORD)cfgDhcpDeclineWaitInSeconds * TICKS_PER_SECOND;
        break;

    case IPCS_PPPOE_DISCOVERING:
    case IPCS_PPPOE_REQUESTING:
    case IPCS_PPPOE_LCP:
    case IPCS_PPPOE_AUTH:
    case IPCS_PPPOE_IPCP:
        dwWhen = dwTick + (DWORD)cfgPppoeRexmitTimeoutInSeconds * TICKS_PER_SECOND;
        break;

    case IPCS_AUTOIP_DISCOVERING:
        dwWhen = dwTick + cfgAutoIPTestArpRexmitTimeoutIn200ms;
        break;

    case IPCS_AUTOIP_DECLINING:
        dwWhen = dwTick + cfgAutoIPRetryTimeoutIn200ms;
        break;
    }

    if (dwWhen < dwTick)
    {
        dwWhen = dwTick;
    }

    TimerSet(&_timerConfig, dwWhen);
}

// Timer callback: advances the state machine when a state's wait expires.
void CXnIp::IpConfigTimer(CTimer * pt)
{
    ICHECK(IP, SDPC);

    TraceSz2(cfgInfo, "IpConfigTimer - %s #%d", XnIpcsStr(_bConfigState), _cConfigRetry);

    BYTE bNext;
    BOOL fRetry = FALSE;

    switch (_bConfigState)
    {
    case IPCS_STATIC_INIT:
        if (_wConfigFlags & CFGF_MANUAL)
            bNext = IPCS_STATIC_CHECK_IPADDR;
        else
            bNext = (_wConfigFlags & CFGF_DNS_PARAMS) ? IPCS_STATIC_BOUND : IPCS_STATIC_DHCPINFORM;
        break;

    case IPCS_STATIC_CHECK_IPADDR:
        if (_cConfigRetry < cfgEnetArpReqRetries)
            goto retry;
        if (_aipaConfigGateways[0]._dw != 0)
            bNext = IPCS_STATIC_CHECK_GATEWAY;
        else
            bNext = (_wConfigFlags & CFGF_DNS_PARAMS) ? IPCS_STATIC_BOUND : IPCS_STATIC_DHCPINFORM;
        break;

    case IPCS_STATIC_CHECK_GATEWAY:
        if (_cConfigRetry < cfgEnetArpReqRetries)
            goto retry;
        _dwConfigStatus |= 0x80001000;
        bNext = (BYTE)(((_wConfigFlags >> 6) & 1) | 4);
        break;

    case IPCS_STATIC_DHCPINFORM:
        if (_cConfigRetry < cfgDhcpInformRetryCount)
            goto retry;
        bNext = IPCS_STATIC_BOUND;
        break;

    default:
        AssertSz1(FALSE, "IpConfigTimer - %s should not have a timer set", XnIpcsStr(_bConfigState));
        return;

    case IPCS_DHCP_INIT:
        bNext = (_wConfigFlags & CFGF_SAVED_LEASE) ? IPCS_DHCP_CHECK_SAVED_IPADDR : IPCS_DHCP_DISCOVERING;
        break;

    case IPCS_DHCP_CHECK_SAVED_IPADDR:
        if ((_wConfigFlags & CFGF_MANUAL) && _cConfigRetry < cfgEnetArpReqRetries)
            goto retry;
        bNext = IPCS_DHCP_REBOOTING;
        break;

    case IPCS_DHCP_REBOOTING:
        if (_cConfigRetry < cfgDhcpRebootRetryCount)
            goto retry;
        bNext = IPCS_DHCP_DISCOVERING;
        break;

    case IPCS_DHCP_DISCOVERING:
        if (_cConfigRetry < cfgDhcpDiscoverRetryCount)
            goto retry;

        if (!(_wConfigFlags & CFGF_SAVED_LEASE))
        {
            if (!(cfgFlags & CFG_FLAG_ALLOW_AUTOIP))
            {
                _dwConfigStatus |= 0xc0000000;
                bNext = IPCS_ETHERNET_BOUND;
            }
            else
            {
                bNext = IPCS_AUTOIP_INIT;
            }
        }
        else
        {
            _dwConfigStatus |= 0x800;
            bNext = IPCS_DHCP_BOUND;
        }
        break;

    case IPCS_DHCP_REQUESTING:
        if (_cConfigRetry < cfgDhcpRequestRetryCount)
            goto retry;
        _ipaConfig = 0;
        _ipaDhcpServer = 0;
        bNext = IPCS_DHCP_DISCOVERING;
        break;

    case IPCS_DHCP_CHECK_IPADDR:
        if ((_wConfigFlags & CFGF_MANUAL) && _cConfigRetry < cfgEnetArpReqRetries)
            goto retry;
        bNext = IPCS_DHCP_BOUND;
        break;

    case IPCS_DHCP_BOUND:
        bNext = IPCS_DHCP_RENEWING;
        break;

    case IPCS_DHCP_RENEWING:
        if (_dwDhcpLeaseT2 * TICKS_PER_SECOND + _dwDhcpLeaseAcqTick > _dwTick)
            goto retry;
        bNext = IPCS_DHCP_REBINDING;
        break;

    case IPCS_DHCP_REBINDING:
        if (_dwDhcpLeaseExp * TICKS_PER_SECOND + _dwDhcpLeaseAcqTick > _dwTick)
            goto retry;

        TraceSz(cfgWarn, "DHCP lease has expired and no DHCP server provided a new one.");
        IpConfigFailed(0);
        return;

    case IPCS_DHCP_DECLINING:
        _wConfigFlags &= ~CFGF_SAVED_LEASE;
        _ipaConfig = 0;
        _ipaDhcpServer = 0;
        bNext = IPCS_DHCP_DISCOVERING;
        break;

    case IPCS_PPPOE_INIT:
        IpConfigSetPppoePhase(IPCS_PPPOE_DISCOVERING);
        return;

    case IPCS_PPPOE_DISCOVERING:
        if (_cConfigRetry < cfgPppoeDiscoverRetryCount)
            goto retry;

        if ((_wConfigFlags & CFGF_PPPOE_BUFFER) && *(DWORD *)_pbPppoe != 0)
        {
            bNext = IPCS_ETHERNET_BOUND;
            break;
        }

        IpConfigFailed(0xc0000000);
        return;

    case IPCS_PPPOE_REQUESTING:
        if (_cConfigRetry < cfgPppoeRequestRetryCount)
            goto retry;
        bNext = IPCS_PPPOE_DISCOVERING;
        break;

    case IPCS_PPPOE_LCP:
    case IPCS_PPPOE_AUTH:
    case IPCS_PPPOE_IPCP:
        if (_cConfigRetry >= cfgPppoeLcpRetryCount)
        {
            TraceSz1(cfgWarn, "PPPoE has timed out in %s", XnIpcsStr(_bConfigState));
            IpConfigFailed(0xc0000000);
            return;
        }

        if (_bConfigState == IPCS_PPPOE_LCP)
        {
            Assert(_bPppoeLcpState > 0 && _bPppoeLcpState < 3);
            if (_bPppoeLcpState == 2)
                _bPppoeLcpState = 1;
        }
        else if (_bConfigState == IPCS_PPPOE_IPCP)
        {
            Assert(_bPppoeIpcpState > 0 && _bPppoeIpcpState < 3);
            if (_bPppoeIpcpState == 2)
                _bPppoeIpcpState = 1;
        }

        goto retry;

    case IPCS_AUTOIP_INIT:
        _aipaConfigGateways[0] = 0;
        _ipaDhcpServer = 0;
        _cConfigDiscover = 0;
        _ipaConfigMask = CIpAddr(0xffff);
        bNext = IPCS_AUTOIP_DISCOVERING;
        break;

    case IPCS_AUTOIP_DISCOVERING:
        if (_cConfigRetry < cfgAutoIPTestArpRetries)
            goto retry;
        bNext = IPCS_AUTOIP_CHECK_IPADDR;
        break;

    case IPCS_AUTOIP_CHECK_IPADDR:
        if (_cConfigRetry < cfgAutoIPTestArpRetries)
            goto retry;
        bNext = IPCS_AUTOIP_BOUND;
        break;

    case IPCS_AUTOIP_DECLINING:
        bNext = IPCS_AUTOIP_DISCOVERING;
        break;
    }

    IpConfigSetState(bNext, FALSE);
    return;

retry:
    IpConfigSetState(_bConfigState, TRUE);
}

// ---------------------------------------------------------------------------------------
// DHCP message format and option parsing (CDhcpHdr)
// ---------------------------------------------------------------------------------------

#include <pshpack1.h>

struct CDhcpHdr
{
    BYTE        _op;
    BYTE        _htype;
    BYTE        _hlen;
    BYTE        _hops;
    DWORD       _xid;
    WORD        _secs;
    WORD        _flags;
    CIpAddr     _ipaClient;         // ciaddr
    CIpAddr     _ipaYour;           // yiaddr
    CIpAddr     _ipaServer;         // siaddr
    CIpAddr     _ipaRelay;          // giaddr
    BYTE        _abChaddr[16];
    BYTE        _abSname[64];
    BYTE        _abFile[128];
    DWORD       _dwMagic;           // 0x63538263 (network order)
    BYTE        _abOptions[1];

    static BOOL GetOpt(const BYTE * pb, UINT cb, BYTE bCode, UINT cbElem, BOOL fMultiple,
                       const BYTE ** ppbOut, UINT * pcbOut, BYTE * pbOverload);
    BOOL        GetOpt(UINT cbMsg, BYTE bCode, UINT cbElem, BOOL fMultiple,
                       const BYTE ** ppbOut, UINT * pcbOut);
};

#include <poppack.h>

#define DHCP_MAGIC_COOKIE       0x63538263
#define DHCP_HDR_LEN            0xf0        // fixed part including the magic cookie
#define DHCP_BUFSIZE            576

#define DHCP_OPT_PAD            0
#define DHCP_OPT_SUBNET_MASK    1
#define DHCP_OPT_ROUTER         3
#define DHCP_OPT_DNS_SERVER     6
#define DHCP_OPT_HOSTNAME       12
#define DHCP_OPT_REQUESTED_IP   50
#define DHCP_OPT_LEASE_TIME     51
#define DHCP_OPT_OVERLOAD       52
#define DHCP_OPT_MSG_TYPE       53
#define DHCP_OPT_SERVER_ID      54
#define DHCP_OPT_PARAM_REQ      55
#define DHCP_OPT_VENDOR_CLASS   60
#define DHCP_OPT_CLIENT_ID      61
#define DHCP_OPT_END            255

#define DHCP_TYPE_DISCOVER      1
#define DHCP_TYPE_OFFER         2
#define DHCP_TYPE_REQUEST       3
#define DHCP_TYPE_DECLINE       4
#define DHCP_TYPE_ACK           5
#define DHCP_TYPE_NAK           6
#define DHCP_TYPE_INFORM        8

// Looks for option bCode in a TLV list.  A fixed-size option must be exactly cbElem long; a
// multiple option must be a non-zero multiple of cbElem.  Tracks the option-overload value.
BOOL CDhcpHdr::GetOpt(const BYTE * pb, UINT cb, BYTE bCode, UINT cbElem, BOOL fMultiple,
                      const BYTE ** ppbOut, UINT * pcbOut, BYTE * pbOverload)
{
    while (cb != 0)
    {
        BYTE bOpt = *pb++;
        --cb;

        if (bOpt == DHCP_OPT_END)
        {
            break;
        }

        if (bOpt == DHCP_OPT_PAD)
        {
            continue;
        }

        if (cb == 0)
        {
            TraceSz1(Warning, "CDhcpHdr::GetOpt(%d) - Premature end of option list", bCode);
            return(FALSE);
        }

        UINT cbOpt = *pb++;
        --cb;

        if (cbOpt == 0 || cbOpt > cb)
        {
            TraceSz3(Warning, "CDhcpHdr::GetOpt(%d) - Option length (%d) is invalid (cb %d)", bCode, cbOpt, cb);
            return(FALSE);
        }

        if (bOpt == DHCP_OPT_OVERLOAD && pbOverload != NULL && *pbOverload == 0 && cbOpt == 1)
        {
            *pbOverload = *pb;
        }

        if (bOpt == bCode)
        {
            if (fMultiple ? (cbOpt >= cbElem && cbOpt % cbElem == 0) : (cbOpt == cbElem))
            {
                *ppbOut = pb;
                if (pcbOut)
                {
                    *pcbOut = cbOpt;
                }
                return(TRUE);
            }

            TraceSz4(Warning, "CDhcpHdr::GetOpt(%d) - Option length (%d) is invalid (%d%s)", bCode, cbOpt, cbElem,
                     fMultiple ? " variable" : "");
            return(FALSE);
        }

        pb += cbOpt;
        cb -= cbOpt;
    }

    return(FALSE);
}

// Searches the options, then the file and sname fields if the option-overload option says so.
BOOL CDhcpHdr::GetOpt(UINT cbMsg, BYTE bCode, UINT cbElem, BOOL fMultiple,
                      const BYTE ** ppbOut, UINT * pcbOut)
{
    BYTE bOverload = 0;

    if (GetOpt(_abOptions, cbMsg - DHCP_HDR_LEN, bCode, cbElem, fMultiple, ppbOut, pcbOut, &bOverload))
    {
        return(TRUE);
    }

    if ((bOverload & 1) && GetOpt(_abFile, sizeof(_abFile), bCode, cbElem, fMultiple, ppbOut, pcbOut, NULL))
    {
        return(TRUE);
    }

    if ((bOverload & 2) && GetOpt(_abSname, sizeof(_abSname), bCode, cbElem, fMultiple, ppbOut, pcbOut, NULL))
    {
        return(TRUE);
    }

    return(FALSE);
}

// ---------------------------------------------------------------------------------------
// DHCP transmit
// ---------------------------------------------------------------------------------------

// Builds and sends the DHCP message appropriate for the current configuration state:
// INFORM, DISCOVER, DECLINE or REQUEST (reboot / request / renew / rebind).
void CXnIp::IpXmitDhcp()
{
    ICHECK(IP, UDPC|SDPC);

    BYTE bState = _bConfigState;

    Assert(bState == IPCS_DHCP_REBOOTING || bState == IPCS_DHCP_DISCOVERING ||
           bState == IPCS_DHCP_REQUESTING || bState == IPCS_DHCP_RENEWING ||
           bState == IPCS_DHCP_REBINDING || bState == IPCS_DHCP_DECLINING ||
           bState == IPCS_STATIC_DHCPINFORM);

    CPacket * ppkt = PacketAlloc(PTAG_CDhcpPacket, PKTF_TYPE_UDP|PKTF_XMIT_INSECURE|PKTF_POOLALLOC, DHCP_BUFSIZE);

    if (ppkt == NULL)
    {
        TraceSz(Warning, "Out of memory allocating CDhcpPacket");
        return;
    }

    CUdpHdr *  pUdpHdr = ppkt->GetUdpHdr();
    CDhcpHdr * pMsg    = (CDhcpHdr *)(pUdpHdr + 1);
    BYTE *     pb;

    memset(pMsg, 0, DHCP_BUFSIZE);

    pMsg->_op    = 1;                       // BOOTREQUEST
    pMsg->_htype = 1;                       // 10Mb Ethernet
    pMsg->_hlen  = 6;
    pMsg->_xid   = HTONL_(_dwConfigXid);
    memcpy(pMsg->_abChaddr, ((CXnNic *)this)->_ea._ab, sizeof(CEnetAddr));
    pMsg->_dwMagic = DHCP_MAGIC_COOKIE;

    if (bState == IPCS_STATIC_DHCPINFORM || bState == IPCS_DHCP_RENEWING || bState == IPCS_DHCP_REBINDING)
    {
        pMsg->_ipaClient = _ipaConfig;
    }

    pb = pMsg->_abOptions;
    *pb++ = DHCP_OPT_MSG_TYPE;
    *pb++ = 1;

    if (bState == IPCS_STATIC_DHCPINFORM)
    {
        _dwConfigStatus |= 0x10000;
        *pb++ = DHCP_TYPE_INFORM;
    }
    else
    {
        if (bState == IPCS_DHCP_DISCOVERING)
        {
            _dwConfigStatus |= 0x1000;
            *pb++ = DHCP_TYPE_DISCOVER;
        }
        else if (bState == IPCS_DHCP_DECLINING)
        {
            _dwConfigStatus |= 0x40000;
            *pb++ = DHCP_TYPE_DECLINE;
        }
        else
        {
            _dwConfigStatus |= 0x4000;
            *pb++ = DHCP_TYPE_REQUEST;
        }

        if (_achDhcpHostName[0] != '\0')
        {
            UINT cch = (UINT)strlen(_achDhcpHostName);
            *pb++ = DHCP_OPT_HOSTNAME;
            *pb++ = (BYTE)cch;
            memcpy(pb, _achDhcpHostName, cch);
            pb += cch;
        }
    }

    // client identifier: hardware type + our Ethernet address
    *pb++ = DHCP_OPT_CLIENT_ID;
    *pb++ = 7;
    *pb++ = 1;
    memcpy(pb, ((CXnNic *)this)->_ea._ab, sizeof(CEnetAddr));
    pb += sizeof(CEnetAddr);

    if (bState != IPCS_DHCP_DECLINING)
    {
        // vendor class "XBOX 1.0" and the parameter request list
        *pb++ = DHCP_OPT_VENDOR_CLASS;
        *pb++ = 8;
        memcpy(pb, "XBOX 1.0", 8);
        pb += 8;
        *pb++ = DHCP_OPT_PARAM_REQ;

        if (bState == IPCS_STATIC_DHCPINFORM)
        {
            *pb++ = 1;
            *pb++ = DHCP_OPT_DNS_SERVER;
        }
        else
        {
            *pb++ = 3;
            *pb++ = DHCP_OPT_SUBNET_MASK;
            *pb++ = DHCP_OPT_ROUTER;
            *pb++ = DHCP_OPT_DNS_SERVER;
        }
    }

    if (bState == IPCS_DHCP_REBOOTING)
    {
        Assert(_ipaConfig._dw != 0);
    }

    if (_ipaConfig._dw != 0 &&
        (bState == IPCS_DHCP_REBOOTING || bState == IPCS_DHCP_DISCOVERING ||
         bState == IPCS_DHCP_REQUESTING || bState == IPCS_DHCP_DECLINING))
    {
        *pb++ = DHCP_OPT_REQUESTED_IP;
        *pb++ = 4;
        memcpy(pb, &_ipaConfig._dw, 4);
        pb += 4;
    }

    if (_ipaDhcpServer._dw != 0 && (bState == IPCS_DHCP_REQUESTING || bState == IPCS_DHCP_DECLINING))
    {
        *pb++ = DHCP_OPT_SERVER_ID;
        *pb++ = 4;
        memcpy(pb, &_ipaDhcpServer._dw, 4);
        pb += 4;
    }

    *pb++ = DHCP_OPT_END;

    // pad to the BOOTP minimum of 300 bytes
    if (pb < (BYTE *)pMsg + 0x12c)
    {
        pb = (BYTE *)pMsg + 0x12c;
    }

    BYTE * pbOptMax = pMsg->_abOptions + 0xfc;
    BYTE * pbOpt    = pb;
    Assert(pbOpt <= pbOptMax);

    UINT cbMsg = (UINT)(pb - (BYTE *)pMsg);

    ppkt->SetCb(ppkt->GetCb() - DHCP_BUFSIZE + cbMsg);

    pUdpHdr->_ipportSrc = DHCP_CLIENT_PORT;
    pUdpHdr->_ipportDst = DHCP_SERVER_PORT;
    pUdpHdr->_wLen      = HTONS_(cbMsg + sizeof(CUdpHdr));

    IpFillAndXmit(ppkt, (bState == IPCS_DHCP_RENEWING) ? _ipaDhcpServer : CIpAddr(0xFFFFFFFF), IPPROTOCOL_UDP);
}

// ---------------------------------------------------------------------------------------
// DHCP receive
// ---------------------------------------------------------------------------------------

// Handles a DHCP reply (OFFER / ACK / NAK) according to the current configuration state.
void CXnIp::IpRecvDhcp(CPacket * ppkt, CUdpHdr * pUdpHdr, UINT cbLen)
{
    ICHECK(IP, UDPC|SDPC);

    CDhcpHdr *   pMsg = (CDhcpHdr *)(pUdpHdr + 1);
    const BYTE * pbType;
    const BYTE * pbServer;
    const BYTE * pbLease = NULL;
    const BYTE * pbMask  = NULL;
    BYTE         bState;

    if (cbLen < DHCP_HDR_LEN)
    {
        TraceSz1(Warning, "[DISCARD] DHCP payload (%d bytes) is too small", cbLen);
        return;
    }

    if (NTOHL(pMsg->_xid) != _dwConfigXid ||
        memcmp(pMsg->_abChaddr, ((CXnNic *)this)->_ea._ab, sizeof(CEnetAddr)) != 0)
    {
        TraceSz2(pktRecv, "[DISCARD] DHCP packet not meant for me (%d,%d)",
                 NTOHL(pMsg->_xid) != _dwConfigXid, 1);
        return;
    }

    if (pMsg->_op != 2 || pMsg->_htype != 1 || pMsg->_hlen != 6 || pMsg->_dwMagic != DHCP_MAGIC_COOKIE)
    {
        _dwConfigStatus |= 0x80000;
        TraceSz4(Warning, "[DISCARD] DHCP packet is invalid (%d,%d,%d,%d)",
                 pMsg->_op != 2, pMsg->_htype != 1, pMsg->_hlen != 6, pMsg->_dwMagic != DHCP_MAGIC_COOKIE);
        return;
    }

    if (!pMsg->GetOpt(cbLen, DHCP_OPT_MSG_TYPE, 1, FALSE, &pbType, NULL))
    {
        _dwConfigStatus |= 0x100000;
        TraceSz(Warning, "[DISCARD] DHCP_OPT_MESSAGE_TYPE not found");
        return;
    }

    BYTE bMsgType = *pbType;

    if (bMsgType != DHCP_TYPE_OFFER && bMsgType != DHCP_TYPE_ACK && bMsgType != DHCP_TYPE_NAK)
    {
        _dwConfigStatus |= 0x100000;
        TraceSz1(Warning, "[DISCARD] DHCP_OPT_MESSAGE_TYPE %d is invalid", bMsgType);
        return;
    }

    if (!pMsg->GetOpt(cbLen, DHCP_OPT_SERVER_ID, 4, FALSE, &pbServer, NULL))
    {
        _dwConfigStatus |= 0x200000;
        TraceSz(Warning, "[DISCARD] DHCP_OPT_SERVERID not found");
        return;
    }

    CIpAddr ipaServer = *(const DWORD *)pbServer;

    if (!ipaServer.IsValidUnicast())
    {
        _dwConfigStatus |= 0x200000;
        TraceSz1(Warning, "[DISCARD] DHCP_OPT_SERVERID %s is invalid", ipaServer.Str());
        return;
    }

    bState = _bConfigState;

    // ---- DHCPNAK ----
    if (bMsgType == DHCP_TYPE_NAK)
    {
        if (bState != IPCS_DHCP_REBOOTING && bState != IPCS_DHCP_REQUESTING &&
            bState != IPCS_DHCP_RENEWING && bState != IPCS_DHCP_REBINDING)
        {
            _dwConfigStatus |= 0x8000000;
            TraceSz1(Warning, "[DISCARD] DHCPNAK unexpected while in %s", XnIpcsStr(bState));
            return;
        }

        TraceSz1(cfgInfo, "DHCPNAK received from %s", ipaServer.Str());
        _dwConfigStatus |= 0x20000;

        if (bState != IPCS_DHCP_REBOOTING && bState != IPCS_DHCP_REQUESTING)
        {
            TraceSz2(cfgWarn, "DHCP server %s refused to %s lease (DHCPNAK).", ipaServer.Str(),
                     bState == IPCS_DHCP_RENEWING ? "renew" : "rebind");
            IpConfigFailed(0);
            return;
        }

        _wConfigFlags &= ~CFGF_SAVED_LEASE;
        _ipaConfig = 0;
        _ipaDhcpServer = 0;
        IpConfigSetState(IPCS_DHCP_DISCOVERING, FALSE);
        return;
    }

    CIpAddr ipaYour = pMsg->_ipaYour;

    if (bState != IPCS_STATIC_DHCPINFORM && !ipaYour.IsValidUnicast())
    {
        _dwConfigStatus |= 0x400000;
        TraceSz1(Warning, "[DISCARD] DHCP offered IP address %s is invalid", ipaYour.Str());
        return;
    }

    // ---- DHCPOFFER ----
    if (bMsgType == DHCP_TYPE_OFFER)
    {
        if (bState != IPCS_DHCP_DISCOVERING)
        {
            _dwConfigStatus |= 0x4000000;
            TraceSz1(Warning, "[DISCARD] DHCPOFFER unexpected while in %s", XnIpcsStr(bState));
            return;
        }

        TraceSz2(cfgInfo, "DHCPOFFER %s received from %s", ipaServer.Str(), ipaYour.Str());

        _dwConfigStatus |= 0x2000;
        _ipaConfig = ipaYour;
        _wConfigFlags &= ~CFGF_SAVED_LEASE;
        _ipaDhcpServer = ipaServer;
        --_dwConfigXid;
        IpConfigSetState(IPCS_DHCP_REQUESTING, FALSE);
        return;
    }

    // ---- DHCPACK ----
    Assert(bMsgType == DHCP_TYPE_ACK);

    if (bState != IPCS_DHCP_REBOOTING && bState != IPCS_DHCP_REQUESTING &&
        bState != IPCS_DHCP_RENEWING && bState != IPCS_DHCP_REBINDING && bState != IPCS_STATIC_DHCPINFORM)
    {
        _dwConfigStatus |= 0x2000000;
        TraceSz1(Warning, "[DISCARD] Received unexpected DHCPACK while in %s", XnIpcsStr(bState));
        return;
    }

    if (bState != IPCS_STATIC_DHCPINFORM)
    {
        if (!pMsg->GetOpt(cbLen, DHCP_OPT_LEASE_TIME, 4, FALSE, &pbLease, NULL))
        {
            _dwConfigStatus |= 0x800000;
            TraceSz2(Warning, "[DISCARD] DHCPACK %s from %s lacks DHCP_OPT_IPADDR_LEASE_TIME", ipaServer.Str(), ipaYour.Str());
            return;
        }

        if (NTOHL(*(const DWORD *)pbLease) < (DWORD)cfgDhcpMinLeaseTimeInMinutes * 60)
        {
            _dwConfigStatus |= 0x800000;
            TraceSz3(Warning, "[DISCARD] DHCPACK %s from %s has invalid DHCP_OPT_IPADDR_LEASE_TIME (%d secs)",
                     ipaServer.Str(), ipaYour.Str(), NTOHL(*(const DWORD *)pbLease));
            return;
        }

        if (!pMsg->GetOpt(cbLen, DHCP_OPT_SUBNET_MASK, 4, FALSE, &pbMask, NULL))
        {
            _dwConfigStatus |= 0x1000000;
            TraceSz2(Warning, "[DISCARD] DHCPACK %s from %s lacks DHCP_OPT_SUBNET_MASK", ipaServer.Str(), ipaYour.Str());
            return;
        }

        DWORD dwInv = ~NTOHL(*(const DWORD *)pbMask);

        if ((dwInv & (dwInv + 1)) != 0)
        {
            _dwConfigStatus |= 0x1000000;
            TraceSz3(Warning, "[DISCARD] DHCPACK %s from %s has invalid DHCP_OPT_SUBNET_MASK (%s)",
                     ipaServer.Str(), ipaYour.Str(), CIpAddr(*(const DWORD *)pbMask).Str());
            return;
        }
    }

    TraceSz2(cfgInfo, "DHCPACK %s received from %s", ipaServer.Str(), ipaYour.Str());
    _dwConfigStatus |= 0x8000;

    if (bState != IPCS_DHCP_RENEWING && bState != IPCS_DHCP_REBINDING)
    {
        // Gateways (option 3) then DNS servers (option 6); each list takes up to 4 distinct
        // valid unicast addresses.  Static gateways / params DNS are left alone.
        for (UINT iList = 0; iList < 2; ++iList)
        {
            BYTE       bCode  = iList == 0 ? DHCP_OPT_ROUTER : DHCP_OPT_DNS_SERVER;
            CIpAddr *  pipaD  = iList == 0 ? _aipaConfigGateways : _aipaConfigDnsServers;

            if (iList == 0 ? !(_dwConfigStatus & 4) : !(_wConfigFlags & CFGF_DNS_PARAMS))
            {
                const BYTE * pbList;
                UINT         cbList;
                UINT         cDst = 0;

                memset(pipaD, 0, 4 * sizeof(CIpAddr));

                if (pMsg->GetOpt(cbLen, bCode, 4, TRUE, &pbList, &cbList))
                {
                    for (UINT c = cbList / 4; c > 0 && cDst < 4; --c, pbList += 4)
                    {
                        CIpAddr ipa = *(const DWORD *)pbList;

                        if (!ipa.IsValidUnicast())
                            continue;

                        UINT k;
                        for (k = 0; k < cDst; ++k)
                            if (pipaD[k]._dw == ipa._dw)
                                break;

                        if (k == cDst)
                            pipaD[cDst++] = ipa;
                    }
                }
            }
        }

        if (bState == IPCS_STATIC_DHCPINFORM)
        {
            _ipaDhcpServer = ipaServer;
            IpConfigSetState(IPCS_STATIC_BOUND, FALSE);
            return;
        }

        _ipaConfig     = ipaYour;
        _ipaConfigMask = *(const DWORD *)pbMask;
    }
    else if (_ipaConfig._dw != ipaYour._dw || _ipaConfigMask._dw != *(const DWORD *)pbMask)
    {
        _dwConfigStatus |= 0x10000000;
        TraceSz4(cfgWarn, "[DISCARD] Received DHCPACK for %s/%s while renewing %s/%s",
                 ipaYour.Str(), CIpAddr(*(const DWORD *)pbMask).Str(), _ipaConfig.Str(), _ipaConfigMask.Str());
        return;
    }

    _ipaDhcpServer = ipaServer;
    memcpy(_eaDhcpServer._ab, ppkt->GetEnetHdr()->_eaSrc._ab, sizeof(_eaDhcpServer._ab));
    _dwDhcpLeaseAcqTick = _dwTick;

    DWORD dwLease = NTOHL(*(const DWORD *)pbLease);
    DWORD dwMax   = (DWORD)cfgDhcpMaxLeaseTimeInDays * 86400;

    if (dwLease > dwMax)
    {
        dwLease = dwMax;
    }

    _dwDhcpLeaseExp = dwLease;
    _dwDhcpLeaseT1  = dwLease >> 1;
    _dwDhcpLeaseT2  = (dwLease * 7) >> 3;

    if (bState == IPCS_DHCP_RENEWING || bState == IPCS_DHCP_REBINDING)
    {
        IpConfigSetState(IPCS_DHCP_BOUND, FALSE);
    }
    else
    {
        --_dwConfigXid;
        IpConfigSetState(IPCS_DHCP_CHECK_IPADDR, FALSE);
    }
}

// ---------------------------------------------------------------------------------------
// ARP conflict notification (an ARP reply arrived for the address being checked)
// ---------------------------------------------------------------------------------------

void CXnIp::IpRecvArp(CEnetAddr * pea)
{
    ICHECK(IP, UDPC|SDPC);

    BYTE bNext;

    TraceSz1(cfgInfo, "IpRecvArp - %s", XnIpcsStr(_bConfigState));

    switch (_bConfigState)
    {
    case IPCS_STATIC_CHECK_IPADDR:
        _dwConfigStatus |= 0x80000800;
        bNext = IPCS_ETHERNET_BOUND;
        break;

    case IPCS_STATIC_CHECK_GATEWAY:
        bNext = (BYTE)(((_wConfigFlags >> 6) & 1) | 4);
        break;

    case IPCS_DHCP_CHECK_SAVED_IPADDR:
        _wConfigFlags &= ~CFGF_SAVED_LEASE;
        _ipaConfig = 0;
        _ipaDhcpServer = 0;
        bNext = IPCS_DHCP_DISCOVERING;
        break;

    case IPCS_DHCP_CHECK_IPADDR:
        --_dwConfigXid;
        _dwConfigStatus |= 0x20000000;
        bNext = IPCS_DHCP_DECLINING;
        break;

    default:
        Assert(_bConfigState == IPCS_AUTOIP_DISCOVERING || _bConfigState == IPCS_AUTOIP_CHECK_IPADDR);
        _ipaConfig = 0;
        bNext = IPCS_AUTOIP_DECLINING;
        break;
    }

    IpConfigSetState(bNext, FALSE);
}

// ---------------------------------------------------------------------------------------
// PPPoE / PPP framing
// ---------------------------------------------------------------------------------------

#include <pshpack1.h>

struct CPppoeHdr
{
    BYTE        _bVerType;          // 0x11
    BYTE        _bCode;
    WORD        _wSessionId;        // network order
    WORD        _wLen;              // network order
};

#include <poppack.h>

#define PPPOE_VERTYPE           0x11
#define PPPOE_CODE_SESSION      0x00
#define PPPOE_CODE_PADI         0x09
#define PPPOE_CODE_PADO         0x07
#define PPPOE_CODE_PADR         0x19
#define PPPOE_CODE_PADS         0x65
#define PPPOE_CODE_PADT         0xa7

#define PPPOE_TAG_END           0x0000
#define PPPOE_TAG_SERVICE_NAME  0x0101
#define PPPOE_TAG_AC_NAME       0x0102
#define PPPOE_TAG_HOST_UNIQ     0x0103
#define PPPOE_TAG_AC_COOKIE     0x0104
#define PPPOE_TAG_RELAY_SESSION 0x0110

// PPP protocol numbers as they appear on the wire (network order stored in a WORD)
#define PPP_PROT_IP             HTONS_(0x0021)
#define PPP_PROT_IPCP           HTONS_(0x8021)
#define PPP_PROT_LCP            HTONS_(0xC021)
#define PPP_PROT_PAP            HTONS_(0xC023)
#define PPP_PROT_CHAP           HTONS_(0xC223)

// LCP / IPCP codes
#define LCP_CODE_CONFIGURE_REQUEST  1
#define LCP_CODE_CONFIGURE_ACK      2
#define LCP_CODE_CONFIGURE_NAK      3
#define LCP_CODE_CONFIGURE_REJECT   4
#define LCP_CODE_TERMINATE_REQUEST  5
#define LCP_CODE_TERMINATE_ACK      6
#define LCP_CODE_CODE_REJECT        7
#define LCP_CODE_PROTOCOL_REJECT    8
#define LCP_CODE_ECHO_REQUEST       9
#define LCP_CODE_ECHO_REPLY         10
#define LCP_CODE_DISCARD_REQUEST    11

// LCP/IPCP option negotiation states (_bPppoeLcpState / _bPppoeIpcpState)
#define LCPS_CLOSED             0
#define LCPS_REQ_SENT           1
#define LCPS_ACK_RCVD           2
#define LCPS_ACK_SENT           3
#define LCPS_OPENED             4

// Option classes returned by IpRecvLcpOpt
#define LCPOPT_CLASS_INVALID    0
#define LCPOPT_CLASS_REJ        1
#define LCPOPT_CLASS_NAK        2
#define LCPOPT_CLASS_ACK        3

// _bPppoeLcpFlags
#define LCPF_NO_MAGIC           0x01    // peer rejected our magic number option
#define LCPF_NO_MRU             0x02    // peer rejected our MRU option
#define LCPF_PAP                0x04    // peer asked for PAP
#define LCPF_CHAP               0x08    // peer asked for CHAP (MD5)
#define LCPF_NO_IPADDR          0x10    // peer rejected our IP-Address option
#define LCPF_NO_DNS1            0x20    // peer rejected primary DNS option
#define LCPF_NO_DNS2            0x40    // peer rejected secondary DNS option

#define CFGF_PPPOE_3COM         0x0080  // use the pre-RFC (3Com) PPPoE ethertypes

#ifdef XNET_FEATURE_TRACE
DefineTag(cfgPadt, 0);
#define CFG_PADT_ENABLED()      (Tag(cfgPadt) != 0)
#else
#define CFG_PADT_ENABLED()      (0)
#endif

static INLINE UINT PppoeGet16(const BYTE * pb) { return(((UINT)pb[0] << 8) | pb[1]); }

// Sends PADI (discovering) or PADR (requesting).  On a PADI retry a second copy goes out
// using the pre-RFC ethertype as well.
void CXnIp::IpXmitPppoe()
{
    ICHECK(IP, UDPC|SDPC);

    Assert(_bConfigState == IPCS_PPPOE_DISCOVERING || _bConfigState == IPCS_PPPOE_REQUESTING);

    BOOL fPadi   = (_bConfigState == IPCS_PPPOE_DISCOVERING);
    UINT cchSvc  = (UINT)strlen(_achPppoeService);
    UINT cbTags  = fPadi ? cchSvc + 4 : *(DWORD *)_pbPppoe;
    UINT cPkts   = (fPadi && _cConfigRetry != 0) ? 2 : 1;

    while (cPkts > 0)
    {
        CPacket * ppkt = PacketAlloc(PTAG_CPppoePkt,
                                     PKTF_POOLALLOC|PKTF_TYPE_ENET|PKTF_XMIT_FRAME|PKTF_XMIT_PRIORITY,
                                     cbTags + 14);

        if (ppkt == NULL)
        {
            TraceSz(Warning, "Out of memory allocating CPppoePkt");
            return;
        }

        CEnetHdr *  pEnetHdr = ppkt->GetEnetHdr();
        BYTE *      pbHdr    = (BYTE *)ppkt->GetPv();         // CPppoeHdr
        BYTE *      pbTags   = pbHdr + sizeof(CPppoeHdr);

        if (fPadi)
        {
            pEnetHdr->_eaDst.SetBroadcast();
        }
        else
        {
            pEnetHdr->_eaDst = _eaPppoeServer;
        }

        pEnetHdr->_eaSrc = ((CXnNic *)this)->_ea;

        if ((_wConfigFlags & CFGF_PPPOE_3COM) || cPkts == 2)
            pEnetHdr->_wType = ENET_TYPE_PPPOE_DISCOVER_3COM;
        else
            pEnetHdr->_wType = ENET_TYPE_PPPOE_DISCOVER;

        pbHdr[0] = PPPOE_VERTYPE;
        pbHdr[1] = fPadi ? PPPOE_CODE_PADI : PPPOE_CODE_PADR;
        pbHdr[2] = 0;
        pbHdr[3] = 0;
        pbHdr[4] = (BYTE)((cbTags + 8) >> 8);
        pbHdr[5] = (BYTE)(cbTags + 8);

        BYTE * pb;

        if (fPadi)
        {
            // Service-Name tag
            pbTags[0] = 0x01;
            pbTags[1] = 0x01;
            pbTags[2] = (BYTE)(cchSvc >> 8);
            pbTags[3] = (BYTE)cchSvc;
            memcpy(pbTags + 4, _achPppoeService, cchSvc);
            pb = pbTags + 4 + cchSvc;
        }
        else
        {
            // tags saved from the PADO (service name, AC-Cookie, relay session id)
            memcpy(pbTags, _pbPppoe + 4, cbTags);
            pb = pbTags + cbTags;
        }

        // Host-Uniq tag carrying the configuration transaction id
        pb[0] = 0x01;
        pb[1] = 0x03;
        pb[2] = 0x00;
        pb[3] = 0x04;
        memcpy(pb + 4, &_dwConfigXid, 4);

        EnetXmit(ppkt);

        _dwConfigStatus |= fPadi ? 0x4000 : 0x10000;

        --cPkts;
    }
}

// Sends a PADT for the given (discovery ethertype, session id).
void CXnIp::IpXmitPppoePadt(CEnetAddr * pea, WORD wEtype, WORD wSessionId)
{
    ICHECK(IP, UDPC|SDPC);

    CPacket * ppkt = PacketAlloc(PTAG_CPppoePkt,
                                 PKTF_POOLALLOC|PKTF_TYPE_ENET|PKTF_XMIT_FRAME|PKTF_XMIT_PRIORITY,
                                 sizeof(CPppoeHdr));

    if (ppkt == NULL)
    {
        TraceSz(Warning, "Out of memory allocating CPppoePkt");
        return;
    }

    CEnetHdr * pEnetHdr = ppkt->GetEnetHdr();
    CPppoeHdr * pHdr    = (CPppoeHdr *)ppkt->GetPv();

    pEnetHdr->_eaDst  = *pea;
    pEnetHdr->_eaSrc  = ((CXnNic *)this)->_ea;
    pEnetHdr->_wType  = wEtype;

    pHdr->_bVerType   = PPPOE_VERTYPE;
    pHdr->_bCode      = PPPOE_CODE_PADT;
    pHdr->_wSessionId = wSessionId;
    pHdr->_wLen       = 0;

    EnetXmit(ppkt);
}

// Sends an LCP/IPCP/PAP/CHAP packet inside a PPPoE session frame.  The payload is the
// concatenation of up to four buffers.  pea == NULL means the current session.
void CXnIp::IpXmitLcp(WORD wProt, BYTE bCode, BYTE bIdent,
                      const BYTE * pb1, UINT cb1, const BYTE * pb2, UINT cb2,
                      const BYTE * pb3, UINT cb3, const BYTE * pb4, UINT cb4,
                      CEnetAddr * pea, WORD wSessionType, WORD wSessionId)
{
    ICHECK(IP, UDPC|SDPC);

    if (pea == NULL)
    {
        pea          = &_eaPppoeServer;
        wSessionType = _wPppoeSessionType;
        wSessionId   = _wPppoeSessionId;
    }

    UINT cbLcp = cb1 + cb2 + cb3 + cb4 + 4;

    // payload after the Ethernet header: PPPoE header (6) + PPP protocol (2) + LCP packet
    CPacket * ppkt = PacketAlloc(PTAG_CLcpPkt,
                                 PKTF_POOLALLOC|PKTF_TYPE_ENET|PKTF_XMIT_FRAME|PKTF_XMIT_PRIORITY,
                                 cbLcp + 8);

    if (ppkt == NULL)
    {
        TraceSz(Warning, "IpXmitLcp - Out of memory allocating CLcpPkt");
        return;
    }

    CEnetHdr * pEnetHdr = ppkt->GetEnetHdr();
    BYTE *     pb       = (BYTE *)ppkt->GetPv();

    pEnetHdr->_eaDst = *pea;
    pEnetHdr->_eaSrc = ((CXnNic *)this)->_ea;
    pEnetHdr->_wType = wSessionType;

    pb[0] = PPPOE_VERTYPE;
    pb[1] = PPPOE_CODE_SESSION;
    memcpy(pb + 2, &wSessionId, 2);
    pb[4] = (BYTE)((cbLcp + 2) >> 8);
    pb[5] = (BYTE)(cbLcp + 2);
    memcpy(pb + 6, &wProt, 2);
    pb[8]  = bCode;
    pb[9]  = bIdent;
    pb[10] = (BYTE)(cbLcp >> 8);
    pb[11] = (BYTE)cbLcp;

    pb += 12;

    const BYTE * pbOptXmit = pb;

    if (cb1) { memcpy(pb, pb1, cb1); pb += cb1; }
    if (cb2) { memcpy(pb, pb2, cb2); pb += cb2; }
    if (cb3) { memcpy(pb, pb3, cb3); pb += cb3; }
    if (cb4) { memcpy(pb, pb4, cb4); pb += cb4; }

#ifdef XNET_FEATURE_TRACE
    if (Tag(cfgDump) > 0)
    {
        TraceSz4(cfgDump, ">> Xmit %s %s #%d {+%d}", XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt),
                 bIdent, cbLcp - 4);

        if ((wProt == 0x21c0 || wProt == 0x2180) && bCode >= 1 && bCode <= 4)
        {
            UINT cbLeft = cbLcp - 4;

            while (cbLeft != 0)
            {
                TraceSz3(cfgDump, ">>   %s bLen %d %s", XnLcpOptStr(pbOptXmit[0], wProt), pbOptXmit[1],
                         HexStr(pbOptXmit + 2, pbOptXmit[1] - 2));
                cbLeft     -= pbOptXmit[1];
                pbOptXmit  += pbOptXmit[1];
            }
        }
    }
#endif

    EnetXmit(ppkt);
}

// Sends our Configure-Request for the phase we are in (LCP or IPCP).
void CXnIp::IpXmitLcp()
{
    ICHECK(IP, UDPC|SDPC);

    BYTE   abOpt[24];
    BYTE * pb    = abOpt;
    BYTE   bFlag = _bPppoeLcpFlags;
    WORD   wProt;

    if (_bConfigState == IPCS_PPPOE_LCP)
    {
        if (!(bFlag & LCPF_NO_MRU))
        {
            *pb++ = 1;
            *pb++ = 4;
            *pb++ = (BYTE)(_wPppoeLcpMruThis >> 8);
            *pb++ = (BYTE)_wPppoeLcpMruThis;
        }

        if (!(bFlag & LCPF_NO_MAGIC))
        {
            *pb++ = 5;
            *pb++ = 6;
            memcpy(pb, &_dwPppoeLcpMagicNumberThis, 4);
            pb += 4;
        }

        wProt = PPP_PROT_LCP;
    }
    else
    {
        if (!(bFlag & LCPF_NO_IPADDR))
        {
            *pb++ = 3;
            *pb++ = 6;
            memcpy(pb, &_ipaConfig._dw, 4);
            pb += 4;
        }

        if (!(bFlag & LCPF_NO_DNS1))
        {
            *pb++ = 0x81;
            *pb++ = 6;
            memcpy(pb, &_aipaConfigDnsServers[0]._dw, 4);
            pb += 4;
        }

        if (!(_bPppoeLcpFlags & LCPF_NO_DNS2))
        {
            *pb++ = 0x83;
            *pb++ = 6;
            memcpy(pb, &_aipaConfigDnsServers[1]._dw, 4);
            pb += 4;
        }

        wProt = PPP_PROT_IPCP;
    }

    _dwConfigStatus |= 0x4000;

    IpXmitLcp(wProt, LCP_CODE_CONFIGURE_REQUEST, _bPppoeLcpIdentReq, abOpt, (UINT)(pb - abOpt),
              NULL, 0, NULL, 0, NULL, 0, NULL, 0, 0);
}

// Sends the PAP authenticate-request (CHAP is answered to the peer's challenge instead).
void CXnIp::IpXmitAuth()
{
    ICHECK(IP, UDPC|SDPC);

    if (!(_bPppoeLcpFlags & LCPF_CHAP))
    {
        _bPppoeLcpIdentReq = _bPppoeLcpIdentNxt++;

        BYTE bUser = (BYTE)strlen(_achPppoeUserName);
        BYTE bPass = (BYTE)strlen(_achPppoePassword);

        IpXmitLcp(PPP_PROT_PAP, 1, _bPppoeLcpIdentReq,
                  &bUser, 1, (const BYTE *)_achPppoeUserName, bUser,
                  &bPass, 1, (const BYTE *)_achPppoePassword, bPass,
                  NULL, 0, 0);
    }
}

// ---------------------------------------------------------------------------------------
// LCP / IPCP option processing
// ---------------------------------------------------------------------------------------

// Classifies one option of a Configure-<bCode> packet and, depending on fApply, applies it.
//   bCode == REQUEST  : an option the peer wants -> ACK, NAK (suggesting via *ppbOut) or REJ
//   bCode == ACK/NAK/REJECT : the peer's answer to our request -> adjust our request
UINT CXnIp::IpRecvLcpOpt(const BYTE * pbOpt, WORD wProt, BYTE bCode, BYTE ** ppbOut, BOOL fApply)
{
    BYTE   bType = pbOpt[0];
    BYTE   cbOpt = pbOpt[1];
    BYTE * pbOut = ppbOut ? *ppbOut : NULL;

    Assert(wProt == PPP_PROT_LCP || wProt == PPP_PROT_IPCP);
    Assert(bCode >= LCP_CODE_CONFIGURE_REQUEST && bCode <= LCP_CODE_CONFIGURE_REJECT);

#define LCPOPT_MALFORMED() \
    TraceSz5(Warning, "PPPoE %s %s %s is malformed bLen %d %s", XnPppProtStr(wProt), \
             XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt), cbOpt, HexStr(pbOpt + 2, cbOpt - 2))

    if (wProt != PPP_PROT_LCP)
    {
        // ---- IPCP ----
        if (bCode == LCP_CODE_CONFIGURE_REQUEST)
        {
            if (bType != 3)
            {
                return(LCPOPT_CLASS_REJ);
            }

            if (cbOpt != 6)
            {
                LCPOPT_MALFORMED();
                return(LCPOPT_CLASS_INVALID);
            }

            if (fApply && pbOut == NULL)
            {
                // we do not need the peer's address
                TraceSz4(cfgInfo, "PPPoE %s %s %s ACK'ing %s", XnPppProtStr(wProt), "CONFIGURE_REQUEST",
                         XnLcpOptStr(bType, wProt), ((CIpAddr *)(pbOpt + 2))->Str());
            }

            return(LCPOPT_CLASS_ACK);
        }
        else
        {
            CIpAddr * pipa;
            BYTE      bFlag;

            if (bType == 3)
            {
                pipa  = &_ipaConfig;
                bFlag = LCPF_NO_IPADDR;
            }
            else if (bType == 0x81 || bType == 0x83)
            {
                pipa  = &_aipaConfigDnsServers[bType == 0x81 ? 0 : 1];
                bFlag = bType == 0x81 ? LCPF_NO_DNS1 : LCPF_NO_DNS2;
            }
            else
            {
                return(LCPOPT_CLASS_REJ);
            }

            if (cbOpt != 6)
            {
                LCPOPT_MALFORMED();
                return(LCPOPT_CLASS_INVALID);
            }

            if (!fApply)
            {
                return(LCPOPT_CLASS_ACK);
            }

            CIpAddr ipa = *(const DWORD *)(pbOpt + 2);

            if (bCode == LCP_CODE_CONFIGURE_ACK)
            {
                TraceSz5(cfgInfo, "PPPoE %s %s %s request of %s was ACK'd as %s", XnPppProtStr(wProt),
                         "CONFIGURE_ACK", XnLcpOptStr(bType, wProt), pipa->Str(), ipa.Str());
                return(LCPOPT_CLASS_ACK);
            }

            if (bCode == LCP_CODE_CONFIGURE_REJECT)
            {
                _bPppoeLcpFlags |= bFlag;
                TraceSz5(cfgInfo, "PPPoE %s %s %s request of %s was rejected as %s", XnPppProtStr(wProt),
                         "CONFIGURE_REJECT", XnLcpOptStr(bType, wProt), pipa->Str(), ipa.Str());
                return(LCPOPT_CLASS_ACK);
            }

            if (ipa.IsValidUnicast())
            {
                TraceSz5(cfgInfo, "PPPoE %s %s %s request of %s was NAK'd; suggestion of %s is acceptable",
                         XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt),
                         pipa->Str(), ipa.Str());
                *pipa = ipa;
                return(LCPOPT_CLASS_ACK);
            }

            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %s was NAK'd; suggestion of %s not acceptable (treating as rejection)",
                     XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt),
                     pipa->Str(), ipa.Str());
            _bPppoeLcpFlags |= bFlag;
            return(LCPOPT_CLASS_ACK);
        }
    }

    // ---- LCP ----
    if (bType == 1)                             // Maximum-Receive-Unit
    {
        if (cbOpt != 4)
        {
            LCPOPT_MALFORMED();
            return(LCPOPT_CLASS_INVALID);
        }

        UINT uiMru = PppoeGet16(pbOpt + 2);

        if (bCode == LCP_CODE_CONFIGURE_REQUEST)
        {
            if (fApply && pbOut == NULL)
            {
                _wPppoeLcpMruPeer = (WORD)uiMru;
                TraceSz4(cfgInfo, "PPPoE %s %s %s ACK'ing %d", XnPppProtStr(wProt), "CONFIGURE_REQUEST",
                         XnLcpOptStr(bType, wProt), uiMru);
            }

            return(LCPOPT_CLASS_ACK);
        }

        if (!fApply)
        {
            return(LCPOPT_CLASS_ACK);
        }

        if (bCode == LCP_CODE_CONFIGURE_ACK)
        {
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %d was ACK'd as %d", XnPppProtStr(wProt),
                     "CONFIGURE_ACK", XnLcpOptStr(bType, wProt), _wPppoeLcpMruThis, uiMru);
            return(LCPOPT_CLASS_ACK);
        }

        if (bCode == LCP_CODE_CONFIGURE_REJECT)
        {
            _bPppoeLcpFlags |= LCPF_NO_MRU;
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %d was rejected as %d", XnPppProtStr(wProt),
                     "CONFIGURE_REJECT", XnLcpOptStr(bType, wProt), _wPppoeLcpMruThis, uiMru);
            return(LCPOPT_CLASS_ACK);
        }

        if (uiMru < 0x5d5)
        {
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %d was NAK'd; suggestion of %d is acceptable",
                     XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt),
                     _wPppoeLcpMruThis, uiMru);
            _wPppoeLcpMruThis = (WORD)uiMru;    // peer suggested a smaller MRU
        }
        else
        {
            _bPppoeLcpFlags |= LCPF_NO_MRU;
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %d was NAK'd; suggestion of %d not acceptable (treating as rejection)",
                     XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt),
                     _wPppoeLcpMruThis, uiMru);
        }

        return(LCPOPT_CLASS_ACK);
    }

    if (bType == 5)                             // Magic-Number
    {
        if (cbOpt != 6)
        {
            LCPOPT_MALFORMED();
            return(LCPOPT_CLASS_INVALID);
        }

        DWORD dwMagic = *(const DWORD *)(pbOpt + 2);

        if (bCode == LCP_CODE_CONFIGURE_REQUEST)
        {
            if (dwMagic == _dwPppoeLcpMagicNumberThis)
            {
                // looped back (or a collision): NAK with a different number
                if (pbOut == NULL)
                {
                    return(LCPOPT_CLASS_NAK);
                }

                DWORD dwNew = ~dwMagic;
                pbOut[0] = 5;
                pbOut[1] = 6;
                memcpy(pbOut + 2, &dwNew, 4);
                *ppbOut = pbOut + 6;

                TraceSz5(cfgInfo, "PPPoE %s %s %s NAK'ing %08lX; suggesting %08lX", XnPppProtStr(wProt),
                         "CONFIGURE_REQUEST", XnLcpOptStr(bType, wProt), dwMagic, dwNew);
                return(LCPOPT_CLASS_NAK);
            }

            if (fApply && pbOut == NULL)
            {
                _dwPppoeLcpMagicNumberPeer = dwMagic;
                TraceSz4(cfgInfo, "PPPoE %s %s %s ACK'ing %08lX", XnPppProtStr(wProt), "CONFIGURE_REQUEST",
                         XnLcpOptStr(bType, wProt), dwMagic);
            }

            return(LCPOPT_CLASS_ACK);
        }

        if (!fApply)
        {
            return(LCPOPT_CLASS_ACK);
        }

        if (bCode == LCP_CODE_CONFIGURE_ACK)
        {
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %08lX was ACK'd as %08lX", XnPppProtStr(wProt),
                     "CONFIGURE_ACK", XnLcpOptStr(bType, wProt), _dwPppoeLcpMagicNumberThis, dwMagic);
            return(LCPOPT_CLASS_ACK);
        }

        if (bCode == LCP_CODE_CONFIGURE_REJECT)
        {
            _bPppoeLcpFlags |= LCPF_NO_MAGIC;
            TraceSz5(cfgInfo, "PPPoE %s %s %s request of %08lX was rejected as %08lX", XnPppProtStr(wProt),
                     "CONFIGURE_REJECT", XnLcpOptStr(bType, wProt), _dwPppoeLcpMagicNumberThis, dwMagic);
            return(LCPOPT_CLASS_ACK);
        }

        TraceSz6(cfgInfo, "PPPoE %s %s %s request of %08lX was NAK'd; suggestion of %08lX %s(selecting another)",
                 XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnLcpOptStr(bType, wProt),
                 _dwPppoeLcpMagicNumberThis, dwMagic,
                 (dwMagic == ~_dwPppoeLcpMagicNumberThis) ? "implies looped-back link " : "");
        _dwPppoeLcpMagicNumberThis = RandLong();    // NAK: pick another
        return(LCPOPT_CLASS_ACK);
    }

    if (bCode != LCP_CODE_CONFIGURE_REQUEST || bType != 3)
    {
        return(LCPOPT_CLASS_REJ);
    }

    // Authentication-Protocol: PAP, or CHAP with MD5
    if (cbOpt < 4)
    {
        LCPOPT_MALFORMED();
        return(LCPOPT_CLASS_INVALID);
    }

    WORD wAuth = *(const WORD *)(pbOpt + 2);
    BOOL fPap  = (cbOpt == 4 && wAuth == PPP_PROT_PAP);
    BOOL fChap = (cbOpt == 5 && wAuth == PPP_PROT_CHAP && pbOpt[4] == 5);

    if (!fPap && !fChap)
    {
        if (pbOut != NULL)
        {
            // suggest CHAP with MD5
            pbOut[0] = 3;
            pbOut[1] = 5;
            *(WORD *)(pbOut + 2) = PPP_PROT_CHAP;
            pbOut[4] = 5;
            *ppbOut = pbOut + 5;

            TraceSz9(cfgInfo, "PPPoE %s %s %s NAK'ing %s%s%s; suggesting %s%s%s", XnPppProtStr(wProt),
                     "CONFIGURE_REQUEST", XnLcpOptStr(bType, wProt), XnPppProtStr(wAuth),
                     (cbOpt > 4) ? " " : "", HexStr(pbOpt + 4, cbOpt - 4),
                     XnPppProtStr(*(WORD *)(pbOut + 2)), (pbOut[1] > 4) ? " " : "",
                     HexStr(pbOut + 4, pbOut[1] - 4));
        }

        return(LCPOPT_CLASS_NAK);
    }

    if (fApply && pbOut == NULL)
    {
        _bPppoeLcpFlags = (fChap ? LCPF_CHAP : 0) | (fPap ? LCPF_PAP : 0) | (_bPppoeLcpFlags & (LCPF_PAP|LCPF_CHAP));

        TraceSz6(cfgInfo, "PPPoE %s %s %s ACK'ing %s%s%s", XnPppProtStr(wProt), "CONFIGURE_REQUEST",
                 XnLcpOptStr(bType, wProt), XnPppProtStr(wAuth), (cbOpt > 4) ? " " : "",
                 HexStr(pbOpt + 4, cbOpt - 4));
    }

    return(LCPOPT_CLASS_ACK);

#undef LCPOPT_MALFORMED
}

// Handles an LCP or IPCP packet (ppkt points at the LCP header).
void CXnIp::IpRecvLcp(CPacket * ppkt, WORD wProt)
{
    ICHECK(IP, UDPC|SDPC);

    BYTE * pb    = (BYTE *)ppkt->GetPv();
    UINT   cbPkt = ppkt->GetCb();

    if (cbPkt < 4)
    {
        TraceSz2(Warning, "PPPoE %s is too small (%d)", XnPppProtStr(wProt), cbPkt);
        return;
    }

    UINT cbLcp = PppoeGet16(pb + 2);

    if (cbLcp < 4 || cbPkt < cbLcp)
    {
        TraceSz3(Warning, "PPPoE %s wLen (%d) is invalid (frame %d)", XnPppProtStr(wProt), cbLcp, cbPkt);
        return;
    }

    ppkt->SetCb(cbLcp);

    BYTE bCode = pb[0];

    TraceSz4(cfgDump, "<< Recv %s %s #%d {+%d}", XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt),
             pb[1], cbLcp - 4);

    if (_bConfigState < IPCS_PPPOE_LCP)
    {
        TraceSz3(Warning, "[DISCARD] PPPoE %s %s while in %s", XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt),
                 XnIpcsStr(_bConfigState));
        return;
    }

    if (bCode == LCP_CODE_TERMINATE_REQUEST || bCode == LCP_CODE_CODE_REJECT || bCode == LCP_CODE_PROTOCOL_REJECT)
    {
        TraceSz3(Warning, "PPPoE %s %s while in %s has terminated the connection", XnPppProtStr(wProt),
                 XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
        IpConfigFailed(0xa0000000);
        return;
    }

    if (wProt == PPP_PROT_LCP)
    {
        if (bCode == LCP_CODE_ECHO_REPLY || bCode == LCP_CODE_DISCARD_REQUEST)
        {
            return;
        }

        if (bCode == LCP_CODE_ECHO_REQUEST)
        {
            if (cbLcp < 8)
            {
                TraceSz3(Warning, "[DISCARD] PPPoE %s %s is too small (%d)", XnPppProtStr(wProt),
                         XnLcpCodeStr(bCode, wProt), cbLcp);
                return;
            }

            if (_bPppoeLcpState != LCPS_OPENED)
            {
                TraceSz4(Warning, "[DISCARD] PPPoE %s %s while in %s %s", XnPppProtStr(wProt),
                         XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState), XnLcpsStr(_bPppoeLcpState));
                return;
            }

            IpXmitLcp(wProt, LCP_CODE_ECHO_REPLY, pb[1], (const BYTE *)&_dwPppoeLcpMagicNumberThis, 4,
                      pb + 8, cbLcp - 8, NULL, 0, NULL, 0, NULL, 0, 0);
            return;
        }
    }

    if (bCode == 0 || bCode > LCP_CODE_CONFIGURE_REJECT)
    {
        // unknown code: Code-Reject (unless we are already bound)
        TraceSz3(Warning, "[DISCARD] PPPoE %s %s while in %s", XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt),
                 XnIpcsStr(_bConfigState));

        if (_bConfigState > IPCS_PPPOE_IPCP)
        {
            return;
        }

        IpXmitLcp(wProt, LCP_CODE_CODE_REJECT, _bPppoeLcpIdentNxt++, pb, cbLcp, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 0);
        return;
    }

    BYTE * pbState = (wProt == PPP_PROT_LCP) ? &_bPppoeLcpState : &_bPppoeIpcpState;

    if (*pbState == LCPS_CLOSED)
    {
        TraceSz3(Warning, "[DISCARD] PPPoE %s %s but LCPS_CLOSED while in %s", XnPppProtStr(wProt),
                 XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
        return;
    }

    // Classify every option.
    BOOL         fRej = FALSE, fNak = FALSE;
    const BYTE * pbOpt;
    UINT         cbLeft;

    for (pbOpt = pb + 4, cbLeft = cbLcp - 4; cbLeft != 0; )
    {
        if (cbLeft < 2)
        {
            TraceSz3(Warning, "[DISCARD] PPPoE %s %s has malformed options (cbOpt %d)", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), cbLeft);
            return;
        }

        if (pbOpt[1] < 2 || pbOpt[1] > cbLeft)
        {
            TraceSz5(Warning, "[DISCARD] PPPoE %s %s %s is malformed bLen %d cbOpt %d", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), XnLcpOptStr(pbOpt[0], wProt), pbOpt[1], cbLeft);
            return;
        }

        TraceSz3(cfgDump, "<<   %s bLen %d %s", XnLcpOptStr(pbOpt[0], wProt), pbOpt[1],
                 HexStr(pbOpt + 2, pbOpt[1] - 2));

        UINT uiClass = IpRecvLcpOpt(pbOpt, wProt, bCode, NULL, FALSE);

        if (uiClass == LCPOPT_CLASS_INVALID)
        {
            return;
        }

        if (uiClass == LCPOPT_CLASS_REJ)
            fRej = TRUE;
        else if (uiClass == LCPOPT_CLASS_NAK)
            fNak = TRUE;

        cbLeft -= pbOpt[1];
        pbOpt  += pbOpt[1];
    }

    if (bCode != LCP_CODE_CONFIGURE_REQUEST)
    {
        // ---- the peer's answer to our Configure-Request ----
        if (pb[1] != _bPppoeLcpIdentReq)
        {
            TraceSz5(cfgInfo, "[DISCARD] PPPoE %s %s while in %s has invalid or expired bIdent %d; expecting %d",
                     XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState), pb[1],
                     _bPppoeLcpIdentReq);
            return;
        }

        if (*pbState == LCPS_OPENED)
        {
            TraceSz3(Warning, "[DISCARD] PPPoE %s %s but LCPS_OPENED while in %s", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
            return;
        }

        if (fRej || fNak)
        {
            TraceSz3(cfgInfo, "[DISCARD] PPPoE %s %s while in %s has Rej/Nak options", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
            return;
        }

        _bPppoeLcpIdentReq = _bPppoeLcpIdentNxt++;
        _cConfigRetry = 0;

        for (pbOpt = pb + 4, cbLeft = cbLcp - 4; cbLeft != 0; cbLeft -= pbOpt[1], pbOpt += pbOpt[1])
        {
            UINT uiClass = IpRecvLcpOpt(pbOpt, wProt, bCode, NULL, TRUE);
            Assert(uiClass != LCPOPT_CLASS_INVALID && uiClass != LCPOPT_CLASS_REJ && uiClass != LCPOPT_CLASS_NAK);
        }

        if (bCode == LCP_CODE_CONFIGURE_ACK)
        {
            _dwConfigStatus |= 0x80000;

            if (*pbState == LCPS_ACK_SENT)
            {
                goto opened;
            }

            if (*pbState == LCPS_REQ_SENT)
            {
                *pbState = LCPS_ACK_RCVD;
                return;
            }

            *pbState = LCPS_REQ_SENT;
        }
        else
        {
            Assert(bCode == LCP_CODE_CONFIGURE_NAK || bCode == LCP_CODE_CONFIGURE_REJECT);

            _dwConfigStatus |= (bCode == LCP_CODE_CONFIGURE_NAK) ? 0x100000 : 0x200000;

            if (*pbState == LCPS_ACK_RCVD)
            {
                *pbState = LCPS_REQ_SENT;
            }
        }

        IpXmitLcp();
        return;
    }

    // ---- the peer's Configure-Request ----
    if (_bConfigState == IPCS_PPPOE_AUTH)
    {
        IpConfigSetPppoePhase(IPCS_PPPOE_LCP);
    }

    _dwConfigStatus |= 0x40000;

    if (fRej || fNak)
    {
        if (*pbState == LCPS_OPENED)
        {
            TraceSz3(Warning, "[DISCARD] PPPoE %s %s Rej/Nak but already LCPS_OPENED while in %s",
                     XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
            return;
        }

        BYTE   abNak[28];
        BYTE * pbData;
        UINT   cbData;
        BYTE   bReply;
        BYTE * pbW;

        if (!fRej)
        {
            // Configure-Nak: suggest acceptable values for the options we disliked
            pbW = abNak;

            for (pbOpt = pb + 4, cbLeft = cbLcp - 4; cbLeft != 0; cbLeft -= pbOpt[1], pbOpt += pbOpt[1])
            {
                const BYTE * pbPrev;

                for (pbPrev = abNak; pbPrev < pbW; pbPrev += pbPrev[1])
                {
                    if (*pbPrev == *pbOpt)
                        break;
                }

                if (pbPrev < pbW)
                {
                    continue;                   // already NAK'd this option type
                }

                UINT uiClass = IpRecvLcpOpt(pbOpt, wProt, LCP_CODE_CONFIGURE_REQUEST, &pbW, TRUE);
                Assert(uiClass != LCPOPT_CLASS_INVALID && uiClass != LCPOPT_CLASS_REJ);
            }

            pbData = abNak;
            cbData = (UINT)(pbW - abNak);
            Assert(cbData > 0);
            _dwConfigStatus |= 0x10000;
            bReply = LCP_CODE_CONFIGURE_NAK;
        }
        else
        {
            // Configure-Reject: echo back the options we do not understand
            pbW = pb + 4;

            for (pbOpt = pb + 4, cbLeft = cbLcp - 4; cbLeft != 0; cbLeft -= pbOpt[1], pbOpt += pbOpt[1])
            {
                UINT uiClass = IpRecvLcpOpt(pbOpt, wProt, LCP_CODE_CONFIGURE_REQUEST, NULL, FALSE);

                if (uiClass == LCPOPT_CLASS_REJ)
                {
                    TraceSz5(cfgInfo, "PPPoE %s %s %s REJ'ing bLen %d %s", XnPppProtStr(wProt),
                             XnLcpCodeStr(bCode, wProt), XnLcpOptStr(pbOpt[0], wProt), pbOpt[1],
                             HexStr(pbOpt + 2, pbOpt[1] - 2));
                    memmove(pbW, pbOpt, pbOpt[1]);
                    pbW += pbOpt[1];
                }
            }

            pbData = pb + 4;
            cbData = (UINT)(pbW - (pb + 4));
            Assert(cbData > 0);
            _dwConfigStatus |= 0x20000;
            bReply = LCP_CODE_CONFIGURE_REJECT;
        }

        IpXmitLcp(wProt, bReply, pb[1], pbData, cbData, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 0);

        if (*pbState == LCPS_ACK_SENT)
        {
            *pbState = LCPS_REQ_SENT;
        }

        return;
    }

    // Acceptable: apply it and Configure-Ack with the same options
    for (pbOpt = pb + 4, cbLeft = cbLcp - 4; cbLeft != 0; cbLeft -= pbOpt[1], pbOpt += pbOpt[1])
    {
        UINT uiClass = IpRecvLcpOpt(pbOpt, wProt, LCP_CODE_CONFIGURE_REQUEST, NULL, TRUE);
        Assert(uiClass == LCPOPT_CLASS_ACK);
    }

    _dwConfigStatus |= 0x8000;

    IpXmitLcp(wProt, LCP_CODE_CONFIGURE_ACK, pb[1], pb + 4, cbLcp - 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 0);

    if (*pbState == LCPS_OPENED)
    {
        return;
    }

    if (*pbState != LCPS_ACK_RCVD)
    {
        *pbState = LCPS_ACK_SENT;
        return;
    }

opened:

    *pbState = LCPS_OPENED;
    IpConfigSetPppoePhase(_bConfigState == IPCS_PPPOE_LCP ? IPCS_PPPOE_AUTH : IPCS_PPPOE_BOUND);
}

// ---------------------------------------------------------------------------------------
// PAP / CHAP authentication replies
// ---------------------------------------------------------------------------------------

void CXnIp::IpRecvAuth(CPacket * ppkt, WORD wProt)
{
    ICHECK(IP, UDPC|SDPC);

    BYTE * pb    = (BYTE *)ppkt->GetPv();
    UINT   cbPkt = ppkt->GetCb();

    if (cbPkt < 4)
    {
        _dwConfigStatus |= 0x20000;
        TraceSz2(Warning, "PPPoE %s is too small (%d)", XnPppProtStr(wProt), cbPkt);
        return;
    }

    UINT cbAuth = PppoeGet16(pb + 2);

    if (cbAuth < 4 || cbPkt < cbAuth)
    {
        _dwConfigStatus |= 0x20000;
        TraceSz3(Warning, "PPPoE %s wLen (%d) is invalid (frame %d)", XnPppProtStr(wProt), cbAuth, cbPkt);
        return;
    }

    ppkt->SetCb(cbAuth);

    TraceSz4(cfgDump, "<< Recv %s %s #%d {+%d}", XnPppProtStr(wProt), XnLcpCodeStr(pb[0], wProt),
             pb[1], cbAuth - 4);

    BOOL fPap  = !!(_bPppoeLcpFlags & LCPF_PAP);
    BOOL fChap = !!(_bPppoeLcpFlags & LCPF_CHAP);
    BYTE bCode = pb[0];

    if (_bConfigState < IPCS_PPPOE_AUTH || (_bConfigState > IPCS_PPPOE_AUTH && !fChap))
    {
        TraceSz3(Warning, "[DISCARD] PPPoE %s %s while in %s", XnPppProtStr(wProt), XnLcpCodeStr(bCode, wProt),
                 XnIpcsStr(_bConfigState));
        return;
    }

    Assert(fPap || fChap);
    Assert(wProt == PPP_PROT_PAP || wProt == PPP_PROT_CHAP);

    if (fPap != (wProt == PPP_PROT_PAP))
    {
        TraceSz4(Warning, "[DISCARD] PPPoE %s %s but expecting %s while in %s", XnPppProtStr(wProt),
                 XnLcpCodeStr(bCode, wProt), XnPppProtStr(fPap ? PPP_PROT_PAP : PPP_PROT_CHAP),
                 XnIpcsStr(_bConfigState));
        return;
    }

    UINT cchUser = (UINT)strlen(_achPppoeUserName);
    UINT cchPass = (UINT)strlen(_achPppoePassword);

    if (!fChap)
    {
        if (bCode == 2)                         // Authenticate-Ack
        {
            goto accepted;
        }

        if (bCode == 3)                         // Authenticate-Nak
        {
            goto rejected;
        }
    }
    else
    {
        if (bCode == 3)                         // Success
        {
accepted:
            TraceSz3(cfgInfo, "PPPoE %s %s authentication successful while in %s", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));

            if (_bConfigState == IPCS_PPPOE_AUTH)
            {
                IpConfigSetPppoePhase(IPCS_PPPOE_IPCP);
            }

            return;
        }

        if (bCode == 4)                         // Failure
        {
rejected:
            TraceSz3(Warning, "PPPoE %s %s authentication failed while in %s", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
            IpConfigFailed(0x80010000);
            return;
        }

        if (bCode == 1)                         // Challenge
        {
            if (cbAuth > 4 && (UINT)pb[4] + 5 <= cbAuth)
            {
                XnMd5Ctx ctx;
                BYTE     abResp[17];

                XnMd5Init(&ctx);
                XnMd5Update(&ctx, pb + 1, 1);

                if (cchPass != 0)
                {
                    XnMd5Update(&ctx, (const BYTE *)_achPppoePassword, cchPass);
                }

                if (pb[4] != 0)
                {
                    XnMd5Update(&ctx, pb + 5, pb[4]);
                }

                abResp[0] = 16;
                XnMd5Final(&ctx, abResp + 1);

                IpXmitLcp(PPP_PROT_CHAP, 2, pb[1], abResp, sizeof(abResp),
                          (const BYTE *)_achPppoeUserName, cchUser,
                          NULL, 0, NULL, 0, NULL, 0, 0);
                return;
            }

            _dwConfigStatus |= 0x20000;
            TraceSz4(Warning, "[DISCARD] PPPoE %s %s is malformed (%d,%d)", XnPppProtStr(wProt),
                     XnLcpCodeStr(bCode, wProt), cbAuth, cbAuth > 4 ? pb[4] : 0);
            return;
        }
    }

    TraceSz3(Warning, "[DISCARD] PPPoE %s %s unexpected while in %s", XnPppProtStr(wProt),
             XnLcpCodeStr(bCode, wProt), XnIpcsStr(_bConfigState));
}

// ---------------------------------------------------------------------------------------
// PPPoE receive: session frames (PPP) and discovery frames (PADO / PADS / PADT)
// ---------------------------------------------------------------------------------------

void CXnIp::IpRecvPppoe(CPacket * ppkt, UINT uiType)
{
    ICHECK(IP, UDPC|SDPC);

    Assert(ppkt->IsEnet());
    Assert(uiType == ENET_TYPE_PPPOE_SESSION || uiType == ENET_TYPE_PPPOE_SESSION_3COM ||
           uiType == ENET_TYPE_PPPOE_DISCOVER || uiType == ENET_TYPE_PPPOE_DISCOVER_3COM);

    if (_bConfigState < IPCS_PPPOE_INIT)
    {
        TraceSz1(cfgInfo, "[DISCARD] PPPoE frame received while in %s", XnIpcsStr(_bConfigState));
        return;
    }

    if (ppkt->TestFlags(PKTF_RECV_BROADCAST))
    {
        TraceSz(cfgInfo, "[DISCARD] PPPoE frame received via link-level broadcast");
        return;
    }

    CEnetHdr *  pEnetHdr = ppkt->GetEnetHdr();
    BYTE *      pb       = (BYTE *)ppkt->GetPv();
    UINT        cb       = ppkt->GetCb();
    CEnetAddr * peaSrc   = &pEnetHdr->_eaSrc;

    Assert(cb >= sizeof(CPppoeHdr));

    CPppoeHdr * pHdr = (CPppoeHdr *)pb;

    if (uiType == ENET_TYPE_PPPOE_SESSION || uiType == ENET_TYPE_PPPOE_SESSION_3COM)
    {
        // ---- session frame ----
        if (pHdr->_bCode != PPPOE_CODE_SESSION)
        {
            TraceSz1(cfgInfo, "[DISCARD] PPPoE session frame has non-zero _bCode (%02X)", pHdr->_bCode);
            return;
        }

        if (cb < 8)
        {
            TraceSz1(cfgInfo, "[DISCARD] PPP frame is too small (%d)", cb);
            return;
        }

        BOOL fOk = FALSE;

        if (_wPppoeSessionId == 0)
        {
            TraceSz1(Warning, "[DISCARD] PPP frame has wSessionId %04X but session not established or terminated", NTOHS(pHdr->_wSessionId));
        }
        else
        {
            Assert(!_eaPppoeServer.IsZero());

            if (!peaSrc->IsEqual(_eaPppoeServer))
            {
                TraceSz2(Warning, "[DISCARD] PPP frame from %s but session established with %s", peaSrc->Str(), _eaPppoeServer.Str());
            }
            else if (_wPppoeSessionType != (WORD)uiType)
            {
                TraceSz2(Warning, "[DISCARD] PPP frame has type %04X but session established with type %04X", NTOHS((WORD)uiType), NTOHS(_wPppoeSessionType));
            }
            else if (_wPppoeSessionId != pHdr->_wSessionId)
            {
                TraceSz2(Warning, "[DISCARD] PPP frame has wSessionId %04X but session established with %04X", NTOHS(pHdr->_wSessionId), NTOHS(_wPppoeSessionId));
            }
            else
            {
                fOk = TRUE;
            }
        }

        if (!fOk)
        {
            // stray session: tell the concentrator to drop it
            IpConfigResetPppoe(peaSrc, (WORD)uiType, pHdr->_wSessionId);
            return;
        }

        _dwTickPppoeRecv = _dwTick;

        // (the 5849 stack also tags the packet as having arrived over PPPoE here)

        WORD wPppProt = *(WORD *)(pb + 6);

        ppkt->SetPv(pb + 8);
        ppkt->SetCb(cb - 8);

        if (wPppProt == PPP_PROT_IP)
        {
            if (_bConfigState == IPCS_PPPOE_BOUND)
            {
                ppkt->SetType(PKTF_TYPE_IP);
                IpRecv(ppkt);
                return;
            }

            TraceSz1(Warning, "[DISCARD] PPP frame with IP protocol received while in %s", XnIpcsStr(_bConfigState));
            return;
        }

        if (wPppProt == PPP_PROT_LCP || wPppProt == PPP_PROT_IPCP)
        {
            IpRecvLcp(ppkt, wPppProt);
            return;
        }

        if (wPppProt == PPP_PROT_PAP || wPppProt == PPP_PROT_CHAP)
        {
            IpRecvAuth(ppkt, wPppProt);
            return;
        }

        TraceSz1(Warning, "[DISCARD] No support for PPP protocol type %04X", NTOHS(wPppProt));

        if (_bPppoeLcpState == LCPS_OPENED)
        {
            IpXmitLcp(PPP_PROT_LCP, LCP_CODE_PROTOCOL_REJECT, _bPppoeLcpIdentNxt++,
                      pb + 6, 2, (const BYTE *)ppkt->GetPv(), ppkt->GetCb(), NULL, 0, NULL, 0, NULL, 0, 0);
        }

        return;
    }

    // ---- discovery frame ----
    BYTE bCode = pHdr->_bCode;

    if (bCode != PPPOE_CODE_PADO && bCode != PPPOE_CODE_PADS)
    {
        if (bCode != PPPOE_CODE_PADT)
        {
            TraceSz3(cfgWarn, "[DISCARD] No support for PPPoE discover code %02X from %s (type %04X)", bCode, peaSrc->Str(), NTOHS((WORD)uiType));
            return;
        }

        TraceSz2(Warning, "<< Recv PADT packet from %s (type %04X)", peaSrc->Str(), NTOHS((WORD)uiType));

        if (_wPppoeSessionId == 0)
        {
            TraceSz(Warning, "[DISCARD] PADT received but session not established or has already terminated");
            return;
        }

        if (_wPppoeSessionId == pHdr->_wSessionId)
        {
            TraceSz(cfgWarn, "PPPoE PADT sent by peer has terminated the connection");
            IpConfigFailed(0x90000000);
            return;
        }

        TraceSz2(Warning, "[DISCARD] PADT has wSessionId %04X but session established with %04X", NTOHS(pHdr->_wSessionId), NTOHS(_wPppoeSessionId));
        return;
    }

    BOOL fPado = (bCode == PPPOE_CODE_PADO);

    if (_bConfigState != (fPado ? IPCS_PPPOE_DISCOVERING : IPCS_PPPOE_REQUESTING))
    {
        TraceSz2(cfgWarn, "[DISCARD] %s packet unexpected while in %s", fPado ? "PADO" : "PADS", XnIpcsStr(_bConfigState));
        return;
    }

    if (CFG_PADT_ENABLED() && fPado && (_wConfigFlags & CFGF_PPPOE_BUFFER))
    {
        // troubleshooting: clear any stale session on this concentrator
        IpConfigResetPppoe(peaSrc, HTONS_(NTOHS((WORD)uiType) + 1), HTONS_(1));
    }

    if (fPado && _wPppoeSessionIdConfig != 0 && peaSrc->IsEqual(_eaPppoeServerConfig))
    {
        // the concentrator we talked to last time: close the old session first
        IpConfigResetPppoe(peaSrc, HTONS_(NTOHS((WORD)uiType) + 1), _wPppoeSessionIdConfig);
        _wPppoeSessionIdConfig = 0;
    }

    _dwConfigStatus |= fPado ? 0x8000 : 0x20000;

    if ((bCode == PPPOE_CODE_PADO && pHdr->_wSessionId != 0) ||
        (bCode == PPPOE_CODE_PADS && pHdr->_wSessionId == 0))
    {
        _dwConfigStatus |= 0x800000;
        TraceSz2(cfgWarn, "[DISCARD] %s packet has invalid wSessionId %04X", fPado ? "PADO" : "PADS", NTOHS(pHdr->_wSessionId));
        return;
    }

    // ---- walk the tags ----
    const BYTE * pbTag     = pb + sizeof(CPppoeHdr);
    UINT         cbTags    = cb - sizeof(CPppoeHdr);
    UINT         cchSvc    = (UINT)strlen(_achPppoeService);
    const BYTE * pbSvcTag  = NULL;
    const BYTE * pbAcName  = NULL;
    const BYTE * pbCookie  = NULL;
    const BYTE * pbRelay   = NULL;
    const BYTE * pbHostUniq = NULL;

    while (cbTags != 0)
    {
        if (cbTags < 4)
        {
            _dwConfigStatus |= 0x40000;
            TraceSz1(cfgWarn, "[DISCARD] %s packet has tag whose header extends past the end", fPado ? "PADO" : "PADS");
            return;
        }

        UINT uiTag = PppoeGet16(pbTag);
        UINT cbVal = PppoeGet16(pbTag + 2);

        if (cbVal > cbTags - 4)
        {
            _dwConfigStatus |= 0x40000;
            TraceSz1(cfgWarn, "[DISCARD] %s packet has tag whose value extends past the end", fPado ? "PADO" : "PADS");
            return;
        }

        cbTags -= 4 + cbVal;

        if (uiTag == PPPOE_TAG_END)
        {
            break;
        }

        if (uiTag == PPPOE_TAG_HOST_UNIQ)
        {
            if (cbVal != 4)
            {
                _dwConfigStatus |= 0x40000;
                TraceSz1(cfgWarn, "[DISCARD] %s packet has invalid HOST_UNIQ tag", fPado ? "PADO" : "PADS");
                return;
            }

            if (pbHostUniq == NULL)
            {
                pbHostUniq = pbTag;
            }
        }
        else if (fPado)
        {
            if (uiTag == PPPOE_TAG_SERVICE_NAME)
            {
                if (cchSvc == 0)
                {
                    if (pbSvcTag == NULL || PppoeGet16(pbSvcTag + 2) == 0)
                    {
                        pbSvcTag = pbTag;
                    }
                }
                else if (IpConfigEqualString(_achPppoeService, cchSvc, (const char *)pbTag + 4, cbVal))
                {
                    pbSvcTag = pbTag;
                }
            }
            else if (uiTag == PPPOE_TAG_AC_NAME)
            {
                if (pbAcName == NULL) pbAcName = pbTag;
            }
            else if (uiTag == PPPOE_TAG_AC_COOKIE)
            {
                if (pbCookie == NULL) pbCookie = pbTag;
            }
            else if (uiTag == PPPOE_TAG_RELAY_SESSION)
            {
                if (pbRelay == NULL) pbRelay = pbTag;
            }
        }

        pbTag += 4 + cbVal;
    }

    if (pbHostUniq == NULL)
    {
        _dwConfigStatus |= 0x80000;
        TraceSz1(cfgWarn, "[DISCARD] %s packet lacks a HOST_UNIQ tag", fPado ? "PADO" : "PADS");
        return;
    }

    if (memcmp(pbHostUniq + 4, &_dwConfigXid, 4) != 0)
    {
        TraceSz1(cfgWarn, "[DISCARD] %s packet has invalid or expired HOST_UNIQ tag", fPado ? "PADO" : "PADS");
        return;
    }

    if (!fPado)
    {
        // PADS: the session is established
        _wPppoeSessionId   = pHdr->_wSessionId;
        _wPppoeSessionType = (_wConfigFlags & CFGF_PPPOE_3COM) ? ENET_TYPE_PPPOE_SESSION_3COM : ENET_TYPE_PPPOE_SESSION;
        _wConfigFlags     |= CFGF_PARAMS_DIRTY;
        PoolFree(_pbPppoe);
        _pbPppoe = NULL;
        IpConfigSetPppoePhase(IPCS_PPPOE_LCP);
        return;
    }

    // PADO
    if (pbSvcTag == NULL)
    {
        _dwConfigStatus |= 0x400000;
        TraceSz1(cfgWarn, "[DISCARD] PADO packet failed to offer service \"%s\"", _achPppoeService);
        return;
    }

    if (pbAcName == NULL)
    {
        _dwConfigStatus |= 0x100000;
        TraceSz(cfgWarn, "[DISCARD] PADO packet lacks an AC_NAME tag");
        return;
    }

    const BYTE * pbAc  = pbAcName + 4;
    UINT         cbAc  = PppoeGet16(pbAcName + 2);
    UINT         cchSrv = (UINT)strlen(_achPppoeServer);

    if (cchSrv != 0 && !IpConfigEqualString(_achPppoeServer, cchSrv, (const char *)pbAc, cbAc))
    {
        _dwConfigStatus |= 0x200000;
        TraceSz1(cfgInfo, "[DISCARD] PADO packet AC_NAME value failed to match server \"%s\"", _achPppoeServer);
        return;
    }

    BYTE bNext;

    if (!(_wConfigFlags & CFGF_PPPOE_BUFFER))
    {
        // normal: remember the offer's tags for the PADR
        UINT cbSvcT   = PppoeGet16(pbSvcTag + 2) + 4;
        UINT cbCookT  = pbCookie ? PppoeGet16(pbCookie + 2) + 4 : 0;
        UINT cbRelayT = pbRelay  ? PppoeGet16(pbRelay + 2) + 4 : 0;
        UINT cbAll    = cbSvcT + cbCookT + cbRelayT;

        PoolFree(_pbPppoe);
        _pbPppoe = (BYTE *)PoolAlloc(cbAll + 4, 0x4a54454e);

        if (_pbPppoe == NULL)
        {
            TraceSz(Warning, "Out of memory allocating PppoeData");
            return;
        }

        *(DWORD *)_pbPppoe = cbAll;
        memcpy(_pbPppoe + 4, pbSvcTag, cbSvcT);

        if (cbCookT)  memcpy(_pbPppoe + 4 + cbSvcT, pbCookie, cbCookT);
        if (cbRelayT) memcpy(_pbPppoe + 4 + cbSvcT + cbCookT, pbRelay, cbRelayT);

        _eaPppoeServer = *peaSrc;
        bNext = IPCS_PPPOE_REQUESTING;
    }
    else
    {
        // troubleshooting: collect every concentrator that answers
        Assert(_pbPppoe != NULL);

        DWORD               cEntries = *(DWORD *)_pbPppoe;
        XNetConfigPppoe *   pEntry   = (XNetConfigPppoe *)(_pbPppoe + 4);

        Assert(cEntries < (DWORD)cfgPppoeDiscoverServerLimit);

        for (DWORD i = 0; i < cEntries; ++i, ++pEntry)
        {
            if (IpConfigEqualString(pEntry->achServer, (UINT)strlen(pEntry->achServer), (const char *)pbAc, cbAc))
            {
                TraceSz(cfgInfo, "[DISCARD] Ignoring PADO packet duplicate during TROUBLESHOOT_PPPOE");
                return;
            }
        }

        UINT cbCopy = cbAc < sizeof(pEntry->achServer) - 1 ? cbAc : sizeof(pEntry->achServer) - 1;
        memcpy(pEntry->achServer, pbAc, cbCopy);

        // Service-Name tags of this PADO
        const BYTE * pbT   = pb + sizeof(CPppoeHdr);
        UINT         cbRem = cb - sizeof(CPppoeHdr);

        while (cbRem > 3)
        {
            UINT cbV = PppoeGet16(pbT + 2);

            if (cbRem - 4 < cbV)
                break;

            cbRem -= 4 + cbV;

            if (PppoeGet16(pbT) == PPPOE_TAG_END)
                break;

            if (PppoeGet16(pbT) == PPPOE_TAG_SERVICE_NAME)
            {
                Assert(pEntry->cpchService < dimensionof(pEntry->apchService));

                char * pch = pEntry->achBuffer + pEntry->cpchService * 40;
                pEntry->apchService[pEntry->cpchService] = pch;

                UINT cbS = cbV < 39 ? cbV : 39;
                memcpy(pch, pbT + 4, cbS);
                ++pEntry->cpchService;

                if (pEntry->cpchService == dimensionof(pEntry->apchService))
                    break;
            }

            pbT += 4 + cbV;
        }

        *(DWORD *)_pbPppoe = ++cEntries;

        if (cEntries != (DWORD)cfgPppoeDiscoverServerLimit)
        {
            return;
        }

        bNext = IPCS_ETHERNET_BOUND;
    }

    IpConfigSetState(bNext, FALSE);
}

#endif // XNET_FEATURE_IPCFG
