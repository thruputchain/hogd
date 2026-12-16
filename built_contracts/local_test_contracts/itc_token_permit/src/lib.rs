//! `itc_token` with `TokenPermit` and `InterfaceDiscovery` on top: the same storage keys,
//! updates and events. The RV32 reference for the native token's permit and
//! InterfaceDiscovery surfaces.

#![no_std]

pub use thruput_token_if as interface;
pub use thruput_token_permit_if as permit_interface;

pub use interface::{Token, TokenClient};
pub use permit_interface::{TokenPermit, TokenPermitClient};
pub use thruput_interface_discovery_if::{
    InterfaceDiscovery, InterfaceDiscoveryClient,
};

mod implementation;

pub use implementation::TestToken;
