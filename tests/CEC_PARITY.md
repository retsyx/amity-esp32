# CEC behavior comparison

The golden behavior is the running Python application, not just the mocked
`test/test_hdmi.py` adapters. It combines `main.py`, `hdmi.py`, `cec.py`, and
Linux's CEC core. In particular, `main.py` passes the lowercase OSD name
`amity`; the Python test fixture's uppercase `Amity` is not the application
default. Button handling follows
[the independent key state in `main.py`](https://github.com/retsyx/amity/blob/main/main.py#L144-L208),
[its per-key transmit coroutine](https://github.com/retsyx/amity/blob/main/main.py#L286-L320),
and [individual asynchronous CEC completions](https://github.com/retsyx/amity/blob/main/cec.py#L669-L683).
The original port was confined to the old repository's `esp32/` folder; this
repository now contains the standalone project.

For the table below, the front playback address is 4, the back TV address is
0, and the front physical address is 1.0.0.0 (the Python default and the ESP32
fallback when no usable back-side address is reported at startup). Headers
change naturally if address allocation chooses another address. An added Amity
answers Give Device Vendor ID with `a2:17:02`. The OSD name is the current
hostname, `amity` by default, cut to its first 14 characters.

| Trigger | Front response | Back response |
| --- | --- | --- |
| Give OSD Name from front TV / back playback 4 | `40:47:61:6d:69:74:79` | `04:47:61:6d:69:74:79` |
| Get CEC Version | `40:9e:06` | `04:9e:06` |
| Give Physical Address | `4f:84:10:00:04` | `0f:84:00:00:00` |
| Give Device Vendor ID | `4f:87:a2:17:01` | `0f:87:a2:17:01` |
| Give Features | `4f:a6:06:10:00:00` | `0f:a6:06:80:00:00` |
| Give Device Power Status, no activity | `40:90:01` | `04:90:01` |
| Give Device Power Status, activity source is back 4 | `40:90:00` | `04:90:00` |
| Give Device Power Status from another back source | Front still reports on | Reports standby to that source |
| Abort (`ff`) | `40:00:ff:04` | `04:00:ff:04` |
| Unsupported directed opcode (`fe`), or Feature Abort | No reply | No reply |
| Broadcast identity request, or directed reply request from unregistered 15 | No reply | No reply |

Python reports vendor ID zero. The ESP32 reports an ID from the range for local
use, by which Amities on one wire know each other. OSD names do not tell them
apart, as Amities and equipment can have the same one. An adapter therefore asks
for the vendor ID before the name, and takes nothing for equipment before it told
or refused its vendor ID, or had the time to answer. Feature arrays are
zero-initialized by Python. Thus neither RC-menu capabilities nor optional
deck/audio features are advertised.

Python selects `INITIATOR | FOLLOWER` mode. With a userspace follower present,
Linux does **not** automatically Feature Abort an unknown directed opcode.
Explicit Abort still receives reason 4 (Refused). Linux also filters incorrect
addressing modes and undersized messages before calling the follower. The
port reproduces these behaviors for every opcode it processes. See
[Linux 6.12 CEC message handling](https://github.com/torvalds/linux/blob/v6.12/drivers/media/cec/core/cec-adap.c#L1905).

Startup announcements are, in order, Report Features, Report Physical
Address, and Device Vendor ID. The allocator tries front addresses
4, 8, 11, 12, 13, and back addresses 0, 14, matching the CEC 2.0 Linux
candidate order. See
[Linux 6.12 address allocation and announcements](https://github.com/torvalds/linux/blob/v6.12/drivers/media/cec/core/cec-adap.c#L1316).

The ESP32 now determines its front physical address on every boot: scan the
back bus, choose its lowest valid non-root reported physical address, or use
the configured fallback when none is available. The back TV announces first;
front allocation and announcements wait for this determination. Later rescans
do not change a reported address. The fallback is temporary: the first address
that a device behind the adapter reports replaces it, and a device above that
one still does. Other Amity adapters do not count, as they may report their own
fallback. The fallback is applied only after the front bus was scanned too, and
is not used while a front device other than an adapter has it. The adapter then
claims a logical address and announces its features and vendor after the scan,
but reports no physical address and sends no Active Source. This topology
inference is a heuristic when the directly attached device stays silent.

| Activity/device operation | Expected Python behavior reproduced |
| --- | --- |
| Start an activity | Power on newly needed devices; keep shared devices on |
| TV power on | Image View On (`04`) |
| Other device power on | User Control Pressed / Power On (`44:6d`), then Released (`45`) |
| Switch activity | Standby (`36`) only devices no longer used |
| Power off | Send Standby |
| Reselect current activity | Power on its devices again and restore routing |
| Known source | Broadcast Set Stream Path (`86:PAhi:PAlo`) on its bus; if it has not told its address, ask for it (`83`) and go on as for a missing one |
| Missing/absent source with configured switch | Send `44:69:input`, `45`, then front Active Source |
| Already off and power-off requested through `standby()` | Broadcast Standby on both buses |
| Backend Image View On / Active Source while off | Broadcast Standby on both buses |
| Another source tries to take an active activity | Standby that source and restore the selected route |
| Selected source reports a new physical address | Update discovery and restore its route |
| Selected source changes logical address before its OSD reply | Replace the stale name mapping and restore routing once metadata completes |
| A missing activity device is found by rescan | Execute the original power/key operation after the rescan |
| Power query during rediscovery | Retain the previous live device mapping until the new scan is complete |
| Volume up/down/toggle mute | Target the activity's audio device |
| Ordinary key | Target its source; append Released for a complete press unless another held key keeps that recipient's stream open |
| Play/pause toggle | Default Python emulation alternates Play/Pause; repeats keep the same mapped key |
| Hold a key | Submit its first press immediately; only that key's successful completion permits its next press |
| Press another key while the first awaits ACK | Submit the new key independently without waiting for the first key's completion |
| Press a held key once from a home app or another remote | Send nothing more; the hold goes on until its own button-up |
| Release one of several held keys | End only that key's hold; already admitted presses finish and the other keys continue |

Each key has independent pressed state and completion bookkeeping, with at
most one outstanding attempt per active hold. There is no repeat timer or
backlog of generated repeats. A pending ACK never blocks another key, a
one-shot command, received-frame handling, activity setup, or discovery.
Normal key-up removes only its own hold and does not advance a global
cancellation counter. Already admitted frames remain in CEC's FIFO and finish,
matching Python's submission/completion behavior. Physical transmission is
still serial on each CEC wire; the two wires progress independently.

The ESP32 scopes received device addresses and held-key recipients to their
bus, avoiding confusion between unrelated devices with the same logical or
physical address. CEC Released (`45`) has no key operand. The ESP32 therefore
releases a receiving `(bus, logical address)` only after every held key there
ends. This extends Python's global all-keys-ended check and source-only release
to clean up the actual recipient, including audio.

For Volume Up down, Right down, Right up, Volume Up remains pressed and
continues repeating. If source and audio are different recipients, Right-up
submits `45` to the source while audio continues. If they share a recipient,
Right-up sends no `45`; Volume Up's later release closes that recipient's
stream. Physical aliases share one logical hold until their last usage
releases. Activity/configuration changes, standby, disconnect and input loss
cancel all held keys and pending input gestures.

The thread-safe service dispatches new commands using zero-wait CEC admission.
Discovery, logical-address claims and activity setup track completions through
short owner-task steps rather than waiting for ACKs. Only commands needing
missing metadata defer until the relevant discovery completes; known-device
operations continue. Command admission is separate from successful CEC queue
admission or transmission.

Outgoing frames live solely in CEC's per-wire FIFO: 16 queued-plus-active
slots shared by all supplied frames, including releases. Every
key-press frame gets one wire attempt. A failed admission or TX ends only its
key's hold and makes one final-cleanup decision; unchanged down reports cannot
restart it. A later physical up does not duplicate cleanup. Final release and
ordinary commands use up to three wire attempts. A lost collision is not an
attempt, because the frame was not sent: it keeps its place in the FIFO and
starts again three bit periods after the winner's frame, before anyone may
start a new one. A finite key recipe submits
its press first, then attempts final release immediately only if the press was
admitted and no other key keeps the recipient stream open. At 15 occupied
slots the press enters slot 16 and release drops; at 16 the press drops
and no release is attempted. Its release does not wait for completion or first
edge. Release admission is immediate:
a release submitted at 16 is dropped, logged and consumed. Every TX dropped
because the FIFO is full must be logged.
No later tick or capacity change retries that admission, including power
and switch-key cleanup. CEC applies supplied attempt budgets and the same
16-message admission limit without interpreting button policy.

Matter Speaker support adds Give Audio Status (`71`) and handles Report
Audio Status (`7a`) from the current audio device. Absolute volume/mute are
unknown until reported; volume 127 stays unknown. Explicit mute and restore
keys (`65`/`66`) go to audio. These extra status queries are required for
truthful Matter state and do not change the activity power/routing rules.
Queries after volume/mute input are coalesced with a 500 ms scheduling delay
and no active audio hold. CEC traffic and queue admission can delay the actual
request or reply. A press that is rejected or not acknowledged does not change
play/pause emulation. One whose result is awaited counts as received until then.

Siri's fixed activity macros follow Python's default Power+Select/Up/Right/Down/
Left combinations, selecting activities 0–4 on a short selector hold and 5–9
when the selector has been held at least 500 ms. They are enabled only for the
Siri profile and are not configurable. Unlike Python's, they also apply in
standby. Either macro button may be pressed or released first; the selector's
press timestamp determines the duration. An unrelated release does not execute
the macro. Execution consumes the gesture until all physical keys are up, even if activity
selection is rejected or `wait_for_release` expires. Rejected selection consumes
only the macro's buttons and preserves unrelated holds; successful selection
applies activity quarantine and the release gate. Atomic's dedicated activity
buttons retain their separate policy and Power+direction never forms a macro.

Every paired remote feeds the same policy with its own physical keys. A key
held on two remotes stays pressed until the last remote releases it. A macro's
Power and selector must be on one remote, and its consumption lasts until that
remote's keys are up. The release gate waits for every key of every remote;
touch navigation waits only for the swiping remote's keys. A remote's lost link
cancels only its own holds, macro, touches and swipe steps; input-queue loss
cancels every remote.

Validation:

- The remote input tests (`ble_controller_test.cpp`, `siri_remote_test.cpp`,
  `remote_input_test.cpp`) check Python's `wait_for_release` gate at startup and
  activity selection: fresh overlapping keys, all physical aliases released,
  final-release/report ordering, one-second fallback without replay, swallowed
  swipes, standby/Power release handling, same-target selection, rejected
  selection, long-Power repair, and no duplicate gate after a local selection.
  Hub tests also check that successful same-target selections notify input
  while repairs and rejected requests do not.

- `tests/cec_hub_test.cpp` and `tests/cec_front_physical_test.cpp` check wire ACK/arbitration/timing failures,
  startup message order, activity transitions, identity payloads, ignored
  unsupported/badly addressed messages, and audio feedback under
  ASan and UBSan. Front physical-address tests cover multiple response orders,
  delayed AVR replies, invalid reports, configured fallback, startup ordering,
  and retaining a reported address until a fresh boot.
  `tests/adapter_address_test.cpp` checks on modelled wires when an address
  reported later replaces the fallback, and what an adapter does whose
  fallback belongs to a front device.
- `tests/cec_hub_commit_test.cpp` holds completions pending while admitting
  Volume Up and Right, releases Right independently, and verifies volume
  continues. It also covers per-key failures, consumed final-release cleanup,
  one-shot admission, configuration and activity generation. Activity-settling
  tests verify asynchronous setup completions without blocking command handling.
- `tests/cec_runtime_driver_test.cpp` covers zero-wait admission during an outstanding
  ACK, per-operation terminal results and attempt budgets, FIFO bounds and
  capacity reuse, and independent wire completions under ASan/UBSan.
- The BLE remote tests (`ble_keyboard_test.cpp`, `siri_remote_test.cpp`,
  `remote_input_test.cpp`) cover both input profiles, the Volume Up/Right
  overlap sequence, logical aliases, keyed releases, stale reports,
  activity quarantine, disconnect/input-loss cancellation, and all five fixed
  Siri macros. Macro coverage includes both press/release orders, selector-based
  duration at the 500 ms boundary, unrelated releases, rejected selection while
  volume remains held, all-buttons-up consumption after rejection and timeout,
  and exclusion of Atomic Power+direction/Select combinations. Rejected actions
  preserve ordinary input; admitted actions quarantine new presses in the same
  release-first report batch. Two-remote cases cover every profile pair, shared
  keys, macros split across remotes, per-remote macro consumption, the gate,
  touches and one remote's link loss; `main_test.cpp` covers the owner task's
  per-remote decoders, link loss, swipe steps and unknown link indexes.
- The [Python functional harness](../cec-harness/README.md) runs one HDMI scan
  against `amity-dut` with a dynamically created TV, AVR and playback device.
  It verifies fresh physical discovery exchanges and the resulting equipment
  names, types, logical addresses and physical addresses through the existing
  authenticated UI controls. This scenario does not qualify reboot address
  selection, no-responder fallback, full raw-byte response coverage, concurrent
  bus behavior, or local/remote activity and input parity. Those behaviors
  require separate physical evidence; host simulation alone cannot establish
  them. Generated physical evidence belongs under `test-results/`.
- All four CEC/hub implementation files compile with the project's ESP-IDF
  6.1 ESP32-S3 command lines. Object inspection confirmed ISR code and its
  literal pools are in IRAM and ISR state is in internal RAM.
