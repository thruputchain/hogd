// Wide registers live in contract storage. Cache one page during a call to
// bound guest memory independently of circuit size. Page zero is shared with
// open_session so the input labels need only be submitted once.
use crate::gates;
use thruput_sdk::*;

pub fn key(base: &StorageKey, page: u32) -> StorageKey {
    if page == 0 {
        *base
    } else {
        (b"2pc-page", base, &page).hash().into()
    }
}

pub fn watermark(base: &StorageKey) -> StorageKey {
    (b"2pc-page-count", base).hash().into()
}

pub fn count(base: &StorageKey) -> u32 {
    let k = watermark(base);
    if bytestring_exists(&k) {
        u32::from_le_bytes(bytestring_get_sized(&k))
    } else {
        1
    }
}

struct Cache<'a> {
    base: &'a StorageKey,
    page: u32,
    bytes: [u8; 1024],
    dirty: bool,
    limit: u32,
}

impl Cache<'_> {
    fn flush(&mut self) {
        if self.dirty {
            bytestring_set_exclusive(&key(self.base, self.page), &self.bytes);
            self.dirty = false;
        }
    }

    fn slot(&mut self, index: u16) -> &mut [u8] {
        let page = u32::from(index) / 64;
        if page != self.page {
            self.flush();
            let k = key(self.base, page);
            self.bytes = if bytestring_exists(&k) {
                bytestring_get_sized(&k)
            } else {
                [0; 1024]
            };
            self.page = page;
        }
        let offset = usize::from(index % 64) * 16;
        &mut self.bytes[offset..offset + 16]
    }
}

pub fn run(base: &StorageKey, seed: u128, gate: &mut u64, mut code: &[u8]) {
    let limit = count(base);
    let mut cache = Cache {
        base,
        page: u32::MAX,
        bytes: [0; 1024],
        dirty: false,
        limit,
    };
    while !code.is_empty() {
        let (inst, rest) = code.split_at(7);
        let reg = |i| u16::from_le_bytes([inst[i], inst[i + 1]]);
        let a = gates::label(cache.slot(reg(1)));
        let b = gates::label(cache.slot(reg(3)));
        let value;
        (value, code) = match inst[0] {
            0 => (a ^ b, rest),
            1 => {
                let (table, rest) = rest.split_at(32);
                let value = gates::and(
                    seed,
                    *gate,
                    a,
                    b,
                    [gates::label(&table[..16]), gates::label(&table[16..])],
                );
                *gate = gate.checked_add(1).unwrap();
                (value, rest)
            }
            _ => panic!("invalid wide opcode"),
        };
        let dst = reg(5);
        cache.slot(dst).copy_from_slice(&value.to_le_bytes());
        cache.dirty = true;
        cache.limit = cache.limit.max(u32::from(dst) / 64 + 1);
    }
    cache.flush();
    if limit != cache.limit {
        bytestring_set_exclusive(&watermark(base), &cache.limit.to_le_bytes());
    }
}
