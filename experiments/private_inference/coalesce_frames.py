"""Build a matched one-call benchmark packet from an existing shared session."""
import argparse
import hashlib
from pathlib import Path
import struct

from bulk_packet import link_frames


def coalesce(session, output):
    opening = (session / "bulk.open").read_bytes()
    if len(opening) != 656 or not (session / "tables.ready").is_file():
        raise ValueError("expected a packed shared-schedule session")
    output.mkdir(mode=0o700)
    root = opening[16:48]
    offsets = []
    frame_count = gate_total = table_total = 0
    with (session / "bulk.calls").open("rb") as src, (output / "bulk.tmp").open("w+b") as dst:
        tables = bytearray()
        gates = group_size = 0

        def flush():
            nonlocal gates, group_size
            if gates > 400_000 or len(tables) + 4 > 1_500_000:
                raise ValueError("combined frame exceeds contract limits")
            offsets.append((dst.tell(), len(tables) + 4))
            dst.write(struct.pack("<I32xI", len(tables) + 36, gates))
            dst.write(tables)
            tables.clear()
            gates = group_size = 0

        while header := src.read(4):
            size, = struct.unpack("<I", header)
            if not 36 <= size <= 1_500_032 or (size - 36) % 32:
                raise ValueError("invalid shared frame length")
            frame = src.read(size)
            if len(frame) != size or hashlib.sha256(frame).digest() != root:
                raise ValueError("invalid source commitment")
            root = frame[:32]
            count, = struct.unpack_from("<I", frame, 32)
            if not 0 < count <= 400_000:
                raise ValueError("invalid gate count")
            gates += count
            tables.extend(memoryview(frame)[36:])
            frame_count += 1
            group_size += 1
            gate_total += count
            table_total += size - 36
            # The devnode fixture exercises replay on its first standalone call.
            if frame_count == 1 or group_size == 4:
                flush()
        if not frame_count or root != bytes(32):
            raise ValueError("incomplete source packet")
        if group_size:
            flush()
        root = link_frames(dst, offsets)
    (output / "bulk.open").write_bytes(opening[:16] + root + opening[48:])
    (output / "bulk.tmp").rename(output / "bulk.calls")
    print(f"{frame_count} source calls, {len(offsets)} combined calls, "
          f"{gate_total} gates, {table_total} table bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("output", type=Path, help="new public packet directory")
    args = parser.parse_args()
    coalesce(args.session, args.output)
