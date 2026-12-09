"""CPU reference and projected communication for the stories260K experiment."""

import argparse
import hashlib
import json
import math
import struct
from pathlib import Path

import numpy as np


CHECKPOINT = "b0a507e7ad0f626624f17112325e66691f9076d622e1d3274d103d00299f2696"
TOKENIZER = "037cb335abb25d1fa9e8ecae30ed2a3a8ace9302862ebcdc05d51a6bbb10c312"
DIM, HIDDEN, LAYERS, HEADS, KV_HEADS, VOCAB, CONTEXT = 64, 172, 5, 8, 4, 512, 512
HEAD = DIM // HEADS
# Activations have ten fractional bits. Dot products accumulate in signed 32 bits.
SCALE = 1024


def read_pinned(path, digest):
    data = Path(path).read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"unexpected SHA-256 for {path}")
    return data


def load_weights(path):
    data = read_pinned(path, CHECKPOINT)
    if struct.unpack_from("<7i", data) != (DIM, HIDDEN, LAYERS, HEADS, KV_HEADS, VOCAB, CONTEXT):
        raise ValueError("unsupported model dimensions")
    offset = 28
    weights = {}
    for name, shape in [
        ("embed", (VOCAB, DIM)), ("att_norm", (LAYERS, DIM)),
        ("q", (LAYERS, DIM, DIM)), ("k", (LAYERS, KV_HEADS * HEAD, DIM)),
        ("v", (LAYERS, KV_HEADS * HEAD, DIM)), ("o", (LAYERS, DIM, DIM)),
        ("ff_norm", (LAYERS, DIM)), ("w1", (LAYERS, HIDDEN, DIM)),
        ("w2", (LAYERS, DIM, HIDDEN)), ("w3", (LAYERS, HIDDEN, DIM)),
        ("norm", (DIM,)), ("cos", (CONTEXT, HEAD // 2)), ("sin", (CONTEXT, HEAD // 2)),
    ]:
        count = math.prod(shape)
        weights[name] = np.frombuffer(data, "<f4", count, offset).reshape(shape)
        offset += 4 * count
    if offset != len(data):
        raise ValueError("unexpected checkpoint tail")
    return weights


class Tokenizer:
    def __init__(self, path):
        data = read_pinned(path, TOKENIZER)
        offset = 4
        self.pieces, self.scores = [], []
        for _ in range(VOCAB):
            score, size = struct.unpack_from("<fi", data, offset)
            offset += 8
            self.pieces.append(data[offset:offset + size])
            self.scores.append(score)
            offset += size
        assert offset == len(data)
        self.ids = {piece: i for i, piece in enumerate(self.pieces)}

    def encode(self, text):
        tokens = [self.ids[b" "]] if text else []
        for char in text:
            encoded = char.encode()
            if encoded in self.ids:
                tokens.append(self.ids[encoded])
            else:
                tokens.extend(3 + byte for byte in encoded)
        while len(tokens) > 1:
            pairs = [self.ids.get(self.pieces[a] + self.pieces[b]) for a, b in zip(tokens, tokens[1:])]
            choices = [(self.scores[t], -i, t) for i, t in enumerate(pairs) if t is not None]
            if not choices:
                break
            _, neg_i, token = max(choices)
            i = -neg_i
            tokens[i:i + 2] = [token]
        return tokens


def clip(x):
    return np.clip(x, -32768, 32767).astype(np.int64)


def div_round(x, d):
    """Nearest integer, with half-way results rounded towards positive infinity."""
    return (x + d // 2) // d


def fixed(x):
    return clip(np.floor(x.astype(np.float64) * SCALE + 0.5))


def matrix(w):
    # A public power-of-two divisor per matrix, including the tied output head.
    exponent = math.floor(math.log2(127 / float(np.abs(w).max())))
    divisor = 1 << exponent
    return np.floor(w.astype(np.float64) * divisor + 0.5).astype(np.int64), divisor


class Model:
    def __init__(self, weights, quantized):
        self.w = weights
        self.quantized = quantized
        self.cache = [[] for _ in range(LAYERS)]
        self.accum_adds = 0
        self.exp = np.floor(np.exp(-np.arange(1025) / 64) * 65536 + 0.5).astype(np.int64)
        x = np.arange(-2048, 2049) / 64
        self.silu = np.floor(x / (1 + np.exp(-x)) * SCALE + 0.5).astype(np.int64)

    def param(self, x):
        return fixed(x) if self.quantized else x

    def project(self, x, w):
        if not self.quantized:
            return w @ x
        coefficients, divisor = matrix(w)
        # Cost just for summing nonzero products in a 32-bit ripple accumulator.
        self.accum_adds += int(np.maximum(np.count_nonzero(coefficients, axis=1) - 1, 0).sum())
        return clip(div_round(coefficients @ x, divisor))

    def norm(self, x, w):
        if not self.quantized:
            return w * x / np.sqrt(np.mean(x * x) + 1e-5)
        # Extra precision before the integer square root preserves small activations.
        root = math.isqrt((int(x @ x) // DIM + 10) << 20)
        return clip(div_round(x * fixed(w) * SCALE, root))

    def rotate(self, x, position):
        pairs = x.reshape(-1, HEAD // 2, 2)
        a, b = pairs[:, :, 0], pairs[:, :, 1]
        c, s = (self.param(self.w[key][position]) for key in ("cos", "sin"))
        result = np.stack([a*c - b*s, a*s + b*c], axis=-1).reshape(-1, HEAD)
        return clip(div_round(result, SCALE)) if self.quantized else result

    def step(self, token, position, output):
        x = self.param(self.w["embed"][token])
        for layer in range(LAYERS):
            def w(name):
                return self.w[name][layer]
            a = self.norm(x, w("att_norm"))
            q = self.rotate(self.project(a, w("q")), position)
            k = self.rotate(self.project(a, w("k")), position)
            v = self.project(a, w("v")).reshape(KV_HEADS, HEAD)
            self.cache[layer].append((k, v))
            keys, values = map(np.stack, zip(*self.cache[layer]))
            heads = []
            for h in range(HEADS):
                group = h // (HEADS // KV_HEADS)
                dots = keys[:, group] @ q[h]
                if self.quantized:
                    # 1/sqrt(8) in Q20. Index the negative-exp LUT at 1/64 spacing.
                    distance = div_round((dots.max() - dots) * 370728, 1 << 34)
                    p = self.exp[np.clip(distance, 0, 1024)]
                    heads.append(clip(div_round(p @ values[:, group], p.sum())))
                else:
                    p = np.exp((dots - dots.max()) / math.sqrt(HEAD))
                    heads.append((p / p.sum()) @ values[:, group])
            x = x + self.project(np.concatenate(heads), w("o"))
            if self.quantized:
                x = clip(x)
            a = self.norm(x, w("ff_norm"))
            gate, value = self.project(a, w("w1")), self.project(a, w("w3"))
            if self.quantized:
                activation = self.silu[np.clip(div_round(gate, 16), -2048, 2048) + 2048]
                hidden = clip(div_round(activation * value, SCALE))
            else:
                hidden = gate / (1 + np.exp(-gate)) * value
            x = x + self.project(hidden, w("w2"))
            if self.quantized:
                x = clip(x)
        if output:
            scores = self.project(self.norm(x, self.w["norm"]), self.w["embed"])
            return int(np.argmax(scores))


def generate(model, prompt, output_tokens=4):
    if not 1 <= output_tokens <= CONTEXT - 4:
        raise ValueError("generation exceeds model context")
    if len(prompt) != 4 or any(i < 0 or i >= VOCAB for i in prompt):
        raise ValueError("the demo requires exactly four token IDs in [0, 512)")
    tokens = [1, *prompt]
    for pos in range(4 + output_tokens):
        nxt = model.step(tokens[pos], pos, pos >= 4)
        if nxt is not None:
            tokens.append(nxt)
    return tokens[5:]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("checkpoint")
    p.add_argument("tokenizer")
    p.add_argument("prompt")
    p.add_argument("--output-tokens", type=int, default=4)
    args = p.parse_args()
    tokenizer = Tokenizer(args.tokenizer)
    prompt = tokenizer.encode(args.prompt)
    weights = load_weights(args.checkpoint)
    model = Model(weights, True)
    result = generate(model, prompt, args.output_tokens)
    # One AND per carry via majority(a,b,c) = a XOR ((a XOR b) AND (a XOR c)).
    # The high carry is discarded in a 32-bit sum.
    gates = 31 * model.accum_adds
    print(json.dumps(dict(prompt_ids=prompt, quantized=result,
                          fp32=generate(Model(weights, False), prompt, args.output_tokens),
                          accumulation_and_gates=gates, accumulation_table_bytes=gates * 32,
                          minimum_64k_calls=math.ceil(gates * 32 / 65536)), indent=2))


if __name__ == "__main__":
    main()
