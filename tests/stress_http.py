#!/usr/bin/env python3
"""Expanded stress / correctness suite for HighPerfWebServer_Plus.

Usage: python3 tests/stress_http.py ./bin/server_release
Starts the given server binary on a private port and exercises pipelining,
concurrent keep-alive clients, slow readers (partial writes), HEAD, MIME types,
connection churn and abrupt disconnects. Uses only the Python standard library.
Exit status is non-zero if any check fails.
"""
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

SERVER = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/server")
ROOT = os.environ.get("HPWS_ROOT", os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PORT = int(os.environ.get("STRESS_PORT", "18950"))
passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  PASS {name}")
    else:
        failed += 1
        print(f"  FAIL {name} {detail}")


def parse_responses(buf):
    """Split a byte stream of HTTP/1.1 responses into (status, headers, body) tuples."""
    out = []
    i = 0
    while True:
        j = buf.find(b"\r\n\r\n", i)
        if j < 0:
            break
        head = buf[i:j].decode("latin-1")
        lines = head.split("\r\n")
        try:
            status = int(lines[0].split()[1])
        except (IndexError, ValueError):
            break
        hs = {}
        for l in lines[1:]:
            k, _, v = l.partition(":")
            hs[k.strip().lower()] = v.strip()
        n = int(hs.get("content-length", "0"))
        start = j + 4
        if len(buf) < start + n:
            break
        out.append((status, hs, buf[start:start + n]))
        i = start + n
    return out, buf[i:]


def recv_until(sock, pred, timeout=10.0):
    buf = b""
    end = time.time() + timeout
    sock.settimeout(1.0)
    while time.time() < end:
        if pred(buf):
            return buf
        try:
            d = sock.recv(1 << 16)
        except socket.timeout:
            continue
        if not d:
            break
        buf += d
    return buf


def connect():
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return s


def main():
    tmp = tempfile.mkdtemp(prefix="hpws-stress-")
    res = os.path.join(tmp, "res")
    os.makedirs(res)
    index = open(os.path.join(ROOT, "resources", "index.html"), "rb").read()
    open(os.path.join(res, "index.html"), "wb").write(index)
    open(os.path.join(res, "style.css"), "wb").write(b"body{color:red}\n")
    open(os.path.join(res, "app.js"), "wb").write(b"console.log(1)\n")
    open(os.path.join(res, "data.bin"), "wb").write(bytes(range(256)) * 16)
    errlog = os.path.join(tmp, "stderr.log")
    proc = subprocess.Popen(
        [SERVER, "--host", "127.0.0.1", "--port", str(PORT), "--threads", "4",
         "--resources", res, "--storage", os.path.join(tmp, "storage"),
         "--error-log", os.path.join(tmp, "error.log"), "--idle-timeout-ms", "15000"],
        stdout=subprocess.DEVNULL, stderr=open(errlog, "w"))
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", PORT), timeout=0.2).close()
            break
        except OSError:
            time.sleep(0.1)
    else:
        print("server did not start")
        return 1

    try:
        # 1. Deep pipelining on one connection: mixed static + dynamic, order preserved.
        depth = 64
        reqs = []
        expect = []
        for i in range(depth):
            if i % 3 == 0:
                reqs.append(b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
                expect.append((200, b"ok\n"))
            elif i % 3 == 1:
                reqs.append(b"GET / HTTP/1.1\r\nHost: t\r\n\r\n")
                expect.append((200, index))
            else:
                reqs.append(b"GET /style.css HTTP/1.1\r\nHost: t\r\n\r\n")
                expect.append((200, b"body{color:red}\n"))
        s = connect()
        s.sendall(b"".join(reqs))
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= depth, timeout=15)
        rs, rest = parse_responses(buf)
        ok = len(rs) == depth and rest == b"" and all(
            rs[i][0] == expect[i][0] and rs[i][2] == expect[i][1] for i in range(min(len(rs), depth)))
        check(f"pipeline depth {depth}: {depth} ordered responses", ok, f"got {len(rs)} rest={len(rest)}")
        # connection still usable afterwards
        s.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
        rs, _ = parse_responses(buf)
        check("connection reusable after deep pipeline", len(rs) == 1 and rs[0][2] == b"ok\n")
        s.close()

        # 2. Pipeline ending with Connection: close -> all responses then close.
        s = connect()
        s.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\nGET / HTTP/1.1\r\nHost: t\r\n\r\n"
                  b"GET /app.js HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n"
                  b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
        buf = recv_until(s, lambda b: False, timeout=3)
        rs, rest = parse_responses(buf)
        check("pipeline with close: exactly 3 responses then EOF",
              len(rs) == 3 and rest == b"" and rs[2][2] == b"console.log(1)\n"
              and rs[2][1].get("connection") == "close", f"got {len(rs)}")
        s.close()

        # 3. Byte-at-a-time request delivery (partial reads).
        s = connect()
        req = b"GET /app.js HTTP/1.1\r\nHost: t\r\nX-Pad: abcdef\r\n\r\n"
        for b in req:
            s.sendall(bytes([b]))
            time.sleep(0.001)
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
        rs, _ = parse_responses(buf)
        check("byte-by-byte request parsed", len(rs) == 1 and rs[0][2] == b"console.log(1)\n")
        s.close()

        # 4. MIME types for files loaded on demand (not warmed up).
        for path, mime in (("/", "text/html; charset=utf-8"), ("/style.css", "text/css; charset=utf-8"),
                           ("/app.js", "application/javascript; charset=utf-8"),
                           ("/data.bin", "application/octet-stream")):
            s = connect()
            s.sendall(f"GET {path} HTTP/1.1\r\nHost: t\r\n\r\n".encode())
            buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
            rs, _ = parse_responses(buf)
            got = rs[0][1].get("content-type") if rs else None
            check(f"Content-Type of {path} is {mime}", got == mime, f"got {got}")
            s.close()

        # 5. HEAD on static files: headers only, Content-Length preserved, next response intact.
        s = connect()
        s.sendall(b"HEAD / HTTP/1.1\r\nHost: t\r\n\r\n")
        buf = recv_until(s, lambda b: b"\r\n\r\n" in b)
        head, _, body = buf.partition(b"\r\n\r\n")
        time.sleep(0.2)
        s.settimeout(0.3)
        try:
            body += s.recv(1 << 16)
        except socket.timeout:
            pass
        check("HEAD / returns no body", head.startswith(b"HTTP/1.1 200") and body == b""
              and f"Content-Length: {len(index)}".encode() in head, repr(body[:40]))
        s.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
        rs, _ = parse_responses(buf)
        check("GET after HEAD on same connection", len(rs) == 1 and rs[0][2] == b"ok\n", f"got {len(rs)}")
        s.close()

        # 6. Slow reader: small receive buffer forces partial writes of the static body.
        s = connect()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        s.sendall(b"GET / HTTP/1.1\r\nHost: t\r\n\r\n")
        time.sleep(0.5)  # let the server hit EAGAIN / arm EPOLLOUT
        # Meanwhile other requests on other connections may evict thread-local cache slots.
        for _ in range(20):
            c = connect()
            c.sendall(b"GET /style.css HTTP/1.1\r\nHost: t\r\n\r\nGET /app.js HTTP/1.1\r\nHost: t\r\n\r\n")
            recv_until(c, lambda b: len(parse_responses(b)[0]) >= 2)
            c.close()
        chunks = []
        s.settimeout(5)
        got = b""
        while True:
            try:
                d = s.recv(1024)
            except socket.timeout:
                break
            if not d:
                break
            got += d
            rs, _ = parse_responses(got)
            if rs:
                break
            time.sleep(0.002)
        rs, _ = parse_responses(got)
        check("slow reader receives complete static body", len(rs) == 1 and rs[0][2] == index,
              f"responses={len(rs)} bytes={len(got)}")
        s.close()

        # 7. Concurrent keep-alive clients.
        errors = []
        counts = []

        def worker(n, path, body, loops):
            try:
                c = connect()
                done = 0
                for _ in range(loops):
                    c.sendall(f"GET {path} HTTP/1.1\r\nHost: t\r\n\r\n".encode())
                    b = recv_until(c, lambda b: len(parse_responses(b)[0]) >= 1, timeout=10)
                    rs, rest = parse_responses(b)
                    if len(rs) != 1 or rest or rs[0][0] != 200 or rs[0][2] != body:
                        errors.append(f"worker {n}: bad response {len(rs)}")
                        break
                    done += 1
                counts.append(done)
                c.close()
            except Exception as e:  # noqa
                errors.append(f"worker {n}: {e}")

        threads = []
        for i in range(64):
            path, body = (("/", index) if i % 2 == 0 else ("/healthz", b"ok\n"))
            threads.append(threading.Thread(target=worker, args=(i, path, body, 200)))
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check("64 concurrent keep-alive clients x 200 requests", not errors and sum(counts) == 64 * 200,
              "; ".join(errors[:3]) + f" total={sum(counts)}")

        # 8. Connection churn: many short-lived connections.
        bad = 0
        for _ in range(1000):
            c = connect()
            c.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n")
            b = recv_until(c, lambda b: False, timeout=2)
            rs, _ = parse_responses(b)
            if len(rs) != 1 or rs[0][2] != b"ok\n":
                bad += 1
            c.close()
        check("1000 short-lived connections", bad == 0, f"bad={bad}")

        # 9. Abrupt disconnects (RST) while responses are in flight.
        for _ in range(200):
            c = connect()
            c.sendall(b"GET / HTTP/1.1\r\nHost: t\r\n\r\nGET / HTTP/1.1\r\nHost: t\r\n\r\n")
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\x00\x00\x00\x00\x00\x00\x00")
            c.close()
        s = connect()
        s.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
        rs, _ = parse_responses(buf)
        check("server healthy after 200 abortive closes", len(rs) == 1 and rs[0][2] == b"ok\n")
        s.close()

        # 10. Large request headers just under the limit, then a normal request.
        s = connect()
        s.sendall(b"GET /healthz HTTP/1.1\r\nHost: t\r\nX-Big: " + b"a" * 8000 + b"\r\n\r\n")
        buf = recv_until(s, lambda b: len(parse_responses(b)[0]) >= 1)
        rs, _ = parse_responses(buf)
        check("8KB header accepted", len(rs) == 1 and rs[0][0] == 200)
        s.close()
    finally:
        proc.terminate()
        try:
            proc.wait(10)
        except subprocess.TimeoutExpired:
            proc.kill()
        err = open(errlog, errors="replace").read()
        bad = [l for l in err.splitlines() if ("AddressSanitizer" in l or "ThreadSanitizer" in l
                                               or "runtime error" in l or "LeakSanitizer" in l)]
        check("no sanitizer reports", not bad, "\n".join(bad[:5]))
        if proc.returncode not in (0, -15, 143, None):
            print(f"  note: server exit code {proc.returncode}")

    print(f"\nstress: passed {passed}, failed {failed}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
