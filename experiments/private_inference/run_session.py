"""Submit a garbled language model to a Groundhog contract and decode locally."""
import argparse
import hashlib
import json
import mmap
from pathlib import Path
import secrets
import struct
import subprocess
import tempfile

from run_tile import opaque, uint


def index_program(program, index):
    end = len(program)
    successor = bytes(32)
    count = 0
    while end:
        size, = struct.unpack_from("<H", program, end - 2)
        start = end - size - 4
        if size == 0 or size > 2048 or start < 0 or struct.unpack_from("<H", program, start)[0] != size:
            raise ValueError("invalid garbled frame")
        index.write(struct.pack("<Q32s", start, successor))
        successor = hashlib.sha256(b"2pc-wide" + successor + opaque(program[start+2:end-2])).digest()
        end = start
        count += 1
    return successor, count


def number(data):
    if data and data == uint(data[0]):
        return data[0]
    if data and data[0] & 63 == 63 and len(data) == 1 + (1 << (data[0] >> 6)):
        return int.from_bytes(data[1:], "little")
    raise ValueError("malformed CXS unsigned integer")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("session", type=Path)
    parser.add_argument("--rpc-url", default="http://127.0.0.1:9545")
    parser.add_argument("--token-bits", type=int, choices=(3, 9), default=9)
    parser.add_argument("--wallet")
    args = parser.parse_args()
    inputs = (args.session / "inputs").read_bytes()
    decoder = (args.session / "decoder.private").read_bytes()
    if len(decoder) != 4 * args.token_bits * 34 or len(inputs) != 16 + 4 * args.token_bits * 16:
        raise ValueError("incorrect model width or incomplete session")
    progress = args.session / "chain.json"
    target = [args.rpc_url, args.address, args.wallet]
    if progress.exists():
        saved = json.loads(progress.read_text())
        if saved["target"] != target:
            raise ValueError("create a fresh session for a different destination")
    else:
        saved = dict(target=target, nonce=secrets.randbits(64), phase="opening")
    def persist():
        tmp = progress.with_suffix(".tmp")
        tmp.write_text(json.dumps(saved))
        tmp.replace(progress)
    persist()
    gas = 0
    def call(method, data=b""):
        nonlocal gas
        method_id = hashlib.sha256(f"PrivateInference::0.1::{method}".encode()).digest()[:8]
        command = ["thruput", "call", args.address, "0x"+method_id.hex(),
                   "0x"+(uint(saved["nonce"])+data).hex(), "--rpc-url", args.rpc_url,
                   "--gas-limit", "100000000", "--yes", "--json"]
        if args.wallet:
            command.extend(["--wallet", args.wallet])
        proc = subprocess.run(command, stdout=subprocess.PIPE, text=True)
        report = json.loads(proc.stdout)
        if not report["ok"]:
            raise RuntimeError(report["error"])
        proc.check_returncode()
        receipt = report["data"]
        if receipt["execution"]["result"] != "return":
            raise RuntimeError(receipt["execution"]["result"])
        gas += int(receipt["gasUsed"])
        return bytes.fromhex(receipt["childReturnData"][2:])

    if saved["phase"] in ("opening", "running"):
        with (args.session / "program.ready").open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as program, tempfile.TemporaryFile() as index:
            root, count = index_program(program, index)
            if saved["phase"] == "opening":
                try:
                    call("open_session", inputs[:16] + root + opaque(inputs[16:]))
                except RuntimeError:
                    # Reconcile a previously submitted open after a lost receipt.
                    call("status")
                saved["phase"] = "running"
                persist()
            cursor = number(call("status"))
            for i in range(cursor, count):
                index.seek((count - 1 - i)*40)
                start, successor = struct.unpack("<Q32s", index.read(40))
                size, = struct.unpack_from("<H", program, start)
                call("evaluate_wide", uint(i) + successor + opaque(program[start+2:start+2+size]))
                if (i+1) % 100 == 0 or i+1 == count:
                    print(f"committed {i+1}/{count} frames", flush=True)
        tokens = []
        for pos in range(4):
            value = 0
            for bit in range(args.token_bits):
                offset = (pos*args.token_bits + bit)*34
                reg, zero, one = struct.unpack_from("<H16s16s", decoder, offset)
                label = call("wide_result", uint(reg))
                if label == one:
                    value |= 1 << bit
                elif label != zero:
                    raise ValueError("unrecognized output label")
            tokens.append(value)
        saved.update(phase="cleanup", tokens=tokens)
        persist()
    if saved["phase"] == "cleanup":
        pages = number(call("page_count"))
        for _ in range(0, pages-1, 16):
            call("clear_pages", uint(16))
        saved["phase"] = "closing"
        persist()
    if saved["phase"] == "closing":
        call("close_session")
        saved["phase"] = "done"
        persist()
    print("locally decoded token IDs", *saved["tokens"])
    print("gas for this invocation", gas)


if __name__ == "__main__":
    main()
