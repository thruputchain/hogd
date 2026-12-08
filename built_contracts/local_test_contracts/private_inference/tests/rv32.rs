use private_inference::Client;
use thruput_sdk::*;

const PACKET: &[u8] = include_bytes!("tile.packet");
const EXPECTED: &[u8] = include_bytes!("tile.expected");

#[test]
fn evaluate_emp_projection_and_clamp() {
    let path = std::env::var("PRIVATE_INFERENCE_RV32").unwrap_or_else(|_| {
        "../../../target/thruput/private_inference.rv32a".to_owned()
    });
    let contract = load_rv32_contract(&path);
    let env = TestEnvironment::no_cost();
    let hash = env.setup_create_contract(&contract);
    let caller = ContractAddress::named("private inference client");
    let deployed = env.transact(|tx| {
        tx.call(&caller).run(|| {
            deploy_contract(
                &sha256_static!("private inference evaluator"),
                &hash,
            )
        })
    });
    deployed.assert_success();
    env.advance_block();
    let addr: ContractAddress = deployed.assert_return_as();
    let seed: &[u8; 16] = PACKET[..16].try_into().unwrap();
    let code = &PACKET[288..];
    let end = [0u8; 32];
    // First three XOR instructions. The second chunk consumes the first
    // carry and finishes the remaining linear and nonlinear operations.
    let (first, second) = code.split_at(12);
    let tail = (b"2pc-chunk", &end, second);
    let opened = env.transact(|tx| {
        tx.call(&caller).run(|| {
            let h = tail.hash().into_inner();
            let root = (b"2pc-chunk", &h, first).hash().into_inner();
            Client::new(&addr).open_session(1, seed, &root, &PACKET[16..288]);
            h
        })
    });
    opened.assert_success();
    env.advance_block();
    let h: [u8; 32] = opened.assert_return_as();
    let eval = |cursor, next: &[u8; 32], bytes: &[u8]| {
        env.transact(|tx| {
            tx.call(&caller).run(|| {
                let before = stats::gas_remaining();
                Client::new(&addr).evaluate_chunk(1, cursor, next, bytes);
                before - stats::gas_remaining()
            })
        })
    };
    assert!(!eval(1, &end, second).is_success());
    assert!(!eval(0, &h, second).is_success());
    eval(0, &h, first).assert_success();
    env.advance_block();
    assert!(!eval(0, &h, first).is_success());
    let run = eval(1, &end, second);
    run.assert_success();
    env.advance_block();
    eprintln!(
        "14-AND evaluator transaction, inner call gas: {}",
        run.assert_return_as::<u64>()
    );
    env.transact(|tx| {
        tx.call(&caller).run(|| {
            let client = Client::new(&addr);
            assert_eq!(client.status(1), 2);
            for (i, expected) in EXPECTED.chunks_exact(16).enumerate() {
                assert_eq!(client.result(1, 32 + i as u32), expected);
            }
            client.close_session(1);
        })
    })
    .assert_success();
}
