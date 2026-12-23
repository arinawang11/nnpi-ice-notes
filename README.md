# NNP-I 1150 notes

*[中文版](README.zh-CN.md)*

Reverse-engineering notes, host/card drivers, and bare-metal accelerator code for the **Intel NNP-I 1150 (Spring Hill)** PCIe card. The board contains a small 2C/4T x86 SoC (with AVX-512 VNNI) alongside the **ICE / DELPHI** inference engine.

## Highlights

The entire stack now works end-to-end **without the closed-source TLC/IVP/ASIP firmware (`cve_image*.bin`)**:

1. **Host-to-card boot chain**: Windows test-signed driver binds `8086:45c6`, validates and DMA-loads the boot image, brings up Linux 5.7 on the x86 cores, and exposes networking and persistent NBD storage.
2. **Direct `ICE0..ICE3` / `DELPHI` execution**: Using **`MS_CFG=2` (config blob fetch mode)**, DELPHI fetches a 4 KiB configuration blob from memory via `MMU/ATU0` and executes real AXI DMA transfers and **bit-exact `FP16` / `INT8` matrix multiplies**.
3. **4-ICE RPC coprocessor**: A persistent card-side TCP daemon (port `9150`) lets host Python/C clients offload arbitrary `FP16` and `INT8` GEMMs directly to `ICE0..ICE3`.

### Measured performance (`ICE0..ICE3`, 4 cores in parallel)

| Workload | Shape | Hardware time / rate | Card wall time / rate | Accuracy |
|---|---|---|---|---|
| 4-ICE `FP16` peak | `32×32×64` × 4 | `23.5 us` / **`22.32 GFLOPS`** | — | `8192/8192` exact |
| 4-ICE `INT8` peak | `16×64×256` × 4 | `28.4 us` / **`73.9 GOPS`** (`14.8 GB/s` read) | — | — |
| Tiled `FP16` GEMM (v4 RPC) | `128×128×128` | `408 us` / **`10.28 GFLOPS`** | **`2.57 ms`** / **`1.63 GFLOPS`** | `16384/16384`, `max_err=0.0000` |
| Tiled `INT8` GEMM (v4 RPC) | `64×128×256` | `124 us` / **`33.83 GOPS`** | **`0.85 ms`** / **`4.93 GOPS`** | `16384/16384`, `max_err=0` |
| 2-layer MLP demo | `B=32, 128→128→64, ReLU` | `131.1 us` / **`11.99 GFLOPS`** | **`2.47 ms`** / **`12,964 samples/s`** | `2048/2048`, `max_err=0.0000` |

> **Wall-clock speedup**: `128×128×128` `FP16` GEMM dropped from **`128.2 ms`** (1-core, `usleep(10)`) to `6.40 ms` (4-core fast poll), `6.18 ms` (`performance` governor), `4.59 ms` in v3, and **`2.57 ms`** in v4 (verified cache-coherent DMA with zero `clflush` + `ATU0` only) — a **50× end-to-end speedup**. `INT8 64×128×256` dropped to **`0.85 ms`** (**`4.93 GOPS`** end-to-end).

## Driver release status

The community driver is preparing **NNPI Community Driver 1.0.0** (current dev build `0.3.0.34`):

- Host driver: Windows Server 2025 / Windows 11 24H2, x64, test-signed, device class `Coprocessor`;
- Card-side `sphcs` module (GPL-2.0-or-later) supporting vendor and mainline out-of-tree builds;
- `image-builder/`: packs a user-supplied kernel into a bootable card image;
- Verified 15 GiB continuous NBD read over raw tunnel (`rc=0`, no 0x80 NMI / WHEA / 0x9F, ~`10.2 MB/s`, ~24 min). The remaining 1.0 blocker is the teardown path after the 600 s `WAIT_DRIVER` timeout (DMA must remain pinned/faulted rather than freed while the card may still be active).

See `windows-driver/README.md` and `docs/release/` for installation and safety details.

## Topology and hardware limits

```
Windows Host
  └─ PCIe function 8086:45c6 (community driver)
       ├─ Command/response FIFOs, doorbell, host-ready, runtime, SYSINFO
       └─ raw tunnel / network bridge / NBD storage
            │ PCIe / DMA
            ▼
NNP-I 1150 Card
  ├─ Boot agent (BIOS): handles SYSINFO, DMA-loads boot image
  ├─ x86 SoC (2C/4T, AVX-512 VNNI, 400 MHz..1.5 GHz)
  │    └─ Linux 5.7 + Buildroot initramfs (SSH / PyTorch / RPC daemon)
  └─ ICE0..ICE3 / DELPHI (PCIe 8086:45c4, BAR0 = 8 MB)
       └─ Driven directly via MS_CFG=2 (no closed-source TLC firmware)
```

- **4 active ICE cores (`ICE0..ICE3`)**: On this 1150 card, `ICEPE (bar0+0x00)` writable bits are hardware-locked to **`0x000000f0`** (even with no FLR and `IDCD0I3C/IDCSPARE/ICEMASKSTS` all zero); `ICE4..11` read `0xffffffff`.
- **No reset-free chaining**: After a single `ORAM` writeback completes, DELPHI APB space (`0x9000..0x9600`) reads `0xffffffff` without TLC/IVP handling `ORAM_LAST`, so each batch of 4 tiles power-cycles `ICEPE`.
- **True power-cycle latency**: Earlier `4.0 ms` figures were caused by `usleep(10)` timer quantization. Short polling achieves ~`116 us` (4-step ramp) and **`70.2 us`** (single-step `0xf0`).
- **Safety rules**: Never write `ICERST (bar0+0x08)` or blindly write `ICEPE = 0xfff0` (can hang the card until a host reboot). Always mask interrupts (`0x9104/0x9108/0x9384/0x9388 = 0`).

## Driving DELPHI without TLC firmware (`MS_CFG=2`)

Direct APB writes do not kick the UOW scheduler, but **`MS_CFG=2` (config blob fetch mode)** instructs DELPHI to fetch a 4 KiB config blob from memory over `MMU/ATU0` and execute real DMA + GEMM. Full register mapping and experimental data live in [docs/delphi-ms-cfg2.md](docs/delphi-ms-cfg2.md).

- Set `WORK_PARTN_CTRL (0x9008)` bit 9 (`0x0203`) to enable `ORAM` writeback.
- Map trailing prefetch pages (`1..15`) of `A`/`B`/`C` buffers to a zeroed page (`zpage`) to prevent MMU prefetch faults.
- **Per-round breakdown** (`FP16 4-ICE`, `399.3 us/round`): `flush_in` `122.3 us` (30.6%), `pwr_cycle` `116.6 us` (29.2% → **`70.2 us`** single-step `0xf0`), `mmu+regs` `70.3 us` (17.6%), `hw_run` `43.5 us` (10.9%), `flush_out` `46.6 us` (11.7%).

## Realistic workloads

- **As a PCIe coprocessor**: Suitable for small MLPs, tabular/sensor models, tiny CNNs (`im2col`), and small Transformer demos (≤15M params). The included 2-layer MLP runs at **`12,964 samples/s`** with `max_err=0.0000`.
- **As remote/extra memory**: The current raw-tunnel NBD path delivers ~`10 MB/s`, useful for cold cache or persistent scratch storage rather than low-latency RAM expansion.
- **Not suitable for**: 7B+ LLMs (bounded by ~1 GFLOPS end-to-end wall rate, 4 active cores, and ~15 GB/s DMA read). The biggest remaining win would be replacing TCP/TAP RPC with PCIe DMA shared memory.

## Host boot chain summary

1. **Enumeration**: Windows binds `8086:45c6`, maps five windows, masks interrupts, prepares common-buffer DMA, increments `generation`/`epoch`.
2. **Staging (`BEGIN → CHUNK → SEAL → SUBMIT`)**: Fixed 181 chunks (188,744,192 bytes), rejects EFI capsules, verifies SHA-256 per chunk, builds a contiguous descriptor table, queues the boot worker.
3. **Handshake**: Writes `host-ready = 9` → waits for doorbell `1` (`BIOS_READY`) → sends `SYSINFO` (parses 123-byte payload) → sends `BOOT_IMAGE_READY`.
4. **Runtime & network**: Brings up control/data channels, TAP bridge, SSH, and NBD storage.

## Quick start (`ice-delphi/`)

```sh
cd ice-delphi
make                  # builds static x86_64 binaries
# run on the card as root:
./delphi_blob_table   # probe MS_CFG=2 blob-to-MMIO mapping
./delphi_4ice_peak    # 4-ICE FP16 / INT8 peak benchmark
./nnpi_4ice_engine    # 4-ICE tiled FP16 GEMM (bit-exact)
./nnpi_4ice_mlp_demo  # end-to-end 2-layer MLP demo (12,964 samples/s)
./nnpi_rpc_server     # persistent 4-ICE FP16+INT8 TCP RPC server (port 9150)
```

## Repository layout

- `windows-driver/` — Windows KMDF driver, `nnpi-info` / `nnpi-net-bridge`, unit tests
- `card-driver/` — card-side `sphcs` kernel module
- `image-builder/` — boot image builder scripts
- `ice-delphi/` — firmware-free `ICE0..ICE3` / `DELPHI` C PoCs, profiler, and RPC coprocessor
- `docs/` — reverse-engineering notes and release docs (see [docs/delphi-ms-cfg2.md](docs/delphi-ms-cfg2.md))

## What is not included

Closed-source boot images, card EFI/DXE binaries, disassembly, symbol addresses, and private keys are omitted.

## Warnings

- `ice-delphi/` pokes PCIe BAR0 and physical page tables directly; run only on a dedicated NNP-I 1150 test card as root.
- Do not write `ICERST (bar0+0x08)` or blindly write `ICEPE = 0xfff0`.
