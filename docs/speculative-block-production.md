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

**Only `hog_auth` verifies transaction signatures.** It uses its existing
committed cache for admission. For speculative checks, it reads from
`hog_db` on demand. This gives the node one owner for speculative state
and rollback. The auth server never promotes speculative rows into its
committed cache or advances its watermark for an uncommitted block.

1. At **close**, the DB stages each changed auth row or deletion alongside
   its notification. The proposal close reply carries just the addresses
   written in that block. The scheduler counts writes per account across
   its pending deque. Committing the front or discarding a suffix removes
   those blocks' contributions. A second pending write to the same account
   keeps it marked. Starting a child requires no extra DB request.
2. For each chunk the scheduler sends `hog_auth` only the exact signed
   transactions from those accounts or whose committed check has expired.
   If none qualify, there is no verification RPC.
3. For a speculative parent, `hog_auth` groups the lookups by account and
   asks the DB for rows at the **local parent block ID**. Siblings at the
   same height can have different signers. Only an explicit
   `kDBAuthNotFound` proves absence for a standalone pubkey claim. A stale
   snapshot, malformed reply or RPC failure aborts the proposal. A bad
   signature excludes that transaction before execution. The scheduler
   requeues it because a different branch might accept it.
4. At **commit**, the DB sends the already staged full changes through
   the existing subscriber stream. Only then can admission use the new
   keys. The scheduler waits for the committed auth and transfer callbacks
   before selecting work. A committed change expires the account's
   previous checks, including reserved bodies and alternate signings.
   The existing committed callback rechecks queued transactions and drops
   rejects. A success renews the check for that exact signed hash. A
   reserved or displaced signing that missed the callback gets checked
   on demand before proposal or validation. A speculative success never
   renews a committed check.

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
| Scheduler to auth | `verify_snapshot_transactions(parent, txs)` checks the affected subset in batches. | Register the extension in the shared protocol and negotiate support. |
| Auth to DB | `snapshot_auth_rows(parent, accounts)` returns a result per address, including explicit absence. | Define snapshot lifetime across batched reads. |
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
The DB test forks two parents at the same height and compares their
balances, changed addresses and authorization rows before promotion.
