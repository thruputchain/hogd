import Thruput.Cxs
import Thruput.Guest
import Token.Contract

/-! The deployed entry point: method dispatch, calldata and return values. -/

namespace Token
open Thruput

@[inline] private def orFault (args : Option α) (run : α → BaseIO Unit) : BaseIO Unit :=
  match args with
  | some a => run a
  | none => Guest.fault

/-- Method IDs are the first 8 bytes of `sha256("LeanToken::1::<method>")`,
big-endian. -/
@[export contract_main]
def main (method : UInt64) : BaseIO Unit := do
  let data ← Guest.calldata
  if method = 0x9cd548c94bacf378 then -- init(supply)
    orFault (Cxs.uint? data 0) fun supply => init supply
  else if method = 0x8f904f474e9a04d3 then -- transfer(to, amount)
    orFault (Cxs.address? data) fun to =>
      orFault (Cxs.uint? data addressSize) fun amount => transfer to amount
  else if method = 0x307bca3aebe116c5 then -- balance_of(owner)
    orFault (if data.size = addressSize then Cxs.address? data else none) fun owner => do
      Guest.ret (Cxs.encodeUInt (← balanceOf owner))
  else if method = 0x2b3ea2fa441d6b43 then -- total_supply()
    if data.size = 0 then
      Guest.ret (Cxs.encodeUInt (← totalSupply))
    else
      Guest.fault
  else
    Guest.fault
  Guest.ret .empty

end Token
