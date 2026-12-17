use std::ffi::{CStr, c_char};
use std::path::Path;

use ramdb::{Config, Database};

/// Minimal build-experiment smoke probe: opens a Rust ramdb instance in `dir_path`,
/// writes `(key, tag, val)` with `put_tagged`, syncs, verifies `get_tagged` before
/// and after reopen, and writes the committed exclusive LSN to `*out_lsn`.
///
/// Returns 0 on success, or a negative error code on failure.
///
/// # Safety
/// - `dir_path` must be a valid NUL-terminated UTF-8 C string.
/// - `key_ptr` must be valid for `key_len` bytes (`key_len > 0`).
/// - If `val_len > 0`, `val_ptr` must be valid for `val_len` bytes.
/// - `out_lsn` must be a valid writable pointer to a `u64`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_smoke_roundtrip(
    dir_path: *const c_char,
    key_ptr: *const u8,
    key_len: usize,
    tag: u8,
    val_ptr: *const u8,
    val_len: usize,
    out_lsn: *mut u64,
) -> i32 {
    if dir_path.is_null()
        || key_ptr.is_null()
        || key_len == 0
        || out_lsn.is_null()
    {
        return -1;
    }
    if val_len > 0 && val_ptr.is_null() {
        return -1;
    }
    let Ok(dir_str) = (unsafe { CStr::from_ptr(dir_path) }).to_str() else {
        return -2;
    };
    let key = unsafe { std::slice::from_raw_parts(key_ptr, key_len) };
    let val = if val_len == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(val_ptr, val_len) }
    };

    let dir = Path::new(dir_str);
    let cfg = Config {
        initial_buckets: 256,
        lock_shards: 16,
        write_heads: 2,
        compaction_threads: 1,
        full_fsync: false,
        ..Config::default()
    };

    let lsn = {
        let Ok(mut db) = Database::open(dir, cfg.clone()) else {
            return -3;
        };
        if db.put_tagged(key, tag, val).is_err() {
            return -4;
        }
        let Ok(lsn) = db.sync() else {
            return -5;
        };
        if db.get_tagged(key) != Some((tag, val.to_vec())) {
            return -6;
        }
        lsn
    };

    let Ok(reopened) = Database::open(dir, cfg) else {
        return -7;
    };
    if reopened.get_tagged(key) != Some((tag, val.to_vec())) {
        return -8;
    }
    unsafe {
        *out_lsn = lsn;
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CString;

    #[test]
    fn smoke_roundtrip_preserves_tag_and_value() {
        let dir = std::env::temp_dir().join(format!(
            "ramdb_ffi_smoke_unit_{}_{:?}",
            std::process::id(),
            std::thread::current().id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        let c_dir = CString::new(dir.to_str().unwrap()).unwrap();
        let key = b"B01234567890123456789012345678901";
        let val = b"smoke-value";
        let mut lsn = 0u64;
        let rc = unsafe {
            ramdb_ffi_smoke_roundtrip(
                c_dir.as_ptr(),
                key.as_ptr(),
                key.len(),
                7,
                val.as_ptr(),
                val.len(),
                &mut lsn,
            )
        };
        let _ = std::fs::remove_dir_all(&dir);
        assert_eq!(rc, 0);
        assert_eq!(lsn, 1);
    }
}
