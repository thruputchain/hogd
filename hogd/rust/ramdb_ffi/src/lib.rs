//! C FFI bindings exposing Rust `ramdb` to C++ `hog_db`.
//!
//! All `extern "C"` entry points are designed for `panic = "abort"` (matching
//! `unified_lib`) and validate pointers/arguments explicitly so invalid caller
//! input returns [`RamdbStatus::InvalidArg`] instead of triggering UB.

use std::cell::RefCell;
use std::ffi::{CStr, OsStr, c_char, c_void};
use std::mem::ManuallyDrop;
use std::os::unix::ffi::OsStrExt;
use std::path::Path;
use std::ptr;
use std::sync::Mutex;

use ramdb::live::{LatestReader, ParallelWriter};
use ramdb::{
    Config, DEFAULT_MAX_ITEM_BYTES, Database, Error, ReadOnlyDatabase,
    SnapshotHandle, SnapshotStats, TornTailReason,
};

/// Status code returned by `ramdb_ffi` C API functions.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RamdbStatus {
    /// Operation succeeded.
    Ok = 0,
    /// Key or target LSN was not found.
    NotFound = 1,
    /// Stored 1-byte record tag or value byte length did not match expectations.
    TypeMismatch = 2,
    /// Key/value pair exceeds `max_item_bytes`.
    TooBig = 3,
    /// Memory allocation or capacity limit exceeded.
    NoMemory = 4,
    /// Generic internal failure.
    Internal = 5,
    /// Underlying filesystem or OS I/O error.
    Io = 6,
    /// On-disk WAL or snapshot corruption detected.
    Corruption = 7,
    /// Exclusive operation already in progress.
    Busy = 8,
    /// Database handle was poisoned by an aborted dirty epoch or partial batch.
    Poisoned = 9,
    /// Invalid pointer, argument, or configuration parameter.
    InvalidArg = 10,
    /// Database directory is locked by another handle or process.
    Locked = 11,
}

/// Owned byte buffer allocated by Rust and freed via [`ramdb_ffi_bytes_free`].
///
/// For empty values, `ptr` is null, `len == 0`, and `cap == 0`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct RamdbOwnedBytes {
    /// Pointer to heap allocation (null when `cap == 0`).
    pub ptr: *mut u8,
    /// Number of initialized value bytes.
    pub len: usize,
    /// Allocation capacity passed back to `Vec::from_raw_parts`.
    pub cap: usize,
}

/// Configuration options for opening a Rust `ramdb` database from C++.
///
/// Passing a null `opts` pointer selects `ramdb::Config::default()` for every
/// field (including `full_fsync = true`). When a non-null struct is passed,
/// zero numeric fields select `ramdb::Config::default()` while `full_fsync` is
/// always applied verbatim (so a zero-initialized struct sets
/// `full_fsync = false` on macOS).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct RamdbOpenOptions {
    /// Initial bucket capacity hint (`0` = default).
    pub initial_buckets: usize,
    /// WAL file rollover threshold in bytes (`0` = default).
    pub wal_file_threshold: u64,
    /// On macOS, `true` uses `F_FULLFSYNC` and `false` uses `fsync(2)`.
    /// Ignored on Linux, which always uses `fdatasync(2)`.
    pub full_fsync: bool,
}

/// Opaque handle to a scoped `ramdb::live::ParallelWriter` valid only for the
/// duration of a [`ramdb_ffi_apply_parallel`] callback.
pub struct RamdbParallelWriter {
    _private: [u8; 0],
}

/// Callback invoked by [`ramdb_ffi_apply_parallel`] with a scoped parallel
/// writer handle. All worker threads using `pw` must finish before this
/// callback returns, and the callback must not unwind across FFI (`noexcept`).
pub type RamdbApplyCallback = Option<
    unsafe extern "C" fn(
        pw: *const RamdbParallelWriter,
        ctx: *mut c_void,
    ) -> RamdbStatus,
>;

/// C callback invoked during live or read-only scans.
///
/// The callback executes while holding a shard read lock and must not re-enter
/// `ramdb` or unwind across FFI (`noexcept`).
pub type RamdbScanCallback = Option<
    unsafe extern "C" fn(
        ctx: *mut c_void,
        key_ptr: *const u8,
        key_len: usize,
        tag: u8,
        val_ptr: *const u8,
        val_len: usize,
    ),
>;

struct WriterInner {
    db: Database,
    pending_snapshot: Option<SnapshotHandle>,
    consecutive_snapshot_failures: u64,
    pending_notice: Option<(bool, String)>,
}

impl WriterInner {
    fn new(db: Database) -> Self {
        Self {
            db,
            pending_snapshot: None,
            consecutive_snapshot_failures: 0,
            pending_notice: None,
        }
    }

    fn record_snapshot_result(&mut self, res: ramdb::Result<SnapshotStats>) {
        match res {
            Ok(_) => {
                if self.consecutive_snapshot_failures > 0 {
                    let prior = self.consecutive_snapshot_failures;
                    self.consecutive_snapshot_failures = 0;
                    self.pending_notice = Some((
                        false,
                        format!(
                            "ramdb async snapshot recovered after {prior} consecutive failure(s)"
                        ),
                    ));
                }
            }
            Err(err) => {
                self.consecutive_snapshot_failures += 1;
                let count = self.consecutive_snapshot_failures;
                if count.is_power_of_two() || count.is_multiple_of(64) {
                    self.pending_notice = Some((
                        true,
                        format!(
                            "ramdb async snapshot failed (consecutive={count}): {err}"
                        ),
                    ));
                }
            }
        }
    }

    fn reap_finished_snapshot(&mut self) {
        if self
            .pending_snapshot
            .as_ref()
            .is_some_and(SnapshotHandle::is_finished)
            && let Some(handle) = self.pending_snapshot.take()
        {
            let res = handle.wait();
            self.record_snapshot_result(res);
        }
    }

    fn drain_snapshot(&mut self) {
        if let Some(handle) = self.pending_snapshot.take() {
            let res = handle.wait();
            self.record_snapshot_result(res);
        }
    }
}

/// Opaque owning handle for a writable `ramdb::Database`.
///
/// Serializes writer/coordinator operations behind an internal mutex so C++
/// callers cannot violate Rust's `&mut Database` aliasing rules. Concurrent
/// readers should use [`RamdbLatestReader`], which never locks this mutex.
pub struct RamdbWriter {
    inner: Mutex<WriterInner>,
}

/// Opaque cloneable handle for concurrent live (uncommitted-inclusive) reads.
///
/// Backed by `ramdb::live::LatestReader`; never acquires [`RamdbWriter`]'s
/// mutex and holds no `WalWriter` or `DirLock`.
pub struct RamdbLatestReader {
    reader: LatestReader,
}

/// Opaque read-only handle opened at an exact historical LSN.
pub struct RamdbReadOnly {
    db: ReadOnlyDatabase,
}

thread_local! {
    static LAST_ERROR: RefCell<String> = const { RefCell::new(String::new()) };
}

fn clear_last_error() {
    LAST_ERROR.with(|slot| slot.borrow_mut().clear());
}

fn set_last_error(msg: String) {
    LAST_ERROR.with(|slot| *slot.borrow_mut() = msg);
}

fn map_error(err: Error) -> RamdbStatus {
    match &err {
        Error::LsnNotRecoverable { .. } => {
            set_last_error(err.to_string());
            RamdbStatus::NotFound
        }
        Error::Busy => {
            clear_last_error();
            RamdbStatus::Busy
        }
        Error::TooBig { .. } => {
            set_last_error(err.to_string());
            RamdbStatus::TooBig
        }
        Error::NoMemory => {
            set_last_error(err.to_string());
            RamdbStatus::NoMemory
        }
        Error::Io(_) => {
            set_last_error(err.to_string());
            RamdbStatus::Io
        }
        Error::Corruption { .. } | Error::UnsupportedVersion { .. } => {
            set_last_error(err.to_string());
            RamdbStatus::Corruption
        }
        Error::Poisoned => {
            set_last_error(err.to_string());
            RamdbStatus::Poisoned
        }
        Error::InvalidArgument(_) => {
            set_last_error(err.to_string());
            RamdbStatus::InvalidArg
        }
        Error::Locked => {
            set_last_error(err.to_string());
            RamdbStatus::Locked
        }
        _ => {
            set_last_error(err.to_string());
            RamdbStatus::Internal
        }
    }
}

fn vec_to_owned_bytes(v: Vec<u8>) -> RamdbOwnedBytes {
    if v.is_empty() {
        return RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
    }
    let mut v = ManuallyDrop::new(v);
    RamdbOwnedBytes {
        ptr: v.as_mut_ptr(),
        len: v.len(),
        cap: v.capacity(),
    }
}

fn config_from_options(opts: Option<&RamdbOpenOptions>) -> Config {
    let mut cfg = Config {
        max_item_bytes: DEFAULT_MAX_ITEM_BYTES,
        ..Config::default()
    };
    if let Some(o) = opts {
        if o.initial_buckets > 0 {
            cfg.initial_buckets = o.initial_buckets;
        }
        if o.wal_file_threshold > 0 {
            cfg.wal_file_threshold = o.wal_file_threshold;
        }
        cfg.full_fsync = o.full_fsync;
    }
    cfg
}

unsafe fn path_from_cstr<'a>(
    dir_path: *const c_char,
) -> Result<&'a Path, RamdbStatus> {
    if dir_path.is_null() {
        return Err(RamdbStatus::InvalidArg);
    }
    let bytes = unsafe { CStr::from_ptr(dir_path) }.to_bytes();
    if bytes.is_empty() {
        return Err(RamdbStatus::InvalidArg);
    }
    Ok(Path::new(OsStr::from_bytes(bytes)))
}

unsafe fn slice_from_raw<'a>(
    ptr: *const u8,
    len: usize,
) -> Result<&'a [u8], RamdbStatus> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        return Err(RamdbStatus::InvalidArg);
    }
    Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
}

/// Free a [`RamdbOwnedBytes`] previously returned by `ramdb_ffi`.
///
/// # Safety
/// `bytes` must have been produced by a `ramdb_ffi` call and must not be freed
/// more than once.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_bytes_free(bytes: RamdbOwnedBytes) {
    if !bytes.ptr.is_null() && bytes.cap > 0 {
        unsafe {
            let _ = Vec::from_raw_parts(bytes.ptr, bytes.len, bytes.cap);
        }
    }
}

/// Returns and clears the thread-local error message recorded by the most
/// recent failing `ramdb_ffi` call on the calling thread.
///
/// The returned buffer must be freed with [`ramdb_ffi_bytes_free`]. Returns an
/// empty buffer (`len == 0`) when no error message is recorded.
#[unsafe(no_mangle)]
pub extern "C" fn ramdb_ffi_last_error_message() -> RamdbOwnedBytes {
    let msg = LAST_ERROR.with(|slot| std::mem::take(&mut *slot.borrow_mut()));
    vec_to_owned_bytes(msg.into_bytes())
}

/// Returns `true` if a key/value pair fits within `DEFAULT_MAX_ITEM_BYTES`.
#[unsafe(no_mangle)]
pub extern "C" fn ramdb_ffi_item_fits(key_len: usize, val_len: usize) -> bool {
    ramdb::format::item_fits(key_len, val_len, DEFAULT_MAX_ITEM_BYTES)
}

/// Open or create a writable Rust `ramdb` database in `dir_path`.
///
/// # Safety
/// - `dir_path` must point to a NUL-terminated Unix path. Non-UTF-8 bytes are valid.
/// - `opts` may be null (uses defaults) or point to a valid `RamdbOpenOptions`.
/// - `out_writer` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_open(
    dir_path: *const c_char,
    opts: *const RamdbOpenOptions,
    out_writer: *mut *mut RamdbWriter,
) -> RamdbStatus {
    if out_writer.is_null() {
        return RamdbStatus::InvalidArg;
    }
    unsafe { *out_writer = ptr::null_mut() };
    let Ok(dir) = (unsafe { path_from_cstr(dir_path) }) else {
        return RamdbStatus::InvalidArg;
    };
    let opts_ref = unsafe { opts.as_ref() };
    let cfg = config_from_options(opts_ref);
    clear_last_error();
    match Database::open(dir, cfg) {
        Ok(db) => {
            let handle = Box::new(RamdbWriter {
                inner: Mutex::new(WriterInner::new(db)),
            });
            unsafe { *out_writer = Box::into_raw(handle) };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Recover a writable Rust `ramdb` database up to `target_lsn`, durably
/// deleting every later commit from disk before returning.
///
/// # Safety
/// Same requirements as [`ramdb_ffi_open`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_open_truncate(
    dir_path: *const c_char,
    target_lsn: u64,
    opts: *const RamdbOpenOptions,
    out_writer: *mut *mut RamdbWriter,
) -> RamdbStatus {
    if out_writer.is_null() {
        return RamdbStatus::InvalidArg;
    }
    unsafe { *out_writer = ptr::null_mut() };
    let Ok(dir) = (unsafe { path_from_cstr(dir_path) }) else {
        return RamdbStatus::InvalidArg;
    };
    let opts_ref = unsafe { opts.as_ref() };
    let cfg = config_from_options(opts_ref);
    clear_last_error();
    match Database::open_truncate(dir, target_lsn, cfg) {
        Ok(db) => {
            let handle = Box::new(RamdbWriter {
                inner: Mutex::new(WriterInner::new(db)),
            });
            unsafe { *out_writer = Box::into_raw(handle) };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Open a Rust `ramdb` database read-only at exact historical `target_lsn`
/// without mutating files on disk.
///
/// # Safety
/// - `dir_path` must point to a NUL-terminated Unix path. Non-UTF-8 bytes are valid.
/// - `opts` may be null or point to a valid `RamdbOpenOptions`.
/// - `out_ro` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_open_at_lsn(
    dir_path: *const c_char,
    target_lsn: u64,
    opts: *const RamdbOpenOptions,
    out_ro: *mut *mut RamdbReadOnly,
) -> RamdbStatus {
    if out_ro.is_null() {
        return RamdbStatus::InvalidArg;
    }
    unsafe { *out_ro = ptr::null_mut() };
    let Ok(dir) = (unsafe { path_from_cstr(dir_path) }) else {
        return RamdbStatus::InvalidArg;
    };
    let opts_ref = unsafe { opts.as_ref() };
    let cfg = config_from_options(opts_ref);
    clear_last_error();
    match Database::open_at_lsn(dir, target_lsn, cfg) {
        Ok(db) => {
            let handle = Box::new(RamdbReadOnly { db });
            unsafe { *out_ro = Box::into_raw(handle) };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Strictly verify all on-disk WAL and snapshot files without mutating them.
///
/// # Safety
/// - `dir_path` must point to a NUL-terminated Unix path. Non-UTF-8 bytes are valid.
/// - `out_lsn` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_verify_strict(
    dir_path: *const c_char,
    out_lsn: *mut u64,
) -> RamdbStatus {
    if out_lsn.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(dir) = (unsafe { path_from_cstr(dir_path) }) else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    match Database::verify(dir) {
        Ok(lsn) => {
            unsafe { *out_lsn = lsn };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Verify on-disk files using the same torn-tail rules as `Database::open`
/// without mutating files on disk.
///
/// # Safety
/// - `dir_path` must point to a NUL-terminated Unix path. Non-UTF-8 bytes are valid.
/// - `out_lsn` must be a valid writable pointer.
/// - `out_torn_tail_bytes` may be null or a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_verify_recoverable(
    dir_path: *const c_char,
    out_lsn: *mut u64,
    out_torn_tail_bytes: *mut u64,
) -> RamdbStatus {
    if out_lsn.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(dir) = (unsafe { path_from_cstr(dir_path) }) else {
        return RamdbStatus::InvalidArg;
    };
    let cfg = Config::default();
    clear_last_error();
    match Database::verify_recoverable(dir, &cfg) {
        Ok(report) => {
            unsafe { *out_lsn = report.loaded_lsn };
            if !out_torn_tail_bytes.is_null() {
                unsafe {
                    *out_torn_tail_bytes = report.torn_tail_bytes;
                }
            }
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Obtain a detached [`RamdbLatestReader`] handle from `writer`.
///
/// # Safety
/// - `writer` must be a valid non-null handle returned by `ramdb_ffi_open*`.
/// - `out_reader` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_writer_latest_reader(
    writer: *const RamdbWriter,
    out_reader: *mut *mut RamdbLatestReader,
) -> RamdbStatus {
    if writer.is_null() || out_reader.is_null() {
        return RamdbStatus::InvalidArg;
    }
    unsafe { *out_reader = ptr::null_mut() };
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    let handle = Box::new(RamdbLatestReader {
        reader: inner.db.latest_reader(),
    });
    unsafe { *out_reader = Box::into_raw(handle) };
    RamdbStatus::Ok
}

/// Join any in-flight background snapshot held by `writer` and record its
/// completion status so callers can retrieve it via
/// [`ramdb_ffi_take_snapshot_notice`] before closing the writer.
///
/// # Safety
/// `writer` must be null or a valid [`RamdbWriter`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_writer_drain_snapshot(
    writer: *const RamdbWriter,
) {
    if writer.is_null() {
        return;
    }
    let w = unsafe { &*writer };
    if let Ok(mut inner) = w.inner.lock() {
        inner.drain_snapshot();
    }
}

/// Take any pending rate-limited async snapshot failure or recovery notice
/// recorded on `writer`.
///
/// Returns `true` when a notice was available (writing `*out_is_error` and
/// `*out_msg`, which the caller must free with [`ramdb_ffi_bytes_free`]).
///
/// # Safety
/// - `writer` must be null or a valid [`RamdbWriter`] handle.
/// - `out_is_error` and `out_msg` must be valid writable pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_take_snapshot_notice(
    writer: *const RamdbWriter,
    out_is_error: *mut bool,
    out_msg: *mut RamdbOwnedBytes,
) -> bool {
    if writer.is_null() || out_is_error.is_null() || out_msg.is_null() {
        return false;
    }
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        return false;
    };
    let Some((is_error, msg)) = inner.pending_notice.take() else {
        return false;
    };
    unsafe {
        *out_is_error = is_error;
        *out_msg = vec_to_owned_bytes(msg.into_bytes());
    }
    true
}

/// Inspect any torn WAL tail truncated when `writer` was opened.
///
/// Writes the truncated byte count to `*out_bytes`, sets `*out_uncommitted_only`
/// to `true` only when the reason was `TornTailReason::UncommittedDataChunk`,
/// and writes a human-readable reason string into `*out_reason` (which the
/// caller must free with [`ramdb_ffi_bytes_free`]).
///
/// # Safety
/// - `writer` must be a valid non-null [`RamdbWriter`] handle.
/// - `out_bytes`, `out_uncommitted_only`, and `out_reason` must be valid
///   writable pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_writer_torn_tail_info(
    writer: *const RamdbWriter,
    out_bytes: *mut u64,
    out_uncommitted_only: *mut bool,
    out_reason: *mut RamdbOwnedBytes,
) -> RamdbStatus {
    if writer.is_null()
        || out_bytes.is_null()
        || out_uncommitted_only.is_null()
        || out_reason.is_null()
    {
        return RamdbStatus::InvalidArg;
    }
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    let stats = inner.db.stats();
    let bytes = stats.torn_tail_bytes_truncated;
    let uncommitted_only = bytes > 0
        && matches!(
            stats.torn_tail_reason,
            Some(TornTailReason::UncommittedDataChunk)
        );
    let reason = if bytes == 0 {
        String::new()
    } else if let Some(r) = stats.torn_tail_reason {
        r.to_string()
    } else {
        "unknown".to_string()
    };
    unsafe {
        *out_bytes = bytes;
        *out_uncommitted_only = uncommitted_only;
        *out_reason = vec_to_owned_bytes(reason.into_bytes());
    }
    RamdbStatus::Ok
}

/// Close and free a [`RamdbWriter`] handle. Safe to call with null.
///
/// # Safety
/// `writer` must be null or a handle returned by `ramdb_ffi_open*` not yet
/// freed, with no concurrent callers still using it.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_writer_close(writer: *mut RamdbWriter) {
    if !writer.is_null() {
        let boxed = unsafe { Box::from_raw(writer) };
        if let Ok(mut inner) = boxed.inner.lock() {
            inner.drain_snapshot();
        }
    }
}

/// Close and free a [`RamdbLatestReader`] handle. Safe to call with null.
///
/// # Safety
/// `reader` must be null or a handle returned by
/// `ramdb_ffi_writer_latest_reader` not yet freed, with no concurrent callers
/// still using it.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_reader_close(
    reader: *mut RamdbLatestReader,
) {
    if !reader.is_null() {
        unsafe {
            let _ = Box::from_raw(reader);
        }
    }
}

/// Close and free a [`RamdbReadOnly`] handle. Safe to call with null.
///
/// # Safety
/// `ro` must be null or a handle returned by `ramdb_ffi_open_at_lsn` not yet
/// freed, with no concurrent callers still using it.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_close(ro: *mut RamdbReadOnly) {
    if !ro.is_null() {
        unsafe {
            let _ = Box::from_raw(ro);
        }
    }
}

// ---------------------------------------------------------------------------
// Live (LatestReader) concurrent read API
// ---------------------------------------------------------------------------

/// Read the latest 1-byte tag and value for `key` (including uncommitted
/// writes).
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `out_tag` and `out_val` must be valid writable pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_get(
    reader: *const RamdbLatestReader,
    key_ptr: *const u8,
    key_len: usize,
    out_tag: *mut u8,
    out_val: *mut RamdbOwnedBytes,
) -> RamdbStatus {
    if reader.is_null() || out_tag.is_null() || out_val.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    match r.reader.get_tagged(key) {
        Some((tag, val)) => {
            unsafe {
                *out_tag = tag;
                *out_val = vec_to_owned_bytes(val);
            }
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Read the latest value for `key` only if its stored 1-byte tag equals
/// `expected_tag`. Returns `NotFound` if absent, `TypeMismatch` if the tag
/// differs.
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `out_val` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_get_if_type(
    reader: *const RamdbLatestReader,
    key_ptr: *const u8,
    key_len: usize,
    expected_tag: u8,
    out_val: *mut RamdbOwnedBytes,
) -> RamdbStatus {
    if reader.is_null() || out_val.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    match r.reader.get_tagged_with(key, |tag, val| {
        if tag != expected_tag {
            Err(RamdbStatus::TypeMismatch)
        } else {
            Ok(val.to_vec())
        }
    }) {
        None => RamdbStatus::NotFound,
        Some(Err(st)) => st,
        Some(Ok(val)) => {
            unsafe { *out_val = vec_to_owned_bytes(val) };
            RamdbStatus::Ok
        }
    }
}

/// Copy the latest value for `key` into caller-provided `val_out[..val_out_len]`
/// only if both its 1-byte tag equals `expected_tag` and its byte length equals
/// `val_out_len`. Zero heap allocation; accepts uninitialized `val_out` and
/// leaves `val_out` untouched on mismatch.
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `val_out` must be valid for `val_out_len` writable bytes (initialized or
///   uninitialized) when `val_out_len > 0`, and must not overlap `key_ptr`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_get_if_type_exact(
    reader: *const RamdbLatestReader,
    key_ptr: *const u8,
    key_len: usize,
    expected_tag: u8,
    val_out: *mut u8,
    val_out_len: usize,
) -> RamdbStatus {
    if reader.is_null() || (val_out_len > 0 && val_out.is_null()) {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    match r.reader.get_tagged_with(key, |tag, val| {
        if tag != expected_tag || val.len() != val_out_len {
            RamdbStatus::TypeMismatch
        } else {
            if val_out_len > 0 {
                // SAFETY: caller guarantees `val_out` is writable for `val_out_len`
                // bytes; `val` is owned by the map shard, so it cannot overlap
                // caller memory. Using raw `copy_nonoverlapping` avoids forming
                // `&mut [u8]` over uninitialized caller buffers.
                unsafe {
                    ptr::copy_nonoverlapping(
                        val.as_ptr(),
                        val_out,
                        val_out_len,
                    );
                }
            }
            RamdbStatus::Ok
        }
    }) {
        None => RamdbStatus::NotFound,
        Some(st) => st,
    }
}

/// Read the latest value byte length for `key`.
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `out_size` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_get_size(
    reader: *const RamdbLatestReader,
    key_ptr: *const u8,
    key_len: usize,
    out_size: *mut usize,
) -> RamdbStatus {
    if reader.is_null() || out_size.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    match r.reader.get_size(key) {
        Some(sz) => {
            unsafe { *out_size = sz };
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Read the latest 1-byte record tag for `key`.
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `out_tag` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_get_type(
    reader: *const RamdbLatestReader,
    key_ptr: *const u8,
    key_len: usize,
    out_tag: *mut u8,
) -> RamdbStatus {
    if reader.is_null() || out_tag.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    match r.reader.get_tagged_with(key, |tag, _| tag) {
        Some(tag) => {
            unsafe { *out_tag = tag };
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Return the number of disjoint opaque scan partitions covering `reader`.
///
/// # Safety
/// `reader` must be null or a valid [`RamdbLatestReader`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_scan_partition_count(
    reader: *const RamdbLatestReader,
) -> usize {
    if reader.is_null() {
        return 0;
    }
    unsafe { &*reader }.reader.scan_partition_count()
}

/// Visit every latest live item in opaque scan `partition`.
///
/// # Safety
/// - `reader` must be a valid non-null handle.
/// - `cb` must be non-null, must not unwind, and must not re-enter `ramdb`.
/// - `ctx` is passed through untouched to `cb`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_latest_scan_partition(
    reader: *const RamdbLatestReader,
    partition: usize,
    cb: RamdbScanCallback,
    ctx: *mut c_void,
) -> RamdbStatus {
    if reader.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Some(cb) = cb else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*reader };
    if partition >= r.reader.scan_partition_count() {
        return RamdbStatus::InvalidArg;
    }
    r.reader
        .scan_partition_tagged(partition, |k, tag, v| unsafe {
            cb(ctx, k.as_ptr(), k.len(), tag, v.as_ptr(), v.len());
        });
    RamdbStatus::Ok
}

// ---------------------------------------------------------------------------
// ReadOnlyDatabase historical read API
// ---------------------------------------------------------------------------

/// Return the exclusive LSN loaded into `ro` (0 if null).
///
/// # Safety
/// `ro` must be null or a valid [`RamdbReadOnly`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_loaded_lsn(
    ro: *const RamdbReadOnly,
) -> u64 {
    if ro.is_null() {
        return 0;
    }
    unsafe { &*ro }.db.loaded_lsn()
}

/// Read the 1-byte tag and value for `key` from `ro`.
///
/// # Safety
/// Same pointer validity requirements as [`ramdb_ffi_latest_get`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_get(
    ro: *const RamdbReadOnly,
    key_ptr: *const u8,
    key_len: usize,
    out_tag: *mut u8,
    out_val: *mut RamdbOwnedBytes,
) -> RamdbStatus {
    if ro.is_null() || out_tag.is_null() || out_val.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    match r.db.get_tagged(key) {
        Some((tag, val)) => {
            unsafe {
                *out_tag = tag;
                *out_val = vec_to_owned_bytes(val);
            }
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Read value for `key` from `ro` only if its 1-byte tag matches `expected_tag`.
///
/// # Safety
/// Same pointer validity requirements as [`ramdb_ffi_latest_get_if_type`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_get_if_type(
    ro: *const RamdbReadOnly,
    key_ptr: *const u8,
    key_len: usize,
    expected_tag: u8,
    out_val: *mut RamdbOwnedBytes,
) -> RamdbStatus {
    if ro.is_null() || out_val.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    match r.db.get_tagged_with(key, |tag, val| {
        if tag != expected_tag {
            Err(RamdbStatus::TypeMismatch)
        } else {
            Ok(val.to_vec())
        }
    }) {
        None => RamdbStatus::NotFound,
        Some(Err(st)) => st,
        Some(Ok(val)) => {
            unsafe { *out_val = vec_to_owned_bytes(val) };
            RamdbStatus::Ok
        }
    }
}

/// Copy value for `key` from `ro` into `val_out[..val_out_len]` only if both
/// tag and length match. Accepts uninitialized `val_out` and leaves it
/// untouched on mismatch.
///
/// # Safety
/// Same pointer validity requirements as [`ramdb_ffi_latest_get_if_type_exact`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_get_if_type_exact(
    ro: *const RamdbReadOnly,
    key_ptr: *const u8,
    key_len: usize,
    expected_tag: u8,
    val_out: *mut u8,
    val_out_len: usize,
) -> RamdbStatus {
    if ro.is_null() || (val_out_len > 0 && val_out.is_null()) {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    match r.db.get_tagged_with(key, |tag, val| {
        if tag != expected_tag || val.len() != val_out_len {
            RamdbStatus::TypeMismatch
        } else {
            if val_out_len > 0 {
                // SAFETY: caller guarantees `val_out` is writable for `val_out_len`
                // bytes and non-overlapping with map storage.
                unsafe {
                    ptr::copy_nonoverlapping(
                        val.as_ptr(),
                        val_out,
                        val_out_len,
                    );
                }
            }
            RamdbStatus::Ok
        }
    }) {
        None => RamdbStatus::NotFound,
        Some(st) => st,
    }
}

/// Read value byte length for `key` from `ro`.
///
/// # Safety
/// Same pointer validity requirements as [`ramdb_ffi_latest_get_size`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_get_size(
    ro: *const RamdbReadOnly,
    key_ptr: *const u8,
    key_len: usize,
    out_size: *mut usize,
) -> RamdbStatus {
    if ro.is_null() || out_size.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    match r.db.get_size(key) {
        Some(sz) => {
            unsafe { *out_size = sz };
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Read 1-byte record tag for `key` from `ro`.
///
/// # Safety
/// Same pointer validity requirements as [`ramdb_ffi_latest_get_type`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_get_type(
    ro: *const RamdbReadOnly,
    key_ptr: *const u8,
    key_len: usize,
    out_tag: *mut u8,
) -> RamdbStatus {
    if ro.is_null() || out_tag.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    match r.db.get_tagged_with(key, |tag, _| tag) {
        Some(tag) => {
            unsafe { *out_tag = tag };
            RamdbStatus::Ok
        }
        None => RamdbStatus::NotFound,
    }
}

/// Visit every live item in `ro`.
///
/// # Safety
/// - `ro` must be a valid non-null handle.
/// - `cb` must be non-null, must not unwind, and must not re-enter `ramdb`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_readonly_for_each(
    ro: *const RamdbReadOnly,
    cb: RamdbScanCallback,
    ctx: *mut c_void,
) -> RamdbStatus {
    if ro.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Some(cb) = cb else {
        return RamdbStatus::InvalidArg;
    };
    let r = unsafe { &*ro };
    r.db.for_each_tagged(|k, tag, v| unsafe {
        cb(ctx, k.as_ptr(), k.len(), tag, v.as_ptr(), v.len());
    });
    RamdbStatus::Ok
}

// ---------------------------------------------------------------------------
// Writer / coordinator API
// ---------------------------------------------------------------------------

/// Insert or overwrite `(key, tag, val)` in the current uncommitted epoch.
///
/// # Safety
/// - `writer` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `val_ptr` must be valid for `val_len` bytes when `val_len > 0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_put(
    writer: *const RamdbWriter,
    key_ptr: *const u8,
    key_len: usize,
    tag: u8,
    val_ptr: *const u8,
    val_len: usize,
) -> RamdbStatus {
    if writer.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let Ok(val) = (unsafe { slice_from_raw(val_ptr, val_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    match inner.db.put_tagged(key, tag, val) {
        Ok(()) => RamdbStatus::Ok,
        Err(e) => map_error(e),
    }
}

/// Delete `key` in the current uncommitted epoch.
///
/// # Safety
/// - `writer` must be a valid non-null handle.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_remove(
    writer: *const RamdbWriter,
    key_ptr: *const u8,
    key_len: usize,
) -> RamdbStatus {
    if writer.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    match inner.db.remove(key) {
        Ok(()) => RamdbStatus::Ok,
        Err(e) => map_error(e),
    }
}

/// Execute a caller-driven parallel write callback against the current
/// uncommitted epoch using a scoped [`RamdbParallelWriter`].
///
/// The database writer lock is held across `cb`. Concurrent readers using
/// [`RamdbLatestReader`] never lock the writer mutex. If `cb` returns a
/// non-`Ok` status after at least one mutation has entered the database, the
/// database is permanently poisoned (`RamdbStatus::Poisoned` on subsequent
/// writes/syncs) and `cb`'s status code is returned.
///
/// # Safety
/// - `writer` must be a valid non-null handle.
/// - `cb` must be non-null, must not unwind across FFI, must not re-enter
///   writer FFI calls on `writer` (which would deadlock on the writer mutex),
///   and must join every worker thread touching `pw` before returning.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_apply_parallel(
    writer: *const RamdbWriter,
    cb: RamdbApplyCallback,
    ctx: *mut c_void,
) -> RamdbStatus {
    if writer.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Some(cb) = cb else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    let mut cb_status = RamdbStatus::Ok;
    let res = inner.db.apply_parallel(|pw| {
        let raw_pw =
            (pw as *const ParallelWriter<'_>).cast::<RamdbParallelWriter>();
        let st = unsafe { cb(raw_pw, ctx) };
        if st == RamdbStatus::Ok {
            Ok(())
        } else {
            cb_status = st;
            Err(Error::invalid("parallel apply callback returned error"))
        }
    });
    match res {
        Ok(()) => RamdbStatus::Ok,
        Err(e) => {
            if cb_status != RamdbStatus::Ok {
                cb_status
            } else {
                map_error(e)
            }
        }
    }
}

/// Insert or overwrite `(key, tag, val)` through a scoped
/// [`RamdbParallelWriter`] inside [`ramdb_ffi_apply_parallel`].
///
/// Safe to call concurrently from multiple worker threads on disjoint keys.
///
/// # Safety
/// - `pw` must be the handle passed to the active [`ramdb_ffi_apply_parallel`]
///   callback, and must not be used after that callback returns.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
/// - `val_ptr` must be valid for `val_len` bytes when `val_len > 0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_parallel_put(
    pw: *const RamdbParallelWriter,
    key_ptr: *const u8,
    key_len: usize,
    tag: u8,
    val_ptr: *const u8,
    val_len: usize,
) -> RamdbStatus {
    if pw.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    let Ok(val) = (unsafe { slice_from_raw(val_ptr, val_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    let writer = unsafe { &*pw.cast::<ParallelWriter<'_>>() };
    match writer.put_tagged(key, tag, val) {
        Ok(()) => RamdbStatus::Ok,
        Err(e) => map_error(e),
    }
}

/// Delete `key` through a scoped [`RamdbParallelWriter`] inside
/// [`ramdb_ffi_apply_parallel`].
///
/// Safe to call concurrently from multiple worker threads on disjoint keys.
///
/// # Safety
/// - `pw` must be the handle passed to the active [`ramdb_ffi_apply_parallel`]
///   callback, and must not be used after that callback returns.
/// - `key_ptr` must be valid for `key_len` bytes when `key_len > 0`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_parallel_remove(
    pw: *const RamdbParallelWriter,
    key_ptr: *const u8,
    key_len: usize,
) -> RamdbStatus {
    if pw.is_null() {
        return RamdbStatus::InvalidArg;
    }
    let Ok(key) = (unsafe { slice_from_raw(key_ptr, key_len) }) else {
        return RamdbStatus::InvalidArg;
    };
    clear_last_error();
    let writer = unsafe { &*pw.cast::<ParallelWriter<'_>>() };
    match writer.remove(key) {
        Ok(()) => RamdbStatus::Ok,
        Err(e) => map_error(e),
    }
}

/// Durably flush all pending writes to the WAL and write the new exclusive LSN
/// to `*out_lsn`.
///
/// # Safety
/// - `writer` must be a valid non-null handle.
/// - `out_lsn` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_sync(
    writer: *const RamdbWriter,
    out_lsn: *mut u64,
) -> RamdbStatus {
    if writer.is_null() || out_lsn.is_null() {
        return RamdbStatus::InvalidArg;
    }
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    inner.reap_finished_snapshot();
    match inner.db.sync() {
        Ok(lsn) => {
            unsafe { *out_lsn = lsn };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Durably sync the current epoch, launch a background full snapshot without
/// awaiting its completion, and write the committed exclusive LSN to `*out_lsn`.
///
/// Keeps the returned `SnapshotHandle` on `writer` so finished snapshots are
/// reaped on subsequent commits or shutdown without losing async errors. If a
/// previous snapshot handle has not finished publishing yet, falls back to a
/// plain `sync()` rather than overwriting the outstanding handle.
///
/// # Safety
/// - `writer` must be a valid non-null handle.
/// - `out_lsn` must be a valid writable pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_sync_and_snapshot(
    writer: *const RamdbWriter,
    out_lsn: *mut u64,
) -> RamdbStatus {
    if writer.is_null() || out_lsn.is_null() {
        return RamdbStatus::InvalidArg;
    }
    clear_last_error();
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        set_last_error("writer mutex poisoned".to_string());
        return RamdbStatus::Poisoned;
    };
    inner.reap_finished_snapshot();
    if inner.pending_snapshot.is_some() {
        return match inner.db.sync() {
            Ok(lsn) => {
                unsafe { *out_lsn = lsn };
                RamdbStatus::Ok
            }
            Err(e) => map_error(e),
        };
    }
    match inner.db.sync_and_snapshot() {
        Ok((lsn, snap_handle)) => {
            inner.pending_snapshot = Some(snap_handle);
            unsafe { *out_lsn = lsn };
            RamdbStatus::Ok
        }
        Err(e) => map_error(e),
    }
}

/// Return `true` when uncovered WAL bytes have grown large enough to recommend
/// a full snapshot and no prior snapshot handle is still pending.
///
/// # Safety
/// `writer` must be null or a valid [`RamdbWriter`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_snapshot_recommended(
    writer: *const RamdbWriter,
) -> bool {
    if writer.is_null() {
        return false;
    }
    let w = unsafe { &*writer };
    let Ok(mut inner) = w.inner.lock() else {
        return false;
    };
    inner.reap_finished_snapshot();
    if inner.pending_snapshot.is_some() {
        return false;
    }
    inner.db.snapshot_recommended()
}

/// Return the total WAL payload bytes written since this database handle was
/// opened.
///
/// # Safety
/// `writer` must be null or a valid [`RamdbWriter`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_disk_bytes_written(
    writer: *const RamdbWriter,
) -> u64 {
    if writer.is_null() {
        return 0;
    }
    let w = unsafe { &*writer };
    let Ok(inner) = w.inner.lock() else {
        return 0;
    };
    inner.db.stats().wal_bytes_written
}

/// Return the latest durably committed exclusive LSN.
///
/// # Safety
/// `writer` must be null or a valid [`RamdbWriter`] handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ramdb_ffi_current_lsn(
    writer: *const RamdbWriter,
) -> u64 {
    if writer.is_null() {
        return 0;
    }
    let w = unsafe { &*writer };
    let Ok(inner) = w.inner.lock() else {
        return 0;
    };
    inner.db.stats().current_lsn
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;
    use std::ffi::CString;
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicU64, Ordering};

    static DIR_SEQ: AtomicU64 = AtomicU64::new(0);

    struct TestDir(PathBuf);

    impl TestDir {
        fn new(label: &str) -> Self {
            let seq = DIR_SEQ.fetch_add(1, Ordering::Relaxed);
            let p = std::env::temp_dir().join(format!(
                "ramdb_ffi_test_{label}_{}_{seq}",
                std::process::id()
            ));
            let _ = std::fs::remove_dir_all(&p);
            Self(p)
        }

        fn cstr(&self) -> CString {
            CString::new(self.0.as_os_str().as_bytes()).unwrap()
        }
    }

    impl Drop for TestDir {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn path_from_cstr_preserves_non_utf8_bytes() {
        let path = c"db-\xff";
        let dir = unsafe { path_from_cstr(path.as_ptr()) }.unwrap();
        assert_eq!(dir.as_os_str().as_bytes(), path.to_bytes());
    }

    #[test]
    fn ffi_full_crud_exact_reads_scan_snapshot_truncate_and_verify() {
        let dir = TestDir::new("full_crud");
        let c_dir = dir.cstr();
        let opts = RamdbOpenOptions {
            initial_buckets: 256,
            wal_file_threshold: 4096,
            full_fsync: false,
        };

        let mut writer: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(c_dir.as_ptr(), &opts, &mut writer) },
            RamdbStatus::Ok
        );
        assert!(!writer.is_null());

        let mut reader: *mut RamdbLatestReader = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_writer_latest_reader(writer, &mut reader) },
            RamdbStatus::Ok
        );
        assert!(!reader.is_null());

        // Put tagged values (including empty value) and observe live before sync.
        let k1 = b"acct-1";
        let v1 = 42u64.to_le_bytes();
        let k_empty = b"empty-val";
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    writer,
                    k1.as_ptr(),
                    k1.len(),
                    3,
                    v1.as_ptr(),
                    v1.len(),
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    writer,
                    k_empty.as_ptr(),
                    k_empty.len(),
                    9,
                    ptr::null(),
                    0,
                )
            },
            RamdbStatus::Ok
        );

        // get_if_type_exact with truly uninitialized output buffer checks both
        // tag and exact length without UB or touching dst on mismatch.
        let mut uninit_buf = [std::mem::MaybeUninit::<u8>::uninit(); 8];
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type_exact(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    4, // wrong tag
                    uninit_buf.as_mut_ptr().cast(),
                    uninit_buf.len(),
                )
            },
            RamdbStatus::TypeMismatch
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type_exact(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    3,
                    uninit_buf.as_mut_ptr().cast(),
                    4, // wrong length
                )
            },
            RamdbStatus::TypeMismatch
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type_exact(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    3,
                    uninit_buf.as_mut_ptr().cast(),
                    uninit_buf.len(),
                )
            },
            RamdbStatus::Ok
        );
        let copied: [u8; 8] =
            std::array::from_fn(|i| unsafe { uninit_buf[i].assume_init() });
        assert_eq!(copied, v1);

        // Non-empty latest_get and latest_get_if_type exercise heap allocation + bytes_free.
        let mut got_tag = 0u8;
        let mut got_bytes = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    &mut got_tag,
                    &mut got_bytes,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(got_tag, 3);
        assert!(!got_bytes.ptr.is_null());
        assert_eq!(got_bytes.len, v1.len());
        assert!(got_bytes.cap >= v1.len());
        assert_eq!(
            unsafe { std::slice::from_raw_parts(got_bytes.ptr, got_bytes.len) },
            v1.as_slice()
        );
        unsafe { ramdb_ffi_bytes_free(got_bytes) };

        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    3,
                    &mut got_bytes,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(
            unsafe { std::slice::from_raw_parts(got_bytes.ptr, got_bytes.len) },
            v1.as_slice()
        );
        unsafe { ramdb_ffi_bytes_free(got_bytes) };

        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type(
                    reader,
                    k1.as_ptr(),
                    k1.len(),
                    99,
                    &mut got_bytes,
                )
            },
            RamdbStatus::TypeMismatch
        );

        // Double-open while writer holds DirLock returns Locked.
        let mut dup_writer: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(c_dir.as_ptr(), &opts, &mut dup_writer) },
            RamdbStatus::Locked
        );
        assert!(dup_writer.is_null());

        // Null callback and null handle checks return InvalidArg instead of UB.
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_scan_partition(
                    reader,
                    0,
                    None,
                    ptr::null_mut(),
                )
            },
            RamdbStatus::InvalidArg
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    ptr::null(),
                    k1.as_ptr(),
                    k1.len(),
                    0,
                    v1.as_ptr(),
                    v1.len(),
                )
            },
            RamdbStatus::InvalidArg
        );

        // Standalone put + remove exercise ramdb_ffi_remove.
        assert_eq!(
            unsafe {
                ramdb_ffi_put(writer, b"rm-me".as_ptr(), 5, 1, b"x".as_ptr(), 1)
            },
            RamdbStatus::Ok
        );
        assert_eq!(
            unsafe { ramdb_ffi_remove(writer, b"rm-me".as_ptr(), 5) },
            RamdbStatus::Ok
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_size(
                    reader,
                    b"rm-me".as_ptr(),
                    5,
                    &mut 0usize,
                )
            },
            RamdbStatus::NotFound
        );
        let _ = unsafe { ramdb_ffi_snapshot_recommended(writer) };

        // get / get_size / get_type on empty value.
        got_bytes = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 99,
            cap: 99,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get(
                    reader,
                    k_empty.as_ptr(),
                    k_empty.len(),
                    &mut got_tag,
                    &mut got_bytes,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(got_tag, 9);
        assert!(got_bytes.ptr.is_null());
        assert_eq!(got_bytes.len, 0);
        assert_eq!(got_bytes.cap, 0);
        unsafe { ramdb_ffi_bytes_free(got_bytes) };

        let mut sz = 99usize;
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_size(
                    reader,
                    k_empty.as_ptr(),
                    k_empty.len(),
                    &mut sz,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(sz, 0);
        let mut ty = 0u8;
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_type(
                    reader,
                    k_empty.as_ptr(),
                    k_empty.len(),
                    &mut ty,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(ty, 9);

        // Sync epoch 1.
        let mut lsn = 0u64;
        assert_eq!(
            unsafe { ramdb_ffi_sync(writer, &mut lsn) },
            RamdbStatus::Ok
        );
        assert_eq!(lsn, 1);
        assert_eq!(unsafe { ramdb_ffi_current_lsn(writer) }, 1);
        assert!(unsafe { ramdb_ffi_disk_bytes_written(writer) } > 0);

        // Apply parallel batch for epoch 2 (put + overwrite + remove).
        unsafe extern "C" fn epoch2_cb(
            pw: *const RamdbParallelWriter,
            ctx: *mut c_void,
        ) -> RamdbStatus {
            let k_empty = unsafe { &*(ctx as *const &[u8]) };
            assert_eq!(
                unsafe {
                    ramdb_ffi_parallel_put(
                        pw,
                        b"p0-k".as_ptr(),
                        4,
                        10,
                        b"first".as_ptr(),
                        5,
                    )
                },
                RamdbStatus::Ok
            );
            assert_eq!(
                unsafe {
                    ramdb_ffi_parallel_put(
                        pw,
                        b"p0-k".as_ptr(),
                        4,
                        11,
                        b"second".as_ptr(),
                        6,
                    )
                },
                RamdbStatus::Ok
            );
            unsafe {
                ramdb_ffi_parallel_remove(pw, k_empty.as_ptr(), k_empty.len())
            }
        }
        let k_empty_slice: &[u8] = k_empty.as_slice();
        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    writer,
                    Some(epoch2_cb),
                    (&k_empty_slice as *const &[u8]).cast_mut().cast(),
                )
            },
            RamdbStatus::Ok
        );

        // Partitioned live scan collects exact latest state.
        unsafe extern "C" fn collect_cb(
            ctx: *mut c_void,
            key_ptr: *const u8,
            key_len: usize,
            tag: u8,
            val_ptr: *const u8,
            val_len: usize,
        ) {
            let map =
                unsafe { &mut *(ctx as *mut BTreeMap<Vec<u8>, (u8, Vec<u8>)>) };
            let k = if key_len == 0 {
                Vec::new()
            } else {
                unsafe { std::slice::from_raw_parts(key_ptr, key_len) }.to_vec()
            };
            let v = if val_len == 0 {
                Vec::new()
            } else {
                unsafe { std::slice::from_raw_parts(val_ptr, val_len) }.to_vec()
            };
            assert!(map.insert(k, (tag, v)).is_none());
        }

        let mut seen = BTreeMap::<Vec<u8>, (u8, Vec<u8>)>::new();
        let part_count =
            unsafe { ramdb_ffi_latest_scan_partition_count(reader) };
        assert!(part_count > 0);
        for p in 0..part_count {
            assert_eq!(
                unsafe {
                    ramdb_ffi_latest_scan_partition(
                        reader,
                        p,
                        Some(collect_cb),
                        (&mut seen as *mut BTreeMap<_, _>).cast(),
                    )
                },
                RamdbStatus::Ok
            );
        }
        // Out-of-bounds partition returns InvalidArg rather than panicking.
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_scan_partition(
                    reader,
                    part_count,
                    Some(collect_cb),
                    (&mut seen as *mut BTreeMap<_, _>).cast(),
                )
            },
            RamdbStatus::InvalidArg
        );
        assert_eq!(seen.len(), 2);
        assert_eq!(seen.get(k1.as_slice()), Some(&(3, v1.to_vec())));
        assert_eq!(
            seen.get(b"p0-k".as_slice()),
            Some(&(11, b"second".to_vec()))
        );

        // Sync + snapshot for epoch 2.
        assert_eq!(
            unsafe { ramdb_ffi_sync_and_snapshot(writer, &mut lsn) },
            RamdbStatus::Ok
        );
        assert_eq!(lsn, 2);

        // Close handles cleanly (joins snapshot thread on writer close).
        unsafe {
            ramdb_ffi_latest_reader_close(reader);
            ramdb_ffi_writer_close(writer);
        }

        // Verify strict & recoverable report LSN 2.
        let mut verified_lsn = 0u64;
        let mut torn_bytes = 99u64;
        assert_eq!(
            unsafe {
                ramdb_ffi_verify_strict(c_dir.as_ptr(), &mut verified_lsn)
            },
            RamdbStatus::Ok
        );
        assert_eq!(verified_lsn, 2);
        assert_eq!(
            unsafe {
                ramdb_ffi_verify_recoverable(
                    c_dir.as_ptr(),
                    &mut verified_lsn,
                    &mut torn_bytes,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(verified_lsn, 2);
        assert_eq!(torn_bytes, 0);

        // Read-only open at LSN 1 sees empty-val and NOT p0-k.
        let mut ro: *mut RamdbReadOnly = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open_at_lsn(c_dir.as_ptr(), 1, &opts, &mut ro) },
            RamdbStatus::Ok
        );
        assert_eq!(unsafe { ramdb_ffi_readonly_loaded_lsn(ro) }, 1);
        // Read-only point reads & null callback check.
        let mut ro_tag = 0u8;
        let mut ro_bytes = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_readonly_get(
                    ro,
                    k1.as_ptr(),
                    k1.len(),
                    &mut ro_tag,
                    &mut ro_bytes,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(ro_tag, 3);
        assert_eq!(
            unsafe { std::slice::from_raw_parts(ro_bytes.ptr, ro_bytes.len) },
            v1.as_slice()
        );
        unsafe { ramdb_ffi_bytes_free(ro_bytes) };

        let mut ro_uninit = [std::mem::MaybeUninit::<u8>::uninit(); 8];
        assert_eq!(
            unsafe {
                ramdb_ffi_readonly_get_if_type_exact(
                    ro,
                    k1.as_ptr(),
                    k1.len(),
                    3,
                    ro_uninit.as_mut_ptr().cast(),
                    ro_uninit.len(),
                )
            },
            RamdbStatus::Ok
        );
        let ro_copied: [u8; 8] =
            std::array::from_fn(|i| unsafe { ro_uninit[i].assume_init() });
        assert_eq!(ro_copied, v1);

        let mut ro_sz = 0usize;
        assert_eq!(
            unsafe {
                ramdb_ffi_readonly_get_size(
                    ro,
                    k1.as_ptr(),
                    k1.len(),
                    &mut ro_sz,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(ro_sz, 8);
        let mut ro_ty = 0u8;
        assert_eq!(
            unsafe {
                ramdb_ffi_readonly_get_type(
                    ro,
                    k1.as_ptr(),
                    k1.len(),
                    &mut ro_ty,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(ro_ty, 3);
        assert_eq!(
            unsafe { ramdb_ffi_readonly_for_each(ro, None, ptr::null_mut()) },
            RamdbStatus::InvalidArg
        );

        let mut ro_seen = BTreeMap::<Vec<u8>, (u8, Vec<u8>)>::new();
        assert_eq!(
            unsafe {
                ramdb_ffi_readonly_for_each(
                    ro,
                    Some(collect_cb),
                    (&mut ro_seen as *mut BTreeMap<_, _>).cast(),
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(ro_seen.len(), 2);
        assert_eq!(ro_seen.get(k1.as_slice()), Some(&(3, v1.to_vec())));
        assert_eq!(ro_seen.get(k_empty.as_slice()), Some(&(9, Vec::new())));
        unsafe { ramdb_ffi_readonly_close(ro) };

        // Truncate back to LSN 1 and verify p0-k is gone.
        let mut trunc_writer: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe {
                ramdb_ffi_open_truncate(
                    c_dir.as_ptr(),
                    1,
                    &opts,
                    &mut trunc_writer,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(unsafe { ramdb_ffi_current_lsn(trunc_writer) }, 1);
        let mut trunc_reader: *mut RamdbLatestReader = ptr::null_mut();
        assert_eq!(
            unsafe {
                ramdb_ffi_writer_latest_reader(trunc_writer, &mut trunc_reader)
            },
            RamdbStatus::Ok
        );
        let mut out_val = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type(
                    trunc_reader,
                    b"p0-k".as_ptr(),
                    4,
                    11,
                    &mut out_val,
                )
            },
            RamdbStatus::NotFound
        );
        unsafe {
            ramdb_ffi_latest_reader_close(trunc_reader);
            ramdb_ffi_writer_close(trunc_writer);
        }
    }

    #[test]
    fn ffi_apply_parallel_validates_args_and_runs_multithreaded() {
        let dir = TestDir::new("apply_parallel_mt");
        let c_dir = dir.cstr();
        let mut writer: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(c_dir.as_ptr(), ptr::null(), &mut writer) },
            RamdbStatus::Ok
        );

        unsafe extern "C" fn noop_cb(
            _pw: *const RamdbParallelWriter,
            _ctx: *mut c_void,
        ) -> RamdbStatus {
            RamdbStatus::Ok
        }

        // Invalid argument checks.
        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    ptr::null(),
                    Some(noop_cb),
                    ptr::null_mut(),
                )
            },
            RamdbStatus::InvalidArg
        );
        assert_eq!(
            unsafe { ramdb_ffi_apply_parallel(writer, None, ptr::null_mut()) },
            RamdbStatus::InvalidArg
        );
        assert_eq!(
            unsafe {
                ramdb_ffi_parallel_put(
                    ptr::null(),
                    b"k".as_ptr(),
                    1,
                    0,
                    b"v".as_ptr(),
                    1,
                )
            },
            RamdbStatus::InvalidArg
        );
        assert_eq!(
            unsafe { ramdb_ffi_parallel_remove(ptr::null(), b"k".as_ptr(), 1) },
            RamdbStatus::InvalidArg
        );

        // Pre-populate keys to overwrite and remove.
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    writer,
                    b"to_del".as_ptr(),
                    6,
                    1,
                    b"old".as_ptr(),
                    3,
                )
            },
            RamdbStatus::Ok
        );

        // Empty callback succeeds without poisoning.
        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(writer, Some(noop_cb), ptr::null_mut())
            },
            RamdbStatus::Ok
        );

        // Error before any mutation inside the callback does not poison.
        unsafe extern "C" fn fail_clean_cb(
            pw: *const RamdbParallelWriter,
            _ctx: *mut c_void,
        ) -> RamdbStatus {
            // Invalid pointer checks against a live ParallelWriter.
            assert_eq!(
                unsafe {
                    ramdb_ffi_parallel_put(
                        pw,
                        ptr::null(),
                        1,
                        0,
                        b"v".as_ptr(),
                        1,
                    )
                },
                RamdbStatus::InvalidArg
            );
            assert_eq!(
                unsafe {
                    ramdb_ffi_parallel_put(
                        pw,
                        b"k".as_ptr(),
                        1,
                        0,
                        ptr::null(),
                        1,
                    )
                },
                RamdbStatus::InvalidArg
            );
            assert_eq!(
                unsafe { ramdb_ffi_parallel_remove(pw, ptr::null(), 1) },
                RamdbStatus::InvalidArg
            );
            RamdbStatus::Internal
        }

        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    writer,
                    Some(fail_clean_cb),
                    ptr::null_mut(),
                )
            },
            RamdbStatus::Internal
        );

        // Multi-threaded puts (including empty value) and remove.
        unsafe extern "C" fn mt_apply_cb(
            pw: *const RamdbParallelWriter,
            _ctx: *mut c_void,
        ) -> RamdbStatus {
            let pw_addr = pw as usize;
            std::thread::scope(|s| {
                for t in 0..4usize {
                    s.spawn(move || {
                        let pw_ptr = pw_addr as *const RamdbParallelWriter;
                        for i in 0..32usize {
                            let key = format!("t{t}-k{i}");
                            let val = format!("v{t}-{i}");
                            let st = unsafe {
                                ramdb_ffi_parallel_put(
                                    pw_ptr,
                                    key.as_ptr(),
                                    key.len(),
                                    (t + 1) as u8,
                                    val.as_ptr(),
                                    val.len(),
                                )
                            };
                            assert_eq!(st, RamdbStatus::Ok);
                        }
                    });
                }
                s.spawn(move || {
                    let pw_ptr = pw_addr as *const RamdbParallelWriter;
                    assert_eq!(
                        unsafe {
                            ramdb_ffi_parallel_put(
                                pw_ptr,
                                b"empty_val".as_ptr(),
                                9,
                                7,
                                ptr::null(),
                                0,
                            )
                        },
                        RamdbStatus::Ok
                    );
                    assert_eq!(
                        unsafe {
                            ramdb_ffi_parallel_remove(
                                pw_ptr,
                                b"to_del".as_ptr(),
                                6,
                            )
                        },
                        RamdbStatus::Ok
                    );
                });
            });
            RamdbStatus::Ok
        }

        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    writer,
                    Some(mt_apply_cb),
                    ptr::null_mut(),
                )
            },
            RamdbStatus::Ok
        );

        let mut lsn = 0u64;
        assert_eq!(
            unsafe { ramdb_ffi_sync(writer, &mut lsn) },
            RamdbStatus::Ok
        );
        assert_eq!(lsn, 1);
        unsafe { ramdb_ffi_writer_close(writer) };

        // Reopen and verify all parallel mutations persisted.
        let mut writer2: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe {
                ramdb_ffi_open(c_dir.as_ptr(), ptr::null(), &mut writer2)
            },
            RamdbStatus::Ok
        );
        let mut reader: *mut RamdbLatestReader = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_writer_latest_reader(writer2, &mut reader) },
            RamdbStatus::Ok
        );
        for t in 0..4usize {
            for i in 0..32usize {
                let key = format!("t{t}-k{i}");
                let expected = format!("v{t}-{i}");
                let mut out = RamdbOwnedBytes {
                    ptr: ptr::null_mut(),
                    len: 0,
                    cap: 0,
                };
                assert_eq!(
                    unsafe {
                        ramdb_ffi_latest_get_if_type(
                            reader,
                            key.as_ptr(),
                            key.len(),
                            (t + 1) as u8,
                            &mut out,
                        )
                    },
                    RamdbStatus::Ok
                );
                let got =
                    unsafe { std::slice::from_raw_parts(out.ptr, out.len) };
                assert_eq!(got, expected.as_bytes());
                unsafe { ramdb_ffi_bytes_free(out) };
            }
        }
        let mut empty_out = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type(
                    reader,
                    b"empty_val".as_ptr(),
                    9,
                    7,
                    &mut empty_out,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(empty_out.len, 0);
        assert!(empty_out.ptr.is_null());
        let mut del_out = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_latest_get_if_type(
                    reader,
                    b"to_del".as_ptr(),
                    6,
                    1,
                    &mut del_out,
                )
            },
            RamdbStatus::NotFound
        );
        unsafe {
            ramdb_ffi_latest_reader_close(reader);
            ramdb_ffi_writer_close(writer2);
        }
    }

    #[test]
    fn ffi_apply_parallel_partial_failure_poisons_writer() {
        let dir = TestDir::new("apply_parallel_poison");
        let c_dir = dir.cstr();
        let mut writer: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(c_dir.as_ptr(), ptr::null(), &mut writer) },
            RamdbStatus::Ok
        );

        let oversized = vec![0x5Au8; DEFAULT_MAX_ITEM_BYTES];
        assert!(!ramdb_ffi_item_fits(4, oversized.len()));
        assert!(ramdb_ffi_item_fits(4, 16));

        unsafe extern "C" fn partial_fail_cb(
            pw: *const RamdbParallelWriter,
            ctx: *mut c_void,
        ) -> RamdbStatus {
            let oversized = unsafe { &*(ctx as *const Vec<u8>) };
            let st1 = unsafe {
                ramdb_ffi_parallel_put(
                    pw,
                    b"good".as_ptr(),
                    4,
                    1,
                    b"ok".as_ptr(),
                    2,
                )
            };
            assert_eq!(st1, RamdbStatus::Ok);
            unsafe {
                ramdb_ffi_parallel_put(
                    pw,
                    b"huge".as_ptr(),
                    4,
                    1,
                    oversized.as_ptr(),
                    oversized.len(),
                )
            }
        }

        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    writer,
                    Some(partial_fail_cb),
                    (&oversized as *const Vec<u8>).cast_mut().cast(),
                )
            },
            RamdbStatus::TooBig
        );

        let mut lsn = 0u64;
        assert_eq!(
            unsafe { ramdb_ffi_sync(writer, &mut lsn) },
            RamdbStatus::Poisoned
        );

        let mut invoked = false;
        unsafe extern "C" fn should_not_run_cb(
            _pw: *const RamdbParallelWriter,
            ctx: *mut c_void,
        ) -> RamdbStatus {
            unsafe { *(ctx as *mut bool) = true };
            RamdbStatus::Ok
        }
        assert_eq!(
            unsafe {
                ramdb_ffi_apply_parallel(
                    writer,
                    Some(should_not_run_cb),
                    (&mut invoked as *mut bool).cast(),
                )
            },
            RamdbStatus::Poisoned
        );
        assert!(!invoked);

        unsafe { ramdb_ffi_writer_close(writer) };
    }

    #[test]
    fn last_error_message_captures_locked_and_clears_after_read() {
        let dir = TestDir::new("last_err_locked");
        let cpath = dir.cstr();
        let mut w1: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(cpath.as_ptr(), ptr::null(), &mut w1) },
            RamdbStatus::Ok
        );
        let mut w2: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(cpath.as_ptr(), ptr::null(), &mut w2) },
            RamdbStatus::Locked
        );
        let msg = ramdb_ffi_last_error_message();
        assert!(msg.len > 0);
        let s = unsafe {
            std::str::from_utf8(std::slice::from_raw_parts(msg.ptr, msg.len))
                .unwrap()
                .to_string()
        };
        unsafe { ramdb_ffi_bytes_free(msg) };
        assert!(
            s.to_lowercase().contains("lock"),
            "unexpected locked error message: {s}"
        );
        // Second read is empty after taking the message.
        let empty = ramdb_ffi_last_error_message();
        assert_eq!(empty.len, 0);
        unsafe { ramdb_ffi_writer_close(w1) };
    }

    #[test]
    fn torn_tail_info_distinguishes_uncommitted_chunks_from_corrupt_tail() {
        let dir = TestDir::new("torn_tail_reason");
        let cpath = dir.cstr();
        let mut opts = RamdbOpenOptions {
            wal_file_threshold: 4 * 1024 * 1024,
            full_fsync: false,
            ..Default::default()
        };
        let mut w: *mut RamdbWriter = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(cpath.as_ptr(), &opts, &mut w) },
            RamdbStatus::Ok
        );
        // Commit LSN 1, then write >16 KiB uncommitted data so WAL write-ahead
        // flushes a DataChunk without Commit, then close without sync.
        let k1 = b"k1";
        let v1 = b"v1";
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    w,
                    k1.as_ptr(),
                    k1.len(),
                    1,
                    v1.as_ptr(),
                    v1.len(),
                )
            },
            RamdbStatus::Ok
        );
        let mut lsn = 0u64;
        assert_eq!(unsafe { ramdb_ffi_sync(w, &mut lsn) }, RamdbStatus::Ok);
        assert_eq!(lsn, 1);

        let wal0_len_after_lsn1 =
            std::fs::metadata(dir.0.join("0.log")).unwrap().len();
        let big_val = vec![0xABu8; 32 * 1024];
        let k2 = b"uncommitted_big";
        assert_eq!(
            unsafe {
                ramdb_ffi_put(
                    w,
                    k2.as_ptr(),
                    k2.len(),
                    2,
                    big_val.as_ptr(),
                    big_val.len(),
                )
            },
            RamdbStatus::Ok
        );
        // Wait for the async WAL writer thread to flush the write-ahead chunk
        // before closing so this test does not race writer teardown.
        let deadline =
            std::time::Instant::now() + std::time::Duration::from_secs(2);
        while std::fs::metadata(dir.0.join("0.log")).unwrap().len()
            <= wal0_len_after_lsn1
        {
            assert!(
                std::time::Instant::now() < deadline,
                "write-ahead DataChunk did not flush to 0.log in time"
            );
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        unsafe { ramdb_ffi_writer_close(w) };

        // Reopen: uncommitted DataChunk is truncated with uncommitted_only = true.
        w = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(cpath.as_ptr(), &opts, &mut w) },
            RamdbStatus::Ok
        );
        let mut bytes = 0u64;
        let mut uncommitted_only = false;
        let mut reason = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_writer_torn_tail_info(
                    w,
                    &mut bytes,
                    &mut uncommitted_only,
                    &mut reason,
                )
            },
            RamdbStatus::Ok
        );
        assert!(bytes > 0);
        assert!(uncommitted_only);
        assert!(reason.len > 0);
        unsafe { ramdb_ffi_bytes_free(reason) };
        unsafe { ramdb_ffi_writer_close(w) };

        // Append corrupt trailing bytes to 0.log -> uncommitted_only must be false.
        use std::io::Write;
        let mut logs: Vec<_> = std::fs::read_dir(&dir.0)
            .unwrap()
            .filter_map(|e| e.ok())
            .map(|e| e.path())
            .filter(|p| p.extension().is_some_and(|e| e == "log"))
            .collect();
        logs.sort();
        let mut f = std::fs::OpenOptions::new()
            .append(true)
            .open(logs.last().unwrap())
            .unwrap();
        f.write_all(&[0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03])
            .unwrap();
        drop(f);

        opts.full_fsync = false;
        w = ptr::null_mut();
        assert_eq!(
            unsafe { ramdb_ffi_open(cpath.as_ptr(), &opts, &mut w) },
            RamdbStatus::Ok
        );
        bytes = 0;
        uncommitted_only = true;
        reason = RamdbOwnedBytes {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        };
        assert_eq!(
            unsafe {
                ramdb_ffi_writer_torn_tail_info(
                    w,
                    &mut bytes,
                    &mut uncommitted_only,
                    &mut reason,
                )
            },
            RamdbStatus::Ok
        );
        assert_eq!(bytes, 7);
        assert!(!uncommitted_only);
        assert!(reason.len > 0);
        unsafe { ramdb_ffi_bytes_free(reason) };
        unsafe { ramdb_ffi_writer_close(w) };
    }

    #[test]
    fn snapshot_notice_rate_limits_failures_and_reports_recovery() {
        let dir = TestDir::new("snap_notice");
        let db = Database::open(&dir.0, Config::default()).unwrap();
        let mut inner = WriterInner::new(db);

        for i in 1..=5u64 {
            inner.record_snapshot_result(Err(Error::Io(
                std::io::Error::other("disk full"),
            )));
            let notice = inner.pending_notice.take();
            if i == 1 || i == 2 || i == 4 {
                let (is_err, msg) =
                    notice.expect("expected rate-limited notice");
                assert!(is_err);
                assert!(msg.contains(&format!("consecutive={i}")));
            } else {
                assert!(notice.is_none(), "unexpected notice on failure {i}");
            }
        }

        // Recovery after failures emits an info notice and resets counter.
        inner.record_snapshot_result(Ok(SnapshotStats {
            end_lsn: 1,
            items: 0,
            bytes_written: 0,
        }));
        let (is_err, msg) = inner
            .pending_notice
            .take()
            .expect("expected recovery notice");
        assert!(!is_err);
        assert!(msg.contains("recovered after 5"));
        assert_eq!(inner.consecutive_snapshot_failures, 0);
    }
}
