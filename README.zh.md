# CMP 170HX Preboot Unlock

中文 | [English](README.md)

> 本文是上游原文，不含此 fork 新增的内容（默认配置、`vram48`、`linux/cmp-gen4.sh`），请以英文版为准。

一个 UEFI x64 程序，在系统启动前按配置文件改写 CMP 170HX（GA100，10GB 版）的软件熔丝并写寄存器解锁功能。

支持的项目：

- SM/TPC 屏蔽配置
- 核心配置与 NAFLL
- PCIe 速率（Gen2–Gen4）
- 显存 10GB → 40GB
- PCI 设备 ID / 子系统 ID
- MIG 准备
- PCIe P2P（多卡直连）

程序跑完配置后用 `LoadImage` / `StartImage` 拉起下一级引导器，自身不驻留。

## 前置条件

请先按照这个项目来解锁显卡的dsov熔丝：[170hx-rir-tool](https://github.com/lixiangwuxian/170hx-rir-tool)

## 构建

需要 x86_64 Linux、GCC、binutils、GNU-EFI、make、Python 3。

```sh
make -C efi test   # 离线测试，不碰真卡，不需要 GNU-EFI
make -C efi all
```

GNU-EFI 默认路径是 `/usr/include/efi` 和 `/usr/lib64`，不一样的话自己指定：

```sh
make -C efi all EFI_LIBDIR=/usr/lib EFI_INCLUDE=/usr/include/efi
```

产物在 `efi/build/preboot/cmp-preboot.efi`。

## 安装

### 用安装脚本

在要安装的 Linux 机器上运行。需要 root，系统要以 UEFI 模式启动：

```sh
sudo python3 install.py --list      # 只读列出显卡和 ECID
sudo python3 install.py --dry-run   # 走一遍问答，只显示计划，不构建、不挂载、不写入
sudo python3 install.py
```

脚本的流程：

1. 从 BAR0 读出每张卡的 ECID 和当前 TPC 屏蔽，逐卡询问要开哪些功能。TPC 屏蔽用 8×8 矩阵编辑：每行一个 GPC，每列一个 TPC，1 = 屏蔽；方向键移动，空格切换，回车确认。
2. 按 ECID 每张卡生成一条记录，写成新的 `config.txt`（会整体替换旧文件），然后选择 ESP 和 `boot.cfg` 的处理方式。
3. 显示完整计划，确认后构建 EFI（也可以用 `--efi` 指定现成的映像），写到 ESP 上，再用 `efibootmgr` 添加启动项：可以设为默认入口，也可以只用于下一次启动（BootNext）。

写入前，原文件和 `efibootmgr -v` 的输出会备份到 `EFI/CMPPREBOOT/backups/`，只保留最近一份。中途失败会还原文件和启动项。脚本不会自动重启。

界面语言跟随系统 locale：中文 locale 显示中文，其他显示英文；在 Linux 文本控制台（没有中文字体）里默认英文。可以用 `--lang zh` / `--lang en` 指定。其他参数：`--esp` 指定 ESP，`--efi-include` / `--efi-libdir` 指定 GNU-EFI 路径。

### 手动安装

把程序和显卡配置放到 ESP 上，`boot.cfg` 可选：

```text
EFI/CMPPREBOOT/CMPBOOT.EFI   # 即 cmp-preboot.efi，改名
EFI/CMPPREBOOT/boot.cfg     # 可选，指定下一级引导EFI时才需要
EFI/CMPPREBOOT/config.txt
```

然后在固件里加一个启动项指向 `CMPBOOT.EFI`。程序不会改 BootOrder，建议先从启动菜单手动选它试一次。

### boot.cfg

不放这个文件也行：配完显卡后，程序会启动 `BootOrder` 里排在自己后面的那一项，起不来就接着试下一项。

需要指定引导器时再创建 `boot.cfg`，目标文件须位于同一个 ESP：

```ini
loader=\EFI\Microsoft\Boot\bootmgfw.efi
```

Linux 换成对应的 GRUB / shim / systemd-boot 路径。需要传参可以加 `options=...`。

### config.txt

没有这个文件或者没有匹配的记录时，程序什么都不改，直接启动下一级。

#### 格式

- 每行一个 `键=值`，`=` 两边和行首尾的空格、Tab 会被忽略；以 `#` 开头的行是注释（可以写中文），空行忽略。
- 支持带 UTF-8 BOM 的文件，文件不超过 32 KB。注释以外的内容只能用 ASCII。
- 除 `version`、`scope` 外，数值一律写 `0x` 前缀的十六进制。
- 记录之间用单独一行 `---` 分隔。同一条记录里每个键只能出现一次。
- 出现未知字段、超出位宽的值、互相冲突的组合时，整个文件作废：所有卡都不改，照常引导下一级，日志里记 `CONFIG ignored`。

每条记录必须有：

| 字段 | 说明 |
| --- | --- |
| `version=1` | 固定写 1。只需要在第一条记录里写，后面的记录可以省略 |
| `device=0x...` | 要匹配的 PCI Device ID，170HX 是 `0x2082` |
| `scope=all` 或 `ecid=0x...` | 二选一。`scope=all` 匹配所有该 `device` 的卡，最多一条，读不到 ECID 的卡也会按它配置；`ecid` 只匹配某一张卡（24 位十六进制），最多 16 条，不能重复 |

单卡记录会继承同 `device` 全局记录里它没写的字段，自己写了的以自己为准。`initialize`、`mig_prepare`、`p2p` 可以在单卡记录里写 `0x0` 关掉全局的设置；`nafll_repair`、`reconfig_force`、`tpc128` 写 `0x0` 等于没写，全局开了的话单卡关不掉。

匹配时，除了 `device`，卡当前的 ID 等于记录里 `pci_device_id` 或 `dev_id` 的目标值也算匹配，热重启后 ID 已被改过的卡照样能对上。

#### 获取 ECID

先放一条只匹配、不做任何修改的记录：

```ini
version=1
scope=all
device=0x2082
```

启动一次，打开 `EFI/CMPPREBOOT/probe.log`，每张卡会有一行 `GPU 0000:01:00.0 id=10de:2082`，后面跟着 `ECID 0x...`，按 PCI 地址就能分清是哪张。

#### 字段说明

**显存**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `initialize` | `0x0` / `0x1` | `0x1` 执行启动前初始化，把显存从 10GB 配成 40GB。同时会在熔丝写完后重新初始化拓扑（GPC/TPC 环、NAFLL） |

**SM / TPC**

GA100 有 8 个 GPC，每个 GPC 8 个 TPC，每个 TPC 2 个 SM，满配 128 SM。

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `gpc` | `0x00`–`0xff` | GPC 屏蔽位图，bit n = 1 表示屏蔽 GPC n |
| `tpc0`–`tpc7` | `0x00`–`0xff` | 对应 GPC 的 TPC 屏蔽位图，bit n = 1 表示屏蔽该 GPC 的第 n 个 TPC。直接写入最终值。未屏蔽的 GPC 不能写 `0xff` |
| `tpc_clear` | 32 位 | 相对清除：在卡当前的 TPC 屏蔽上清掉指定位。字节 0–3 分别对应 GPC0–GPC3 |
| `tpc_clear2` | 32 位 | 同上，字节 0–3 对应 GPC4–GPC7 |
| `reconfig_force` | `0x0` / `0x1` | 清除后再重新触发一次 TPC 状态锁存。必须和 `tpc_clear` / `tpc_clear2` 一起用 |
| `tpc128` | `0x0` / `0x1` | 重新触发 GPC4、GPC5 的 TPC 状态锁存，用于尝试跑满 128 SM |

`tpc_clear` 例子：`tpc_clear=0x00002000` 表示清掉 GPC1 的 bit 5（字节 1 = `0x20`）。被屏蔽的 GPC 不能清。

`gpc`/`tpc0`–`tpc7` 和 `tpc_clear`/`tpc_clear2` 不能同时出现，继承来的也算；同时出现时会在运行时报错跳过这张卡。

**核心与时钟**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `nafll_repair` | `0x0` / `0x1` | 检查每个启用 GPC 的 NAFLL，发现没锁定的就从一个正常的 GPC 复制配置并重新锁定。开了 `initialize` 时拓扑初始化里已经包含这一步 |
| `iddq` | 32 位 | 直接覆盖 IDDQ 熔丝原值 |
| `speedo` | 32 位 | 直接覆盖 Speedo 熔丝原值（同时写两个 speedo 寄存器） |

`iddq`、`speedo` 影响驱动对芯片体质的判断，不清楚原值含义就别动。

**PCIe**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `pcie` | `0x2` / `0x3` / `0x4` | 目标链路速率 Gen2/Gen3/Gen4。会自动放开 Gen3 熔丝限制并重新训练链路。要求能在 UEFI 里找到唯一的上游桥 |
| `gen3` | `0x0` / `0x1` | 底层字段，`0x1` 禁用 Gen3（同时写 Gen3 禁用和启动时 Gen3 禁用两个熔丝） |
| `gen4` | `0x0` / `0x1` | 底层字段，`0x1` 禁用 Gen4 |
| `gen3_disable` | `0x0` / `0x1` | 只写 Gen3 禁用熔丝 |
| `gen3_boot_disable` | `0x0` / `0x1` | 只写启动时 Gen3 禁用熔丝 |

一般只用 `pcie`。冲突规则：`gen3_disable`/`gen3_boot_disable` 不能和 `pcie` 或 `gen3` 一起用；`pcie` 不能配 `gen3=0x1`；`pcie=0x4` 不能配 `gen4=0x1`。

**PCI 身份**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `dev_id` | `0x0001`–`0xffff` | 改熔丝层的 Device ID |
| `pci_device_id` | `0x0001`–`0xffff` | 改系统看到的 PCI Device ID，写完会读回 PCI 配置空间确认 |
| `subsystem_id` | `0x0001`–`0xffff` | 改子系统 ID，子系统厂商固定为 `10de` |

**MIG**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `mig_prepare` | `0x0` / `0x1` | 打开 MIG 能力。会保留硬件本身的坏 TPC 屏蔽，不会强行打开；开了 `initialize` 时拓扑初始化也会按这个约束走 |

**PCIe P2P**

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| `p2p` | `0x0` / `0x1` | `0x1` 清除易失性 P2P 安全熔丝并通过 Booter 开放 `P2P_PLM` 写权限；单卡可写 `0x0` 覆盖全局 |

#### 执行顺序

每张卡按下面的顺序执行，没配置的步骤跳过：

1. 显存初始化（`initialize`）
2. 熔丝写入（`gpc`、`tpc*`、`gen*`、`dev_id`、`iddq`、`speedo`、`p2p`）
3. 相对 TPC 操作（`tpc_clear*`、`reconfig_force`、`tpc128`）
4. P2P 权限开放（`p2p=0x1`）
5. 拓扑初始化（`initialize`）或单独的 NAFLL 修复（`nafll_repair`）
6. PCIe 训练（`pcie`）
7. PCI Device ID、子系统 ID
8. MIG 准备

启用软件熔丝 CP 选择时，没改的项目会把当前值同步过去，保持不变。熔丝写入每一步都会读回校验，失败就回滚本次已写入的熔丝寄存器。

#### 示例

所有 170HX 开 40GB：

```ini
version=1
scope=all
device=0x2082
initialize=0x1
```

所有卡开 40GB 并升到 PCIe Gen4：

```ini
version=1
scope=all
device=0x2082
initialize=0x1
pcie=0x4
```

全局 40GB + Gen4，再给两张卡分别解 TPC（ECID 是示例值，换成 `probe.log` 里的）：

```ini
# 全局
version=1
scope=all
device=0x2082
initialize=0x1
pcie=0x4
---
# 卡 A：直接给出 GPC1 的 TPC 屏蔽
ecid=0x000000000000000000000001
device=0x2082
tpc1=0x20
nafll_repair=0x1
---
# 卡 B：在现有屏蔽上清掉 GPC4 的 bit 0 和 bit 1，并重新锁存
ecid=0x000000000000000000000002
device=0x2082
tpc_clear2=0x00000003
reconfig_force=0x1
```

单卡开 MIG，同时关掉全局的 40GB 初始化：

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

改 PCI ID 和子系统 ID（值只是示例）：

```ini
version=1
scope=all
device=0x2082
pci_device_id=0x20f1
subsystem_id=0x145f
```

## 注意

- 驱动加载时可能会重置部分状态，PCIe Gen4 能不能上也看主板和链路。
- 某张卡配置失败只会记日志并跳过，不影响后续启动。

## 致谢

- ChatGPT：提供了本项目的大部分实现。
- mrpandagod（Discord）：协助完成 SM 核心解锁流程。
- [cmpunlocker](https://github.com/amoghmunikote/cmpunlocker)：在 CMP 170HX 解锁上的前期探索。

## 商标声明

NVIDIA、CMP 是 NVIDIA Corporation 的商标；OpenAI、ChatGPT 及 OpenAI 标志是 OpenAI 的商标。本项目与这些公司无关，也未获得其认可或赞助。启动界面中出现的 OpenAI 标志仅用于标明实现来源。
