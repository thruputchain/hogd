# Speculative block production in hogd

## What changes

Suppose the committed tip is height 40. A coordinator can ask this node to
produce 41, then use the returned **local block ID** to produce 42, and use
42's ID to produce 43. It has yet to send a commit request for 41. All three
proposals already contain executed transactions and storage and event roots.
The public tip still says 40.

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

## Coordinator contract

The following is the call order after genesis and height one. Each proposal
uses its own proposer and nondecreasing timepoint.

```text
call                            committed    pending local IDs
get_tip() -> T                  T            []
propose(T, ctx41) -> A          T            [A]
propose(A, ctx42) -> B          T            [A, B]
propose(B, ctx43) -> C          T            [A, B, C]
commit(A, valueA)               A            [B, C]
propose(C, ctx44) -> D          A            [B, C, D]
discard(C)                      A            [B]
propose(B, newCtx43) -> E       A            [B, E]
```

* Form each consensus value with the proposal header, the compatibility
  hash of the proposal transactions and `prev_hash = sha256(parent.value)`.
  Retain the **complete** parent value locally. Reading the public tip for
  every proposal would bind all descendants to the same predecessor.
* Extend only the local tail. To replace a suffix, discard its first ID.
  Unknown or already released IDs are harmless. There is no way to select
  another node's proposal by passing its local ID.
* Commit from the front, one at a time. A premature child commit returns
  `SchedulerCommitBlockNotFound`. An incorrect value for the front returns
  `SchedulerCommitInvalidConsensusValue` and leaves the chain intact.
  Retrying the current committed ID with its exact value is safe.
* Validation still targets the immediate child of the committed tip. A
  competing validated winner discards the **entire** local branch, even
  for an identical header with a different local ID. Its included bodies
  are removed and the other reservations become schedulable again.
* If consensus changes any field of a proposed predecessor, including
  upgrades, rebuild its descendants against the actual selected value.
  This prototype produces protocol 0 with no upgrades.

## Where the state lives

**Scheduler.** A deque holds the pending values, transactions and outcomes.
Scheduled bodies stay off the runqueue across heights. A transaction in 41
cannot also be selected for 42 by resubmission. Only a commit publishes
outcomes. Discard releases snapshots and event blocks from the tail back to
the fork point and restores the affected accounts to the ready set.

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

An admission check at height 40 cannot authorize transactions at 42. For
example, a contract can raise its signing threshold from one to two in 41.
The committed auth service still accepts a single signature. Using its
height-40 cache for 42 would allow a transaction that fails on replay.

1. Admission continues to use the committed auth service. Speculation never
   advances its watermark or installs a tentative key in its cache.
2. Before dispatching a speculative chunk, look up each invoked account at
   the **closed parent ID**. Re-run `verify_auth` on the exact signed bytes
   with the chain's network hash. A child and a sibling at the same height
   can require different signers. Missing registered auth and a failed
   lookup must be distinguishable because a standalone pubkey claim
   requires a proven absence.
3. Keep unauthorized transactions out of execution, the proposed hashes,
   events and canonical failure outcomes. Return them to the runqueue
   after the attempt. They may still be valid on a competing branch.
4. The committed key-change callback scans queued bodies. Reservations
   can miss that scan. Once pipelining has been used, recheck committed
   proposals and validation against the committed auth service too,
   including the exact signed variant fetched from the repair cache.
   Drain the preceding committed auth and transfer callbacks before
   advancing the scheduler again.

This is conservative. Transactions that need a **new** signer or account
created by an uncommitted ancestor cannot enter through ordinary admission
until that ancestor commits. Supporting those transactions requires a
branch-scoped admission pool and repair protocol. An auth cache shared
across branches would need a key that includes the parent state identity,
network and exact signed transaction.

## Wire and production work

This branch changes hogd only. The current XDR layouts can carry the
experiment. Several method contracts change, so run matching builds of the
services. The protocol repository still documents the old behavior.

| Interface | Prototype behavior | Production change |
| --- | --- | --- |
| Scheduler proposal and discard | Extend the local tail or truncate a nominated suffix by ID | Advertise support and depth limits. Add a way to enumerate or reset pending work after a coordinator reconnect. |
| DB snapshot lifecycle | Open on a closed parent, commit direct children, invalidate losing subtrees | Specify snapshot leases and memory limits. Tie a closed parent to its full consensus value or digest. |
| Executor `get_db_tip` | The child ID selects an execution view. For uncommitted parents only identity, height, long hash and immutable network fields are supplied. | Give execution a dedicated parent context or register the full value at close. Do not use the partial value for consensus hashing. |
| Scheduler auth batch | A closed ID selects the parent branch. Height -1 in an otherwise empty row represents a confirmed missing account. RPC failure aborts the nomination. | Return an explicit per-account optional row and error. Prefer a snapshot-aware batched auth service with branch-local caches. |
| Peer validation | Peers replay once the parent commits | Carry a stable parent value hash across nodes, resolve it to a local snapshot and authenticate repair traffic against that branch before validating ahead. |

The scheduler uses committed balances and age priorities to select work.
Once a chain is extended it recomputes age charges from each winner's
transactions in commit order, using the existing validated-block path.
Speculative transfers can change which work would have been chosen by a
serial scheduler. A production implementation that needs identical scheduling
must also version eligibility, balances, age charges and expiry decisions.

There is no automatic fork choice, speculative recovery or throughput
claim. The prototype indexes each layer separately, can search up to K
layers per read, and repeats signature verification. Measure retained
bytes, rollback work and time waiting for consensus before choosing K.

## Reproducing the experiment

After the normal test build, run these filters from the repository root.

```sh
build/hogd/hog_mempool/test/mempool_test \
  --gtest_filter='Mempool.ProducesThree*:Mempool.DiscardSuffix*:Mempool.*Speculative*:Mempool.FailedParent*'
build/hogd/hog_db/hog_db_test \
  --gtest_filter='*SpeculativeReadsFollowParentAndSurvivePromotion*'
```

The three-height test checks both published tips before the first commit,
tries an out-of-order commit and extends the tail as the front advances.
It runs each proposal again through validation on the committed parent
and compares the **whole header**, including the storage hash. The auth
test changes a real contract's signing threshold, submits both signings
while the old threshold still applies, and discards the branch. The DB
test forks two parents at the same height and spends a balance available
on only one of them.
