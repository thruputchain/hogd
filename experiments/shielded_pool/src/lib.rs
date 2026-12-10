//! Fixed-size, two-action bundles for a single-token experimental devnet.
use incrementalmerkletree::frontier::Frontier;
use incrementalmerkletree::{Hashable, Level};
use orchard::{
    bundle::{Authorization, Authorized, TxVersion},
    circuit::{OrchardCircuitVersion, VerifyingKey},
    tree::{MerkleHashOrchard as Node, MerklePath},
    Anchor, Bundle,
};
use sha2::{Digest, Sha256};
use std::sync::OnceLock;
use zcash_primitives::merkle_tree::{read_frontier_v1, write_frontier_v1};
use zcash_primitives::transaction::components::orchard::read_v5_bundle;
use zcash_protocol::{consensus::BranchId, value::ZatBalance};

pub type Payment = Bundle<Authorized, ZatBalance>;
pub const VERSION: OrchardCircuitVersion =
    OrchardCircuitVersion::FixedPostNu6_2;
pub const MAX_PACKET: usize = 16384;

// At demo scale keep the full leaf list and reconstruct paths on demand.
pub fn root_and_path(
    mut level: Vec<Node>,
    mut pos: usize,
) -> (Anchor, MerklePath) {
    let position = pos as u32;
    let path = std::array::from_fn(|height| {
        let depth = Level::from(height as u8);
        let empty = Node::empty_root(depth);
        let sibling = level.get(pos ^ 1).copied().unwrap_or(empty);
        level = level
            .chunks(2)
            .map(|p| Node::combine(depth, &p[0], p.get(1).unwrap_or(&empty)))
            .collect();
        pos >>= 1;
        sibling
    });
    (
        level
            .first()
            .copied()
            .map(Anchor::from)
            .unwrap_or_else(Anchor::empty_tree),
        MerklePath::from_parts(position, path),
    )
}

pub fn sighash<A: Authorization>(
    bundle: &Bundle<A, ZatBalance>,
    endpoint: &[u8; 32],
) -> [u8; 32] {
    let effects: [u8; 32] = bundle
        .commitment(TxVersion::V5)
        .expect("fixed Orchard v2")
        .into();
    let mut hash = Sha256::new();
    // This version is installed on exactly one network, address and token.
    hash.update(b"groundhog/shielded-demo/devnet-2/native-HOG/pool-1/v1");
    hash.update(endpoint);
    hash.update(effects);
    hash.finalize().into()
}

pub fn decode(packet: &[u8]) -> Option<Payment> {
    // Bound allocations before calling the generic variable-length wire reader.
    if packet.len() > MAX_PACKET || packet.get(32) != Some(&2) {
        return None;
    }
    let mut bytes = &packet[32..];
    let bundle = read_v5_bundle(&mut bytes, BranchId::Nu6_2).ok()??;
    bytes.is_empty().then_some(bundle)
}

#[repr(C)]
pub struct Effects {
    balance: i64,
    anchor: [u8; 32],
    empty_anchor: bool,
    commitments: [[u8; 32]; 2],
    nullifiers: [[u8; 32]; 2],
}

fn validate(packet: &[u8]) -> Option<Effects> {
    let bundle = decode(packet)?;
    let endpoint: &[u8; 32] = packet[..32].try_into().ok()?;
    let balance = i64::from(*bundle.value_balance());
    if balance <= 0 && endpoint != &[0; 32] {
        return None;
    }
    let digest = sighash(&bundle, endpoint);
    let mut effects = Effects {
        balance,
        anchor: bundle.anchor().to_bytes(),
        empty_anchor: *bundle.anchor() == Anchor::empty_tree(),
        commitments: [[0; 32]; 2],
        nullifiers: [[0; 32]; 2],
    };
    for (i, action) in bundle.actions().iter().enumerate() {
        action.rk().verify(&digest, action.authorization()).ok()?;
        effects.commitments[i] = action.cmx().to_bytes();
        effects.nullifiers[i] = action.nullifier().to_bytes();
    }
    if effects.nullifiers[0] == effects.nullifiers[1] {
        return None;
    }
    bundle
        .binding_validating_key()
        .verify(&digest, bundle.authorization().binding_signature())
        .ok()?;
    static KEY: OnceLock<VerifyingKey> = OnceLock::new();
    bundle
        .verify_proof(KEY.get_or_init(|| VerifyingKey::build(VERSION)))
        .ok()?;
    Some(effects)
}

/// # Safety
/// Caller provides the packet slice and writable space for the verified effects.
#[no_mangle]
pub unsafe extern "C" fn shielded_validate(
    packet: *const u8,
    size: usize,
    effects: *mut Effects,
) -> bool {
    if size > MAX_PACKET {
        return false;
    }
    if let Ok(Some(value)) = std::panic::catch_unwind(|| {
        validate(std::slice::from_raw_parts(packet, size))
    }) {
        effects.write(value);
        true
    } else {
        false
    }
}

/// # Safety
/// The frontier buffer has 2048 bytes, root has 32, and leaves has count * 32.
/// Returns the new frontier length on success. Input is the previously saved frontier.
#[no_mangle]
pub unsafe extern "C" fn shielded_append(
    frontier: *mut u8,
    len: usize,
    leaves: *const [u8; 32],
    count: usize,
    root: *mut [u8; 32],
) -> usize {
    if len > 2048 || !(1..=64).contains(&count) {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let mut bytes = std::slice::from_raw_parts(frontier, len);
        let mut tree: Frontier<Node, 32> = if bytes.is_empty() {
            Frontier::empty()
        } else {
            read_frontier_v1(&mut bytes).ok()?
        };
        if !bytes.is_empty() {
            return None;
        }
        for leaf in std::slice::from_raw_parts(leaves, count) {
            if !tree.append(Option::<Node>::from(Node::from_bytes(leaf))?) {
                return None;
            }
        }
        let mut out = Vec::new();
        write_frontier_v1(&mut out, &tree).ok()?;
        if out.len() > 2048 {
            return None;
        }
        std::ptr::copy_nonoverlapping(out.as_ptr(), frontier, out.len());
        root.write(tree.root().to_bytes());
        Some(out.len())
    })
    .ok()
    .flatten()
    .unwrap_or(0)
}
mod wallet;

pub mod account;

/// Only fully authorized, value-neutral packets qualify for sponsored relay.
pub fn relayable(packet: &[u8]) -> bool {
    validate(packet).is_some_and(|effects| effects.balance == 0)
}
