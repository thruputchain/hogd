#!/bin/bash
# Fails when a file this repository tracks contains a string listed in
# scripts/banned-words.txt, and prints where.

set -euo pipefail
SCRIPT_DIR=$(dirname "$(readlink -f "$0")")
cd "${SCRIPT_DIR}/.."

status=0
git grep -n -I -i -F -f <(grep -v -e '^#' -e '^$' scripts/banned-words.txt) \
  -- . ':!scripts/banned-words.txt' || status=$?
if [ "${status}" -eq 0 ]; then
  echo "Banned text above; see scripts/banned-words.txt." >&2
  exit 1
fi
# git grep exits 1 when nothing matches, and above 1 on an error.
[ "${status}" -eq 1 ] || exit "${status}"
