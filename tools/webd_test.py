"""PC test of webd (src/webd), no camera: runs src/webd/webd_host (make test-host)
against a fake /etc/config and a fake ak_rtsp control socket. Needs Linux (WSL)
and openssl (to check password hashes independently of webd's crypt()).
    python3 -I tools/webd_test.py
Exit status 0 = all checks passed."""
import hashlib, http.client as hc, os, re, socket, subprocess, sys, tempfile, threading, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(REPO, "src", "webd", "webd_host")
PORT = 18080
results = []


def check(name, cond, detail=""):
    results.append(bool(cond))
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))


def md5crypt(pw, salt):
    return subprocess.run(["openssl", "passwd", "-1", "-salt", salt, pw], capture_output=True, text=True).stdout.strip()


D = tempfile.mkdtemp(prefix="webd_")
ETC = os.path.join(D, "etc")
os.mkdir(ETC)
SOCK = os.path.join(D, "ctl.sock")


def w(name, text, mode=0o644):
    p = os.path.join(ETC, name)
    open(p, "w").write(text)
    os.chmod(p, mode)


def r(name):
    return open(os.path.join(ETC, name)).read()


# root's hash inline in passwd (like unit 1 had): login must use it, not shadow
w("passwd", "root:%s:0:0:root:/:/bin/sh\ndaemon:x:1:1:daemon:/:/bin/false\n" % md5crypt("admin", "inl1ne00"))
w("shadow", "root:%s:0:0:99999:7:::\ndaemon:*:0:0:99999:7:::\n" % md5crypt("shadowpw", "shad0w00"), 0o600)
w("ak_setup.conf", "# written by setupd\ntelnet=1\nftp=1\nhostname=IPC-hallway\nfuture_key=keepme\n")
w("wpa_supplicant.conf", 'ctrl_interface=/var/run/wpa_supplicant\nnetwork={\n    ssid=486f6d65\n    scan_ssid=1\n'
  '    key_mgmt=WPA-PSK\n    psk="oldpass123"\n}\n', 0o600)

# --- fake ak_rtsp control socket ---
ctl_seen = []
TUNE = {"ae.enabled": "1", "ae.speed": "0", "night.mode": "auto", "isp.contrast": "0", "venc.minqp": "28 (read-only)"}


def ctl_server():
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.bind(SOCK)
    s.listen(4)
    while True:
        c, _ = s.accept()
        line = b""
        while not line.endswith(b"\n"):
            d = c.recv(256)
            if not d:
                break
            line += d
        cmd = line.decode().strip()
        ctl_seen.append(cmd)
        if cmd == "LIST":
            c.sendall(("".join(f"{k}={v}\n" for k, v in TUNE.items()) + ".\n").encode())
        elif cmd.startswith("SET "):
            _, k, v = cmd.split(" ", 2)
            if k in TUNE:
                TUNE[k] = v
                c.sendall(f"OK {k}={v}\n".encode())
            else:
                c.sendall(f"ERR unknown param {k}\n".encode())
        elif cmd == "SAVE":
            c.sendall(b"OK saved 1\n" if TUNE["ae.speed"] != "fail" else b"ERR cannot write x: No space left on device\n")
        elif cmd == "RESET":
            c.sendall(b"OK reset 1\n")
        elif cmd.startswith("LOGTAIL "):
            n = int(cmd.split()[1])
            lines = [f"[ak_rtsp] line {i}" for i in range(10)]
            c.sendall(("".join(f"L {i} {lines[i]}\n" for i in range(max(n, 0), 10)) + ".\n").encode())
        c.close()


threading.Thread(target=ctl_server, daemon=True).start()
time.sleep(0.2)

env = dict(os.environ, WEBD_PORT=str(PORT), WEBD_TLS_PORT=str(PORT + 363), WEBD_ETC=ETC, WEBD_CTL=SOCK,
           WEBD_REBOOT="touch %s/rebooted" % D)
errlog = open(os.path.join(D, "webd.err"), "w")
proc = subprocess.Popen([BIN], env=env, stderr=errlog)
time.sleep(0.5)

cookie = ""


def http(method, path, data=None, hdr=True, auth=True):
    conn = hc.HTTPConnection("127.0.0.1", PORT, timeout=5)
    body = None
    h = {}
    if data is not None:
        from urllib.parse import urlencode
        body = urlencode(data)
        h["Content-Type"] = "application/x-www-form-urlencoded"
    if method == "POST" and hdr:
        h["X-Webd"] = "1"
    if auth and cookie:
        h["Cookie"] = "webd=" + cookie
    conn.request(method, path, body, h)
    resp = conn.getresponse()
    txt = resp.read().decode(errors="replace")
    import json
    try:
        js = json.loads(txt)
    except Exception:
        js = None
    return resp.status, js, txt, resp.getheader("Set-Cookie") or ""


try:
    st, _, txt, _ = http("GET", "/")
    check("GET / serves the page", st == 200 and "<title>Camera</title>" in txt, st)
    st, *_ = http("GET", "/api/status")
    check("status without login -> 401", st == 401, st)
    st, *_ = http("POST", "/api/login", {"password": "admin"}, hdr=False)
    check("POST without X-Webd header -> 403", st == 403, st)

    st, js, _, _ = http("POST", "/api/login", {"password": "nope"})
    check("wrong password -> 401", st == 401, st)
    st, *_ = http("POST", "/api/login", {"password": "admin"})
    check("right password within 1 s of a wrong one -> 429", st == 429, st)
    time.sleep(1.1)
    st, *_ = http("POST", "/api/login", {"password": "shadowpw"})
    check("shadow's password refused while passwd has root's hash inline", st == 401, st)
    time.sleep(1.1)
    st, js, _, sc = http("POST", "/api/login", {"password": "admin"})
    m = re.search(r"webd=([0-9a-f]{32})", sc)
    check("passwd's inline password -> 200 + HttpOnly SameSite cookie",
          st == 200 and m and "HttpOnly" in sc and "SameSite=Strict" in sc, sc)
    cookie = m.group(1) if m else ""

    st, js, *_ = http("GET", "/api/status")
    check("status: fields present", st == 200 and js and {"hostname", "uptime", "mem_avail_kb", "ak_rtsp_pid",
                                                           "rtsp_clients", "ssid"} <= set(js), js)
    check("status: ssid from hex", js and js.get("ssid") == "Home", js and js.get("ssid"))
    st, js, *_ = http("GET", "/api/settings")
    check("settings read", st == 200 and js == {"hostname": "IPC-hallway", "telnet": 1, "ftp": 1, "rtsp_user": "",
                                                "ssid": "Home"}, js)

    before = r("ak_setup.conf")
    st, js, *_ = http("POST", "/api/settings", {"hostname": "bad_name", "telnet": "0"})
    check("bad device name -> 400, nothing written", st == 400 and r("ak_setup.conf") == before, js)
    st, js, *_ = http("POST", "/api/settings", {"hostname": "IPC-web1", "telnet": "0"})
    c = r("ak_setup.conf")
    check("hostname + telnet saved, other keys kept",
          st == 200 and "hostname=IPC-web1\n" in c and "telnet=0\n" in c and "ftp=1\n" in c
          and "future_key=keepme\n" in c and c.count("hostname=") == 1, c)

    st, js, *_ = http("POST", "/api/settings", {"rtsp_user": "viewer", "rtsp_pw": "Str3am!pw", "rtsp_pw2": "Str3am!x"})
    check("stream passwords differ -> 400", st == 400 and "differ" in js["error"], js)
    st, js, *_ = http("POST", "/api/settings", {"rtsp_user": "viewer", "rtsp_pw": "ab@cdef", "rtsp_pw2": "ab@cdef"})
    check("@ in stream password -> 400", st == 400, js)
    st, js, *_ = http("POST", "/api/settings", {"rtsp_user": "viewer", "rtsp_pw": "Str3am!pw", "rtsp_pw2": "Str3am!pw"})
    ha1 = hashlib.md5(b"viewer:IPCamera:Str3am!pw").hexdigest()
    c = r("ak_setup.conf")
    check("stream login saved as user + HA1", st == 200 and "rtsp_user=viewer\n" in c and f"rtsp_ha1={ha1}\n" in c, c)
    st, js, *_ = http("POST", "/api/settings", {"rtsp_user": ""})
    c = r("ak_setup.conf")
    check("empty stream user removes the login", st == 200 and "rtsp_" not in c and "future_key" in c, c)

    st, js, *_ = http("POST", "/api/settings", {"ssid": 'Neu "Net"', "psk": "pa ss#\\1x"})
    c = r("wpa_supplicant.conf")
    check("WiFi saved: hex ssid, quoted psk, mode 0600",
          st == 200 and "ssid=4e657520224e657422\n" in c and 'psk="pa ss#\\1x"\n' in c
          and oct(os.stat(os.path.join(ETC, "wpa_supplicant.conf")).st_mode & 0o777) == "0o600", c)
    st, js, *_ = http("POST", "/api/settings", {"ssid": "x", "psk": "short"})
    check("short WiFi password -> 400", st == 400, js)

    st, js, *_ = http("POST", "/api/password", {"old": "wrong", "new": "newpass1", "new2": "newpass1"})
    check("password change with wrong current password -> 400", st == 400, js)
    st, js, *_ = http("POST", "/api/password", {"old": "admin", "new": "newpass1", "new2": "newpass1"})
    sh = r("shadow")
    h = re.search(r"^root:([^:]+):", sh, re.M).group(1)
    salt = h.split("$")[2]
    check("password changed: shadow hash verifies with openssl, other lines kept",
          st == 200 and md5crypt("newpass1", salt) == h and "daemon:*:" in sh, sh)
    check("passwd: root now points at shadow", r("passwd").startswith("root:x:0:0:root:") and "daemon:x:" in r("passwd"))
    time.sleep(1.1)
    cookie_keep = cookie
    cookie = ""
    st, *_ = http("POST", "/api/login", {"password": "admin"})
    check("old password no longer logs in", st == 401, st)
    time.sleep(1.1)
    st, _, _, sc = http("POST", "/api/login", {"password": "newpass1"})
    check("new password logs in", st == 200, st)
    cookie = cookie_keep

    st, js, *_ = http("GET", "/api/tune")
    check("tune: LIST as JSON", st == 200 and js.get("ae.speed") == "0" and js.get("venc.minqp") == "28 (read-only)", js)
    st, js, *_ = http("POST", "/api/tune", {"name": "ae.speed", "value": "5"})
    check("tune: SET sent and OK", st == 200 and "SET ae.speed 5" in ctl_seen and TUNE["ae.speed"] == "5", (js, ctl_seen))
    st, js, *_ = http("POST", "/api/tune", {"name": "ae.speed", "value": "5;reboot"})
    check("tune: value with ; refused before it reaches ak_rtsp", st == 400 and "SET ae.speed 5;reboot" not in ctl_seen, js)
    st, js, *_ = http("POST", "/api/tune", {"name": "bogus.x", "value": "1"})
    check("tune: ak_rtsp's ERR passed on", st == 409 and "unknown param" in js["error"], js)

    st, js, *_ = http("POST", "/api/tune_save")
    check("tune_save: SAVE sent, OK", st == 200 and js.get("ok") == 1 and ctl_seen[-1] == "SAVE", (st, js))
    TUNE["ae.speed"] = "fail"
    st, js, *_ = http("POST", "/api/tune_save")
    check("tune_save: ak_rtsp's ERR passed on", st == 500 and "No space" in js.get("error", ""), (st, js))
    TUNE["ae.speed"] = "5"
    st, js, *_ = http("POST", "/api/tune_reset")
    check("tune_reset: RESET sent, OK", st == 200 and js.get("ok") == 1 and ctl_seen[-1] == "RESET", (st, js))
    st, *_ = http("POST", "/api/tune_save", hdr=False)
    check("tune_save without X-Webd -> 403", st == 403, st)

    st, js, *_ = http("GET", "/api/log?after=0")
    check("log: all lines, next = 10", st == 200 and len(js["lines"]) == 10 and js["next"] == 10, js)
    st, js, *_ = http("GET", "/api/log?after=7")
    check("log: after=7 -> 3 lines", st == 200 and len(js["lines"]) == 3 and js["lines"][0] == "[ak_rtsp] line 7", js)

    st, js, *_ = http("POST", "/api/reboot")
    time.sleep(0.5)
    check("reboot runs WEBD_REBOOT", st == 200 and os.path.exists(os.path.join(D, "rebooted")), st)

    st, *_ = http("POST", "/api/logout")
    st2, *_ = http("GET", "/api/status")
    check("logout ends the session", st == 200 and st2 == 401, (st, st2))

    cookie = ""
    for i in range(5):
        time.sleep(1.05)
        http("POST", "/api/login", {"password": "guess%d" % i})
    time.sleep(1.1)
    st, *_ = http("POST", "/api/login", {"password": "newpass1"})
    check("after 5 wrong passwords: locked for longer than 1 s", st == 429, st)

    # keep-alive: several requests on one connection; close when asked; 1.0 closes
    conn = hc.HTTPConnection("127.0.0.1", PORT, timeout=5)
    sts = []
    for i in range(3):
        conn.request("GET", "/")
        resp = conn.getresponse()
        resp.read()
        sts.append((resp.status, resp.getheader("Connection")))
    sock1 = conn.sock
    conn.request("GET", "/api/status")
    resp = conn.getresponse()
    resp.read()
    check("keep-alive: 4 requests on one connection", sts == [(200, "keep-alive")] * 3 and resp.status == 401
          and conn.sock is sock1, (sts, resp.status))
    conn.request("GET", "/", headers={"Connection": "close"})
    resp = conn.getresponse()
    resp.read()
    s = conn.sock
    check("keep-alive: Connection: close answered with close", resp.getheader("Connection") == "close", resp.getheader("Connection"))
    conn.close()
    s = socket.create_connection(("127.0.0.1", PORT))
    s.sendall(b"GET / HTTP/1.0\r\n\r\n")
    s.settimeout(5)
    got = b""
    try:
        while True:
            d = s.recv(65536)
            if not d:
                break
            got += d
        closed = True
    except socket.timeout:
        closed = False
    check("HTTP/1.0 without keep-alive: answered, then closed", closed and got.startswith(b"HTTP/1.1 200"), got[:60])
    s.close()
    s = socket.create_connection(("127.0.0.1", PORT))
    s.sendall(b"GET /api/status HTTP/1.1\r\nHost: x\r\n\r\nGET /api/settings HTTP/1.1\r\nHost: x\r\n\r\n")
    s.settimeout(5)
    got = b""
    try:
        while got.count(b"HTTP/1.1 401") < 2:
            d = s.recv(65536)
            if not d:
                break
            got += d
    except socket.timeout:
        pass
    check("pipelined requests: both answered", got.count(b"HTTP/1.1 401") == 2, got[:200])
    s.settimeout(20)
    t = time.time()
    try:
        closed = s.recv(1) == b""
    except socket.timeout:
        closed = False
    check(f"idle keep-alive connection closed after ~10 s ({time.time() - t:.0f} s)", closed and 8 < time.time() - t < 13)
    s.close()
    many = [socket.create_connection(("127.0.0.1", PORT)) for _ in range(16)]
    for m in many:
        m.sendall(b"GET /api/status HTTP/1.1\r\nHost: x\r\n\r\n")
    time.sleep(0.5)
    for m in many:
        m.settimeout(2)
        try:
            m.recv(65536)
        except socket.timeout:
            pass
    st, *_ = http("GET", "/")
    check("17th connection served (pushes out an idle one)", st == 200, st)
    for m in many:
        m.close()

    # --- HTTPS front: webd tls on TPORT -> webd on PORT ---
    import ssl
    TPORT = PORT + 363
    tenv = dict(env, WEBD_TLS_PORT=str(TPORT), WEBD_TLS_WAIT="0")
    # plain HTTP from the network (not loopback, where the front connects from)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        u.connect(("192.0.2.1", 9))          # no packet sent: just picks this host's LAN address
        LAN = u.getsockname()[0]
    except OSError:
        LAN = None
    u.close()

    def lan_get(target, host_hdr):
        s = socket.create_connection((LAN, PORT), timeout=5)
        s.sendall((f"GET {target} HTTP/1.0\r\n" + (f"Host: {host_hdr}\r\n" if host_hdr is not None else "") + "\r\n").encode())
        data = b""
        while True:
            d = s.recv(65536)
            if not d:
                break
            data += d
        s.close()
        head = data.split(b"\r\n\r\n")[0].decode(errors="replace")
        loc = re.search(r"\r\nLocation: ([^\r]*)", head)
        return int(head.split()[1]), loc.group(1) if loc else None

    if LAN and not LAN.startswith("127."):
        st, loc = lan_get("/", f"{LAN}:{PORT}")
        check("redirect: none while the HTTPS front is down (page served on plain HTTP)", st == 200 and loc is None, (st, loc))
    else:
        check("redirect: this host has a non-loopback address for the test", False, LAN)

    tlog = open(os.path.join(D, "tls.err"), "w")
    tproc = subprocess.Popen([BIN, "tls"], env=tenv, stderr=tlog)
    time.sleep(1.5)
    try:
        if LAN and not LAN.startswith("127."):
            st, loc = lan_get("/api/log?after=3", f"cam.local:{PORT}")
            check("redirect: 307 to https, Host without its port, path + query kept",
                  st == 307 and loc == f"https://cam.local:{TPORT}/api/log?after=3", (st, loc))
            st, loc = lan_get("/", None)
            check("redirect: no Host -> the address it was reached on", st == 307 and loc == f"https://{LAN}:{TPORT}/", (st, loc))
            st, loc = lan_get("/", "evil.example/x@y")
            check("redirect: odd Host ignored -> the address", st == 307 and loc == f"https://{LAN}:{TPORT}/", (st, loc))
            st, loc = lan_get("/", "[fe80::1]:80")
            check("redirect: [v6]:port Host", st == 307 and loc == f"https://[fe80::1]:{TPORT}/", (st, loc))
        st, *_ = http("GET", "/")
        check("redirect: loopback (the front) still served plain", st == 200, st)
        kp, cp, sp = (os.path.join(ETC, "webd_tls." + x) for x in ("key", "crt", "san"))
        host = socket.gethostname()
        check("tls: key (32 bytes, 0600), certificate and san written",
              os.path.getsize(kp) == 32 and oct(os.stat(kp).st_mode & 0o777) == "0o600"
              and os.path.getsize(cp) > 300 and open(sp).read() == f"{host} -\n",
              (os.path.exists(cp), open(sp).read() if os.path.exists(sp) else None))
        txt = subprocess.run(["openssl", "x509", "-inform", "DER", "-in", cp, "-noout", "-text"],
                             capture_output=True, text=True).stdout
        check("tls: certificate: v3, P-256, ecdsa-with-SHA256, SAN, serverAuth, 2019..2049",
              "Version: 3" in txt and "prime256v1" in txt and "ecdsa-with-SHA256" in txt
              and f"DNS:{host}, DNS:{host}.local" in txt and "TLS Web Server Authentication" in txt
              and "Digital Signature" in txt and "Jan  1 00:00:00 2019 GMT" in txt and "2049 GMT" in txt, txt)
        pem = os.path.join(D, "crt.pem")
        subprocess.run(["openssl", "x509", "-inform", "DER", "-in", cp, "-out", pem], check=True)
        v = subprocess.run(["openssl", "verify", "-partial_chain", "-trusted", pem, pem], capture_output=True, text=True)
        check("tls: certificate signature verifies", v.returncode == 0, v.stdout + v.stderr)

        # a client that trusts exactly this certificate and checks the name
        vctx = ssl.create_default_context(cafile=pem)
        vctx.verify_flags |= ssl.VERIFY_X509_PARTIAL_CHAIN
        tc = hc.HTTPSConnection("127.0.0.1", TPORT, timeout=10, context=vctx)
        try:
            tc.sock = vctx.wrap_socket(socket.create_connection(("127.0.0.1", TPORT), timeout=10), server_hostname=host)
            tc.request("GET", "/")
            resp = tc.getresponse()
            page = resp.read().decode(errors="replace")
            ok, info = resp.status == 200 and "<title>Camera</title>" in page, tc.sock.cipher()
        except Exception as e:
            ok, info = False, repr(e)
        check(f"tls: verified connection by name, page served ({info})", ok, info)
        ok = ok and "CHACHA20" in info[0]
        check("tls: ChaCha20-Poly1305 chosen (server preference)", ok, info)
        sock1 = tc.sock
        sts = []
        for p_ in ("/", "/api/status", "/"):
            tc.request("GET", p_)
            resp = tc.getresponse()
            resp.read()
            sts.append(resp.status)
        check("tls: keep-alive, 4 requests on one TLS connection", sts == [200, 401, 200] and tc.sock is sock1, sts)
        tc.close()

        uctx = ssl._create_unverified_context()
        from urllib.parse import urlencode
        tc = hc.HTTPSConnection("127.0.0.1", TPORT, timeout=10, context=uctx)
        for _ in range(40):                  # the lock from the 5-wrong-passwords check above
            tc.request("POST", "/api/login", urlencode({"password": "newpass1"}),
                       {"X-Webd": "1", "Content-Type": "application/x-www-form-urlencoded"})
            resp = tc.getresponse(); resp.read()
            if resp.status != 429:
                break
            time.sleep(1)
        m = re.search(r"webd=([0-9a-f]{32})", resp.getheader("Set-Cookie") or "")
        check("tls: session cookie is Secure", "; Secure" in (resp.getheader("Set-Cookie") or ""), resp.getheader("Set-Cookie"))
        tc.request("GET", "/api/status", headers={"Cookie": "webd=" + (m.group(1) if m else "")})
        resp = tc.getresponse(); body = resp.read()
        check("tls: login and API through the front", m and resp.status == 200 and b"uptime" in body, (resp.status, body[:80]))
        tc.close()

        crt1 = open(cp, "rb").read(); key1 = open(kp, "rb").read()
        tproc.terminate(); tproc.wait()
        tproc = subprocess.Popen([BIN, "tls"], env=tenv, stderr=tlog)
        time.sleep(1)
        check("tls: restart keeps key and certificate", open(cp, "rb").read() == crt1 and open(kp, "rb").read() == key1)
        tproc.terminate(); tproc.wait()
        open(sp, "w").write("IPC-other -\n")                     # as if the device name changed
        tproc = subprocess.Popen([BIN, "tls"], env=tenv, stderr=tlog)
        time.sleep(1.5)
        check("tls: new device name -> new certificate, same key",
              open(cp, "rb").read() != crt1 and open(kp, "rb").read() == key1 and open(sp).read() == f"{host} -\n")
        s = socket.create_connection(("127.0.0.1", TPORT))
        s.sendall(b"GET / HTTP/1.1\r\n\r\n")                      # plain HTTP to the TLS port
        s.settimeout(5)
        try:
            closed = s.recv(100) in (b"",) or True
        except (socket.timeout, ConnectionResetError):
            closed = True
        s.close()
        tc = hc.HTTPSConnection("127.0.0.1", TPORT, timeout=10, context=uctx)
        tc.request("GET", "/")
        resp = tc.getresponse(); resp.read()
        check("tls: still serving after a plain-HTTP client", closed and resp.status == 200, resp.status)
        tc.close()
    finally:
        tproc.terminate(); tproc.wait()
        tlog.close()
        print("tls log:", open(os.path.join(D, "tls.err")).read().strip().replace("\n", " | "))

    # slowloris-ish: a connection that never finishes its request is closed
    s = socket.create_connection(("127.0.0.1", PORT))
    s.sendall(b"GET / HTTP/1.1\r\n")
    s.settimeout(20)
    t = time.time()
    try:
        closed = s.recv(1) == b""
    except socket.timeout:
        closed = False
    check(f"unfinished request closed after ~15 s ({time.time() - t:.0f} s)", closed and time.time() - t < 18)
finally:
    proc.terminate()
    proc.wait()
    errlog.close()

log = open(os.path.join(D, "webd.err")).read()
check("no password in webd's own log", not any(p in log for p in ("admin", "newpass1", "Str3am", "pa ss")), log)
print(f"{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
