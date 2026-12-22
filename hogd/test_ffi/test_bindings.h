#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// Version constants for test_ffi library
// These are checked against release tags in CI
#define TEST_FFI_VERSION_MAJOR 0
#define TEST_FFI_VERSION_MINOR 46
#define TEST_FFI_VERSION_PATCH 3

// THREADING CONTRACT
// ==================
// The DB itself is thread-safe from a memory-safety standpoint: you may open
// multiple handles against one `db` (create_db) -- syscall handlers, runtime
// contexts -- and drive them from different threads without data races or
// undefined behavior (the DB is clean under ThreadSanitizer).
//
// DB lifecycle operations are mutually exclusive with open handlers, and with
// each other. advance_new_block() and free_db() are rejected
// (kTestFFIErrorCodeUnrecoverableError) while any syscall handler derived from
// that DB is open, for the handler's whole lifetime: from the moment
// open_syscall_handler() / open_mocked_syscall_handler() registers its borrow,
// which it does before deserializing its argument (so a concurrent advance
// cannot replace state a half-built handler is borrowing), through
// close_syscall_handler(). For advance_new_block() the exclusion runs both
// ways: while an advance is in flight, opening a handler on that DB is itself
// rejected with kTestFFIErrorCodeUnrecoverableError, so a caller racing those
// two from different threads sees one of them fail rather than a handler bound
// to a snapshot the advance is replacing. A rejected open borrows nothing and
// returns a null handler; retry it once the advance returns.
//
// get_snapshot_storage_item() and the setup_* mutators (setup_create_contract,
// setup_deploy_contract, setup_grant_contract_storage_tokens) take that same
// exclusion for the length of their DB access: the read queries the snapshot
// an advance replaces, and the writes go to the store the advance's commit
// syncs, which that store forbids overlapping. Whichever of the two arrives
// second is rejected with kTestFFIErrorCodeUnrecoverableError, and either is
// fine to retry; a rejected mutator has written nothing.
//
// free_db() is weaker, and no in-library guard can make it otherwise: it
// destroys the `db` handle itself, so a call that has been entered but has not
// yet registered its borrow (the first few instructions of any entry point)
// has no object left to be rejected against. Every other call on that
// handle must have returned before free_db() is called, and none may start
// after it; the rejection above catches a call that has registered, and is not
// a substitute for sequencing the free yourself.
//
// If a close fails to abort its transaction, the DB is poisoned:
// advance_new_block is refused thereafter and the DB can only be freed. Beyond
// that guarding the harness does not order your operations: running
// transactions or the setup_* mutators concurrently against the same DB is
// memory-safe but leaves the *result* unspecified. Sequence them yourself if
// you need a deterministic outcome.
//
// A single runtime context or syscall handler is stateful and is itself NOT
// internally synchronized -- drive each individual handle from one thread at a
// time. In particular, the mock-contract registry behind a runtime context is a
// plain map with no lock, so calling register_new_contract() on one thread
// while another thread resolves a mocked invocation through the *same* context
// is a usage error, not a library bug.

enum TestFFIErrorCode {
  kTestFFIErrorCodeNone = 0,
  // Nullptr passed as an argument
  kTestFFIErrorCodeInvalidPointer = 1,
  // Cannot deploy a contract that has not yet been created.
  kTestFFIErrorCodeDeployNonexistentContract = 2,
  // Cannot create a mock contract for a function pointer that has not yet been
  // registered with a mock ID.
  kTestFFIErrorCodeCreateNonexistentMockContract = 3,
  // Supplied data structs failed to deserialize into expected format
  kTestFFIErrorCodeDeserializeError = 4,
  // Unrecoverable error of unknown type
  kTestFFIErrorCodeUnrecoverableError = 5,
  // Contract failed runtime verification (e.g., an RV32 artifact that cannot
  // be translated)
  kTestFFIErrorCodeContractVerificationFailed = 6,
  // An argument violated a documented precondition (e.g. a negative
  // storage-token grant)
  kTestFFIErrorCodeInvalidArgument = 7,
};

enum TestFFILogLevel {
  kTestFFILogLevelCritical = 0,
  kTestFFILogLevelError = 1,
  kTestFFILogLevelWarn = 2,
  kTestFFILogLevelInfo = 3,
  kTestFFILogLevelDebug = 4,
  kTestFFILogLevelTrace = 5,
};

// A buffer of data that can be passed across the FFI boundary.
// Must be freed with free_ffi_data_buffer()
struct FFIDataBuffer {
  uint8_t *data;
  uint64_t len;
};

enum TestFFIErrorCode free_ffi_data_buffer(struct FFIDataBuffer buffer);

// Translation of InvokeStatus<void> into an FFI-safe type.
// This is the type returned by an invocation to a mocked contract.
struct ForeignInvokeResult {
  int32_t panic; // if panic is InvokeErrorCode::None, this is translated
                 // to an InvokeStatus<void>{}
};

// FFI-safe type corresponding to the result of an invocation.
// InvocationFrameOutput, gas consumed, trace(optional), and events and
// outbound messages emitted
struct ForeignTracedInvokeResult {
  // Serialization of InvocationFrameOutpput
  struct FFIDataBuffer serialized_output;

  uint64_t gas_consumed;

  struct FFIDataBuffer serialized_trace;

  // Serialized events emitted during this frame (Vec<TxEmittedEvent>)
  struct FFIDataBuffer serialized_events;

  // Serialized outbound messages this frame inserted with OutboundQueueInsert
  // (Vec<OutboundMessage>). Kept and dropped exactly as the events are.
  struct FFIDataBuffer serialized_outbound_messages;

  // Errors that arise from the FFI bindings, and NOT from the regular operation
  // of hog_exec.
  enum TestFFIErrorCode ffi_error_code;
};

// Type of the function pointer used within a mock contract.
// Report failure by returning a panic code; see ForeignInvokeResult.
// NOLINTNEXTLINE(modernize-use-using)
typedef struct ForeignInvokeResult (*ForeignEntryPoint)(void *foreign_context,
                                                        uint64_t method_number);

// Translation of HostFnStatus<SyscallErrorCode> into an FFI-safe type.
// TODO(geoff): This is identical to TrampolineResult in runtime_trampoline.
// This could be replaced by the same type as there, although that could
// somewhat complicate the build system/bindgen usage.
struct ForeignHostFnResult {
  int32_t result_code;
  int32_t panic; // HostFnErrorCode
};

// Translation of try_commit_transaction result into an FFI-safe type.
struct ForeignTryCommitResult {
  // ExecResult: the commit decision. A post-commit failure to publish the
  // transaction's events surfaces as ffi_error_code instead; the write is
  // durable and the handler must still be closed.
  int32_t result_code;

  // XDR-serialized DbConflictResult two-phase-commit conflict diagnostic.
  // Always populated with the whole union (the kDbDiagnosticNone arm when there
  // was no conflict) so the caller always deserializes a well-formed,
  // self-describing value. Null when ffi_error_code is set, or if
  // serialization itself failed. Must be freed with free_ffi_data_buffer().
  struct FFIDataBuffer serialized_conflict;

  // Errors that arise from the FFI bindings, and NOT from the regular operation
  // of hog_exec.
  enum TestFFIErrorCode ffi_error_code;
};

struct CreateDBResult {
  void *db;
  enum TestFFIErrorCode ffi_error_code;
};

// Debug-only rv32 stack diagnostic. An executor built with
// HOGD_RV32_STACK_USAGE (the default for test_ffi Debug builds) records one of
// these per rv32 invocation; any other build records nothing.
struct FFIRv32StackUsage {
  uint8_t contract_address[32];
  uint64_t method_id;
  // First value the guest wrote to sp (x2): the stack top its _start
  // established. 0xFFFFFFFF if the guest never wrote sp.
  uint32_t sp_initial;
  // Lowest value the guest wrote to sp: the deepest point its stack reached,
  // so sp_initial - sp_min is the invocation's stack usage. 0xFFFFFFFF if the
  // guest never wrote sp.
  uint32_t sp_min;
};

struct GetRv32StackUsageResult {
  // Array of struct FFIRv32StackUsage; len is in bytes, so the count is
  // len / sizeof(struct FFIRv32StackUsage). Empty (null data, zero len) when
  // the handler has run no rv32 invocation or the executor was built without
  // the diagnostic. Must be freed with free_ffi_data_buffer().
  struct FFIDataBuffer records;
  enum TestFFIErrorCode ffi_error_code;
};

struct GetCostModelResult {
  struct FFIDataBuffer data;
  enum TestFFIErrorCode ffi_error_code;
};

struct GetNetworkConfigResult {
  struct FFIDataBuffer data;
  enum TestFFIErrorCode ffi_error_code;
};

struct FFISerializedAddressAndKey {
  const uint8_t *data;
  uint32_t len;
};

struct GetSnapshotStorageItemResult {
  // Serialized WireStorageItem. Empty if the key does not exist.
  struct FFIDataBuffer data;
  enum TestFFIErrorCode ffi_error_code;
};

// serialized_genesis_root_contract is an XDR-serialized Contract of any
// deployable type, installed (without artifact verification) as the genesis
// root deployment; it must be non-null and deserialize. Consumers execute
// contract bodies through the mock trampoline, so the contract's code never
// runs -- callers that never invoke real genesis code can pass a mock
// contract.
//
// serialized_cost_model and serialized_network_config are optional: pass null
// for either and genesis takes this build's stock values. Supply one to run
// the chain under different parameters -- serialized_network_config is an
// XDR-serialized NetworkConfig, and it changes the genesis config hash, so a
// caller cannot mix a config in here with a hash computed elsewhere.
struct CreateDBResult create_db(const uint8_t *serialized_cost_model,
                                uint32_t serialized_cost_model_len,
                                const uint8_t *serialized_network_hash,
                                const uint8_t *serialized_genesis_root_contract,
                                uint32_t serialized_genesis_root_contract_len,
                                const uint8_t *serialized_network_config,
                                uint32_t serialized_network_config_len);
enum TestFFIErrorCode free_db(void *ptr);

struct GetCostModelResult get_cost_model(void *db);
// The execution parameters the chain is running under, read off the committed
// tip. Serialized NetworkConfig; free with free_ffi_data_buffer().
struct GetNetworkConfigResult get_network_config(void *db);
struct GetSnapshotStorageItemResult
get_snapshot_storage_item(void *db, struct FFISerializedAddressAndKey addrkey);

// Opens the next block. `block_timepoint` is that block's timepoint in Unix
// nanoseconds, as a real chain's header carries; NULL takes the current wall
// clock. Pass a value to pin it, which is how a test drives contract logic
// keyed on time.
//
// A block may not be older than the one it follows. A timepoint earlier than
// the open block's is rejected with kTestFFIErrorCodeInvalidArgument and
// advances nothing, so the DB is left exactly as it was and the caller can
// retry. Equal is allowed.
enum TestFFIErrorCode advance_new_block(void *db,
                                        const uint64_t *block_timepoint);

struct OpenRuntimeContextResult {
  void *context;
  enum TestFFIErrorCode ffi_error_code;
};

struct OpenRuntimeContextResult open_runtime_context();
enum TestFFIErrorCode close_runtime_context(void *context);

struct FFISerializedSignedTransaction {
  uint8_t *data;
  uint32_t len;
};

// Returns 0 for success, nonzero for some error code
// These errors should not be handled by a contract,
// but are SDK or usage errors (i.e. invalid context pointer)
//
// Note that this does NOT cause the contract to be "created" within the
// database. That still requires some syscall (or setup) that creates a
// Contract(ContractType::kMockTest, id) within the database.  If that creation
// is performed without calling this method, instantiating the contract will
// fail.
enum TestFFIErrorCode register_new_contract(void *context,
                                            int32_t mock_contract_id,
                                            ForeignEntryPoint entry_point,
                                            void *foreign_context);

// Methods to assist in setup for a test.
// Note that methods for implementing view isolation of one block from a
// sibling block are not implemented; thus, these setup methods just write to
// whatever state is in the database.
// TODO(geoff): Update these methods, and the appropriate parts of the test sdk,
// when that code is merged into the db.
//
// setup_create_contract creates a contract that is _visible_ in the current
// block.
enum TestFFIErrorCode setup_create_contract(void *context, void *db,
                                            uint8_t const *contract_bytes,
                                            uint32_t contract_len);

// setup_deploy_contract deploys a previously-created contract at an address so
// it is _visible_ in the current block.
// contract_hash must be a pointer to a 32-byte SHA256Hash.
// contract_size is the size of the contract in bytes.
// Native precompiles cannot be deployed this way
// (kTestFFIErrorCodeInvalidArgument): they are installed at genesis, matching
// the production deploy_contract() ban.
enum TestFFIErrorCode setup_deploy_contract(void *db,
                                            const uint8_t *deployment_addr,
                                            const uint8_t *contract_hash,
                                            uint32_t contract_size);

// tokens must be nonnegative: native-token balances are an always-nonnegative
// invariant, so a negative grant is rejected with
// kTestFFIErrorCodeInvalidArgument rather than persisting an invalid balance.
enum TestFFIErrorCode
setup_grant_contract_storage_tokens(void *db, const uint8_t *contract_addr,
                                    int64_t tokens);

struct OpenSyscallHandlerResult {
  void *syscall_handler;
  enum TestFFIErrorCode ffi_error_code;
};
// db must have been returned by create_db()
// rc must have been returned by open_runtime_context()
struct OpenSyscallHandlerResult
open_syscall_handler(void *db, void *rc,
                     struct FFISerializedSignedTransaction signed_tx);

struct FFISerializedAuthClaimData {
  const uint8_t *data;
  uint32_t len;
};

struct FFISerializedInvocation {
  const uint8_t *data;
  uint32_t len;
};

struct OpenSyscallHandlerResult open_mocked_syscall_handler(
    void *db, void *rc, struct FFISerializedAuthClaimData auth_claim_data,
    const uint8_t source_tx_hash[32], uint8_t enable_tracing);

struct OpenMockInvocationFrameResult {
  // SyscallErrorCode: why production refused the frame, none if it opened.
  // Never set together with ffi_error_code.
  int32_t syscall_error_code;
  // FFI-level error code
  enum TestFFIErrorCode ffi_error_code;
};

// Frames are admitted on production's terms, so three rules bind the caller:
// invoke_flags may contain only defined, implemented bits (TryInvoke |
// ReadOnly); an address that already has a frame on the stack cannot be invoked
// again -- nested frames need distinct invoked_addresses; and
// max_cross_invoke_depth caps how many frames a transaction may hold open.
// Breaking one is a refusal, not misuse: syscall_error_code names the rule, no
// frame opens, and no finish_mock_invocation_frame() is owed.
struct OpenMockInvocationFrameResult
open_mock_invocation_frame(void *syscall_handler,
                           struct FFISerializedInvocation invocation,
                           uint32_t invoke_flags);

struct ForeignTracedInvokeResult
finish_mock_invocation_frame(void *syscall_handler, int32_t invoke_error_code);

// These need to be called before and after invoking system calls in a mock
// invocation frame.
enum TestFFIErrorCode push_context(void *syscall_handler);
enum TestFFIErrorCode pop_context();

enum TestFFIErrorCode close_syscall_handler(void *syscall_handler);

// Only a stateless syscall (hog_exec_syscalls.yaml) can be made with no context
// pushed; nothing is charged for it. Any other is Unrecoverable.
struct ForeignHostFnResult mock_syscall_entrypoint(int32_t syscall,
                                                   uint64_t arg1, uint64_t arg2,
                                                   uint64_t arg3, uint64_t arg4,
                                                   uint64_t arg5, uint64_t arg6,
                                                   uint64_t arg7);

struct ForeignTracedInvokeResult root_invoke(void *syscall_handler,
                                             uint8_t enable_tracing);
struct ForeignTryCommitResult try_commit_transaction(void *syscall_handler);

// The rv32 stack records `syscall_handler` has accumulated so far, in the
// order the invocations finished (a callee before its caller). root_invoke()
// and mock frames that invoked rv32 contracts both contribute. Readable until
// close_syscall_handler().
struct GetRv32StackUsageResult get_rv32_stack_usage(void *syscall_handler);
enum TestFFIErrorCode abort_transaction(void *syscall_handler);

void enable_syscall_logging(int32_t level);

struct FFISourceAuthData {
  const uint8_t *data;
  uint32_t len;
};

// Result of authorization verification
struct VerifyAuthResult {
  // 0 if authorization is valid, otherwise AuthVerifyErrorCode as i32
  int32_t auth_error_code;
  // FFI-level error code
  enum TestFFIErrorCode ffi_error_code;
};

// Verify authorization on a SignedTransaction
//
// signed_tx: serialized SignedTransaction
// source_auth_data: serialized AddressAuthData for the source address, or
// {nullptr, 0} when the address has no registered auth data
// serialized_network_hash: 32-byte network hash the signatures were produced
// against; it is part of every signature preimage. Must not be null.
struct VerifyAuthResult
verify_signed_transaction_auth(struct FFISerializedSignedTransaction signed_tx,
                               struct FFISourceAuthData source_auth_data,
                               const uint8_t *serialized_network_hash);

// Note that AuthErrorCode is distinct from AuthVerifyErrorCode.
// AuthErrorCode includes additional checks, such as missing auth data and block
// height ranges.
struct VerifyAuthResultFromDBResult {
  int32_t auth_error_code; // AuthErrorCode
  enum TestFFIErrorCode ffi_error_code;
};

// Verify authorization on a SignedTransaction using auth data from database
//
// db: database context to read auth data from
// signed_tx: serialized SignedTransaction
struct VerifyAuthResultFromDBResult verify_signed_transaction_auth_from_db(
    void *db, struct FFISerializedSignedTransaction signed_tx);

// Result of contract verification.
struct VerifyContractResult {
  // 1 if contract is valid, 0 if invalid
  uint8_t success;
  // FFI-level error code
  enum TestFFIErrorCode ffi_error_code;
};

// Verify a serialized Contract against the current runtime context.
// context: returned by open_runtime_context().
// contract_bytes/contract_len: XDR-serialized Contract (same format as
//                              setup_create_contract).
struct VerifyContractResult do_verify_contract(void *context,
                                               const uint8_t *contract_bytes,
                                               uint32_t contract_len);

#ifdef __cplusplus
}
#endif
