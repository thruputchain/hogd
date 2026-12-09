"""Write integer constants consumed by the EMP Boolean circuit."""
import argparse
from pathlib import Path
import struct

import numpy as np

from model import CONTEXT, LAYERS, Model, fixed, load_weights, matrix


def export(checkpoint, destination, output_tokens=4):
    positions = 4 + output_tokens
    if not 1 <= output_tokens <= CONTEXT - 4:
        raise ValueError("generation exceeds model context")
    w = load_weights(checkpoint)
    model = Model(w, True)
    with Path(destination).open("wb") as out:
        if output_tokens == 4:
            out.write(b"GH2PC001")
        else:
            out.write(b"GH2PC002" + struct.pack("<I", positions))
        def array(values):
            out.write(np.asarray(values, dtype="<i4").tobytes())
        def projection(values):
            coeff, div = matrix(values)
            out.write(struct.pack("<i", div.bit_length() - 1))
            array(coeff)
        array(fixed(w["embed"]))
        array(fixed(w["cos"][:positions]))
        array(fixed(w["sin"][:positions]))
        for i in range(LAYERS):
            array(fixed(w["att_norm"][i]))
            for key in ("q", "k", "v", "o"):
                projection(w[key][i])
            array(fixed(w["ff_norm"][i]))
            for key in ("w1", "w2", "w3"):
                projection(w[key][i])
        array(fixed(w["norm"]))
        projection(w["embed"])
        array(model.exp)
        array(model.silu)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkpoint")
    parser.add_argument("destination")
    parser.add_argument("--output-tokens", type=int, default=4)
    args = parser.parse_args()
    export(args.checkpoint, args.destination, args.output_tokens)
