"""The official Meshtastic firmware on each radio preset: both sides use the same frequency, slot and
waits, and read each other on the public and on private channels.

  python tests/app_link/stock_presets_test.py <host> <meshtasticd> [first port, 44100] [preset ...]

host and meshtasticd as for stock_firmware_test.py. Four presets run at a time, each with a device of its own.
The simulated radio has no frequency: what both would tune to is compared from what they say.
"""
import base64, os, queue, re, shutil, subprocess, sys, tempfile, threading, time
from meshtastic.protobuf import apponly_pb2, channel_pb2, config_pb2, portnums_pb2
from meshtastic.tcp_interface import TCPInterface

LORA = config_pb2.Config.LoRaConfig
NAMES = {"LongFast": "LONG_FAST", "LongTurbo": "LONG_TURBO", "LongModerate": "LONG_MODERATE", "LongSlow": "LONG_SLOW", "MediumFast": "MEDIUM_FAST",
         "MediumSlow": "MEDIUM_SLOW", "ShortFast": "SHORT_FAST", "ShortSlow": "SHORT_SLOW", "ShortTurbo": "SHORT_TURBO"}
BY_HAND = {"LongSlow": 200, "ShortTurbo": 52, "MediumFast": 7}       # these also with a frequency slot set by hand


class Ours:
    def __init__(self, host, port, data):
        self.said, self.air = queue.Queue(), queue.Queue()
        self.p = subprocess.Popen([host, str(port), data], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        threading.Thread(target=self._read, daemon=True).start()
        while self.said.get(timeout=20) != "ready":
            pass

    def _read(self):
        for line in self.p.stdout:
            line = line.rstrip("\n")
            self.air.put(line[4:]) if line.startswith("air ") else self.said.put(line)

    def do(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        out = []
        while (s := self.said.get(timeout=20)) not in ("ok", "err"):
            out.append(s)
        return out


class Stock:
    def __init__(self, path, port, data):
        self.path, self.port, self.data, self.lines, self.air, self.app, self.p = path, port, data, [], queue.Queue(), None, None
        self.start()

    def start(self):
        self.p = subprocess.Popen([self.path, "-s", "-d", self.data, "-p", str(self.port), "-h", str(self.port)], cwd=self.data,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        threading.Thread(target=self._read, args=(self.p,), daemon=True).start()
        for _ in range(60):
            try:
                self.app = TCPInterface("127.0.0.1", portNumber=self.port)
                return
            except OSError:
                time.sleep(0.3)
        raise SystemExit("the official firmware does not answer")

    def _read(self, p):
        for line in p.stdout:
            self.lines.append(line)
            i = line.find("AIR ")
            if i >= 0:
                self.air.put(line[i + 4:].strip())

    def again(self):
        """it saved and wants to restart: do that for it"""
        try:
            self.app.close()
        except Exception:
            pass
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        self.lines.clear()
        self.start()

    def radio(self):
        """what it tuned to last: slot, MHz, how many slots, the unit of its waits"""
        t = "".join(self.lines)
        return [re.findall(p, t)[-1] for p in (r"channel_num: (\d+)", r"Radio freq=([\d.]+)", r"numChannels: (\d+)", r"Slot time: (\d+)")]


def one(host, stock_path, name, port):
    fails = 0

    def check(ok, what):
        nonlocal fails
        print("ok  :" if ok else "FAIL:", f"{name}: {what}", flush=True)
        fails += not ok

    d1, d2 = tempfile.mkdtemp(), tempfile.mkdtemp()
    ours, stock = Ours(host, port, d1), Stock(stock_path, port + 1, d2)
    got = queue.Queue()
    try:
        def lora(slot):
            c = stock.app.localNode.localConfig.lora
            c.region, c.use_preset, c.modem_preset, c.channel_num = LORA.RegionCode.US, True, LORA.ModemPreset.Value(NAMES[name]), slot
            stock.app.localNode.writeConfig("lora")
            time.sleep(2.5)
            stock.again()

        def same(what):
            slot, mhz, slots, unit = stock.radio()
            say = ours.do("console slot")[-1]
            m = re.search(r"frequency slot (\d+).*, ([\d.]+) MHz", say)
            check(m and m[1] == slot and abs(float(m[2]) - float(mhz)) < 0.0006, f"{what}: both on slot {slot} of {slots}, {mhz} MHz")
            check(ours.do("wait") == [unit], f"{what}: the same unit for the waits, {unit} ms")

        lora(0)
        ours.do("console preset " + name)
        same("automatic")
        for nm, k in (("Family", os.urandom(32)), ("Trail", os.urandom(16)), ("Club", b"\x01"), ("", os.urandom(16))):
            s = apponly_pb2.ChannelSet()
            s.settings.add(name=nm, psk=k)
            assert ours.do("console channel add https://meshtastic.org/e/?add=true#" + base64.urlsafe_b64encode(s.SerializeToString()).decode())[0] == "[ok] 1 channel added"
        n = stock.app.localNode
        for i in range(1, 5):
            link = ours.do(f"link {i}")[0]
            s = apponly_pb2.ChannelSet.FromString(base64.urlsafe_b64decode(link.split("#")[1] + "==="))
            if i == 1:
                check(s.lora_config.modem_preset == LORA.ModemPreset.Value(NAMES[name]) and s.lora_config.use_preset and s.lora_config.region == 1 and
                      str(s.lora_config.channel_num) == stock.radio()[0], "our link says preset and slot")
            c = n.channels[i]
            c.settings.CopyFrom(s.settings[0])
            c.role = channel_pb2.Channel.Role.SECONDARY
            n.writeChannel(i)
            time.sleep(0.3)
        time.sleep(1)
        while not stock.air.empty():
            stock.air.get()
        chans = ["the public channel", "Family", "Trail", "Club", "a channel without a name"]
        for i, nm in enumerate(chans):
            time.sleep(2.3)                                       # it takes one text in 2 s from an app
            text, ok, end = f"stock says {i}", False, time.time() + 25
            stock.app.sendText(text, channelIndex=i)
            while time.time() < end and not ok:
                try:
                    ours.do("hear " + stock.air.get(timeout=1))
                except queue.Empty:
                    continue
                ok = ours.do(f"last {i}") == [text]
            check(ok, f"we read it on {nm}")

        def heard(packet, interface):
            if interface is stock.app:
                got.put((packet["decoded"].get("text"), packet.get("channel", 0)))
        from pubsub import pub
        pub.subscribe(heard, "meshtastic.receive.text")
        for i, nm in enumerate(chans):
            while not ours.air.empty():
                ours.air.get()
            ours.do(f"text {i} we say {i}")
            stock.app.sendData(bytes.fromhex(ours.air.get(timeout=5)), destinationId="^all", portNum=portnums_pb2.PortNum.SIMULATOR_APP, wantAck=False)
            r = None
            try:
                while r is None or r[0] != f"we say {i}":
                    r = got.get(timeout=8)
            except queue.Empty:
                r = None
            check(r == (f"we say {i}", i), f"it reads us on {nm}")
        url = stock.app.localNode.getURL(includeAll=True)
        other = ours.do("console preset " + ("LongFast" if name != "LongFast" else "LongTurbo")) and ours.do("console channel remove 1") and ours.do("console channel add " + url)
        check(other[0] == "[ok] 1 channel added" and other[1:] == [f"that mesh is not heard until you type: mt preset {name}"], f"its link, taken on another preset: {other[1:]}")
        ours.do("console preset " + name)
        ours.do("console channel remove 1")
        check(ours.do("console channel add " + url) == ["[ok] 1 channel added"], "its link, taken on the same preset")
        if name in BY_HAND:
            lora(BY_HAND[name])
            ours.do(f"console slot {BY_HAND[name]}")
            same("by hand")
    finally:
        stock.p.kill()
        ours.p.kill()
        shutil.rmtree(d1, True)
        shutil.rmtree(d2, True)
    return fails


if __name__ == "__main__":
    host, stock_path = map(os.path.abspath, sys.argv[1:3])
    if len(sys.argv) > 4 and sys.argv[4] == "one":
        r = one(host, stock_path, sys.argv[5], int(sys.argv[3]))
        sys.stdout.flush()
        os._exit(r != 0)
    port, todo, running, bad = int(sys.argv[3]) if len(sys.argv) > 3 else 44100, sys.argv[4:] or list(NAMES), [], []
    for i, name in enumerate(todo):
        while len(running) == 4:
            running = [r for r in running if r[1].poll() is None or (bad.append(r[0]) if r[1].returncode else None)]
            time.sleep(0.2)
        running.append((name, subprocess.Popen([sys.executable, __file__, host, stock_path, str(port + 2 * i), "one", name])))
    for name, p in running:
        if p.wait():
            bad.append(name)
    print("STOCK PRESETS:", f"FAILED: {', '.join(bad)}" if bad else f"all passed, {len(todo)} presets")
    sys.exit(bool(bad))
