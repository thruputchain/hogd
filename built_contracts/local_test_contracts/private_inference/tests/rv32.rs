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

#[test]
fn wide_labels_survive_page_eviction_and_committed_blocks() {
    let path = std::env::var("PRIVATE_INFERENCE_RV32").unwrap_or_else(|_| {
        "../../../target/thruput/private_inference.rv32a".to_owned()
    });
    let env = TestEnvironment::no_cost();
    let hash = env.setup_create_contract(&load_rv32_contract(&path));
    let owner = ContractAddress::named("paged evaluator owner");
    let opened = env.transact(|tx| {
        tx.call(&owner).run(|| {
            let addr =
                deploy_contract(&sha256_static!("paged evaluator"), &hash);
            let mut inputs = [0x3cu8; 32];
            inputs[16..].fill(0x5a);
            // Page two receives A XOR B. Page one then receives B.
            let first = [0u8, 0, 0, 1, 0, 190, 0, 0, 190, 0, 0, 0, 64, 0];
            let second = [0u8, 190, 0, 64, 0, 129, 0]; // recovers A
            let tail =
                (b"2pc-wide", &[0u8; 32], &second[..]).hash().into_inner();
            let root = (b"2pc-wide", &tail, &first[..]).hash().into_inner();
            let client = Client::new(&addr);
            client.open_session(8, &[1; 16], &root, &inputs);
            client.evaluate_wide(8, 0, &tail, &first);
            addr
        })
    });
    opened.assert_success();
    let addr: ContractAddress = opened.assert_return_as();
    env.advance_block();
    let second = [0u8, 190, 0, 64, 0, 129, 0];
    let finish = |caller: &ContractAddress| {
        env.transact(|tx| {
            tx.call(caller).run(|| {
                Client::new(&addr).evaluate_wide(8, 1, &[0; 32], &second);
            })
        })
    };
    assert!(!finish(&ContractAddress::named("other wallet")).is_success());
    finish(&owner).assert_success();
    env.advance_block();
    assert!(!finish(&owner).is_success());
    env.transact(|tx| {
        tx.call(&owner).run(|| {
            let client = Client::new(&addr);
            assert_eq!(client.page_count(8), 3);
            assert_eq!(client.wide_result(8, 129), [0x3c; 16]);
            assert_eq!(client.wide_result(8, 64), [0x5a; 16]);
            client.clear_pages(8, 1);
            assert_eq!(client.page_count(8), 2);
            client.clear_pages(8, 16);
            client.close_session(8);
            client.close_session(8); // recover from a lost close receipt
        })
    })
    .assert_success();
}
