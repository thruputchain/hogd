#!/bin/bash
# Build ramdb_crosscheck against an existing hogd build tree.
#
# usage: build.sh HOGD_BUILD_DIR OUTPUT_BINARY
#
# The helper is compiled and linked with the exact commands the build tree
# uses for hogd/ramdb/db_crash_test, another small executable that links only
# the ramdb library, with the source and output paths swapped. Nothing in the
# build tree is written; the libraries db_crash_test links must already be
# built there (`ninja -C HOGD_BUILD_DIR db_crash_test`, or any target that
# depends on ramdb, such as hog-db).

set -euo pipefail

if [ $# -ne 2 ]; then
  echo "usage: $0 HOGD_BUILD_DIR OUTPUT_BINARY" >&2
  exit 2
fi

BUILD_DIR="$(cd "$1" && pwd -P)"
OUT="$(mkdir -p "$(dirname "$2")" && cd "$(dirname "$2")" && pwd -P)/$(basename "$2")"
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/ramdb_crosscheck.cc"

if [ ! -f "$BUILD_DIR/build.ninja" ]; then
  echo "$BUILD_DIR is not a Ninja build tree (configure hogd with scripts/build.sh)" >&2
  exit 1
fi

cd "$BUILD_DIR"

COMMANDS="$(ninja -t commands db_crash_test)"
OBJ_REL="hogd/ramdb/CMakeFiles/db_crash_test.dir/db_crash_test.cc.o"
COMPILE="$(grep -F -- "-o $OBJ_REL -c " <<<"$COMMANDS" | tail -n 1)"
LINK="$(grep -F -- "$OBJ_REL -o hogd/ramdb/db_crash_test" <<<"$COMMANDS" | tail -n 1)"
if [ -z "$COMPILE" ] || [ -z "$LINK" ]; then
  echo "could not find the db_crash_test compile and link commands in $BUILD_DIR" >&2
  exit 1
fi

OBJ="$OUT.o"

# Drop the compiler-cache launcher and the dependency-file flags, then swap
# in this source and object.
COMPILE="$(sed -E \
  -e 's#^.*ccache_launcher\.py [^ ]+ [^ ]+ [^ ]+ ##' \
  -e 's# -MD -MT [^ ]+ -MF [^ ]+##' \
  -e "s# -o $OBJ_REL -c .*\$# -o $OBJ -c $SRC#" <<<"$COMPILE")"
LINK="$(sed -E \
  -e "s#$OBJ_REL -o hogd/ramdb/db_crash_test#$OBJ -o $OUT#" <<<"$LINK")"

echo "compiling $SRC"
bash -c "$COMPILE"
echo "linking $OUT"
bash -c "$LINK"
rm -f "$OBJ"
