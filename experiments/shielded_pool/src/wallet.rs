//! Client-side driver invoked by the devnode test process.
use super::*;
use orchard::{
    builder::{Builder, BundleType},
    bundle::BundleVersion,
    circuit::ProvingKey,
    keys::{FullViewingKey, Scope, SpendAuthorizingKey, SpendingKey},
    value::NoteValue,
    Note,
};
use rand::{rand_core::UnwrapErr, rngs::SysRng};
use std::time::Instant;
use zcash_primitives::transaction::components::orchard::write_v5_bundle;

fn new_key() -> SpendingKey {
    loop {
        if let Some(key) = Option::from(SpendingKey::from_bytes(rand::random()))
        {
            return key;
        }
    }
}

fn make_packet(
    pk: &ProvingKey,
    leaves: &[Node],
    spend: Option<(&SpendingKey, usize, Note)>,
    outputs: &[(&FullViewingKey, u64)],
    endpoint: [u8; 32],
) -> Vec<u8> {
    let outputs: Vec<_> = outputs
        .iter()
        .map(|(fvk, v)| (fvk.address_at(0u32, Scope::External), *v))
        .collect();
    let inputs: Vec<_> = spend.iter().map(|(_, pos, n)| (*pos, *n)).collect();
    let start = Instant::now();
    let packet = prove(
        pk,
        leaves,
        spend.map(|(key, _, _)| key),
        &inputs,
        &outputs,
        endpoint,
    )
    .unwrap();
    println!(
        "Two-action wallet bundle: {} bytes, {:.2?} to build and prove",
        packet.len(),
        start.elapsed()
    );
    packet
}

pub(crate) fn prove(
    pk: &ProvingKey,
    leaves: &[Node],
    key: Option<&SpendingKey>,
    spends: &[(usize, Note)],
    outputs: &[(orchard::Address, u64)],
    endpoint: [u8; 32],
) -> Result<Vec<u8>, String> {
    let (anchor, _) = root_and_path(leaves.to_vec(), 0);
    let version = BundleVersion::orchard_v2();
    let mut builder = Builder::new(
        BundleType::DEFAULT,
        version,
        version.default_flags(),
        anchor,
    )
    .unwrap();
    if let Some(key) = key {
        for (pos, note) in spends {
            let (_, path) = root_and_path(leaves.to_vec(), *pos);
            builder
                .add_spend(FullViewingKey::from(key), *note, path)
                .map_err(|e| format!("invalid spend: {e:?}"))?;
        }
    }
    let signing_keys: Vec<_> =
        key.into_iter().map(SpendAuthorizingKey::from).collect();
    let ovk = key.map(|sk| FullViewingKey::from(sk).to_ovk(Scope::External));
    for (address, value) in outputs {
        builder
            .add_output(
                ovk.clone(),
                *address,
                NoteValue::from_raw(*value),
                [0; 512],
            )
            .map_err(|e| format!("invalid output: {e:?}"))?;
    }
    let rng = || UnwrapErr(SysRng);
    let bundle = builder
        .build::<ZatBalance>(rng())
        .map_err(|e| format!("build: {e:?}"))?
        .ok_or("empty payment")?
        .0;
    let digest = sighash(&bundle, &endpoint);
    let bundle = bundle
        .create_proof(pk, rng())
        .map_err(|e| format!("proof: {e:?}"))?
        .apply_signatures(rng(), digest, &signing_keys)
        .map_err(|e| format!("signature: {e:?}"))?;
    let mut packet = endpoint.to_vec();
    write_v5_bundle(Some(&bundle), &mut packet).unwrap();
    Ok(packet)
}

// Restore only from the viewing key and the public stream of action ciphertexts.
fn scan(
    history: &[Vec<u8>],
    key: &FullViewingKey,
    amount: u64,
) -> (usize, Note) {
    let ivk = key.to_ivk(Scope::External);
    let mut offset = 0;
    for packet in history {
        let bundle = decode(packet).unwrap();
        for i in 0..bundle.actions().len() {
            if let Some((note, _, _)) = bundle.decrypt_output_with_key(i, &ivk)
            {
                if note.value().inner() == amount {
                    return (offset + i, note);
                }
            }
        }
        offset += bundle.actions().len();
    }
    panic!("expected wallet note missing");
}

fn leaves(history: &[Vec<u8>]) -> Vec<Node> {
    history
        .iter()
        .flat_map(|p| {
            decode(p)
                .unwrap()
                .actions()
                .iter()
                .map(|a| Node::from_cmx(a.cmx()))
                .collect::<Vec<_>>()
        })
        .collect()
}

/// Owned by the test client. The node never receives this handle.
pub struct DemoWallet {
    pk: ProvingKey,
    alice: SpendingKey,
    bob: SpendingKey,
    history: Vec<Vec<u8>>,
    carol: SpendingKey,
    dave: SpendingKey,
    bench_keys: Vec<(SpendingKey, SpendingKey)>,
}

#[no_mangle]
pub extern "C" fn shielded_wallet_new(bench_size: u32) -> *mut DemoWallet {
    Box::into_raw(Box::new(DemoWallet {
        pk: ProvingKey::build(VERSION),
        alice: new_key(),
        bob: new_key(),
        history: vec![],
        carol: new_key(),
        dave: new_key(),
        bench_keys: (0..bench_size).map(|_| (new_key(), new_key())).collect(),
    }))
}

/// # Safety
/// The handle belongs to the caller and must be freed exactly once.
#[no_mangle]
pub unsafe extern "C" fn shielded_wallet_free(wallet: *mut DemoWallet) {
    drop(Box::from_raw(wallet));
}

/// # Safety
/// Requires a live client handle, a 32-byte destination and MAX_PACKET output bytes.
#[no_mangle]
pub unsafe extern "C" fn shielded_wallet_build(
    wallet: &DemoWallet,
    step: u32,
    recipient: &[u8; 32],
    output: *mut u8,
) -> usize {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let a = FullViewingKey::from(&wallet.alice);
        let b = FullViewingKey::from(&wallet.bob);
        let tree = leaves(&wallet.history);
        let packet = if step == 0 {
            make_packet(&wallet.pk, &tree, None, &[(&a, 10)], [0; 32])
        } else {
            let c = FullViewingKey::from(&wallet.carol);
            let d = FullViewingKey::from(&wallet.dave);
            let (sender, amount, outputs): (_, _, Vec<(&FullViewingKey, u64)>) =
                match step {
                    1 => (&wallet.alice, 10, vec![(&a, 7), (&b, 3)]),
                    2 => (&wallet.alice, 7, vec![(&c, 7)]),
                    3 => (&wallet.bob, 3, vec![(&d, 3)]),
                    4 => (&wallet.dave, 3, vec![]),
                    5 => (&wallet.carol, 7, vec![]),
                    _ => return 0,
                };
            let (pos, note) =
                scan(&wallet.history, &FullViewingKey::from(sender), amount);
            let endpoint = if outputs.is_empty() {
                *recipient
            } else {
                [0; 32]
            };
            make_packet(
                &wallet.pk,
                &tree,
                Some((sender, pos, note)),
                &outputs,
                endpoint,
            )
        };
        assert!(packet.len() <= MAX_PACKET);
        std::ptr::copy_nonoverlapping(packet.as_ptr(), output, packet.len());
        packet.len()
    }))
    .unwrap_or(0)
}

/// # Safety
/// Requires an exclusive client handle and a readable indexed calldata slice.
#[no_mangle]
pub unsafe extern "C" fn shielded_wallet_observe(
    wallet: &mut DemoWallet,
    data: *const u8,
    len: usize,
) -> bool {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if len > MAX_PACKET {
            return false;
        }
        let packet = std::slice::from_raw_parts(data, len);
        let start = Instant::now();
        let Some(_) = validate(packet) else {
            return false;
        };
        println!(
            "Native proof and signature verification: {:.2?}",
            start.elapsed()
        );
        wallet.history.push(packet.to_vec());
        true
    }))
    .unwrap_or(false)
}

/// Build a deposit, a payment, or a recipient withdrawal for the batch sweep.
/// # Safety
/// Requires a valid wallet, destination, and MAX_PACKET bytes of output space.
#[no_mangle]
pub unsafe extern "C" fn shielded_bench_packet(
    wallet: &DemoWallet,
    phase: u32,
    index: usize,
    destination: &[u8; 32],
    output: *mut u8,
) -> usize {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let Some((sender, receiver)) = wallet.bench_keys.get(index) else {
            return 0;
        };
        let tree = leaves(&wallet.history);
        let sender_view = FullViewingKey::from(sender);
        let receiver_view = FullViewingKey::from(receiver);
        let packet = match phase {
            0 => {
                // Prepare up to two independent notes with each funding proof.
                let second = wallet
                    .bench_keys
                    .get(index + 1)
                    .map(|(sk, _)| FullViewingKey::from(sk));
                let mut outputs = vec![(&sender_view, 1)];
                if let Some(view) = &second {
                    outputs.push((view, 1));
                }
                make_packet(&wallet.pk, &tree, None, &outputs, [0; 32])
            }
            1 => {
                let (pos, note) = scan(&wallet.history, &sender_view, 1);
                make_packet(
                    &wallet.pk,
                    &tree,
                    Some((sender, pos, note)),
                    &[(&receiver_view, 1)],
                    [0; 32],
                )
            }
            2 => {
                let (pos, note) = scan(&wallet.history, &receiver_view, 1);
                make_packet(
                    &wallet.pk,
                    &tree,
                    Some((receiver, pos, note)),
                    &[],
                    *destination,
                )
            }
            _ => return 0,
        };
        assert!(packet.len() <= MAX_PACKET);
        std::ptr::copy_nonoverlapping(packet.as_ptr(), output, packet.len());
        packet.len()
    }))
    .unwrap_or(0)
}
