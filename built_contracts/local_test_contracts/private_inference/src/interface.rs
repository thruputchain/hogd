use thruput_sdk::*;

#[contract(client = Client)]
pub trait PrivateInference {
    fn open_session(
        nonce: u64,
        seed: &[u8; 16],
        root: &[u8; 32],
        inputs: &[u8],
    );
    fn evaluate_chunk(nonce: u64, cursor: u32, next: &[u8; 32], code: &[u8]);
    fn evaluate_wide(nonce: u64, cursor: u32, next: &[u8; 32], code: &[u8]);
    fn wide_result(nonce: u64, register: u32) -> [u8; 16];
    fn page_count(nonce: u64) -> u32;
    fn clear_pages(nonce: u64, count: u32);
    fn status(nonce: u64) -> u32;
    fn result(nonce: u64, register: u32) -> [u8; 16];
    fn close_session(nonce: u64);
}
