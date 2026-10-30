"""Several RTSP clients at once against ak_rtsp (camera) or src/ak_rtsp/test_rtsp_host (PC).
    python -I tools/rtsp_multi_test.py rtsp://192.168.50.4:554/ [USER PASS] [--secs 10]
Checks: 4 clients get full frame rate and audio at the same time, a 5th gets 503,
a client that stops reading doesn't slow the others and is dropped, and only one
client at a time gets the talkback backchannel. Exit status 0 = all passed."""
import hashlib, re, socket, sys, threading, time

args = [a for a in sys.argv[1:] if not a.startswith("--")]
url = args[0]
user, pw = (args[1], args[2]) if len(args) >= 3 else (None, None)
secs = float(sys.argv[sys.argv.index("--secs") + 1]) if "--secs" in sys.argv else 10
host = re.match(r"rtsp://([^:/]+)", url).group(1)
port = int((re.match(r"rtsp://[^:/]+:(\d+)", url) or [None, 554])[1])
MAX = 4
results = []


def check(name, cond, detail=""):
    results.append(bool(cond))
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))


def md5(s):
    return hashlib.md5(s.encode()).hexdigest()


class Client:
    def __init__(self, rcvbuf=None):
        self.s = socket.socket()
        if rcvbuf:
            self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.s.settimeout(10)
        self.s.connect((host, port))
        self.cseq = 0
        self.buf = b""
        self.nonce = None
        self.frames = self.apkts = 0
        self.first_idr = None
        self.t_play = None
        self.closed = False

    def auth(self, method, uri):
        if not (self.nonce and user):
            return ""
        r = md5(f"{md5(f'{user}:IPCamera:{pw}')}:{self.nonce}:{md5(f'{method}:{uri}')}")
        return (f'Authorization: Digest username="{user}", realm="IPCamera", nonce="{self.nonce}", '
                f'uri="{uri}", response="{r}"\r\n')

    def req(self, method, uri, extra=""):
        for _ in range(2):
            self.cseq += 1
            self.s.sendall(f"{method} {uri} RTSP/1.0\r\nCSeq: {self.cseq}\r\n{self.auth(method, uri)}{extra}\r\n".encode())
            code, head, body = self.read_reply()
            m = re.search(r'nonce="([0-9a-f]+)"', head or "")
            if code == 401 and m and user and not self.nonce:
                self.nonce = m.group(1)
                continue
            return code, head, body
        return code, head, body

    def read_reply(self):
        while True:
            while self.buf[:1] == b"$" and len(self.buf) >= 4:
                n = int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < 4 + n:
                    break
                self.buf = self.buf[4 + n:]
            if self.buf[:1] != b"$" and b"\r\n\r\n" in self.buf:
                break
            d = self.s.recv(65536)
            if not d:
                return None, "", ""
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
        return int(head.split()[1]), head, body.decode(errors="replace")

    def play(self):
        code, head, sdp = self.req("DESCRIBE", url, "Accept: application/sdp\r\n")
        if code != 200:
            return code
        base = url.rstrip("/")
        code, head, _ = self.req("SETUP", base + "/streamid=0", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
        if code != 200:
            return code
        sess = re.search(r"Session:\s*([^;\r\n]+)", head).group(1)
        code, *_ = self.req("SETUP", base + "/streamid=1", f"Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: {sess}\r\n")
        if code != 200:
            return code
        code, *_ = self.req("PLAY", url, f"Session: {sess}\r\nRange: npt=0.000-\r\n")
        self.t_play = time.time()
        return code

    def pump(self, until):
        self.s.settimeout(1)
        while time.time() < until:
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                self.closed = True
                return
            if not d:
                self.closed = True
                return
            self.buf += d
            while len(self.buf) >= 4 and self.buf[:1] == b"$":
                n = int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < 4 + n:
                    break
                ch, pkt = self.buf[1], self.buf[4:4 + n]
                self.buf = self.buf[4 + n:]
                if ch == 0 and len(pkt) > 13:
                    t = pkt[12] & 0x1f
                    if t == 28:                      # FU-A: the fragmented NAL's type
                        t = pkt[13] & 0x1f
                    if t in (5, 7) and self.first_idr is None:
                        self.first_idr = time.time() - self.t_play
                    if pkt[1] & 0x80:
                        self.frames += 1
                elif ch == 2:
                    self.apkts += 1
            if self.buf[:1] not in (b"$", b""):     # an RTSP reply in between: drop it
                i = self.buf.find(b"$")
                self.buf = self.buf[i:] if i >= 0 else b""


# 1. MAX clients at once
cl = [Client() for _ in range(MAX)]
codes = [c.play() for c in cl]
check(f"{MAX} clients: DESCRIBE/SETUP/PLAY all 200", codes == [200] * MAX, codes)

# 2. one more is refused while they play
x = Client()
x.s.sendall(b"OPTIONS " + url.encode() + b" RTSP/1.0\r\nCSeq: 7\r\n\r\n")
code, head, _ = x.read_reply()
check(f"client {MAX + 1}: 503 with its CSeq", code == 503 and "CSeq: 7" in head, head)
x.s.close()

end = time.time() + secs
ths = [threading.Thread(target=c.pump, args=(end,)) for c in cl]
for t in ths: t.start()
for t in ths: t.join()
fps = [c.frames / secs for c in cl]
aps = [c.apkts / secs for c in cl]
check(f"each of {MAX} clients ~15 fps ({', '.join(f'{f:.1f}' for f in fps)})", all(f >= 13.5 for f in fps))
check(f"each gets mic audio ~31 pkt/s ({', '.join(f'{a:.0f}' for a in aps)})", all(a >= 25 for a in aps))
check(f"each sees an I-frame within 2.5 s ({', '.join(f'{c.first_idr:.1f}' if c.first_idr is not None else '-' for c in cl)})",
      all(c.first_idr is not None and c.first_idr <= 2.5 for c in cl))
for c in cl: c.s.close()
time.sleep(1)

# 3. a client that stops reading
stall = Client(rcvbuf=4096)
check("stalling client plays", stall.play() == 200)
others = [Client() for _ in range(MAX - 1)]
check(f"{MAX - 1} more clients play next to it", [c.play() for c in others] == [200] * (MAX - 1))
end = time.time() + secs + 4
ths = [threading.Thread(target=c.pump, args=(end,)) for c in others]
for t in ths: t.start()
for t in ths: t.join()
fps = [c.frames / (secs + 4) for c in others]
check(f"the others keep ~15 fps while one stalls ({', '.join(f'{f:.1f}' for f in fps)})", all(f >= 13.5 for f in fps))
for c in others: c.s.close()
time.sleep(1)
# Dropped once a send blocks for 3 s, i.e. once its socket buffers are full: quick on the
# camera, up to ~20 s on a PC (Linux buffers MBs per socket). Keep 3 slots busy so the
# only free one is the stalled client's.
busy = [Client() for _ in range(MAX - 1)]
for c in busy: c.play()
t, code = time.time(), None
while time.time() - t < 40:
    for c in busy:                      # keep them drained
        c.pump(time.time() + 0.2)
    probe = Client()
    probe.s.sendall(b"OPTIONS " + url.encode() + b" RTSP/1.0\r\nCSeq: 1\r\n\r\n")
    code, *_ = probe.read_reply()
    probe.s.close()
    if code == 200:
        break
    time.sleep(1)
check(f"the stalled client was dropped: its slot free again after {time.time() - t:.0f} s more", code == 200, code)
for c in busy: c.s.close()
stall.s.close()
time.sleep(1)

# 4. talkback: one client at a time
BC = "Require: www.onvif.org/ver20/backchannel\r\n"


def talk_setup(c):
    code, head, sdp = c.req("DESCRIBE", url, BC)
    if code != 200:
        return code
    code, *_ = c.req("SETUP", url.rstrip("/") + "/streamid=2", "Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n" + BC)
    return code


a, b = Client(), Client()
check("talk: first client gets the backchannel", talk_setup(a) == 200)
check("talk: second client gets 503 while the first holds it", talk_setup(b) == 503)
a.s.close()
time.sleep(1.5)
c2 = Client()
check("talk: free again once the first client is gone", talk_setup(c2) == 200)
c2.s.close(); b.s.close()

print(f"{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
