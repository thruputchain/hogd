-- | The abstract syntax of the XDR language as the x23 compiler accepts it,
-- and a parser for it.
--
-- The dialect is RFC 4506 with the extensions of @x23/x23c/parse.yy@:
-- @namespace@ blocks, @program@/@version@ definitions with any number of
-- arguments per procedure, anonymous @enum@/@struct@/@union@ types in
-- declarations, digit separators in numbers, and lines starting with @%@
-- that are passed through to the C++ output.  Of the pass-through lines only
-- @%#include "x.hh"@ matters here: it names another specification this one
-- depends on.
module X23.Xdr.Syntax
  ( Spec (..)
  , Definition (..)
  , Value (..)
  , TypeSpec (..)
  , Decl (..)
  , Qual (..)
  , UnionBody (..)
  , UnionArm (..)
  , Program (..)
  , Version (..)
  , Proc (..)
  , parseSpec
  , definitionName
  ) where

import Data.Char (isAlpha, isAlphaNum, isDigit, isHexDigit, isSpace)
import Data.List (isPrefixOf, isSuffixOf, stripPrefix)
import Data.Maybe (mapMaybe)
import Numeric (readHex)

-- | One @.x@ file.
data Spec = Spec
  { specIncludes :: [String]
    -- ^ Base names of the specifications named by @%#include "name.hh"@.
  , specDefs :: [Definition]
  }
  deriving (Eq, Show)

data Definition
  = DConst String Integer
  | DTypedef Decl
  | DEnum String [(String, Value)]
  | DStruct String [Decl]
  | DUnion String UnionBody
  | DProgram Program
  deriving (Eq, Show)

-- | A number, or the name of a constant or enum member.
data Value = VNum Integer | VId String
  deriving (Eq, Show)

data TypeSpec
  = TInt
  | TUInt
  | THyper
  | TUHyper
  | TBool
  | TFloat
  | TDouble
  | TQuadruple
  | TOpaque
  | TString
  | TNamed String
  | TAnonEnum [(String, Value)]
  | TAnonStruct [Decl]
  | TAnonUnion UnionBody
  deriving (Eq, Show)

data Decl
  = Decl
      { declType :: TypeSpec
      , declName :: String
      , declQual :: Qual
      }
  | DeclVoid
  deriving (Eq, Show)

data Qual
  = QScalar
  | QPtr -- ^ @T *x@: optional.
  | QArray Value -- ^ @T x[n]@: fixed length.
  | QVec (Maybe Value) -- ^ @T x\<n\>@: variable length, optionally bounded.
  deriving (Eq, Show)

data UnionBody = UnionBody
  { unionDiscType :: TypeSpec
  , unionDiscName :: String
  , unionArms :: [UnionArm]
  }
  deriving (Eq, Show)

data UnionArm = UnionArm
  { armCases :: [Value]
  , armIsDefault :: Bool
  , armDecl :: Decl
  }
  deriving (Eq, Show)

data Program = Program
  { programName :: String
  , programNumber :: Value
  , programVersions :: [Version]
  }
  deriving (Eq, Show)

data Version = Version
  { versionName :: String
  , versionNumber :: Value
  , versionProcs :: [Proc]
  }
  deriving (Eq, Show)

data Proc = Proc
  { rpcProcName :: String
  , rpcProcNumber :: Value
  , rpcProcArgs :: [TypeSpec]
  , rpcProcResult :: Maybe TypeSpec -- ^ 'Nothing' for @void@.
  }
  deriving (Eq, Show)

definitionName :: Definition -> String
definitionName = \case
  DConst n _ -> n
  DTypedef (Decl _ n _) -> n
  DTypedef DeclVoid -> ""
  DEnum n _ -> n
  DStruct n _ -> n
  DUnion n _ -> n
  DProgram p -> programName p

--------------------------------------------------------------------------------
-- Lexer

data Tok
  = TId String
  | TNum Integer
  | TPunct Char
  | TLiteral String
  deriving (Eq, Show)

data LTok = LTok !Int Tok

lexer :: String -> Either String [LTok]
lexer = go 1 True
  where
    go :: Int -> Bool -> String -> Either String [LTok]
    go _ _ [] = Right []
    go ln _ ('\n' : cs) = go (ln + 1) True cs
    go ln bol (c : cs) | c == ' ' || c == '\t' || c == '\r' || c == '\f' = go ln bol cs
    go ln _ ('/' : '/' : cs) = go ln False (dropWhile (/= '\n') cs)
    go ln _ ('/' : '*' : cs) = blockComment ln cs
    go ln True ('%' : cs) =
      let (line, rest) = break (== '\n') cs
       in (LTok ln (TLiteral line) :) <$> go ln False rest
    go ln _ s@(c : cs)
      | isAlpha c || c == '_' =
          let (word, rest) = span (\x -> isAlphaNum x || x == '_') s
           in (LTok ln (TId word) :) <$> go ln False rest
      | isDigit c || ((c == '+' || c == '-') && startsNumber cs) = do
          (n, rest) <- number ln s
          (LTok ln (TNum n) :) <$> go ln False rest
      | c `elem` ("=;{}<>[]*,:()" :: String) = (LTok ln (TPunct c) :) <$> go ln False cs
      | otherwise = Left ("line " ++ show ln ++ ": unexpected character " ++ show c)

    startsNumber (d : _) = isDigit d
    startsNumber [] = False

    blockComment ln ('*' : '/' : cs) = go ln False cs
    blockComment ln ('\n' : cs) = blockComment (ln + 1) cs
    blockComment ln (_ : cs) = blockComment ln cs
    blockComment ln [] = Left ("line " ++ show ln ++ ": unterminated comment")

    number ln s =
      let (sign, body) = case s of
            '-' : r -> (-1, r)
            '+' : r -> (1, r)
            r -> (1, r)
          isSep x = x == '\'' || x == '_'
       in case body of
            '0' : 'x' : r ->
              let (digits, rest) = span (\x -> isHexDigit x || isSep x) r
               in case readHex (filter (not . isSep) digits) of
                    [(n, "")] -> Right (sign * n, rest)
                    _ -> Left ("line " ++ show ln ++ ": bad hexadecimal number")
            _ ->
              let (digits, rest) = span (\x -> isDigit x || isSep x) body
                  clean = filter (not . isSep) digits
               in if null clean
                    then Left ("line " ++ show ln ++ ": bad number")
                    else Right (sign * read clean, rest)

--------------------------------------------------------------------------------
-- Parser

newtype P a = P {runP :: [LTok] -> Either String (a, [LTok])}

instance Functor P where
  fmap f (P p) = P $ \ts -> case p ts of
    Left e -> Left e
    Right (a, r) -> Right (f a, r)

instance Applicative P where
  pure a = P $ \ts -> Right (a, ts)
  P f <*> P p = P $ \ts -> case f ts of
    Left e -> Left e
    Right (g, r) -> case p r of
      Left e -> Left e
      Right (a, r') -> Right (g a, r')

instance Monad P where
  P p >>= k = P $ \ts -> case p ts of
    Left e -> Left e
    Right (a, r) -> runP (k a) r

perr :: String -> P a
perr msg = P $ \ts -> Left (where_ ts ++ msg)
  where
    where_ (LTok ln t : _) = "line " ++ show ln ++ " (at " ++ showTok t ++ "): "
    where_ [] = "end of input: "

showTok :: Tok -> String
showTok = \case
  TId s -> s
  TNum n -> show n
  TPunct c -> [c]
  TLiteral s -> '%' : s

peek :: P (Maybe Tok)
peek = P $ \ts -> Right (case ts of [] -> Nothing; (LTok _ t : _) -> Just t, ts)

advance :: P ()
advance = P $ \ts -> Right ((), drop 1 ts)

punct :: Char -> P ()
punct c = peek >>= \case
  Just (TPunct d) | c == d -> advance
  _ -> perr ("expected '" ++ [c] ++ "'")

keyword :: String -> P ()
keyword k = peek >>= \case
  Just (TId s) | s == k -> advance
  _ -> perr ("expected '" ++ k ++ "'")

isKeyword :: String -> P Bool
isKeyword k = (== Just (TId k)) <$> peek

reserved :: [String]
reserved =
  [ "const", "struct", "union", "enum", "typedef", "program", "namespace"
  , "bool", "unsigned", "int", "hyper", "float", "double", "quadruple", "void"
  , "version", "switch", "case", "default", "opaque", "string"
  ]

ident :: P String
ident = peek >>= \case
  Just (TId s) | s `notElem` reserved -> s <$ advance
  _ -> perr "expected an identifier"

value :: P Value
value = peek >>= \case
  Just (TNum n) -> VNum n <$ advance
  Just (TId s) | s `notElem` reserved -> VId s <$ advance
  _ -> perr "expected a number or constant name"

-- | Parse the text of a @.x@ file.
parseSpec :: String -> Either String Spec
parseSpec src = do
  toks <- lexer src
  let includes = mapMaybe includeOf [s | LTok _ (TLiteral s) <- toks]
      toks' = [t | t@(LTok _ tok) <- toks, not (isLiteral tok)]
  (defs, rest) <- runP (definitions False) toks'
  case rest of
    [] -> Right (Spec includes defs)
    (LTok ln t : _) -> Left ("line " ++ show ln ++ ": unexpected " ++ showTok t)
  where
    isLiteral (TLiteral _) = True
    isLiteral _ = False

-- @#include "name.hh"@ names the specification @name@.
includeOf :: String -> Maybe String
includeOf line = do
  rest <- stripPrefix "#include" (dropWhile isSpace line)
  let quoted = takeWhile (/= '"') (drop 1 (dropWhile (/= '"') rest))
  if ".hh" `isSuffixOf` quoted && not ("/" `isPrefixOf` quoted)
    then Just (take (length quoted - 3) quoted)
    else Nothing

-- Definitions up to end of input, or up to the '}' closing a namespace.
definitions :: Bool -> P [Definition]
definitions nested = peek >>= \case
  Nothing
    | nested -> perr "unterminated namespace"
    | otherwise -> pure []
  Just (TPunct '}') | nested -> pure []
  Just (TId "namespace") -> do
    advance
    _ <- ident
    punct '{'
    inner <- definitions True
    punct '}'
    (inner ++) <$> definitions nested
  _ -> (:) <$> definition <*> definitions nested

definition :: P Definition
definition = peek >>= \case
  Just (TId "const") -> do
    advance
    name <- ident
    punct '='
    n <- peek >>= \case
      Just (TNum n) -> n <$ advance
      _ -> perr "expected a number"
    punct ';'
    pure (DConst name n)
  Just (TId "typedef") -> do
    advance
    d <- declaration
    punct ';'
    pure (DTypedef d)
  Just (TId "enum") -> do
    advance
    name <- ident
    body <- enumBody
    punct ';'
    pure (DEnum name body)
  Just (TId "struct") -> do
    advance
    name <- ident
    body <- structBody
    punct ';'
    pure (DStruct name body)
  Just (TId "union") -> do
    advance
    name <- ident
    body <- unionBody
    punct ';'
    pure (DUnion name body)
  Just (TId "program") -> DProgram <$> program
  _ -> perr "expected a definition"

enumBody :: P [(String, Value)]
enumBody = do
  punct '{'
  tags <- go
  punct '}'
  pure tags
  where
    go = do
      name <- ident
      punct '='
      v <- value
      peek >>= \case
        Just (TPunct ',') -> do
          advance
          -- A trailing comma is accepted, with a warning, by x23c.
          peek >>= \case
            Just (TPunct '}') -> pure [(name, v)]
            _ -> ((name, v) :) <$> go
        _ -> pure [(name, v)]

structBody :: P [Decl]
structBody = do
  punct '{'
  decls <- go
  punct '}'
  pure decls
  where
    go = do
      d <- voidDeclaration
      punct ';'
      peek >>= \case
        Just (TPunct '}') -> pure [d]
        _ -> (d :) <$> go

unionBody :: P UnionBody
unionBody = do
  keyword "switch"
  punct '('
  t <- scalarType
  name <- ident
  punct ')'
  punct '{'
  arms <- go
  punct '}'
  pure (UnionBody t name arms)
  where
    go = peek >>= \case
      Just (TPunct '}') -> pure []
      _ -> (:) <$> arm <*> go
    arm = do
      cases <- caseList
      isDefault <- isKeyword "default"
      if isDefault
        then do
          advance
          punct ':'
          d <- voidDeclaration
          punct ';'
          pure (UnionArm cases True d)
        else
          if null cases
            then perr "expected 'case' or 'default'"
            else do
              d <- voidDeclaration
              punct ';'
              pure (UnionArm cases False d)
    caseList = do
      isCase <- isKeyword "case"
      if isCase
        then do
          advance
          v <- value
          punct ':'
          (v :) <$> caseList
        else pure []

voidDeclaration :: P Decl
voidDeclaration = do
  isVoid <- isKeyword "void"
  if isVoid then DeclVoid <$ advance else declaration

declaration :: P Decl
declaration = peek >>= \case
  Just (TId "opaque") -> do
    advance
    name <- ident
    peek >>= \case
      Just (TPunct '[') -> do
        advance
        bound <- value
        punct ']'
        pure (Decl TOpaque name (QArray bound))
      Just (TPunct '<') -> Decl TOpaque name . QVec <$> vecBound
      _ -> perr "opaque must be an array or a vector"
  Just (TId "string") -> do
    advance
    name <- ident
    Decl TString name . QVec <$> vecBound
  _ -> do
    t <- typeSpecifier
    peek >>= \case
      Just (TPunct '*') -> do
        advance
        name <- ident
        pure (Decl t name QPtr)
      _ -> do
        name <- ident
        peek >>= \case
          Just (TPunct '[') -> do
            advance
            bound <- value
            punct ']'
            pure (Decl t name (QArray bound))
          Just (TPunct '<') -> Decl t name . QVec <$> vecBound
          _ -> pure (Decl t name QScalar)
  where
    vecBound = do
      punct '<'
      peek >>= \case
        Just (TPunct '>') -> Nothing <$ advance
        _ -> do
          v <- value
          punct '>'
          pure (Just v)

scalarType :: P TypeSpec
scalarType = peek >>= \case
  Just (TId "bool") -> TBool <$ advance
  Just (TId "int") -> TInt <$ advance
  Just (TId "hyper") -> THyper <$ advance
  Just (TId "float") -> TFloat <$ advance
  Just (TId "double") -> TDouble <$ advance
  Just (TId "quadruple") -> TQuadruple <$ advance
  Just (TId "unsigned") -> do
    advance
    peek >>= \case
      Just (TId "int") -> TUInt <$ advance
      Just (TId "hyper") -> TUHyper <$ advance
      -- A bare "unsigned" is accepted, with a warning, as unsigned int.
      _ -> pure TUInt
  Just (TId s) | s `notElem` reserved -> TNamed s <$ advance
  _ -> perr "expected a type"

typeSpecifier :: P TypeSpec
typeSpecifier = peek >>= \case
  Just (TId "enum") -> advance >> TAnonEnum <$> enumBody
  Just (TId "struct") -> advance >> TAnonStruct <$> structBody
  Just (TId "union") -> advance >> TAnonUnion <$> unionBody
  _ -> scalarType

program :: P Program
program = do
  keyword "program"
  name <- ident
  punct '{'
  versions <- many1 "version" version
  punct '}'
  punct '='
  num <- value
  punct ';'
  pure (Program name num versions)

version :: P Version
version = do
  keyword "version"
  name <- ident
  punct '{'
  procs <- untilClose
  punct '}'
  punct '='
  num <- value
  punct ';'
  pure (Version name num procs)
  where
    untilClose = do
      p <- procedure
      peek >>= \case
        Just (TPunct '}') -> pure [p]
        _ -> (p :) <$> untilClose

procedure :: P Proc
procedure = do
  result <- voidOr scalarType
  name <- ident
  punct '('
  isVoid <- isKeyword "void"
  args <- if isVoid then [] <$ advance else argList
  punct ')'
  punct '='
  num <- value
  punct ';'
  pure (Proc name num args result)
  where
    voidOr p = do
      isVoid <- isKeyword "void"
      if isVoid then Nothing <$ advance else Just <$> p
    argList = do
      t <- scalarType
      peek >>= \case
        Just (TPunct ',') -> advance >> (t :) <$> argList
        _ -> pure [t]

many1 :: String -> P a -> P [a]
many1 kw p = do
  x <- p
  more <- isKeyword kw
  if more then (x :) <$> many1 kw p else pure [x]
