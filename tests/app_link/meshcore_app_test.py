"""The official MeshCore Python package as the phone app: it is the paired phone at our Bluetooth link
(see "ble mc" in host.cpp). It reads who we are and our contacts, and sends and receives. Run by run.sh."""
import asyncio, sys, tempfile, time
import app_link_test as base
from app_link_test import Device, check
from meshcore import EventType as E, MeshCore

base.PORT += 6                              # the other tests run at the same time
ALICE, REPEATER, ROOM, NEW = (bytes([n] * 4 + list(range(28))) for n in (0xA1, 0xB2, 0xC3, 0xD4))
MT_SERVICE, MC_SERVICE = "6ba1b218-15a8-461f-9fa8-5dcae273eafd", "6e400001-b5a3-f393-e0a9-e50e24dcca9e"


def pair(dev):
    return dev.do("ble connect")[1] and dev.do("ble pin")[1] and dev.do("ble pair")[1]


async def app():
    mc = await MeshCore.create_tcp("127.0.0.1", base.PORT)
    for _ in range(50):
        if mc and mc.self_info:
            return mc
        await asyncio.sleep(0.1)
    raise SystemExit("FAIL: the app did not learn who we are")


async def during(mc, event, what, timeout=3):
    """the event that comes of doing this"""
    wait = asyncio.create_task(mc.wait_for_event(event, timeout=timeout))
    await asyncio.sleep(0.05)
    what()
    return await wait


async def link(dev):
    dev.do("ble on")
    name = dev.do("ble name")[0][0].split("|")
    check(name[0].startswith("Limitlezz-") and name[1] == MT_SERVICE, "on for Meshtastic: that name and service")
    pair(dev)
    dev.do("ble mcwrite 1603")
    check(dev.do("ble write " + "18e4a30f")[1], "the Meshtastic app is served")
    check(dev.do("ble mc")[1], "on for MeshCore")
    name = dev.do("ble name")[0][0].split("|")
    check(name[0].startswith("MeshCore-") and len(name[0]) <= 29 and name[1:] == [MC_SERVICE, "apart"], "its name and service, in two packets")
    check(not dev.do("ble pin")[1], "the phone of before is not connected any more")
    dev.do("ble connect")
    check(not dev.do("ble mcwrite 1603")[1], "not paired: the library refuses writing")
    dev.do("ble lax 1")
    dev.do("ble mcwrite 0850776e6564")                       # a new name, "Pwned"
    await asyncio.sleep(0.2)
    check(not dev.do("state")[0][0].startswith("Pwned") and not dev.notes, "and if it did not, we do")
    dev.do("ble lax 0")
    dev.do("ble leave")
    check(pair(dev), "paired with the PIN")
    dev.do("ble write 18e4a30f")
    await asyncio.sleep(0.2)
    check(dev.do("ble read")[0] in ([], [""]), "the Meshtastic service is dead meanwhile")


async def device(dev, mc):
    i = mc.self_info
    check(i["name"] == dev.do("state")[0][0].split("|")[0] and i["public_key"].startswith("1ec77175") and i["adv_type"] == 1, "who we are")
    check((i["radio_freq"], i["radio_bw"], i["radio_sf"], i["radio_cr"]) == (910.525, 62.5, 7, 5), "the radio settings")
    check((i["tx_power"], i["max_tx_power"]) == (22, 22) and not i["manual_add_contacts"] and not i["adv_lat"], "power, no position")
    c = mc.commands
    d = (await c.send_device_query()).payload
    check(d["fw ver"] == 12 and "T-Deck" in d["model"] and d["max_channels"] == 1 and d["ver"].startswith("Beta"), "what we are: " + str(d))
    check((await c.get_bat()).type == E.BATTERY and (await c.get_stats_core()).type == E.STATS_CORE, "battery")
    now = int(time.time())
    check((await c.set_time(now)).type == E.OK and abs((await c.get_time()).payload["time"] - now) < 3, "the time")
    r = await c.set_name("Rüdiger's deck")
    check(r.type == E.OK and dev.do("state")[0][0].startswith("Rüdiger's deck|") and "name" in dev.notes, "a new name, with a note on the screen")
    check((await c.set_tx_power(10)).type == E.OK and dev.do("state")[0][0].split("|")[2] == "1", "10 dBm: our step below it")
    check((await c.set_tx_power(30)).type == E.ERROR, "30 dBm: refused")
    check((await c.set_radio(910.525, 62.5, 7, 5)).type == E.OK and (await c.set_radio(869.525, 250, 11, 5)).type == E.ERROR, "another frequency: refused")
    check((await c.set_path_hash_mode(1)).type == E.OK and (await c.send_device_query()).payload["path_hash_mode"] == 1, "path size")
    check((await c.export_private_key()).type == E.DISABLED, "our private key stays here")
    check((await c.get_channel(0)).payload["channel_name"] == "Public" and (await c.get_channel(1)).type == E.ERROR, "the public channel, no other")
    check((await c.set_channel(1, "Family", bytes(range(16)))).type == E.ERROR, "a private channel: refused, not swallowed")
    check((await c.send_advert(flood=True)).type == E.OK, "an advert")
    await c.reboot()                                         # the package does not wait for an answer
    await asyncio.sleep(0.3)
    check((await c.get_time()).type == E.CURRENT_TIME, "restart: not from the app")
    for name, call in (("custom variables", c.get_custom_vars()), ("auto add", c.get_autoadd_config()), ("region", c.get_default_flood_scope())):
        r = await call
        check(r.type != E.ERROR, name + " are answered")


async def contacts(dev, mc):
    c = mc.commands
    for key, kind, name in ((ALICE, 1, "Alice Ä"), (REPEATER, 2, "Hilltop"), (ROOM, 3, "Club room")):
        dev.do(f"mc node {key.hex()} {kind} {name}")
    got = (await c.get_contacts()).payload
    own = {k: v for k, v in got.items() if bytes.fromhex(k) in (ALICE, REPEATER, ROOM)}
    check(sorted((v["adv_name"], v["type"]) for v in own.values()) == [("Alice Ä", 1), ("Club room", 3), ("Hilltop", 2)], "the contacts")
    check(all(v["out_path_len"] == -1 and v["lastmod"] for v in own.values()), "reached by flooding")
    for i in range(40):
        dev.do(f"mc node {bytes([0xE0, i, 7, 7] + [9] * 28).hex()} 1 Node {i}")
    got = (await c.get_contacts()).payload
    check(sum(v["adv_name"].startswith("Node ") for v in got.values()) == 40, "a long list is complete")
    alice = got[ALICE.hex()]
    check((await c.get_contact_by_key(ALICE)).payload["adv_name"] == "Alice Ä", "one of them")
    check((await c.change_contact_flags(alice, 1)).type == E.OK and (await c.get_contact_by_key(ALICE)).payload["flags"] == 1, "a star")
    check((await c.change_contact_path(alice, "aabb")).type == E.ERROR, "a route: refused")
    new = dict(alice, public_key=NEW.hex(), adv_name="From a code", adv_name_raw=b"From a code".hex().ljust(64, "0"), flags=0)
    check((await c.add_contact(new)).type == E.OK and (await c.get_contact_by_key(NEW)).payload["adv_name"] == "From a code", "one is added")
    check((await c.remove_contact(NEW.hex())).type == E.OK and (await c.get_contact_by_key(NEW)).type == E.ERROR, "and removed")
    r = await c.export_contact()
    check(r.type == E.CONTACT_URI and "1ec77175" in r.payload["uri"], "our own card")
    card = bytes([0x11, 0]) + NEW + bytes(80)
    check((await c.import_contact(card)).type == E.OK and (await c.get_contact_by_key(NEW)).payload["adv_name"] == "Imported", "somebody's card")
    ev = await during(mc, E.ADVERTISEMENT, lambda: dev.do("mc advert " + ALICE.hex()))
    check(ev and ev.payload["public_key"] == ALICE.hex(), "an advert is heard")


async def messages(dev, mc):
    c = mc.commands
    ev = await during(mc, E.MESSAGES_WAITING, lambda: dev.do(f"mc dm {ALICE.hex()} 0 héllo there"))
    m = (await c.get_msg()).payload
    check(ev and m["text"] == "héllo there" and m["pubkey_prefix"] == ALICE.hex()[:12] and m["path_len"] == 2 and m["SNR"] == -3.25
          and m["sender_timestamp"] == 1700000000, "a message arrives")
    dev.do("mc public Bob hi all")
    m = (await c.get_msg()).payload
    check(m["text"] == "Bob: hi all" and m["channel_idx"] == 0, "one in the public channel")
    dev.do(f"mc dm {ROOM.hex()} 2 in the room")
    m = (await c.get_msg()).payload
    check(m["text"] == "in the room" and m["signature"] == "01020304", "one in a room, with who wrote it")
    check((await c.get_msg()).type == E.NO_MORE_MSGS, "and no more")

    r = await c.send_msg(ALICE, "on my way ✓", timestamp=1700000100)
    check(r.type == E.MSG_SENT and r.payload["suggested_timeout"] == 5000, "we send one")
    check(dev.do("mc did")[0][0] == "text a1a1 type=0 try=0 show=1 on my way ✓", "as it was written")
    check((await c.send_msg(ALICE, "on my way ✓", timestamp=1700000100, attempt=1)).type == E.MSG_SENT
          and "try=1 show=0" in dev.do("mc did")[0][0], "its repeat")
    check(dev.do("mc chat " + ALICE.hex())[0][0] == "1|on my way ✓", "is once in the chat on the T-Deck")
    ack = r.payload["expected_ack"].hex()
    ev = await during(mc, E.ACK, lambda: dev.do("mc ack " + ack))
    check(ev and ev.payload["code"] == ack, "delivered")
    check((await c.send_chan_msg(0, "to all")).type == E.OK and dev.do("mc public_chat")[0][0].endswith("to all"), "one to the public channel")
    check((await c.send_chan_msg(3, "to nobody")).type == E.ERROR, "one to a channel we do not have: refused")
    check((await c.send_msg(bytes(range(32)), "x")).type == E.ERROR, "one to a stranger: refused")


async def servers(dev, mc):
    c = mc.commands
    check((await c.send_login(REPEATER, "secret")).type == E.MSG_SENT and dev.do("mc did")[0][0] == "login b2b2 secret", "log in")
    ev = await during(mc, E.LOGIN_SUCCESS, lambda: dev.do(f"mc response {REPEATER.hex()} 0 0000010300000000" + "0c"))
    check(ev and ev.payload["pubkey_prefix"] == REPEATER.hex()[:12] and ev.payload["is_admin"], "as its administrator")
    await c.send_login(REPEATER, "wrong")
    check(await during(mc, E.LOGIN_FAILED, lambda: dev.do(f"mc response {REPEATER.hex()} 0 0100")), "with a wrong password")
    await c.send_cmd(REPEATER, "ver")
    check("type=1" in dev.do("mc did")[0][0] and dev.do("mc did")[0][0].endswith("show=0 ver"), "a command, not in the chat")
    dev.do(f"mc dm {REPEATER.hex()} 1 v1.9")
    m = (await c.get_msg()).payload
    check(m["text"] == "v1.9" and m["txt_type"] == 1, "its answer")
    check((await c.send_statusreq(REPEATER)).type == E.MSG_SENT and "what=1" in dev.do("mc did")[0][0], "its status is asked for")
    check(await during(mc, E.STATUS_RESPONSE, lambda: dev.do(f"mc response {REPEATER.hex()} 11223344 " + (4100).to_bytes(2, "little").hex() + "00" * 54)), "and arrives")
    check((await c.send_telemetry_req(REPEATER)).type == E.MSG_SENT, "its telemetry is asked for")
    check(await during(mc, E.TELEMETRY_RESPONSE, lambda: dev.do(f"mc response {ALICE.hex()} 11223344 01740190"), 0.5) is None
          and await during(mc, E.TELEMETRY_RESPONSE, lambda: dev.do(f"mc response {REPEATER.hex()} 99 01740190"), 0.5) is None, "somebody else's answer does not count, nor one to another question")
    ev = await during(mc, E.TELEMETRY_RESPONSE, lambda: dev.do(f"mc response {REPEATER.hex()} 11223344 01740190"))
    check(ev and ev.payload["lpp"][0]["value"] == 4, "and arrives: " + str(ev and ev.payload["lpp"]))
    ev = await during(mc, E.RX_LOG_DATA, lambda: dev.do("mc raw 11020000aabbcc"))
    check(ev and ev.payload["rssi"] == -90 and ev.payload["snr"] == 2.5, "the packet log")


async def away(dev, mc):
    """messages while the phone is away, more than there is room for; a busy link; the way back to Meshtastic"""
    await mc.disconnect()
    dev.do("ble leave")
    dev.do(f"mc dm {ALICE.hex()} 0 the one that counts")
    for i in range(70):
        dev.do(f"mc public Bob number {i}")
    await asyncio.sleep(0.3)
    pair(dev)
    dev.do("ble deaf 20")
    mc = await app()
    got = []
    while (r := await mc.commands.get_msg()).type != E.NO_MORE_MSGS and len(got) < 99:
        got.append(r.payload["text"])
    check(len(got) == 64 and got[0] == "the one that counts" and got[-1] == "Bob: number 69", "away: the last 64 wait, and those to us stay longest")
    check((await mc.commands.get_contacts()).type == E.CONTACTS, "the list again, on the new link")
    await mc.disconnect()
    dev.do("ble on")
    check(dev.do("ble name")[0][0].split("|")[1] == MT_SERVICE and pair(dev), "and on for Meshtastic again")
    dev.do("ble mcwrite 0850776e6564")
    await asyncio.sleep(0.2)
    check(not dev.do("state")[0][0].startswith("Pwned"), "the MeshCore service is dead then")
    dev.do("ble off")


async def main(dev):
    await link(dev)
    mc = await app()
    for part in (device, contacts, messages, servers, away):
        try:
            await part(dev, mc)
        except Exception as e:
            check(False, f"{part.__name__}: {type(e).__name__} {e}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as d:
        asyncio.run(main(Device(sys.argv[1], d)))
    print("MESHCORE APP:", "all passed" if not base.fails else f"{base.fails} failed")
    sys.exit(base.fails > 0)
