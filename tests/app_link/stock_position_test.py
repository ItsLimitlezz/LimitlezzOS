"""Positions, with the official firmware as the other side: it understands ours, we understand its, and both round
the same way. Private and public channel, by the timer and as an answer, and what the official app shows of ours.

  python tests/app_link/stock_position_test.py <host> <meshtasticd>        see stock_firmware_test.py

Nothing is sent on the air.
"""
import os, queue, shutil, subprocess, sys, tempfile, threading, time
from meshtastic.tcp_interface import TCPInterface
from meshtastic.protobuf import config_pb2, portnums_pb2, channel_pb2, mesh_pb2
from pubsub import pub
HOST, STOCK = sys.argv[1:3]; fails=0
PORT = int(sys.argv[3]) - 1 if len(sys.argv) > 3 else 44231      # the next two are used
def check(ok, what):
    global fails; print("ok  :" if ok else "FAIL:", what); fails += not ok
d1, d2 = tempfile.mkdtemp(), tempfile.mkdtemp()
ours = subprocess.Popen([HOST,str(PORT+1),d1],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
said, air_ours, air_stock = queue.Queue(), queue.Queue(), queue.Queue()
def rd_ours():
    for l in ours.stdout:
        l=l.rstrip("\n"); (air_ours if l.startswith("air ") else said).put(l[4:] if l.startswith("air ") else l)
threading.Thread(target=rd_ours,daemon=True).start()
while said.get(timeout=10)!="ready": pass
def do(line):
    ours.stdin.write(line+"\n"); ours.stdin.flush(); out=[]
    while (s:=said.get(timeout=10)) not in ("ok","err"): out.append(s)
    return out, s=="ok"
log=open(d2+"/stock.log","w")
stock=None
def start():
    global stock
    stock=subprocess.Popen([STOCK,"-s","-d",d2,"-p",str(PORT+2),"-h","555"],cwd=d2,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,errors="replace")
    def rd(p):
        for l in p.stdout:
            log.write(l); log.flush()
            i=l.find("AIR ")
            if i>=0: air_stock.put(l[i+4:].strip())
    threading.Thread(target=rd,args=(stock,),daemon=True).start()
def connect():
    for _ in range(40):
        try: return TCPInterface("127.0.0.1",portNumber=PORT+2)
        except OSError: time.sleep(0.5)
    raise SystemExit("stock does not answer")
def until(what, seconds=12):
    end=time.time()+seconds
    while time.time()<end:
        r=what()
        if r: return r
        time.sleep(0.2)
    return None
LAT, LON = 473769123, 85417456
start(); app=connect()
n=app.localNode
n.localConfig.lora.region=config_pb2.Config.LoRaConfig.RegionCode.US
n.localConfig.lora.use_preset=True
n.writeConfig("lora"); time.sleep(4)
if stock.poll() is not None: start()
try: app.close()
except Exception: pass
time.sleep(1); app=connect(); n=app.localNode
print("stock:", app.metadata.firmware_version if app.metadata else "?")
STOCKNUM=app.myInfo.my_node_num
import base64
from meshtastic.protobuf import apponly_pb2
s=apponly_pb2.ChannelSet(); s.settings.add(name="Family",psk=os.urandom(32))
url="https://meshtastic.org/e/?add=true#"+base64.urlsafe_b64encode(s.SerializeToString()).decode().rstrip("=")
assert do("console channel add "+url)[1]
n.setURL(do("link 1")[0][0],addOnly=True); time.sleep(1.5)
def to_stock(h): app.sendData(bytes.fromhex(h),destinationId="^all",portNum=portnums_pb2.PortNum.SIMULATOR_APP,wantAck=False)
def drain(q):
    time.sleep(0.2)                          # the last frame is printed just after the "ok"
    while not q.empty(): q.get()
got=queue.Queue()
def heard(packet, interface): got.put((interface,packet))
pub.subscribe(heard,"meshtastic.receive.position")
def stock_hears(channel):                    # what the official app shows after our next frame
    drain(got)
    to_stock(air_ours.get(timeout=5)); end=time.time()+8
    while time.time()<end:
        try: i,p=got.get(timeout=1)
        except queue.Empty: continue
        if i is app and p["from"]!=STOCKNUM: return p, p["decoded"]["position"]
    return None, {}
def rounded(v,bits): return int(do(f"round {v} {bits}")[0][0])
def as_we_meant(p, pos, channel, bits):
    return bool(p) and p.get("channel",0)==channel and pos.get("latitudeI")==rounded(LAT,bits) and pos.get("longitudeI")==rounded(LON,bits) and pos.get("precisionBits")==bits

# ---- ours, seen by the official firmware and its app
do(f"place {LAT/1e7:.7f}, {LON/1e7:.7f}"); do("skip 60"); drain(air_ours); do("skip 4000")
check(air_ours.empty(),"sharing is off: nothing goes out")
assert do("share 1 32")[1]; do("skip 12")
p,pos=stock_hears(1); check(as_we_meant(p,pos,1,32) and pos["latitudeI"]==LAT, f"exact on the private channel: {pos.get('latitude')}, {pos.get('longitude')}")
OURS=p["from"]
check(until(lambda: app.nodesByNum.get(OURS,{}).get("position",{}).get("latitudeI")==LAT),"...and the app has it for our node")
do("share 1 13"); drain(air_ours); do("skip 3700")
p,pos=stock_hears(1); check(as_we_meant(p,pos,1,13), f"about 3 km on the private channel: {pos.get('latitude')}, {pos.get('longitude')}")
do("share 1 0"); do("share 0 32"); drain(air_ours); do("skip 3700")
p,pos=stock_hears(0); check(as_we_meant(p,pos,0,16), f"exact asked for on LongFast: about 400 m goes out: {pos.get('latitude')}, {pos.get('longitude')}")

def where(link, to, channel):             # sendPosition() of the package would wait for the answer itself
    link.sendData(mesh_pb2.Position(),destinationId=to,portNum=portnums_pb2.PortNum.POSITION_APP,wantResponse=True,channelIndex=channel)
# ---- the other way round: it asks, we answer; we ask, it answers
def stock_asks(channel):
    drain(air_stock); drain(air_ours)
    where(app,OURS,channel); end=time.time()+8
    while time.time()<end and air_ours.empty():
        try: do("hear "+air_stock.get(timeout=1))
        except queue.Empty: pass
do("share 1 11"); do("skip 320"); drain(air_ours)      # by then the timer has told them
stock_asks(1); p,pos=stock_hears(1) if not air_ours.empty() else (None,{})
check(as_we_meant(p,pos,1,11) and p["decoded"].get("requestId"),f"asked on the private channel: about 12 km: {pos.get('latitude')}, {pos.get('longitude')}")
do("share 1 0"); do("skip 320"); drain(air_ours); time.sleep(10.5)      # an app may send a position every 10 s
stock_asks(1); check(air_ours.empty(),"asked where sharing is off: no position")
do("share 1 13")

mine=TCPInterface("127.0.0.1",portNumber=PORT+1)                       # the official app, with our device
check([c.settings.module_settings.position_precision for c in mine.localNode.channels[:3]]==[16,13,0],"the app connected to ours shows the precision of each channel")
me=mine.nodesByNum[mine.myInfo.my_node_num].get("position",{})
check((me.get("latitudeI"),me.get("longitudeI"))==(LAT,LON) and mine.localNode.localConfig.position.fixed_position,"...and where we are, as a fixed position")
def set_bits(ch, bits):
    n=app.localNode; n.channels[ch].settings.module_settings.position_precision=bits; n.writeChannel(ch); time.sleep(1)
def we_show(bits, act):                      # it sends, after `act`; do we show the numbers our own rounding gives?
    drain(air_stock); act(); o=[]; end=time.time()+12
    while time.time()<end:
        try: do("hear "+air_stock.get(timeout=1))
        except queue.Empty: continue
        out,known=do(f"node {STOCKNUM:x}"); o=[int(x) for x in out[0].split()] if known else []
        if o[:3]==[rounded(LAT,bits),rounded(LON,bits),bits]: return True, o
    return False, o
place=lambda: app.localNode.setFixedPosition(LAT/1e7,LON/1e7,409)
for ch,bits in ((1,32),(1,13),(1,16),(1,11),(0,13),(0,16)):
    set_bits(1-ch,0); set_bits(ch,bits)
    r,o=we_show(bits,place)
    check(r,f"theirs with {bits} bits on channel {ch}: we show the same numbers {o}")
set_bits(0,0); set_bits(1,14)
def ask():
    drain(air_ours); where(mine,STOCKNUM,1); to_stock(air_ours.get(timeout=5))
r,o=we_show(14,ask)
check(r,f"we ask, it answers {o}")
if fails and os.environ.get("KEEP_LOG"): shutil.copy(d2+"/stock.log",os.environ["KEEP_LOG"])
print("STOCK POSITION:", "all passed" if not fails else f"{fails} FAILED")
sys.stdout.flush(); stock.kill(); ours.kill()
for d in (d1, d2): shutil.rmtree(d, True)
os._exit(fails!=0)
