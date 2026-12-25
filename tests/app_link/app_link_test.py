"""The official Meshtastic Python package as the phone app: it connects to our companion code,
reads the channels and sends and receives on them. What goes on the air is opened with the
package's protobufs and `cryptography`, not with our code. Run by run.sh."""
import base64, os, queue, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../sim"))
from gen_mt_channel_vectors import LORA, chash, crypt, frame, FROM
from meshtastic.protobuf import apponly_pb2, channel_pb2, mesh_pb2, portnums_pb2
from meshtastic.tcp_interface import TCPInterface
from pubsub import pub

PORT, fails = int(os.environ.get("PORT", 44031)), 0
K16, K32 = os.urandom(16), os.urandom(32)
CHANNELS = [("Family", K32), ("Trail", K16), ("Club", b"\x01")]


def check(ok, what):
    global fails
    print("ok  :" if ok else "FAIL:", what)
    fails += not ok


class Device:
    def __init__(self, path, data):
        self.p = subprocess.Popen([path, str(PORT), data], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.air, self.said, self.notes = queue.Queue(), queue.Queue(), []
        threading.Thread(target=self._read, daemon=True).start()
        while self.said.get(timeout=10) != "ready":
            pass

    def _read(self):
        for line in self.p.stdout:
            line = line.rstrip("\n")
            if line.startswith("air "):
                self.air.put(bytes.fromhex(line[4:]))
            elif line.startswith("note "):
                self.notes.append(line[5:])
            else:
                self.said.put(line)

    def do(self, line):
        """what it printed, and whether it worked"""
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        out = []
        while (s := self.said.get(timeout=10)) not in ("ok", "err"):
            out.append(s)
        return out, s == "ok"

    def sent(self, text, wait=3.0):
        """the frame with this text and the channels whose key opens it"""
        end = time.time() + wait
        while time.time() < end:
            try:
                f = self.air.get(timeout=0.2)
            except queue.Empty:
                continue
            sender, pid, names = int.from_bytes(f[4:8], "little"), int.from_bytes(f[8:12], "little"), []
            for name, psk in [("", b"\x01")] + CHANNELS:
                d = mesh_pb2.Data()
                try:
                    d.ParseFromString(crypt(psk, sender, pid, f[16:]))
                except Exception:
                    continue
                if d.portnum == portnums_pb2.TEXT_MESSAGE_APP and d.payload.decode(errors="replace") == text and f[13] == chash(name, psk):
                    names.append(name or "LongFast")
            if names:
                return names
        return []


def link(name, psk):
    s = apponly_pb2.ChannelSet()
    s.settings.add(name=name, psk=psk)
    s.lora_config.CopyFrom(LORA(use_preset=True, region=LORA.RegionCode.US, hop_limit=3, tx_enabled=True))
    return "https://meshtastic.org/e/?add=true#" + base64.urlsafe_b64encode(s.SerializeToString()).decode().rstrip("=")


def table(app):
    return [(c.index, c.role, c.settings.name, c.settings.psk) for c in app.localNode.channels if c.role != channel_pb2.Channel.Role.DISABLED]


def main():
    with tempfile.TemporaryDirectory() as data:
        dev = Device(sys.argv[1], data)
        for name, psk in CHANNELS:
            out, _ = dev.do("console channel add " + link(name, psk))
            check(out == ["[ok] 1 channel added"], f"our console takes the official link of {name}")
        got = queue.Queue()
        def heard(packet, interface):           # pubsub keeps a weak reference: no lambda here
            got.put(packet)
        pub.subscribe(heard, "meshtastic.receive.text")
        app = TCPInterface("127.0.0.1", portNumber=PORT)
        try:
            P, S = channel_pb2.Channel.Role.PRIMARY, channel_pb2.Channel.Role.SECONDARY
            t = table(app)
            check([(i, r) for i, r, _, _ in t] == [(0, P), (1, S), (2, S), (3, S)], "the app sees LongFast as main channel and three others")
            check([n for _, _, n, _ in t[1:]] == [n for n, _ in CHANNELS], "with their names, under the right numbers")
            check(t[0][3] == b"\x01", "LongFast has the public key")
            check([k for _, _, _, k in t[1:]] == [K32, K16, b"\x01"], "and with their keys, so that the app can share them")

            for i, name in enumerate(["LongFast"] + [n for n, _ in CHANNELS]):
                app.sendText(f"from the app {i}", channelIndex=i)
                check(dev.sent(f"from the app {i}") == [name], f"sent by the app on {i}: only {name} can read it")
            for i, (name, psk) in enumerate([("", b"\x01")] + CHANNELS):
                _, ok = dev.do("hear " + frame(name, psk, 0x7000 + i, f"over the air {i}").hex())
                p = got.get(timeout=5)
                check(ok and p["decoded"]["text"] == f"over the air {i}" and p.get("channel", 0) == i and p["from"] == FROM, f"a message on {name or 'LongFast'} reaches the app under number {i}")
            _, ok = dev.do("hear " + frame("Other", os.urandom(32), 0x7100, "not for us").hex())
            check(not ok and got.empty(), "a channel we are not in reaches nobody")
            for i in (1, 2):
                dev.do(f"text {i} typed here {i}")
                check(dev.sent(f"typed here {i}") == [CHANNELS[i - 1][0]], f"typed on the device in {CHANNELS[i - 1][0]}: only there")

            app.sendText("nowhere", channelIndex=5)
            check(dev.sent("nowhere", 1.5) == [], "a number without a channel: nothing is sent")
            # the app does not know yet that the channel was removed
            dev.do("console channel remove 1")
            app.sendText("for the family", channelIndex=1)
            check(dev.sent("for the family", 1.5) == [], "a channel that was removed meanwhile: nothing is sent")
            # another one in its place, before the app has read the list again
            dev.do("console channel add " + link("New", os.urandom(16)))
            app.sendText("still for the family", channelIndex=1)
            check(dev.sent("still for the family", 1.5) == [], "another channel under the same number: nothing is sent")
            app.sendText("back to all", channelIndex=0)
            check(dev.sent("back to all") == ["LongFast"], "LongFast still works")
        finally:
            app.close()
        app = TCPInterface("127.0.0.1", portNumber=PORT)
        try:
            check([n for _, _, n, _ in table(app)][1:] == ["New", "Trail", "Club"], "connected again: the app has the new list")
            app.sendText("on trail", channelIndex=2)
            check(dev.sent("on trail") == ["Trail"], "and sends on it")
            c = app.localNode.localConfig.lora
            check(c.use_preset and c.modem_preset == 0 and c.channel_num == 0 and c.region == 1, "the app sees the preset LongFast")
        finally:
            app.close()
        dev.do("console preset LongTurbo")
        dev.do("console slot 51")
        app = TCPInterface("127.0.0.1", portNumber=PORT)
        try:
            c = app.localNode.localConfig.lora
            check(c.use_preset and c.modem_preset == LORA.ModemPreset.LONG_TURBO and c.channel_num == 51, "and another one with its frequency slot")
            time.sleep(0.5)                      # it still greets the device in the background
        finally:
            app.close()
        dev.p.kill()


if __name__ == "__main__":
    main()
    print("APP LINK: %d FAILED" % fails if fails else "APP LINK: all passed")
    sys.exit(fails != 0)
