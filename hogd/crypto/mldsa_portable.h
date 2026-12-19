// mldsa_portable.h - ML-DSA-65 verification with mldsa-native's portable code
//
// For tests only. On an x86_64 build whose target CPU has AVX2, mldsa65_verify
// (mldsa.h) uses mldsa-native's AVX2 backends; mldsa65_verify_portable always
// runs the portable C code, which validators on other builds run. Tests check
// that the two agree.

#pragma once

#include "hogd/crypto/mldsa.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

// mldsa65_verify_portable is mldsa65_verify, computed with the portable code.
[[nodiscard]] bool mldsa65_verify_portable(const MlDsa65PublicKey &public_key,
                                           const MlDsa65Signature &sig,
                                           x23::BufView msg,
                                           x23::BufView ctx = {});

} // namespace hogd
