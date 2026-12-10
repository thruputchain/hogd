//! Client state reconstructed from committed pool records in indexer order.
use crate::{decode, wallet::prove, Node, VERSION};
use orchard::{
    circuit::ProvingKey,
    keys::{FullViewingKey, Scope, SpendingKey},
    Address, Note,
};
use sha2::{Digest, Sha256};
use std::collections::HashMap;

pub fn spending_key(seed: &[u8; 32]) -> Result<SpendingKey, String> {
    SpendingKey::from_zip32_seed(seed, 1, zip32::AccountId::ZERO)
        .map_err(|e| format!("key derivation failed: {e:?}"))
}

struct Owned {
    note: Note,
    position: Option<usize>,
}

type PendingOutput = (Node, Option<[u8; 32]>);

#[derive(Default)]
pub struct Account {
    pub activity: Vec<String>,
    leaves: Vec<Node>,
    pending: HashMap<[u8; 32], Vec<PendingOutput>>,
    owned: HashMap<[u8; 32], Owned>,
}

impl Account {
    pub fn observe(
        &mut self,
        view: &FullViewingKey,
        method: u8,
        data: &[u8],
    ) -> Result<(), String> {
        match method {
            1 => {
                let bundle = decode(data).ok_or("invalid indexed payment")?;
                let id: [u8; 32] = Sha256::digest(data).into();
                let mut outputs = Vec::new();
                for (index, action) in bundle.actions().iter().enumerate() {
                    if let Some(input) =
                        self.owned.remove(&action.nullifier().to_bytes())
                    {
                        self.activity.push(format!(
                            "{} spent note {}",
                            hex::encode(id),
                            input.note.value().inner()
                        ));
                    }
                    let note = [Scope::External, Scope::Internal]
                        .into_iter()
                        .find_map(|scope| {
                            bundle
                                .decrypt_output_with_key(
                                    index,
                                    &view.to_ivk(scope),
                                )
                                .map(|x| x.0)
                        });
                    let nf =
                        note.filter(|n| n.value().inner() > 0).map(|note| {
                            let nf = note.nullifier(view).to_bytes();
                            self.owned.insert(
                                nf,
                                Owned {
                                    note,
                                    position: None,
                                },
                            );
                            nf
                        });
                    if let Some(note) = note {
                        if note.value().inner() > 0 {
                            self.activity.push(format!(
                                "{} received {}",
                                hex::encode(id),
                                note.value().inner()
                            ));
                        }
                    } else if let Some((note, to, _)) = bundle
                        .recover_output_with_ovk(
                            index,
                            &view.to_ovk(Scope::External),
                        )
                    {
                        self.activity.push(format!(
                            "{} sent {} to {}",
                            hex::encode(id),
                            note.value().inner(),
                            hex::encode(to.to_raw_address_bytes())
                        ));
                    }
                    outputs.push((Node::from_cmx(action.cmx()), nf));
                }
                self.pending.insert(id, outputs);
            }
            2 => {
                let ids: Vec<[u8; 32]> = data
                    .chunks_exact(32)
                    .map(|id| id.try_into().unwrap())
                    .collect();
                if !data.len().is_multiple_of(32)
                    || ids.is_empty()
                    || ids.len() > 32
                    || ids.windows(2).any(|p| p[0] >= p[1])
                    || ids.iter().any(|id| !self.pending.contains_key(id))
                {
                    return Err(
                        "invalid publication or incomplete chain history"
                            .into(),
                    );
                }
                for id in ids {
                    for (leaf, nf) in self.pending.remove(&id).unwrap() {
                        if let Some(owned) =
                            nf.and_then(|nf| self.owned.get_mut(&nf))
                        {
                            owned.position = Some(self.leaves.len());
                        }
                        self.leaves.push(leaf);
                    }
                }
            }
            _ => return Err("unknown pool record".into()),
        }
        Ok(())
    }

    pub fn balance(&self) -> (u128, u128) {
        self.owned.values().fold((0, 0), |(ready, pending), owned| {
            let value = u128::from(owned.note.value().inner());
            if owned.position.is_some() {
                (ready + value, pending)
            } else {
                (ready, pending + value)
            }
        })
    }

    pub fn pay(
        &self,
        key: &SpendingKey,
        to: Address,
        value: u64,
    ) -> Result<Vec<u8>, String> {
        if value == 0 {
            return Err("payment must be positive".into());
        }
        let mut notes: Vec<_> = self
            .owned
            .values()
            .filter_map(|owned| Some((owned.position?, owned.note)))
            .collect();
        notes.sort_by_key(|(pos, note)| {
            (std::cmp::Reverse(note.value().inner()), *pos)
        });
        let mut spends = vec![];
        let mut total = 0u64;
        for (pos, note) in notes.into_iter().take(2) {
            total = total
                .checked_add(note.value().inner())
                .ok_or("amount overflow")?;
            spends.push((pos, note));
            if total >= value {
                break;
            }
        }
        if total < value {
            return Err("insufficient published funds in two notes".into());
        }
        let mut outputs = vec![(to, value)];
        if total > value {
            outputs.push((
                FullViewingKey::from(key).address_at(0u32, Scope::Internal),
                total - value,
            ));
        }
        prove(
            &ProvingKey::build(VERSION),
            &self.leaves,
            Some(key),
            &spends,
            &outputs,
            [0; 32],
        )
    }

    pub fn deposit(to: Address, value: u64) -> Result<Vec<u8>, String> {
        if value == 0 {
            return Err("deposit must be positive".into());
        }
        prove(
            &ProvingKey::build(VERSION),
            &[],
            None,
            &[],
            &[(to, value)],
            [0; 32],
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::relayable;

    #[test]
    fn restore_view_and_spend_two_notes_with_change() {
        let alice = spending_key(&[3; 32]).unwrap();
        let view = FullViewingKey::from_bytes(
            &FullViewingKey::from(&alice).to_bytes(),
        )
        .unwrap();
        let bob = FullViewingKey::from(&spending_key(&[4; 32]).unwrap());
        let address = view.address_at(0u32, Scope::External);
        let recipient = bob.address_at(0u32, Scope::External);
        let deposit = prove(
            &ProvingKey::build(VERSION),
            &[],
            None,
            &[],
            &[(address, 3), (address, 4)],
            [0; 32],
        )
        .unwrap();
        assert!(!relayable(&deposit));
        let mut wallet = Account::default();
        wallet.observe(&view, 1, &deposit).unwrap();
        assert_eq!(wallet.balance(), (0, 7));
        assert!(wallet.pay(&alice, recipient, 5).is_err());
        let published = Sha256::digest(&deposit);
        wallet.observe(&view, 2, &published).unwrap();
        let payment = wallet.pay(&alice, recipient, 5).unwrap();
        assert!(relayable(&payment));
        wallet.observe(&view, 1, &payment).unwrap();
        assert_eq!(wallet.balance(), (0, 2));
        assert!(wallet.pay(&alice, recipient, 3).is_err());
        wallet.observe(&view, 2, &Sha256::digest(&payment)).unwrap();
        assert_eq!(wallet.balance(), (2, 0));
        assert!(wallet
            .activity
            .iter()
            .any(|line| line.contains(" sent 5 to ")));

        let mut restored = Account::default();
        for (method, data) in [
            (1, deposit.as_slice()),
            (2, &published),
            (1, &payment),
            (2, &Sha256::digest(&payment)),
        ] {
            restored.observe(&bob, method, data).unwrap();
        }
        assert_eq!(restored.balance(), (5, 0));
    }
}
