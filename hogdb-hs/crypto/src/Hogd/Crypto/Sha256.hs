-- | SHA-256, as @hogd/crypto/crypto.h@ exposes it: a one-shot 'sha256' and
-- an incremental hasher.
--
-- The C++ calls OpenSSL; this module calls the @cryptohash-sha256@ package,
-- a self-contained C implementation with no dependencies beyond @base@ and
-- @bytestring@ (cabal-install itself depends on it).  It already switches
-- between unsafe and safe foreign calls by input size, so hashing a large
-- buffer does not hold up the runtime.
module Hogd.Crypto.Sha256
  ( sha256
  , sha256Chunks
  , sha256DigestSize
    -- * Incremental hashing
  , Sha256Ctx
  , sha256Init
  , sha256Update
  , sha256Finalize
  ) where

import Crypto.Hash.SHA256 qualified as H
import Data.ByteString (ByteString)

-- | The digest length in bytes.
sha256DigestSize :: Int
sha256DigestSize = 32

-- | The 32-byte SHA-256 digest of a buffer.
sha256 :: ByteString -> ByteString
sha256 = H.hash

-- | The digest of the concatenation of the chunks, without building it.
sha256Chunks :: [ByteString] -> ByteString
sha256Chunks = H.finalize . H.updates H.init

-- | A hash in progress.  It is an immutable value, so a prefix can be hashed
-- once and extended in several ways, which is what copying a C++
-- @SHA256Hasher@ does.
newtype Sha256Ctx = Sha256Ctx H.Ctx

-- | The state before any input.
sha256Init :: Sha256Ctx
sha256Init = Sha256Ctx H.init

-- | Feed more input.  Empty input leaves the state unchanged.
sha256Update :: Sha256Ctx -> ByteString -> Sha256Ctx
sha256Update (Sha256Ctx ctx) bytes = Sha256Ctx (H.update ctx bytes)

-- | The digest of everything fed so far.
sha256Finalize :: Sha256Ctx -> ByteString
sha256Finalize (Sha256Ctx ctx) = H.finalize ctx
