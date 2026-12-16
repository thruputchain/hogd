-- | Locating and compiling the protocol specifications at build time.
module Hogd.Protocol.TH
  ( protocolSpecs
  , protocolDir
  , specClosure
  ) where

import Control.Monad (foldM)
import Language.Haskell.TH (Dec, Q, runIO)
import System.Environment (lookupEnv)
import System.FilePath ((</>))
import System.IO
import X23.Xdr.Syntax (parseSpec, specIncludes)
import X23.Xdr.TH (xdrFile)

-- | The directory holding the @.x@ files: @$HOGD_PROTOCOL_DIR@ if set,
-- otherwise the repository's @protocol@ submodule, found relative to this
-- package (cabal compiles a package from its own directory).
protocolDir :: IO FilePath
protocolDir = maybe (".." </> ".." </> "protocol") id <$> lookupEnv "HOGD_PROTOCOL_DIR"

-- | The named specifications and everything they @%#include@, directly or
-- indirectly, each once, dependencies first.
specClosure :: FilePath -> [String] -> IO [String]
specClosure dir = foldM visit []
  where
    visit seen name
      | name `elem` seen = pure seen
      | otherwise = do
          src <- withFile (dir </> name ++ ".x") ReadMode $ \h -> do
            hSetEncoding h utf8
            s <- hGetContents h
            length s `seq` pure s
          deps <- case parseSpec src of
            Left err -> ioError (userError (name ++ ".x: " ++ err))
            Right spec -> pure (specIncludes spec)
          seen' <- foldM visit seen deps
          pure (if name `elem` seen' then seen' else seen' ++ [name])

-- | Compile the named specifications and everything they include.
--
-- All of it lands in one declaration group on purpose.  The specifications
-- lean on C++'s textual inclusion: a file may use a type that only some
-- other file its includer happens to include first defines.  Inside one
-- splice the order of declarations does not matter, so that works here too
-- without recording who really depends on whom.
protocolSpecs :: [String] -> Q [Dec]
protocolSpecs roots = do
  dir <- runIO protocolDir
  specs <- runIO (specClosure dir roots)
  concat <$> mapM (\name -> xdrFile (dir </> name ++ ".x")) specs
