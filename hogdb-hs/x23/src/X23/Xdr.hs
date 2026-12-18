{-# LANGUAGE AllowAmbiguousTypes #-}
{-# LANGUAGE DataKinds #-}
{-# LANGUAGE FunctionalDependencies #-}
{-# LANGUAGE MagicHash #-}
{-# LANGUAGE UnboxedTuples #-}

-- | The XDR (RFC 4506) runtime: encoders, a decoder monad, and the codec
-- class that generated types implement.
--
-- Decoding follows the C++ x23 deserializer rule for rule, because a Haskell
-- server must accept and reject exactly the inputs a C++ server does:
--
-- * a @bool@ is 0 or 1; anything else is an error;
-- * an enum is any 32-bit value (x23 does not check membership), so enums
--   are represented as newtypes over 'Int32';
-- * a union's discriminant must select an arm (a @default@ arm selects all
--   remaining values);
-- * the padding after an opaque or string must be zero;
-- * variable-length data must not exceed its declared bound;
-- * structs and unions that contain themselves count against a nesting
--   limit ('defaultRecursionLimit');
-- * a whole message must be a multiple of four bytes with nothing left over.
module X23.Xdr
  ( -- * Codec class
    Xdr (..)
  , encode
  , encodeLazy
  , decode
  , decodeWith
  , decodePrefix
  , decodePrefixWith
    -- * Errors
  , XdrError (..)
  , XdrEncodeError (..)
    -- * Decoder
  , Get
  , runGet
  , defaultRecursionLimit
  , failGet
  , getRemaining
  , recursive
    -- * Primitive codecs
  , putInt32, getInt32
  , putWord32, getWord32
  , putInt64, getInt64
  , putWord64, getWord64
  , putBool, getBool
  , putFloat, getFloat
  , putDouble, getDouble
  , putVoid, getVoid
    -- * Composite codecs
  , putFixedOpaque, getFixedOpaque
  , putVarOpaque, getVarOpaque
  , putFixedArray, getFixedArray
  , putVarArray, getVarArray
  , putOptional, getOptional
  , noBound
  , zeroBytes
  , zeroArray
    -- * Enums and union discriminants
  , XdrDisc (..)
  , showsEnum
    -- * Field update
  , SetField (..)
  , set
    -- * Re-exports for generated code
  , Builder
  , ByteString
  , Vector
  , Int32, Int64, Word32, Word64
  ) where

import Control.Exception (Exception, throw)
import Data.Bits
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder (Builder)
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.ByteString.Unsafe qualified as BU
import Data.Int (Int32, Int64)
import Data.Kind (Type)
import Data.Vector (Vector)
import Data.Vector qualified as V
import Data.Word (Word32, Word64)
import GHC.Float (castDoubleToWord64, castFloatToWord32, castWord32ToFloat, castWord64ToDouble)
import GHC.TypeLits (Symbol)

-- | A decoding failure.  The text follows the C++ library's messages.
newtype XdrError = XdrError String
  deriving (Eq, Show)

instance Exception XdrError

-- | Raised (as an imprecise exception) when a value cannot be encoded: an
-- array, opaque or string that breaks its declared length.  The C++ library
-- refuses to construct such a value; here it is refused at encode time.
newtype XdrEncodeError = XdrEncodeError String
  deriving (Eq, Show)

instance Exception XdrEncodeError

-- | Types with a canonical XDR encoding.
class Xdr a where
  xdrPut :: a -> Builder
  xdrGet :: Get a

encodeLazy :: Xdr a => a -> BL.ByteString
encodeLazy = B.toLazyByteString . xdrPut

encode :: Xdr a => a -> ByteString
encode = BL.toStrict . encodeLazy

-- | Decode a complete message: the input must be a multiple of four bytes
-- and be consumed entirely.
decode :: Xdr a => ByteString -> Either XdrError a
decode = decodeWith xdrGet

decodeWith :: Get a -> ByteString -> Either XdrError a
decodeWith g bs
  | BS.length bs .&. 3 /= 0 = Left (XdrError "input not multiple of 4 bytes deserializing")
  | otherwise = case runGet g bs of
      Left e -> Left e
      Right (a, rest)
        | BS.null rest -> Right a
        | otherwise -> Left (XdrError "leftover bytes deserializing")

-- | Decode a value from the front of the input and return what follows.
decodePrefix :: Xdr a => ByteString -> Either XdrError (a, ByteString)
decodePrefix = runGet xdrGet

decodePrefixWith :: Get a -> ByteString -> Either XdrError (a, ByteString)
decodePrefixWith = runGet

-- | Maximum nesting depth of self-containing structs and unions
-- (@x23::deserialization_recursion_limit@).
defaultRecursionLimit :: Int
defaultRecursionLimit = 16

data R a = Fail !XdrError | Ok a {-# UNPACK #-} !Int

-- | The decoder: reads from a strict buffer at an offset, with a budget of
-- recursive nesting.
newtype Get a = Get (ByteString -> Int -> Int -> R a)

instance Functor Get where
  fmap f (Get g) = Get $ \b d o -> case g b d o of
    Ok a o' -> Ok (f a) o'
    Fail e -> Fail e
  {-# INLINE fmap #-}

instance Applicative Get where
  pure a = Get $ \_ _ o -> Ok a o
  {-# INLINE pure #-}
  Get f <*> Get g = Get $ \b d o -> case f b d o of
    Fail e -> Fail e
    Ok h o' -> case g b d o' of
      Fail e -> Fail e
      Ok a o'' -> Ok (h a) o''
  {-# INLINE (<*>) #-}

instance Monad Get where
  Get g >>= k = Get $ \b d o -> case g b d o of
    Fail e -> Fail e
    Ok a o' -> let Get h = k a in h b d o'
  {-# INLINE (>>=) #-}

runGet :: Get a -> ByteString -> Either XdrError (a, ByteString)
runGet (Get g) bs = case g bs defaultRecursionLimit 0 of
  Fail e -> Left e
  Ok a o -> Right (a, BU.unsafeDrop o bs)

failGet :: String -> Get a
failGet msg = Get $ \_ _ _ -> Fail (XdrError msg)

-- | Everything not yet read, undecoded.  For tools that look at raw bytes;
-- no XDR type decodes this way.
getRemaining :: Get ByteString
getRemaining = Get $ \b _ o -> Ok (BU.unsafeDrop o b) (BS.length b)

-- | Wrap the decoder of a struct or union that can contain itself.
recursive :: Get a -> Get a
recursive (Get g) = Get $ \b d o ->
  if d <= 0
    then Fail (XdrError ("x23::Deserializer: exceeded recursion limit of " ++ show defaultRecursionLimit))
    else g b (d - 1) o
{-# INLINE recursive #-}

tooShort :: R a
tooShort = Fail (XdrError "x23::Deserializer: input too short")

getWord32 :: Get Word32
getWord32 = Get $ \b _ o ->
  if BS.length b - o < 4
    then tooShort
    else
      let w =
            (fromIntegral (BU.unsafeIndex b o) `unsafeShiftL` 24)
              .|. (fromIntegral (BU.unsafeIndex b (o + 1)) `unsafeShiftL` 16)
              .|. (fromIntegral (BU.unsafeIndex b (o + 2)) `unsafeShiftL` 8)
              .|. fromIntegral (BU.unsafeIndex b (o + 3))
       in Ok w (o + 4)
{-# INLINE getWord32 #-}

getWord64 :: Get Word64
getWord64 = do
  hi <- getWord32
  lo <- getWord32
  pure ((fromIntegral hi `unsafeShiftL` 32) .|. fromIntegral lo)
{-# INLINE getWord64 #-}

getInt32 :: Get Int32
getInt32 = fromIntegral <$> getWord32
{-# INLINE getInt32 #-}

getInt64 :: Get Int64
getInt64 = fromIntegral <$> getWord64
{-# INLINE getInt64 #-}

getBool :: Get Bool
getBool = do
  w <- getWord32
  case w of
    0 -> pure False
    1 -> pure True
    _ -> failGet ("illegal bool value " ++ show w ++ " in deserialization")

getFloat :: Get Float
getFloat = castWord32ToFloat <$> getWord32

getDouble :: Get Double
getDouble = castWord64ToDouble <$> getWord64

getVoid :: Get ()
getVoid = pure ()

putWord32 :: Word32 -> Builder
putWord32 = B.word32BE
{-# INLINE putWord32 #-}

putInt32 :: Int32 -> Builder
putInt32 = B.int32BE
{-# INLINE putInt32 #-}

putWord64 :: Word64 -> Builder
putWord64 = B.word64BE
{-# INLINE putWord64 #-}

putInt64 :: Int64 -> Builder
putInt64 = B.int64BE
{-# INLINE putInt64 #-}

putBool :: Bool -> Builder
putBool b = B.word32BE (if b then 1 else 0)
{-# INLINE putBool #-}

putFloat :: Float -> Builder
putFloat = B.word32BE . castFloatToWord32

putDouble :: Double -> Builder
putDouble = B.word64BE . castDoubleToWord64

putVoid :: () -> Builder
putVoid _ = mempty

-- | The bound of an unbounded (@<>@) vector, string or opaque.
noBound :: Word32
noBound = maxBound

padding :: Int -> Builder
padding n = case (4 - (n .&. 3)) .&. 3 of
  0 -> mempty
  1 -> B.word8 0
  2 -> B.word16BE 0
  _ -> B.word8 0 <> B.word16BE 0

encodeError :: String -> a
encodeError = throw . XdrEncodeError

-- | Exactly @n@ bytes, then zero padding to a multiple of four.
putFixedOpaque :: Int -> ByteString -> Builder
putFixedOpaque n bs
  | BS.length bs /= n =
      encodeError ("fixed opaque of " ++ show (BS.length bs) ++ " bytes where " ++ show n ++ " are required")
  | otherwise = B.byteString bs <> padding n

-- Take @n@ bytes and skip their padding, which must be zero.
getPadded :: Int -> Get ByteString
getPadded n = Get $ \b _ o ->
  let padded = (n + 3) .&. complement 3
   in if BS.length b - o < padded
        then tooShort
        else
          let payload = BS.copy (BU.unsafeTake n (BU.unsafeDrop o b))
              pad = BU.unsafeTake (padded - n) (BU.unsafeDrop (o + n) b)
           in if BS.all (== 0) pad
                then Ok payload (o + padded)
                else Fail (XdrError "padding bytes are not zero deserializing XDR")

getFixedOpaque :: Int -> Get ByteString
getFixedOpaque = getPadded

-- | A length word, the bytes, then zero padding.  Used for both @opaque<>@
-- and @string<>@.
putVarOpaque :: Word32 -> ByteString -> Builder
putVarOpaque bound bs
  | fromIntegral (BS.length bs) > (fromIntegral bound :: Word64) =
      encodeError ("variable opaque of " ++ show (BS.length bs) ++ " bytes exceeds its bound " ++ show bound)
  | otherwise = B.word32BE (fromIntegral (BS.length bs)) <> B.byteString bs <> padding (BS.length bs)

getVarOpaque :: Word32 -> Get ByteString
getVarOpaque bound = do
  n <- getWord32
  if n > bound
    then failGet ("length " ++ show n ++ " exceeds maximum deserializing")
    else getPadded (fromIntegral n)

putFixedArray :: Int -> (a -> Builder) -> Vector a -> Builder
putFixedArray n put v
  | V.length v /= n =
      encodeError ("fixed array of " ++ show (V.length v) ++ " elements where " ++ show n ++ " are required")
  | otherwise = foldMap put v

getFixedArray :: Int -> Get a -> Get (Vector a)
getFixedArray n g = V.replicateM n g

putVarArray :: Word32 -> (a -> Builder) -> Vector a -> Builder
putVarArray bound put v
  | fromIntegral (V.length v) > (fromIntegral bound :: Word64) =
      encodeError ("variable array of " ++ show (V.length v) ++ " elements exceeds its bound " ++ show bound)
  | otherwise = B.word32BE (fromIntegral (V.length v)) <> foldMap put v

-- | A counted array.  Elements are decoded one at a time and the vector is
-- built only once all of them are present, so a hostile count costs no more
-- than the bytes that actually follow it.
getVarArray :: Word32 -> Get a -> Get (Vector a)
getVarArray bound g = do
  n <- getWord32
  if n > bound
    then failGet ("length " ++ show n ++ " exceeds maximum deserializing")
    else V.replicateM (fromIntegral n) g

-- | The zero value of a fixed-length opaque.
zeroBytes :: Int -> ByteString
zeroBytes n = BS.replicate n 0

-- | The zero value of a fixed-length array.
zeroArray :: Int -> a -> Vector a
zeroArray = V.replicate

putOptional :: (a -> Builder) -> Maybe a -> Builder
putOptional _ Nothing = B.word32BE 0
putOptional put (Just a) = B.word32BE 1 <> put a

getOptional :: Get a -> Get (Maybe a)
getOptional g = do
  present <- getBool
  if present then Just <$> g else pure Nothing

instance Xdr Int32 where
  xdrPut = putInt32
  xdrGet = getInt32

instance Xdr Word32 where
  xdrPut = putWord32
  xdrGet = getWord32

instance Xdr Int64 where
  xdrPut = putInt64
  xdrGet = getInt64

instance Xdr Word64 where
  xdrPut = putWord64
  xdrGet = getWord64

instance Xdr Bool where
  xdrPut = putBool
  xdrGet = getBool

instance Xdr () where
  xdrPut = putVoid
  xdrGet = getVoid

-- | Types that can discriminate a union: @int@, @unsigned int@, @bool@ and
-- every enum.
class Eq a => XdrDisc a where
  discFromInteger :: Integer -> a
  discToInteger :: a -> Integer

instance XdrDisc Int32 where
  discFromInteger = fromInteger
  discToInteger = toInteger

instance XdrDisc Word32 where
  discFromInteger = fromInteger
  discToInteger = toInteger

instance XdrDisc Bool where
  discFromInteger = (/= 0)
  discToInteger b = if b then 1 else 0

-- | 'showsPrec' for a generated enum: the tag's name when the value has
-- one, otherwise the constructor applied to the number.
showsEnum :: String -> [(Int32, String)] -> Int -> Int32 -> ShowS
showsEnum tyName table p v = case lookup v table of
  Just tag -> showString tag
  Nothing -> showParen (p > 10) (showString tyName . showChar ' ' . showsPrec 11 v)

-- | Replace one field of a generated struct: @set \@"height" 3 header@.
-- Generated structs share field names, which rules out ordinary record
-- update syntax, so the compiler emits an instance per field instead.
class SetField (x :: Symbol) (r :: Type) (a :: Type) | x r -> a where
  setField :: a -> r -> r

set :: forall x r a. SetField x r a => a -> r -> r
set = setField @x
{-# INLINE set #-}
