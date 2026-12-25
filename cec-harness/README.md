# Amity functional test harness

Don't log test run results in this file. This file is only for describing the tests.

A Python functional test declares its DUTs, component topology and assertions.
The common framework configures the run, authenticates DUTs, owns the CEC
adapters and collects evidence. The runner, browser, CEC I/O, physical button
holds and DUT USB connections all run on the Raspberry Pi bench. There is no
boot-time virtual theater, device profile file or permanently running follower service.

**Functional tests MUST use the existing authenticated HTTP APIs used by the
shipping Amity UI. Never add firmware APIs, test-only commands, authentication
bypasses, or test control surfaces for this framework.** The DUT helpers wrap
`/api/login`, the current activity editor/status/discover/configuration routes,
the existing membership scan/add/remove controls, and operation-status routes.
Additional configuration and observation helpers must wrap existing UI operations
as well. Accessory scenarios send real commands through the shipping Matter or HomeKit
interface and verify their physical CEC effects. The web UI has no key control:
remote keys come from a Pi-emulated BLE remote paired through the Remotes UI. The runner
first provisions the factory-reset main through its shipping Matter BLE setup.
Firmware CEC, activity, input, commissioning and membership behavior is unchanged.

## Quick start

After [Pi software setup](#pi-software-setup), build the firmware as described
in `BUILDING.md` and copy its images to the Pi checkout:

```sh
ssh pi@amity-harness.local mkdir -p amity/esp32/firmware
scp build/amity-partition.bin build/amity-update.bin pi@amity-harness.local:amity/esp32/firmware/
```

Then, from the checkout root on the Pi, flash every DUT over USB and run the
ordinary functional tests:

```sh
./cec-harness/flash-duts firmware/amity-partition.bin
mkdir -p test-results/functional
./cec-harness/run --test all \
  --credentials test-results/credentials/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/all.json > test-results/functional/all.log 2>&1
```

The run needs a factory-reset main and unclaimed members; see
[Main enrollment](#main-enrollment). Flashing preserves that state. The
`_main4` variants, the firmware scenarios and soak are selected
explicitly; see [Run functional tests](#run-functional-tests) and
[Firmware upgrade prelude](#firmware-upgrade-prelude).

## Layout

- `TEST-HARNESS.md`: bench inventory and wiring; the only GPIO mapping source.
- `amity_harness/`: named DUT control, Markdown wiring parser, topology/address
  assignment, CEC transport and component emulation. Shared `config.py`,
  `testbed.py`, `runner.py` and `discovery.py` own runtime configuration,
  resource/authentication lifetime, CLI/reporting and scan evidence/assertions.
- `amity_harness/enrollment.py`: Pi Matter controller, factory-state checks,
  Wi-Fi enrollment and verification after the main's final reset.
- `setup.py`: Pi software installation, deployment, reboot, GitHub runner,
  private credential prompts and readiness checks.
- `run`: launches functional tests with the installed `.harness-python` runtime.
- `run-suite`: the full functional suite under the bench lock, also run by the
  manual **Bench tests** workflow; see [Full suite and bench CI](#full-suite-and-bench-ci).
- `flash-duts`, `amity_harness/flashing.py`: USB-flash one application image onto every DUT.
- `setup_runtime.py`, `runtime-requirements.txt`, `runtime-constraints.txt`: pinned USB,
  browser and HomeKit dependencies, with every transitive version fixed.
- `setup_matter.py`, `matter-requirements.txt`: installer and pinned dependencies
  for the Pi Matter controller.
- `functional_tests/hdmi_scan.py`: exact HDMI scan checks and the reusable scanned fixture.
- `functional_tests/hdmi_scan_traffic.py` (`--test hdmi_scan_traffic`): the AVR
  keeps polling for an absent device during a scan. Amity must turn from the
  AVR's wire to the TV's about as soon as on a quiet wire.
- `functional_tests/reply_timing.py` (`--test reply_timing`): measures on the
  wire how long Amity waits before it answers the TV. An answer that is ready
  starts five bit periods after the TV's last bit, not seven.
- `functional_tests/usb_reboot.py`: verifies a USB chip reboot through `DUT.usb_reboot()`
  using a fresh authenticated boot identity and unchanged saved configuration.
- `functional_tests/http_redirect.py` (`--test http_redirect`): sends plain HTTP
  requests to the main's port 80, requires an empty 308 redirect to the same URL
  over HTTPS that closes its connection, and follows it to the main's own UI.
  A client stalled mid-request must neither delay those requests nor receive a
  response; the main closes it.
- `functional_tests/silent_connections.py` (`--test silent_connections`): opens
  twelve connections to the main's HTTPS port one after another and sends nothing
  on them. After each, a request on an open page's connection and one on a new
  connection may take at most two seconds longer than before the first. The last
  silent connection must still be served when its first request comes late.
- `functional_tests/member_reboot.py` (`--test activity_member_reboot`): reboots
  a member during playback, checks uninterrupted selection, equipment power and
  routing, then verifies fresh member key commands without restarting the activity.
- `functional_tests/main_reboot.py` (`--test activity_main_reboot`): reboots only
  the main during playback whose AVR and source a member controls. The member
  must send nothing and every member adapter must then act on no current
  activity; see [Main reboot during playback](#main-reboot-during-playback).
- `functional_tests/main_absence.py` (`--test main_absence`): keeps the main off
  the network until its running member searches for it, then uses the member's
  equipment; see [Finding the main again](#finding-the-main-again).
- `functional_tests/activity.py`: creates an activity from that scan, starts it,
  repairs the same activity after a power/input disturbance, then verifies
  standby using physical component power commands. It checks that the selected
  source's Active Source announcement causes no Standby, and that an announcement
  during global standby receives broadcast Standby, with no command from Amity
  that would wake any equipment from the announcement until three seconds after
  that Standby.
  Its separate cases cover passive discovery of never-selected equipment during
  standby, switch input and local/member key routing.
  Starts and repairs also require a fresh front-wire Active Source from Amity
  and the selected display's resulting input; downstream AVR routing is checked
  separately against the player's physical address.
  The no-display case switches directly from TV playback to the same source and
  AVR without a display, requires the TV's directed Standby, and rejects TV use
  through playback, source announcements, remote keys and activity repair.
  The switch-input case rejects active activity edits/deletion, edits and reorders
  an inactive activity during member playback without CEC disruption or discovery,
  then proves the saved input change through fresh physical commands.
  The silent-status case withholds the equipment's power, audio, active-source
  and system-audio reports. Setup must still power and route every device, with
  no gap between consecutive Amity frames longer than the CEC timeout, and the
  audio query must precede the next Standby.
- `functional_tests/activity_start.py` (`--test activity_start_traffic`): during
  a start, from standby and from another activity, the TV asks Amity questions,
  the new source announces itself early, or another player announces itself.
  Only equipment the new activity does not use may receive Standby.
- `functional_tests/source_theft.py`: adds a second playback device on AVR
  input 2 and verifies that Amity restores the first player after source theft.
  Its isolated-source cases place the thief behind another tentacle, on a
  member and on the main, and require suppression before its announcement
  reaches the AVR.
- `functional_tests/add_amity.py`: adds the second bench board through the main
  Amity, verifies its membership, then removes and resets that added board. A
  second case adds it although a silent Bluetooth device connects to it first.
  A third factory resets the board while the main still lists it: the main must
  name that entry when it refuses the board, and add it once the entry is gone.
- `functional_tests/consortium.py`: scans equipment on the main and up to three
  headless members, then checks activity power and source-theft suppression in
  every ownership direction.
- `functional_tests/dual_display.py`: switches between a TV and projector on
  one headless member, and again on the main's own adapters, checking command
  completion order and preserving shared AVR/player power throughout both
  activity handoffs.
- `functional_tests/shared_wire.py` (`--test shared_wire`): one TV and one
  receiver, each reached through two adapters of one Amity, and again of two
  Amities; see [Two adapters on one CEC wire](#two-adapters-on-one-cec-wire).
  `--test shared_wire_theft` has another player take over that receiver, also
  with a CEC switch between the receiver and one of the adapters.
  `--test shared_wire_quick_choice` replaces an activity that is still starting
  with one whose source belongs to the other Amity.
- `functional_tests/qualified_names.py`: uses identical equipment names and
  addresses on two owners and requires control on only the selected owner.
- `functional_tests/missing_equipment.py`: retains a missing source selection,
  verifies switch fallback and lookup-scan cooldown, then uses its passive
  return without editing the activity.
- `functional_tests/source_without_address.py` (`--test source_without_address`):
  the source tells its name but not its HDMI address. Starts and the repair after
  a source theft must send the configured switch input, ask for the address and
  never request the unknown one. Once the source tells it, its input is selected.
- `functional_tests/equipment_fields.py` (`--test equipment_fields`): adds a TV
  by hand from Audio and then from Display, and a receiver from Switch Device and
  then from Audio. Each second activity must start its equipment.
- `functional_tests/removal_cascade.py`: removes a member with four saved
  activities referencing its source, display, audio and switch equipment,
  rejects a stale confirmation, and verifies exact cascading deletion and
  preservation of unrelated local activities and configuration.
- `functional_tests/default_physical_address.py`: changes adapter defaults on
  the main and a headless member, with and without a scanned back address.
- `functional_tests/hostname.py` (`--test hostname`): changes the main or member
  hostname to its bench label plus `-t`, verifies fresh activity power, routing
  and key commands, and repeats after rebooting the main, member or both.
  Each successful case restores the canonical bench names; failures retain DUT state.
- `functional_tests/ble_keyboard.py`: pairs a Pi BLE HID keyboard and verifies
  taps, overlapping buttons and disconnect cleanup with local/member equipment,
  and reconnection after links dropped before the main reports them. A second
  keyboard on the Pi's second Bluetooth adapter checks two remotes at once, and
  repeated adding and removing against the remote battery HomeKit and Matter publish.
- `functional_tests/held_button.py` (`--test held_button`): a button stays held
  while HomeKit and Matter press the same key once, with local and member equipment.
- `functional_tests/keyboard_layouts.py` (`--test keyboard_layouts`): the keys of a
  keyboard that describes them in an unusual order, and of one with a pointer.
- `functional_tests/lost_remote.py` (`--test lost_remote`): a paired remote comes
  back without its key and must control nothing until it is unpaired and paired
  again; see [A remote that lost its pairing](#a-remote-that-lost-its-pairing).
- `functional_tests/abandoned_search.py` (`--test abandoned_search`): presses Add
  on the main and never asks about the search again, as when its page is closed.
  Twenty seconds later a sleeping remote must reconnect, a second one must pair, and
  both must control the source. A new search must start, and must go on while a page
  asks about it only once a second. No other Amity is needed.
- `functional_tests/stopped_search.py` (`--test stopped_search`): presses Pair and
  then Stop while a waking remote keeps the main busy. No search may start once
  the main has time again. A second remote must then pair, and both must control
  the source.
- `functional_tests/matter.py` (`--test matter`): selects published activity
  inputs, checks keypad, playback, volume, mute and standby commands on local
  and member CEC wires, and verifies unsupported keys and an invalid input
  cause no control commands before a fresh supported key succeeds.
- `functional_tests/matter_playback.py` (`--test matter_playback`): sends Play and
  Pause, then changes the activity or turns off. Matter must go back to Not Playing
  for a controller that reads the state and for one that subscribed to it.
- `functional_tests/lost_playback_press.py` (`--test lost_playback_press`): the
  player is off the wire while a home app presses Play/Pause, so nothing
  acknowledges the press. The next press must send the lost Play, and later the
  lost Pause, again. Received presses must alternate.
- `functional_tests/matter_setup_after_add.py` (`--test matter_setup_after_add`):
  opens Matter pairing, presses Add on the main and cancels it. No other Amity is
  needed. The search must end the setup advertisement, the admin page must then
  report setup as closed, and Start pairing must put it on the air again.
- `functional_tests/matter_pairing.py` (`--test matter_pairing`): opens Matter
  pairing beside paired remotes, asleep and awake, and unpairs a remote
  meanwhile. A silent Bluetooth device must not keep Bluetooth after pairing has
  closed; see [Matter pairing with sleeping remotes](#matter-pairing-with-sleeping-remotes).
- `functional_tests/homekit.py` (`--test homekit`): pairs an aiohomekit IP
  controller through the HomeKit UI, verifies the accessory serial number,
  selects published inputs and checks remote keys, playback, volume, mute and
  power with local/member equipment. Unsupported keys and an invalid input
  must be dropped without CEC control frames. Cleanup removes the owned pairing.
- `functional_tests/homekit_devices.py` (`--test homekit_devices`): eight devices
  of one HomeKit home use Amity at the same time; see
  [Several HomeKit devices](#several-homekit-devices).
- `functional_tests/homekit_stalled.py` (`--test homekit_stalled`): a home device
  presses a key while an unpaired connection sends its request one byte every two
  seconds. Amity must answer within seven seconds, pass the key on and close the
  slow connection. The home device's own connection must stay when it is quiet.
  Then one of two home devices stops reading in the middle of a long answer, as if
  it had left the network. Amity must answer the other within 22 seconds, and at
  once after that, and the first device must be able to come back. Then an unpaired
  connection sends 400 identify requests and reads none of the answers. Amity must
  answer the home device within 14 seconds, close that connection, and answer at
  once after that.
- `functional_tests/homekit_power_input.py` (`--test homekit_power_input`): turns
  the TV on and selects the second activity's input in one HomeKit request, with
  either value first. The first activity has its own TV and player, as in another
  room, and neither may be turned on.
- `functional_tests/homekit_names.py` (`--test homekit_names`): renames an input
  and the TV in HomeKit. The names have quotes, a backslash and an accented letter,
  and one has the full 63 bytes. HomeKit, Matter and the saved configuration must
  give back exactly the typed name. A second scenario renames one input, gives
  another an empty name and hides a third in one request. The empty name must be
  refused, the other two edits must take effect, and the main must save once.
- `functional_tests/volume_steps.py` (`--test volume_steps`): counts the volume
  presses that home apps cause at the receiver (`VolumeWatch`). A Matter step is
  in units of the published 0-254 level: one of 1 is one press, one of 25 is ten,
  and one of 127, half the range, is fifty. A step of size 0 must be refused as
  an invalid command and press nothing.
  Twenty quick HomeKit Volume Up presses must all be accepted, and the last one
  on the wire must follow within a second. After eight, Volume Down must be the
  next press.
- `functional_tests/home_inputs.py` (`--test saved_configuration`): saves sixteen
  activities, deletes all but one and creates another. The new activity must have
  its own input in Matter and HomeKit and start its own player from both; the
  remaining activity keeps its input, and neither app can select a deleted one.
- `functional_tests/backup_restore.py` (`--test saved_configuration`): downloads
  the main's backup, factory-resets the main through its UI, commissions it again
  over Matter BLE and restores the backup. The restored activities must command
  their own equipment. The same file is first restored without a reset. Setup
  that fails or is interrupted is repeated once by cleanup.
- `functional_tests/soak.py` (`--soak`): an explicit two-hour endurance run on
  every wired adapter of all four DUTs, using the rendered administration UI.
  Excluded from default runs and `--test all`.
- `unit_tests/`: hardware-free framework checks, separate from functional tests.

The hostname tests also verify saved activities, adapter settings and stable
device identities. The temporary names are `amity-dut-t` and `amity-dut-2-t`;
canonical names are `amity-dut` and `amity-dut-2`. After restart, the test verifies
hostname persistence and reconnection before refreshing physical scan proof.
All hostname and configuration changes use the main's authenticated web UI
operations. Hostname cases use USB for secondary chip restarts on the Pi.
`dut.usb_reboot()` also permits an explicit USB restart of the main without an
authenticated HTTP session; callers verify its new boot before continuing.
Setup installs `pyserial` and `esp-pylib` in the managed runtime. USB serials
come from `TEST-HARNESS.md`. Resets use DTR/RTS control lines and send
no serial bytes, bootloader commands or configuration writes.
Failed hostname tests leave names, activities and membership unchanged for
debugging and stop subsequent scenarios. CEC and HTTP resources are released;
factory reset after debugging restores any board, including the main.

## Pi software setup

Use Raspberry Pi Imager to prepare a Pi 5 with **Raspberry Pi OS Lite 64-bit
(Trixie, Python 3.13)**, network access, a hostname and SSH public-key access.
The installation account must have passwordless `sudo`. From this checkout on
the development computer, run:

```sh
python3 cec-harness/setup.py --host pi@new-harness.local
```

Initial setup records a previously unseen SSH host key; changed keys are rejected.
Each deployment replaces the Pi's `cec-harness/` and `components/web_admin/assets/`
with this checkout's copies, so files removed from the checkout do not linger.

This deploys the harness, installs system Chromium and the pinned USB and
Playwright dependencies in `.harness-python/` at the repository root, prepares
Bluetooth and Matter, builds the CEC kernel modules with DKMS if needed, and
configures CEC adapters from `TEST-HARNESS.md`. Building a missing driver supports
kernel series 6.12 and 6.18. BlueZ runs with `--experimental` so the test keyboard
can advertise at the HID fast-connection interval. Setup also grants the harness
account access to CEC, GPIO, DUT USB and the required privileged helpers, and
disables old `amity-cec@` followers. It reboots the Pi when needed, reconnects and checks
readiness, including all documented USB identities and device permissions without
opening serial ports, and the browser, Matter and BLE dependencies.
Rerunning the command updates the installation without creating
duplicate adapters. Test scenarios still own their simulated equipment; setup
does not create permanent CEC responders or configure DUTs.

Setup also installs the pinned, checksum-verified GitHub Actions runner in the
harness account's `~/actions-runner`. Once registered, the runner carries the
`amity-bench` label, runs as a systemd service under the harness account, and
finds the installation through `AMITY_HARNESS_ROOT` in its `.env`. The runner
then updates itself. `--github-repo OWNER/REPO` overrides the repository taken
from this checkout's GitHub `origin`; `--no-github-runner` skips the runner.

After installation, setup asks on the operator's terminal for whatever
authentication information the Pi lacks, then runs the full readiness check:

- the bench Wi-Fi name and passphrase, asked once;
- for `amity-dut` and `amity-dut-4`, the initial admin password and the Matter
  setup PIN and discriminator (see [Main enrollment](#main-enrollment));
- a runner registration token from the repository's **Settings → Actions →
  Runners → New self-hosted runner** page, if the runner is not registered. A
  blank entry skips registration.

Secrets are not echoed and are confirmed by a second entry; they reach the Pi
only over SSH standard input. Setup writes each missing file atomically with
mode `0600` as the harness account and keeps existing files, so a rerun asks
only for what is still missing. Without a terminal, setup lists what is missing
and the readiness check fails as it would without `enrollment.json`.

A self-hosted runner on a public repository must not run fork pull request
workflows unreviewed: a fork could add a workflow that targets this runner,
which has passwordless `sudo` on the bench LAN. Set **Settings → Actions →
General → Fork pull request workflows** to require approval for all external
contributors.

Setup defaults to the SSH account's `~/amity/esp32` directory; `--root PATH` and
`--ssh-port PORT` select another deployment directory or SSH port. Connect every
DUT's USB data cable to the Pi before the readiness check.

For a checkout already on the Pi:

```sh
sudo python3 cec-harness/setup.py
```

Local installation exits with status `2` if a reboot is required. Reboot, then
rerun the installation command to finish setup and check readiness. Add
`--reboot` to reboot automatically; rerun installation afterward. Run from a
terminal, local installation ends with the same prompts; registering the runner
needs `--github-repo OWNER/REPO` when the Pi checkout has no GitHub `origin`.
To inspect an existing installation without deploying or changing anything:

```sh
python3 cec-harness/setup.py --check                 # on the Pi
python3 cec-harness/setup.py --host pi@new-harness.local --check
```

`--check --without-credentials` skips the credential files. On the Pi, `python3
cec-harness/setup.py --deploy ROOT` only replaces `ROOT`'s harness sources with
this checkout's, as remote deployment does; it neither installs nor checks.

The private credential files and any optional firmware update bundle must be
present on the Pi. The bench LAN must support IPv6 and multicast DNS, and the Pi must be
able to reach the DUT's HTTPS administration address. Functional execution
needs no development computer once setup and file transfer are complete.

## Main enrollment

Each invocation of `cec-harness/run` requires a **factory-reset selected main**:
`amity-dut` by default, or `amity-dut-4` for the explicit `_main4` variants.
Preparation never resets it implicitly or reuses an enrolled
main. Reachable HTTPS fails preparation. Standard Matter preflight must confirm
zero fabrics and no configured Wi-Fi before the controller supplies the bench
network credentials.

Final factory-state verification releases its own Matter commissioning fail-safe
after confirming zero fabrics and networks, leaving the board ready for the next run.

The Pi briefly presses FW RESET to reopen initial Matter setup if its
five-minute boot window expired, then commissions over BLE and verifies the
main's identity through authenticated HTTPS. This runs before firmware upgrades and scenarios.
Secondary boards continue to use **Amity devices → Add**.

The bench label `amity-dut` supplies the default administration address
`https://amity-dut.local` through `TEST-HARNESS.md`. An optional Administration
hostname column can override that default. Use `--url` when commissioning
hardware with another factory hostname.

A successful run requests the main's reset through the authenticated UI API,
then verifies over Matter BLE that no fabrics or Wi-Fi networks remain. A reset
verification failure fails the run. If preparation or a scenario fails or is
interrupted, the runner skips this final reset and retains the state reached
for debugging; ordinary scenario fixture cleanup still runs. A scenario whose
fixture cleanup fails also stops the remaining scenarios. Reset the main
explicitly before the next invocation. If final reset verification fails, inspect
its log before recovery: the reset may already have taken place.

Factory reset clears activities, equipment, Wi-Fi and pairings. It preserves
the installed firmware and factory Matter code, and restores the provisioned
hostname and initial admin password.

Pi software setup installs the Matter controller automatically. To verify just
its pinned files later, run on the Pi from the repository root:

```sh
python3 cec-harness/setup_matter.py --verify-installed
```

The Matter controller uses Linux aarch64, Python 3.13, the Pi's first powered
Bluetooth adapter (see [BLE keyboard input](#ble-keyboard-input)), and GLib, libnl and libatomic runtime libraries supplied by setup.
Supply credentials for a 2.4 GHz Wi-Fi network reachable from the Pi. The worker
uses a private mount namespace and drops root privileges before loading Matter
to isolate SDK platform storage from other controllers. Enrollment finishes
before the BLE keyboard fixture starts.

The installer verifies or downloads the exact wheels in
`matter-requirements.txt`, installs them under `.matter-python/`, and supplies
official SDK test attestation roots in `paa-root-certs/`. Its wheel cache is
`.matter-wheels/`. These directories are at the repository root.
`--verify-installed` checks the existing installation without changing files.

Setup's final prompts store the bench's factory enrollment credentials on the
Pi in `~/.config/amity-harness/enrollment.json`, with mode `0600`:

```json
{
  "wifi_ssid": "bench-network",
  "wifi_password": "replace-with-bench-password",
  "matter_pin_code": 20202021,
  "matter_discriminator": 3840
}
```

Use exactly these four fields, replacing the examples with the bench network
and main's factory values. `wifi_password` must be the network's passphrase
(8-63 printable ASCII characters). A 64-digit raw key cannot join a WPA3
network. Setup and `--check` reject a missing or invalid file. The numeric PIN
differs from the longer printed manual pairing code. The factory PIN and full discriminator can be read from
the original `amity-factory.bin` provisioning data or decoded from the Matter QR
payload in `amity-pairing.txt`; retain these private provisioning files.
`--enrollment-credentials PATH` optionally selects another private file on the Pi.

The separate `--credentials` file lives on the Pi, has mode `0600`, and
contains the main's **provisioned initial** admin password:

```json
{"admin_password": "replace-with-initial-admin-password"}
```

Setup's prompts create `test-results/credentials/amity-dut.json` and, for the
`_main4` variants, `test-results/credentials/amity-dut-4.json` and
`test-results/credentials/amity-dut-4-enrollment.json` (the same Wi-Fi with
`amity-dut-4`'s Matter values) under the repository root.

The device must have an initial admin password; automatic preparation does not
perform password onboarding. Factory reset regenerates the HTTPS certificate,
so the bench examples explicitly use `--insecure`. Secrets are excluded from
reports; the local enrollment worker receives no HTTP password
or session token.

After this one-time setup, normal test commands enroll automatically. To check
only enrollment and successful reset cleanup, run from the checkout root:

```sh
./cec-harness/run --test enrollment \
  --credentials test-results/credentials/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/enrollment.json
```

`--enrollment-timeout` defaults to 240 seconds for main preparation and,
separately, final reset verification, with a bounded worker shutdown allowance.
It is independent of `--timeout`, `--cec-timeout` and `--firmware-timeout`.
`--test enrollment` cannot be combined with `--firmware` and leaves the main
factory reset after success; it does not leave an enrolled interactive session.

After inspecting a failed run, reset through **Advanced → Factory Reset**, hold
the main's FW RESET button for at least ten seconds, or invoke its wired button
from the checkout root on the Pi:

```sh
./cec-harness/fw-reset amity-dut 10.5
```

The button command runs on the Pi and needs no DUT network connection or HTTP
credentials. Subsequent test runs reopen the initial Matter window as needed.

Private controller state lives under
`~/.local/state/amity-harness/matter/<device-id>/` on the Pi. Each enrollment uses
fresh state. `current/commissioning.log` belongs to the latest successful
enrollment; failed attempts retain their `generation-*/commissioning.log`.
Matter accessory scenarios reuse that enrolled fabric and keep one controller
and its secure session for the accessory context. Commands remain individually
bounded and are never replayed after an uncertain result. Each context keeps its
native log in `current/accessory-*/controller.log`.
Reset checks use `verification-*/commissioning.log`, with `last-verification`
pointing to the latest successful check. Inspect these logs for BLE, credentials,
attestation or network failures; they may contain secrets and must remain private.

HomeKit scenarios use the pinned `aiohomekit` client in `.harness-python`.
They require an unpaired main with no open HomeKit setup window, then open it
through the authenticated HomeKit UI API and consume its fresh pairing code.
No separate HomeKit credentials are required. Private controller diagnostics
live in `~/.local/state/amity-harness/homekit/<device-id>-*/controller.log`;
`pairing.json` in that directory is deleted after confirmed removal of the test
controller. Failed cleanup retains its private pairing material for diagnosis.

## Writing a functional test

The complete scenario is in `functional_tests/hdmi_scan.py`:

`hdmi_scan.py` owns the reusable `scanned_devices()` context. Its setup and
assertions are:

```python
from contextlib import contextmanager
from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent


@contextmanager
def scanned_devices():
    dut = DUT("amity-dut")
    tentacle = dut.tentacle(0)
    tv = TvComponent(tentacle.front, "Scan TV")
    avr = AvrComponent(tentacle.back, "Scan AVR")
    player = PlaybackComponent(avr, "Scan Player", port=1)

    with TestBed(dut, tv, avr, player):
        scan = dut.scan_hdmi()
        scan.assert_contains(tv, avr, player)
        scan.assert_contains_only(tv, avr, player)
        scan.assert_on(tv, tentacle.front)
        scan.assert_on(avr, tentacle.back)
        scan.assert_on(player, tentacle.back)
        yield dut, tv, avr, player


def test_hdmi_scan():
    with scanned_devices():
        pass
```

A functional test contains its equipment and behavior. Wiring parsing,
credentials, CLI options, resource cleanup, evidence helpers and CEC protocol
handling belong in the common framework. The TV, AVR and playback models keep
their existing `handle()` protocol behavior.

`TestBed` accepts DUTs and components in any order, and infers each component's
DUT. It supports several DUTs and configurations through the same interface.
On entry it authenticates the HTTP DUTs, checks their documented identities and
opens their component session. DUTs listed in `control_only` supply documented
physical button control without HTTP authentication or a Wi-Fi/UI prerequisite,
and do not host CEC components. `members=(secondary,)` instead permits a
headless candidate's CEC components in the shared session while keeping HTTP
access on the main alone. Both modes require the named physical DUT to belong
to that same bed. Exit attempts registered UI
resource cleanup, CEC cleanup and logout on success, assertion failure or
exception, in that order.

HTTP requests on each DUT reuse one authenticated HTTPS connection with the
configured TLS verification, including across idle periods. The framework fully
receives each response before reusing the socket, and closes it on server close,
I/O failure, logout or testbed cleanup, including failed authentication. A failed request
or redirect is reported without an automatic resend; mutations are never retried
by the transport. Existing per-request deadlines include transport-lock waiting,
connection setup and response reads. Connection events appear at DEBUG level
without credentials, bearer tokens, URLs or HTTP bodies.

`DUT.scan_hdmi()` uses the existing UI scan operations and returns a
`ScanResult`; `assert_contains()` checks the requested component identities and
fresh physical exchanges through the common discovery implementation.
Those exchanges must carry the expected OSD name, physical address and device
type in their actual wire frames; matching cached UI rows alone cannot pass.
`assert_contains_only()` additionally rejects every extra or duplicate scan
entry. `assert_on(component, endpoint)` checks the DUT-reported owner, tentacle
number and front/back side using the existing UI's qualified equipment
observations. It does not infer the reported connection from the fixture's
attachment or parse a display label. The initial scenario requires exactly
these three devices: TV on tentacle 0/front, AVR and player on tentacle 0/back.
For a distributed scan, `member.assert_connected()` must first establish the
member's inventory ID, boot, name and ready settings through the main UI.
`ScanResult.owner_boots` records the main and explicitly proven member boots;
`validate_owners()` checks the current main identity, group and ready membership
against those proofs in the same active testbed and CEC session. Each fixture
must independently provide fresh wire discovery on its own owner's GPIO.
Matching names, logical addresses or coordinator observations cannot substitute
for another owner's wire evidence. Activity boundaries retain these owner boots
and initiators, and component command assertions recheck remote-owner proof.
Each input validation pass shares one fresh main-system snapshot across its
owner checks; later input and post-wire passes fetch a new snapshot.
These checks qualify test evidence; they add no firmware availability policy.

`activity.py` extends this same scan and its assertions:

```python
from amity_harness import PowerState
from amity_harness.transitions import observe_no_standby
from functional_tests.hdmi_scan import scanned_devices


def test_activity():
    with scanned_devices() as (dut, tv, avr, player):
        components = (tv, avr, player)
        with dut.create_activity("Functional activity", display=tv, source=player, audio=avr) as activity:
            for component in components:
                component.assert_power(PowerState.STANDBY)

            started = activity.start()
            for component in components:
                component.wait_for_power(PowerState.ON, since=started)
            avr.wait_for_input(player, since=started)
            activity.assert_active()

            player.standby()
            avr.active_input = 0x1200
            with observe_no_standby(*components) as preserved:
                repaired = activity.start()
                for component in components:
                    component.wait_for_power(PowerState.ON, since=repaired)
                avr.wait_for_input(player, since=repaired)
                activity.assert_active()
                preserved.assert_preserved(since=repaired)

            stopped = activity.standby()
            for component in components:
                component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
```

`DUT.create_activity()` uses the exact scanned selections and the shipping UI's
authenticated activity editor. It retains existing activities.
Use `add_components=(player,)` to enter an unscanned fixture through the UI's
Add component operation before selecting it. The operation saves nothing; the
activity saves the equipment's name. A scanned device on the same
owner and wire proves ownership; it does not prove the new component exists.
The activity tests keep that player electrically off through scanning and
creation, then require a fresh physical OSD exchange when its responder returns.
Both the main and an added secondary must subsequently deliver fresh power,
routing, key and standby commands to the manually selected equipment.
Enumeration checks observe that adapter's physical wires; the UI's combined
busy indicator may include other adapters finishing an earlier explicit scan.
The fixture power/input setters above create a disturbance only. Repair must
deliver fresh physical power-on and routing commands; final model state alone
cannot pass. An original-frame observation rejects any Standby, power-off or
toggle command during the repair, including commands hidden by responder hooks.
The separate `test_activity_switch_input()` sub-test saves a main-owned row
with the AVR as the switch (`switch_device=avr, switch_input=4`, `source=None`),
representing a non-CEC source on that input, and a playback activity on an
added member. While the member's activity plays, editing or deleting the
active row is rejected, and the inactive row's input changes to 3 with a
reorder; member playback continues without CEC disruption or discovery.
Starting the edited row then requires `avr.wait_for_switch_input(3,
since=started)`: a fresh, directed DUT Select AV Input Function (`44:69:03`)
and the AVR's applied numeric `selected_input`. Cached state, virtual traffic
or Set Stream Path cannot satisfy it. The main's CEC player remains in
Standby. A discovered CEC source uses its physical address instead,
preserving Amity's original input selection behavior.
The activity context attempts to remove its test-owned activity on exit,
including after an assertion fails, before the component responders and HTTP
session close.
A DUT restart or conflicting user activity can prevent safe
cleanup; the run fails and reports retained test-owned identities. The client
does not silently authenticate again and continue an action across a reboot.
Shared helpers own revision checks, asynchronous operation completion and
cleanup; functional files contain no HTTP or polling boilerplate.

`assert_power()` checks current state. `wait_for_power(..., since=action)` also
requires a valid physical command received from that DUT after the action began.
Virtual messages, old traffic, dropped/rewritten commands and local power
setters cannot satisfy the command check. Power On must be explicit; merely
being awakened by input routing does not pass. `command="standby"` specifically
requires the CEC Standby opcode rather than another command that changes power.
CEC Standby leaves the component
in `PowerState.STANDBY`. `PowerState.OFF` models disconnected power and has no
CEC traffic. Private reports retain the power commands and assertion evidence.

`source_theft.py` uses `scanned_devices(extra_player=True)`: the same TV and
AVR, plus playback devices on AVR inputs 1 and 2. The second
`PlaybackComponent` explicitly selects `address_type="tuner"` to use a distinct
logical-address allocation profile while retaining playback behavior. The
Linux session uses CEC 1.4 for the three modeled components on the back bus.
The extended scan requires exactly these four components, with the TV on
tentacle 0/front and the AVR and both players on tentacle 0/back. Each player
has a saved activity using the shared TV and AVR. The test starts and verifies
the first player's activity, then calls the second player's `activate()` to
broadcast its own Active Source
announcement. `Component.activate()` returns the transmission's `TxResult`;
the scenario requires a successful physical announcement.

Amity must then send a fresh directed Standby command to the second player and
a fresh Set Stream Path restoring the first player's physical address. Standby
must finish within 250 ms of the physical Active Source transmission and the
restored route within 1 second:
`other.wait_for_standby_after(announcement, within=0.250)` checks Standby and the
resulting state, and
`avr.wait_for_input(player, since=boundary, after=announcement, within=1)` checks
route restoration against that same announcement. Amity repairs the activity as
a long press of Power does, so its power commands come before the route. Both
bounds are absolute maxima. `activity.assert_active(within=1)` then lets the
repair finish.
[Linux CEC timestamps](https://www.kernel.org/doc/html/v6.19/userspace-api/media/cec/cec-ioc-receive.html)
mark the last transmitted/received byte, so the measured interval
includes completion of the response frame. The helpers correlate the trigger
with the exact component, session and wire. Virtual traffic, failed TX results
and a late frame already in history cannot pass. Assertions and stdio logs
retain the trigger timestamp, response latency and maximum interval. A slow
authenticated owner-boot check may finish later, but cannot extend this physical
window or turn a late response into a pass. The first player must be active again;
`activity.assert_active()` verifies that its saved UI activity and DUT boot
remain unchanged. Both test-owned activities are cleaned up before the
responders close. Shared component and activity helpers perform these checks,
so the functional body contains no raw CEC commands or HTTP handling.

`add_amity.py` uses the original main and the second board from the inventory:

```python
from amity_harness import DUT, TestBed


def test_add_amity():
    main = DUT("amity-dut")
    candidate = DUT("amity-dut-2")
    with TestBed(main, candidate, control_only=(candidate,)):
        with main.add_amity(candidate) as member:
            member.assert_connected()
```

The candidate's canonical inventory name is `amity-dut-2`. Only the main uses
authenticated HTTP. The candidate needs harness button wiring;
it does not need its own HTTP credentials, Wi-Fi connection or reachable UI.
The shared helper scans through the existing UI Add flow and holds the
candidate's FW RESET for 3.5 seconds, then releases it. The GPIO assignment is
resolved from the setup/reset table parsed from `TEST-HARNESS.md`, never a
hardcoded bench pin in the framework or tests. The Pi owns the bounded hold
and releases the pin when it ends or the worker exits.

`member.assert_connected()` verifies the candidate's full inventory device ID,
assigned name, ready membership, configuration entry and device settings. It
also checks that the original main, its authority and its saved activities
remain intact. Once the peer and saved configuration are ready, the helper
polls the existing device-settings endpoint directly so unrelated TLS requests
do not outlive its two-second response cache. After a matching settings reply,
it rechecks the main boot/authority, existing saved activity/equipment/settings
records, membership, member boot and name before passing. This uses the same APIs and overall operation
deadline; it changes neither the firmware cache lifetime nor assertion criteria.

A waiting board cannot be found while any Bluetooth device is connected to it.
`test_add_amity_beside_silent_device()` holds the candidate's button itself, and
`SilentBluetoothDevice` then connects a free Pi adapter to the board through
BlueZ and writes nothing. The board must end that connection 8 to 15 seconds
after it began. The device connects again within the same window, and the button
is held once more: the connection must end within 2 seconds of the release, long
before its own limit, and the new window must be on the air, which a third
connection proves. The ordinary Add flow then adds and removes the board. The
connection's start and end are BlueZ's; the board is never asked.

`test_add_amity_after_factory_reset()` adds the board as `amity-listed` and holds
its button until it factory resets. `member.factory_reset()` waits until the main
has lost it, and `member.add_again()` then chooses it in a new search under
another name and returns the reason the main gives. The reason must name
`amity-listed` and say that Replace connects it again. The case then removes that
entry, holds the button again as Remove asks for an Amity that does not respond,
and adds the board as usual.

On exit, the helper removes only the new member that this scope
successfully identified, using the existing Remove action with reviewed
configuration/presentation and membership revisions, target boot and the exact
affected activity list. Cleanup requires acknowledgment that the candidate's
reset was scheduled and verifies its saved owner, equipment, adapter settings
and named inventory are gone; this deliberately resets the added board. A
candidate referenced by preexisting user activities is rejected before Add,
so the test cannot authorize deleting those activities.
The Add scenario itself does not factory-reset the main, run a ten-second reset before the test,
or remove a preexisting member. Failures retain/report uncertain ownership
rather than removing another device.

Opening the diagnostic serial ports also caused unintended
`USB_UART_CHIP_RESET` reboots on both boards; serial capture was stopped.
These reboots were separate from the candidate's `fw_reset` stack overflow.
The main's saved configuration and controller identity were preserved, and its
existing UI reports two current Matter fabrics after the diagnostic reboot.
The main ran 0.1.88 in those initial attempts. An admission-only pass with
those mixed versions would not qualify distributed power commands, whose
message format changed between those versions.

Subsequent debugging exercised the candidate's setup-stack fix on 0.1.89,
including a 3.5-second gesture with 3,968 bytes of minimum free task stack.
Further failures exposed missing ATT MTU negotiation on the main, rollback
before candidate DHCP completed, settings polling that missed the existing
two-second response cache, and an in-flight settings reply ahead of the removal
acknowledgment. The current 0.1.92 source addresses those paths without new
firmware APIs or extended transaction deadlines. All 240 framework unit tests
pass within the completed full host runner, and the final 0.1.92 native build
passes all 35 public-record layout checks. The original test on main 0.1.92
and candidate 0.1.91 completes Add and the exact connected-member/settings
assertions, but still fails cleanup: Remove reports reset `unconfirmed`, and
the candidate logs flash-cache stack-safety and later semaphore assertions.
Its unclaimed recovery and removal/reset acknowledgment are not qualified.
Earlier failed runs remain failures. Current private debug evidence is under
`test-results/add-amity-debug-2026-10-29/`.

Further candidate diagnosis traced those assertions to a restart shutdown hook
writing NVS from a PSRAM stack and administration mDNS removal on a headless
board with no registered responder. Candidate 0.1.93 uses the existing internal
flash-stack broker for the same restart and guards the owned mDNS service's
lifetime. Main 0.1.94 also keeps a completed Add operation complete after later
removal; the completion is recorded only after exact ready-member/name proof,
and connected-member/settings checks still require current evidence. Native
builds and the final verified full host runner pass, including all 240 framework
unit tests. Both consecutive unchanged physical tests on main 0.1.94/candidate
0.1.93 pass Add, connected/settings checks and cleanup with reset `scheduled`,
no retained member and no cleanup errors. The candidate returns to unclaimed
Ready and automatic Matter setup after both resets without panic; minimum free
setup-task stack is 3,968/3,976 bytes. Final HTTP checks preserve the same main
boot/authority, exact configuration and two Matter fabrics. Main USB is untouched.
Evidence is `add-amity-main-0.1.94.json`, `add-amity-repeat-main94-candidate93.json`,
`add-amity-main94-instrumented.json` and `add-amity-main-0.1.94-after.json` in the
debug directory. This qualifies this pair's normal-profile Add/removal path,
not CEC/AV or the strict setup-code profile. Boards 3/4 remain on 0.1.88, and
the earlier failed runs are preserved.

`consortium.py` uses `DUT("amity-dut")` as the original main and
`DUT("amity-dut-2")` as a headless member. Each has one TV on tentacle 0/front,
one AVR on tentacle 0/back, and one playback device on AVR input 1. The six
components share one `TestBed` with `members=(secondary,)`, using four isolated
CEC wires. The main's existing Add flow enrolls the second board before a
coordinator scan must find exactly all six identities on their actual owners,
tentacles and CEC sides. Only the main uses HTTP credentials.

The scenario saves one activity for each TV/AVR/player triple. It first starts
the main's activity, then the member's, with a standby cycle between them.
Each cycle starts with all six components in Standby and requires fresh
physical power-on commands for the selected three and correct initial AVR
routing. The other owner's player then sends its own physical Active Source
announcement. That owner must send a fresh physical directed CEC Standby to
the thief because it differs from the selected source. The directed Standby
and resulting state must satisfy the same Active Source-to-response 250 ms
wire-completion limit as the shared-wire test; its TV and AVR must
remain in Standby. The active three must remain On with their selected
input and player active, and the main UI must retain the same activity and boot.
The current activity is the sole source of truth, with the special standby
activity when the whole system is in standby. The activity's qualified source
determines the owner-local mismatch; global standby permits no active source.
There is no separate per-owner inactive state or flag.
The wires are isolated, so this theft does not require a new Set Stream Path
on the unaffected active owner. The main repairs the activity after every theft
all the same, so the scenario gives it 1 second to finish. This differs from the
shared-wire `source_theft.py` scenario, which requires physical route
restoration.

Returning each selected activity to standby requires fresh CEC Standby on its
three components and leaves all six in Standby. Both temporary activities are
cleaned up before the member is removed with a scheduled reset, while component
responders remain available.
Deleted activities leave free home-app slots (tombstones). Cleanup accepts only
default-metadata tombstones tied to successfully created and removed fixture
activity IDs, in never used slots or, once every slot was used, in slots that
were already free. Slots of saved activities and their user metadata stay.

`test_consortium_three_duts()` adds `amity-dut-2` and `amity-dut-3` to the
original main `amity-dut` in the same bed, with both candidates listed in
`members`. Each owner has the same TV/front and AVR plus input-1 player/back
topology. It requires exactly nine scanned identities, nine typed locations
and fresh discovery on all six isolated wires. Only the main uses HTTP.

The three-DUT case creates one activity per owner, starts each in turn, and
tests theft from both other owners while it is selected: six directed theft
checks in total. Each cycle requires fresh power-on and standby commands for
its active triple, retains its AVR route and selected activity during both
theft attempts, and leaves all nine components in Standby. All three activities
are removed before member 3 is removed/reset,
followed by member 2, with responders still running. Member 2 is verified before
the second Add and again after member 3 is removed; the distributed scan and
activity assertions retain and recheck both members' proven boots throughout.
Select it with `--test consortium_three_duts`. Host checks verify its coverage
and cleanup order; adding the case does not physically qualify three-owner
operation.

`test_consortium_four_duts()` extends the same test to `amity-dut` as the main
and `amity-dut-2`, `amity-dut-3` and `amity-dut-4` as headless members. Each
owner uses tentacle 0 with the same TV/AVR/player topology. The scan requires
exactly twelve identities and typed locations across eight isolated wires.
The four activities each run a power-on/standby cycle and receive a physical
theft attempt from every other owner, for twelve directed theft checks with
the same 250 ms deadline. Activities are cleaned up
before members are removed/reset in reverse Add order, with responders still
running. Select it with `--test consortium_four_duts`; it also runs in
`--test all`.

## DUTs and wiring

`DUT("amity-dut")` implicitly reads `TEST-HARNESS.md`.
`Wiring.from_markdown()` finds the **HDMI-CEC harness GPIO mapping** table and
builds `(DUT name, tentacle, front/back) -> Pi GPIO`. It also reads DUT identities
and the setup/reset GPIO table. Duplicate assignments, unknown DUTs, missing
paired sides and overlapping pins are rejected before hardware access.

The runner supplies a scoped `RunConfig` for credential files, DUT URLs, TLS,
wiring, timeouts and CEC transport. The credential JSON contains `admin_password`
and must be private (mode `0600`). The default HTTP origin uses the inventory's
Administration hostname, falling back to the bench label when that field is
absent or blank. Thus `DUT("amity-dut")` uses `https://amity-dut.local`. Use `--url` or per-DUT
`--dut-url DUT=URL` to override it. TLS verification is enabled by default:
supply `--cafile` for a trusted bench CA or explicitly choose `--insecure` for
its self-signed certificate.
Use `--credentials PATH` for the run's default credentials, or repeat
`--dut-credentials DUT=PATH` for individual DUTs. `--wiring PATH` selects a
wiring document. These settings stay outside the functional test body.
Passwords and session tokens are never included in test reports.

Call `dut.press_fw_reset(3.5)` to request a physical 3.5-second hold; the
firmware interprets the gesture. FW RESET is active low. A hold drives only
its documented Pi GPIO low and releases the pin to input with pulls disabled
in `finally`, including on
interruption. A three-to-below-ten-second hold has the existing Add gesture
meaning; ten seconds has the existing factory-reset meaning. The runner enrolls
the already factory-reset main before the HDMI scan scenario. The scenario
itself does not rename the DUT or change saved activities.

For a standalone button hold on the Pi, run from the checkout root:

```sh
./cec-harness/fw-reset amity-dut-2 3.5
```

Add the harness directory to your shell's `PATH` to use `fw-reset` directly:

```sh
export PATH="$PWD/cec-harness:$PATH"
fw-reset amity-dut-2 3.5
```

The command uses `DUT.press_fw_reset()` and the same wiring lookup and GPIO
release handling as the functional tests. It needs `pinctrl` but no DUT HTTP
credentials. It retains the framework's duration limits: positive, finite holds
up to 60 seconds, excluding holds longer than 8 and shorter than 10 seconds.
An explicit hold of 10 seconds or more retains the factory-reset gesture.

## Components and topology

Each `Component` attaches to a tentacle endpoint or another component's HDMI
input. `dut.tentacle(0).front` connects the TV; `.back` connects the AVR. A
playback component attached to the AVR inherits its DUT, tentacle, CEC side and
GPIO. The attachment determines those values, so a child cannot independently
select a different wire. Each component has a logical and physical `CecAddress`,
a name, a device type, and `PowerState.ON`,
`PowerState.STANDBY` or `PowerState.OFF`. Standby remains CEC responsive; Off
removes the logical address and suppresses CEC TX/RX, including ACKs. Power can
be changed explicitly with `set_power()`. Linux claims an adapter's addresses
only as one set, so a change between Off and a powered state clears and
reclaims every address on that wire. During the reclaim the siblings NACK and
the adapter receives nothing, and the kernel and the session re-announce every
sibling. Negative observations spanning such a change cannot cover that
interval.

`TvComponent`, `AvrComponent` and `PlaybackComponent` provide role-specific
identity, discovery, power and control handling. They are configurable test
models, not implementations of every feature in the HDMI-CEC specification.
Components can transmit frames, process received frames, and use before/after
TX/RX hooks to observe, change or drop component messages for fault injection.
Hooks run synchronously during message delivery, including in the session
worker; keep them short and nonblocking. A hook or RX handler may transmit a
nested reply. Delivery is limited to 32 nested levels to reject echo loops,
without adding a message queue or delay. Driver-level ACKs and logical-address
claim traffic are outside these message hooks.

```python
from amity_harness import (
    DUT, AvrComponent, CecSession, PlaybackComponent, TvComponent, assign_addresses,
)

dut = DUT("amity-dut")
tentacle = dut.tentacle(0, tv_input=1)
tv = TvComponent(tentacle.front, "Scan TV")
avr = AvrComponent(tentacle.back, "Scan AVR")
player = PlaybackComponent(avr, "Scan Player", port=1)
components = [tv, avr, player]
assign_addresses(components)
# TV: 0 / 0.0.0.0; AVR: 5 / 1.0.0.0; player: 4 / 1.1.0.0.
with CecSession(components) as session:
    # Component RX/TX handling runs while DUT HTTP operations execute.
    session.assert_healthy()
    result = player.send(avr.address.logical, 0x44, [0x41])  # Volume Up
    assert result.transport == "virtual"  # No GPIO TX for this exchange.
    player.send(avr.address.logical, 0x45)  # Release
```

The HDMI attachment chain is:

```text
TV input 1 -- front [Amity tentacle 0] back -- AVR input 1 -- Playback
```

The tentacle is inline and adds no HDMI physical-address level. `tv_input=1`
selects the TV input containing this chain: the TV is `0.0.0.0`, the directly
attached AVR is `1.0.0.0`, and its input-1 player is `1.1.0.0`. Choosing
`tv_input=3` instead gives the AVR `3.0.0.0` and player `3.1.0.0`.
The TV and AVR attach to opposite DUT endpoints; the AVR has no direct TV
component parent. Component children inherit their parent's isolated CEC bus.
The inline HDMI path keeps the two front/back CEC wires isolated.

Address assignment follows these attachments and input ports for physical
addresses and component type for logical addresses. Logical addresses are
independent on each isolated CEC wire. Explicit addresses are accepted and
validated; a standalone back component can supply its base physical address
when a front TV is outside the modeled fixture. Optional
`reserved={gpio: {logical_addresses}}` avoids known existing occupants. Cycles,
duplicate addresses, invalid parent ports and excessive depth fail before I/O.

A `CecSession` treats each isolated GPIO as a separate virtual CEC bus.
Components on the same GPIO can exchange directed messages and replies without
sending those messages through the Linux adapter. A powered target returns a
successful virtual ACK (`status=1`); an Off target returns a virtual NACK
(`status=4`) and receives no frame or RX hooks. A component does not ACK its own
directed messages or polls. Polls report powered presence without calling an
RX handler. Virtual TX and RX use the same monitoring/fault hooks as other
component messages.

Broadcasts reach the powered sibling components on that virtual bus and are
also transmitted once on its physical wire for the DUT. Virtual delivery and
wire transmission are independent: a wire failure does not undo the virtual
delivery. The sender receives the actual wire result, and its `after_tx` hook
runs once. Different GPIOs remain isolated, including front/back sides,
adapters and DUTs; topology parent links assign physical addresses and do not
bridge their CEC buses.

TX/RX records label their transport as `virtual` or `wire`. Virtual records have
`wire_timestamp_ns=0` and never count as evidence of DUT wire traffic. The
session's virtual ACK represents component-model delivery, not an electrical
ACK from the Linux adapter. RX records preserve the original transport frame
and timestamp when a fault hook changes handling; `handled_frame` and
`handled_timestamp_ns` describe the modified frame separately.

The Linux backend finds `cec-gpio` adapters by stable `cec@<GPIO>` identity,
never `/dev/cecN` numbering. Components on a wire share one adapter and a worker.
It checks logical-address capacity, claims exactly the requested addresses,
uses passthrough mode for replies to the DUT and clears dynamic addresses when
the session closes. Linux chooses logical addresses by allocation type; unsupported
claims or collisions fail explicitly. Linux's restriction on electrical TX
between addresses claimed by one adapter applies only to the physical backend;
the session routes component-to-component messages on the virtual bus. No fixed
follower processes are needed. The bench's GPIO adapters support four logical
addresses. Compatible fixtures keep CEC 2.0; larger or differently paired
fixtures explicitly use CEC 1.4. Components advertise that selected version and
omit CEC 2.0 feature reports in 1.4 mode.

`PlaybackComponent(..., address_type="tuner")` selects the tuner address pool
while retaining playback identity and behavior. The default is `"playback"`;
`"recording"` is also available for compatible topologies. Linux rejects
duplicate allocation types and the recording-plus-playback combination even
in CEC 1.4. The source-theft test therefore uses AVR address 5, the selected
player at playback address 4, and the second player at tuner address 3 on the
same back wire, with distinct physical addresses `1.1.0.0` and `1.2.0.0`.
Claim failures remain explicit; the backend does not retry using another type.

## Main reboot during playback

`functional_tests/main_reboot.py` adds `amity-dut-2` to the original main
`amity-dut`. The TV connects to the main's tentacle 0/front; the AVR's output
reaches that tentacle's back without CEC. AVR inputs 2 and 3 attach to the
member's tentacles 0 and 1, selected as `1.2.0.0` and `1.3.0.0` through the
adapter settings, with a game console and a movie player behind them. The
member controls the AVR and both sources; the TV is the main's only activity
equipment. Every other wired adapter, on the member and on the main, holds a
TV and a player that no activity uses.

The movie activity must deliver fresh power and routing, and its player's own
Active Source must cause no Standby. `MainReboot` then resets only the main
over USB. The main must return on a new boot with nothing current, the same
roster and member boot, and unchanged configuration, activities and adapter
settings. From the reset until three seconds after those checks, original
frames on every member wire must contain nothing from the member, and the
booting main must not command its equipment on any of its adapters. Every
device keeps its power and input.
Only then does a fresh scan move the fixture's main boot proofs.

With nothing current, a source announcing itself on each member adapter,
including the movie's player, must receive Standby broadcast on both wires of
that adapter, and then nothing else from any Amity for three seconds. The new
boot's first selection, the game activity, starts from no activity: it powers
on and routes all of its equipment and sends nothing to the movie player's
adapter. Selecting the movie again must complete the console's Standby before
the player's power-on and routing, with no power command to the shared AVR or
TV. Select `--test activity_main_reboot`; it also runs in `--test all`.

## Finding the main again

A member remembers its main's address and must search for the main with
multicast DNS when that address stops answering. `functional_tests/main_absence.py`
adds `amity-dut-2`, which controls all of the equipment, restarts it once as a
member and requires a complete activity. `MainAbsence` then restarts the main
over USB every few seconds, so that it never joins Wi-Fi, until the running
member searches for it. The main then returns at the address the member saved;
the member must reconnect and the same activity must work again. Without a
search, the failure blames the member only if the Pi heard that member's
broadcasts and the returned main's multicast DNS.

`lan_watch.py` hears the boards by their documented MAC addresses. It runs with
`.harness-python/bin/python-hci`, the `CAP_NET_RAW` interpreter of the
[BLE link drops](#ble-keyboard-input), and exits with the harness.

## Several HomeKit devices

The phones, tablets and home hubs of a home share one pairing, and each keeps
its own connection. `functional_tests/homekit_devices.py` pairs once and
connects two devices, then eight. Each device switches the activity and presses
a key, judged on the CEC wires, and every other device must be told of each
change on the connection it already has. Idle connections that never prove a
pairing must disconnect none of them, nor keep out a device that left and came
back. Removing Amity on one device must close every connection, after which it
can be paired again.

`HomeKitHome` opens all connections from the Pi to the main alone, one after
another, and closes them on exit. aiohomekit would reconnect by itself and hide
a lost connection, so `homekit_devices.py` keeps each connection as opened and
records its loss. The report's `homekit_home` observations hold every
connection's history and the reason of a failure.

## Dual-display activity scenario

`functional_tests/dual_display.py` uses `amity-dut` as the original main and
adds `amity-dut-2` as a headless member through the existing Add flow. Only the
main needs HTTP credentials. The TV connects to member tentacle 1/front; the
AVR's CEC-capable output connects to 1/back, with the player on AVR input 1.
The projector is a CEC display on 2/front. The AVR's second output connects to
2/back without CEC support, so that wire has no component responder. The AVR
and player appear once, on 1/back; the two back wires are never bridged.

The scan requires exactly those four identities and their typed owner,
tentacle and side locations. Two saved activities share the AVR and player
while selecting either the TV or projector. Starts from Standby require fresh
physical power-on commands and AVR routing. The first cycle starts the TV
activity, changes directly to the projector activity, then enters Standby.
The second starts the projector activity, changes directly to the TV activity,
then enters Standby. Each direct change requires a fresh power-on command to
the selected display and fresh CEC Standby to the previous display, while the
AVR and player remain On.
The handoff observation starts before activity submission, rejects any physical
power command to the shared AVR/player, and requires the previous display's
Standby completion before the selected display's power-on completion, followed
by the AVR's Set Stream Path completion. It drains every involved receiver
through the assertion boundary so queued evidence or a transient Standby
cannot hide behind a later On state. Original wire frames remain visible even
if component hooks drop or rewrite their handling. Cross-wire comparisons use
the Pi's monotonic clock. Linux timestamps describe complete frames;
these checks establish completion order, not first-edge timing or proof that
frames on isolated wires never overlap.
Every selected activity and its route are verified. Here, an unused display
being "off" means CEC Standby; electrically unpowered `PowerState.OFF` would
remove its CEC responder.

Both activities are cleaned up before the newly
added member is removed with acknowledged scheduled reset, while responders
remain available. `test_dual_display_local` runs the same checks with the
equipment on the main's own tentacles 1 and 2 and no member. Select
`--test dual_display` for both; they also run in `--test all`.

## Two adapters on one CEC wire

All HDMI ports of a real TV or receiver share one CEC wire, so two adapters
plugged into it hear each other. On the bench each has its own wire.
`amity_harness/shared_wire.py` joins two such wires at frame level:

- `TvAttachment`, `AvrAttachment`, `PlaybackAttachment` and `SwitchAttachment`
  give the equipment one state behind both DUT pins.
- An `AdapterStandIn` on each pin holds the other adapter's logical address and
  sends only what that adapter really sent, unchanged. Requests to it are
  answered by the real adapter. Relayed records carry `relayed: true`.

On a real wire the two adapters hold different logical addresses. They claim
them once, so `SharedWires.reserve()` must hold the first adapter's address
before the second one claims: before a member is added, or while the main
restarts (`restart_main`, which restarts it again at cleanup). `join()` polls
both adapters and fails unless their addresses differ.

A relayed frame completes about one frame time after its original. A test that
depends on what one adapter does before it hears the other must allow for that,
for example with ordinary equipment traffic placed by `theater.OnCommand`.

`theater.TheaterWatch` judges one user action by every DUT command on all wires
of the theater, so a Standby which a later power-on repaired still fails.

`test_shared_wire` needs only the main; `test_shared_wire_consortium` adds
`amity-dut-2`. Select `--test shared_wire` for both; they also run in
`--test all`.

`test_shared_wire_theft` and `test_shared_wire_theft_consortium` (`--test
shared_wire_theft`) use the same theater and a paired BLE remote. A player on
the receiver takes over from a source behind the receiver's other adapter: it
is turned off, the receiver returns to the current source and a held button
still reaches that source. A second theft is repaired like the first, and then
no command follows (`TheaterWatch.violations(..., quiet=True)`). The current
source's own announcement, heard by both adapters, an announcement by the
receiver itself and the TV's own menu are not thefts.

`test_shared_wire_theft_behind_switch`, in the same group, puts a CEC switch
(`SwitchComponent`) between the receiver and the second Amity's adapter. That
Amity cannot tell what the receiver shows, and the one that hears the theft does
not have the source, so the receiver returns to it only if the activity is
repaired on both.

`test_shared_wire_quick_choice` uses the two-Amity theater. The second choice,
another activity or Off, follows the first at once or after 300 or 600 ms, from
Off and from a running activity (`Activity.start_instead()`,
`standby_instead()`). From Off, the players do not announce themselves when
their input is requested (`PlaybackComponent.answers_requests`), so no
announcement gives a late request of the first choice away. The second choice
goes through the web page's endpoint, because a remote's buttons are discarded
while an activity starts. Like the page, it needs one status read first, so "at
once" is about 200 ms on the bench; the `activity.replaced` event records the
actual spacing. With `replaced`, `TheaterWatch` accepts what the first choice
already sent and judges its equipment and the inputs by where they end.

## Source theft before the AVR

The isolated-source case in `functional_tests/source_theft.py` adds
`amity-dut-2` to the original main `amity-dut`. Its TV attaches to tentacle
1/front, the AVR output to 1/back,
and the ordinary media player to AVR input 1. AVR input 2 attaches to tentacle
2/front, with the thief on 2/back. `AvrAttachment` represents the same AVR at
the second endpoint: power, audio and input state are shared, while received
frames and physical evidence stay separate. It does not forward frames between
harness GPIOs. The scan requires five qualified observations for the four
physical devices, including the AVR on both connected endpoints.

Without EDID, `member.front_physical_address(2, "1.2.0.0")` uses the existing
authenticated UI Save operation to set the default for AVR input 2 without
reboot. It reviews the member boot, settings revision, configured adapter and
latest stored scanned address, then proves the same boot, exact saved defaults
and correct selected address before scanning. Saving selects that scanned
address when present, otherwise the new default. Ordinary scans can update or
clear the observation without changing selection until the next default edit.
After activities close the helper restores the prior saved default through the
same API and verifies selection against the latest stored scan result on the
unchanged boot before member removal. Settings preserve scan proofs and device
caches and do not themselves enumerate.

The media-player activity requires fresh power and AVR routing commands. Three
physical Active Source attempts from the isolated thief must each receive
directed Standby within 250 ms of that exact transmission. An observation
started before each attempt checks both AVR-side wires for leaked source or
routing announcements throughout the independent CEC timeout. It checks original
physical RX before component hooks, so later route recovery cannot hide a leak.
The media player, route and selected activity must remain unchanged. The other
activity must power the thief and select AVR input 2 through a fresh physical
Active Source on tentacle 2/front. This positive control prevents a disconnected
observation path from passing the suppression test. Both activities must also
return their selected devices to Standby through fresh commands.

`test_source_theft_isolated_local` runs the same checks with the equipment on
the main's own tentacles 2 and 3 and no member, using
`main.front_physical_address(3, "1.2.0.0")` for AVR input 2.

Select `--test source_theft_isolated` for both; they also run in `--test all`. Functional
scenarios contain equipment and behavior only; the shared framework owns the
settings, same-boot address proof, protocol monitoring and cleanup.

The `split_theater` cases put one Amity between the source and AVR input 2,
and another between that AVR's output and the TV. `AvrAttachment` shares the
AVR's physical state while preserving separate wire evidence. Both main/member
role assignments run. After saving the activity, the fixture source withholds
its OSD name through an explicit scan and the real 120-second lookup cooldown.
The original activity start must power and select the TV and power the AVR on
the display-side Amity while the source-side lookup remains pending. The test
compares no command order across Amities. Releasing the source name completes
that same start. The lookup must enumerate only the source owner's back side,
exactly once; the other three CEC sides receive no enumeration. Source
routing, key receivers and Standby are then verified.
Source cleanup explicitly scans after disconnecting its responder before the
ordinary adapter setting is restored.

Cleanup finishes activity rows before restoring settings and removing members.
An unused activity can defer behind another unchanged activity from the same
bed. Edited rows and user activities remain protected. Explicit HTTP 409 removal
rejections receive fresh reviews and request IDs; unknown outcomes are
reconciled with their original operation ID. A verified inventory deletion
permits independent fixture cleanup to continue, while a missing reset
acknowledgment still fails the original cleanup.

Failed CEC transmissions now record the GPIO, complete frame, terminal result,
actual attempt count and whether transmission began. These diagnostics preserve
the original attempt budgets and distinguish wire failures from cancellation
or expiry; they do not retry failed work.

The earlier three-owner deadline failure had no directed Standby, including a
late one, in the remaining wire capture. The retained firmware log did not cover
that event, so it cannot establish whether the announcement was received or a
response transmission failed. Preserve the failed report; a later passing run
does not explain that original failure or relax the 250 ms deadline.

## Qualified equipment and missing-source recovery

`functional_tests/qualified_names.py` gives TV/AVR/player triples on `amity-dut`
and a newly added `amity-dut-2` identical OSD names, logical addresses and
physical addresses. The scan must still report six exact owner/adapter/side
identities. Each owner's activity must deliver fresh physical power, routing,
volume and navigation commands to that owner's equipment. Original-frame
observations reject unintended power, routing or key commands on the other
owner's wires, including transient commands hidden by hooks, through each
activity's Standby. Fixture configuration closes before member removal.
Select `--test qualified_names`.

The activity group's `test_activity_same_osd_locations` applies the same checks
to four identical triples on adapters 0 and 1 of both `amity-dut` and
`amity-dut-2`. Matching adapter numbers across owners and matching owners across
adapters independently exercise both parts of device location. Each activity
must control only its selected triple; observations cover all three inactive
triples.

`functional_tests/missing_equipment.py` saves a local activity with a CEC source
and explicit AVR input fallback. It electrically removes the source responder,
then explicitly scans to establish its absence. Starts of the unchanged saved
activity must retain its source selector and send fresh numeric switch-input
commands. Repeated misses during the real 120-second cooldown must not scan;
expiry alone must not launch deferred enumeration. A subsequent real miss
must scan only the source's back side, exactly once, preserve the front cache,
and complete that original operation's fallback.

Restoring the responder must yield a fresh physical announcement and targeted
identity exchange plus the correct UI observation without another full scan.
The unchanged activity must then power and route the returned source and send
a fresh key press/release to it. Select `--test missing_equipment`; this case
deliberately waits for the real cooldown and therefore adds over two minutes
to `--test all`. The operation and ordinary CEC assertion budgets remain
independent of that elapsed wait.

Reclaiming a Linux CEC address can reannounce other active peers on the same
wire. Their fresh, directed identity queries are passive discovery, not bus
enumeration. The lookup observer correlates each such query to that exact
peer's successful original physical PA announcement on the same wire, within
the CEC evidence budget. It still requires the original boot, unchanged scan
generation and no scan in progress; unannounced witness queries fail. Reports
retain both accepted correlations and rejected query evidence.

## Removal with referenced equipment

`functional_tests/removal_cascade.py` scans TV/AVR/player triples on the main
and a newly added member. Four saved activities independently select member
equipment as source, display, audio or switch, while a local activity keeps
only main equipment. The test reviews Remove, creates another unrelated local
activity, and requires the old confirmation to be rejected without deleting
configuration or changing membership. A fresh review must identify the exact
four affected activities before removal is confirmed.

Confirmation must delete those activities, their ordering references, the
member's owner record, name and adapter settings, and acknowledge
its scheduled reset. Unrelated records and slot metadata remain unchanged;
affected activity slots retain only ordinary default tombstones. The surviving
local activity then proves fresh physical power, routing and standby commands.
Dependent activity contexts close only after the cascade has been verified,
so ordinary fixture cleanup cannot conceal a missing firmware cascade. Select
`--test removal_cascade` for this case.

## Replacing an Amity

`--test amity_replacement` adds a replacement member and replaces the old one
the way the Replace dialog does: the mapping is planned from the equipment that
activities use and the replacement's observed equipment, must equal the
fixture's moves to a different adapter, and is submitted only through the apply
operation. It retains the activities, their order and home-selector
assignments, and changes only the location of their equipment. The saved
activities must operate before and after replacement, with fresh physical CEC
power, routing, key and standby evidence from the selected equipment. No
activity is recreated to make the replacement work.

`--test amity_replacement_same_equipment` replaces `amity-dut-2` with
`amity-dut-4` after four activities saved the same-named TV and AVR on two
adapters of the old board and on the new one, and the player on the two old
adapters. Replace must be accepted and leave one location for each piece of
equipment. The activities then
control the TV, AVR and player at the new connection, and an activity that used
the new board before is unchanged.

`--test amity_replacement_same_amity` factory resets `amity-dut-2` while an
activity uses its equipment. `member.replace_with_itself()` then chooses that board
in the search that Replace opens for it. The main must recognize it, keep its
name and saved configuration, and control the same equipment again. The main's own
equipment works in the meantime.

## Default physical address changes

`--test default_physical_address` runs four cases on adapter 0 of `amity-dut`
and an added `amity-dut-2`. A front TV alone establishes no scannable back
address; adding a back AVR and its player establishes the detected address
`1.0.0.0`. After an explicit scan, each case changes the default from
`1.0.0.0` to `2.0.0.0` and back. The selected address must follow the default
when no address was detected, and retain the scanned address even when it
equals the old default. Each save checks the three UI address values, unchanged
owner boots and fresh physical Report Physical Address replies. A changed
selection also requires the automatic identity announcement before the test's
query. Discovery checks cover the tested adapter's wires; the UI's combined
scan indicator also includes other adapters. Cleanup restores the original
default before removing the added member.

## BLE keyboard input

`--test ble_keyboard` first pairs one continuously advertised keyboard twice on
the same main boot; each pairing verifies a physical CEC key action and is then
unpaired. The group then tests input on the main and `amity-dut-2`. The Pi
advertises a BLE HID keyboard; pairing and unpairing use the shipping remote
settings operations. Like the UI's Pair remote, pairing names no remote: the
main bonds the first nearby supported remote it finds, so the Pi keyboard must
be the only unpaired connectable BLE HID device advertising near the main. A bond with
another remote fails the run and is left in place. Every remote the main lists
must be one of the test's own keyboards. The fixture refuses to replace an existing bond and removes only its own
new bond during cleanup. A Pair that the main ends without a bond raises
`PairingFailed` with the main's `last_error`; `KeyboardConflict` means the
pairing changed or a remote would have to be replaced.

Each keyboard needs its own Pi Bluetooth adapter, whose public address
identifies it to the main. Kernel hci numbers follow probe order, so a USB
adapter can take `hci0`. The harness therefore orders adapters by hardware: the
built-in controller first, then USB adapters by port. A keyboard takes the first
adapter no other keyboard holds, and Matter enrollment uses the first. The
second keyboard needs a USB adapter. Setup readiness requires every adapter to
be powered and to support BLE GATT and advertising.

The two-remote case pairs a keyboard on each adapter, the second while the
first stays paired. With both slots taken, the main must refuse another Pair
and keep both remotes connected. On a TV, AVR and source activity, taps from
each remote must reach the source. Volume Up held on one remote must keep
repeating while the other presses and releases Right, in both directions. Right
held on both remotes is one key: the first remote's release must not end it,
and the second's must produce the single final release. Unpairing one remote
must leave the other working, and the unpaired one must then pair again while
the other stays connected. The second remote's activity shortcut then switches to a
source-only activity through the existing fallback transition check. Its
reselection from the first remote, while the second holds Down, must end Down
before setup. After setup, with the first remote all up, its Left tap must be
discarded because Down is still held. Down is never released, so fresh input
waits for the one-second fallback, and Down must not replay. After the original
activity restarts, one remote holds Volume Up and the other holds Right.
Disconnecting the first must end only Volume Up; Right must keep repeating
until the second remote releases it.

`--test held_button` pairs one keyboard, a Matter and a HomeKit controller on a
TV, AVR and source activity, on the main and then on `amity-dut-2`. While the
keyboard holds Volume Up, each home app steps the volume up once; while it holds
Right, each sends one Right (`assert_hold_outlasts_presses()`). For a CEC budget
after each home app press the recipient must get no release, and then another
repeat of the held key. The button-up must cause the single release. Without a
held button, the same commands must each be one press and one release.

`--test keyboard_layouts` pairs a keyboard with another report map, chosen by
`main.pair_ble_keyboard(layout=...)`, for an AVR and source activity without a
display. Select, a held Right and Volume Up must reach their recipients. With
`page_last`, the map gives every usage before the usage page it belongs to; the
reports themselves are the ordinary ones. With `pointer`, a report with mouse
buttons and movement is beside the keys. `keyboard.move_pointer(200)` moves it for
eight seconds. The line of the last Select press must then still be in the log
that the UI downloads, and the keys must still work.

`main.pair_ble_keyboard(battery_level=N)` also serves a Battery Service at N
percent; `keyboard.set_battery(N)` changes it and notifies the main. Without a
level the keyboard has no Battery Service. The battery case pairs HomeKit and
Matter controllers, then runs three rounds of adding and removing two remotes,
with a tap from each remote after every pairing. HomeKit and Matter must publish
only the earliest paired remote's last reported battery: level, low or
charge-level warning, and an unknown charging state, or a full battery while the
earliest remote has reported no level. Adding the second remote, and changing
its level once the main lists it, must leave the first remote's battery
published for three seconds. Unpairing the earliest remote must publish the
other's, which stays published when the first pairs again after it. Each round
ends with the first remote disconnecting while still paired, as a sleeping
remote does: the main must list it as disconnected and both must keep its last
level for three seconds. With no remote paired, both publish a full battery
that is not charging. Each wait first requires the main's remote list to show
the expected earliest remote, connection and level, and allows the main's
25-second battery poll.

`--test stopped_search` needs a main that has no time for a search when Pair and
Stop are pressed. `with keyboard.wake_slowly():` wakes a sleeping keyboard but
holds back the answer when the main reads its battery level; until then the main
does no other work for its remotes. The body has at most eight seconds, less than
the ten after which the main gives up. A main that never reads the level, or
stops waiting before the body ends, fails the case as inconclusive.
`keyboard.start_and_stop_search()` presses Pair and Stop, and
`keyboard.assert_no_search()` requires that the main shows no search for five
seconds.

The two input cases scan a TV, AVR and two sources, then save both activities before
sending input. The local case first sends one ten-key HID report: seven
navigation keys, Mute and both volume keys. A report carries at most ten keys,
so the 16-slot CEC FIFO admits every press: the first ten physical frames must
be those presses in report order, and fresh main-owner logs must show no FIFO
drop. The firmware host tests cover full-FIFO drops and their logs. Two
navigation holds are then released while the other eight, including both volume
keys, stay held. Pressing Down again must reach the wire, and neither released
hold may restart after it, apart from a Down repeat admitted before Down's up.
Both volume streams must still be running at the final all-up: each must
transmit a press after the window for that repeat and before the AVR's final
release. The first eight presses get the ordinary CEC budget. Volume Up and
Down add two presses to the prefix and two repeating streams ahead of the fresh
Down, its repeat and both final releases, so the tenth press and those waits get
two press periods more, measured in the prefix. Already admitted presses may
finish before each recipient's final release, and no old press or release may
follow it. Fresh Select and Mute must then work.
Both cases check a fresh Select press/release, independent volume and
navigation holds, and two navigation buttons sharing one recipient. Real CEC
NACKs on the first press and on a later repeat must stop the affected stream;
restoring the recipient while the physical button is still held must not replay
it. BLE activity shortcuts then select a source-only activity and reselect it
while buttons are held. Its final setup action is routing;
fresh wire commands and resulting activity state prove cancellation and input
gating through both all-buttons-up and the one-second fallback. The source
change cancels both the old source's navigation hold and the old AVR's volume
hold through fallback; reselection tests all-buttons-up without an audio role.
The source-only activity keeps the all-buttons-up check short enough to prove
acceptance with a fresh physical CEC press before the fallback deadline.
Ordered initialization and UI readiness share the activity's operation deadline
from selection. Old-hold cancellation and individual key responses retain the
ordinary CEC deadline; the one-second input-gate proof is unchanged.
Activity-transition assertions use UI state and physical CEC traffic.
The fixture stops that activity and restarts the original TV/AVR/source activity
with fresh power and routing evidence. Disconnecting BLE during a held Volume
Up must then end the remaining AVR stream. Generic HID exercises the keyboard
input path; Siri touch gestures and Power macros remain separate.

The early link-loss case pairs the keyboard, starts a source-only activity, then
ends the link and each of the main's next three reconnections as soon as the
Pi's controller reports them. The main's Bluetooth host reports a link only
after exchanging features and version with the peer, so these links end before
the main sees them. The main must reconnect by itself, without another pairing,
and a fresh tap must reach the source. A main that stops reconnecting fails
whatever the drops' timing. A pass also needs at least one drop sent within
20 ms of its connection and none after the main started encryption; otherwise
the case fails as a fixture fault, since it would not prove that a link ended
before the main reported it. A raw HCI
helper sends the drops, run by `.harness-python/bin/python-hci`: a copy of the
runtime interpreter that setup grants only `CAP_NET_RAW`. Readiness checks that
the copy matches the runtime and holds exactly that capability.

Failed-press and all-buttons-up checks require `CEC_CAP_MONITOR_PIN`. The
independent monitor decodes the actual header, end-of-message and acknowledgement bits, including
NACKed headers omitted by ordinary CEC receive. The monitor starts before a hold;
a repeat already in flight at withdrawal can
NACK its opcode or operand, and those partial frames count as attempts too.
For main-owned equipment, fresh authenticated firmware logs must report exactly
one failed key-press attempt,
with release attempts counted separately; their sum must equal the physical
NACK count. This corroborates transmission policy without labeling partial
headers as opcodes. Member logs are unavailable through the shipping UI, so
member cases retain the physical combined-attempt bound. Deterministic
opcode-specific fault injection is unavailable with the current bench kernel.
All-buttons-up uses the observed
start edge; ordinary CEC receive timestamps describe the last byte. Each
failed-press observation window ends with an observed Get CEC Version request from another fixture
address to the DUT, confirming capture through that window. If monitor mode needs
`CAP_NET_ADMIN`, a short `sudo -n` helper opens only the selected CEC monitor
descriptor, drops privileges, passes it to the worker and exits. The ordinary
CEC responder remains unprivileged.

Pi software setup installs BlueZ and the distribution's `python3-dbus-next`,
which the managed runtime shares for the local BLE fixture.
The worker releases buttons, unregisters its services and advertisement, restores
the Pi's pairing setting and removes its new peer bond on exit. It does not
restart Bluetooth or remove preexisting Pi bonds.

## A remote that lost its pairing

A paired remote can come back without its key: it was paired elsewhere, lost its
memory, or another device imitates its address. `--test lost_remote` requires the
main to refuse it. `RemoteWithoutKey(keyboard, scan)` takes the key of a sleeping
keyboard and puts the keyboard back on the air, where it presses one button over
and over. BlueZ removes the bond for good, or, with `imitated=True`, a root helper
only withholds the key from the Pi's kernel and gives it back afterwards, so the
same address first belongs to an imitator and then to the real remote again.

For at least 15 seconds after the main first asks for the key, no press may
reach the source and the main may send no CEC command at all. A raw HCI listener
records each of the main's links, some of which end too quickly for BlueZ's own
state. It must show that the main asked for the saved key, or nothing is proved,
and that it neither started another pairing nor encrypted the link. The admin
page, opened in Chromium, must say which remote lost its pairing, and no other.

- A single remote first sleeps, wakes and works with its key: the control. It
  then forgets its pairing and is refused. Unpair and Pair must make it work again,
  including after another sleep.
- An imitator of the sleeping remote is refused. The remote itself must then
  reconnect with its own key, without another pairing. BlueZ still considers this
  keyboard paired and asks for security before the main does, the other order of
  that exchange; a pass needs at least one such link. BlueZ also declines a second
  pairing here, so a main that starts one fails on the air, not by a key press.
- With two remotes, each in turn forgets its pairing. The other must keep working,
  and reconnect after a sleep, while the main refuses the first.

A failure names the refused remote as the cause even when its presses spoil
another check first. The case of a main that lost its own copy of the key is not
covered: nothing in the admin page causes it.

## Matter pairing with sleeping remotes

A paired remote spends most of its time asleep: disconnected and not
advertising, while the main waits for it. `keyboard.sleep()` does the same and
returns once the main lists the remote as waiting; `keyboard.wake()` advertises
again and requires the main to reconnect without another pairing.
`--test matter_pairing` presses the admin page's Start pairing, Stop pairing,
Remove and Restart, and judges the result on the air. A second Pi Bluetooth
adapter must hear the main's own setup advertisement, recognized by its
discriminator, after Start pairing, and no longer after Stop pairing. After
every wake, a tap must reach the source as a fresh CEC press and release.

- With one remote, pairing first opens and closes while the remote is awake: the
  control. It must then open and close while the remote sleeps. Pairing opens
  once more during sleep, and a second Matter controller joins over Bluetooth
  through that window, which ends it. The test then removes that controller.
- With two remotes, pairing must open while one sleeps and the other is in use,
  and the awake remote must keep working while pairing is open.
- A remote is unpaired while pairing is open. The main must no longer list it
  and must report no error, and pairing must stay on the air until Stop
  pairing. The remote must then pair again and control the source. It is
  unpaired once more beside open pairing, and the main restarts before pairing
  has ended: the remote must not come back, and pairing it again must work.
- While the remote sleeps, `SilentMatterDevice` connects the second adapter to the
  main's open setup through BlueZ and writes nothing. The main must keep the
  connection for 12 seconds, because it could be a slow phone. The device ignores
  Stop pairing, but the remote must then reconnect within 30 seconds and control
  the source.
- With the last Matter pairing removed and no remote paired, a restarted main
  must open setup by itself within 30 seconds: the control. With a paired
  remote it must not, so that the remote works straight after a restart. The
  remote is asleep during one restart and awake during the next. Each time it
  must reconnect and control the source, and the observer must hear no setup
  advertisement from the restart until 30 seconds after the main is ready.
  Start pairing must then open setup while the remote sleeps, and a new bench
  controller joins through that window.

The main keeps its Wi-Fi network when its last pairing is removed, so the admin
page stays reachable. The new controller replaces the bench's saved one in
`current/`, and later Matter scenarios use it. Cleanup closes open setup, removes
the test's remotes and then restores Matter pairings, so a failed case also
leaves the main with one working pairing. Letting a window expire is not
covered: the admin page always opens it for five minutes.

## USB firmware update

`./cec-harness/flash-duts PATH` writes one OTA partition image to every DUT
listed in `TEST-HARNESS.md`, in parallel, using the managed runtime's pinned
`esptool`. Pass `build/amity-partition.bin`; the update bundle and raw
`amity.bin` are rejected. Each board is located by its documented USB serial.
Only `otadata` and `ota_0` are written, so each board boots the new image
while NVS, factory provisioning, Matter credentials and saved configuration
are unchanged. Every board is attempted; a failure prints that board's esptool
output and the command exits nonzero. Do not flash during a functional run.

Since a flashed board keeps its state, a factory-reset main and unclaimed
members remain ready for the next run. A `--firmware` upgrade needs a bundle
that differs from the flashed image, such as one from a later build.

## Firmware upgrade prelude

Add `--firmware build/amity-update.bin` to a functional run to upgrade all boards
listed in `TEST-HARNESS.md` before the selected tests. Copy a prebuilt update
bundle to the Pi first; the harness needs no firmware SDK or local build. For example:

```sh
./cec-harness/run --test all --firmware build/amity-update.bin \
  --credentials test-results/credentials/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/with-upgrade.json
```

Use `--test firmware_upgrade --firmware PATH` to run only this scenario. Without
`--firmware`, ordinary runs do not upload or run the upgrade scenario. A failed
upgrade stops the remaining tests. `--firmware-timeout` defaults to 2700 seconds
and does not extend physical CEC assertion deadlines.

Start with a factory-reset main and unclaimed secondary boards. The shared
preparation enrolls the main before this scenario. The file must differ from
the running image.
The scenario adds every secondary and exercises an activity per owner. It
reboots the main during a partial transfer to a secondary, then verifies that
the abandoned job left every board on its original firmware with saved
configuration/settings intact. A separate, explicit upload reboots one
secondary during its transfer and requires recovery within the same job.
Complete staging, new boots, exact image identities and retained
configuration/settings must pass before the same activities run again. Cleanup
deletes its activities, removes every secondary and requires each
factory-reset acknowledgement, and verifies the main's original settings and
empty membership. The reset acknowledgement proves durable scheduling; erased
secondary Wi-Fi credentials prevent observing reset completion through HTTP.

`--test firmware_save --firmware PATH` runs alone, with the same preparation,
and stays outside `--test all`; the full suite runs it as a stage of its own. It adds two secondaries, uploads the file and
saves an activity while the first secondary receives its image, after a quarter
of it. The main tells the secondary about the saved activity right behind the
image, so the secondary's confirmation of the image crosses it. The reported
progress must go on to a confirmed image without starting again; a saved change
that arrives after the whole image fails the scenario as no evidence. The
scenario then reboots the main during the second secondary's transfer and
requires, like the first part of the upgrade scenario, that every board still
runs its original firmware and that the saved activity and settings remain.

`--test firmware_abandoned --firmware PATH` also runs alone and is a stage of
the full suite. With no activity on, it uploads the first part of the file to
the main, turns a simulated player on, which announces itself, and closes the
connection as a closed page would. The main must not send that player to
Standby afterwards for what it announced during the update, and must do so again
at once for a new announcement. The main has to report the abandoned upload and
to keep running its firmware without a restart; the file may be of any version.

## Run functional tests

`activity.py` exercises remote key routing twice: once with the TV/AVR/player
on `amity-dut`, and once on the headless `amity-dut-2`, enrolled and controlled
through `amity-dut`. Volume Up, Volume Down and Mute must reach the AVR; the
four navigation directions and Select must reach the player. The remote has no
playback buttons; the Matter and HomeKit cases cover Play, Pause, Stop and the
Play/Pause toggle. Each assertion requires fresh physical directed User Control Pressed and a
later operand-free User Control Released from the scan-proven owner initiator.
It rejects virtual/stale/modified evidence and the same key sent to another
fixture recipient, and rechecks the main's activity/boot and exact member boot.
The Power button must select system Standby and produce fresh physical Standby
commands at all three selected devices. These key cases close their fixture
activities before member removal/reset.

The web UI has no key control, so key cases press the Pi-emulated BLE remote:
`keyboard = main.pair_ble_keyboard()` pairs it through the Remotes UI, and
`keyboard.press(Key.SELECT)` sends the button's HID down and then its up,
without waiting for a CEC frame. `duration_ms`, at most 5000, holds it between
them. Scenarios that reboot the main pair the remote again for each pass. The
routing cases include taps and a 100 ms Volume Up hold. A remote tap needs at
least one physical press before its single final release; a tap that Matter or
HomeKit sends as one command must produce exactly one press. Holds of 400 ms or
longer must show repeated presses. Key reports retain the requested duration,
actual press/release wire timestamps, recipient and owner boots. Wire freshness
starts at the HID down; the CEC completion budget starts at the HID up, after
any requested hold.

The activity cases also cover a source connected directly through Amity to TV
input 3, with no saved audio receiver: navigation reaches the source while
volume and mute reach the TV, both locally and on an added Amity controlled
through the main. A separate input-3 case adds an AVR and puts the
source on its input 2. It requires front-side Active Source at `3.0.0.0` and
back-side Set Stream Path at `3.2.0.0`, with volume and mute sent to the AVR.
Both cases select the adapter address through its ordinary settings UI and
verify fresh power, display input, key effects, repair and Standby commands.
Teardown disconnects the back-side responders and explicitly scans before
restoring the previous adapter setting, so the next fixture can use input 1.

Run functional tests on the Pi with `./cec-harness/run`. The launcher uses the
managed Python 3.13 runtime installed by [Pi software setup](#pi-software-setup),
including USB reboot and browser dependencies. Enrollment uses the Pi's separate
pinned Matter controller. Test credentials, optional firmware and output paths
are local to the Pi.

Bench labels identify physical wiring and can differ from factory hostnames.
The current main's factory hostname is `amity`; include `--url https://amity.local`
when starting a run after factory reset. `--url` and `--dut-url DUT=URL` select
the administration origin without changing DUT configuration.

The explicitly selected variants `consortium_four_duts_main4` and
`firmware_upgrade_main4` commission `amity-dut-4` as the main
and use the other three boards as members. They share the original scenario
checks and stay outside `--test all`. Supply that board's admin credentials
and Matter enrollment file; both mains use the factory origin
`https://amity.local`. Enrollment, any `--firmware` prelude, and final factory
reset all follow the selected main. The firmware variant requires `--firmware`.

```sh
./cec-harness/run --test consortium_four_duts_main4 \
  --credentials test-results/credentials/amity-dut-4.json \
  --enrollment-credentials test-results/credentials/amity-dut-4-enrollment.json \
  --insecure --url https://amity.local \
  --output test-results/functional/consortium-four-duts-main4.json
```

From the checkout root **on the Pi**:

```sh
./cec-harness/run \
  --credentials /private/path/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/hdmi-scan-framework.json
```

The default remains `hdmi_scan`. Select `--test usb_reboot` for a quick main-board
USB reboot and persistence check, `--test silent_connections` for pages beside
connections that send nothing, `--test activity_member_reboot` for playback
continuity through a member reboot, `--test activity_main_reboot` for members
adopting no activity when only the main reboots, `--test main_absence` for a
member that must look for its main, or `--test activity` for the activity
power-cycle/repair, receiver-free TV audio, nondefault HDMI inputs, passive standby
discovery, explicit switch-input, two manual-component,
same-name devices across owners and adapters,
two remote-key sub-tests,
`--test source_theft` for unselected-source recovery,
`--test add_amity` for adding and removing the second board, also after a silent Bluetooth
device has connected to it (needs a free Bluetooth adapter) and after a factory reset
while the main still lists it, `--test consortium`
for the two-owner equipment scenario, `--test consortium_three_duts` for the
three-owner scenario, `--test consortium_four_duts` for the four-owner scenario,
`--test dual_display` for the TV/projector scenario on a member and on the main,
`--test split_theater` for independent owner progress through a shared AVR,
`--test source_theft_isolated` for suppression ahead of the AVR,
`--test qualified_names` for identical equipment identities on two owners,
`--test missing_equipment` for source disappearance, cooldown and passive return,
`--test source_without_address` for a source that does not tell its HDMI address,
`--test equipment_fields` for equipment added by hand from one activity field and then another,
`--test removal_cascade` for stale removal confirmation and exact activity/member cleanup,
`--test removal_replacement` for removing an earlier member, retaining a later member's
saved identities, then adding a different board and proving both owners' physical control,
`--test amity_replacement` for confirmed hardware replacement with retained activity
configuration and physical control through the replacement adapter,
`--test amity_replacement_same_equipment` for a replacement whose equipment is already saved
on the new board, or twice on the old one,
`--test amity_replacement_same_amity` for a factory reset board that takes its own place again,
`--test default_physical_address` for four local/member scanned/fallback cases,
`--test hostname` for local and two-board hostname changes across reboots,
`--test ble_keyboard` for six real BLE keyboard cases (requires an unpaired main),
`--test held_button` for home app presses of a key that a remote holds (requires an unpaired main),
`--test keyboard_layouts` for keyboards with an unusual report map (requires an unpaired main),
`--test lost_remote` for paired remotes that come back without their key (needs both Bluetooth adapters),
`--test abandoned_search` for remotes and a new Add after a search lost its page (needs both Bluetooth adapters),
`--test stopped_search` for Pair and Stop while the main is busy (needs both Bluetooth adapters),
`--test matter` for Matter accessory controls with local and member equipment,
`--test matter_playback` for the Matter playback state after an activity change and after turning off,
`--test lost_playback_press` for the next Play/Pause press after one that the player never received,
`--test matter_setup_after_add` for opening Matter pairing again after a cancelled Add (needs a free Bluetooth adapter),
`--test matter_pairing` for Matter pairing and setup at boot beside paired remotes (needs both Bluetooth adapters),
`--test homekit` for aiohomekit input, key, audio and power controls on local/member equipment,
`--test homekit_devices` for eight simultaneous devices of one HomeKit home,
`--test homekit_stalled` for a HomeKit home beside a request that arrives slowly, a device that vanishes
or a connection that reads no answers,
`--test homekit_power_input` for one HomeKit request that turns on and selects an input,
`--test homekit_names` for inputs and the TV renamed in a HomeKit app, and for several input edits in one request,
`--test volume_steps` for the receiver's volume presses after volume steps from home apps,
`--test saved_configuration` for home app inputs after sixteen activities have been created
and for restoring the main's own backup after a factory reset,
or `--test all` for all ordinary scenarios. The same credentials, TLS and output
options apply. Reports with multiple entries have `passed` and `tests`; each
entry keeps the ordinary single-test report format. Even a successful
single-scenario CLI run includes `prepare_main`, its scenario entries and
`reset_main`. A preparation failure produces only its failed entry and prevents
firmware upgrades and scenarios from running. Any scenario failure skips the
final reset. Successful enrollment-only runs contain preparation and reset
verification entries.

The endurance run requires explicit `--soak` (also selected by `--test soak`);
neither the default nor `--test all` selects it. It runs two hours with
`amity-dut` as main and the other three boards as members. Run the entire
process on the harness Pi, including
Chromium, HTTP control, Matter/HomeKit accessory control and CEC I/O. Normal Pi setup installs
and checks its browser dependencies:

```sh
./cec-harness/run --soak \
  --credentials /private/path/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/soak.json
```

Start with a factory-reset main and three unclaimed members. The run adds the
other three boards through the normal Add workflow.
Every wired adapter carries a TV, an AVR and its sources: two sources on each
board's tentacle 0 and one on every other adapter. With the bench wiring that
is 14 saved activities, near the 16-activity limit. Activities are ordered by
owner and adapter, so a sweep covers shared-equipment handoffs, changes of
adapter on one owner and changes of owner, rotating actual UI clicks,
authenticated API selections, Matter and HomeKit input selections across every
activity. Both accessories' published inputs are checked against saved slots;
HomeKit identifiers use slot plus one. The run keeps one HomeKit controller
paired until cleanup, which removes only that controller.
The main pairs two Pi-emulated BLE remotes, one per Pi Bluetooth adapter,
through the normal Remotes UI operations before the workload timer starts.
Navigation and volume rotate among BLE reports, Matter and HomeKit across
every owner and source; BLE presses alternate between the two remotes and also
exercise holds.
Every activity repeats rotating Matter and HomeKit playback/mute commands,
including HomeKit Play/Pause against the source's observed playback state.
Once per sweep for each accessory, unsupported keys and an invalid input must
leave control working and emit no CEC control frames, followed by a proven
supported key. Those checks rotate through every activity. Standby rotates
among the UI, Matter and HomeKit; HomeKit power/input readback must agree after
every selection, key sequence and standby. Each path and its rejection/standby
checks have separate counters.
Periodic inputs use fresh physical press/release, recipient, power and routing
assertions. One Chromium page remains open throughout, checking activity state,
Standby, device-list connectivity and browser/network errors. A Chromium
`ERR_NETWORK_CHANGED` on a background status read is counted as an interruption.
Recovery requires a new, naturally completed status read from the original boot
within 30 seconds; stale replies and repeated interruptions cannot extend that
deadline. Browser event timestamps determine the interval even when Python is
busy checking physical commands. Failed actions, HTTP/page errors, other network
errors and failed recovery still fail the run; actions are never replayed.
No heap metrics
are collected: functional failures, boot changes, lost members and timeouts
fail the run. The run lasts at least two hours after setup and completes
its final sweep before cleanup. Accessory command time counts toward
the workload; activity dwell and the five-second input schedule may run longer
while waiting for physical command evidence. Evidence includes elapsed time,
sweep/activity/key counts and browser checks. Failures retain DUT configuration
for inspection while releasing browser, HTTP and CEC resources.

For a short browser-only check, run the actual helper on the Pi against a local
HTTP fixture serving the shipping UI assets that setup deploys:

```sh
PYTHONPATH=cec-harness .harness-python/bin/python cec-harness/browser_tests/soak_browser.py
```

This explicitly invoked regression covers login, Start/Repair, Standby,
four-device inspection, browser-clock/status observations, transport-error
handling and cleanup after opening/login failures. It uses no DUTs and stays
separate from the ordinary hardware-free unit suite.

`--timeout` defaults to 180 seconds for HDMI scans, membership and activity
operations.
`--cec-timeout` independently defaults to one second for ordinary fresh power
and routing assertions. Main preparation/reset use the separate 240-second
`--enrollment-timeout`. Source-theft remediation has the physical windows described above, 250 ms for
Standby and 1 second for shared-wire route restoration, regardless of either
option. Owner identity proof still uses bounded HTTP requests and can extend
the caller's wall time while a request is in progress; accepted physical
response timestamps must remain inside their original window.
The shared framework logs progress to stderr as it runs, with a UTC timestamp,
elapsed run time, run ID and test name on each line. It records setup, identity
checks, scans, activity and membership operations, component assertions,
failures and cleanup. PASS/FAIL summaries go to stdout/stderr after each test.
After writing the JSON report, the final `run.report` line gives its absolute
path on successful and failed runs. Interruptions can exit before JSON report
writing; retain the redirected trace when debugging an interrupted run.

The Pi's status LED blinks red while the functional runner is active, including
test cleanup and report writing. Its previous LED triggers and brightness are
restored when the run ends or its worker exits. Overlapping runs keep the
indicator active until the last run finishes. LED writes use non-interactive
`sudo` when needed. Unavailable LED permissions produce a diagnostic without
changing test results. Use `--no-status-led` to leave the LEDs unchanged.

Owner-proof failures retain the rejected check's bounded identity, boot,
readiness and proof fields in stdio and `scans[].owner_failures` in the JSON
report. Primary failure and cause stacks survive cleanup failures. Only
framework-owned assertion messages are included; arbitrary exception text,
HTTP bodies, credentials and opaque tokens are excluded.

Use `--log-level DEBUG` to include HTTP method/route, request duration and
status, and individual CEC frames with owner, GPIO and wire/virtual transport.
HTTP bodies, headers, credentials and opaque tokens are excluded. The runner
does not create a separate progress log; native Matter logs remain on the Pi as
described above. Capture standard output and error to retain the runner trace:

```sh
./cec-harness/run --test all \
  --credentials /private/path/amity-dut.json --insecure --url https://amity.local \
  --log-level DEBUG --output test-results/functional/all.json \
  > test-results/functional/all.log 2>&1
```

Create the redirect's parent directory before running that command. Log events
are flushed as they are emitted, so a redirected trace retains completed steps
even if the process is interrupted. Existing JSON evidence remains separate.

For a run that continues after the development computer disconnects, launch it
with `nohup` on the Pi:

```sh
mkdir -p test-results/functional
nohup ./cec-harness/run --test all \
  --credentials /private/path/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/all.json \
  > test-results/functional/all.log 2>&1 < /dev/null &
```

The trace and JSON report stay on the Pi.

The Add Amity test uses only the main's credentials in the normal admission
profile, for example:

```sh
./cec-harness/run --test add_amity \
  --credentials /private/path/amity-dut.json --insecure --url https://amity.local \
  --output test-results/functional/add-amity.json
```

The HDMI scan test uses only `amity-dut`, one TV on tentacle 0/front, one AVR on
tentacle 0/back, and a playback device on AVR input 1. The player shares the
AVR's back CEC bus through that attachment. It checks the DUT identity, submits the UI's
HDMI scan, and requires both fresh discovery exchanges on the CEC wires and the
correct names, types, logical addresses and physical addresses in the completed
UI scan. It rejects all additional entries and verifies each component's
reported tentacle and side from typed UI identity data. Cached names or a scan
submission acknowledgment alone cannot pass.
Each component must answer fresh Give Physical Address and Give OSD Name
requests from the DUT on its actual wire. The initial test does not require
vendor metadata or qualify every optional CEC discovery feature. It derives
the DUT's initiator addresses from wire traffic, since the UI's aggregate
address fields need not describe the owner-local CEC engine.
It closes the CEC session and logs out on success or failure. Other DUT wires
are untouched. The common runner writes private JSON reports under ignored
`test-results/`. Each report entry has `test`, `passed` and `testbeds` fields;
the runner aggregates preparation, scenarios and successful reset cleanup as
described above. Each test bed contains its DUTs, components, scan evidence,
CEC records and cleanup outcome. A failed run also includes an error. Test
functions need no report-writing code.

## Full suite and bench CI

From the Pi's repository root, `./cec-harness/run-suite RESULTS IMAGES [--no-soak]`
runs the full suite. IMAGES holds `amity-partition.bin` (image A),
`amity-update-B.bin` and `amity-update-C.bin`: three distinct images built
from one source. The suite holds the bench lock
`test-results/functional/amity-bench.lock`, flashes A onto every DUT, then runs
in order: CEC responder clearing, factory reset of every DUT, `enrollment`,
`ble_keyboard`, `all` with the upgrade to B, `consortium_four_duts_main4` with
the upgrade to C, `firmware_save`, `firmware_abandoned`, the soak browser test and, only if every
earlier stage passed, the soak. A failed stage factory-resets the bench and later stages still
run. Standard output carries only stage results. RESULTS, under `test-results/`,
keeps each stage's log and JSON report, the image checksums, `suite.log` (whose
lines also record the Pi's Wi-Fi access point) and `exit`.

```sh
./cec-harness/run-suite test-results/functional/full-suite-1 firmware/
```

The **Bench tests** workflow runs the same suite on the `amity-bench` runner
that setup registers. It starts only manually: **Actions → Bench tests → Run
workflow**, with **soak** cleared to skip the soak. It builds the firmware,
including the three bench images, then on the Pi takes the bench lock, deploys
the checked-out harness into `AMITY_HARNESS_ROOT` with `setup.py --deploy`, runs
the full readiness check and `run-suite` with results in
`test-results/functional/ci-RUN-ATTEMPT/`. The public job log and summary show
only stage results; evidence stays on the Pi. A run fails if the bench is
locked. Deployment installs no software: if the readiness check fails, rerun
`setup.py --host` from a development computer.

## Interactive use on amity-harness

This example inspects an enrolled main retained after a failed run. Direct
`DUT` and `TestBed` calls do not perform the runner's enrollment or final reset.
Use the Pi's managed runtime for these HTTP/CEC helpers; their imports do not
need the Matter SDK on `PYTHONPATH`. Start in the framework directory so its
package is importable:

```sh
cd /home/pi/amity/esp32/cec-harness
../.harness-python/bin/python
```

At the prompt, authenticate interactively and keep a test bed open while you
inspect or control the DUT and components:

```python
from contextlib import ExitStack
from getpass import getpass
from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent

dut = DUT("amity-dut", insecure=True)
dut.login(getpass("Amity admin password: "))
tentacle = dut.tentacle(0)
tv = TvComponent(tentacle.front, "Test TV")
avr = AvrComponent(tentacle.back, "Test AVR")
player = PlaybackComponent(avr, "Test Player", port=1)

stack = ExitStack()
bed = stack.enter_context(TestBed(dut, tv, avr, player))
scan = dut.scan_hdmi()
_ = scan.assert_contains(tv, avr, player)
```

The password prompt does not echo or save the password. `insecure=True` accepts
this bench's self-signed HTTPS certificate. Wiring lookup and CEC setup are
automatic. When finished, run `stack.close()` to release the CEC adapters and
log out. This closes fixture resources without factory-resetting the main.
When debugging is complete, explicitly reset it before the next scripted run.
Scripted scenarios use `with TestBed(...)` for fixture cleanup; the common
runner separately owns initial enrollment and success-only final reset.

Hardware-free checks from the checkout root on the Pi:

```sh
PYTHONPATH=cec-harness .harness-python/bin/python -m unittest discover -s cec-harness/unit_tests -v
```

These validate the framework, not DUT behavior.

Unit tests run on virtual time. A test calls
`self.clock = use_virtual_time(self)` from `unit_tests/virtual_time.py` in
`setUp`, before it creates fixtures, sessions or threads. The clock replaces the
`time`, `threading`, `queue` and `ThreadPoolExecutor` names inside the harness,
functional-test and unit-test modules. Sleeps, timed waits, lock and queue
timeouts, joins and timers then wait for virtual deadlines. Virtual time moves
only when every thread started through those modules is blocked, so results do
not depend on runner speed and no test waits in real time. `clock.advance()`
simulates elapsed time, and `clock.settle()` lets background threads reach their
next wait. A deadlock, a thread stuck in a real call, or a loop that reads the
clock without waiting fails with a stack dump instead of hanging.

These tests keep real time because a real process, signal, pipe or tool is what
they test:

- `test_enrollment_cancellation` and `test_matter_cancellation`
- `test_matter`: `MatterPipeTests` and `MatterNativeSessionTests`
- `test_ble_keyboard`: `KeyboardTransportTests`
- `test_status_led`: the helper-process pipe-EOF test
- `test_gpio_transport`: the signal-interruption tests
- `test_runtime_setup`, `test_flashing`, `test_pi_cec_driver` and `test_pi_boot`

Asyncio code runs on the event loop's own clock, which virtual time does not
replace.
The firmware host tests under `tests/` are C++ and JavaScript and simulate time
with their own fakes.
