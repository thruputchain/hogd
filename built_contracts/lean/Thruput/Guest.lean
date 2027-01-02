import Thruput.Host

/-! `Host` on the RV32 VM. The externs are in `runtime/runtime.c`. -/

namespace Thruput.Guest

instance : Nonempty Address := ⟨⟨⟨.replicate addressSize 0⟩, rfl⟩⟩

@[extern "guest_sender"] private opaque sender : BaseIO Address
/-- Storage keys are `sha256(tag ‖ owner)`; `tag` is unique to a kind of slot. -/
@[extern "guest_read"] private opaque read (tag : UInt8) (owner : @& ByteArray) : BaseIO UInt64
@[extern "guest_claim"] private opaque claim (tag : UInt8) (owner : @& ByteArray)
  (value : UInt64) : BaseIO Unit
@[extern "guest_credit"] private opaque credit (tag : UInt8) (owner : @& ByteArray)
  (amount : UInt64) : BaseIO Unit
@[extern "guest_debit"] private opaque debit (tag : UInt8) (owner : @& ByteArray)
  (amount : UInt64) : BaseIO Unit
@[extern "guest_revert"] private opaque revert : BaseIO Unit

/-- Ends the call as malformed. -/
@[extern "guest_fault"] opaque fault : BaseIO Unit
@[extern "guest_calldata"] opaque calldata : BaseIO ByteArray
/-- Ends the call, returning `data`. -/
@[extern "guest_return"] opaque ret (data : @& ByteArray) : BaseIO Unit

private def tag : Slot → UInt8
  | .supply => 0
  | .balance _ => 1

private def owner : Slot → ByteArray
  | .supply => .empty
  | .balance a => a.val

instance : Host BaseIO where
  sender := sender
  read s := read (tag s) (owner s)
  claim s v := claim (tag s) (owner s) v
  credit s v := credit (tag s) (owner s) v
  debit s v := debit (tag s) (owner s) v
  revert := revert

end Thruput.Guest
