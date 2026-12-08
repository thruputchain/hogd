use crate::{gates, pages, PrivateInference};
use thruput_sdk::*;

pub struct Evaluator;

// A session belongs to the calling wallet. The transcript hash chain
// binds the ordered chunks at open; a zero successor marks the last one.
fn keys(nonce: u64) -> (StorageKey, StorageKey) {
    let owner = get_caller();
    let header = (b"2pc-header", &owner, &nonce).hash().into();
    let wires = (b"2pc-wires", &owner, &nonce).hash().into();
    (header, wires)
}

#[contract]
impl PrivateInference for Evaluator {
    fn open_session(
        nonce: u64,
        seed: &[u8; 16],
        root: &[u8; 32],
        inputs: &[u8],
    ) {
        let (header, wires) = keys(nonce);
        assert!(!bytestring_exists(&header) && *root != [0; 32]);
        assert!(inputs.len() <= 1024 && inputs.len() % 16 == 0);
        let mut state = [0u8; 60];
        state[..16].copy_from_slice(seed);
        state[16..48].copy_from_slice(root);
        let mut page = [0u8; 1024];
        page[..inputs.len()].copy_from_slice(inputs);
        bytestring_set_exclusive(&header, &state);
        bytestring_set_exclusive(&wires, &page);
    }

    fn evaluate_chunk(nonce: u64, cursor: u32, next: &[u8; 32], code: &[u8]) {
        let (header, wires) = keys(nonce);
        let mut state = bytestring_get_sized::<60>(&header);
        assert_eq!(
            cursor,
            u32::from_le_bytes(state[48..52].try_into().unwrap())
        );
        assert!(state[16..48] != [0; 32] && !code.is_empty());
        let digest = (b"2pc-chunk", next, code).hash();
        assert_eq!(&state[16..48], digest.as_ref());
        let mut page = bytestring_get_sized::<1024>(&wires);
        let mut registers = [0u128; 64];
        for (reg, bytes) in registers.iter_mut().zip(page.chunks_exact(16)) {
            *reg = gates::label(bytes);
        }
        let mut gate = u64::from_le_bytes(state[52..].try_into().unwrap());
        gates::run(gates::label(&state[..16]), &mut gate, &mut registers, code);
        for (reg, bytes) in registers.iter().zip(page.chunks_exact_mut(16)) {
            bytes.copy_from_slice(&reg.to_le_bytes());
        }
        state[16..48].copy_from_slice(next);
        state[48..52]
            .copy_from_slice(&cursor.checked_add(1).unwrap().to_le_bytes());
        state[52..].copy_from_slice(&gate.to_le_bytes());
        bytestring_set_exclusive(&wires, &page);
        bytestring_set_exclusive(&header, &state);
    }

    fn evaluate_wide(nonce: u64, cursor: u32, next: &[u8; 32], code: &[u8]) {
        let (header, wires) = keys(nonce);
        let mut state = bytestring_get_sized::<60>(&header);
        assert_eq!(
            cursor,
            u32::from_le_bytes(state[48..52].try_into().unwrap())
        );
        assert!(state[16..48] != [0; 32] && !code.is_empty());
        let digest = (b"2pc-wide", next, code).hash();
        assert_eq!(&state[16..48], digest.as_ref());
        let mut gate = u64::from_le_bytes(state[52..].try_into().unwrap());
        pages::run(&wires, gates::label(&state[..16]), &mut gate, code);
        state[16..48].copy_from_slice(next);
        state[48..52]
            .copy_from_slice(&cursor.checked_add(1).unwrap().to_le_bytes());
        state[52..].copy_from_slice(&gate.to_le_bytes());
        bytestring_set_exclusive(&header, &state);
    }

    fn wide_result(nonce: u64, register: u32) -> [u8; 16] {
        assert!(register <= u32::from(u16::MAX));
        let (header, wires) = keys(nonce);
        let state = bytestring_get_sized::<60>(&header);
        assert_eq!(state[16..48], [0; 32]);
        assert_ne!(state[52..], u64::MAX.to_le_bytes());
        let page =
            bytestring_get_sized::<1024>(&pages::key(&wires, register / 64));
        let offset = (register % 64) as usize * 16;
        page[offset..offset + 16].try_into().unwrap()
    }

    fn page_count(nonce: u64) -> u32 {
        let (header, wires) = keys(nonce);
        assert!(bytestring_exists(&header));
        pages::count(&wires)
    }

    fn clear_pages(nonce: u64, count: u32) {
        assert!(count > 0 && count <= 16);
        let (header, wires) = keys(nonce);
        assert!(bytestring_exists(&header));
        // Invalidate continuation before discarding any intermediate labels.
        let mut state = bytestring_get_sized::<60>(&header);
        state[16..48].fill(0);
        state[52..].copy_from_slice(&u64::MAX.to_le_bytes());
        bytestring_set_exclusive(&header, &state);
        let end = pages::count(&wires);
        let start = end.saturating_sub(count).max(1);
        for page in start..end {
            let k = pages::key(&wires, page);
            if bytestring_exists(&k) {
                delete(&k, true);
            }
        }
        bytestring_set_exclusive(
            &pages::watermark(&wires),
            &start.to_le_bytes(),
        );
    }

    fn status(nonce: u64) -> u32 {
        let state = bytestring_get_sized::<60>(&keys(nonce).0);
        u32::from_le_bytes(state[48..52].try_into().unwrap())
    }

    fn result(nonce: u64, register: u32) -> [u8; 16] {
        assert!(register < 64);
        let (header, wires) = keys(nonce);
        let state = bytestring_get_sized::<60>(&header);
        assert_eq!(state[16..48], [0; 32]);
        assert_ne!(state[52..], u64::MAX.to_le_bytes());
        let page = bytestring_get_sized::<1024>(&wires);
        let start = register as usize * 16;
        page[start..start + 16].try_into().unwrap()
    }

    fn close_session(nonce: u64) {
        let (header, wires) = keys(nonce);
        if !bytestring_exists(&header) {
            return;
        }
        assert_eq!(pages::count(&wires), 1);
        let count_key = pages::watermark(&wires);
        if bytestring_exists(&count_key) {
            delete(&count_key, true);
        }
        delete(&header, true);
        delete(&wires, true);
    }
}
