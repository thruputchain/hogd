# CPU private inference on Groundhog

The full-model CPU test jointly garbles and evaluates a quantized TinyStories
transformer in one process. The deployed RV32 benchmark runs a smaller
garbled projection and clamp with every protocol message passing through the
contract. The full-model chain run is pending.

## Reproduce the four-token model

Use the public [stories260K checkpoint and tok512 tokenizer](https://huggingface.co/karpathy/tinyllamas/tree/main/stories260K).
The reference checks both SHA-256 digests. The model reads BOS and four user
tokens and produces four greedy tokens. Ties go to the lowest token ID.
The exported integer model pins the per-matrix power-of-two scales, 16-bit
activations (10 fractional bits), rotary coefficients, and exp/SiLU tables.
Its SHA-256 is `a4dc37a3f1083ba6d2077078756d500490ba3eb5749bcebd2620a88d6545e19a`.

From the repository root, with NumPy, CMake, a C++20 compiler, and OpenSSL 3:

```sh
cmake -S experiments/private_inference -B /tmp/2pc-client -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/2pc-client
python3 experiments/private_inference/check_model.py stories260K.bin tok512.bin /tmp/2pc-client/inference_circuit
```

CMake pins EMP. Every secret lookup, including token embedding and the
generation feedback loop, uses a fixed gate schedule. The native harness
evaluates the two roles side by side and checks the returned labels against
the client decoder. Clear-bit evaluation in the same harness is a test oracle.
Its command-line token IDs and printed results are intended for public test
vectors.

| Full circuit, four-token continuation | Measured or calculated value |
| --- | ---: |
| AND gates | 233,249,522 |
| XOR gates after folding public constants | 742,519,766 |
| Half-gate table bytes per prompt | 7,463,984,704 |
| Peak simultaneously live private labels | 47,794 |
| Corresponding evaluator label bytes | 764,704 |
| Table-only minimum transactions at 65,536 bytes each | 113,892 |
| Clear reference / garbled output agreement, three prompts | 12 / 12 positions |
| FP32 / quantized agreement on the same prompts | 10 / 12 positions |

The transaction figure assumes every byte of calldata can carry tables.
Signatures, wallet framing, instructions, live-state paging, and gas limits
raise the real cost. One full native garble-and-evaluate run took about 25
seconds on the test host. The in-process run streams tables directly to the
native evaluator without writing a multi-gigabyte transcript.

## Run the contract benchmark

Build the RV32 contract with the version of `thruput` pinned in
`scripts/thruput-tools-version`. The host test deploys the artifact, commits
successive transactions in separate blocks, compares output labels from
EMP, and exercises wrong-cursor, altered-chunk, and replay rejection.

```sh
built_contracts/build_risc.sh private_inference /tmp/2pc-contract
(cd built_contracts && PRIVATE_INFERENCE_RV32=/tmp/2pc-contract/private_inference.rv32a cargo test -p private_inference --features dev --test rv32 -- --nocapture)
```

On a funded local devnode, deploy the artifact and use the returned address.
Generate a fresh packet and decoder for each session. Only the packet is
public. The decoder must remain on the client.

```sh
thruput deploy --artifact /tmp/2pc-contract/private_inference.rv32a --fund 10 --yes
echo '12 37' | /tmp/2pc-client/garble_tile /tmp/tile.packet /tmp/tile.private
python3 experiments/private_inference/run_tile.py "$contract_address" /tmp/tile.packet /tmp/tile.private
```

The benchmark computes `min((2*x + y) mod 256, 127)`. The client recovered
61 for inputs 12 and 37. On the local 0.1.38-rc.2 devnode, opening cost
46,220 gas, the initial three XORs cost 85,572 gas including the transaction,
and the rest of the tile (including 14 ANDs) cost 316,213 gas. Each
transaction that returned a label cost 80,115 gas, and closing cost 3,573
gas. An independent second devnode reproduced all eight output labels and the same gas charges. The two storage items retain 1,084 bytes of session payload between calls.

The feasibility contract has 64 local wire registers. A full-model deployment
requires persistence for the larger live wire set and distribution of the
full public schedule and session tables. The test assumes honest garbling,
fresh independent labels and per-session hash seeds, and protocol-following
validators. Session progress and wallet identity are public.
