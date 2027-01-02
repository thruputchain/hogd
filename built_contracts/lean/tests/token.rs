//! Rust callers using the Lean token through the SDK's typed client, so these
//! also check that its method IDs and encodings are the ones Rust uses.

use std::path::Path;
use std::process::Command;
use std::sync::Once;

use thruput_sdk::*;

#[contract(client = Client)]
pub trait LeanToken {
    fn init(supply: u64);
    fn transfer(to: &ContractAddress, amount: u64);
    fn balance_of(owner: &ContractAddress) -> u64;
    fn total_supply() -> u64;
}

/// `LeanToken`'s methods called with the wrong arguments.
pub mod malformed {
    use thruput_sdk::*;

    #[contract(client = Client)]
    pub trait LeanToken {
        fn init();
        fn transfer(to: &ContractAddress);
        fn total_supply(extra: u64) -> u64;
        fn missing();
    }
}

const TOKEN: ContractAddress = ContractAddress::new([0x1E; 32]);

fn deploy() -> TestEnvironmentHandle {
    static BUILD: Once = Once::new();
    let artifact = Path::new(env!("CARGO_TARGET_TMPDIR")).join("token.rv32a");
    BUILD.call_once(|| {
        let script = Path::new(env!("CARGO_MANIFEST_DIR")).join("../build.sh");
        let status = Command::new(script).arg(&artifact).status().unwrap();
        assert!(status.success());
    });
    let env = TestEnvironment::no_cost();
    let contract = load_rv32_contract(artifact);
    env.setup_create_contract(&contract);
    env.setup_create_deployment(&TOKEN, &contract);
    env
}

fn address(name: &str) -> ContractAddress {
    ContractAddress::named(name)
}

fn run(
    env: &TestEnvironmentHandle,
    caller: &str,
    body: impl Fn(Client) + std::panic::UnwindSafe + Clone + Send + Sync + 'static,
) -> TransactResult {
    env.transact(|tx| {
        tx.call(&address(caller))
            .run(move || body(Client::new(&TOKEN)))
    })
}

/// A token whose whole supply, committed in an earlier block, is Alice's.
fn deploy_with_supply(supply: u64) -> TestEnvironmentHandle {
    let env = deploy();
    run(&env, "alice", move |token| token.init(supply)).assert_success();
    env.advance_block();
    env
}

fn assert_balances(env: &TestEnvironmentHandle, alice: u64, bob: u64) {
    run(env, "anyone", move |token| {
        assert_eq!(token.balance_of(&address("alice")), alice);
        assert_eq!(token.balance_of(&address("bob")), bob);
        assert_eq!(token.total_supply(), alice + bob);
    })
    .assert_success();
}

#[test]
fn transfers_move_balances() {
    let (supply, amount) = (1_000_000, 250);
    let env = deploy_with_supply(supply);
    assert_balances(&env, supply, 0);
    run(&env, "alice", move |token| {
        token.transfer(&address("bob"), amount)
    })
    .assert_success();
    env.advance_block();
    assert_balances(&env, supply - amount, amount);
    run(&env, "bob", move |token| {
        token.transfer(&address("bob"), amount)
    })
    .assert_success();
    env.advance_block();
    assert_balances(&env, supply - amount, amount);
}

#[test]
fn supply_can_be_u64_max() {
    assert_balances(&deploy_with_supply(u64::MAX), u64::MAX, 0);
}

#[test]
fn overdraft_reverts() {
    let supply = 100;
    let env = deploy_with_supply(supply);
    run(&env, "alice", move |token| {
        token.transfer(&address("bob"), supply + 1)
    })
    .assert_abort();
    env.advance_block();
    assert_balances(&env, supply, 0);
}

#[test]
fn second_init_reverts() {
    let env = deploy_with_supply(100);
    run(&env, "bob", |token| token.init(1)).assert_abort();
}

#[test]
fn inits_in_one_block_conflict() {
    let supply = 100;
    let env = deploy();
    let init = move |token: Client| token.init(supply);
    run(&env, "alice", init).assert_success();
    run(&env, "alice", init).assert_commit_failed();
    env.advance_block();
    assert_balances(&env, supply, 0);
}

#[test]
fn transfers_in_one_block_cannot_overdraw_together() {
    let (supply, amount) = (100, 60);
    let env = deploy_with_supply(supply);
    let transfer = move |token: Client| token.transfer(&address("bob"), amount);
    run(&env, "alice", transfer).assert_success();
    run(&env, "alice", transfer).assert_commit_failed();
    env.advance_block();
    assert_balances(&env, supply - amount, amount);
}

#[test]
fn one_transaction_sees_its_own_writes() {
    let env = deploy();
    run(&env, "alice", |token| {
        let (supply, amount) = (100, 30);
        token.init(supply);
        token.transfer(&address("bob"), amount);
        token.transfer(&address("bob"), amount);
        assert_eq!(token.balance_of(&address("alice")), supply - 2 * amount);
        assert_eq!(token.balance_of(&address("bob")), 2 * amount);
    })
    .assert_success();
}

#[test]
fn malformed_calls_fault() {
    let env = deploy_with_supply(100);
    let calls: [fn(malformed::Client); 4] = [
        |token| token.init(),
        |token| token.transfer(&address("bob")),
        |token| _ = token.total_supply(1),
        |token| token.missing(),
    ];
    for call in calls {
        run(&env, "alice", move |_| call(malformed::Client::new(&TOKEN)))
            .assert_fault();
    }
}
