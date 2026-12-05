//! SHA-256 for C++ (hogd/crypto/sha256.h), backed entirely by the sha2 crate.
//!
//! C++ holds the hasher inline as a `Sha256State`, an opaque block of storage
//! the size of `sha2::Sha256`, so hashing needs no allocation. These
//! functions only construct, update, clone, finalize and drop the
//! `sha2::Sha256` in that storage.

use core::mem::{align_of, size_of};
use core::ptr;

use sha2::{Digest, Sha256};

use crate::MessageSpan;

/// Size of `Sha256State`'s storage, in 8-byte words.
pub const SHA256_STATE_WORDS: usize = 13;

/// Storage for one `sha2::Sha256`. Its contents are opaque to C++.
#[repr(C)]
pub struct Sha256State {
    pub words: [u64; SHA256_STATE_WORDS],
}

const _: () = assert!(size_of::<Sha256>() <= size_of::<Sha256State>());
const _: () = assert!(align_of::<Sha256>() <= align_of::<Sha256State>());

unsafe fn hasher<'a>(state: *mut Sha256State) -> &'a mut Sha256 {
    debug_assert!(!state.is_null());
    &mut *state.cast::<Sha256>()
}

/// Constructs a new hasher in `state`.
///
/// # Safety
/// `state` must point to writable storage that holds no live hasher.
#[no_mangle]
pub unsafe extern "C" fn sha256_state_init(state: *mut Sha256State) {
    ptr::write(state.cast::<Sha256>(), Sha256::new());
}

/// Constructs in `dst` a copy of the hasher in `src`.
///
/// # Safety
/// `src` must hold a live hasher; `dst` must point to writable storage that
/// holds no live hasher and does not overlap `src`.
#[no_mangle]
pub unsafe extern "C" fn sha256_state_clone(
    dst: *mut Sha256State,
    src: *const Sha256State,
) {
    let copy = (*src.cast::<Sha256>()).clone();
    ptr::write(dst.cast::<Sha256>(), copy);
}

/// Feeds `data` to the hasher in `state`.
///
/// # Safety
/// `state` must hold a live hasher, and `data` must satisfy
/// `MessageSpan::to_slice`.
#[no_mangle]
pub unsafe extern "C" fn sha256_state_update(
    state: *mut Sha256State,
    data: MessageSpan,
) {
    hasher(state).update(data.to_slice());
}

/// Writes the digest of everything fed to the hasher in `state` to `out`,
/// and resets the hasher, which stays live.
///
/// # Safety
/// `state` must hold a live hasher; `out` must point to 32 writable bytes.
#[no_mangle]
pub unsafe extern "C" fn sha256_state_finalize(
    state: *mut Sha256State,
    out: *mut [u8; 32],
) {
    *out = hasher(state).finalize_reset().into();
}

/// Drops the hasher in `state`.
///
/// # Safety
/// `state` must hold a live hasher, which must not be used afterwards.
#[no_mangle]
pub unsafe extern "C" fn sha256_state_drop(state: *mut Sha256State) {
    ptr::drop_in_place(state.cast::<Sha256>());
}
