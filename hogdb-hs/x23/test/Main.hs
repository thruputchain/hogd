{-# LANGUAGE DataKinds #-}
{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE OverloadedRecordDot #-}
{-# LANGUAGE OverloadedStrings #-}
{-# LANGUAGE PatternSynonyms #-}
{-# OPTIONS_GHC -Wno-orphans #-}

module Main (main) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.Bits (shiftL, (.|.))
import Data.Bits qualified as Bits
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.Either (isLeft)
import Data.IORef
import Data.List (isInfixOf, sort)
import Data.Vector qualified as V
import Data.Word (Word8)
import Network.Socket qualified as N
import Network.Socket.ByteString qualified as NB
import System.Timeout (timeout)
import Test.Tasty
import Test.Tasty.HUnit
import Test.Tasty.QuickCheck
import TestProtocol
import X23.Rpc
import X23.Rpc.Msg
import X23.Xdr
import X23.Xdr.Syntax

main :: IO ()
main = defaultMain (testGroup "x23" [syntaxTests, codecTests, rejectionTests, rpcTests])

--------------------------------------------------------------------------------
-- Parser

syntaxTests :: TestTree
syntaxTests =
  testGroup
    "syntax"
    [ testCase "numbers: signs, hex and digit separators" $
        fmap specDefs (parseSpec "const a = 1'000; const b = -0x1f; const c = +7_0;")
          @?= Right [DConst "a" 1000, DConst "b" (-31), DConst "c" 70]
    , testCase "includes come from %#include lines only" $
        fmap specIncludes (parseSpec "%#include \"types.hh\"\n%using x::Y;\n%#include \"local.h\"\nconst a = 1;")
          @?= Right ["types"]
    , testCase "namespaces are transparent and nest" $
        fmap (map definitionName . specDefs) (parseSpec "namespace a { const x = 1; namespace b { const y = 2; } } const z = 3;")
          @?= Right ["x", "y", "z"]
    , testCase "comments are skipped" $
        fmap (map definitionName . specDefs) (parseSpec "// one\n/* two\n * three */ const x = 1; /// doc\n")
          @?= Right ["x"]
    , testCase "declaration forms" $
        fmap specDefs (parseSpec "struct S { int a; T *b; opaque c[4]; opaque d<>; string e<9>; T f[k]; T g<k>; };")
          @?= Right
            [ DStruct
                "S"
                [ Decl TInt "a" QScalar
                , Decl (TNamed "T") "b" QPtr
                , Decl TOpaque "c" (QArray (VNum 4))
                , Decl TOpaque "d" (QVec Nothing)
                , Decl TString "e" (QVec (Just (VNum 9)))
                , Decl (TNamed "T") "f" (QArray (VId "k"))
                , Decl (TNamed "T") "g" (QVec (Just (VId "k")))
                ]
            ]
    , testCase "procedures take any number of arguments" $
        fmap specDefs (parseSpec "program P { version V { void a(void) = 0; int b(int, unsigned hyper) = 1; } = 1; } = 9;")
          @?= Right
            [ DProgram
                ( Program
                    "P"
                    (VNum 9)
                    [Version "V" (VNum 1) [Proc "a" (VNum 0) [] Nothing, Proc "b" (VNum 1) [TInt, TUHyper] (Just TInt)]]
                )
            ]
    , testCase "errors carry the line" $
        case parseSpec "const a = 1;\nstruct S { int; };" of
          Left e -> assertBool e ("line 2" `isInfixOf` e)
          Right _ -> assertFailure "parsed"
    , testCase "reserved words are not identifiers" $
        assertBool "parsed" (isLeft (parseSpec "struct union { int a; };"))
    ]

--------------------------------------------------------------------------------
-- Codec

bytes :: [Word8] -> ByteString
bytes = BS.pack

everything :: Everything
everything =
  Everything
    { flag = True
    , u32 = 0xdeadbeef
    , i64 = -2
    , u64 = 0x0102030405060708
    , color = Color'BLUE
    , hash = bytes [1, 2, 3, 4]
    , three = bytes [9, 8, 7]
    , blob = bytes [5, 6, 7, 8, 9]
    , name = "hi"
    , maybe_point = Just (Point 1 (-1))
    , pair = V.fromList [Point 2 3, Point 4 5]
    , points = V.fromList [Point 6 7]
    , numbers = V.fromList [10, 11]
    , f = 1.5
    , d = -2.25
    , type_ = 42
    }

everythingWire :: ByteString
everythingWire =
  bytes $
    concat
      [ [0, 0, 0, 1] -- flag
      , [0xde, 0xad, 0xbe, 0xef] -- u32
      , [0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe] -- i64
      , [1, 2, 3, 4, 5, 6, 7, 8] -- u64
      , [0xff, 0xff, 0xff, 0xfe] -- color = Color'BLUE = -2
      , [1, 2, 3, 4] -- hash
      , [9, 8, 7, 0] -- three, padded
      , [0, 0, 0, 5, 5, 6, 7, 8, 9, 0, 0, 0] -- blob
      , [0, 0, 0, 2, 0x68, 0x69, 0, 0] -- name
      , [0, 0, 0, 1, 0, 0, 0, 1, 0xff, 0xff, 0xff, 0xff] -- maybe_point
      , [0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0, 5] -- pair
      , [0, 0, 0, 1, 0, 0, 0, 6, 0, 0, 0, 7] -- points
      , [0, 0, 0, 2, 0, 0, 0, 10, 0, 0, 0, 11] -- numbers
      , [0x3f, 0xc0, 0, 0] -- 1.5f
      , [0xc0, 0x02, 0, 0, 0, 0, 0, 0] -- -2.25
      , [0, 0, 0, 42] -- type
      ]

instance Arbitrary Point where
  arbitrary = Point <$> arbitrary <*> arbitrary

instance Arbitrary Color where
  arbitrary = Color <$> arbitrary

instance Arbitrary Shape where
  arbitrary =
    oneof
      [ Shape'RED <$> arbitrary
      , Shape'kGreen <$> arbitrary
      , Shape'BLUE <$> arbitrary
      , Shape'default . Color <$> arbitrary `suchThat` (`notElem` [0, 1, -2])
      ]

instance Arbitrary Tree where
  arbitrary = sized go
    where
      go :: Int -> Gen Tree
      go 0 = Tree'0 <$> arbitrary
      go n = oneof [Tree'0 <$> arbitrary, Tree'1 . V.fromList <$> resize 3 (listOf (go (n `div` 4)))]

codecTests :: TestTree
codecTests =
  testGroup
    "codec"
    [ testCase "struct with every field kind matches the wire layout" $ do
        encode everything @?= everythingWire
        decode everythingWire @?= Right everything
    , testCase "constants" $ do
        (kMaxNames :: Int) @?= 3
        (sMALL_LIMIT :: Word32) @?= 5
    , testCase "enum tags are patterns and unknown values survive" $ do
        encode Color'RED @?= bytes [0, 0, 0, 0]
        encode Color'kGreen @?= bytes [0, 0, 0, 1]
        decode (bytes [0, 0, 0, 99]) @?= Right (Color 99)
        show Color'BLUE @?= "Color'BLUE"
        show (Color 99) @?= "Color 99"
        show (Just (Color 99)) @?= "Just (Color 99)"
        (case Color 1 of Color'kGreen -> True; _ -> False) @? "pattern match"
    , testCase "union arms" $ do
        encode (Shape'RED (Point 1 2)) @?= bytes [0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 2]
        encode (Shape'kGreen 5) @?= bytes [0, 0, 0, 1, 0, 0, 0, 5]
        encode (Shape'BLUE 5) @?= bytes [0xff, 0xff, 0xff, 0xfe, 0, 0, 0, 5]
        encode (Shape'default (Color 9)) @?= bytes [0, 0, 0, 9]
        decode (bytes [0, 0, 0, 9]) @?= Right (Shape'default (Color 9))
        disc_Shape (Shape'BLUE 5) @?= Color'BLUE
        disc_Shape (Shape'default (Color 9)) @?= Color 9
    , testCase "bool-discriminated union" $ do
        encode (Flagged'TRUE "ab") @?= bytes [0, 0, 0, 1, 0, 0, 0, 2, 0x61, 0x62, 0, 0]
        encode Flagged'FALSE @?= bytes [0, 0, 0, 0]
    , testCase "anonymous types are hoisted" $ do
        let v = Outer {id = 3, inner = Outer_inner'1 (Outer_inner_both 4 5)}
        encode v @?= bytes [0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 5]
        decode (encode v) @?= Right v
        decode (bytes [0, 0, 0, 3, 0, 0, 0, 2]) @?= Right (Outer {id = 3, inner = Outer_inner'default 2})
    , testCase "optional and recursive struct" $ do
        let v = Chain 1 (Just (Chain 2 Nothing))
        encode v @?= bytes [0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0]
        decode (encode v) @?= Right v
    , testCase "zero values are what C++ value-initialisation gives" $ do
        def_Point @?= Point 0 0
        def_Color @?= Color'RED
        def_Hash @?= bytes [0, 0, 0, 0]
        def_Blob @?= ""
        def_Numbers @?= V.empty
        def_Counter @?= 0
        -- A zero discriminant selects its arm; with none, the default arm.
        def_Shape @?= Shape'RED (Point 0 0)
        def_Strict @?= Strict'0
        def_Flagged @?= Flagged'FALSE
        def_Tree @?= Tree'0 0
        def_Chain @?= Chain 0 Nothing
        def_Outer @?= Outer {id = 0, inner = Outer_inner'default 0}
        def_Everything.pair @?= V.fromList [Point 0 0, Point 0 0]
        def_Everything.three @?= bytes [0, 0, 0]
        def_Everything.maybe_point @?= Nothing
    , testCase "field update" $ do
        let p = set @"y" 9 (Point 1 2)
        p @?= Point 1 9
        (set @"name" "x" everything).name @?= "x"
        (set @"type_" 7 everything).type_ @?= 7
    , testCase "ordering: structs by field, unions by discriminant then arm" $ do
        sort [Point 2 1, Point 1 9, Point 1 2] @?= [Point 1 2, Point 1 9, Point 2 1]
        -- BLUE is -2, so it sorts first although it is declared last.
        sort [Shape'kGreen 1, Shape'RED (Point 0 0), Shape'BLUE 9, Shape'BLUE 3]
          @?= [Shape'BLUE 3, Shape'BLUE 9, Shape'RED (Point 0 0), Shape'kGreen 1]
    , testCase "encoding refuses values that break their bounds" $ do
        let tooLong = set @"name" "sixsix" everything
            badHash = set @"hash" "abc" everything
            badPair = set @"pair" V.empty everything
            tooMany = set @"numbers" (V.fromList [1, 2, 3, 4]) everything
        forM_ [tooLong, badHash, badPair, tooMany] $ \v -> do
          r <- try (evaluate (BS.length (encode v)))
          case r of
            Left (XdrEncodeError _) -> pure ()
            Right _ -> assertFailure "encoded an out-of-bounds value"
    , testProperty "Point round-trips" $ \(p :: Point) -> decode (encode p) === Right p
    , testProperty "Shape round-trips" $ \(s :: Shape) -> decode (encode s) === Right s
    , testProperty "Tree round-trips within the depth limit" $ \(t :: Tree) ->
        depth t <= defaultRecursionLimit ==> decode (encode t) === Right t
    , testProperty "opaque padding is zero and length is a multiple of four" $ \ws ->
        let b = BS.pack (take 8 ws)
            wire = BL.toStrict (B.toLazyByteString (put_Blob b))
         in BS.length wire `mod` 4 === 0 .&&. decodeWith get_Blob wire === Right b
    ]
  where
    depth :: Tree -> Int
    depth (Tree'0 _) = 1
    depth (Tree'1 cs) = 1 + V.foldl' max 0 (V.map depth cs)

--------------------------------------------------------------------------------
-- Inputs a C++ x23 peer rejects must be rejected here too.

rejects :: (Show a) => String -> Either XdrError a -> Assertion
rejects needle = \case
  Left (XdrError e) -> assertBool ("unexpected message: " ++ e) (needle `isInfixOf` e)
  Right v -> assertFailure ("accepted: " ++ show v)

rejectionTests :: TestTree
rejectionTests =
  testGroup
    "rejections"
    [ testCase "bool other than 0 or 1" $
        rejects "illegal bool value 2" (decode (bytes [0, 0, 0, 2]) :: Either XdrError Bool)
    , testCase "bool discriminant other than 0 or 1" $
        rejects "illegal bool value" (decode (bytes [0, 0, 0, 3]) :: Either XdrError Flagged)
    , testCase "union discriminant without an arm" $
        rejects "Bad discriminant 5 deserializing Strict" (decode (bytes [0, 0, 0, 5]) :: Either XdrError Strict)
    , testCase "nonzero padding after opaque" $
        rejects "padding bytes are not zero" (decodeWith get_Blob (bytes [0, 0, 0, 1, 7, 0, 1, 0]))
    , testCase "nonzero padding after fixed opaque" $
        rejects "padding bytes are not zero" (decodeWith (getFixedOpaque 3) (bytes [1, 2, 3, 4]))
    , testCase "opaque longer than its bound" $
        rejects "exceeds maximum" (decodeWith get_Blob (bytes ([0, 0, 0, 9] ++ replicate 12 0)))
    , testCase "string longer than its bound" $
        rejects "exceeds maximum" (decodeWith get_Name (bytes ([0, 0, 0, 6] ++ replicate 8 0x61)))
    , testCase "vector longer than its bound" $
        rejects "exceeds maximum" (decodeWith get_Numbers (bytes ([0, 0, 0, 4] ++ replicate 16 0)))
    , testCase "truncated input" $
        rejects "input too short" (decode (BS.take 20 everythingWire) :: Either XdrError Everything)
    , testCase "vector count beyond the input" $
        rejects "input too short" (decodeWith get_PointBatch (bytes [0xff, 0xff, 0xff, 0xff, 0, 0, 0, 1]))
    , testCase "leftover bytes" $
        rejects "leftover bytes" (decode (bytes [0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3]) :: Either XdrError Point)
    , testCase "length not a multiple of four" $
        rejects "not multiple of 4" (decode (bytes [0, 0, 0, 1, 0]) :: Either XdrError Bool)
    , testCase "recursion deeper than the limit" $ do
        let chain n = foldr (\v rest -> Chain v (Just rest)) (Chain 0 Nothing) [1 .. n]
        decode (encode (chain 15)) @?= Right (chain (15 :: Int32))
        rejects "exceeded recursion limit of 16" (decode (encode (chain 16)) :: Either XdrError Chain)
    , testCase "prefix decoding returns the rest" $
        decodePrefix (bytes [0, 0, 0, 1, 0, 0, 0, 2, 9, 9]) @?= Right (Point 1 2, bytes [9, 9])
    ]

--------------------------------------------------------------------------------
-- RPC

calc1 :: IORef [Int32] -> Calc1
calc1 seen =
  Calc1
    { calc_null = pure (Now ())
    , calc_add = \a b -> do
        modifyIORef' seen (a :)
        pure (Now (a + b))
    , calc_scale = \p k -> pure (Now (Point (p.x * k) (p.y * k)))
    , calc_echo = \n -> pure (Now (n <> n))
    , calc_fail = throwIO (userError "boom")
    , calc_slow = \n -> pure (Later (threadDelay 50000 >> pure (n * 2)))
    , calc_many = \n -> pure (Now (V.generate (fromIntegral n) (\i -> Point (fromIntegral i) 0)))
    }

withCalc :: Int -> (Listener -> IORef [Int32] -> IO a) -> IO a
withCalc maxMessage act = do
  seen <- newIORef []
  addr <- resolveBindAddr "127.0.0.1" 0
  bracket (listen addr maxMessage (\_ -> pure [calc1Service (calc1 seen)])) stopListener (`act` seen)

withClient :: Listener -> (Stream -> IO a) -> IO a
withClient l = bracket (connect "127.0.0.1" (listenerPort l) defaultMaxMessageSize []) closeStream

-- A raw socket, for sending records a well-behaved client never would.
withRaw :: Listener -> (N.Socket -> IO a) -> IO a
withRaw l act = bracket open N.close act
  where
    open = do
      addr <- resolveBindAddr "127.0.0.1" (listenerPort l)
      s <- N.socket N.AF_INET N.Stream N.defaultProtocol
      N.connect s addr
      pure s

marker :: Bool -> Int -> ByteString
marker lastFrag n =
  BL.toStrict (B.toLazyByteString (B.word32BE ((if lastFrag then 0x80000000 else 0) .|. fromIntegral n)))

sendRecord :: N.Socket -> ByteString -> IO ()
sendRecord s payload = NB.sendAll s (marker True (BS.length payload) <> payload)

recvExactly :: N.Socket -> Int -> IO ByteString
recvExactly s n = go BS.empty
  where
    go acc
      | BS.length acc >= n = pure acc
      | otherwise = do
          chunk <- NB.recv s (n - BS.length acc)
          if BS.null chunk then pure acc else go (acc <> chunk)

recvReply :: N.Socket -> IO (Rpc_msg, ByteString)
recvReply s = do
  hdr <- recvExactly s 4
  let len = fromIntegral (BS.foldl' (\a b -> (a `shiftL` 8) .|. fromIntegral b) (0 :: Word32) hdr Bits..&. 0x7fffffff)
  payload <- recvExactly s len
  either (\e -> assertFailure (show e)) pure (decodePrefix payload)

callHeader :: Word32 -> Word32 -> Word32 -> Word32 -> Word32 -> ByteString
callHeader xid rpcvers prog vers proc_ =
  encode
    Rpc_msg
      { xid = xid
      , body =
          Rpc_msg_body'CALL
            Call_body {rpcvers = rpcvers, prog = prog, vers = vers, proc_ = proc_, cred = authNone, verf = authNone}
      }

acceptStat :: Rpc_msg -> Maybe Accept_stat
acceptStat msg = case msg.body of
  Rpc_msg_body'REPLY (Reply_body'MSG_ACCEPTED a) -> Just (disc_accepted_reply_reply_data a.reply_data)
  _ -> Nothing

rpcTests :: TestTree
rpcTests =
  testGroup
    "rpc"
    [ testCase "calls with zero, one and several arguments" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          call c calc1'calc_null () >>= (@?= ())
          call c calc1'calc_add (2, 3) >>= (@?= 5)
          call c calc1'calc_scale (Point 1 2, 3) >>= (@?= Point 3 6)
          call c calc1'calc_echo "ab" >>= (@?= "abab")
    , testCase "the call header is the RFC 5531 layout" $
        callHeader 7 2 0x20000099 1 1
          @?= bytes
            ( concat
                [ [0, 0, 0, 7] -- xid
                , [0, 0, 0, 0] -- CALL
                , [0, 0, 0, 2] -- rpcvers
                , [0x20, 0, 0, 0x99] -- prog
                , [0, 0, 0, 1] -- vers
                , [0, 0, 0, 1] -- proc
                , [0, 0, 0, 0, 0, 0, 0, 0] -- cred: AUTH_NONE, empty
                , [0, 0, 0, 0, 0, 0, 0, 0] -- verf
                ]
            )
    , testCase "a successful reply is xid, REPLY, MSG_ACCEPTED, verf, SUCCESS, result" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 0x11223344 2 0x20000099 1 1 <> bytes [0, 0, 0, 2, 0, 0, 0, 3])
          hdr <- recvExactly s 4
          hdr @?= marker True 28
          payload <- recvExactly s 28
          payload
            @?= bytes
              ( concat
                  [ [0x11, 0x22, 0x33, 0x44]
                  , [0, 0, 0, 1]
                  , [0, 0, 0, 0]
                  , [0, 0, 0, 0, 0, 0, 0, 0]
                  , [0, 0, 0, 0]
                  , [0, 0, 0, 5]
                  ]
              )
    , testCase "calls on one connection are served in arrival order" $
        withCalc defaultMaxMessageSize $ \l seen -> withRaw l $ \s -> do
          let one i = marker True 48 <> callHeader (fromIntegral i) 2 0x20000099 1 1 <> encode (i :: Int32) <> encode (0 :: Int32)
          NB.sendAll s (BS.concat (map one [1 .. 200]))
          xids <- replicateM 200 ((\(m, _) -> (m :: Rpc_msg).xid) <$> recvReply s)
          xids @?= [1 .. 200]
          readIORef seen >>= (@?= reverse [1 .. 200])
    , testCase "a deferred handler does not hold up the connection" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 1 2 0x20000099 1 5 <> bytes [0, 0, 0, 0, 0, 0, 0, 21])
          sendRecord s (callHeader 2 2 0x20000099 1 1 <> bytes [0, 0, 0, 1, 0, 0, 0, 1])
          (first, _) <- recvReply s
          (second, rest) <- recvReply s
          (first.xid, second.xid) @?= (2, 1)
          rest @?= bytes [0, 0, 0, 0, 0, 0, 0, 42]
    , testCase "many concurrent callers share one stream" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          results <- newEmptyMVar
          forM_ [1 .. 50 :: Int32] $ \i -> forkIO (call c calc1'calc_add (i, i) >>= putMVar results)
          sums <- replicateM 50 (takeMVar results)
          sort sums @?= map (* 2) [1 .. 50]
    , testCase "unknown procedure" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 1 2 0x20000099 1 77)
          (msg, _) <- recvReply s
          acceptStat msg @?= Just Accept_stat'PROC_UNAVAIL
    , testCase "unknown program" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 1 2 0x12345 1 0)
          (msg, _) <- recvReply s
          acceptStat msg @?= Just Accept_stat'PROG_UNAVAIL
    , testCase "unserved version reports the served range" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 1 2 0x20000099 9 0)
          (msg, _) <- recvReply s
          showStat msg @?= "PROG_MISMATCH[low=1,high=1]"
    , testCase "a stream closed from another thread takes no other connection's reply" $
        -- Each worker closes its stream itself, while the stream's reader is
        -- on its way back to waiting for input.  Were the descriptor released
        -- there and then, its number could go to a connection another worker
        -- is opening, and the old reader would read that connection's reply.
        withCalc defaultMaxMessageSize $ \l _ -> do
          let worker n = replicateM_ 2500 $ do
                c <- connect "127.0.0.1" (listenerPort l) defaultMaxMessageSize []
                r <- timeout 10000000 (call c calc1'calc_add (n, 1))
                closeStream c
                r @?= Just (n + 1)
          dones <- forM [1 .. 8] $ \n -> do
            done <- newEmptyMVar
            _ <- forkIO (try (worker n) >>= putMVar done)
            pure done
          forM_ dones $ \d -> takeMVar d >>= either (\(e :: SomeException) -> throwIO e) pure
    , testCase "RPC version other than 2 is denied" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (callHeader 1 3 0x20000099 1 0)
          (msg, _) <- recvReply s
          showStat msg @?= "RPC_MISMATCH"
    , testCase "a reply's status is described as the C++ library describes it" $ do
        -- x23/tests/rpc_common.cc, the msg_show_stat cases.
        showStat (callMsg 1 2 3 4) @?= "CALL"
        showStat (successMsg 1) @?= "SUCCESS"
        showStat (acceptErrorMsg 1 Accept_stat'PROC_UNAVAIL) @?= "PROC_UNAVAIL"
        showStat (acceptErrorMsg 1 Accept_stat'GARBAGE_ARGS) @?= "GARBAGE_ARGS"
        showStat (progMismatchMsg 1 2 9) @?= "PROG_MISMATCH[low=2,high=9]"
        showStat (rpcMismatchMsg 1) @?= "RPC_MISMATCH"
        let tooWeak = Rpc_msg_body'REPLY (Reply_body'MSG_DENIED (Rejected_reply'AUTH_ERROR Auth_stat'AUTH_TOOWEAK))
        showStat (set @"body" tooWeak (rpcMismatchMsg 1)) @?= "AUTH_TOOWEAK"
    , testCase "arguments that do not decode exactly are garbage" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          -- too short, too long, and a string over its bound
          sendRecord s (callHeader 1 2 0x20000099 1 1 <> bytes [0, 0, 0, 2])
          sendRecord s (callHeader 2 2 0x20000099 1 1 <> bytes (replicate 12 0))
          sendRecord s (callHeader 3 2 0x20000099 1 3 <> bytes ([0, 0, 0, 6] ++ replicate 8 0x61))
          stats <- replicateM 3 (acceptStat . fst <$> recvReply s)
          stats @?= replicate 3 (Just Accept_stat'GARBAGE_ARGS)
    , testCase "a handler exception is a system error, and the connection lives on" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          r <- try (call c calc1'calc_fail ())
          case r of
            Left (RpcCallFailed _ msg) -> acceptStat msg @?= Just Accept_stat'SYSTEM_ERR
            other -> assertFailure (show other)
          call c calc1'calc_add (1, 1) >>= (@?= 2)
    , testCase "a result that breaks its bound is a system error" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          r <- try (call c calc1'calc_echo "abc")
          case r of
            Left (RpcCallFailed _ msg) -> acceptStat msg @?= Just Accept_stat'SYSTEM_ERR
            other -> assertFailure (show other)
    , testCase "a record split into fragments is reassembled" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          let whole = callHeader 5 2 0x20000099 1 1 <> bytes [0, 0, 0, 4, 0, 0, 0, 6]
              (a, rest) = BS.splitAt 10 whole
              (b, c) = BS.splitAt 20 rest
          NB.sendAll s (marker False (BS.length a) <> a)
          NB.sendAll s (marker False (BS.length b) <> b)
          NB.sendAll s (marker True (BS.length c) <> c)
          (msg, result) <- recvReply s
          msg.xid @?= 5
          result @?= bytes [0, 0, 0, 10]
    , testCase "a record over the limit closes the connection" $
        withCalc 64 $ \l _ -> withRaw l $ \s -> do
          NB.sendAll s (marker True 65)
          recvExactly s 1 >>= (@?= BS.empty)
    , testCase "fragments adding up over the limit close the connection" $
        withCalc 64 $ \l _ -> withRaw l $ \s -> do
          NB.sendAll s (marker False 40 <> BS.replicate 40 0)
          NB.sendAll s (marker True 40)
          recvExactly s 1 >>= (@?= BS.empty)
    , testCase "an undecodable header closes the connection" $
        withCalc defaultMaxMessageSize $ \l _ -> withRaw l $ \s -> do
          sendRecord s (bytes [0, 0, 0, 1, 0, 0, 0, 9])
          recvExactly s 1 >>= (@?= BS.empty)
    , testCase "a call larger than the client's limit is refused locally" $
        withCalc defaultMaxMessageSize $ \l _ ->
          bracket (connect "127.0.0.1" (listenerPort l) 44 []) closeStream $ \c -> do
            r <- try (call c calc1'calc_add (1, 2))
            case r of
              Left (RpcMessageTooLarge _ 48 44) -> pure ()
              other -> assertFailure (show other)
    , testCase "large replies cross the connection intact" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          ps <- call c calc1'calc_many 100000
          V.length ps @?= 100000
          (V.last ps).x @?= 99999
    , testCase "pending and later calls fail when the connection drops" $
        withCalc defaultMaxMessageSize $ \l _ -> withClient l $ \c -> do
          pending <- newEmptyMVar
          _ <- forkIO (try (call c calc1'calc_slow 1) >>= putMVar pending)
          threadDelay 10000
          stopListener l
          takeMVar pending >>= \case
            Left (RpcConnectionClosed _) -> pure ()
            other -> assertFailure (show other)
          try (call c calc1'calc_null ()) >>= \case
            Left (RpcConnectionClosed _) -> pure ()
            other -> assertFailure (show other)
    , testCase "a server can call back over an accepted connection" $ do
        seen <- newIORef []
        answer <- newEmptyMVar
        addr <- resolveBindAddr "127.0.0.1" 0
        let onConnect peer = do
              _ <- forkIO (call peer calc1'calc_add (20, 22) >>= putMVar answer)
              pure []
        bracket (listen addr defaultMaxMessageSize onConnect) stopListener $ \l ->
          bracket (connect "127.0.0.1" (listenerPort l) defaultMaxMessageSize [calc1Service (calc1 seen)]) closeStream $ \_ ->
            takeMVar answer >>= (@?= 42)
    ]
