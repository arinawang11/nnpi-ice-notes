# 双平面 PCIe DMA RPC 架构（保留 SSH / TAP）

## 设计目标

将 **管理控制面** 与 **计算数据面** 分离：

- **管理控制面（完全保持不变）**：继续使用现有 `NNPI_NET_*` / `nnpi-net-bridge` / TAP 桥承载 SSH、SCP、日志与 NBD 存储。
- **计算数据面（新增）**：复用卡端 `sphcs` 已内置的 `/dev/sphcs_genmsg`（`CHAN_GENERIC_MSG_PACKET`, opcode `33`, service `"nnpi_gemm_rpc"`）与后续 DMA 共享内存环，消除 TCP/TAP 协议栈与 `~15.6 ms` 定时器抖动。

## 新增文件

1. `windows-driver/include/nnpi_rpc_abi.h`
   - 固定长度 ABI（编译期断言）：
     - `struct nnpi_rpc_wire_hdr`（32 B）
     - `struct nnpi_rpc_request`（64 B，`NNPI_RPC_SUBMIT_IOCTL = 0x8000e088U`, func `0x822`）
     - `struct nnpi_rpc_response`（64 B，`NNPI_RPC_QUERY_IOCTL = 0x8000608cU`, func `0x823`）
     - `struct nnpi_rpc_ring_desc`（32 B，供后续大张量共享 DMA 环使用）
   - 内置尺寸防溢出校验、`magic/version` 校验与分片计数 helper。
2. `windows-driver/include/nnpi_rpc_policy.h`
   - 纯 C、无 WDK/内核依赖的状态机（`IDLE -> CONNECTED -> INFLIGHT -> DONE / FAULT`）。
   - 强制校验 `generation`/`epoch` 身份，且在 `closing` 时若仍有 in-flight 请求则保持 `dma_pinned=1`（防止过早释放 DMA）。
3. `ice-delphi/nnpi_rpc_genmsg.c`
   - 卡端服务 daemon：注册 `"nnpi_gemm_rpc"` 到 `/dev/sphcs_genmsg`，复用 v4 `ICE0..ICE3`（零 `clflush` 硬件缓存一致 + 仅 `ATU0` + 单步 `0xf0`）。
   - 支持 `--selftest` 在不重装宿主驱动的情况下验证线格式与 `/dev/sphcs_genmsg` 服务注册。
4. `windows-driver/tests/test_rpc_abi.c`
   - 可移植单元测试，覆盖尺寸断言、边界/溢出检查、帧头校验、分片计算与状态机全部迁移。

## Windows 驱动接线步骤（下次方便重签/重启时合入）

当前在线宿主机运行的仍是 `0.3.0.54` 测试签名驱动；合入双平面驱动只需 3 处小改动：

1. 在 `windows-driver/driver/driver.c` 的设备上下文里嵌入 `struct nnpi_rpc_state Rpc;`（在 `PrepareHardware` 调用 `nnpi_rpc_state_init(&dev->Rpc, dev->Generation, dev->Epoch)`，在 `D0Exit`/移除时调用 `nnpi_rpc_on_closing(&dev->Rpc)`）。
2. 在 IOCTL 分发 `switch` 中增加 `NNPI_RPC_SUBMIT_IOCTL`（`0x822`）与 `NNPI_RPC_QUERY_IOCTL`（`0x823`），调用 `nnpi_rpc_on_submit` / `nnpi_rpc_on_complete`。
3. 建立非上下文 IPC 通道（复用现有 `nnpi_chan_op_encode`），通过 `CHAN_GENERIC_MSG_PACKET`（opcode `33`）按 `NNPI_RPC_FRAME_MAX_BYTES`（4096 B）收发帧与张量（不触碰 `nnpi_net_*` 与 TAP 桥）。
