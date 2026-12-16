{-# LANGUAGE DataKinds #-}
{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE OverloadedRecordDot #-}
{-# LANGUAGE OverloadedStrings #-}
{-# LANGUAGE PatternSynonyms #-}

-- | Checks of the compiled protocol.
--
-- The interoperability group talks to the C++ @hog-db@ binary and is skipped
-- when there is none.  It looks for the binary in @$HOGD_CXX_HOG_DB@, then in
-- the repository's default CMake build directory.
module Main (main) where

import Control.Concurrent (forkIO)
import Control.Exception
import Control.Monad
import Data.ByteString qualified as BS
import Data.IORef
import Data.List (isInfixOf, isPrefixOf)
import Data.Maybe (mapMaybe)
import Data.Vector qualified as V
import Data.Word (Word16)
import Hogd.Protocol
import Hogd.Protocol.TH (protocolDir, specClosure)
import System.Directory
import System.Environment (lookupEnv)
import System.FilePath ((</>))
import System.IO
import System.Process
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc

main :: IO ()
main = do
  cxx <- findCxxHogDb
  -- HOGD_REQUIRE_CXX=1 (set in CI) makes a missing binary a failure rather
  -- than a skip.
  required <- (/= Nothing) <$> lookupEnv "HOGD_REQUIRE_CXX"
  let missing
        | required = testCase "C++ interoperability" (assertFailure "no C++ hog-db binary")
        | otherwise = testCase "C++ interoperability (skipped: no hog-db binary)" (pure ())
  defaultMain $
    testGroup
      "hogd-protocol"
      [ closureTests
      , wireTests
      , maybe missing interopTests cxx
      ]

closureTests :: TestTree
closureTests =
  testGroup
    "specifications"
    [ testCase "the include closure lists dependencies first, each once" $ do
        dir <- protocolDir
        specs <- specClosure dir ["db_sched", "sched_db"]
        assertBool "types first" (take 1 specs == ["types"])
        assertBool "roots present" (all (`elem` specs) ["db_sched", "sched_db", "rpc_types"])
        length specs @?= length (dedupe specs)
    ]
  where
    dedupe = foldr (\x acc -> if x `elem` acc then acc else x : acc) []

-- Encodings fixed by hand from the specifications, as a guard against the
-- compiler and the protocol drifting apart unnoticed.
wireTests :: TestTree
wireTests =
  testGroup
    "wire"
    [ testCase "ShardIdentity" $
        encode ShardIdentity {shard_id = 1, total_shards = 2} @?= BS.pack [0, 0, 0, 1, 0, 0, 0, 2]
    , testCase "enum-discriminated union with a default arm" $ do
        encode (DbTipResult'default DbSchedResult'DbSchedResultError) @?= BS.pack [0, 0, 0, 1]
        decode (BS.pack [0, 0, 0, 2]) @?= Right (DbTipResult'default DbSchedResult'DbSchedResultInvalidParentId)
    , testCase "program numbers" $ do
        dbSched1'dbsched_null.procProgram @?= 0x88887ee7
        dbSched1'dbsched_get_tip.procNumber @?= 10
        schedDb1'scheddb_native_tokens_transferred_chunk.procNumber @?= 4
        databaseToExecutorInterfaceV1'open_viewing_snapshot.procProgram @?= 44444444
        dbGateway1'dbgateway_get_contract.procProgram @?= 0x44424757
        dBAuth1'dbauth_intro.procProgram @?= 0x8aa87aa9
    , testCase "constants" $
        (kNativeTokenAgeNumGroups :: Int) @?= 3
    ]

--------------------------------------------------------------------------------
-- Against the C++ server

findCxxHogDb :: IO (Maybe FilePath)
findCxxHogDb = do
  env <- lookupEnv "HOGD_CXX_HOG_DB"
  let candidates = maybe [] pure env ++ [".." </> ".." </> "build" </> "hogd" </> "hog_db" </> "hog-db"]
  existing <- filterM doesFileExist candidates
  pure (case existing of [] -> Nothing; (p : _) -> Just p)

data CxxDb = CxxDb
  { cxxProcess :: ProcessHandle
  , cxxPorts :: [(String, Word16)]
  }

-- Start hog-db on a fresh directory and wait until it has announced its
-- ports and finished initialising.
startCxx :: FilePath -> FilePath -> IO CxxDb
startCxx bin dir = do
  let args = ["--db-path", dir </> "db", "--ram-bytes", "268435456", "--bind-ip", "127.0.0.1"]
  (_, _, Just err, ph) <- createProcess (proc bin args) {std_err = CreatePipe, std_out = NoStream}
  ports <- newIORef []
  let loop = do
        line <- hGetLine err
        forM_ (parsePort line) (\p -> modifyIORef' ports (p :))
        unless ("hog_db initialization complete" `isInfixOf` line) loop
  loop `onException` terminateProcess ph
  -- Keep draining so the server never blocks on a full pipe.
  _ <- forkIO (void (try (forever (hGetLine err)) :: IO (Either IOException ())))
  CxxDb ph <$> readIORef ports

parsePort :: String -> Maybe (String, Word16)
parsePort line = case mapMaybe (stripPrefixAt "PORT hog_db.") (tails' line) of
  (rest : _) ->
    let (name, value) = break (== '=') rest
     in case reads (drop 1 value) of
          [(n, _)] -> Just (name, n)
          _ -> Nothing
  [] -> Nothing
  where
    tails' [] = [[]]
    tails' s@(_ : xs) = s : tails' xs
    stripPrefixAt p s = if p `isPrefixOf` s then Just (drop (length p) s) else Nothing

withCxx :: FilePath -> (CxxDb -> IO a) -> IO a
withCxx bin act = do
  tmp <- getTemporaryDirectory
  dir <- createTempDirectory' tmp
  bracket (startCxx bin dir) stop act `finally` removePathForcibly dir
  where
    stop db = terminateProcess (cxxProcess db) >> void (waitForProcess (cxxProcess db))
    createTempDirectory' base = do
      (path, h) <- openTempFile base "hogdb-interop"
      hClose h
      removeFile path
      createDirectory path
      pure path

port :: CxxDb -> String -> IO Word16
port db name = maybe (assertFailure ("no port " ++ name)) pure (lookup name (cxxPorts db))

withPort :: CxxDb -> String -> (Stream -> IO a) -> IO a
withPort db name act = do
  p <- port db name
  bracket (connect "127.0.0.1" p defaultMaxMessageSize []) closeStream act

interopTests :: FilePath -> TestTree
interopTests bin =
  testGroup
    "C++ interoperability"
    [ testCase "scheduler program: null call, and no tip in an empty database" $
        withCxx bin $ \db -> withPort db "mempool" $ \c -> do
          call c dbSched1'dbsched_null ()
          tip <- call c dbSched1'dbsched_get_tip ()
          tip @?= DbTipResult'default DbSchedResult'DbSchedResultError
    , testCase "executor program: no viewing snapshot before the first commit" $
        withCxx bin $ \db -> withPort db "exec" $ \c -> do
          snap <- call c databaseToExecutorInterfaceV1'open_viewing_snapshot ()
          snap @?= ExpectedViewingSnapshot'default RPCError'kRPCNotFound
          r <- call c databaseToExecutorInterfaceV1'close_viewing_snapshot 12345
          assertBool (show r) (r /= RPCError'kRPCNone)
    , testCase "gateway program: items of an empty database are not found" $
        withCxx bin $ \db -> withPort db "gateway" $ \c -> do
          let key =
                AddressAndKey
                  { address = BS.replicate 32 7
                  , key = StorageKey'FreeNativeTokenBalance
                  }
          r <- call c dbGateway1'dbgateway_get_items (V.singleton key)
          case r of
            DbGatewayResult'kRPCNone payload -> do
              payload.block_height @?= -1
              V.toList (V.map disc_DbGatewayItemResult payload.items) @?= [RPCError'kRPCNotFound]
            other -> assertFailure (show (disc_DbGatewayResult other))
    , testCase "an unknown procedure is refused the way x23 refuses it" $
        withCxx bin $ \db -> withPort db "mempool" $ \c -> do
          let bogus = dbSched1'dbsched_null {procNumber = 4}
          r <- try (call c bogus ())
          case r of
            Left (RpcCallFailed _ msg) -> assertBool (show msg) ("PROC_UNAVAIL" `isInfixOf` show msg)
            other -> assertFailure (show other)
    , testCase "a program the port does not serve is unavailable" $
        withCxx bin $ \db -> withPort db "gateway" $ \c -> do
          r <- try (call c dbSched1'dbsched_null ())
          case r of
            Left (RpcCallFailed _ msg) -> assertBool (show msg) ("PROG_UNAVAIL" `isInfixOf` show msg)
            other -> assertFailure (show other)
    ]
