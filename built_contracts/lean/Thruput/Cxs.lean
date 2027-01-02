import Thruput.Host

/-! The parts of CXS (`x23/x23/serialize_cxs.h`) the token's calls use. -/

namespace Thruput.Cxs

/-- The address at the start of `data`. -/
def address? (data : ByteArray) : Option Address :=
  let bytes := data.extract 0 addressSize
  if h : bytes.size = addressSize then some ⟨bytes, h⟩ else none

private def littleEndian (data : ByteArray) (start : Nat) : Nat → UInt64
  | 0 => 0
  | n + 1 => (littleEndian data (start + 1) n <<< 8) ||| (data.get! start).toUInt64

/-- The unsigned integer that fills `data` from `start` to its end. Rejects
encodings longer than the value needs. -/
def uint? (data : ByteArray) (start : Nat) : Option UInt64 :=
  if data.size ≤ start then none else
  let header := data.get! start
  let width := data.size - start - 1
  let wide (bytes : Nat) (shorterMax : UInt64) : Option UInt64 :=
    let value := littleEndian data (start + 1) bytes
    if width = bytes ∧ shorterMax < value then some value else none
  if header ≤ 62 then if width = 0 then some header.toUInt64 else none
  else if header = 0x3F then wide 1 62
  else if header = 0x7F then wide 2 0xFF
  else if header = 0xBF then wide 4 0xFFFF
  else if header = 0xFF then wide 8 0xFFFFFFFF
  else none

private def pushLittleEndian (out : ByteArray) (value : UInt64) : Nat → ByteArray
  | 0 => out
  | n + 1 => pushLittleEndian (out.push value.toUInt8) (value >>> 8) n

def encodeUInt (value : UInt64) : ByteArray :=
  let wide (header : UInt8) (bytes : Nat) :=
    pushLittleEndian (ByteArray.empty.push header) value bytes
  if value ≤ 62 then ByteArray.empty.push value.toUInt8
  else if value ≤ 0xFF then wide 0x3F 1
  else if value ≤ 0xFFFF then wide 0x7F 2
  else if value ≤ 0xFFFFFFFF then wide 0xBF 4
  else wide 0xFF 8

-- The boundaries between widths, against `uint?`.
#guard [0, 62, 63, 0xFF, 0x100, 0xFFFF, 0x10000, 0xFFFFFFFF, 0x100000000, 0xFFFFFFFFFFFFFFFF].all
  fun v => uint? (encodeUInt v) 0 = some v
#guard uint? ⟨#[0x3F, 62]⟩ 0 = none
#guard uint? ⟨#[5, 0]⟩ 0 = none
#guard uint? ⟨#[0x7F, 1]⟩ 0 = none

end Thruput.Cxs
