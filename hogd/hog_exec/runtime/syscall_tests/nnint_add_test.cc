#include <gtest/gtest.h>

#include <cassert>
#include <optional>
#include <utility>

#include "db_conflict.hh"
#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_tests/nnint_test.h"
#include "hogd/hog_exec/runtime/test_util/wire_item.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "x23/async.h"

namespace hogd {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class NNIntAddTest : public NNIntTest {};

// NOLINTBEGIN(bugprone-unchecked-optional-access)
TEST_F(NNIntAddTest, ReadWriteAddValue)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("test");
    auto r = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
        key, static_cast<int128_t const *>(nullptr), 200);
    if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    int128_t output_set_2{};
    bool output_set_opt_2{};
    int128_t output_add_2{};
    auto res2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/false, output_set_2, output_set_opt_2,
        output_add_2);
    if (!res2.has_value() || *res2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (auto err = check_nnint_get_result(
            output_set_opt_2 ? std::optional<int128_t>(output_set_2)
                             : std::nullopt,
            output_add_2, /*expected_base=*/std::nullopt, 200);
        !err) {
      co_return err;
    }

    auto r3 = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
        key, static_cast<int128_t const *>(nullptr), 300);
    if (!r3.has_value() || *r3 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // expected result: base 0, add 300
    int128_t output_set_4{};
    bool output_set_opt_4{};
    int128_t output_add_4{};
    auto res4 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/true, output_set_4, output_set_opt_4,
        output_add_4);
    if (!res4.has_value() || *res4 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (auto err =
            check_nnint_get_result(output_set_opt_4
                                       ? std::optional<int128_t>(output_set_4)
                                       : std::nullopt,
                                   output_add_4, 0, 300);
        !err) {
      co_return err;
    }

    co_return InvokeStatus<void>{};
  });

  advance_block();

  EXPECT_EQ(stored_nnint("test"), 300);
}

// Test to assert consistency of behavior with regard to the implementation of
// add vs set_add.  Each one overwrites the other.
TEST_F(NNIntAddTest, ReadWriteAddOverwritesSetAdd)
{
  write_item(make_contract_data_addrkey(kContractAddress, "test"),
             make_nnint_item(50));

  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("test");
    int128_t set_value = 200;
    auto res =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               300);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    auto res2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
        key, static_cast<int128_t const *>(nullptr), 100);
    if (!res2.has_value() || *res2 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    int128_t output_set_3{};
    bool output_set_opt_3{};
    int128_t output_add_3{};
    auto res3 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
        key, /*force_load_from_snapshot=*/true, output_set_3, output_set_opt_3,
        output_add_3);
    if (!res3.has_value() || *res3 != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (auto err =
            check_nnint_get_result(output_set_opt_3
                                       ? std::optional<int128_t>(output_set_3)
                                       : std::nullopt,
                                   output_add_3, 50, 100);
        !err) {
      co_return err;
    }

    co_return InvokeStatus<void>{};
  });

  advance_block();

  EXPECT_EQ(stored_nnint("test"), 150);
}

TEST_F(NNIntAddTest, SetAddWithAdd)
{
  Methods methods;
  methods.emplace(
      0, // First method: set_add on (0, 200)
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto key = make_storage_key("test");
        int128_t set_value = 0;
        auto r =
            co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key,
                                                                   &set_value,
                                                                   200);
        if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  methods.emplace(
      1, // Second method: add on (-100)
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto key = make_storage_key("test");
        auto r = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
            key, static_cast<int128_t const *>(nullptr), -100);
        if (!r.has_value() || *r != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  deploy(std::move(methods));

  // First transaction: call method 0 (set_add on (0, 200))
  auto handler1 = make_handler(0);

  auto res1 = handler1.root_invoke()();
  ASSERT_TRUE(res1.is_root_success());
  auto commit_res1 = handler1.try_commit_transaction()();
  ASSERT_EQ(commit_res1, ExecResult::ExecResultOK);

  // Second transaction: call method 1 (add on (-100))
  auto handler2 = make_handler(1);

  auto res2 = handler2.root_invoke()();
  ASSERT_TRUE(res2.is_root_success());
  auto commit_res2 = handler2.try_commit_transaction()();
  // HogDb rejects the concurrent NNIntAdd(-100) alongside set_add(0,200) at the
  // bounds pre-check (snapshot base=0, delta=-100 => sum < min(base,0)) and
  // returns a conflict error.
  ASSERT_EQ(commit_res2, ExecResult::ExecResultTxNonDeterministicError);

  advance_block();

  // Only handler1 committed (handler2 conflicted), so the stored value is
  // 0+200 = 200.
  ASSERT_EQ(stored_nnint("test"), 200);

  // Now assert that nnint add conflicts with set_add, if the set value differs
  // from the base value.
  auto handler3 = make_handler(0);

  auto res3 = handler3.root_invoke()();
  ASSERT_TRUE(res3.is_root_success());
  auto commit_res3 = handler3.try_commit_transaction()();
  ASSERT_EQ(commit_res3, ExecResult::ExecResultOK);

  // Fourth transaction: call method 1 (add on (-100))
  auto handler4 = make_handler(1);

  auto res4 = handler4.root_invoke()();
  ASSERT_TRUE(res4.is_root_success());
  auto commit_res4 = handler4.try_commit_transaction()();
  ASSERT_EQ(commit_res4, ExecResult::ExecResultTxNonDeterministicError);

  // The getter surfaces the same diagnostic the FFI serializes out. handler4's
  // add conflicts: handler3 committed set=0 (locking base_=0 in HogDb), but
  // handler4's executor sees snapshot base=200, so the push is rejected with
  // ValueMismatch.
  // Proposal mode: hog_db selects All in debug builds, First in release
  // builds.
  if constexpr (is_debug_build()) {
    ASSERT_EQ(handler4.last_commit_conflict().level(),
              DbDiagnosticLevel::kDbDiagnosticAll);
    bool found_conflict = false;
    for (auto const &c : handler4.last_commit_conflict().conflicts()) {
      if (c.code == DbConflictCode::ValueMismatch) {
        found_conflict = true;
      }
    }
    ASSERT_TRUE(found_conflict);
  }
  else {
    ASSERT_EQ(handler4.last_commit_conflict().level(),
              DbDiagnosticLevel::kDbDiagnosticFirst);
    EXPECT_EQ(handler4.last_commit_conflict().first().code,
              DbConflictCode::ValueMismatch);
  }

  advance_block();

  // Check that the storage item is (200): handler3 committed set_add(0,200),
  // handler4 was rejected.
  ASSERT_EQ(stored_nnint("test"), 200);
}

// Regression test for #2155: negative set_value is intentionally allowed.
// The protocol invariant is value >= min(set_value, 0), not value >= 0.
TEST_F(NNIntAddTest, NegativeSetValueCommitsNegativeNNInt)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("neg_base");
    int128_t set_value = -1;
    auto res =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               0);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });

  advance_block();

  EXPECT_EQ(stored_nnint("neg_base"), -1);
}

// Regression test for #2155: negative set_value with positive add_value.
// Final value is set_value + add_value.  The lock lower bound is
// min(set_value, 0), so the result is valid as long as it stays above that.
TEST_F(NNIntAddTest, NegativeSetValueWithPositiveAdd)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("neg_base_pos_add");
    int128_t set_value = -5;
    auto res =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               10);
    if (!res.has_value() || *res != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });

  advance_block();

  EXPECT_EQ(stored_nnint("neg_base_pos_add"), 5);
}

// Regression test for #2155: negative set_value with negative add_value
// is rejected, since subtracting from an already-negative base would violate
// the lower bound.
TEST_F(NNIntAddTest, NegativeSetValueWithNegativeAddRejected)
{
  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto key = make_storage_key("neg_base_neg_add");
    int128_t set_value = -1;
    auto res =
        co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(key, &set_value,
                                                               -1);
    if (!res.has_value()) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (*res != SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
