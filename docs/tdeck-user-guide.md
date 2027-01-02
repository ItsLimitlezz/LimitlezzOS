# T-Deck User Guide

This guide is for people using LimitlezzOS on a LilyGO T-Deck or T-Deck Plus.
It focuses on the normal on-device experience and avoids Developer Mode unless
you need diagnostics.

## What LimitlezzOS Is For

LimitlezzOS is a handheld mesh OS for the T-Deck. The main experience is:

- send and receive Meshtastic LongFast channel messages
- join and make private Meshtastic channels, and share them with a QR code
- send and receive encrypted Meshtastic direct messages
- keep a unified inbox with clear network labels
- use the trackball, keyboard, and touch screen without a phone
- optionally bridge to companion apps over USB or BLE when those paths are
  enabled

Some roadmap features are still partial or planned. The README and firmware
roadmap are the authority for current release status.

## Controls

- Trackball roll: move focus or scroll lists.
- Trackball click: select the focused item.
- Touch: tap rows, tabs, buttons, and toggles.
- Keyboard: type in message composers and text fields.
- Enter: send or confirm when the composer/action expects it.
- Backspace or Escape in the simulator: go back.
- `sym + L`: lock the device from most screens.
- Space on Home: open Control Center. You can also tap the status pill at the
  top right.
- Type any letter on Home: start a search.
- `sym + E` on Home: arrange apps and widgets.
- `?`: show or hide shortcut badges on the current screen, not while typing.
  Esc also hides them.

The interface is designed so every common workflow can be completed with the
trackball and keyboard.

## First Boot

On first boot, LimitlezzOS asks for:

1. Long name: the name other mesh users should see.
2. Short tag: a compact Meshtastic short name, usually four characters.
3. Network choice: Meshtastic is the beginner-safe default path.

After onboarding, the device opens to the lock screen. Future boots skip
onboarding unless local identity storage is reset.

## Lock Screen And Home

The lock screen shows time, battery, active network indicators, and unread
message notifications.

- Wake once with touch, key, or trackball input.
- Unlock with a second input.
- Tap a notification to open the relevant conversation.
- Multiple unread threads show a combined notification count.

Home is a set of pages with app tiles and widgets above a dock that stays put.
New apps take the first free place. Terminal is hidden until Developer Mode is
enabled.

- Change page: swipe left or right, roll the trackball past the edge of the
  grid, or tap beside the current page dot.
- Edit Home: hold a finger on any tile, widget or free spot, or press `sym + E`.

While editing:

| | Touch | Trackball and keyboard |
|---|---|---|
| Move | drag it; keep holding to drag right after the long press | Enter picks up, roll, Enter drops |
| Other page | hold it at the left or right edge | roll past the edge |
| Take off Home | drop it on the top bar | `X`, or carry it to the top bar |
| Add a widget or a hidden app | Add | `A` |
| Put it back where it was | drop it on its own place | Backspace while carrying |
| Finish and save | Done | Backspace, or Done |

Dropping something on an occupied place swaps the two. Moving past the last page
opens a new one; empty pages go away. The dock takes apps, not widgets. An app
taken off Home stays installed: search finds it, and Add puts it back. Settings
can be moved but not taken off Home. The layout is kept in `home.cfg` in the data
folder of the SD card; if that file is missing or damaged, Home shows the
standard layout.

## Control Center

Control Center has six tiles: Meshtastic, MeshCore, Wi-Fi, GPS, Key light, and
Power save. While MeshCore is locked, its tile shows "Coming soon".

Move with the trackball. Space or Enter toggles the focused tile. Esc closes it.

The right column shows live values:

- airtime: the RX and TX share of the radio's airtime
- Brightness: Enter steps 25, 50, 75, 100 percent
- Look: Enter cycles Glass, Solid, Outdoor

## Search

Type on Home to search people (nodes), chats, apps, and settings at once. The
best match is shown as TOP HIT, the rest under MORE, with the matching letters
highlighted.

Move with the trackball. Enter opens a result. Backspace edits the query; on an
empty query it closes search. Esc goes back.

## Messages

Messages is the main inbox.

- Direct threads and channel threads are separated by tabs.
- Network filters let you view all messages, Meshtastic, or MeshCore when
  enabled.
- Unread conversations are highlighted.
- The Home Messages tile shows a badge for unread conversations.
- Long-press a conversation to mute or unmute it.
- The list holds 48 conversations. When somebody new writes to a full list, the
  one that has been quiet the longest leaves it: never a channel, a muted one or
  one with something unread. Its messages stay on the SD card, and it is back
  with them when that person writes again or when you open it from Contacts.

Muted conversations keep history but do not contribute to the lock-screen or
Home unread badges.

Keyboard shortcuts:

- `d`: Direct tab
- `c`: Channels tab
- `a`: All
- `t`: Meshtastic
- `k`: MeshCore (when available)
- `n`: new message
- `r`: open the selected chat
- `m`: mute or unmute the selected chat
- `1`-`9`: open the chat in that position

Press `?` to see them as badges on the screen. The old 1/2/3 network filter
keys are replaced by `a`, `t`, and `k`.

## Emoji

Emoji show in color in messages and names.

To add one while writing, tap the smiley left of the message, or roll the
trackball right twice quickly. Pick with the trackball and Enter, or tap.
Backspace closes the picker without adding anything; typing closes it and goes on
writing. The picker has 40 common emoji.

- Backspace in a message removes a whole emoji.
- An emoji uses 3 to 7 of the 63 characters a message can have ("left" counts them).
- Skin tones and hair are not shown, a family appears as its people side by side,
  and a flag as its two letters. The lone female and male signs are not shown.

## Sending A Channel Message

1. Open Messages.
2. Choose the channel thread, such as LongFast.
3. Type with the keyboard.
4. Press Enter or the focused send action.

If sending fails, the message state and diagnostics should make the failure
visible instead of silently losing the message.

Under your last sent message you see "sent", and once nearby nodes rebroadcast
it, "heard by N nodes". The count is the number of different nodes that
relayed it. On MeshCore only repeaters do that, and of a long message the last
part counts. The count is kept until the device restarts. MeshCore direct
messages do not have it.

## Private Channels

Only people with the key can read a private channel. It works with every Meshtastic
device on the same radio preset. You can be in seven of them, next to the public one.

Open Meshtastic, then the Channels tab, and choose Add channel:

- New channel: type a name. The T-Deck makes a random key.
- Join with a key: the name and the key, exactly as the others have them.
- Join with a link: the link from the Meshtastic app (`https://meshtastic.org/e/#...`), or
  only the part after the `#`. It is easier to paste it on the serial console:
  `mt channel add <link>`.

Adding a channel never removes one, and never changes the radio settings. If the people in
it use another preset, the channel's page says which one and offers to change to it.

Choose a channel in the list for its page:

- Open chat: the same chat that is in Messages, under Channels.
- Share: a QR code for the Meshtastic app. Whoever has it can read and write in the
  channel. Turn the brightness up if a phone does not read it.
- Show key: the name and the key as text.
- Leave channel: asks first. The key is deleted. The messages stay on the SD card.

"Not private" on a channel means that its key is a well-known one, such as `AQ==`, or
that it has none. Anyone can read it.

The keys are on the SD card. Without a card you cannot add a channel. When the card
cannot be read, messages in private channels are not sent, and you see "not sent".
They are never sent on the public channel instead.

A private channel is stored on the SD card without encryption, its key and its messages,
so whoever has the card can read it. While the debug mirror runs, everything on the
screen is in its log too, the QR code and a shown key included.

Over USB or Bluetooth the Meshtastic app sees the private channels with their keys. It can
use, share, add, change and remove them (see Companion Modes).

An older version of LimitlezzOS does not show these channels. They are back after an update.

## Trace Route

Shows which devices pass your messages on to another Meshtastic device. Open the contact and
choose Trace route. The T-Deck asks up to three times. You can leave the page meanwhile.

- The first list is the way there, the second one the way back. They can differ.
- Each line is a device, and how well it heard the one before: "good", "fair" or "weak".
- "Unknown device" passed the question on, but did not say who it is. Its firmware is old, or
  it does not have the key of the channel.
- "No answer" means that the path is broken, the device is off, or it does not answer such
  questions.
- There are 30 seconds between two traces, as in the official firmware.

The last result of a device stays until the T-Deck restarts. A device that you know only from
a private channel is asked there, never on the public one.

The T-Deck also takes part in the traces of others: it answers, and when it passes one on, it
adds its number and the signal, as every official device does. On a private channel that it
is not in, it passes the trace on unchanged.

## Sharing Your Position

Nobody sees where you are until you turn it on, for each channel separately.

First the T-Deck has to know its position. It takes the first of these that it has:

- a place you typed in: Settings, My position, Type a place. Write `47.3769, 8.5417`, as map
  apps copy it. It is used until you choose Forget my position, also while the GPS knows better.
- a GPS: turn on GPS in Settings. The T-Deck Plus has one built in; another one can be plugged
  into the port on the side. The row says what it found: "Searching", "12 satellites" or
  "No GPS found". The first search under open sky can take some minutes.
- the phone: the Meshtastic app sends the phone's position to the T-Deck if you allow it there.

Then open Meshtastic, Channels, choose the channel, and Share my position: Off, About 12 km,
About 3 km, About 400 m, or Exact. The others see a point that can be off by that much.

On the public channel (LongFast, or as your preset is called), and in channels with a public
key, everyone nearby can see your position, and it may end up on public maps on the internet.
Exact cannot be chosen there.

It is sent when you move, every 5 minutes at most, and about once an hour while you stay in one
place, so others may see an old position for a while. What was sent before you turned it off
stays with those who got it. If you change the preset, each channel keeps its setting.

A paired phone can change all this, too (see Companion Modes). A channel that is new on the
T-Deck starts with Off, whatever the link or the app says: turn it on there once more. On a
channel that everyone can read, the app has to turn it on twice within 10 minutes: the first
time, it only tells you who could see your position, because a link can ask for it, too.

The position and the settings are on the SD card, in `mt_pos.cfg`, without encryption. If that
file cannot be read, nothing is shared.

A contact's page shows how far away they are and in which direction, how old that is, and how
precise. The node lists show the distance. Without a position of your own you see theirs only.

## Meshtastic Preset

A preset is a set of radio settings: more range, or more speed. Everybody who wants to talk
with each other needs the same one. The T-Deck starts with LongFast. Change it only if the
people around you use another one, in Settings > Meshtastic preset.

- It asks once before it changes. From then on you no longer hear the people on the old
  preset, and they do not hear you. Messages that still wait to be sent, and direct messages
  nobody has confirmed yet, are given up. They are never repeated on the new preset.
- The public chat is called like the preset. It stays the same chat, with its messages.
- Private channels stay, and move to the new preset with you.
- Frequency slot: leave it on automatic, unless your group has agreed on a number.
- With MeshCore on as well, the radio listens to one network at a time. With some presets
  one of them misses a part of its messages. The page says how much.

There are nine presets, for the US band only: LongSlow, LongModerate, LongFast, LongTurbo,
MediumSlow, MediumFast, ShortSlow, ShortFast and ShortTurbo. An older version of LimitlezzOS
always uses LongFast.

## Sending A Direct Message

1. Open Messages or Contacts.
2. Choose a contact that is messageable on the active network.
3. Type your message.
4. Send from the composer.

Sent direct messages can show sending, delivered, failed, retry, and failure
reason states. Long-press failed messages to retry when that action is
available.

## Contacts And Nodes

The Meshtastic manager shows heard nodes, signal hints, and node details.
Contacts are people you deliberately add, not every node ever heard.

Use Contacts when you want a stable person-centric list. Use Meshtastic Nodes
when you are inspecting live mesh presence and diagnostics.

On Contacts, 1-9 open the contact in that position. On the Meshtastic screen,
`n` shows Nodes and `c` shows Channels. On MeshCore, `c` shows Contacts and
`r` shows Rooms.

## Wi-Fi

Open Settings, then Wi-Fi, to scan and join a network.

- The device remembers one network.
- Auto-connect can rejoin the saved network.
- Forget removes the saved network so you can enter a new password.
- On T-Deck hardware, saved Wi-Fi credentials use the hardware credential
  backend reported by serial diagnostics as `cred=nvs`.

Wi-Fi and BLE share scarce ESP32-S3 resources. If a BLE companion workflow is
being tested, keep Wi-Fi expectations modest and test one transport at a time.

## Time, Display, And Sleep

Settings includes common device preferences:

- brightness
- sleep timeout
- keyboard light mode
- time zone
- 12-hour or 24-hour clock
- TX power
- MeshCore path size
- Meshtastic preset
- network toggles
- power saving

The T-Deck has no clock that runs while it is off. A restart, a crash or an update
keeps the time, but after you switch it on it shows "--:--" and "Time not set"
until Wi-Fi brings the time or you set it in Settings > Set time. Until then it
counts on from the last time it knew, only to keep new messages above older chats in
the list.

Without Wi-Fi the mesh can help out: when two different nodes agree on the time,
it is shown as "Mesh" in Settings. That is good enough to read the clock, but it
is not verified, and somebody with a radio can fake it. Wi-Fi or your own setting
replaces it, and packets you send never carry it.

Sleep is two-step: the first input wakes the screen while staying locked, and a
second input unlocks. This helps prevent accidental pocket interaction.

Look: Glass is the default and is translucent. Solid has no transparency, is
easier to read, and is lighter on the processor. Outdoor uses white with black
text and high contrast for sunlight. Change it in Settings > Display > Look or
from Control Center.

MeshCore path size, shown when MeshCore is available: every repeater that passes on a
message adds the first bytes of its key to the message's path, and the sender decides
whether that is 1, 2 or 3 bytes. Use what your local mesh uses. With 1 byte, the
default, two repeaters can look the same. 2 and 3 need repeaters with MeshCore 1.14 or
newer, as older ones do not pass such messages on. You can read what others send with
any size.

Settings shortcuts: in Settings, `w` is Wi-Fi, `b` Brightness, `l` Look, `k`
Keyboard light, `z` Time zone, `t` Set time, `p` Power saving, and `s` System
& battery. Each jumps to that row and acts on it: cycles the value, toggles it,
or opens it.

### Battery

On USB the T-Deck cannot measure its battery, only the cable. The level is then an
estimate with a `~`: the last one measured plus the time on the charger. It is empty
until the T-Deck has run off the cable once. Off the cable it is measured again after
about 10 seconds.

The T-Deck learns its battery. Charge it for more than 3 hours, then unplug it and
leave it on for half a minute: what it reads then counts as 100 % from there on. Unplug
it within the first hour or two now and then, and it learns how fast it charges.

## Files And Storage

Files is a read-only browser for mounted storage roots.

- SD/local storage holds user data such as identity, messages, settings, and
  local apps when an SD card is present.
- Appfs is a separate flash-backed app partition when mounted.
- If both are present, Files starts at a storage root picker.
- Without SD, the OS can still run, but persistence tests should not be counted
  as passing.
- Messages that arrive while the card is out, full or broken wait in memory (the
  newest 200) and are saved when it works again. Until then the lock screen says
  that new messages are not saved; switching off loses them.

## Local Apps

The App Store is coming soon, and its page says so. Once there is a public store, you
will pick an app there and press Get. The page already shows the apps on your SD card,
with their details.

Local apps can also be copied to supported app directories such as SD or appfs app
roots. Accepted app manifests appear in Home and App Store views.

Current local app support is intentionally limited:

- app metadata and permissions are validated before launch
- apps run in a foreground shell
- storage is scoped to the app
- unsupported actions fail closed
- rejected packages can be inspected in Developer Mode diagnostics

Richer script execution and the full runtime
API are still roadmap work.

## Companion Modes

Meshtastic companion mode lets an external app use the T-Deck radio through the
firmware bridge.

Open Meshtastic, then the Nodes tab, and choose Phone app. There you switch Bluetooth and
the USB cable on and off. Only one of them works at a time, and Bluetooth switches Wi-Fi off.
While the USB cable is used by an app, there is no serial console.

To pair a phone:

1. Switch Bluetooth on, and choose `Limitlezz-<your short name>` in the Meshtastic app.
2. The T-Deck shows a PIN with six digits, also when it is locked or asleep.
3. Type it on the phone within a minute.

Each pairing has a new PIN, and without one no phone can read or change anything. If you
did not start the pairing, choose Cancel. After three failed tries in a row the PIN no longer
lights up the screen. The T-Deck remembers 6 phones; a new one takes the place of the oldest.
"Forget paired phones" removes all of them.

If a phone cannot connect, for example because it was used before there was a PIN: remove
the T-Deck in the phone's Bluetooth settings, then connect again.

The app can change these settings:

- the long name (23 letters) and the short name (4)
- private channels, and which ones are muted. The public channel stays the main one. A channel with
  another name or key is another channel: it gets its own chat, and the old one stays to be read
- the Meshtastic preset and the frequency slot, for the region US (see Meshtastic Preset).
- how precisely each channel sees your position, or not at all. Exact only in a private channel
- a fixed position, which is the same as a place you typed in. Removing it makes the T-Deck
  forget where it is, until the GPS or the phone says it again
- the GPS switch
- the transmit power: 2, 8, 17 or 22 dBm
- 12-hour or 24-hour clock, and the time
- favorites (contacts on the T-Deck) and muted nodes

Everything else is refused, and the app shows why, for example how often the position is sent. The T-Deck cannot be reset, restarted or
updated from the phone. After each change the T-Deck shows "Changed from the phone" with what
it was. Settings that come by radio from other nodes are never used.

### The MeshCore app

In the firmware with MeshCore, the official MeshCore app can use the T-Deck, too. Open
MeshCore and choose Phone app. Pairing works as above; in the MeshCore app the T-Deck is
called `MeshCore-<your long name>`. Bluetooth is for one of the two apps at a time: switching
it on here switches it off for the Meshtastic app. A phone has to be paired only once for both.
This is new and has not been tried with a phone yet.

In the app you can:

- read and write direct messages, with their delivery, and the public channel. What you write
  there also appears in the chats on the T-Deck
- log in to rooms and repeaters, ask for their status and telemetry, and send them commands
- see your contacts, add, rename, remove and star them, and share your own card
- change your name, the time, the transmit power (2, 8, 17 or 22 dBm) and the path size

The last 64 messages wait for the app while it is away. They are kept from the first time you
switch Bluetooth on for it, until the T-Deck restarts; in the chats on the T-Deck they stay.

The app shows an error for what the T-Deck does not do: private MeshCore channels, a route set
by hand, another frequency, regions, your position, restart and reset. Your private key cannot be read out
or replaced by the app.

## Developer Mode

Developer Mode reveals Terminal and extra diagnostics. Normal users should not
need it for everyday messaging.

Use Developer Mode when you need to inspect:

- serial-style diagnostics on device
- rejected local app packages
- advanced state while testing a PR or release candidate

Turn Developer Mode off again to return Home to the simpler consumer layout.

## Basic Recovery

If something looks wrong:

1. Reboot the device.
2. Confirm the battery and USB power are stable.
3. Check whether the SD card is present if identity, settings, messages, or
   apps disappeared.
4. Check Settings for network toggles and Wi-Fi state.
5. Use Developer Mode or USB serial diagnostics only when the normal UI does not
   explain the issue.

For build, flash, boot, radio, companion, or storage diagnostics, use the
troubleshooting guide once it is present in your branch or release docs.

## What To Report

When reporting a problem, include:

- device model: T-Deck or T-Deck Plus
- firmware branch and commit if known
- whether an SD card was installed
- what screen you were on
- what you expected to happen
- what actually happened
- whether the issue repeats after reboot
- any serial `id`, `sys`, `net`, `rf`, `stats`, `wifi`, or `companion test`
  output available from the maintainer/debug workflow
