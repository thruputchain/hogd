"""Fit a toy four-word-context hard-attention LM and run its clear reference."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import random

VOCAB = "the cat dog ran sat at home .".split()
CORPUS = """
the cat ran home . the dog sat at home . the dog ran home .
the cat sat at home . the dog ran at the cat . the cat ran at the dog .
the cat sat . the dog ran . the dog sat . the cat ran home .
""".split()


def attended(context, scores):
    q = context[-1]
    return max(reversed(context), key=lambda token: scores[8 * q + token])


def fit():
    ids = [VOCAB.index(w) for w in CORPUS] * 2
    examples = [(ids[i-4:i], ids[i]) for i in range(4, len(ids))]
    rng = random.Random(260)
    best = -1
    # Discrete search over QK scores. Fit a categorical readout for each
    # residual/attended pair by maximum likelihood on the training windows.
    for _ in range(256):
        scores = [rng.randrange(8) for _ in range(64)]
        counts = defaultdict(Counter)
        fallback = defaultdict(Counter)
        for ctx, y in examples:
            counts[ctx[-1], attended(ctx, scores)][y] += 1
            fallback[ctx[-1]][y] += 1
        agreement = sum(max(row.values()) for row in counts.values())
        if agreement > best:
            best = agreement
            readout = [max(range(8), key=(counts[q, v] or fallback[q]).__getitem__)
                       for q in range(8) for v in range(8)]
            model = scores, readout
    return model


def generate(model, words):
    scores, readout = model
    tokens = [VOCAB.index(w) for w in words]
    for _ in range(4):
        tokens.append(readout[8 * tokens[-1] + attended(tokens[-4:], scores)])
    return [VOCAB[t] for t in tokens[4:]]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("words", nargs=4, choices=VOCAB)
    args = parser.parse_args()
    model = fit()
    args.model.write_bytes(bytes(model[0] + model[1]))
    print("prompt IDs", *(VOCAB.index(w) for w in args.words))
    print("continuation", *generate(model, args.words))
