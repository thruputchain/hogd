"""Reframe a public gate transcript into signed-call-sized native contract inputs."""
import argparse
import hashlib
import mmap
from pathlib import Path
import struct


def pack(session, limit):
    inputs = (session / "inputs").read_bytes()
    pos = 0
    offsets = []
    shared = (session / "tables.ready").exists()
    source = "tables.ready" if shared else "program.ready"
    gates = 0
    with (session / source).open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as program, (session / "bulk.tmp").open("w+b") as out:
        chunk = bytearray()
        def flush():
            nonlocal gates
            if shared and gates:
                chunk[:0] = struct.pack("<I", gates)
                gates = 0
            if chunk:
                offsets.append((out.tell(), len(chunk)))
                out.write(struct.pack("<I", len(chunk)+32) + bytes(32))
                out.write(chunk)
                chunk.clear()
        while pos < len(program):
            if shared:
                count, size = struct.unpack_from("<II", program, pos)
                pos += 8
                if not 0 < count <= 1024 or size % 32 or size > 32*count or pos+size > len(program) or size+4 > limit:
                    raise ValueError("invalid table group or batch limit too small")
                if gates+count > 400000 or len(chunk)+size+4 > limit:
                    flush()
                gates += count
                chunk.extend(program[pos:pos+size])
                pos += size
                continue
            n, = struct.unpack_from("<H", program, pos)
            if not 0 < n <= 2048 or struct.unpack_from("<H", program, pos+2+n)[0] != n:
                raise ValueError("invalid program frame")
            if len(chunk)+n > limit:
                flush()
            chunk.extend(program[pos+2:pos+2+n])
            pos += n+4
        flush()
        successor = bytes(32)
        for offset, n in reversed(offsets):
            out.seek(offset+4)
            out.write(successor)
            successor = hashlib.sha256(successor+out.read(n)).digest()
    (session / "bulk.open").write_bytes(inputs[:16]+successor+(inputs[-32:]+inputs[16:-32] if shared else inputs[16:]))
    (session / "bulk.tmp").replace(session / "bulk.calls")
    print(len(offsets), "bulk evaluation calls", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("session", type=Path)
    p.add_argument("--limit", type=int, default=1_400_000)
    args = p.parse_args()
    if not 2048 <= args.limit <= 1_500_000:
        p.error("limit must be between 2048 and 1500000")
    pack(args.session, args.limit)
