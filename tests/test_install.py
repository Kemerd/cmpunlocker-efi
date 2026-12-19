import argparse
import contextlib
from dataclasses import replace
import importlib.util
import io
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("cmp_installer", ROOT / "install.py")
installer = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = installer
SPEC.loader.exec_module(installer)
ECID = "0x123456789ABCDEF001234567"
GUID = "01234567-89ab-cdef-0123-456789abcdef"


def make_image(path):
    data = bytearray(256)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 64)
    data[64:68] = b"PE\0\0"
    struct.pack_into("<H", data, 68, 0x8664)
    struct.pack_into("<H", data, 88, 0x20b)
    struct.pack_into("<H", data, 156, 10)
    path.write_bytes(data)


def raw_ecid(ecid=ECID):
    value = int(ecid, 16)
    high, low = value >> 64, value & ((1 << 64) - 1)
    return [low & 15, (low >> 4) & 63, (low >> 10) & 0xffffffff,
            ((low >> 42) & 0x3fffff) | ((high & 63) << 22),
            (high >> 6) & 63, (high >> 12) & 511, (high >> 21) & 511]


class Firmware:
    def __init__(self, existing=False, active=True):
        self.order = ["0001", "0002"]
        self.next = "0002"
        self.entries = {"0001": "OS one", "0002": "OS two"}
        self.active = {"0001", "0002"}
        self.calls = []
        self.fail_order = False
        self.fail_next = False
        if existing:
            self.add_entry()
            if not active:
                self.active.remove("000A")

    def add_entry(self):
        self.entries["000A"] = (f"CMP 170HX Preboot HD(3,GPT,{GUID},0x800,0x10000)"
                                f"/File({installer.EFI_PATH})")
        self.active.add("000A")

    def text(self):
        return ("BootCurrent: 0001\nBootOrder: " + ",".join(self.order) + "\n"
                + ("BootNext: " + self.next + "\n" if self.next else "")
                + "\n".join(f"Boot{n}{'*' if n in self.active else ''} {v}"
                             for n, v in self.entries.items()) + "\n")

    def __call__(self, command):
        self.calls.append(command)
        assert command[0] == "efibootmgr", command
        if command[1:] == ["--verbose"]:
            return self.text()
        if "--create-only" in command:
            assert command[command.index("--disk") + 1] == "/dev/nvme7n1"
            assert command[command.index("--part") + 1] == "3"
            self.add_entry()
            return self.text()
        if "--active" in command:
            self.active.add(command[2])
        elif "--inactive" in command:
            self.active.discard(command[2])
        elif "--delete-bootnum" in command:
            self.entries.pop(command[2])
            self.active.discard(command[2])
        elif "--bootorder" in command:
            if self.fail_order:
                self.fail_order = False
                raise subprocess.CalledProcessError(1, command, stderr="write denied")
            self.order = command[2].split(",")
        elif "--delete-bootorder" in command:
            self.order = []
        elif "--bootnext" in command:
            if self.fail_next:
                self.fail_next = False
                raise subprocess.CalledProcessError(1, command, stderr="write denied")
            self.next = command[2]
        elif "--delete-bootnext" in command:
            self.next = ""
        else:
            raise AssertionError(command)
        return self.text()


class InstallerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        directory = Path(cls.build.name)
        harness = directory / "parse.c"
        harness.write_text('''#include <stdio.h>
#include <string.h>
#include "config.h"
#include "boot_config.h"
int main(int argc, char **argv) {
    char data[32769];
    size_t size = fread(data, 1, sizeof(data), stdin);
    if (argc > 1 && !strcmp(argv[1], "boot")) {
        cmp_boot_config config;
        return cmp_boot_config_parse(data, size, &config) != 0;
    }
    cmp_config_set config;
    return cmp_config_set_parse(data, size, &config) != 0;
}
''')
        cls.parser = directory / "parse"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I" + str(ROOT / "efi"),
                        str(harness), str(ROOT / "efi/config.c"), str(ROOT / "efi/boot_config.c"),
                        "-o", str(cls.parser)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        installer.LANG = "zh"
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.esp = installer.Esp("/dev/nvme7n1p3", "/dev/nvme7n1", 3, GUID, (str(self.root),))
        self.image = self.root / "image.efi"
        make_image(self.image)
        self.gpu = installer.Gpu("0000:81:00.0", 0x2082, ECID, uuid="GPU-example", tpcs=(0, 32, 0, 0, 0, 0, 4, 64))
        self.config = installer.render_config([{"ecid": ECID, "device": 0x2082, "initialize": 1}])
        self.output = io.StringIO()

    def parse_config(self, text, boot=False):
        result = subprocess.run([str(self.parser)] + (["boot"] if boot else []),
                                input=text.encode(), capture_output=True)
        self.assertEqual(result.returncode, 0, text)

    def wizard(self, answers, gpu=None, profile=False):
        if not profile and len(answers) > 1:
            at = 2 if gpu and gpu.device != 0x2082 else 1
            answers = answers[:at] + ["2"] + answers[at:]  # choose each setting
            if answers[at + 1] != "n":
                answers.insert(at + 2, "")  # 48GB: no
        with mock.patch("builtins.input", side_effect=answers), contextlib.redirect_stdout(self.output):
            result = installer.configure_gpu(gpu or self.gpu)
        if result:
            self.parse_config(installer.render_config([result]))
        return result

    def test_language_follows_locale(self):
        detect = installer.detect_language
        self.assertEqual(detect(environ={"LANG": "zh_CN.UTF-8"}), "zh")
        self.assertEqual(detect(environ={"LANG": "en_US.UTF-8"}), "en")
        self.assertEqual(detect(environ={"LANGUAGE": "zh_TW:en", "LANG": "en_US.UTF-8"}), "zh")
        self.assertEqual(detect(environ={"LC_ALL": "C", "LANG": "zh_CN.UTF-8"}), "en")
        self.assertEqual(detect(environ={}), "en")
        self.assertEqual(detect(environ={"LANG": "zh_CN.UTF-8", "TERM": "linux"}), "en")
        self.assertEqual(detect("zh", environ={"TERM": "linux"}), "zh")
        self.assertEqual(detect("en", environ={"LANG": "zh_CN.UTF-8"}), "en")

    def test_english_interface(self):
        installer.LANG = "en"
        self.assertEqual(installer.grid_lines(installer.mask_grid(0, self.gpu.tpcs))[-1],
                         "Open TPCs 61/64, SMs 122/128")
        result = self.wizard(["y", "y", "1", "6 2", "", "n", "0", "0", "n", "n", "n"])
        self.assertEqual(result["tpc6"], 0)
        text = self.output.getvalue()
        self.assertIn("Edit the TPC mask matrix", text)
        self.assertNotRegex(text, "[\u4e00-\u9fff]")

    def test_lang_option_overrides_locale(self):
        with (mock.patch.dict(installer.os.environ, {"LANG": "zh_CN.UTF-8"}),
              mock.patch.object(installer.sys, "platform", "darwin"),
              contextlib.redirect_stdout(self.output)):
            with self.assertRaisesRegex(ValueError, "needs Linux"):
                installer.main(["--lang", "en", "--list"])

    def test_ecid_matches_firmware_encoding(self):
        self.assertEqual(installer.decode_ecid(raw_ecid()), ECID)
        for raw in ([0] * 7, [0xffffffff] + [0] * 6, [0xbadf0000] + [0] * 6, [16] + [0] * 6):
            with self.assertRaises(ValueError):
                installer.decode_ecid(raw)

    def make_device(self, bdf="0000:81:00.0", device=0x2082, boot0=0x170000a1):
        path = self.root / "sysfs" / bdf
        path.mkdir(parents=True)
        (path / "vendor").write_text("0x10de")
        (path / "device").write_text(hex(device))
        (path / "class").write_text("0x030200")
        with (path / "resource0").open("wb") as file:
            file.truncate(0x821000)
            for offset, value in [(0, boot0), (0x820350, 0)] + list(zip(range(0x82025c, 0x820278, 4), raw_ecid())) + list(zip(range(0x820760, 0x820780, 4), self.gpu.tpcs)):
                file.seek(offset)
                file.write(struct.pack("<I", value))
        return path

    def test_read_only_probe_and_relocated_identity(self):
        first = self.make_device()
        second = self.make_device("0001:42:00.0", 0x20f1)
        self.make_device("0000:01:00.0", 0x1234, 0x190000a1)
        before = (first / "resource0").read_bytes()
        with mock.patch.object(installer, "gpu_labels", return_value={}):
            cards = installer.discover_gpus(self.root / "sysfs")
        self.assertEqual(len(cards), 2)
        self.assertEqual([g.ecid for g in cards], [ECID, ECID])
        self.assertEqual(cards[0].tpcs, self.gpu.tpcs)
        self.assertEqual((first / "resource0").read_bytes(), before)
        self.assertEqual(installer.probe_gpu(second, 0x20f1).ecid, ECID)
        self.assertNotIn("81:00", self.config)
        self.assertNotIn("bdf=", self.config)

    def test_probe_failures_allow_manual_identity(self):
        path = self.make_device(boot0=0xffffffff)
        gpu = installer.probe_gpu(path, 0x2082)
        self.assertFalse(gpu.ecid)
        self.assertTrue(gpu.error)
        with mock.patch("builtins.input", side_effect=["0x" + "0" * 24, "bad", ECID]), contextlib.redirect_stdout(self.output):
            self.assertEqual(installer.ecid_input(gpu), ECID)
        with mock.patch.object(Path, "open", side_effect=PermissionError("denied")):
            self.assertIn("denied", installer.probe_gpu(path, 0x2082).error)

    def test_unstable_probe_does_not_guess_identity(self):
        path = self.make_device()
        original = struct.unpack_from
        count = 0
        def unstable(format, buffer, offset):
            nonlocal count
            value = original(format, buffer, offset)
            if offset == 0x82025c:
                count += 1
                if count == 2:
                    return (value[0] ^ 1,)
            return value
        with mock.patch.object(installer.struct, "unpack_from", side_effect=unstable):
            gpu = installer.probe_gpu(path, 0x2082)
        self.assertFalse(gpu.ecid)
        self.assertIn("不一致", gpu.error)

    def test_default_wizard(self):
        result = self.wizard([""] * 8)
        self.assertEqual(result, {"ecid": ECID, "device": 0x2082, "initialize": 1})
        self.assertIsNone(self.wizard(["n"]))

    def test_default_profile(self):
        result = self.wizard(["", ""], profile=True)
        self.assertEqual((result["ecid"], result["initialize"], result["tpc5"], result["pcie"]), (ECID, 1, 0x10, 4))
        self.assertNotIn("vram48", result)  # 48GB stays opt-in
        self.assertEqual(len(result), 13)
        path = self.root / "profile.txt"
        self.assertIsNone(installer.default_profile(path))
        for text in ("ecid=0x1\n", "gpc=0x0\ngpc=0x0\n", "gpc=what\n", "gpc\n", "# empty\n"):
            path.write_text(text)
            with contextlib.redirect_stdout(self.output):
                self.assertIsNone(installer.default_profile(path), text)

    def test_48gb_wizard_hides_conflicting_options(self):
        result = self.wizard(["", "2", "", "y", "1", "a", "", "4", "0", "n", "n"], profile=True)
        self.assertEqual((result["vram48"], result["gpc"], result["pcie"]), (1, 0, 4))
        self.assertFalse({"tpc128", "mig_prepare", "tpc_clear"} & set(result))

    def test_full_unlock_wizard(self):
        result = self.wizard(["y", "y", "1", "a", "", "", "4", "1", "y", "y", "y", "123", "456"])
        self.assertEqual(result["pci_device_id"], 0x20f1)
        self.assertEqual(result["subsystem_id"], 0x145f)
        self.assertEqual(result["iddq"], 0x123)
        self.assertEqual(result["speedo"], 0x456)
        self.assertEqual(result["mig_prepare"], 1)
        self.assertEqual(result["p2p"], 1)
        self.assertEqual(result["tpc128"], 1)
        self.assertTrue(all(result[f"tpc{i}"] == 0 for i in range(8)))
        self.assertEqual(result["gpc"], 0)

    def test_matrix_starts_from_detected_masks(self):
        # GPC6 = 0x04: toggling (6, 2) opens it; the other detected bad TPCs stay masked.
        result = self.wizard(["y", "y", "1", "6 2", "", "n", "0", "0", "n", "n", "n"])
        self.assertEqual(tuple(result[f"tpc{i}"] for i in range(8)), (0, 32, 0, 0, 0, 0, 0, 64))
        self.assertEqual(result["gpc"], 0)
        self.assertNotIn("tpc128", result)
        self.assertNotIn("tpc_clear", result)

    def test_matrix_unchanged_or_cancelled_keeps_topology(self):
        for answers in (["y", "y", "1", ""] + [""] * 5, ["y", "y", "1", "q"] + [""] * 5):
            result = self.wizard(answers)
            self.assertFalse(any(key == "gpc" or key.startswith("tpc") for key in result), answers)

    def test_matrix_full_row_disables_gpc_and_requires_open_tpc(self):
        grid = installer.mask_grid(0, (0,) * 8)
        grid[3] = [1] * 8
        self.assertEqual(installer.grid_masks(grid), (0b1000, (0, 0, 0, 0xff, 0, 0, 0, 0)))
        self.assertEqual(installer.mask_grid(0b1000, (0,) * 8)[3], [1] * 8)
        self.assertEqual(installer.open_tpcs(grid), 56)
        masked = [[1] * 8 for _ in range(8)]
        with mock.patch("builtins.input", side_effect=["", "r", "", "q"]), contextlib.redirect_stdout(self.output):
            self.assertIsNone(installer.edit_grid_text(masked, masked))
        self.assertIn("至少要开放一个 TPC", self.output.getvalue())
        config = {"ecid": ECID, "device": 0x2082, "initialize": 1, "gpc": 0b1000}
        config.update((f"tpc{i}", m) for i, m in enumerate(installer.grid_masks(grid)[1]))
        self.parse_config(installer.render_config([config]))

    def test_matrix_rows_are_gpcs_and_columns_are_tpcs(self):
        lines = installer.grid_lines(installer.mask_grid(0, self.gpu.tpcs))
        self.assertEqual(lines[0].split(), [f"T{t}" for t in range(8)])
        self.assertEqual(lines[2].split(), ["GPC1", "0", "0", "0", "0", "0", "1", "0", "0"])
        self.assertEqual(lines[-1], "开放 TPC 61/64，SM 122/128")

    def test_relative_topology_and_nafll(self):
        result = self.wizard(["y", "n", "2", "20", "0", "y", "y", "2", "0", "n", "n", "n"])
        self.assertEqual(result["tpc_clear"], 32)
        self.assertEqual(result["reconfig_force"], 1)
        self.assertEqual(result["nafll_repair"], 1)
        self.assertNotIn("gpc", result)
        self.assertNotIn("tpc_clear2", result)

    def test_changed_device_id_uses_native_match(self):
        gpu = replace(self.gpu, device=0x20f1)
        result = self.wizard([""] * 9, gpu)
        self.assertEqual(result["device"], 0x2082)

    def test_hex_input_bounds_and_optional_values(self):
        with mock.patch("builtins.input", side_effect=["bad!", "100", "0Xff"]), contextlib.redirect_stdout(self.output):
            self.assertEqual(installer.hexadecimal("mask", 255), 255)
        with mock.patch("builtins.input", return_value=""):
            self.assertIsNone(installer.hexadecimal("optional", 255))

    def test_multicard_config_and_duplicate_ecid(self):
        profiles = [{"ecid": ECID, "device": 0x2082}, {"ecid": "0x" + "0" * 23 + "1", "device": 0x2082}]
        text = installer.render_config(profiles)
        self.parse_config(text)
        self.assertEqual(text.count("version="), 1)
        with self.assertRaises(ValueError):
            installer.render_config([profiles[0], profiles[0]])
        with self.assertRaises(ValueError):
            installer.render_config([])

    def test_boot_wizard_matches_c_parser(self):
        with mock.patch("builtins.input", side_effect=["custom", "../bad", r"\EFI.\bad.efi", r"\EFI\OS\loader.efi", "quiet\tdebug"]), contextlib.redirect_stdout(self.output):
            mode, text = installer.configure_boot(False)
        self.assertEqual(mode, "custom")
        self.parse_config(text, boot=True)
        with mock.patch("builtins.input", return_value=""), contextlib.redirect_stdout(self.output):
            self.assertEqual(installer.configure_boot(True), ("keep", ""))

    def test_esp_discovery_uses_real_disk_and_partition(self):
        node = self.root / "blocks/nvme7n1p3"
        node.mkdir(parents=True)
        (node / "partition").write_text("3\n")
        data = {"blockdevices": [
            {"path": "/dev/nvme7n1p3", "pkname": "/dev/nvme7n1", "parttype": installer.ESP_TYPE,
             "partuuid": GUID, "fstype": "vfat", "mountpoints": [str(self.root), None]},
            {"path": "/dev/sda", "parttype": None},
        ]}
        with mock.patch.object(installer, "run", return_value=json.dumps(data)):
            esps = installer.discover_esps(self.root / "blocks")
        self.assertEqual(esps, [self.esp])
        self.assertEqual(installer.choose_esp(esps, str(self.root)), self.esp)
        self.assertEqual(installer.choose_esp(esps, self.esp.device), self.esp)
        with self.assertRaises(ValueError):
            installer.choose_esp(esps, str(self.root / "subdir"))

    def test_esp_discovery_falls_back_for_old_lsblk(self):
        node = self.root / "blocks/nvme7n1p3"
        node.mkdir(parents=True)
        (node / "partition").write_text("3\n")
        old = {"blockdevices": [
            {"path": "/dev/nvme7n1p3", "pkname": "/dev/nvme7n1", "parttype": installer.ESP_TYPE,
             "partuuid": GUID, "fstype": "vfat", "mountpoint": str(self.root)}]}
        def lsblk(command):
            if command[-1].endswith("MOUNTPOINTS"):
                raise subprocess.CalledProcessError(1, command, stderr="unknown column")
            return json.dumps(old)
        with mock.patch.object(installer, "run", side_effect=lsblk):
            self.assertEqual(installer.discover_esps(self.root / "blocks"), [self.esp])

    def test_failed_umount_never_deletes_mounted_contents(self):
        esp = replace(self.esp, mountpoints=())
        def run(command):
            if command[0] == "umount":
                raise subprocess.CalledProcessError(32, command, stderr="target is busy")
        with mock.patch.object(installer, "run", side_effect=run), \
                contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(subprocess.CalledProcessError):
                with installer.mounted_esp(esp) as path:
                    (path / "EFI").mkdir()
                    (path / "EFI/bootmgfw.efi").write_bytes(b"keep")
        self.assertEqual((path / "EFI/bootmgfw.efi").read_bytes(), b"keep")
        (path / "EFI/bootmgfw.efi").unlink()
        (path / "EFI").rmdir()
        path.rmdir()

    def test_mount_is_released_on_error(self):
        esp = replace(self.esp, mountpoints=())
        with mock.patch.object(installer, "run") as run:
            with self.assertRaises(RuntimeError):
                with installer.mounted_esp(esp) as path:
                    self.assertTrue(path.is_dir())
                    raise RuntimeError("test")
        self.assertEqual(run.call_args_list[0].args[0][:3], ["mount", "-t", "vfat"])
        self.assertEqual(run.call_args_list[1].args[0][0], "umount")

    def perform_install(self, firmware, mode="auto", text="", startup="default"):
        with mock.patch.object(installer, "run", side_effect=firmware), mock.patch.object(installer.os, "sync"), contextlib.redirect_stdout(self.output):
            return installer.install(self.esp, self.root, self.image, self.config, mode, text, startup)

    def test_install_default_and_repeat_without_duplicate_entry(self):
        firmware = Firmware()
        self.assertEqual(self.perform_install(firmware), "000A")
        destination = self.root / "EFI/CMPPREBOOT"
        self.assertEqual((destination / "CMPBOOT.EFI").read_bytes(), self.image.read_bytes())
        self.assertEqual((destination / "config.txt").read_text(), self.config)
        self.assertEqual(firmware.order, ["000A", "0001", "0002"])
        self.assertEqual(firmware.next, "0002")
        self.perform_install(firmware)
        self.assertEqual(sum("--create-only" in c for c in firmware.calls), 1)
        self.assertFalse((self.root / "EFI/BOOT/BOOTX64.EFI").exists())

    def test_new_efibootmgr_path_format(self):
        firmware = Firmware(existing=True)
        firmware.entries["000A"] = f"CMP 170HX Preboot HD(3,GPT,{GUID},0x800,0x10000)/{installer.EFI_PATH}"
        self.perform_install(firmware)
        self.assertFalse(any("--create-only" in c for c in firmware.calls))

    def test_created_entry_found_by_diff_and_cleaned_on_failure(self):
        firmware = Firmware()
        add = firmware.add_entry
        def add_unparsed():
            add()
            firmware.entries["000A"] = "CMP 170HX Preboot PciRoot(0x0)/Unrecognised()"
        firmware.add_entry = add_unparsed
        firmware.fail_order = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.perform_install(firmware)
        self.assertNotIn("000A", firmware.entries)

    def test_only_latest_backup_is_kept(self):
        firmware = Firmware()
        for _ in range(3):
            self.perform_install(firmware)
        self.assertEqual(len(list((self.root / "EFI/CMPPREBOOT/backups").iterdir())), 1)

    def test_next_boot_and_existing_boot_cfg(self):
        destination = self.root / "EFI/CMPPREBOOT"
        destination.mkdir(parents=True)
        old = "loader=\\EFI\\OS\\loader.efi\n"
        (destination / "boot.cfg").write_text(old)
        firmware = Firmware(existing=True)
        self.perform_install(firmware, mode="keep", startup="next")
        self.assertEqual(firmware.order, ["0001", "0002"])
        self.assertEqual(firmware.next, "000A")
        self.assertEqual((destination / "boot.cfg").read_text(), old)
        self.perform_install(firmware, mode="auto")
        self.assertFalse((destination / "boot.cfg").exists())
        backup, = (destination / "backups").iterdir()
        self.assertEqual((backup / "boot.cfg").read_text(), old)

    def test_missing_custom_loader_writes_nothing(self):
        firmware = Firmware()
        with self.assertRaises(ValueError):
            self.perform_install(firmware, "custom", "loader=\\EFI\\missing.efi\n")
        self.assertFalse((self.root / "EFI").exists())
        self.assertFalse(firmware.calls)

    def test_custom_loader_is_installed(self):
        loader = self.root / "EFI/OS/loader.efi"
        loader.parent.mkdir(parents=True)
        make_image(loader)
        boot = "loader=\\EFI\\OS\\loader.efi\noptions=quiet\n"
        self.perform_install(Firmware(), "custom", boot)
        self.assertEqual((self.root / "EFI/CMPPREBOOT/boot.cfg").read_text(), boot)
        self.parse_config(boot, boot=True)

    def test_bootnext_failure_restores_previous_next(self):
        firmware = Firmware()
        firmware.fail_next = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.perform_install(firmware, startup="next")
        self.assertEqual(firmware.next, "0002")
        self.assertEqual(firmware.order, ["0001", "0002"])
        self.assertNotIn("000A", firmware.entries)

    def test_partial_file_install_is_rolled_back(self):
        destination = self.root / "EFI/CMPPREBOOT"
        destination.mkdir(parents=True)
        (destination / "CMPBOOT.EFI").write_bytes(b"old-image")
        firmware = Firmware()
        write = installer.atomic_write
        failed = False
        def fail_config_once(path, data):
            nonlocal failed
            if path.name == "config.txt" and not failed:
                failed = True
                raise OSError("disk full")
            write(path, data)
        with mock.patch.object(installer, "atomic_write", side_effect=fail_config_once):
            with self.assertRaises(OSError):
                self.perform_install(firmware)
        self.assertEqual((destination / "CMPBOOT.EFI").read_bytes(), b"old-image")
        self.assertFalse((destination / "config.txt").exists())
        self.assertNotIn("000A", firmware.entries)

    def test_bootorder_failure_restores_files_and_removes_new_entry(self):
        destination = self.root / "EFI/CMPPREBOOT"
        destination.mkdir(parents=True)
        before = {name: ("old-" + name).encode() for name in installer.FILES}
        for name, content in before.items():
            (destination / name).write_bytes(content)
        firmware = Firmware()
        firmware.fail_order = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.perform_install(firmware)
        self.assertEqual(firmware.order, ["0001", "0002"])
        self.assertNotIn("000A", firmware.entries)
        for name, content in before.items():
            self.assertEqual((destination / name).read_bytes(), content)

    def test_existing_inactive_entry_restored_on_failure(self):
        firmware = Firmware(existing=True, active=False)
        firmware.fail_order = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.perform_install(firmware)
        self.assertIn("000A", firmware.entries)
        self.assertNotIn("000A", firmware.active)
        self.assertFalse((self.root / "EFI/CMPPREBOOT/config.txt").exists())

    def test_image_validation(self):
        installer.check_image(self.image)
        self.image.write_bytes(b"not an EFI")
        with self.assertRaises(ValueError):
            installer.check_image(self.image)
        make_image(self.image)
        data = bytearray(self.image.read_bytes())
        struct.pack_into("<H", data, 68, 0xaa64)
        self.image.write_bytes(data)
        with self.assertRaises(ValueError):
            installer.check_image(self.image)

    def test_dry_run_never_mutates_esp_or_boot_entries(self):
        with (mock.patch.object(installer.sys, "platform", "linux"),
              mock.patch.object(installer.platform, "machine", return_value="x86_64"),
              mock.patch.object(installer, "discover_gpus", return_value=[self.gpu]),
              mock.patch.object(installer, "discover_esps", return_value=[self.esp]),
              mock.patch.object(installer, "run", side_effect=AssertionError("no commands expected")),
              mock.patch.object(installer, "install", side_effect=AssertionError("no install expected")),
              mock.patch("builtins.input", side_effect=[""] * 10), contextlib.redirect_stdout(self.output)):
            result = installer.main(["--dry-run", "--efi", str(self.image), "--esp", str(self.root)])
        self.assertEqual(result, 0)
        self.assertFalse((self.root / "EFI").exists())
        self.assertIn(ECID, self.output.getvalue())

    def test_explicit_image_skips_build(self):
        args = argparse.Namespace(efi=str(self.image), efi_include=None, efi_libdir=None)
        image, build = installer.image_source(args)
        self.assertEqual(image, self.image.resolve())
        self.assertIsNone(build)

    def test_source_build_uses_requested_gnu_efi_paths(self):
        args = argparse.Namespace(efi=None, efi_include="/headers", efi_libdir="/libraries")
        image, command = installer.image_source(args)
        self.assertEqual(image, ROOT / "efi/build/preboot/cmp-preboot.efi")
        self.assertEqual(command, ["make", "-C", str(ROOT / "efi"), "all",
                                   "EFI_INCLUDE=/headers", "EFI_LIBDIR=/libraries"])


if __name__ == "__main__":
    unittest.main()
