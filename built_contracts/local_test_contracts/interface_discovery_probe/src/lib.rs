//! A contract-side InterfaceDiscovery caller: it asks another contract which interfaces
//! it implements the way real contracts do, through `InterfaceDiscoveryClient`, so a
//! test can check what such a caller actually sees.

#![no_std]

mod implementation;
pub mod interface;

pub use interface::{Client, InterfaceDiscoveryProbe};
