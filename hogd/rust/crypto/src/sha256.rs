//! SHA-256 compression for C++ (hogd/crypto/sha256.h), from the sha2 crate.
//!
//! C++ keeps the hash state, buffers partial blocks and pads the message.
//! Only the compression function crosses the FFI, so a short message costs
//! one call. sha2 picks SHA-NI on x86_64 and the SHA2 extensions on aarch64
//! at run time.

use sha2::block_api::compress256;

/// Applies the SHA-256 compression function to `state` for each of the
/// `block_count` consecutive 64-byte blocks at `blocks`.
///
/// # Safety
/// `state` must point to the 8 state words, and `blocks` to
/// `64 * block_count` readable bytes that do not overlap `state`.
#[no_mangle]
pub unsafe extern "C" fn sha256_compress(
    state: *mut [u32; 8],
    blocks: *const u8,
    block_count: usize,
) {
    let blocks =
        core::slice::from_raw_parts(blocks.cast::<[u8; 64]>(), block_count);
    compress256(&mut *state, blocks);
}
