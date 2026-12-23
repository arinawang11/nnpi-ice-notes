# NNP-I 1150 折腾笔记

*[English](README.md)*

这是一张 **Intel NNP-I 1150（Spring Hill）** PCIe 加速卡的完整逆向与驱动记录。卡上带一颗双核四线程 x86 SoC（带 AVX-512 VNNI）和 **ICE / DELPHI** 推理引擎。

## 核心结论

整条链路已经全部打通，**不再依赖闭源 TLC/IVP/ASIP 固件（`cve_image*.bin`）**：

1. **宿主机到卡端完整启动链**：Windows 测试签名驱动绑定 `8086:45c6`，完成镜像校验、DMA 装载、x86 Linux 5.7 启动、网络桥与持久化 NBD 存储。
2. **无闭源固件直驱 `ICE0..ICE3` / `DELPHI`**：通过 **`MS_CFG=2`（Config blob fetch mode）**让 DELPHI 主动经 `MMU/ATU0` 从内存拉取 4 KiB 配置 blob，直接触发真实 AXI DMA 读写与 **`FP16` / `INT8` 矩阵乘**，逐元素 **100% 精确**。
3. **4 核协处理器 RPC 服务**：卡端常驻 TCP 服务（端口 `9150`）已支持宿主机 Python/C 客户端直接卸载 `FP16` 与 `INT8` GEMM。

### 关键实测数据（`ICE0..ICE3` 4 核并行）

| 项目 | 尺寸 / 结构 | 纯硬件耗时 / 吞吐 | 卡端墙钟 / 吞吐 | 精度 |
|---|---|---|---|---|
| 4 核 `FP16` 峰值 | `32×32×64` × 4 | `23.5 us` / **`22.32 GFLOPS`** | — | `8192/8192` 精确 |
| 4 核 `INT8` 峰值 | `16×64×256` × 4 | `28.4 us` / **`73.9 GOPS`**（`14.8 GB/s` 读带宽） | — | — |
| 通用 `FP16` GEMM（v4 RPC） | `128×128×128` | `408 us` / **`10.28 GFLOPS`** | **`2.57 ms`** / **`1.63 GFLOPS`** | `16384/16384`, `max_err=0.0000` |
| 通用 `INT8` GEMM（v4 RPC） | `64×128×256` | `124 us` / **`33.83 GOPS`** | **`0.85 ms`** / **`4.93 GOPS`** | `16384/16384`, `max_err=0` |
| 端到端 2 层 MLP Demo | `B=32, 128→128→64, ReLU` | `131.1 us` / **`11.99 GFLOPS`** | **`2.47 ms`** / **`12,964 samples/s`** | `2048/2048`, `max_err=0.0000` |

> **端到端优化历程**：`128×128×128` `FP16` GEMM 从单核 `usleep(10)` 的 **`128.2 ms`** 优化到 4 核短轮询 `6.40 ms`、`performance` governor `6.18 ms`，再到 v3 的 `4.59 ms`，以及 v4（实锤 DMA 硬件缓存一致去除全部 `clflush` + 仅配置 `ATU0`）的 **`2.57 ms`**（端到端提速 **50×**）；`INT8 64×128×256` 降至 **`0.85 ms`**（**`4.93 GOPS`** 端到端）。

## 驱动发布状态

社区驱动正准备第一个正式版本（**NNPI Community Driver 1.0.0**，当前开发版 `0.3.0.34`）：

- 宿主驱动：Windows Server 2025 / Windows 11 24H2，x64，测试签名，设备类别 `Coprocessor`；
- 卡端 `sphcs` 模块（GPL-2.0-or-later），支持 vendor 与通用内核树外构建；
- `image-builder/`：将用户提供的通用内核打包成卡端启动镜像；
- 硬件稳定性：通过 raw tunnel 连续读取 15 GiB NBD 数据（`rc=0`，无 0x80 NMI / WHEA / 0x9F，约 `10.2 MB/s`，约 24 分钟）；剩余阻塞项是 600 秒 `WAIT_DRIVER` 超时后的 teardown 路径（启动未决时不应释放活跃 DMA）。

安装、安全与发布计划见 `windows-driver/README.md` 和 `docs/release/`。

## 硬件拓扑与关键限制

卡上暴露两个 PCI function：

```
Windows 主机
  └─ PCIe function 8086:45c6（Windows 社区驱动）
       ├─ 命令/响应 FIFO、doorbell 状态、host-ready、运行时响应、SYSINFO
       └─ raw tunnel / 网络桥 / NBD 存储
            │ PCIe / DMA
            ▼
NNP-I 1150 卡
  ├─ 启动代理（BIOS）：响应 SYSINFO，按描述符表 DMA 读取启动镜像
  ├─ x86 SoC（2 核 4 线程，AVX-512 VNNI，400 MHz..1.5 GHz）
  │    └─ Linux 5.7 + Buildroot initramfs（SSH / PyTorch / RPC 服务）
  └─ ICE0..ICE3 / DELPHI（PCIe 8086:45c4，BAR0 = 8 MB）
       └─ 通过 MS_CFG=2 直驱，无需闭源 TLC 固件
```

实测确认的硬件边界：

- **实际可用独立核心为 4 核（`ICE0..ICE3`）**：在这张 1150 卡上，`ICEPE (bar0+0x00)` 的可写掩码硬件锁定在 **`0x000000f0`**（即使不执行 FLR 且 `IDCD0I3C/IDCSPARE/ICEMASKSTS` 全为 0）；`ICE4..11`（`0x200000..0x3c0000`）全部返回 `0xffffffff`。
- **单核/单轮免复位串联不可用**：单次 `ORAM` 写回完成后，`DELPHI` 整个 APB 空间（`0x9000..0x9600`）读回 `0xffffffff`（无 TLC/IVP 固件应答 `ORAM_LAST` 时硬件门控了 APB），因此需要每轮通过 `ICEPE` 上下电复位。
- **真实复位延迟仅 `~70 us`（4 核单步 `0xf0`）**：原先 `4.0 ms` 纯属 `usleep(10)` 的内核定时器粒度浪费。
- **安全约束**：**禁止**写 `ICERST (bar0+0x08)` 或盲写 `ICEPE = 0xfff0`（会导致挂卡并需要重启宿主机）；启动前保持中断屏蔽（`0x9104/0x9108/0x9384/0x9388 = 0`）。

## 无闭源固件直驱 DELPHI（`MS_CFG=2`）

早期直接写 DELPHI APB 寄存器时 UOW 调度器不会派发；改用 **`MS_CFG=2`（Config blob fetch mode）**后，DELPHI 会主动经 `MMU/ATU0` 从主机内存拉取 4 KiB 配置 blob，绕开闭源 TLC/IVP/ASIP 固件直接执行计算。

核心规则（完整映射表与测试日志见 [docs/delphi-ms-cfg2.md](docs/delphi-ms-cfg2.md)）：

- `WORK_PARTN_CTRL (0x9008)` 必须置位 bit 9（`0x0203`）才能将结果写回 `ORAM`；
- **零页预取规则**：`A/B/C` 缓冲超出有效页的后续页（`1..15`）在二级页表中映射至零页 `zpage`，彻底消除 MMU 预取 fault；
- **v3 性能拆解**（`FP16 4-ICE`，每轮 `399.3 us`）：`flush_in` `122.3 us` (30.6%)、`pwr_cycle` `116.6 us` (29.2%，单步 `0xf0` 后降至 **`70.2 us`**)、`mmu+regs` `70.3 us` (17.6%)、`hw_run` `43.5 us` (10.9%)、`flush_out` `46.6 us` (11.7%)。

## 定位与实际可运行模型

- **作为 PCIe 协处理器**：已跑通卡端常驻 TCP RPC（`ice-delphi/nnpi_rpc_server.c` + `ice-delphi/test_rpc_v2.py`）。当前可流畅运行 **MLP / 表格分类 / 极小 CNN / ≤15M 参数的微型 Transformer 演示**（2 层 MLP 实测 `12,964 samples/s`、`max_err=0.0000`）。
- **作为远端额外内存 / 块设备**：现有 NBD 通道吞吐约 **`10 MB/s`**，适合冷数据缓存/持久化磁盘，不适合低延迟主内存扩展。
- **不适合**：7B+ 主流 LLM（受限于 `~1 GFLOPS` 级端到端墙钟、4 核上限及 ~15 GB/s DMA 墙）。后续最大优化空间在于把主机通信从 TCP/TAP 桥迁到 **PCIe DMA 共享内存**，并进一步压低 `clflush` 与 MMU 寄存器重配开销。

## 宿主机启动链简述

1. **枚举与绑定**：Windows PnP 绑定 `8086:45c6`，`PrepareHardware` 映射五个控制窗口、屏蔽中断并分配 common-buffer DMA，递增 `generation`/`epoch`。
2. **镜像装载（BEGIN → CHUNK → SEAL → SUBMIT）**：固定接收 181 块（188,744,192 字节），拒绝 EFI capsule，逐块 SHA-256 校验，构建连续描述符表后排队启动 worker。
3. **握手与引导**：写 `host-ready = 9` → 等门铃 `1`（`BIOS_READY`）→ 发 `SYSINFO` 并解析 123 字节信息 → 发 `BOOT_IMAGE_READY`（DMA 读取镜像并启动 x86 Linux）。
4. **运行时与网络通道**：建立控制/数据通道与 TAP 桥，支持 SSH 与 NBD 持久存储。

## 快速复现 `ice-delphi/`

```sh
cd ice-delphi
make                  # 生成静态 x86_64 可执行文件
# 上传到卡端 Linux 以 root 运行：
./delphi_blob_table   # 探测 MS_CFG=2 blob-to-MMIO 映射表
./delphi_4ice_peak    # 4 核 FP16 / INT8 峰值基准
./nnpi_4ice_engine    # 4 核任意 MxKxN FP16 GEMM（逐元素精确）
./nnpi_4ice_mlp_demo  # 端到端 2 层 MLP 推理 Demo（12,964 samples/s）
./nnpi_rpc_server     # 常驻 4 核 FP16+INT8 TCP RPC 服务（端口 9150）
```

## 仓库结构

- `windows-driver/` — Windows 主机侧 KMDF 驱动与 `nnpi-info` / `nnpi-net-bridge` 工具及单元测试
- `card-driver/` — 卡端 `sphcs` 内核模块
- `image-builder/` — 卡端启动镜像构建脚本
- `ice-delphi/` — 无闭源固件直驱 `ICE0..ICE3` / `DELPHI` 的 C PoC、基准工具与 RPC 协处理器
- `docs/` — 逆向记录与发布文档（含 [docs/delphi-ms-cfg2.md](docs/delphi-ms-cfg2.md)）

## 没有放出来的东西

闭源启动镜像、卡端 EFI/DXE 固件二进制、模块反汇编、符号地址与私钥均不包含在本仓库中。

## 安全提醒

- 本文与 `ice-delphi/` 代码直接操作 PCIe BAR0 与物理页表，仅在确认的 `NNP-I 1150` 实验卡上以 root 运行；
- 切勿盲写 `ICERST (bar0+0x08)` 或 `ICEPE = 0xfff0`；
- 宿主机驱动为测试签名，涉及 DMA 生命周期修改后请在隔离测试机上验证。
