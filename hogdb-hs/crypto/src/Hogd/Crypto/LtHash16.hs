-- | LtHash16, the homomorphic multiset hash behind hogdb's state hash
-- (@hogd/crypto/lthash16.h@).
--
-- A state is 1024 lanes of 16 bits, 2048 bytes with each lane little-endian.
-- An element is hashed with BLAKE3 in extendable-output mode to 2048 bytes,
-- read as 1024 little-endian lanes, and added to the state lane by lane
-- modulo 2^16; removing subtracts.  So the hash of a multiset does not
-- depend on the order its elements were added in, and
--
-- > H(A ∪ B) = H(A) + H(B)        H(A ∖ B) = H(A) − H(B)
--
-- Database rows are hashed as items: the element is
--
-- > le64(length key) || key || type || value
--
-- where the leading key length, a fixed-width little-endian 64-bit integer,
-- makes the key\/value boundary part of what is hashed.  'addItem' hashes
-- that encoding piecewise; it equals 'add' of the concatenation.
--
-- There are two interfaces.  'LtHash16' is an immutable value for small
-- uses; each operation copies the 2 KiB state.  'MLtHash16' is a mutable
-- accumulator for hashing many elements: give each thread its own, then
-- 'mergeM' or 'freeze' and 'combine' the results.  Both run the hash and the
-- lane arithmetic in one C call per element.
--
-- Intended to be imported qualified:
--
-- > import Hogd.Crypto.LtHash16 (LtHash16, MLtHash16)
-- > import Hogd.Crypto.LtHash16 qualified as LtHash16
module Hogd.Crypto.LtHash16
  ( -- * Sizes
    numComponents
  , stateBytes
    -- * Immutable states
  , LtHash16
  , empty
  , add
  , remove
  , addItem
  , removeItem
  , combine
  , difference
  , toBytes
  , fromBytes
    -- * Mutable accumulators
  , MLtHash16
  , newM
  , resetM
  , addM
  , removeM
  , addItemM
  , removeItemM
  , combineM
  , differenceM
  , mergeM
  , freeze
  , thaw
  ) where

import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Internal qualified as BI
import Data.ByteString.Unsafe qualified as BU
import Data.Word (Word8)
import Foreign.C.Types (CInt (..), CSize (..))
import Foreign.ForeignPtr (ForeignPtr, mallocForeignPtrBytes, withForeignPtr)
import Foreign.Marshal.Utils (copyBytes, fillBytes)
import Foreign.Ptr (Ptr, castPtr)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Crypto.Blake3 (unsafeCallLimit)

-- | The number of 16-bit lanes in a state.
numComponents :: Int
numComponents = 1024

-- | The size of a state in bytes.
stateBytes :: Int
stateBytes = 2 * numComponents

foreign import ccall unsafe "hogd_crypto.h hogd_lthash16_apply"
  c_apply_unsafe :: Ptr Word8 -> Ptr Word8 -> CSize -> CInt -> IO ()

foreign import ccall safe "hogd_crypto.h hogd_lthash16_apply"
  c_apply_safe :: Ptr Word8 -> Ptr Word8 -> CSize -> CInt -> IO ()

foreign import ccall unsafe "hogd_crypto.h hogd_lthash16_apply_item"
  c_apply_item_unsafe
    :: Ptr Word8 -> Ptr Word8 -> CSize -> Word8 -> Ptr Word8 -> CSize -> CInt -> IO ()

foreign import ccall safe "hogd_crypto.h hogd_lthash16_apply_item"
  c_apply_item_safe
    :: Ptr Word8 -> Ptr Word8 -> CSize -> Word8 -> Ptr Word8 -> CSize -> CInt -> IO ()

foreign import ccall unsafe "hogd_crypto.h hogd_lthash16_combine"
  c_combine :: Ptr Word8 -> Ptr Word8 -> CInt -> IO ()

-- Whether to add or subtract an element's lanes; the C side's @negate@.
plus, minus :: CInt
plus = 0
minus = 1

-- | @state ±= expand(element)@ in place.  Short elements go through an
-- unsafe foreign call, long ones through a safe one (see 'unsafeCallLimit').
applyElement :: CInt -> Ptr Word8 -> ByteString -> IO ()
applyElement sign state element =
  BU.unsafeUseAsCStringLen element $ \(p, len) ->
    let apply = if len <= unsafeCallLimit then c_apply_unsafe else c_apply_safe
     in apply state (castPtr p) (fromIntegral len) sign

-- | 'applyElement' for the item encoding of @(key, type, value)@.
applyItem :: CInt -> Ptr Word8 -> ByteString -> Word8 -> ByteString -> IO ()
applyItem sign state key ty value =
  BU.unsafeUseAsCStringLen key $ \(kp, klen) ->
    BU.unsafeUseAsCStringLen value $ \(vp, vlen) ->
      let apply =
            if klen + vlen <= unsafeCallLimit
              then c_apply_item_unsafe
              else c_apply_item_safe
       in apply state (castPtr kp) (fromIntegral klen) ty (castPtr vp) (fromIntegral vlen) sign

--------------------------------------------------------------------------------
-- Immutable states

-- | An LtHash16 state.  Two states are equal exactly when their 2048 bytes
-- are.
newtype LtHash16 = LtHash16 ByteString
  deriving (Eq, Ord)

-- | Shows the head and tail of the state; enough to tell states apart in a
-- test failure without printing 4096 hex digits.
instance Show LtHash16 where
  showsPrec d (LtHash16 bytes) =
    showParen (d > 10) $
      showString "LtHash16 "
        . showString (encodeHex (BS.take 8 bytes))
        . showString ".."
        . showString (encodeHex (BS.drop (stateBytes - 8) bytes))

-- | '<>' is 'combine' and 'mempty' is 'empty': the hash of a union of
-- multisets.
instance Semigroup LtHash16 where
  (<>) = combine

instance Monoid LtHash16 where
  mempty = empty

-- | The state of the empty multiset: all lanes zero.
empty :: LtHash16
empty = LtHash16 (BS.replicate stateBytes 0)

-- | A copy of a state with an action applied to it.
modify :: LtHash16 -> (Ptr Word8 -> IO ()) -> LtHash16
modify (LtHash16 old) action =
  LtHash16 $
    BI.unsafeCreate stateBytes $ \new -> do
      BU.unsafeUseAsCString old $ \p -> copyBytes new (castPtr p) stateBytes
      action new

-- | Add one occurrence of an element, hashed as the given bytes.
add :: ByteString -> LtHash16 -> LtHash16
add element st = modify st $ \p -> applyElement plus p element

-- | Remove one occurrence of an element.  Removing an element that was never
-- added is not detected: the lanes simply wrap.
remove :: ByteString -> LtHash16 -> LtHash16
remove element st = modify st $ \p -> applyElement minus p element

-- | Add the item @(key, type, value)@, hashed as
-- @le64(length key) || key || type || value@.
addItem :: ByteString -> Word8 -> ByteString -> LtHash16 -> LtHash16
addItem key ty value st = modify st $ \p -> applyItem plus p key ty value

-- | Remove the item @(key, type, value)@.
removeItem :: ByteString -> Word8 -> ByteString -> LtHash16 -> LtHash16
removeItem key ty value st = modify st $ \p -> applyItem minus p key ty value

-- | The lane-wise sum: the hash of the union of the two multisets.
combine :: LtHash16 -> LtHash16 -> LtHash16
combine a (LtHash16 b) =
  modify a $ \p -> BU.unsafeUseAsCString b $ \q -> c_combine p (castPtr q) plus

-- | The lane-wise difference @a − b@: the hash of the first multiset with
-- the second taken out.
difference :: LtHash16 -> LtHash16 -> LtHash16
difference a (LtHash16 b) =
  modify a $ \p -> BU.unsafeUseAsCString b $ \q -> c_combine p (castPtr q) minus

-- | The 2048 bytes of the state, each lane little-endian.  This is the
-- @StorageLongHash@ of a database whose state items hash to this state.
toBytes :: LtHash16 -> ByteString
toBytes (LtHash16 bytes) = bytes

-- | The state with the given bytes, or 'Nothing' unless there are exactly
-- 2048 of them.  Every 2048-byte string is a valid state.
fromBytes :: ByteString -> Maybe LtHash16
fromBytes bytes
  | BS.length bytes == stateBytes = Just (LtHash16 (BS.copy bytes))
  | otherwise = Nothing

--------------------------------------------------------------------------------
-- Mutable accumulators

-- | A state that is updated in place.  It is not synchronised: use it from
-- one thread at a time.  To hash in parallel, give each thread its own
-- accumulator and merge them afterwards; the result does not depend on how
-- the elements were split.
newtype MLtHash16 = MLtHash16 (ForeignPtr Word8)

-- | A new accumulator holding the empty state.
newM :: IO MLtHash16
newM = do
  fp <- mallocForeignPtrBytes stateBytes
  withForeignPtr fp $ \p -> fillBytes p 0 stateBytes
  pure (MLtHash16 fp)

-- | Set the accumulator back to the empty state.
resetM :: MLtHash16 -> IO ()
resetM (MLtHash16 fp) = withForeignPtr fp $ \p -> fillBytes p 0 stateBytes

-- | Add one occurrence of an element.
addM :: MLtHash16 -> ByteString -> IO ()
addM (MLtHash16 fp) element = withForeignPtr fp $ \p -> applyElement plus p element

-- | Remove one occurrence of an element.
removeM :: MLtHash16 -> ByteString -> IO ()
removeM (MLtHash16 fp) element = withForeignPtr fp $ \p -> applyElement minus p element

-- | Add the item @(key, type, value)@; see 'addItem'.
addItemM :: MLtHash16 -> ByteString -> Word8 -> ByteString -> IO ()
addItemM (MLtHash16 fp) key ty value =
  withForeignPtr fp $ \p -> applyItem plus p key ty value

-- | Remove the item @(key, type, value)@.
removeItemM :: MLtHash16 -> ByteString -> Word8 -> ByteString -> IO ()
removeItemM (MLtHash16 fp) key ty value =
  withForeignPtr fp $ \p -> applyItem minus p key ty value

-- | @combineM acc s@ adds the state @s@ into the accumulator.
combineM :: MLtHash16 -> LtHash16 -> IO ()
combineM (MLtHash16 fp) (LtHash16 s) =
  withForeignPtr fp $ \p -> BU.unsafeUseAsCString s $ \q -> c_combine p (castPtr q) plus

-- | @differenceM acc s@ subtracts the state @s@ from the accumulator.
differenceM :: MLtHash16 -> LtHash16 -> IO ()
differenceM (MLtHash16 fp) (LtHash16 s) =
  withForeignPtr fp $ \p -> BU.unsafeUseAsCString s $ \q -> c_combine p (castPtr q) minus

-- | @mergeM dst src@ adds the state of @src@ into @dst@ and leaves @src@
-- unchanged.  Nothing else may be updating either accumulator meanwhile.
mergeM :: MLtHash16 -> MLtHash16 -> IO ()
mergeM (MLtHash16 dst) (MLtHash16 src) =
  withForeignPtr dst $ \p -> withForeignPtr src $ \q -> c_combine p q plus

-- | A snapshot of the accumulator's current state.
freeze :: MLtHash16 -> IO LtHash16
freeze (MLtHash16 fp) =
  LtHash16 <$> BI.create stateBytes (\new -> withForeignPtr fp $ \p -> copyBytes new p stateBytes)

-- | A new accumulator starting from the given state.
thaw :: LtHash16 -> IO MLtHash16
thaw (LtHash16 s) = do
  fp <- mallocForeignPtrBytes stateBytes
  withForeignPtr fp $ \p -> BU.unsafeUseAsCString s $ \q -> copyBytes p (castPtr q) stateBytes
  pure (MLtHash16 fp)
