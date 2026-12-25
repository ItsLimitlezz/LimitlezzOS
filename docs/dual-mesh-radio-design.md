# One radio, two meshes: sharing the SX1262 between Meshtastic and MeshCore

Research and design, December 2026. The plan was written before the code; "As built" says what was done and what turned out different.
The numbers come from three places and each one is labelled:

- **measured**: taken on the T-Deck by the project (retune step about 14 ms, blocking transmit 0.4 to 2.2 s, UI frames 10 to 100 ms).
- **calculated**: derived from the code, the SX1262 datasheet, RadioLib 6.6.0 and the upstream Meshtastic and MeshCore sources.
- **assumed**: a value nobody has measured yet. Section 9 says how to measure each one.

The model and every table can be reproduced with `python scripts/tdm_sim.py` (`--selftest` checks the formula against the simulation).

## As built

Stage 3 (hopping) with stage 1 (slots) as the run-time fallback, in `src/radio_hop.h`, `src/lz_radio.h`, `src/sd_bus.cpp` and `src/backend_sx1262.cpp`. **Measured on a T-Deck** (23 December 2026): how many preamble symbols the packets need, how long a retune takes (0.4 ms) and how late the hops are (0.6 ms on average, 4 at most). The catch rates come from running the firmware code against a simulated SX1262, with 6 preamble symbols needed for detection unless noted.

**Serial commands.** `rf` shows the counters, `rf reset` zeroes them, `rf hop` / `rf slots` choose the mode, `rf repay <0-100>` sets the repayment, `rf ndet <5-10>` sets by hand for how many preamble symbols the windows have room (`rf ndet auto` returns to the measured packets), `rf ndet relearn` forgets what was measured, `rf cad on|off` switches the LoRa part of the channel check (a test switch: off means sending without it), `rf agc on|off` the gain control reset (off by default), `rf agc now` does one reset, `rf peek` tests whether a packet can be read while it comes in, and `rf crash` resets the chip to test the recovery. Settings do not survive a reboot; what was measured does.

**What differs from the plan below, and why**

- *No new bus mutex.* LovyanGFX, the SD library and RadioLib already take the same lock, the one inside Arduino's SPI bus object, and it has priority inheritance. What was missing was short hold times. The display keeps the bus for about 3 ms when the main loop sends the screen, and for 0.9 ms when the display's own task does. SD reads are cut to 4 KB (2 to 3 ms at 20 MHz), and writes go out one sector at a time, with the bus free in between. The card keeps the bus while it programs a sector; releasing it then is possible but not proven on our cards.
- *RadioLib selects the chip before it takes that lock*, to wake it up. When another task sent the screen, pixels reached the radio as commands and hung it. `src/lz_radio_hal.h` prevents that, see `tdeck-debugging.md`.
- *The task runs on core 1 at priority 10*, above the main loop on the same core, so it gets the bus the moment the loop gives it up.
- *RadioLib's cached members are private*, so a subclass cannot update them. The hopper sends the commands itself and the normal RadioLib setup is redone when hopping stops. A retune is one batch: the bus is taken once, the interrupt line is checked, and 7 commands go out at 8 MHz (2 MHz if a write and read-back test of the chip's buffer fails).
- *Uneven windows.* See below: for the packets measured it is 46 / 49 ms, at 6 symbols 54 / 29 ms, not 52 / 44 ms.
- *A lost chip is revived.* If it forgot its settings, holds BUSY for 20 ms, or fails three times in a row, the main loop pulses NRESET, sets it up and tunes it again. RadioLib by itself waits a second for BUSY in every command, and for ever after starting a transmit; those waits end after 20 ms too. From then until the next setup the chip is not selected: RadioLib still sends the rest of its commands, and a chip that was only slow could miss the frame and take the command to send. The setup keeps the bus for about 30 ms, because RadioLib would take it a hundred times and a scrolling screen could get in between every time. A chip that is not busy but answers nonsense would make RadioLib try for 10 s; after 500 ms it counts as hanging, and the bus is free again. In the simulation the radio is back 0.15 s after it hangs, and no pass of the main loop takes longer than 45 ms. Current limit and receive gain are written back as they last were. Further tries wait 1, 10 and 60 seconds.
- *8 MHz is checked all the time*, because one good test at the start proves little on a shared bus. Every packet is read twice, every frame to send is read back, and a register is checked every 10 s. An error means 2 MHz until the next setup or start of hopping, which tests again; after three errors it stays at 2 MHz until a restart.
- *Seven SPI transactions per retune holds only outside RadioLib's setters.* With `RADIOLIB_SPI_PARANOID` each write adds a status read, and `setPacketParams()` adds two register accesses.
- *After a transmit the chip falls back to `STDBY_RC`*, which would restart the TCXO. The fallback mode is set to `STDBY_XOSC` while hopping.
- *Lateness alone is not a reason to fall back.* Even 100 ms late, hopping beats slots. The firmware falls back when slots should hear at least 3 points more, calculated for the same packets and the same lateness, or after repeated chip faults, for 30 s in a row. It tries again after 5 minutes, and waits twice as long after each failure, up to 80 minutes, until hopping has gone well for an hour.
- *Relaying stays on* with both networks on (the owner's decision).
- *MeshCore reply windows* (130 to 400 ms) open for every DM, because the hop count is not known at that point.

**Before sending.** Signal strength first (10 dB above the noise floor, which is measured, counts as busy), then a CAD scan, which also finds packets below the noise. Busy means another try after a random wait. What happens when it stays busy differs:

- MeshCore keeps its own rule: after 4 seconds of nothing but busy checks the frame goes out anyway. Time in which the channel was not checked does not count.
- A Meshtastic frame never goes out without a clear check, and a check that gives no result counts as busy. Our own message waits up to 60 seconds and is then reported as failed, an acknowledgement 10 seconds, a relay 5 seconds. The same limits hold while the chip is not answering, so nothing old goes out when it comes back.
- Only inside 902 to 928 MHz, the whole channel with half the bandwidth on each side. There is no region setting; everything is for the US. `rf mc` refuses other channels and names the range, and the driver checks again before it sends: the hopper then stays on Meshtastic, and with one network on the frame is reported as failed.
- A frame that cannot be written to the chip without errors in four tries is not sent.
- A chip that has just lost its settings (brown-out) still takes a frame, but would send it in FSK mode on the frequency it starts up with. So it is asked for its packet type right before every transmit. If that is not LoRa, the frame stays in the queue until the chip has been set up again, and this does not count as a failed attempt. With one network on, RadioLib starts the transmit, and 1 to 2 ms remain between the question and the start, more if another task takes the bus in between.

A free channel costs about 20 ms. With both networks on, a frame leaves as soon as its network had one quiet window: after 90 ms in the median case, 95 % within 0.15 s; with slots 95 % within 0.3 s.

**Listening.**

- A window does not end while the signal strength is more than 4 dB above the noise floor: a preamble may be under way that the chip has not reported yet. It lasts one more detection time, once. If fewer than 1 in 8 of these stays end in a packet, they are off for 10 minutes. At 6 symbols this gives MeshCore 90 % instead of 83 % if half of the packets are that loud, and 82 % with fluctuating interference.
- When a network has been silent for 60 s, the receiver's gain control can be reset (warm sleep and calibration, about 24 ms in short steps, once a minute at most), because the gain can stick at a low value. Not while a frame waits. **Off by default** until a T-Deck has shown that its chip comes through the sleep. Afterwards the registers, the packet type and the chip's error flags are checked; after one failure it stays off until the restart, and `rf` shows the flags. Meanwhile the chip takes no commands and BUSY is high, which is no fault: `rf dump` answers "(change pending)" then.
- After our own frame the radio is back in time for the answer, even if that cuts a window short.

**Messages and airtime.**

- Relays wait and are dropped when a neighbour relays first, as in a stock client. In the simulation 53 to 61 % of them are dropped if the sender is close, about a quarter for mixed distances (`tdm_sim.py`, section 8). With slots a relay waits 3 seconds longer, because half of the neighbours' copies are not heard there: without the extra wait slots relayed 1.57 times as much as hopping, with it 0.97 times (2001 against 2064 of 5888 messages, 1.4 % of the time on the air). If the copies are spread over 7 seconds, 3286 against 4485.
- Packet ids are random. They used to start at the same number after every restart, which repeats the nonce of the channel encryption and lets others drop the message as already seen. The random generator is seeded at the start from the chip's entropy source, because the hardware generator is only random by itself while Wi-Fi or Bluetooth is on.
- MeshCore adverts go out on request, after a name change and once every 12 hours.
- An unanswered Meshtastic direct message is sent three times with the same packet id, so the receiver shows it once. A late acknowledgement counts for 10 minutes. After a restart it is sent again only if it is known to be less than 10 minutes old; otherwise it is marked as failed. Only an acknowledgement addressed to us, from the node the message was for, means "delivered"; a repeater's copy of our own packet only means "sent". After "I do not have your key" it is sent once more, with a new id.
- A missing key is asked for at 0, 10 and 60 s; the message waits up to 3 minutes for it.

**Keys and signatures.** On the T-Deck it takes 97 ms to check the signature of a MeshCore advert, 58 ms to sign ours, and 56 ms (MeshCore) or 34 ms (Meshtastic) to calculate the secret we share with a node. The main loop did that for every such packet, and a scrolling list stood still for up to six pictures. Now a task on the other core does it, one job at a time (`src/radio_keys.h`), and the last 64 secrets are kept, because every message to or from a node needs the same one.

- A packet that needs something waits for it in the queue, and so do those behind it. Messages are handled in the order they came, and the checks for copies and for old adverts work as before. Our own frames wait too: an acknowledgement goes out before them, but never before its message is kept.
- Nothing is lost. If 12 of the queue's 16 places are taken, or if there is no answer after 2 seconds, the main loop does the work itself.
- Our advert goes out once it is signed. A Meshtastic direct message waits for its secret, as it does for a missing key. For MeshCore the secret is calculated when the chat is opened. Only the first login to a repeater or room still takes 56 ms in the main loop.
- `tests/radio_bus` sends the same packets with and without the task: the same comes out, in the same order. A message is handled at most 44 ms later. With one network on, an acknowledgement leaves at most 26 ms later. With both it is 8 ms on average, and up to 0.17 s earlier or later for a single one, because the hops then fall differently.
- `rf` shows how many jobs the task did, the longest of them and its free stack, and how many the main loop did itself.

**The windows follow what the packets need.** A window that is too short for a packet hears nothing, with no error of any kind, and the datasheet does not say how many preamble symbols the SX1262 needs. On the T-Deck nearly all packets of both networks needed at most 4, and one in 60 more than 5. Some MeshCore senders have a preamble of 16 symbols, not 32 like ours. So:

- Hopping starts at once, with these usual values. They count like 16 packets, so a few measured ones, or a single odd one, change little.
- A packet is counted, by the symbols it needed, if it was heard in slots or in a window of 20 symbols, which is long enough for any packet. Every 64th window is one, every 16th while fewer than 30 packets have been counted. In shorter windows those that need more would be missing.
- Packets with a short preamble are counted too, with its length. They are missed first, because it is over before we come back.
- From these counts the firmware calculates what it would hear with every pair of windows, and takes the best pair, as the mean of both networks. Above 10 symbols they differ by 2 ms at least, and the main loop tries one of Meshtastic's windows per pass (0.4 ms). A packet counts as heard if 6 symbols of its preamble are left when the window opens. That number is assumed; `rf` shows the fewest a packet was heard with.
- A MeshCore window as long as Meshtastic's preamble allows costs Meshtastic nothing, and gives short MeshCore preambles a better chance.
- A 3 minute check with slots runs twice a day, and when a network has been silent for 15 minutes. If hopping would have missed more than half of the packets heard there (and at least two), only these count from then on.
- The counts are saved every 10 minutes at first, later once an hour. An older firmware does not read them and begins again; what it saved itself is taken over, except for the number of symbols it had settled on.

| Packets | Windows | Meshtastic / MeshCore (firmware, simulated) |
|---|---|---|
| As measured, 28 % of MeshCore short | 46 / 49 ms | 95 / 87 % |
| As measured, half of MeshCore short | 46 / 51 ms | 96 / 84 % |
| As measured, all of MeshCore short | 46 / 53 ms | 94 / 68 % |
| All need 4 symbols | 46 / 45 ms | 99 / 98 % |
| 5 | 46 / 37 ms | 99 / 95 % |
| 6 | 54 / 29 ms | 98 / 80 % |
| 6.5 | 58 / 20 ms | 98 / 73 % |
| 7 | 62 / 16 ms | 97 / 65 % |
| 8 | 71 / 18 ms | 77 / 56 % |
| 9 | 79 / 20 ms | 59 / 50 % |
| One in five 6, the rest 8 | 71 / 18 ms | 80 / 56 % |

Slots at 50/50 hear 57 / 57 % of the ones with a whole preamble. If the packets need more than 6 symbols, the first hour is poor (Meshtastic 37 % at 7 symbols, 15 % at 8), because the usual values are wrong then and few packets are heard to correct them. A chip like that has not been seen.

These are for a kind world: nothing sounds like a preamble by mistake, the chip is never BUSY for long. The next table takes that away. The need varies per packet and per sender (small: standard deviations 0.5 and 0.7 symbols; large: 0.8 and 1.2). "The rest" is false preambles, BUSY, bus traffic, 20 % of channel checks missed and 5 % false, own frames.

| Less kind, simulated | Meshtastic / MeshCore |
|---|---|
| As measured, 30 % of MeshCore short, and the rest | 93 / 85 % |
| Need 6, small spread | 95 / 73 % |
| Need 6, large spread | 92 / 68 % |
| Need 6, false preambles 0.1 / 0.5 per second | 98 / 80 %, 96 / 75 % |
| Need 6, every command 0.15 / 0.5 ms longer | 98 / 79 %, 98 / 74 % |
| Need 6, small spread and the rest | 87-93 / 63-73 % |
| The same with large spread, 0.5 false preambles per second, 40 % missed and 20 % false checks | 79-89 / 59-71 % |
| Need 7, small spread and the rest | 83-88 / 55 % |
| Need 5, small spread and the rest | 92-95 / 79-82 % |
| Slots, small spread and the rest | 55-57 / 55-58 % |

Ranges are three runs each. A minority with a higher need is given up if the others gain more by it: if one in ten packets needs 8 symbols and the rest 6, the windows stay at 54 / 29 ms and those are missed.

*What this replaces.* The first version took the 97th percentile of the packets measured, at least 6 symbols, and went back to slots when it expected less than 55 %. On the T-Deck one Meshtastic packet in 25 needed 9.5 symbols, and with fewer than 34 packets the 97th percentile is the highest of them: windows of 85 / 19 ms, an expected catch of 55 to 58 %, and a fall back to slots 30 s after hopping began, again and again. It did not count short preambles in what it expected either. For the packets of that day it heard 73 / 70 % in the first hour and 83 / 70 % later, now it is 95 / 78 % and 93 / 81 % (half of MeshCore short).

`tests/radio_bus` counts the same with the real RadioLib and with other users of the bus. The traffic is that of the T-Deck on its desk, 140 Meshtastic and 600 MeshCore packets an hour. "Before" is the sharing this replaces, which switched networks with RadioLib's own calls. In the first four rows the chip needs 6 symbols, which the firmware has to find out; the last one has the packets measured on 23 December, half of the MeshCore ones short, and starts from what the first version had learned:

| Heard, Meshtastic / MeshCore | Before | First half hour | The hour after it |
|---|---|---|---|
| The screen stands still | 25 / 33 % | 93 / 78 % | 97 / 76 % |
| It scrolls, sent by the main loop | 28 / 29 % | 75 / 84 % | 97 / 73 % |
| It scrolls, sent by its own task | 26 / 33 % | 90 / 77 % | 96 / 71 % |
| The same in frames of full height, with card writes | 12 / 16 % | 88 / 79 % | 95 / 74 % |
| It scrolls, packets of 23 December | | 93 / 82 % | 87 / 79 % |

In the fourth row the main loop often waits for the bus until a frame is through, because the display's task is more important and takes it again at once. The old switch threw away a packet that ended during such a wait. The radio task is more important than the display's.

| Case, 6 symbols | Meshtastic / MeshCore |
|---|---|
| Slots 50/50, isolated packets | 56.1 / 56.6 % |
| Balanced load with relaying, packets | 81.7 / 73.4 % |
| Balanced load with relaying, messages | 99.2 / 92.2 % |
| Busy Meshtastic with relaying, packets | 66.1 / 62.8 % |
| Busy Meshtastic with relaying, messages | 95.1 / 84.7 % |
| One false preamble per second of listening | 93.6 / 70.4 % |

| Bus load, isolated packets | 6 symbols | As measured, 30 % of MeshCore short | Lateness avg / max |
|---|---|---|---|
| Small UI updates at 60 fps (1 to 5 ms holds) | 98 / 80 % | 96 / 89 % | 0.7 / 6 ms |
| Constant redraw (5 to 20 ms holds) | 95 / 76 % | 95 / 86 % | 7.5 / 21 ms |
| UI plus SD saves with whole requests | 96 / 80 % | 94 / 88 % | 2.5 / 400 ms |
| Bus held 100 to 300 ms all the time | 60 / 59 % | 68 / 60 % | 155 / 300 ms |

### The other Meshtastic presets

The windows live from the time a preamble takes, and that depends on the preset: 524 ms with LongSlow, 131 with LongFast, 4 with ShortTurbo. For each preset the firmware's own estimator (`hop_plan()`, before anything was measured) gives the share of random packets that is heard with both networks on. The firmware takes the better way by itself, when hopping starts. Split 60/40, MeshCore on 62.5 kHz, SF7:

| Preset | kHz / SF / CR | automatic frequency | preamble | windows MT / MC | hopping MT / MC | slots MT / MC | used | heard in the simulation MT / MC |
|---|---|---|---|---|---|---|---|---|
| LongSlow | 125 / 12 / 4:8 | 905.3125 MHz | 524 ms | 181 / 88 ms | 97 / 46 % | 99 / 47 % | hopping | 100 / 45 % |
| LongModerate | 125 / 11 / 4:8 | 902.6875 | 262 | 91 / 88 | 97 / 68 | 83 / 47 | hopping | 100 / 72 |
| LongFast | 250 / 11 / 4:5 | 906.875 | 131 | 46 / 49 | 96 / 87 | 71 / 47 | hopping | 100 / 92 |
| LongTurbo | 500 / 11 / 4:8 | 908.750 | 66 | 28 / 21 | 99 / 89 | 65 / 47 | hopping | 98 / 94 |
| MediumSlow | 250 / 10 / 4:5 | 914.875 | 66 | 28 / 21 | 99 / 89 | 65 / 47 | hopping | 100 / 100 |
| MediumFast | 250 / 9 / 4:5 | 913.125 | 33 | 14 / 12 | 95 / 93 | 62 / 47 | hopping | 96 / 100 |
| ShortSlow | 250 / 8 / 4:5 | 920.625 | 16 | 14 / 12 | 71 / 94 | 61 / 47 | hopping | 95 / 100 |
| ShortFast | 250 / 7 / 4:5 | 918.875 | 8 | 41 / 14 | 76 / 83 | 60 / 47 | hopping | 79 / 100 |
| ShortTurbo | 500 / 7 / 4:5 | 926.750 | 4 | 43 / 14 | 73 / 82 | 60 / 47 | hopping | 76 / 100 |

The last column is from about 60 packets for each network, so it can be off by 10 points. LongSlow is the only one where the split matters: 50/50 uses slots with 96 / 57 %, 40/60 slots with 86 / 67 %. No preset leaves a network deaf. If a fifth or more of one network is missed, the page in Settings says so in one sentence, with the numbers of this table (`mt_preset_heard()`; `tests/radio_bus` compares it with the estimator).

The waits follow the preset too. Their unit is 2.5 symbols and 7.6 ms, as in the official firmware: 28 ms with LongFast, 89 with LongSlow, 8 with ShortTurbo. After a change of preset or slot, everything that waits for Meshtastic is given up and reported as not sent, because it was made for the other mesh. A frame that is on the air ends as it began.

## 1. Summary

**Direct answer.** One SX1262 can receive only one configuration at a time, so the two networks cannot be received at the same instant. What can be done is to switch between them faster than a packet's preamble lasts, and to stay on a network the moment a preamble is heard. Then a packet from either network is caught almost whenever the radio is not already busy with another packet. That is the practical meaning of "simultaneous" here.

**A 50/50 split of time is not the right target.** With long blind slots, each network catches roughly its share of the time: about half the packets each at 50/50, whatever the cycle length above 250 ms. The gain comes from short windows plus an immediate hold on a preamble, not from the ratio. What should be equal is the chance that a packet is caught, and the windows that give equal chances are not equal in time, because a Meshtastic symbol lasts four times as long as a MeshCore symbol.

**The current code is probably far below even 50 %.** Two findings from reading the code (section 2), neither checked on hardware yet:

1. The "do not switch in the middle of a packet" hold reads an interrupt flag (`HEADER_VALID`) that `radio.startReceive()` never enables in RadioLib 6.6.0. If that reading is right, the hold never fires, a packet must fit entirely inside one slot, and no real Meshtastic frame does (the shortest is 436 ms, the listening window is 286 ms).
2. Each profile change costs about 14 ms because the code recalibrates the image filter and restarts the crystal oscillator every time. About 2 ms is achievable.

**Recommended scheme, in stages.** Catch rate of one isolated packet, Meshtastic / MeshCore:

| Stage | Scheme | Catch rate | Basis |
|---|---|---|---|
| now | 500 ms cycle, 60/40, hold not working | about 0 % / 7 % | calculated, depends on finding 1 |
| now | same, if the header hold does work | 29 % / 31 % (20 % / 40 % at 50/50) | calculated |
| 1 | same slots at 50/50, hold on preamble detection | 54 % / 55 % | calculated |
| 3 | sniff windows 52 ms / 44 ms, 2 ms retune, hold on preamble | 84 % / 84 % | calculated, assumes 6 symbols are needed to detect and lock |
| 3 | same idea, if 4 symbols are enough (windows 36/52 ms) | about 100 % / 100 % | calculated |
| 3 | same idea, if 8 symbols are needed (windows 69/36 ms) | 63 % / 64 % | calculated |
| 4 | channel activity detection (CAD) on Meshtastic, 18 ms sniff on MeshCore | 95 % / 98 % | calculated, assumes CAD detects 95 % of preambles |

Messages fare better than single packets because both protocols repeat. With the assumed loads of section 4, stage 3 with the recommended repayment delivers about 97 % of Meshtastic messages and 94.5 % of MeshCore messages, against 86 % / 77 % for stage 1.

**Fairness rule.** Size the idle windows for equal catch rate. Count only the time the radio is committed to one network and deaf to the other (receiving a packet, transmitting, waiting for a reply) in a deficit counter, and repay a quarter of it with a priority window for the other network. Strict repayment (a true 50/50 of committed time) is available as a setting, but in simulation it loses more packets than it wins.

**Fallback.** Stage 1 alone (a small change) is the safe mode and stays selectable at run time.

## 2. What the firmware does today

Verified in `src/backend_sx1262.cpp` and `src/services/mesh.h` at commit `e312d54`.

- Two profiles, `PROF_MT` and `PROF_MC`, in `g_prof[]`. With both networks on, `lz_backend_loop()` alternates between them. The cycle is `SLOT_TOTAL_MS = 500`, split by `slot_ms_for()` into 300/200 ms (default, `LZ_AIRTIME_MT_FIRST`), 250/250 ms (`LZ_AIRTIME_BALANCED`) or 200/300 ms.
- `slot_begin()` sets `g_slot_until = now + slot` and then calls `apply_profile()`. The retune (about 14 ms, measured) is inside the slot, so the listening window is the slot minus 14 ms. It also sets `g_rx_guard_until` to the slot end plus 2000 ms (Meshtastic) or 600 ms (MeshCore).
- At slot expiry the loop calls `drain_rx()`, reads `radio.getIrqStatus()` and does not switch while `HEADER_VALID` is set without `RX_DONE` (until the guard), or while `g_ack_dwell_until` is running (700 ms after a MeshCore direct message, 2500 ms for admin requests).
- `retune_guarded()` is used by every send. It waits for an in-flight packet (same flag) and then calls `slot_begin()` on the target profile.
- `tx_frame()` blocks: up to six RSSI checks with 20 to 83 ms pauses, then `radio.transmit()`. `send_mc_ack()` blocks 200 ms before that, and `rebroadcast()` blocks 30 to 157 ms.
- All of this runs inside `loop()` in `src/main_tdeck.cpp`, after the UI work and on the same SPI bus as the display and the SD card. The display holds the bus until `lz_disp_release()` at the end of each loop.

### Findings

These come from reading the code against RadioLib and the datasheet. They are not hardware results.

**F1. The mid-packet hold is probably inert.** `radio.startReceive()` with no arguments uses `RADIOLIB_SX126X_IRQ_RX_DEFAULT`, which in RadioLib 6.6.0 is `RX_DONE | TIMEOUT | CRC_ERR | HEADER_ERR` (`SX126x.h` line 225). `HEADER_VALID` and `PREAMBLE_DETECTED` are not in it. The datasheet (13.3.2) describes the IRQ mask as the switch that masks or unmasks each interrupt source, all masked by default, and both upstream projects enable these flags explicitly for the same purpose: Meshtastic adds `PREAMBLE_DETECTED` to its receive flags, and MeshCore's `CustomSX1262::startReceive()` carries the comment "include the PREAMBLE_DETECTED irq bit in reported flags". So `rx_in_flight` is likely always false. Quick check on hardware: with both networks on and traffic present, the `holds rx` counter in the `rf` command stays at 0.

Consequence if true: a packet is received only if it ends before the slot does. A Meshtastic routing ACK lasts 436 ms and a short text 559 ms, both longer than the 286 ms window, so Meshtastic reception in split mode would be close to zero. MeshCore catches about 7 % of short texts at 60/40 and 16 % at 50/50. This matches the roadmap note that split airtime "may not be working reliably".

**F2. The hold is tied to the wrong event.** Even with the flag enabled, `HEADER_VALID` comes 231 ms (Meshtastic) or 91 ms (MeshCore) after the packet starts. A packet whose preamble is heard near the end of a slot is dropped. The hold should start on `PREAMBLE_DETECTED`.

**F3. The retune does unnecessary work.** `apply_profile()` calls `standby()` and six setters, about 23 SPI transactions. `setFrequency()` runs an image calibration on every call, although one calibration covers the whole 902 to 928 MHz band (datasheet 9.2.1). `standby()` goes to `STDBY_RC`, which turns the TCXO off, and RadioLib programs a 5 ms TCXO start delay that is paid again on the way back to receive. That accounts for the measured 14 ms.

**F4. Airtime accounting is wrong.** `airtime_ms()` uses the Meshtastic constants for every frame, including MeshCore frames, and assumes low-data-rate optimisation at SF11, which RadioLib only enables when a symbol lasts 16 ms or more (it is 8.19 ms here). A scheduler that charges airtime needs the real value per profile.

## 3. The model

### Profiles

Meshtastic values are from `meshtastic/firmware` (`MeshRadio.h`, `RadioInterface.h`, `RadioLibInterface.h`). MeshCore values are from `meshcore-dev/MeshCore` at `0ec9083` (`RadioLibWrappers.h`, `CustomSX1262.h`, `docs/faq.md`). Both match `g_prof[]`.

| | Meshtastic LongFast (US) | MeshCore (US narrow) |
|---|---|---|
| Frequency | 906.875 MHz | 910.525 MHz |
| Bandwidth | 250 kHz | 62.5 kHz |
| Spreading factor | 11 | 7 |
| Coding rate | 4/5 | 4/5 |
| Preamble | 16 symbols | 32 symbols (16 when SF is above 8) |
| Sync word | 0x2B | 0x12 (RadioLib private) |
| Symbol time | 8.192 ms | 2.048 ms |
| Preamble duration | 131.1 ms | 65.5 ms |
| Packet start to valid header | 231.4 ms | 90.6 ms |

Airtime (calculated with the datasheet formula, equal to RadioLib `getTimeOnAir()`; frame sizes are approximate):

| Meshtastic frame | Bytes | Airtime | MeshCore frame | Bytes | Airtime |
|---|---|---|---|---|---|
| routing ACK | 26 | 436 ms | ACK | 8 | 121 ms |
| short text | 42 | 559 ms | short text or DM | 40 | 214 ms |
| position, telemetry | 46 | 600 ms | advert | 122 | 459 ms |
| NodeInfo with key | 90 | 928 ms | largest frame | 255 | 848 ms |
| largest frame | 255 | 2157 ms | | | |

Retune cost: 14 ms today (measured). The datasheet gives 62 µs from `STDBY_XOSC` to receive (table 8-2), so the cost is almost all SPI traffic and avoidable waits. With the oscillator left running, no recalibration and only the four values that differ (frequency, modulation, packet parameters, sync word), the retune is about seven SPI transactions, estimated at 1 to 2 ms (calculated). The design uses 2 ms.

### Capture rule

Terms: the **window** `L` is the time the receiver listens on one profile; the time **away** `A` is the rest of the cycle (the other window plus two retunes); `P` is the preamble duration and `Tsym` the symbol time.

A packet is caught when both of these hold:

1. The receiver starts listening while at least `n_lock` preamble symbols remain. Later than that it cannot synchronise.
2. The receiver keeps listening until the hold takes over. That takes `need` after it starts hearing the packet: `n_det × Tsym` with a hold on preamble detection, the header time with a hold on the header, and the full airtime with no hold.

For a packet that starts at a random instant:

```
P(catch) = clamp( (L - need + P - n_lock × Tsym) / (L + A), 0, 1 )
```

With the preamble hold this becomes `(L + E) / (L + A)`, where `E = P - (n_det + n_lock) × Tsym` is the **spare preamble**. Two results follow:

- **Coverage is complete when the time away is no longer than the spare preamble** (`A ≤ E`), provided the window itself is at least `n_det × Tsym`.
- The miss rate is `(A - E) / (L + A)`. With a fixed split, a shorter cycle shrinks `A` while `E` stays the same, so misses fall. This holds only while the two retunes cost less than `E`; otherwise shorter cycles make things worse, because retunes eat the windows.

`n_det` and `n_lock` are not in the datasheet. Semtech's LoRaWAN stack opens receive windows for at least 6 symbols (`MinRxSymbols = 6` in LoRaMac-node), and RadioLib's documentation says 8 symbols "to reliably latch a preamble". This document uses 6 for both and shows 4, 5 and 8 (assumed; section 9 measures them).

| Symbols needed (`n_det = n_lock`) | Spare preamble, Meshtastic | Spare preamble, MeshCore |
|---|---|---|
| 4 | 65.5 ms | 49.2 ms |
| 5 | 49.2 ms | 45.1 ms |
| 6 | 32.8 ms | 41.0 ms |
| 8 | 0 ms | 32.8 ms |

The binding constraint is Meshtastic's 16-symbol preamble: the receiver has to sit on Meshtastic for `n_det × 8.19 ms` to detect anything, and MeshCore must survive being away for that long.

### Cycle length

Equal windows, preamble hold, 6 symbols. Formula first, simulation in brackets, Meshtastic / MeshCore:

| Cycle | Retune 14 ms | Retune 2 ms |
|---|---|---|
| 2000 ms | 51 / 51 [52 / 52] | 52 / 52 [53 / 52] |
| 500 ms | 54 / 55 [54 / 54] | 56 / 58 [56 / 57] |
| 250 ms | 58 / 61 [57 / 61] | 62 / 66 [62 / 65] |
| 160 ms | 62 / 67 [62 / 68] | 69 / 74 [70 / 74] |
| 120 ms | 0 / 73 [0 / 74] | 76 / 83 [74 / 83] |
| 100 ms | 0 / 77 [0 / 75] | 0 / 89 [0 / 89] |
| 60 ms | 0 / 95 [0 / 95] | 0 / 100 [0 / 100] |

Reading the table:

- Few long slots give each network its time share and little more. Going from 2 s to 500 ms changes almost nothing.
- Shorter cycles help steadily, until the Meshtastic window drops below 6 symbols (49 ms) and Meshtastic falls to zero. Equal windows are therefore wrong for short cycles: Meshtastic needs the longer window.
- With a 14 ms retune the benefit is smaller and stops earlier. The lean retune is a precondition for short cycles.

The simulation agrees with the formula within 2 points in all 16 test cases (`--selftest`).

## 4. Fairness: 50/50 of what

Three candidates:

- **Wall-clock time tuned to each network.** Easy to enforce, and what the present modes do. It does not give equal results: at 50/50 of time, Meshtastic needs 49 ms just to detect a preamble while MeshCore needs 12 ms.
- **Packets caught.** Depends on how much traffic each network has, which the device does not control.
- **Catch probability for a packet that arrives at a random moment.** This is what the user experiences, and it can be equalised by design.

The recommendation is to split the two kinds of time differently.

**Idle time is shared, not divided.** In sniff mode the radio hops between the profiles and both networks are covered at once. The windows are sized so that both have the same catch rate: `L_MT + E_MT = L_MC + E_MC`, with each window at least `n_det × Tsym`. For 6 symbols that is 52 ms and 44 ms. In wall-clock terms it is 54/46, and nobody is charged for it.

**Exclusive time is counted.** Exclusive time is time the radio is committed to one network and deaf to the other: from a preamble detection to the end of that packet, a transmission including its listen-before-talk, and a reply window after a transmission. The rule is a deficit counter:

```
on exclusive time dt spent on Meshtastic:  debt += repay × dt
on exclusive time dt spent on MeshCore:    debt -= repay × dt
clamp |debt| to DEBT_CAP (4000 ms)                 older debt is forgiven
when the radio becomes free and |debt| > THRESHOLD (60 ms):
    give the creditor network one exclusive listening window of min(|debt|, BURST_CAP = 300 ms)
    and subtract its length from |debt|
after any exclusive episode, the other network is probed first
```

`repay` sets how strict the split is. `repay = 1` makes the long-run exclusive time exactly 50/50. Other ratios (the existing 60/40 and 40/60 modes) weight the two sides.

**What strict 50/50 costs.** Simulated over 12 hours, sniff windows, 6 symbols. Packets caught and messages delivered, Meshtastic / MeshCore:

| Load | Repayment | Packets | Messages | Exclusive time |
|---|---|---|---|---|
| balanced | none | 74.8 / 76.9 % | 98.1 / 94.9 % | 75 / 25 |
| balanced | 25 % | 73.8 / 76.0 % | 97.2 / 94.5 % | 65 / 35 |
| balanced | strict | 70.4 / 74.2 % | 96.6 / 94.2 % | 50 / 50 |
| busy Meshtastic | none | 66.1 / 65.5 % | 95.6 / 86.9 % | 94 / 6 |
| busy Meshtastic | 25 % | 63.6 / 67.6 % | 94.1 / 89.4 % | 76 / 24 |
| busy Meshtastic | strict | 56.5 / 68.5 % | 90.1 / 91.3 % | 50 / 50 |

Loads (assumed): "balanced" is one new message every 20 s on each network; "busy Meshtastic" is one every 6 s there (about 30 % channel use) and one a minute on MeshCore. Each Meshtastic message is on the air three times and each MeshCore message twice, and the device sends one message a minute on each network.

Strict repayment takes listening time away from a network that has packets in the air and gives it to one that is often silent. In the busy case it costs Meshtastic 5.5 points of delivered messages (and 9.6 points of packets) to gain MeshCore 4.4 (3.0 of packets), on a network that carries ten times fewer messages, and in the balanced case both lose. A quarter repayment costs Meshtastic 1.5 points there, gains MeshCore 2.5, and still guarantees the quieter network a floor: under continuous traffic on one side, the other still gets `repay / (1 + repay)` = 20 % of the committed time. **Recommended default: `repay = 0.25`, with strict 50/50 as a user setting.**

**Worst wait.** The longest time a network can go without being listened to is one exclusive episode of the other network plus one hop:

- MeshCore waits at most a Meshtastic transmit (up to 2157 ms plus 50 ms listen-before-talk), its reply window (300 ms) and one reception that starts in that window (up to 2157 ms): 4.7 s in the extreme, 2.2 s with frames up to NodeInfo size.
- Meshtastic waits at most the same chain on MeshCore (848 + 50 + 250 + 848 ms), or a 300 ms repayment window plus one MeshCore reception: 2.0 s.

In the simulation the 99th percentile was 0.5 s for Meshtastic and 0.9 s for MeshCore, and the longest observed 1.3 s and 2.7 s. The simulated device sends 42-byte Meshtastic messages, for which the chain above allows 559 + 50 + 300 + 2157 ms = 3.1 s, so the observed maximum is inside the bound. These limits come from packet lengths, so a scheduler cannot shorten them. The alternation rule and the caps make sure they do not add up.

## 5. Better than blind slots

### Sniff and hold (recommended)

Hop quickly between the profiles and stay only when a preamble is detected:

1. Tune to a profile and listen for its sniff window.
2. At the end of the window read the IRQ status once. If `PREAMBLE_DETECTED` or `HEADER_VALID` is set and `RX_DONE` is not, hold: stay until `RX_DONE`.
3. A hold has two watchdogs. The header must become valid within the preamble plus 12.25 symbols and a margin (260 ms Meshtastic, 100 ms MeshCore); otherwise it was a false detection, so clear the flag and move on. The packet must finish within the longest airtime plus a margin (2300 ms and 900 ms).
4. Otherwise retune to the other profile.

Windows for equal coverage with a 2 ms retune, and the resulting catch rate (simulated, 0 to 3 ms scheduler lateness):

| Symbols needed | Window Meshtastic / MeshCore | Cycle | Catch rate |
|---|---|---|---|
| 4 | 36 / 52 ms | 92 ms | 99.8 / 99.8 % |
| 5 | 44 / 48 ms | 96 ms | 95.7 / 95.2 % |
| 6 | 52 / 44 ms | 100 ms | 83.8 / 84.1 % |
| 8 | 69 / 36 ms | 109 ms | 63.4 / 64.2 % |

The result depends strongly on how many symbols the SX1262 really needs, which is why section 9 measures it first. If detection is quicker than lock (for example 3 symbols to raise `PREAMBLE_DETECTED`, 6 to lock), windows of 28 ms and 50 ms give full coverage of both by the formula.

The chip can also time the window itself: `SetRx` with a timeout plus `StopTimerOnPreamble` (datasheet 13.1.5, 13.1.6) stops the timer when a preamble is detected. That is an alternative to step 2. The MCU-timed version is preferred because a late MCU then only lengthens the listening window, whereas with a chip timeout the radio sits in standby until the MCU reacts.

### Channel activity detection

CAD asks the chip whether LoRa symbols are present. RadioLib 6.6.0 fixes it at 2 symbols, and Meshtastic's slot-time code puts the duration at the symbol count plus half a symbol: about 20.5 ms on Meshtastic and 5.1 ms on MeshCore (calculated). Detecting a Meshtastic preamble then costs 20 ms instead of a 49 ms receive window.

With CAD on Meshtastic and an 18 ms sniff window on MeshCore, the cycle is about 43 ms. MeshCore is away for 24.5 ms, inside its spare preamble even at 8 symbols. For Meshtastic the worst case is a packet that starts just after a scan began: the next scan ends 63 ms into the preamble, the receiver is on a millisecond later, and 67 ms remain, a little over 8 symbols. So both networks are covered on paper even when 8 symbols are needed.

| Symbols needed | CAD on Meshtastic + sniff on MeshCore | CAD on both |
|---|---|---|
| 4 | 97.1 / 98.7 % | 99.2 / 94.5 % |
| 6 | 94.9 / 98.1 % | 97.7 / 94.0 % |
| 8 | 88.0 / 98.1 % | 94.6 / 92.7 % |

These rows assume CAD detects 95 % of preambles with 1 % false alarms (assumed). CAD has real risks:

- It is less sensitive than the receiver at 2 symbols, so weak packets that a continuous receiver would decode may go unseen.
- It also fires on data symbols in the middle of a packet. The scheduler must then give up after about 10 symbols without a lock and ignore that profile until one scan reports a clear channel.
- The RadioLib defaults for the detection threshold are tuned for 125 kHz, not 250 or 62.5 kHz.

CAD on MeshCore is not worth it: the sniff window there is already short, and "CAD on both" does worse for MeshCore.

### Timing and the SPI bus

| Item | Value | Basis |
|---|---|---|
| PLL and mode change, `STDBY_XOSC` to receive | 62 µs | datasheet table 8-2 |
| Image calibration | milliseconds; a full calibration is 3.5 ms | datasheet 13.1.12 |
| TCXO start delay after `STDBY_RC` | 5 ms each time | RadioLib default `setTCXO(voltage, 5000)` |
| Retune today | about 14 ms | measured |
| Lean retune, 7 SPI transactions at 2 MHz | 1 to 2 ms | calculated |
| CAD, 2 symbols | 20.5 ms / 5.1 ms | calculated |
| Full-screen display transfer at 80 MHz | 15 ms | calculated (153.6 kB) |
| UI frame | 10 to 100 ms | measured |

Effect of scheduler lateness on the catch rate (6 symbols):

| Lateness, uniform up to | Sniff 52/44 | CAD on Meshtastic + sniff |
|---|---|---|
| 0 ms | 83 / 85 % | 96 / 98 % |
| 8 ms | 83 / 83 % | 94 / 98 % |
| 16 ms | 80 / 81 % | 82 / 99 % |
| 30 ms | 77 / 76 % | 61 / 95 % |
| 100 ms | 67 / 67 % | 13 / 75 % |

Sniff windows degrade gently, because a late switch only means more listening on the current profile. After a CAD scan the radio is in standby, so lateness there is dead time, and the CAD scheme falls apart above about 10 ms.

**Does it need a dedicated task and a bus lock? Yes, from stage 3 on.** Run from `loop()`, the scheduler is 10 to 100 ms late whenever the UI draws. The sniff scheme would still beat blind slots (67 % at the 100 ms extreme), but it would not reach its design figures, and CAD would not work at all. The design is:

- A FreeRTOS task `lz_radio_task`, at a higher priority than the Arduino loop task, woken by the DIO1 interrupt, a one-shot timer for the end of each window and the transmit queue. It owns every SX1262 SPI transaction.
- One mutex for the shared SPI bus, taken by the radio task, the display flush and SD access. The display must take it per flushed area and release it when the DMA transfer ends, not hold it until `lz_disp_release()`. The radio then waits at most one transfer: 15 ms for a full screen, about 2.5 ms for a typical partial update. SD writes can take longer; they only cost coverage while they last.
- Received frames are read from the chip inside the radio task and passed to `loop()` through a queue. `handle_rx_mt()` and `handle_rx_mc()` keep running in the main task, since they touch the store and the UI.

A reception in progress is never at risk from lateness: the chip keeps receiving on its own, and the task checks the IRQ flags immediately before every retune.

## 6. Transmit and ACK timing

Transmit becomes a queue of frames, each with its profile, an earliest send time and an optional reply window. The radio task sends a frame when the radio is not holding a reception, the earliest time has passed, and the channel on that profile is clear (no preamble or header flag, RSSI below the threshold). It uses `startTransmit()` and returns to hopping on the `TX_DONE` interrupt. The transmit time is exclusive time on that network. Every blocking `delay()` in the send paths becomes an earliest send time.

**When replies arrive (calculated from the upstream sources):**

| Event | Timing |
|---|---|
| Meshtastic ACK from a direct neighbour | starts 0 to 196 ms after our frame ends (random 0 to 7 slots of 28 ms at low channel use), then lasts 436 ms |
| Meshtastic rebroadcast heard as implicit ACK | client: 448 ms plus up to 7.1 s depending on SNR; router: 0 to 420 ms |
| Meshtastic sender retry | 3 transmissions in total (`NUM_RELIABLE_RETX`), about 6.1 s plus twice the airtime apart: 7.2 s for a short text |
| This firmware's Meshtastic DM retry | 30 s ACK timeout, up to 3 retries (`LZ_DELIVERY_ACK_TIMEOUT_MS`, `LZ_MSG_RETRY_MAX`) |
| MeshCore ACK from a direct peer | queued 200 ms after the peer receives our message (`TXT_ACK_DELAY`), lasts 121 ms |
| MeshCore sender timeout | flood: 500 ms + 16 × airtime (3.9 s for a short text); direct: 500 ms + (6 × airtime + 250 ms) per hop (2.0 s with no repeater). The retry itself is done by the companion app (assumed: up to 3 attempts) |
| MeshCore repeater re-flood | random delay of 0 to 2.5 × airtime at the default factor 0.5 |
| MeshCore channel messages | no ACK and no retry; extra copies only from repeaters |

**How the schedule should stay for them:**

- After a Meshtastic direct message: an exclusive reply window on Meshtastic for 300 ms, ended early by a reception. The ACK can only start in the first 200 ms.
- After a MeshCore direct message to a zero-hop peer: nothing can arrive for 200 ms, so the radio hops normally (or repays debt) and then holds an exclusive window on MeshCore from 150 ms to 400 ms after the transmit. That replaces the present 700 ms `ACK_DWELL_MC` with 250 ms.
- Multi-hop paths and broadcasts: no exclusive window, because the reply time is spread over seconds. The hopping receiver catches the reply with the normal catch rate.
- Our own ACKs are queued with the protocol's delay (200 ms for MeshCore), and the radio keeps hopping during that delay.
- Reply windows are exclusive time and enter the deficit counter.

**How repeats recover misses.** If each copy is caught with probability `p` and a message is on the air `k` times, it is lost with probability `(1 - p)^k`:

| Catch rate per copy | 1 copy | 2 copies | 3 copies |
|---|---|---|---|
| 16 % (MeshCore today at 50/50) | 84 % lost | 71 % | 59 % |
| 54 % (stage 1) | 46 % | 21 % | 10 % |
| 84 % (stage 3) | 16 % | 2.6 % | 0.4 % |
| 95 % (stage 4) | 5 % | 0.25 % | 0.01 % |

A Meshtastic direct message gets three tries, so stage 3 loses well under 1 % of them when the channel is quiet. A MeshCore channel message with no repeater in range has one copy and no retry. That is the case that needs the high single-packet catch rate, and it is the one to test with the second node.

**Duty and airtime.** The US band has no duty-cycle rule like the EU's 10 % in 869.4 to 869.65 MHz. Meshtastic limits itself by channel use (optional traffic stops above 25 %), and MeshCore keeps a transmit budget of `1 / (1 + airtime factor)`, 50 % at the default factor 1.0. Our own traffic is far below both. The cost that matters is deafness: every second of our transmit is a second in which neither network is heard. Two consequences:

- With both networks on, the device should not rebroadcast other nodes' Meshtastic packets (the behaviour of the upstream `CLIENT_MUTE` role). Each rebroadcast costs 0.4 to 2.2 s of deafness to MeshCore. This is a behaviour change for the owner to confirm.
- Periodic frames (NodeInfo, 928 ms every 3 hours) go through the same queue and counter. The MeshCore flood advert (459 ms) is no longer periodic: it goes out on request, after a name change, and at most every 12 hours after a restart.

## 7. The physical limit

One SX1262 has one synthesiser and one demodulator. At any instant it listens on one frequency with one bandwidth and spreading factor. So:

- Two packets that overlap in time, one on each network, cannot both be received. Once the radio holds one, the other is lost unless its preamble is still running when the first one ends.
- While the device transmits it hears nothing.
- With both networks busy, each therefore loses at least the fraction of time the other keeps the radio occupied. In the balanced load above that is about 8 % for MeshCore and 3 % for Meshtastic, before any scheduling loss. No schedule can remove it. Repeats and retries do.

"Simultaneous" therefore means: both networks stay joined and visible, each packet is caught with high probability because the radio visits both profiles within every preamble, and neither network has to be switched off to use the other.

**A second radio** is the only route to receiving both at the same instant. A second SX1262 on the same SPI bus with its own chip-select, BUSY and DIO1 lines gives each network a full-time receiver, and the scheduler disappears. The T-Deck has no second radio and few free pins, so this means added hardware or pairing with an external node that carries one of the networks. Even then, a transmission on one radio will desensitise the other while it lasts, because the two channels are only 3.65 MHz apart on antennas a few centimetres from each other.

## 8. Recommendation and staged plan

All changes are in `src/backend_sx1262.cpp` unless stated. The transmit path is being made asynchronous separately; stages 2 and 3 build on that work.

### Stage 0: instrument (no behaviour change)

- Call `radio.startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF, RADIOLIB_SX126X_IRQ_RX_DEFAULT | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED | RADIOLIB_SX126X_IRQ_HEADER_VALID, <DIO1 mask>)` everywhere a receive starts (`apply_profile()`, `tx_frame()`, `handle_rx_mt()`, `handle_rx_mc()`). Map preamble, header and done to DIO1 and timestamp them with `micros()` in `on_dio1()`.
- Extend `lz_backend_tdm_info()` (`rf`) with per-network counters: preambles detected, headers valid, packets done, CRC errors, false preambles, exclusive milliseconds, and the retune duration (average and maximum).
- Record two histograms: header time minus detection time, which gives `n_det`, and the preamble remaining at the start of listening for packets that were caught, whose smallest values give `n_lock`.

### Stage 1: make the hold work (small, low risk)

- In `lz_backend_loop()` and `retune_guarded()`, define `rx_in_flight` as `(irq & (PREAMBLE_DETECTED | HEADER_VALID)) && !(irq & RX_DONE)`.
- Add the two watchdogs: `HOLD_HDR_MS` = 260 (Meshtastic) / 100 (MeshCore) from the first sighting of a preamble flag to a valid header, after which the flags are cleared and the switch proceeds; and the existing `g_rx_guard_until`, set from the first sighting to 2300 / 900 ms.
- Make `LZ_AIRTIME_BALANCED` the default (`LZ_AIRTIME_DEFAULT` in `src/services/mesh.h`).
- Replace `airtime_ms()` with a per-profile calculation (finding F4).
- Expected: about 54 % / 55 % of isolated packets, 86 % / 77 % of messages under the balanced load.

### Stage 2: lean retune and the radio task

- Subclass `SX1262` (as MeshCore does with `CustomSX1262`) and add `applyProfileFast(const rf_prof_t&)`: `standby(RADIOLIB_SX126X_STANDBY_XOSC)`, `setRfFrequency()`, one `setModulationParams()`, one `setPacketParams()`, the two sync-word register bytes, clear IRQ, `setRx()`. It must also update RadioLib's cached members (`bandwidthKhz`, `spreadingFactor`, `codingRate`, `preambleLengthLoRa`) so `getTimeOnAir()` stays right. Calibrate the image once in `lz_backend_init()`.
- Add the bus mutex (`lz_spi_lock()` / `lz_spi_unlock()` in `src/main_tdeck.cpp`), take it per area in `flush_cb()`, and around SD access.
- Move the scheduler from `lz_backend_loop()` into `lz_radio_task()`. `drain_rx()` becomes "read the frame in the task, queue it for the loop".
- Exit check: retune 3 ms or less at the 99th percentile, no display or SD regressions.

### Stage 3: sniff and hold, with the deficit counter

- Replace `SLOT_TOTAL_MS` and `slot_ms_for()` with `LZ_TDM_SNIFF_MT_MS` and `LZ_TDM_SNIFF_MC_MS` (52 and 44 for 6 symbols; set them from the stage 0 measurement using the formula in section 4, or `sniff_windows()` in the script).
- `slot_begin()` becomes `sniff_begin(profile)`. `g_slot_until` keeps its meaning (end of the current window, 0 when locked to one network).
- New state: `g_debt_ms`, with `tdm_charge(profile, ms)` called for holds, transmits and reply windows, and `tdm_repay()` called whenever the radio becomes free. Constants `LZ_TDM_REPAY_PCT = 25`, `LZ_TDM_BURST_MS = 300`, `LZ_TDM_DEBT_CAP_MS = 4000`, `LZ_TDM_DEBT_MIN_MS = 60`.
- The three airtime modes keep their names and become the weights of the counter (50/50, 60/40, 40/60). A fourth setting, strict, sets the repayment to 100 %.
- Replace `g_ack_dwell_until` with a reply window per queued frame (`reply_after_ms`, `reply_ms`): 0/300 for Meshtastic DMs, 150/250 for MeshCore DMs to a zero-hop peer, none otherwise. Admin requests keep a longer window.
- With both networks on, skip `rebroadcast()` (subject to the owner's decision in section 6).
- Expected: about 84 % / 84 % of isolated packets if 6 symbols are needed, 97 % / 94.5 % of messages under the balanced load.

### Stage 4: CAD on the Meshtastic side (only if needed)

- Do this if stage 3 measures below about 90 % for Meshtastic, which the model predicts when 6 or more symbols are needed.
- Add `cadStart()` to the subclass: `SetCadParams` for 2 symbols with the peak threshold for SF11, exit to standby, started from `STDBY_XOSC`. On `CAD_DETECTED` go to receive for up to 10 symbols with the preamble hold. On a fruitless hit, ignore Meshtastic until one scan is clear.
- Constants `LZ_TDM_CAD_SYMS = 2`, `LZ_TDM_SNIFF_MC_MS = 18`.
- Expected: about 95 % / 98 %, if CAD detects 95 % of preambles and scheduler lateness stays under 8 ms.

## 9. Measuring success on hardware

`scripts/tdm_airtime_smoke.py` checks only that the dwell report and the switch counter look right. It stays as the smoke test and needs new expected values once the slots are replaced. The catch rate needs a controlled sender:

### The first ten minutes

In this order, before trusting hopping. Both networks on, a second node of each kind a few metres away, `rf reset` before each step. Write down the whole `rf` output each time.

1. **Warm sleep** (1 minute). `rf agc now`, five times, a second or more apart, then `rf`. Good: "gain control resets: 5" without "FAILED", "radio chip: ok, reset 0 times", and a packet from each network still arrives. If it says FAILED, note the chip errors (datasheet table 13-86; 0xffff = no answer), leave it off and go on: nothing else depends on it. Repeat once with one network only. If all ten work, `rf agc on` for the rest of the day.
2. **Preamble need and its spread** (4 minutes). `rf slots`, `rf ndet relearn`, then at least 50 packets on each network, from more than one sender and at different distances if possible. Read "packets by symbols needed": nearly all should be 4 or less. If they are higher, compare with the tables above. "short preambles" says how many MeshCore packets have fewer symbols than ours. Later, while hopping, "heard with ... symbols at least" should be 6 or less: if it stays above 7 after some hundred packets, `HOP_LOCK` is too low and the windows are chosen for packets that are not heard.
3. **False preambles** (2 minutes). `rf hop`, senders quiet. In `rf`: "false" for each network divided by the seconds of listening. Under 0.1 per second costs nothing worth mentioning, 0.5 costs MeshCore about 7 points; above 2, use slots and look for interference.
4. **Status bits** (1 minute). Send 10 packets on each network. "preambles" must be headers plus false, "headers" must be packets plus crc plus bad. Preambles at 0 while packets arrive means the preamble bit never comes and hopping cannot work: `rf slots`. "chip faults", "failed reads" and "slowed down" should be 0. Then `rf peek`.
5. **Channel check** (2 minutes). "noise floor" should be between about -120 and -105 dBm on both. With the band quiet, send 10 messages on each network: "LoRa heard" counts false alarms, "no result" must be 0. Then let the second node send its longest messages one after the other and send 10 more: they must wait, "LoRa heard" or "channel loud" must rise, and "sent anyway" may count MeshCore only. A message reported as failed after a minute with a quiet band means the check is always busy.

Only when 2 to 5 look right is the catch rate worth measuring:

### Catch rate

1. **Confirm finding F1** before anything else: both networks on, traffic present, `rf` twice a minute apart. `holds rx 0` with packets arriving confirms the hold is inert.
2. **Baseline.** MeshCore only on the T-Deck. From the second MeshCore node ("Limitlezz"), send 300 numbered channel messages at random intervals of 5 to 15 s, with no repeater in range so each message is one packet. Count the sequence numbers that arrive (`rxlog` or the debug trace). This measures the link, and should be close to 100 %.
3. **Dual mode.** Same run with both networks on. The catch rate is the received fraction divided by the baseline. With 300 packets the 95 % uncertainty is about ±5 points, enough to tell 16 %, 55 % and 84 % apart; use 1000 for stage 3 against stage 4.
4. **Direct messages.** 100 DMs each way with ACKs: delivered fraction, retries used, time to ACK.
5. **Meshtastic side.** Without a second Meshtastic node, alternate ten-minute blocks of Meshtastic-only and dual mode on live traffic and compare the received-packet rate per block over at least two hours. With a second node, repeat step 2 on Meshtastic.
6. **Timing.** From the stage 0 counters: `n_det`, `n_lock`, retune duration, lateness of window ends, false preamble rate. Feed the measured values into `scripts/tdm_sim.py` and compare its prediction with steps 3 and 5. Agreement within the test uncertainty means the model can be trusted for choosing windows.
7. **Fairness.** Over an hour of mixed traffic, the exclusive milliseconds per network and the longest gap without listening per network, both from `rf`, against the limits in section 4.

Pass marks: stage 1 at 45 % or more per network in step 3; stage 3 at 75 % or more; stage 4 at 90 % or more; no stage may lower the single-network baseline.

### Without a second radio

The traffic of the neighbourhood is enough for a first answer. It changes with the hour, so compare within a few hours.

1. Both networks on, `rf slots`, then `rf reset`. After half an hour `rf` tells how much there is to hear: "expected catch" says which share of it slots get, about 70 % of Meshtastic and 46 % of MeshCore at 60 / 40.
2. `rf hop`, `rf reset` again and wait an hour. `rf` says "sharing: hopping", without "(fell back)". `rx` per hour should be about 1.3 times what slots gave for Meshtastic, 1.7 times for MeshCore, and the expected catch about 96 and 85 %.
3. Meanwhile `rf dump` once a minute: 0x38 and 0x96, or "(change pending)". Scroll a list for ten minutes of that hour.
4. `rf` afterwards: "radio chip: ok, reset 0 times", "refused 0 times", late hops under 1 %, 0 chip faults, failed reads and slow-downs, and "stack free" above 500.
5. `rf crash` three times, more than ten minutes apart. The log says "radio: SX1262 lost its settings, resetting it" and within a second "radio: SX1262 is back". Sooner after each other the resets wait on purpose: 1, 10 and 60 seconds.
6. If in doubt, `rf slots` and `rf hop` in turn, 15 minutes each, for two hours.

A reset that no `rf crash` explains is a fault. If the log says "radio: SX1262 hangs, resetting it", the chip kept BUSY high for longer than `LZ_BUSY_MS` (20 ms). Look at that limit first: it may be too short for a chip that is only slow.

## 10. Fallback

- Stage 1 (blind 500 ms slots with a working preamble hold) stays in the firmware as a run-time mode. If the radio task or the bus lock causes instability, or sniffing measures worse than slots, the device goes back to it without a reflash.
- If dual mode is still not good enough for a user, the existing single-network modes give that network the whole radio.
- If the SX1262 needs 8 symbols and CAD proves unreliable at these bandwidths, the ceiling with one radio is about 63 % per packet (stage 3 at 8 symbols). At that point the options are relying on protocol repeats (95 % of messages with three copies), favouring one network, or a second radio.

## 11. Sources

- This repository: `src/backend_sx1262.cpp`, `src/services/mesh.h`, `src/services/mesh_core.c`, `src/main_tdeck.cpp`, `scripts/tdm_airtime_smoke.py`.
- RadioLib 6.6.0: `src/modules/SX126x/SX126x.h`, `SX126x.cpp`, `SX1262.cpp`, `src/Module.cpp`.
- Semtech SX1261/2 datasheet rev 1.2: sections 6.1.4, 8.3.1 (table 8-2), 8.5, 9.2.1, 13.1.5 to 13.1.8, 13.1.12, 13.3.2, 13.3.6, 13.4.7, 13.4.9.
- `meshtastic/firmware` master (`6d41e27`): `MeshRadio.h`, `RadioInterface.h`, `RadioInterface.cpp`, `RadioLibInterface.h`, `RadioLibInterface.cpp`, `SX126xInterface.cpp`, `NextHopRouter.h`, `NextHopRouter.cpp`, `airtime.h`.
- `meshcore-dev/MeshCore` main (`0ec9083`): `src/helpers/radiolib/RadioLibWrappers.h`, `RadioLibWrappers.cpp`, `CustomSX1262.h`, `src/Dispatcher.cpp`, `src/Mesh.cpp`, `src/helpers/BaseChatMesh.cpp`, `examples/companion_radio/MyMesh.cpp`, `docs/faq.md`.
- `Lora-net/LoRaMac-node`: `src/mac/LoRaMac.c` (`MinRxSymbols = 6`).

### What is measured, calculated or assumed

| Value | Status |
|---|---|
| Retune about 14 ms, blocking transmit 0.4 to 2.2 s, UI frames 10 to 100 ms | measured (by the project) |
| Profile settings, symbol times, preamble and header times, airtimes | calculated from upstream sources and the datasheet formula |
| Reply and retry timings | calculated from upstream sources |
| Hold inert because the flag is masked (F1) | inferred from code and datasheet; one `rf` reading confirms or refutes it |
| Lean retune 1 to 2 ms | calculated; measure in stage 2 |
| CAD duration (symbols + 0.5) | calculated from Meshtastic's slot-time code; measure in stage 4 |
| 6 symbols to detect and to lock | assumed (LoRaMac-node default; RadioLib says 8); measure in stage 0 |
| CAD detects 95 % with 1 % false alarms | assumed; measure in stage 4 |
| Scheduler lateness 0 to 3 ms with a dedicated task, 0 to 30 ms in `loop()` | assumed; measure in stages 0 and 2 |
| Traffic loads, copies per message, frame-size mix | assumed, for illustration |
| MeshCore app retries a DM up to 3 times | assumed (app behaviour, not in the firmware source) |
| All catch rates and delivery rates | calculated by formula and simulation from the values above; none measured on hardware |
