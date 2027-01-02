# Speculative block production in hogd

## What changes

Suppose the committed tip is height 40. This node can propose 41, validate
a peer's 42 on its **local block ID** for 41, validate 43 on 42 and propose
44 on 43. None of those blocks has committed. Each already has executed
transactions and storage and event roots. The public tip still says 40.

The important dependency is **close before extend**. Closing 41 fixes its
writes and proposal. This lets 42 read the results of 41 while consensus is
still deciding 41. Execution down one branch stays sequential. The work
that can overlap is consensus or durability for earlier heights and production
at later heights. No consensus decision, vote or finality rule changes here.

The load-generator coordinator takes an optional third argument `K`.

```sh
coordinator MEMPOOL_ADDRESS LOADGEN_ADDRESS 2
```

With 2 it fills three slots before requesting the first commit. At steady
state it requests the oldest commit and starts another proposal at the tail.
The default 0 retains the previous overlap with commit I/O. The scheduler
itself imposes no fixed depth limit. Keep K small on a trusted coordinator.
Each extra height pins transaction bodies, event data and DB writes.

### Measure commit lag

The single-node E2E Payment schedule in `thruputchain/benchmarks` runs
`scripts/ci/mempool_bench.sh` from the selected hogd commit. Leave
`HOGD_BENCH_COMMIT_LAG` unset to use its normal chuckd / SCP coordinator.
Set it to 0 or 3 for a matched pair using the direct C++ scheduler coordinator.
Both use the cluster's ERC20 basic-auth workload, 10,000 accounts and batches
of up to one million transactions. This comparison excludes consensus.

The direct driver starts commit N after closing N+K. It can start N+K+1
while N syncs. It skips 20 successful commits, counts only transactions in
committed blocks and drains the tail outside the measurement. Compare the
final `committed_tps` lines, using the same build and hardware for each arm.
A run with no nonempty measured blocks fails. The direct runs use separate
`integration_mempool_commit_lag_K` metric names.

## Coordinator contract

The following is the call order after genesis and height one. Each proposal
uses its own proposer and nondecreasing timepoint.

```text
call                            committed    pending local IDs
get_tip() -> T                  T            []
propose(T, ctx41) -> A          T            [A]
validate(A, input42) -> B       T            [A, B]
validate(B, input43) -> C       T            [A, B, C]
propose(C, ctx44) -> D          T            [A, B, C, D]
commit(A, valueA)               A            [B, C, D]
validate(B, alternate43) -> E   A            [B, C, D, E]
discard(C)                      A            [B, E]
propose(E, newCtx44) -> F       A            [B, E, F]
```

* Form each consensus value with the proposal header, the compatibility
  hash of the proposal transactions and `prev_hash = sha256(parent.value)`.
  Retain the **complete** parent value locally. Reading the public tip for
  every proposal would bind all descendants to the same predecessor.
* Both calls take a local parent ID. Validation accepts the committed tip
  or any live closed parent. Check the returned header against the peer's
  proposal before extending or committing it. Discard that ID on mismatch.
  A missing parent or height gap returns `SchedulerValidationUnknownParentBlock`.
  Block timepoints must be nondecreasing along the selected path.
* Local proposals extend one path. The next proposal can follow any number
  of peer blocks descending from the last local proposal, or from the tip
  if there is no local proposal. It reserves those peer transactions until
  commit or until the last local descendant goes away. Other validated
  branches have no effect on selection.
* Retrying the same parent, protocol, proposer and timepoint returns the
  original pending proposal even after a child closes. To switch branches,
  discard the first unwanted ID. This drops its entire subtree and releases
  any reservations on surviving peer ancestors after the last local proposal.
  Unknown or already released IDs are harmless.
* Commit from the front, one at a time. A premature child commit returns
  `SchedulerCommitBlockNotFound`. An incorrect value for the front returns
  `SchedulerCommitInvalidConsensusValue` and leaves the chain intact.
  Retrying the current committed ID with its exact value is safe.
* Commit preserves every descendant of the winning local ID and drops
  competing branches, including copies with identical headers but different
  IDs. Transactions from a losing path return to the queue unless included
  by the winner or evicted from the mempool.
* If consensus changes any field of a proposed predecessor, including
  upgrades, rebuild its descendants against the actual selected value.
  This prototype produces protocol 0 with no upgrades.

## Where the state lives

**Scheduler.** One table holds closed blocks keyed by local ID, linked by
parent ID. A deque points into that table along the path reserved by local
production. Scheduled bodies stay off the runqueue across heights, even
on resubmission. Local proposals retain their exact signed hashes,
nondeterministic data and batch layout for retries.

Validation reads the parent path while a gate protects it from removal.
Several validations can run concurrently. Commit and discard drain the gate
before pruning the tree. Commit opens it once the scheduler has advanced,
so both proposal and validation can overlap DB sync. A separate reservation
prevents a second commit until the public tip is updated.

**Database.** Each closed block has a materialized change set. On first use
as an ancestor, the DB indexes its key and value spans and keeps the arenas
alive. A child reads layers from newest to oldest, then committed RAMDB.
A deletion stops the search. Executor reads, lock initialization and the
old values subtracted from the incremental storage hash use the same view.
Each block's hash starts at its parent's long hash. Only the immediate
child of the tip can apply its changes to RAMDB. Committing it keeps its
descendants valid and invalidates other branches. Future snapshots stop
their ancestor walk at the new committed tip.

**Events and visibility.** Event blocks are already keyed by block ID. A
closed event block stays tentative until selected. The coordinator's public
tip advances after the DB and event commit replies. The existing optimization
that lets the next proposal overlap disk sync still works. A process restart
loses speculative work. Resume from the recovered committed tip.

## Authorization

Suppose an account raises its signing threshold from one to two in block
41. While 41 is tentative, a transaction with one signature can still pass
admission at height 40. It must stay out of 42. Transactions from accounts
whose authorization has stayed the same can reuse their admission result.

**Only `hog_auth` verifies transaction signatures.** Admission uses the
committed cache. Speculative verification uses a separate tree of sparse
layers in the same service. Each layer holds the local block ID, parent ID,
height and the auth rows or tombstones written by that block. Siblings at
the same height can authorize different signers.

1. At **proposal or validation close**, the DB queues a send to each auth
   subscriber. The close reply contains the changed addresses and can
   return before the first chunk arrives at auth. An empty layer still
   records the parent link. The scheduler counts pending writes to each
   address along the reserved path. Validation independently gathers the
   changed addresses along the requested path, including peer ancestors.
2. Before execution the scheduler sends `hog_auth` only the signed
   transactions affected by pending writes, along with the committed tip
   height, tip ID and immediate parent ID. Expired checks with no pending
   writes use the ordinary committed path. Unaffected transactions with
   current checks need no verification RPC.
3. `hog_auth` waits for the requested committed height and every layer
   between the tip and parent. It pins this path and uses the newest write
   per account. Only a tombstone proves absence for a standalone pubkey
   claim. A stale tip, broken path, missing row, timeout (five seconds by
   default), failed RPC or partial reply aborts proposal or returns
   `SchedulerValidationDbFailed` during validation. A rejected signature
   defers the transaction during proposal and invalidates a peer block
   naming that exact encoding. Speculative checks issue **zero DB reads**.
4. At **discard**, the DB tells auth to drop the named layer and its
   descendants. Auth remembers discarded IDs until their height commits
   so a late chunk cannot restore them. The scheduler removes the
   discarded blocks' address counts. An earlier pending write to the
   same account keeps it marked.
5. At **commit**, the normal subscriber stream delivers the winning rows
   again. Only this stream advances admission. Auth releases layers at
   or below that height. A surviving child now reaches the new committed
   ID in one fewer step. The scheduler removes the front block's counts
   and waits for the committed callbacks before selecting more work.
   Changed accounts lose their cached checks, including reserved bodies
   and alternate signings. The callback rechecks queued transactions.
   Reserved or displaced signings get checked on demand. Only a committed
   success renews the check for that exact signed hash.

### Repair after a key change

A peer may have admitted a transaction after committing a key change that
is still pending here. Validation requests the missing signed hash using
the ordinary `SchedulerValidationMissingTxs` response. For a path with
pending key writes, the scheduler records the request on that exact parent.

`schedulercoord_submit_vetted` has no parent field. If committed admission
rejects a signing, the scheduler matches its hash against outstanding
requests, then asks `hog_auth` about each matching parent whose path
changed the account. A successful result supplies the exact transaction
only for validation on that parent. It never authorizes admission, local
selection or a sibling. An unavailable or truncated response leaves the
transaction missing. Committing or dropping the parent frees its repairs.
If the parent commits before retry, ordinary committed repair can run again.

When a local proposal extends a peer block containing such a repair, the
scheduler reserves the body hash even if it has no admitted signing yet.
This reservation is invisible to transaction lookups. If the signing later
passes committed admission, it becomes available for lookup but stays off
the runqueue. Releasing the path requeues only admitted bodies. Committing
the peer block clears the reservation and any cached signings.

### Cost

For W pending account writes across K blocks and U distinct affected
accounts, the active chain's address lists and count index cost O(K + W + U).
Each competing validation retains its own list until commit or discard.
A validator temporarily builds the count index for its path. Per parent,
the scheduler tracks up to one block's worth of requested signed hashes
and stores the matching authorized repairs. Production needs a byte budget
and an eviction policy across parents. The scheduler stores no key material.

On the 64-bit libc++ build the lists use 24 bytes per block and 32 bytes
per address slot. The shared index uses 56 bytes per distinct account
plus 8 bytes per bucket. With 10,000 distinct addresses written once,
the two containers use about 0.94 MiB before allocator overhead. This
excludes temporary verification batches, scheduling scratch space and
the transaction cache. Bucket capacity can outlive a burst of writes.

Each auth subscriber retains one copy of each pending auth write plus
the layer headers. A lookup can traverse K layers. The DB sends each
block's chunks in order per subscriber, waiting for replies in the
background. Subscribers and blocks progress independently. If delivery
fails, the DB tries to discard that layer at the affected subscriber.
The scheduler can still extend the chain with unrelated accounts.
A verification that needs the missing layer must fail closed.

Normal admission still requires committed keys. Deferred signings can be
checked again at each descendant while their accounts remain changed. If
that proves expensive, cache results at `hog_auth` keyed by the exact signed
hash, network and effective auth row, including the absence case.

## Wire and production work

The coordinator and consensus formats are unchanged. Four new procedures
use the existing connections in [db_sched.x](../protocol/db_sched.x) and
[auth_rpc.x](../protocol/auth_rpc.x). Run matching builds of the scheduler,
auth server and DB for speculative production. The ordinary close and
committed auth paths remain available to existing callers.

| Interface | Prototype behavior | Production change |
| --- | --- | --- |
| Scheduler proposal and discard | Extend one path or discard a subtree by ID | Advertise support and depth limits. Add a way to enumerate or reset pending work after a coordinator reconnect. |
| DB snapshot lifecycle | Open on a closed parent, commit direct children, invalidate losing subtrees | Specify snapshot leases and memory limits. Tie a closed parent to its full consensus value or digest. |
| Executor `get_db_tip` | The child ID selects an execution view. For uncommitted parents only identity, height, long hash and immutable network fields are supplied. | Give execution a dedicated parent context or register the full value at close. Do not use the partial value for consensus hashing. |
| Scheduler to DB | `dbsched_close_snapshot_with_auth(id)` returns the normal close result and the addresses written by this block. An oversized reply fails the proposal. | Stream large change lists and negotiate limits. |
| Scheduler to auth | `authmempool_verify_snapshot_transactions({tip, parent, tip_height}, txs)` checks the affected subset in batches. | Negotiate support before enabling speculative verification. |
| DB to auth | `authdb_stage_snapshot_auth(id, parent, chunk)` pushes tentative writes. `authdb_discard_snapshot_auth(id, height)` releases a subtree. | Replay pending layers after reconnect or discard and rebuild the branch. Bound the memory and latency of stalled subscribers. |
| Peer validation | Validate on any live parent and preserve all winning descendants | Bound simultaneous forks and add a parent ID to transaction repair to avoid matching requests across branches. |

### Coordinator integration

The [Rust coordinator](https://github.com/thruputchain/coordinator/blob/main/backend/src/backend.rs)
already maps a consensus value to a local ID and attempts validation on
an executed parent above its tip. It compares the returned header and
retries a missing transaction after repair. Its
[proposer](https://github.com/thruputchain/coordinator/blob/main/baton/src/propose.rs)
defaults to waiting for a committed parent. This prototype leaves that
default in place. To exercise mixed production, the coordinator must retain
the local ID for each chosen value, compare peer headers and explicitly
discard conflicting local work before switching proposal paths. It can
treat an unexpected proposal refusal or a validation service error as
a disconnect. A deployment needs matching protocol revisions at registration.

The scheduler checks transaction expiry against the candidate height before
reserving gas or asking auth to recheck a signing. A transaction expiring at
N can still execute at N. Building N+1 skips it, and switching back to a
shorter fork can select it again. Once N commits, the scheduler can evict it
the next time it visits the account.

The scheduler uses committed balances and age priorities to select work.
Once a chain is extended it recomputes age charges from each winner's
transactions in commit order, using the existing validated-block path.
Speculative transfers can change which work would have been chosen by a
serial scheduler. A production implementation that needs identical scheduling
must also version eligibility, balances and age charges.

There is no automatic fork choice, speculative recovery or throughput
claim. The prototype indexes each layer separately, can search up to K
layers per read, and retains the staged key changes until commit or
discard. Measure retained bytes, auth traffic, rollback work and time
waiting for consensus before choosing K.

## Reproducing the experiment

After the normal test build, run these filters from the repository root.

```sh
ctest --test-dir build/hogd/hog_mempool/test --output-on-failure \
  -R 'PipelineReplay|Pipeline\.|SpeculativeRepair|CommitDrainsConcurrent'
build/hogd/hog_mempool/test/mempool_test \
  --gtest_filter='Mempool.MixedParents*:Mempool.ValidatedFork*:Mempool.ValidationChecks*:Mempool.RepairsSigning*:Mempool.DiscardDrains*:Mempool.Repropose*:Mempool.ExtendsValidated*:Mempool.ProducesThree*:Mempool.DiscardSuffix*:Mempool.*Speculative*:Mempool.FailedParent*:Mempool.CommittedChange*'
build/hogd/hog_auth/hog_auth_test \
  --gtest_filter='AuthVerifyTest.Snapshot*'
build/hogd/hog_db/hog_db_test \
  --gtest_filter='*SpeculativeReadsFollowParentAndSurvivePromotion*'
```

The replay tests record 12 serial blocks, start a fresh stack and replay
the same inputs through scheduler RPCs. Each `P` in the test name proposes
a block and each `V` validates a peer block. The pattern repeats with up to
eight successors outstanding. The tests compare complete headers, signed
transactions and committed results at each height. One affordable transaction
arrives per height to keep selection deterministic.

The other RPC tests replay a transaction on two forks, fail and retry a
proposal, discard a subtree and rebuild after restart. Signing tests check
that a repair stays on its requested parent and that commit waits for two
validations with different signings of the same transaction.

The mixed path test alternates roles across seven heights. The fork test
commits a peer root with two validated descendants and checks that a
discarded sibling and its child disappear. The auth tests include a higher
threshold, a lower one, a failed repair, and a discard racing validation.

The three-height test checks both published tips before the first commit,
retries the exact requests, tries an out-of-order commit and extends the
tail as the front advances. It runs each proposal again through validation
on the committed parent and compares the **whole header**, including
the storage hash. The tests count transactions sent to the auth service,
including zero speculative checks
on an unchanged chain. One test withholds tentative key delivery while
an unrelated child closes. A grandchild needs the pending threshold and
must wait. The leadership handoff test keeps just a validated block, builds
a child, discards and rebuilds it, then commits both. Other cases cover a
truncated auth reply, rollback, stale reads and a weaker alternate signing
of a reserved body.
The auth tests exercise two sibling key rotations, incomplete transfers,
explicit deletion, missing parents and promotion with zero DB lookups.
The DB test forks two parents at the same height and compares their
balances, changed addresses and authorization rows before promotion.
