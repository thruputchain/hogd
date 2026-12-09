"""Submit a bulk packet through a CLI wallet on an existing inference devnet."""
import argparse
import hashlib
import json
from pathlib import Path
import secrets
import struct
import subprocess
import urllib.request


def base58(data):
    alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"
    n = int.from_bytes(data, "big")
    digits = ""
    while n:
        n, digit = divmod(n, 58)
        digits = alphabet[digit] + digits
    return "1" * (len(data) - len(data.lstrip(b"\0"))) + digits


ADDRESS = base58(bytes.fromhex("32504302") + bytes(28))
NETWORK = base58(bytes.fromhex("32504301") + bytes(28))


def frames(path):
    with path.open("rb") as f:
        while header := f.read(4):
            size, = struct.unpack("<I", header)
            if not 32 < size <= 60032:
                raise ValueError("repack with bulk_packet.py --limit 60000 for CLI submission")
            frame = f.read(size)
            if len(frame) != size:
                raise ValueError("truncated bulk packet")
            yield frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("--rpc-url", default="http://127.0.0.1:9545")
    parser.add_argument("--wallet", help="saved wallet (defaults to the active profile)")
    args = parser.parse_args()
    packet = (args.session / "bulk.open").read_bytes()
    network = base58(packet[48:80]) if (args.session / "tables.ready").exists() else NETWORK
    decoder = (args.session / "decoder.private").read_bytes()
    token_count, bits, register_bytes = {408: (4,3,2), 1224: (4,9,2), 31500: (100,9,3)}[len(decoder)]
    path = args.session / "bulk.calls"
    next(frames(path))  # check CLI argument size before opening
    root = packet[16:48]
    checkpoint = args.session / "bulk-local.json"
    target = [args.rpc_url, args.wallet, root.hex()]
    def save():
        tmp = checkpoint.with_suffix(".tmp")
        tmp.write_text(json.dumps(state))
        tmp.replace(checkpoint)
    if checkpoint.exists():
        state = json.loads(checkpoint.read_text())
        if state["target"] != target:
            raise ValueError("session is bound to another wallet, packet or endpoint")
    else:
        state = dict(target=target, nonce=secrets.randbits(64))
        save()

    def call(method, data=b""):
        command = ["thruput", "call", ADDRESS, f"0x{method:016x}",
                   "0x"+(struct.pack("<Q", state["nonce"])+data).hex(),
                   "--rpc-url", args.rpc_url,
                   "--gas-limit", "100000000", "--yes", "--json"]
        if args.wallet:
            command.extend(["--wallet", args.wallet])
        reply = subprocess.run(command, capture_output=True, text=True)
        if not reply.stdout.strip():
            raise RuntimeError(reply.stderr.strip() or "thruput returned an empty response")
        report = json.loads(reply.stdout)
        if not report["ok"]:
            raise RuntimeError(report["error"])
        reply.check_returncode()
        receipt = report["data"]
        if receipt["execution"]["result"] != "return":
            raise RuntimeError(receipt["execution"]["result"])
        return bytes.fromhex(receipt["childReturnData"][2:])

    request = urllib.request.Request(args.rpc_url,
        data=json.dumps(dict(jsonrpc="2.0", id=1, method="getNetworkInfo", params={})).encode(),
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=15) as response:
        if json.load(response)["result"]["networkHash"] != network:
            raise ValueError("endpoint is on a different network")
    if not state.get("closed"):
        remaining = call(5)
        if "tokens" not in state:
            if not remaining:
                call(1, packet)
                remaining = root
            expected = root
            for frame in frames(path):
                digest = hashlib.sha256(frame).digest()
                if digest != expected:
                    raise ValueError("packet hash chain mismatch")
                if digest == remaining:
                    call(2, frame)
                    remaining = frame[:32]
                expected = frame[:32]
            if remaining != bytes(32) or expected != bytes(32):
                raise ValueError("on-chain session and packet differ")
            record = register_bytes + 32
            tokens = [0] * token_count
            for start in range(0, token_count * bits, 64):
                count = min(64, token_count * bits - start)
                regs = b"".join(decoder[i*record:i*record+register_bytes]
                                for i in range(start, start + count))
                labels = call(3, regs)
                if len(labels) != 16 * count:
                    raise ValueError("incorrect result length")
                for j in range(count):
                    i = start + j
                    offset = i * record + register_bytes
                    active = labels[16*j:16*j+16]
                    if active == decoder[offset+16:offset+32]:
                        tokens[i//bits] |= 1 << (i%bits)
                    elif active != decoder[offset:offset+16]:
                        raise ValueError("unrecognized returned label")
            state["tokens"] = tokens
            save()
        if call(5):
            call(4)
        state["closed"] = True
        save()
    print("locally decoded token IDs", *state["tokens"])


if __name__ == "__main__":
    main()
