{-# LANGUAGE TemplateHaskell #-}

-- | What this build is: the version and commit of the hogd tree, and the
-- protocol token peers compare at introduction (@hogd/version.h@).
module Hogd.Protocol.Version
  ( hogdVersion
  , hogdCommit
  , protocolCommit
  , kHogdProtocol
  , kHogdProtocolLen
  , protocolText
  ) where

import Data.ByteString (ByteString)
import Data.ByteString.Char8 qualified as BC
import Hogd.Protocol.TH (gitCommitOf, hogdVersionString, protocolDir)
import Language.Haskell.TH (runIO, stringE)
import System.FilePath ((</>))

-- | The release version: @$HOGD_DISTRIBUTION_VERSION@ at build time, or the
-- version the top-level CMake project declares.
hogdVersion :: String
hogdVersion = $(hogdVersionString >>= stringE)

-- | The commit of the hogd tree this was built from, or @unknown@.
hogdCommit :: String
hogdCommit = $(runIO protocolDir >>= \dir -> gitCommitOf (dir </> "..") >>= stringE)

-- | The commit of the protocol submodule this was built from, or @unknown@.
protocolCommit :: String
protocolCommit = $(runIO protocolDir >>= gitCommitOf >>= stringE)

-- | The width of the protocol token: @typedef opaque ProtocolCommit[20]@.
kHogdProtocolLen :: Int
kHogdProtocolLen = 20

-- | The protocol token: @hogp/@ and as much of the protocol commit as fits,
-- padded with underscores.  Two nodes interoperate only if their tokens are
-- equal.
kHogdProtocol :: ByteString
kHogdProtocol = BC.pack (take kHogdProtocolLen (prefix ++ take (kHogdProtocolLen - length prefix) protocolCommit ++ repeat '_'))
  where
    prefix = "hogp/"

-- | A token as text, for logs.
protocolText :: ByteString -> String
protocolText = BC.unpack
