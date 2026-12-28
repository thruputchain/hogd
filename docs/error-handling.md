# Error Handling in hog-exec and hog-db

**Status:** Proposed

How hog-exec and hog-db report failures inside a process and to each other.
[The component failure model](component-failure-model.md) covers what happens
between processes when one of them stops.

## Which Kind of Failure

| Failure | What to do |
|---|---|
| A bug in our own code: a broken invariant | `CHECK` or `panic` |
| Out of memory | End the process. Do not catch `std::bad_alloc` |
| Bad input from a client, a contract or another validator | Reject it with an error where it enters |
| An outcome the caller handles: not found, a conflict, a stale block | Return a status |
| A peer hogd process is gone, or its reply does not decode | Return a status from the proxy that made the call |
| Corrupt data on disk | Return a status that stops the block. Never skip it |

## Rules

1. **Return `std::expected`.** Use `HogDbStatus<T>` in hog-db. In hog-exec use
   `SystemStatus<T>`, or `SyscallStatus<T>` for an error the contract sees. Do
   not throw.
2. **Make RPCs with `try_client`.** It returns transport and decoding failures
   as a status. The throwing client is for tests.
3. **Translate each error once, where it crosses a boundary.** One function per
   pair of types maps `HogDbCode` to `RPCError`, and one maps `RPCError` to
   `SystemErrorCode`. The code between boundaries passes errors on unchanged.
4. **List every code when translating.** No `default:`, so a new code fails to
   compile until someone decides what it means.
5. **Log an error once, where it is translated or handled.** That is the last
   place that knows the cause. Code that only passes it on does not log it.
6. **Mark failure branches `[[unlikely]]`** when they mean a fault rather than
   an ordinary outcome.
7. **Hold a `PerThreadARC` reference in a `PerThreadARCRef`**, so that a path
   which forgets to release it stops the process instead of leaking the block.

## What Each System Error Means

| `SystemErrorCode` | Meaning | What happens |
|---|---|---|
| `Abandon` | The chain moved past this block | The block is dropped and work continues |
| `ValidationFailure` | The proposer's block is wrong | The block is rejected |
| `Unrecoverable` | This node cannot continue safely | The mempool panics |

`Unrecoverable` stops the node, so return it only for a fault. A failure that
belongs to one transaction needs its own code.

## Where the Code Differs Today

- **Out of memory:** both services catch allocation failures in many places and
  return `Unrecoverable` or `kInternal`. A `std::set_new_handler` that aborts,
  installed at startup, would end the process at the failed allocation and
  leave those catches with nothing to do.
- **RPC failures:** each `DatabaseProxy` method that makes an RPC wraps the
  throwing client in its own `catch`. `EventServerProxy::open_block` does not
  catch at all.
- **`HogDbCode` to `RPCError`:** there are two mappings, in `rpc_from_exec.cc`
  and `rpc_from_gateway.cc`. The first has a `default:`, which sends
  `kTypeMismatch`, `kExists` and `kBusy` as `kRPCTransactionFailed`.
- **`kRPCTransactionFailed`:** hog-db sends it to fail one transaction and not
  the whole block. hog-exec does not recognise it and returns `Unrecoverable`,
  which stops the node.

Delete each entry as it is fixed.
