#pragma once

#include <cassert>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "auth_token.hh"
#include "contract.hh"
#include "db_conflict.hh"
#include "event.hh"
#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/container/flat_key_set.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/auth_subtoken.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/components/new_contract_set.h"
#include "hogd/hog_exec/components/transaction_stats.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/invocation_frame.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/prepared_contract.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/rv32/stack_usage.h"
#include "hogd/hog_exec/runtime/syscall_meta_concept.h"
#include "invoke_flag.hh"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "transaction_trace.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/vec.h"

namespace hogd {

class StorageSnapshotCache;

// What a storage read found, and what its database load cost.
//
// [load_gas] is nonzero only when the read was this transaction's first touch
// of the key, and is set whether or not [result] is an error: a read of a
// missing key, or of one holding another type, has already gone to the
// database by the time it can tell. Callers add it to the gas they charge.
template<typename T> struct StorageRead {
  SyscallStatus<T> result;
  GasAmount load_gas;
};

// TODO(geoff): root_invoke() validates any incoming contract code blobs.
// We may later do that validation preemptively in the coordinator.
// We may also wish to add checks to make sure that a contract that's created
// is actually deployed, and/or put limits on the size of an individual
// contract. What's done here is only check well-formedness of the code.

#if HOGD_RV32_STACK_USAGE_ENABLED
// One rv32 invocation's stack record: the first value its guest wrote to sp
// (x2), the stack top it established, and the lowest, the deepest point the
// stack reached, so sp_initial - sp_min is the invocation's stack usage. Both
// are rv32::kSpUnwritten if the guest never wrote sp.
struct Rv32StackUsageRecord {
  ContractAddress address;
  Runtime::MethodID method_id;
  uint32_t sp_initial;
  uint32_t sp_min;
};
#endif

// Data structure that manages all system calls and state associated with a
// running transaction.
// Core components:
//   - Invocation Frame Stack:  A stack of frame objects representing the
//   current state of a running transaction.  Each frame is a different
//   invocation on a contract. A contract might be invoked multiple times and
//   might be reentrant. Each frame either commits or reverts atomically, and
//   pushes its state changes into its parent frame.
//   - Storage Snapshot Cache reference: Object in which lookups to the database
//   are cached (reads).
//   - Runtime Context: Stores any relevant state internal to the contract
//   runtime.  Can be shared across runtime instances and across transactions.
//   Not implemented to be threadsafe.
class SystemCallHandler {
public:
  SystemCallHandler(Transaction const &tx, StorageSnapshotCache &snapshot_cache,
                    PerTransactionDatabaseProxy db_proxy,
                    PerTransactionEventServerProxy event_server_proxy,
                    ExecutionModeCtor execution_mode_ctor,
                    RuntimeContext &runtime_context);

  // The handler borrows tx.contracts_to_deploy for its whole lifetime (see
  // contracts_to_deploy_ below), so a temporary Transaction would dangle
  // before first use. Deleted to make that a compile error at the call site.
  SystemCallHandler(Transaction &&tx, StorageSnapshotCache &snapshot_cache,
                    PerTransactionDatabaseProxy db_proxy,
                    PerTransactionEventServerProxy event_server_proxy,
                    ExecutionModeCtor execution_mode_ctor,
                    RuntimeContext &runtime_context) = delete;

  // Constructor for views, test harness, mock infrastructure.
  // `block_timepoint` is what GetBlockTimepoint reports: there is no
  // transaction's block to take it from, so the caller states it.
  SystemCallHandler(StorageSnapshotCache &snapshot_cache,
                    PerTransactionDatabaseProxy db_proxy,
                    PerTransactionEventServerProxy event_server_proxy,
                    ExecutionModeCtor execution_mode_ctor,
                    RuntimeContext &runtime_context, AuthClaim auth_claim,
                    SHA256Hash source_tx_hash, TimePoint block_timepoint);

  // Disable move and copy.
  SystemCallHandler(SystemCallHandler &&ll) = delete;
  SystemCallHandler &operator=(SystemCallHandler &&ll) = delete;
  SystemCallHandler(const SystemCallHandler &ll) = delete;
  SystemCallHandler &operator=(const SystemCallHandler &ll) = delete;

  ~SystemCallHandler();

  // Debug management operations
  void enable_transaction_stats()
  {
    stats_ = std::make_unique<TransactionStats>();
  }

  auto *get_transaction_stats(this auto &self) { return self.stats_.get(); }

  // Root invocation of a transaction.  Cannot be called from within a syscall.
  // Must only be called once per transaction.
  x23::Async<InvokeResult> root_invoke();

  // Lower level functions to manipulate the invocation stack.
  // These should ONLY be used within the testing framework
  // and from the SDK FFI bindings
  //
  // On success returns the parent trace, if any, which should be stashed and
  // restored in finish_frame. Returns an Unrecoverable SystemError if child
  // frame admission fails under memory pressure; no child frame is pushed in
  // that case, so finish_frame must not be called (#3058).
  //
  // The frame's limits come from config_params(), held by the frame stack, so
  // this stays a noexcept non-coroutine boundary the FFI mock path enters.
  [[nodiscard]] SystemStatus<std::unique_ptr<InvocationFrameTrace>>
  start_frame(Invocation invocation, InvokeFlagSet flags,
              ValidatedAuthTokens owned_auth_tokens) noexcept;
  [[nodiscard]] x23::MaybeAsync<SystemStatus<std::pair<InvokeResult, bool>>>
  finish_frame(
      InvokeStatus<void> result,
      std::unique_ptr<InvocationFrameTrace> stashed_parent_trace) noexcept;

  InvocationFrameOutput get_most_recent_frame_output() const;
  x23::Vec<TxEmittedEvent> get_most_recent_frame_events() const;
  // As above, but move the output and events out instead of copying them (the
  // return buffer and event payloads can be large). For a caller that is done
  // with the handler: afterwards the getters above return unspecified values.
  InvocationFrameOutput extract_most_recent_frame_output();
  x23::Vec<TxEmittedEvent> extract_most_recent_frame_events();

  void enable_tracing();
  InvocationFrameTrace const *get_trace() const;

  void start_syscall_trace(SyscallNo syscall_number,
                           GasAmount current_gas_remaining);
  void finish_syscall_trace(HostFnStatus<SyscallErrorCode> status,
                            GasAmount gas_remaining_at_end);

  bool last_frame_finished() const noexcept { return last_frame_finished_; }
  bool is_running() const noexcept { return !invocation_frame_stack_.empty(); }

  // Admission checks a new invocation frame must pass, in the order their
  // error codes take precedence, grouped by the question each answers:
  //
  //   can this frame make any such call -- valid flags, no reentrance, room
  //   under the cross-invoke depth bound;
  //   does this call hold up -- auth tokens owned by the caller.
  //
  // Reentrance and the depth bound are conditions of the calling frame, so
  // they outrank the request's own validity: a reentrant or too-deep invoke
  // reports that even when it also forwards a token it does not own (#2973
  // established this for reentrance; the depth bound follows the same rule).
  //
  // Callers must run this before invoke(); invoke() does not repeat it.
  //
  // Failing is a no-op -- nothing here mutates the handler. The depth bound is
  // a plain load off the tip the snapshot cache loaded when the block was
  // opened.
  [[nodiscard]] SyscallStatus<void>
  validate_new_invocation(ContractAddress const &address, InvokeFlagSet flags,
                          ValidatedAuthTokens const &owned_auth_tokens) const;

  // Copy events from the currently active invocation frame.
  x23::Vec<TxEmittedEvent> copy_active_frame_events() const
  {
    CHECK(!invocation_frame_stack_.empty());
    return invocation_frame_stack_.copy_active_frame_events();
  }

  // Copy events from the last (root) frame after it has finished.
  x23::Vec<TxEmittedEvent> copy_last_frame_events() const
  {
    CHECK(last_frame_.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    return (*last_frame_).get_events();
  }
  // Called after the root invocation completes (by root_invoke or the mock
  // path) with the root frame's result. Stores it as root_invoke_result_
  // (rewriting it to ValidationFailure if final validation fails), marks the
  // root invocation finished (last_frame_finished_), and returns the
  // finalized result -- callers must consume the return value, not the
  // argument they passed in, or they miss the rewrite.
  [[nodiscard]] InvokeResult finalize_after_root_frame(InvokeResult result);

  template<SyscallNo Syscall> auto *get_syscall_trace_data() noexcept
  {
    if constexpr (Syscall == kNoTracingSyscall) {
      return static_cast<void *>(nullptr);
    }
    else {
      using return_t =
          std::remove_cvref_t<decltype(get<std::to_underlying(Syscall) + 1>(
              invocation_frame_trace_->system_calls.back().body))>;

      if (!invocation_frame_trace_) {
        return static_cast<return_t *>(nullptr);
      }
      assert(!invocation_frame_trace_->system_calls.empty());
      try {
        return &get<std::to_underlying(Syscall) + 1>(
            invocation_frame_trace_->system_calls.back().body);
      } catch (const std::exception &e) {
        panic("Failed to get syscall trace data for {}: {}", Syscall, e.what());
      }
    }
  }
  // Operations after root_invoke()

  // Attempt to commit the current transaction to the database.
  // Requirement: root_invoke() must be called first.
  // Calls abort_transaction if either the commit fails or
  // the root_invoke earlier had an error.
  x23::Async<ExecResult> try_commit_transaction();

  // The two-phase-commit conflict diagnostic from the most recent failed commit
  // push (the root lock-acquire / 2pc push, or the commit_body_discarded RCQ /
  // replay path), at the DbDiagnosticLevel the database selected from the block
  // mode. The kDbDiagnosticNone arm if the last push succeeded. Valid after
  // try_commit_transaction() returns: abort_transaction() does not reset it.
  // Intended for SDK / test surfacing. Note: on outcomes that abort without a
  // commit push (System/Unrecoverable errors, or an expired-uniquifier
  // ValidationFailure), this may reflect an earlier in-body try_invoke conflict
  // rather than None — abort_transaction() does not reset it, so consumers
  // should key on the returned ExecResult (a genuine commit conflict is
  // ExecResultTxNonDeterministicError) before interpreting this value.
  DbConflictResult const &last_commit_conflict() const;

#if HOGD_RV32_STACK_USAGE_ENABLED
  // Debug-only rv32 stack diagnostic (HOGD_RV32_STACK_USAGE; see
  // rv32/stack_usage.h). Rv32Runtime appends one record as each of its
  // invocations ends, in the order they finish, so a callee precedes its
  // caller. The test FFI reads them through get_rv32_stack_usage(); nothing in
  // the executor reads them back.
  void record_rv32_stack_usage(Rv32StackUsageRecord record);
  std::vector<Rv32StackUsageRecord> const &rv32_stack_usage() const
  {
    return rv32_stack_usage_;
  }
#endif

  [[nodiscard]] x23::Async<SystemStatus<void>> abort_transaction();

  // Adds the replay-nonce consume delta for the root invoked address to the
  // current subtransaction batch (no-op when there is no uniquifier). The delta
  // rides in the same batch/push as the surrounding deltas, so a duplicate or
  // expired nonce makes that batch's reservation fail and the transaction is
  // rejected as a replay.
  void add_replay_nonce_delta();

  // Commits a transaction whose body effects are discarded (a manual revert or
  // a deterministic fault). Adds validation-mode RCQ observation deltas and the
  // replay nonce to one batch, pushes it, then commits. A reservation conflict
  // (forged observation or replay) aborts the transaction and returns
  // ExecResultTxNonDeterministicError; otherwise returns success_result.
  x23::Async<ExecResult> commit_body_discarded(ExecResult success_result);
  // Emit the transaction's event log, including the gas the root result
  // consumed, to the event server.
  // Called for all deterministic outcomes (OK, DeterministicError, Reverted).
  //
  // [proposed_tx] is the full transaction body forwarded to the event server
  // alongside the event log (assembled in proposal mode, forwarded in
  // validation mode).  Tests that only exercise the event-log path pass an
  // empty ProposedTransaction{} explicitly.
  [[nodiscard]] x23::Async<SystemStatus<void>>
  emit_events(ExecResult exec_result, ProposedTransaction proposed_tx);

  // Proposal mode only: moves the proposal data out of the handler.
  // Can only be called after root_invoke()
  // (as otherwise the proposal data is not available), and only once.
  NondeterministicProposalData extract_proposal_data();

  // Syscalls: operations within an invocation

  template<auto... Flags, typename FlagSet>
  static constexpr bool validate_flags(FlagSet flags)
  {
    constexpr FlagSet kAllowedFlags = (0 | ... | std::to_underlying(Flags));
    return (flags & kAllowedFlags) == flags;
  }

  static constexpr bool validate_invoke_flags(InvokeFlagSet flags)
  {
    return validate_flags<InvokeFlag::TryInvoke, InvokeFlag::ReadOnly>(flags);
  }

  // Create and run a child call frame.
  // Should be called from within a syscall, after validate_new_invocation()
  // has admitted the call; invoke() does not repeat those checks.
  //
  // The child pays out of [gas_limit] for loading its contract, and runs with
  // what is left. One that cannot pay faults out of gas without running. See
  // pay_for_deployment_load().
  //
  // The result layers the two failure channels:
  //  - outer SystemError: a block-ending error (Unrecoverable / Abandon /
  //    ValidationFailure).
  //  - inner SyscallError: the invoke was rejected before any child frame ran
  //    (kSyscallErrorCodeInvalidSyscallInput / kSyscallErrorCodeReentrance).
  //    This is a complete no-op.
  //  - value (InvocationFrameStatusCode): a child frame ran; the value is how
  //    it ended (Return / Abort / Fault).
  [[nodiscard]]
  x23::Async<std::pair<SystemStatus<SyscallStatus<InvocationFrameStatusCode>>,
                       GasAmount>>
  invoke(ContractAddress const &address, Runtime::MethodID method,
         GasAmount gas_limit, Calldata calldata, InvokeFlagSet flags,
         ValidatedAuthTokens owned_auth_tokens);

  // syscall methods: can only be called when call_frame_stack_ is nonempty
  // (i.e. while at least one invoke() is running)
  const ContractAddress &get_current_address() const;

  [[nodiscard]] SyscallStatus<ContractAddress> get_msg_sender() const;
  SHA256Hash get_source_tx_hash() const;

  // return the calldata associated with the current active invocation.
  // Incorrect to call method when no invocation is running.
  // Reference invalidated when call frame changes.
  Calldata const &get_calldata() const;

  // Get the auth tokens supplied by the parent frame.
  // Incorrect to call method when no invocation is running.
  // Span invalidated when call frame changes.
  // The active frame's forwarded tokens are its ids 0..N-1.
  uint32_t get_parent_supplied_auth_token_count() const;

  AuthClaim const &get_auth_claim() const;

  // Get the buffer returned by a child call frame.
  // Error if most recent child did call set_return_buffer.
  [[nodiscard]] SystemStatus<SyscallStatus<const ReturnBuffer *>>
  get_return_buffer() const;
  // The ids the most recent child's returned tokens took in this frame.
  AuthTokenIdRange get_returned_auth_tokens() const;
  bool check_auth_tokens_owned(std::span<uint32_t const> token_ids) const;
  bool check_parent_can_take_auth_tokens(size_t count) const;
  // Called by the Return syscall.
  // Sets the buffer to be passed back to the parent call frame.
  // Can be called by root call frame, but in that case will be ignored.
  void set_return_buffer(ReturnBuffer &&returned_buffer, bool revert_frame,
                         std::vector<uint32_t> returned_auth_token_ids = {});

  [[nodiscard]] SyscallStatus<void> log_event(Topic const *topic0,
                                              Topic const *topic1,
                                              Topic const *topic2,
                                              std::span<const std::byte> data);
  [[nodiscard]] SyscallStatus<void> log_event(uint32_t num_topics,
                                              std::span<const std::byte> data);

  static ContractAddress
  static_get_deploy_address(ContractAddress const &sender,
                            SHA256Hash const &nonce,
                            SHA256Hash const &contract_hash);

  // Checks the code and the address it deploys to by reading them, which the
  // calling frame pays for out of [gas_available].
  [[nodiscard]] x23::Async<SystemStatus<StorageRead<ContractAddress>>>
  deploy_contract(SHA256Hash const &nonce, SHA256Hash const &contract_hash,
                  GasAmount gas_available);

  // GetContractHash: the hash of the code an invoke() of addr (the active
  // frame's address if null) would run, else StorageKeyNotExist. The calling
  // frame pays for reading the deployment out of [gas_available].
  [[nodiscard]] x23::Async<SystemStatus<StorageRead<SHA256Hash>>>
  get_contract_hash(ContractAddress const *addr, GasAmount gas_available);

  bool is_read_only() const
  {
    return invocation_frame_stack_.is_active_frame_read_only();
  }

  // === Crypto syscalls ===
  [[nodiscard]] SyscallStatus<void>
  sha256_update(uint32_t input_index, std::span<const std::byte> input_buffer,
                bool input_reset);
  [[nodiscard]] SyscallStatus<void> sha256_copy(uint32_t input_src_index,
                                                uint32_t input_dst_index);
  [[nodiscard]] SyscallStatus<SHA256Hash> sha256_finalize(uint32_t input_index);

  // === Bytestring syscalls ===
  // The returned span is only valid until another storage item is accessed.
  [[nodiscard]] x23::Async<SystemStatus<StorageRead<std::span<const uint8_t>>>>
  get_bytestring(StorageKeyContractData const &storage_key);
  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  set_bytestring(StorageKeyContractData const &storage_key,
                 std::span<const std::byte> input_bytestring);

  // === Nonnegative Integer syscalls ===
  // get_nnint returns the base value and the add value.
  // Returns the base value from the snapshot if load_from_snapshot is true.
  // Otherwise, returns a tx-local written set value, if one exists,
  // or nullopt if not.
  x23::Async<
      SystemStatus<StorageRead<std::pair<std::optional<int128_t>, int128_t>>>>
  get_nnint(StorageKeyContractData const &storage_key, bool load_from_snapshot);

  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  set_nnint(StorageKeyContractData const &storage_key,
            std::optional<int128_t> set_value, const int128_t &add_value);

  // === Delete syscall ===
  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  delete_object(StorageKeyContractData const &storage_key);

  // === Storage flags syscalls ===
  // A key's flags belong to the transaction's pending write to it, not to any
  // single write: writes leave them alone, and every delta pushed for the key
  // carries them. set_storage_flags ORs flags in and fails if no write to the
  // key is pending in the active frame's view; clear_storage_flags removes
  // them all.
  [[nodiscard]] SyscallStatus<void>
  set_storage_flags(StorageKeyContractData const &storage_key,
                    StorageDeltaFlagSet flags);
  [[nodiscard]] StorageDeltaFlagSet
  get_storage_flags(StorageKeyContractData const &storage_key);
  void clear_storage_flags(StorageKeyContractData const &storage_key);

  // === Retrocausal Queue syscalls ===
  [[nodiscard]] x23::Async<SystemStatus<SyscallStatus<void>>>
  retrocausal_queue_insert(StorageKeyContractData const &key,
                           std::span<const std::byte> queue_entry);
  [[nodiscard]] x23::Async<SystemStatus<SyscallStatus<QueueEntry>>>
  retrocausal_queue_consume(StorageKeyContractData const &key, bool peek);

  // == Native token syscalls ==
  // The load cost get_native_token_balance() would charge now, without loading.
  // The two must agree on what counts as a cold touch.
  [[nodiscard]] GasAmount
  peek_native_token_balance_load_gas(ContractAddress const &contract_address);
  [[nodiscard]] x23::Async<SystemStatus<StorageRead<int128_t>>>
  get_native_token_balance(ContractAddress const &contract_address);
  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  modify_native_token_balance(ContractAddress const &contract_address,
                              int128_t transfer_amount);

  // == Authentication syscalls ==
  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  change_public_key_registration(uint32_t key_index,
                                 PublicKeyConfigOpt new_key);

  [[nodiscard]] SystemStatus<SyscallStatus<void>>
  set_address_required_weight(Weight required_weight);

  // Auth token syscalls
  [[nodiscard]] SyscallStatus<uint32_t>
  mint_auth_token(RegisteredAuthToken token);
  [[nodiscard]] SyscallStatus<InvocationFrameStack::ConsumeAuthTokenResult>
  consume_auth_token(uint32_t token_id, BlockHeight current_height);

  // == Block statistics syscalls ==
  // Served off the tip the snapshot cache loaded when the block was opened,
  // so reading one cannot fail.
  BlockHeight get_block_height() const;
  NetworkHash const &get_network_hash() const;

  // Fixed at construction: proposal and validation take it from the block's
  // BlockExecutionContext, a view from its query.
  TimePoint get_block_timepoint() const { return block_timepoint_; }

  // == General access methods ==
  //
  // returns nullptr if the contract does not exist
  [[nodiscard]] x23::Async<SystemStatus<const Contract *>>
  resolve_contract(SHA256Hash const &hash) const;

  // Returns the image already built for `hash`: by perform_initial_validation
  // for an attachment, or by the block-scoped snapshot cache when it loaded an
  // already-committed contract. Never builds a second one. The result is
  // borrowed -- both owners are node-stable and outlive this transaction's
  // runtimes. Returns nullptr (wrapped) if `hash` names no contract.
  [[nodiscard]] x23::Async<SystemStatus<const PreparedContract *>>
  resolve_prepared_contract(SHA256Hash hash);

  // The parameters this transaction's chain puts in force.
  NetworkConfigParams const &config_params() const;

  // == Error conversion methods ==
  static ExecResult to_exec_result(InvokeErrorCode error_code);
  static ExecResult to_exec_result(SystemErrorCode error_code);

  static auto force_commit_or_abort()
  {
    debug_force_commit_abort_ = true;
    return x23::Defer([]() { debug_force_commit_abort_ = false; });
  }

private:
  RuntimeContext &runtime_context_;
  PerTransactionDatabaseProxy db_proxy_;
  PerTransactionEventServerProxy event_server_proxy_;
  InvocationFrameStack invocation_frame_stack_;
  std::unique_ptr<InvocationFrameTrace> invocation_frame_trace_;
#if HOGD_RV32_STACK_USAGE_ENABLED
  std::vector<Rv32StackUsageRecord> rv32_stack_usage_;
#endif

  const SHA256Hash source_tx_hash_;
  const AuthClaim auth_claim_;
  std::optional<Invocation> root_invocation_;

  // The transaction's replay-protection uniquifier and the root invoked address
  // it is consumed against. Both empty for the test-harness constructor (no
  // Transaction), in which case no replay nonce is consumed.
  const std::optional<Uniquifier> tx_uniquifier_;
  const std::optional<ContractAddress> root_invoked_address_;

  ExecutionModeData execution_mode_data_;

  // Borrowed, not copied (the #1538 deep copy is intentionally gone): this
  // references the ctor tx's contracts_to_deploy (kEmptyVec for the tx-less
  // ctor), and newly_created_contracts_ holds raw pointers into its elements.
  // The caller must keep the element storage alive for the handler's
  // lifetime. Moving the enclosing SignedTransaction is fine -- x23::Vec's
  // move steals the heap buffer, so element addresses are stable, and this
  // reference is only read in perform_initial_validation() anyway -- but
  // destroying the elements is not. executor_context.cc relies on this: it
  // moves signed_tx into the detached event coroutine after
  // try_commit_transaction(), the last point the contract pointers are read.
  NewContractBatch const &contracts_to_deploy_;
  // Empty until perform_initial_validation() populates it; a plain value (not
  // an optional) so pre-validation resolve_contract() calls -- e.g. a test
  // building a runtime without running root_invoke() -- see an empty set and
  // fall through to the snapshot cache instead of hitting UB.
  NewContractSet newly_created_contracts_;

  std::unique_ptr<TransactionStats> stats_ = nullptr;

  // only set at the end of the transaction
  std::optional<InvocationFrame> last_frame_;
  InvokeResult root_invoke_result_ =
      InvokeResult{.result_ = {}, .gas_consumed_ = 0};
  // perform_initial_validation() rejected the transaction (expired replay
  // uniquifier or malformed attachment set). try_commit_transaction() asserts
  // (debug only) that every proposal-mode ValidationFailure came from here --
  // no mid-body execution path may produce one.
  bool initial_validation_rejected_{false};
  bool finalized_{false};
  bool last_frame_finished_{false};
  bool transaction_committed_or_aborted_{false};
  bool two_phase_commit_failed_{false};

  StorageSnapshotCache &snapshot_cache_;

  // What GetBlockTimepoint reports. Per handler rather than read through
  // snapshot_cache_, so views sharing one snapshot can each run at their own.
  const TimePoint block_timepoint_;

  // Keys this transaction has loaded, rolled-back frames included. See
  // note_item_load().
  FlatKeySet<FrameItemKey> loaded_keys_;
  // A deployment's address or a contract's code hash, as the sets below hold
  // it: the bytes, and their hash computed once. Contracts choose both, so the
  // hash is keyed, as FrameItemKey's is.
  class ContractLoadKey {
  public:
    using Bytes = ContractAddress;
    static_assert(std::is_same_v<Bytes, SHA256Hash>);

    explicit ContractLoadKey(Bytes const &bytes)
      : bytes_(bytes), hash_(SipHash24Hasher{}(bytes))
    {}

    size_t hash() const noexcept { return hash_; }
    Bytes const &bytes() const noexcept { return bytes_; }

  private:
    Bytes bytes_;
    size_t hash_;
  };
  // Likewise the deployments and contract code it has loaded. See
  // pay_for_deployment_load().
  FlatKeySet<ContractLoadKey> loaded_deployments_;
  FlatKeySet<ContractLoadKey> loaded_contracts_;

  inline static bool debug_force_commit_abort_{false};

  // Record that this transaction is loading [key], and return what that load
  // costs: kDBRPCCost the first time, nothing after. Nodiscard because the
  // only correct thing to do with a load is bill it.
  //
  // A load is the transaction's first touch: the view is created by the frame
  // walk and populated once, and every later touch finds it. A frame that
  // rolls back drops its views, so a touch after that loads again -- but the
  // block's snapshot cache is not rolled back and serves it, so that is not a
  // second database read and must not be charged as one.
  [[nodiscard]] GasAmount note_item_load(FrameItemKey const &key);

  // Pay out of [gas_available] for loading a deployment or contract code, and
  // return what that cost, as note_item_load() prices an item. Code the
  // transaction attached is not loaded.
  //
  // A load that would leave nothing of [gas_available] is not paid for, and
  // must not be made: nullopt is returned, and the payer runs out of gas,
  // spending all of [gas_available]. A frame with too little gas for a load
  // therefore cannot leave it marked paid for its parent.
  [[nodiscard]] std::optional<GasAmount>
  pay_for_deployment_load(ContractAddress const &addr, GasAmount gas_available);
  [[nodiscard]] std::optional<GasAmount>
  pay_for_code_load(SHA256Hash const &hash, GasAmount gas_available);

  // True if the given replay uniquifier has already expired at the executing
  // block height -- i.e. the HogDb replay cache would reject it as a conflict.
  static bool replay_uniquifier_expired(Uniquifier const &uniquifier,
                                        BlockHeight executing_height);
  // Whether this handler's transaction has an already-expired replay uniquifier
  // (reads the executing height off the pinned tip). Returns false for the
  // test-harness constructor (no uniquifier). Used by
  // perform_initial_validation() to reject the transaction before the body
  // runs, and by try_commit_transaction()'s debug-only check that a
  // proposal-mode ValidationFailure is in fact a bad expiry height.
  bool replay_uniquifier_expired() const;

  // Validate that the transaction can be run safely.
  // Ensures, for example, that the contracts are valid, and that the replay
  // uniquifier has not already expired.
  // Returns the appropriate error on a deterministic validation failure;
  // a system error (e.g. an unreadable db tip) comes back through the
  // SystemStatus so the caller can surface it rather than drop it.
  std::pair<InvokeStatus<void>, GasAmount> perform_initial_validation();

  // check the validation data at the end of a transaction, if in validation
  // mode
  [[nodiscard]] bool check_final_validation_data() const;

  // The root invocation has been finalized and its (post-rewrite) result is a
  // success. Derived from root_invoke_result_ rather than cached: with the
  // result stored exactly once, in finalize_after_root_frame(), a parallel
  // bool could only ever agree with this or be stale.
  bool root_invoke_succeeded() const
  {
    return finalized_ && root_invoke_result_.is_root_success();
  }

  // Convert the HostFnStatus returned from the root invocation frame into an
  // InvokeStatus for the top level return.
  [[nodiscard]] static InvokeStatus<void> handle_root_host_fn_status(
      SystemStatus<SyscallStatus<InvocationFrameStatusCode>> status);

  // Body of finish_frame(). Not noexcept: it is the coroutine, and its frame
  // allocation is what finish_frame() catches on its behalf.
  [[nodiscard]] x23::Async<SystemStatus<std::pair<InvokeResult, bool>>>
  finish_frame_impl(InvokeStatus<void> result,
                    std::unique_ptr<InvocationFrameTrace> stashed_parent_trace);

  // What resolve_runtime() found, and the gas it paid to load it.
  struct ResolvedRuntime {
    // Null if nothing is deployed at the address, or if out_of_gas.
    std::unique_ptr<Runtime> runtime;
    GasAmount load_gas = 0;
    // The gas limit could not pay for a load, so load_gas is all of it.
    bool out_of_gas = false;
  };

  // Resolve the Runtime associated with the queried address.
  // Creates a new runtime if contract is deployed at
  // that address in the current context (i.e. if a contract is deployed there
  // in the snapshot, or by a prior action of the current transaction that was
  // not rolled back by a revert). Pays for what it loads out of [gas_limit].
  [[nodiscard]] x23::Async<SystemStatus<ResolvedRuntime>>
  resolve_runtime(ContractAddress const &addr, GasAmount gas_limit);

  // Commit the last call frame, if the last call frame succeeds.
  // Extracts relevant data structures, to prepare for committing the
  // transaction.
  void commit_last_call_frame_success(InvocationFrame &&frame);

  // Shared failure epilogue for the two-phase-commit push/commit sites in
  // try_commit_transaction() and commit_body_discarded(): records the 2pc
  // failure, optionally reports the conflict diagnostic (only push sites that
  // detected a conflict do), aborts the HogDb transaction, and returns
  // failure_result -- unless the abort itself fails, whose error outranks it.
  x23::Async<ExecResult> abort_after_commit_failure(ExecResult failure_result,
                                                    bool report_diagnostic);

  // On a failed 2pc push: trace-logs db_proxy_'s last_push_conflict() and
  // fire-and-forgets a best-effort TxFailureDiagnostic (first conflict +
  // executing block height) to the event server, which relays it to the
  // indexers so clients can learn why the tx was excluded.
  // A no-op when hog_db captured no diagnostics (kDbDiagnosticNone, e.g.
  // validation/viewing blocks) -- hog_db selects the level from the block's
  // execution mode, so there is no seam to configure here. Called right
  // after each 2pc push failure site sets two_phase_commit_failed_. Never
  // fails and never suspends: the attempt height is a plain read off the
  // pinned tip, and the send runs in its own detached coroutine.
  void report_db_conflict_diagnostic() const;

  // Proposal mode only: fire-and-forgets `rejection` as this transaction's
  // TxFailureDiagnostic. In validation nobody is waiting on the hash.
  void
  report_contract_rejection(ContractRejectDiagnostic const &rejection) const;

  // Sends `cause` for this transaction at the executing block height. Never
  // fails and never suspends.
  void report_tx_failure(TxFailureCause cause) const;

  BlockExecutionMode get_block_execution_mode() const
  {
    if (std::holds_alternative<ProposalModeData>(execution_mode_data_)) {
      return BlockExecutionMode::kBlockExecutionModeProposal;
    }
    if (std::holds_alternative<ValidationModeData>(execution_mode_data_)) {
      return BlockExecutionMode::kBlockExecutionModeValidation;
    }
    assert(std::holds_alternative<ViewingModeData>(execution_mode_data_));
    return BlockExecutionMode::kBlockExecutionModeViewing;
  }
};

} // namespace hogd
