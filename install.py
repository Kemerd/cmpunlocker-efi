#!/usr/bin/env python3
"""Interactive Linux x86_64 installer for CMP 170HX Preboot Unlock."""

import argparse
import contextlib
import csv
import dataclasses
import datetime
import json
import mmap
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent
ESP_TYPE = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
EFI_PATH = r"\EFI\CMPPREBOOT\CMPBOOT.EFI"
FILES = ("CMPBOOT.EFI", "config.txt", "boot.cfg")
DEFAULT_PROFILE = ROOT / "default-config.txt"


def detect_language(requested="auto", environ=None):
    """zh for Chinese locales, en otherwise; the Linux VT console has no CJK font."""
    if requested in ("zh", "en"):
        return requested
    environ = os.environ if environ is None else environ
    if environ.get("TERM") == "linux":
        return "en"
    for key in ("LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"):
        value = environ.get(key, "")
        if value:
            return "zh" if value.lower().startswith("zh") else "en"
    return "en"


LANG = detect_language()


def T(zh, en):
    return zh if LANG == "zh" else en


def keep_label():
    return T("保持现状", "Keep as is")


def no_open_tpc():
    return T("至少要开放一个 TPC。", "At least one TPC must stay open.")


@dataclasses.dataclass
class Gpu:
    bdf: str
    device: int
    ecid: str = ""
    error: str = ""
    name: str = "GA100"
    uuid: str = ""
    gpc: int = 0
    tpcs: tuple = ()


@dataclasses.dataclass
class Esp:
    device: str
    disk: str
    partition: int
    partuuid: str
    mountpoints: tuple


@dataclasses.dataclass
class BootState:
    text: str
    order: tuple
    next: str
    entries: dict


def run(command):
    return subprocess.run(command, check=True, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE).stdout


def decode_ecid(raw):
    if len(raw) != 7 or not any(raw) or any(v == 0xffffffff or v >> 16 == 0xbadf for v in raw):
        raise ValueError(T("ECID 寄存器返回无效值", "ECID registers returned invalid values"))
    low = ((raw[0] & 0xf) | ((raw[1] & 0x3f) << 4) |
           (raw[2] << 10) | ((raw[3] & 0x3fffff) << 42))
    high = (((raw[3] >> 22) & 0x3f) | ((raw[4] & 0x3f) << 6) |
            ((raw[5] & 0x1ff) << 12) | ((raw[6] & 0x1ff) << 21))
    if not (high or low):
        raise ValueError(T("ECID 为零", "ECID is zero"))
    return f"0x{high:08X}{low:016X}"


def probe_gpu(path, device):
    gpu = Gpu(path.name, device)
    confirmed = device == 0x2082
    try:
        with (path / "resource0").open("rb", buffering=0) as resource:
            with mmap.mmap(resource.fileno(), 0x821000, flags=mmap.MAP_SHARED,
                           prot=mmap.PROT_READ) as bar:
                def read32(offset):
                    return struct.unpack_from("<I", bar, offset)[0]
                boot0 = read32(0)
                if boot0 in (0, 0xffffffff) or boot0 >> 16 == 0xbadf:
                    raise ValueError(T(
                        "BAR0 返回无效的 BOOT0；显卡可能未启用内存解码，可先加载驱动，"
                        f"或执行 echo 1 > /sys/bus/pci/devices/{path.name}/enable",
                        "BAR0 returned an invalid BOOT0; memory decoding may be off. Load the driver "
                        f"or run echo 1 > /sys/bus/pci/devices/{path.name}/enable"))
                if boot0 & 0xfff00000 != 0x17000000:
                    return None
                confirmed = True
                raw = [read32(0x82025c + 4 * i) for i in range(7)]
                again = [read32(0x82025c + 4 * i) for i in range(7)]
                if raw != again:
                    raise ValueError(T("两次 ECID 读取不一致", "two ECID reads disagree"))
                gpu.ecid = decode_ecid(raw)
                masks = [read32(0x820350)] + [read32(0x820760 + 4 * i) for i in range(8)]
                if all(v != 0xffffffff and v >> 16 != 0xbadf for v in masks):
                    gpu.gpc = masks[0] & 0xff
                    gpu.tpcs = tuple(v & 0xff for v in masks[1:])
    except (OSError, ValueError) as error:
        gpu.error = str(error)
    return gpu if confirmed else None


def gpu_labels():
    if not shutil.which("nvidia-smi"):
        return {}
    try:
        result = subprocess.run(
            ["nvidia-smi", "--query-gpu=pci.bus_id,uuid,name", "--format=csv,noheader"],
            check=True, capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return {}
    labels = {}
    for row in csv.reader(result.stdout.splitlines()):
        if len(row) != 3:
            continue
        bdf, uuid, name = (value.strip() for value in row)
        match = re.fullmatch(r"([0-9a-fA-F]+):([0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7])", bdf)
        if match:
            labels[f"{int(match[1], 16):04x}:{match[2].lower()}"] = (uuid, name)
    return labels


def discover_gpus(sysfs=Path("/sys/bus/pci/devices")):
    cards = []
    labels = gpu_labels()
    for path in sorted(sysfs.iterdir()):
        if int((path / "vendor").read_text(), 16) != 0x10de:
            continue
        if int((path / "class").read_text(), 16) >> 16 != 3:
            continue
        gpu = probe_gpu(path, int((path / "device").read_text(), 16))
        if gpu is not None:
            gpu.uuid, gpu.name = labels.get(gpu.bdf, ("", "CMP 170HX / GA100"))
            cards.append(gpu)
    return cards


def ask(prompt, default=""):
    suffix = f" [{default}]" if default != "" else ""
    answer = input(prompt + suffix + ": ").strip()
    return answer if answer else str(default)


def yes(prompt, default=False):
    while True:
        answer = ask(prompt + " (y/n)", "y" if default else "n").lower()
        if answer in ("y", "yes"):
            return True
        if answer in ("n", "no"):
            return False
        print(T("请输入 y 或 n。", "Please enter y or n."))


def choice(prompt, options, default):
    print(prompt)
    for key, label in options.items():
        print(f"  {key}. {label}")
    while True:
        value = ask(T("选择", "Choice"), default)
        if value in options:
            return value
        print(T("请选择上面列出的编号。", "Please pick one of the numbers above."))


def hexadecimal(prompt, maximum, default="", minimum=0):
    if default != "":
        hint = T("（十六进制，回车使用默认值）", " (hex, Enter for default)")
    else:
        hint = T("（十六进制，留空不修改）", " (hex, leave empty to skip)")
    while True:
        value = ask(prompt + hint, default)
        if not value:
            return None
        try:
            number = int(value, 16)
        except ValueError:
            number = -1
        if minimum <= number <= maximum:
            return number
        print(T(f"请输入 0x{minimum:x}–0x{maximum:x}。", f"Enter a value in 0x{minimum:x}–0x{maximum:x}."))


def ecid_input(gpu):
    if gpu.ecid:
        return gpu.ecid
    print(T(f"自动读取失败：{gpu.error}。可从 EFI 的 probe.log 获取 ECID 后填写。",
            f"Automatic read failed: {gpu.error}. You can take the ECID from the EFI probe.log."))
    while True:
        value = ask(T("ECID（24 位十六进制，留空跳过此卡）", "ECID (24 hex digits, empty to skip this card)"))
        if not value:
            return ""
        value = re.sub(r"^0[xX]", "", value)
        if re.fullmatch(r"[0-9a-fA-F]{24}", value) and int(value, 16):
            return "0x" + value.upper()
        print(T("ECID 必须是非零的 24 位十六进制数。", "The ECID must be a non-zero 24-digit hex number."))


def mask_grid(gpc, tpcs):
    """Rows are GPC0-7, columns TPC0-7; 1 means masked."""
    return [[1] * 8 if (gpc >> g) & 1 else
            [((tpcs[g] >> t) & 1) if tpcs else 0 for t in range(8)] for g in range(8)]


def grid_masks(grid):
    tpcs = tuple(sum(bit << t for t, bit in enumerate(row)) for row in grid)
    gpc = sum(1 << g for g, mask in enumerate(tpcs) if mask == 0xff)
    return gpc, tpcs


def open_tpcs(grid):
    return sum(row.count(0) for row in grid)


def grid_help():
    return T("方向键/hjkl 移动  空格 切换  a 全部开放  r 恢复读取值  回车 确认  q 取消",
             "arrows/hjkl move  space toggle  a open all  r reset to detected  Enter confirm  q cancel")


def grid_title():
    return T("TPC 屏蔽矩阵（1 = 屏蔽，0 = 开放）", "TPC mask matrix (1 = masked, 0 = open)")


def full_gpc_note():
    return T("  整个 GPC 关闭", "  whole GPC disabled")


def grid_lines(grid):
    lines = ["        " + " ".join(f"T{t}" for t in range(8))]
    for g, row in enumerate(grid):
        note = full_gpc_note() if all(row) else ""
        lines.append(f"GPC{g}    " + " ".join(f" {bit}" for bit in row) + note)
    count = open_tpcs(grid)
    lines.append(T(f"开放 TPC {count}/64，SM {count * 2}/128", f"Open TPCs {count}/64, SMs {count * 2}/128"))
    return lines


def edit_grid_text(grid, original):
    print(T("TPC 屏蔽矩阵（1 = 屏蔽，0 = 开放）。输入 \"GPC TPC\" 切换一格，例如 1 0；"
            "a 全部开放，r 恢复读取值，回车确认，q 取消。",
            "TPC mask matrix (1 = masked, 0 = open). Enter \"GPC TPC\" to toggle a cell, e.g. 1 0; "
            "a opens all, r resets to detected, Enter confirms, q cancels."))
    while True:
        print("\n".join(grid_lines(grid)))
        value = input(T("切换: ", "Toggle: ")).strip().lower()
        if not value:
            if open_tpcs(grid):
                return grid
            print(no_open_tpc())
        elif value == "q":
            return None
        elif value == "a":
            grid = [[0] * 8 for _ in range(8)]
        elif value == "r":
            grid = [row[:] for row in original]
        elif re.fullmatch(r"[0-7][\s,]+[0-7]", value):
            g, t = int(value[0]), int(value[-1])
            grid[g][t] ^= 1
        else:
            print(T("格式：GPC TPC，两个数字都是 0–7。", "Format: GPC TPC, both 0–7."))


def edit_grid_curses(grid, original):
    import curses
    import locale
    locale.setlocale(locale.LC_ALL, "")

    def body(screen):
        nonlocal grid
        with contextlib.suppress(curses.error):
            curses.curs_set(0)
        screen.keypad(True)
        row = col = 0
        message = ""
        moves = {curses.KEY_UP: (-1, 0), "k": (-1, 0), curses.KEY_DOWN: (1, 0), "j": (1, 0),
                 curses.KEY_LEFT: (0, -1), "h": (0, -1), curses.KEY_RIGHT: (0, 1), "l": (0, 1)}
        while True:
            screen.erase()
            lines = grid_lines(grid)
            try:
                screen.addstr(0, 0, grid_title())
                screen.addstr(2, 0, lines[0])
                for g in range(8):
                    screen.addstr(3 + g, 0, f"GPC{g}    ")
                    for t in range(8):
                        attr = curses.A_BOLD if grid[g][t] != original[g][t] else curses.A_NORMAL
                        if (g, t) == (row, col):
                            attr |= curses.A_REVERSE
                        screen.addstr(3 + g, 8 + 3 * t, f" {grid[g][t]}", attr)
                    if all(grid[g]):
                        screen.addstr(3 + g, 8 + 24, full_gpc_note())
                screen.addstr(12, 0, lines[-1])
                screen.addstr(14, 0, grid_help())
                if message:
                    screen.addstr(15, 0, message)
            except curses.error:
                pass
            screen.refresh()
            key = screen.get_wch()
            message = ""
            if key in moves:
                row = (row + moves[key][0]) % 8
                col = (col + moves[key][1]) % 8
            elif key == " ":
                grid[row][col] ^= 1
            elif key == "a":
                grid = [[0] * 8 for _ in range(8)]
            elif key == "r":
                grid = [line[:] for line in original]
            elif key in ("\n", "\r", curses.KEY_ENTER):
                if open_tpcs(grid):
                    return grid
                message = no_open_tpc()
            elif key in ("q", "\x1b"):
                return None

    return curses.wrapper(body)


def edit_grid(grid, original):
    if sys.stdin.isatty() and sys.stdout.isatty() and os.environ.get("TERM", "dumb") != "dumb":
        try:
            return edit_grid_curses(grid, original)
        except Exception as error:  # curses unavailable or terminal unsupported
            print(T(f"无法打开矩阵界面（{error}），改用文本模式。", f"Cannot open the matrix UI ({error}); using text mode."))
    return edit_grid_text(grid, original)


def default_profile(path=DEFAULT_PROFILE):
    """Settings from default-config.txt, or None when the file is missing or unusable."""
    try:
        lines = [line.strip() for line in path.read_text(encoding="utf-8").splitlines()]
        pairs = [line.split("=", 1) for line in lines if line and not line.startswith("#")]
        profile = {key.strip(): int(value, 16) for key, value in pairs}
        if not profile or len(profile) != len(pairs) or {"version", "ecid", "device", "scope"} & set(profile):
            raise ValueError(T("只能包含设置项，且不能重复", "only settings are allowed, each at most once"))
        return profile
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as error:
        print(T(f"忽略 {path.name}：{error}", f"Ignoring {path.name}: {error}"))
        return None


def configure_gpu(gpu):
    print(T(f"\n{gpu.bdf}  {gpu.name}  当前 Device ID=0x{gpu.device:04x}",
            f"\n{gpu.bdf}  {gpu.name}  current Device ID=0x{gpu.device:04x}"))
    unknown = T("未取得", "unavailable")
    print(f"UUID: {gpu.uuid or unknown}  ECID: {gpu.ecid or unknown}")
    if not yes(T("为这张卡生成配置", "Configure this card"), True):
        return None
    ecid = ecid_input(gpu)
    if not ecid:
        return None
    device = 0x2082
    if gpu.device != device:
        print(T("已覆盖 PCI ID 的 170HX 仍应匹配原始 0x2082；真正的其他 GA100 型号请填写其原始 ID。",
                "A 170HX with an overridden PCI ID should still match the original 0x2082; for a genuinely different GA100 model, enter its original ID."))
        device = hexadecimal(T("启动时匹配的 Device ID", "Device ID to match at boot"), 0xffff, "0x2082", 1)
    config = {"ecid": ecid, "device": device}
    profile = default_profile() if device == 0x2082 else None
    if profile:
        print(T("默认配置（default-config.txt）：", "Default profile (default-config.txt): ") +
              " ".join(f"{key}=0x{value:x}" for key, value in profile.items()))
        print(T("注意：屏蔽表来自另一张卡，坏单元因卡而异；启用后请在满载下测试。设置断电即失效，不烧熔丝。",
                "Note: the masks come from another card and bad units differ per card; test under load. "
                "Settings are lost at power-off and no fuse is burned."))
        if choice(T("配置方式", "Setup"), {"1": T("使用默认配置", "Use the default profile"),
                                         "2": T("逐项选择", "Choose each setting")}, "1") == "1":
            return {**config, **profile}
    if yes(T("启用 40GB 显存初始化（同时初始化核心拓扑和 NAFLL）", "Enable 40GB VRAM initialization (also initializes core topology and NAFLL)"), True):
        config["initialize"] = 1
        if device == 0x2082 and yes(T("实验性：启用全部 12 个显存分区并设为 48GB", "Experimental: enable all 12 memory partitions and set 48GB"), False):
            config["vram48"] = 1
    topologies = {"0": keep_label(), "1": T("编辑 TPC 屏蔽矩阵", "Edit the TPC mask matrix")}
    if not config.get("vram48"):
        topologies["2"] = T("从当前屏蔽中清除指定位", "Clear given bits from the current masks")
    topology = choice(T("SM / TPC 配置", "SM / TPC configuration"), topologies, "0")
    if topology == "1":
        if not gpu.tpcs:
            print(T("未读到当前屏蔽表，矩阵从全 0 开始，请按已测试的坏 TPC 位置标记。",
                    "Current masks could not be read; the matrix starts all 0. Mark the bad TPCs you have tested."))
        original = mask_grid(gpu.gpc, gpu.tpcs)
        grid = edit_grid([row[:] for row in original], original)
        if grid is None:
            print(T("已取消，SM / TPC 保持现状。", "Cancelled; SM / TPC left unchanged."))
        elif gpu.tpcs and grid == original:
            print(T("屏蔽矩阵未改变，SM / TPC 保持现状。", "Matrix unchanged; SM / TPC left unchanged."))
        else:
            gpc, tpcs = grid_masks(grid)
            config["gpc"] = gpc
            config.update((f"tpc{i}", mask) for i, mask in enumerate(tpcs))
            count = open_tpcs(grid)
            print(T(f"开放 {count} 个 TPC，共 {count * 2} SM。", f"{count} TPCs open, {count * 2} SMs."))
            if not config.get("vram48") and yes(T("重新触发 GPC4/5 的 TPC 状态锁存（tpc128）", "Re-strobe the GPC4/5 TPC status latch (tpc128)"), count == 64):
                config["tpc128"] = 1
    elif topology == "2":
        for field, label in (("tpc_clear", "GPC0–3"), ("tpc_clear2", "GPC4–7")):
            value = hexadecimal(T(f"{label} 清除位图（每个 GPC 占 8 bit）", f"{label} clear bitmap (8 bits per GPC)"), 0xffffffff, "0x0")
            if value:
                config[field] = value
        if (config.get("tpc_clear") or config.get("tpc_clear2")) and yes(T("清除后强制重新锁存", "Force a re-strobe after clearing"), True):
            config["reconfig_force"] = 1
    if not config.get("initialize") and yes(T("单独修复 NAFLL 核心时钟", "Repair the NAFLL core clocks only"), False):
        config["nafll_repair"] = 1
    generation = choice(T("PCIe 目标速率", "PCIe target speed"), {"0": keep_label(), "2": "Gen2", "3": "Gen3", "4": "Gen4"}, "0")
    if generation != "0":
        config["pcie"] = int(generation)
    if gpu.device != device:
        print(T("当前身份已与原始 ID 不同；若要保留覆盖后的身份，请选择对应型号或自定义 ID。",
                "The current identity differs from the original ID; to keep the overridden identity, pick the matching model or a custom ID."))
    identity = choice(T("PCI 身份", "PCI identity"), {"0": keep_label(), "1": "A100 PCIe 40GB (20f1 / 145f)",
                                                    "2": T("自定义", "Custom")}, "0")
    if identity == "1":
        config.update(pci_device_id=0x20f1, subsystem_id=0x145f)
    elif identity == "2":
        for field in ("pci_device_id", "subsystem_id", "dev_id"):
            value = hexadecimal(field, 0xffff, minimum=1)
            if value is not None:
                config[field] = value
    if not config.get("vram48") and yes(T("启用 MIG 准备", "Enable MIG preparation"), False):
        config["mig_prepare"] = 1
    if yes(T("启用 PCIe P2P 解锁（多卡直连）", "Enable PCIe P2P unlock (multi-GPU peer-to-peer)"), False):
        config["p2p"] = 1
    if yes(T("填写高级核心体质参数 IDDQ / Speedo", "Set advanced silicon parameters IDDQ / Speedo"), False):
        for field in ("iddq", "speedo"):
            value = hexadecimal(field, 0xffffffff)
            if value is not None:
                config[field] = value
    return config


def render_config(configs):
    if not 1 <= len(configs) <= 16:
        raise ValueError(T("请选择 1–16 张卡。", "Select 1–16 cards."))
    if len({config["ecid"].lower() for config in configs}) != len(configs):
        raise ValueError(T("所选卡的 ECID 重复，请核对手工输入。", "Duplicate ECIDs among the selected cards; check manual input."))
    records = []
    for config in configs:
        records.append("\n".join(f"{key}={value if key == 'ecid' else f'0x{value:x}'}"
                                 for key, value in config.items()))
    return "version=1\n" + "\n---\n".join(records) + "\n"


def discover_esps(block_sysfs=Path("/sys/class/block")):
    command = ["lsblk", "--json", "--paths", "--list", "--output",
               "PATH,PKNAME,PARTTYPE,PARTUUID,FSTYPE,MOUNTPOINTS"]
    try:
        data = json.loads(run(command))
    except subprocess.CalledProcessError:
        # util-linux < 2.37 has no MOUNTPOINTS column.
        command[-1] = command[-1].replace("MOUNTPOINTS", "MOUNTPOINT")
        data = json.loads(run(command))
        for block in data["blockdevices"]:
            block["mountpoints"] = [block.pop("mountpoint", None)]
    esps = []
    for block in data["blockdevices"]:
        if (block.get("parttype") or "").lower() != ESP_TYPE:
            continue
        path = block["path"]
        parent = block.get("pkname")
        if not parent:
            continue
        disk = parent if parent.startswith("/") else "/dev/" + parent
        partition = int((block_sysfs / Path(path).name / "partition").read_text())
        esps.append(Esp(path, disk, partition, block["partuuid"],
                        tuple(p for p in block.get("mountpoints") or [] if p)))
    return esps


def choose_esp(esps, requested):
    if not esps:
        raise ValueError(T("没有找到 GPT EFI 系统分区（ESP）。", "No GPT EFI system partition (ESP) found."))
    if requested:
        path = str(Path(requested).resolve())
        for esp in esps:
            if path == str(Path(esp.device).resolve()) or any(path == str(Path(p).resolve()) for p in esp.mountpoints):
                return esp
        raise ValueError(T("--esp 必须指向检测到的 ESP 块设备或其挂载根目录。", "--esp must point to a detected ESP block device or its mount root."))
    options = {str(i): f"{esp.device}  {', '.join(esp.mountpoints) or T('未挂载', 'not mounted')}"
               for i, esp in enumerate(esps, 1)}
    default = next((str(i) for i, esp in enumerate(esps, 1)
                    if any(p in ("/boot/efi", "/efi") for p in esp.mountpoints)), "1")
    return esps[int(choice(T("选择安装用 ESP", "Select the ESP to install to"), options, default)) - 1]


@contextlib.contextmanager
def mounted_esp(esp):
    if esp.mountpoints:
        yield Path(esp.mountpoints[0])
        return
    # mkdtemp + rmdir: rmdir refuses a non-empty (still mounted) directory,
    # so a failed umount can never delete the ESP contents.
    directory = tempfile.mkdtemp(prefix="cmp-preboot-esp-")
    try:
        run(["mount", "-t", "vfat", esp.device, directory])
    except BaseException:
        os.rmdir(directory)
        raise
    try:
        yield Path(directory)
    finally:
        try:
            run(["umount", directory])
        except subprocess.CalledProcessError:
            print(T(f"ESP 卸载失败，仍挂载在 {directory}，请手动 umount。",
                    f"Failed to unmount the ESP; it is still mounted at {directory}. Please umount it manually."), file=sys.stderr)
            raise
        os.rmdir(directory)


def configure_boot(existing):
    options = {"auto": T("按固件 BootOrder 启动后续项目（不使用 boot.cfg）",
                         "Continue with the firmware BootOrder (no boot.cfg)"),
               "custom": T("指定同一 ESP 内的下一级 EFI 路径", "Specify the next-stage EFI path on the same ESP")}
    if existing is None:
        options = {"keep": T("保留 ESP 上已有的 boot.cfg（ESP 未挂载，无法确认是否存在）",
                             "Keep the existing boot.cfg on the ESP (ESP not mounted, existence unknown)"), **options}
    elif existing:
        options = {"keep": T("保留现有 boot.cfg", "Keep the existing boot.cfg"), **options}
    mode = choice(T("系统引导方式", "How to boot the system"), options, "keep" if existing else "auto")
    if mode != "custom":
        return mode, ""
    while True:
        loader = ask(T(r"下一级 EFI 路径，例如 \EFI\Microsoft\Boot\bootmgfw.efi",
                       r"Next-stage EFI path, e.g. \EFI\Microsoft\Boot\bootmgfw.efi")).replace("/", "\\")
        parts = loader.split("\\")[1:]
        if (loader.startswith("\\") and parts and all(p and p not in (".", "..") and not p.endswith((".", " ")) for p in parts)
                and loader.lower().endswith(".efi") and loader.lower() != EFI_PATH.lower()
                and all(32 <= ord(c) < 127 and c not in ':*?"<>|' for c in loader)
                and len(loader) <= 255):
            break
        print(T("请输入 ESP 内以反斜杠开头的 EFI 路径，不能指向安装器自身。",
                "Enter an EFI path on the ESP starting with a backslash; it must not point to this program."))
    options_text = ask(T("引导参数（留空不传）", "Boot options (empty for none)"))
    if len(options_text) > 1023 or any((ord(c) < 32 and c != "\t") or ord(c) > 126 for c in options_text):
        raise ValueError(T("引导参数必须是不超过 1023 字符的 ASCII 文本。", "Boot options must be ASCII text of at most 1023 characters."))
    return mode, f"loader={loader}\n" + (f"options={options_text}\n" if options_text else "")


def parse_boot_state(text):
    order = re.search(r"^BootOrder:\s*([0-9A-Fa-f,]+)", text, re.M)
    next_entry = re.search(r"^BootNext:\s*([0-9A-Fa-f]{4})", text, re.M)
    entries = dict(re.findall(r"^Boot([0-9A-Fa-f]{4})\*?\s+(.+)$", text, re.M))
    return BootState(text, tuple(order[1].upper().split(",")) if order else (),
                     next_entry[1].upper() if next_entry else "",
                     {key.upper(): value for key, value in entries.items()})


def matching_entry(state, esp):
    for number, entry in state.entries.items():
        partition = re.search(r"HD\((\d+),GPT,([^,]+),", entry, re.I)
        # efibootmgr/efivar < 38 prints /File(\\path), newer versions print /\\path.
        file_path = (re.search(r"/File\(([^)]+)\)", entry, re.I)
                     or re.search(r"\)/(\\[^\s)]+)", entry))
        if (partition and file_path and int(partition[1]) == esp.partition
                and partition[2].lower() == esp.partuuid.lower()
                and file_path[1].lower() == EFI_PATH.lower()):
            return number
    return None


def atomic_write(path, content):
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".cmp-", delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(content)
            stream.flush()
            os.fsync(stream.fileno())
        except BaseException:
            temporary.unlink()
            raise
    try:
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def install(esp, mountpoint, image, config, boot_mode, boot_text, startup):
    if boot_mode == "custom":
        loader = boot_text.splitlines()[0].split("=", 1)[1]
        if not mountpoint.joinpath(*loader.lstrip("\\").split("\\")).is_file():
            raise ValueError(T("指定的下一级 EFI 在所选 ESP 中不存在：", "The next-stage EFI does not exist on the selected ESP: ") + loader)
    destination = mountpoint / "EFI" / "CMPPREBOOT"
    destination.mkdir(parents=True, exist_ok=True)
    state = parse_boot_state(run(["efibootmgr", "--verbose"]))
    (destination / "backups").mkdir(exist_ok=True)
    backup = Path(tempfile.mkdtemp(prefix=datetime.datetime.now().strftime("%Y%m%d-%H%M%S-"),
                                  dir=destination / "backups"))
    (backup / "efibootmgr-before.txt").write_text(state.text)
    originals = {name: (destination / name).exists() for name in FILES}
    for name, exists in originals.items():
        if exists:
            shutil.copy2(destination / name, backup / name)
    created = None
    reactivated = None
    startup_attempted = False
    try:
        atomic_write(destination / "CMPBOOT.EFI", image.read_bytes())
        atomic_write(destination / "config.txt", config.encode("utf-8"))
        if boot_mode == "auto":
            (destination / "boot.cfg").unlink(missing_ok=True)
        elif boot_mode == "custom":
            atomic_write(destination / "boot.cfg", boot_text.encode("utf-8"))
        os.sync()
        entry = matching_entry(state, esp)
        if entry is None:
            run(["efibootmgr", "--create-only", "--disk", esp.disk, "--part", str(esp.partition),
                 "--label", "CMP 170HX Preboot", "--loader", EFI_PATH])
            updated = parse_boot_state(run(["efibootmgr", "--verbose"]))
            new = [number for number in updated.entries if number not in state.entries]
            if len(new) != 1:
                raise RuntimeError(T("无法确定新建的启动项，请查看 efibootmgr -v；备份位于 ",
                                     "Cannot identify the new boot entry; check efibootmgr -v. Backup: ") + str(backup))
            created = entry = new[0]
        if not created and not re.search(r"^Boot" + entry + r"\*", state.text, re.M | re.I):
            reactivated = entry
        run(["efibootmgr", "--bootnum", entry, "--active"])
        startup_attempted = True
        if startup == "next":
            run(["efibootmgr", "--bootnext", entry])
        else:
            order = (entry,) + tuple(number for number in state.order if number != entry)
            run(["efibootmgr", "--bootorder", ",".join(order)])
        final = parse_boot_state(run(["efibootmgr", "--verbose"]))
        if (startup == "next" and final.next != entry) or (startup == "default" and final.order[:1] != (entry,)):
            raise RuntimeError(T("启动项设置未生效", "The boot entry setting did not take effect"))
    except (Exception, KeyboardInterrupt):
        for name, exists in originals.items():
            if exists:
                atomic_write(destination / name, (backup / name).read_bytes())
            else:
                (destination / name).unlink(missing_ok=True)
        if startup_attempted:
            try:
                if startup == "next":
                    run(["efibootmgr", "--bootnext", state.next] if state.next else ["efibootmgr", "--delete-bootnext"])
                else:
                    run(["efibootmgr", "--bootorder", ",".join(state.order)] if state.order else ["efibootmgr", "--delete-bootorder"])
            except subprocess.CalledProcessError as error:
                print(T(f"启动顺序恢复失败：{error.stderr}；原状态：{backup}",
                        f"Failed to restore the boot order: {error.stderr}; original state: {backup}"), file=sys.stderr)
        if reactivated:
            try:
                run(["efibootmgr", "--bootnum", reactivated, "--inactive"])
            except subprocess.CalledProcessError as error:
                print(T(f"启动项启用状态恢复失败：{error.stderr}", f"Failed to restore the entry's active flag: {error.stderr}"), file=sys.stderr)
        if created:
            try:
                run(["efibootmgr", "--bootnum", created, "--delete-bootnum"])
            except subprocess.CalledProcessError as error:
                print(T(f"临时启动项清理失败：{error.stderr}", f"Failed to remove the new boot entry: {error.stderr}"), file=sys.stderr)
        os.sync()
        raise
    for old in (destination / "backups").iterdir():
        if old != backup and old.is_dir():
            shutil.rmtree(old)
    print(T(f"\n安装完成：{destination}\n启动项：Boot{entry}\n备份：{backup}",
            f"\nInstalled: {destination}\nBoot entry: Boot{entry}\nBackup: {backup}"))
    if startup == "default" and final.next and final.next != entry:
        print(T(f"保留了原有 BootNext={final.next}，该启动项会优先执行一次，随后默认入口生效。",
                f"The existing BootNext={final.next} was kept; it runs once first, then the default entry takes over."))
    print(T("没有重启。下次启动后可查看 EFI/CMPPREBOOT/probe.log，并在系统中确认解锁结果。",
            "Not rebooted. After the next boot, check EFI/CMPPREBOOT/probe.log and verify the result in the OS."))
    return entry


def image_source(args):
    if args.efi:
        return Path(args.efi).resolve(), None
    if (ROOT / "efi" / "Makefile").is_file():
        command = ["make", "-C", str(ROOT / "efi"), "all"]
        include = args.efi_include or "/usr/include/efi"
        library = args.efi_libdir or next((p for p in ("/usr/lib64", "/usr/lib", "/usr/lib/x86_64-linux-gnu")
                                          if (Path(p) / "crt0-efi-x86_64.o").is_file()), "/usr/lib64")
        command += ["EFI_INCLUDE=" + include, "EFI_LIBDIR=" + library]
        return ROOT / "efi" / "build" / "preboot" / "cmp-preboot.efi", command
    return ROOT / "cmp-preboot.efi", None


def restore_build_owner():
    """Give a sudo-run build back to the invoking user."""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    build = ROOT / "efi" / "build"
    if os.geteuid() != 0 or not uid or not build.exists():
        return
    for path in (build, *build.rglob("*")):
        os.chown(path, int(uid), int(gid or uid), follow_symlinks=False)


def check_image(path):
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b"MZ":
        raise ValueError(T("不是有效的 x64 EFI 映像：", "Not a valid x64 EFI image: ") + str(path))
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    if (pe + 94 > len(data) or data[pe:pe + 4] != b"PE\0\0"
            or struct.unpack_from("<H", data, pe + 4)[0] != 0x8664
            or struct.unpack_from("<H", data, pe + 24)[0] != 0x20b
            or struct.unpack_from("<H", data, pe + 92)[0] != 10):
        raise ValueError(T("需要 x86_64 EFI application 映像：", "An x86_64 EFI application image is required: ") + str(path))


def main(argv=None):
    global LANG
    pre = argparse.ArgumentParser(add_help=False)
    pre.add_argument("--lang", choices=("auto", "zh", "en"), default="auto")
    LANG = detect_language(pre.parse_known_args(argv)[0].lang)
    parser = argparse.ArgumentParser(description=__doc__, epilog=T(
        "用法：sudo python3 install.py；仅预览：sudo python3 install.py --dry-run",
        "Usage: sudo python3 install.py; preview only: sudo python3 install.py --dry-run"))
    parser.add_argument("--list", action="store_true", help=T("只读列出检测到的 GA100 显卡及 ECID", "list detected GA100 cards and ECIDs (read-only)"))
    parser.add_argument("--dry-run", action="store_true", help=T("交互生成配置并显示计划，不构建、不挂载、不写入", "build the config interactively and show the plan; no build, mount or writes"))
    parser.add_argument("--efi", help=T("使用指定 EFI 映像，跳过构建", "use this EFI image and skip the build"))
    parser.add_argument("--esp", help=T("指定 ESP 挂载根目录或块设备", "ESP mount root or block device"))
    parser.add_argument("--efi-include", help=T("GNU-EFI 头文件目录", "GNU-EFI header directory"))
    parser.add_argument("--efi-libdir", help=T("GNU-EFI 库目录", "GNU-EFI library directory"))
    parser.add_argument("--lang", choices=("auto", "zh", "en"), default="auto",
                        help=T("界面语言，默认按系统语言自动选择", "interface language; auto follows the system locale"))
    args = parser.parse_args(argv)
    if sys.platform != "linux" or platform.machine().lower() not in ("x86_64", "amd64"):
        raise ValueError(T("安装器需要 Linux x86_64；EFI 本身支持 AMD/Intel x64 UEFI。",
                           "The installer needs Linux x86_64; the EFI itself runs on AMD/Intel x64 UEFI."))
    if not args.list and not args.dry_run:
        if os.geteuid() != 0:
            raise ValueError(T("请使用 sudo python3 install.py 运行。", "Please run with sudo python3 install.py."))
        if not Path("/sys/firmware/efi/efivars").is_dir():
            raise ValueError(T("当前系统未以 UEFI 模式启动，或 efivarfs 未挂载。", "The system was not booted in UEFI mode, or efivarfs is not mounted."))
    cards = discover_gpus()
    if args.list:
        for gpu in cards:
            print(f"{gpu.bdf} {gpu.name} device=0x{gpu.device:04x} uuid={gpu.uuid or '-'} ecid={gpu.ecid or '-'}")
            if gpu.error:
                print("  " + gpu.error)
        return 0 if cards else 1
    if not cards:
        raise ValueError(T("没有检测到 CMP 170HX / GA100；可先用 --list 检查，读取 BAR0 通常需要 root。",
                           "No CMP 170HX / GA100 detected; check with --list. Reading BAR0 usually needs root."))
    configs = [config for gpu in cards if (config := configure_gpu(gpu)) is not None]
    if not configs:
        print(T("未选择显卡，没有安装。", "No card selected; nothing installed."))
        return 0
    config = render_config(configs)
    esp = choose_esp(discover_esps(), args.esp)
    if args.dry_run:
        return finish(args, esp, Path(esp.mountpoints[0]) if esp.mountpoints else None, config)
    with mounted_esp(esp) as mountpoint:
        return finish(args, esp, mountpoint, config)


def finish(args, esp, mountpoint, config):
    existing = (mountpoint / "EFI/CMPPREBOOT/boot.cfg").exists() if mountpoint else None
    boot_mode, boot_text = configure_boot(existing)
    startup = choice(T("安装后的启动方式", "Startup after install"), {
        "default": T("设为默认入口，保留原有系统启动项", "Make it the default entry, keep the existing OS entries"),
        "next": T("只在下一次启动使用（BootNext）", "Use it for the next boot only (BootNext)")}, "default")
    image, build = image_source(args)
    if not build:
        check_image(image)
    print(T(f"\n将安装到 {esp.device} 的 EFI/CMPPREBOOT，完整替换 config.txt；未选择的卡不会配置。",
            f"\nWill install to EFI/CMPPREBOOT on {esp.device}, replacing config.txt entirely; unselected cards are not configured."))
    print("--- config.txt ---\n" + config, end="")
    print(f"EFI: {image}\nboot.cfg: {boot_mode}\n" + T("启动方式", "Startup") + f": {startup}")
    if boot_text:
        print(boot_text, end="")
    if build:
        print(T("构建命令：", "Build command: ") + " ".join(build))
    for variable in Path("/sys/firmware/efi/efivars").glob("SecureBoot-*"):
        data = variable.read_bytes()
        if len(data) >= 5 and data[4]:
            print(T("Secure Boot 已开启：请确保指定的 EFI 已签名且密钥受信任；本脚本不修改 Secure Boot。",
                    "Secure Boot is on: the EFI must be signed with a trusted key; this script does not change Secure Boot."))
    if args.dry_run:
        print(T("预览结束，没有构建、挂载、写文件或修改启动项。", "Preview done; nothing was built, mounted, written or changed."))
        return 0
    if not yes(T("确认备份原文件并安装", "Back up the existing files and install"), False):
        print(T("已取消。", "Cancelled."))
        return 0
    if build:
        print(T("构建 EFI；需要 GCC、binutils、make 和 GNU-EFI。", "Building the EFI; needs GCC, binutils, make and GNU-EFI."))
        try:
            print(run(build))
        finally:
            restore_build_owner()
    check_image(image)
    install(esp, mountpoint, image, config, boot_mode, boot_text, startup)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyboardInterrupt, EOFError):
        print(T("\n已取消。", "\nCancelled."), file=sys.stderr)
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(T(f"安装失败：{error}", f"Install failed: {error}"), file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError):
            print(error.stderr, file=sys.stderr)
        sys.exit(1)
