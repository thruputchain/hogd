#![cfg_attr(not(feature = "std"), no_std)]

#[cfg(feature = "dev")]
extern crate std;

extern crate alloc;

mod implementation;
mod interface;

// A client stub that provides the interface via cross-contract calls
pub use interface::Client;

pub use implementation::{SimpleWalletMlDsaContract, WalletError};

pub use interface::SimpleWalletMlDsa;

thruput_sdk::declare_mock_contract!();
