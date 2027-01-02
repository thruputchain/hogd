-- | A minimal HTTP/1.1 server for a service's health and metrics routes.
--
-- It answers @GET@ on exact paths registered with 'addRoute' and nothing
-- else: one request per connection, every response sent with
-- @Connection: close@.  The behaviour follows @hogd/http/http.cc@:
--
--   * a request whose headers are incomplete after 16 KiB, or whose request
--     line is malformed, gets @400@;
--   * a method other than @GET@ gets @405@, an unknown path @404@;
--   * a handler that throws gets @500@;
--   * a client that disconnects before sending its headers gets no reply.
--
-- The query string of the target is ignored when matching the path.
module Hogd.Http
  ( HttpResponse (..)
  , plainResponse
  , HttpServer
  , newHttpServer
  , addRoute
  , startServer
  , tryStartServer
  , serverPort
  , stopServer
  , withHttpServer
    -- * Bind addresses
  , HostPort (..)
  , showHostPort
    -- * Building blocks, exposed for tests
  , serializeResponse
  , parseRequestLine
  , reasonPhrase
  ) where

import Control.Concurrent (ThreadId, forkIOWithUnmask, getNumCapabilities, killThread, threadDelay)
import Control.Concurrent.STM hiding (check)
import Control.Exception
import Control.Monad (forever, unless, void)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Lazy qualified as BL
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as Map
import Data.Word (Word16)
import Foreign.C.Error (Errno (..), eADDRINUSE)
import GHC.IO.Exception (IOException (..))
import GHC.Stack (HasCallStack)
import Hogd.Base.Log (logError, logFlush)
import Hogd.Base.Panic (check, panicIO)
import Network.Socket
import Network.Socket.ByteString (recv, sendAll)
import System.Exit (ExitCode (..))
import System.Posix.Process (exitImmediately)

data HttpResponse = HttpResponse
  { responseStatus :: !Int
  , responseContentType :: !ByteString
  , responseBody :: !ByteString
  }
  deriving (Eq, Show)

-- | A @text/plain@ response.
plainResponse :: Int -> ByteString -> HttpResponse
plainResponse status = HttpResponse status "text/plain"

-- | A numeric host and a port to listen on.  Port 0 asks the kernel for a
-- free port.
data HostPort = HostPort
  { hostPortHost :: !String
  , hostPortPort :: !Word16
  }
  deriving (Eq, Show)

-- | @host:port@, with brackets around an IPv6 host.
showHostPort :: HostPort -> String
showHostPort (HostPort host port)
  | ':' `elem` host = "[" ++ host ++ "]:" ++ show port
  | otherwise = host ++ ":" ++ show port

type RouteHandler = IO HttpResponse

data Running = Running
  { runningSocket :: !Socket
  , runningAcceptor :: !ThreadId
  , runningPort :: !Word16
  }

data ServerState
  = NotStarted
  | Started !Running
  | Stopped

data HttpServer = HttpServer
  { serverRoutes :: !(IORef (Map ByteString RouteHandler))
  , serverState :: !(TVar ServerState)
  , serverConnections :: !(TVar (Map Int Socket))
    -- ^ Connections being served, so that 'stopServer' can close them.
  , serverNextConnection :: !(IORef Int)
  }

newHttpServer :: IO HttpServer
newHttpServer =
  HttpServer <$> newIORef Map.empty <*> newTVarIO NotStarted <*> newTVarIO Map.empty <*> newIORef 0

-- | Serve @GET path@ with the handler.  The path starts with @/@ and is
-- matched exactly; registering a path again replaces its handler.
addRoute :: HasCallStack => HttpServer -> ByteString -> IO HttpResponse -> IO ()
addRoute server path handler = do
  check ("/" `BS.isPrefixOf` path) "a route path starts with '/'"
  atomicModifyIORef' (serverRoutes server) (\routes -> (Map.insert path handler routes, ()))

-- | Listen on the address and serve in the background; returns the port
-- actually bound.
--
-- A listen address that cannot be used comes from the configuration, so it
-- is the operator's problem rather than a bug: the reason is logged and the
-- process exits with failure at once, without unwinding.
startServer :: HasCallStack => HttpServer -> HostPort -> IO Word16
startServer server bindAddr =
  tryStartServer server bindAddr >>= \case
    Right port -> pure port
    Left err -> do
      logError $
        "cannot listen on "
          ++ showHostPort bindAddr
          ++ ": "
          ++ ioe_description err
          ++ ( if ioe_errno err == Just (let Errno n = eADDRINUSE in n)
                 then ". Is another instance already running, or is another service using that port?"
                 else ""
             )
      logFlush
      exitImmediately (ExitFailure 1)
      throwIO err

-- | Like 'startServer', but returns a failure to listen instead of exiting.
-- A host that is not a numeric address is a bug in the caller and panics.
tryStartServer :: HasCallStack => HttpServer -> HostPort -> IO (Either IOException Word16)
tryStartServer server bindAddr = do
  state <- readTVarIO (serverState server)
  case state of
    NotStarted -> pure ()
    _ -> panicIO "an HTTP server is started once"
  addr <- resolveNumeric bindAddr
  backlog <- (5 +) <$> getNumCapabilities
  listened <- try (listenOn addr backlog)
  case listened of
    Left err -> pure (Left err)
    Right sock -> do
      port <- socketPort sock
      acceptor <- mask_ $ forkIOWithUnmask $ \unmask ->
        unmask (acceptLoop server sock) `catch` \(_ :: SomeException) -> pure ()
      atomically $ writeTVar (serverState server) (Started (Running sock acceptor (fromIntegral port)))
      pure (Right (fromIntegral port))

resolveNumeric :: HasCallStack => HostPort -> IO AddrInfo
resolveNumeric bindAddr = do
  let hints =
        defaultHints
          { addrFlags = [AI_NUMERICHOST, AI_NUMERICSERV, AI_PASSIVE]
          , addrSocketType = Stream
          }
  resolved <-
    try (getAddrInfo (Just hints) (Just (hostPortHost bindAddr)) (Just (show (hostPortPort bindAddr))))
  case resolved of
    Right (addr : _) -> pure addr
    Right [] -> panicIO ("Invalid bind address: " ++ showHostPort bindAddr)
    Left (_ :: IOException) -> panicIO ("Invalid bind address: " ++ showHostPort bindAddr)

listenOn :: AddrInfo -> Int -> IO Socket
listenOn addr backlog =
  bracketOnError (socket (addrFamily addr) Stream defaultProtocol) close $ \sock -> do
    setCloseOnExecIfNeeded =<< unsafeFdSocket sock
    case addrAddress addr of
      SockAddrInet6 {} -> setSocketOption sock IPv6Only 1
      _ -> pure ()
    -- An ephemeral port needs no address reuse.
    unless (addressPort (addrAddress addr) == 0) $ setSocketOption sock ReuseAddr 1
    bind sock (addrAddress addr)
    listen sock backlog
    pure sock
  where
    addressPort = \case
      SockAddrInet port _ -> port
      SockAddrInet6 port _ _ _ -> port
      SockAddrUnix _ -> 0

-- | The port the server listens on, or 0 before it is started.
serverPort :: HttpServer -> IO Word16
serverPort server =
  readTVarIO (serverState server) >>= \case
    Started running -> pure (runningPort running)
    _ -> pure 0

-- | Stop accepting, close every connection still in progress, and wait for
-- their handlers to finish.  Idempotent.
stopServer :: HttpServer -> IO ()
stopServer server = do
  previous <- atomically $ do
    state <- readTVar (serverState server)
    writeTVar (serverState server) Stopped
    pure state
  case previous of
    Started running -> do
      killThread (runningAcceptor running)
      close (runningSocket running)
    _ -> pure ()
  -- A connection waiting for the rest of its request sees end of input and
  -- ends without a reply.
  connections <- readTVarIO (serverConnections server)
  mapM_ (\sock -> shutdown sock ShutdownBoth `catch` \(_ :: IOException) -> pure ()) connections
  atomically $ do
    remaining <- readTVar (serverConnections server)
    unless (Map.null remaining) retry

-- | Run an action with a started server, stopping it afterwards.
withHttpServer :: HostPort -> (HttpServer -> IO ()) -> (HttpServer -> Word16 -> IO a) -> IO a
withHttpServer bindAddr configure action =
  bracket newHttpServer stopServer $ \server -> do
    configure server
    port <- startServer server bindAddr
    action server port

acceptLoop :: HttpServer -> Socket -> IO ()
acceptLoop server listener = forever $ do
  -- Masked from the accept until the connection is registered and owned by
  -- its thread, so that it is always closed.  (A blocked accept can still be
  -- interrupted, which is how 'stopServer' ends this loop.)
  accepted <- mask_ $ do
    result <- try (accept listener)
    case result of
      Left (err :: IOException) -> pure (Left err)
      Right (conn, _) -> do
        key <- atomicModifyIORef' (serverNextConnection server) (\n -> (n + 1, n))
        registered <- atomically $ do
          state <- readTVar (serverState server)
          case state of
            Stopped -> pure False
            _ -> do
              modifyTVar' (serverConnections server) (Map.insert key conn)
              pure True
        if not registered
          then close conn
          else
            void $ forkIOWithUnmask $ \unmask ->
              (unmask (handleConnection server conn) `catch` \(_ :: SomeException) -> pure ())
                `finally` do
                  close conn `catch` \(_ :: IOException) -> pure ()
                  atomically $ modifyTVar' (serverConnections server) (Map.delete key)
        pure (Right ())
  case accepted of
    Right () -> pure ()
    -- A failed accept (a connection reset before it was accepted, or no
    -- descriptor to spare) must not end the health endpoint; back off so a
    -- persistent failure does not spin.
    Left _ -> threadDelay 10000

maxRequestHeaderBytes :: Int
maxRequestHeaderBytes = 16 * 1024

handleConnection :: HttpServer -> Socket -> IO ()
handleConnection server conn =
  readRequest conn >>= \case
    Nothing -> pure ()
    Just request -> do
      response <-
        if hasCompleteHeaders request
          then case parseRequestLine (firstLine request) of
            Just (method, target, _version) -> route server method target
            Nothing -> pure badRequest
          else pure badRequest
      sendAll conn (serializeResponse response) `catch` \(_ :: IOException) -> pure ()
  where
    badRequest = plainResponse 400 "Bad Request\n"

-- The request up to the end of its headers, or as much as arrived before the
-- size limit; 'Nothing' if the client went away first.
readRequest :: Socket -> IO (Maybe ByteString)
readRequest conn = go BS.empty
  where
    go request
      | BS.length request >= maxRequestHeaderBytes || hasCompleteHeaders request = pure (Just request)
      | otherwise = do
          chunk <- recv conn 4096 `catch` \(_ :: IOException) -> pure BS.empty
          if BS.null chunk then pure Nothing else go (request <> chunk)

hasCompleteHeaders :: ByteString -> Bool
hasCompleteHeaders request = "\r\n\r\n" `BS.isInfixOf` request || "\n\n" `BS.isInfixOf` request

firstLine :: ByteString -> ByteString
firstLine request =
  let line = BC.takeWhile (/= '\n') request
   in if BC.length line < BC.length request then maybe line id (BS.stripSuffix "\r" line) else line

-- | Split a request line into method, target and version.  It must have
-- exactly two spaces, a non-empty method and target, and name HTTP/1.0 or
-- HTTP/1.1.
parseRequestLine :: ByteString -> Maybe (ByteString, ByteString, ByteString)
parseRequestLine line = case BC.split ' ' line of
  [method, target, version]
    | not (BS.null method)
    , not (BS.null target)
    , version == "HTTP/1.1" || version == "HTTP/1.0" ->
        Just (method, target, version)
  _ -> Nothing

route :: HttpServer -> ByteString -> ByteString -> IO HttpResponse
route server method target
  | method /= "GET" = pure (plainResponse 405 "Method Not Allowed\n")
  | otherwise = do
      routes <- readIORef (serverRoutes server)
      case Map.lookup (BC.takeWhile (/= '?') target) routes of
        Nothing -> pure (plainResponse 404 "Not Found\n")
        Just handler ->
          try handler >>= \case
            Right response -> pure response
            Left err
              -- Being stopped is not a failure of the handler.
              | Just (_ :: SomeAsyncException) <- fromException err -> throwIO err
              | otherwise ->
                  pure . plainResponse 500 . BC.pack $
                    "Internal Server Error: " ++ displayException err ++ "\n"

reasonPhrase :: Int -> ByteString
reasonPhrase = \case
  200 -> "OK"
  201 -> "Created"
  400 -> "Bad Request"
  404 -> "Not Found"
  405 -> "Method Not Allowed"
  418 -> "I'm a groundhog"
  500 -> "Internal Server Error"
  503 -> "Service Unavailable"
  _ -> "Unknown"

-- | The bytes of a response: status line, the three headers every response
-- carries, a blank line, and the body.
serializeResponse :: HttpResponse -> ByteString
serializeResponse (HttpResponse status contentType body) =
  BL.toStrict . toLazyByteString $
    "HTTP/1.1 " <> intDec status <> " " <> byteString (reasonPhrase status) <> "\r\n"
      <> "Content-Type: " <> byteString contentType <> "\r\n"
      <> "Content-Length: " <> intDec (BS.length body) <> "\r\n"
      <> "Connection: close\r\n"
      <> "\r\n"
      <> byteString body
