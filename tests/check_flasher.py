"""Unit tests for tools/flasher_core.py and merged-bin packaging helper."""
from __future__ import annotations

import hashlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import flasher_core as fc  # noqa: E402
import package_release as pr  # noqa: E402


def _make_app_image(project: str = "rf_probe", version: str = "0.5.0-rc3", size: int = 512) -> bytes:
    buf = bytearray(size)
    buf[0] = 0xE9
    struct.pack_into("<I", buf, 32, fc.ESP_APP_DESC_MAGIC)
    vb = version.encode("utf8")
    pb = project.encode("utf8")
    buf[48 : 48 + len(vb)] = vb
    buf[80 : 80 + len(pb)] = pb
    return bytes(buf)


def _make_merged_image(project: str = "rf_probe", version: str = "0.5.0-rc3") -> bytes:
    app = _make_app_image(project, version, 512)
    buf = bytearray(0x20000 + len(app))
    buf[0x2000] = 0xE9
    buf[0x8000:0x8002] = b"\xaa\x50"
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
            return {"error": 0, "version": "0.5.0-rc3", "apBootstrap": self.state["bootstrap"]}
        if cmd == "config":
            text = "\n".join(f"{k}={v}" for k, v in self.state["cfg"].items())
            return {"error": 0, "rev": self.state["rev"], "text": text}
        if cmd == "preset":
            return {
                "error": 0,
                "text": "wifi_monitor.enabled=1\nble_monitor.enabled=1\nieee802154.enabled=1\nstorage.compression=3",
            }
        if cmd == "time":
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
            return {"error": 0}
        if cmd == "key":
            return {"error": 0, "key": self.state["key"]}
        raise AssertionError(f"unexpected cmd: {cmd}")


class FlasherCoreTests(unittest.TestCase):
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
            (base / "bootloader" / "bootloader.bin").write_bytes(b"\xe9" + b"\0" * 64)
            (base / "partition_table" / "partition-table.bin").write_bytes(b"\xaa\x50" + b"\0" * 64)
            (base / "ota_data_initial.bin").write_bytes(b"\xff" * 64)
            fw_full = fc.inspect_firmware(app)
            self.assertEqual(fw_full.kind, "app_bin")
            self.assertTrue(fw_full.can_full_install)
            self.assertEqual(len(fw_full.flash_pairs), 4)

    def test_inspect_release_zip_valid_and_tampered(self):
        with tempfile.TemporaryDirectory() as tmp:
            zpath = Path(tmp) / "release.zip"
            files = {
                "bootloader/bootloader.bin": b"\xe9" + b"\0" * 64,
                "partition_table/partition-table.bin": b"\xaa\x50" + b"\0" * 64,
                "ota_data_initial.bin": b"\xff" * 64,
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

    def test_provision_device_mock_and_redaction(self):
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
            wait_after_reboot=False,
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

        joined = "\n".join(logs)
        self.assertNotIn("my_secret_ap_password", joined)
        self.assertNotIn(state["key"], joined)

        st, read_prof = fc.read_device_into_profile("COM99", client_factory=lambda _p: FakeClient(state))
        self.assertEqual(st["version"], "0.5.0-rc3")
        self.assertEqual(read_prof.device_name, "probe-new")
        self.assertEqual(read_prof.ap_bootstrap, "0")

    def test_build_merged_bin_with_esptool(self):
        with tempfile.TemporaryDirectory() as tmp:
            b = Path(tmp)
            (b / "bootloader").mkdir()
            (b / "partition_table").mkdir()
            (b / "bootloader" / "bootloader.bin").write_bytes(b"\xe9" + b"\x00" * 127)
            (b / "partition_table" / "partition-table.bin").write_bytes(b"\xaa\x50" + b"\x00" * 126)
            (b / "ota_data_initial.bin").write_bytes(b"\xff" * 128)
            (b / "rf_probe.bin").write_bytes(_make_app_image("rf_probe", "0.5.0-rc3", 512))
            dest = b / "out-merged.bin"
            pr.build_merged_bin(b, dest)
            fw = fc.inspect_firmware(dest)
            self.assertEqual(fw.kind, "merged_bin")
            self.assertEqual(fw.version, "0.5.0-rc3")


if __name__ == "__main__":
    unittest.main()
