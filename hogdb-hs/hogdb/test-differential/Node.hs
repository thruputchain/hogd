-- | Running a @hog-db@ process, C++ or Haskell, and talking to it.
module Node
  ( Impl (..)
  , Node (..)
  , findBinary
  , withNode
  , startNode
  , stopNode
  , connectExec
  , withTempDir
  , FakePeers (..)
  , withFakePeers
  ) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.IORef
import Data.List (isInfixOf, isPrefixOf)
import Data.Word (Word16)
import Hogd.Protocol
import System.Directory
import System.Environment (lookupEnv)
import System.FilePath ((</>))
import System.IO
import System.Process
import X23.Rpc

data Impl = Cxx | Haskell
  deriving (Eq, Show)

data Node = Node
  { nodeImpl :: Impl
  , nodeProcess :: ProcessHandle
  , nodeExec :: Stream
  , nodeSched :: Stream
  , nodeAuth :: Stream
  , nodeGateway :: Stream
  , nodeAuthPort :: Word16
  , nodeMetricsPort :: Word16
  , nodeExecPort :: Word16
  }

-- | The binary of an implementation: @$HOGD_CXX_HOG_DB@ or the default CMake
-- build directory for the C++ one; @$HOGD_HS_HOG_DB@ or the @hog-db@ cabal
-- puts on the path for the Haskell one.
findBinary :: Impl -> IO (Maybe FilePath)
findBinary Cxx = do
  env <- lookupEnv "HOGD_CXX_HOG_DB"
  let candidates = maybe [] pure env ++ [".." </> ".." </> "build" </> "hogd" </> "hog_db" </> "hog-db"]
  existing <- filterM doesFileExist candidates
  mapM makeAbsolute (take 1 existing) >>= \case
    (p : _) -> pure (Just p)
    [] -> pure Nothing
findBinary Haskell =
  lookupEnv "HOGD_HS_HOG_DB" >>= \case
    Just p -> pure (Just p)
    Nothing -> findExecutable "hog-db"

parsePort :: String -> Maybe (String, Word16)
parsePort line = case [drop (length marker) t | t <- tails' line, marker `isPrefixOf` t] of
  (rest : _) ->
    let (name, value) = break (== '=') rest
     in case reads (drop 1 value) of
          [(n, _)] -> Just (name, n)
          _ -> Nothing
  [] -> Nothing
  where
    marker = "PORT hog_db."
    tails' [] = [[]]
    tails' s@(_ : xs) = s : tails' xs

-- | Start a node on a data directory, optionally pointing it at a
-- coordinator, and connect to its four programs.
startNode :: Impl -> FilePath -> FilePath -> Maybe String -> [String] -> IO Node
startNode impl bin dir coordinator extraArgs = do
  let args =
        ["--db-path", dir, "--ram-bytes", "536870912", "--bind-ip", "127.0.0.1"]
          ++ maybe [] (\c -> ["--coordinator-addr", c]) coordinator
          ++ extraArgs
  (_, _, Just err, ph) <- createProcess (proc bin args) {std_err = CreatePipe, std_out = NoStream}
  ports <- newIORef []
  logLines <- newIORef []
  let loop = do
        line <- hGetLine err
        modifyIORef' logLines (line :)
        forM_ (parsePort line) (\p -> modifyIORef' ports (p :))
        unless ("hog_db initialization complete" `isInfixOf` line) loop
  loop `catch` \(e :: IOException) -> do
    terminateProcess ph
    seen <- reverse <$> readIORef logLines
    throwIO (userError (show impl ++ " hog-db did not start: " ++ show e ++ "\n" ++ unlines seen))
  quiet <- lookupEnv "HOGDB_DIFF_VERBOSE"
  _ <- forkIO . void . (try :: IO () -> IO (Either IOException ())) . forever $ do
    line <- hGetLine err
    when (quiet /= Nothing) (hPutStrLn stderr ("[" ++ show impl ++ "] " ++ line))
  found <- readIORef ports
  let port name = maybe (throwIO (userError ("no port " ++ name))) pure (lookup name found)
      open name = port name >>= \p -> connect "127.0.0.1" p maxRecordPayloadSize []
  Node impl ph <$> open "exec" <*> open "mempool" <*> open "auth" <*> open "gateway" <*> port "auth" <*> port "metrics" <*> port "exec"

-- | One more connection to the executor program, as another executor worker
-- would hold.
connectExec :: Node -> IO Stream
connectExec n = connect "127.0.0.1" (nodeExecPort n) maxRecordPayloadSize []

stopNode :: Node -> IO ()
stopNode n = do
  mapM_ closeStream [nodeExec n, nodeSched n, nodeAuth n, nodeGateway n]
  terminateProcess (nodeProcess n)
  void (waitForProcess (nodeProcess n))

withNode :: Impl -> FilePath -> FilePath -> Maybe String -> [String] -> (Node -> IO a) -> IO a
withNode impl bin dir coordinator extraArgs = bracket (startNode impl bin dir coordinator extraArgs) stopNode

withTempDir :: String -> (FilePath -> IO a) -> IO a
withTempDir tag act = do
  tmp <- getTemporaryDirectory
  (path, h) <- openTempFile tmp tag
  hClose h
  removeFile path
  createDirectory path
  act path `finally` removePathForcibly path

-- | Stand-ins for the services a database calls: a coordinator, which
-- receives the shard's introduction and each block's balance deltas, and an
-- auth server, which receives each block's key changes.
data FakePeers = FakePeers
  { coordinatorAddress :: String
  , authServerAddress :: String
  , shardCards :: IORef [ShardCard]
  , transferChunks :: IORef [NativeTokensTransferredChunk]
  , keyChangeChunks :: IORef [KeyChangeChunk]
  }

withFakePeers :: (FakePeers -> IO a) -> IO a
withFakePeers act = do
  cards <- newIORef []
  transfers <- newIORef []
  keyChanges <- newIORef []
  addr <- resolveBindAddr "127.0.0.1" 0
  let record ref x = atomicModifyIORef' ref (\xs -> (x : xs, ()))
      coordinator =
        schedDb1Service
          SchedDb1
            { scheddb_intro_shard = \card -> Now <$> record cards card
            , scheddb_native_tokens_transferred_chunk = \chunk -> Now <$> record transfers chunk
            }
      authServer =
        authDB1Service
          AuthDB1 {authdb_forward_key_changes_chunk = \chunk -> Now <$> record keyChanges chunk}
  bracket (listen addr maxRecordPayloadSize (\_ -> pure [coordinator])) stopListener $ \cl ->
    bracket (listen addr maxRecordPayloadSize (\_ -> pure [authServer])) stopListener $ \al ->
      act
        FakePeers
          { coordinatorAddress = "127.0.0.1:" ++ show (listenerPort cl)
          , authServerAddress = "127.0.0.1:" ++ show (listenerPort al)
          , shardCards = cards
          , transferChunks = transfers
          , keyChangeChunks = keyChanges
          }

