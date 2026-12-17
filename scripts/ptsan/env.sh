#!/bin/bash
#
# Locations shared by the scripts in this directory. Each can be set in the
# environment; the toolchain scripts also take them as options.

# Aarno Labs' LLVM fork and the release hogd is built against.
: "${HOGD_PTSAN_REPO:=https://github.com/Aarno-Labs/PointerTagSanitizer}"
: "${HOGD_PTSAN_REF:=0.5.1}"

# Outside the hogd tree by default: the checkout is 3 GB and the build larger,
# and neither changes with the hogd commit.
: "${HOGD_PTSAN_HOME:=${HOME}/.cache/hogd-ptsan}"
: "${HOGD_PTSAN_SRC:=${HOGD_PTSAN_HOME}/PointerTagSanitizer}"
: "${HOGD_PTSAN_TOOLCHAIN:=${HOGD_PTSAN_HOME}/toolchain}"

# Only for builds against the instrumented glibc; see docs/ptsan.md.
#
# A glibc 2.43 source tree. With it, build-toolchain.sh also compiles glibc
# with PTSan, in the mode named here. The mode is also part of the
# configuration's name, ptsan-glibc-<mode>.cfg. "nonstrict" accepts pointers
# without an object ID, which the Rust crypto crate passes to libc. The
# 32-bit ID mode is id32-nonstrict-shared.
: "${HOGD_PTSAN_GLIBC_SRC:=}"
: "${HOGD_PTSAN_GLIBC_MODE:=nonstrict-shared}"
# Where build-openssl.sh installs the OpenSSL it compiles for that mode.
: "${HOGD_PTSAN_OPENSSL:=${HOGD_PTSAN_HOME}/openssl-${HOGD_PTSAN_GLIBC_MODE}}"
