#!/usr/bin/env python3
"""LanShare 功能测试。用法：python3 scripts/test_lanshare.py ./build/server
会在临时目录里启动三个服务器实例（无口令 / 有口令 / 上传上限 1MB），逐项测试后关掉。只用标准库。"""
import hashlib, json, os, re, shutil, socket, subprocess, sys, tempfile, time, urllib.parse

SERVER = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/server")
RES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "resources")
passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  PASS {name}")
    else:
        failed += 1
        print(f"  FAIL {name} {detail}")


class Server:
    def __init__(self, port, *extra):
        self.port = port
        self.dir = tempfile.mkdtemp(prefix="lanshare-")
        self.storage = os.path.join(self.dir, "shared")
        self.proc = subprocess.Popen([SERVER, "--host", "127.0.0.1", "--port", str(port), "--threads", "4",
                                      "--resources", RES, "--storage", self.storage,
                                      "--error-log", os.path.join(self.dir, "error.log"), *extra],
                                     stdout=subprocess.DEVNULL, stderr=open(os.path.join(self.dir, "stderr.log"), "w"))
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("server did not start")

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        # sanitizer 构建（ASan/UBSan/TSan）的报告打在 stderr 里：有任何一条都算失败
        with open(os.path.join(self.dir, "stderr.log"), errors="replace") as f:
            err = f.read()
        bad = re.findall(r"(ERROR: AddressSanitizer[^\n]*|WARNING: ThreadSanitizer[^\n]*|runtime error[^\n]*|ERROR: LeakSanitizer[^\n]*)", err)
        check(f"实例 :{self.port} 无 sanitizer 报告", not bad, "\n      " + "\n      ".join(bad[:5]))
        if bad:
            keep = f"/tmp/lanshare-stderr-{self.port}.log"
            shutil.copy(os.path.join(self.dir, "stderr.log"), keep)
            print(f"      完整报告：{keep}")
        shutil.rmtree(self.dir, ignore_errors=True)

    def rss_kb(self):
        with open(f"/proc/{self.proc.pid}/status") as f:
            return int(re.search(r"VmRSS:\s+(\d+)", f.read()).group(1))


def raw(port, data, read_secs=1.0, shutdown=False):
    """发原始字节，收 read_secs 秒内的所有响应"""
    s = socket.create_connection(("127.0.0.1", port), timeout=3)
    s.sendall(data)
    if shutdown:
        s.shutdown(socket.SHUT_WR)
    s.settimeout(0.2)
    buf, end = b"", time.time() + read_secs
    while time.time() < end:
        try:
            d = s.recv(1 << 16)
            if not d:
                break
            buf += d
        except socket.timeout:
            pass
    s.close()
    return buf


def request(port, method, path, body=b"", headers=None, sock=None):
    """在一条（可复用的）连接上发一个请求，按 Content-Length 读完整响应。返回 (status, headers, body, sock)"""
    s = sock or socket.create_connection(("127.0.0.1", port), timeout=10)
    h = {"Host": "t"}
    h.update(headers or {})
    if body or method in ("POST", "PUT"):
        h["Content-Length"] = str(len(body))
    head = f"{method} {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in h.items()) + "\r\n"
    s.sendall(head.encode() + body)
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = s.recv(1 << 16)
        if not d:
            break
        buf += d
    hdr, _, rest = buf.partition(b"\r\n\r\n")
    lines = hdr.decode("latin-1").split("\r\n")
    status = int(lines[0].split()[1])
    hs = {}
    for l in lines[1:]:
        k, _, v = l.partition(":")
        hs[k.strip().lower()] = v.strip()
    n = int(hs.get("content-length", "0")) if status != 304 and method != "HEAD" else 0
    while len(rest) < n:
        d = s.recv(1 << 20)
        if not d:
            break
        rest += d
    return status, hs, rest, s


def upload(port, name, data, headers=None):
    st, hs, body, s = request(port, "POST", "/api/upload?name=" + urllib.parse.quote(name), data, headers)
    s.close()
    return st, (json.loads(body) if body.strip().startswith(b"{") else {})


def main():
    print("== 无口令实例")
    srv = Server(18901)
    p = srv.port
    try:
        st, hs, body, s = request(p, "GET", "/")
        check("首页 200 且是 HTML", st == 200 and b"LanShare" in body)
        st2, _, _, s = request(p, "GET", "/", headers={"If-None-Match": hs.get("etag", "")}, sock=s)
        check("首页带 If-None-Match -> 304", st2 == 304)
        s.close()

        data = bytes(range(256)) * 40
        st, j = upload(p, "a.bin", data)
        check("上传 201", st == 201 and j.get("name") == "a.bin", f"{st} {j}")
        st, _, body, s = request(p, "GET", "/d/a.bin")
        check("下载内容一致", st == 200 and body == data)
        st, hs, body, s = request(p, "GET", "/d/a.bin", headers={"Range": "bytes=10-19"}, sock=s)
        check("Range 中间一段 -> 206", st == 206 and body == data[10:20] and hs.get("content-range") == f"bytes 10-19/{len(data)}")
        st, hs, body, s = request(p, "GET", "/d/a.bin", headers={"Range": "bytes=-5"}, sock=s)
        check("Range 最后 5 字节", st == 206 and body == data[-5:])
        st, hs, body, s = request(p, "GET", "/d/a.bin", headers={"Range": f"bytes={len(data)}-"}, sock=s)
        check("Range 越界 -> 416", st == 416 and hs.get("content-range") == f"bytes */{len(data)}")
        etag = hs.get("etag")
        st, hs, body, s = request(p, "GET", "/d/a.bin", headers={"Range": "bytes=0-0", "If-Range": "W/\"old\""}, sock=s)
        check("If-Range 不匹配 -> 返回整个文件", st == 200 and body == data)
        st, hs, body, s = request(p, "HEAD", "/d/a.bin", sock=s)
        check("HEAD 只有头", st == 200 and hs.get("content-length") == str(len(data)) and body == b"")
        s.close()

        st, j = upload(p, "a.bin", b"second")
        check("重名自动改名 a (1).bin", st == 201 and j.get("name") == "a (1).bin", str(j))
        st, j = upload(p, "中文 文件名.txt", "你好".encode())
        check("中文文件名上传", st == 201 and j.get("name") == "中文 文件名.txt", str(j))
        st, hs, body, s = request(p, "GET", "/d/" + urllib.parse.quote("中文 文件名.txt"))
        check("中文文件名下载 + filename*", st == 200 and body == "你好".encode() and "filename*=UTF-8''" in hs.get("content-disposition", ""))
        s.close()
        st, j = upload(p, "../../etc/passwd", b"x")
        check("上传名带 ../ 只保留最后一段", st == 201 and j.get("name") == "passwd" and os.path.exists(os.path.join(srv.storage, "passwd")))
        st, _, _, s = request(p, "GET", "/d/..%2F..%2Fetc%2Fhostname")
        check("下载路径穿越被拒", st in (403, 404))
        s.close()
        r = raw(p, b"GET /../../etc/passwd HTTP/1.1\r\nHost: t\r\n\r\n")
        check("静态路径 /../ 穿越 -> 403", r.startswith(b"HTTP/1.1 403"))

        st, _, body, s = request(p, "GET", "/api/files")
        names = [f["name"] for f in json.loads(body)["files"]]
        check("列表包含上传的文件", {"a.bin", "a (1).bin", "中文 文件名.txt", "passwd"} <= set(names), str(names))
        st, _, _, s = request(p, "DELETE", "/api/files/passwd", sock=s)
        st2, _, _, s = request(p, "GET", "/d/passwd", sock=s)
        check("删除后 404", st == 200 and st2 == 404)
        s.close()

        r = raw(p, b"POST /api/upload?name=c.txt HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n")
        check("分块上传 -> 411", r.startswith(b"HTTP/1.1 411"))
        r = raw(p, b"GET / HTTP/1.1\r\nHost: t\r\nX-Big: " + b"a" * 20000 + b"\r\n\r\n")
        check("请求头 >16KB -> 431", r.startswith(b"HTTP/1.1 431"))
        r = raw(p, b"a" * 40000)
        check("不带换行的 40KB 垃圾数据 -> 431 并断开", r.startswith(b"HTTP/1.1 431"))
        r = raw(p, b"GET /healthz HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n", shutdown=True)
        check("发完请求立即半关闭也能收到响应", r.startswith(b"HTTP/1.1 200"))
        r = raw(p, b"GET /healthz HTTP/1.1\r\nHost: t\r\n\r\nGET /healthz HTTP/1.1\r\nHost: t\r\n\r\n")
        check("pipeline 两个请求两个响应", r.count(b"HTTP/1.1 200") == 2)
        r = raw(p, b"GET /healthz HTTP/1.1\r\nhOsT: t\r\nCONNECTION: Close\r\n\r\n")
        check("头部名不区分大小写（Connection: Close）", b"Connection: close" in r)
        r = raw(p, b"PUT /x HTTP/1.1\r\nHost: t\r\n\r\n")
        check("不支持的方法 -> 405 + Allow", r.startswith(b"HTTP/1.1 405") and b"Allow:" in r)

        # 上传到一半断开：不能留下临时文件，也不能出现在列表里
        s = socket.create_connection(("127.0.0.1", p))
        s.sendall(b"POST /api/upload?name=half.bin HTTP/1.1\r\nHost: t\r\nContent-Length: 1000000\r\n\r\n" + b"x" * 300000)
        time.sleep(0.3)
        s.close()
        time.sleep(0.3)
        leftovers = [n for n in os.listdir(srv.storage) if n.startswith(".upload-") or n == "half.bin"]
        check("上传中途断开不留残片", leftovers == [], str(leftovers))

        # 同一长连接连续请求的延迟（原版 40ms 卡顿的回归测试：这里走的是 sendfile 路径）
        big = os.urandom(600 * 1024)
        upload(p, "big600k.bin", big)
        s, ts = None, []
        for _ in range(6):
            t = time.time()
            st, _, body, s = request(p, "GET", "/d/big600k.bin", sock=s)
            ts.append((time.time() - t) * 1000)
        s.close()
        check("长连接连续下载无 40ms 卡顿（后 5 次都 <20ms）", max(ts[1:]) < 20, str([round(x, 1) for x in ts]))

        # 大文件流式上传：内存不应随文件大小增长
        size_mb = int(os.environ.get("BIG_MB", "512"))
        rss0 = srv.rss_kb()
        s = socket.create_connection(("127.0.0.1", p), timeout=60)
        s.sendall(f"POST /api/upload?name=huge.bin HTTP/1.1\r\nHost: t\r\nContent-Length: {size_mb << 20}\r\n\r\n".encode())
        chunk = os.urandom(1 << 20)
        h = hashlib.sha256()
        peak = 0
        for i in range(size_mb):
            s.sendall(chunk)
            h.update(chunk)
            if i % 64 == 0:
                peak = max(peak, srv.rss_kb())
        resp = s.recv(4096)
        s.close()
        check(f"{size_mb}MB 流式上传成功", resp.startswith(b"HTTP/1.1 201"))
        check("上传期间内存增长 < 64MB", peak - rss0 < 64 * 1024, f"rss0={rss0}KB peak={peak}KB")
        st, hs, _, s = request(p, "HEAD", "/d/huge.bin")
        s.close()
        dl = hashlib.sha256()
        s = socket.create_connection(("127.0.0.1", p), timeout=60)
        s.sendall(b"GET /d/huge.bin HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n")
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += s.recv(1 << 16)
        _, _, rest = buf.partition(b"\r\n\r\n")
        dl.update(rest)
        while True:
            d = s.recv(1 << 20)
            if not d:
                break
            dl.update(d)
        s.close()
        check("下载回来的大文件 sha256 一致", dl.hexdigest() == h.hexdigest())
    finally:
        srv.stop()

    print("== 口令实例")
    srv = Server(18902, "--token", "s3cret")
    p = srv.port
    try:
        st, _, body, s = request(p, "GET", "/api/files")
        check("没带口令 -> 401", st == 401)
        st, _, body, s = request(p, "GET", "/api/info", sock=s)
        check("/api/info 报告需要口令", json.loads(body)["needToken"] is True)
        s.close()
        st, j = upload(p, "t.txt", b"hi")
        check("没带口令不能上传", st == 401)
        st, j = upload(p, "t.txt", b"hi", {"X-Token": "s3cret"})
        check("X-Token 正确可以上传", st == 201)
        st, _, body, s = request(p, "GET", "/d/t.txt", headers={"Cookie": "a=1; lanshare_token=s3cret"})
        check("Cookie 口令可以下载", st == 200 and body == b"hi")
        st, _, _, s = request(p, "GET", "/d/t.txt", headers={"Cookie": "lanshare_token=s3cretX"}, sock=s)
        check("口令前缀不能冒充", st == 401)
        s.close()
        st, _, body, s = request(p, "GET", "/")
        check("首页本身不需要口令", st == 200)
        s.close()
    finally:
        srv.stop()

    print("== 上传上限 1MB 实例")
    srv = Server(18903, "--max-upload-mb", "1")
    p = srv.port
    try:
        st, _ = upload(p, "small.bin", b"x" * 1000)
        check("小文件可以上传", st == 201)
        s = socket.create_connection(("127.0.0.1", p))
        s.sendall(b"POST /api/upload?name=big.bin HTTP/1.1\r\nHost: t\r\nContent-Length: 2000000\r\n\r\n")
        r = s.recv(4096)
        s.close()
        check("超过上限 -> 413（不等请求体就拒绝）", r.startswith(b"HTTP/1.1 413"))
        r = raw(p, b"POST /api/upload?name=x HTTP/1.1\r\nHost: t\r\nContent-Length: 2000000\r\nExpect: 100-continue\r\n\r\n")
        check("Expect: 100-continue 超限直接 413，不发 100", r.startswith(b"HTTP/1.1 413"))
        r = raw(p, b"POST /api/upload?name=ok.txt HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\n", 0.3)
        check("Expect: 100-continue 正常先回 100", r.startswith(b"HTTP/1.1 100 Continue"))
    finally:
        srv.stop()

    print(f"\n通过 {passed}，失败 {failed}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
