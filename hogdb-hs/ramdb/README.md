# ramdb

A Haskell implementation of the storage engine in `hogd/ramdb`: an in-memory
key-value store made durable by a write-ahead log and snapshots. It uses the
C++ engine's on-disk format, in both directions: it opens directories the C++
engine wrote, and the C++ engine opens directories it wrote.

```haskell
import Ramdb qualified

main :: IO ()
main = do
  Right db <- Ramdb.open "/var/lib/hogdb" (4 * 1024 * 1024 * 1024)
  Right () <- Ramdb.put db "key" 0 "value"
  Right lsn <- Ramdb.sync db -- durable from here
  print lsn
  Ramdb.close db
```

| Module | Contents |
| --- | --- |
| `Ramdb` | The public API. |
| `Ramdb.Database` | The store, the log writer, snapshots, cleanup. |
| `Ramdb.Reader` | Recovery, verification, truncation. |
| `Ramdb.Format` | The file format, documented in the module header. |
| `Ramdb.Posix`, `Ramdb.Crc32c` | File I/O and the checksum, over `cbits/`. |

## Tests

```bash
cabal test ramdb
```

The suite ports the behaviour-level cases of `hogd/ramdb/db_test.cc` and adds
model-based properties. `crosscheck/` holds the comparison against the C++
engine itself; see `crosscheck/README.md`.

## Differences from the C++ engine

- **Memory accounting.** The heap size is a budget for item bytes
  (`align8(24 + key + value)` each), not a mapped region. The C++ engine also
  spends its heap on loglets reserved for compaction, on write buffers, on
  fragmentation and on the recovery buffer, so a given heap size holds
  somewhat more here. The process's real footprint exceeds the budget by the
  garbage collector's per-item overhead.
- **Writer layout.** Records of one commit may appear in a different order
  than the C++ writer would produce (the order within a key is preserved,
  which is all recovery depends on), and snapshots never contain the
  duplicate copies the C++ snapshotter can emit for items overwritten while
  it runs.
- **Failing early.** If the first log file cannot be created, `open` fails;
  the C++ engine reports the failure at the first `sync`.
- **Empty and oversized keys.** `put` and `remove` refuse an empty key
  (`Internal`), and `remove` ignores a key too long to have been stored. The
  C++ engine writes records for these that its own recovery then rejects.
- **Big-item records.** A record of the reserved "big item" kind fails
  recovery with `Corruption`; the C++ reader stops the process. Neither
  engine writes such records.
- **Not ported.** Sync timing statistics, `set_active`, and metric
  registration (the counters behind them are exposed as functions instead).
