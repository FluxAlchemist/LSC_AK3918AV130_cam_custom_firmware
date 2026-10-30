"""Pulls webd's live view (WebSocket /api/live: fragmented MP4 + mic audio) and checks it.
    python -I tools/webd_live_test.py http://192.168.50.4 PASSWORD [SECS] [OUT.mp4] [--talk] [--talk-busy]
    python -I tools/webd_live_test.py https://192.168.50.4 PASSWORD ...   (wss; certificate not checked)
Checks: handshake, codec message, init segment boxes, one moof+mdat per frame at
~15 fps, first fragment a sync sample, decode times increasing, a cross-origin
upgrade refused, mic audio ("AUD1" messages) at ~31 periods/s with no gaps.
--talk: after 2 s, plays a soft chime (amplitude 0.25) through the camera's
speaker: expects {"talk":"on"}, then {"talk":"off"} after a stop message.
--talk-busy: while talking, a second viewer's talk must get {"talk":"busy"}.
--rtsp=rtsp://HOST:PORT/ [--rtsp-user=U --rtsp-pw=P]: one talker between the web and
RTSP: web talk holds the speaker -> RTSP backchannel SETUP gets 503; an RTSP
backchannel holds it -> web talk gets busy; free again once it's gone. Sends
only silence.
OUT.mp4 (init + fragments) plays in VLC/ffplay."""
import base64, hashlib, http.client, json, math, os, re, socket, ssl, struct, sys, threading, time
from urllib.parse import urlencode, urlparse

args = [a for a in sys.argv[1:] if not a.startswith("--")]
flags = {a for a in sys.argv[1:] if a.startswith("--")}
base, pw = args[0], args[1]
secs = float(args[2]) if len(args) > 2 else 10
out = args[3] if len(args) > 3 else None
talk = "--talk" in flags or "--talk-busy" in flags
u = urlparse(base)
tls = u.scheme == "https"
host, port = u.hostname, u.port or (443 if tls else 80)
ctx = ssl._create_unverified_context() if tls else None
results = []


def check(name, cond, detail=""):
    results.append(bool(cond))
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))


c = (http.client.HTTPSConnection(host, port, timeout=10, context=ctx) if tls
     else http.client.HTTPConnection(host, port, timeout=10))
c.request("POST", "/api/login", urlencode({"password": pw}),
          {"X-Webd": "1", "Content-Type": "application/x-www-form-urlencoded"})
r = c.getresponse(); r.read()
cookie = re.search(r"webd=([0-9a-f]{32})", r.getheader("Set-Cookie") or "").group(1)
hosthdr = f"{host}:{port}" if u.port else host


class WS:
    def __init__(self, origin):
        s = socket.create_connection((host, port), timeout=10)
        if tls:
            s = ctx.wrap_socket(s, server_hostname=host)
        self.s, self.lock = s, threading.Lock()
        key = base64.b64encode(os.urandom(16)).decode()
        s.sendall((f"GET /api/live HTTP/1.1\r\nHost: {hosthdr}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nOrigin: {origin}\r\n"
                   f"Cookie: webd={cookie}\r\n\r\n").encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = s.recv(4096)
            if not d:
                break
            buf += d
        head, self.buf = buf.split(b"\r\n\r\n", 1) if b"\r\n\r\n" in buf else (buf, b"")
        self.head = head.decode(errors="replace")
        self.want = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()

    def recv(self):
        while True:
            b = self.buf
            if len(b) >= 2:
                op, ln, hl = b[0] & 0x0f, b[1] & 0x7f, 2
                if ln == 126:
                    ln, hl = (struct.unpack(">H", b[2:4])[0], 4) if len(b) >= 4 else (None, 0)
                elif ln == 127:
                    ln, hl = (struct.unpack(">Q", b[2:10])[0], 10) if len(b) >= 10 else (None, 0)
                if ln is not None and len(b) >= hl + ln:
                    self.buf = b[hl + ln:]
                    return op, b[hl:hl + ln]
            d = self.s.recv(65536)
            if not d:
                return None, b""
            self.buf += d

    def send(self, op, payload):          # client frames are masked (RFC 6455 5.3)
        mask = os.urandom(4)
        n = len(payload)
        h = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n))
        body = bytes(p ^ mask[i & 3] for i, p in enumerate(payload))
        with self.lock:
            self.s.sendall(h + mask + body)

    def close(self):
        try:
            self.send(8, b"")
        except OSError:
            pass
        self.s.close()


def boxes(b):
    i, res = 0, []
    while i + 8 <= len(b):
        sz, t = struct.unpack(">I4s", b[i:i + 8])
        res.append((t.decode(errors="replace"), b[i + 8:i + sz]))
        i += sz
    return res


def ulaw(x):
    sign = 0
    if x < 0:
        sign, x = 0x80, -x
    x = min(x, 32635) + 0x84
    e = 7
    while e > 0 and not x & (0x4000 >> (7 - e)):
        e -= 1
    return ~(sign | e << 4 | (x >> (e + 3) & 15)) & 255


def chime():
    """Soft two-note chime, peak amplitude 0.25 of full scale, 8 kHz u-law."""
    out = bytearray()
    for f, start in ((660, 0.0), (880, 0.35)):
        for i in range(int(0.6 * 8000)):
            t = i / 8000
            env = math.exp(-5 * t) * min(1, t / 0.01)
            out.append(ulaw(int(0.25 * 32767 * env * math.sin(2 * math.pi * f * t))))
    return bytes(out)


ws = WS("http://evil.example")
check("cross-origin upgrade refused", " 403 " in ws.head.split("\r\n")[0], ws.head.split("\r\n")[0])
ws.s.close()

ws = WS(f"{u.scheme}://{hosthdr}")
check("101 + correct Sec-WebSocket-Accept", " 101 " in ws.head and f"Sec-WebSocket-Accept: {ws.want}" in ws.head, ws.head)
op, p = ws.recv()
info = json.loads(p) if op == 1 else {}
check(f"codec message {info}", op == 1 and info.get("codec", "").startswith("avc1.") and info.get("width", 0) > 0)
op, init = ws.recv()
names = [n for n, _ in boxes(init)]
moov = dict(boxes(init)).get("moov", b"")
check(f"init segment: {names}", op == 2 and names == ["ftyp", "moov"] and b"avcC" in moov and b"mvex" in moov)

texts = []


def busy_check():
    """A second viewer tries to talk while the first one does."""
    ws2 = WS(f"{u.scheme}://{hosthdr}")
    ws2.recv(); ws2.recv()
    ws2.send(2, b"TLK1" + bytes([0xff]) * 320)
    ws2.s.settimeout(5)
    got = None
    try:
        while got is None:
            o, q = ws2.recv()
            if o is None:
                break
            if o == 1 and b"talk" in q:
                got = json.loads(q)["talk"]
    except socket.timeout:
        pass
    check("second viewer's talk refused while one talks", got == "busy", got)
    ws2.close()


# Talk is sent from this loop (no second thread: an SSL socket must not be
# written and read by two threads at once): 40 ms chunks from 2 s on.
talk_data, talk_k, stop_sent = chime() if talk else b"", 0, False
ws.s.settimeout(0.02)
t0 = time.time()
frags, dts_prev, first_sync, mono, data = 0, -1, None, True, [init]
aud, aud_bytes, gaps, apos = 0, 0, 0, None
while time.time() - t0 < secs:
    now = time.time()
    while talk and talk_k < len(talk_data) and now >= t0 + 2 + talk_k / 8000:
        ws.send(2, b"TLK1" + talk_data[talk_k:talk_k + 320])
        talk_k += 320
        if "--talk-busy" in flags and talk_k == 3200:
            busy_check()
    if talk and talk_k >= len(talk_data) and not stop_sent:
        ws.send(1, b'{"talk":"stop"}')
        stop_sent = True
    try:
        op, p = ws.recv()
    except (socket.timeout, ssl.SSLWantReadError):
        continue
    if op is None:
        break
    if op == 1:
        texts.append(p.decode())
        continue
    if op != 2:
        continue
    if p[:4] == b"AUD1":
        pos = struct.unpack(">I", p[4:8])[0]
        n = (len(p) - 8) // 2
        if apos is not None and pos != apos:
            gaps += 1
        apos = (pos + n) & 0xffffffff
        aud += 1
        aud_bytes += len(p) - 8
        continue
    bx = boxes(p)
    if [n for n, _ in bx] != ["moof", "mdat"]:
        check("fragment is moof+mdat", False, [n for n, _ in bx]); break
    traf = dict(boxes(dict(boxes(bx[0][1]))["traf"]))
    dts = struct.unpack(">Q", traf["tfdt"][4:12])[0]
    flags_ = struct.unpack(">I", traf["trun"][-4:])[0]
    if first_sync is None:
        first_sync = flags_ == 0x02000000
    if dts <= dts_prev:
        mono = False
    dts_prev = dts
    frags += 1
    data.append(p)
el = time.time() - t0
check(f"{frags} fragments in {el:.1f} s = {frags / el:.1f} fps", frags / el >= 13.5)
check("first fragment is a sync sample (I-frame)", first_sync)
check("decode times increase", mono)
check(f"audio: {aud} periods = {aud / el:.1f}/s, {aud_bytes / el / 1000:.1f} kB/s, {gaps} gaps",
      aud / el >= 28 and gaps == 0)
if talk:
    check("talk: whole chime sent within the run", stop_sent, f"{talk_k}/{len(talk_data)} bytes")
    ws.s.settimeout(3)
    try:
        while "off" not in "".join(texts):
            op, p = ws.recv()
            if op is None:
                break
            if op == 1:
                texts.append(p.decode())
    except socket.timeout:
        pass
    tt = [json.loads(t).get("talk") for t in texts if "talk" in t]
    check(f"talk: on, then off after stop ({tt})", tt[:1] == ["on"] and "off" in tt)
ws.close()


def opt(name):
    return next((a.split("=", 1)[1] for a in sys.argv[1:] if a.startswith(f"--{name}=")), None)


rtsp = opt("rtsp")
if rtsp:
    import hashlib as _h
    ru, rp = opt("rtsp-user"), opt("rtsp-pw")
    rm = re.match(r"rtsp://([^:/]+)(?::(\d+))?", rtsp)
    BC = "Require: www.onvif.org/ver20/backchannel\r\n"

    def rtsp_talk():
        """DESCRIBE + backchannel SETUP; returns (status, socket) with the session held open."""
        s = socket.create_connection((rm.group(1), int(rm.group(2) or 554)), timeout=5)
        cseq, nonce, buf = 0, None, b""

        def req(method, uri, extra):
            nonlocal cseq, nonce, buf
            for _ in range(2):
                cseq += 1
                a = ""
                if nonce and ru:
                    md = lambda x: _h.md5(x.encode()).hexdigest()
                    resp = md(f"{md(f'{ru}:IPCamera:{rp}')}:{nonce}:{md(f'{method}:{uri}')}")
                    a = (f'Authorization: Digest username="{ru}", realm="IPCamera", nonce="{nonce}", '
                         f'uri="{uri}", response="{resp}"\r\n')
                s.sendall(f"{method} {uri} RTSP/1.0\r\nCSeq: {cseq}\r\n{a}{extra}\r\n".encode())
                while b"\r\n\r\n" not in buf:
                    buf += s.recv(65536)
                head, buf = buf.split(b"\r\n\r\n", 1)
                head = head.decode(errors="replace")
                m = re.search(r"Content-Length:\s*(\d+)", head, re.I)
                if m:
                    while len(buf) < int(m.group(1)):
                        buf += s.recv(65536)
                    buf = buf[int(m.group(1)):]
                code = int(head.split()[1])
                m = re.search(r'nonce="([0-9a-f]+)"', head)
                if code == 401 and m and ru and not nonce:
                    nonce = m.group(1)
                    continue
                return code

        code = req("DESCRIBE", rtsp, BC)
        if code == 200:
            code = req("SETUP", rtsp.rstrip("/") + "/streamid=2", "Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n" + BC)
        return code, s

    def web_talk(w, secs=0.6):
        """Sends silence for secs, returns the first talk state webd answers."""
        got, t0 = None, time.time()
        w.s.settimeout(0.04)
        while time.time() - t0 < secs or got is None:
            if time.time() - t0 > secs + 3:
                break
            w.send(2, b"TLK1" + bytes([0xff]) * 320)
            try:
                while True:
                    o, q = w.recv()
                    if o is None:
                        return got
                    if o == 1 and b"talk" in q and got is None and json.loads(q)["talk"] != "off":
                        got = json.loads(q)["talk"]       # "off" may still be the last stop's
            except (socket.timeout, ssl.SSLWantReadError):
                pass
        return got

    w = WS(f"{u.scheme}://{hosthdr}")
    w.recv(); w.recv()
    check("web talk gets the speaker", web_talk(w) == "on")
    w.send(2, b"TLK1" + bytes([0xff]) * 320)
    code, rs = rtsp_talk()
    check("RTSP backchannel refused (503) while the web talks", code == 503, code)
    rs.close()
    w.send(1, b'{"talk":"stop"}')
    time.sleep(0.5)
    code, rs = rtsp_talk()
    check("RTSP backchannel granted once the web stopped", code == 200, code)
    w.send(1, b'{"talk":"stop"}')                 # clears webd's 2 s busy hold-off
    check("web talk busy while RTSP holds the backchannel", web_talk(w, 0.2) == "busy")
    rs.close()
    time.sleep(1.5)
    w.send(1, b'{"talk":"stop"}')
    check("web talk gets the speaker again after RTSP left", web_talk(w, 0.2) == "on")
    w.close()
if out:
    open(out, "wb").write(b"".join(data))
    print("wrote", out, sum(len(x) for x in data), "bytes")
print(f"{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
