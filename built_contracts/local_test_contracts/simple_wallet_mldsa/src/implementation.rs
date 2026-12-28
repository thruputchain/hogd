//! `simple_wallet` with an ML-DSA-65 owner key: one owner key, whose
//! signature over an encoded invocation authorizes the wallet to perform that
//! call. The signature is checked in the contract, as `simple_wallet` checks
//! its Ed25519 one, so the ERC20 load generator can drive either wallet with
//! the same `do_action(signature, invocation_bytes)` shape.

extern crate alloc;

use super::interface::*;
use thruput_sdk::*;

#[contract_exception]
pub enum WalletError {
    /// The signature does not verify under the owner's key.
    InvalidSignature = 1,
}

#[storage]
pub struct SimpleWalletMlDsaContract {
    owner: thruput_sdk::storage::Value<MlDsa65PublicKey>,
}

#[contract]
impl SimpleWalletMlDsa for SimpleWalletMlDsaContract {
    fn initialize(&mut self, owner: &MlDsa65PublicKey) {
        self.owner.set(owner);
    }

    fn do_action(&self, signature: &MlDsa65Signature, invocation_bytes: &[u8]) {
        // Pure ML-DSA-65 with an empty context string.
        let owner = self.owner.get();
        if sys::uninit_VerifySignature(
            CryptographicScheme::MlDsa65.0,
            signature.as_slice(),
            owner.as_slice(),
            invocation_bytes,
        )
        .is_err()
        {
            thruput_sdk::throw(WalletError::InvalidSignature);
        }

        let (addr, entrypoint, gas_limit, calldata): (
            ContractAddress,
            ContractEntrypointID,
            u64,
            &[u8],
        ) = thruput_sdk::__xdrs::txs::decode(invocation_bytes).unwrap();

        let auth_handles = AuthHandleBuf::new();

        let mut return_buf = thruput_sdk::call::ReturnBuf::new();
        let mut returned_auth_handles = AuthHandleBuf::new();
        let _ = thruput_sdk::call::contract_call(
            &addr,
            entrypoint,
            gas_limit,
            calldata,
            &auth_handles,
            0,
            &mut return_buf,
            &mut returned_auth_handles,
        )
        .unwrap();
    }
}
