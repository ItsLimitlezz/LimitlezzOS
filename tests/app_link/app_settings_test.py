"""Settings changed by the official Meshtastic Python package: all that is allowed is written and
read back, all the rest is refused with a reason, and a change that breaks off changes nothing.
Run by run.sh, after app_link_test.py."""
import os, queue, sys, tempfile, time
import app_link_test as base
from app_link_test import Device, chash, crypt, FROM, LORA
from meshtastic.protobuf import admin_pb2, channel_pb2, config_pb2, mesh_pb2, module_config_pb2, portnums_pb2
from meshtastic.tcp_interface import TCPInterface

A, R, Role = admin_pb2.AdminMessage, mesh_pb2.Routing.Error, channel_pb2.Channel.Role
K1, K2, K3 = os.urandom(32), os.urandom(16), os.urandom(32)
fails = 0
base.PORT += 3                              # app_link_test.py runs at the same time


def check(ok, what):
    global fails
    print("ok  :" if ok else "FAIL:", what)
    fails += not ok


class App(TCPInterface):
    """keeps what the package only prints or throws away"""

    def __init__(self):
        self.notices, self.frames, self.answers = [], [], {}
        super().__init__("127.0.0.1", portNumber=base.PORT)

    def _handleFromRadio(self, raw):
        f = mesh_pb2.FromRadio()
        f.ParseFromString(raw)
        self.frames.append(f)
        if f.HasField("clientNotification"):
            self.notices.append(f.clientNotification.message)
        if f.packet.decoded.portnum == portnums_pb2.ROUTING_APP:
            r = mesh_pb2.Routing()
            r.ParseFromString(f.packet.decoded.payload)
            self.answers[f.packet.decoded.request_id] = r.error_reason
        super()._handleFromRadio(raw)

    def ask(self, **kw):
        """one admin request: the error in its answer, and the text for the user"""
        self.notices.clear()
        self.frames.clear()
        raw = kw.pop("raw", None)
        p = self.sendData(raw if raw is not None else A(**kw), self.myInfo.my_node_num, portNum=portnums_pb2.ADMIN_APP, wantAck=kw != {} or raw is not None, wantResponse=True)
        end = time.time() + 5
        while p.id not in self.answers and time.time() < end:
            time.sleep(0.01)
        time.sleep(0.08)                    # what is in force now comes after the answer
        return self.answers.get(p.id), self.notices[-1] if self.notices else None

    def conf(self):
        return self.localNode.localConfig


def fresh():
    """connects again: only what the device says counts, not the app's own copy"""
    return App()


def channels(app):
    return [(c.index, c.settings.name, c.settings.psk) for c in app.localNode.channels if c.role == Role.SECONDARY]


def chan(i, name="", psk=b"", role=Role.SECONDARY, **kw):
    c = channel_pb2.Channel(index=i, role=role)
    c.settings.name, c.settings.psk = name, psk
    for k, v in kw.items():
        if k in ("is_muted", "position_precision"):
            setattr(c.settings.module_settings, k, v)
        else:
            setattr(c.settings, k, v)
    return c


def state(dev):
    v = dev.do("state")[0][0].split("|")
    return dict(long=v[0], short=v[1], tx=int(v[2]), h24=v[3] == "1", contacts=int(v[4]), muted=int(v[5]), time=int(v[6]))


def hear_node(dev, num, name):
    u = mesh_pb2.User(id="!%08x" % num, long_name=name, short_name="ZZ")
    d = mesh_pb2.Data(portnum=portnums_pb2.NODEINFO_APP, payload=u.SerializeToString())
    pid = 0x9000 + (num & 0xFF)
    head = b"".join(v.to_bytes(4, "little") for v in (0xFFFFFFFF, num, pid)) + bytes([0x63, chash("", b"\x01"), 0, num & 255])
    dev.do("hear " + (head + crypt(b"\x01", num, pid, d.SerializeToString())).hex())


def written(dev, app):
    print("-- what can be changed")
    n = app.localNode
    dev.notes.clear()
    # as the package does it itself
    n.setOwner("Trail Deck é", "TD1")
    time.sleep(0.4)
    s = state(dev)
    check((s["long"], s["short"]) == ("Trail Deck é", "TD1"), "both names")
    check(dev.notes == ["name"], f"with a note on the T-Deck {dev.notes}")
    check(app.ask(set_owner=mesh_pb2.User(long_name="Only long"))[0] == R.NONE and state(dev)["short"] == "TD1", "the long name alone, the short one stays")
    check(app.ask(set_owner=mesh_pb2.User(long_name="x" * 23, short_name="ABCD"))[0] == R.NONE and state(dev)["long"] == "x" * 23, "the longest names that fit")

    n.localConfig.lora.tx_power = 8
    n.writeConfig("lora")
    time.sleep(0.4)
    check(state(dev)["tx"] == 1, "transmit power 8 dBm")
    for dbm, idx in ((2, 0), (17, 2), (22, 3), (2, 0), (0, 3)):
        c = config_pb2.Config(lora=app.conf().lora)
        c.lora.tx_power = dbm
        err, _ = app.ask(set_config=c)
        told = [f.config.lora.tx_power for f in app.frames if f.config.HasField("lora")]
        check(err == R.NONE and state(dev)["tx"] == idx and told == [[2, 8, 17, 22][idx]], f"transmit power {dbm}: the app is told {told}")
    n.localConfig.lora.tx_power = 22
    n.localConfig.display.use_12h_clock = False
    n.writeConfig("display")
    time.sleep(0.4)
    check(state(dev)["h24"], "the 24-hour clock")
    dev.notes.clear()
    check(app.ask(set_config=config_pb2.Config(display=app.conf().display))[0] == R.NONE and not dev.notes, "the same again: fine, and no note")

    print("-- channels")
    dev.notes.clear()
    check(app.ask(set_channel=chan(1, "Family", K1))[0] == R.NONE, "a private one with 32 bytes")
    check(app.ask(set_channel=chan(2, "Trail", K2, is_muted=True))[0] == R.NONE, "one with 16 bytes, muted")
    check(app.ask(set_channel=chan(4, "Club", b"\x01", id=77, channel_num=3))[0] == R.NONE, "one with a public key, leaving a gap")
    check(state(dev)["muted"] == 1 and dev.notes[0] == "channels", f"notes: {dev.notes}")
    app.close()
    app = fresh()
    check(channels(app) == [(1, "Family", K1), (2, "Trail", K2), (4, "Club", b"\x01")], "read back with names, keys and numbers")
    check(app.localNode.channels[2].settings.module_settings.is_muted, "and that one is muted")
    check(app.localNode.getURL().startswith("https://meshtastic.org/e/#"), "the app can make its share link")
    c = app.conf()
    check((c.lora.tx_power, c.display.use_12h_clock) == (22, False), "power and clock are read back")
    check(not c.security.is_managed and c.bluetooth.mode == config_pb2.Config.BluetoothConfig.RANDOM_PIN, "the app may edit, and knows of the PIN")
    app.sendText("now to trail", channelIndex=2)
    base.CHANNELS[:] = [("Family", K1), ("Trail", K2), ("Club", b"\x01"), ("Family 2", K3)]
    check(dev.sent("now to trail") == ["Trail"], "sent there at once, without reading the channels again")

    # another name and key: another channel, the old chat stays
    dev.do("text 1 before the change")
    dev.sent("before the change")
    check(app.ask(set_channel=chan(1, "Family 2", K3))[0] == R.NONE, "name and key of one changed")
    chats = dev.do("chats")[0]
    check(sorted(chats) == ["Club|", "Family 2|", "Family|before the change", "Trail|"], f"its old chat stays to be read, the new one is empty {chats}")
    check(not any(f.rebooted for f in app.frames), "the app is not told to read everything again")
    app.sendText("to the new one", channelIndex=1)
    check(dev.sent("to the new one") == ["Family 2"], "what the app sends goes to the new one only")
    # removing: apps write the ones behind it one slot lower
    app.localNode.deleteChannel(1)
    app.frames.clear()
    app.sendText("too early", channelIndex=3)
    time.sleep(2.6)
    check(not any(f.rebooted for f in app.frames), "it knows them all: nothing to read again")
    app.close()
    app = fresh()
    check([x[1] for x in channels(app)] == ["Trail", "Club"], f"one removed as the package does it: {[x[:2] for x in channels(app)]}")
    check(state(dev)["muted"] == 1 and app.localNode.channels[1].settings.module_settings.is_muted, "the muted one moved, and is still muted")

    print("-- nodes and time")
    hear_node(dev, FROM, "A neighbour")
    check(app.ask(set_favorite_node=FROM)[0] == R.NONE and state(dev)["contacts"] == 1, "favourite")
    check(app.ask(remove_favorite_node=FROM)[0] == R.NONE and state(dev)["contacts"] == 0, "no favourite any more")
    check(app.ask(toggle_muted_node=FROM)[0] == R.NONE and state(dev)["muted"] == 2, "a chat muted")
    check(app.ask(toggle_muted_node=FROM)[0] == R.NONE and state(dev)["muted"] == 1, "and not muted")
    now = int(time.time())
    check(app.ask(set_time_only=now)[0] == R.NONE and abs(state(dev)["time"] - now) < 3, "the time")
    dev.notes.clear()
    check(app.ask(set_time_only=now + 5)[0] == R.NONE and not dev.notes, "a few seconds are no news")
    return app


def refused(dev, app):
    print("-- what is refused: an error, a reason, and nothing changes")
    was, table, cfg = state(dev), channels(app), config_pb2.Config
    lora, disp = app.conf().lora, app.conf().display

    def changed(section, **kw):
        c = cfg()
        getattr(c, section).CopyFrom(getattr(app.conf(), section))
        getattr(c, section).SetInParent()
        for k, v in kw.items():
            setattr(getattr(c, section), k, v)
        return dict(set_config=c)

    wrong = {
        "another power": changed("lora", tx_power=30),
        "another region": changed("lora", region=LORA.RegionCode.EU_868),
        "another hop limit": changed("lora", hop_limit=5),
        "sending off": changed("lora", tx_enabled=False),
        "a preset we do not have": changed("lora", modem_preset=LORA.ModemPreset.VERY_LONG_SLOW),
        "a preset of later firmware": changed("lora", modem_preset=77),
        "a preset whose number ends like one of ours": changed("lora", modem_preset=256),
        "no preset": changed("lora", use_preset=False, bandwidth=250, spread_factor=11, coding_rate=5),
        "a frequency": changed("lora", override_frequency=915.0),
        "a frequency offset": changed("lora", frequency_offset=0.01),
        "slot 105 with LongFast": changed("lora", channel_num=105),
        "slot 53 with LongTurbo": changed("lora", modem_preset=LORA.ModemPreset.LONG_TURBO, channel_num=53),
        "a slot and hops at once": changed("lora", channel_num=20, hop_limit=7),
        "power and hops at once": changed("lora", tx_power=8, hop_limit=7),
        "screen time": changed("display", screen_on_secs=60),
        "the role": changed("device", role=cfg.DeviceConfig.Role.ROUTER),
        "node info period": changed("device", node_info_broadcast_secs=900),
        "how often the position is sent": changed("position", position_broadcast_secs=900),
        "smart position off": changed("position", position_broadcast_smart_enabled=False),
        "what is in a position": changed("position", position_flags=0),
        "GPS pins": changed("position", rx_gpio=5),
        "position settings and GPS at once": changed("position", gps_mode=1, position_flags=0),
        "a fixed position without a place": changed("position", fixed_position=True),
        "a place that is none": dict(set_fixed_position=mesh_pb2.Position()),
        "the place 0, 0": dict(set_fixed_position=mesh_pb2.Position(latitude_i=0, longitude_i=0, altitude=5)),
        "a place off the map": dict(set_fixed_position=mesh_pb2.Position(latitude_i=950000000, longitude_i=1)),
        "power saving": changed("power", is_power_saving=True),
        "Wi-Fi": changed("network", wifi_enabled=True, wifi_ssid="x"),
        "Bluetooth without a PIN": changed("bluetooth", mode=cfg.BluetoothConfig.NO_PIN),
        "Bluetooth off": changed("bluetooth", enabled=False),
        "a private key": changed("security", private_key=os.urandom(32)),
        "an admin key": dict(set_config=cfg(security=cfg.SecurityConfig(serial_enabled=True, admin_key=[os.urandom(32)]))),
        "the key of LongFast": dict(set_channel=chan(0, "", K1, Role.PRIMARY)),
        "LongFast without a key": dict(set_channel=chan(0, "", b"", Role.PRIMARY)),
        "the name of LongFast": dict(set_channel=chan(0, "Mine", b"\x01", Role.PRIMARY)),
        "LongFast off": dict(set_channel=chan(0, "", b"", Role.DISABLED)),
        "another main channel": dict(set_channel=chan(1, "Main", K1, Role.PRIMARY)),
        "LongFast once more": dict(set_channel=chan(3, "LongFast", b"\x01")),
        "a key of 5 bytes": dict(set_channel=chan(3, "Five", b"12345")),
        "a name of 12 letters": dict(set_channel=chan(3, "x" * 12, K1)),
        "a line break in a name": dict(set_channel=chan(3, "a\nb", K1)),
        "uplink": dict(set_channel=chan(3, "Up", K1, uplink_enabled=True)),
        "downlink": dict(set_channel=chan(3, "Down", K1, downlink_enabled=True)),
        "no name": dict(set_owner=mesh_pb2.User()),
        "a blank name": dict(set_owner=mesh_pb2.User(long_name="   ")),
        "a long name that does not fit": dict(set_owner=mesh_pb2.User(long_name="x" * 24)),
        "a short name that does not fit": dict(set_owner=mesh_pb2.User(short_name="ABCDE")),
        "ham mode": dict(set_owner=mesh_pb2.User(long_name="Ham", is_licensed=True)),
        "no messages": dict(set_owner=mesh_pb2.User(long_name="Mute", is_unmessagable=True)),
        "another role by the name": dict(set_owner=mesh_pb2.User(long_name="R", role=cfg.DeviceConfig.Role.ROUTER)),
        "MQTT": dict(set_module_config=module_config_pb2.ModuleConfig(mqtt=module_config_pb2.ModuleConfig.MQTTConfig(enabled=True))),
        "telemetry": dict(set_module_config=module_config_pb2.ModuleConfig(telemetry=module_config_pb2.ModuleConfig.TelemetryConfig(device_update_interval=60))),
        "a favourite nobody knows": dict(set_favorite_node=0x12345678),
        "itself as favourite": dict(set_favorite_node=app.myInfo.my_node_num),
        "an ignored node": dict(set_ignored_node=FROM),
        "a node taken off the list": dict(remove_by_nodenum=FROM),
        "a contact": dict(add_contact=admin_pb2.SharedContact(node_num=5)),
        "restart": dict(reboot_seconds=1),
        "switching off": dict(shutdown_seconds=1),
        "factory reset": dict(factory_reset_device=1),
        "reset of the settings": dict(factory_reset_config=1),
        "clearing the node list": dict(nodedb_reset=True),
        "deleting a file": dict(delete_file_request="/prefs/config.proto"),
        "firmware update": dict(reboot_ota_seconds=5),
        "the update mode": dict(enter_dfu_mode_request=True),
        "ham parameters": dict(set_ham_mode=admin_pb2.HamParameters(call_sign="X")),
        "a ringtone": dict(set_ringtone_message="x"),
        "canned messages": dict(set_canned_message_module_messages="a|b"),
    }
    dev.notes.clear()
    for what, kw in wrong.items():
        err, why = app.ask(**kw)
        ok = err not in (None, R.NONE) and bool(why) and state(dev) | {"time": 0} == was | {"time": 0}
        check(ok, f"{what}: {R.Name(err) if err is not None else 'no answer'}, \"{why}\"")
    for what, word in (("no preset", "only has presets"), ("another region", "region US"), ("a frequency", "no frequency of your own")):
        check(word in (app.ask(**wrong[what])[1] or ""), f"{what}: the reason says it: \"{word}\"")
    # the app believes that its main channel has another key: what it sends there would be public
    app.ask(**wrong["the key of LongFast"])
    app.sendText("thought to be private", channelIndex=0)
    check(dev.sent("thought to be private", 1.0) == [], "after a refused key for LongFast the app cannot send there")
    app.ask(set_channel=chan(1, "Refused", K1, uplink_enabled=True))
    app.sendText("to the refused one", channelIndex=1)
    check(dev.sent("to the refused one", 1.0) == [], "nor to a channel that was refused")
    app.frames.clear()
    time.sleep(2.6)
    check(any(f.rebooted for f in app.frames), "then it is told to read them again")
    app.sendText("public again", channelIndex=0)
    check(dev.sent("public again") == ["LongFast"], "and can send again")
    # an unknown field: 266 is not 10, the transmit power
    err, _ = app.ask(raw=raw_lora(lora, b"\xd0\x10\x01"))
    check(err not in (None, R.NONE), "a field nobody knows, whose number ends like one that is allowed")
    err, _ = app.ask(raw=raw_lora(lora, b"\x10\x86\x80\x80\x80\x10"))      # 2^32 + 6 is not 6, ShortFast
    check(err not in (None, R.NONE), "a preset number of more than 32 bits")
    check(app.ask(raw=b"\x8a\x02\x7f")[0] == R.BAD_REQUEST, "a message that breaks off")
    check(not dev.notes, f"no note on the T-Deck {dev.notes}")
    dev.do("nocard 1")
    err, why = app.ask(set_channel=chan(5, "Nowhere", K1))
    dev.do("nocard 0")
    check(err not in (None, R.NONE) and why, f"a card that is full: \"{why}\"")
    app.close()
    app = fresh()
    check(channels(app) == table and app.conf().lora == lora and app.conf().display == disp, "connected again: channels and settings are the same")
    return app


def raw_lora(lora, more):
    """LoRa settings with a field that the package cannot write"""
    c = lora.SerializeToString() + more
    c = b"\x32" + bytes([len(c)]) + c                              # Config.lora
    return b"\x92\x02" + bytes([len(c)]) + c                       # set_config


def together(dev, app):
    print("-- several changes at once")
    was, table = state(dev), channels(app)
    same = lambda: state(dev) | {"time": 0} == was | {"time": 0}
    dev.notes.clear()
    check(app.ask(commit_edit_settings=True)[0] == R.BAD_REQUEST, "an end without a beginning is an error")

    def some(power=2):
        c = config_pb2.Config(lora=app.conf().lora)
        c.lora.tx_power = power
        return [dict(set_owner=mesh_pb2.User(long_name="All or none", short_name="AON")), dict(set_config=c),
                dict(set_channel=chan(5, "Extra", K1)), dict(set_favorite_node=FROM)]

    def begin(items):
        return [app.ask(begin_edit_settings=True)[0]] + [app.ask(**k)[0] for k in items]

    check(begin(some()) == [R.NONE] * 5 and same() and not dev.notes, "begun: nothing is in force yet")
    app.close()
    app = fresh()
    check(channels(app) == table and same(), "the link broke in the middle: nothing changed")
    check(app.ask(commit_edit_settings=True)[0] == R.BAD_REQUEST and same(), "and it cannot be finished afterwards")

    begin(some())
    app.ask(set_config=config_pb2.Config(device=config_pb2.Config.DeviceConfig(role=2)))
    err, _ = app.ask(set_owner=mesh_pb2.User(long_name="After it"))
    check(err == R.BAD_REQUEST, "one was refused: so are the ones after it")
    err, why = app.ask(commit_edit_settings=True)
    check(err == R.BAD_REQUEST and same() and why, f"and the end: \"{why}\"")
    told = {f.config.lora.tx_power for f in app.frames if f.config.HasField("lora")}
    check(told == {22}, "the app is told what is in force")

    begin(some())
    dev.do("nocard 1")
    err, why = app.ask(commit_edit_settings=True)
    dev.do("nocard 0")
    check(err == R.BAD_REQUEST and same() and why, f"the card is full at the end: nothing changed, \"{why}\"")
    check(not dev.notes, "no note so far")

    begin(some())
    app.frames.clear()
    app.sendData(A(get_channel_request=6), app.myInfo.my_node_num, portNum=portnums_pb2.ADMIN_APP, wantResponse=True)
    time.sleep(0.2)
    answers = [A.FromString(f.packet.decoded.payload) for f in app.frames if f.packet.decoded.portnum == portnums_pb2.ADMIN_APP]
    check(len(answers) == 1 and not answers[0].get_channel_response.settings.name, "asked in between, it answers what is in force")
    err, _ = app.ask(commit_edit_settings=True)
    s = state(dev)
    check(err == R.NONE and (s["long"], s["short"], s["tx"], s["contacts"]) == ("All or none", "AON", 0, 1), "all of it is in force at the end")
    check(dev.notes == ["name, channels, transmit power, contacts"], f"one note for all: {dev.notes}")
    app.close()
    app = fresh()
    check((5, "Extra", K1) in channels(app) and app.conf().lora.tx_power == 2, "and is read back")
    # the package's own way
    n = app.localNode
    n.beginSettingsTransaction()
    n.setOwner("Package", "PKG")
    n.localConfig.lora.tx_power = 17
    n.writeConfig("lora")
    n.commitSettingsTransaction()
    time.sleep(0.6)
    s = state(dev)
    check((s["long"], s["short"], s["tx"]) == ("Package", "PKG", 2), "and as the package does it")
    # a share link with all channels, opened in the app: it writes every channel and the LoRa settings
    table = channels(app)
    dev.notes.clear()
    n.setURL(n.getURL())
    time.sleep(1.0)
    app.close()
    app = fresh()
    check([c[1:] for c in channels(app)] == [c[1:] for c in table] and state(dev)["tx"] == 2, f"the app's own link: the same channels {[c[:2] for c in channels(app)]}")
    return app


def lora(dev, app):
    print("-- preset and frequency slot")
    P = LORA.ModemPreset
    was = LORA()
    was.CopyFrom(app.conf().lora)           # the package changes its own with every answer

    def cfg(**kw):
        c = config_pb2.Config(lora=was)
        for k, v in kw.items():
            setattr(c.lora, k, v)
        return dict(set_config=c)

    def told():
        """what the device says it uses, each time it said so"""
        return [(f.config.lora.modem_preset, f.config.lora.channel_num) for f in app.frames if f.config.HasField("lora")]

    for what, kw, want, note in (
            ("a preset", dict(modem_preset=P.SHORT_FAST), (P.SHORT_FAST, 0), ["preset ShortFast"]),
            ("a slot", dict(modem_preset=P.SHORT_FAST, channel_num=20), (P.SHORT_FAST, 20), ["frequency slot 20"]),
            ("both", dict(modem_preset=P.LONG_SLOW, channel_num=208), (P.LONG_SLOW, 208), ["preset LongSlow, frequency slot 208"]),
            ("the automatic slot", dict(modem_preset=P.LONG_SLOW), (P.LONG_SLOW, 0), ["frequency slot automatic"]),
            ("the same again", dict(modem_preset=P.LONG_SLOW), (P.LONG_SLOW, 0), [])):
        dev.notes.clear()
        err, _ = app.ask(**cfg(**kw))
        time.sleep(1.2)                     # and not told a second time by the look at the settings
        check(err == R.NONE and told() == [want] and dev.notes == note, f"{what}: told once {told()}, noted {dev.notes}")
    app.ask(**cfg(modem_preset=P.LONG_SLOW, channel_num=30))
    app.ask(set_owner=mesh_pb2.User(long_name="Only the name"))
    c = config_pb2.Config(display=app.conf().display)
    app.ask(set_config=c)
    app.close()
    app = fresh()
    c = app.conf().lora
    check((c.modem_preset, c.channel_num) == (P.LONG_SLOW, 30), "another setting leaves preset and slot alone")
    app.ask(**cfg(modem_preset=P.LONG_SLOW))
    base.CHANNELS.append(("LongSlow", b"\x01"))
    app.sendText("on the new preset", channelIndex=0)
    check(dev.sent("on the new preset") == ["LongSlow"], "without a new connection the app sends there, under the name of the new preset")
    base.CHANNELS.pop()
    app.close()
    app = fresh()
    c = app.conf().lora
    check((c.use_preset, c.modem_preset, c.channel_num) == (True, P.LONG_SLOW, 0), "and it is read back")

    # an official device writes bandwidth and the like next to the preset, and its links do too
    err, _ = app.ask(**cfg(modem_preset=P.MEDIUM_FAST, bandwidth=250, spread_factor=9, coding_rate=5, sx126x_rx_boosted_gain=True))
    c = [f.config.lora for f in app.frames if f.config.HasField("lora")][-1]
    check(err == R.NONE and c.modem_preset == P.MEDIUM_FAST and not c.bandwidth, "the LoRa settings of an official device")
    err, why = app.ask(**cfg(modem_preset=P.MEDIUM_FAST, sx126x_rx_boosted_gain=False))
    check(err != R.NONE and why, f"the receiver's boost cannot be switched off: \"{why}\"")

    # together with other settings: all or none
    def both(slot=0):
        return [app.ask(**k)[0] for k in (dict(begin_edit_settings=True), dict(set_owner=mesh_pb2.User(long_name="With LoRa")), cfg(modem_preset=P.LONG_TURBO, channel_num=slot))]

    before = state(dev)["long"]
    dev.notes.clear()
    check(both() == [R.NONE] * 3 and not dev.notes, "begun")
    app.close()
    app = fresh()
    check(app.conf().lora.modem_preset == P.MEDIUM_FAST and state(dev)["long"] == before, "the link broke in the middle: still the old preset")
    check(both(53)[2] != R.NONE and app.ask(commit_edit_settings=True)[0] != R.NONE and state(dev)["long"] == before, "a slot that does not exist: nothing of it")
    both()
    app.ask(set_channel=chan(6, "Card", K1))
    dev.do("nocard 1")
    err, _ = app.ask(commit_edit_settings=True)
    dev.do("nocard 0")
    check(err != R.NONE and told()[-1][0] == P.MEDIUM_FAST and state(dev)["long"] == before and not dev.notes, "the card is full: still the old preset")
    both()
    err, _ = app.ask(commit_edit_settings=True)
    check(err == R.NONE and told() == [(P.LONG_TURBO, 0)] and dev.notes == ["name, preset LongTurbo"], f"both at the end: {dev.notes}")

    print("-- changed on the T-Deck while the app is connected")
    time.sleep(2.6)                         # the channel that was refused: the app reads everything again
    for line, want in (("console preset MediumSlow", (P.MEDIUM_SLOW, 0)), ("console slot 7", (P.MEDIUM_SLOW, 7)), ("console preset LongFast", None)):
        app.frames.clear()
        dev.do(line)
        time.sleep(1.2)
        check(len(told()) == 1 and (want is None or told() == [want]), f"{line[8:]}: the app is told once {told()}")
        check(not any(f.rebooted for f in app.frames), "without reading everything again")
    dev.do("console slot auto")
    app.frames.clear()
    time.sleep(1.2)
    app.frames.clear()
    time.sleep(1.2)
    check(not told(), "nothing changed: nothing is said")
    return app


def by_radio(dev, app):
    print("-- by radio")
    was = state(dev)
    d = mesh_pb2.Data(portnum=portnums_pb2.ADMIN_APP, payload=A(set_owner=mesh_pb2.User(long_name="Stranger")).SerializeToString())
    me, pid = app.myInfo.my_node_num, 0x9100
    head = b"".join(v.to_bytes(4, "little") for v in (me, FROM, pid)) + bytes([0x63, chash("", b"\x01"), 0, FROM & 255])
    dev.do("hear " + (head + crypt(b"\x01", FROM, pid, d.SerializeToString())).hex())
    time.sleep(0.3)
    check(state(dev)["long"] == was["long"], "a setting that comes over the air changes nothing")
    # the user changes a channel: that the app must read again
    app.frames.clear()
    dev.do("console channel remove 1")
    time.sleep(0.3)
    check(any(f.rebooted for f in app.frames), "a channel changed on the T-Deck: the app is told to read again")
    return app


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as data:
        dev = Device(sys.argv[1], data)
        app = App()
        try:
            for part in (written, refused, together, lora, by_radio):
                app = part(dev, app)
        finally:
            app.close()
            dev.p.kill()
    print("APP SETTINGS: %d FAILED" % fails if fails else "APP SETTINGS: all passed")
    sys.exit(fails != 0)
