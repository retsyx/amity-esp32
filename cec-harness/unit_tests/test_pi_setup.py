"""Pi provisioning boundaries and readiness failures without a real Pi."""

from contextlib import redirect_stderr, redirect_stdout
import errno
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from amity_harness.wiring import Wiring


_SPEC = importlib.util.spec_from_file_location("harness_pi_setup", Path(__file__).resolve().parents[1] / "setup.py")
setup = importlib.util.module_from_spec(_SPEC)
sys.modules[_SPEC.name] = setup
_SPEC.loader.exec_module(setup)


class PiSetupTests(unittest.TestCase):
    def setUp(self):
        self.wiring = Wiring.from_markdown()
        self.account = SimpleNamespace(pw_name="bench", pw_dir="/home/bench", pw_uid=1001, pw_gid=1001)

    def test_platform_failure_precedes_wiring_account_and_provisioning(self):
        with patch.object(setup, "validate_platform", side_effect=ValueError("Unsupported Pi")), \
                patch.object(setup.Wiring, "from_markdown") as wiring, \
                patch.object(setup, "account_for") as account, \
                patch.object(setup, "install") as install, \
                patch.object(setup, "run") as run, redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(setup.main([]), 1)
        self.assertIn("Unsupported Pi", errors.getvalue())
        wiring.assert_not_called()
        account.assert_not_called()
        install.assert_not_called()
        run.assert_not_called()

    def test_invalid_wiring_precedes_account_and_provisioning(self):
        invalid = SimpleNamespace(cec={"wire": 28}, reset={"dut": 4})
        with patch.object(setup, "validate_platform"), \
                patch.object(setup.Wiring, "from_markdown", return_value=invalid), \
                patch.object(setup, "account_for") as account, \
                patch.object(setup, "install") as install, \
                patch.object(setup, "run") as run, redirect_stderr(io.StringIO()):
            self.assertEqual(setup.main([]), 1)
        account.assert_not_called()
        install.assert_not_called()
        run.assert_not_called()

    def test_malformed_boot_file_precedes_package_or_system_changes(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory)
            (boot / "config.txt").write_text("[all]\n# BEGIN Amity harness\n")
            with patch.object(setup, "BOOT", boot), patch.object(setup, "run") as run, \
                    patch.object(setup, "write_file") as write:
                with self.assertRaisesRegex(ValueError, "Unterminated"):
                    setup.install(self.account, self.wiring)
            run.assert_not_called()
            write.assert_not_called()

    def test_check_dispatch_never_calls_provisioning(self):
        with patch.object(setup, "validate_platform"), \
                patch.object(setup.Wiring, "from_markdown", return_value=self.wiring), \
                patch.object(setup, "account_for", return_value=self.account), \
                patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                patch.object(setup, "check_ready") as check, \
                patch.object(setup, "install") as install, \
                patch.object(setup, "run") as run:
            self.assertEqual(setup.main(["--check"]), 0)
        check.assert_called_once_with(self.wiring, credentials=True)
        install.assert_not_called()
        run.assert_not_called()

    def test_root_check_switches_to_normal_account_without_installing(self):
        with patch.object(setup, "validate_platform"), \
                patch.object(setup.Wiring, "from_markdown", return_value=self.wiring), \
                patch.object(setup, "account_for", return_value=self.account), \
                patch.object(setup.os, "geteuid", return_value=0), \
                patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)) as as_user, \
                patch.object(setup, "install") as install:
            self.assertEqual(setup.main(["--check"]), 0)
        as_user.assert_called_once_with(self.account, [sys.executable, "-B", str(setup.HARNESS / "setup.py"), "--check"])
        install.assert_not_called()

    def test_remote_check_does_not_deploy_archive_or_request_sudo(self):
        calls = []

        def run(command, **kwargs):
            calls.append(command)
            if len(calls) == 1:
                return SimpleNamespace(returncode=0, stdout='{"home":"/home/bench","boot":"original"}')
            return SimpleNamespace(returncode=0, stdout="")

        with patch.object(setup, "run", side_effect=run), \
                patch.object(setup, "source_archive") as archive, \
                patch.object(setup.subprocess, "run") as direct:
            self.assertEqual(setup.main(["--host", "bench@new-harness.local", "--check"]), 0)
        archive.assert_not_called()
        direct.assert_not_called()
        self.assertEqual(len(calls), 2)
        self.assertIn("--check", calls[-1][-1])
        self.assertTrue(all("StrictHostKeyChecking=yes" in command for command in calls))
        self.assertTrue(all("sudo" not in command[-1] and "tar " not in command[-1] for command in calls))

    def test_remote_install_resumes_after_header_and_overlay_reboots(self):
        installs = iter([setup.REBOOT_REQUIRED, setup.REBOOT_REQUIRED, 0])
        boot_ids = iter(["original", "headers-boot", "headers-boot", "overlay-boot"])
        commands = []

        def run(command, **kwargs):
            remote = command[-1]
            commands.append(remote)
            if len(commands) == 1:
                return SimpleNamespace(returncode=0, stdout='{"home":"/home/bench","boot":"original"}')
            if remote.startswith("sudo -n python3"):
                return SimpleNamespace(returncode=next(installs), stdout="")
            if remote == "cat /proc/sys/kernel/random/boot_id":
                return SimpleNamespace(returncode=0, stdout=next(boot_ids) + "\n")
            if remote.endswith("--credential-status"):
                return SimpleNamespace(returncode=0, stdout='{"missing": ["admin:amity-dut-4"], "runner": "registered"}')
            return SimpleNamespace(returncode=0, stdout="")

        with patch.object(setup, "run", side_effect=run), \
                patch.object(setup, "source_archive", return_value=b"source-archive") as archive, \
                patch.object(setup.subprocess, "run") as deploy, \
                patch.object(setup.sys.stdin, "isatty", return_value=False), \
                patch.object(setup.time, "sleep"), redirect_stdout(io.StringIO()) as output:
            self.assertEqual(setup.main(["--host", "bench@new-harness.local"]), 0)
        self.assertEqual(sum(command.startswith("sudo -n python3") for command in commands), 3)
        # Without a terminal, setup only reports missing credentials, then checks readiness.
        self.assertEqual(commands[-2:], ["python3 -B /home/bench/amity/esp32/cec-harness/setup.py --credential-status",
                                         "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --check"])
        self.assertIn("Missing private credentials: admin:amity-dut-4", output.getvalue())
        self.assertEqual(commands.count("sudo -n reboot"), 2)
        self.assertEqual(commands.count("cat /proc/sys/kernel/random/boot_id"), 4)
        archive.assert_called_once_with()
        deploy.assert_called_once()
        self.assertEqual(deploy.call_args.kwargs["input"], b"source-archive")
        self.assertIn("/home/bench/amity/esp32", deploy.call_args.args[0][-1])
        self.assertIn("StrictHostKeyChecking=accept-new", deploy.call_args.args[0])

    def test_ssh_bootstrap_accepts_only_new_keys_and_checks_require_known_keys(self):
        bootstrap = setup.ssh_command("bench@new-harness.local", 2222, bootstrap=True)
        check = setup.ssh_command("bench@new-harness.local", 2222)
        self.assertIn("StrictHostKeyChecking=accept-new", bootstrap)
        self.assertIn("StrictHostKeyChecking=yes", check)
        for command in (bootstrap, check):
            self.assertIn("BatchMode=yes", command)
            self.assertEqual(command[-3:], ["-p", "2222", "bench@new-harness.local"])

    def test_archive_contains_only_sources_never_private_or_cached_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "harness"
            expected = {"setup.py", "setup_matter.py", "setup_runtime.py", "run", "run.py", "fw-reset",
                        "flash-duts", "run-suite", "README.md",
                        "TEST-HARNESS.md", "matter-requirements.txt",
                        "runtime-requirements.txt", "runtime-constraints.txt", "amity_harness/__init__.py",
                        "functional_tests/example.py", "unit_tests/test_example.py",
                        "browser_tests/soak_browser.py"}
            excluded = {"credentials/enrollment.txt", "captures/trace.md", ".cache/dependency.py",
                        "amity_harness/__pycache__/cached.py", "browser_tests/fixture.json",
                        "private.txt", "private.json"}
            for name in expected | excluded:
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("private" if name in excluded else "source")
            # browser_tests serves the shipping UI from the repository's assets.
            assets = Path(directory) / "components/web_admin/assets"
            expected_assets = {"app.js", "index.html"}
            for name in expected_assets | {"nested/unused.js", "../web_admin.cpp"}:
                target = assets / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("source" if name in expected_assets else "private")
            (root / "run").chmod(0o755)
            (root / "flash-duts").chmod(0o755)
            (root / "run-suite").chmod(0o755)
            external = Path(directory) / "private.py"
            external.write_text("never deploy")
            (root / "amity_harness/linked.py").symlink_to(external)
            (assets / "linked.js").symlink_to(external)
            (root / "linked-directory").symlink_to(external.parent, target_is_directory=True)
            with patch.object(setup, "HARNESS", root):
                archive = setup.source_archive()
            with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as contents:
                members = contents.getmembers()
                self.assertTrue(all(item.isfile() for item in members))
                self.assertEqual({item.name for item in members},
                                 {"cec-harness/" + name for name in expected}
                                 | {"components/web_admin/assets/" + name for name in expected_assets})
                self.assertTrue(all(contents.extractfile(item).read() == b"source" for item in members))
                self.assertEqual(contents.getmember("cec-harness/run").mode & 0o777, 0o755)
                self.assertEqual(contents.getmember("cec-harness/flash-duts").mode & 0o777, 0o755)
                self.assertEqual(contents.getmember("cec-harness/run-suite").mode & 0o777, 0o755)

    @staticmethod
    def _archive(files):
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode="w:gz") as output:
            for name, text in files.items():
                body = text.encode()
                item = tarfile.TarInfo(name)
                item.size, item.mode = len(body), 0o644
                output.addfile(item, io.BytesIO(body))
        return data.getvalue()

    @staticmethod
    def _deploy(root, archive):
        return subprocess.run(["sh", "-c", setup.deploy_command(str(root))], input=archive,
                              capture_output=True, check=False)

    @staticmethod
    def _files(root):
        return {str(path.relative_to(root)) for path in root.rglob("*") if path.is_file()}

    def test_deploy_replaces_deployed_paths_and_keeps_everything_else(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "amity checkout" / "esp32"
            removed = {"cec-harness/unit_tests/test_removed.py", "cec-harness/hand-copied.md",
                       "cec-harness/amity_harness/__pycache__/cached.pyc", "components/web_admin/assets/removed.js"}
            kept = {"components/web_admin/notes.txt", "test-results/credentials/amity-dut.json",
                    ".harness-python/bin/python", "firmware/amity-partition.bin"}
            for name in removed | kept:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("previous")
            shipped = {"cec-harness/run.py": "run", "cec-harness/unit_tests/test_kept.py": "test",
                       "components/web_admin/assets/app.js": "ui"}
            result = self._deploy(root, self._archive(shipped))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(self._files(root), set(shipped) | kept)
            self.assertTrue(all((root / name).read_text() == text for name, text in shipped.items()))
            self.assertTrue(all((root / name).read_text() == "previous" for name in kept))
            self.assertFalse(any(path.name.startswith(".deploy.") for path in root.iterdir()))

    def test_deploy_creates_a_missing_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "amity" / "esp32"
            result = self._deploy(root, self._archive({"cec-harness/run.py": "run"}))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(self._files(root), {"cec-harness/run.py"})

    def test_failed_transfer_keeps_the_previous_deployment(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            previous = {"cec-harness/run.py", "cec-harness/unit_tests/test_old.py",
                        "components/web_admin/assets/app.js"}
            for name in previous:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("previous")
            # Hash text barely compresses, so half the archive cuts its data.
            noise = "".join(hashlib.sha256(str(index).encode()).hexdigest() for index in range(512))
            archive = self._archive({"cec-harness/run.py": noise,
                                     "components/web_admin/assets/app.js": "new"})
            result = self._deploy(root, archive[:len(archive) // 2])
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(self._files(root), previous)
            self.assertTrue(all((root / name).read_text() == "previous" for name in previous))
            self.assertFalse(any(path.name.startswith(".deploy.") for path in root.iterdir()))

    def test_access_grants_native_usb_serial_permissions_without_opening_ports(self):
        open_file = setup.os.open

        def guarded_open(path, *args, **kwargs):
            if str(path).startswith("/dev/"):
                raise AssertionError("Do not open serial devices")
            return open_file(path, *args, **kwargs)

        with patch.object(setup, "run") as run, patch.object(setup, "write_file") as write, \
                patch.object(setup.os, "open", side_effect=guarded_open):
            setup.configure_access(self.account)
        commands = [call.args[0] for call in run.call_args_list]
        self.assertIn(["groupadd", "--force", "dialout"], commands)
        self.assertIn(["usermod", "-a", "-G", "video,gpio,bluetooth,dialout", self.account.pw_name], commands)
        rules = next(call.args[1] for call in write.call_args_list
                     if call.args[0] == "/etc/udev/rules.d/70-amity-harness.rules")
        tty_rules = [line for line in rules.splitlines() if 'SUBSYSTEM=="tty"' in line]
        self.assertEqual(tty_rules, [
            'SUBSYSTEM=="tty", ATTRS{idVendor}=="303a", ATTRS{idProduct}=="1001", GROUP="dialout", MODE="0660"'])
        sudoers = next(call.args[1] for call in write.call_args_list
                       if call.args[0] == "/etc/sudoers.d/amity-harness")
        python, monitor = setup.monitor_helper()
        self.assertIn(f"{python} -u {monitor} --device /dev/cec* --gpio * --socket *, ", sudoers)
        reload_index = commands.index(["udevadm", "control", "--reload-rules"])
        trigger_index = commands.index(["udevadm", "trigger", "--subsystem-match=tty"])
        self.assertLess(reload_index, trigger_index)
        self.assertLess(trigger_index, commands.index(["udevadm", "settle"]))

    def test_missing_legacy_services_do_not_fail_fresh_installation(self):
        for loaded_status in (0, 1):
            with self.subTest(loaded_status=loaded_status), patch.object(setup, "run", side_effect=[
                    SimpleNamespace(returncode=1, stdout="", stderr=""),
                    SimpleNamespace(returncode=loaded_status, stdout="", stderr="")]) as run:
                setup.retire_followers()
            self.assertEqual(run.call_count, 2)
            self.assertEqual([call.args[0][1] for call in run.call_args_list], ["list-unit-files", "list-units"])
            self.assertTrue(all(call.kwargs == {"check": False, "capture_output": True}
                                for call in run.call_args_list))

    def test_legacy_service_enumeration_propagates_real_errors(self):
        failures = [(1, "", "Failed to connect to bus"), (2, "", ""), (1, "unexpected output", "")]
        for status, output, errors in failures:
            for step in (0, 1):
                with self.subTest(status=status, errors=errors, step=step):
                    responses = [SimpleNamespace(returncode=0, stdout="", stderr="")] * step
                    responses.append(SimpleNamespace(returncode=status, stdout=output, stderr=errors))
                    with patch.object(setup, "run", side_effect=responses) as run:
                        with self.assertRaises(subprocess.CalledProcessError) as failure:
                            setup.retire_followers()
                    self.assertEqual(failure.exception.returncode, status)
                    self.assertEqual(failure.exception.stdout, output)
                    self.assertEqual(failure.exception.stderr, errors)
                    self.assertEqual(run.call_count, step + 1)

    def test_legacy_service_cleanup_stops_loaded_instances_and_disables_saved_units(self):
        with patch.object(setup, "run", side_effect=[
                SimpleNamespace(returncode=0, stdout=("amity-cec@.service disabled\n"
                                                     "amity-setup-gpios.service enabled\n"
                                                     "amity-cec@23.service enabled\n"), stderr=""),
                SimpleNamespace(returncode=0, stdout="amity-cec@24.service loaded active running\n", stderr=""),
                SimpleNamespace(returncode=0), SimpleNamespace(returncode=0),
                SimpleNamespace(returncode=0), SimpleNamespace(returncode=0),
                SimpleNamespace(returncode=0)]) as run:
            setup.retire_followers()
        self.assertEqual([call.args[0] for call in run.call_args_list[2:]], [
            ["systemctl", "stop", "amity-cec@23.service"],
            ["systemctl", "disable", "amity-cec@23.service"],
            ["systemctl", "stop", "amity-cec@24.service"],
            ["systemctl", "stop", "amity-setup-gpios.service"],
            ["systemctl", "disable", "amity-setup-gpios.service"]])

    def test_fresh_install_provisions_runtime_as_harness_user_before_readiness(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory)
            (boot / "config.txt").write_text("[all]\n")
            commands = []

            def run(command, **kwargs):
                commands.append(command)
                if command[0] == "dtc":
                    Path(command[command.index("-o") + 1]).write_bytes(b"compiled overlay")
                return SimpleNamespace(returncode=0, stdout="")

            with patch.object(setup, "BOOT", boot), patch.object(setup, "run", side_effect=run), \
                    patch.object(setup, "write_file", return_value=False), \
                    patch.object(setup, "retire_followers"), patch.object(setup, "configure_access"), \
                    patch.object(setup, "install_actions_runner"), patch.object(setup, "maintain_runner"), \
                    patch("amity_harness.pi_cec_driver.ensure_driver", return_value=False), \
                    patch.object(setup, "awaiting_reboot", return_value=False), \
                    patch.object(setup.Path, "unlink"), \
                    patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)) as as_user, \
                    redirect_stdout(io.StringIO()):
                self.assertEqual(setup.install(self.account, self.wiring), 0)
            packages = next(command for command in commands if command[:2] == ["apt-get", "install"])
            self.assertIn("python3-venv", packages)
            self.assertIn("chromium", packages)
            invocations = [call.args for call in as_user.call_args_list]
            runtime = (self.account, [sys.executable, "-B", str(setup.HARNESS / "setup_runtime.py")])
            readiness = (self.account, [sys.executable, "-B", str(setup.HARNESS / "setup.py"), "--check",
                                        "--without-credentials"])
            self.assertIn(runtime, invocations)
            self.assertLess(invocations.index(runtime), invocations.index(readiness))

    def test_install_grants_the_link_drop_interpreter_once_the_runtime_exists(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory)
            (boot / "config.txt").write_text("[all]\n")
            order = []

            def run(command, **kwargs):
                if command[0] == "dtc":
                    Path(command[command.index("-o") + 1]).write_bytes(b"compiled overlay")
                return SimpleNamespace(returncode=0, stdout="")

            def as_user(account, command, **kwargs):
                order.append(Path(command[2]).name)
                return SimpleNamespace(returncode=0)

            with patch.object(setup, "BOOT", boot), patch.object(setup, "run", side_effect=run), \
                    patch.object(setup, "write_file", return_value=False), \
                    patch.object(setup, "retire_followers"), patch.object(setup, "configure_access"), \
                    patch.object(setup, "install_actions_runner"), patch.object(setup, "maintain_runner"), \
                    patch("amity_harness.pi_cec_driver.ensure_driver", return_value=False), \
                    patch.object(setup, "awaiting_reboot", return_value=False), \
                    patch.object(setup.Path, "unlink"), patch.object(setup, "as_user", side_effect=as_user), \
                    patch.object(setup, "install_hci_python", side_effect=lambda: order.append("hci")), \
                    redirect_stdout(io.StringIO()):
                self.assertEqual(setup.install(self.account, self.wiring), 0)
            self.assertLess(order.index("setup_runtime.py"), order.index("hci"))
            self.assertLess(order.index("hci"), order.index("setup.py"))

    def test_link_drop_interpreter_is_a_root_owned_copy_granted_only_net_raw(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "python3.13").write_bytes(b"interpreter")
            runtime, hci = root / "python", root / "python-hci"
            runtime.symlink_to(root / "python3.13")
            commands = []
            with patch.object(setup, "RUNTIME_PYTHON", runtime), patch.object(setup, "HCI_PYTHON", hci), \
                    patch.object(setup, "run", side_effect=lambda command, **kwargs: commands.append(command)):
                setup.install_hci_python()
            staged = str(hci) + ".new"
            self.assertEqual(commands, [
                ["install", "-o", "root", "-g", "root", "-m", "0755", setup.os.path.realpath(root / "python3.13"),
                 staged],
                ["/usr/sbin/setcap", "cap_net_raw=ep", staged],
                ["mv", "-f", staged, str(hci)]])

    def test_readiness_requires_a_current_link_drop_interpreter_with_exactly_net_raw(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            runtime, hci = root / "python", root / "python-hci"
            runtime.write_bytes(b"interpreter")
            for copy, capabilities, accepted in ((None, "0000000000002000", False),
                                                 (b"stale", "0000000000002000", False),
                                                 (b"interpreter", "0000000000000000", False),
                                                 (b"interpreter", "0000000000003000", False),
                                                 (b"interpreter", "0000000000002000", True)):
                with self.subTest(copy=copy, capabilities=capabilities):
                    hci.unlink(missing_ok=True)
                    if copy is not None:
                        hci.write_bytes(copy)
                    commands = []

                    def run(command, **kwargs):
                        commands.append(command)
                        return SimpleNamespace(returncode=0, stdout=capabilities + "\n")

                    with patch.object(setup, "RUNTIME_PYTHON", runtime), patch.object(setup, "HCI_PYTHON", hci), \
                            patch.object(setup, "run", side_effect=run):
                        if accepted:
                            setup.check_hci_python()
                        else:
                            with self.assertRaisesRegex(ValueError, "link-drop interpreter"):
                                setup.check_hci_python()
                    # Only a current copy is started, isolated, to read its capabilities.
                    self.assertEqual([command[:2] for command in commands],
                                     [[str(hci), "-I"]] if copy == b"interpreter" else [])

    def test_install_restarts_bluez_in_experimental_mode_only_when_needed(self):
        for changed, experimental, restarted in ((True, True, True), (False, False, True),
                                                 (False, True, False)):
            with self.subTest(changed=changed, experimental=experimental), \
                    tempfile.TemporaryDirectory() as directory:
                boot = Path(directory)
                (boot / "config.txt").write_text("[all]\n")
                commands, written = [], {}

                def run(command, **kwargs):
                    commands.append(command)
                    if command[0] == "dtc":
                        Path(command[command.index("-o") + 1]).write_bytes(b"compiled overlay")
                    return SimpleNamespace(returncode=0, stdout="")

                def write(path, content, **kwargs):
                    written[str(path)] = content
                    return changed and str(path) == setup.BLUETOOTH_DROPIN

                with patch.object(setup, "BOOT", boot), patch.object(setup, "run", side_effect=run), \
                        patch.object(setup, "write_file", side_effect=write), \
                        patch.object(setup, "bluetooth_experimental", return_value=experimental), \
                        patch.object(setup, "retire_followers"), patch.object(setup, "configure_access"), \
                    patch.object(setup, "install_actions_runner"), patch.object(setup, "maintain_runner"), \
                        patch("amity_harness.pi_cec_driver.ensure_driver", return_value=False), \
                        patch.object(setup, "awaiting_reboot", return_value=False), \
                        patch.object(setup.Path, "unlink"), \
                        patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)), \
                        redirect_stdout(io.StringIO()):
                    self.assertEqual(setup.install(self.account, self.wiring), 0)
                self.assertEqual(written[setup.BLUETOOTH_DROPIN],
                                 "[Service]\nExecStart=\n"
                                 "ExecStart=/usr/libexec/bluetooth/bluetoothd --experimental\n")
                restart = ["systemctl", "restart", "bluetooth.service"]
                self.assertIs(restart in commands, restarted)
                if restarted:
                    self.assertLess(commands.index(["systemctl", "daemon-reload"]), commands.index(restart))
                    self.assertLess(commands.index(restart),
                                    commands.index(["bluetoothctl", "--timeout", "15", "power", "on"]))

    def test_bluetooth_experimental_reads_the_running_daemon_arguments(self):
        paths = []

        def read(path):
            paths.append(path)
            return cmdline

        for cmdline, expected in ((b"/usr/libexec/bluetooth/bluetoothd\0--experimental\0", True),
                                  (b"/usr/libexec/bluetooth/bluetoothd\0", False)):
            with patch.object(setup, "run", return_value=SimpleNamespace(stdout="321\n")), \
                    patch.object(setup.Path, "read_bytes", autospec=True, side_effect=read):
                self.assertIs(setup.bluetooth_experimental(), expected)
        self.assertEqual(paths, [Path("/proc/321/cmdline")] * 2)
        for pid in ("0\n", "\n"):
            with patch.object(setup, "run", return_value=SimpleNamespace(stdout=pid)), \
                    patch.object(setup.Path, "read_bytes", side_effect=FileNotFoundError):
                self.assertFalse(setup.bluetooth_experimental())

    def test_readiness_rejects_bluez_without_experimental_mode(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            boot, record = root / "boot", root / "overlay.json"
            (boot / "overlays").mkdir(parents=True)
            (boot / "config.txt").write_text(setup.boot_config("", self.wiring))
            binary = boot / "overlays/amity-harness.dtbo"
            binary.write_bytes(b"compiled overlay")
            record.write_text(json.dumps({
                "source": hashlib.sha256(setup.overlay_source(self.wiring).encode()).hexdigest(),
                "binary": hashlib.sha256(binary.read_bytes()).hexdigest()}))
            commands = []

            def run(command, **kwargs):
                commands.append(command)
                return SimpleNamespace(returncode=0, stdout="ip pn")

            async def bluetooth():
                pass

            with patch.object(setup, "BOOT", boot), patch.object(setup, "OVERLAY_RECORD", record), \
                    patch.object(setup, "awaiting_reboot", return_value=False), \
                    patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                    patch.object(setup, "check_cec"), patch.object(setup, "run", side_effect=run), \
                    patch.object(setup.glob, "glob", return_value=["/dev/gpiomem0"]), \
                    patch.object(setup.os, "access", return_value=True), \
                    patch.object(setup, "check_bluetooth", side_effect=bluetooth), \
                    patch.object(setup, "bluetooth_experimental", return_value=False):
                with self.assertRaisesRegex(ValueError, "--experimental"):
                    setup.check_ready(self.wiring)
            self.assertFalse(any("setup_matter.py" in str(part) for command in commands for part in command))
            # With BlueZ ready, the link-drop interpreter is checked next.
            commands.clear()
            with patch.object(setup, "BOOT", boot), patch.object(setup, "OVERLAY_RECORD", record), \
                    patch.object(setup, "awaiting_reboot", return_value=False), \
                    patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                    patch.object(setup, "check_cec"), patch.object(setup, "run", side_effect=run), \
                    patch.object(setup.glob, "glob", return_value=["/dev/gpiomem0"]), \
                    patch.object(setup.os, "access", return_value=True), \
                    patch.object(setup, "check_bluetooth", side_effect=bluetooth), \
                    patch.object(setup, "bluetooth_experimental", return_value=True), \
                    patch.object(setup, "check_hci_python", side_effect=ValueError("link-drop interpreter")):
                with self.assertRaisesRegex(ValueError, "link-drop interpreter"):
                    setup.check_ready(self.wiring)
            self.assertFalse(any("setup_matter.py" in str(part) for command in commands for part in command))

    def test_readiness_checks_runtime_and_usb_inventory_before_button_controls(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            boot, record = root / "boot", root / "overlay.json"
            (boot / "overlays").mkdir(parents=True)
            (boot / "config.txt").write_text(setup.boot_config("", self.wiring))
            binary = boot / "overlays/amity-harness.dtbo"
            binary.write_bytes(b"compiled overlay")
            record.write_text(json.dumps({
                "source": hashlib.sha256(setup.overlay_source(self.wiring).encode()).hexdigest(),
                "binary": hashlib.sha256(binary.read_bytes()).hexdigest()}))
            commands = []

            def run(command, **kwargs):
                commands.append(command)
                if "amity_harness.usb" in command:
                    raise subprocess.CalledProcessError(1, command)
                return SimpleNamespace(returncode=0, stdout="")

            with patch.object(setup, "BOOT", boot), patch.object(setup, "OVERLAY_RECORD", record), \
                    patch.object(setup, "awaiting_reboot", return_value=False), \
                    patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                    patch.object(setup, "check_cec"), patch.object(setup, "run", side_effect=run), \
                    patch.object(setup.os, "open", side_effect=AssertionError("Do not open serial devices")):
                with self.assertRaises(subprocess.CalledProcessError):
                    setup.check_ready(self.wiring)
            self.assertEqual(commands, [
                [sys.executable, "-B", str(setup.HARNESS / "setup_runtime.py"), "--verify-installed"],
                [str(setup.HARNESS.parent / ".harness-python/bin/python"), "-B", "-m", "amity_harness.usb",
                 "--check", "--wiring", str(self.wiring.source)]])

    def test_readiness_requires_a_private_wifi_passphrase_without_printing_it(self):
        valid = {"wifi_ssid": "bench", "wifi_password": "secret passphrase",
                 "matter_pin_code": 20202021, "matter_discriminator": 3840}
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "enrollment.json"
            with patch("amity_harness.enrollment.DEFAULT_CREDENTIALS", str(path)):
                with self.assertRaisesRegex(ValueError, "passphrase"):
                    setup.check_enrollment_credentials()
                for password in ("5ec4e7" * 10 + "abcd", "", "secret"):
                    with self.subTest(password=password):
                        path.write_text(json.dumps({**valid, "wifi_password": password}))
                        path.chmod(0o600)
                        with self.assertRaisesRegex(ValueError, "passphrase") as failure:
                            setup.check_enrollment_credentials()
                        self.assertNotIn("secret", str(failure.exception))
                path.write_text(json.dumps(valid))
                path.chmod(0o644)
                with self.assertRaisesRegex(ValueError, "0600"):
                    setup.check_enrollment_credentials()
                path.chmod(0o600)
                setup.check_enrollment_credentials()

    def test_as_user_refreshes_groups_and_sets_the_harness_environment(self):
        with patch.object(setup.os, "geteuid", return_value=0), patch.object(setup, "run") as run:
            setup.as_user(self.account, ["pinctrl", "get", "4"], capture_output=True)
        command = run.call_args.args[0]
        self.assertEqual(command[:5], ["runuser", "-u", "bench", "--", "env"])
        self.assertIn("HOME=/home/bench", command)
        self.assertIn("USER=bench", command)
        self.assertIn("LOGNAME=bench", command)
        self.assertIn("PYTHONDONTWRITEBYTECODE=1", command)
        self.assertIn("PYTHONPATH=" + str(setup.HARNESS), command)
        self.assertEqual(command[-3:], ["pinctrl", "get", "4"])
        self.assertEqual(run.call_args.kwargs, {"capture_output": True})

    def test_ready_rejects_stale_boot_settings_source_or_binary_before_hardware(self):
        for stale in ("boot", "source", "binary"):
            with self.subTest(stale=stale), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                boot, record = root / "boot", root / "overlay.json"
                (boot / "overlays").mkdir(parents=True)
                configuration = setup.boot_config("", self.wiring)
                (boot / "config.txt").write_text(configuration)
                binary = boot / "overlays/amity-harness.dtbo"
                binary.write_bytes(b"original compiled overlay")
                expected = {"source": hashlib.sha256(setup.overlay_source(self.wiring).encode()).hexdigest(),
                            "binary": hashlib.sha256(binary.read_bytes()).hexdigest()}
                if stale == "boot":
                    (boot / "config.txt").write_text(configuration.replace("dtoverlay=amity-harness", "dtoverlay=other"))
                elif stale == "source":
                    expected["source"] = "0" * 64
                else:
                    binary.write_bytes(b"changed compiled overlay")
                record.write_text(json.dumps(expected))
                with patch.object(setup, "BOOT", boot), patch.object(setup, "OVERLAY_RECORD", record), \
                        patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                        patch.object(setup, "check_cec") as cec, patch.object(setup, "run") as run:
                    with self.assertRaisesRegex(ValueError, "boot wiring|CEC overlay"):
                        setup.check_ready(self.wiring)
                cec.assert_not_called()
                run.assert_not_called()

    def test_ready_with_matching_record_advances_to_hardware(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            boot, record = root / "boot", root / "overlay.json"
            (boot / "overlays").mkdir(parents=True)
            (boot / "config.txt").write_text(setup.boot_config("", self.wiring))
            binary = boot / "overlays/amity-harness.dtbo"
            binary.write_bytes(b"compiled overlay")
            record.write_text(json.dumps({
                "source": hashlib.sha256(setup.overlay_source(self.wiring).encode()).hexdigest(),
                "binary": hashlib.sha256(binary.read_bytes()).hexdigest()}))
            with patch.object(setup, "BOOT", boot), patch.object(setup, "OVERLAY_RECORD", record), \
                    patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                    patch.object(setup, "check_cec", side_effect=RuntimeError("hardware reached")) as cec:
                with self.assertRaisesRegex(RuntimeError, "hardware reached"):
                    setup.check_ready(self.wiring)
            cec.assert_called_once_with(self.wiring)

    def test_pending_reboot_blocks_check_without_probes_or_marker_changes(self):
        with tempfile.TemporaryDirectory() as directory:
            record, boot_id = Path(directory) / "pending", Path(directory) / "boot-id"
            record.write_text("original-boot\n")
            boot_id.write_text("original-boot\n")
            with patch.object(setup, "REBOOT_RECORD", record), patch.object(setup, "BOOT_ID", boot_id), \
                    patch.object(setup.os, "geteuid", return_value=self.account.pw_uid), \
                    patch.object(setup, "overlay_source") as source, \
                    patch.object(setup, "check_cec") as cec, patch.object(setup, "run") as run:
                self.assertTrue(setup.awaiting_reboot())
                with self.assertRaisesRegex(ValueError, "Reboot required"):
                    setup.check_ready(self.wiring)
                self.assertEqual(record.read_text(), "original-boot\n")
                boot_id.write_text("new-boot\n")
                self.assertFalse(setup.awaiting_reboot())
                self.assertEqual(record.read_text(), "original-boot\n")
            source.assert_not_called()
            cec.assert_not_called()
            run.assert_not_called()

    def test_install_rerun_preserves_pending_reboot_until_postboot_readiness_succeeds(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            boot, record, boot_id = root / "boot", root / "pending", root / "boot-id"
            boot.mkdir()
            (boot / "config.txt").write_text("[all]\n")
            boot_id.write_text("original-boot\n")
            real_write = setup.write_file

            def write(path, content, **kwargs):
                path = Path(path)
                if str(path).startswith("/etc/"):
                    path = root / "system" / path.relative_to("/")
                return real_write(path, content, **kwargs)

            def run(command, **kwargs):
                if command[0] == "dtc":
                    Path(command[command.index("-o") + 1]).write_bytes(b"compiled overlay")
                return SimpleNamespace(returncode=0, stdout="")

            with patch.object(setup, "BOOT", boot), \
                    patch.object(setup, "OVERLAY_RECORD", root / "overlay.json"), \
                    patch.object(setup, "REBOOT_RECORD", record), patch.object(setup, "BOOT_ID", boot_id), \
                    patch.object(setup, "run", side_effect=run), \
                    patch.object(setup, "write_file", side_effect=write), \
                    patch.object(setup, "retire_followers"), patch.object(setup, "configure_access"), \
                    patch.object(setup, "install_actions_runner"), patch.object(setup, "maintain_runner"), \
                    patch("amity_harness.pi_cec_driver.ensure_driver", return_value=False), \
                    patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)) as as_user, \
                    redirect_stdout(io.StringIO()):
                self.assertEqual(setup.install(self.account, self.wiring), setup.REBOOT_REQUIRED)
                self.assertEqual(record.read_text(), "original-boot\n")
                self.assertEqual(setup.install(self.account, self.wiring), setup.REBOOT_REQUIRED)
                self.assertEqual(record.read_text(), "original-boot\n")
                self.assertFalse(any("--check" in call.args[1] for call in as_user.call_args_list))

                boot_id.write_text("new-boot\n")
                self.assertFalse(setup.awaiting_reboot())

                def failed_readiness(account, command, **kwargs):
                    if "--check" in command:
                        raise subprocess.CalledProcessError(1, command)
                    return SimpleNamespace(returncode=0)

                as_user.side_effect = failed_readiness
                with self.assertRaises(subprocess.CalledProcessError):
                    setup.install(self.account, self.wiring)
                self.assertTrue(record.exists())
                as_user.side_effect = None
                self.assertEqual(setup.install(self.account, self.wiring), 0)
                self.assertFalse(record.exists())
                self.assertEqual(as_user.call_args.args[1][-2:], ["--check", "--without-credentials"])

    def test_atomic_write_retains_original_backup_and_repairs_unchanged_permissions(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "configuration"
            target.write_text("original")
            self.assertTrue(setup.write_file(target, "first", mode=0o440, backup=True))
            backup = target.with_name("configuration.before-amity-harness")
            self.assertEqual(backup.read_text(), "original")
            self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o440)
            target.chmod(0o644)
            inode = target.stat().st_ino
            self.assertFalse(setup.write_file(target, "first", mode=0o440, backup=True))
            self.assertEqual(target.stat().st_ino, inode)
            self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o440)
            self.assertTrue(setup.write_file(target, "second", mode=0o440, backup=True))
            self.assertEqual(target.read_text(), "second")
            self.assertEqual(backup.read_text(), "original")
            self.assertEqual({item.name for item in target.parent.iterdir()}, {target.name, backup.name})

    def _check_cec(self, devices, *, open_error=None):
        """Supply Linux adapter identities/capabilities while retaining real checks."""
        paths = ["/dev/cec" + str(index) for index in range(len(devices))]
        claims = []

        def ioctl(fd, direction, number, caps):
            if number == 9:
                self.assertEqual(direction, 1)
                self.assertEqual(caps.value, 0x32)
                claims.append(fd)
                return caps
            self.assertEqual((direction, number), (3, 0))
            driver, name, capabilities, addresses = devices[fd]
            caps.driver = driver.encode()
            caps.name = name.encode()
            caps.capabilities = capabilities
            caps.available_log_addrs = addresses
            return caps

        with patch.object(setup.glob, "glob", return_value=paths), \
                patch.object(setup.os, "open", side_effect=open_error or range(len(paths))) as opened, \
                patch.object(setup.os, "close") as closed, \
                patch.object(setup.fcntl, "flock") as locked, \
                patch("amity_harness.cec._ioctl", side_effect=ioctl):
            setup.check_cec(self.wiring)
        self.assertEqual(len(claims), sum(item[0] == "cec-gpio" for item in devices))
        return opened, closed, locked

    def test_cec_readiness_accepts_every_wire_without_numbering_assumptions(self):
        devices = [("cec-gpio", f"cec@{pin}", 0x0f, 4) for pin in reversed(self.wiring.cec.values())]
        devices.insert(0, ("vc4_hdmi", "HDMI", 0x0f, 1))
        opened, closed, locked = self._check_cec(devices)
        self.assertEqual(opened.call_count, len(devices))
        self.assertEqual(closed.call_count, len(devices))
        self.assertEqual(locked.call_count, len(self.wiring.cec))

    def test_cec_readiness_rejects_missing_duplicate_unexpected_and_incapable_adapters(self):
        valid = [("cec-gpio", f"cec@{pin}", 0x0f, 4) for pin in self.wiring.cec.values()]
        cases = [(valid[:-1], "missing"), (valid + valid[:1], "duplicate"),
                 (valid + [("cec-gpio", "cec@999", 0x0f, 4)], "Unexpected"),
                 ([("cec-gpio", valid[0][1], 0x07, 4)] + valid[1:], "capabilities"),
                 ([("cec-gpio", valid[0][1], 0x0f, 1)] + valid[1:], "capabilities")]
        for devices, message in cases:
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message):
                self._check_cec(devices)

    def test_cec_readiness_rejects_inaccessible_device(self):
        with self.assertRaises(PermissionError):
            self._check_cec([("cec-gpio", "cec@23", 0x0f, 4)], open_error=PermissionError("denied"))

    def test_cec_readiness_releases_descriptor_if_claim_is_busy(self):
        with patch.object(setup.glob, "glob", return_value=["/dev/cec0"]), \
                patch.object(setup.os, "open", return_value=7), \
                patch.object(setup.os, "close") as closed, \
                patch.object(setup.fcntl, "flock", side_effect=BlockingIOError("busy")), \
                patch("amity_harness.cec._ioctl", return_value=SimpleNamespace(
                    driver=b"cec-gpio", name=f"cec@{next(iter(self.wiring.cec.values()))}".encode(),
                    capabilities=0x0f, available_log_addrs=4)):
            with self.assertRaises(BlockingIOError):
                setup.check_cec(self.wiring)
        closed.assert_called_once_with(7)

    def test_cec_readiness_releases_descriptor_when_kernel_exclusive_claim_is_denied(self):
        first_pin = next(iter(self.wiring.cec.values()))

        def ioctl(fd, direction, number, value):
            if number == 0:
                return SimpleNamespace(driver=b"cec-gpio", name=f"cec@{first_pin}".encode(),
                                       capabilities=0x0f, available_log_addrs=4)
            self.assertEqual((fd, direction, number, value.value), (7, 1, 9, 0x32))
            raise OSError(errno.EBUSY, "CEC follower already active")

        with patch.object(setup.glob, "glob", return_value=["/dev/cec0"]), \
                patch.object(setup.os, "open", return_value=7), \
                patch.object(setup.os, "close") as closed, \
                patch.object(setup.fcntl, "flock"), \
                patch("amity_harness.cec._ioctl", side_effect=ioctl):
            with self.assertRaises(OSError) as raised:
                setup.check_cec(self.wiring)
        self.assertEqual(raised.exception.errno, errno.EBUSY)
        closed.assert_called_once_with(7)


class BenchCredentialAndRunnerTests(unittest.TestCase):
    ENROLLMENT = {"wifi_ssid": "bench", "wifi_password": "bench passphrase",
                  "matter_pin_code": 20202021, "matter_discriminator": 3840}

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        base = Path(self.directory.name)
        self.home, self.root = base / "home", base / "amity" / "esp32"
        self.home.mkdir()
        harness = patch.object(setup, "HARNESS", self.root / "cec-harness")
        harness.start()
        self.addCleanup(harness.stop)
        self.account = SimpleNamespace(pw_name="bench", pw_dir=str(self.home), pw_uid=1001, pw_gid=1001)

    @staticmethod
    def answers(*values):
        """A prompt stub that records each prompt and returns queued answers."""
        queue, prompts = list(values), []

        def ask(prompt):
            prompts.append(prompt)
            return queue.pop(0)
        ask.prompts = prompts
        ask.queue = queue
        return ask

    def test_github_origin_parsing_accepts_ssh_and_https_forms_only(self):
        for url in ("git@github.com:owner/amity-esp32.git", "git@github.com:owner/amity-esp32",
                    "ssh://git@github.com/owner/amity-esp32.git", "https://github.com/owner/amity-esp32.git\n",
                    "https://github.com/owner/amity-esp32/"):
            with self.subTest(url=url):
                self.assertEqual(setup.github_repository(url), "owner/amity-esp32")
        for url in ("git@gitlab.com:owner/repo.git", "https://example.com/owner/repo", "owner/repo", ""):
            with self.subTest(url=url):
                self.assertIsNone(setup.github_repository(url))
        self.assertEqual(setup.repository_argument("owner/amity-esp32"), "owner/amity-esp32")
        for value in ("owner", "owner/repo.git", "owner/repo/extra", "https://github.com/owner/repo"):
            with self.subTest(value=value), self.assertRaises(setup.argparse.ArgumentTypeError):
                setup.repository_argument(value)

    def test_local_deploy_replaces_sources_without_installing(self):
        source = self.root.parent / "checkout" / "cec-harness"
        (source / "amity_harness").mkdir(parents=True)
        (source / "run.py").write_text("new")
        (source / "amity_harness/__init__.py").write_text("new")
        target = self.root.parent / "installed"
        (target / "cec-harness/unit_tests").mkdir(parents=True)
        (target / "cec-harness/unit_tests/test_removed.py").write_text("old")
        (target / "test-results").mkdir()
        (target / "test-results/kept.json").write_text("kept")
        with patch.object(setup, "HARNESS", source), patch.object(setup.os, "geteuid", return_value=1001), \
                patch.object(setup, "validate_platform") as platform_check, \
                patch.object(setup, "install") as install, redirect_stdout(io.StringIO()):
            self.assertEqual(setup.main(["--deploy", str(target)]), 0)
        platform_check.assert_not_called()
        install.assert_not_called()
        self.assertEqual({str(path.relative_to(target)) for path in target.rglob("*") if path.is_file()},
                         {"cec-harness/run.py", "cec-harness/amity_harness/__init__.py", "test-results/kept.json"})

    def test_local_deploy_rejects_root_relative_paths_and_other_operations(self):
        for argv, euid in ((["--deploy", "relative/root"], 1001), (["--deploy", "/tmp/root"], 0),
                           (["--deploy", "/tmp/root", "--host", "bench@new-harness.local"], 1001),
                           (["--deploy", "/tmp/root", "--check"], 1001),
                           (["--without-credentials"], 1001)):
            with self.subTest(argv=argv), patch.object(setup.os, "geteuid", return_value=euid), \
                    patch.object(setup.subprocess, "run") as deploy, patch.object(setup, "remote") as remote, \
                    redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                self.assertEqual(setup.main(argv), 1)
            deploy.assert_not_called()
            remote.assert_not_called()

    def test_credential_status_lists_missing_files_and_runner_state(self):
        files = setup.credential_files(self.root, self.home)
        self.assertEqual({key: str(path) for key, path in files.items()}, {
            "admin:amity-dut": str(self.root / "test-results/credentials/amity-dut.json"),
            "enrollment:amity-dut": str(self.home / ".config/amity-harness/enrollment.json"),
            "admin:amity-dut-4": str(self.root / "test-results/credentials/amity-dut-4.json"),
            "enrollment:amity-dut-4": str(self.root / "test-results/credentials/amity-dut-4-enrollment.json")})
        files["admin:amity-dut"].parent.mkdir(parents=True)
        files["admin:amity-dut"].write_text("{}")
        runner = self.home / "actions-runner"
        self.assertEqual(setup.credential_status(self.home, True),
                         {"missing": ["enrollment:amity-dut", "admin:amity-dut-4", "enrollment:amity-dut-4"],
                          "runner": "absent"})
        runner.mkdir()
        (runner / "config.sh").write_text("")
        self.assertEqual(setup.credential_status(self.home, True)["runner"], "unregistered")
        (runner / ".runner").write_text("{}")
        self.assertEqual(setup.credential_status(self.home, True)["runner"], "registered")
        self.assertEqual(setup.credential_status(self.home, False)["runner"], "disabled")

    def test_stored_credentials_are_private_new_files_and_existing_files_are_kept(self):
        files = setup.credential_files(self.root, self.home)
        files["admin:amity-dut"].parent.mkdir(parents=True)
        files["admin:amity-dut"].write_text("previous")
        values = {"admin:amity-dut": {"admin_password": "replaced"},
                  "admin:amity-dut-4": {"admin_password": "initial password"},
                  "enrollment:amity-dut": self.ENROLLMENT,
                  "enrollment:amity-dut-4": {**self.ENROLLMENT, "matter_discriminator": 1234}}
        with redirect_stdout(io.StringIO()) as output:
            setup.store_credentials(values, self.home)
        self.assertNotIn("initial password", output.getvalue())
        self.assertEqual(files["admin:amity-dut"].read_text(), "previous")
        self.assertEqual(json.loads(files["admin:amity-dut-4"].read_text()), {"admin_password": "initial password"})
        self.assertEqual(json.loads(files["enrollment:amity-dut"].read_text()), self.ENROLLMENT)
        self.assertEqual(json.loads(files["enrollment:amity-dut-4"].read_text())["matter_discriminator"], 1234)
        for key in ("admin:amity-dut-4", "enrollment:amity-dut", "enrollment:amity-dut-4"):
            self.assertEqual(stat.S_IMODE(files[key].stat().st_mode), 0o600)
        for directory in (self.home / ".config", self.home / ".config/amity-harness"):
            self.assertEqual(stat.S_IMODE(directory.stat().st_mode), 0o700)
        self.assertFalse(any(path.name.startswith(".amity-") for path in files["admin:amity-dut"].parent.iterdir()))
        # The readers accept what setup writes.
        with patch("amity_harness.enrollment.DEFAULT_CREDENTIALS", str(files["enrollment:amity-dut"])):
            setup.check_enrollment_credentials()

    def test_invalid_or_unknown_credentials_write_nothing(self):
        for values in ({"enrollment:amity-dut": {**self.ENROLLMENT, "wifi_password": "short"},
                        "admin:amity-dut": {"admin_password": "valid"}},
                       {"admin:amity-dut": {"admin_password": ""}},
                       {"admin:amity-dut": {"admin_password": "valid", "extra": 1}},
                       {"admin:amity-dut-2": {"admin_password": "valid"}}, ["admin:amity-dut"]):
            with self.subTest(values=values), self.assertRaises(ValueError):
                setup.store_credentials(values, self.home)
        self.assertFalse((self.root / "test-results").exists())
        self.assertFalse((self.home / ".config").exists())

    def test_store_dispatch_reads_stdin_as_the_harness_account_only(self):
        document = json.dumps({"admin:amity-dut": {"admin_password": "from stdin"}})
        with patch.object(setup.os, "geteuid", return_value=0), patch.object(setup, "store_credentials") as store, \
                redirect_stderr(io.StringIO()):
            self.assertEqual(setup.main(["--store-credentials"]), 1)
        store.assert_not_called()
        with patch.object(setup.os, "geteuid", return_value=1001), patch.object(setup.sys, "stdin", io.StringIO(document)), \
                patch.object(setup, "store_credentials") as store:
            self.assertEqual(setup.main(["--store-credentials"]), 0)
        self.assertEqual(store.call_args.args[0], json.loads(document))

    def test_prompts_ask_wifi_once_confirm_secrets_and_never_echo_them(self):
        ask = self.answers("bench", "3840", "1234")
        secret = self.answers("admin one", "admin one",
                              "short",                                # rejected before its repeat
                              "bench passphrase", "other passphrase",  # mismatched repeat
                              "bench passphrase", "bench passphrase",
                              "20202021", "20202021",
                              "secret four", "secret four",
                              "12ab", "20202022", "20202022")
        missing = ["admin:amity-dut", "enrollment:amity-dut", "admin:amity-dut-4", "enrollment:amity-dut-4"]
        with redirect_stdout(io.StringIO()) as output:
            values = setup.collect_credentials(missing, ask=ask, ask_secret=secret)
        self.assertEqual(values, {
            "admin:amity-dut": {"admin_password": "admin one"},
            "enrollment:amity-dut": self.ENROLLMENT,
            "admin:amity-dut-4": {"admin_password": "secret four"},
            "enrollment:amity-dut-4": {**self.ENROLLMENT, "matter_pin_code": 20202022, "matter_discriminator": 1234}})
        self.assertEqual(sum("Wi-Fi network name" in prompt for prompt in ask.prompts), 1)
        self.assertEqual(sum(prompt.startswith("Bench Wi-Fi passphrase") for prompt in secret.prompts), 3)
        self.assertEqual(ask.queue + secret.queue, [])
        printed = output.getvalue()
        self.assertIn("passphrase", printed)
        self.assertIn("The entries differ", printed)
        self.assertIn("Enter a whole number", printed)
        for value in ("admin one", "short", "bench passphrase", "other passphrase", "20202021", "12ab"):
            self.assertNotIn(value, printed)

    def test_prompts_ask_only_for_missing_entries_and_cancel_cleanly(self):
        ask, secret = self.answers(), self.answers("only admin", "only admin")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(setup.collect_credentials(["admin:amity-dut-4"], ask=ask, ask_secret=secret),
                             {"admin:amity-dut-4": {"admin_password": "only admin"}})
        self.assertEqual(ask.prompts, [])

        def closed(prompt):
            raise EOFError
        with self.assertRaisesRegex(ValueError, "cancelled"):
            setup.collect_credentials(["admin:amity-dut"], ask=closed, ask_secret=closed)

    def test_finish_registers_a_runner_once_a_token_is_entered(self):
        registered, stored = [], []
        status = {"missing": ["admin:amity-dut"], "runner": "unregistered"}
        secret = self.answers("admin", "admin", "  AAAATOKEN1234  ")
        with redirect_stdout(io.StringIO()) as output:
            setup.finish(status, lambda: "owner/amity-esp32", store=stored.append,
                         register=lambda repository, token: registered.append((repository, token)),
                         interactive=True, ask=self.answers(), ask_secret=secret)
        self.assertEqual(stored, [{"admin:amity-dut": {"admin_password": "admin"}}])
        self.assertEqual(registered, [("owner/amity-esp32", "AAAATOKEN1234")])
        printed = output.getvalue()
        self.assertIn("https://github.com/owner/amity-esp32/settings/actions/runners/new", printed)
        self.assertIn("Require approval for all external contributors", printed)
        self.assertNotIn("AAAATOKEN1234", printed)
        self.assertNotIn("not registered", printed)

    def test_finish_without_a_terminal_or_token_only_reports_what_remains(self):
        status = {"missing": ["enrollment:amity-dut"], "runner": "unregistered"}
        repository = unittest.mock.Mock(return_value="owner/amity-esp32")
        with redirect_stdout(io.StringIO()) as output:
            setup.finish(status, repository, store=self.fail, register=self.fail, interactive=False)
        self.assertIn("Missing private credentials: enrollment:amity-dut", output.getvalue())
        self.assertIn("runner is not registered", output.getvalue())
        repository.assert_not_called()
        with redirect_stdout(io.StringIO()) as output:
            setup.finish({"missing": [], "runner": "unregistered"}, repository, store=self.fail,
                         register=self.fail, interactive=True, ask_secret=self.answers(""))
        self.assertIn("runner is not registered", output.getvalue())
        with redirect_stdout(io.StringIO()), self.assertRaisesRegex(ValueError, "--github-repo"):
            setup.finish({"missing": [], "runner": "unregistered"}, lambda: None, store=self.fail,
                         register=self.fail, interactive=True)

    def test_remote_finish_sends_secrets_only_on_ssh_stdin(self):
        calls = []

        def run(command, **kwargs):
            calls.append((command, kwargs.get("input")))
            if command[-1].endswith("--credential-status"):
                return SimpleNamespace(returncode=0, stdout=json.dumps(
                    {"missing": ["admin:amity-dut"], "runner": "unregistered"}))
            return SimpleNamespace(returncode=0, stdout="")

        ssh = setup.ssh_command("bench@new-harness.local")
        command = ["python3", "-B", "/home/bench/amity/esp32/cec-harness/setup.py"]
        args = setup.argparse.Namespace(no_github_runner=False, github_repo="owner/amity-esp32")
        with patch.object(setup, "run", side_effect=run), \
                patch.object(setup.sys.stdin, "isatty", return_value=True), \
                patch.object(setup.getpass, "getpass", side_effect=["admin secret", "admin secret", "TOKEN123456"]), \
                redirect_stdout(io.StringIO()):
            self.assertEqual(setup.finish_remote(ssh, command, args), 0)
        remote = [call[0][-1] for call in calls]
        self.assertEqual(remote, [
            "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --credential-status",
            "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --store-credentials",
            "sudo -n python3 -B /home/bench/amity/esp32/cec-harness/setup.py --register-runner owner/amity-esp32",
            "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --check"])
        self.assertEqual(json.loads(calls[1][1]), {"admin:amity-dut": {"admin_password": "admin secret"}})
        self.assertEqual(calls[2][1], "TOKEN123456\n")
        self.assertFalse(any(secret in " ".join(call[0]) for call in calls for secret in ("admin secret", "TOKEN123456")))
        self.assertTrue(all("StrictHostKeyChecking=yes" in call[0] for call in calls))

    def test_runner_registration_passes_the_token_only_in_the_environment(self):
        runner = self.home / "actions-runner"
        runner.mkdir()
        (runner / "config.sh").write_text("")
        with patch.object(setup, "as_user") as as_user, patch.object(setup, "maintain_runner") as maintain, \
                patch.object(setup.socket, "gethostname", return_value="amity-harness"), \
                redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(ValueError, "token is required"):
                setup.register_runner(self.account, "owner/amity-esp32", "")
            setup.register_runner(self.account, "owner/amity-esp32", "TOKEN123456")
        command, kwargs = as_user.call_args.args[1], as_user.call_args.kwargs
        self.assertEqual(command, [str(runner / "config.sh"), "--unattended", "--url",
                                   "https://github.com/owner/amity-esp32", "--labels", "amity-bench",
                                   "--name", "amity-harness", "--replace"])
        self.assertNotIn("TOKEN123456", " ".join(command))
        self.assertEqual(kwargs["env"]["ACTIONS_RUNNER_INPUT_TOKEN"], "TOKEN123456")
        self.assertEqual(kwargs["cwd"], runner)
        maintain.assert_called_once_with(self.account)
        (runner / ".runner").write_text("{}")
        as_user.reset_mock()
        with patch.object(setup, "as_user") as as_user, patch.object(setup, "maintain_runner"):
            setup.register_runner(self.account, "owner/amity-esp32", "")
        as_user.assert_not_called()

    def test_register_dispatch_requires_root_and_reads_the_token_from_stdin(self):
        with patch.object(setup.os, "geteuid", return_value=1001), patch.object(setup, "register_runner") as register, \
                redirect_stderr(io.StringIO()):
            self.assertEqual(setup.main(["--register-runner", "owner/amity-esp32"]), 1)
        register.assert_not_called()
        with patch.object(setup.os, "geteuid", return_value=0), patch.object(setup.sys, "stdin", io.StringIO("TOKEN\n")), \
                patch.object(setup, "account_for", return_value=self.account), \
                patch.object(setup, "register_runner") as register:
            self.assertEqual(setup.main(["--register-runner", "owner/amity-esp32"]), 0)
        register.assert_called_once_with(self.account, "owner/amity-esp32", "TOKEN")

    def test_runner_service_is_installed_once_and_restarted_only_when_the_root_changes(self):
        runner = self.home / "actions-runner"
        runner.mkdir()
        (runner / ".runner").write_text("{}")
        (runner / ".env").write_text("LANG=C.UTF-8\n")
        with patch.object(setup, "run") as run, patch.object(setup.os, "chown") as chown:
            setup.maintain_runner(self.account)
            self.assertEqual([call.args[0] for call in run.call_args_list],
                             [[str(runner / "svc.sh"), "install", "bench"], [str(runner / "svc.sh"), "start"]])
            self.assertTrue(all(call.kwargs["cwd"] == runner for call in run.call_args_list))
            self.assertEqual((runner / ".env").read_text(), f"LANG=C.UTF-8\nAMITY_HARNESS_ROOT={self.root}\n")
            chown.assert_called_with(runner / ".env", 1001, 1001)
            unit = "actions.runner.owner-amity-esp32.amity-harness.service"
            (runner / ".service").write_text(unit + "\n")
            run.reset_mock()
            setup.maintain_runner(self.account)
            run.assert_called_once_with(["systemctl", "start", unit])
            run.reset_mock()
            with patch.object(setup, "HARNESS", self.root.parent / "moved" / "cec-harness"):
                setup.maintain_runner(self.account)
            run.assert_called_once_with(["systemctl", "restart", unit])
            self.assertEqual((runner / ".env").read_text(),
                             f"LANG=C.UTF-8\nAMITY_HARNESS_ROOT={self.root.parent / 'moved'}\n")
            (runner / ".service").write_text("evil.service; reboot\n")
            with self.assertRaisesRegex(ValueError, "service name"):
                setup.maintain_runner(self.account)
        (runner / ".runner").unlink()
        with patch.object(setup, "run") as run:
            setup.maintain_runner(self.account)
        run.assert_not_called()

    def test_runner_download_must_match_the_pinned_checksum_before_unpacking(self):
        payload = b"runner archive"
        with patch.object(setup.urllib.request, "urlopen", return_value=io.BytesIO(payload)), \
                patch.object(setup, "as_user") as as_user, patch.object(setup, "run") as run, \
                redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(ValueError, "checksum"):
                setup.install_actions_runner(self.account)
        as_user.assert_not_called()
        run.assert_not_called()
        runner = self.home / "actions-runner"

        def unpack(account, command, **kwargs):
            if command[0] == "mkdir":
                runner.mkdir(parents=True, exist_ok=True)
            elif command[0] == "tar":
                self.assertEqual(Path(command[2]).read_bytes(), payload)
                (runner / "config.sh").write_text("")
            return SimpleNamespace(returncode=0)

        with patch.object(setup, "RUNNER_SHA256", hashlib.sha256(payload).hexdigest()), \
                patch.object(setup.urllib.request, "urlopen", side_effect=lambda *args, **kwargs: io.BytesIO(payload)) \
                as download, patch.object(setup, "as_user", side_effect=unpack) as as_user, \
                patch.object(setup, "run") as run, patch.object(setup.os, "chown"), redirect_stdout(io.StringIO()):
            self.assertTrue(setup.install_actions_runner(self.account))
            self.assertEqual([call.args[1][:2] for call in as_user.call_args_list],
                             [["mkdir", "-p"], ["tar", "-xzf"]])
            self.assertEqual(as_user.call_args.args[1][-2:], ["-C", str(runner)])
            run.assert_called_once_with([str(runner / "bin/installdependencies.sh")])
            # A current unpacked release, or any registered runner, is left alone.
            self.assertFalse(setup.install_actions_runner(self.account))
            (runner / setup.RUNNER_MARKER).write_text("older\n")
            (runner / ".runner").write_text("{}")
            self.assertFalse(setup.install_actions_runner(self.account))
            self.assertEqual(download.call_count, 1)

    def test_install_skips_the_runner_when_disabled(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory)
            (boot / "config.txt").write_text("[all]\n")

            def run(command, **kwargs):
                if command[0] == "dtc":
                    Path(command[command.index("-o") + 1]).write_bytes(b"compiled overlay")
                return SimpleNamespace(returncode=0, stdout="")

            for enabled in (True, False):
                with self.subTest(enabled=enabled), patch.object(setup, "BOOT", boot), \
                        patch.object(setup, "run", side_effect=run), \
                        patch.object(setup, "write_file", return_value=False), \
                        patch.object(setup, "retire_followers"), patch.object(setup, "configure_access"), \
                        patch.object(setup, "install_actions_runner") as runner, \
                        patch.object(setup, "maintain_runner") as maintain, \
                        patch("amity_harness.pi_cec_driver.ensure_driver", return_value=False), \
                        patch.object(setup, "awaiting_reboot", return_value=False), patch.object(setup.Path, "unlink"), \
                        patch.object(setup, "install_hci_python"), \
                        patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)), \
                        redirect_stdout(io.StringIO()):
                    self.assertEqual(setup.install(self.account, Wiring.from_markdown(), runner=enabled), 0)
                self.assertEqual(runner.call_count, int(enabled))
                self.assertEqual(maintain.call_count, int(enabled))

    def test_remote_installation_forwards_no_runner_and_check_options(self):
        commands = []

        def run(command, **kwargs):
            commands.append(command[-1])
            if len(commands) == 1:
                return SimpleNamespace(returncode=0, stdout='{"home":"/home/bench","boot":"original"}')
            if command[-1].endswith("--credential-status --no-github-runner"):
                return SimpleNamespace(returncode=0, stdout='{"missing": [], "runner": "disabled"}')
            return SimpleNamespace(returncode=0, stdout="")

        with patch.object(setup, "run", side_effect=run), patch.object(setup, "source_archive", return_value=b""), \
                patch.object(setup.subprocess, "run"), patch.object(setup.sys.stdin, "isatty", return_value=True), \
                redirect_stdout(io.StringIO()):
            self.assertEqual(setup.main(["--host", "bench@new-harness.local", "--no-github-runner"]), 0)
        self.assertIn("sudo -n python3 -B /home/bench/amity/esp32/cec-harness/setup.py --no-github-runner", commands)
        self.assertEqual(commands[-1], "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --check")
        commands.clear()
        with patch.object(setup, "run", side_effect=run):
            self.assertEqual(setup.main(["--host", "bench@new-harness.local", "--check", "--without-credentials"]), 0)
        self.assertEqual(commands[-1],
                         "python3 -B /home/bench/amity/esp32/cec-harness/setup.py --check --without-credentials")

    def test_local_installation_prompts_then_checks_as_the_harness_account(self):
        wiring = Wiring.from_markdown()
        with patch.object(setup, "validate_platform"), patch.object(setup.Wiring, "from_markdown", return_value=wiring), \
                patch.object(setup, "account_for", return_value=self.account), \
                patch.object(setup.os, "geteuid", return_value=0), \
                patch.object(setup, "install", return_value=0) as install, \
                patch.object(setup.sys.stdin, "isatty", return_value=True), \
                patch.object(setup.getpass, "getpass", side_effect=["admin", "admin"]), \
                patch.object(setup, "credential_status", return_value={"missing": ["admin:amity-dut"],
                                                                      "runner": "registered"}), \
                patch.object(setup, "as_user", return_value=SimpleNamespace(returncode=0)) as as_user, \
                redirect_stdout(io.StringIO()):
            self.assertEqual(setup.main([]), 0)
        install.assert_called_once_with(self.account, wiring, runner=True)
        store, check = as_user.call_args_list
        self.assertEqual(store.args[1][-1], "--store-credentials")
        self.assertEqual(json.loads(store.kwargs["input"]), {"admin:amity-dut": {"admin_password": "admin"}})
        self.assertEqual(check.args[1][-1], "--check")


if __name__ == "__main__":
    unittest.main()
