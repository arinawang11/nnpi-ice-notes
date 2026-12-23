import base64
import socket
import struct
import subprocess
import time

HOST = "192.168.115.2"
PORT = 9150
MAGIC = 0x4E4E5049


def f32_to_fp16_bits(x: float) -> int:
    f = struct.unpack("<I", struct.pack("<f", x))[0]
    s = (f >> 16) & 0x8000
    e = ((f >> 23) & 0xFF) - 127 + 15
    m = f & 0x7FFFFF
    if e <= 0:
        return s
    if e >= 31:
        return s | 0x7C00
    return s | (e << 10) | (m >> 13)


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        c = sock.recv(n - len(buf))
        if not c:
            raise EOFError("socket closed")
        buf.extend(c)
    return bytes(buf)


def deploy_server():
    b64 = subprocess.check_output(
        ["wsl", "-d", "NNPI-Build", "--", "base64", "-w0", "/tmp/nnpi_rpc_server_v2"]
    ).strip()
    data = base64.b64decode(b64)
    s = socket.create_connection((HOST, 23), timeout=5)
    s.settimeout(0.5)
    time.sleep(0.3)
    try:
        s.recv(65536)
    except Exception:
        pass
    s.sendall(b"killall nnpi_rpc_server nnpi_rpc_server_v2 2>/dev/null; rm -f /tmp/nnpi_rpc_server_v2; nc -l -p 9999 > /tmp/nnpi_rpc_server_v2 &\n")
    time.sleep(0.4)
    t = socket.create_connection((HOST, 9999), timeout=5)
    t.sendall(data)
    t.close()
    time.sleep(1.2)
    s.sendall(b"chmod +x /tmp/nnpi_rpc_server_v2 && /tmp/nnpi_rpc_server_v2 > /tmp/rpc2.log 2>&1 &\n")
    time.sleep(0.8)
    s.close()


def run_tests():
    with socket.create_connection((HOST, PORT), timeout=10) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        # Test 1: FP16 128x128x128
        M, K, N = 128, 128, 128
        rng = 0x11500001
        A, B = [], []
        for _ in range(M * K):
            rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
            A.append(float(((rng >> 24) % 5) - 2))
        for _ in range(K * N):
            rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
            B.append(float(((rng >> 24) % 5) - 2))
        pkt = struct.pack("<5I", MAGIC, 1, M, K, N) + struct.pack(
            f"<{M*K}H", *(f32_to_fp16_bits(x) for x in A)
        ) + struct.pack(f"<{K*N}H", *(f32_to_fp16_bits(x) for x in B))
        t0 = time.perf_counter()
        s.sendall(pkt)
        magic, status, hw_us, wall_us = struct.unpack("<4I", recv_exact(s, 16))
        assert magic == MAGIC and status == 0
        C = struct.unpack(f"<{M*N}f", recv_exact(s, M * N * 4))
        rtt = (time.perf_counter() - t0) * 1000.0
        exact = 0
        for m in range(M):
            for n in range(N):
                acc = sum(A[m * K + k] * B[k * N + n] for k in range(K))
                if C[m * N + n] == acc:
                    exact += 1
        print(f"FP16 {M}x{K}x{N}: exact={exact}/{M*N} hw={hw_us}us ({2*M*K*N/(hw_us*1000):.2f} GFLOPS) wall={wall_us/1000:.2f}ms rtt={rtt:.2f}ms")

        # Test 2: INT8 64x128x128 (uses 32x64x64 8192B tiles across 4x ICE!)
        M, K, N = 64, 128, 128
        rng = 0x22500002
        Ai, Bi = [], []
        for _ in range(M * K):
            rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
            Ai.append(((rng >> 24) % 7) - 3)
        for _ in range(K * N):
            rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
            Bi.append(((rng >> 24) % 7) - 3)
        pkt = struct.pack("<5I", MAGIC, 2, M, K, N) + struct.pack(f"<{M*K}b", *Ai) + struct.pack(f"<{K*N}b", *Bi)
        t0 = time.perf_counter()
        s.sendall(pkt)
        magic, status, hw_us, wall_us = struct.unpack("<4I", recv_exact(s, 16))
        assert magic == MAGIC and status == 0
        Ci = struct.unpack(f"<{M*N}i", recv_exact(s, M * N * 4))
        rtt = (time.perf_counter() - t0) * 1000.0
        exact = 0
        max_err = 0
        for m in range(M):
            for n in range(N):
                acc = sum(Ai[m * K + k] * Bi[k * N + n] for k in range(K))
                err = abs(Ci[m * N + n] - acc)
                if err == 0:
                    exact += 1
                if err > max_err:
                    max_err = err
        print(f"INT8 {M}x{K}x{N}: exact={exact}/{M*N} max_err={max_err} hw={hw_us}us ({2*M*K*N/(hw_us*1000):.2f} GOPS) wall={wall_us/1000:.2f}ms rtt={rtt:.2f}ms")

        s.sendall(struct.pack("<5I", MAGIC, 0, 0, 0, 0))


if __name__ == "__main__":
    deploy_server()
    run_tests()
