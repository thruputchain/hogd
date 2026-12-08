"""Translate a private prompt or locally decoded IDs using the pinned tokenizer."""
import argparse
import sys

from model import Tokenizer


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("encode", "decode"))
    parser.add_argument("tokenizer")
    args = parser.parse_args()
    tokenizer = Tokenizer(args.tokenizer)
    text = sys.stdin.read().removesuffix("\n")
    if args.operation == "encode":
        ids = tokenizer.encode(text)
        if len(ids) != 4:
            parser.error(f"expected exactly four tokenizer IDs, got {len(ids)}")
        print(*ids)
        return
    try:
        ids = [int(word) for word in text.split()]
    except ValueError:
        parser.error("expected four decimal token IDs")
    if len(ids) != 4 or any(i < 0 or i >= len(tokenizer.pieces) for i in ids):
        parser.error("expected four IDs in the range 0 through 511")
    # IDs 3..258 are the checkpoint tokenizer's raw byte fallback tokens.
    pieces = [bytes([i-3]) if 3 <= i < 259 else tokenizer.pieces[i] for i in ids]
    sys.stdout.buffer.write(b"".join(pieces) + b"\n")


if __name__ == "__main__":
    main()
