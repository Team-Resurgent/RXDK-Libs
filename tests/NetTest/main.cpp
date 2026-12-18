/*
 * 2026 - Team Resurgent
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Part of RXDK - see LICENSE.md for the full GNU GPL v3.
 */

/*
 * libxnet smoke test. Starts XNet, waits for an address, then exercises ARP/IP/UDP/TCP
 * against tests/NetTest/echo_server.py running on the host PC. Prints PASS/FAIL per check
 * via DbgPrint and mirrors every line to E:\rxdk-nettest\result.txt so it can be fetched
 * with xbcp afterwards.
 *
 * Set the host with -DNETTEST_HOST=\"a.b.c.d\" (default below).
 */

#include <xtl.h>
#include <winsockx.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef NETTEST_HOST
#define NETTEST_HOST "192.168.1.85"
#endif
#define UDP_PORT 9000
#define TCP_PORT 9001


static FILE *g_log = NULL;
static int g_pass = 0, g_fail = 0;

static void logf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DbgPrint("%s", buf);
    if (g_log) { fputs(buf, g_log); fflush(g_log); }
}

static void check(bool cond, const char *name)
{
    logf(cond ? "  PASS  %s\n" : "  FAIL  %s\n", name);
    if (cond) g_pass++; else g_fail++;
}

static sockaddr_in host_addr(int port)
{
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr(NETTEST_HOST);
    return a;
}

static void test_udp(unsigned size, const char *name)
{
    static char out[1500], in[1500];
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        int tmo = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        sockaddr_in to = host_addr(UDP_PORT);
        for (unsigned i = 0; i < size; i++) out[i] = (char)(i * 7 + 1);
        int sent = sendto(s, out, (int)size, 0, (sockaddr *)&to, sizeof(to));
        sockaddr_in from; int fl = sizeof(from);
        int got = recvfrom(s, in, sizeof(in), 0, (sockaddr *)&from, &fl);
        ok = sent == (int)size && got == (int)size && memcmp(in, out, size) == 0;
        if (!ok) logf("    sent=%d got=%d err=%d\n", sent, got, WSAGetLastError());
        closesocket(s);
    }
    check(ok, name);
}

static void test_tcp(unsigned total, const char *name)
{
    static char out[4096], in[4096];
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        int tmo = 5000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        sockaddr_in to = host_addr(TCP_PORT);
        if (connect(s, (sockaddr *)&to, sizeof(to)) == 0) {
            unsigned sent = 0, recvd = 0, bad = 0;
            while (recvd < total) {
                if (sent < total) {
                    unsigned n = total - sent; if (n > sizeof(out)) n = sizeof(out);
                    for (unsigned i = 0; i < n; i++) out[i] = (char)((sent + i) * 13 + 5);
                    int r = send(s, out, (int)n, 0);
                    if (r <= 0) break;
                    sent += (unsigned)r;
                }
                int r = recv(s, in, sizeof(in), 0);
                if (r <= 0) break;
                for (int i = 0; i < r; i++)
                    if (in[i] != (char)((recvd + i) * 13 + 5)) bad++;
                recvd += (unsigned)r;
            }
            ok = sent == total && recvd == total && bad == 0;
            if (!ok) logf("    sent=%u recvd=%u bad=%u err=%d\n", sent, recvd, bad, WSAGetLastError());
            shutdown(s, SD_SEND);
        } else {
            logf("    connect err=%d\n", WSAGetLastError());
        }
        closesocket(s);
    }
    check(ok, name);
}


/* ---------------------------------------------------------------- extended tests */

#define CTL_PORT 9002
#define LISTEN_TCP_PORT 9100
#define LISTEN_UDP_PORT 9101

static void test_dns()
{
    XNDNS *dns = NULL;
    int rc = XNetDnsLookup("example.com", NULL, &dns);
    if (rc != 0 || !dns) { logf("  INFO  DNS lookup start failed rc=%d err=%d\n", rc, WSAGetLastError()); return; }
    for (int i = 0; i < 100 && dns->iStatus == WSAEINPROGRESS; i++) Sleep(100);
    if (dns->iStatus == 0 && dns->cina > 0) {
        BYTE *b = (BYTE *)&dns->aina[0];
        logf("  PASS  DNS resolve example.com -> %d.%d.%d.%d\n", b[0], b[1], b[2], b[3]);
        g_pass++;
    } else {
        logf("  INFO  DNS resolve not available (status=%d cina=%u) - no upstream DNS?\n", dns->iStatus, dns->cina);
    }
    XNetDnsRelease(dns);
}

static void test_names()
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        sockaddr_in to = host_addr(TCP_PORT), me, peer;
        int ml = sizeof(me), pl = sizeof(peer);
        int c = connect(s, (sockaddr *)&to, sizeof(to));
        int gn = c == 0 ? getsockname(s, (sockaddr *)&me, &ml) : -2;
        int gp = c == 0 ? getpeername(s, (sockaddr *)&peer, &pl) : -2;
        if (c == 0)
            logf("    connect=%d getsockname=%d(err %d) ip %08lx port %u | getpeername=%d(err %d) ip %08lx port %u (want %08lx %u)\n",
                 c, gn, gn ? WSAGetLastError() : 0, (unsigned long)me.sin_addr.s_addr, (unsigned)ntohs(me.sin_port),
                 gp, gp ? WSAGetLastError() : 0, (unsigned long)peer.sin_addr.s_addr, (unsigned)ntohs(peer.sin_port),
                 (unsigned long)to.sin_addr.s_addr, (unsigned)ntohs(to.sin_port));
        if (c == 0 && gn == 0 && gp == 0)
            ok = peer.sin_addr.s_addr == to.sin_addr.s_addr && peer.sin_port == to.sin_port &&
                 me.sin_port != 0;  /* XNet getsockname reports INADDR_ANY for the address */
        closesocket(s);
    }
    check(ok, "getsockname/getpeername after connect");
}

static void test_connect_cycles(int n)
{
    int good = 0;
    for (int i = 0; i < n; i++) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) break;
        sockaddr_in to = host_addr(TCP_PORT);
        int tmo = 3000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        if (connect(s, (sockaddr *)&to, sizeof(to)) == 0) {
            char c = (char)i, r = 0;
            if (send(s, &c, 1, 0) == 1 && recv(s, &r, 1, 0) == 1 && r == c) good++;
        }
        closesocket(s);
    }
    if (good != n) logf("    cycles ok=%d of %d err=%d\n", good, n, WSAGetLastError());
    check(good == n, "20 connect/echo/close cycles");
}

static void test_concurrent(int n)
{
    SOCKET s[8]; int up = 0, good = 0;
    sockaddr_in to = host_addr(TCP_PORT);
    for (int i = 0; i < n; i++) {
        s[i] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int tmo = 4000;
        if (s[i] != INVALID_SOCKET) setsockopt(s[i], SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        if (s[i] != INVALID_SOCKET && connect(s[i], (sockaddr *)&to, sizeof(to)) == 0) up++;
    }
    static char out[8192], in[8192];
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < (int)sizeof(out); k++) out[k] = (char)(k + i * 31);
        if (s[i] == INVALID_SOCKET) continue;
        int sent = send(s[i], out, sizeof(out), 0), got = 0;
        while (sent > 0 && got < sent) { int r = recv(s[i], in + got, sent - got, 0); if (r <= 0) break; got += r; }
        if (sent == (int)sizeof(out) && got == sent && memcmp(in, out, sent) == 0) good++;
    }
    for (int i = 0; i < n; i++) if (s[i] != INVALID_SOCKET) closesocket(s[i]);
    if (good != n) logf("    concurrent up=%d good=%d of %d\n", up, good, n);
    check(good == n, "8 concurrent TCP connections x 8 KB echo");
}

static void test_nonblocking()
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        u_long nb = 1;
        sockaddr_in me; memset(&me, 0, sizeof(me)); me.sin_family = AF_INET;
        char b[16];
        bool b1 = bind(s, (sockaddr *)&me, sizeof(me)) == 0;
        bool b2 = ioctlsocket(s, FIONBIO, &nb) == 0;
        int r = recv(s, b, sizeof(b), 0);
        bool b3 = r == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK;
        fd_set rd; FD_ZERO(&rd); FD_SET(s, &rd);
        timeval tv; tv.tv_sec = 0; tv.tv_usec = 200000;
        bool b4 = select(0, &rd, NULL, NULL, &tv) == 0;
        ok = b1 && b2 && b3 && b4;
        if (!ok) logf("    bind=%d nbio=%d wouldblock=%d(err %d) select0=%d\n", b1, b2, b3, WSAGetLastError(), b4);
        closesocket(s);
    }
    check(ok, "non-blocking recv WSAEWOULDBLOCK + select timeout");
}

static void test_udp_burst(int n)
{
    static char out[256], in[256];
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int echoed = 0;
    if (s != INVALID_SOCKET) {
        int tmo = 500;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        sockaddr_in to = host_addr(UDP_PORT);
        for (int i = 0; i < n; i++) {
            memset(out, i, sizeof(out));
            sendto(s, out, sizeof(out), 0, (sockaddr *)&to, sizeof(to));
            int r = recvfrom(s, in, sizeof(in), 0, NULL, NULL);
            if (r == (int)sizeof(out) && memcmp(in, out, sizeof(out)) == 0) echoed++;
        }
        closesocket(s);
    }
    logf("    udp burst echoed %d of %d\n", echoed, n);
    check(echoed >= n - 1, "UDP 50 sequential datagrams (<=1 loss)");
}

static void test_udp_oversize()
{
    static char out[1500];
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    bool ok = false;
    if (s != INVALID_SOCKET) {
        sockaddr_in to = host_addr(UDP_PORT);
        int r = sendto(s, out, 1472, 0, (sockaddr *)&to, sizeof(to));
        ok = r == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE;
        logf("    send 1472 -> %d err=%d\n", r, WSAGetLastError());
        closesocket(s);
    }
    check(ok, "oversize UDP send rejected with WSAEMSGSIZE");
}

static void test_tcp_bulk(unsigned total)
{
    static char buf[4096];
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = false;
    DWORD t0 = GetTickCount();
    unsigned sent = 0, rcv = 0, bad = 0;
    if (s != INVALID_SOCKET) {
        int tmo = 8000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
        sockaddr_in to = host_addr(TCP_PORT);
        if (connect(s, (sockaddr *)&to, sizeof(to)) == 0) {
            while (rcv < total) {
                if (sent < total) {
                    unsigned n = total - sent; if (n > sizeof(buf)) n = sizeof(buf);
                    for (unsigned i = 0; i < n; i++) buf[i] = (char)((sent + i) ^ ((sent + i) >> 8));
                    int r = send(s, buf, (int)n, 0); if (r <= 0) break; sent += (unsigned)r;
                }
                static char in[4096];
                int r = recv(s, in, sizeof(in), 0); if (r <= 0) break;
                for (int i = 0; i < r; i++) { unsigned o = rcv + i; if (in[i] != (char)(o ^ (o >> 8))) bad++; }
                rcv += (unsigned)r;
            }
            ok = sent == total && rcv == total && bad == 0;
            shutdown(s, SD_SEND);
        }
        closesocket(s);
    }
    DWORD ms = GetTickCount() - t0;
    logf("    bulk sent=%u rcv=%u bad=%u in %lu ms (%lu KB/s)\n", sent, rcv, bad, ms, ms ? (unsigned long)((rcv / 1024.0) * 1000.0 / ms) : 0);
    check(ok, "TCP 1 MB echo");
}

/* Inbound: we listen (TCP) and bind (UDP), tell the host, and the host pings us, connects to us and
 * sends us UDP, then reports what it saw on the control connection. */
static void test_inbound()
{
    SOCKET lt = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET ctl = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ready = lt != INVALID_SOCKET && us != INVALID_SOCKET && ctl != INVALID_SOCKET;
    sockaddr_in a; memset(&a, 0, sizeof(a)); a.sin_family = AF_INET;
    if (ready) {
        a.sin_port = htons(LISTEN_TCP_PORT); ready = bind(lt, (sockaddr *)&a, sizeof(a)) == 0 && listen(lt, 2) == 0;
        a.sin_port = htons(LISTEN_UDP_PORT); ready = ready && bind(us, (sockaddr *)&a, sizeof(a)) == 0;
        sockaddr_in to = host_addr(CTL_PORT);
        ready = ready && connect(ctl, (sockaddr *)&to, sizeof(to)) == 0 && send(ctl, "READY\n", 6, 0) == 6;
    }
    check(ready, "inbound: bind/listen + control connect");
    if (!ready) { if (lt != INVALID_SOCKET) closesocket(lt); if (us != INVALID_SOCKET) closesocket(us); if (ctl != INVALID_SOCKET) closesocket(ctl); return; }

    char res[128]; int rl = 0; res[0] = 0;
    SOCKET conn = INVALID_SOCKET;
    int tcp_echo = 0, udp_echo = 0;
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 40000 && rl == 0) {
        fd_set rd; FD_ZERO(&rd); FD_SET(lt, &rd); FD_SET(us, &rd); FD_SET(ctl, &rd);
        if (conn != INVALID_SOCKET) FD_SET(conn, &rd);
        timeval tv; tv.tv_sec = 0; tv.tv_usec = 200000;
        if (select(0, &rd, NULL, NULL, &tv) <= 0) continue;
        char b[2048];
        if (FD_ISSET(lt, &rd)) { SOCKET c = accept(lt, NULL, NULL); if (c != INVALID_SOCKET) conn = c; }
        if (conn != INVALID_SOCKET && FD_ISSET(conn, &rd)) {
            int r = recv(conn, b, sizeof(b), 0);
            if (r > 0 && send(conn, b, r, 0) == r) tcp_echo += r;
        }
        if (FD_ISSET(us, &rd)) {
            sockaddr_in f; int fl = sizeof(f);
            int r = recvfrom(us, b, sizeof(b), 0, (sockaddr *)&f, &fl);
            if (r > 0 && sendto(us, b, r, 0, (sockaddr *)&f, fl) == r) udp_echo += r;
        }
        if (FD_ISSET(ctl, &rd)) { rl = recv(ctl, res, sizeof(res) - 1, 0); if (rl > 0) res[rl] = 0; else rl = -1; }
    }
    logf("    inbound: tcp echoed %d bytes, udp echoed %d bytes, host says: %s", tcp_echo, udp_echo, rl > 0 ? res : "(nothing)\n");
    check(rl > 0 && strstr(res, "ping=1") != NULL, "inbound ICMP echo reply (host pings kit)");
    check(rl > 0 && strstr(res, "tcp=1") != NULL, "inbound TCP accept + echo (host connects to kit)");
    check(rl > 0 && strstr(res, "udp=1") != NULL, "inbound UDP recv + echo (host sends to kit)");
    if (conn != INVALID_SOCKET) closesocket(conn);
    closesocket(lt); closesocket(us); closesocket(ctl);
}

int main()
{
    CreateDirectoryA("E:\\rxdk-nettest", NULL);
    g_log = fopen("E:\\rxdk-nettest\\result.txt", "w");
    logf("== libxnet test, host %s ==\n", NETTEST_HOST);

    XNetStartupParams xnsp;
    memset(&xnsp, 0, sizeof(xnsp));
    xnsp.cfgSizeOfStruct = sizeof(xnsp);
    xnsp.cfgFlags = XNET_STARTUP_BYPASS_SECURITY;
    int rc = XNetStartup(&xnsp);
    check(rc == 0, "XNetStartup");
    WSADATA wsa;
    check(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");

    DWORD link = XNetGetEthernetLinkStatus();
    logf("  link status 0x%lx\n", link);
    check((link & XNET_ETHERNET_LINK_ACTIVE) != 0, "ethernet link active");

    XNADDR xna;
    DWORD st = XNET_GET_XNADDR_PENDING;
    for (int i = 0; i < 300 && st == XNET_GET_XNADDR_PENDING; i++) {
        st = XNetGetTitleXnAddr(&xna);
        if (st == XNET_GET_XNADDR_PENDING) Sleep(100);
    }
    char ipstr[20]; { BYTE *b = (BYTE *)&xna.ina; sprintf(ipstr, "%d.%d.%d.%d", b[0], b[1], b[2], b[3]); }
    logf("  xnaddr status 0x%lx ip %s\n", st, st != XNET_GET_XNADDR_PENDING ? ipstr : "-");
    check(st != XNET_GET_XNADDR_PENDING && (st & (XNET_GET_XNADDR_DHCP | XNET_GET_XNADDR_STATIC | XNET_GET_XNADDR_AUTO)), "address acquired");

    test_udp(32,   "UDP echo 32 bytes");
    test_udp(512,  "UDP echo 512 bytes");
    test_udp(1400, "UDP echo 1400 bytes");
    test_tcp(100,    "TCP echo 100 bytes");
    test_tcp(65536,  "TCP echo 64 KB");

    logf("-- extended --\n");
    test_names();
    test_nonblocking();
    test_udp_oversize();
    test_udp_burst(50);
    test_connect_cycles(20);
    test_concurrent(8);
    test_tcp_bulk(1024 * 1024);
    test_dns();
    test_inbound();

    XNetCleanup();
    logf("== done: %d passed, %d failed ==\n", g_pass, g_fail);
    if (g_log) fclose(g_log);
    for (;;) Sleep(1000);
}
