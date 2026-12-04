#!/usr/bin/env python3
"""Black-box smoke test for tci-bridge (Python 3 standard library only).

Starts the binary on spare ports with a throw-away config folder, then behaves like a
TCI client (hand-built WebSocket) and like a browser. Usage: tests/smoke_test.py [path/to/tci-bridge]
"""
import base64, hashlib, json, os, socket, struct, subprocess, sys, tempfile, time, urllib.request, urllib.parse

BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "build", "tci-bridge")
TCI, WEB = 51001, 51002
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS  {name}")
    else: failed += 1; print(f"  FAIL  {name} {detail}")


class WS:
    def __init__(self):
        self.s = socket.create_connection(("127.0.0.1", TCI), timeout=3)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        buf = b""
        while b"\r\n\r\n" not in buf: buf += self.s.recv(1024)
        head, self.buf = buf.split(b"\r\n\r\n", 1)
        want = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
        self.ok = head.startswith(b"HTTP/1.1 101") and want.encode() in head

    def send(self, opcode, payload, fin=True, split_writes=False):
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([(0x80 if fin else 0) | opcode])
        hdr += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n)
        data = hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        if split_writes:
            for i in range(0, len(data), 7): self.s.sendall(data[i:i + 7]); time.sleep(0.002)
        else:
            self.s.sendall(data)

    def recv(self):
        def need(n):
            while len(self.buf) < n: self.buf += self.s.recv(65536)
        need(2); op = self.buf[0] & 0x0F; ln = self.buf[1] & 0x7F; pos = 2
        if ln == 126: need(4); ln = struct.unpack(">H", self.buf[2:4])[0]; pos = 4
        elif ln == 127: need(10); ln = struct.unpack(">Q", self.buf[2:10])[0]; pos = 10
        need(pos + ln); p = self.buf[pos:pos + ln]; self.buf = self.buf[pos + ln:]
        return op, p

    def texts_until(self, pred, limit=40):
        out = []
        for _ in range(limit):
            op, p = self.recv()
            if op == 1:
                out.append(p.decode())
                if pred(out[-1]): break
        return out


def http(path, data=None):
    req = urllib.request.Request(f"http://127.0.0.1:{WEB}{path}", data=data)
    class NoRedirect(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *a, **k): return None
    opener = urllib.request.build_opener(NoRedirect)
    try:
        r = opener.open(req, timeout=3); return r.status, r.read().decode(), r.headers
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode(), e.headers


tmp = tempfile.mkdtemp()
# Fake "rigctl" so the rig-list parser can be tested without Hamlib installed.
fakebin = os.path.join(tmp, "bin"); os.makedirs(fakebin)
with open(os.path.join(fakebin, "rigctl"), "w") as f:
    f.write("""#!/bin/sh
cat <<'OUT'
 Rig #  Mfg                    Model                   Version        Status      Macro
     1  Hamlib                 Dummy                   20240101.0     Stable      RIG_MODEL_DUMMY
  3073  Icom                   IC-7300                 20240801.1     Stable      RIG_MODEL_IC7300
  1035  Yaesu                  FT-991A                 20240501.0     Stable      RIG_MODEL_FT991
OUT
""")
os.chmod(os.path.join(fakebin, "rigctl"), 0o755)
env = dict(os.environ, PATH=fakebin + ":" + os.environ["PATH"])
cfgdir = os.path.join(tmp, "cfg")
proc = subprocess.Popen([BIN, "--host", "127.0.0.1", "--port", str(TCI), "--web-port", str(WEB), "--config-dir", cfgdir],
                        env=env, stderr=subprocess.PIPE, text=True)
time.sleep(0.6)
try:
    print("WebSocket / TCI")
    ws = WS()
    check("handshake: 101 + correct Sec-WebSocket-Accept", ws.ok)
    sync = ws.texts_until(lambda t: t == "ready;")
    check("20 initial sync lines, ending in ready;", len(sync) == 20 and sync[0] == "protocol:esdr,2.1;" and sync[-1] == "ready;", f"got {len(sync)}")
    check("sync contains VFO A, VFO B and mode", any(l.startswith("vfo:0,0,") for l in sync) and any(l.startswith("vfo:0,1,") for l in sync)
          and any(l.startswith("modulation:0,") for l in sync))

    ws.send(1, b"vfo:0,0,7074000;")
    check("vfo set is broadcast back", "vfo:0,0,7074000;" in ws.texts_until(lambda t: t.startswith("vfo:")))
    ws.send(1, b"modulation:0,usb;drive:0,80;trx:0,true;")
    got = ws.texts_until(lambda t: t.startswith("trx:"))
    check("several commands in one frame", got == ["modulation:0,usb;", "drive:0,80;", "trx:0,true;"], str(got))
    ws.send(1, b"audio_samplerate:44100;audio_samplerate:24000;")
    check("only valid sample rates accepted", ws.texts_until(lambda t: t.startswith("audio_samplerate")) == ["audio_samplerate:24000;"])
    ws.send(1, b"vfo:abc;vfo:0,0;audio_stream_samples:99999;")
    check("malformed commands ignored, no crash", ws.texts_until(lambda t: t.startswith("audio_stream_samples")) == ["audio_stream_samples:2048;"])

    ws.send(1, b"drive:0,50;", split_writes=True)
    check("frame split across many TCP writes", "drive:0,50;" in ws.texts_until(lambda t: t.startswith("drive")))
    ws.send(1, b"tune:0,", fin=False); ws.send(0, b"true;", fin=True)
    check("fragmented message reassembled", "tune:0,true;" in ws.texts_until(lambda t: t.startswith("tune")))
    ws.send(9, b"hi")
    op, p = ws.recv()
    check("ping answered with pong", op == 10 and p == b"hi")

    hdr = struct.pack("<16I", 0, 24000, 3, 0, 0, 16, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0)
    ws.send(2, hdr + struct.pack("<16f", *[0.1] * 16))
    ws.send(2, hdr[:20])                      # truncated header
    ws.send(2, hdr + b"\x01\x02\x03")         # odd/short payload
    ws.send(1, b"vfo:0,0,1000000;")
    check("binary TX frames (good + malformed) don't break the stream", "vfo:0,0,1000000;" in ws.texts_until(lambda t: t.startswith("vfo:")))

    print("Web UI")
    st, body, h = http("/")
    check("GET / returns the page", st == 200 and "TCI Bridge Configuration" in body)
    check("rig list sorted by maker then model", body.index("[1] Hamlib Dummy") < body.index("[3073] Icom") < body.index("[1035] Yaesu"))
    check("rig options present", "[3073] Icom IC-7300" in body and "[1035] Yaesu FT-991A" in body)
    st, body, _ = http("/api/status")
    j = json.loads(body)
    check("/api/status is valid JSON with config", st == 200 and j["config"]["rig_model"] == 1 and "status" in j)
    check("unknown path -> 404", http("/nope")[0] == 404)

    form = urllib.parse.urlencode({"rig_model": "3073", "rig_name": "IC-7300", "serial_port": "/dev/ttyUSB0",
                                   "baud_rate": "115200", "ptt_type": "RTS", "audio_device": "USB Audio CODEC"}).encode()
    st, _, h = http("/save", form)
    check("POST /save -> 303 /?saved=1", st == 303 and h.get("Location") == "/?saved=1", f"{st} {h.get('Location')}")
    check("config file written", json.load(open(os.path.join(cfgdir, "config.json")))["rig_model"] == 3073)
    check("connected TCI client told about new device", any(t.startswith("device:IC-7300") for t in ws.texts_until(lambda t: t.startswith("device:"))))
    bad = urllib.parse.urlencode({"rig_model": "1", "serial_port": "--evil", "baud_rate": "9600", "ptt_type": "RIG"}).encode()
    check("bad serial port rejected (400)", http("/save", bad)[0] == 400)
    xss = urllib.parse.urlencode({"rig_model": "1", "rig_name": "<script>alert(1)</script>;x", "baud_rate": "9600", "ptt_type": "RIG"}).encode()
    http("/save", xss)
    page = http("/")[1]
    check("rig name is HTML-escaped and ';' stripped", "<script>alert(1)</script>" not in page and "&lt;script&gt;" in page)

    print("Robustness")
    s = socket.create_connection(("127.0.0.1", TCI)); s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    check("plain HTTP on TCI port -> 426", s.recv(200).startswith(b"HTTP/1.1 426")); s.close()
    s = socket.create_connection(("127.0.0.1", TCI), timeout=3)
    s.sendall(b"GET / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: abc\r\nSec-WebSocket-Version: 13\r\n\r\n")
    s.settimeout(1.0); s.sendall(b"\x81\x05hello")   # unmasked client frame (protocol violation)
    got = b""
    try:
        while True:
            d = s.recv(4096)
            if not d: break
            got += d
    except socket.timeout: pass
    check("unmasked client frame -> close frame 1002 then disconnect", b"\x88\x02\x03\xea" in got); s.close()
    ws.s.close()
    time.sleep(0.3)
    check("server still alive after all that", proc.poll() is None)
finally:
    proc.terminate()
    try: err = proc.communicate(timeout=3)[1]
    except Exception: proc.kill(); err = ""
    code = proc.returncode
    check("clean shutdown on SIGTERM (exit 0)", code == 0, f"exit={code}")
    if "--log" in sys.argv: print(err)

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
