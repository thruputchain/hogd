#!/bin/bash
# Check the Haskell ramdb against the C++ ramdb on the same database
# directories.
#
# usage: run.sh CXX_HELPER HASKELL_TOOL [WORK_DIR]
#
# CXX_HELPER is the binary built by build.sh; HASKELL_TOOL is `ramdb-tool`
# (`cabal list-bin ramdb:exe:ramdb-tool`). Each scenario has one engine write
# a directory and both engines read it, and passes only if they report the
# same LSN and the same items. Opening a database modifies its directory, so
# every open runs on its own copy.

set -uo pipefail

if [ $# -lt 2 ]; then
  echo "usage: $0 CXX_HELPER HASKELL_TOOL [WORK_DIR]" >&2
  exit 2
fi

CXX="$1"
HS="$2"
if [ $# -ge 3 ]; then
  WORK="$3"
  mkdir -p "$WORK"
else
  WORK="$(mktemp -d)"
  trap 'rm -rf "$WORK"' EXIT
fi

FAILURES=0
PASSES=0

pass() {
  PASSES=$((PASSES + 1))
  echo "PASS  $1"
}

fail() {
  FAILURES=$((FAILURES + 1))
  echo "FAIL  $1"
}

cxx() { "$CXX" "$@" 2>/dev/null; }
hs() { "$HS" "$@" 2>/dev/null; }

# copy_of DIR: make a private copy of DIR and leave its path in $COPY.
COPIES=0
copy_of() {
  COPIES=$((COPIES + 1))
  COPY="$WORK/copy.$COPIES"
  rm -rf "$COPY"
  cp -r "$1" "$COPY"
}

# The names and sizes of the files in a directory.
listing() {
  (cd "$1" && find . -type f -printf '%f %s\n' | sort)
}

# same_view NAME DIR [DUMP_ARG...]: both engines check and dump DIR alike, and
# leave the same files behind. Set COMPARE_FILES=0 where the files left behind
# depend on when background cleanup happens to run.
COMPARE_FILES=1
same_view() {
  local name="$1" dir="$2"
  shift 2
  local ok=1
  local c h

  copy_of "$dir"
  c="$(cxx check "$COPY")"
  h="$(hs check "$COPY")"
  if [ -z "$c" ] || [ "$c" != "$h" ]; then
    echo "      check: C++ says '$c', Haskell says '$h'"
    ok=0
  fi
  rm -rf "$COPY"

  copy_of "$dir"
  local cxx_copy="$COPY"
  c="$(cxx dump "$cxx_copy" "$@")"
  copy_of "$dir"
  local hs_copy="$COPY"
  h="$(hs dump "$hs_copy" "$@")"
  if [ -z "$c" ] || [ "$c" != "$h" ]; then
    echo "      dump: outputs differ (C++ $(head -n 2 <<<"$c" | tr '\n' ' '), Haskell $(head -n 2 <<<"$h" | tr '\n' ' '))"
    ok=0
  fi
  if [ "$COMPARE_FILES" = 1 ] && [ "$(listing "$cxx_copy")" != "$(listing "$hs_copy")" ]; then
    echo "      files after open differ:"
    diff <(listing "$cxx_copy") <(listing "$hs_copy") | sed 's/^/        /'
    ok=0
  fi
  LAST_DUMP="$c"
  rm -rf "$cxx_copy" "$hs_copy"

  if [ "$ok" = 1 ]; then pass "$name"; else fail "$name"; fi
}

# The log file with the highest starting LSN.
last_log() {
  local n
  n="$(cd "$1" && ls ./*.log | sed 's#^\./##; s#\.log$##' | sort -n | tail -n 1)"
  echo "$n.log"
}

for mode in 0 1 2; do
  # Each engine runs the same workload; both must read either directory the
  # same way, and the two directories must hold the same items.
  A="$WORK/cxx-written-$mode"
  B="$WORK/hs-written-$mode"
  rm -rf "$A" "$B"
  cxx write "$A" 11 1500 6 "$mode" >/dev/null || fail "C++ write (snapshot mode $mode)"
  hs write "$B" 11 1500 6 "$mode" >/dev/null || fail "Haskell write (snapshot mode $mode)"

  same_view "C++ writes, both read (snapshot mode $mode)" "$A"
  from_cxx="$LAST_DUMP"
  same_view "Haskell writes, both read (snapshot mode $mode)" "$B"
  from_hs="$LAST_DUMP"
  if [ -n "$from_cxx" ] && [ "$from_cxx" = "$from_hs" ]; then
    pass "same workload gives the same database (snapshot mode $mode)"
  else
    fail "same workload gives the same database (snapshot mode $mode)"
  fi
  if [ "$(listing "$A")" = "$(listing "$B")" ]; then
    pass "same workload gives the same file sizes (snapshot mode $mode)"
  else
    fail "same workload gives the same file sizes (snapshot mode $mode)"
  fi

  # Point-in-time recovery, inside and at the end of the snapshot's range.
  for lsn in 1 3 4 6; do
    same_view "restore to LSN $lsn of a C++ directory (snapshot mode $mode)" "$A" "$lsn"
    same_view "restore to LSN $lsn of a Haskell directory (snapshot mode $mode)" "$B" "$lsn"
  done
done

# The engines take turns appending to one directory.
A="$WORK/alternating-a"
B="$WORK/alternating-b"
rm -rf "$A" "$B"
cxx write "$A" 21 800 3 0 >/dev/null && hs write "$A" 22 800 3 1 >/dev/null &&
  cxx write "$A" 23 800 3 0 >/dev/null && hs write "$A" 24 800 2 0 >/dev/null ||
  fail "alternating writers, C++ first"
hs write "$B" 21 800 3 0 >/dev/null && cxx write "$B" 22 800 3 1 >/dev/null &&
  hs write "$B" 23 800 3 0 >/dev/null && cxx write "$B" 24 800 2 0 >/dev/null ||
  fail "alternating writers, Haskell first"
same_view "alternating writers, C++ first" "$A"
from_a="$LAST_DUMP"
same_view "alternating writers, Haskell first" "$B"
if [ -n "$from_a" ] && [ "$from_a" = "$LAST_DUMP" ]; then
  pass "alternating writers agree whichever goes first"
else
  fail "alternating writers agree whichever goes first"
fi

# Truncation: each engine cuts a copy back to an LSN; the results must match
# in content and in the files left on disk.
for src in "$WORK/cxx-written-2" "$WORK/hs-written-2" "$WORK/alternating-a"; do
  for lsn in 2 4 5; do
    name="truncate $(basename "$src") to LSN $lsn"
    copy_of "$src"
    cxx_copy="$COPY"
    c="$(cxx truncate "$cxx_copy" "$lsn")"
    copy_of "$src"
    hs_copy="$COPY"
    h="$(hs truncate "$hs_copy" "$lsn")"
    if [ -n "$c" ] && [ "$c" = "$h" ] && [ "$(listing "$cxx_copy")" = "$(listing "$hs_copy")" ]; then
      pass "$name"
    else
      fail "$name"
      diff <(listing "$cxx_copy") <(listing "$hs_copy") | sed 's/^/        /'
    fi
    # Each engine must then recover the other's truncated directory.
    same_view "$name, C++ result reopened" "$cxx_copy"
    same_view "$name, Haskell result reopened" "$hs_copy"
    rm -rf "$cxx_copy" "$hs_copy"
  done
done

# Crash tails on the last log file.
for src in "$WORK/cxx-written-0" "$WORK/hs-written-0"; do
  base="$(basename "$src")"
  log="$(last_log "$src")"
  size="$(stat -c %s "$src/$log")"

  T="$WORK/torn-zeros-$base"
  rm -rf "$T" && cp -r "$src" "$T"
  head -c 100 /dev/zero >>"$T/$log"
  same_view "zero-filled tail on $base" "$T"

  for cut in 1 5 27 28 29 100 5000; do
    T="$WORK/torn-cut-$cut-$base"
    rm -rf "$T" && cp -r "$src" "$T"
    truncate -s $((size - cut)) "$T/$log"
    same_view "last log of $base cut short by $cut bytes" "$T"
  done

  # A flipped bit in the middle of the log: both must refuse.
  T="$WORK/corrupt-$base"
  rm -rf "$T" && cp -r "$src" "$T"
  printf '\xff' | dd of="$T/$log" bs=1 seek=$((size / 2)) conv=notrunc 2>/dev/null
  c="$(cxx check "$T")"
  h="$(hs check "$T")"
  if [ "$c" = "error Corruption" ] && [ "$h" = "error Corruption" ]; then
    pass "corrupted log of $base is rejected by both"
  else
    fail "corrupted log of $base is rejected by both (C++ '$c', Haskell '$h')"
  fi

  # Garbage after the last commit: both must refuse.
  T="$WORK/garbage-$base"
  rm -rf "$T" && cp -r "$src" "$T"
  head -c 24 /dev/zero | tr '\0' '\377' >>"$T/$log"
  c="$(cxx check "$T")"
  h="$(hs check "$T")"
  if [ "$c" = "error Corruption" ] && [ "$h" = "error Corruption" ]; then
    pass "garbage tail on $base is rejected by both"
  else
    fail "garbage tail on $base is rejected by both (C++ '$c', Haskell '$h')"
  fi
done

# Small log files: every commit starts a new one, snapshots make the older
# ones redundant, and cleanup deletes them in the background.
export RAMDB_TOOL_LOG_FILE_THRESHOLD=100000
COMPARE_FILES=0
for mode in 0 1 2; do
  A="$WORK/many-logs-cxx-$mode"
  B="$WORK/many-logs-hs-$mode"
  rm -rf "$A" "$B"
  cxx write "$A" 31 1000 8 "$mode" >/dev/null || fail "C++ write, many log files (snapshot mode $mode)"
  hs write "$B" 31 1000 8 "$mode" >/dev/null || fail "Haskell write, many log files (snapshot mode $mode)"
  # Cleanup may already have deleted the early ones; the name of the newest
  # shows that the log moved on from its first file.
  if [ "$(last_log "$A")" = 0.log ] || [ "$(last_log "$B")" = 0.log ]; then
    fail "many log files were written (snapshot mode $mode)"
  fi
  same_view "many log files, C++ writes (snapshot mode $mode)" "$A"
  from_cxx="$LAST_DUMP"
  same_view "many log files, Haskell writes (snapshot mode $mode)" "$B"
  if [ -n "$from_cxx" ] && [ "$from_cxx" = "$LAST_DUMP" ]; then
    pass "many log files, same database (snapshot mode $mode)"
  else
    fail "many log files, same database (snapshot mode $mode)"
  fi
  same_view "many log files, restore to LSN 5 of a C++ directory (snapshot mode $mode)" "$A" 5
  same_view "many log files, restore to LSN 5 of a Haskell directory (snapshot mode $mode)" "$B" 5
  cxx write "$B" 32 1000 3 1 >/dev/null && hs write "$A" 32 1000 3 1 >/dev/null ||
    fail "many log files, appending to the other engine's directory (snapshot mode $mode)"
  same_view "many log files, Haskell appends to a C++ directory (snapshot mode $mode)" "$A"
  from_a="$LAST_DUMP"
  same_view "many log files, C++ appends to a Haskell directory (snapshot mode $mode)" "$B"
  if [ -n "$from_a" ] && [ "$from_a" = "$LAST_DUMP" ]; then
    pass "many log files, appended databases agree (snapshot mode $mode)"
  else
    fail "many log files, appended databases agree (snapshot mode $mode)"
  fi
done
unset RAMDB_TOOL_LOG_FILE_THRESHOLD
COMPARE_FILES=1

echo
echo "$PASSES passed, $FAILURES failed"
[ "$FAILURES" = 0 ]
