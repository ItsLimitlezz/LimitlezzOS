#!/usr/bin/env python3
"""
Model and Monte Carlo simulation for sharing ONE SX1262 between Meshtastic and
MeshCore (docs/dual-mesh-radio-design.md).

It answers: if the radio alternates between two RF profiles, what fraction of
the packets sent on each network does it catch, as a function of window
length, retune cost, preamble length and the "hold" rule (stay on a profile
while a packet is being received)?

Pure standard library, no hardware. Typical use:

    python scripts/tdm_sim.py              # full report (about a minute)
    python scripts/tdm_sim.py --selftest   # formula vs simulation, exit 1 on mismatch
    python scripts/tdm_sim.py --quick      # report with shorter runs

All times are milliseconds unless a name ends in _s.

The capture rule used everywhere (formula and simulation):

  A packet is caught when the receiver is listening on its profile
    (a) no later than n_lock symbols before the preamble ends, and
    (b) keeps listening until the hold rule takes over:
          hold "preamble": n_det symbols after it started hearing the preamble
          hold "header"  : until the LoRa header is valid (preamble + 12.25 symbols)
          hold "none"    : until the whole packet has been received.

  For a listening window L, time away A (other profile plus retunes) and a
  packet that starts at a uniformly random instant:

      P(catch) = clamp( (L - need + P - n_lock*Tsym) / (L + A), 0, 1 )

  where P is the preamble duration and need is n_det*Tsym, the header time or
  the airtime, for the three hold rules.
"""
from __future__ import annotations

import argparse
import bisect
import functools
import math
import random
import statistics
import sys
from dataclasses import dataclass, field, replace

MT, MC = 0, 1
NAMES = ("Meshtastic", "MeshCore")


# --------------------------------------------------------------------------
# LoRa profile maths (Semtech SX1261/2 datasheet rev 1.2, section 6.1.4)
# --------------------------------------------------------------------------
@dataclass(frozen=True)
class Profile:
    name: str
    freq_mhz: float
    bw_khz: float
    sf: int
    cr: int          # 5..8 means 4/5..4/8
    preamble: int    # programmed preamble symbols
    sync: int

    @property
    def tsym(self) -> float:
        return (1 << self.sf) / self.bw_khz

    @property
    def ldro(self) -> bool:
        return self.tsym >= 16.0          # RadioLib auto low-data-rate rule

    @property
    def preamble_ms(self) -> float:
        return self.preamble * self.tsym

    @property
    def header_ms(self) -> float:
        """Packet start to HEADER_VALID: preamble + 4.25 sync + 8 header symbols."""
        return (self.preamble + 4.25 + 8) * self.tsym

    def symbols(self, length: int) -> float:
        assert self.sf >= 7, "SF5/6 use a different formula"
        de = 2 if self.ldro else 0
        bits = 8 * length + 16 - 4 * self.sf + 8 + 20     # CRC on, explicit header
        coded = math.ceil(max(bits, 0) / (4 * (self.sf - de))) * self.cr
        return self.preamble + 4.25 + 8 + coded

    def airtime(self, length: int) -> float:
        return self.symbols(length) * self.tsym


# Verified 2026-12 against meshtastic/firmware (MeshRadio.h, RadioInterface.h,
# RadioLibInterface.h) and meshcore-dev/MeshCore (RadioLibWrappers.h, docs/faq.md).
PROF = (
    Profile("Meshtastic LongFast US", 906.875, 250.0, 11, 5, 16, 0x2B),
    Profile("MeshCore US narrow", 910.525, 62.5, 7, 5, 32, 0x12),
)

ADVERT_LEN = 122
RETUNE = 0.4      # one change of network in the firmware, measured on a T-Deck
LATE = 3.0        # usual lateness of a change

# Bytes on air. Approximate sizes, used for airtime tables and traffic mixes.
TYPICAL = (
    (("routing ACK", 26), ("short text", 42), ("position/telemetry", 46),
     ("NodeInfo with key", 90), ("largest frame", 255)),
    (("ACK", 8), ("short text / DM", 40), ("advert", 122), ("largest frame", 255)),
)
MIX = (
    ((26, 0.2), (42, 0.3), (46, 0.3), (90, 0.2)),
    ((8, 0.2), (40, 0.5), (122, 0.3)),
)


# --------------------------------------------------------------------------
# Closed form
# --------------------------------------------------------------------------
def catch_formula(prof: Profile, listen: float, away: float, hold: str,
                  n_det: float, n_lock: float, airtime: float = 0.0,
                  late: float = 0.0) -> float:
    """Probability of catching a packet that starts at a random instant.

    `late` is a uniform 0..late lateness of the switch decision. Lateness keeps
    the receiver listening, so on average it adds late/2 to the window.
    """
    need = {"preamble": n_det * prof.tsym, "header": prof.header_ms, "none": airtime}[hold]
    eff = listen + late / 2.0
    span = eff - need + prof.preamble_ms - n_lock * prof.tsym
    return min(1.0, max(0.0, span / (eff + away)))


def spare_preamble(prof: Profile, n_det: float, n_lock: float) -> float:
    """Longest time away that still gives full coverage with preamble hold."""
    return prof.preamble_ms - (n_det + n_lock) * prof.tsym


# --------------------------------------------------------------------------
# Simulation
# --------------------------------------------------------------------------
@dataclass
class Traffic:
    rate: float = 0.0            # messages per second
    copies: int = 1              # transmissions of each message (floods, retries)
    gap: tuple = (300.0, 3000.0)  # quiet time between copies, uniform
    mix: tuple = ()              # ((length, weight), ...)


@dataclass
class OwnTx:
    rate: float = 0.0            # our own transmissions per second
    length: int = 40
    reply_ms: float = 0.0        # exclusive wait for a reply after the transmit


@dataclass
class Config:
    # one probe per network per cycle: ("rx", listen_ms) or ("cad", symbols)
    probe: tuple = (("rx", 286.0), ("rx", 186.0))
    retune: float = 14.0         # dead time for each profile change
    late: float = 0.0            # uniform 0..late lateness of each switch decision
    hold: str = "preamble"       # none | header | preamble
    n_det: float = 6.0
    n_lock: float = 6.0
    need_sd: float = 0.0         # spread of the symbols needed, packet by packet (standard deviation)
    false_rate: float = 0.0      # false preambles per second of listening; each holds the radio for a header time
    proc: float = 2.0            # read and handle a received frame
    traffic: tuple = (Traffic(), Traffic())
    own: tuple = (OwnTx(), OwnTx())
    relay: str = "none"          # Meshtastic messages we hear: none | always | cancel (as a stock client:
                                 # not if a neighbour's copy is heard while ours is waiting)
    adverts_h: float = 0.0       # our MeshCore adverts per hour
    # fairness
    payback: bool = False        # repay exclusive time with a priority window
    repay: float = 1.0           # fraction of exclusive time that becomes debt (1 = strict)
    charge_idle: bool = False    # blind slots: every millisecond tuned counts
    share: tuple = (0.5, 0.5)
    burst_cap: float = 300.0     # longest single payback window
    debt_cap: float = 4000.0     # debt beyond this is forgiven
    threshold: float = 60.0      # do not bother repaying less than this
    # channel activity detection
    cad_extra: float = 0.5       # CAD lasts (symbols + cad_extra) symbol times
    cad_p_det: float = 0.95
    cad_p_false: float = 0.01
    cad_rx_entry: float = 1.0
    cad_fail_syms: float = 10.0  # give up this many symbols after a fruitless CAD hit


@dataclass
class Result:
    offered: list = field(default_factory=lambda: [0, 0])
    caught: list = field(default_factory=lambda: [0, 0])
    msgs: list = field(default_factory=lambda: [0, 0])
    delivered: list = field(default_factory=lambda: [0, 0])
    tuned: list = field(default_factory=lambda: [0.0, 0.0])
    exclusive: list = field(default_factory=lambda: [0.0, 0.0])
    gap_max: list = field(default_factory=lambda: [0.0, 0.0])
    gaps: list = field(default_factory=lambda: [[], []])
    air: dict = field(default_factory=lambda: {"own": 0.0, "relay": 0.0, "advert": 0.0})   # ms we transmitted
    relays: list = field(default_factory=lambda: [0, 0])      # sent, cancelled
    duration: float = 0.0

    def catch(self, n: int) -> float:
        return self.caught[n] / self.offered[n] if self.offered[n] else float("nan")

    def deliver(self, n: int) -> float:
        return self.delivered[n] / self.msgs[n] if self.msgs[n] else float("nan")

    def gap_pct(self, n: int, q: float) -> float:
        g = sorted(self.gaps[n])
        return g[min(len(g) - 1, int(q * len(g)))] if g else 0.0


def pick(rng: random.Random, mix: tuple) -> int:
    x = rng.random() * sum(w for _, w in mix)
    for length, w in mix:
        x -= w
        if x <= 0:
            return length
    return mix[-1][0]


def make_traffic(rng: random.Random, prof: Profile, tr: Traffic, horizon: float):
    """Return parallel lists (start, end, message id), sorted by start."""
    out = []
    msg = 0
    if tr.rate > 0:
        t = 0.0
        while True:
            t += rng.expovariate(tr.rate) * 1000.0
            if t >= horizon:
                break
            air = prof.airtime(pick(rng, tr.mix))
            s = t
            for _ in range(tr.copies):
                out.append((s, s + air, msg))
                s += air + rng.uniform(*tr.gap)
            msg += 1
    out.sort()
    return [p[0] for p in out], [p[1] for p in out], [p[2] for p in out], msg


class Sim:
    def __init__(self, cfg: Config, duration_s: float, seed: int = 1):
        self.cfg = cfg
        self.rng = random.Random(seed)
        self.end = duration_s * 1000.0
        self.res = Result(duration=self.end)
        self.st, self.en, self.mid = [None, None], [None, None], [None, None]
        self.got = [set(), set()]
        for n in (MT, MC):
            self.st[n], self.en[n], self.mid[n], self.res.msgs[n] = make_traffic(
                self.rng, PROF[n], cfg.traffic[n], self.end)
            self.res.offered[n] = len(self.st[n])
        self.more = [[self.rng.gauss(0.0, cfg.need_sd) * PROF[n].tsym for _ in self.st[n]] if cfg.need_sd else None
                     for n in (MT, MC)]
        self.maxair = [PROF[n].airtime(255) for n in (MT, MC)]
        self.idx = [0, 0]
        self.t = 0.0
        self.cur = -1
        self.last_end = [0.0, 0.0]
        self.cad_ignore = [False, False]
        self.bal = 0.0               # > 0: Meshtastic owes MeshCore; weighted ms
        self.tx = []
        for n in (MT, MC):
            o = cfg.own[n]
            if o.rate > 0:
                t = 0.0
                while True:
                    t += self.rng.expovariate(o.rate) * 1000.0
                    if t >= self.end:
                        break
                    self.tx.append((t, n, "own", o.length, None))
        if cfg.adverts_h > 0:
            t = self.rng.uniform(0.0, 3600e3 / cfg.adverts_h)
            while t < self.end:
                self.tx.append((t, MC, "advert", ADVERT_LEN, None))
                t += 3600e3 / cfg.adverts_h
        self.tx.sort(key=lambda e: e[0])
        self.waiting = {}            # message id -> our relay of it, still queued
        self.dropped = set()
        self.txi = 0

    # ---- bookkeeping -----------------------------------------------------
    def tune(self, n: int) -> None:
        if self.cur != n:
            self.t += self.cfg.retune
            self.cur = n

    def begin_listen(self, n: int) -> None:
        gap = self.t - self.last_end[n]
        if gap > self.res.gap_max[n]:
            self.res.gap_max[n] = gap
        self.res.gaps[n].append(gap)

    def charge(self, n: int, ms: float, repayment: bool = False) -> None:
        """Book exclusive time on network n and move the fairness balance."""
        self.res.exclusive[n] += ms
        weight = 1.0 if repayment else self.cfg.repay
        self.bal += (1 if n == MT else -1) * ms * weight * self.cfg.share[1 - n]

    def end_listen(self, n: int, start: float, charged: float) -> None:
        self.res.tuned[n] += self.t - start
        self.charge(n, (self.t - start) if self.cfg.charge_idle else charged)
        self.last_end[n] = self.t

    # ---- receiving -------------------------------------------------------
    def lock_by(self, n: int, i: int) -> float:
        """The latest instant from which packet i can still be received."""
        more = self.more[n][i] if self.more[n] else 0.0
        return self.st[n][i] + PROF[n].preamble_ms - max(0.0, self.cfg.n_lock * PROF[n].tsym + more)

    def listen(self, n: int, until: float, hold: str, stop_on_rx: bool = False):
        """Listen on n from self.t to `until`. Returns (exclusive ms, packets)."""
        cfg, prof = self.cfg, PROF[n]
        det = cfg.n_det * prof.tsym
        st, en = self.st[n], self.en[n]
        i = self.idx[n]
        u = self.t
        charged = 0.0
        count = 0
        while True:
            while i < len(st) and self.lock_by(n, i) < u:
                i += 1                                  # preamble can no longer be locked
            if i >= len(st) or st[i] >= until:
                break
            s = st[i]
            if hold == "preamble":
                decided = max(u, s) + max(0.0, det + (self.more[n][i] if self.more[n] else 0.0))
            elif hold == "header":
                decided = s + prof.header_ms
            else:
                decided = en[i]
            if decided > until:
                break                                   # the switch aborts this packet
            self.res.caught[n] += 1
            if n == MT and cfg.relay != "none":
                self.relay_heard(i)
            self.got[n].add(self.mid[n][i])
            charged += en[i] - max(u, s)
            count += 1
            u = en[i] + cfg.proc
            i += 1
            if u >= until or stop_on_rx:
                break
        self.idx[n] = i
        self.t = u if (stop_on_rx and count) else max(u, until)
        return charged, count

    def relay_heard(self, i: int) -> None:
        """A Meshtastic packet was received: queue our relay, or drop the one waiting."""
        msg = self.mid[MT][i]
        if msg in self.got[MT]:
            if self.cfg.relay == "cancel" and msg in self.waiting:
                del self.waiting[msg]
                self.dropped.add(msg)
                self.res.relays[1] += 1
            return
        air = self.en[MT][i] - self.st[MT][i]
        if self.cfg.relay == "cancel":      # 16 slots of 28 ms for routers, then up to 2^CW slots
            delay = (16 + self.rng.randrange(1 << self.rng.randint(3, 8))) * 28.0
        else:
            delay = self.rng.uniform(200.0, 1200.0)
        at = self.en[MT][i] + delay
        k = bisect.bisect_right([e[0] for e in self.tx[self.txi:self.txi + 200]], at) + self.txi
        self.tx.insert(k, (at, MT, "relay", air, msg))
        self.waiting[msg] = at

    def probe_rx(self, n: int, listen_ms: float) -> None:
        self.tune(n)
        self.begin_listen(n)
        start = self.t
        until = self.t + listen_ms + self.rng.uniform(0.0, self.cfg.late)
        if self.cfg.false_rate and self.rng.random() < self.cfg.false_rate * listen_ms / 1000.0:
            until += PROF[n].header_ms
        charged, _ = self.listen(n, until, self.cfg.hold)
        self.end_listen(n, start, charged)

    def on_air(self, n: int, a: float, b: float) -> bool:
        st, en = self.st[n], self.en[n]
        j = bisect.bisect_right(st, a) - 1
        while j >= 0 and st[j] > a - self.maxair[n]:
            if en[j] >= b:
                return True
            j -= 1
        return False

    def probe_cad(self, n: int, symbols: float) -> None:
        cfg, prof = self.cfg, PROF[n]
        self.tune(n)
        self.begin_listen(n)
        start = self.t
        a = self.t
        b = a + (symbols + cfg.cad_extra) * prof.tsym
        busy = self.on_air(n, a, b)
        hit = (busy and self.rng.random() < cfg.cad_p_det) or \
              (not busy and self.rng.random() < cfg.cad_p_false)
        self.t = b + self.rng.uniform(0.0, cfg.late)
        charged = 0.0
        if not hit:
            self.cad_ignore[n] = False
        elif not self.cad_ignore[n]:
            self.t += cfg.cad_rx_entry
            charged, count = self.listen(n, self.t + cfg.cad_fail_syms * prof.tsym,
                                         "preamble", stop_on_rx=True)
            if not count:
                self.cad_ignore[n] = True      # mid-packet energy: wait for a clear channel
        self.end_listen(n, start, charged)

    def exclusive_window(self, n: int, ms: float, stop_on_rx: bool, repayment: bool = False) -> None:
        self.tune(n)
        self.begin_listen(n)
        start = self.t
        self.listen(n, self.t + ms, "preamble", stop_on_rx=stop_on_rx)
        self.res.tuned[n] += self.t - start
        self.charge(n, self.t - start, repayment)
        self.last_end[n] = self.t

    def transmit(self, n: int, kind: str, length: float) -> None:
        o = self.cfg.own[n]
        self.tune(n)
        on_air = length if kind == "relay" else PROF[n].airtime(int(length))    # a relay is as long as what it repeats
        self.res.air[kind] += on_air
        air = self.rng.uniform(0.0, 50.0) + on_air
        self.t += air
        self.res.tuned[n] += air
        self.charge(n, air)
        self.last_end[n] = self.t
        if o.reply_ms > 0 and kind == "own":
            self.exclusive_window(n, o.reply_ms, stop_on_rx=True)

    # ---- main loop -------------------------------------------------------
    def cycle_estimate(self):
        per = []
        for n in (MT, MC):
            kind, val = self.cfg.probe[n]
            d = val if kind == "rx" else (val + self.cfg.cad_extra) * PROF[n].tsym
            per.append(d + self.cfg.late / 2.0)
        return per, per[0] + per[1] + 2 * self.cfg.retune

    def next_event(self) -> float:
        nxt = self.end
        for n in (MT, MC):
            i, st = self.idx[n], self.st[n]
            while i < len(st) and self.lock_by(n, i) < self.t:
                i += 1
            self.idx[n] = i
            if i < len(st):
                nxt = min(nxt, st[i])
        if self.txi < len(self.tx):
            nxt = min(nxt, self.tx[self.txi][0])
        return nxt

    def run(self) -> Result:
        cfg = self.cfg
        per, cyc = self.cycle_estimate()
        nxt = MT
        owe_probe = False       # after an exclusive episode the other network is probed first
        while self.t < self.end:
            if not owe_probe and self.txi < len(self.tx) and self.tx[self.txi][0] <= self.t:
                _, n, kind, length, msg = self.tx[self.txi]
                self.txi += 1
                if kind == "relay":
                    if msg in self.dropped:
                        self.dropped.discard(msg)
                        continue
                    self.waiting.pop(msg, None)
                    self.res.relays[0] += 1
                self.transmit(n, kind, length)
                nxt = 1 - n
                owe_probe = True
                continue
            if cfg.payback and not owe_probe:
                creditor = MC if self.bal > 0 else MT
                debtor = 1 - creditor
                owed = abs(self.bal) / cfg.share[debtor]    # exclusive ms the creditor is due
                if owed > cfg.debt_cap:                     # forgive debt beyond the cap
                    owed = cfg.debt_cap
                    self.bal = math.copysign(owed * cfg.share[debtor], self.bal)
                if owed > cfg.threshold:
                    self.exclusive_window(creditor, min(owed, cfg.burst_cap), stop_on_rx=False, repayment=True)
                    nxt = debtor
                    owe_probe = True
                    continue
            # nothing near: skip whole idle cycles (never while a probe or repayment is owed)
            ahead = 0.0 if owe_probe else self.next_event() - self.t
            if ahead > 4 * cyc:
                k = int(ahead / cyc) - 2
                self.t += k * cyc
                for n in (MT, MC):
                    self.res.tuned[n] += k * per[n]
                    if cfg.charge_idle:
                        self.charge(n, k * per[n])
                    self.last_end[n] += k * cyc
            kind, val = cfg.probe[nxt]
            if kind == "rx":
                self.probe_rx(nxt, val)
            else:
                self.probe_cad(nxt, val)
            owe_probe = False
            nxt = 1 - nxt
        for n in (MT, MC):
            self.res.delivered[n] = len(self.got[n])
        return self.res


def simulate(cfg: Config, duration_s: float, seed: int = 1) -> Result:
    return Sim(cfg, duration_s, seed).run()


# --------------------------------------------------------------------------
# Report helpers
# --------------------------------------------------------------------------
def isolated(n: int, length: int, rate: float = 0.004) -> tuple:
    """Traffic on one network only, sparse enough that packets never interact."""
    tr = [Traffic(), Traffic()]
    tr[n] = Traffic(rate=rate, copies=1, mix=((length, 1.0),))
    return tuple(tr)


def pct(x: float) -> str:
    return "  n/a" if x != x else f"{100 * x:5.1f}"


def sniff_windows(n: float, retune: float, margin: float = 3.0):
    """Shortest windows that equalise coverage of the two networks (preamble hold)."""
    d = [n * PROF[i].tsym for i in (MT, MC)]
    e = [spare_preamble(PROF[i], n, n) for i in (MT, MC)]
    l_mt = d[MT] + margin
    l_mc = max(d[MC] + margin, l_mt + e[MT] - e[MC])
    if e[MC] >= l_mt + 2 * retune:
        # MeshCore is already fully covered: give Meshtastic all the slack it can use
        l_mc = max(d[MC] + margin, min(l_mc, e[MT] - 2 * retune))
    return l_mt, l_mc


@functools.lru_cache(maxsize=None)
def firmware_windows(need: float, sd: float = 0.0, retune: float = RETUNE):
    """The rule in the firmware (hop_windows() in src/radio_hop.h): of all pairs of windows the
    one with which it expects to hear most, as the mean of both networks. The packets need
    `need` preamble symbols, with a standard deviation of `sd`. One that needs more than the
    window has room for is missed; of the others at least 6 symbols must be left when a window
    opens, or as many as they need. Each window is half a symbol and 1 ms longer than its room.
    The firmware also counts packets with a shorter preamble; here all have the usual one."""
    needs = [need] if not sd else [round(4 * statistics.NormalDist(need, sd).inv_cdf((k + 0.5) / 25)) / 4 for k in range(25)]

    def windows(n: int):
        rooms = sorted(set(range(5, 45)) | {x for x in needs if x > 5})
        return [(r, (r + 0.5) * PROF[n].tsym + 1.0) for r in rooms if r <= 10 or (r + 0.5) * PROF[n].tsym + 1.0 <= 90.0]

    def catch(n: int, room: float, window: float, cycle: float) -> float:
        left = [window + PROF[n].preamble_ms - (x + max(x, 6.0)) * PROF[n].tsym for x in needs if x <= room]
        return sum(min(cycle, max(0.0, x)) for x in left) / cycle

    best = (-1.0, 0.0, 0.0)
    for r_mt, l_mt in windows(MT):
        for r_mc, l_mc in windows(MC):
            cycle = l_mt + l_mc + 2 * retune + LATE
            best = max(best, (catch(MT, r_mt, l_mt, cycle) + catch(MC, r_mc, l_mc, cycle), l_mt, l_mc))
    return best[1:]


def section(title: str) -> None:
    print()
    print(title)
    print("-" * len(title))


def report_profiles() -> None:
    section("1. Profiles")
    print(f"{'':24}{'Meshtastic':>14}{'MeshCore':>14}")
    rows = (
        ("frequency MHz", lambda p: f"{p.freq_mhz:.3f}"),
        ("bandwidth kHz", lambda p: f"{p.bw_khz:g}"),
        ("spreading factor", lambda p: f"SF{p.sf}"),
        ("coding rate", lambda p: f"4/{p.cr}"),
        ("preamble symbols", lambda p: f"{p.preamble}"),
        ("sync word", lambda p: f"0x{p.sync:02X}"),
        ("symbol time ms", lambda p: f"{p.tsym:.3f}"),
        ("preamble ms", lambda p: f"{p.preamble_ms:.1f}"),
        ("start to header ms", lambda p: f"{p.header_ms:.1f}"),
        ("low data rate opt", lambda p: "on" if p.ldro else "off"),
    )
    for label, fn in rows:
        print(f"{label:24}{fn(PROF[MT]):>14}{fn(PROF[MC]):>14}")
    for n in (MT, MC):
        print(f"\n{NAMES[n]} airtime:")
        for label, length in TYPICAL[n]:
            p = PROF[n]
            print(f"  {label:22}{length:4d} B  {p.symbols(length):7.2f} sym  {p.airtime(length):7.0f} ms")
    print("\nSpare preamble E = P - (n_det + n_lock) * Tsym  (full coverage needs time away <= E):")
    for k in (4, 5, 6, 8):
        print(f"  n = {k}:  Meshtastic {spare_preamble(PROF[MT], k, k):6.1f} ms"
              f"   MeshCore {spare_preamble(PROF[MC], k, k):6.1f} ms")


def check_cases():
    """(label, cfg, network, packet length)"""
    cases = []
    for hold in ("none", "header", "preamble"):
        for n, length in ((MT, 42), (MC, 40)):
            cases.append((f"500 ms cycle 50/50, hold {hold}",
                          Config(probe=(("rx", 236.0), ("rx", 236.0)), retune=14.0, hold=hold),
                          n, length))
    cases.append(("60/40 as coded, hold none, MC ACK",
                  Config(probe=(("rx", 286.0), ("rx", 186.0)), retune=14.0, hold="none"), MC, 8))
    cases.append(("60/40, late 0..40, hold header",
                  Config(probe=(("rx", 286.0), ("rx", 186.0)), retune=14.0, hold="header", late=40.0),
                  MT, 42))
    for n in (MT, MC):
        cases.append(("100 ms cycle, retune 2",
                      Config(probe=(("rx", 52.0), ("rx", 44.0)), retune=2.0), n, 40))
        cases.append(("100 ms cycle, retune 14",
                      Config(probe=(("rx", 40.0), ("rx", 32.0)), retune=14.0), n, 40))
        cases.append(("40 ms cycle, retune 14 (window < n_det)",
                      Config(probe=(("rx", 6.0), ("rx", 6.0)), retune=14.0), n, 40))
        cases.append(("sniff n=4, retune 2",
                      Config(probe=(("rx", 36.0), ("rx", 36.0)), retune=2.0, n_det=4, n_lock=4), n, 40))
    return cases


def report_check(packets: int, seed: int) -> bool:
    section("2. Formula against simulation (one network at a time, sparse packets)")
    print(f"{'case':42}{'net':>11}{'formula':>9}{'sim':>8}{'diff':>7}")
    ok = True
    rate = 0.004
    for label, cfg, n, length in check_cases():
        other = cfg.probe[1 - n][1]
        listen = cfg.probe[n][1]
        f = catch_formula(PROF[n], listen, other + cfg.late / 2 + 2 * cfg.retune, cfg.hold,
                          cfg.n_det, cfg.n_lock, PROF[n].airtime(length), cfg.late)
        if listen < cfg.n_det * PROF[n].tsym and cfg.hold == "preamble":
            f = 0.0
        r = simulate(replace(cfg, traffic=isolated(n, length, rate)), packets / rate, seed)
        s = r.catch(n)
        tol = 3.5 * math.sqrt(max(f * (1 - f), 0.02) / max(r.offered[n], 1)) + 0.012
        good = abs(s - f) <= tol
        ok &= good
        print(f"{label:42}{NAMES[n]:>11}{pct(f):>9}{pct(s):>8}{100 * (s - f):+7.1f}"
              f"{'' if good else '  MISMATCH'}")
    print("result:", "formula and simulation agree" if ok else "MISMATCH")
    return ok


def report_cycle_sweep(packets: int, seed: int) -> None:
    section("3. Cycle length, equal listening windows, preamble hold, n_det = n_lock = 6")
    print("Each cell: catch % Meshtastic / MeshCore (formula; simulation in brackets).")
    print(f"{'cycle ms':>9}{'retune 14 ms':>34}{'retune 2 ms':>34}")
    rate = 0.004
    for cyc in (2000, 1000, 500, 250, 160, 120, 100, 80, 60, 40):
        cells = []
        for g in (14.0, 2.0):
            listen = cyc / 2.0 - g
            if listen <= 0:
                cells.append("window gone".rjust(34))
                continue
            f, s = [], []
            for n in (MT, MC):
                fn = catch_formula(PROF[n], listen, listen + 2 * g, "preamble", 6, 6)
                if listen < 6 * PROF[n].tsym:
                    fn = 0.0
                f.append(fn)
                cfg = Config(probe=(("rx", listen), ("rx", listen)), retune=g,
                             traffic=isolated(n, 40, rate))
                s.append(simulate(cfg, packets / 4 / rate, seed).catch(n))
            cells.append(f"{pct(f[MT])}/{pct(f[MC])}  [{pct(s[MT])}/{pct(s[MC])}]".rjust(34))
        print(f"{cyc:9d}{cells[0]}{cells[1]}")


def scenarios(n_min: float):
    """(label, cfg) for the now-versus-proposed table."""
    l_mt, l_mc = sniff_windows(n_min, 2.0)
    base = dict(n_det=n_min, n_lock=n_min)
    mc_win = max(18.0, n_min * PROF[MC].tsym + 1.5)
    return (
        ("A  now 60/40, hold inert, loop 0..30", Config(probe=(("rx", 286.0), ("rx", 186.0)), retune=14.0, hold="none", late=30.0, **base)),
        ("A' now 50/50, hold inert, loop 0..30", Config(probe=(("rx", 236.0), ("rx", 236.0)), retune=14.0, hold="none", late=30.0, **base)),
        ("B  now 50/50, if the header hold works", Config(probe=(("rx", 236.0), ("rx", 236.0)), retune=14.0, hold="header", late=30.0, **base)),
        ("C  stage 1: 50/50, preamble hold", Config(probe=(("rx", 236.0), ("rx", 236.0)), retune=14.0, hold="preamble", late=30.0, **base)),
        ("D  stage 3: sniff windows, retune 2", Config(probe=(("rx", l_mt), ("rx", l_mc)), retune=2.0, late=3.0, **base)),
        ("E  stage 4: CAD on MT + sniff on MC", Config(probe=(("cad", 2.0), ("rx", mc_win)), retune=2.0, late=3.0, **base)),
        ("F  CAD on both", Config(probe=(("cad", 2.0), ("cad", 2.0)), retune=2.0, late=3.0, **base)),
    )


def report_scenarios(packets: int, seed: int) -> None:
    section("4. Now against proposed: catch % of an isolated packet")
    print("Meshtastic 42 B text (559 ms) / MeshCore 40 B text (213 ms). CAD rows assume 95 %")
    print("detection per scan and 1 % false alarms. Columns: symbols needed to detect and lock.")
    ns = (4, 5, 6, 8)
    print(f"{'scheme':42}" + "".join(f"{'n = ' + str(k):>14}" for k in ns))
    rate = 0.004
    table = {}
    for k in ns:
        for label, cfg in scenarios(k):
            res = []
            for n, length in ((MT, 42), (MC, 40)):
                r = simulate(replace(cfg, traffic=isolated(n, length, rate)), packets / 4 / rate, seed)
                res.append(r.catch(n))
            table.setdefault(label, []).append(res)
    for label, vals in table.items():
        cells = "".join(f"{pct(v[MT]).strip():>7}/{pct(v[MC]).strip():<6}" for v in vals)
        print(f"{label:42}{cells}")
    print("Sniff windows used in row D (Meshtastic/MeshCore ms):",
          ", ".join(f"n={k}: {sniff_windows(k, 2.0)[0]:.0f}/{sniff_windows(k, 2.0)[1]:.0f}" for k in ns))


def report_jitter(packets: int, seed: int) -> None:
    section("5. Scheduler lateness (shared SPI bus, UI frames), n = 6")
    print("Catch % Meshtastic / MeshCore for an isolated packet.")
    print(f"{'lateness uniform 0..':>22}{'sniff 52/44':>16}{'CAD MT + sniff MC':>22}{'CAD both':>16}")
    rate = 0.004
    for late in (0.0, 3.0, 8.0, 16.0, 30.0, 100.0):
        cells = []
        for probe in ((("rx", 52.0), ("rx", 44.0)), (("cad", 2.0), ("rx", 18.0)), (("cad", 2.0), ("cad", 2.0))):
            res = []
            for n in (MT, MC):
                cfg = Config(probe=probe, retune=2.0, late=late, traffic=isolated(n, 40, rate))
                res.append(simulate(cfg, packets / 4 / rate, seed).catch(n))
            cells.append(f"{pct(res[MT]).strip()}/{pct(res[MC]).strip()}")
        print(f"{late:19.0f} ms{cells[0]:>16}{cells[1]:>22}{cells[2]:>16}")


LOADS = (
    ("balanced: a new message every 20 s on each network",
     (Traffic(rate=0.05, copies=3, gap=(500.0, 4000.0), mix=MIX[MT]),
      Traffic(rate=0.05, copies=2, gap=(100.0, 1500.0), mix=MIX[MC]))),
    ("busy Meshtastic (a message every 6 s, about 30 % channel use), quiet MeshCore (one a minute)",
     (Traffic(rate=1 / 6.0, copies=3, gap=(500.0, 4000.0), mix=MIX[MT]),
      Traffic(rate=1 / 60.0, copies=2, gap=(100.0, 1500.0), mix=MIX[MC]))),
)


def report_load(hours: float, seed: int) -> None:
    section("6. Both networks busy: packets, messages, shares, longest blind time")
    print("Assumed: each Meshtastic message is on air 3 times (floods), each MeshCore message 2")
    print("times; we send one message a minute on each network and wait for a reply (now: MeshCore")
    print("700 ms; proposed: Meshtastic 300 ms, MeshCore 250 ms).")
    own = (OwnTx(rate=1 / 60.0, length=42, reply_ms=300.0), OwnTx(rate=1 / 60.0, length=40, reply_ms=250.0))
    own_now = (OwnTx(rate=1 / 60.0, length=42, reply_ms=0.0), OwnTx(rate=1 / 60.0, length=40, reply_ms=700.0))
    sn = sniff_windows(6, 2.0)
    slots = dict(retune=14.0, late=30.0, own=own_now, charge_idle=True)
    hop = dict(retune=2.0, late=3.0, own=own)
    rows = (
        ("now 60/40, hold inert", Config(probe=(("rx", 286.0), ("rx", 186.0)), hold="none", share=(0.6, 0.4), **slots)),
        ("now 50/50, hold inert", Config(probe=(("rx", 236.0), ("rx", 236.0)), hold="none", **slots)),
        ("stage 1: 50/50, preamble hold", Config(probe=(("rx", 236.0), ("rx", 236.0)), **slots)),
        ("stage 1, strict 50/50", Config(probe=(("rx", 236.0), ("rx", 236.0)), payback=True, **slots)),
        ("stage 3: sniff, no repayment", Config(probe=(("rx", sn[0]), ("rx", sn[1])), **hop)),
        ("stage 3: sniff, repay 25 %", Config(probe=(("rx", sn[0]), ("rx", sn[1])), payback=True, repay=0.25, **hop)),
        ("stage 3: sniff, strict 50/50", Config(probe=(("rx", sn[0]), ("rx", sn[1])), payback=True, repay=1.0, **hop)),
        ("stage 4: CAD MT, no repayment", Config(probe=(("cad", 2.0), ("rx", 18.0)), **hop)),
        ("stage 4: CAD MT, repay 25 %", Config(probe=(("cad", 2.0), ("rx", 18.0)), payback=True, repay=0.25, **hop)),
        ("stage 4: CAD MT, strict 50/50", Config(probe=(("cad", 2.0), ("rx", 18.0)), payback=True, repay=1.0, **hop)),
    )
    for title, traffic in LOADS:
        print(f"\nLoad: {title}")
        print(f"{'scheme':31}{'packets %':>14}{'messages %':>14}{'exclusive s/h':>16}{'excl share':>12}{'blind p99 / max ms':>24}")
        for label, cfg in rows:
            r = simulate(replace(cfg, traffic=traffic), hours * 3600.0, seed)
            ex = [r.exclusive[n] / 1000.0 / hours for n in (MT, MC)]
            tot = (ex[MT] + ex[MC]) or 1.0
            print(f"{label:31}{pct(r.catch(MT)).strip():>7}/{pct(r.catch(MC)).strip():<6}"
                  f"{pct(r.deliver(MT)).strip():>7}/{pct(r.deliver(MC)).strip():<6}"
                  f"{ex[MT]:9.0f}/{ex[MC]:<6.0f}"
                  f"{100 * ex[MT] / tot:6.0f}/{100 * ex[MC] / tot:<5.0f}"
                  f"{r.gap_pct(MT, 0.99):7.0f}/{r.gap_max[MT]:<6.0f}{r.gap_pct(MC, 0.99):6.0f}/{r.gap_max[MC]:<6.0f}")
    print("\nexclusive = time the radio was committed to one network and deaf to the other")
    print("(receiving a packet, transmitting, waiting for a reply; for blind slots, all tuned time).")
    print("blind = time between two listening periods on that network, 99th percentile / longest.")


def report_windows(packets: int, seed: int) -> None:
    section("7. The windows the firmware uses, by the preamble symbols the chip needs")
    print(f"{'needs':>6}{'windows ms':>14}{'catch % Meshtastic/MeshCore':>30}{'windows for 6':>18}{'for 8':>14}")
    rate = 0.004
    for need in (4, 6, 6.5, 7, 8, 9):
        cells = []
        for win in (firmware_windows(need), firmware_windows(6), firmware_windows(8)):
            res = []
            for n in (MT, MC):
                cfg = Config(probe=(("rx", win[MT]), ("rx", win[MC])), retune=RETUNE, late=2 * LATE,
                             n_det=need, n_lock=need, traffic=isolated(n, 40, rate))
                res.append(simulate(cfg, packets / 4 / rate, seed).catch(n))
            cells.append(f"{pct(res[MT]).strip()}/{pct(res[MC]).strip()}")
        w = firmware_windows(need)
        print(f"{need:6g}{f'{w[MT]:.0f}/{w[MC]:.0f}':>14}{cells[0]:>30}{cells[1]:>18}{cells[2]:>14}")
    print("Windows shorter than the chip needs hear nothing in this model (last two columns).")


def harsh(n: int, need: float, sd: float, false_rate: float, duration_s: float, seed: int) -> float:
    """Catch rate when the need varies from packet to packet."""
    win = firmware_windows(need, sd)
    cfg = Config(probe=(("rx", win[MT]), ("rx", win[MC])), retune=RETUNE, late=2 * LATE, n_det=need, n_lock=need,
                 need_sd=sd, false_rate=false_rate, traffic=isolated(n, 40, 0.004))
    return simulate(cfg, duration_s, seed).catch(n)


def report_harsh(packets: int, seed: int) -> None:
    section("9. The same with a chip and a band that are less kind")
    print("The symbols needed vary from packet to packet (standard deviation), and noise looks like")
    print("a preamble (per second of listening). Catch % Meshtastic/MeshCore.")
    print(f"{'needs':>6}{'spread':>8}" + "".join(f"{f'{f:g} false/s':>16}" for f in (0, 0.1, 0.5, 2)))
    for need in (5, 6, 7):
        for sd in (0, 0.5, 1.0, 1.5):
            row = ""
            for f in (0, 0.1, 0.5, 2):
                r = [harsh(n, need, sd, f, packets / 4 / 0.004, seed) for n in (MT, MC)]
                row += f"{f'{pct(r[MT]).strip()}/{pct(r[MC]).strip()}':>16}"
            print(f"{need:6g}{sd:8g}{row}")
    print("Missed channel checks, waiting for BUSY and own traffic come on top; see the design document.")


def report_airtime(hours: float, seed: int) -> None:
    section("8. What we put on the air, seconds per hour")
    print("before: every message relayed once after 0.2-1.2 s, a MeshCore advert every 4 minutes;")
    print("after:  relays wait 0.45-7.6 s and are dropped when a neighbour's copy is heard,")
    print("        adverts twice a day at most.")
    w = firmware_windows(6)
    own = (OwnTx(rate=1 / 60.0, length=42, reply_ms=300.0), OwnTx(rate=1 / 60.0, length=40, reply_ms=250.0))
    for title, traffic in LOADS:
        print(f"\nLoad: {title}")
        print(f"{'':8}{'relays':>9}{'adverts':>9}{'own msgs':>10}{'relays sent/dropped':>21}{'packets %':>14}{'messages %':>14}")
        for label, relay, adv in (("before", "always", 15.0), ("after", "cancel", 1 / 12.0)):
            cfg = Config(probe=(("rx", w[MT]), ("rx", w[MC])), retune=RETUNE, late=2 * LATE, own=own,
                         payback=True, repay=0.25, relay=relay, adverts_h=adv, traffic=traffic)
            r = simulate(cfg, hours * 3600.0, seed)
            air = {k: v / 1000.0 / hours for k, v in r.air.items()}
            print(f"{label:8}{air['relay']:9.0f}{air['advert']:9.2f}{air['own']:10.0f}"
                  f"{f'{r.relays[0]}/{r.relays[1]}':>21}"
                  f"{pct(r.catch(MT)).strip():>7}/{pct(r.catch(MC)).strip():<6}"
                  f"{pct(r.deliver(MT)).strip():>7}/{pct(r.deliver(MC)).strip():<6}")
    print("\nThe neighbours' copies follow 0.5-4 s apart here; how many relays are dropped depends on that\nand on signal strength: we wait longest, and drop most, when the sender is close.")


def radiolib_airtime_us(prof: Profile, length: int) -> int:
    """Port of RadioLib 6.6.0 SX126x::getTimeOnAir() integer arithmetic (SF7..12)."""
    sym_us = int(((1000 * 10) << prof.sf) / (prof.bw_khz * 10))
    divisor = 4 * (prof.sf - 2) if sym_us >= 16000 else 4 * prof.sf
    bits = max(8 * length + 16 - 4 * prof.sf + 8 + 20, 0)
    coded = (bits + divisor - 1) // divisor
    nsym_x4 = (prof.preamble + 8) * 4 + 17 + coded * prof.cr * 4
    return (sym_us * nsym_x4) // 4


def selftest(seed: int) -> int:
    ok = report_check(6000, seed)
    for n in (MT, MC):
        for length in (1, 8, 26, 40, 42, 90, 122, 200, 255):
            mine = PROF[n].airtime(length)
            lib = radiolib_airtime_us(PROF[n], length) / 1000.0
            if abs(mine - lib) > 0.002:
                print(f"airtime mismatch {NAMES[n]} {length} B: {mine:.3f} ms != RadioLib {lib:.3f} ms")
                ok = False
    print("airtime against RadioLib getTimeOnAir():", "agree" if ok else "MISMATCH")
    # the firmware's windows (docs/dual-mesh-radio-design.md, "As built")
    for need, a, b in ((4, 46.1, 45.0), (5, 46.1, 36.8), (6, 54.2, 28.6), (6.5, 58.3, 20.5), (7, 62.4, 16.4), (8, 70.6, 18.4), (9, 78.8, 20.5)):
        w = firmware_windows(need)
        if abs(w[MT] - a) > 0.1 or abs(w[MC] - b) > 0.1:
            print(f"windows for {need} symbols: {w[MT]:.1f}/{w[MC]:.1f} ms, the firmware uses {a}/{b}")
            ok = False
    # less kind conditions cost packets, never gain any
    for n in (MT, MC):
        kind, spread, both = (harsh(n, 6, *x, 1.5e6, seed) for x in ((0, 0), (1.0, 0), (1.0, 2.0)))
        if not kind > spread > both > 0.3:
            print(f"{NAMES[n]}: {kind:.3f} without spread, {spread:.3f} with, {both:.3f} with false preambles")
            ok = False
    # relays: every message heard gives exactly one relay or one cancelled relay
    w = firmware_windows(6)
    sent = {}
    for relay in ("none", "always", "cancel"):
        r = simulate(Config(probe=(("rx", w[MT]), ("rx", w[MC])), retune=RETUNE, late=2 * LATE,
                            relay=relay, traffic=LOADS[0][1]), 36000.0, seed)
        sent[relay] = r.relays[0]
        heard = r.delivered[MT] if relay != "none" else 0
        if not heard - 3 <= sum(r.relays) <= heard or (relay == "always" and r.relays[1]):
            print(f"relay {relay}: {heard} messages heard, {r.relays[0]} relayed, {r.relays[1]} dropped")
            ok = False
    if not 0 == sent["none"] < sent["cancel"] < sent["always"]:
        print("relay counts:", sent)
        ok = False
    print("selftest:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--selftest", action="store_true", help="formula against simulation, exit 1 on mismatch")
    ap.add_argument("--quick", action="store_true", help="shorter runs")
    ap.add_argument("--seed", type=int, default=7)
    args = ap.parse_args()
    if args.selftest:
        return selftest(args.seed)
    packets = 3000 if args.quick else 12000
    hours = 3.0 if args.quick else 12.0
    print("One SX1262, two meshes: catch-rate model (scripts/tdm_sim.py)")
    report_profiles()
    ok = report_check(packets, args.seed)
    report_cycle_sweep(packets, args.seed)
    report_scenarios(packets, args.seed)
    report_jitter(packets, args.seed)
    report_load(hours, args.seed)
    report_windows(packets, args.seed)
    report_airtime(hours, args.seed)
    report_harsh(packets, args.seed)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
