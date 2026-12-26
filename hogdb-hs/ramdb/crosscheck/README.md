# Cross-checking against the C++ ramdb

The Haskell `ramdb` package reads and writes the same files as the C++ engine
in `hogd/ramdb`. The files here check that claim against the real thing.

| File | Purpose |
| --- | --- |
| `ramdb_crosscheck.cc` | A small driver for the C++ engine. |
| `build.sh` | Builds the driver against an existing hogd build tree. |
| `run.sh` | Runs both engines over the same directories and compares them. |

The Haskell counterpart of the driver is the `ramdb-tool` executable
(`../app/Main.hs`). Both take the same commands and print the same output:

```
check DIR                                  verify DIR; print its LSN
dump DIR [LSN]                             open DIR (at LSN); print every item
truncate DIR LSN                           open DIR, deleting commits from LSN on
write DIR SEED COUNT ROUNDS SNAPSHOT_MODE  run a deterministic workload
```

`write` commits `ROUNDS` batches of `COUNT` puts and removes drawn from a
generator seeded with `SEED`, and takes no snapshot (mode 0), a full snapshot
halfway (1), or a full one halfway and an incremental one at the end (2). The
two drivers generate the same workload, so the same arguments must produce
the same database from either engine. Setting `RAMDB_TOOL_LOG_FILE_THRESHOLD`
(bytes) makes both start a new log file that often.

## Running

Build hogd first (any target that links `ramdb`, for example `hog-db`), then:

```bash
./build.sh ../../../build /tmp/ramdb_crosscheck
```

```bash
(cd ../.. && cabal build ramdb:exe:ramdb-tool)
```

```bash
./run.sh /tmp/ramdb_crosscheck "$(cd ../.. && cabal list-bin ramdb:exe:ramdb-tool)"
```

`build.sh` reuses the compile and link commands of `hogd/ramdb/db_crash_test`
from the build tree's Ninja files and writes nothing into the tree.

The package's test suite runs `run.sh` too when `RAMDB_CROSSCHECK_BIN` names
the driver, and reports the check as skipped otherwise:

```bash
(cd ../.. && RAMDB_CROSSCHECK_BIN=/tmp/ramdb_crosscheck cabal test ramdb)
```

## What is compared

Every scenario has one engine write a directory and then both engines read
it, each on its own copy because opening a database modifies its directory.
A scenario passes when both report the same LSN from `check`, print the same
items from `dump`, and leave the same files (names and sizes) behind.

- Each engine writes; both read. The two directories must also hold the same
  items and have the same file sizes.
- Restoring to an earlier LSN, inside and at the end of a snapshot's range.
- The engines taking turns appending to one directory.
- Truncating to an LSN, and reopening each engine's result with the other.
- Crash tails on the last log file: zero-filled, and cut short at several
  offsets around the final commit record.
- Damage that must be refused: a flipped byte mid-log, garbage after the
  last commit.
- Many small log files with snapshots, where background cleanup deletes the
  logs a snapshot covers. Cleanup runs on its own schedule in each engine, so
  these scenarios compare contents but not the files left behind.
