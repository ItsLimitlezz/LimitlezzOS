"""Our own position, set by the official Meshtastic Python package: how precisely each channel may
know it, the fixed position in the order in which the Android, Apple and Python apps send it, and
the GPS switch. And what is over when the preset changes. Run by run.sh."""
import os, sys, tempfile, time
import app_settings_test as st
from app_settings_test import A, App, K1, K2, K3, R, chan, check, hear_node
from app_link_test import Device, chash, crypt, FROM, LORA
import app_link_test as base
from meshtastic.protobuf import config_pb2, mesh_pb2, portnums_pb2

base.PORT += 1                              # the other tests run at the same time
LAT, LON, ALT = 473769123, 85417456, 409
PLACE = mesh_pb2.Position(latitude_i=LAT, longitude_i=LON, altitude=ALT)
GPS, PHONE, TYPED = 1, 2, 3


class Dev(Device):
    def where(self):
        """(source, latitude, longitude), [bits per slot], the GPS switch"""
        at, bits, gps = self.do("where")[0][0].split("|")
        return tuple(int(x) for x in at.split()), [int(x) for x in bits.split()], int(gps)

    def shared(self, i):
        return self.where()[1][i]

    def frames(self, pid, seconds=0.5):
        """how many frames with this id go on the air from now on"""
        n, end = 0, time.time() + seconds
        while time.time() < end or not self.air.empty():
            try:
                n += int.from_bytes(self.air.get(timeout=0.1)[8:12], "little") == pid
            except Exception:
                pass
        return n


def said(app, i):
    """the precision that the device tells the app, after it has read the channels again"""
    app.close()
    app = App()
    return app, app.localNode.channels[i].settings.module_settings.position_precision


def reread(app):
    """the app is told that something is different, and reads it again, on the same connection"""
    end = time.time() + 8
    while time.time() < end:
        got = list(app.frames)
        at = next((i for i, f in enumerate(got) if f.rebooted), None)
        if at is not None and any(f.config_complete_id for f in got[at:]):
            time.sleep(0.1)
            return True
        time.sleep(0.05)
    return False


def twice(app, *asks):
    """the same wish again, as a user who has read the notice: both answers"""
    out = []
    for n in range(2):
        for kw in asks:
            a = app.ask(**kw)
        out.append(a)
        if not n:
            check(reread(app), "the app is told what is in force")
    return out


def public(bits):
    return dict(set_channel=chan(0, "", b"\x01", st.Role.PRIMARY, position_precision=bits))


def open_channels(dev, app):
    """more of our position where anyone can read it: the same wish twice"""
    print("-- channels that everyone can read")
    begin, commit = dict(begin_edit_settings=True), dict(commit_edit_settings=True)
    def moved(preset):
        c = config_pb2.Config(lora=app.conf().lora)
        c.lora.use_preset, c.lora.modem_preset, c.lora.channel_num = True, preset, 0
        return dict(set_config=c)
    P = config_pb2.Config.LoRaConfig.ModemPreset
    app.ask(**public(0))
    app.close(); app = App()
    dev.notes.clear()
    # "our region moved, scan this": the public channel with a precision, and the LoRa settings
    app.ask(**begin); app.ask(**public(13)); app.ask(**moved(P.MEDIUM_FAST))
    err, why = app.ask(**commit)
    check(err == R.NONE and dev.shared(0) == 0 and dev.notes == ["preset MediumFast"], f"a link with a new preset and a precision: only the preset {dev.notes}")
    check("nearby" in (why or "") and "MediumFast" in why and "once more" in why, f"the user is told: \"{why}\"")
    app.close(); app = App()
    err, why = app.ask(**public(13))
    check(err == R.NONE and dev.shared(0) == 0 and why, "a new connection in between: from the start")
    app.ask(**moved(P.LONG_FAST))
    app.close(); app = App()
    dev.notes.clear()
    a = twice(app, public(13))
    check([x[0] for x in a] == [R.NONE] * 2 and "LongFast" in a[0][1] and a[1][1] is None and dev.shared(0) == 13 and dev.notes == ["position sharing"], "the user asks for it twice: shared, with a note")
    app.frames.clear()
    a = app.ask(**public(14))
    check(dev.shared(0) == 13 and a[1], "the wish is used up: more needs two again")
    check(reread(app) and app.ask(**public(16))[1] and dev.shared(0) == 13, "...and the second time it wants still more: that is a new wish")
    check(reread(app) and app.ask(**public(15)) == (R.NONE, None) and dev.shared(0) == 15, "...the second time a little less than that: taken")
    check(app.ask(**public(12)) == (R.NONE, None) and dev.shared(0) == 12, "less: at once")
    check(app.ask(**public(0)) == (R.NONE, None) and dev.shared(0) == 0, "off: at once")
    # at once, before the app has read again; and off in between
    app.ask(**public(13))
    a = app.ask(**public(13))
    check(dev.shared(0) == 0 and a[1], "twice at once, before it was told what is in force: not yet")
    check(reread(app) and app.ask(**public(13)) == (R.NONE, None) and dev.shared(0) == 13, "...after that it is")
    app.ask(**public(0))
    # in one change; and one that is dropped
    app.frames.clear()
    app.ask(**begin); app.ask(**public(13)); app.ask(**public(13)); a = app.ask(**commit)
    check(dev.shared(0) == 0 and a[1], "twice in one change is one wish")
    app.close(); app = App()
    app.ask(**begin); app.ask(**public(13)); app.ask(set_owner=mesh_pb2.User(long_name="x" * 30)); app.ask(**commit)
    check(reread(app) and app.ask(**public(13))[1] and dev.shared(0) == 0, "a change that was refused is none")
    app.close(); app = App()
    app.ask(**begin); app.ask(**public(13))
    app._startConfig(); time.sleep(0.6)
    check(app.ask(**public(13))[1] and dev.shared(0) == 0, "nor is one that was dropped")
    # time
    app.close(); app = App()
    app.ask(**public(13))
    check(reread(app), "told")
    dev.do("skip 610")
    check(app.ask(**public(13))[1] and dev.shared(0) == 0, "10 minutes later: from the start")
    check(reread(app), "told")
    dev.do("skip 580")
    check(app.ask(**public(13)) == (R.NONE, None) and dev.shared(0) == 13, "a little less than that: in time")
    app.ask(**public(0))
    # a channel with a public key, that is new, and that is there
    app.close(); app = App()
    a = twice(app, dict(set_channel=chan(3, "Everyone", b"\x01", position_precision=13)))
    check("Everyone" in a[0][1] and a[1] == (R.NONE, None) and dev.shared(3) == 13, "a new channel with a public key: the same")
    app.ask(set_channel=chan(3, "Everyone", b"\x01"))
    check(dev.shared(3) == 0, "off at once")
    app.close(); app = App()
    a = app.ask(set_channel=chan(3, "Everyone", b"\x01", position_precision=13))
    check(dev.shared(3) == 0 and "Everyone" in a[1], "it is there already: not the first time")
    a = app.ask(**public(13))
    check(reread(app) and app.ask(set_channel=chan(3, "Everyone", b"\x01", position_precision=13)) == (R.NONE, None) and (dev.shared(0), dev.shared(3)) == (0, 13), "each channel for itself")
    check(app.ask(**public(13)) == (R.NONE, None) and dev.shared(0) == 13, "...the other one, too")
    # together with a new private channel
    app.ask(**public(0)); app.ask(set_channel=chan(3, "Everyone", b"\x01"))
    app.close(); app = App()
    a = twice(app, begin, public(13), dict(set_channel=chan(4, "Brand new", K3)), commit)
    check(a[0][1] and a[1] == (R.NONE, None) and dev.shared(0) == 13, "a link with a new channel: the first time, too")
    app.ask(**public(0))
    app.ask(**public(13))
    check(reread(app), "told")
    app.ask(**begin); app.ask(**public(13)); app.ask(set_channel=chan(5, "Newer", K1[::-1])); a = app.ask(**commit)
    check(dev.shared(0) == 0 and "nearby" in (a[1] or ""), f"the second time together with a new channel: not yet, and why: \"{a[1]}\"")
    check(reread(app) and app.ask(**public(13)) == (R.NONE, None) and dev.shared(0) == 13, "...after that it is")
    app.ask(set_channel=chan(5, role=st.Role.DISABLED))
    # leave it as it was
    app.ask(**public(0)); app.ask(set_channel=chan(3, role=st.Role.DISABLED)); app.ask(set_channel=chan(4, role=st.Role.DISABLED))
    app.close()
    return App()


def precision(dev, app):
    print("-- how precisely a channel may know where we are")
    dev.do("place 47.3769, 8.5417")
    err, why = app.ask(set_channel=chan(1, "Family", K1, position_precision=32))
    check(err == R.NONE and dev.shared(1) == 0, "a new channel that comes with a precision: nothing is shared")
    check("new channel" in (why or ""), f"the user is told, once: \"{why}\"")
    check(dev.notes == ["channels"], f"the note says channels, not sharing {dev.notes}")
    err, why = app.ask(set_channel=chan(1, "Family", K1, position_precision=32))
    check(err == R.NONE and dev.shared(1) == 0 and "once more" in (why or ""), f"the same at once, before the app has read again: not without a word: \"{why}\"")
    app.frames.clear()
    time.sleep(2.6)
    check(any(f.rebooted for f in app.frames), "the app is told to read the channels again")
    app, bits = said(app, 1)
    check(bits == 0, "...and sees that it is off")
    dev.notes.clear()
    err, why = app.ask(set_channel=chan(1, "Family", K1, position_precision=32))
    check((err, why, dev.shared(1)) == (R.NONE, None, 32), "the user turns it on there: exact")
    check(dev.notes == ["position sharing"], f"with a note {dev.notes}")
    app, bits = said(app, 1)
    check(bits == 32, "the app reads it back")
    app.ask(set_channel=chan(1, "Family", K1, position_precision=13))
    check(dev.shared(1) == 13, "less")
    app.ask(set_channel=chan(1, "Family", K2, position_precision=13))
    check(dev.shared(1) == 0, "another key is another channel: off")
    app, _ = said(app, 1)
    app.ask(set_channel=chan(1, "Family", K2, position_precision=13))
    app.ask(set_channel=chan(1, "Friends", K2, position_precision=13))
    check(dev.shared(1) == 0, "another name, too")
    app, _ = said(app, 1)
    app.ask(set_channel=chan(1, "Friends", K2, position_precision=14))
    app.ask(set_channel=chan(1, "Friends", K2))
    check(dev.shared(1) == 0, "no precision in the message: off")

    app.frames.clear()
    err, why = twice(app, public(32))[1]
    check(err == R.NONE and dev.shared(0) == 16 and "not shared there" in (why or ""), f"LongFast never exactly: \"{why}\"")
    app, bits = said(app, 0)
    check(bits == 16, "the app sees that")
    err, why = app.ask(set_channel=chan(0, "", b"\x01", st.Role.PRIMARY, position_precision=16))
    check((err, why, dev.shared(0)) == (R.NONE, None, 16), "it writes it back: no change and no words")
    app.ask(set_channel=chan(0, "", b"\x01", st.Role.PRIMARY))
    check(dev.shared(0) == 0, "LongFast off")
    app.ask(set_channel=chan(2, "Open", b"\x01"))
    app, _ = said(app, 2)
    twice(app, dict(set_channel=chan(2, "Open", b"\x01", position_precision=32)))
    check(dev.shared(2) == 16, "a channel with a key that everybody has: like LongFast")

    dev.do("nocard 1")
    err, why = app.ask(set_channel=chan(1, "Friends", K2, position_precision=32))
    check(err not in (None, R.NONE) and why and dev.shared(1) == 0, f"the card is full: not turned on, \"{why}\"")
    err, _ = app.ask(set_channel=chan(2, "Open", b"\x01"))
    check(dev.shared(2) == 0, "...but turned off at once")
    dev.do("nocard 0")
    app, _ = said(app, 1)

    print("-- all or none")
    dev.notes.clear()
    turn_on = dict(set_channel=chan(1, "Friends", K2, position_precision=32))
    begin, commit = dict(begin_edit_settings=True), dict(commit_edit_settings=True)
    for kw in (begin, turn_on, dict(set_fixed_position=mesh_pb2.Position(latitude_i=1, longitude_i=2))):
        check(app.ask(**kw)[0] == R.NONE, "taken down")
    was = dev.where()
    check(was[1][1] == 0 and was[0] == (TYPED, 473769000, 85417000) and not dev.notes, "before the end nothing is in force")
    app.close()                              # the link breaks
    app = App()
    check(app.ask(**commit)[0] == R.BAD_REQUEST and dev.where() == was and not dev.notes, "the link breaks: nothing has changed")
    app.ask(**begin)
    app.ask(**turn_on)
    app.ask(set_fixed_position=mesh_pb2.Position(latitude_i=1, longitude_i=2))
    err, _ = app.ask(set_owner=mesh_pb2.User(long_name="x" * 30))
    check(err != R.NONE and app.ask(**commit)[0] == R.BAD_REQUEST and dev.where() == was, "one of them is refused: nothing has changed")
    app.close(); app = App()
    app.ask(**begin)
    app.ask(**turn_on)
    app.ask(set_channel=chan(3, "From a link", K3, position_precision=32))
    err, why = app.ask(**commit)
    check(err == R.NONE and dev.where()[1][:4] == [0, 0, 0, 0], "together with a new channel nothing is turned on, it can be from a link")
    check(why and "as before" in why, f"...and the user is told: \"{why}\"")
    app, _ = said(app, 1)
    app.ask(**begin); app.ask(**turn_on)
    check(app.ask(**commit) == (R.NONE, None) and dev.shared(1) == 32, "all taken: in force")
    # in one change the last word counts
    app.ask(**begin)
    app.ask(set_channel=chan(1, "Friends", K2, position_precision=14))
    app.ask(**turn_on)
    app.ask(**commit)
    check(dev.shared(1) == 32, "written twice in one change, the second time as it was: that counts")
    # the card fails at any one write in between: all of it, or as it was, on the card as well
    app.ask(set_channel=chan(1, "Friends", K2, position_precision=13))
    app, _ = said(app, 1)
    was, table, failed, done = dev.where(), st.channels(app), 0, False
    for n in range(1, 40):
        dev.do(f"fail {n}")
        app.ask(**begin); app.ask(**turn_on)
        app.ask(set_fixed_position=PLACE)
        app.ask(set_channel=chan(2, role=st.Role.DISABLED))
        err, _ = app.ask(**commit)
        hit = dev.do("fail 0")[0][0] == "hit"
        now = dev.where()
        if err == R.NONE:
            done = now[1][1] == 32 and now[0] == (TYPED, LAT, LON) and now[1][2] == 0
            break
        failed += hit and now == was
        if now != was or not hit:
            break
    check(done and failed >= 2, f"the card fails at one of the first {failed} writes: nothing has changed. After that: all of it")
    app, _ = said(app, 1)
    check(len(st.channels(app)) == len(table) - 1, "the channel is gone then")
    app.ask(set_channel=chan(2, "Open", b"\x01"))
    # the app closes a gap: the channel moves, its sharing goes with it
    app, _ = said(app, 1)
    app.ask(**begin)
    app.ask(set_channel=chan(1, "Open", b"\x01"))
    app.ask(set_channel=chan(2, "Friends", K2, position_precision=32))
    app.ask(**commit)
    check(dev.where()[1][:4].count(32) == 1 and [c.settings.name for c in said_channels(app) if c.settings.module_settings.position_precision == 32] == ["Friends"],
          "a channel that moves takes its sharing along")
    return app


def said_channels(app):
    app.close()
    other = App()
    c = list(other.localNode.channels)
    other.close()
    time.sleep(0.2)
    return c


def position_config(app, **kw):
    c = config_pb2.Config(position=app.conf().position)
    for k, v in kw.items():
        setattr(c.position, k, v)
    return dict(set_config=c)


def fixed(dev, app):
    print("-- fixed position")
    app.close()
    app = App()
    dev.do("place off")
    app.close(); app = App()
    dev.notes.clear()
    check(not app.conf().position.fixed_position, "there is none")
    # Python: only the place, and only the removal
    app.localNode.setFixedPosition(LAT, LON, ALT)
    time.sleep(0.5)
    check(dev.where()[0] == (TYPED, LAT, LON) and app.conf().position.fixed_position, "Python sets it, and is told that it is in force")
    check(dev.notes == ["fixed position"], f"with a note {dev.notes}")
    app.localNode.removeFixedPosition()
    time.sleep(0.5)
    check(dev.where()[0][0] == 0 and not app.conf().position.fixed_position, "Python removes it")
    # Android: the place, then the section with the flag
    a = app.ask(set_fixed_position=PLACE), app.ask(**position_config(app, fixed_position=True))
    check(a == ((R.NONE, None),) * 2 and dev.where()[0] == (TYPED, LAT, LON), "Android sets it: place, then settings")
    a = app.ask(**position_config(app, fixed_position=True))
    check(a == (R.NONE, None) and dev.where()[0] == (TYPED, LAT, LON), "...and later only the settings: it stays")
    a = app.ask(remove_fixed_position=True), app.ask(**position_config(app, fixed_position=False))
    check(a == ((R.NONE, None),) * 2 and dev.where()[0][0] == 0, "Android removes it: removal, then settings")
    # a saved profile: the settings first, all between begin and commit
    a = [app.ask(**kw) for kw in (dict(begin_edit_settings=True), position_config(app, fixed_position=True), dict(set_fixed_position=PLACE), dict(commit_edit_settings=True))]
    check(all(x == (R.NONE, None) for x in a) and dev.where()[0] == (TYPED, LAT, LON), "a saved profile: settings, then place")
    app.ask(**position_config(app, fixed_position=False))
    check(dev.where()[0][0] == 0, "Apple switches it off with the settings alone")
    a = [app.ask(**kw) for kw in (dict(begin_edit_settings=True), dict(set_fixed_position=PLACE), position_config(app, fixed_position=True), dict(commit_edit_settings=True))]
    check(all(x == (R.NONE, None) for x in a) and dev.where()[0] == (TYPED, LAT, LON), "place, then settings, between begin and commit")
    a = [app.ask(**kw) for kw in (dict(begin_edit_settings=True), dict(remove_fixed_position=True), position_config(app, fixed_position=False), dict(commit_edit_settings=True))]
    check(all(x == (R.NONE, None) for x in a) and dev.where()[0][0] == 0, "removal, then settings, between begin and commit")
    # only the flag: where we are is fixed, if that is known
    err, why = app.ask(**position_config(app, fixed_position=True))
    check(err == R.BAD_REQUEST and "does not know where it is" in why, f"only the flag, and no place: \"{why}\"")
    app.sendData(PLACE, app.myInfo.my_node_num, portNum=portnums_pb2.POSITION_APP)
    time.sleep(0.4)
    check(dev.where()[0] == (PHONE, LAT, LON), "the phone says where it is")
    app.ask(**position_config(app, fixed_position=True))
    check(dev.where()[0] == (TYPED, LAT, LON), "then the flag alone fixes that place")
    # an app that sends the phone's place all the time
    app.ask(remove_fixed_position=True)
    check(dev.where()[0][0] == 0, "removed: nothing is known any more")
    app.sendData(PLACE, app.myInfo.my_node_num, portNum=portnums_pb2.POSITION_APP)
    time.sleep(0.4)
    check(dev.where()[0] == (PHONE, LAT, LON), "...until the phone says it again")
    dev.do("nocard 1")
    err, why = app.ask(set_fixed_position=mesh_pb2.Position(latitude_i=5, longitude_i=6))
    dev.do("nocard 0")
    check(err != R.NONE and why and dev.where()[0] == (PHONE, LAT, LON), f"the card is full: refused, \"{why}\"")
    # typed in on the T-Deck: the app hears of it
    dev.do("place 1, 2")
    time.sleep(0.8)
    check(app.conf().position.fixed_position, "typed in on the T-Deck: the app is told")
    dev.do("place off")
    time.sleep(0.8)
    check(not app.conf().position.fixed_position, "...also when it is gone")

    print("-- the GPS switch")
    dev.notes.clear()
    check(app.ask(**position_config(app, gps_mode=1)) == (R.NONE, None) and dev.where()[2] == 1, "on")
    check(dev.notes == ["GPS on"], f"with a note {dev.notes}")
    check(app.ask(**position_config(app, gps_mode=2)) == (R.NONE, None) and dev.where()[2] == 1, "\"there is none\" is what the T-Deck says itself while it finds none: it stays on")
    check(app.ask(**position_config(app, gps_mode=0)) == (R.NONE, None) and dev.where()[2] == 0, "off")
    dev.do("gps 1")
    time.sleep(0.8)
    check(app.conf().position.gps_mode == 1, "switched on the T-Deck: the app is told")
    dev.do("gps 0")
    time.sleep(0.8)
    return app


def ack(dev, me, sender, request, pid, preset):
    r = mesh_pb2.Data(portnum=portnums_pb2.ROUTING_APP, request_id=request, payload=mesh_pb2.Routing(error_reason=0).SerializeToString())
    head = b"".join(v.to_bytes(4, "little") for v in (me, sender, pid)) + bytes([0x63, chash(preset, b"\x01"), 0, sender & 255])
    dev.do("hear " + (head + crypt(b"\x01", sender, pid, r.SerializeToString())).hex())


def dm(dev, to, text):
    """the user writes a direct message: its number"""
    while not dev.air.empty():
        dev.air.get()
    check(dev.do(f"dm {to:x} {text}")[1], f"a message is on its way: {text}")
    end = time.time() + 3
    while time.time() < end:
        f = dev.air.get(timeout=3)
        if int.from_bytes(f[0:4], "little") == to:
            return int.from_bytes(f[8:12], "little")


def moved(dev, app):
    print("-- another preset: what still waits is over")
    me = app.myInfo.my_node_num
    hear_node(dev, FROM, "Peer")
    first = dm(dev, FROM, "never answered")
    check(dev.do(f"sent {FROM:x}")[0] == ["1 0"], "it waits for its answer")
    dev.do("skip 60")
    check(dev.frames(first) >= 1, "without a change it is repeated")
    pid = dm(dev, FROM, "for the old preset")
    p = app.sendText("from the app", destinationId=FROM, wantAck=True)
    time.sleep(0.4)
    dev.frames(pid)
    check(p.id not in app.answers, "the app waits, too")
    dev.do("console preset MediumFast")
    time.sleep(0.5)
    check(dev.do(f"sent {FROM:x}")[0] == ["3 3"], "on the screen: failed, as after all repeats")
    check(app.answers.get(p.id) == R.MAX_RETRANSMIT, "the app is told the same")
    dev.do("skip 120")
    n = dev.frames(pid) + dev.frames(p.id)
    check(n == 0, f"nothing of it goes out on the new preset ({n})")
    ack(dev, me, FROM, pid, 0x9300, "MediumFast")
    time.sleep(0.3)
    check(dev.do(f"sent {FROM:x}")[0][0].startswith("2"), "a late answer still counts")
    pid = dm(dev, FROM, "after the change")
    dev.do("skip 12")
    check(dev.do(f"sent {FROM:x}")[0] == ["1 0"], "a message written after the change is on its way as always")
    dev.do("console preset MediumFast")
    time.sleep(0.3)
    check(dev.do(f"sent {FROM:x}")[0] == ["1 0"], "the same preset once more ends nothing")
    dev.do("console slot 7")
    time.sleep(0.3)
    check(dev.do(f"sent {FROM:x}")[0] == ["3 3"], "another frequency slot does")
    return app


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as data:
        dev = Dev(sys.argv[1], data)
        app = App()
        try:
            for part in (precision, open_channels, fixed, moved):
                app = part(dev, app)
        finally:
            app.close()
            dev.p.kill()
    print("POSITION: %d FAILED" % st.fails if st.fails else "POSITION: all passed")
    sys.exit(st.fails != 0)
