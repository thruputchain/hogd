# Scheduler-local HOG age storage

The scheduler keeps one RAMDB on its own host. HogDB remains authoritative
for balances. It no longer creates age rows or processes age writebacks.
Ages affect nomination priority and stay outside the consensus storage hash.

## Run the prototype

Use a disposable copy of a single-shard node. Upgrade the protocol and
binaries together. Older schedulers need the retired age RPCs and older
DB servers lack the balance scan. Restore the original copy to roll back.
Existing HogDB age rows are ignored and their prefix stays reserved.

- For a standalone hog-mempool, add `--age-db-path /data/scheduler` to
  its normal arguments. Use the same directory on restart. An exclusive
  directory lock prevents two schedulers from writing the same store.
- The default capacity is 1 GiB plus RAMDB overhead. Set
  `--age-db-bytes 268435456` to try 256 MiB. Provision disk for the WAL
  and snapshots. Write or sync errors stop the scheduler.
- The default writer wakes once a second, like the HogDB age writer on
  main. Use `--age-db-sync-every-block` with `--age-db-path` to require
  a durable checkpoint before publishing each committed tip.
- Persistent hog-devnode runs use `<data-dir>/scheduler` automatically.
  The multi-host launcher uses `$logdir/scheduler` on the mempool host.
  A standalone launch without the flag and temporary devnodes keep the
  in-memory mode for comparison. They rebuild ages on every restart.

Build the `mempool_test` target and run the following from its directory.

```sh
./mempool_test --gtest_filter='SchedulerAgeStoreTest.*:NativeTokenAgeTest.*:Mempool.*Restart*'
```

The persistent restart test funds a contract, commits an additional block,
then opens the same two directories again. Its receipt height must still be
the funding block. The store tests also verify all three groups, a zero
balance, discarding an unsynced debit, an interrupted rebuild, a different
block at the same height and rejection of a second writer.

## What is durable

Under `ages-v1/`, each 32-byte address maps to a serialized
`NativeTokenAge` with its address, three 128-bit amounts and the three
corresponding average block heights. The groups are available to schedule,
already scheduled and newly received. A separate one-byte key holds the
hash of the committed consensus value, which identifies the chain and block.
Genesis seeds the root account. A zero balance has a row and a missing
address is unfunded.

Speculative scheduling stays in the pending nomination. On commit the
scheduler applies the winning block's gas changes and balance deltas once.
First funding sends a delta even if storage costs leave zero. Abandoned
nominations never update the store.

The first change to an account adds it to a dirty list. Further changes
coalesce until the writer copies the latest values. Once a second the writer
takes the same guards as transfer processing, checks that the transfer pass
has finished for the committed tip and copies just those dirty rows. It
releases both guards before the worker pool writes the distinct rows in
parallel. A single RAMDB sync follows all workers. Rows and
the consensus value hash become durable in one write pass. An empty block
can advance the marker too. RAMDB periodically snapshots its log.

Scheduler destruction drains a completed pass. The standalone process may
exit without running destructors. In background mode a crash or process
termination can leave the checkpoint behind, especially during a long
transfer pass or slow disk write. The interval is not a bound on the lag.
Use synchronous mode if losing recent scheduling history is unacceptable.

## Recovery and costs

On an exact tip match the scheduler loads individual rows on demand. There
is no HogDB balance scan. This preserves relative ages across restart.
The scheduler retains accounts it touches in its working map, so active
accounts can occupy memory in both places.

HogDB and scheduler syncs are separate. A crash between them, a rollback,
a different block at the same height or a missing store triggers a rebuild.
The scheduler stages removal of stale rows and scans balances at the
recovered height before accepting submissions. Each account starts with
its balance in the received group at that height. This loses relative
priority for the rebuild. Legacy HogDB ages are never imported. Interrupting
the scan leaves the last synced checkpoint intact. Invalid record encodings
and storage errors fail closed.

Each scan reply is limited to 65,536 balances. HogDB still stages the full
scan, about 48 bytes of payload per account plus allocation overhead. The
scheduler also collects stale keys during replacement. A single reader on
the committing DB shard is assumed. Tests matching `*BalanceRecovery*`
cover the DB scan. The existing restore benchmark measures the in-memory
baseline only. The `thruputchain/benchmarks` workflow
`hogd-e2e-payment.yml` starts the scheduler with its own RAMDB through
`scripts/ci/mempool_bench.sh`. Compare identical workflow revisions and
check the scheduler log for the age RAMDB path before interpreting results.
