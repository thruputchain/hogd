# hogdb-hs

`hog-db`, the state database of a Thruput node, written in Haskell.

This is a second implementation of `hogd/hog_db` and of the libraries it
stands on, kept next to the C++ one. It speaks the same RPC protocols, computes
the same state hashes, publishes the same balance deltas and key changes, and
reads and writes the same database directories, so either server can be
stopped and the other started on its data.

The C++ `hog_db` is not removed or changed: the dev node and the C++ tests
link it in-process, and it is the reference this implementation is checked
against.

## Layout

One cabal project, seven packages:

| Package | Contents | C++ counterpart |
| --- | --- | --- |
| `base` (`hogd-base`) | Logging, panics (`CHECK`), 128-bit integers, byte helpers | `hogd/base` (the parts hog-db uses) |
| `x23` | XDR runtime, a compiler from `.x` files to Haskell (Template Haskell), ONC RPC over record-marked TCP | `x23/` |
| `protocol` (`hogd-protocol`) | The types and RPC programs of `protocol/*.x`, compiled at build time; version strings | the generated `*.hh` |
| `crypto` (`hogd-crypto`) | SHA-256, BLAKE3 (the C library in `external/blake3`), LtHash16, SipHash-2-4 | `hogd/crypto`, `hogd/db_shard_routing` |
| `telemetry` (`hogd-telemetry`) | Metrics registry, health state, the `/health`, `/livez`, `/readyz`, `/metrics` endpoint | `hogd/metrics`, `hogd/http` |
| `ramdb` | The storage engine: in-memory store, write-ahead log, snapshots, recovery | `hogd/ramdb` |
| `hogdb` | The database server and the `hog-db` executable | `hogd/hog_db`, plus what it uses of `hogd/genesis`, `hogd/storage_cost`, `hogd/base/network_config_params` |

Inside `hogdb`, modules follow the C++ files:

| Module | C++ |
| --- | --- |
| `Hogdb.Store`, `Hogdb.Dao`, `Hogdb.ChangeSet` | `hog_db_dao`, `change_set`, `db_hash.h` |
| `Hogdb.ItemChange`, `Hogdb.ItemLock`, `Hogdb.ItemLock.*` | `item_change`, `item_lock`, `item_lock/*` |
| `Hogdb.BlockTx`, `Hogdb.InvokeTx` | `block_tx`, `invoke_tx` |
| `Hogdb.RpcContext`, `Hogdb.BlockIdManager` | `rpc_context`, `block_id_manager` |
| `Hogdb.Rpc.Exec`, `.Sched`, `.Auth`, `.Gateway` | `rpc_from_exec`, `rpc_from_sched`, `rpc_from_auth`, `rpc_from_gateway` |
| `Hogdb.BackgroundCommit`, `Hogdb.AuthSubscriptions`, `Hogdb.ChunkRun` | `background_commit_worker`, `auth_change_subscription_manager` |
| `Hogdb.Genesis`, `Hogdb.NetworkConfigParams`, `Hogdb.StorageCost` | `hogd/genesis`, `network_config_params`, `storage_cost_model` |
| `Hogdb.Invariant*`, `Hogdb.NativeTokenAgeReconciliation` | `invariant*`, `native_token_age_reconciliation` |
| `Hogdb.StartupValidation`, `Hogdb.RecoverToHeight` | `startup_validation`, `recover_to_height` |
| `Hogdb.Server`, `app/Main.hs` | `hog_db.cc` |

## Building

GHC 9.4 and cabal 3.8 or later. The build reads two submodules, `protocol`
(the XDR specifications) and `external/blake3`:

```bash
git submodule update --init protocol external/blake3
```

```bash
cd hogdb-hs && cabal build all
```

`HOGD_PROTOCOL_DIR` points the build at a protocol checkout elsewhere.
`cabal.project.freeze` pins the dependency versions the suites were run with,
those of GHC 9.4.7 included; remove it to build with another compiler.

## Running

`hog-db` takes the command line of the C++ binary and prints the same `PORT`
lines on standard error:

```bash
cabal run hog-db -- --db-path /var/lib/hogdb --ram-bytes 4294967296 --bind-ip 127.0.0.1 --coordinator-addr 127.0.0.1:7000
```

```
usage: hog-db --db-path <path> --ram-bytes <bytes> --bind-ip <ip> [--coordinator-addr <host:port>]
              [--executor-port <port>] [--mempool-port <port>] [--auth-port <port>] [--gateway-port <port>]
              [--metrics-port <port>] [--recover-to-height <height>] [-h|--help] [--version]
```

| Variable | Effect |
| --- | --- |
| `HOGD_LOG_FORMAT=json` | JSON log lines instead of the console format |
| `HOGDB_DEBUG_CHECKS=1` | Turns on what the C++ compiles into debug builds: the state invariants (token conservation, token ages, shard ownership) checked at every commit, and block id bookkeeping |
| `X23TRACE=<fd>` | Writes one line per RPC message sent or received to that file descriptor, as for the C++ binaries |

## Tests

```bash
cd hogdb-hs && cabal test all
```

Each package has a unit suite. Three checks compare against the C++ node and
need it built first (`./scripts/build.sh -d build -t Release hog-db`); they
skip themselves when there is no C++ binary, unless `HOGD_REQUIRE_CXX=1`.

**`hogdb-differential`** starts the C++ `hog-db` and the Haskell one, each
with a fake coordinator and auth server, sends both the same traffic, and
requires the same observations from both: every RPC reply, the state hash of
every block, the balance deltas and key changes published at every commit.
Its scenarios:

- a scripted life of a database: empty, genesis, funding, every kind of
  storage delta, conflicts, savepoints, exclusive locks, sibling and stale
  blocks, outbound queue inserts up to and past their limit, a validation
  block, viewing snapshots, token ages, gateway and auth reads, contracts
  stored in one row and in chunks;
- random traffic from a seeded generator: interleaved transactions with
  savepoints, rollbacks, commits and aborts over a small key space, so that
  conflicts, invalid requests and blocks that cannot close are common;
- eight executor connections committing transactions at once;
- calls with arbitrary argument bytes to every procedure number of the
  executor, scheduler and gateway programs, which must be refused or answered
  alike;
- each server restarted on the directory the other wrote, and extending its
  chain;
- `--recover-to-height`.

```bash
cd hogdb-hs/hogdb && HOGDB_DIFF_SEEDS=500 HOGD_HS_HOG_DB=$(cabal list-bin hog-db) $(cabal list-bin hogdb-differential)
```

| Variable | Effect |
| --- | --- |
| `HOGD_CXX_HOG_DB`, `HOGD_HS_HOG_DB` | The two binaries (defaults: `../../build/hogd/hog_db/hog-db`, and `hog-db` on the path) |
| `HOGD_REQUIRE_CXX=1` | Fails, rather than skips, without a C++ binary |
| `HOGDB_DIFF_SEEDS=n` | Number of random scenarios (default 8; a quarter as many arbitrary-bytes ones) |
| `HOGDB_DIFF_STATS=1` | Prints how often each kind of reply was seen |
| `HOGDB_DIFF_DUMP=1` | Prints the observation log |
| `HOGDB_DIFF_VERBOSE=1` | Passes the servers' logs through |
| `HOGDB_DIFF_SLOW=seconds` | Reports steps slower than that, and steps still running at three times that |
| `HOGDB_DIFF_LOGDIR=dir`, `HOGDB_DIFF_TRACE_DIR=dir` | Keep each server's log, and its RPC trace, in a file there |
| `HOGDB_DIFF_NODE_ENV="NAME=value ..."` | Adds to the servers' environment |
| `HOGDB_DIFF_ONLY=concurrent` | Runs only the concurrent scenario, once per seed |
| `HOGDB_BENCH="workers transactions"` | Times that load on each server instead of testing |

**`ramdb/crosscheck`** has each storage engine write directories (with and
without snapshots, across log files) that both then read; see its README.

**`hogd-protocol-test`** calls the C++ server with the Haskell RPC client.

The unit suite of `hogdb` (`hogdb-test`) is a port of the C++ tests in
`hogd/hog_db`.

### In a node

`scripts/ci/startup_order_test.sh` starts every daemon of a node on
localhost; `HOG_DB_BIN` puts this `hog-db` in the place of the C++ one:

```bash
HOG_DB_BIN=$(cd hogdb-hs && cabal list-bin hog-db) BUILD_DIR=build ./scripts/ci/startup_order_test.sh mempool-first
```

The mempool, executor, auth, event and indexer daemons, the load generator
and the coordinator then run against the Haskell database. A directory
written this way opens in the C++ `hog-db`, which recomputes the state hash
of everything stored and compares it with the tip's before it serves.

## Performance

`HOGDB_BENCH="8 2000"` on a four-core machine, the client included: the C++
server took about 5,900 transactions a second from eight connections and
2,100 from one, this one about 3,000 and 1,600. In the local node above,
both kept the same pace, around forty blocks a second; the database was not
what limited it.

## Differences from the C++ implementation

Behaviour on the wire and on disk is meant to be identical; the differences
are inside the process.

- **Locking.** Each item lock is one mutex. The C++ locks have lock-free
  paths; every interleaving the Haskell locks allow is one the C++ allows.
- **Threads.** Green threads on the GHC runtime instead of a coroutine
  reactor and worker pools. As in the C++, a connection's calls are handled
  in arrival order, and a handler that would suspend runs on its own thread.
- **Debug builds.** There is one build. `HOGDB_DEBUG_CHECKS=1` enables the
  debug-only invariants; plain `assert`s of the C++ are not ported, and the
  debug-only shuffling of balance lock order is not either.
- **Metrics.** `/metrics` lists metrics in sorted order. The ramdb gauges
  that describe the C++ allocator (loglets), the log writer's queue and the
  snapshot duration histogram do not exist; `ramdb_items` and
  `ramdb_heap_bytes_used` are added.
- **Memory.** `--ram-bytes` bounds the bytes of stored items; the process
  uses more than that (see `ramdb/README.md`).
- **RPC trace.** `X23TRACE` lines carry the same header as the C++ ones
  (peer, direction, xid, call or reply, procedure or failure); the arguments
  and results are not printed.

## Not ported

- **Embedding.** The dev node links the C++ `hog_db` into its own process;
  this implementation is the separate `hog-db` process only.
- **Microbenchmarks.** `hog_db_bench.cc` has no counterpart; `HOGDB_BENCH`
  times both servers end to end instead.
- **Some tests.** The C++ cases that inject allocation failures (three in
  `item_lock_test.cc`), that pin a C++ hash function, or that are
  `DISABLED_`; and the five `GenesisCeremonyBuilder` cases, which test the
  ceremony transaction builder used by the dev node and the load generator,
  not by the database.
