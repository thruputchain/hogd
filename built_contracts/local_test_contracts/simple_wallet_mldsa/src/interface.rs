use thruput_sdk::*;

#[contract(client = Client)]
pub trait SimpleWalletMlDsa {
    fn initialize(&mut self, owner: &MlDsa65PublicKey);
    fn do_action(&self, signature: &MlDsa65Signature, invocation_bytes: &[u8]);
}
