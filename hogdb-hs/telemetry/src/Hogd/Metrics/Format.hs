-- | Number formatting that matches what the C++ metrics print.
--
-- The Prometheus text the C++ services emit goes through @std::format("{}")@
-- and @std::to_chars@, whose rules differ from Haskell's 'show': the shortest
-- digits that round-trip (the closest such digits when there is a choice),
-- written in fixed or scientific notation, whichever is shorter (fixed on a
-- tie), with an exponent of at least two digits.  A scraper sees these
-- strings as label values (@le@, @quantile@), where a different spelling of
-- the same number is a different series, so they are reproduced exactly.
--
-- The digits are found with exact rational arithmetic rather than
-- 'Numeric.floatToDigits', which does not always return the shortest digits
-- (it prints @1e23@ as @9.999999999999999e22@).  Formatting happens when a
-- histogram is registered and when a scrape is rendered, never on a path
-- that records a sample.
module Hogd.Metrics.Format
  ( formatDouble
  , formatFixed
  , shortestDigits
  ) where

import Data.Bits (testBit)
import Data.List (dropWhileEnd)
import GHC.Float (castDoubleToWord64)

-- | @std::format("{}", x)@ for a double.
formatDouble :: Double -> String
formatDouble x
  | isNaN x = sign ++ "nan"
  | isInfinite x = sign ++ "inf"
  | x == 0 = sign ++ "0"
  | fixedLen <= sciLen = sign ++ fixedDigits ax ds e
  | otherwise = sign ++ sci
  where
    sign = if signBit x then "-" else ""
    ax = abs x
    (ds, e) = shortestDigits ax
    n = length ds
    sciExp = e - 1
    expDigits = let s = show (abs sciExp) in if length s < 2 then '0' : s else s
    sci = case ds of
      d : rest ->
        d : (if null rest then "" else '.' : rest)
          ++ "e"
          ++ (if sciExp < 0 then "-" else "+")
          ++ expDigits
      [] -> "0"
    sciLen = n + (if n > 1 then 1 else 0) + 2 + length expDigits
    fixedLen
      | e <= 0 = 2 - e + n
      | e >= n = e
      | otherwise = n + 1

-- | @std::to_chars(first, last, x, std::chars_format::fixed)@: the shortest
-- round-tripping digits in fixed notation, never an exponent.  The argument
-- must be finite.
formatFixed :: Double -> String
formatFixed x
  | x == 0 = sign ++ "0"
  | otherwise = sign ++ fixedDigits ax ds e
  where
    sign = if signBit x then "-" else ""
    ax = abs x
    (ds, e) = shortestDigits ax

-- Fixed notation for a positive finite value whose shortest digits are @ds@
-- with decimal exponent @e@.  From 2^53 up every double is an integer whose
-- shortest digits may stop short of the units place; charconv then prints
-- the exact value rather than padding the digits with zeros.
fixedDigits :: Double -> String -> Int -> String
fixedDigits ax ds e
  | ax >= 9007199254740992 = show (truncate ax :: Integer)
  | e <= 0 = "0." ++ replicate (negate e) '0' ++ ds
  | e >= n = ds ++ replicate (e - n) '0'
  | otherwise = take e ds ++ "." ++ drop e ds
  where
    n = length ds

signBit :: Double -> Bool
signBit x = testBit (castDoubleToWord64 x) 63

-- | The shortest decimal digits that read back as the given positive finite
-- double, and the decimal exponent @e@ such that the value is
-- @0.d1 d2 ... dn * 10^e@.  When several digit strings of the shortest
-- length round-trip, the one closest to the double is chosen, an even last
-- digit breaking a tie.
shortestDigits :: Double -> (String, Int)
shortestDigits x = go 1
  where
    xr = toRational x
    (mantissa, binaryExponent) = decodeFloat x
    -- The spacing of doubles at x; subnormals share the smallest spacing.
    ulp = 2 ^^ max binaryExponent (-1074) :: Rational
    -- Below a power of two the neighbouring double is half as far away.
    lowerGap
      | mantissa == 2 ^ (52 :: Int) && binaryExponent > -1074 = ulp / 2
      | otherwise = ulp
    low = xr - lowerGap / 2
    high = xr + ulp / 2
    -- A decimal exactly half way to a neighbour reads back as x only when
    -- x's significand is even (round half to even).
    boundsRoundToX = even (truncate (xr / ulp) :: Integer)
    inside v
      | boundsRoundToX = low <= v && v <= high
      | otherwise = low < v && v < high
    -- 10^magnitude <= x < 10^(magnitude + 1)
    magnitude = fixUp (floor (logBase 10 x) :: Int)
    fixUp m
      | 10 ^^ m > xr = fixUp (m - 1)
      | 10 ^^ (m + 1) <= xr = fixUp (m + 1)
      | otherwise = m
    go :: Int -> (String, Int)
    go k =
      let scale = k - 1 - magnitude
          scaled = xr * 10 ^^ scale
          below = floor scaled :: Integer
          neighbours
            | fromInteger below == scaled = [below]
            | otherwise = [below, below + 1]
          candidates = [c | c <- neighbours, inside (fromInteger c / 10 ^^ scale)]
          distance c = abs (fromInteger c - scaled)
          closest = case candidates of
            [a, b]
              | distance a < distance b -> Just a
              | distance b < distance a -> Just b
              | even a -> Just a
              | otherwise -> Just b
            [a] -> Just a
            _ -> Nothing
       in case closest of
            Just c ->
              let str = show c
               in (dropWhileEnd (== '0') str, length str - scale)
            -- Seventeen significant digits always identify a double.
            Nothing -> go (k + 1)

