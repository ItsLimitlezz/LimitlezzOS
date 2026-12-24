#!/usr/bin/env python3
"""Generate sim/mt_vectors.h: Meshtastic client API messages serialized by the
official protobuf definitions, for the codec selftest to compare against.

  python3 -m venv v && v/bin/pip install grpcio-tools
  git clone -b v2.7.25 https://github.com/meshtastic/protobufs pb
  v/bin/python sim/gen_mt_vectors.py pb > sim/mt_vectors.h

v2.7.25 is the protobuf revision firmware 2.7.26 is built with.
"""
import glob, os, sys, tempfile
from grpc_tools import protoc

root = os.path.abspath(sys.argv[1])
gen = tempfile.mkdtemp()
inc = os.path.join(os.path.dirname(protoc.__file__), "_proto")
files = sorted(glob.glob(root + "/meshtastic/*.proto")) + [root + "/nanopb.proto"]
assert protoc.main(["protoc", "-I" + root, "-I" + inc, "--python_out=" + gen] + files) == 0
open(gen + "/meshtastic/__init__.py", "w").close()   # else an installed meshtastic package wins
sys.path.insert(0, gen)
from meshtastic import mesh_pb2 as mesh, admin_pb2 as admin, telemetry_pb2 as tele  # noqa: E402
from meshtastic import channel_pb2 as channel, config_pb2 as config, portnums_pb2 as ports  # noqa: E402

assert mesh.__file__.startswith(gen)

ME, PEER, PEER2 = 0xA1B2C3D4, 0x11223344, 0x00000500
KEY, PEERKEY = bytes(range(1, 33)), bytes(range(101, 133))
FW = "2.7.26.limitlezz"
SESSION = bytes([9, 8, 7, 6, 5, 4, 3, 2])


def self_user():
    return mesh.User(id="!a1b2c3d4", long_name="Limitlezz é", short_name="LZ01",
                     hw_model=mesh.T_DECK, public_key=KEY, is_unmessagable=False)


def self_metrics():
    return tele.DeviceMetrics(battery_level=87, voltage=4.0, uptime_seconds=3600)


def metadata():
    return mesh.DeviceMetadata(firmware_version=FW, device_state_version=24, hasWifi=True,
                               hasBluetooth=True, hw_model=mesh.T_DECK, hasPKC=True,
                               excluded_modules=0x7DFFF)


def chan(i):
    if i == 0:
        return channel.Channel(index=0, role=channel.Channel.PRIMARY,
                               settings=channel.ChannelSettings(psk=b"\x01"))
    return channel.Channel(index=i, settings=channel.ChannelSettings())


C = config.Config
CONFIGS = [
    C(device=C.DeviceConfig(node_info_broadcast_secs=10800)),
    C(position=C.PositionConfig(position_broadcast_secs=3600, position_broadcast_smart_enabled=True, position_flags=3,
                                broadcast_smart_minimum_distance=100, broadcast_smart_minimum_interval_secs=300)),
    C(power=C.PowerConfig()), C(network=C.NetworkConfig()), C(display=C.DisplayConfig(use_12h_clock=True)),
    C(lora=C.LoRaConfig(use_preset=True, region=C.LoRaConfig.US, hop_limit=3, tx_enabled=True, tx_power=17, sx126x_rx_boosted_gain=True)),
    C(bluetooth=C.BluetoothConfig(enabled=True, mode=C.BluetoothConfig.RANDOM_PIN)),
    C(security=C.SecurityConfig(public_key=KEY, serial_enabled=True)),
    C(sessionkey=C.SessionkeyConfig()), C(),
]
CONFIGS[9].device_ui.SetInParent()


def module(tag):
    m = mesh.FromRadio().moduleConfig
    getattr(m, m.DESCRIPTOR.fields_by_number[tag].name).SetInParent()
    return m


def sync():
    F = mesh.FromRadio
    yield F(my_info=mesh.MyNodeInfo(my_node_num=ME, min_app_version=30200, pio_env="tdeck",
                                    nodedb_count=3))
    ui = F()
    ui.deviceuiConfig.SetInParent()
    yield ui
    yield F(node_info=mesh.NodeInfo(num=ME, user=self_user(), last_heard=1700000000,
                                    device_metrics=self_metrics(), is_favorite=True))
    yield F(metadata=metadata())
    for i in range(8):
        yield F(channel=chan(i))
    for c in CONFIGS:
        yield F(config=c)
    for t in range(1, 14):
        yield F(moduleConfig=module(t))
    yield F(node_info=mesh.NodeInfo(
        num=PEER, user=mesh.User(id="!11223344", long_name="Peer One", short_name="P1",
                                 hw_model=mesh.TBEAM, role=C.DeviceConfig.ROUTER,
                                 public_key=PEERKEY),
        position=mesh.Position(latitude_i=-123456789, longitude_i=987654321, altitude=-12,
                               time=1699999000, precision_bits=13),
        snr=-7.25, last_heard=1699999999, is_favorite=True,
        device_metrics=tele.DeviceMetrics(battery_level=55, voltage=3.5, uptime_seconds=77)))
    yield F(node_info=mesh.NodeInfo(num=PEER2))
    yield F(config_complete_id=0x1234ABCD)


def with_id(frames):
    for i, f in enumerate(frames):
        f.id = i + 1
        yield f.SerializeToString(deterministic=True)


def data(**kw):
    return mesh.Data(**kw)


def reply(**kw):
    return admin.AdminMessage(session_passkey=SESSION, **kw)


V = {}
V["data_full"] = data(portnum=ports.ATAK_FORWARDER, payload=b"hi", want_response=True, dest=PEER,
                      source=ME, request_id=0x12345678, reply_id=0x9ABCDEF0, emoji=1, bitfield=3)
V["routing_ok"] = mesh.Routing(error_reason=mesh.Routing.NONE)
V["routing_nokey"] = mesh.Routing(error_reason=mesh.Routing.PKI_UNKNOWN_PUBKEY)
V["fr_packet"] = mesh.FromRadio(id=7, packet=mesh.MeshPacket(**{"from": PEER}, to=ME, id=0xCAFEBABE,
    decoded=data(portnum=ports.TEXT_MESSAGE_APP, payload=b"hello", reply_id=0x77, bitfield=1),
    rx_time=1700000001, rx_snr=6.5, hop_limit=2, want_ack=True, rx_rssi=-91, hop_start=3,
    public_key=PEERKEY, pki_encrypted=True, relay_node=0x44,
    transport_mechanism=mesh.MeshPacket.TRANSPORT_LORA))
V["fr_queue"] = mesh.FromRadio(id=8, queueStatus=mesh.QueueStatus(res=33, free=9, maxlen=12,
                                                                 mesh_packet_id=0xCAFEBABE))
V["fr_reboot"] = mesh.FromRadio(id=1, rebooted=True)
V["fr_notice"] = mesh.FromRadio(id=9, clientNotification=mesh.ClientNotification(reply_id=0xCAFEBABE,
    time=1700000001, level=mesh.LogRecord.WARNING, message="Not possible"))
V["fr_owner"] = mesh.FromRadio(id=3, node_info=mesh.NodeInfo(num=ME, user=self_user(), last_heard=1700000000,
    device_metrics=self_metrics(), is_favorite=True))
V["fr_lora"] = mesh.FromRadio(id=4, config=CONFIGS[5])
V["fr_module"] = mesh.FromRadio(id=5, moduleConfig=module(6))
V["to_packet"] = mesh.ToRadio(packet=mesh.MeshPacket(to=PEER, id=0x01020304, want_ack=True, hop_limit=4,
    pki_encrypted=True, public_key=PEERKEY, channel=0, priority=mesh.MeshPacket.RELIABLE,
    decoded=data(portnum=ports.TEXT_MESSAGE_APP, payload="👍".encode(), reply_id=0x55, emoji=1)))
V["to_config"] = mesh.ToRadio(want_config_id=69420)
V["to_disconnect"] = mesh.ToRadio(disconnect=True)
V["to_heartbeat"] = mesh.ToRadio(heartbeat=mesh.Heartbeat(nonce=1))
A = admin.AdminMessage
V["ad_get_lora"] = A(get_config_request=A.LORA_CONFIG)
V["ad_lora"] = reply(get_config_response=CONFIGS[5])
V["ad_get_device"] = A(get_config_request=A.DEVICE_CONFIG)
V["ad_device"] = reply(get_config_response=CONFIGS[0])
V["ad_get_channel"] = A(get_channel_request=1)
V["ad_channel"] = reply(get_channel_response=chan(0))
V["ad_get_owner"] = A(get_owner_request=True)
V["ad_owner"] = reply(get_owner_response=self_user())
V["ad_get_module"] = A(get_module_config_request=A.TELEMETRY_CONFIG)
V["ad_module"] = reply(get_module_config_response=module(6))
V["ad_get_metadata"] = A(get_device_metadata_request=True)
V["ad_metadata"] = reply(get_device_metadata_response=metadata())
V["ad_set_time"] = A(session_passkey=SESSION, set_time_only=1700000123)
V["ad_favorite"] = A(set_favorite_node=PEER)
V["ad_mute"] = A(toggle_muted_node=PEER)
V["ad_set_owner"] = A(set_owner=mesh.User(long_name="x"))
V["ad_reboot"] = A(reboot_seconds=5)
V["te_request"] = tele.Telemetry(device_metrics=tele.DeviceMetrics())
V["te_request_env"] = tele.Telemetry(environment_metrics=tele.EnvironmentMetrics())
V["te_reply"] = tele.Telemetry(time=1700000000, device_metrics=self_metrics())


def emit(name, b):
    print("static const uint8_t mtv_%s[] = {" % name)
    for i in range(0, len(b), 16):
        print("    " + " ".join("0x%02x," % x for x in b[i:i + 16]))
    print("};")


print("/* Generated by sim/gen_mt_vectors.py from the official protobufs v2.7.25. Do not edit. */")
print("#include <stdint.h>")
for k, m in V.items():
    emit(k, m.SerializeToString(deterministic=True))
print("/* whole config sync: <len_hi> <len_lo> <FromRadio> per frame */")
emit("sync", b"".join(len(f).to_bytes(2, "big") + f for f in with_id(sync())))
