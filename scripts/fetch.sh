#!/bin/bash

if [[ "${HOGD_CI_OFFLINE:-0}" == 1 ]]; then
  # Cargo build reports missing staged dependencies without attempting a fetch.
  command -v thruput >/dev/null && command -v thruput-xdr-codegen >/dev/null &&
    command -v cbindgen >/dev/null
  exit $?
fi

SCRIPT_DIR="$(dirname "$(realpath "${BASH_SOURCE[0]}")")"
ROOT_DIR="$(realpath "${SCRIPT_DIR}/..")"

cd "${ROOT_DIR}/built_contracts" && cargo fetch --locked -Zbuild-std
cd "${ROOT_DIR}/built_contracts" && cargo fetch --locked -Zbuild-std --target riscv32im-unknown-none-elf
cd "${ROOT_DIR}/hogd/rust" && cargo fetch --locked

set -ex

# The release tools depend on crates with rust-version 1.96, which is newer than
# the default toolchain on some CI images -- install with a pinned toolchain.
TOOL_RUST=1.96.0
rustup toolchain install "${TOOL_RUST}" --profile minimal --no-self-update

# The CLI and low-level lowerer share one release pin with the fixture builder.
# --force: ~/.cargo may hold `thruput` from the old `thruput-cli` package,
# which cargo will not overwrite otherwise. Skip the install when the CLI is
# already current, so --force does not rebuild it on every run.
THRUPUT_CLI_VERSION="$(cat "${SCRIPT_DIR}/thruput-tools-version")"
THRUPUT_BIN="${CARGO_HOME:-$HOME/.cargo}/bin/thruput"
if [ "$("$THRUPUT_BIN" --version 2>/dev/null | awk '{print $2}')" != "${THRUPUT_CLI_VERSION}" ]; then
  echo "Installing the thruput CLI..."
  cargo "+${TOOL_RUST}" install --locked --force "thruput@${THRUPUT_CLI_VERSION}"
fi

# Hand-written VM fixtures use the low-level, spec-less artifact writer.
RV32_LOWER_BIN="${CARGO_HOME:-$HOME/.cargo}/bin/rv32-lower"
if [ "$("$RV32_LOWER_BIN" --version 2>/dev/null | awk '{print $2}')" != "${THRUPUT_CLI_VERSION}" ]; then
  echo "Installing the RV32 lowerer..."
  cargo "+${TOOL_RUST}" install --locked --force "thruput-rv32-lower@${THRUPUT_CLI_VERSION}"
fi

# The XDR-to-Rust compiler generates the Rust side of the roundtrip contracts
# from their .x file (built_contracts/gen_xdr_rs.sh). Keep its version at
# built_contracts' thruput-xdrs: the generated code is written against the
# xdrs API of the same release. The crate also has a formatter, thruput-xdr-fmt,
# which nothing here uses.
XDR_CODEGEN_VERSION="$(cat "${SCRIPT_DIR}/xdr-codegen-version")"
XDR_CODEGEN_BIN="${CARGO_INSTALL_ROOT:-${CARGO_HOME:-$HOME/.cargo}}/bin/thruput-xdr-codegen"
if [ "$("$XDR_CODEGEN_BIN" --version 2>/dev/null | awk '{print $2}')" != "${XDR_CODEGEN_VERSION}" ]; then
  echo "Installing thruput-xdr-codegen..."
  cargo "+${TOOL_RUST}" install --locked --force \
    "thruput-xdr-codegen@${XDR_CODEGEN_VERSION}" --bin thruput-xdr-codegen
fi
