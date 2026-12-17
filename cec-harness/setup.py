#!/usr/bin/env python3
"""Provision a Pi 5 harness locally, or deploy and provision it over SSH."""

import argparse
import asyncio
import ctypes
import fcntl
import getpass
import glob
import hashlib
import inspect
import io
import json
import os
from pathlib import Path
import platform
import pwd
import re
import shlex
import socket
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

from amity_harness.pi_boot import boot_config, overlay_source
from amity_harness.wiring import Wiring


HARNESS = Path(__file__).resolve().parent
BOOT = Path("/boot/firmware")
PACKAGES = (
    "ca-certificates", "device-tree-compiler", "raspi-utils", "python3-dbus-next", "python3-venv", "chromium",
    "bluez", "rfkill", "avahi-daemon", "libnss-mdns", "openssh-server", "sudo",
    "util-linux", "procps", "kmod", "libglib2.0-0t64", "libnl-3-200", "libnl-route-3-200", "libatomic1",
    "libcap2-bin",
)
REBOOT_REQUIRED = 2
OVERLAY_RECORD = Path("/var/lib/amity-harness/overlay.json")
REBOOT_RECORD = Path("/var/lib/amity-harness/reboot-required")
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
BLUETOOTHD = "/usr/libexec/bluetooth/bluetoothd"
BLUETOOTH_DROPIN = "/etc/systemd/system/bluetooth.service.d/amity-harness.conf"
RUNTIME_PYTHON = HARNESS.parent / ".harness-python/bin/python"
# A copy of the runtime interpreter whose only capability is CAP_NET_RAW, for
# the BLE keyboard's raw HCI link-drop helper.
HCI_PYTHON = HARNESS.parent / ".harness-python/bin/python-hci"
CAP_NET_RAW = 13
# GitHub Actions runner for the bench workflow. Setup installs this pinned
# release once; a registered runner then updates itself.
RUNNER_VERSION = "2.339.0"
RUNNER_URL = ("https://github.com/actions/runner/releases/download/"
              f"v{RUNNER_VERSION}/actions-runner-linux-arm64-{RUNNER_VERSION}.tar.gz")
RUNNER_SHA256 = "e129f0ffb318df105d5bfe077981e1e064fda500be5e9f115574f490d0e21429"
RUNNER_LABEL = "amity-bench"
RUNNER_MARKER = ".amity-runner-archive"
# The default main and the main of the explicit _main4 variants (run.py
# main_duts). Setup runs on system Python without the functional-test runtime,
# so it cannot import run.py.
BENCH_MAINS = ("amity-dut", "amity-dut-4")
APPROVAL_WARNING = (
    "In a public repository, set Settings -> Actions -> General -> fork pull request workflows to "
    "\"Require approval for all external contributors\". Otherwise a fork pull request can add a "
    "workflow that runs on this bench runner, which has passwordless sudo on the bench LAN.")


def run(command, **kwargs):
    if command[0] == "apt-get":
        command = [command[0], "-o", "DPkg::Lock::Timeout=120", *command[1:]]
        kwargs["env"] = {**os.environ, **kwargs.get("env", {}), "DEBIAN_FRONTEND": "noninteractive"}
    return subprocess.run(command, check=kwargs.pop("check", True), text=True, **kwargs)


def validate_platform():
    if (platform.system() != "Linux" or platform.machine() != "aarch64"
            or sys.version_info[:2] != (3, 13)):
        raise ValueError("Use Raspberry Pi OS 64-bit Trixie with Python 3.13 on a Pi 5")
    release = platform.freedesktop_os_release()
    if release.get("VERSION_CODENAME") != "trixie" or release.get("ID") not in {"debian", "raspbian"}:
        raise ValueError("This installer supports Raspberry Pi OS Trixie")
    model = Path("/proc/device-tree/model").read_text().rstrip("\x00")
    if not model.startswith("Raspberry Pi 5") or not (BOOT / "config.txt").is_file():
        raise ValueError("This installer requires a Raspberry Pi 5 and /boot/firmware/config.txt")


def account_for(name=None):
    name = name or os.environ.get("SUDO_USER") or pwd.getpwuid(os.getuid()).pw_name
    account = pwd.getpwnam(name)
    if account.pw_uid == 0 or not re.fullmatch(r"[a-z_][a-z0-9_-]*", name):
        raise ValueError("Run with sudo from the harness account, or supply --user ACCOUNT")
    return account


def as_user(account, command, **kwargs):
    environment = ["env", "HOME=" + account.pw_dir, "USER=" + account.pw_name,
                   "LOGNAME=" + account.pw_name, "SUDO_USER=", "PYTHONDONTWRITEBYTECODE=1",
                   "PYTHONPATH=" + str(HARNESS)]
    prefix = ["runuser", "-u", account.pw_name, "--"] if os.geteuid() == 0 else []
    return run([*prefix, *environment, *command], **kwargs)


def write_file(path, content, *, mode=0o644, backup=False):
    """Replace changed files atomically; retain the original boot configuration."""
    path = Path(path)
    data = content.encode() if isinstance(content, str) else content
    if path.exists() and path.read_bytes() == data:
        if not str(path).startswith(str(BOOT) + "/"):
            os.chmod(path, mode)
        return False
    if backup and path.exists():
        original = path.with_name(path.name + ".before-amity-harness")
        if not original.exists():
            original.write_bytes(path.read_bytes())
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=".amity-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        # The boot partition is FAT and has mount-wide permissions.
        if not str(path).startswith(str(BOOT) + "/"):
            os.chmod(temporary, mode)
        os.replace(temporary, path)
    finally:
        Path(temporary).unlink(missing_ok=True)
    return True


def awaiting_reboot():
    return REBOOT_RECORD.exists() and REBOOT_RECORD.read_text().strip() == BOOT_ID.read_text().strip()


def retire_followers():
    def listed(command):
        result = run(command, check=False, capture_output=True)
        # systemctl returns 1 when these legacy-unit patterns match nothing.
        # Diagnostics or any other failure still indicate a broken setup.
        if result.returncode and not (result.returncode == 1 and not result.stdout.strip() and not result.stderr.strip()):
            raise subprocess.CalledProcessError(result.returncode, command,
                                                output=result.stdout, stderr=result.stderr)
        return [line.split()[0] for line in result.stdout.splitlines() if line.strip()]

    units = listed(["systemctl", "list-unit-files", "--no-legend", "--no-pager",
                    "amity-cec@*.service", "amity-setup-gpios.service"])
    instances = [unit for unit in units if unit != "amity-cec@.service"]
    # Also catch transient or deleted-but-still-running follower instances.
    instances += listed(["systemctl", "list-units", "--all", "--plain", "--no-legend", "--no-pager",
                         "amity-cec@*.service"])
    for unit in sorted(set(instances)):
        if re.fullmatch(r"amity-cec@[A-Za-z0-9_.-]+\.service|amity-setup-gpios\.service", unit):
            run(["systemctl", "stop", unit])
            if unit in units:
                run(["systemctl", "disable", unit])


def monitor_helper():
    """The runtime Python and CEC pin-monitor helper sudo runs for scenarios."""
    command = (HARNESS.parent / ".harness-python/bin/python", HARNESS / "amity_harness/cec_monitor.py")
    if any(re.fullmatch(r"[A-Za-z0-9/._-]+", str(path)) is None for path in command):
        raise ValueError("Use a harness directory path without spaces or sudoers special characters")
    return tuple(str(path) for path in command)


def install_hci_python():
    """Copy the runtime interpreter, then grant the copy only CAP_NET_RAW."""
    staged = str(HCI_PYTHON) + ".new"
    run(["install", "-o", "root", "-g", "root", "-m", "0755", os.path.realpath(RUNTIME_PYTHON), staged])
    run(["/usr/sbin/setcap", "cap_net_raw=ep", staged])
    # Renaming keeps the capability; writing the file would clear it.
    run(["mv", "-f", staged, str(HCI_PYTHON)])


def check_hci_python():
    if not HCI_PYTHON.is_file() or HCI_PYTHON.read_bytes() != Path(os.path.realpath(RUNTIME_PYTHON)).read_bytes():
        raise ValueError("The BLE link-drop interpreter is missing or differs from the runtime; rerun setup")
    probe = run([str(HCI_PYTHON), "-I", "-c", "print(next(line.split()[1] for line in open('/proc/self/status') "
                 "if line.startswith('CapEff:')))"], capture_output=True)
    if int(probe.stdout.strip() or "0", 16) != 1 << CAP_NET_RAW:
        raise ValueError("The BLE link-drop interpreter needs exactly CAP_NET_RAW; rerun setup")


def configure_access(account):
    for group in ("video", "gpio", "bluetooth", "dialout"):
        run(["groupadd", "--force", group])
    run(["usermod", "-a", "-G", "video,gpio,bluetooth,dialout", account.pw_name])
    write_file("/etc/udev/rules.d/70-amity-harness.rules",
               '# Harness access; scenarios own addresses only while running.\n'
               'SUBSYSTEM=="cec", KERNEL=="cec[0-9]*", GROUP="video", MODE="0660"\n'
               'KERNEL=="gpiomem*", GROUP="gpio", MODE="0660"\n'
               'SUBSYSTEM=="tty", ATTRS{idVendor}=="303a", ATTRS{idProduct}=="1001", '
               'GROUP="dialout", MODE="0660"\n')
    # These are the existing enrollment worker, CEC pin monitor and optional
    # status LED operations.
    python, monitor = monitor_helper()
    sudoers = (f"{account.pw_name} ALL=(root) NOPASSWD: /usr/bin/unshare, /usr/bin/kill, "
               f"{python} -u {monitor} --device /dev/cec* --gpio * --socket *, "
               "/usr/bin/tee /sys/class/leds/ACT/trigger, "
               "/usr/bin/tee /sys/class/leds/ACT/brightness, "
               "/usr/bin/tee /sys/class/leds/ACT/delay_on, "
               "/usr/bin/tee /sys/class/leds/ACT/delay_off, "
               "/usr/bin/tee /sys/class/leds/PWR/trigger, "
               "/usr/bin/tee /sys/class/leds/PWR/brightness, "
               "/usr/bin/tee /sys/class/leds/PWR/delay_on, "
               "/usr/bin/tee /sys/class/leds/PWR/delay_off\n")
    with tempfile.NamedTemporaryFile(mode="w", prefix="amity-sudoers-") as temporary:
        temporary.write(sudoers)
        temporary.flush()
        run(["visudo", "--check", "--file", temporary.name], capture_output=True)
        write_file("/etc/sudoers.d/amity-harness", sudoers, mode=0o440)
    run(["udevadm", "control", "--reload-rules"])
    run(["udevadm", "trigger", "--subsystem-match=cec"])
    run(["udevadm", "trigger", "--subsystem-match=bcm2835-gpiomem"])
    run(["udevadm", "trigger", "--subsystem-match=tty"])
    run(["udevadm", "settle"])


def runner_directory(home):
    return Path(home) / "actions-runner"


def runner_state(home):
    directory = runner_directory(home)
    if not (directory / "config.sh").is_file():
        return "absent"
    return "registered" if (directory / ".runner").is_file() else "unregistered"


def install_actions_runner(account):
    """Unpack the pinned, checksum-verified runner once, as the harness account."""
    directory = runner_directory(account.pw_dir)
    marker = directory / RUNNER_MARKER
    if (directory / ".runner").is_file() or (
            (directory / "config.sh").is_file() and marker.is_file()
            and marker.read_text().strip() == RUNNER_SHA256):
        return False
    print("Installing the GitHub Actions runner", flush=True)
    with tempfile.TemporaryDirectory(prefix="amity-runner-") as staging:
        archive = Path(staging) / "actions-runner.tar.gz"
        digest = hashlib.sha256()
        with urllib.request.urlopen(RUNNER_URL, timeout=60) as response, archive.open("wb") as output:
            for chunk in iter(lambda: response.read(1 << 20), b""):
                digest.update(chunk)
                output.write(chunk)
        if digest.hexdigest() != RUNNER_SHA256:
            raise ValueError("The GitHub runner download does not match its pinned checksum")
        os.chmod(staging, 0o755)
        os.chmod(archive, 0o644)
        as_user(account, ["mkdir", "-p", str(directory)])
        as_user(account, ["tar", "-xzf", str(archive), "-C", str(directory)])
    run([str(directory / "bin/installdependencies.sh")])
    write_file(marker, RUNNER_SHA256 + "\n")
    os.chown(marker, account.pw_uid, account.pw_gid)
    return True


def runner_environment(account, directory):
    """Tell bench jobs where this harness is installed."""
    path = directory / ".env"
    lines = path.read_text().splitlines() if path.is_file() else []
    updated = [line for line in lines if not line.startswith("AMITY_HARNESS_ROOT=")]
    updated.append(f"AMITY_HARNESS_ROOT={HARNESS.parent}")
    if updated == lines:
        return False
    write_file(path, "\n".join(updated) + "\n")
    os.chown(path, account.pw_uid, account.pw_gid)
    return True


def maintain_runner(account):
    """Keep a registered runner's service installed, running and pointed at this root."""
    directory = runner_directory(account.pw_dir)
    if not (directory / ".runner").is_file():
        return
    changed = runner_environment(account, directory)
    service = directory / ".service"
    if not service.is_file():
        run([str(directory / "svc.sh"), "install", account.pw_name], cwd=directory)
        run([str(directory / "svc.sh"), "start"], cwd=directory)
        return
    unit = service.read_text().strip()
    if not re.fullmatch(r"actions\.runner\.[A-Za-z0-9_.-]+\.service", unit):
        raise ValueError("Unexpected GitHub runner service name; reinstall the runner service")
    run(["systemctl", "restart" if changed else "start", unit])


def register_runner(account, repository, token):
    """Register the runner with the bench label; the token reaches it only by environment."""
    directory = runner_directory(account.pw_dir)
    if not (directory / "config.sh").is_file():
        raise ValueError("The GitHub runner is not installed; rerun setup")
    if not (directory / ".runner").is_file():
        if not token:
            raise ValueError("A GitHub runner registration token is required")
        print(f"Registering this Pi as a {RUNNER_LABEL} runner for {repository}", flush=True)
        as_user(account, [str(directory / "config.sh"), "--unattended", "--url", "https://github.com/" + repository,
                          "--labels", RUNNER_LABEL, "--name", socket.gethostname(), "--replace"],
                cwd=directory, env={**os.environ, "ACTIONS_RUNNER_INPUT_TOKEN": token})
    maintain_runner(account)


def install(account, wiring, runner=True):
    # Render/validate all wiring and the existing boot file before any mutation.
    source = overlay_source(wiring)
    config_path = BOOT / "config.txt"
    configuration = boot_config(config_path.read_text(), wiring)
    print("Installing Pi harness packages", flush=True)
    run(["apt-get", "update"])
    run(["apt-get", "install", "--yes", "--no-install-recommends", *PACKAGES],
        env={**os.environ, "DEBIAN_FRONTEND": "noninteractive"})
    from amity_harness.pi_cec_driver import ensure_driver
    if ensure_driver(run):
        print("Kernel headers require a reboot; rerun setup afterward.", flush=True)
        return REBOOT_REQUIRED
    retire_followers()
    configure_access(account)
    with tempfile.TemporaryDirectory(prefix="amity-overlay-") as directory:
        dts, dtbo = Path(directory) / "harness.dts", Path(directory) / "harness.dtbo"
        dts.write_text(source)
        run(["dtc", "-@", "-I", "dts", "-O", "dtb", "-o", str(dtbo), str(dts)])
        binary = dtbo.read_bytes()
        changed = write_file(BOOT / "overlays/amity-harness.dtbo", binary)
        write_file(OVERLAY_RECORD, json.dumps({"source": hashlib.sha256(source.encode()).hexdigest(),
                                             "binary": hashlib.sha256(binary).hexdigest()}) + "\n")
    changed = write_file(config_path, configuration, backup=True) or changed
    if changed:
        write_file(REBOOT_RECORD, BOOT_ID.read_text())
    write_file("/etc/sysctl.d/70-amity-harness.conf",
               "# Matter commissioning requires IPv6.\n"
               "net.ipv6.conf.all.disable_ipv6=0\nnet.ipv6.conf.default.disable_ipv6=0\n")
    run(["sysctl", "-w", "net.ipv6.conf.all.disable_ipv6=0", "net.ipv6.conf.default.disable_ipv6=0"])
    # BlueZ honours the keyboard fixture's advertising interval only in
    # experimental mode.
    dropin = f"[Service]\nExecStart=\nExecStart={BLUETOOTHD} --experimental\n"
    if write_file(BLUETOOTH_DROPIN, dropin) or not bluetooth_experimental():
        run(["systemctl", "daemon-reload"])
        run(["systemctl", "restart", "bluetooth.service"])
    run(["systemctl", "enable", "--now", "bluetooth.service", "avahi-daemon.service", "ssh.service"])
    run(["rfkill", "unblock", "bluetooth"])
    run(["bluetoothctl", "--timeout", "15", "power", "on"], timeout=20)
    # Refresh supplementary groups through runuser instead of requiring a new login.
    for gpio in sorted(wiring.reset.values()):
        as_user(account, ["pinctrl", "set", str(gpio), "ip", "pn"])
    print("Installing the standalone functional-test runtime", flush=True)
    as_user(account, [sys.executable, "-B", str(HARNESS / "setup_runtime.py")])
    install_hci_python()
    print("Installing and verifying the pinned Matter controller", flush=True)
    as_user(account, [sys.executable, "-B", str(HARNESS / "setup_matter.py")])
    if runner:
        install_actions_runner(account)
        maintain_runner(account)
    if awaiting_reboot():
        print("Installation complete; a reboot must apply the CEC wiring.", flush=True)
        return REBOOT_REQUIRED
    # Private credentials are requested after installation, then checked.
    as_user(account, [sys.executable, "-B", str(HARNESS / "setup.py"), "--check", "--without-credentials"])
    REBOOT_RECORD.unlink(missing_ok=True)
    return 0


def check_cec(wiring):
    from amity_harness.cec import _Caps, _ioctl
    expected = {f"cec@{gpio}" for gpio in wiring.cec.values()}
    found = set()
    for path in sorted(glob.glob("/dev/cec*")):
        fd = os.open(path, os.O_RDWR | os.O_CLOEXEC)
        try:
            caps = _ioctl(fd, 3, 0, _Caps())
            if caps.driver.decode() != "cec-gpio":
                continue
            name = caps.name.decode()
            if name not in expected or name in found:
                raise ValueError("Unexpected or duplicate GPIO CEC adapter: " + name)
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            # The kernel exclusive mode also catches non-framework followers.
            # Closing this descriptor relinquishes it without claiming addresses.
            _ioctl(fd, 1, 9, ctypes.c_uint32(0x32))
            if caps.capabilities & 0x0f != 0x0f or caps.available_log_addrs < 4:
                raise ValueError("CEC adapter lacks required capabilities: " + name)
            found.add(name)
        finally:
            os.close(fd)
    if found != expected:
        raise ValueError("CEC adapters missing; reboot after setup: " + ", ".join(sorted(expected - found)))


def bluetooth_experimental():
    pid = run(["systemctl", "show", "--property", "MainPID", "--value", "bluetooth.service"],
              capture_output=True).stdout.strip()
    try:
        return "--experimental" in Path(f"/proc/{int(pid)}/cmdline").read_bytes().decode().split("\0")
    except (ValueError, OSError):
        return False


async def check_bluetooth():
    """Every adapter serves test keyboards, one each; the first also enrolls the main."""
    from amity_harness.bluetooth import bluetooth_adapters
    from dbus_next import BusType, Message, MessageType
    from dbus_next.aio import MessageBus
    names = bluetooth_adapters()
    if not names:
        raise ValueError("The Pi has no Bluetooth adapter")
    bus = await MessageBus(bus_type=BusType.SYSTEM).connect()
    try:
        reply = await bus.call(Message(destination="org.bluez", path="/",
                                       interface="org.freedesktop.DBus.ObjectManager",
                                       member="GetManagedObjects"))
        if reply.message_type == MessageType.ERROR:
            raise ValueError("Cannot inspect BlueZ: " + str(reply.error_name))
        for name in names:
            adapter = reply.body[0].get("/org/bluez/" + name, {})
            if (not adapter.get("org.bluez.Adapter1", {}).get("Powered")
                    or not adapter["org.bluez.Adapter1"]["Powered"].value
                    or "org.bluez.GattManager1" not in adapter
                    or "org.bluez.LEAdvertisingManager1" not in adapter):
                raise ValueError(name + " must be powered and support BLE GATT and advertising")
    finally:
        bus.disconnect()


def check_enrollment_credentials():
    """Validate the saved Wi-Fi/Matter enrollment settings without printing them."""
    from amity_harness.enrollment import DEFAULT_CREDENTIALS, _read_credentials
    path = Path(DEFAULT_CREDENTIALS).expanduser()
    if not path.is_file():
        raise ValueError(f"Store the bench Wi-Fi passphrase and main's Matter values in {DEFAULT_CREDENTIALS}"
                         " (mode 0600); see README.md")
    _read_credentials(path)


def credential_files(root, home):
    """Private bench files the functional suite reads, keyed "kind:DUT"."""
    from amity_harness.enrollment import DEFAULT_CREDENTIALS
    directory = Path(root) / "test-results/credentials"
    files = {}
    for dut in BENCH_MAINS:
        files["admin:" + dut] = directory / f"{dut}.json"
        files["enrollment:" + dut] = (Path(home) / Path(DEFAULT_CREDENTIALS).relative_to("~")
                                      if dut == BENCH_MAINS[0] else directory / f"{dut}-enrollment.json")
    return files


def credential_status(home, runner):
    """Missing private files and the runner state; never reads secret contents."""
    missing = [key for key, path in credential_files(HARNESS.parent, home).items() if not path.exists()]
    return {"missing": missing, "runner": runner_state(home) if runner else "disabled"}


def _admin_password(value):
    if not isinstance(value, str) or not value or "\x00" in value:
        raise ValueError("The admin password must be non-empty text")
    return value


def store_credentials(values, home):
    """Validate every value, then create each missing file privately; existing files are kept."""
    from amity_harness.enrollment import _credentials
    files = credential_files(HARNESS.parent, home)
    if not isinstance(values, dict) or not set(values) <= set(files):
        raise ValueError("Unknown bench credential entries")
    documents = {}
    for key, value in values.items():
        if key.startswith("enrollment:"):
            documents[key] = _credentials(value)
        elif not isinstance(value, dict) or set(value) != {"admin_password"}:
            raise ValueError("Admin credentials require exactly admin_password")
        else:
            documents[key] = {"admin_password": _admin_password(value["admin_password"])}
    for key, document in documents.items():
        if write_private(files[key], json.dumps(document, indent=2) + "\n"):
            print("Saved " + str(files[key]), flush=True)
        else:
            print("Kept existing " + str(files[key]), flush=True)


def write_private(path, text):
    """Atomically create a 0600 file under 0700 new directories; never replace one."""
    path = Path(path)
    created = []
    parent = path.parent
    while not parent.exists():
        created.append(parent)
        parent = parent.parent
    for directory in reversed(created):
        directory.mkdir(mode=0o700)
        os.chmod(directory, 0o700)
    fd, temporary = tempfile.mkstemp(prefix=".amity-", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as output:
            output.write(text)
            output.flush()
            os.fsync(output.fileno())
        try:
            os.link(temporary, path)
        except FileExistsError:
            return False
        return True
    finally:
        os.unlink(temporary)


def _ask(prompt, validate, *, secret=False, confirm=None, ask=None, ask_secret=None):
    """Repeat until valid; errors describe the rule, never the entered value."""
    ask, ask_secret = ask or input, ask_secret or getpass.getpass
    confirm = secret if confirm is None else confirm
    while True:
        try:
            text = (ask_secret if secret else ask)(prompt + ": ")
            if confirm and validate(text) != validate(ask_secret("Repeat " + prompt[0].lower() + prompt[1:] + ": ")):
                print("The entries differ; try again.", flush=True)
                continue
            return validate(text)
        except ValueError as error:
            print(error, flush=True)
        except (EOFError, KeyboardInterrupt):
            raise ValueError("Credential entry cancelled") from None


def _number(text):
    if not re.fullmatch(r"\s*[0-9]{1,8}\s*", text):
        raise ValueError("Enter a whole number")
    return int(text)


def _enrollment_field(name, convert=str):
    """Check one field with the harness's own enrollment rules."""
    def validate(text):
        from amity_harness.enrollment import _credentials
        value = convert(text)
        _credentials({"wifi_ssid": "bench", "wifi_password": "passphrase", "matter_pin_code": 20202021,
                      "matter_discriminator": 0, name: value})
        return value
    return validate


def collect_credentials(missing, *, ask=None, ask_secret=None):
    """Prompt on the operator's terminal for each missing entry; Wi-Fi is asked once."""
    from amity_harness.enrollment import _credentials
    prompts = {"ask": ask, "ask_secret": ask_secret}
    values, wifi = {}, None
    for dut in BENCH_MAINS:
        if "admin:" + dut in missing:
            values["admin:" + dut] = {"admin_password": _ask(
                f"{dut} initial admin password", _admin_password, secret=True, **prompts)}
        if "enrollment:" + dut in missing:
            if wifi is None:
                wifi = {"wifi_ssid": _ask("Bench Wi-Fi network name (2.4 GHz)",
                                          _enrollment_field("wifi_ssid"), **prompts),
                        "wifi_password": _ask("Bench Wi-Fi passphrase", _enrollment_field("wifi_password"),
                                              secret=True, **prompts)}
            values["enrollment:" + dut] = _credentials({
                **wifi,
                "matter_pin_code": _ask(f"{dut} Matter setup PIN (not the manual pairing code)",
                                        _enrollment_field("matter_pin_code", _number), secret=True, **prompts),
                "matter_discriminator": _ask(f"{dut} Matter discriminator (0-4095)",
                                             _enrollment_field("matter_discriminator", _number), **prompts)})
    return values


def github_repository(url):
    """OWNER/REPO from a GitHub SSH or HTTPS remote URL."""
    match = re.fullmatch(r"(?:git@github\.com:|ssh://git@github\.com/|https://github\.com/)"
                         r"([A-Za-z0-9-]+/[A-Za-z0-9._-]+?)(?:\.git)?/?", url.strip())
    return match.group(1) if match else None


def repository_argument(value):
    if not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9._-]+", value) or value.endswith(".git"):
        raise argparse.ArgumentTypeError("use OWNER/REPO")
    return value


def origin_repository():
    try:
        result = subprocess.run(["git", "-C", str(HARNESS.parent), "remote", "get-url", "origin"],
                                capture_output=True, text=True, check=False)
    except OSError:
        return None
    return github_repository(result.stdout) if result.returncode == 0 else None


def _runner_token(text):
    if not re.fullmatch(r"\s*[A-Za-z0-9_-]{0,256}\s*", text):
        raise ValueError("Paste only the registration token")
    return text.strip()


def finish(status, repository, *, store, register, interactive, ask=None, ask_secret=None):
    """Ask for missing authentication info after installation, then report what remains."""
    missing, runner = list(status["missing"]), status["runner"]
    prompts = {"ask": ask, "ask_secret": ask_secret}
    if interactive and missing:
        print("Enter the bench's private credentials (secrets are not echoed).", flush=True)
        store(collect_credentials(missing, **prompts))
        missing = []
    if interactive and runner == "unregistered":
        repository = repository()
        if not repository:
            raise ValueError("Supply --github-repo OWNER/REPO to register the bench runner, or --no-github-runner")
        print(f"Create a runner registration token at https://github.com/{repository}/settings/actions/runners/new "
              "(Settings -> Actions -> Runners -> New self-hosted runner). It expires after an hour.", flush=True)
        token = _ask("GitHub runner registration token (blank to skip)", _runner_token,
                     secret=True, confirm=False, **prompts)
        if token:
            register(repository, token)
            runner = "registered"
            print("Warning: " + APPROVAL_WARNING, flush=True)
    if missing:
        print("Missing private credentials: " + ", ".join(missing)
              + ". Rerun setup from a terminal to enter them; see README.md.", flush=True)
    if runner in {"absent", "unregistered"}:
        print(f"The {RUNNER_LABEL} GitHub runner is not registered; rerun setup from a terminal.", flush=True)


def check_ready(wiring, credentials=True):
    """Read hardware/software state without transmitting, pairing or pressing GPIOs."""
    if os.geteuid() == 0:
        raise ValueError("Readiness must run as the normal harness account")
    if awaiting_reboot():
        raise ValueError("Reboot required to apply the installed CEC wiring")
    source = overlay_source(wiring)
    configuration = (BOOT / "config.txt").read_text()
    if boot_config(configuration, wiring) != configuration:
        raise ValueError("Saved boot wiring differs from TEST-HARNESS.md; rerun setup")
    expected = {"source": hashlib.sha256(source.encode()).hexdigest(),
                "binary": hashlib.sha256((BOOT / "overlays/amity-harness.dtbo").read_bytes()).hexdigest()}
    if json.loads(OVERLAY_RECORD.read_text()) != expected:
        raise ValueError("Installed CEC overlay differs from the wiring; rerun setup")
    check_cec(wiring)
    run([sys.executable, "-B", str(HARNESS / "setup_runtime.py"), "--verify-installed"])
    runtime_python = HARNESS.parent / ".harness-python/bin/python"
    run([str(runtime_python), "-B", "-m", "amity_harness.usb", "--check", "--wiring", str(wiring.source)],
        env={**os.environ, "PYTHONPATH": str(HARNESS)})
    for gpio in sorted(wiring.reset.values()):
        state = run(["pinctrl", "get", str(gpio)], capture_output=True).stdout
        if not re.search(r"\bip\b", state) or not re.search(r"\bpn\b", state):
            raise ValueError(f"Reset GPIO {gpio} must be input with no pulls; rerun setup")
    memories = glob.glob("/dev/gpiomem*")
    if not memories or not all(os.access(path, os.R_OK | os.W_OK) for path in memories):
        raise ValueError("Harness account cannot access GPIO memory; rerun setup or reconnect SSH")
    asyncio.run(asyncio.wait_for(check_bluetooth(), timeout=15))
    if not bluetooth_experimental():
        raise ValueError("bluetoothd must run with --experimental for keyboard advertising; rerun setup")
    check_hci_python()
    run([sys.executable, "-B", str(HARNESS / "setup_matter.py"), "--verify-installed"])
    ctypes.CDLL(str(HARNESS.parent / ".matter-python/chip/_ChipDeviceCtrl.so"))
    run(["sudo", "-n", "unshare", "--mount", "--propagation", "private", "true"], capture_output=True)
    python, monitor = monitor_helper()
    run(["sudo", "-n", "-l", python, "-u", monitor, "--device", "/dev/cec0", "--gpio", "0",
         "--socket", "/tmp/amity-cec-monitor.sock"], capture_output=True)
    for service in ("bluetooth", "avahi-daemon", "ssh"):
        run(["systemctl", "is-active", "--quiet", service])
    if not any(line.split()[-1] != "lo" for line in Path("/proc/net/if_inet6").read_text().splitlines() if line.strip()):
        raise ValueError("A network interface needs IPv6 for Matter commissioning")
    if credentials:
        check_enrollment_credentials()
    print(f"Harness ready: {len(wiring.cec)} CEC wires, {len(wiring.reset)} reset inputs, "
          f"{len(wiring.identities)} USB DUTs, BLE, Matter and browser verified.")


def ssh_command(host, port=None, *, bootstrap=False):
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.@:\[\]-]*", host):
        raise ValueError("Invalid SSH destination")
    return ["ssh", "-T", "-o", "BatchMode=yes", "-o",
            "StrictHostKeyChecking=" + ("accept-new" if bootstrap else "yes"),
            "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=5",
            "-o", "ServerAliveCountMax=3", *(["-p", str(port)] if port else []), host]


# browser_tests serves the shipping UI from these repository assets.
UI_ASSETS = Path("components/web_admin/assets")
# Every deployment replaces these Pi repository paths as a whole.
DEPLOYED = (Path("cec-harness"), UI_ASSETS)


def source_archive():
    """Deploy harness sources and UI assets only; never ship the checkout's credentials or captures."""
    archive = io.BytesIO()
    with tarfile.open(fileobj=archive, mode="w:gz") as output:
        top_level = {"setup.py", "setup_matter.py", "matter-requirements.txt", "setup_runtime.py",
                     "runtime-requirements.txt", "runtime-constraints.txt", "run", "run.py",
                     "fw-reset", "flash-duts", "run-suite", "README.md", "TEST-HARNESS.md",
                     "DIAGNOSTICS.md"}
        packages = {"amity_harness", "functional_tests", "unit_tests", "browser_tests"}
        for path in sorted(HARNESS.rglob("*")):
            relative = path.relative_to(HARNESS)
            source = ((len(relative.parts) == 1 and path.name in top_level)
                      or (len(relative.parts) == 2 and relative.parts[0] in packages
                          and path.suffix == ".py"))
            if source and path.is_file() and not path.is_symlink():
                output.add(path, arcname=str(Path("cec-harness") / relative))
        assets = HARNESS.parent / UI_ASSETS
        for path in sorted(assets.iterdir()) if assets.is_dir() else ():
            if path.is_file() and not path.is_symlink():
                output.add(path, arcname=str(UI_ASSETS / path.name))
    return archive.getvalue()


def deploy_command(root):
    """Unpack the whole archive before replacing anything, so files removed from
    the checkout do not linger and a failed transfer keeps the previous sources."""
    replace = "".join(
        f"rm -rf {shlex.quote(str(path))}; if [ -e \"$staging\"/{shlex.quote(str(path))} ]; then "
        f"mkdir -p {shlex.quote(str(path.parent))}; "
        f"mv \"$staging\"/{shlex.quote(str(path))} {shlex.quote(str(path))}; fi; "
        for path in DEPLOYED)
    return (f"set -e; mkdir -p {shlex.quote(root)}; cd {shlex.quote(root)}; "
            "staging=$(mktemp -d .deploy.XXXXXX); trap 'rm -rf \"$staging\"' EXIT; "
            "tar -xzf - --no-same-owner -C \"$staging\"; " + replace)


def deploy_local(root):
    """Replace ROOT's harness sources with this checkout's, as a remote deployment does."""
    if os.geteuid() == 0:
        raise ValueError("Deploy as the harness account, not root")
    if not root.startswith("/") or any(character in root for character in "\x00\r\n"):
        raise ValueError("--deploy needs an absolute repository directory")
    print(f"Deploying harness sources to {root}", flush=True)
    subprocess.run(["sh", "-c", deploy_command(root)], input=source_archive(), check=True)
    return 0


def finish_remote(ssh, command, args):
    """Collect missing authentication info on this terminal and send it over SSH stdin."""
    flags = ["--no-github-runner"] if args.no_github_runner else []
    status = json.loads(run([*ssh, shlex.join([*command, "--credential-status", *flags])],
                            capture_output=True).stdout)

    def store(values):
        run([*ssh, shlex.join([*command, "--store-credentials"])], input=json.dumps(values))

    def register(repository, token):
        run([*ssh, shlex.join(["sudo", "-n", *command, "--register-runner", repository])], input=token + "\n")

    finish(status, lambda: args.github_repo or origin_repository(), store=store, register=register,
           interactive=sys.stdin.isatty())
    return run([*ssh, shlex.join([*command, "--check"])], check=False).returncode


def finish_local(account, args):
    def store(values):
        as_user(account, [sys.executable, "-B", str(HARNESS / "setup.py"), "--store-credentials"],
                input=json.dumps(values))

    def register(repository, token):
        register_runner(account, repository, token)

    finish(credential_status(account.pw_dir, not args.no_github_runner),
           lambda: args.github_repo or origin_repository(), store=store, register=register,
           interactive=sys.stdin.isatty())
    return as_user(account, [sys.executable, "-B", str(HARNESS / "setup.py"), "--check"], check=False).returncode


def remote(args):
    ssh = ssh_command(args.host, args.ssh_port, bootstrap=not args.check)
    preflight = ("import json,platform,sys\nfrom pathlib import Path\n"
                 "BOOT=Path('/boot/firmware')\n" + inspect.getsource(validate_platform)
                 + "\nvalidate_platform()\nprint(json.dumps({'home':str(Path.home()), "
                 "'boot':Path('/proc/sys/kernel/random/boot_id').read_text().strip()}))")
    info = run([*ssh, shlex.join(["python3", "-c", preflight])], capture_output=True)
    state = json.loads(info.stdout)
    root = args.root or state["home"] + "/amity/esp32"
    if not root.startswith("/") or any(character in root for character in "\x00\r\n"):
        raise ValueError("--root must be an absolute Pi repository directory")
    command = ["python3", "-B", root + "/cec-harness/setup.py"]
    if args.check:
        check = ["--check", *(["--without-credentials"] if args.without_credentials else [])]
        return run([*ssh, shlex.join([*command, *check])], check=False).returncode
    # Establish admin authority before copying any sources.
    run([*ssh, "sudo -n true"])
    print(f"Deploying harness sources to {args.host}:{root}", flush=True)
    subprocess.run([*ssh, deploy_command(root)], input=source_archive(), check=True)
    # An old image can need one reboot for matching kernel headers and another
    # for the generated CEC overlay. Resume the entire idempotent installation.
    installation = [*command, *(["--no-github-runner"] if args.no_github_runner else [])]
    for stage in range(3):
        result = run([*ssh, shlex.join(["sudo", "-n", *installation])], check=False)
        if result.returncode != REBOOT_REQUIRED:
            return result.returncode or finish_remote(ssh, command, args)
        print("Rebooting the Pi; setup will resume when SSH returns", flush=True)
        run([*ssh, "sudo -n reboot"], check=False, capture_output=True)
        deadline = time.monotonic() + args.reboot_timeout
        while time.monotonic() < deadline:
            time.sleep(3)
            probe = run([*ssh, "cat /proc/sys/kernel/random/boot_id"], check=False, capture_output=True)
            if probe.returncode == 0 and probe.stdout.strip() != state["boot"]:
                state["boot"] = probe.stdout.strip()
                break
        else:
            raise ValueError("Pi did not return after reboot; rerun the same setup command once reachable")
    raise ValueError("Setup still requires a reboot after three passes; inspect the reported kernel/boot errors")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", help="SSH destination; copy harness, install, reboot if needed and verify")
    parser.add_argument("--ssh-port", type=int)
    parser.add_argument("--root", help="Pi repository directory (default: SSH user's ~/amity/esp32)")
    parser.add_argument("--user", help="normal harness account for a local root invocation")
    parser.add_argument("--check", action="store_true", help="verify an existing installation without provisioning")
    parser.add_argument("--reboot", action="store_true", help="reboot after a local installation if required")
    parser.add_argument("--reboot-timeout", type=int, default=240)
    parser.add_argument("--without-credentials", action="store_true",
                        help="with --check, skip the private credential files")
    parser.add_argument("--github-repo", type=repository_argument, metavar="OWNER/REPO",
                        help="repository for the bench runner (default: this checkout's GitHub origin)")
    parser.add_argument("--no-github-runner", action="store_true",
                        help="do not install or register the GitHub Actions bench runner")
    parser.add_argument("--deploy", metavar="ROOT",
                        help="only copy this checkout's harness sources into ROOT on this machine")
    # Pi-side steps of the final credential and runner prompts.
    parser.add_argument("--credential-status", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--store-credentials", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--register-runner", type=repository_argument, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        if args.ssh_port is not None and not 1 <= args.ssh_port <= 65535:
            raise ValueError("SSH port must be between 1 and 65535")
        if args.reboot_timeout <= 0:
            raise ValueError("Reboot timeout must be positive")
        if args.without_credentials and not args.check:
            raise ValueError("--without-credentials applies only to --check")
        internal = [args.deploy is not None, args.credential_status, args.store_credentials,
                    args.register_runner is not None]
        if sum(internal) > 1 or (any(internal) and (args.host or args.check or args.root or args.ssh_port
                                                     or args.user or args.reboot)):
            raise ValueError("--deploy and the internal setup steps take no other setup options")
        if args.deploy is not None:
            return deploy_local(args.deploy)
        if args.credential_status:
            print(json.dumps(credential_status(Path.home(), not args.no_github_runner)))
            return 0
        if args.store_credentials:
            if os.geteuid() == 0:
                raise ValueError("Store credentials as the harness account")
            store_credentials(json.loads(sys.stdin.read()), Path.home())
            return 0
        if args.register_runner:
            if os.geteuid() != 0:
                raise ValueError("Runner registration needs sudo")
            register_runner(account_for(args.user), args.register_runner, sys.stdin.readline().strip())
            return 0
        if args.host:
            if args.user or args.reboot:
                raise ValueError("--user and --reboot are local options; remote setup handles its own reboot")
            return remote(args)
        if args.root or args.ssh_port:
            raise ValueError("--root and --ssh-port require --host")
        validate_platform()
        wiring = Wiring.from_markdown()
        overlay_source(wiring)
        account = account_for(args.user)
        if args.check:
            if os.geteuid() == 0:
                check = ["--check", *(["--without-credentials"] if args.without_credentials else [])]
                return as_user(account, [sys.executable, "-B", str(HARNESS / "setup.py"), *check]).returncode
            check_ready(wiring, credentials=not args.without_credentials)
            return 0
        if os.geteuid() != 0:
            raise ValueError("Run local installation with sudo python3 cec-harness/setup.py")
        result = install(account, wiring, runner=not args.no_github_runner)
        if result == REBOOT_REQUIRED:
            if args.reboot:
                run(["systemctl", "reboot"])
            else:
                print("Run sudo reboot, then rerun sudo python3 cec-harness/setup.py; remote setup handles this automatically.")
        return result or finish_local(account, args)
    except (OSError, ValueError, RuntimeError, ImportError, subprocess.CalledProcessError, subprocess.TimeoutExpired,
            asyncio.TimeoutError) as error:
        print("Harness setup failed: " + str(error), file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
