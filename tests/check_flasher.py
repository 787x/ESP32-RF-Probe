"""Unit tests for tools/flasher_core.py and merged-bin packaging helper."""
from __future__ import annotations

import asyncio
import hashlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import threading
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import flasher_core as fc  # noqa: E402
import package_release as pr  # noqa: E402


def _table():
    from flash_layout import EXPECTED
    entries = b"".join(struct.pack("<HBBII16sI", 0x50aa, *v, k.encode(), 0) for k,v in EXPECTED.items())
    digest = hashlib.md5(entries, usedforsecurity=False).digest()
    return (entries + b"\xeb\xeb" + b"\xff" * 14 + digest).ljust(3072, b"\xff")


def _make_app_image(project: str = "rf_probe", version: str = "0.5.0-rc3", size: int = 512) -> bytes:
    buf = bytearray(size)
    buf[0] = 0xE9
    struct.pack_into("<I", buf, 32, fc.ESP_APP_DESC_MAGIC)
    vb = version.encode("utf8")
    pb = project.encode("utf8")
    buf[48 : 48 + len(vb)] = vb
    buf[80 : 80 + len(pb)] = pb
    buf[1], buf[12], buf[23] = 1, 23, 1
    struct.pack_into("<II", buf, 24, 0x42000020, size - 80)
    checksum = 0xef
    for b in buf[32:size-48]:
        checksum ^= b
    buf[-33] = checksum
    buf[-32:] = hashlib.sha256(buf[:-32]).digest()
    return bytes(buf)


def _make_merged_image(project: str = "rf_probe", version: str = "0.5.0-rc3") -> bytes:
    app = _make_app_image(project, version, 512)
    buf = bytearray(0x20000 + len(app))
    buf[0x2000:0x8000] = _make_app_image().ljust(0x6000, b"\xff")
    buf[0x8000:0x9000] = _table().ljust(4096, b"\xff")
    buf[0x1d000:0x1f000] = b"\xff" * 8192
    buf[0x20000 : 0x20000 + len(app)] = app
    return bytes(buf)


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class FakeClient:
    """Async mock for tools/probe.py Client."""

    def __init__(self, state: dict):
        self.state = state

    async def __aenter__(self):
        return self

    async def __aexit__(self, *args):
        return False

    async def call(self, cmd: str, **params):
        self.state["calls"].append((cmd, params))
        if cmd == "status":
            return {"error": 0, "trusted": self.state.get("trusted", 0), "firmware": "0.5.0-rc3", "apBootstrap": self.state["bootstrap"]}
        if cmd == "cap":
            return {"commands": "status config patch validate time"}
        if cmd == "config":
            text = "\n".join(f"{k}={v}" for k, v in self.state["cfg"].items())
            return {"error": 0, "rev": self.state["rev"], "text": text}
        if cmd == "preset":
            return {
                "error": 0,
                "text": "wifi_monitor.enabled=1\nble_monitor.enabled=1\nieee802154.enabled=1\nstorage.compression=3",
            }
        if cmd == "time":
            self.state["trusted"] = 1
            return {"error": 0}
        if cmd == "validate":
            return {"error": 0}
        if cmd == "patch":
            for line in params["text"].splitlines():
                if "=" in line:
                    k, v = line.split("=", 1)
                    self.state["cfg"][k] = v
            self.state["rev"] += 1
            return {"error": 0, "rev": self.state["rev"]}
        if cmd == "ap.bootstrap":
            self.state["bootstrap"] = params["mode"]
            return {"error": 0}
        if cmd == "format":
            return {"error": 0}
        if cmd == "reboot":
            self.state["trusted"] = 0
            return {"error": 0}
        if cmd == "key":
            return {"error": 0, "key": self.state["key"]}
        raise AssertionError(f"unexpected cmd: {cmd}")


class FlasherCoreTests(unittest.TestCase):
    def test_push_destination_roundtrip(self):
        cfg = {"reporting.push": "1", "target.url": "mqtts://collector.example",
               "target.port": "8883", "target.topic": "probe/new"}
        state = dict(calls=[], bootstrap=0, rev=1, cfg=cfg)
        _, profile = fc.read_device_into_profile("mock", lambda _: FakeClient(state))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "profile.json"
            fc.save_template(profile, path)
            loaded = fc.load_template(path)
        self.assertFalse(fc.validate_profile(loaded))
        self.assertEqual({k: fc.build_patch_map(loaded)[k] for k in cfg}, cfg)
        for missing in fc.PUSH_TARGET:
            legacy = fc.SetupProfile(network_snapshot={k: v for k, v in cfg.items() if k != missing})
            self.assertTrue(fc.validate_profile(legacy))
            with self.assertRaises(ValueError):
                fc.build_patch_map(legacy)
        loaded.work_mode = "silent_usb"
        values = fc.build_patch_map(loaded)
        self.assertEqual(values["reporting.push"], "0")
        self.assertNotIn("target.url", values)

    def test_retry_after_failed_setup_uses_new_port(self):
        import flasher as ui
        try:
            root = ui.tk.Tk()
        except ui.tk.TclError as exc:
            self.skipTest(str(exc))
        root.withdraw()
        self.addCleanup(root.destroy)
        ports = [fc.PortInfo("COM6", "A")]
        with patch.object(ui, "list_usb_ports", side_effect=lambda: list(ports)), \
                patch.object(ui.messagebox, "showerror"), \
                patch.object(ui.threading.Thread, "start", lambda t: t.run()), \
                patch.object(ui, "flash_firmware", return_value="COM9"), \
                patch.object(ui, "provision_device", side_effect=RuntimeError("failed")) as setup:
            app = ui.FlasherApp(root)
            app.firmware = fc.FirmwareInfo(Path("test.bin"), "merged_bin", "1", "rf_probe", 1, "", True)
            ports[:] = [fc.PortInfo("COM9", "A")]
            app.on_start_all()
            root.update()
            app.on_apply_only()
            root.update()
            self.assertEqual([call.args[0] for call in setup.call_args_list], ["COM9", "COM9"])

    def test_metadata_before_erase(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(fc, "_run_subprocess") as runner:
            path = Path(tmp) / "merged.bin"
            path.write_bytes(_make_merged_image())
            fw = fc.inspect_firmware(path)
            for offset in (0x8066, 0x80d0, 0x1d006):
                data = bytearray(_make_merged_image())
                data[offset] ^= 1
                path.write_bytes(data)
                with self.assertRaises(ValueError):
                    fc.inspect_firmware(path)
                with self.assertRaises(ValueError):
                    fc._write_image("mock", fw, erase_nvs=True)
            runner.assert_not_called()

    def test_damage_rejected_before_erase(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(fc, "_run_subprocess") as runner:
            path = Path(tmp) / "merged.bin"
            data = _make_merged_image()
            path.write_bytes(data)
            fw = fc.inspect_firmware(path)
            for broken in (data[:-100], data + b"x", data[:-1] + bytes([data[-1] ^ 1])):
                path.write_bytes(broken)
                with self.assertRaises(ValueError):
                    fc._write_image("mock", fw, erase_nvs=True)
            runner.assert_not_called()

    def test_readback_then_silent(self):
        cfg = {"system.mode": "0", "wifi_monitor.enabled": "0", "storage.enabled": "0"}
        state = dict(calls=[], bootstrap=0, rev=1, cfg=cfg)
        _, profile = fc.read_device_into_profile("mock", lambda _: FakeClient(state))
        profile.work_mode = "silent_usb"
        result = fc.build_patch_map(profile, lambda _: "wifi_monitor.enabled=1")
        for key in cfg:
            self.assertEqual(result[key], "1")
        self.assertEqual(result["transport.ble"], "0")
        self.assertEqual(result["reporting.summary"], "0")
        self.assertEqual(result["net.policy"], "4")

    @patch.object(fc.time, "sleep")
    def test_device_requested_restart(self, sleep):
        class Restart(FakeClient):
            async def call(self, cmd, **kw):
                return dict(await super().call(cmd, **kw), restart=int(cmd == "patch"))
        state = dict(calls=[], bootstrap=0, rev=1, cfg={}, key="")
        result = fc.provision_device("mock", fc.SetupProfile(extra_kv_text="limits.clients=4"),
                                     client_factory=lambda _: Restart(state))
        self.assertTrue(result.rebooted)
        self.assertTrue(result.time_synced)

    def test_gui_device_change_and_explicit_override(self):
        import flasher as ui
        try:
            root = ui.tk.Tk()
        except ui.tk.TclError as exc:
            self.skipTest(str(exc))
        root.withdraw()
        self.addCleanup(root.destroy)
        ports = [fc.PortInfo("COM6", "A"), fc.PortInfo("COM7", "B")]
        with patch.object(ui, "list_usb_ports", return_value=ports):
            app = ui.FlasherApp(root)
            app._apply_profile_to_ui(fc.SetupProfile(net_mode="0", network_snapshot={"net.mode":"0"}))
            app.work_mode_var.set(ui.WORK_MODE_CHOICES[1][0])
            app.net_mode_var.set(ui.NET_MODE_CHOICES[1][0])
            values = fc.build_patch_map(app._collect_profile())
            self.assertEqual((values["net.mode"], values["transport.wifi"]), ("0", "0"))
            ports.append(fc.PortInfo("COM9", "A"))
            with patch.object(ui.messagebox, "showinfo"):
                app._show_result(fc.ProvisionResult({}, "test", False, [], active_port="COM9"), fc.SetupProfile())
                root.update()
                self.assertEqual(app._selected_port(), "COM9")
                self.assertEqual(app.last_key, "test")
            app.last_key = "test-only"
            app.btn_copy_key.configure(state="normal")
            app.port_combo.current(1)
            self.assertFalse(app.last_key)
            self.assertTrue(app.btn_copy_key.instate(["disabled"]))
            app._apply_profile_to_ui(fc.SetupProfile(system_mode="0", preset_baseline={"system.mode": "0"}))
            app.work_mode_var.set(ui.WORK_MODE_CHOICES[2][0])
            self.assertEqual(fc.build_patch_map(app._collect_profile())["system.mode"], "1")
            app.sys_mode_var.set(ui.SYSTEM_MODE_CHOICES[1][0])
            self.assertEqual(fc.build_patch_map(app._collect_profile())["system.mode"], "0")

    def test_privacy_and_network_roundtrip(self):
        for policy in ("4", "2"):
            cfg = {"net.mode": "2", "net.policy": policy, "transport.wifi": "1",
                   "transport.ble": "0", "reporting.summary": "0", "reporting.push": "0",
                   "net.offline_s": "720", "net.window_s": "120",
                   "privacy.name": "0", "privacy.ssid": "1", "system.mode": "1"}
            state = dict(calls=[], bootstrap=0, rev=1, cfg=cfg)
            _, profile = fc.read_device_into_profile("mock", lambda _: FakeClient(state))
            self.assertEqual((profile.privacy_name, profile.privacy_ssid), ("on", "off"))
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "template.json"
                fc.save_template(profile, path)
                self.assertEqual(fc.build_patch_map(fc.load_template(path)), cfg)
            profile.privacy_ssid, profile.privacy_name = "on", "off"
            result = fc.build_patch_map(profile)
            self.assertEqual((result["privacy.ssid"], result["privacy.name"]), ("0", "1"))

    def test_disable_wifi(self):
        for mode in ("keep", "interactive", "silent_window"):
            result = fc.build_patch_map(fc.SetupProfile(work_mode=mode, net_mode="0"))
            self.assertEqual((result["net.mode"], result["transport.wifi"]), ("0", "0"))

    def test_untrusted_clock(self):
        state = dict(calls=[], bootstrap=0, rev=1, cfg={}, key="")
        class Untrusted(FakeClient):
            async def call(self, cmd, **params):
                return dict(await super().call(cmd, **params), trusted=0)
        with self.assertRaisesRegex(RuntimeError, "时间可信"):
            fc.provision_device("mock", fc.SetupProfile(), client_factory=lambda _: Untrusted(state))

    def test_cancel_between_restore_commits(self):
        import probe_settings as ps
        event = threading.Event()
        calls = []
        class Client:
            async def call(self, cmd, **params):
                calls.append(cmd)
                if cmd == "import":
                    event.set()
                return {"error": 0, "rev": 2}
        with tempfile.TemporaryDirectory() as tmp, patch.object(ps, "snapshot", return_value=(1, {})), \
                patch.object(ps, "changes", return_value=[("import", {}), ("jobs.set", {})]):
            path = Path(tmp) / "settings.json"
            path.write_text('{"text":""}', encoding="utf8")
            with self.assertRaisesRegex(RuntimeError, "中止"):
                asyncio.run(ps.restore(Client(), path, before_commit=lambda: fc.check_cancel(event)))
            self.assertEqual(calls, ["validateImport", "import"])

    def test_merged_write_ranges_and_mutation(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "merged.bin"
            path.write_bytes(_make_merged_image())
            fw = fc.inspect_firmware(path)

            def capture(cmd, **kwargs):
                pairs = cmd[cmd.index("16MB") + 1:]
                for addr, file in zip(pairs[::2], pairs[1::2]):
                    start = int(addr, 16)
                    end = start + Path(file).stat().st_size
                    self.assertTrue(end <= 0x9000 or start >= 0x1d000)
                return 0, ""

            with patch.object(fc, "_run_subprocess", side_effect=capture) as runner:
                fc._write_image("fake", fw)
                path.write_bytes(_make_merged_image() + b"x")
                with self.assertRaises(ValueError):
                    fc._write_image("fake", fw, erase_nvs=True)
                self.assertEqual(runner.call_count, 1)

    def test_patch_secrets(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "test.json"
            profile = fc.SetupProfile(extra_kv_text="net.key =secret1\nnet.key2=secret2\nnet.apkey=secret3\nnet.mode=2")
            fc.save_template(profile, path)
            self.assertNotIn("secret", path.read_text("utf8"))
            self.assertEqual(fc.load_template(path).extra_kv_text, "net.mode=2")

    def test_cancel_before_format(self):
        event = threading.Event()
        state = dict(calls=[], bootstrap=0, rev=1, cfg={})

        class CancelClient(FakeClient):
            async def call(self, cmd, **kw):
                if cmd == "time":
                    event.set()
                return await super().call(cmd, **kw)

        with self.assertRaisesRegex(RuntimeError, "中止"):
            fc.provision_device("fake", fc.SetupProfile(format_history=True),
                                cancel_event=event, client_factory=lambda _: CancelClient(state))
        self.assertNotIn("format", [cmd for cmd, _ in state["calls"]])

    def test_ota_confirmation_and_slot(self):
        states = iter([dict(slot="ota_0"), dict(slot="ota_1", otaPhase=3),
                       dict(slot="ota_1", verified=1, otaPhase=4)])

        class BootClient(FakeClient):
            async def call(self, cmd, **kw):
                return next(states)
        with patch.object(fc.time, "sleep"):
            st = fc.wait_for_device("fake", client_factory=BootClient, expected_slot="ota_1",
                                    require_verified=True)
        self.assertEqual(st["otaPhase"], 4)

    def test_port_reenumeration(self):
        ports = [fc.PortInfo("COM6", "", "SER=other"), fc.PortInfo("COM9", "", "SER=original")]
        with patch.object(fc, "list_usb_ports", return_value=ports):
            self.assertEqual(fc.resolve_port("COM6", "SER=original"), "COM9")
            with self.assertRaises(RuntimeError):
                fc.resolve_port("COM6", "SER=absent")

    def test_reboot_error(self):
        state = dict(calls=[], bootstrap=0, rev=1, cfg={})

        class RejectClient(FakeClient):
            async def call(self, cmd, **kw):
                if cmd == "reboot":
                    return {"error": 1}
                return await super().call(cmd, **kw)

        with self.assertRaisesRegex(RuntimeError, "拒绝重启"):
            fc.provision_device("fake", fc.SetupProfile(device_name="test"),
                                client_factory=lambda _: RejectClient(state))

    def test_storage_values(self):
        from flasher import STORAGE_MODE_CHOICES
        for label, value in STORAGE_MODE_CHOICES[2:]:
            self.assertEqual(value, "1" if "RAM" in label else "2")
        for size in (256, 511, 512, 16384, 16385):
            errors = fc.validate_profile(fc.SetupProfile(storage_block_bytes=str(size)))
            self.assertEqual(bool(errors), not 512 <= size <= 16384)

    def test_inspect_merged_bin(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "rf-probe-merged.bin"
            p.write_bytes(_make_merged_image("rf_probe", "0.5.0-rc3"))
            fw = fc.inspect_firmware(p)
            self.assertEqual(fw.kind, "merged_bin")
            self.assertEqual(fw.version, "0.5.0-rc3")
            self.assertTrue(fw.can_full_install)
            self.assertEqual(fw.flash_pairs, [("0x0", str(p.resolve()))])

    def test_inspect_app_bin_with_and_without_siblings(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            app = base / "rf_probe.bin"
            app.write_bytes(_make_app_image("rf_probe", "0.5.0-rc3"))
            fw_solo = fc.inspect_firmware(app)
            self.assertEqual(fw_solo.kind, "app_bin")
            self.assertFalse(fw_solo.can_full_install)
            self.assertEqual(fw_solo.app_only_pairs, [("0x20000", str(app.resolve()))])

            (base / "bootloader").mkdir()
            (base / "partition_table").mkdir()
            (base / "bootloader" / "bootloader.bin").write_bytes(_make_app_image())
            (base / "partition_table" / "partition-table.bin").write_bytes(_table())
            (base / "ota_data_initial.bin").write_bytes(b"\xff" * 8192)
            fw_full = fc.inspect_firmware(app)
            self.assertEqual(fw_full.kind, "app_bin")
            self.assertTrue(fw_full.can_full_install)
            self.assertEqual(len(fw_full.flash_pairs), 4)

    def test_inspect_release_zip_valid_and_tampered(self):
        with tempfile.TemporaryDirectory() as tmp:
            zpath = Path(tmp) / "release.zip"
            files = {
                "bootloader/bootloader.bin": _make_app_image(),
                "partition_table/partition-table.bin": _table(),
                "ota_data_initial.bin": b"\xff" * 8192,
                "rf_probe.bin": _make_app_image("rf_probe", "0.5.0-rc3"),
                "flash_args": b"--flash_mode dio --flash_freq 80m --flash_size 16MB\n"
                              b"0x2000 bootloader/bootloader.bin\n"
                              b"0x8000 partition_table/partition-table.bin\n"
                              b"0x1d000 ota_data_initial.bin\n"
                              b"0x20000 rf_probe.bin\n",
            }
            sums = "".join(f"{_sha(v)}  {k}\n" for k, v in files.items()).encode()
            files["SHA256SUMS"] = sums
            with ZipFile(zpath, "w") as zf:
                for k, v in files.items():
                    zf.writestr(k, v)
            fw = fc.inspect_firmware(zpath)
            self.assertEqual(fw.kind, "release_zip")
            self.assertTrue(fw.can_full_install)
            self.assertEqual(fw.version, "0.5.0-rc3")

            bad = Path(tmp) / "bad.zip"
            for manifest in (b"", sums.splitlines()[0]):
                with ZipFile(bad, "w") as zf:
                    for name, content in files.items():
                        zf.writestr(name, manifest if name == "SHA256SUMS" else content)
                with self.assertRaises(ValueError):
                    fc.inspect_firmware(bad)
            files["rf_probe.bin"] = _make_app_image("rf_probe", "0.9.9-bad")
            with ZipFile(bad, "w") as zf:
                for k, v in files.items():
                    zf.writestr(k, v)
            with self.assertRaises(ValueError):
                fc.inspect_firmware(bad)

    def test_inspect_corrupt_file_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "junk.bin"
            p.write_bytes(b"not-a-firmware" * 30)
            with self.assertRaises(ValueError):
                fc.inspect_firmware(p)

    def test_parse_flash_id_and_progress(self):
        ok_out = (
            "Chip is ESP32-C5 (revision v1.2)\n"
            "MAC: 10:20:30:40:50:60\n"
            "Detected flash size: 16MB\n"
        )
        info = fc.parse_flash_id_output(ok_out)
        self.assertIn("ESP32-C5", info.chip)
        self.assertEqual(info.mac, "10:20:30:40:50:60")
        self.assertEqual(info.flash_size, "16MB")

        with self.assertRaises(ValueError):
            fc.parse_flash_id_output("Chip is ESP32-S3\nDetected flash size: 16MB\n")
        with self.assertRaises(ValueError):
            fc.parse_flash_id_output("Chip is ESP32-C5\nDetected flash size: 4MB\n")

        self.assertEqual(fc.parse_esptool_progress("Writing at 0x00020000... (42 %)"), 42.0)
        self.assertEqual(fc.parse_esptool_progress("100% done"), 100.0)
        self.assertIsNone(fc.parse_esptool_progress("Connecting..."))

    def test_validate_and_patch_map(self):
        bad = fc.SetupProfile(ap_password="123", region_country="INVALID", extra_kv_text="version=11")
        errs = fc.validate_profile(bad)
        self.assertGreaterEqual(len(errs), 3)

        prof = fc.SetupProfile(
            device_name="lab-c5",
            region_country="CN",
            timezone="CST-8",
            work_mode="silent_window",
            offline_s=600,
            window_s=90,
            wifi_csi="on",
            ble_enabled="off",
            ap_ssid="MyLabAP",
            ap_password="supersecretpassword",
            storage_compression="4",
            storage_block_bytes="4096",
            extra_kv_text="# comment\nscheduler.summary_only=1\n",
        )
        self.assertEqual(fc.validate_profile(prof), [])
        patch = fc.build_patch_map(prof, preset_fetcher=lambda pid: "wifi_monitor.enabled=1\nble_monitor.enabled=1\nstorage.compression=3")
        self.assertEqual(patch["system.name"], "lab-c5")
        self.assertEqual(patch["region.country"], "CN")
        self.assertEqual(patch["system.mode"], "1")
        self.assertEqual(patch["net.offline_s"], "600")
        self.assertEqual(patch["net.window_s"], "90")
        self.assertEqual(patch["wifi_monitor.csi"], "1")
        self.assertEqual(patch["ble_monitor.enabled"], "0")
        self.assertEqual(patch["storage.compression"], "4")
        self.assertEqual(patch["storage.block_bytes"], "4096")
        self.assertEqual(patch["scheduler.summary_only"], "1")

    def test_template_redacts_secrets_by_default(self):
        with tempfile.TemporaryDirectory() as tmp:
            tpath = Path(tmp) / "tpl.json"
            orig = fc.SetupProfile(device_name="node-a", ap_password="secretap", sta_password="secretsta")
            fc.save_template(orig, tpath, include_secrets=False)
            loaded = fc.load_template(tpath)
            self.assertEqual(loaded.device_name, "node-a")
            self.assertEqual(loaded.ap_password, "")
            self.assertEqual(loaded.sta_password, "")

    @patch.object(fc.time, "sleep")
    def test_provision_device_mock_and_redaction(self, sleep):
        state = {
            "calls": [],
            "rev": 10,
            "bootstrap": 1,
            "cfg": {"system.name": "old", "region.country": "US", "wifi_monitor.enabled": "0"},
            "key": "0123456789abcdef0123456789abcdef",
        }
        logs: list[str] = []
        prof = fc.SetupProfile(
            sync_time=True,
            device_name="probe-new",
            work_mode="silent_usb",
            ap_password="my_secret_ap_password",
            ap_bootstrap="0",
        )
        res = fc.provision_device(
            "COM99",
            prof,
            log_cb=logs.append,
            client_factory=lambda _p: FakeClient(state),
            wait_after_reboot=True,
        )
        self.assertTrue(res.time_synced)
        self.assertTrue(res.rebooted)
        self.assertEqual(res.bootstrap_mode, 0)
        cmds = [c for c, _ in state["calls"]]
        self.assertIn("time", cmds)
        self.assertIn("preset", cmds)
        self.assertIn("validate", cmds)
        self.assertIn("patch", cmds)
        self.assertIn("ap.bootstrap", cmds)
        self.assertIn("reboot", cmds)
        self.assertIn("time", cmds[cmds.index("reboot") + 1:])
        self.assertEqual(res.status["trusted"], 1)

        joined = "\n".join(logs)
        self.assertNotIn("my_secret_ap_password", joined)
        self.assertNotIn(state["key"], joined)

        st, read_prof = fc.read_device_into_profile("COM99", client_factory=lambda _p: FakeClient(state))
        self.assertEqual(st["firmware"], "0.5.0-rc3")
        self.assertEqual(read_prof.device_name, "probe-new")
        self.assertEqual(read_prof.ap_bootstrap, "0")

    def test_build_merged_bin_with_esptool(self):
        with tempfile.TemporaryDirectory() as tmp:
            b = Path(tmp)
            (b / "bootloader").mkdir()
            (b / "partition_table").mkdir()
            (b / "bootloader" / "bootloader.bin").write_bytes(_make_app_image())
            (b / "partition_table" / "partition-table.bin").write_bytes(_table())
            (b / "ota_data_initial.bin").write_bytes(b"\xff" * 8192)
            (b / "rf_probe.bin").write_bytes(_make_app_image("rf_probe", "0.5.0-rc3", 512))
            dest = b / "out-merged.bin"
            pr.build_merged_bin(b, dest)
            fw = fc.inspect_firmware(dest)
            self.assertEqual(fw.kind, "merged_bin")
            self.assertEqual(fw.version, "0.5.0-rc3")


if __name__ == "__main__":
    unittest.main()
