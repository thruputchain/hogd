// A contract that reverts drops its own writes and hands its caller return
// data, whichever depth it was called at.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/native_contracts_test.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// NOLINTNEXTLINE(misc-use-internal-linkage)
class CrossContractRevertTest : public NativeContractsTest {
protected:
  static constexpr ContractAddress kA = make_contract_address(0);
  static constexpr ContractAddress kB = make_contract_address(1);
  static constexpr ContractAddress kC = make_contract_address(2);

  // What B reverts with.
  static constexpr std::string_view kBError = "contract_b_error";

  static x23::Async<InvokeStatus<void>> write_state(NativeSyscallContext &ctx)
  {
    auto key = make_storage_key(kStateKey);
    auto value = make_bytestring("value");
    auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
        key, std::as_bytes(std::span(value)));
    if (!res.has_value() ||
        res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      ADD_FAILURE() << "Failed to set bytestring";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  }

  // Invokes `callee`, which must revert and return `expected`.
  static x23::Async<InvokeStatus<void>>
  call_expecting_revert(NativeSyscallContext &ctx, ContractAddress callee,
                        std::string_view expected)
  {
    CopyableInvokeOutputs outputs{};
    CopyableInvokeInputs inputs{
        .entrypoint_id = 0,
        .gas_limit = UINT64_MAX,
        .flags = std::to_underlying(InvokeFlag::None),
    };
    auto r =
        co_await ctx.syscall<SyscallNo::kInvoke>(callee,
                                                 std::span<const std::byte>{},
                                                 std::span<uint32_t>{}, inputs,
                                                 outputs);
    // The callee's frame ran, so the syscall itself succeeds.
    if (!r.has_value() ||
        r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      ADD_FAILURE() << "Invoke syscall failed";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (outputs.frame_status != InvocationFrameStatusCode::Abort) {
      ADD_FAILURE() << "Expected the callee to manually revert (Abort)";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    auto returned = ctx.handler().get_return_buffer();
    if (!returned || !*returned ||
        !std::ranges::equal(***returned, make_bytestring(expected))) {
      ADD_FAILURE() << "Wrong return data from the callee";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  }

  static void revert_with(NativeSyscallContext &ctx, std::string_view data)
  {
    ctx.handler().set_return_buffer(ReturnBuffer(data.begin(), data.end()),
                                    /*revert_frame=*/true);
  }

  // A writes its state, then calls B.
  static x23::Async<InvokeStatus<void>> contract_a(NativeSyscallContext &ctx)
  {
    if (auto st = co_await write_state(ctx); !st) {
      co_return st;
    }
    co_return co_await call_expecting_revert(ctx, kB, kBError);
  }

  // Runs and commits a transaction that calls A.
  void run_and_commit()
  {
    auto handler = make_handler(kA);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
    advance_block();
  }

  // Whether what write_state() wrote for the contract was committed.
  bool has_state(ContractAddress const &address)
  {
    return lookup_storage_item_from_db(
               make_contract_data_addrkey(address, kStateKey))
        .has_value();
  }

private:
  static constexpr std::string_view kStateKey = "state";
};

// A calls B, which reverts: A keeps its write and B loses its own.
TEST_F(CrossContractRevertTest, BasicCrossContractRevert)
{
  deploy(contract_a,
         [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
           if (auto st = co_await write_state(ctx); !st) {
             co_return st;
           }
           revert_with(ctx, kBError);
           co_return InvokeStatus<void>{};
         });
  ASSERT_NO_FATAL_FAILURE(run_and_commit());

  EXPECT_TRUE(has_state(kA));
  EXPECT_FALSE(has_state(kB));
}

// A calls B, which calls C. C reverts, and B reverts with data of its own
// after reading C's: only A's write stays.
TEST_F(CrossContractRevertTest, DeepNestedRevertPropagation)
{
  static constexpr std::string_view kCError = "contract_c_error";

  deploy(
      contract_a,
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        if (auto st = co_await write_state(ctx); !st) {
          co_return st;
        }
        if (auto st = co_await call_expecting_revert(ctx, kC, kCError); !st) {
          co_return st;
        }
        revert_with(ctx, kBError);
        co_return InvokeStatus<void>{};
      },
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        if (auto st = co_await write_state(ctx); !st) {
          co_return st;
        }
        revert_with(ctx, kCError);
        co_return InvokeStatus<void>{};
      });
  ASSERT_NO_FATAL_FAILURE(run_and_commit());

  EXPECT_TRUE(has_state(kA));
  EXPECT_FALSE(has_state(kB));
  EXPECT_FALSE(has_state(kC));
}

// B reverts without having written anything.
TEST_F(CrossContractRevertTest, RevertWithReturnData)
{
  deploy(contract_a,
         [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
           revert_with(ctx, kBError);
           co_return InvokeStatus<void>{};
         });
  ASSERT_NO_FATAL_FAILURE(run_and_commit());

  EXPECT_TRUE(has_state(kA));
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
