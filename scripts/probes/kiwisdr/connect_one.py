"""One short SND session against one KiwiSDR on the app path /<ts>/SND (never the web page's /kiwi/<ts>/SND).
Usage: python connect_one.py <scheme http|https> <host> <port> [seconds]"""
import base64, http.client, json, os, socket, ssl, struct, sys, time

from kiwi_guard import require_allowed

sys.stdout.reconfigure(encoding="utf-8")
scheme, host, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
require_allowed(host)
secs = float(sys.argv[4]) if len(sys.argv) > 4 else 6.0
tls = scheme == "https"
UA = "sdriak-test"


def ver():
    c = (http.client.HTTPSConnection(host, port, timeout=8, context=ssl.create_default_context()) if tls
         else http.client.HTTPConnection(host, port, timeout=8))
    try:
        c.request("GET", "/VER", headers={"User-Agent": UA})
        r = c.getresponse()
        if r.status != 200:
            raise ValueError(f"/VER returned HTTP {r.status}")
        return json.loads(r.read(4096))["ts"]
    finally:
        c.close()


def ws_open(path):
    s = socket.create_connection((host, port), 8)
    if tls:
        s = ssl.create_default_context().wrap_socket(s, server_hostname=host)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nUser-Agent: {UA}\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = s.recv(4096)
        if not d:
            raise EOFError("closed in handshake")
        buf += d
    hdr, rest = buf.split(b"\r\n\r\n", 1)
    return s, hdr.split(b"\r\n")[0].decode(), rest


def send(s, payload, opcode=1):
    p = payload.encode() if isinstance(payload, str) else payload
    m = os.urandom(4)
    s.sendall(bytes([0x80 | opcode, 0x80 | len(p)]) + m + bytes(b ^ m[i % 4] for i, b in enumerate(p)))


class Reader:
    def __init__(self, s, rest):
        self.s, self.buf = s, rest

    def n(self, k, deadline):
        while len(self.buf) < k:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("capture ended")
            self.s.settimeout(remaining)
            d = self.s.recv(65536)
            if not d:
                raise EOFError("socket closed")
            self.buf += d
        r, self.buf = self.buf[:k], self.buf[k:]
        return r

    def frame(self, deadline):
        msg = b""
        while True:
            b0, b1 = self.n(2, deadline)
            k = b1 & 0x7F
            if k == 126:
                k = struct.unpack(">H", self.n(2, deadline))[0]
            elif k == 127:
                k = struct.unpack(">Q", self.n(8, deadline))[0]
            if len(msg) + k > 1024 * 1024:
                raise ValueError("WebSocket message is too large")
            d = self.n(k, deadline)
            op = b0 & 0x0F
            if op == 8:
                raise EOFError("ws close")
            if op == 9:
                send(self.s, d, opcode=10)
                continue
            if op == 10:
                continue
            msg += d
            if b0 & 0x80:
                return msg


res = {"target": f"{scheme}://{host}:{port}"}
allmsg = []
s = None
try:
    ts = ver()
    s, status, rest = ws_open(f"/{ts}/SND")
    res["handshake"] = status
    if " 101 " in status:
        rd = Reader(s, rest)
        for c in ["SET auth t=kiwi p=#", "SET AR OK in=12000 out=48000", f"SERVER DE CLIENT {UA} SND",
                  f"SET ident_user={UA}", "SET compression=0",
                  "SET agc=1 hang=0 thresh=-100 slope=6 decay=1000 manGain=50",
                  "SET mod=iq low_cut=-5900 high_cut=5900 freq=7100.000"]:
            send(s, c)
        deadline = time.monotonic() + secs
        pk, iq_packets, flags, keys, sizes = 0, 0, {}, {}, set()
        while time.monotonic() < deadline:
            try:
                m = rd.frame(deadline)
            except (TimeoutError, EOFError):
                break
            if m[:3] == b"SND" and len(m) >= 10:
                pk += 1
                flags[hex(m[3])] = flags.get(hex(m[3]), 0) + 1
                sizes.add(len(m))
                if len(m) >= 24 and m[3] & 0x08 and not m[3] & 0x10:
                    iq_packets += 1
            elif m[:3] == b"MSG":
                allmsg.append(m[4:200].decode(errors="replace"))
                for kv in m[4:].decode(errors="replace").split(" "):
                    k, _, v = kv.partition("=")
                    if k in ("too_busy", "badp", "redirect", "down", "audio_rate", "sample_rate", "monitor", "camp"):
                        keys[k] = v[:60]
        res.update({"snd_packets": pk, "iq_packets": iq_packets, "flags": flags, "sizes": sorted(sizes), "msgs": keys})
        try:
            s.settimeout(1)
            send(s, b"\x03\xe8", opcode=8)
        except OSError:
            pass
except Exception as e:
    res["error"] = f"{type(e).__name__}: {e}"
    res["msgs_before_error"] = [x for x in allmsg if not x.startswith(("load_", "cfg_", "extint"))][:25]
finally:
    if s is not None:
        s.close()
print(json.dumps(res, ensure_ascii=False))
