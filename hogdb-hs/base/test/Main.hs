module Main (main) where

import Data.ByteString qualified as BS
import Data.Time.Clock (UTCTime (..))
import Data.Time.Calendar (fromGregorian)
import Hogd.Base.Bytes
import Hogd.Base.Int128
import Hogd.Base.Log
import Test.Tasty
import Test.Tasty.HUnit
import Test.Tasty.QuickCheck

main :: IO ()
main =
  defaultMain $
    testGroup
      "hogd-base"
      [ testGroup
          "Int128"
          [ testCase "bounds" $ do
              toInteger int128Max @?= 2 ^ (127 :: Int) - 1
              toInteger int128Min @?= negate (2 ^ (127 :: Int))
              toInteger word128Max @?= 2 ^ (128 :: Int) - 1
          , testCase "addition wraps" $ do
              int128Max + 1 @?= int128Min
              int128Min - 1 @?= int128Max
              word128Max + 1 @?= 0
              (0 :: Word128) - 1 @?= word128Max
          , testCase "overflowing ops report overflow" $ do
              overflowingAdd int128Max 1 @?= (int128Min, True)
              overflowingAdd 5 6 @?= (11, False)
              overflowingSub int128Min 1 @?= (int128Max, True)
              overflowingSub 0 int128Min @?= (int128Min, True)
              overflowingMul int128Max 2 @?= (-2, True)
          , testCase "negating the minimum wraps to itself" $
              negate int128Min @?= int128Min
          , testProperty "limbs round-trip" $ \hi lo ->
              int128HiLo (int128FromHiLo hi lo) === (hi, lo)
          , testProperty "unsigned limbs round-trip" $ \hi lo ->
              word128HiLo (word128FromHiLo hi lo) === (hi, lo)
          , testProperty "sign reinterpretation round-trips" $ \hi lo ->
              let v = int128FromHiLo hi lo
               in word128ToInt128 (int128ToWord128 v) === v
          , testCase "minus one is all ones" $
              int128HiLo (-1) @?= (-1, maxBound)
          ]
      , testGroup
          "Bytes"
          [ testCase "little endian" $ do
              putLE64 0x0102030405060708 @?= BS.pack [8, 7, 6, 5, 4, 3, 2, 1]
              getLE64 (BS.pack [8, 7, 6, 5, 4, 3, 2, 1]) 0 @?= 0x0102030405060708
              getLE32 (BS.pack [0, 4, 3, 2, 1]) 1 @?= 0x01020304
          , testCase "big endian" $ do
              putBE32 0x01020304 @?= BS.pack [1, 2, 3, 4]
              getBE32 (BS.pack [1, 2, 3, 4]) 0 @?= 0x01020304
              getBE64 (putBE64 0xdeadbeefcafef00d) 0 @?= 0xdeadbeefcafef00d
          , testCase "hex" $ do
              encodeHex (BS.pack [0, 0xab, 0xff]) @?= "00abff"
              decodeHex "00ABff" @?= Just (BS.pack [0, 0xab, 0xff])
              decodeHex "0" @?= Nothing
              decodeHex "zz" @?= Nothing
          , testCase "base64url is unpadded" $ do
              encodeBase64Url "" @?= ""
              encodeBase64Url "f" @?= "Zg"
              encodeBase64Url "fo" @?= "Zm8"
              encodeBase64Url "foo" @?= "Zm9v"
              encodeBase64Url (BS.pack [0xfb, 0xff]) @?= "-_8"
          , testProperty "hex round-trips" $ \ws ->
              decodeHex (encodeHex (BS.pack ws)) === Just (BS.pack ws)
          ]
      , testGroup
          "Log"
          [ testCase "console line" $
              renderConsole Info t0 "/x/src/Hogdb/Main.hs" 42 "hello"
                @?= "\ESC[1mI\ESC[0;34m[0305 01:02:03 Main.hs:42]\ESC[0m hello\n"
          , testCase "json line" $
              renderJson Warn t0 "hogdb/src/Hogdb/Main.hs" 7 "a \"b\"\n"
                @?= "{\"timestamp_ms\":1772672523000,\"level\":\"warn\",\"target\":\"hogdb\","
                  ++ "\"message\":\"a \\\"b\\\"\\n\",\"fields\":{\"file\":\"Main.hs\",\"line\":7}}\n"
          ]
      ]
  where
    t0 = UTCTime (fromGregorian 2026 3 5) (1 * 3600 + 2 * 60 + 3)
