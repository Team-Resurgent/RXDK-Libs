#!/usr/bin/env python3
"""Host-side peer for tests/NetTest (extended): echo servers plus the inbound-test driver.
UDP echo 9000, TCP echo 9001, control 9002. When the kit sends READY on the control port this
pings the kit, connects to its TCP listener (9100), sends UDP to 9101, then reports the result."""
import socket, threading, subprocess, platform, os

def udp():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("0.0.0.0", 9000))
    while True:
        d, a = s.recvfrom(2048); s.sendto(d, a)

def handle(c):
    try:
        while True:
            d = c.recv(4096)
            if not d: break
            c.sendall(d)
    except OSError: pass
    finally: c.close()

def tcp():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", 9001)); s.listen(16)
    while True:
        c, _ = s.accept(); threading.Thread(target=handle, args=(c,), daemon=True).start()

def inbound(c, kit):
    ping = tcpok = udpok = 0
    flag = "-n" if platform.system() == "Windows" else "-c"
    ping = int(subprocess.run(["ping", flag, "4", "-w", "1000", kit], capture_output=True).returncode == 0)
    try:
        t = socket.create_connection((kit, 9100), timeout=5); t.settimeout(5)
        data = bytes(range(256)) * 8; t.sendall(data); got = b""
        while len(got) < len(data):
            r = t.recv(4096)
            if not r: break
            got += r
        tcpok = int(got == data); t.close()
    except OSError as e: print("tcp:", e)
    try:
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.settimeout(3)
        m = b"hello-kit" * 20; u.sendto(m, (kit, 9101)); udpok = int(u.recvfrom(2048)[0] == m)
    except OSError as e: print("udp:", e)
    line = "RESULT ping=%d tcp=%d udp=%d\n" % (ping, tcpok, udpok)
    print(kit, line, flush=True); c.sendall(line.encode())

def control():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", 9002)); s.listen(2)
    while True:
        c, a = s.accept()
        if c.recv(16).startswith(b"READY"): inbound(c, a[0])
        c.close()

threading.Thread(target=udp, daemon=True).start()
threading.Thread(target=tcp, daemon=True).start()
control()
