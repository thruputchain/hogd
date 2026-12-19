#include "hogd/crypto/mldsa_portable.h"

#include "hogd/crypto/mldsa.h"
#include "mldsa_native.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

bool
mldsa65_verify_portable(const MlDsa65PublicKey &public_key,
                        const MlDsa65Signature &sig, x23::BufView msg,
                        x23::BufView ctx)
{
  // As in mldsa65_verify (mldsa.cc).
  if (ctx.size() > kMlDsaMaxContextBytes) {
    return false;
  }
  // Named by mldsa_native_verify_portable's MLD_CONFIG_NAMESPACE_PREFIX (see
  // CMakeLists.txt).
  return hogd_mldsa65_portable_verify(sig.data(), msg.data(), msg.size(),
                                      ctx.data(), ctx.size(),
                                      public_key.data()) == 0;
}

} // namespace hogd
