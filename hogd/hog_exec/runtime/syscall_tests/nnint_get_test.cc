#include <gtest/gtest.h>

#include <optional>
#include <span>

#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/syscall_tests/nnint_test.h"
#include "hogd/hog_exec/runtime/test_util/wire_item.h"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "x23/async.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// Tests for nnint get syscall with force_load_snapshot=false.
// This tests edge cases where we don't force loading from the snapshot,
// focusing on the behavior when keys don't exist, are deleted, have different
// types, or have been written to in the current transaction.

class NNIntGetTest : public NNIntTest {};

// Test: Get on a key that doesn't exist (UnmodifiedItem, not loaded).
// With force_load_snapshot=false, should return (nullopt, 0) without
// querying the database.
TEST_F(NNIntGetTest, GetOnNonExistentKey)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("nonexistent");
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, /*expected_base=*/std::nullopt,
                                     0);
  });
}

// Test: Get on a key that was deleted (DeletedItem).
// With force_load_snapshot=false, should return (nullopt, 0).
TEST_F(NNIntGetTest, GetOnDeletedKey)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("deleted_key");
    // First, set a value
    int128_t set_value = 100;
    auto r =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               50);
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Then delete it
    auto r2 = co_await ctx.syscall<SyscallNo::kDeleteObject>(key);
    if (!r2.has_value() || *r2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=false should co_return (nullopt, 0)
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, /*expected_base=*/std::nullopt,
                                     0);
  });
}

// Test: Get on a key that has an NNInt write with base_value.
// Should return (base_value, add_value).
TEST_F(NNIntGetTest, GetOnNNIntWithBaseValue)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("nnint_with_base");
    int128_t set_value = 200;
    auto r =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               50);
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=false should co_return (200, 50)
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, 200, 50);
  });
}

// Test: Get on a key that has an NNInt write without base_value (just add).
// Should return (nullopt, add_value).
TEST_F(NNIntGetTest, GetOnNNIntWithoutBaseValue)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("nnint_add_only");
    // Set with nullopt base, just add value
    auto r = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
        key, static_cast<int128_t const *>(nullptr), 75);
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=false should co_return (nullopt,
    // 75)
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, /*expected_base=*/std::nullopt,
                                     75);
  });
}

// Test: Get on a key that has a bytestring write (different type).
// With force_load_snapshot=false, should return (nullopt, 0).
TEST_F(NNIntGetTest, GetOnBytestringKey)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("bytestring_key");
    // First, set a bytestring value
    Bytestring bytestring_data = make_bytestring("test_data");
    auto r = co_await ctx.syscall<SyscallNo::kBytestringSet>(
        key, std::as_bytes(std::span(bytestring_data)));
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=false should co_return (nullopt,
    // 0) because the type doesn't match
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, /*expected_base=*/std::nullopt,
                                     0);
  });
}

// Test: Get on a key that exists in snapshot but hasn't been accessed yet.
// With force_load_snapshot=false, should return (nullopt, 0) without
// loading from snapshot.
TEST_F(NNIntGetTest, GetOnUnmodifiedKeyInSnapshot)
{
  auto key = make_contract_data_addrkey(kContractAddress, "snapshot_key");

  // First, write an NNInt to the database in a previous block
  write_item(key, make_nnint_item(300));
  advance_block();

  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("snapshot_key");
    // Get with force_load_snapshot=false should co_return (nullopt,
    // 0) without loading from snapshot
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set, output_set_opt,
        output_add);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt
                                         ? std::optional<int128_t>(output_set)
                                         : std::nullopt,
                                     output_add, /*expected_base=*/std::nullopt,
                                     0);
  });
}

// Test: Multiple operations - set with base, then add, then get.
// Verifies that the latest write is what's returned.
TEST_F(NNIntGetTest, MultipleOperationsSequence)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("multi_op_key");
    // First set with base value
    int128_t set_value = 100;
    auto r1 =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               10);
    if (!r1.has_value() || *r1 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get should co_return (100, 10)
    int128_t output_set_1{};
    bool output_set_opt_1{};
    int128_t output_add_1{};
    auto res1 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set_1, output_set_opt_1,
        output_add_1);
    if (!res1.has_value() || *res1 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (auto err =
            check_nnint_get_result(output_set_opt_1
                                       ? std::optional<int128_t>(output_set_1)
                                       : std::nullopt,
                                   output_add_1, 100, 10);
        !err) {
      co_return err;
    }

    // Then add without base (overwrites previous write)
    auto r2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
        key, static_cast<int128_t const *>(nullptr), 25);
    if (!r2.has_value() || *r2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get should now co_return (nullopt, 25) - the latest write
    int128_t output_set_2{};
    bool output_set_opt_2{};
    int128_t output_add_2{};
    auto res2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set_2, output_set_opt_2,
        output_add_2);
    if (!res2.has_value() || *res2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return check_nnint_get_result(output_set_opt_2
                                         ? std::optional<int128_t>(output_set_2)
                                         : std::nullopt,
                                     output_add_2,
                                     /*expected_base=*/std::nullopt, 25);
  });
}

// Test: DeletedItem + force_load=true.
// Set a key, delete it, call kNonnegativeIntGet with force_load=true.
// Should return kSyscallErrorCodeStorageKeyNotExist.
TEST_F(NNIntGetTest, GetDeletedKeyWithForceLoad)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("force_load_deleted");
    // First, set a value
    int128_t set_value = 100;
    auto r =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               50);
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Then delete it
    auto r2 = co_await ctx.syscall<SyscallNo::kDeleteObject>(key);
    if (!r2.has_value() || *r2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=true on deleted item
    // should co_return kSyscallErrorCodeStorageKeyNotExist
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/true, output_set, output_set_opt,
        output_add);
    if (!res.has_value() ||
        *res != SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist) {
      ADD_FAILURE() << "force_load on deleted item should co_return "
                       "kSyscallErrorCodeStorageKeyNotExist";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// Test: Non-NNInt type + force_load=true.
// Write a bytestring at a key, call kNonnegativeIntGet with force_load=true.
// Should return kSyscallErrorCodeInvalidSyscallInput.
TEST_F(NNIntGetTest, GetBytestringKeyWithForceLoad)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("force_load_bytestring");
    // First, set a bytestring value
    Bytestring bytestring_data = make_bytestring("test_data");
    auto r = co_await ctx.syscall<SyscallNo::kBytestringSet>(
        key, std::as_bytes(std::span(bytestring_data)));
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // Get with force_load_snapshot=true on bytestring item
    // should co_return kSyscallErrorCodeInvalidSyscallInput
    int128_t output_set{};
    bool output_set_opt{};
    int128_t output_add{};
    auto res = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/true, output_set, output_set_opt,
        output_add);
    if (!res.has_value() ||
        *res != SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
      ADD_FAILURE() << "force_load on bytestring item should co_return "
                       "kSyscallErrorCodeInvalidSyscallInput";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
