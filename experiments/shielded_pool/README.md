# Shielded payments on a Groundhog devnode

This experiment moves native test HOG into a pool, pays a shielded recipient,
and withdraws to a public Groundhog account. Each amount is in native token
base units. The client uses the Orchard v2 action circuit, Halo 2, note
encryption and RedPallas signatures from the pinned Orchard crate. Keys are
fresh on each run. The dedicated local network installs the pool at genesis
when the build option below is enabled.

## Run

From the hogd repository root, with its usual build prerequisites and Cargo:

```sh
scripts/build.sh -d /tmp/hog-shielded-build -x -DHOGD_SHIELDED_POOL_DEVNET=ON hog_devnode_test
RAYON_NUM_THREADS=4 /tmp/hog-shielded-build/hogd/devnode/hog_devnode_test --gtest_filter=HogDevnode.OrchardShieldedPayment
```

The test starts a fresh loopback node and funds storage separately from test
principal. Alice deposits 10 base units and splits the note into 7 for herself
and 3 for Bob. Alice then pays Carol 7 and Bob pays Dave 3. The wallets build
both payments from the same finalized commitment tree. The test submits them
as separate signed transactions in one proposal and checks both indexed
receipts for successful execution at the same block height.

The recipients recover their notes from indexed ciphertexts in batch order.
After the commitments are finalized, each withdraws to a separate public
account. The test checks the native token transfer events and exact increases
of 7 and 3. Two wallets race independently generated proofs for the same note in
one proposal. Only one withdrawal may settle. The test also exercises an unapproved deposit, a corrupted proof,
a redirected withdrawal, a repeated spend and an unpublished anchor.

The run prints the wallet build/prove time, native proof and signature
verification time in the client, and the height of the two independent
payments. The first verification includes building the verification key.

## Batch benchmark

Each sweep starts a fresh loopback devnode for every size. Reproduce the three trials with

```sh
RAYON_NUM_THREADS=4 /tmp/hog-shielded-build/hogd/devnode/hog_devnode_test --gtest_also_run_disabled_tests --gtest_filter=HogDevnode.DISABLED_OrchardBatchBenchmark --gtest_repeat=3
```

At each size (1, 2, 4, 8, 16, 32), each payment has a distinct input note,
shielded recipient, and funded submitting wallet. All inputs share a finalized
root. The client builds payment proofs serially before submission. The wallet
timer includes scanning, path construction, proving, and shielded packet
encoding. It excludes deposit preparation and outer wallet signing.

Block times run from local RPC submission through proposal and commit.
Receipt polling and client-side proof verification are outside those timers.
The client checks each payment's indexed receipt, publishes commitments in
groups of at most 32, and verifies a successful native-token withdrawal by
the recipient at the end of the publication queue. The reported block delay
is that withdrawal's height minus its incoming payment's height. Block
production is manually driven. The sweep measures a single burst at each
size with a warmed verifier. Sustained traffic and multi-node consensus require separate measurements.

### Baseline with a 16-payment publication limit

Release build on an AMD EPYC 9554 with four Rayon workers. All 18 bursts
settled fully in their first payment block. Times below are medians of three
trials per size. Publication times are shown separately for each block.

| Payments | Wallet build and prove (s) | Payment block (ms) | Publication blocks (ms) | Blocks until recipient spend |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 1.58 | 23.7 | 18.6 | 2 |
| 2 | 3.00 | 25.7 | 18.9 | 2 |
| 4 | 5.83 | 49.0 | 18.8 | 2 |
| 8 | 11.71 | 100.5 | 17.8 | 2 |
| 16 | 23.42 | 145.8 | 25.1 | 2 |
| 32 | 47.11 | 248.2 | 25.5 + 26.1 | 3 |

At 32 payments the first publication left 16 packets pending and the second
cleared them. The payment block took longer than the two publication blocks
combined in each trial. These timings include the whole local node path;
isolating the cost of proof verification requires profiling. [Per-trial measurements](batch_results.csv)

### Results with the 32-payment limit

The same batch sweep and double-spend regression passed on three fresh runs.
The table gives medians in milliseconds. Publication time sums the publication
blocks within each trial before taking the median.

| Payments | Payment block | Publication, limit 16 | Publication, limit 32 | Blocks to spend, limit 32 |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 22.1 | 18.6 | 19.5 | 2 |
| 2 | 27.9 | 18.9 | 18.7 | 2 |
| 4 | 49.8 | 18.8 | 20.2 | 2 |
| 8 | 92.2 | 17.8 | 23.1 | 2 |
| 16 | 137.8 | 25.1 | 25.0 | 2 |
| 32 | 253.8 | 51.2 | 30.8 | 2 |

Every burst fit in one payment block. At 32 payments, one publication
covered the whole burst and the sampled recipient withdrew two blocks after
payment in all three runs. [Per-trial measurements with the 32-payment limit](batch_results_publication32.csv)

## Settlement and commitment ordering

A successful payment records its two nullifiers under separate storage keys
and saves its output commitments under the hash of the public packet. A spent
marker contains the outer transaction hash, so competing spends create a
storage conflict. Token movement and all three writes occur atomically.

Anyone can submit a separate finalization transaction naming 1–32 pending
packets by hash, in strictly increasing byte order. The pool consumes their
commitments, appends the leaves to an incremental Orchard Merkle frontier and
publishes the new root. Previously published roots remain usable. A wallet
follows successful finalization calls in chain order and action order within
each packet. A newly received note can be spent once its root is published.
Splitting finalization from payment removes the shared tree write from the
payment path. Concurrent finalizers still contend on the frontier.

## What observers see

The sender's root wallet, time of submission, deposits, withdrawals, and
public withdrawal destinations are visible. Each shielded payment carries
two padded Orchard actions, encrypted outputs, nullifiers, signatures and a
proof. Alice submits the payment from her public Groundhog wallet. The
client holds the spending keys. The payment amount and shielded recipients
are private, although a short history and public boundary transfers allow
inference about this particular example.

## Implementation limits

The upstream circuit feature requires Rust's standard library. This build
links its verifier into an experimental native contract. The fixed gas charge
is a demo setting. RV32 gas and production throughput require separate
measurements.

This is a settlement experiment. The test client publishes each batch and
uses fresh keys. Continuous batch submission and long-term storage funding
for roots and nullifiers are outside the demo. The experiment uses a new
development network identifier and signing domain for its changed state
format.
