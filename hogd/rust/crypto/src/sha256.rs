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
/// - `state` must point to 8 writable, aligned `u32`s.
/// - If `nblocks > 0`, `blocks` must point to `nblocks * 64` readable bytes.
///   If `nblocks == 0`, `blocks` may be null.
#[no_mangle]
pub unsafe extern "C" fn sha256_compress_blocks(
    state: *mut u32,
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
    compress256(&mut *state.cast::<[u32; 8]>(), blocks);
}
