#!/bin/sh
# Generate Rust from an XDR file with thruput-xdr-codegen
# Usage: gen_xdr_rs.sh <output.rs> <input.x>
#
# scripts/fetch.sh installs thruput-xdr-codegen from crates.io, at the version
# in scripts/xdr-codegen-version.

set -eu

SCRIPT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"

if [ "$#" -ne 2 ]; then
    echo "Usage: gen_xdr_rs.sh <output.rs> <input.x>" >&2
    exit 1
fi

# Version gate
XDR_CODEGEN_VERSION="$(cat "${SCRIPT_DIR}/../scripts/xdr-codegen-version")"
EXPECTED_VERSION="thruput-xdr-codegen ${XDR_CODEGEN_VERSION}"
ACTUAL_VERSION="$(thruput-xdr-codegen --version 2>/dev/null || true)"
ACTUAL_RELEASE_VERSION="${ACTUAL_VERSION%% (*}"
if [ "${ACTUAL_RELEASE_VERSION}" != "${EXPECTED_VERSION}" ]; then
    echo "error: expected '${EXPECTED_VERSION}', got '${ACTUAL_VERSION:-not installed}'. Run scripts/fetch.sh" >&2
    exit 1
fi

exec thruput-xdr-codegen --rust-no-feature serde --rust-no-feature schema \
    --rust-feature xdrs --rust-no-feature spec -o "$1" "$2"
