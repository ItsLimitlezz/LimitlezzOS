"""The official Meshtastic firmware as the other side: both read each other on public and private channels.

  python tests/app_link/stock_firmware_test.py <host> <meshtasticd> [port, 44032; the next one is used too]

host: the test program, KEEP=<path> tests/app_link/run.sh leaves it there. meshtasticd: the official firmware built
for this computer (2.7.26: pio run -e native-macos). Only its src/platform/portduino/SimRadio.cpp needs a change, so
that raw LoRa frames get in and out: it prints "AIR <hex>" (16 byte header and content) for each frame it sends, and
takes the content of a SIMULATOR_APP packet from the app as such a frame. Channels, keys and routing stay official.
Nothing is sent on the air.
"""
import os, queue, shutil, subprocess, sys, tempfile, threading, time
from meshtastic.tcp_interface import TCPInterface
from meshtastic.protobuf import config_pb2, portnums_pb2, channel_pb2
from pubsub import pub
HOST, STOCK = sys.argv[1:3]; PORT=int(sys.argv[3]) if len(sys.argv)>3 else 44032; fails=0
def check(ok, what):
    global fails; print("ok  :" if ok else "FAIL:", what); fails += not ok
d1, d2 = tempfile.mkdtemp(), tempfile.mkdtemp()
ours = subprocess.Popen([HOST,str(PORT),d1],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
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
    stock=subprocess.Popen([STOCK,"-s","-d",d2,"-p",str(PORT+1),"-h","555"],cwd=d2,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,errors="replace")
    def rd(p):
        for l in p.stdout:
            log.write(l); log.flush()
            i=l.find("AIR ")
            if i>=0: air_stock.put(l[i+4:].strip())
    threading.Thread(target=rd,args=(stock,),daemon=True).start()
def connect():
    for _ in range(40):
        try: return TCPInterface("127.0.0.1",portNumber=PORT+1)
        except OSError: time.sleep(0.5)
    raise SystemExit("stock does not answer")
start(); app=connect()
got=queue.Queue()
def heard(packet, interface): got.put(packet)
pub.subscribe(heard,"meshtastic.receive.text")
n=app.localNode
n.localConfig.lora.region=config_pb2.Config.LoRaConfig.RegionCode.US
n.localConfig.lora.use_preset=True
n.writeConfig("lora"); time.sleep(4)
if stock.poll() is not None:
    start()
try: app.close()
except Exception: pass
time.sleep(1); app=connect(); n=app.localNode
print("stock:", app.metadata.firmware_version if app.metadata else "?", "region", n.localConfig.lora.region)
# our channels go to the stock device by our share link
import base64
from meshtastic.protobuf import apponly_pb2
def link(name,psk):
    s=apponly_pb2.ChannelSet(); s.settings.add(name=name,psk=psk); return "https://meshtastic.org/e/?add=true#"+base64.urlsafe_b64encode(s.SerializeToString()).decode().rstrip("=")
for nm,k in (("Family",os.urandom(32)),("Trail",os.urandom(16)),("Club",b"\x01")): assert do("console channel add "+link(nm,k))[0]==["[ok] 1 channel added"]
for i in (1,2,3):
    u,ok=do(f"link {i}"); n.setURL(u[0],addOnly=True); time.sleep(1.5)
def names(): return [(c.index,c.settings.name,len(c.settings.psk)) for c in n.channels if c.role!=channel_pb2.Channel.Role.DISABLED]
check([x[1:] for x in names()][1:]==[("Family",32),("Trail",16),("Club",1)], f"stock takes our links: {names()}")
def to_stock(h): app.sendData(bytes.fromhex(h),destinationId="^all",portNum=portnums_pb2.PortNum.SIMULATOR_APP,wantAck=False)
def drain(q):
    while not q.empty(): q.get()
time.sleep(1); drain(air_stock)
for i,nm in enumerate(["LongFast","Family","Trail","Club"]):       # the firmware takes one text in 2 s from an app
    time.sleep(2.5); t=f"stock says {i}"; app.sendText(t,channelIndex=i); ok=False; end=time.time()+12
    while time.time()<end and not ok:
        try: h=air_stock.get(timeout=1)
        except queue.Empty: continue
        _,o=do("hear "+h)
        lst,_=do(f"last {i}"); ok=lst==[t]
    check(ok,f"stock -> ours on {nm}")
for i,nm in enumerate(["LongFast","Family","Trail","Club"]):
    drain(air_ours); drain(got); t=f"we say {i}"; do(f"text {i} {t}"); h=air_ours.get(timeout=5); to_stock(h); r=None
    try:
        while True:
            p=got.get(timeout=6)
            if p["decoded"].get("text")==t: r=p.get("channel",0); break
    except queue.Empty: pass
    check(r==i,f"ours -> stock on {nm} (index {r})")
do("console channel add "+link("Secret",os.urandom(32))); drain(air_ours); drain(got); do("text 4 not for stock"); to_stock(air_ours.get(timeout=5))
try: got.get(timeout=4); r=True
except queue.Empty: r=False
check(not r,"a channel the stock device is not in: it shows nothing")
# the other way round: a link made from the stock device
n.channels[4].settings.name="Theirs"; n.channels[4].settings.psk=os.urandom(32); n.channels[4].role=channel_pb2.Channel.Role.SECONDARY; n.writeChannel(4); time.sleep(1.5)
o,_=do("console channel add "+n.getURL(includeAll=True)); check(o==["[ok] 1 channel added"],f"ours takes the stock device's own link: {o}")
drain(air_stock); app.sendText("on theirs",channelIndex=4); ok=False; end=time.time()+12
while time.time()<end and not ok:
    try: h=air_stock.get(timeout=1)
    except queue.Empty: continue
    do("hear "+h); ok=do("last 5")[0]==["on theirs"]
check(ok,"and hears it there")
print("STOCK FIRMWARE:", "all passed" if not fails else f"{fails} FAILED")
sys.stdout.flush(); stock.kill(); ours.kill()
for d in (d1, d2): shutil.rmtree(d, True)
os._exit(fails!=0)
