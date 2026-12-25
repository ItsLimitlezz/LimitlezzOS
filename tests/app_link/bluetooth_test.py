"""A phone at the Bluetooth link, without a real one (see "ble" in host.cpp): one that was not
paired with the PIN learns nothing and can send us nothing, above all no position. Run by run.sh."""
import sys, tempfile, time
import app_settings_test as st
from app_settings_test import A, check
import app_link_test as base
from app_link_test import FROM
from position_test import Dev, LAT, LON, PLACE, PHONE, TYPED
from meshtastic.protobuf import mesh_pb2, portnums_pb2

base.PORT += 1


def packet(port, payload, to, pid):
    return mesh_pb2.ToRadio(packet=mesh_pb2.MeshPacket(to=to, id=pid, decoded=mesh_pb2.Data(portnum=port, payload=payload.SerializeToString())))


def write(dev, m):
    ok = dev.do("ble write " + m.SerializeToString().hex())[1]
    time.sleep(0.15)
    return ok


def read(dev):
    """everything that is there for the phone, and whether the library let it read at all"""
    out = []
    while True:
        lines, ok = dev.do("ble read")
        if not ok or not lines or not lines[0]:
            return out, ok
        f = mesh_pb2.FromRadio()
        f.ParseFromString(bytes.fromhex(lines[0]))
        out.append(f)


def main(dev):
    dev.do("place 47.3769, 8.5417")
    dev.do("ble on")
    config = mesh_pb2.ToRadio(want_config_id=69420)
    everybody = packet(portnums_pb2.POSITION_APP, PLACE, 0xFFFFFFFF, 0x501)

    # what comes after "ble connect" when nobody types the PIN
    dev.do("ble connect")
    check(not write(dev, config) and read(dev) == ([], False), "not paired: the library refuses reading and writing")
    dev.do("ble lax 1")                     # and if it did not, or on another characteristic:
    dev.do("place off")
    for what, m in (("its settings and position are asked for", config), ("it sends us its position", None), ("it sends one to everybody", everybody),
                    ("it types in a fixed position", None), ("it changes the name", None)):
        me = 0
        if what == "it sends us its position":
            m = packet(portnums_pb2.POSITION_APP, PLACE, NUM, 0x502)
        if what == "it types in a fixed position":
            m = packet(portnums_pb2.ADMIN_APP, A(set_fixed_position=PLACE), NUM, 0x503)
        if what == "it changes the name":
            m = packet(portnums_pb2.ADMIN_APP, A(set_owner=mesh_pb2.User(long_name="Stranger")), NUM, 0x504)
        write(dev, m)
        check(read(dev)[0] == [], f"{what}: nothing to read")
    check(dev.where()[0][0] == 0 and st.state(dev)["long"] != "Stranger" and dev.air.empty(), "and nothing has happened: no position, no new name, nothing on the air")
    dev.do("place 47.3769, 8.5417")
    time.sleep(0.8)
    check(read(dev)[0] == [], "our own position changes: it learns nothing of it")
    # it tries a PIN, wrong
    pin = dev.do("ble pin")[0][0]
    check(len(pin) == 6 and pin != "000000", "it wants to pair: there is a PIN on the screen")
    check(not dev.do("ble nopair")[1], "a wrong PIN: we hang up")
    dev.do("ble lax 0")

    dev.do("ble connect")
    dev.do("ble pin")
    check(dev.do("ble pair")[1], "the right PIN")
    check(write(dev, config), "paired: it may write")
    time.sleep(0.5)
    dev.do("ble lax 1")
    check(dev.do("ble read other") == ([""], True), "a second one that is not paired reads: nothing, although a lot is waiting")
    dev.do("ble lax 0")
    got, _ = read(dev)
    check(any(f.config_complete_id == 69420 for f in got) and any(f.my_info.my_node_num == NUM for f in got), f"...and gets everything ({len(got)} messages)")
    check(any(f.node_info.num == NUM and f.node_info.position.latitude_i == 473769000 for f in got), "also where we are")
    dev.do("place off")
    write(dev, packet(portnums_pb2.POSITION_APP, PLACE, NUM, 0x505))
    check(dev.where()[0] == (PHONE, LAT, LON), "it can tell us where it is")
    write(dev, packet(portnums_pb2.ADMIN_APP, A(set_fixed_position=PLACE), NUM, 0x506))
    check(dev.where()[0] == (TYPED, LAT, LON), "and set a fixed position")
    read(dev)
    # it asks for more of our position on the public channel: the second time counts, but not that of the next phone
    def wants(pid):
        write(dev, packet(portnums_pb2.ADMIN_APP, A(set_channel=st.chan(0, "", b"\x01", st.Role.PRIMARY, position_precision=13)), NUM, pid))
        write(dev, config)                  # and reads what is in force
        time.sleep(0.4)
        read(dev)
        return dev.shared(0)
    check(wants(0x510) == 0, "it wants to share our position on LongFast: not the first time")
    dev.do("ble leave")
    time.sleep(0.2)
    dev.do("ble connect"); dev.do("ble pin"); dev.do("ble pair")
    write(dev, config); time.sleep(0.4); read(dev)
    check(wants(0x511) == 0, "it was gone in between: that is the first time again")
    check(wants(0x512) == 13, "...and this the second one")
    # it leaves, and somebody else comes
    write(dev, packet(portnums_pb2.ADMIN_APP, A(begin_edit_settings=True), NUM, 0x507))
    write(dev, packet(portnums_pb2.ADMIN_APP, A(set_owner=mesh_pb2.User(long_name="Half done")), NUM, 0x508))
    dev.do("ble leave")
    time.sleep(0.2)
    dev.do("ble lax 1")
    dev.do("ble connect")
    write(dev, packet(portnums_pb2.ADMIN_APP, A(commit_edit_settings=True), NUM, 0x509))
    check(read(dev)[0] == [] and st.state(dev)["long"] != "Half done", "the next phone gets nothing of what was for the last one, and cannot finish what it began")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as data:
        dev = Dev(sys.argv[1], data)
        app = st.App()                      # its number, over the cable
        NUM = app.myInfo.my_node_num
        time.sleep(0.5)                     # the package still greets us in the background
        app.close()
        time.sleep(0.2)
        try:
            main(dev)
        finally:
            dev.p.kill()
    print("BLUETOOTH: %d FAILED" % st.fails if st.fails else "BLUETOOTH: all passed")
    sys.exit(st.fails != 0)
