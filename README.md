# CMP 170HX Preboot Unlock

English | [中文](README.zh.md)

A fork of [lixiangwuxian/cmpunlocker-efi](https://github.com/lixiangwuxian/cmpunlocker-efi). It adds an editable default profile, a Linux step that restores PCIe Gen4 after the driver loads, and an experimental 48GB option.

A UEFI x64 application that, before the OS boots, rewrites the software fuses of a CMP 170HX (GA100, 10GB variant) and writes registers to unlock its features, according to a config file.

Supported:

- SM/TPC floorsweeping
- Core configuration and NAFLL
- PCIe link speed (Gen2–Gen4)
- VRAM 10GB → 40GB (48GB is experimental and froze under load on the one card tested)
- PCI device ID / subsystem ID
- MIG preparation
- PCIe P2P (multi-GPU peer-to-peer)

Once configuration is done, the program starts the next-stage loader via `LoadImage` / `StartImage`. Nothing stays resident.

## Prerequisites

First unlock the card's DSOV fuses with [170hx-rir-tool](https://github.com/lixiangwuxian/170hx-rir-tool).

## Linux and Windows

The unlock itself runs before the OS, so it doesn't depend on which one you boot; `boot.cfg` can point to either loader. `install.py` and `linux/cmp-gen4.sh` are Linux only. For Windows, see [Windows install](#windows-install-experimental). This fork has only been tested with Linux and a patched 615.71.09 driver: Windows and the stock NVIDIA drivers are untested, and so is the Windows Gen4 step.

## Build

Requires x86_64 Linux, GCC, binutils, GNU-EFI, make and Python 3.

```sh
make -C efi test   # offline tests; no real GPU, no GNU-EFI needed
make -C efi all
```

GNU-EFI is expected at `/usr/include/efi` and `/usr/lib64`. Override if your distro differs:

```sh
make -C efi all EFI_LIBDIR=/usr/lib EFI_INCLUDE=/usr/include/efi
```

Output: `efi/build/preboot/cmp-preboot.efi`.

## Install

### Using the installer

Run it on the Linux machine you are installing to. It needs root, and the system must be booted in UEFI mode:

```sh
sudo python3 install.py --list      # list cards and ECIDs (read-only)
sudo python3 install.py --dry-run   # go through the questions and show the plan; no build, mount or writes
sudo python3 install.py
```

What it does:

1. Reads each card's ECID and current TPC masks from BAR0, then offers the default profile from `default-config.txt` (40GB, 126 SMs, Gen4; edit the file to change it) or asks which features to enable per card. The default masks come from one specific card, and bad units differ per card, so test under load and adjust. TPC masks are edited as an 8×8 matrix: one row per GPC, one column per TPC, 1 = masked; arrow keys move, space toggles, Enter confirms.
2. Writes one record per card, keyed by ECID, into a new `config.txt` (replacing the old file entirely), then asks for the ESP and how to handle `boot.cfg`.
3. Shows the full plan. After you confirm, it builds the EFI (or uses an existing image given with `--efi`), writes it to the ESP, and adds a boot entry with `efibootmgr`, either as the default entry or for the next boot only (BootNext).

Before writing, the existing files and the `efibootmgr -v` output are backed up to `EFI/CMPPREBOOT/backups/`; only the latest backup is kept. If anything fails midway, the files and boot entries are restored. The installer never reboots.

The interface language follows the system locale: Chinese for Chinese locales, English otherwise, and English on the Linux text console (which has no CJK font). Override with `--lang zh` / `--lang en`. Other options: `--esp` selects the ESP, `--efi-include` / `--efi-libdir` set the GNU-EFI paths.

### Keep Gen4 after the driver loads (Linux)

The NVIDIA driver can drop the link from Gen4 to Gen3 when it attaches. `linux/cmp-gen4.sh` sets it back using standard PCIe config registers, and the service runs it at every boot. It needs `pciutils`:

```sh
sudo install -m 755 linux/cmp-gen4.sh /usr/local/sbin/
sudo install -m 644 linux/cmp-gen4.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now cmp-gen4.service
journalctl -u cmp-gen4 -b        # shows e.g. "Gen4 x8"
```

It handles every 10de:2082, or only the cards you name, and keeps the lane count the slot gives (x8 or x16). It makes one attempt; if Gen4 doesn't hold, it goes back to Gen3. Check the result with `lspci -vv` (LnkSta), because `nvidia-smi` can show the wrong generation. After a card reset, run it again.

Tested on one card at x8, with a patched 615.71.09 driver loaded: it restored Gen3 to Gen4. Not tested yet: the service across a cold boot, x16, and the stock NVIDIA driver.

### Windows install (experimental)

**Not yet run on a real Windows PC.** The `windows` folder has:

- `config.txt`: 40GB and Gen4 on every 170HX, with the 126 SM masks included but commented out
- `boot.cfg`: starts Windows after the unlock
- `install.ps1`: copies both and the EFI program to the EFI partition and adds a boot entry
- `gen4.ps1`: restores Gen4 after the driver loads

Build `cmp-preboot.efi` on Linux (WSL should work too) and turn Secure Boot off. If you use BitLocker, have your recovery key ready. Then, in PowerShell opened as administrator:

```powershell
powershell -ExecutionPolicy Bypass -File .\windows\install.ps1 -Efi .\efi\build\preboot\cmp-preboot.efi
```

This unlocks on the next boot only. Add `-Always` once it works, or use `-Uninstall` to remove it. The card also needs a Windows driver that accepts it, and the driver may drop the link to Gen3.

To restore Gen4, `gen4.ps1` does the same as the Linux script. So far it has only been run against a simulated card. Windows blocks the registers it needs, so you also need:

1. 64-bit `setpci.exe` from [pciutils](https://github.com/pciutils/pciutils) (its `README.Windows` explains how to build it)
2. `kldbgdrv.sys` from Microsoft's WinDbg, copied to `C:\Windows\System32`
3. Kernel debugging on. `-Install` turns it on after asking. This lowers Windows' security, some anti-cheat won't run with it, and BitLocker may ask for your recovery key

```powershell
powershell -ExecutionPolicy Bypass -File .\windows\gen4.ps1 -SetPci C:\pciutils\setpci.exe -Install
```

Restart, then look at `C:\Program Files\cmp-gen4\gen4.log`. `-Uninstall` removes it and turns debugging back off if the script turned it on.

### Manual install

Put the program and the GPU config on the ESP. `boot.cfg` is optional:

```text
EFI/CMPPREBOOT/CMPBOOT.EFI   # cmp-preboot.efi, renamed
EFI/CMPPREBOOT/boot.cfg     # optional, only needed to specify the next-stage EFI loader
EFI/CMPPREBOOT/config.txt
```

Then add a firmware boot entry pointing to `CMPBOOT.EFI`. The program never modifies BootOrder; try it once from the boot menu manually first.

### boot.cfg

This file is optional. Without it, after configuring the GPUs the program boots whatever comes after it in `BootOrder`, moving on to the next entry if one fails.

Create `boot.cfg` only when you want a specific loader. The target must be on the same ESP:

```ini
loader=\EFI\Microsoft\Boot\bootmgfw.efi
```

For Linux, use the path to your GRUB / shim / systemd-boot. Add `options=...` to pass arguments.

### config.txt

If this file is missing or no record matches, nothing is changed and the next stage boots directly.

#### Format

- One `key=value` per line. Spaces and tabs around `=` and at either end of the line are ignored. Lines starting with `#` are comments (any language); blank lines are ignored.
- Files with a UTF-8 BOM are accepted, 32 KB max. Everything outside comments must be ASCII.
- Apart from `version` and `scope`, all values are hex with a `0x` prefix.
- Records are separated by a line containing only `---`. Each key may appear at most once per record.
- An unknown field, an out-of-range value or a conflicting combination invalidates the whole file: no card is touched, booting continues to the next loader, and `CONFIG ignored` is logged.

Every record must have:

| Field | Meaning |
| --- | --- |
| `version=1` | Always 1. Only required in the first record; later records may omit it |
| `device=0x...` | PCI Device ID to match. The 170HX is `0x2082` |
| `scope=all` or `ecid=0x...` | One of the two. `scope=all` matches every card with that `device` (at most one such record; also applies to cards whose ECID can't be read); `ecid` matches a single card (24 hex digits), up to 16 records, no duplicates |

A per-card record inherits any field it doesn't set from the global record with the same `device`; fields it does set take precedence. `initialize`, `mig_prepare` and `p2p` can be set to `0x0` in a per-card record to turn off the global setting; for `nafll_repair`, `reconfig_force` and `tpc128`, `0x0` is the same as leaving the field out, so a global setting can't be turned off per card.

Besides `device`, a card also matches if its current ID equals the record's `pci_device_id` or `dev_id` target, so a card whose ID was already changed still matches after a warm reboot.

#### Getting the ECID

Start with a record that matches but changes nothing:

```ini
version=1
scope=all
device=0x2082
```

Boot once and open `EFI/CMPPREBOOT/probe.log`. Each card gets a line like `GPU 0000:01:00.0 id=10de:2082` followed by `ECID 0x...`; use the PCI address to tell them apart.

#### Field reference

**VRAM**

| Field | Values | Meaning |
| --- | --- | --- |
| `initialize` | `0x0` / `0x1` | `0x1` runs the preboot initialization that configures VRAM from 10GB to 40GB. It also re-initializes the topology (GPC/TPC ring, NAFLL) after the fuses are written |

| `vram48` | `0x0` / `0x1` | **Experimental, off by default, froze under load on the one card tested.** `0x1` enables all 12 memory partitions and sets 48GB instead of 40GB. Needs `initialize=0x1` and a per-card (`ecid`) record with `device=0x2082`; can't be combined with `mig_prepare`, `tpc_clear*` or `tpc128` |

`vram48` loads volatile SW-IFF records for the four FBP/FBPA/FBIO/ROP_L2 disable masks (and `gpc`/`tpc*`, if set), resets the card so that they apply before its own start-up, checks that all 12 partitions came up, and only then sets 48GB. No fuse is burned, and a power-off clears it. If a step fails, the factory records are restored and the card is reset, so it boots as a stock card.

It turns on partitions that the factory disabled and usually marked defective. Some cards run them, many don't, and coming up is not proof that they are good: test memory and cores **under load at the same time** before relying on it.

Results on one CMP 170HX 10GB: this program brought it up at 48GB, 126 SMs and Gen4 x8, and a light 48GB memory test found no errors. Every combined core and memory load then froze the card, usually within seconds (Xid 175, "GPU memory subsystem timeout"), with 74 or 126 SMs and with the core held at 600 MHz. The same load passed short runs at 40GB. Enabling only one of the two extra partitions (44GB) hung the card's own start-up.

**SM / TPC**

GA100 has 8 GPCs with 8 TPCs each and 2 SMs per TPC, 128 SMs in total.

| Field | Values | Meaning |
| --- | --- | --- |
| `gpc` | `0x00`–`0xff` | GPC disable bitmap; bit n = 1 disables GPC n |
| `tpc0`–`tpc7` | `0x00`–`0xff` | TPC disable bitmap of that GPC; bit n = 1 disables TPC n. Written as the final value. An enabled GPC can't be `0xff` |
| `tpc_clear` | 32-bit | Relative clear: clears the given bits from the card's current TPC masks. Bytes 0–3 map to GPC0–GPC3 |
| `tpc_clear2` | 32-bit | Same, bytes 0–3 map to GPC4–GPC7 |
| `reconfig_force` | `0x0` / `0x1` | Re-strobes the TPC status latch after clearing. Requires `tpc_clear` / `tpc_clear2` |
| `tpc128` | `0x0` / `0x1` | Re-strobes the TPC status latch of GPC4 and GPC5, to try for all 128 SMs |

`tpc_clear` example: `tpc_clear=0x00002000` clears bit 5 of GPC1 (byte 1 = `0x20`). Bits can't be cleared on a disabled GPC.

`gpc`/`tpc0`–`tpc7` can't be combined with `tpc_clear`/`tpc_clear2`, inherited fields included; if they are, that card fails at runtime and is skipped.

**Core and clocks**

| Field | Values | Meaning |
| --- | --- | --- |
| `nafll_repair` | `0x0` / `0x1` | Checks the NAFLL of each enabled GPC; any that isn't locked gets the configuration copied from a healthy GPC and is relocked. Already included in the topology initialization when `initialize` is on |
| `iddq` | 32-bit | Overrides the raw IDDQ fuse value |
| `speedo` | 32-bit | Overrides the raw Speedo fuse value (written to both speedo registers) |

`iddq` and `speedo` affect how the driver judges the chip's silicon quality. Leave them alone unless you know what the raw values mean.

**PCIe**

| Field | Values | Meaning |
| --- | --- | --- |
| `pcie` | `0x2` / `0x3` / `0x4` | Target link speed Gen2/Gen3/Gen4. Lifts the Gen3 fuse restriction automatically and retrains the link. Requires a single upstream bridge visible in UEFI |
| `gen3` | `0x0` / `0x1` | Low-level; `0x1` disables Gen3 (writes both the Gen3 disable and boot-time Gen3 disable fuses) |
| `gen4` | `0x0` / `0x1` | Low-level; `0x1` disables Gen4 |
| `gen3_disable` | `0x0` / `0x1` | Writes only the Gen3 disable fuse |
| `gen3_boot_disable` | `0x0` / `0x1` | Writes only the boot-time Gen3 disable fuse |

Normally you only need `pcie`. Conflicts: `gen3_disable`/`gen3_boot_disable` can't be used with `pcie` or `gen3`; `pcie` can't be combined with `gen3=0x1`; `pcie=0x4` can't be combined with `gen4=0x1`.

**PCI identity**

| Field | Values | Meaning |
| --- | --- | --- |
| `dev_id` | `0x0001`–`0xffff` | Changes the fuse-level Device ID |
| `pci_device_id` | `0x0001`–`0xffff` | Changes the PCI Device ID seen by the OS; verified by reading back PCI config space |
| `subsystem_id` | `0x0001`–`0xffff` | Changes the subsystem ID; subsystem vendor is fixed at `10de` |

**MIG**

| Field | Values | Meaning |
| --- | --- | --- |
| `mig_prepare` | `0x0` / `0x1` | Enables the MIG capability. Keeps the hardware's own defective-TPC masks and won't force them open; with `initialize` on, the topology initialization follows the same constraint |

**PCIe P2P**

| Field | Values | Meaning |
| --- | --- | --- |
| `p2p` | `0x0` / `0x1` | `0x1` clears the volatile P2P security fuse and opens `P2P_PLM` write permissions via Booter; a per-card record can set `0x0` to override a global setting |

#### Execution order

Each card goes through these steps in order; unconfigured steps are skipped:

1. VRAM initialization (`initialize`)
2. Fuse writes (`gpc`, `tpc*`, `gen*`, `dev_id`, `iddq`, `speedo`, `p2p`)
3. Relative TPC actions (`tpc_clear*`, `reconfig_force`, `tpc128`)
4. P2P permission enablement (`p2p=0x1`)
5. Topology initialization (`initialize`) or standalone NAFLL repair (`nafll_repair`)
6. PCIe training (`pcie`)
7. PCI Device ID, subsystem ID
8. MIG preparation

When the software-fuse CP select is enabled, the current values of untouched items are copied over so they stay the same. Every fuse write is read back; on failure, the fuse registers written so far are rolled back.

#### Examples

40GB on every 170HX:

```ini
version=1
scope=all
device=0x2082
initialize=0x1
```

The default profile (40GB, 126 SMs, Gen4) on one card. The TPC masks fit the card they came from, so check yours:

```ini
version=1
ecid=0x000000000000000000000001
device=0x2082
initialize=0x1
gpc=0x0
tpc0=0x0
tpc1=0x0
tpc2=0x0
tpc3=0x0
tpc4=0x0
tpc5=0x10
tpc6=0x0
tpc7=0x0
pcie=0x4
```

40GB plus PCIe Gen4 on every card:

```ini
version=1
scope=all
device=0x2082
initialize=0x1
pcie=0x4
```

Global 40GB + Gen4, plus TPC unlocks on two specific cards (example ECIDs; use the ones from `probe.log`):

```ini
# global
version=1
scope=all
device=0x2082
initialize=0x1
pcie=0x4
---
# card A: set GPC1's TPC mask directly
ecid=0x000000000000000000000001
device=0x2082
tpc1=0x20
nafll_repair=0x1
---
# card B: clear bits 0 and 1 of GPC4 from the current mask, then re-strobe
ecid=0x000000000000000000000002
device=0x2082
tpc_clear2=0x00000003
reconfig_force=0x1
```

MIG on one card, with the global 40GB initialization turned off for it:

```ini
version=1
scope=all
device=0x2082
initialize=0x1
---
ecid=0x000000000000000000000003
device=0x2082
initialize=0x0
mig_prepare=0x1
```

Change the PCI ID and subsystem ID (values are examples only):

```ini
version=1
scope=all
device=0x2082
pci_device_id=0x20f1
subsystem_id=0x145f
```

## Caveats

- The driver may reset some state on load, and whether PCIe Gen4 comes up depends on the board and link. See [Keep Gen4 after the driver loads](#keep-gen4-after-the-driver-loads-linux).
- If configuring a card fails, it is logged and skipped; booting continues.

## Acknowledgements

- ChatGPT, for most of the implementation.
- mrpandagod (Discord), for help with unlocking the SM cores.
- [cmpunlocker](https://github.com/amoghmunikote/cmpunlocker), for the earlier exploration of CMP 170HX unlocking.

## Trademarks

NVIDIA and CMP are trademarks of NVIDIA Corporation. OpenAI, ChatGPT and the OpenAI logo are trademarks of OpenAI. This project is not affiliated with, endorsed or sponsored by either company. The OpenAI logo on the boot screen is only used to credit where the implementation came from.
