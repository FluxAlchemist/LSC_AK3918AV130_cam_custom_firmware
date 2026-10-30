"""Black-box test of ak_rtsp's RTSP Digest authentication.

Runs against the camera or the PC harness (src/ak_rtsp/test_rtsp_host.c):
    python -I tools/rtsp_auth_test.py rtsp://192.168.50.4:554/ USER PASS [--pull 8] [--slow]
    python -I tools/rtsp_auth_test.py rtsp://192.168.50.4:554/ --expect-off

--pull N   after a good login, PLAY and count interleaved RTP packets for N s
           (camera only: the harness sends no media).
--slow     also check that an unauthenticated connection is closed after ~20 s.
--expect-off  auth is not configured: DESCRIBE without credentials must work.
Exit status 0 = all checks passed."""
import hashlib, re, socket, sys, time

REALM = "IPCamera"
args = [a for a in sys.argv[1:] if not a.startswith("--")]
flags = sys.argv[1:]
url = args[0] if args else "rtsp://192.168.50.4:554/"
host = re.match(r"rtsp://([^:/]+)", url).group(1)
port = int((re.match(r"rtsp://[^:/]+:(\d+)", url) or [None, 554])[1])
pull = float(flags[flags.index("--pull") + 1]) if "--pull" in flags else 0
results = []


def md5(s):
    return hashlib.md5(s.encode()).hexdigest()


def check(name, cond, detail=""):
    results.append(cond)
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))


class Conn:
    def __init__(self):
        self.s = socket.create_connection((host, port), timeout=10)
        self.cseq = 0
        self.buf = b""

    def req(self, method, uri, extra=""):
        self.cseq += 1
        self.s.sendall(f"{method} {uri} RTSP/1.0\r\nCSeq: {self.cseq}\r\n{extra}\r\n".encode())
        return self.read()

    def read(self):
        while True:
            while self.buf.startswith(b"$") and len(self.buf) >= 4:   # skip RTP
                n = int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < 4 + n:
                    break
                self.buf = self.buf[4 + n:]
            if b"\r\n\r\n" in self.buf and not self.buf.startswith(b"$"):
                break
            d = self.s.recv(65536)
            if not d:
                return None, None, ""
            self.buf += d
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        head = head.decode(errors="replace")
        m = re.search(r"Content-Length:\s*(\d+)", head, re.I)
        body = b""
        if m:
            n = int(m.group(1))
            while len(self.buf) < n:
                self.buf += self.s.recv(65536)
            body, self.buf = self.buf[:n], self.buf[n:]
        code = int(head.split()[1])
        return code, head, body.decode(errors="replace")

    def closed(self, wait):
        self.s.settimeout(wait)
        try:
            return self.s.recv(1) == b""
        except socket.timeout:
            return False
        except OSError:
            return True


def challenge(head):
    m = re.search(r'WWW-Authenticate:\s*Digest\s+(.*)', head, re.I)
    if not m:
        return None
    return dict(re.findall(r'(\w+)="?([^",]*)"?', m.group(1)))


def digest(method, uri, user, pw, nonce, qop=False, realm=REALM):
    ha1 = md5(f"{user}:{realm}:{pw}")
    ha2 = md5(f"{method}:{uri}")
    if qop:
        resp = md5(f"{ha1}:{nonce}:00000001:0a4f113b:auth:{ha2}")
        return (f'Authorization: Digest username="{user}", realm="{realm}", nonce="{nonce}", '
                f'uri="{uri}", qop=auth, nc=00000001, cnonce="0a4f113b", response="{resp}"\r\n')
    resp = md5(f"{ha1}:{nonce}:{ha2}")
    return (f'Authorization: Digest username="{user}", realm="{realm}", nonce="{nonce}", '
            f'uri="{uri}", response="{resp}"\r\n')


def track_uri(sdp, kind="video", ctrl_re=None):
    sec = sdp.split("m=" + kind, 1)[1].split("m=", 1)[0] if ctrl_re is None else sdp
    ctrl = re.search(ctrl_re or r"a=control:(\S+)", sec).group(1)
    return ctrl if ctrl.startswith("rtsp://") else url.rstrip("/") + "/" + ctrl


if "--expect-off" in flags:
    c = Conn()
    code, _, sdp = c.req("DESCRIBE", url, "Accept: application/sdp\r\n")
    check("auth off: DESCRIBE without credentials -> 200", code == 200, code)
    sys.exit(0 if all(results) else 1)

user, pw = args[1], args[2]

# 1. Probe and challenge
c = Conn()
code, head, _ = c.req("OPTIONS", url)
check("OPTIONS without credentials -> 200", code == 200, code)
code, head, _ = c.req("DESCRIBE", url, "Accept: application/sdp\r\n")
ch = challenge(head or "")
check("DESCRIBE without credentials -> 401", code == 401, code)
check("challenge is Digest, realm IPCamera, MD5, 32-hex nonce",
      ch is not None and ch.get("realm") == REALM and ch.get("algorithm") == "MD5"
      and re.fullmatch(r"[0-9a-f]{32}", ch.get("nonce", "")) is not None, head)
nonce = ch["nonce"] if ch else ""

# 2. Basic is never accepted
import base64
b = base64.b64encode(f"{user}:{pw}".encode()).decode()
code, head, _ = c.req("DESCRIBE", url, f"Authorization: Basic {b}\r\n")
check("Basic with the right password -> 401 (Digest only)", code == 401, code)

# 3. Wrong password: 401 after a delay
t = time.time()
code, head, _ = c.req("DESCRIBE", url, digest("DESCRIBE", url, user, pw + "x", nonce))
check("wrong password -> 401", code == 401, code)
check("wrong password answered after >= 1 s", time.time() - t >= 0.9, f"{time.time() - t:.2f}s")

# 4. Right password (RFC 2069 style, like live555/VLC), then the session
code, head, sdp = c.req("DESCRIBE", url, "Accept: application/sdp\r\n" + digest("DESCRIBE", url, user, pw, nonce))
check("right password -> 200 + SDP", code == 200 and "m=video" in sdp, code)
vt = track_uri(sdp) if code == 200 else url
code, head, _ = c.req("SETUP", vt, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n" +
                      digest("SETUP", vt, user, pw, nonce))
check("SETUP video -> 200", code == 200, code)
sess = (re.search(r"Session:\s*([^;\r\n]+)", head or "") or [None, ""])[1]
code, head, _ = c.req("PLAY", url, f"Session: {sess}\r\nRange: npt=0.000-\r\n" + digest("PLAY", url, user, pw, nonce))
check("PLAY -> 200", code == 200, code)
if pull:
    c.s.settimeout(2)
    pkts = byts = 0
    end = time.time() + pull
    while time.time() < end:
        try:
            d = c.s.recv(65536)
        except socket.timeout:
            continue
        if not d:
            break
        c.buf += d
        while len(c.buf) >= 4 and c.buf[:1] == b"$":
            n = int.from_bytes(c.buf[2:4], "big")
            if len(c.buf) < 4 + n:
                break
            if c.buf[1] == 0:
                pkts += 1
                byts += n
            c.buf = c.buf[4 + n:]
    check(f"video RTP flows ({pkts} pkts, {byts * 8 / pull / 1000:.0f} kbps over {pull:.0f} s)", pkts > 50)
code, head, _ = c.req("TEARDOWN", url, f"Session: {sess}\r\n" + digest("TEARDOWN", url, user, pw, nonce))
check("TEARDOWN -> 200", code == 200, code)
c.s.close()

# 5. qop=auth (ffmpeg / go2rtc style), on a fresh connection; old nonce -> stale
c = Conn()
code, head, _ = c.req("DESCRIBE", url, "Accept: application/sdp\r\n" + digest("DESCRIBE", url, user, pw, nonce))
ch2 = challenge(head or "") or {}
check("previous connection's nonce, right password -> 401 stale=TRUE",
      code == 401 and ch2.get("stale", "").upper() == "TRUE", head)
check("new connection gets a new nonce", ch2.get("nonce") not in (None, nonce))
code, head, sdp = c.req("DESCRIBE", url, "Accept: application/sdp\r\n" +
                        digest("DESCRIBE", url, user, pw, ch2.get("nonce", ""), qop=True))
check("qop=auth -> 200", code == 200, code)
c.s.close()

# 6. Talkback backchannel needs the same auth
c = Conn()
req_bc = "Require: www.onvif.org/ver20/backchannel\r\n"
code, head, _ = c.req("DESCRIBE", url, req_bc)
n3 = (challenge(head or "") or {}).get("nonce", "")
code, head, _ = c.req("SETUP", url.rstrip("/") + "/streamid=2",
                      "Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n" + req_bc)
check("backchannel SETUP without credentials -> 401", code == 401, code)
code, head, sdp = c.req("DESCRIBE", url, req_bc + digest("DESCRIBE", url, user, pw, n3))
check("backchannel offered after login", code == 200 and "streamid=2" in sdp, code)
bt = url.rstrip("/") + "/streamid=2"
code, head, _ = c.req("SETUP", bt, "Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n" + req_bc)
check("backchannel SETUP on the authenticated connection -> 200", code == 200, code)
c.s.close()

# 7. Five wrong passwords close the connection
c = Conn()
code, head, _ = c.req("DESCRIBE", url)
n4 = (challenge(head or "") or {}).get("nonce", "")
for i in range(5):
    code, head, _ = c.req("DESCRIBE", url, digest("DESCRIBE", url, user, "guess%d" % i, n4))
check("connection closed after 5 wrong passwords", c.closed(5))
c.s.close()

# 8. Idle unauthenticated connection is closed
if "--slow" in flags:
    c = Conn()
    t = time.time()
    closed = c.closed(30)
    check(f"unauthenticated idle connection closed (after {time.time() - t:.0f} s)",
          closed and 15 <= time.time() - t <= 25)
    c.s.close()

print(f"{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
