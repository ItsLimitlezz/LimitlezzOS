"""Traceroutes with the official firmware: two lines of devices, A - X - B. In one all three are stock, in the other
X is ours. Whatever the official Python package shows has to be the same in both.

  python tests/trace/trace_test.py <host> <meshtasticd> <first port> [part]        (run.sh does it)

A and B are on LongFast, on "Family" as X is, and on "Secret", which X does not know. They hear X, not each other.
Takes one and a half minutes: stock allows an app one traceroute in 30 s. The parts run at
the same time.
"""
import base64, os, queue, re, shutil, subprocess, sys, tempfile, threading, time
import meshtastic.mesh_interface as mi
from meshtastic.tcp_interface import TCPInterface
from meshtastic.protobuf import apponly_pb2, channel_pb2, config_pb2, mesh_pb2, portnums_pb2
from pubsub import pub

HOST, STOCK, PORT = sys.argv[1], sys.argv[2], int(sys.argv[3])
if len(sys.argv) < 5:
    runs = [subprocess.Popen([sys.executable, *sys.argv, str(p)]) for p in (0, 1, 2)]
    bad = sum(r.wait() != 0 for r in runs)
    print("TRACEROUTES WITH STOCK FIRMWARE:", "FAILED" if bad else "all passed")
    sys.exit(bad != 0)
PART = int(sys.argv[4])
fails = 0
def check(ok, what, *more):
    global fails
    print("ok  :" if ok else "FAIL:", what, *([] if ok else more), flush=True)
    fails += not ok

FAMILY, SECRET = bytes(range(32)), bytes(range(100, 116))
NAMES = {"A": "Ann", "X": "Max", "B": "Bob"}
printing = threading.Lock()
root, born = tempfile.mkdtemp(), time.time()
every = []

def airtime(n): return (28.25 + -(-8 * n // 44) * 5) * 2048 / 250e3       # LongFast

class Device:
    def __init__(self, world, letter, port):
        self.world, self.letter, self.port, self.dir = world, letter, port, f"{root}/{world.name}{letter}"
        os.mkdir(self.dir)
        self.air, self.sent, self.shown, self.notes, self.app, self.asked = queue.Queue(), [], [], [], None, 0
        every.append(self)
        threading.Thread(target=self.deliver, daemon=True).start()
    def read(self, p, log):
        for l in p.stdout:
            log.write(l); log.flush()
            self.line(l.rstrip("\n"))
    def run(self, *cmd, **more):
        self.p = subprocess.Popen(cmd, cwd=self.dir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **more)
        threading.Thread(target=self.read, args=(self.p, open(self.dir + "/log", "a")), daemon=True).start()
    def frame(self, h):
        b = bytes.fromhex(h)
        self.sent.append((time.time(), b))
        with open(f"{root}/{self.world.name}.air", "a") as f:
            print(f"{time.time() - born:6.1f} {self.letter} sends {b[4]:02x}->{b[0]:02x} id {b[8:12][::-1].hex()} hops {b[12] & 7}/{b[12] >> 5} ack {b[12] >> 3 & 1} ch {b[13]:02x} next {b[14]:02x} relay {b[15]:02x} {len(b)} bytes", file=f)
        for d in self.world.line:
            if d is not self and "X" in (d.letter, self.letter) and not self.world.mute: d.air.put((time.time() + airtime(len(b)), h))
    def connect(self):
        for _ in range(60):
            try: self.app = TCPInterface("127.0.0.1", portNumber=self.port); break
            except OSError: time.sleep(0.3)
        self.num, app, shows = self.app.localNode.nodeNum, self.app, self.app.onResponseTraceRoute
        def kept(p):                                    # what the package prints, by device
            with printing:
                mi.print = lambda *a: self.shown.append(" ".join(map(str, a)))
                try: shows(p)
                finally: del mi.print
        app.onResponseTraceRoute = kept
        app._timeout.expireTimeout = 16                 # times the devices on the way, 2 here
    def ask(self, to, channel=0, hops=3):
        """what the package shows, in letters"""
        time.sleep(max(0, self.asked + 31 - time.time()))   # at() is not enough: the answer before this one can be late
        self.asked = time.time()
        self.shown.clear()
        num = to if isinstance(to, (int, str)) else to.num
        try: self.app.sendTraceRoute(num, hops, channel)
        except Exception as e: return [f"{type(e).__name__}: {e}"]
        out = "\n".join(self.shown)
        for d in self.world.line: out = re.sub(f"!?{d.num:08x}", d.letter, out)
        return out.split("\n")

class Stock(Device):
    def start(self): self.run(STOCK, "-s", "-d", self.dir, "-p", str(self.port), "-h", str({"A": 501, "X": 502, "B": 503}[self.letter]))
    starts = 0
    def line(self, l):
        self.starts += " S:B:" in l
        i = l.find("AIR ")
        if i >= 0: self.frame(l[i + 4:].strip())
    def deliver(self):
        while True:
            end, h = self.air.get()
            time.sleep(max(0, end - time.time()))       # stock takes it as heard at once
            if self.app: self.app.sendData(bytes.fromhex(h), destinationId="^all", portNum=portnums_pb2.PortNum.SIMULATOR_APP, wantAck=False)
    def setup(self):
        self.start(); self.connect()
        n = self.app.localNode
        for i, (name, key) in enumerate([("Family", FAMILY)] + [("Secret", SECRET)] * (self.letter != "X"), 1):
            n.channels[i].settings.name, n.channels[i].settings.psk, n.channels[i].role = name, key, channel_pb2.Channel.Role.SECONDARY
            n.writeChannel(i); time.sleep(0.7)
        n.setOwner(NAMES[self.letter], self.letter); time.sleep(0.7)
        n.localConfig.lora.region = config_pb2.Config.LoRaConfig.RegionCode.US
        n.localConfig.lora.use_preset = True
        old, self.app = self.app, None
        before = self.starts
        n.writeConfig("lora")                           # it starts again, some seconds later
        for _ in range(100):
            if self.starts > before: break
            time.sleep(0.2)
            if self.p.poll() is not None: self.start()
        try: old.close()
        except Exception: pass
        time.sleep(1); self.connect()

class Ours(Device):
    def start(self): self.run(HOST, str(self.port), self.dir, stdin=subprocess.PIPE); self.said, self.later = queue.Queue(), []
    def line(self, l):
        if l.startswith("air "): self.frame(l[4:])
        elif l.startswith("said "): self.later.append(l[5:])
        else: self.said.put(l)
    def do(self, line):
        out = []
        with self.lock:
            self.p.stdin.write(line + "\n"); self.p.stdin.flush()
            while (s := self.said.get(timeout=20)) not in ("ok", "err"): out.append(s)
        return out
    def deliver(self):
        while True: self.do("hear " + self.air.get()[1])       # it hears it for as long as it takes
    def setup(self):
        self.lock = threading.Lock()
        self.start()
        while self.said.get(timeout=20) != "ready": pass
        s = apponly_pb2.ChannelSet(); s.settings.add(name="Family", psk=FAMILY)
        got = self.do("console channel add https://meshtastic.org/e/?add=true#" + base64.urlsafe_b64encode(s.SerializeToString()).decode().rstrip("="))
        assert got == ["[ok] 1 channel added"], got
        self.connect()

class World:
    def __init__(self, name, middle, port):
        self.name, self.mute, self.line = name, False, []
        for i, (letter, kind) in enumerate((("A", Stock), ("X", middle), ("B", Stock))): self.line.append(kind(self, letter, port + i))
        self.A, self.X, self.B = self.line

def noted(notification, interface): [d.notes.append(notification) for d in every if d.app is interface]
pub.subscribe(noted, "meshtastic.clientNotification")

def both(what):
    """the same in both worlds at the same time"""
    out = [None, None]
    def one(i, w): out[i] = what(w)
    ts = [threading.Thread(target=one, args=(i, w)) for i, w in enumerate(worlds)]
    for t in ts: t.start()
    for t in ts: t.join()
    return out
def same(what, name, want):
    stock, ours = both(what)
    check(stock == ours and (want is None or stock == want), f"{name}: {' / '.join(map(str, ours))}", f"\n      stock: {stock}")
def there_and_back(*way):
    def f(w): return " --> ".join([w[0]] + [f"{x} (6.0dB)" if x != "Unknown" else "ffffffff (?dB)" for x in w[1:]])
    return ["Route traced towards destination:", f(way), "Route traced back to us:", f(way[::-1])]
began = 0
def at(s): time.sleep(max(0, began + s - time.time()))

worlds = [World("stock", Stock, PORT + 10 * PART), World("ours", Ours, PORT + 10 * PART + 5)]
ts = {d: threading.Thread(target=d.setup) for d in every}
for d in every:                                         # X first: the others introduce themselves only once
    if d.letter == "X": ts[d].start()
for d in every:
    if d.letter == "X": ts[d].join()
for d in every:
    if d.letter == "A": ts[d].start()
time.sleep(6)                                           # A, and X passing that on
for d in every:
    if d.letter == "B": ts[d].start()
for t in ts.values(): t.join()
for _ in range(20):
    if all(w.X.app.nodesByNum.get(d.num, {}).get("user", {}).get("longName") == NAMES[d.letter] for w in worlds for d in (w.A, w.B)): break
    time.sleep(0.5)
else: check(False, "everybody has introduced themselves", [w.X.app.nodesByNum.get(d.num) for w in worlds for d in (w.A, w.B)])
print(f"      ready after {time.time() - born:.0f} s", flush=True)
time.sleep(3)                                           # the last relays of that
began = time.time()

X = worlds[1].X
def notes(w, *ask):                                 # refused by the device itself: nothing goes out (but for an acknowledgement, with 0 hops)
    w.X.notes.clear(); n = len(w.X.sent)
    w.X.app.sendData(mesh_pb2.RouteDiscovery(), destinationId=ask[0], portNum=portnums_pb2.PortNum.TRACEROUTE_APP, wantResponse=True, hopLimit=3)
    time.sleep(2)
    return [(x.level, bool(x.reply_id), bool(x.message)) for x in w.X.notes] + [f"{sum(f[12] & 7 > 0 and f[4:8] == w.X.num.to_bytes(4, 'little') for _, f in w.X.sent[n:])} sent"]
if PART == 0:
    abx, bxa = there_and_back("A", "X", "B"), there_and_back("B", "X", "A")
    same(lambda w: w.A.ask(w.B), "A asks B over X", abx);                         at(10)
    same(lambda w: w.B.ask(w.A), "B asks A over X", bxa);                         at(20)
    same(lambda w: w.X.ask(w.A), "X asks A, from the app", there_and_back("X", "A")); at(31)
    same(lambda w: w.A.ask(w.B, 1), "A asks B on the private channel", abx);      at(41)
    same(lambda w: w.B.ask(w.A, 1), "B asks A on the private channel", bxa);      at(51)
    same(lambda w: w.X.ask(w.B, 1), "X asks B on the private channel", there_and_back("X", "B"))
elif PART == 1:
    n = len(X.sent)
    same(lambda w: w.A.ask(w.B, 2), "A asks B on a channel X does not know", None); at(10)
    same(lambda w: w.B.ask(w.A, 2), "B asks A on it", None)
    heard = {f[16:] for d in (worlds[1].A, worlds[1].B) for _, f in d.sent}
    through = [f for _, f in X.sent[n:] if f[4:8] != X.num.to_bytes(4, "little")]
    check(len(through) >= 4 and all(f[16:] in heard for f in through), "...X passed that on byte for byte", len(through))
    at(20)
    X.later.clear()
    said = X.do("console trace Bob")
    for _ in range(40):
        if len(X.later) >= 6: break
        time.sleep(0.25)
    check(X.later == ["[ok] the way there:", "  This T-Deck", "  > Bob (6 dB, good)", "the way back:", "  Bob", "  > This T-Deck (6 dB, good)"],
          "X asks B, from the console", said, X.later)
    at(31)
    same(lambda w: w.A.ask(w.X), "A asks X", there_and_back("A", "X"));           at(41)
    same(lambda w: w.B.ask(w.X, 1), "B asks X on the private channel", there_and_back("B", "X")); at(47)
    for w in worlds: w.mute = True
    same(lambda w: w.X.ask(w.B), "nobody hears X", ["Traceroute failed: MAX_RETRANSMIT"])
else:
    # a device X has only heard on the private channel. Stock would ask for it in public; ours never does
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    eve, pid = 0xEE000001, 0x7001
    d = mesh_pb2.Data(portnum=portnums_pb2.PortNum.TEXT_MESSAGE_APP, payload=b"hi")
    x = 0
    for c in b"Family" + FAMILY: x ^= c
    for pid in range(pid, pid + 6):                     # another one can be on the air just then: until X passes it on
        e = Cipher(algorithms.AES(FAMILY), modes.CTR(pid.to_bytes(8, "little") + eve.to_bytes(4, "little") + bytes(4))).encryptor()
        X.do("hear " + (b"\xff\xff\xff\xff" + eve.to_bytes(4, "little") + pid.to_bytes(4, "little") + bytes([0x63, x, 0, 1]) + e.update(d.SerializeToString())).hex())
        end = time.time() + 5
        while time.time() < end and not any(f[4:8] == eve.to_bytes(4, "little") for _, f in X.sent): time.sleep(0.1)
        if time.time() < end: break
    else: check(False, "X hears a device on the private channel")
    def out(): return [f for _, f in X.sent[n:] if f[0:4] == eve.to_bytes(4, "little") and f[4:8] == X.num.to_bytes(4, "little")]
    time.sleep(1); n = len(X.sent)
    began = time.time() - 1                             # the next one in 30 s at the earliest
    X.app.sendData(mesh_pb2.RouteDiscovery(), destinationId=eve, portNum=portnums_pb2.PortNum.TRACEROUTE_APP, wantResponse=True, hopLimit=3)
    time.sleep(4)
    check(out() and all(f[13] == x for f in out()), "a device known only from the private channel: the app's question goes out there", out())
    X.do("console channel remove 1")
    print("      channels now:", X.do("console channel"))
    at(33)
    same(lambda w: notes(w, "^all"), "an app asks everybody over relays: refused with a warning", [(30, True, True), "0 sent"])
    same(lambda w: w.X.ask(w.A), "X asks A, from the app", there_and_back("X", "A"))
    same(lambda w: notes(w, w.A.num), "...again too soon: refused with a warning", [(30, True, True), "0 sent"])
    at(70); n = len(X.sent)
    r = X.ask(eve)
    check(r == ["Traceroute failed: NO_CHANNEL"] and not out(), "...and nowhere once we have left it", r, out())

sys.stdout.flush()
for d in every: d.p.kill()
if fails: print("logs in", root)
else: shutil.rmtree(root, True)
sys.stdout.flush()
os._exit(fails != 0)
