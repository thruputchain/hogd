"""Cross-check four-token feedback in the CPU model and EMP circuit simulator."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from export_model import export
from model import Model, Tokenizer, generate, load_weights


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkpoint")
    parser.add_argument("tokenizer")
    parser.add_argument("circuit", type=Path)
    args = parser.parse_args()
    weights = load_weights(args.checkpoint)
    tokenizer = Tokenizer(args.tokenizer)
    counts = set()
    matches = 0
    prompts = ("Once upon a time", "He was very happy", "One day she saw")
    with tempfile.TemporaryDirectory() as tmp:
        constants = Path(tmp, "integer-model")
        export(args.checkpoint, constants)
        for prompt in prompts:
            ids = tokenizer.encode(prompt)
            expected = generate(Model(weights, True), ids)
            fp32 = generate(Model(weights, False), ids)
            args_ = [str(args.circuit.resolve()), str(constants), *map(str, ids), "--garble"]
            result, cost = subprocess.check_output(args_, text=True).splitlines()
            got = list(map(int, result.split()))
            if got != expected:
                raise ValueError(f"{prompt!r}: circuit {got} != integer model {expected}")
            counts.add(cost)
            matches += sum(a == b for a, b in zip(got, fp32))
            print(f"{prompt!r}: {got}, FP32 {fp32}", flush=True)
    if len(counts) != 1:
        raise ValueError("circuit size or peak live label count depends on prompt")
    print(counts.pop())
    print(f"FP32 agreement {matches}/{4*len(prompts)} positions")


if __name__ == "__main__":
    main()
