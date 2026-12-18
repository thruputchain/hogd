#!/usr/bin/env bash
# rustfmt runs here, not inside bindgen: bindgen writes unformatted bindings,
# and exits 0, when rustfmt fails. Edition 2021 is what bindgen passes it.
set -euo pipefail
bindgen hogd/test_ffi/test_bindings.h \
--no-copy \
FFIDataBuffer \
--formatter none \
| rustfmt --edition 2021 > "$1"
