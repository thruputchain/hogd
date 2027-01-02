#!/bin/sh
# Usage: build.sh <output.rv32a>
# Needs lake, clang, ld.lld and rv32-lower (see README.md).
set -eu

OUT="$(realpath "$1")"
cd "$(dirname "$0")"

# Proofs are part of the default targets, so a broken one fails the build.
lake build

BUILD=.lake/build/rv32
mkdir -p "${BUILD}"

# shellcheck disable=SC2046 # one word per source file
clang --target=riscv32-unknown-elf -march=rv32im -mabi=ilp32 -Os -DNDEBUG \
	-ffreestanding -fno-builtin -nostdlib -ffunction-sections -fdata-sections \
	-Wall -Werror -Wno-unused-command-line-argument \
	-Iruntime -isystem "$(lean --print-prefix)/include" \
	-fuse-ld=lld -Wl,-Truntime/contract.ld,--no-check-sections,--gc-sections \
	-o "${BUILD}/token.elf" runtime/runtime.c \
	$(for module in Thruput/Host Thruput/Cxs Thruput/Guest Token/Contract Token/Entry; do
		echo ".lake/build/ir/${module}.c"
	done)

rv32-lower --elf "${BUILD}/token.elf" --out "${OUT}"
