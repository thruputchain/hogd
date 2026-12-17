#!/bin/bash
#
# Compiles OpenSSL with PointerTagSanitizer (PTSan) for hogd builds against
# the instrumented glibc; see docs/ptsan.md. The system's libcrypto cannot be
# linked into such a build.
#
#   scripts/ptsan/build-openssl.sh ~/src/openssl-3.0.13
#
# The argument is an unpacked OpenSSL 3 release. The libraries and headers go
# to HOGD_PTSAN_OPENSSL (scripts/ptsan/env.sh), which is what the hogd build
# takes as OPENSSL_ROOT_DIR. The source tree is left untouched.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/env.sh"

if (($# != 1)) || [ ! -f "$1/Configure" ]; then
  sed -n '3,11p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit 1
fi
OPENSSL_SRC="$(cd "$1" && pwd)"

TOOLCHAIN_BIN="${HOGD_PTSAN_TOOLCHAIN}/bin"
CONFIG="ptsan-glibc-${HOGD_PTSAN_GLIBC_MODE}-c.cfg"
if [ ! -f "${TOOLCHAIN_BIN}/${CONFIG}" ]; then
  echo "No ${CONFIG} in ${TOOLCHAIN_BIN}." >&2
  echo "Build the instrumented glibc first: set HOGD_PTSAN_GLIBC_SRC and run" >&2
  echo "scripts/ptsan/build-toolchain.sh." >&2
  exit 1
fi

BUILD_DIR="${HOGD_PTSAN_OPENSSL}.build"
mkdir -p "${BUILD_DIR}"
cd "${BUILD_DIR}"

# no-asm: PTSan cannot instrument assembly, which would receive its pointers.
# The other switches leave out what hogd does not use and what needs dlopen(),
# which PTSan's glibc does not support.
CC="${TOOLCHAIN_BIN}/clang --config=${CONFIG}" \
  AR="${TOOLCHAIN_BIN}/llvm-ar" RANLIB="${TOOLCHAIN_BIN}/llvm-ranlib" \
  perl "${OPENSSL_SRC}/Configure" linux-x86_64 \
  no-asm no-shared no-tests no-dso no-engine no-module no-autoload-config \
  --prefix="${HOGD_PTSAN_OPENSSL}" --libdir=lib -O2

make -j"$(nproc)" build_libs
make install_dev

echo "OpenSSL for ${CONFIG}: ${HOGD_PTSAN_OPENSSL}"
