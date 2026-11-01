"""PC test of ak_rtsp's saved tuning (control.c SAVE / RESET / load at start), no camera:
runs src/ak_rtsp/test_rtsp_host (make test-rtsp-host) with a tune file in a temp dir and
talks to its local control socket, restarting it in between. Linux (WSL) only.
    python3 -I tools/tune_persist_test.py
Exit status 0 = all checks passed."""
import os, socket, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(REPO, "src", "ak_rtsp", "test_rtsp_host")
SOCK = "/tmp/ak_rtsp.sock"
D = tempfile.mkdtemp(prefix="tune_")
CONF = os.path.join(D, "ak_rtsp_tune.conf")
results = []


def check(name, cond, detail=""):
    results.append(bool(cond))
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))


def cmd(line, multi=False):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    s.connect(SOCK)
    s.sendall((line + "\n").encode())
    buf = b""
    while True:
        d = s.recv(4096)
        if not d:
            break
        buf += d
        if not multi and buf.endswith(b"\n"):
            break
        if multi and (buf == b".\n" or buf.endswith(b"\n.\n")):
            break
    s.close()
    return buf.decode()


def listing():
    out = {}
    for l in cmd("LIST", True).splitlines():
        if "=" in l:
            k, v = l.split("=", 1)
            out[k] = v
    return out


log = open(os.path.join(D, "host.log"), "w")
proc = None


def start():
    global proc
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    proc = subprocess.Popen([BIN, "18555", "/nonexistent", CONF], stdout=log, stderr=log)
    for _ in range(50):
        if os.path.exists(SOCK):
            time.sleep(0.2)
            return
        time.sleep(0.1)


def stop():
    proc.terminate()
    proc.wait()


def conf_lines():
    if not os.path.exists(CONF):
        return None
    return [l for l in open(CONF).read().splitlines() if l and not l.startswith("#")]


try:
    start()
    d = listing()
    check("no file: tune.saved=0", d.get("tune.saved") == "0 (read-only)", d.get("tune.saved"))
    defaults = dict(d)
    r = cmd("SAVE")
    check("SAVE with nothing changed: OK saved 0, no file", r.startswith("OK saved 0") and conf_lines() is None, r)

    for k, v in (("ae.speed", "7"), ("night.mode", "day"), ("isp.contrast", "10"), ("audio.mic_gain", "4")):
        cmd(f"SET {k} {v}")
    check("SET alone writes no file", conf_lines() is None)
    r = cmd("SAVE")
    lines = conf_lines()
    check("SAVE: OK saved 4", r.startswith("OK saved 4"), r)
    check("file holds exactly the 4 changed settings",
          sorted(lines or []) == sorted(["ae.speed=7", "night.mode=day", "isp.contrast=10", "audio.mic_gain=4"]), lines)
    cmd(f"SET ae.speed {defaults['ae.speed']}")
    r = cmd("SAVE")
    check("a setting back at its default leaves the file", r.startswith("OK saved 3") and "ae.speed=7" not in conf_lines(), (r, conf_lines()))
    check("tune.saved=3 in LIST", listing().get("tune.saved") == "3 (read-only)")
    check("no .new file left over", not os.path.exists(CONF + ".new"))

    stop(); start()
    d = listing()
    check("after a restart: saved values applied",
          d.get("night.mode") == "day" and d.get("isp.contrast") == "10" and d.get("audio.mic_gain") == "4"
          and d.get("ae.speed") == defaults["ae.speed"] and d.get("tune.saved") == "3 (read-only)", d)

    with open(CONF, "a") as f:
        f.write("bogus.key=1\nisp.saturation=99\nnight.state=night\nisp.brightness=-5\n")
    stop(); start()
    d = listing()
    hl = open(os.path.join(D, "host.log")).read()
    check("bad lines skipped and logged, good ones still applied",
          d.get("isp.brightness") == "-5" and d.get("isp.saturation") == defaults["isp.saturation"]
          and "unknown setting bogus.key" in hl and "isp.saturation=99 skipped" in hl
          and "unknown setting night.state" in hl and d.get("tune.saved") == "4 (read-only)", (d, hl[-600:]))

    r = cmd("RESET")
    d = listing()
    check("RESET: OK, file gone, every setting back to default",
          r.startswith("OK reset") and conf_lines() is None
          and all(d.get(k) == v for k, v in defaults.items() if k not in ("night.state",)), (r, d))
    stop(); start()
    d = listing()
    check("after RESET and a restart: still defaults", d.get("night.mode") == defaults["night.mode"]
          and d.get("tune.saved") == "0 (read-only)", d)

    s = socket.create_connection(("127.0.0.1", 8091), timeout=5)       # the PC tuning app's port
    s.sendall(b"SET isp.sharpness 12\nSAVE\n")
    buf = b""
    while b"OK saved" not in buf:
        d_ = s.recv(4096)
        if not d_:
            break
        buf += d_
    s.close()
    check("SAVE works on :8091 too", b"OK saved 1" in buf and conf_lines() == ["isp.sharpness=12"], (buf[-200:], conf_lines()))

    cmd("RESET")
    nr = {"isp.nr3d_day": "2", "isp.nr3d_night": "3", "isp.nr1_night": "5",
          "isp.nr3d_keep_day": "6", "isp.nr3d_keep_night": "-1"}
    for k, v in nr.items():
        cmd(f"SET {k} {v}")
    bad = [cmd(c) for c in ("SET isp.nr1_day 17", "SET isp.nr3d_day 0", "SET isp.nr3d_keep_night 16",
                            "SET isp.nr3d_keep_day -2")]
    cmd("SAVE")
    stop(); start()
    d = listing()
    check("NR per profile: defaults 4/1/keep -1 day, 4/1/keep 0 night",
          [defaults.get(k) for k in ("isp.nr3d_day", "isp.nr1_day", "isp.nr3d_keep_day",
                                     "isp.nr3d_night", "isp.nr1_night", "isp.nr3d_keep_night")]
          == ["4", "1", "-1", "4", "1", "0"], defaults)
    check("NR per profile: range checked, saved, applied after a restart",
          all(b.startswith("ERR") for b in bad)
          and sorted(conf_lines() or []) == sorted(f"{k}={v}" for k, v in nr.items())
          and all(d.get(k) == v for k, v in nr.items()) and d.get("isp.nr1_day") == defaults["isp.nr1_day"],
          (bad, conf_lines(), d))
finally:
    if proc:
        stop()
    log.close()

print(f"{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
