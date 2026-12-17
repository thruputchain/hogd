use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use ramdb::{Config, Database, Error};

static DIR_SEQ: AtomicU64 = AtomicU64::new(0);

#[derive(Debug, Clone, PartialEq, Eq)]
struct Mismatch {
    file: String,
    seed: u64,
    op_index: u64,
    lsn: u64,
    detail: String,
}

impl std::fmt::Display for Mismatch {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "DIVERGENCE file={} seed={} op_index={} lsn={}: {}",
            self.file, self.seed, self.op_index, self.lsn, self.detail
        )
    }
}

struct TempDbDir {
    path: PathBuf,
}

impl TempDbDir {
    fn new(tag: &str) -> Self {
        let seq = DIR_SEQ.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir()
            .join(format!("ramdb_phase2b_{tag}_{}_{seq}", std::process::id()));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).expect("create temp db dir");
        Self { path }
    }
}

impl Drop for TempDbDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.path);
    }
}

fn rust_cfg() -> Config {
    Config {
        initial_buckets: 1024,
        lock_shards: 32,
        write_heads: 4,
        compaction_threads: 2,
        wal_file_threshold: 256 * 1024,
        full_fsync: false,
        ..Config::default()
    }
}

fn decode_hex(s: &str) -> Vec<u8> {
    assert_eq!(s.len() % 2, 0, "odd hex length: {s}");
    let mut out = Vec::with_capacity(s.len() / 2);
    let b = s.as_bytes();
    for i in (0..b.len()).step_by(2) {
        let hi = hex_nibble(b[i]);
        let lo = hex_nibble(b[i + 1]);
        out.push((hi << 4) | lo);
    }
    out
}

fn hex_nibble(b: u8) -> u8 {
    match b {
        b'0'..=b'9' => b - b'0',
        b'a'..=b'f' => b - b'a' + 10,
        b'A'..=b'F' => b - b'A' + 10,
        _ => panic!("invalid hex byte: {b}"),
    }
}

fn encode_hex(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        s.push(HEX[(b >> 4) as usize] as char);
        s.push(HEX[(b & 0x0f) as usize] as char);
    }
    s
}

fn collect_sorted_rows(db: &Database) -> Vec<(Vec<u8>, u8, Vec<u8>)> {
    let mut rows = Vec::new();
    db.for_each_tagged(|k, t, v| rows.push((k.to_vec(), t, v.to_vec())));
    rows.sort_by(|a, b| a.0.cmp(&b.0));
    rows
}

fn collect_sorted_rows_view(db: &Database) -> Vec<(Vec<u8>, u8, Vec<u8>)> {
    let view = db.snapshot();
    let mut rows = Vec::new();
    view.for_each_tagged(|k, t, v| rows.push((k.to_vec(), t, v.to_vec())));
    rows.sort_by(|a, b| a.0.cmp(&b.0));
    rows
}

fn parse_expected_rows<'a>(
    lines: &mut std::iter::Peekable<std::str::Lines<'a>>,
    count: usize,
) -> Vec<(Vec<u8>, u8, Vec<u8>)> {
    let mut out = Vec::with_capacity(count);
    for _ in 0..count {
        let line = lines.next().expect("missing ROW line in fixture");
        let cols: Vec<&str> = line.split('\t').collect();
        assert_eq!(cols.len(), 4, "bad ROW line: {line}");
        assert_eq!(cols[0], "ROW", "expected ROW line, got: {line}");
        let key = decode_hex(cols[1]);
        let tag: u8 = cols[2].parse().expect("parse row tag");
        let val = decode_hex(cols[3]);
        out.push((key, tag, val));
    }
    out
}

fn compare_rows(
    file: &str,
    seed: u64,
    op_index: u64,
    lsn: u64,
    context: &str,
    expected: &[(Vec<u8>, u8, Vec<u8>)],
    actual: &[(Vec<u8>, u8, Vec<u8>)],
) -> Result<(), Mismatch> {
    if expected.len() != actual.len() {
        return Err(Mismatch {
            file: file.to_string(),
            seed,
            op_index,
            lsn,
            detail: format!(
                "{context}: row count mismatch: expected {}, got {}",
                expected.len(),
                actual.len()
            ),
        });
    }
    for (idx, (exp, act)) in expected.iter().zip(actual.iter()).enumerate() {
        if exp != act {
            return Err(Mismatch {
                file: file.to_string(),
                seed,
                op_index,
                lsn,
                detail: format!(
                    "{context}: row[{idx}] mismatch: expected (key={}, tag={}, val_len={}), got (key={}, tag={}, val_len={})",
                    encode_hex(&exp.0),
                    exp.1,
                    exp.2.len(),
                    encode_hex(&act.0),
                    act.1,
                    act.2.len()
                ),
            });
        }
    }
    Ok(())
}

#[derive(Debug)]
struct ReplaySummary {
    seed: u64,
    ops_replayed: u64,
    scan_lthashes: Vec<(u64, String)>,
}

fn replay_fixture_str(
    file_name: &str,
    contents: &str,
) -> Result<ReplaySummary, Mismatch> {
    let dir = TempDbDir::new(file_name);
    let cfg = rust_cfg();
    let mut db = Some(
        Database::open(&dir.path, cfg.clone()).expect("open fresh rust ramdb"),
    );

    let mut lines = contents.lines().peekable();
    let mut seed_seen = 0u64;
    let mut ops_replayed = 0u64;
    let mut current_lsn = 0u64;
    let mut saw_end = false;
    let mut scan_lthashes = Vec::new();

    while let Some(line) = lines.next() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let cols: Vec<&str> = line.split('\t').collect();
        let op = cols[0];
        if saw_end {
            return Err(Mismatch {
                file: file_name.to_string(),
                seed: seed_seen,
                op_index: ops_replayed,
                lsn: current_lsn,
                detail: format!("unexpected trailing record after END: {line}"),
            });
        }
        if op == "END" {
            let end_seed: u64 = cols[1].parse().expect("parse END seed");
            let end_ops: u64 = cols[2].parse().expect("parse END op_count");
            let end_lsn: u64 = cols[3].parse().expect("parse END lsn");
            if end_seed != seed_seen
                || end_ops != ops_replayed
                || end_lsn != current_lsn
            {
                return Err(Mismatch {
                    file: file_name.to_string(),
                    seed: end_seed,
                    op_index: ops_replayed,
                    lsn: current_lsn,
                    detail: format!(
                        "END summary mismatch: expected (seed={end_seed}, ops={end_ops}, lsn={end_lsn}), got (seed={seed_seen}, ops={ops_replayed}, lsn={current_lsn})"
                    ),
                });
            }
            saw_end = true;
            continue;
        }
        let seed: u64 = cols[1].parse().expect("parse seed");
        let op_index: u64 = cols[2].parse().expect("parse op_index");
        let lsn_before: u64 = cols[3].parse().expect("parse lsn_before");
        if op_index != ops_replayed {
            return Err(Mismatch {
                file: file_name.to_string(),
                seed,
                op_index,
                lsn: lsn_before,
                detail: format!(
                    "non-contiguous op_index: expected {ops_replayed}, got {op_index}"
                ),
            });
        }
        seed_seen = seed;
        current_lsn = lsn_before;
        ops_replayed += 1;

        let err = |detail: String| Mismatch {
            file: file_name.to_string(),
            seed,
            op_index,
            lsn: lsn_before,
            detail,
        };

        match op {
            "PUT" => {
                let key = decode_hex(cols[4]);
                let tag: u8 = cols[5].parse().unwrap();
                let val = decode_hex(cols[6]);
                let exp_status = cols[7];
                let act_status =
                    match db.as_mut().unwrap().put_tagged(&key, tag, &val) {
                        Ok(()) => "ok",
                        Err(Error::TooBig { .. }) => "too_big",
                        Err(e) => {
                            return Err(err(format!(
                                "unexpected PUT error: {e}"
                            )));
                        }
                    };
                if act_status != exp_status {
                    return Err(err(format!(
                        "PUT status mismatch: expected {exp_status}, got {act_status}"
                    )));
                }
            }
            "REMOVE" => {
                let key = decode_hex(cols[4]);
                let exp_status = cols[5];
                let act_status = match db.as_mut().unwrap().remove(&key) {
                    Ok(()) => "ok",
                    Err(e) => {
                        return Err(err(format!(
                            "unexpected REMOVE error: {e}"
                        )));
                    }
                };
                if act_status != exp_status {
                    return Err(err(format!(
                        "REMOVE status mismatch: expected {exp_status}, got {act_status}"
                    )));
                }
            }
            "GET" => {
                let key = decode_hex(cols[4]);
                let exp_status = cols[5];
                match db.as_ref().unwrap().get_tagged(&key) {
                    Some((tag, val)) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "GET expected {exp_status}, got ok(tag={tag}, len={})",
                                val.len()
                            )));
                        }
                        let exp_tag: u8 = cols[6].parse().unwrap();
                        let exp_val = decode_hex(cols[7]);
                        if tag != exp_tag || val != exp_val {
                            return Err(err(format!(
                                "GET mismatch: expected (tag={exp_tag}, len={}), got (tag={tag}, len={})",
                                exp_val.len(),
                                val.len()
                            )));
                        }
                    }
                    None => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "GET expected {exp_status}, got not_found"
                            )));
                        }
                    }
                }
            }
            "GET_IF_TYPE" => {
                let key = decode_hex(cols[4]);
                let req_tag: u8 = cols[5].parse().unwrap();
                let exp_status = cols[6];
                let res =
                    db.as_ref().unwrap().get_tagged_with(&key, |tag, val| {
                        if tag == req_tag {
                            Ok(val.to_vec())
                        } else {
                            Err("type_mismatch")
                        }
                    });
                match res {
                    None => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "GET_IF_TYPE expected {exp_status}, got not_found"
                            )));
                        }
                    }
                    Some(Err(code)) => {
                        if exp_status != code {
                            return Err(err(format!(
                                "GET_IF_TYPE expected {exp_status}, got {code}"
                            )));
                        }
                    }
                    Some(Ok(val)) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "GET_IF_TYPE expected {exp_status}, got ok(len={})",
                                val.len()
                            )));
                        }
                        let exp_val = decode_hex(cols[7]);
                        if val != exp_val {
                            return Err(err(format!(
                                "GET_IF_TYPE value mismatch: expected len {}, got len {}",
                                exp_val.len(),
                                val.len()
                            )));
                        }
                    }
                }
            }
            "GET_IF_TYPE_EXACT" => {
                let key = decode_hex(cols[4]);
                let req_tag: u8 = cols[5].parse().unwrap();
                let req_len: usize = cols[6].parse().unwrap();
                let exp_status = cols[7];
                let mut buf = vec![0xa5u8; req_len];
                let res =
                    db.as_ref().unwrap().get_tagged_with(&key, |tag, val| {
                        if tag == req_tag && val.len() == buf.len() {
                            buf.copy_from_slice(val);
                            Ok(())
                        } else {
                            Err("type_mismatch")
                        }
                    });
                match res {
                    None => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "GET_IF_TYPE_EXACT expected {exp_status}, got not_found"
                            )));
                        }
                        if buf.iter().any(|&b| b != 0xa5) {
                            return Err(err("GET_IF_TYPE_EXACT modified buffer on not_found".into()));
                        }
                    }
                    Some(Err(code)) => {
                        if exp_status != code {
                            return Err(err(format!(
                                "GET_IF_TYPE_EXACT expected {exp_status}, got {code}"
                            )));
                        }
                        if buf.iter().any(|&b| b != 0xa5) {
                            return Err(err("GET_IF_TYPE_EXACT modified buffer on type_mismatch".into()));
                        }
                    }
                    Some(Ok(())) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "GET_IF_TYPE_EXACT expected {exp_status}, got ok"
                            )));
                        }
                        let exp_val = decode_hex(cols[8]);
                        if buf != exp_val {
                            return Err(err(
                                "GET_IF_TYPE_EXACT value bytes mismatch".into(),
                            ));
                        }
                    }
                }
            }
            "GET_SIZE" => {
                let key = decode_hex(cols[4]);
                let exp_status = cols[5];
                match db.as_ref().unwrap().get_size(&key) {
                    Some(sz) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "GET_SIZE expected {exp_status}, got ok({sz})"
                            )));
                        }
                        let exp_sz: usize = cols[6].parse().unwrap();
                        if sz != exp_sz {
                            return Err(err(format!(
                                "GET_SIZE mismatch: expected {exp_sz}, got {sz}"
                            )));
                        }
                    }
                    None => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "GET_SIZE expected {exp_status}, got not_found"
                            )));
                        }
                    }
                }
            }
            "GET_TYPE" => {
                let key = decode_hex(cols[4]);
                let exp_status = cols[5];
                match db.as_ref().unwrap().get_tagged_with(&key, |tag, _| tag) {
                    Some(tag) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "GET_TYPE expected {exp_status}, got ok({tag})"
                            )));
                        }
                        let exp_tag: u8 = cols[6].parse().unwrap();
                        if tag != exp_tag {
                            return Err(err(format!(
                                "GET_TYPE mismatch: expected {exp_tag}, got {tag}"
                            )));
                        }
                    }
                    None => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "GET_TYPE expected {exp_status}, got not_found"
                            )));
                        }
                    }
                }
            }
            "SYNC" => {
                assert_eq!(cols[4], "ok");
                let exp_lsn: u64 = cols[5].parse().unwrap();
                let act_lsn = db
                    .as_mut()
                    .unwrap()
                    .sync()
                    .map_err(|e| err(format!("SYNC failed: {e}")))?;
                current_lsn = act_lsn;
                if act_lsn != exp_lsn
                    || db.as_ref().unwrap().stats().current_lsn != exp_lsn
                {
                    return Err(err(format!(
                        "SYNC LSN mismatch: expected {exp_lsn}, got {act_lsn}"
                    )));
                }
            }
            "SYNC_AND_SNAPSHOT" => {
                assert_eq!(cols[4], "ok");
                let exp_lsn: u64 = cols[5].parse().unwrap();
                let (act_lsn, handle) =
                    db.as_mut().unwrap().sync_and_snapshot().map_err(|e| {
                        err(format!("SYNC_AND_SNAPSHOT failed: {e}"))
                    })?;
                handle
                    .wait()
                    .map_err(|e| err(format!("snapshot wait failed: {e}")))?;
                current_lsn = act_lsn;
                if act_lsn != exp_lsn {
                    return Err(err(format!(
                        "SYNC_AND_SNAPSHOT LSN mismatch: expected {exp_lsn}, got {act_lsn}"
                    )));
                }
            }
            "SCAN_SORTED" => {
                let row_count: usize = cols[4].parse().unwrap();
                let lthash_hex = cols[5].to_string();
                let expected = parse_expected_rows(&mut lines, row_count);
                let actual = collect_sorted_rows(db.as_ref().unwrap());
                compare_rows(
                    file_name,
                    seed,
                    op_index,
                    lsn_before,
                    "SCAN_SORTED(live)",
                    &expected,
                    &actual,
                )?;
                let view_rows = collect_sorted_rows_view(db.as_ref().unwrap());
                compare_rows(
                    file_name,
                    seed,
                    op_index,
                    lsn_before,
                    "SCAN_SORTED(ReadView)",
                    &expected,
                    &view_rows,
                )?;
                scan_lthashes.push((lsn_before, lthash_hex));
            }
            "REOPEN" => {
                assert_eq!(cols[4], "ok");
                drop(db.take());
                let reopened = Database::open(&dir.path, cfg.clone())
                    .map_err(|e| err(format!("REOPEN failed: {e}")))?;
                if reopened.stats().current_lsn != lsn_before {
                    return Err(err(format!(
                        "REOPEN LSN mismatch: expected {lsn_before}, got {}",
                        reopened.stats().current_lsn
                    )));
                }
                db = Some(reopened);
            }
            "OPEN_AT_LSN" => {
                let target_lsn: u64 = cols[4].parse().unwrap();
                let exp_status = cols[5];
                let row_count: usize = cols[6].parse().unwrap();
                let expected = if exp_status == "ok" {
                    parse_expected_rows(&mut lines, row_count)
                } else {
                    Vec::new()
                };
                drop(db.take());
                match Database::open_at_lsn(&dir.path, target_lsn, cfg.clone())
                {
                    Ok(ro) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "OPEN_AT_LSN({target_lsn}) expected {exp_status}, got ok"
                            )));
                        }
                        if ro.loaded_lsn() != target_lsn {
                            return Err(err(format!(
                                "OPEN_AT_LSN loaded_lsn mismatch: expected {target_lsn}, got {}",
                                ro.loaded_lsn()
                            )));
                        }
                        let mut actual = Vec::new();
                        ro.for_each_tagged(|k, t, v| {
                            actual.push((k.to_vec(), t, v.to_vec()))
                        });
                        actual.sort_by(|a, b| a.0.cmp(&b.0));
                        compare_rows(
                            file_name,
                            seed,
                            op_index,
                            lsn_before,
                            &format!("OPEN_AT_LSN({target_lsn})"),
                            &expected,
                            &actual,
                        )?;
                    }
                    Err(Error::NotFound) => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "OPEN_AT_LSN({target_lsn}) expected {exp_status}, got NotFound"
                            )));
                        }
                    }
                    Err(e) => {
                        return Err(err(format!(
                            "OPEN_AT_LSN({target_lsn}) unexpected error: {e}"
                        )));
                    }
                }
                let reopened =
                    Database::open(&dir.path, cfg.clone()).map_err(|e| {
                        err(format!("reopen after OPEN_AT_LSN failed: {e}"))
                    })?;
                if reopened.stats().current_lsn != lsn_before {
                    return Err(err(format!(
                        "LSN drifted after OPEN_AT_LSN: expected {lsn_before}, got {}",
                        reopened.stats().current_lsn
                    )));
                }
                db = Some(reopened);
            }
            "OPEN_TRUNCATE" => {
                let target_lsn: u64 = cols[4].parse().unwrap();
                let exp_status = cols[5];
                let row_count: usize = cols[6].parse().unwrap();
                let expected = if exp_status == "ok" {
                    parse_expected_rows(&mut lines, row_count)
                } else {
                    Vec::new()
                };
                drop(db.take());
                match Database::open_truncate(
                    &dir.path,
                    target_lsn,
                    cfg.clone(),
                ) {
                    Ok(truncated) => {
                        if exp_status != "ok" {
                            return Err(err(format!(
                                "OPEN_TRUNCATE({target_lsn}) expected {exp_status}, got ok"
                            )));
                        }
                        if truncated.stats().current_lsn != target_lsn {
                            return Err(err(format!(
                                "OPEN_TRUNCATE LSN mismatch: expected {target_lsn}, got {}",
                                truncated.stats().current_lsn
                            )));
                        }
                        let actual = collect_sorted_rows(&truncated);
                        compare_rows(
                            file_name,
                            seed,
                            op_index,
                            lsn_before,
                            &format!("OPEN_TRUNCATE({target_lsn})"),
                            &expected,
                            &actual,
                        )?;
                        current_lsn = target_lsn;
                        db = Some(truncated);
                    }
                    Err(Error::NotFound) => {
                        if exp_status != "not_found" {
                            return Err(err(format!(
                                "OPEN_TRUNCATE({target_lsn}) expected {exp_status}, got NotFound"
                            )));
                        }
                        let reopened = Database::open(&dir.path, cfg.clone())
                            .map_err(|e| {
                            err(format!(
                                "reopen after failed OPEN_TRUNCATE: {e}"
                            ))
                        })?;
                        if reopened.stats().current_lsn != lsn_before {
                            return Err(err(format!(
                                "LSN mutated after failed OPEN_TRUNCATE: expected {lsn_before}, got {}",
                                reopened.stats().current_lsn
                            )));
                        }
                        db = Some(reopened);
                    }
                    Err(e) => {
                        return Err(err(format!(
                            "OPEN_TRUNCATE({target_lsn}) unexpected error: {e}"
                        )));
                    }
                }
            }
            other => panic!("unknown op in fixture: {other}"),
        }
    }

    if !saw_end {
        return Err(Mismatch {
            file: file_name.to_string(),
            seed: seed_seen,
            op_index: ops_replayed,
            lsn: current_lsn,
            detail: "incomplete fixture: missing END record".to_string(),
        });
    }

    Ok(ReplaySummary {
        seed: seed_seen,
        ops_replayed,
        scan_lthashes,
    })
}

fn fixture_dir() -> PathBuf {
    if let Ok(dir) = std::env::var("RAMDB_REF_FIXTURE_DIR") {
        return PathBuf::from(dir);
    }
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../build/phase2_fixtures")
}

#[test]
fn replay_all_phase2a_reference_fixtures() {
    let dir = fixture_dir();
    let files = [
        "scenario_101_typed_and_errors.tsv",
        "scenario_202_boundaries_and_contracts.tsv",
        "scenario_303_lifecycle_reopen_snapshot_rollback.tsv",
        "scenario_404_seeded_differential.tsv",
    ];
    for name in files {
        let path = dir.join(name);
        let contents = fs::read_to_string(&path).unwrap_or_else(|e| {
            panic!(
                "missing Phase 2A fixture {} ({e}); run ramdb_ref_fixture_gen first",
                path.display()
            )
        });
        let summary = replay_fixture_str(name, &contents)
            .unwrap_or_else(|m| panic!("{m}"));
        assert!(
            summary.ops_replayed > 20,
            "unexpectedly small fixture {name}"
        );

        // In scenario 101, verify LtHash16 changed on state-row type-only flips
        // (LSN 1 -> 2 -> 3 -> 4) and stayed invariant on non-state row flips (LSN 4 -> 5).
        if summary.seed == 101 {
            assert!(summary.scan_lthashes.len() >= 5);
            assert_ne!(summary.scan_lthashes[0].1, summary.scan_lthashes[1].1);
            assert_ne!(summary.scan_lthashes[1].1, summary.scan_lthashes[2].1);
            assert_ne!(summary.scan_lthashes[2].1, summary.scan_lthashes[3].1);
            assert_eq!(
                summary.scan_lthashes[3].1, summary.scan_lthashes[4].1,
                "non-state kNativeTokenAge / kGlobalMetadata tag changes must not change LtHash16"
            );
        }
    }
}

#[test]
fn replay_detects_single_expected_tag_mutation() {
    let dir = fixture_dir();

    // 1. Mutate ONE expected tag in a GET line of scenario_101.
    let s101 =
        fs::read_to_string(dir.join("scenario_101_typed_and_errors.tsv"))
            .expect("read scenario_101");
    let mut mutated_get = Vec::new();
    let mut target_get: Option<(u64, u64)> = None;
    for line in s101.lines() {
        if target_get.is_none() && line.starts_with("GET\t") {
            let mut cols: Vec<&str> = line.split('\t').collect();
            if cols[5] == "ok" {
                let op_idx: u64 = cols[2].parse().unwrap();
                let lsn: u64 = cols[3].parse().unwrap();
                let orig_tag: u8 = cols[6].parse().unwrap();
                let flipped = orig_tag.wrapping_add(1).to_string();
                cols[6] = Box::leak(flipped.into_boxed_str());
                target_get = Some((op_idx, lsn));
                mutated_get.push(cols.join("\t"));
                continue;
            }
        }
        mutated_get.push(line.to_string());
    }
    let (exp_op, exp_lsn) = target_get.expect("found ok GET line");
    let m = replay_fixture_str("mutated_get_101", &mutated_get.join("\n"))
        .expect_err("single GET tag flip MUST fail comparison");
    assert_eq!(m.seed, 101);
    assert_eq!(m.op_index, exp_op);
    assert_eq!(m.lsn, exp_lsn);

    // 2. Mutate ONE expected tag in a ROW line under SCAN_SORTED of scenario_101.
    let mut mutated_row = Vec::new();
    let mut in_scan: Option<(u64, u64)> = None;
    let mut target_row: Option<(u64, u64)> = None;
    for line in s101.lines() {
        if target_row.is_none() && line.starts_with("SCAN_SORTED\t") {
            let cols: Vec<&str> = line.split('\t').collect();
            in_scan =
                Some((cols[2].parse().unwrap(), cols[3].parse().unwrap()));
            mutated_row.push(line.to_string());
            continue;
        }
        if target_row.is_none()
            && in_scan.is_some()
            && line.starts_with("ROW\t")
        {
            let mut cols: Vec<&str> = line.split('\t').collect();
            let orig_tag: u8 = cols[2].parse().unwrap();
            let flipped = orig_tag.wrapping_add(1).to_string();
            cols[2] = Box::leak(flipped.into_boxed_str());
            target_row = in_scan;
            mutated_row.push(cols.join("\t"));
            continue;
        }
        mutated_row.push(line.to_string());
    }
    let (exp_op, exp_lsn) = target_row.expect("found SCAN_SORTED ROW line");
    let m = replay_fixture_str("mutated_scan_row_101", &mutated_row.join("\n"))
        .expect_err("single SCAN_SORTED row tag flip MUST fail comparison");
    assert_eq!(m.seed, 101);
    assert_eq!(m.op_index, exp_op);
    assert_eq!(m.lsn, exp_lsn);

    // 3. Mutate ONE expected tag in a ROW line under historical OPEN_AT_LSN of scenario_303.
    let s303 = fs::read_to_string(
        dir.join("scenario_303_lifecycle_reopen_snapshot_rollback.tsv"),
    )
    .expect("read scenario_303");
    let mut mutated_hist = Vec::new();
    let mut in_hist: Option<(u64, u64)> = None;
    let mut target_hist: Option<(u64, u64)> = None;
    for line in s303.lines() {
        if target_hist.is_none() && line.starts_with("OPEN_AT_LSN\t") {
            let cols: Vec<&str> = line.split('\t').collect();
            if cols[5] == "ok" && cols[6] != "0" {
                in_hist =
                    Some((cols[2].parse().unwrap(), cols[3].parse().unwrap()));
            }
            mutated_hist.push(line.to_string());
            continue;
        }
        if target_hist.is_none()
            && in_hist.is_some()
            && line.starts_with("ROW\t")
        {
            let mut cols: Vec<&str> = line.split('\t').collect();
            let orig_tag: u8 = cols[2].parse().unwrap();
            let flipped = orig_tag.wrapping_add(1).to_string();
            cols[2] = Box::leak(flipped.into_boxed_str());
            target_hist = in_hist;
            mutated_hist.push(cols.join("\t"));
            continue;
        }
        mutated_hist.push(line.to_string());
    }
    let (exp_op, exp_lsn) = target_hist.expect("found OPEN_AT_LSN ROW line");
    let m =
        replay_fixture_str("mutated_hist_row_303", &mutated_hist.join("\n"))
            .expect_err("single OPEN_AT_LSN row tag flip MUST fail comparison");
    assert_eq!(m.seed, 303);
    assert_eq!(m.op_index, exp_op);
    assert_eq!(m.lsn, exp_lsn);

    // 4. Truncated fixture missing END record MUST fail comparison.
    let truncated: String =
        s101.lines().take(25).collect::<Vec<_>>().join("\n");
    let m = replay_fixture_str("truncated_101", &truncated)
        .expect_err("truncated fixture missing END record MUST fail");
    assert!(m.detail.contains("missing END record"));
}
