-- | Tests for hogd-crypto.
--
-- The LtHash16 expectations marked "C++" were printed by a program built
-- from @hogd/crypto/lthash16.h@ and the BLAKE3 submodule, so they pin this
-- package to the C++ implementation, not merely to itself.
module Main (main) where

import Control.Concurrent (forkIO)
import Control.Concurrent.MVar
import Control.Monad (forM, forM_)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.List (foldl', permutations)
import Data.Maybe (fromJust)
import Data.Word (Word64, Word8)
import Hogd.Base.Bytes (decodeHex, encodeHex, putLE64)
import Hogd.Crypto.Blake3
import Hogd.Crypto.LtHash16 (LtHash16)
import Hogd.Crypto.LtHash16 qualified as LtHash16
import Hogd.Crypto.Sha256
import Hogd.Crypto.SipHash24
import Test.Tasty
import Test.Tasty.HUnit
import Test.Tasty.QuickCheck

main :: IO ()
main =
  defaultMain $
    testGroup
      "hogd-crypto"
      [sha256Tests, blake3Tests, sipHashTests, ltHashTests]

hex :: String -> ByteString
hex = fromJust . decodeHex

-- | The input the BLAKE3 test vectors use: 0, 1, ..., 250, 0, 1, ...
pattern251 :: Int -> ByteString
pattern251 n = BS.pack [fromIntegral (i `rem` 251) | i <- [0 .. n - 1]]

--------------------------------------------------------------------------------

sha256Tests :: TestTree
sha256Tests =
  testGroup
    "SHA-256"
    [ testCase "FIPS 180-4 vectors" $ do
        encodeHex (sha256 "")
          @?= "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        encodeHex (sha256 "abc")
          @?= "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        encodeHex (sha256 "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
          @?= "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        encodeHex (sha256 (BC.replicate 1000000 'a'))
          @?= "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"
    , testCase "other reference digests" $ do
        encodeHex (sha256 (BS.pack [0, 1, 2, 3]))
          @?= "054edec1d0211f624fed0cbca9d4f9400b0e491c43742af2c5b0abebf0c990d8"
        encodeHex (sha256 (pattern251 100000))
          @?= "cd2df694e424bc7968cc37f47751019e5ca0cd1bdf2e479ea537c3a1c32ee1aa"
    , testCase "digest is 32 bytes" $
        BS.length (sha256 "x") @?= sha256DigestSize
    , testCase "equal inputs agree, different inputs differ" $ do
        sha256 (BS.pack [0, 1, 2, 3]) @?= sha256 (BS.pack [0, 1, 2, 3])
        assertBool "distinct" (sha256 (BS.pack [0, 1, 2, 3]) /= sha256 (BS.pack [3, 2, 1, 0]))
    , testCase "incremental matches one-shot" $ do
        let msg = "incremental sha256 coverage" :: ByteString
        sha256Finalize sha256Init @?= sha256 ""
        sha256Finalize (sha256Update sha256Init msg) @?= sha256 msg
        let multi =
              foldl'
                sha256Update
                sha256Init
                [BS.take 5 msg, BS.take 7 (BS.drop 5 msg), BS.drop 12 msg]
        sha256Finalize multi @?= sha256 msg
        encodeHex (sha256 msg)
          @?= "58fb17820f61f53d1e2f37bd89bdccaabb789a7251186dbcbb97f1743ead5123"
    , testCase "empty updates change nothing" $ do
        let a = BS.pack [0x10, 0x20, 0x30]
            b = BS.pack [0x40, 0x50, 0x60, 0x70]
            ab = a <> b
            run = sha256Finalize . foldl' sha256Update sha256Init
        run [a, b] @?= sha256 ab
        run ["", ab] @?= sha256 ab
        run [ab, ""] @?= sha256 ab
        run [a, "", b] @?= sha256 ab
        sha256Chunks [a, "", b] @?= sha256 ab
    , testCase "a context can be extended twice" $ do
        -- What copying a C++ SHA256Hasher does: one hashed prefix, two tails.
        let prefix = sha256Update sha256Init "prefix|"
        sha256Finalize (sha256Update prefix "one") @?= sha256 "prefix|one"
        sha256Finalize (sha256Update prefix "two") @?= sha256 "prefix|two"
        sha256Finalize prefix @?= sha256 "prefix|"
    , testProperty "chunking does not matter" $ \ws (NonNegative n) ->
        let bytes = BS.pack ws
            (a, b) = BS.splitAt (n `rem` (BS.length bytes + 1)) bytes
         in sha256Chunks [a, b] === sha256 bytes
    ]

--------------------------------------------------------------------------------

-- | (input length, 131 bytes of extended output) from the official
-- @test_vectors.json@; the input is 'pattern251'.
blake3Vectors :: [(Int, String)]
blake3Vectors =
      [ (0, "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262e00f03e7b69af26b7faaf09f"
          ++ "cd333050338ddfe085b8cc869ca98b206c08243a26f5487789e8f660afe6c99ef9e0c52b92e7393024a80459"
          ++ "cf91f476f9ffdbda7001c22e159b402631f277ca96f2defdf1078282314e763699a31c5363165421cce14d")
      , (1, "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213c3a6cb8bf623e20cdb535f8d"
          ++ "1a5ffb86342d9c0b64aca3bce1d31f60adfa137b358ad4d79f97b47c3d5e79f179df87a3b9776ef8325f8329"
          ++ "886ba42f07fb138bb502f4081cbcec3195c5871e6c23e2cc97d3c69a613eba131e5f1351f3f1da786545e5")
      , (63, "e9bc37a594daad83be9470df7f7b3798297c3d834ce80ba85d6e207627b7db7b1197012b1e7d9af4d7cb7bdd"
          ++ "1f3bb49a90a9b5dec3ea2bbc6eaebce77f4e470cbf4687093b5352f04e4a4570fba233164e6acc36900e35d1"
          ++ "85886a827f7ea9bdc1e5c3ce88b095a200e62c10c043b3e9bc6cb9b6ac4dfa51794b02ace9f98779040755")
      , (64, "4eed7141ea4a5cd4b788606bd23f46e212af9cacebacdc7d1f4c6dc7f2511b98fc9cc56cb831ffe33ea8e7e1"
          ++ "d1df09b26efd2767670066aa82d023b1dfe8ab1b2b7fbb5b97592d46ffe3e05a6a9b592e2949c74160e46743"
          ++ "01bc3f97e04903f8c6cf95b863174c33228924cdef7ae47559b10b294acd660666c4538833582b43f82d74")
      , (65, "de1e5fa0be70df6d2be8fffd0e99ceaa8eb6e8c93a63f2d8d1c30ecb6b263dee0e16e0a4749d6811dd1d6d12"
          ++ "65c29729b1b75a9ac346cf93f0e1d7296dfcfd4313b3a227faaaaf7757cc95b4e87a49be3b8a270a12020233"
          ++ "509b1c3632b3485eef309d0abc4a4a696c9decc6e90454b53b000f456a3f10079072baaf7a981653221f2c")
      , (1023, "10108970eeda3eb932baac1428c7a2163b0e924c9a9e25b35bba72b28f70bd11a182d27a591b05592b156075"
          ++ "00e1e8dd56bc6c7fc063715b7a1d737df5bad3339c56778957d870eb9717b57ea3d9fb68d1b55127bba6a906"
          ++ "a4a24bbd5acb2d123a37b28f9e9a81bbaae360d58f85e5fc9d75f7c370a0cc09b6522d9c8d822f2f28f485")
      , (1024, "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af71cf8107265ecdaf8505b95d8"
          ++ "fcec83a98a6a96ea5109d2c179c47a387ffbb404756f6eeae7883b446b70ebb144527c2075ab8ab204c0086b"
          ++ "b22b7c93d465efc57f8d917f0b385c6df265e77003b85102967486ed57db5c5ca170ba441427ed9afa684e")
      , (1025, "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444f4c4a22b4b399155358a994e"
          ++ "52bf255de60035742ec71bd08ac275a1b51cc6bfe332b0ef84b409108cda080e6269ed4b3e2c3f7d722aa4cd"
          ++ "c98d16deb554e5627be8f955c98e1d5f9565a9194cad0c4285f93700062d9595adb992ae68ff12800ab67a")
      , (2048, "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a9a60bf80001410ec9eea6698"
          ++ "cd537939fad4749edd484cb541aced55cd9bf54764d063f23f6f1e32e12958ba5cfeb1bf618ad094266d4fc3"
          ++ "c968c2088f677454c288c67ba0dba337b9d91c7e1ba586dc9a5bc2d5e90c14f53a8863ac75655461cea8f9")
      , (3073, "7124b49501012f81cc7f11ca069ec9226cecb8a2c850cfe644e327d22d3e1cd39a27ae3b79d68d89da9bf25b"
          ++ "c27139ae65a324918a5f9b7828181e52cf373c84f35b639b7fccbb985b6f2fa56aea0c18f531203497b8bbd3"
          ++ "a07ceb5926f1cab74d14bd66486d9a91eba99059a98bd1cd25876b2af5a76c3e9eed554ed72ea952b603bf")
      , (8193, "bab6c09cb8ce8cf459261398d2e7aef35700bf488116ceb94a36d0f5f1b7bc3bb2282aa69be089359ea1154b"
          ++ "9a9286c4a56af4de975a9aa4a5c497654914d279bea60bb6d2cf7225a2fa0ff5ef56bbe4b149f3ed15860f78"
          ++ "b4e2ad04e158e375c1e0c0b551cd7dfc82f1b155c11b6b3ed51ec9edb30d133653bb5709d1dbd55f4e1ff6")
      , (31744, "62b6960e1a44bcc1eb1a611a8d6235b6b4b78f32e7abc4fb4c6cdcce94895c47860cc51f2b0c28a7b77304bd"
          ++ "55fe73af663c02d3f52ea053ba43431ca5bab7bfea2f5e9d7121770d88f70ae9649ea713087d1914f7f31214"
          ++ "7e247f87eb2d4ffef0ac978bf7b6579d57d533355aa20b8b77b13fd09748728a5cc327a8ec470f4013226f")
      , (102400, "bc3e3d41a1146b069abffad3c0d44860cf664390afce4d9661f7902e7943e085e01c59dab908c04c3342b816"
          ++ "941a26d69c2605ebee5ec5291cc55e15b76146e6745f0601156c3596cb75065a9c57f35585a52e1ac70f6913"
          ++ "1c23d611ce11ee4ab1ec2c009012d236648e77be9295dd0426f29b764d65de58eb7d01dd42248204f45f8e")
      ]

blake3Tests :: TestTree
blake3Tests =
  testGroup
    "BLAKE3"
    [ testGroup
        "official vectors"
        [ testCase (show n ++ " bytes") $ do
            let input = pattern251 n
                expected = hex out
            blake3Xof (BS.length expected) input @?= expected
            blake3 input @?= BS.take 32 expected
            -- The streaming entry points, with the input cut unevenly.
            let pieces = [BS.take 1 input, BS.take 1000 (BS.drop 1 input), BS.drop 1001 input]
            blake3XofChunks (BS.length expected) pieces @?= expected
            blake3Chunks pieces @?= BS.take 32 expected
        | (n, out) <- blake3Vectors
        ]
    , testCase "digest is 32 bytes" $
        BS.length (blake3 "x") @?= blake3OutLen
    , testCase "zero-length output" $ do
        blake3Xof 0 "abc" @?= ""
        blake3XofChunks 0 ["abc"] @?= ""
    , testCase "equal inputs agree, different inputs differ" $ do
        blake3 (BS.pack [0, 1, 2, 3]) @?= blake3 (BS.pack [0, 1, 2, 3])
        assertBool "distinct" (blake3 (BS.pack [0, 1, 2, 3]) /= blake3 (BS.pack [3, 2, 1, 0]))
    , testCase "long outputs take the safe path and stay consistent" $ do
        let input = pattern251 5000
            long = blake3Xof (4 * unsafeCallLimit) input
        BS.length long @?= 4 * unsafeCallLimit
        BS.take 2048 long @?= blake3Xof 2048 input
        blake3XofChunks (4 * unsafeCallLimit) [input] @?= long
    , testProperty "shorter outputs are prefixes of longer ones" $
        \ws (NonNegative a) (NonNegative b) ->
          let input = BS.pack ws
              short = a `rem` 300
              long = short + b `rem` 3000
           in blake3Xof short input === BS.take short (blake3Xof long input)
    , testProperty "chunking does not matter" $ \ws (NonNegative n) ->
        let bytes = BS.pack ws
            (a, b) = BS.splitAt (n `rem` (BS.length bytes + 1)) bytes
         in blake3XofChunks 100 [a, b] === blake3Xof 100 bytes
    ]

--------------------------------------------------------------------------------

sipHashTests :: TestTree
sipHashTests =
  testGroup
    "SipHash-2-4"
    [ testCase "reference vectors" $
        -- Key 00 01 .. 0f, message 00 01 .. (n-1), from the reference
        -- implementation's vectors_sip64.
        forM_ referenceVectors $ \(n, expected) ->
          assertEqual (show n ++ " bytes") expected $
            sipHash24 0x0706050403020100 0x0f0e0d0c0b0a0908 (BS.pack (map fromIntegral [0 .. n - 1]))
    , testCase "shard routing values" $
        -- hogd/db_shard_routing/shard_routing_test.cc, FixedValues: the
        -- shard of an address among 2, 3, 4 and 7 shards is the zero-keyed
        -- hash modulo the shard count.
        forM_ shardCases $ \(name, addr, shards) ->
          assertEqual name shards $
            [sipHash24 0 0 addr `rem` count | count <- [2, 3, 4, 7]]
    , testCase "key and message both matter" $ do
        let a = BS.pack [0, 1, 2, 3]
            b = BS.pack [3, 2, 1, 0]
        assertBool "message" (sipHash24 1 2 a /= sipHash24 1 2 b)
        assertBool "key" (sipHash24 1 2 a /= sipHash24 3 4 a)
    ]
  where
    referenceVectors :: [(Int, Word64)]
    referenceVectors =
      [ (0, 0x726fdb47dd0e0e31)
      , (1, 0x74f839c593dc67fd)
      , (2, 0x0d6c8009d9a94f5a)
      , (3, 0x85676696d7fb7e2d)
      , (4, 0xcf2794e0277187b7)
      , (5, 0x18765564cd99a68d)
      , (6, 0xcbc9466e58fee3ce)
      , (7, 0xab0200f58b01d137)
      , (8, 0x93f5f5799a932462)
      , (9, 0x9e0082df0ba9e4b0)
      , (10, 0x7a5dbbc594ddb9f3)
      , (11, 0xf4b32f46226bada7)
      , (12, 0x751e8fbc860ee5fb)
      , (13, 0x14ea5627c0843d90)
      , (14, 0xf723ca908e7af2ee)
      , (15, 0xa129ca6149be45e5)
      , (16, 0x3f2acc7f57c29bdb)
      , (63, 0x958a324ceb064572)
      ]
    address :: (Int -> Int) -> ByteString
    address f = BS.pack [fromIntegral (f i) | i <- [0 .. 31]]
    shardCases :: [(String, ByteString, [Word64])]
    shardCases =
      [ ("zero", address (const 0), [1, 2, 1, 6])
      , ("0 to 31", address id, [1, 2, 1, 3])
      , ("all 0xff", address (const 0xff), [1, 2, 1, 4])
      , ("37 * i + 11", address (\i -> i * 37 + 11), [1, 0, 3, 6])
      , ("first byte 1", address (\i -> if i == 0 then 1 else 0), [1, 2, 3, 6])
      , ("last byte 1", address (\i -> if i == 31 then 1 else 0), [0, 2, 2, 4])
      ]

--------------------------------------------------------------------------------

-- | A state's first and last 16 bytes and the BLAKE3 hash of all 2048, in
-- hex: how the C++ golden program prints a state.
fingerprint :: LtHash16 -> (String, String, String)
fingerprint st =
  ( encodeHex (BS.take 16 bytes)
  , encodeHex (BS.drop (LtHash16.stateBytes - 16) bytes)
  , encodeHex (blake3 bytes)
  )
  where
    bytes = LtHash16.toBytes st

-- | An item as the tests generate it.
data Item = Item ByteString Word8 ByteString
  deriving (Eq, Show)

instance Arbitrary Item where
  arbitrary = Item <$> (BS.pack <$> arbitrary) <*> arbitrary <*> (BS.pack <$> arbitrary)

addItems :: [Item] -> LtHash16 -> LtHash16
addItems items st = foldl' (\acc (Item k t v) -> LtHash16.addItem k t v acc) st items

-- | The 33-byte balance-like key and the two values the C++ golden run uses.
goldenKey, goldenSmall, goldenBig :: ByteString
goldenKey = BS.cons 0x42 (BS.replicate 32 0xab)
goldenSmall = BS.replicate 15 0 <> BS.singleton 100
goldenBig = pattern251 70000

ltHashTests :: TestTree
ltHashTests =
  testGroup
    "LtHash16"
    [ testCase "sizes" $ do
        LtHash16.numComponents @?= 1024
        LtHash16.stateBytes @?= 2048
        BS.length (LtHash16.toBytes LtHash16.empty) @?= 2048
    , testCase "the empty state is all zero" $ do
        LtHash16.toBytes LtHash16.empty @?= BS.replicate 2048 0
        mempty @?= LtHash16.empty
    , testGroup
        "C++ golden states"
        [ golden "empty" LtHash16.empty $
            ( "00000000000000000000000000000000"
            , "00000000000000000000000000000000"
            , "be2a8de3dcf46c94ce85cdc8e07ac308f4d8a95490d956c38d780fd610db0813"
            )
        , golden "add 01020304" (LtHash16.add (BS.pack [1, 2, 3, 4]) LtHash16.empty) $
            ( "63781d171425a36312fa058d8712d5d0"
            , "56eee4cfcab1947edb60ae1dd044f914"
            , "224687d2460acc8839ccb98a69bd1bcfa68af6249fe11e5e091881b541fc5b70"
            )
        , golden "add the empty element" (LtHash16.add "" LtHash16.empty) $
            ( "af1349b9f5f9a1a6a0404dea36dcc949"
            , "a613355acf00534264a76d1ccbfd8cec"
            , "43a79686f9d031685495192bea37572482269f60ae1ed21cbebbda8c0976dcad"
            )
        , golden "remove 01020304" (LtHash16.remove (BS.pack [1, 2, 3, 4]) LtHash16.empty) $
            ( "9d87e3e8ecda5d9cee05fb7279ed2b2f"
            , "aa111c30364e6c81259f52e230bb07eb"
            , "402e75479bc44085d878b3755387035f82f05bce510de6637e8a81a79e68c1f6"
            )
        , golden
            "add 010203, add 040506"
            (LtHash16.add (BS.pack [4, 5, 6]) (LtHash16.add (BS.pack [1, 2, 3]) LtHash16.empty))
            $ ( "65b2335d2dbfa48e141654dd60d86ce4"
              , "f8da7b1930f36b3204838d54aa86537f"
              , "55d4cdf89f087cc2088b79359354bc70c96e0d9f8c948d2418c5b8b10a3a2bf9"
              )
        , golden "add 2a twice" (LtHash16.add "*" (LtHash16.add "*" LtHash16.empty)) $
            ( "0cfd66481a1326034680f02c26dd048b"
            , "ee35888a46c5a0ce52b17650b6a5e059"
            , "3c7260f9475bd6f18eaa339bf6e3ac4aab2278c11e47038bed8e184f21d7e88c"
            )
        , golden
            "item 01020304 / 07 / 0506070809"
            (LtHash16.addItem (BS.pack [1, 2, 3, 4]) 7 (BS.pack [5, 6, 7, 8, 9]) LtHash16.empty)
            $ ( "6e83af36d0fbada95f88cd5f02270e65"
              , "4a238c3d3e2570b46d924a94ae980c23"
              , "7ed2218131f54325952a539ca0104dfa885a59f8f2ef2bf9cafcb53ded6f744c"
              )
        , golden "item with empty key and value" (LtHash16.addItem "" 0 "" LtHash16.empty) $
            ( "9d15372b1830735a0a2d05214669e327"
            , "16d517d7292be42acfb9318ba19dec59"
            , "c277c846eae97768f18bfd59099114ce9b1a497f14f15b64656e1647af5fae4e"
            )
        , golden
            "item 01 / 02 / 0304"
            (LtHash16.addItem (BS.pack [1]) 2 (BS.pack [3, 4]) LtHash16.empty)
            $ ( "83243d5d0ec85c7812d5823fd05823b8"
              , "322b5c8901815dbb5b515d40d69c4589"
              , "244b06a17192622a26c79f70a72b4f777d4aea64e707ce1b32644b85068d3adb"
              )
        , golden
            "item 0102 / 03 / 04"
            (LtHash16.addItem (BS.pack [1, 2]) 3 (BS.pack [4]) LtHash16.empty)
            $ ( "0644e80e2c9cf049d3a8201fb357ab87"
              , "8001ba450f22540c8515adff7ff5e8e3"
              , "3776ceca571469da5eb8a7661f04fcf7877721914b529bc2e135a595874603a6"
              )
        , golden "balance-like row" rowSmall $
            ( "748d16f3415ea7757ceca84c63f862b2"
            , "5b408a152ce5666c6553c8cd63e8f54a"
            , "b24f34b71fd1aaafb19aa4a5f822518585af1554dba5a987559c0de7c5261997"
            )
        , golden "plus a 70000-byte row" rowBoth $
            ( "9637aa5b34470cb30d5a3a930a12c8ae"
            , "44b9f7ce1d7f86ec3095601f1eacacbb"
            , "6a91b2cd1a19749c1931ec8b6fd59c14ab08152b2c44dae01cb0cf25245aea2b"
            )
        , golden "minus the first row" (LtHash16.removeItem goldenKey 1 goldenSmall rowBoth) $
            ( "22aa9468f3e8653d916d9246a71966fc"
            , "e9786db9f1992080cb419851bbc3b770"
            , "333055586d439def6127f0d8b4e33321de47899feb568ca1e2556093f0421d59"
            )
        ]
    , testCase "a state is the element's extended output, lane for lane" $ do
        -- Adding to the empty state leaves exactly XOF(2048); the lanes are
        -- little-endian, so no byte moves.
        let element = "one element" :: ByteString
        LtHash16.toBytes (LtHash16.add element LtHash16.empty) @?= blake3Xof 2048 element
    , testCase "lanes add modulo 2^16, little-endian" $ do
        -- Adding a state to itself doubles each lane; check it against
        -- 16-bit arithmetic done here on the bytes.
        let st = LtHash16.add "carry" LtHash16.empty
            lanes bytes =
              [ fromIntegral (BS.index bytes (2 * i)) + 256 * fromIntegral (BS.index bytes (2 * i + 1))
              | i <- [0 .. 1023]
              ]
              :: [Int]
            doubled = LtHash16.combine st st
        lanes (LtHash16.toBytes doubled) @?= map (\l -> (2 * l) `rem` 65536) (lanes (LtHash16.toBytes st))
        assertBool "some lane carried" (any (>= 32768) (lanes (LtHash16.toBytes st)))
    , testCase "deterministic" $
        LtHash16.add (BS.pack [1, 2, 3, 4]) LtHash16.empty
          @?= LtHash16.add (BS.pack [1, 2, 3, 4]) LtHash16.empty
    , testCase "different inputs give different states" $
        assertBool "distinct" $
          LtHash16.add (BS.pack [1, 2, 3]) LtHash16.empty
            /= LtHash16.add (BS.pack [3, 2, 1]) LtHash16.empty
    , testCase "add then remove is the identity" $ do
        let element = BS.pack [10, 20, 30]
            added = LtHash16.add element LtHash16.empty
        assertBool "changed" (added /= LtHash16.empty)
        LtHash16.remove element added @?= LtHash16.empty
    , testCase "it is a multiset hash" $ do
        let single = LtHash16.add "*" LtHash16.empty
            double = LtHash16.add "*" single
        assertBool "multiplicity counts" (single /= double)
        LtHash16.remove "*" double @?= single
    , testCase "the key length frames the key/value boundary" $ do
        -- Both items concatenate to 01 02 03 04; only the boundary differs.
        let a = LtHash16.addItem (BS.pack [1]) 2 (BS.pack [3, 4]) LtHash16.empty
            b = LtHash16.addItem (BS.pack [1, 2]) 3 (BS.pack [4]) LtHash16.empty
        assertBool "distinct" (a /= b)
    , testCase "an item is its framed encoding" $ do
        let key = BS.pack [1, 2, 3, 4]
            value = BS.pack [5, 6, 7, 8, 9]
            framed = putLE64 4 <> key <> BS.singleton 7 <> value
            piecewise = LtHash16.addItem key 7 value LtHash16.empty
        piecewise @?= LtHash16.add framed LtHash16.empty
        LtHash16.removeItem key 7 value piecewise @?= LtHash16.empty
        LtHash16.addItem "" 0 "" LtHash16.empty
          @?= LtHash16.add (putLE64 0 <> BS.singleton 0) LtHash16.empty
    , testCase "combine and difference" $ do
        let a = LtHash16.add (BS.pack [1, 2, 3]) LtHash16.empty
            b = LtHash16.add (BS.pack [4, 5, 6]) LtHash16.empty
            both = LtHash16.add (BS.pack [4, 5, 6]) a
        LtHash16.combine a b @?= both
        a <> b @?= both
        LtHash16.difference both b @?= a
        LtHash16.difference both a @?= b
        LtHash16.difference a a @?= LtHash16.empty
    , testCase "bytes round-trip" $ do
        let st = LtHash16.add "round trip" LtHash16.empty
        LtHash16.fromBytes (LtHash16.toBytes st) @?= Just st
        LtHash16.fromBytes (BS.replicate 2047 0) @?= Nothing
        LtHash16.fromBytes (BS.replicate 2049 0) @?= Nothing
        LtHash16.fromBytes (BS.replicate 2048 0) @?= Just LtHash16.empty
    , testCase "a state taken from a slice at an odd address works" $ do
        -- The C side must not assume aligned lanes.
        let st = LtHash16.add "unaligned" LtHash16.empty
            padded = BS.cons 0xee (LtHash16.toBytes st)
        case LtHash16.fromBytes (BS.drop 1 padded) of
          Nothing -> assertFailure "a 2048-byte slice was refused"
          Just viaSlice -> LtHash16.add "x" viaSlice @?= LtHash16.add "x" st
    , testCase "every insertion order gives one state" $ do
        let members = ["a", "bb", "ccc", "dddd"] :: [ByteString]
            states = [foldl' (flip LtHash16.add) LtHash16.empty p | p <- permutations members]
        assertBool "all equal" (all (== head states) states)
    , testProperty "items commute" $ \(items :: [Item]) ->
        addItems items LtHash16.empty === addItems (reverse items) LtHash16.empty
    , testProperty "removing what was added restores the state" $ \(base :: [Item]) (extra :: [Item]) ->
        let start = addItems base LtHash16.empty
            removed = foldl' (\acc (Item k t v) -> LtHash16.removeItem k t v acc) (addItems extra start) extra
         in removed === start
    , testProperty "the hash of a union is the sum of the hashes" $ \(xs :: [Item]) (ys :: [Item]) ->
        addItems (xs ++ ys) LtHash16.empty
          === LtHash16.combine (addItems xs LtHash16.empty) (addItems ys LtHash16.empty)
    , testProperty "difference undoes combine" $ \(xs :: [Item]) (ys :: [Item]) ->
        let a = addItems xs LtHash16.empty
            b = addItems ys LtHash16.empty
         in LtHash16.difference (LtHash16.combine a b) b === a
    , testProperty "mutable and immutable interfaces agree" $ \(ops :: [(Bool, Item)]) ->
        ioProperty $ do
          acc <- LtHash16.newM
          forM_ ops $ \(isAdd, Item k t v) ->
            if isAdd then LtHash16.addItemM acc k t v else LtHash16.removeItemM acc k t v
          got <- LtHash16.freeze acc
          let step st (isAdd, Item k t v) =
                if isAdd then LtHash16.addItem k t v st else LtHash16.removeItem k t v st
          pure (got === foldl' step LtHash16.empty ops)
    , testCase "mutable accumulator operations" $ do
        acc <- LtHash16.newM
        LtHash16.freeze acc >>= (@?= LtHash16.empty)
        LtHash16.addM acc "one"
        LtHash16.addM acc "two"
        LtHash16.removeM acc "one"
        LtHash16.freeze acc >>= (@?= LtHash16.add "two" LtHash16.empty)
        -- A snapshot is not affected by later updates.
        snapshot <- LtHash16.freeze acc
        LtHash16.addM acc "three"
        snapshot @?= LtHash16.add "two" LtHash16.empty
        -- combineM / differenceM against immutable states.
        let three = LtHash16.add "three" LtHash16.empty
        LtHash16.differenceM acc three
        LtHash16.freeze acc >>= (@?= snapshot)
        LtHash16.combineM acc three
        LtHash16.freeze acc >>= (@?= LtHash16.combine snapshot three)
        -- thaw starts from a state and does not alias it.
        other <- LtHash16.thaw three
        LtHash16.addM other "four"
        three @?= LtHash16.add "three" LtHash16.empty
        LtHash16.mergeM acc other
        LtHash16.freeze acc
          >>= (@?= foldl' (flip LtHash16.add) LtHash16.empty ["two", "three", "three", "four"])
        -- Merging an accumulator into itself doubles it.
        before <- LtHash16.freeze other
        LtHash16.mergeM other other
        LtHash16.freeze other >>= (@?= LtHash16.combine before before)
        LtHash16.resetM acc
        LtHash16.freeze acc >>= (@?= LtHash16.empty)
    , testCase "mutable accumulator reproduces the C++ golden rows" $ do
        acc <- LtHash16.newM
        LtHash16.addItemM acc goldenKey 1 goldenSmall
        LtHash16.addItemM acc goldenKey 2 goldenBig
        LtHash16.freeze acc >>= (@?= rowBoth)
    , testCase "one accumulator per thread, merged, equals one pass" $ do
        let items =
              [ Item (BS.cons 0x4b (putLE64 n)) (fromIntegral (n `rem` 7)) (pattern251 (fromIntegral (n `rem` 300)))
              | n <- [0 .. 3999 :: Word64]
              ]
            workers = 4
            share w = [item | (i, item) <- zip [0 :: Int ..] items, i `rem` workers == w]
        dones <- forM [0 .. workers - 1] $ \w -> do
          done <- newEmptyMVar
          _ <- forkIO $ do
            acc <- LtHash16.newM
            forM_ (share w) $ \(Item k t v) -> LtHash16.addItemM acc k t v
            putMVar done acc
          pure done
        whole <- LtHash16.newM
        forM_ dones $ \done -> takeMVar done >>= LtHash16.mergeM whole
        merged <- LtHash16.freeze whole
        merged @?= addItems items LtHash16.empty
    , testCase "show abbreviates the state" $
        show (LtHash16.add (BS.pack [1, 2, 3, 4]) LtHash16.empty)
          @?= "LtHash16 63781d171425a363..db60ae1dd044f914"
    ]
  where
    golden name st expected = testCase name (fingerprint st @?= expected)
    rowSmall = LtHash16.addItem goldenKey 1 goldenSmall LtHash16.empty
    rowBoth = LtHash16.addItem goldenKey 2 goldenBig rowSmall
