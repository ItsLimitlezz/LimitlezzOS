# T-Deck MeshCore v1.19 Hardware Test

This checklist exercises every MeshCore v1.19 protocol change (merged in PR #71)
on real T-Deck hardware. Run it against a second device running official
MeshCore companion firmware v1.19 (MeshCore phone app) and record serial
evidence for each step.

**What changed in v1.19 sync:**

- Advert signature check: Ed25519-verified adverts; nodes with bad signatures
  are rejected.
- Advert replay guard (RAM only): an advert whose timestamp is not newer than
  the last one seen from that key is ignored; a reboot clears the guard.
- UTF-8 checks on DM and channel text and node names: invalid UTF-8 and
  multi-byte cuts are rejected gracefully.
- Encrypted PATH delivery receipts for flood (multi-hop) DMs: the sender sees
  "delivered" when the PATH returns.
- Correct receipts for signed (room server) messages: the server stops retrying
  once it receives our receipt.
- 6-byte ACKs: `[ack:4][attempt:1][random:1]`, as upstream sends them.
- All-zero-key contacts skipped: the null pubkey sink is not treated as a valid
  contact.
- CLI_DATA / CLI_COMMAND DMs not shown as chat: remote-CLI text (types 1 and
  3) is never shown as a chat message or acknowledged.

## What you need

- A T-Deck flashed with the **`tdeck-meshcore`** build (env `tdeck-meshcore`),
  a USB cable, and a serial terminal at 115200.
- A second MeshCore device running official MeshCore companion firmware v1.19
  with the MeshCore phone app.
- Optional: a MeshCore repeater and a MeshCore room server on the same
  frequency / preset.

## Evidence to record

- Repository, branch, and commit SHA of the flashed firmware.
- GitHub Actions run URL for `Firmware CI`.
- Which firmware the other device(s) run (MeshCore companion v1.19 version).
- Pass/fail status and a serial log excerpt for every test below.

## Tests

### 1. Boot and identity

**Steps:** Flash the `tdeck-meshcore` artifact. Open the serial terminal at
115200. Wait for the prompt (`lz> `). Run `mc` to display our MeshCore identity
(public key). Then run `mc test` to build and verify our advert locally.

**Pass if** `mc` prints a public key and a reminder to use `mc advert`.
`mc test` prints a self-test result (PASS).

**Fail if** `mc` returns `[--] MeshCore not present` or `mc test` prints FAIL.

### 2. Our advert is accepted by the phone app

**Steps:** Ensure both networks are on (`net mc on`). Run `mc advert`. Watch
the MeshCore phone app contact list on the second device.

**Pass if** The T-Deck appears in the phone app's contact list with its
correct device name.

**Fail if** The T-Deck does not appear in the app, or the name is garbled.

### 3. Their advert is accepted

**Steps:** Send an advert from the MeshCore phone app. On the T-Deck, run
`mc peers`.

**Pass if** `mc peers` lists the phone device as a MeshCore peer (MC).

**Fail if** The phone device does not appear in `mc peers`.

### 4. Replay guard: same advert heard twice does not create a duplicate

**Steps:** Use a MeshCore repeater (or send two adverts from the phone in quick
succession) so the T-Deck hears the same advert twice. Check `mc peers` each
time. Note the last-heard time after each receipt. Then reboot the T-Deck and
confirm the guard clears (advert re-appears as a new hear).

**Pass if** The second advert does not create a duplicate peer entry and does
not change the last-heard timestamp backwards. After reboot, the advert is
heard again (guard is fresh).

**Fail if** A duplicate entry appears or last-heard moves backwards without a
reboot.

### 5. Name with emoji / accented letters shows correctly on both sides

**Steps:** Set the T-Deck's name to include at least one emoji and one accented
letter (e.g. `Tést ñ 😄`). Run `mc advert`. On the phone app, verify the name.
On the T-Deck, run `mc peers` and confirm the phone's name (if it also contains
emoji/accents) displays correctly.

**Pass if** Both names render fully on both sides — no truncation mid-character
and no replacement glyphs (□ / ?).

**Fail if** Any name is cut short or contains mojibake.

### 6. Public channel both ways

**Steps:** On the T-Deck, run `mc send Hello from T-Deck`. On the phone app,
send a public message to the T-Deck.

**Pass if** The phone app receives the T-Deck's message on the Public channel,
and the T-Deck receives the phone's message.

**Fail if** Either direction fails to appear.

### 7. DM from T-Deck to phone, direct (no repeater)

**Steps:** On the T-Deck, run `mc dm <peer-name> Direct test`. On the phone app,
confirm the DM arrives. On the T-Deck, check delivery status.

**Pass if** The phone receives the DM and the T-Deck marks it as delivered.

**Fail if** The phone does not receive the DM or delivery is not confirmed.

### 8. Flood DM via a repeater

**Steps:** Send a DM from the T-Deck to the phone through a MeshCore repeater
so the message is multi-hop. Watch the serial console.

**Pass if** The T-Deck shows the DM as delivered and the serial output contains
a `[mc] PATH from` line indicating the encrypted PATH receipt was received.

**Fail if** Delivery is not shown or no `[mc] PATH from` line appears.

### 9. DM from phone to T-Deck

**Steps:** Send a DM from the phone app to the T-Deck. On the T-Deck, observe
the serial output or thread list. On the phone, confirm the message shows as
delivered.

**Pass if** The DM appears in the T-Deck's thread and the phone shows delivered.

**Fail if** The DM is missing on either side or delivery is not confirmed.

### 10. Room server: post in a room

**Steps:** Connect to a MeshCore room server on the same frequency/preset. Post
a message in the room from the phone app. Confirm the message arrives on the
T-Deck and that the room server stops retrying (delivery receipt accepted).

**Pass if** The room server's message arrives on the T-Deck and the server
stops retrying (receipt was correct).

**Fail if** The server keeps retrying indefinitely or the message never arrives.

### 11. Remote CLI text from the phone app is NOT shown as a chat message

**Steps:** In the MeshCore phone app, open the T-Deck contact's remote
management / command screen and send any command (this sends CLI text,
type 1 or 3, instead of a chat message).

**Pass if** The command text does not appear as a chat bubble in the T-Deck's
conversation view.

**Fail if** A chat bubble is created for the command text.

### 12. Regression: Meshtastic still works with both networks on

**Steps:** Ensure both networks are enabled (`net mt on`, then `net mc on`). Send one
Meshtastic channel message and receive one back from a Meshtastic peer.

**Pass if** The Meshtastic message is sent and received normally while
MeshCore is also active (split-airtime mode).

**Fail if** Meshtastic send or receive is broken while MeshCore is on.

## If something fails

- Capture the full serial log (copy the entire terminal output).
- Note the exact firmware version running on every other device used in the test.
- Open an issue in the repository referencing the test number (e.g. "Test 4
  failed") and attach the serial log.
