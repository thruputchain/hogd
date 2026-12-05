use sha2::block_api::compress256;

/// Runs the SHA-256 compression function over `nblocks` consecutive 64-byte
/// blocks, updating `state` in place.
///
/// This is the only part of SHA-256 done in Rust: the C++ side
/// (hogd/crypto/sha256.h) keeps the state, buffers partial blocks and pads.
/// sha2 picks SHA-NI on x86_64 and the SHA2 extensions on aarch64 at run time,
/// falling back to portable code.
///
/// # Safety
/// - `state` must point to 8 writable `u32`s.
/// - If `nblocks > 0`, `blocks` must point to `nblocks * 64` readable bytes.
///   If `nblocks == 0`, `blocks` may be null.
#[no_mangle]
pub unsafe extern "C" fn sha256_compress_blocks(
    state: *mut [u32; 8],
    blocks: *const u8,
    nblocks: usize,
) {
    debug_assert!(!state.is_null());
    if nblocks == 0 {
        return;
    }
    debug_assert!(!blocks.is_null());
    // [u8; 64] has alignment 1, so any byte pointer is suitably aligned.
    let blocks =
        core::slice::from_raw_parts(blocks.cast::<[u8; 64]>(), nblocks);
    compress256(&mut *state, blocks);
}

#[cfg(test)]
mod tests {
    use super::*;

    const IV: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c,
        0x1f83d9ab, 0x5be0cd19,
    ];

    #[test]
    fn empty_message_matches_fips_180_4() {
        let mut state = IV;
        let mut block = [0u8; 64];
        block[0] = 0x80;
        unsafe { sha256_compress_blocks(&mut state, block.as_ptr(), 1) };
        assert_eq!(
            state,
            [
                0xe3b0c442, 0x98fc1c14, 0x9afbf4c8, 0x996fb924, 0x27ae41e4,
                0x649b934c, 0xa495991b, 0x7852b855
            ]
        );
    }

    #[test]
    fn zero_blocks_with_null_pointer_is_a_no_op() {
        let mut state = IV;
        unsafe { sha256_compress_blocks(&mut state, core::ptr::null(), 0) };
        assert_eq!(state, IV);
    }
}
