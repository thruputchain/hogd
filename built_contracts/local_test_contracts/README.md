# local_test_contracts

Test contracts checked directly into this repo, unlike the sibling
`integration_test_contracts/` directory, which is a git submodule. Use this
directory when a contract should evolve in lockstep with hogd (same PR, same
review, no submodule pointer dance).

Both directories share the cargo workspace rooted at `built_contracts/`
(`Cargo.toml` / `Cargo.lock`) and the same build pipeline: `build_risc.sh`
lowers each crate to a `<name>.rv32a` artifact via thruput-cli, and
`generate_header.py` turns the emitted `<name>_spec.json` into a C++ header
(`build/built_contracts/<name>.h`). Outputs land flat in
`build/built_contracts/`, so crate names must be unique across both
directories.

## Adding a contract

1. Create `local_test_contracts/<name>/` with `Cargo.toml` and
   `src/{lib.rs, main.rs, interface.rs, implementation.rs}` — copy an
   existing crate here as a template.
2. Add `local_test_contracts/<name>` to the workspace `members` list in
   `built_contracts/Cargo.toml`, then refresh the lockfile:
   `cd built_contracts && cargo metadata --offline > /dev/null`.
3. Add `local_test_contracts/<name>` to the `add_riscv_builds(SPEC_CONTRACTS ...)`
   call in `built_contracts/CMakeLists.txt`, and add
   `add_contract_header(<name>)` if C++ tests consume it.
4. Build with the `build_all_contracts` target; consume from C++ tests via
   `#include "built_contracts/<name>.h"` and
   `ContractTraitMeta<<name>::<Trait>>::load_rv32()`.

## Current contracts

- `input_alias_test` — which memory arguments of a syscall may overlap:
  inputs may share bytes with each other, an output may share bytes with
  nothing, and a zero-length span overlaps only a range it lies strictly
  inside. Each method places its arguments with raw argument words and asserts
  on the results itself. Driven by
  `hogd/hog_exec/runtime/input_alias_test_rv32_test.cc`.
- `math_syscall_test`: U256Sqrt, U256MulDivRem and U128MulDivRem. The host
  test picks operands and checks the results; the guest checks each syscall
  against the SDK's software arithmetic, a zero divisor, and which arguments
  may overlap. Driven by
  `hogd/hog_exec/runtime/syscall_tests/math_syscall_test_rv32_test.cc`.
- `tx_context_test` — transaction-context syscalls: GetSourceTransactionHash,
  GetBlockHeight, and the valid-statistic side of GetTransactionStatistics.
  Driven by `hogd/hog_exec/runtime/tx_context_tests.cc`.
- `auth_weight_test` — auth-configuration syscalls from a guest frame:
  WriteAddressRequiredWeight (happy path + read-only-frame rejection) and
  GetAuthClaim. Driven by `hogd/hog_exec/runtime/auth_weight_tests.cc`.
- `airdrop_faucet` — a genesis ROOT contract for testnet-style chains: mints
  any requested amount to the caller (the native token's mint is gated on the
  genesis-root address). Its first claim also funds the token contract's own
  storage rows and its own, the faucet analog of the stock ceremony's
  token_funding and root_funding mints; an exclusive set on a marker key makes
  that bootstrap one-time, since a guard on a commutative balance would let
  concurrent first claims each mint the funding.
  Driven by `hogd/hog_exec/runtime/faucet_scenario_test.cc`.
- `drip_faucet` — a rate-limited genesis ROOT contract: at most 100 native
  tokens per 5-block window, globally, tracked with a CapacityConstraint so
  concurrent same-window claims compose and only aggregate overdraws are
  rejected (at block packing). Driven by
  `hogd/hog_exec/runtime/faucet_scenario_test.cc`.
- `interface_discovery_probe` — an InterfaceDiscovery caller: `supports` runs
  `InterfaceDiscoveryClient::supports` against a target for Token, TokenPermit, InterfaceDiscovery
  and its own interface, and `probe_interface` makes one read-only
  `supports_interface` call, returning `None` when the call itself fails.
  Checks the native token's InterfaceDiscovery from a real contract-side caller. Driven
  by `hogd/hog_exec/runtime/interface_discovery_probe_test.cc`.
- `faucet_caller` — a contract-shaped faucet user for the bootstrap-loop
  scenario: deployed through the default wallet by an airdrop-funded pubkey
  account, then claims from the faucet for itself. Driven by
  `hogd/hog_exec/runtime/faucet_scenario_test.cc`.
- `invoke_malformed_tokens_test` — the Invoke syscall's handling of a
  malformed owned-auth-token byte span (not a whole number of 4-byte ids)
  alongside large calldata (#2327): rejected ahead of admission, so ahead
  of the host's calldata copy, with a control showing the same calldata does
  reach a child frame once the span is well-formed. Driven by
  `hogd/hog_exec/runtime/invoke_malformed_tokens_rv32_test.cc`.
- `storage_reads` — a transaction whose cost is HogDb round trips, not
  compute: `read_keys(seed, count)` reads `count` seed-derived keys one after
  another. Driven by `hogd/hog_exec/bench/makespan_runner.cc`.
- `itc_token_permit`: `itc_token` with the `TokenPermit` interface
  (`thruput-token-permit-if`) implemented on top: the same storage keys,
  strict updates and events, so it is the RV32 reference the native token's
  `permit` and `transfer_from_signed` are held byte-identical to. It also
  invokes `impl_interface_discovery!()` (`thruput-interface-discovery-if`), so it is the reference for
  the native token's `supports_interface` / `supports_interfaces` answers.
  Driven by `hogd/hog_exec/runtime/token_permit_parity_test.cc`.
- `simple_wallet_mldsa` — `simple_wallet` (in `integration_test_contracts/`)
  with an ML-DSA-65 owner key: `do_action(signature, invocation_bytes)`
  checks the signature in the contract through VerifySignature, then makes
  the call. The Token load generator drives it when asked for ML-DSA-65
  signatures (`hogd/loadgen/token_experiment.h`).
