#!/bin/sh
set -eu
# bindgen writes unformatted bindings, and exits 0, when rustfmt is missing.
rustfmt --version > /dev/null
bindgen hogd/test_ffi/test_bindings.h \
--no-copy \
FFIDataBuffer \
> "$1"
