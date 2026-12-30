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

Suppose an account raises its signing threshold from one to two in block
41. While 41 is tentative, a transaction with one signature can still pass
admission at height 40. It must stay out of 42. Transactions from accounts
whose authorization has stayed the same can reuse their admission result.

**Only `hog_auth` verifies transaction signatures.** Admission uses the
committed cache. Speculative verification uses a separate tree of sparse
layers in the same service. Each layer holds the local block ID, parent ID,
height and the auth rows or tombstones written by that block. Siblings at
the same height can authorize different signers.

1. At **proposal close**, the DB sends the layer directly to each auth
   subscriber in bounded chunks. An empty layer still records the parent
   link. The DB waits for acknowledgments before returning the proposal
   close result. The scheduler receives only the changed addresses and
   counts pending writes to each address across its deque.
2. Before execution the scheduler sends `hog_auth` only the signed
   transactions affected by pending writes, along with the committed tip
   ID and immediate parent ID. Expired checks on accounts with no pending
   writes use the ordinary committed path. Unaffected transactions with
   current checks need no verification RPC.
3. `hog_auth` walks the parent links to the specified tip and checks the
   heights against its committed watermark. It pins complete layers while
   verifying and takes the newest write per account. Only a tombstone
   proves absence for a standalone pubkey claim. A missing row, broken
   chain, incomplete layer or failed RPC aborts the proposal. A bad
   signature defers that transaction because a different branch may
   accept it. Speculative checks issue **zero DB reads**.
4. At **discard**, the DB tells auth to drop the named layer and its
   descendants. The scheduler removes those blocks' address counts.
   An earlier pending write to the same account keeps it marked.
5. At **commit**, the normal subscriber stream delivers the winning rows
   again. Only this stream advances admission. Auth releases layers at
   or below that height. A surviving child now reaches the new committed
   ID in one fewer step. The scheduler removes the front block's counts
   and waits for the committed callbacks before selecting more work.
   Changed accounts lose their cached checks, including reserved bodies
   and alternate signings. The callback rechecks queued transactions.
   Reserved or displaced signings get checked on demand. Only a committed
   success renews the check for that exact signed hash.

### Cost

The scheduler stores no speculative key material or second fork tree.
For W pending account writes across K blocks and U distinct affected
accounts, the existing address lists and count index cost O(K + W + U).
On the 64-bit libc++ build the lists use 24 bytes per block and 32 bytes
per address slot. The shared index uses 56 bytes per distinct account
plus 8 bytes per bucket. With 10,000 distinct addresses written once,
the two containers use about 0.94 MiB before allocator overhead. This
excludes temporary verification batches, scheduling scratch space and
the transaction cache. Bucket capacity can outlive a burst of writes.

Each auth subscriber retains one copy of each pending auth write plus
the layer headers. A lookup can traverse K layers. The tradeoff for
removing per-batch DB reads is an acknowledged push at proposal close,
including a small metadata call on an unchanged block. The prototype
sends the chunks in order and waits for each subscriber in turn.

A transaction signed only by a newly installed key must still wait for that
key to commit before admission. Letting it in earlier would require branch
identity in admission and transaction repair. A deferred signing can also
be checked again at each descendant while its account remains changed. If
that proves expensive, cache results at `hog_auth` keyed by the exact signed
hash, network and effective auth row, including the absence case.

## Wire and production work

The coordinator and consensus formats are unchanged. Three hogd-local
RPC programs in [snapshot_auth.x](../hogd/xdr/snapshot_auth.x) share the
existing service connections. Run matching builds of the scheduler, auth
server and DB. The shared protocol repository does not advertise these
extensions.

| Interface | Prototype behavior | Production change |
| --- | --- | --- |
| Scheduler proposal and discard | Extend the local tail or truncate a nominated suffix by ID | Advertise support and depth limits. Add a way to enumerate or reset pending work after a coordinator reconnect. |
| DB snapshot lifecycle | Open on a closed parent, commit direct children, invalidate losing subtrees | Specify snapshot leases and memory limits. Tie a closed parent to its full consensus value or digest. |
| Executor `get_db_tip` | The child ID selects an execution view. For uncommitted parents only identity, height, long hash and immutable network fields are supplied. | Give execution a dedicated parent context or register the full value at close. Do not use the partial value for consensus hashing. |
| Scheduler to DB | `close_snapshot_with_auth(id)` returns the normal close result and the addresses written by this block. An oversized reply fails the proposal. | Stream large change lists and negotiate limits. |
| Scheduler to auth | `verify_snapshot_transactions({tip, parent}, txs)` checks the affected subset in batches. | Register the extension in the shared protocol and negotiate support. |
| DB to auth | `stage_snapshot_auth(id, parent, chunk)` pushes tentative writes. `discard_snapshot_auth(id)` releases a subtree. | Replay pending layers after reconnect or discard and rebuild the branch. Bound the memory and latency of stalled subscribers. |
| Peer validation | Peers replay once the parent commits | Carry a stable parent value hash across nodes, resolve it to a local snapshot and authenticate repair traffic against that branch before validating ahead. |

The scheduler uses committed balances and age priorities to select work.
Once a chain is extended it recomputes age charges from each winner's
transactions in commit order, using the existing validated-block path.
Speculative transfers can change which work would have been chosen by a
serial scheduler. A production implementation that needs identical scheduling
must also version eligibility, balances, age charges and expiry decisions.

There is no automatic fork choice, speculative recovery or throughput
claim. The prototype indexes each layer separately, can search up to K
layers per read, and retains the staged key changes until commit or
discard. Measure retained bytes, auth traffic, rollback work and time
waiting for consensus before choosing K.

## Reproducing the experiment

After the normal test build, run these filters from the repository root.

```sh
build/hogd/hog_mempool/test/mempool_test \
  --gtest_filter='Mempool.ProducesThree*:Mempool.DiscardSuffix*:Mempool.*Speculative*:Mempool.FailedParent*:Mempool.CommittedChange*'
build/hogd/hog_auth/hog_auth_test \
  --gtest_filter='AuthVerifyTest.Snapshot*'
build/hogd/hog_db/hog_db_test \
  --gtest_filter='*SpeculativeReadsFollowParentAndSurvivePromotion*'
```

The three-height test checks both published tips before the first commit,
tries an out-of-order commit and extends the tail as the front advances.
It runs each proposal again through validation on the committed parent
and compares the **whole header**, including the storage hash. The tests count
transactions sent to the auth service, including zero speculative checks
on an unchanged chain. They also exercise a real threshold increase,
rollback, stale reads and a weaker alternate signing of a reserved body.
The auth tests exercise two sibling key rotations, incomplete transfers,
explicit deletion, missing parents and promotion with zero DB lookups.
The DB test forks two parents at the same height and compares their
balances, changed addresses and authorization rows before promotion.
