"""Run an EMP tile packet against a deployed evaluator using contract calls."""
import argparse
import hashlib
import json
import secrets
import subprocess
from pathlib import Path


def uint(value):
    if value <= 62:
        return bytes([value])
    for tag, width in enumerate((1, 2, 4, 8)):
        if value < 1 << (width * 8):
            return bytes([63 | (tag << 6)]) + value.to_bytes(width, "little")
    raise ValueError("CXS integer out of range")


def opaque(data):
    return uint(len(data)) + data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("packet", type=Path)
    parser.add_argument("decoder", type=Path)
    parser.add_argument("--rpc-url", default="http://127.0.0.1:9545")
    args = parser.parse_args()
    packet, decoder = args.packet.read_bytes(), args.decoder.read_bytes()
    if len(packet) != 972 or len(decoder) != 256:
        parser.error("expected an 8-bit projection/clamp packet and its private decoder")
    nonce = uint(secrets.randbits(64))
    def call(method, data):
        method_id = hashlib.sha256(f"PrivateInference::0.1::{method}".encode()).digest()[:8]
        command = ["thruput", "call", args.address, "0x" + method_id.hex(),
                   "0x" + (nonce + data).hex(), "--rpc-url", args.rpc_url, "--yes", "--json"]
        proc = subprocess.run(command, stdout=subprocess.PIPE, text=True)
        report = json.loads(proc.stdout)
        if not report["ok"]:
            raise RuntimeError(report)
        proc.check_returncode()
        receipt = report["data"]
        print(f"{method} block={receipt['blockHeight']} gas={receipt['gasUsed']}")
        return bytes.fromhex(receipt["childReturnData"][2:])

    code = packet[288:]
    first, second = code[:12], code[12:]
    end = bytes(32)
    def commit(next_hash, chunk):
        return hashlib.sha256(b"2pc-chunk" + next_hash + opaque(chunk)).digest()
    tail = commit(end, second)
    call("open_session", packet[:16] + commit(tail, first) + opaque(packet[16:288]))
    call("evaluate_chunk", uint(0) + tail + opaque(first))
    call("evaluate_chunk", uint(1) + end + opaque(second))
    result = 0
    for i in range(8):
        label = call("result", uint(32 + i))
        choices = decoder[i * 32:i * 32 + 32]
        if label == choices[16:]:
            result |= 1 << i
        elif label != choices[:16]:
            raise ValueError(f"unknown output label for bit {i}")
    call("close_session", b"")
    print(f"locally decoded result={result}")


if __name__ == "__main__":
    main()
