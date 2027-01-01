# Scheduler-owned HOG ages

This prototype makes HOG ages local to one running scheduler. HogDB remains
the source of truth for committed balances. The scheduler uses age to rank
transactions for nomination. Age rows have always been outside the consensus
storage hash.

## What changes

| Event | Existing behavior | Prototype |
| --- | --- | --- |
| First funding | Create a balance and a zeroed age row, then apply the transfer | Create a balance and send the net change, even if it is zero |
| Admission | Read missing ages from HogDB | Look up senders in the scheduler's account map |
| Scheduling | Track dirty accounts and periodically write them back | Keep the same three groups and nomination logic in memory |
| Restart | Reconcile persisted ages with balances in HogDB | Rebuild every account as received at the recovered height |

A fresh chain starts with the genesis root's zero balance. After that, only
committed transfer notifications change the total in the three groups. A new
recipient starts at zero and receives the net delta once. Reading a balance
after commit and then crediting the delta would count the first transfer twice.
An absent sender remains unfunded. An existing zero balance can still submit a
zero-gas transaction.

On restart, the coordinator reads the recovered tip and scans balances before
registering the scheduler. HogDB checks the requested height under the same
lock that covers commit through sync. A scan rejects malformed or negative
balances. Each reply contains at most 65,536 addresses and amounts. The
remaining page count must decrease by one per call. Starting a scan again
discards any unfinished scan. This assumes a single startup reader on the
same DB shard that the coordinator uses to commit blocks.

## Tradeoffs

- Restart discards relative age and prior scheduling history. For example,
  balances last received at heights 5 and 90 both restart at height 100 if
  that is the recovered tip. Their relative priority can change. A production
  design that preserves fairness across restarts would need scheduler-owned
  checkpoints associated with a committed tip and a recovery policy for gaps.
- HogDB stops writing the 33-byte key and 72-byte age payload per account
  and stops processing periodic age batches. Existing rows are ignored and
  still occupy space. The old prefix stays reserved and outside the hash.
- Startup scans all RAMDB keys and stages all balance pages on the DB side.
  Each balance contributes 48 bytes of payload plus allocation overhead.
  The page limit bounds an RPC response, while total staging memory grows
  with account count. The scheduler holds an account entry for every balance,
  including dormant accounts, for its lifetime.

## Local measurements

A standalone probe loaded synthetic accounts into an empty scheduler at
height 1,000 in pages of 65,536. Each account held 1,000,000 units. The
probe measured the increase in resident memory after allocating one reusable
input page and timed only calls to `Scheduler::restore_balances`.

| Account count | Additional resident memory | Elapsed time across three runs |
| ---: | ---: | ---: |
| 65,536 | 15.3 MiB | 52 to 96 ms |
| 1,048,576 | 219.7 to 219.8 MiB | 4.26 to 5.81 s |

That is about 220 bytes per account at the larger size. The corresponding
HogDB scan stages another 48 MiB of raw balance payload before sending
pages. The two peaks occur at different times as HogDB releases pages.
The probe used GCC 14 with `-O2` and the release Rust hash library on a
shared development host with other builds running. The timings exclude the
scan, transport, and decoding. A node-level comparison is still needed to
estimate startup time or throughput changes against the existing scheduler.

## Trying the prototype

Use a disposable copy of a single-shard node and upgrade the binaries
together. The old age RPCs remain declared for wire compatibility and return
errors. An older scheduler cannot use the new DB server. An older DB server
cannot supply the balance scan. Restore the original copy to roll back, since
balances created by the prototype have no matching age rows.

Run the mempool tests filtered to `NativeTokenAgeTest.*` and
`Mempool.RestartSeedsBalanceAsReceivedAtTip`. The DB tests matching
`*BalanceRecovery*` exercise both backends. The benchmark
`mempool_scheduler_bench --benchmark_filter=bm_scheduler_restore_balances`
times account insertion from decoded pages. For a node comparison, record
time to readiness, peak memory in both processes, WAL growth and the
nomination order of the same senders before and after a restart.
