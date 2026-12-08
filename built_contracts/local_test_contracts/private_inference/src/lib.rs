#![no_std]

mod gates;
mod implementation;
pub mod interface;

pub use interface::{Client, PrivateInference, PrivateInferenceEntrypoints};
