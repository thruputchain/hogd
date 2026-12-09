# CPU private inference on Groundhog

A Groundhog validator evaluates a client-garbled language model on its CPU.
The client holds the prompt, generates the circuit and half-gate tables, and
keeps the output decoding labels locally. The validator gets a public AES
seed, one active label per input bit, and the garbled program in signed wallet
calls. Each call advances a hash commitment and checkpoints active labels in
contract storage. The final call returns opaque labels to the wallet. Only the
client converts them back to tokens.

The experiment has a deployable RV32 evaluator and an optional native
Groundhog smart contract for the larger TinyStories run. Both execute each
gate of their input program. The native version batches more gates in one
transaction and uses the validator CPU's OpenSSL implementation of AES.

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
| AND gates | 139,242,163 |
| XOR gates after folding public constants | 457,988,091 |
| Half-gate table bytes per prompt | 4,455,749,216 |
| Peak simultaneously live private labels | 62,604 |
| Corresponding evaluator label bytes | 1,001,664 |
| Table-only minimum transactions at 65,536 bytes each | 67,990 |
| Clear reference / garbled output agreement, three prompts | 12 / 12 positions |
| FP32 / quantized agreement on the same prompts | 10 / 12 positions |

The transaction figure assumes every byte of calldata can carry tables.
Signatures, wallet framing, instructions, live-state paging, and gas limits
raise the real cost. Before multiplication reuse, one full native garble-and-evaluate run took about 25
seconds on the test host. The in-process run streams tables directly to the
native evaluator without writing a multi-gigabyte transcript.

## Run full TinyStories on a local validator

Use the repository's normal hogd build dependencies and pinned tools. These
commands start a separate validator process with an isolated genesis, submit
each batch as a signed wallet call, check its committed receipt, fetch the
output labels through the contract, and close the session. Allow about 29 GB
for the two client-side public transcript formats plus space for the build
and validator history. A local run can use over 70 GB of temporary space in
total. The example prompt is public.

```sh
scripts/build.sh -d /tmp/2pc-node -x -DHOGD_PRIVATE_INFERENCE_DEVNET=ON hog_devnode_test
python3 experiments/private_inference/export_model.py stories260K.bin /tmp/stories.i32
printf '%s\n' 'Once upon a time' | python3 experiments/private_inference/prompt.py encode tok512.bin | /tmp/2pc-client/inference_circuit /tmp/stories.i32 --export /tmp/stories-session
python3 experiments/private_inference/bulk_packet.py /tmp/stories-session
(cd /tmp/2pc-node && PRIVATE_INFERENCE_SESSION=/tmp/stories-session PRIVATE_INFERENCE_EXPECTED='432 383 286 261' ./hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.PrivateInferenceBulk)
```

### Reuse the public wiring across prompts

The model repeatedly multiplies the same activation by the same small integer.
The circuit now computes each distinct magnitude once per input column and
reuses the result. This saves 60,054,510 AND gates per prompt.

The current circuit also shares identical decisions within each public
lookup table. For example, two output bits that select the same pair of
values can use the same wire. The client builds this graph once from the
public table. Each lookup runs the entire graph regardless of its secret
address. For the positions before the first prediction, the final transformer
layer computes only the keys and values consumed by later positions.
Together these changes remove 33,952,849 AND gates from the previous circuit,
saving 1,086,491,168 fresh table bytes per request.

The opt-in shared-schedule network also lets the validator install the public
wiring once. Generate it using the public model and dummy inputs. The resulting
4,180,611,778-byte file describes which gate to evaluate and which registers to
read and write. Each validator verifies its SHA-256 digest against the network
ID and holds an immutable copy in memory. Budget an extra 4.2 GB of validator
RAM. Each client still creates fresh labels and tables for each session and
keeps its decoder private. All session messages travel through contract calls.

```sh
/tmp/2pc-client/inference_circuit /tmp/stories.i32 --build-schedule /tmp/stories.wiring
printf '%s\n' 'Once upon a time' | python3 experiments/private_inference/prompt.py encode tok512.bin | /tmp/2pc-client/inference_circuit /tmp/stories.i32 --export-shared /tmp/stories-shared
python3 experiments/private_inference/bulk_packet.py /tmp/stories-shared --limit 350000
(cd /tmp/2pc-node && HOGD_INFERENCE_SCHEDULE=/tmp/stories.wiring HOGD_INFERENCE_PROFILE=1 PRIVATE_INFERENCE_SESSION=/tmp/stories-shared PRIVATE_INFERENCE_EXPECTED='432 383 286 261' ./hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.PrivateInferenceBulk)
```

The signed wallet executes up to four calls in order before the client waits
for the receipt. Set `PRIVATE_INFERENCE_WINDOW=1` for one receipt per call.
Set `PRIVATE_INFERENCE_BENCH_FRAMES=256` to time a prefix and check the
contract's commitment at that boundary. Set `PRIVATE_INFERENCE_CHECK_INVALID=1`
to also test a wrong schedule digest, premature termination, and surplus table
bytes against the validator. The profile reports cumulative times
inside the native contract, including storage syscalls. The client reports
submission through commitment and subsequent indexer receipt lookup. The
contract timings overlap the submission/commitment measurement.

The current circuit decoded `432 383 286 261` (“, there was a” for “Once
upon a time”) in 301.8 seconds. The previous four-call run on the same CPU
host took 374.3 seconds. Both used the 350,000-byte packet limit, four-call
wallet window and profiling. These are single devnode runs. Preparing the
new client session took an additional 18.7 seconds for prompt encoding and
garbling, then 5.5 seconds for packing.

| Four-token run | Previous circuit | Current circuit |
| --- | ---: | ---: |
| Fresh table bytes | 5,542,240,384 | 4,455,749,216 |
| Evaluator calls | 15,959 | 12,824 |
| Signed transactions including checks | 3,998 | 3,214 |
| Submit through commitment | 303.9 s | 244.9 s |
| Gate evaluation within execution | 86.9 s | 70.8 s |
| Register-page reads within execution | 48.3 s | 38.4 s |

### Generate 100 tokens with full attention history

Use the same pinned checkpoint, tokenizer, four-token prompt, and four-call
wallet window. The integer model file for this run contains rotary coefficients
for 104 positions. The circuit includes the start token, keeps the keys and
values from every prior position, and feeds each prediction back into the
model. The validator uses three-byte register IDs. It authenticates each
chunk of the public wiring against a SHA-256 manifest pinned by this devnet.
The result takes 15 contract reads, each returning at most 64 opaque labels.

The complete circuit contains 7,554,845,011 AND gates and 19,279,759,035
XOR gates. Its 241,755,040,352 fresh table bytes are 54.3 times the four-token
payload. Attention visits the growing history at each generated position.
The public wiring occupies 268,346,040,460 bytes. The raw and packed client
files each need about 242 GB. Allow at least 753 GB for those inputs plus
additional capacity for validator block history. A native in-process CPU
run took 512.5 seconds and matched all 100 quantized reference tokens.

Set `RUN_DIR` to an empty, private directory on a large local disk. The
validator also uses it for temporary block history. With the client and
validator built as above, run from the repository root:

```sh
python3 experiments/private_inference/export_model.py stories260K.bin "$RUN_DIR/model.i32" --output-tokens 100
/tmp/2pc-client/inference_circuit "$RUN_DIR/model.i32" --build-schedule "$RUN_DIR/wiring"
printf '%s\n' 'Once upon a time' | python3 experiments/private_inference/prompt.py encode tok512.bin | /tmp/2pc-client/inference_circuit "$RUN_DIR/model.i32" --export-shared "$RUN_DIR/session"
python3 experiments/private_inference/bulk_packet.py "$RUN_DIR/session" --limit 350000
python3 experiments/private_inference/model.py stories260K.bin tok512.bin 'Once upon a time' --output-tokens 100 > "$RUN_DIR/reference.json"
expected_tokens=$(python3 -c 'import json,sys;print(*json.load(open(sys.argv[1]))["quantized"])' "$RUN_DIR/reference.json")
(cd /tmp/2pc-node && TMPDIR="$RUN_DIR" HOGD_INFERENCE_SCHEDULE="$RUN_DIR/wiring" PRIVATE_INFERENCE_SESSION="$RUN_DIR/session" PRIVATE_INFERENCE_EXPECTED="$expected_tokens" PRIVATE_INFERENCE_WINDOW=4 HOGD_INFERENCE_PROFILE=1 ./hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.PrivateInferenceBulk)
```

### Earlier shared-schedule measurements

The previous shared-schedule CPU run (before lookup sharing) decoded `432 383 286 261` in 365.0 seconds
on a single local validator. The 15,959 evaluation calls fit in 3,998 signed
transactions including setup, rejection checks, result and cleanup. The
packed evaluation file was 5,542,878,744 bytes. Client preparation preceded
the timer. These are single runs, including node startup and shutdown.

| Time in the optimized run | Seconds |
| --- | ---: |
| Submit through block commitment | 295.1 |
| Subsequent receipt lookups | 8.9 |
| Gate evaluation loop within execution | 87.1 |
| Register page reads within execution | 47.1 |
| Register page writes within execution | 2.5 |

On the same 256-frame prefix, using one call per wallet transaction took
7.82 seconds in submit/commit and four calls took 4.17 seconds. Both runs
reached the expected commitment. Overall prefix test times, including
startup, schedule verification and shutdown, were 12.72 and 9.05 seconds.

### Compare one large evaluator call with four small calls

Use one freshly exported shared session packed with `--limit 350000`.
The following creates a second public packet for the **same local benchmark**.
Its first call is identical so the replay check exercises the same payload.
Each subsequent group of up to four calls becomes one call. Every transaction
covers the same gates and carries the same fresh table bytes in both runs.
Only framing, commitments and wallet call metadata change. Use a fresh
garbling for each independent inference request.

```sh
python3 experiments/private_inference/coalesce_frames.py /tmp/stories-shared /tmp/stories-combined
cd /tmp/2pc-node
export PRIVATE_INFERENCE_SESSION=/tmp/stories-shared HOGD_INFERENCE_SCHEDULE=/tmp/stories.wiring
export PRIVATE_INFERENCE_EXPECTED='432 383 286 261' HOGD_INFERENCE_PROFILE=1
PRIVATE_INFERENCE_WINDOW=4 ./hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.PrivateInferenceBulk
PRIVATE_INFERENCE_PACKET_DIR=/tmp/stories-combined PRIVATE_INFERENCE_WINDOW=1 ./hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.PrivateInferenceBulk
```

The following comparison used the previous schedule. Both runs used 3,998 signed transactions, evaluated 699,871,316 gates, and
carried exactly 5,542,240,384 table bytes. Each decoded the same four expected
tokens. The four-call version used 15,959 evaluator invocations and the
combined version used 3,991. The final group was partial. The full runs were
sequential on one local CPU devnode host, one observation per configuration,
with the one-call full run first. Client garbling and packet construction
preceded the timers.

| Elapsed seconds | Four calls | One call |
| --- | ---: | ---: |
| Full test | 374.3 | 373.3 |
| Submit through commitment | 303.9 | 302.6 |
| Submit transaction batch | 40.9 | 41.6 |
| Fetch tip | 1.1 | 1.1 |
| Propose block | 213.6 | 212.7 |
| Decode proposal and prepare commit | 9.1 | 9.0 |
| Commit block RPC | 38.8 | 37.8 |
| Look up receipt | 9.4 | 9.7 |
| Client wallet encoding, signing and transaction hashing | 53.8 | 53.7 |
| Register page reads | 48.3 | 47.1 |
| Gate evaluation | 86.9 | 88.1 |
| Register page writes | 2.7 | 0.8 |
| Verify frame hash | 6.8 | 7.0 |
| Combine wiring and tables | 13.0 | 13.6 |
| Scan instructions for register pages | 8.4 | 8.7 |

The five phases from submission to the commit RPC partition the submit-through-
commitment interval. The six native evaluator rows overlap that interval.
Wallet preparation and receipt lookup are outside it. On the four-call run,
166.1 seconds remained after subtracting gate evaluation and page access
from submit-through-commitment. Submission, tip lookup, preparing the commit
and the commit RPC account for 89.9 seconds. The three newly timed
evaluator phases account for 28.3 seconds. About 47.9 seconds remain
outside those named phases, including proposal processing and harness overhead.

Walking the verified schedule gives 2,236,795 logical register-page reads
and 2,142,177 writes with four calls, versus 581,547 reads and 557,397 writes
with one. These counts cover evaluator calls and exclude session headers.
The register-page read timer fell by 1.2 seconds and writes by 1.9 seconds.
The full-run difference of 1.1 seconds (0.3%) does not establish a
repeatable latency advantage. A matched short run also reached its expected
commitment in both configurations (4.26 versus 4.30 seconds to submit and
commit across 72 transactions).

### Original benchmark

On the local CPU devnet, the full five-layer run returned IDs
`432 383 286 261`, the continuation `, there was a` for `Once upon a time`.
All four matched the independent quantized reference and the FP32 reference
for this prompt. The signed-call test took 739.6 seconds, including block
commits, receipt checks and node shutdown. Successful transactions consumed
414,985,165,714 gas under the experimental native metering schedule. Packet
generation and packing occurred before this timer.

The client can decode the returned IDs into text with the same tokenizer:

```sh
printf '%s\n' '432 383 286 261' | python3 experiments/private_inference/prompt.py decode tok512.bin
```

The export creates a fresh client-only directory. Use a new directory and
fresh garbling for each request. The files `inputs`, `program.ready`,
`bulk.open` and `bulk.calls` contain public protocol messages.
`decoder.private` contains *both* choices for each output label and must
stay on the client. Send only active output labels back from the validator.
The two processes share a host for this benchmark. A deployment with an
untrusted provider needs a separate client trust boundary for the private
files and process memory.

The dedicated genesis installs the evaluator at
`4PQNPbaCmF65q138e5Ug33obiEjiX546ZyF8ofRcfv9V` on network
`4PQNPYwVG8GJ78NWTACDWfgenjeySk65vu2duRK39WKy`. The full-model driver
sets the calldata limit to 1,600,000 bytes and uses 4,096-byte storage pages. The original four-token benchmark encoded
14,294,369,720 gate-program bytes. The standard bulk packet splits them
across 10,220 evaluations. The same program requires 7,029,268 frames
at the RV32 exporter's 2,048-byte frame budget.
Each session belongs to the calling wallet. The native contract ABI prefixes
all calls with the same eight-byte little-endian session nonce.

| Method ID | Payload after the nonce | Return |
| --- | --- | --- |
| 1, open | 16-byte EMP seed, 32-byte first commitment, active input labels | Empty |
| 2, evaluate | 32-byte successor commitment followed by whole gate instructions | Empty |
| 3, result | Little-endian 16-bit register IDs | One 16-byte label per register |
| 4, close or cancel | Empty | Empty, deletes the header and allocated pages |
| 5, status | Empty | Current commitment, or empty for an absent session |

Use network `A7afJ1fwgKA5PkC3tYG3Zy7yxLUifcJoS2M5M3Uemxmu` for the current circuit. The previous public schedule
remains available on `26W327Wk7oshffpLxrPtsuMhSK9da6jBeAUGQPELpRgm`.
On either network, open inserts the
32-byte schedule digest between the commitment and the 36 input labels.
Evaluate takes the successor, a four-byte little-endian gate count and the
fresh 32-byte table for each AND in that slice of the installed schedule.
The contract checks the exact table length and accepts a zero successor only
when the schedule is complete. The other method payloads are the same.
For a persistent devnode, set `HOGD_INFERENCE_SCHEDULE` in the node
environment, use the matching network ID at genesis, and pack the client session with
`--limit 60000` for the CLI wallet.

The commitment is SHA-256 of the complete evaluation payload. A zero
successor ends the program. Each instruction gives a one-byte opcode and
three little-endian 16-bit register IDs for the operands and destination.
XOR is opcode 0. AND is opcode 1 followed by two 16-byte garbled table
entries. The evaluator carries the AND counter across transactions.

## Try the smaller model through JSON-RPC

This example fits a four-token causal hard-attention model on a small public
corpus with an eight-word vocabulary. The client and validator together
generate four new tokens. The independent Python reference trains the score
table and categorical readout and prints its prediction. For the example
below the continuation is `home . the dog`.

```sh
python3 experiments/private_inference/tiny_attention.py /tmp/attention.model the dog sat at
printf '%s\n' '0 2 4 5' | /tmp/2pc-client/tiny_attention /tmp/attention.model /tmp/attention-session
```

For a stock devnode, deploy the paged RV32 evaluator as described below and
run the model with its address.

```sh
python3 experiments/private_inference/run_session.py "$contract_address" /tmp/attention-session --token-bits 3
```

For the native contract, start the opt-in devnode on a fresh local chain.
The wallet client uses the CLI's saved signing profile. The default CLI
calldata limit accommodates the 60,000-byte batches used here.

```sh
thruput node --hog-devnode-binary /tmp/2pc-node/hogd/devnode/hog-devnode \
  --contract-artifacts-dir /tmp/2pc-node/built_contracts \
  --init-network-hash 4PQNPYwVG8GJ78NWTACDWfgenjeySk65vu2duRK39WKy \
  --network-config max_bytestring_len=4096 --initial-account-tokens 100000
```

From another terminal, fund storage on this local chain and run a fresh
garbled session. Rerunning the same command recovers progress from the
wallet's on-chain commitment and the local session file.

```sh
thruput transfer 4PQNPbaCmF65q138e5Ug33obiEjiX546ZyF8ofRcfv9V 1000 --yes
printf '%s\n' '0 2 4 5' | /tmp/2pc-client/tiny_attention /tmp/attention.model /tmp/attention-native
python3 experiments/private_inference/bulk_packet.py /tmp/attention-native --limit 60000
python3 experiments/private_inference/run_bulk.py /tmp/attention-native
```

## Security and cost

This is a semi-honest, public-model two-party computation. A fresh garbler
knows the model, performs cryptographic work proportional to the circuit,
and supplies the gate schedule. Validators learn the wallet identity,
model dimensions, traffic volume and timing. The fixed-length schedule
covers embedding selection, attention, normalization, argmax and feedback.
Model attestation and malicious-garbler security are outside the experiment.
There is no provider-owned secret input requiring oblivious transfer.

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

The original tile entry point uses 64 registers. The paged RV32 entry point
and the native devnet contract support 65,536 addressable registers.
