{-# LANGUAGE TemplateHaskellQuotes #-}

-- | Locating and compiling the protocol specifications at build time.
module Hogd.Protocol.TH
  ( protocolSpecs
  , protocolDir
  , specClosure
  , execConstants
  , syscallApiConstants
  ) where

import Control.Monad (foldM)
import Data.Char (isDigit, isSpace)
import Data.List (isPrefixOf)
import Language.Haskell.TH
import Language.Haskell.TH.Syntax (addDependentFile)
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
          src <- readUtf8 (dir </> name ++ ".x")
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

readUtf8 :: FilePath -> IO String
readUtf8 path = withFile path ReadMode $ \h -> do
  hSetEncoding h utf8
  s <- hGetContents h
  length s `seq` pure s

-- | The limits hogd's own tree declares next to the protocol
-- (@hogd/xdr/hog_exec_constants.x@).  Network parameters default to them.
execConstants :: Q [Dec]
execConstants = do
  dir <- runIO protocolDir
  xdrFile (dir </> ".." </> "hogd" </> "xdr" </> "hog_exec_constants.x")

-- | @kSyscallApiMajor@ and @kSyscallApiMinor@: the syscall API version this
-- tree implements, read from @syscalls.yaml@ as the C++ build's generator
-- reads it.
syscallApiConstants :: Q [Dec]
syscallApiConstants = do
  dir <- runIO protocolDir
  let path = dir </> "syscalls.yaml"
  addDependentFile path
  ls <- lines <$> runIO (readUtf8 path)
  let body = takeWhile indented (drop 1 (dropWhile (not . ("syscall_api_version:" `isPrefixOf`)) ls))
      indented l = take 1 l == " "
      field name = case [dropWhile isSpace (drop (length name + 1) t) | l <- body, let t = dropWhile isSpace l, (name ++ ":") `isPrefixOf` t] of
        (v : _) | not (null v), all isDigit v -> pure (read v :: Integer)
        _ -> fail (path ++ ": no syscall_api_version." ++ name)
  major <- field "major"
  minor <- field "minor"
  concat <$> mapM constant [("kSyscallApiMajor", major), ("kSyscallApiMinor", minor)]
  where
    constant (name, value) = do
      a <- newName "a"
      pure
        [ SigD (mkName name) (ForallT [PlainTV a SpecifiedSpec] [AppT (ConT ''Num) (VarT a)] (VarT a))
        , ValD (VarP (mkName name)) (NormalB (LitE (IntegerL value))) []
        ]
