#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "built_contracts/contract_loader.h"
#include "built_contracts/fibonacci.h"
#include "built_contracts/fibonacci_call.h"
#include "contract.hh"
#include "db_conflict.hh"
#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/container/flat_key_set.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/components/serialize_calldata.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/item/contract_load_key.h"
#include "hogd/hog_exec/runtime/item/deployed_contract.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/prepared_contract.h"
#include "hogd/hog_exec/runtime/rv32/artifact.h"
#include "hogd/hog_exec/runtime/rv32/program.h"
#include "hogd/hog_exec/runtime/rv32/rv32_contract.h"
#include "hogd/hog_exec/runtime/rv32/test_artifact_builder.h"
#include "hogd/hog_exec/runtime/rv32/test_program_builder.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

// End-to-end tests for the threaded RV32 runtime: load a real compiled contract
// artifact (.rv32a) as a kRv32 contract, resolve + translate it through
// Rv32Context, and invoke it through Rv32Runtime. Mirrors the fibonacci
// tests (fibonacci_test.cc), but drives the runtime directly.
// NOLINTNEXTLINE(misc-use-internal-linkage)
class Rv32FibonacciTest : public ::testing::Test,
                          public NativeContractTestFramework {
protected:
  Rv32Context runtime_context_;

  using fib_client_t = ContractTraitClient<fibonacci::Fibonacci>;

  // Generous: enough to compute a small fibonacci and still fail fast (rather
  // than spin) if calldata parsing is wrong.
  constexpr static GasAmount kSufficientGas = 10'000'000;

  // Deploys a compiled .rv32a artifact as a kRv32 contract at the given
  // address seed, and returns its address.
  ContractAddress deploy_rv32(std::string_view artifact, uint64_t addr_seed)
  {
    auto contract = std::make_shared<Contract>(ContractType::kRv32);
    contract->rv32_contract() = load_contract_blob(artifact);
    auto addr = make_contract_address(addr_seed);
    write_contract(contract);
    write_deployment(addr, contract);
    setup_grant_storage_token(addr, 1'000'000'000);
    return addr;
  }

  // What other transactions can leave in the block's cache for a deployed
  // contract: its deployment (GetContractHash), its code (loaded for another
  // address), or both, linked (an invoke). A cache state is any combination.
  constexpr static unsigned kDeploymentCached = 1;
  constexpr static unsigned kCodeCached = 2;
  constexpr static unsigned kInvoked = 4;
  constexpr static unsigned kCacheStates = 8;

  // A new cache for the current block in [state], for the contract at [addr]
  // whose code hashes to [code].
  std::unique_ptr<StorageSnapshotCache>
  cache_in_state(ContractAddress const &addr, SHA256Hash const &code,
                 unsigned state)
  {
    auto cache =
        std::make_unique<StorageSnapshotCache>(get_block_number(),
                                               get_block_execution_context(),
                                               get_db_proxy());
    if ((state & kDeploymentCached) != 0) {
      EXPECT_TRUE(cache->try_get_deployed_contract_hash(addr)().has_value());
    }
    if ((state & kCodeCached) != 0) {
      EXPECT_TRUE(cache->try_get_contract_entry(code)().has_value());
    }
    if ((state & kInvoked) != 0) {
      FlatKeySet<ContractLoadKey> other_transaction;
      EXPECT_TRUE(
          cache
              ->try_get_deployed_contract(addr, {.loaded = other_transaction,
                                                 .new_loads = 2})()
              .has_value());
    }
    return cache;
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access)

// Smoke: the RV32 fibonacci contract loads, dispatches, runs, and returns
// success through Rv32Context/Rv32Runtime.
TEST_F(Rv32FibonacciTest, FibonacciCalls)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  fib_client_t client(contract_addr);

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation = client.make_invocation<u8"fibonacci">(
                                kSufficientGas, 5U),
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
}

// The deployment back-pointer exposes the eagerly-built rv32 translation,
// so the engine reaches a ready-to-instantiate image with no extra lookup.
TEST_F(Rv32FibonacciTest, DeploymentBackPointerCarriesEagerTranslation)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);

  auto cache = get_storage_snapshot_cache();
  FlatKeySet<ContractLoadKey> loaded;
  auto lookup =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 2})();
  ASSERT_TRUE(lookup.has_value());
  const DeployedContract *deployed = lookup->deployed;
  ASSERT_NE(deployed, nullptr);
  ASSERT_NE(deployed->entry, nullptr);
  EXPECT_EQ(deployed->hash.contract_type, ContractType::kRv32);
  EXPECT_TRUE(deployed->entry->prepared.rv32.has_value());
  // Back-pointer aliases the contract-cache entry the hash lookup returns.
  auto by_hash = cache->try_get_contract_entry(deployed->hash.hash)();
  ASSERT_TRUE(by_hash.has_value());
  EXPECT_EQ(deployed->entry, by_hash.value());
}

// The hash lookup reads the deployment's cache entry without its code; the full
// lookup then fills the code in on that same entry.
TEST_F(Rv32FibonacciTest, FullLookupFillsInTheHashLookupsEntry)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);

  auto cache = get_storage_snapshot_cache();
  auto hash = cache->try_get_deployed_contract_hash(contract_addr)();
  ASSERT_TRUE(hash.has_value());
  ASSERT_NE(hash.value(), nullptr);
  FlatKeySet<ContractLoadKey> loaded;
  auto lookup =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 2})();
  ASSERT_TRUE(lookup.has_value());
  const DeployedContract *deployed = lookup->deployed;
  ASSERT_NE(deployed, nullptr);
  EXPECT_EQ(&deployed->hash, hash.value());
  ASSERT_NE(deployed->entry, nullptr);
  EXPECT_TRUE(deployed->entry->prepared.rv32.has_value());
}

// The lookup adds the loads it makes to the transaction's and is charged for
// them, whatever the cache holds.
TEST_F(Rv32FibonacciTest, LookupRecordsItsLoads)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto cache = get_storage_snapshot_cache();

  FlatKeySet<ContractLoadKey> cold;
  auto first =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = cold, .new_loads = 2})();
  ASSERT_TRUE(first.has_value());
  ASSERT_NE(first->deployed, nullptr);
  EXPECT_NE(first->deployed->entry, nullptr);
  EXPECT_EQ(first->db_rpcs, 2U);
  const SHA256Hash code = first->deployed->hash.hash;
  EXPECT_EQ(cold.size(), 2U);
  EXPECT_TRUE(cold.contains(ContractLoadKey::deployment(contract_addr)));
  EXPECT_TRUE(cold.contains(ContractLoadKey::code(code)));

  FlatKeySet<ContractLoadKey> warm;
  auto second =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = warm, .new_loads = 2})();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->deployed, first->deployed);
  EXPECT_EQ(second->db_rpcs, 2U);
  EXPECT_EQ(warm.size(), 2U);
  EXPECT_TRUE(warm.contains(ContractLoadKey::deployment(contract_addr)));
  EXPECT_TRUE(warm.contains(ContractLoadKey::code(code)));
}

// With one new load, the code is looked up only once the deployment has been.
TEST_F(Rv32FibonacciTest, OneNewLoadLeavesTheCode)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto cache = get_storage_snapshot_cache();

  FlatKeySet<ContractLoadKey> loaded;
  auto first =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 1})();
  ASSERT_TRUE(first.has_value());
  ASSERT_NE(first->deployed, nullptr);
  EXPECT_EQ(first->deployed->entry, nullptr);
  EXPECT_EQ(first->db_rpcs, 1U);
  EXPECT_EQ(loaded.size(), 1U);
  EXPECT_TRUE(loaded.contains(ContractLoadKey::deployment(contract_addr)));

  auto second =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 1})();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->deployed, first->deployed);
  EXPECT_NE(second->deployed->entry, nullptr);
  EXPECT_EQ(second->db_rpcs, 1U);
  EXPECT_EQ(loaded.size(), 2U);
  EXPECT_TRUE(
      loaded.contains(ContractLoadKey::code(second->deployed->hash.hash)));
}

// Code the transaction already loaded, say for another deployment of it,
// takes no new load.
TEST_F(Rv32FibonacciTest, LoadedCodeTakesNoNewLoad)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto cache = get_storage_snapshot_cache();
  auto hash = cache->try_get_deployed_contract_hash(contract_addr)();
  ASSERT_TRUE(hash.has_value());
  ASSERT_NE(hash.value(), nullptr);

  FlatKeySet<ContractLoadKey> loaded;
  loaded.insert(ContractLoadKey::code(hash.value()->hash));
  auto lookup =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 1})();
  ASSERT_TRUE(lookup.has_value());
  ASSERT_NE(lookup->deployed, nullptr);
  EXPECT_NE(lookup->deployed->entry, nullptr);
  EXPECT_EQ(lookup->db_rpcs, 1U);
  EXPECT_EQ(loaded.size(), 2U);
}

// With no new load left, nothing is looked up.
TEST_F(Rv32FibonacciTest, NoNewLoadLooksUpNothing)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto cache = get_storage_snapshot_cache();

  FlatKeySet<ContractLoadKey> loaded;
  auto lookup =
      cache->try_get_deployed_contract(contract_addr,
                                       {.loaded = loaded, .new_loads = 0})();
  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->deployed, nullptr);
  EXPECT_EQ(lookup->db_rpcs, 0U);
  EXPECT_TRUE(loaded.empty());
}

// What a lookup loads, and so what its transaction is charged, is the same
// whatever other transactions left in the block's cache: the deployment, then
// its code, as far as the new loads go.
TEST_F(Rv32FibonacciTest, LookupChargeIgnoresCacheState)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto hash = get_storage_snapshot_cache()->try_get_deployed_contract_hash(
      contract_addr)();
  ASSERT_TRUE(hash.has_value());
  ASSERT_NE(hash.value(), nullptr);
  const SHA256Hash code = hash.value()->hash;

  for (unsigned state = 0; state < kCacheStates; ++state) {
    for (size_t new_loads : {0U, 1U, 2U, 3U}) {
      SCOPED_TRACE(testing::Message() << "cache state " << state << ", "
                                      << new_loads << " new loads");
      auto cache = cache_in_state(contract_addr, code, state);
      FlatKeySet<ContractLoadKey> loaded;
      auto lookup = cache->try_get_deployed_contract(
          contract_addr, {.loaded = loaded, .new_loads = new_loads})();
      ASSERT_TRUE(lookup.has_value());
      const size_t taken = std::min<size_t>(new_loads, 2);
      EXPECT_EQ(lookup->db_rpcs, taken);
      EXPECT_EQ(loaded.size(), taken);
      EXPECT_EQ(loaded.contains(ContractLoadKey::deployment(contract_addr)),
                taken >= 1);
      EXPECT_EQ(loaded.contains(ContractLoadKey::code(code)), taken == 2);
      EXPECT_EQ(lookup->deployed != nullptr, taken >= 1);
    }
  }
}

// Loads the transaction has already made cost it nothing, even on a cache
// that holds none of them.
TEST_F(Rv32FibonacciTest, LoadedKeysAreFreeInAnyCacheState)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto hash = get_storage_snapshot_cache()->try_get_deployed_contract_hash(
      contract_addr)();
  ASSERT_TRUE(hash.has_value());
  ASSERT_NE(hash.value(), nullptr);
  const SHA256Hash code = hash.value()->hash;

  for (unsigned state = 0; state < kCacheStates; ++state) {
    SCOPED_TRACE(testing::Message() << "cache state " << state);
    auto cache = cache_in_state(contract_addr, code, state);
    FlatKeySet<ContractLoadKey> loaded;
    loaded.insert(ContractLoadKey::deployment(contract_addr));
    loaded.insert(ContractLoadKey::code(code));
    auto lookup =
        cache->try_get_deployed_contract(contract_addr,
                                         {.loaded = loaded, .new_loads = 0})();
    ASSERT_TRUE(lookup.has_value());
    ASSERT_NE(lookup->deployed, nullptr);
    EXPECT_NE(lookup->deployed->entry, nullptr);
    EXPECT_EQ(lookup->db_rpcs, 0U);
    EXPECT_EQ(loaded.size(), 2U);
  }
}

// An address with nothing deployed is charged for its deployment load alone,
// whether or not the cache already knows it is empty.
TEST_F(Rv32FibonacciTest, EmptyAddressLookupChargeIgnoresCacheState)
{
  const ContractAddress addr = make_contract_address(0);

  for (bool known_empty : {false, true}) {
    for (size_t new_loads : {0U, 1U, 2U}) {
      SCOPED_TRACE(testing::Message() << "known empty " << known_empty << ", "
                                      << new_loads << " new loads");
      StorageSnapshotCache cache(get_block_number(),
                                 get_block_execution_context(), get_db_proxy());
      if (known_empty) {
        ASSERT_TRUE(cache.try_get_deployed_contract_hash(addr)().has_value());
      }
      FlatKeySet<ContractLoadKey> loaded;
      auto lookup =
          cache.try_get_deployed_contract(addr, {.loaded = loaded,
                                                 .new_loads = new_loads})();
      ASSERT_TRUE(lookup.has_value());
      const size_t taken = std::min<size_t>(new_loads, 1);
      EXPECT_EQ(lookup->deployed, nullptr);
      EXPECT_EQ(lookup->db_rpcs, taken);
      EXPECT_EQ(loaded.size(), taken);
      EXPECT_EQ(loaded.contains(ContractLoadKey::deployment(addr)), taken == 1);
    }
  }
}

// Verifies the actual returned value: fibonacci(10) == 55, decoded from the
// root frame's return buffer (CXS-serialized u32).
TEST_F(Rv32FibonacciTest, FibonacciReturnsCorrectValue)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  fib_client_t client(contract_addr);

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation = client.make_invocation<u8"fibonacci">(
                                kSufficientGas, 10U),
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());

  auto output = handler.get_most_recent_frame_output();
  auto decoded = Serializer<SerializationFormat::kCxs>::deserialize<uint32_t>(
      std::as_bytes(std::span(output.return_buffer())));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, 55U);

  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// slow_fibonacci is exponential recursion; with a small gas limit it traps
// out-of-gas, so the root invocation fails and the whole limit is consumed.
TEST_F(Rv32FibonacciTest, SlowFibonacciOutOfGas)
{
  auto contract_addr = deploy_rv32("fibonacci.rv32a", 0);
  fib_client_t client(contract_addr);

  constexpr GasAmount kGasLimit = 2000;
  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                client.make_invocation<u8"slow_fibonacci">(
                                    kGasLimit, 20U),
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);
  auto res = handler.root_invoke()();
  ASSERT_FALSE(res.is_root_success());
  ASSERT_EQ(res.gas_consumed_, kGasLimit);
}

// Cross-call where the inner fibonacci call is given too little gas. The caller
// uses the non-try client, so the inner out-of-gas propagates as a fault and
// the whole transaction fails.
TEST_F(Rv32FibonacciTest, CrossCallLowInnerGasReverts)
{
  auto fibonacci_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto caller_addr = deploy_rv32("fibonacci_call.rv32a", 1);
  ContractTraitClient<fibonacci_call::FibonacciCaller> caller(caller_addr);

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  caller.make_invocation<u8"initialize">(
                                      kDefaultMaxTxGas, fibonacci_addr),
                              .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
    advance_block();
  }

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  caller.make_invocation<u8"call_fibonacci">(
                                      kDefaultMaxTxGas, uint32_t{20},
                                      uint64_t{1000}),
                              .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    ASSERT_FALSE(handler.root_invoke()().is_root_success());
  }
}

// Cross-call where the caller *expects* the inner call to run out of gas and
// handles it (try client), so the outer transaction still succeeds.
TEST_F(Rv32FibonacciTest, CrossCallExpectOutOfGas)
{
  auto fibonacci_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto caller_addr = deploy_rv32("fibonacci_call.rv32a", 1);
  ContractTraitClient<fibonacci_call::FibonacciCaller> caller(caller_addr);

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  caller.make_invocation<u8"initialize">(
                                      kDefaultMaxTxGas, fibonacci_addr),
                              .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
    advance_block();
  }

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{.invocation = caller.make_invocation<
                                u8"call_fibonacci_expect_out_of_gas">(
                                kDefaultMaxTxGas, uint32_t{20}, uint64_t{1000}),
                            .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
    ASSERT_GE(res.gas_consumed_, 1000U);
  }
}

// Cross-call: an RV32 "caller" contract invokes a separate RV32 fibonacci
// contract. This re-enters Rv32Context::make_new_runtime for the inner call,
// exercising nested RV32 invocations through the syscall/ecall bridge.
TEST_F(Rv32FibonacciTest, CrossCallFibonacci)
{
  auto fibonacci_addr = deploy_rv32("fibonacci.rv32a", 0);
  auto caller_addr = deploy_rv32("fibonacci_call.rv32a", 1);

  ContractTraitClient<fibonacci_call::FibonacciCaller> caller(caller_addr);

  // initialize() stores the fibonacci contract address in the caller's state;
  // it writes state, so commit and advance to a new block before calling.
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  caller.make_invocation<u8"initialize">(
                                      kDefaultMaxTxGas, fibonacci_addr),
                              .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
    advance_block();
  }

  // call_fibonacci() cross-calls fibonacci(5) on the stored address.
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{.invocation =
                                caller.make_invocation<u8"call_fibonacci">(
                                    kDefaultMaxTxGas, uint32_t{5}, UINT64_MAX),
                            .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }
}

// Pins the consensus-visible outcome classification of the production
// Rv32Runtime (ThreadedMachine + live syscall_entry), mirroring the mapping
// coverage the kMockTest RuntimeContext already has.
// NOLINTNEXTLINE(misc-use-internal-linkage)
class Rv32ProductionMappingTest : public ::testing::Test,
                                  public NativeContractTestFramework {
protected:
  Rv32Context runtime_context_;

  constexpr static uint32_t kEcall = 0x00000073U;
  constexpr static uint32_t kEbreak = 0x00100073U;
  constexpr static uint32_t kCanonicalUnimp = 0xC0001073U;

  constexpr static int32_t kSha256SyscallNo = 0;
  constexpr static int32_t kReturnSyscallNo = 6;
  constexpr static int32_t kExitSyscallNo = 8;
  constexpr static int32_t kBytestringGetLenSyscallNo = 13;
  constexpr static int32_t kBytestringSetSyscallNo = 15;

  ContractAddress
  deploy_words(std::vector<uint32_t> const &words, uint64_t addr_seed,
               std::vector<uint8_t> initial_memory = std::vector<uint8_t>(256))
  {
    auto contract = std::make_shared<Contract>(ContractType::kRv32);
    contract->rv32_contract().data.append_range(
        rv32::test_artifact::build_artifact(words, initial_memory));
    auto addr = make_contract_address(addr_seed);
    write_contract(contract);
    write_deployment(addr, contract);
    setup_grant_storage_token(addr, 1'000'000'000);
    return addr;
  }

  // Sets a0..aN then ecalls, mirroring the register-native syscall ABI.
  static void append_syscall(std::vector<uint32_t> &program,
                             std::initializer_list<int32_t> arg_regs)
  {
    uint8_t reg = 10;
    for (const int32_t imm : arg_regs) {
      program.push_back(rv32::test_program::addi(reg, 0, imm));
      ++reg;
    }
    program.push_back(kEcall);
  }

  InvokeResult invoke_deployed(ContractAddress const &addr, GasAmount gas_limit)
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{.invocation =
                                Invocation{
                                    .invoked_address = addr,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = gas_limit,
                                    .calldata = Calldata{},
                                },
                            .uniquifier = make_new_uniquifier()}},
        runtime_context_);
    return handler.root_invoke()();
  }
};

TEST_F(Rv32ProductionMappingTest, GuestTrapsMapToDeterministic)
{
  constexpr GasAmount kGas = 10'000;
  uint64_t seed = 0;
  auto expect_deterministic = [&](std::vector<uint32_t> const &words) {
    auto addr = deploy_words(words, seed++);
    auto result = invoke_deployed(addr, kGas);
    ASSERT_FALSE(result.is_root_success());
    EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::Deterministic);
    EXPECT_LT(result.gas_consumed_, kGas);
  };

  expect_deterministic({kEbreak});
  expect_deterministic({kCanonicalUnimp});
  expect_deterministic({rv32::test_program::j_type(0, 4096)});
  expect_deterministic({rv32::test_program::store(0, 0, 1024, 2)});
  expect_deterministic({rv32::test_program::addi(1, 0, 1)});
}

TEST_F(Rv32ProductionMappingTest, ExitSyscallIsDeterministicFault)
{
  std::vector<uint32_t> program;
  append_syscall(program, {kExitSyscallNo});
  auto addr = deploy_words(program, 0);

  auto result = invoke_deployed(addr, 10'000);

  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::Deterministic);
  EXPECT_LT(result.gas_consumed_, 10'000U);
}

TEST_F(Rv32ProductionMappingTest, ZeroMemoryContractVerifiesAndExecutes)
{
  // memory_bytes == 0 artifacts are valid; a zero-memory contract can still
  // Return an empty buffer.
  std::vector<uint32_t> program;
  append_syscall(program, {kReturnSyscallNo, 0, 0, 0, 0, 0});
  const std::vector<uint8_t> artifact =
      rv32::test_artifact::build_artifact(program, std::span<const uint8_t>{});

  ContractBlob blob;
  blob.data.append_range(artifact);
  Contract verify_contract_xdr(ContractType::kRv32);
  verify_contract_xdr.rv32_contract() = blob;
  EXPECT_EQ(runtime_context_.verify_contract(verify_contract_xdr,
                                             NetworkConfigParams{}),
            InvokeErrorCode::None);

  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract() = std::move(blob);
  auto addr = make_contract_address(0);
  write_contract(contract);
  write_deployment(addr, contract);
  setup_grant_storage_token(addr, 1'000'000'000);

  auto result = invoke_deployed(addr, 10'000);
  ASSERT_TRUE(result.is_root_success());
}

TEST_F(Rv32ProductionMappingTest, EmptyReturnSyscallIsSuccess)
{
  std::vector<uint32_t> program;
  append_syscall(program, {kReturnSyscallNo, 0, 0, 0, 0, 0});
  auto addr = deploy_words(program, 0);

  auto result = invoke_deployed(addr, 10'000);

  ASSERT_TRUE(result.is_root_success());
}

TEST_F(Rv32ProductionMappingTest, HostSyscallOutOfGasConsumesWholeLimit)
{
  // GasCost::sha256_hash(64) far exceeds the limit, so the syscall host charge
  // exhausts the budget after the setup instructions execute. Out-of-gas is
  // consensus-distinguishable from other faults only by the gas signature:
  // the whole limit is consumed.
  std::vector<uint32_t> program;
  append_syscall(program, {kSha256SyscallNo, 0, 64, 128});
  auto addr = deploy_words(program, 0);

  constexpr GasAmount kGasLimit = 50;
  auto result = invoke_deployed(addr, kGasLimit);

  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, kGasLimit);
}

TEST_F(Rv32ProductionMappingTest, SyscallAfterBlockCancelMapsToAbandon)
{
  // A storage read against a canceled block returns Abandon from the
  // syscall; the production runtime must surface it as Abandon, not fold it
  // into a deterministic fault.
  //
  // A read, not a write: BytestringSet buffers its delta client-side and
  // touches no db at syscall time, so it succeeds even on a dead block --
  // the db round trip this test needs happens on the first-touch snapshot
  // load a BytestringGetLen performs. And the block is discarded, not
  // advanced: a committed block becomes the tip, whose snapshot reads still
  // serve; only an abandoned block refuses them with Abandon.
  std::vector<uint32_t> program;
  append_syscall(program, {kBytestringGetLenSyscallNo, /*key_ptr=*/0,
                           /*out_len_ptr=*/32});
  auto addr = deploy_words(program, 0);

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = addr,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = 1'000'000,
                                    .calldata = Calldata{},
                                },
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);

  auto storage_snapshot_cache = get_storage_snapshot_cache();
  discard_block();
  auto result = handler.root_invoke()();

  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::Abandon);
}

TEST_F(Rv32ProductionMappingTest,
       ValidationModeTryInvokeWithoutProposalBitsMapsToValidationFailure)
{
  // In validation mode, a successfully-returning TryInvoke child must consume
  // a nondeterministic proposal bit; with none supplied the frame finish fails
  // ValidationFailure, which the production runtime must surface unchanged.
  constexpr int32_t kInvokeSyscallNo = 5;
  std::vector<uint32_t> target_program;
  append_syscall(target_program, {kReturnSyscallNo, 0, 0, 0, 0, 0});
  auto target = deploy_words(target_program, 1);

  std::vector<uint8_t> initial_memory(256);
  for (size_t i = 0; i < target.size(); ++i) {
    initial_memory[i] = static_cast<uint8_t>(target[i]);
  }
  const CopyableInvokeInputs inputs{
      .entrypoint_id = 0,
      .gas_limit = 1000,
      .flags = std::to_underlying(InvokeFlag::TryInvoke),
  };
  std::memcpy(&initial_memory[32], &inputs, sizeof(inputs));

  std::vector<uint32_t> program;
  append_syscall(program, {kInvokeSyscallNo, /*address_ptr=*/0,
                           /*calldata_ptr=*/0, /*calldata_len=*/0,
                           /*tokens_ptr=*/0, /*tokens_len=*/0,
                           /*inputs_ptr=*/32, /*outputs_ptr=*/64});
  auto addr = deploy_words(program, 0, std::move(initial_memory));

  Transaction tx{
      .invocation =
          Invocation{
              .invoked_address = addr,
              .entrypoint = entrypoint_from_method_id(0),
              .gas_limit = 1'000'000,
              .calldata = Calldata{},
          },
      .uniquifier = make_new_uniquifier(),
  };
  discard_block(BlockExecutionMode::kBlockExecutionModeValidation);
  auto handler =
      make_new_system_call_handler_validation(tx, runtime_context_,
                                              NondeterministicProposalData{});

  auto result = handler.root_invoke()();
  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::ValidationFailure);
  EXPECT_EQ(handler.try_commit_transaction()(),
            ExecResult::ExecResultTxValidationFailure);
}

TEST_F(Rv32ProductionMappingTest, UnboundedLoopIsTerminatedByGasMeter)
{
  // A genuine infinite loop (self-jump), not a slow-but-bounded recursion:
  // only the meter can end it.
  auto addr = deploy_words({rv32::test_program::j_type(0, 0)}, 0);

  constexpr GasAmount kGasLimit = 10'000;
  auto result = invoke_deployed(addr, kGasLimit);

  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, kGasLimit);
}

TEST_F(Rv32ProductionMappingTest, SelfInvokeIsRejectedAsReentrance)
{
  // The guest fetches its own address, invokes it, and returns the syscall
  // result code: the invoke must be rejected pre-frame with
  // kSyscallErrorCodeReentrance and the guest keeps running.
  std::vector<uint8_t> initial_memory(256);
  const CopyableInvokeInputs inputs{
      .entrypoint_id = 0,
      .gas_limit = 1000,
      .flags = std::to_underlying(InvokeFlag::None),
  };
  std::memcpy(&initial_memory[64], &inputs, sizeof(inputs));

  constexpr int32_t kGetCurrentAddressSyscallNo = 19;
  constexpr int32_t kInvokeSyscallNo = 5;
  std::vector<uint32_t> program;
  append_syscall(program, {kGetCurrentAddressSyscallNo, /*out_ptr=*/0});
  append_syscall(program, {kInvokeSyscallNo, /*address_ptr=*/0,
                           /*calldata_ptr=*/0, /*calldata_len=*/0,
                           /*tokens_ptr=*/0, /*tokens_len=*/0,
                           /*inputs_ptr=*/64, /*outputs_ptr=*/96});
  program.push_back(rv32::test_program::store(0, 10, 128, 2));
  append_syscall(program, {kReturnSyscallNo, 128, 4, 0, 0, 0});
  auto addr = deploy_words(program, 0, std::move(initial_memory));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = addr,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = 100'000,
                                    .calldata = Calldata{},
                                },
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  const auto output = handler.get_most_recent_frame_output();
  ASSERT_EQ(output.return_buffer().size(), 4U);
  const std::vector<uint8_t> expected = {
      std::to_underlying(SyscallErrorCode::kSyscallErrorCodeReentrance), 0, 0,
      0};
  EXPECT_TRUE(std::ranges::equal(output.return_buffer(), expected));
}

TEST_F(Rv32ProductionMappingTest, FailedChildFramesDoNotPoisonLaterInvokes)
{
  // Two try-invokes of a child that faults deterministically, then a clean
  // Return from the caller. Both
  // child outputs report Fault and the transaction still succeeds.
  auto trap_addr = deploy_words({kEbreak}, 1);

  std::vector<uint8_t> initial_memory(256);
  for (size_t i = 0; i < trap_addr.size(); ++i) {
    initial_memory[i] = static_cast<uint8_t>(trap_addr[i]);
  }
  const CopyableInvokeInputs inputs{
      .entrypoint_id = 0,
      .gas_limit = 1000,
      .flags = std::to_underlying(InvokeFlag::TryInvoke),
  };
  std::memcpy(&initial_memory[64], &inputs, sizeof(inputs));

  constexpr int32_t kInvokeSyscallNo = 5;
  std::vector<uint32_t> program;
  append_syscall(program, {kInvokeSyscallNo, 0, 0, 0, 0, 0, /*inputs=*/64,
                           /*outputs=*/96});
  append_syscall(program, {kInvokeSyscallNo, 0, 0, 0, 0, 0, /*inputs=*/64,
                           /*outputs=*/108});
  append_syscall(program,
                 {kReturnSyscallNo, /*buffer=*/96, /*len=*/24, 0, 0, 0});
  auto addr = deploy_words(program, 0, std::move(initial_memory));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = addr,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = 100'000,
                                    .calldata = Calldata{},
                                },
                            .uniquifier = make_new_uniquifier()}},
      runtime_context_);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());

  const auto output = handler.get_most_recent_frame_output();
  ASSERT_EQ(output.return_buffer().size(), 24U);
  CopyableInvokeOutputs first;
  CopyableInvokeOutputs second;
  std::memcpy(&first, output.return_buffer().data(), sizeof(first));
  std::memcpy(&second, output.return_buffer().data() + 12, sizeof(second));
  EXPECT_EQ(first.frame_status, InvocationFrameStatusCode::Fault);
  EXPECT_EQ(second.frame_status, InvocationFrameStatusCode::Fault);
}

TEST_F(Rv32ProductionMappingTest,
       DeploymentRowWithoutContractRowIsUnrecoverable)
{
  // A deployment row whose contract row is missing is an inconsistent DB
  // state; resolution fails and must surface as Unrecoverable, not a
  // contract-attributable fault.
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract().data.append_range(
      rv32::test_artifact::build_artifact({kEbreak}, std::vector<uint8_t>{0}));
  auto addr = make_contract_address(0);
  write_deployment(addr, contract);

  auto result = invoke_deployed(addr, 10'000);
  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::Unrecoverable);
}

TEST_F(Rv32ProductionMappingTest, UntranslatableDeployedBlobFailsUnrecoverable)
{
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract().data.append_range(
      std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef});
  auto addr = make_contract_address(0);
  write_contract(contract);
  write_deployment(addr, contract);

  // Every stored contract passed attachment verification, so one that no
  // longer translates is a node fault: the lookup itself fails rather than
  // reading as a present deployment.
  FlatKeySet<ContractLoadKey> loaded;
  auto deployed = get_storage_snapshot_cache()->try_get_deployed_contract(
      addr, {.loaded = loaded, .new_loads = 2})();
  ASSERT_FALSE(deployed.has_value());
  EXPECT_EQ(deployed.error().code(), SystemErrorCode::Unrecoverable);

  auto result = invoke_deployed(addr, 10'000);
  ASSERT_FALSE(result.is_root_success());
  EXPECT_EQ(result.result_.error().code(), InvokeErrorCode::Unrecoverable);
}

// The hash lookup neither fetches nor translates the code, so it still finds a
// deployment whose code no longer translates.
TEST_F(Rv32ProductionMappingTest, HashLookupDoesNotTranslate)
{
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract().data.append_range(
      std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef});
  auto addr = make_contract_address(0);
  write_contract(contract);
  write_deployment(addr, contract);

  auto cache = get_storage_snapshot_cache();
  auto hash = cache->try_get_deployed_contract_hash(addr)();
  ASSERT_TRUE(hash.has_value());
  ASSERT_NE(hash.value(), nullptr);
  EXPECT_EQ(hash.value()->hash, sha256(*contract));

  FlatKeySet<ContractLoadKey> loaded;
  auto deployed = cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                          .new_loads = 2})();
  ASSERT_FALSE(deployed.has_value());
  EXPECT_EQ(deployed.error().code(), SystemErrorCode::Unrecoverable);
}

// Regression test for #4038: a missing-key BytestringGetLen must still pay the
// host cold-load charge, so distinct keys cost one extra kDBRPCCost each.
TEST_F(Rv32ProductionMappingTest,
       DistinctMissingBytestringReadsAreChargedHostGas)
{
  constexpr size_t kReadCount = 4;
  constexpr uint32_t kKeyBytes = StorageKeyContractData{}.size();
  constexpr uint32_t kOutputAddress = 192;

  auto make_program = [&](bool distinct) {
    std::vector<uint32_t> program;
    std::vector<uint8_t> memory(256);
    for (size_t i = 0; i < kReadCount; ++i) {
      const uint32_t key_address = distinct ? i * kKeyBytes : 0;
      if (distinct || i == 0) {
        std::fill_n(memory.begin() + key_address, kKeyBytes,
                    static_cast<uint8_t>(i + 1));
      }
      append_syscall(program, {kBytestringGetLenSyscallNo,
                               static_cast<int32_t>(key_address),
                               static_cast<int32_t>(kOutputAddress)});
    }
    append_syscall(program, {kReturnSyscallNo, 0, 0, 0, 0, 0});
    return std::pair{std::move(program), std::move(memory)};
  };

  auto [same_program, same_memory] = make_program(false);
  auto [distinct_program, distinct_memory] = make_program(true);
  const auto same_addr = deploy_words(same_program, 0, same_memory);
  const auto distinct_addr = deploy_words(distinct_program, 1, distinct_memory);

  const auto same_result = invoke_deployed(same_addr, 1'000'000);
  const auto distinct_result = invoke_deployed(distinct_addr, 1'000'000);
  ASSERT_TRUE(same_result.is_root_success());
  ASSERT_TRUE(distinct_result.is_root_success());

  EXPECT_GT(distinct_result.gas_consumed_, same_result.gas_consumed_);
  EXPECT_EQ(distinct_result.gas_consumed_ - same_result.gas_consumed_,
            (kReadCount - 1) * kDBRPCCost);
}

TEST(Rv32ContractTest, VerifyAcceptsRunExceedingMaxRunGas)
{
  // A single straight-line run whose total gas exceeds the chunk cap is split
  // by the lowering into <= kMaxRunGas chunks, so the contract loads and
  // verifies.
  //
  // The 256 KiB code default also admits runs exceeding the earlier uint16
  // bound (65535). Verify that this formerly rejected case is split too.
  constexpr size_t kOverBoundDivCount =
      (0xFFFFU / rv32::kDivInstructionGas) + 1;
  static_assert(kOverBoundDivCount * rv32::kInstructionBytes <=
                rv32::kDefaultMaxCodeBytes);
  const std::vector<uint32_t> words(
      kOverBoundDivCount,
      rv32::test_program::op(3, 1, 2, 4, 0x01)); // div x3,x1,x2
  const std::vector<uint8_t> initial_memory{0};
  const std::vector<uint8_t> artifact =
      rv32::test_artifact::build_artifact(words, initial_memory);

  ContractBlob blob;
  blob.data.append_range(artifact);
  EXPECT_TRUE(
      Rv32Contract::create(blob, rv32::Rv32Limits::defaults()).has_value());

  Contract contract(ContractType::kRv32);
  contract.rv32_contract() = std::move(blob);
  Rv32Context context;
  EXPECT_EQ(context.verify_contract(contract, NetworkConfigParams{}),
            InvokeErrorCode::None);
}

namespace {

// Verifies `contract` under the protocol defaults: nullopt when it verifies,
// otherwise the reason it was refused (always with Deterministic).
std::optional<ContractRejectCode>
verify_rejection(Contract const &contract)
{
  PreparedContract prepared;
  std::optional<ContractRejectCode> rejection;
  const InvokeErrorCode res =
      Rv32Context{}.verify_contract(contract, NetworkConfigParams{}, prepared,
                                    rejection);
  EXPECT_EQ(res, rejection.has_value() ? InvokeErrorCode::Deterministic
                                       : InvokeErrorCode::None);
  return rejection;
}

std::optional<ContractRejectCode>
verify_rv32_blob(std::vector<uint8_t> const &artifact)
{
  ContractBlob blob;
  blob.data.append_range(artifact);
  Contract contract(ContractType::kRv32);
  contract.rv32_contract() = std::move(blob);
  return verify_rejection(contract);
}

} // namespace

TEST(Rv32ContractTest, VerifyRejectsGarbageBlob)
{
  EXPECT_EQ(verify_rv32_blob({0xde, 0xad, 0xbe, 0xef}),
            ContractRejectCode::ContractRejectMalformedArtifact);
  EXPECT_EQ(verify_rv32_blob({}),
            ContractRejectCode::ContractRejectMalformedArtifact);
}

TEST(Rv32ContractTest, VerifyRejectsTruncatedArtifact)
{
  std::vector<uint8_t> artifact =
      rv32::test_artifact::build_artifact({rv32::test_program::addi(1, 0, 1)},
                                          std::vector<uint8_t>{0});
  EXPECT_EQ(verify_rv32_blob(artifact), std::nullopt);

  artifact.resize(artifact.size() / 2);
  EXPECT_EQ(verify_rv32_blob(artifact),
            ContractRejectCode::ContractRejectMalformedArtifact);
}

TEST(Rv32ContractTest, VerifyRejectsLaterSyscallApiMinor)
{
  // An artifact built against a syscall API minor this runtime does not
  // implement: it may call syscalls that are not here.
  std::vector<uint8_t> artifact =
      rv32::test_artifact::build_artifact({rv32::test_program::addi(1, 0, 1)},
                                          std::vector<uint8_t>{0});
  const auto stamp_minor = [&artifact](uint32_t minor) {
    for (size_t i = 0; i < sizeof(uint32_t); ++i) {
      artifact[rv32::kArtifactSyscallApiMinorOffset + i] =
          static_cast<uint8_t>(minor >> (i * 8));
    }
  };
  stamp_minor(kSyscallApiMinor);
  EXPECT_EQ(verify_rv32_blob(artifact), std::nullopt);
  stamp_minor(kSyscallApiMinor + 1);
  EXPECT_EQ(verify_rv32_blob(artifact),
            ContractRejectCode::ContractRejectUnsupportedAbi);
}

TEST(Rv32ContractTest, VerifyRejectsUnsupportedInstruction)
{
  // 0x53 is an F-extension opcode: the artifact parses structurally but the
  // instruction decode in Rv32Contract::create must reject it.
  const std::vector<uint8_t> artifact =
      rv32::test_artifact::build_artifact({0x00000053U},
                                          std::vector<uint8_t>{0});
  EXPECT_EQ(verify_rv32_blob(artifact),
            ContractRejectCode::ContractRejectInvalidProgram);

  ContractBlob blob;
  blob.data.append_range(artifact);
  EXPECT_FALSE(
      Rv32Contract::create(blob, rv32::Rv32Limits::defaults()).has_value());
}

TEST(Rv32ContractTest, VerifyRejectsNonRv32ContractType)
{
  EXPECT_EQ(verify_rejection(Contract(ContractType::kNative)),
            ContractRejectCode::ContractRejectNotDeployable);
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
