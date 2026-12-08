//! EMP MITCCRH<1> uses one AES key per AND, with distinct linear maps
//! for its two halves. The start point is public and independent of delta.
use aes::{
    cipher::{BlockEncrypt, KeyInit},
    Aes128,
};

pub type Label = u128;

fn hash(cipher: &Aes128, mapped: Label) -> Label {
    let mut block = mapped.to_le_bytes().into();
    cipher.encrypt_block(&mut block);
    Label::from_le_bytes(block.into()) ^ mapped
}

pub fn and(
    seed: Label,
    index: u64,
    a: Label,
    b: Label,
    table: [Label; 2],
) -> Label {
    let key = seed ^ ((index as Label) << 64);
    let cipher = Aes128::new(&key.to_le_bytes().into());
    let a_hi = a >> 64;
    let b_lo = b as u64 as Label;
    let mapped_a = ((a ^ a_hi) << 64) | a_hi;
    let mapped_b = (b_lo << 64) | (b_lo ^ (b >> 64));
    let left_mask = 0u128.wrapping_sub(a & 1);
    let right_mask = 0u128.wrapping_sub(b & 1);
    hash(&cipher, mapped_a)
        ^ hash(&cipher, mapped_b)
        ^ (left_mask & table[0])
        ^ (right_mask & (table[1] ^ a))
}

pub fn label(bytes: &[u8]) -> Label {
    Label::from_le_bytes(bytes.try_into().expect("label length"))
}

/// Public bytecode: XOR (0) or AND (1), lhs, rhs, destination. AND is
/// followed by two 16-byte tables. Registers hold active labels only.
pub fn run(
    seed: Label,
    next_and: &mut u64,
    registers: &mut [Label; 64],
    mut code: &[u8],
) {
    while !code.is_empty() {
        let (instruction, rest) = code.split_at(4);
        let [op, lhs, rhs, dst]: [u8; 4] = instruction.try_into().unwrap();
        let a = registers[lhs as usize];
        let b = registers[rhs as usize];
        let value;
        (value, code) = match op {
            0 => (a ^ b, rest),
            1 => {
                let (table, tail) = rest.split_at(32);
                let value = and(
                    seed,
                    *next_and,
                    a,
                    b,
                    [label(&table[..16]), label(&table[16..])],
                );
                *next_and =
                    next_and.checked_add(1).expect("gate index overflow");
                (value, tail)
            }
            _ => panic!("unknown instruction"),
        };
        registers[dst as usize] = value;
    }
}
