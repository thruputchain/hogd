# A token in Lean

An experiment: a contract written in Lean 4, proved in Lean, and run by hogd's
RV32 VM. Nothing in hogd's build or CI uses it.

- `Token/Contract.lean` is the contract, written against the `Host` interface in
  `Thruput/Host.lean`.
- `Token/Proofs.lean` proves, over the pure `Host` in `Thruput/Model.lean`, that
  a transfer moves exactly its amount and that balances always add up to the
  supply.
- `Token/Entry.lean` is the entry point. It runs the same contract over the
  syscalls in `Thruput/Guest.lean`.
- `runtime/` is the part of Lean's runtime a contract needs, and the syscalls.

`build.sh` has Lean compile the contract to C, links that with `runtime/`, and
lowers the result with `rv32-lower`. A broken proof fails the build.

## Running it

Install [elan](https://github.com/leanprover/elan), clang and lld with RISC-V
support, and `rv32-lower` (`scripts/fetch.sh` does the last). Then:

```sh
cd tests && cargo test
```

This builds the artifact and calls it from Rust through the SDK's typed client,
in hogd's executor.

## What the proofs do not cover

The proofs are about the Lean source, one transaction at a time. They trust
Lean's compiler, clang, `runtime/runtime.c`, calldata decoding, and that `Model`
matches the chain. How transactions in one block interact is only tested.

The runtime never frees memory and has no big numbers: a `Nat` of 2^31 or more
faults. It is written against the C interface of the Lean version in
`lean-toolchain`. The token emits no events and has no allowances.
