# Bare-metal ICE / DELPHI (`MS_CFG=2`)

Minimal C proof-of-concept programs that run real `FP16` and `INT8` matrix multiplication on **Intel NNP-I 1150** `ICE0..ICE3` / `DELPHI` directly from the card-side Linux environment — **without** the closed-source TLC/IVP/ASIP firmware (`cve_image*.bin`).

## Programs

- `delphi_blob_table.c` — Probes and prints the exact `MS_CFG=2` config-blob dword to DELPHI MMIO offset mapping.
- `delphi_4ice_peak.c` — 4-core (`ICE0..ICE3`) parallel `FP16` / `INT8` peak throughput benchmark.
- `nnpi_4ice_engine.c` — 4-core arbitrary `M×K×N` tiled `FP16` GEMM engine with fast `ICEPE` power-cycle (~35 us) and bit-exact verification (`max_err=0.0000`).
- `nnpi_4ice_mlp_demo.c` — End-to-end 2-layer MLP (`B=32, 128->128->64, ReLU`) running on `ICE0..ICE3` (`12,964 samples/s`, `2048/2048` exact vs CPU FP32).

## Build (static x86_64)

```sh
make
```

## Run (on the card as root)

> **Safety notes**
> - Only ramp `ICEPE (bar0+0x00)` progressively (`0x10 -> 0x30 -> 0x70 -> 0xf0`).
> - Do **not** write `ICERST (bar0+0x08)` or blindly write `ICEPE = 0xfff0` — both can hang the card until a host reboot.
> - Keep `0x9104/0x9108/0x9384/0x9388 = 0` to mask interrupts.
> - Map trailing prefetch pages (`1..15`) of `A`/`B`/`C` buffers to a zeroed page (`zpage`) to prevent MMU prefetch faults.

See [../docs/delphi-ms-cfg2.md](../docs/delphi-ms-cfg2.md) for the full register mapping, measured numbers, and limitations.
