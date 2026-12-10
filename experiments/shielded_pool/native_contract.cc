#include "built_contracts/itc_erc20.h"
#include "experiments/shielded_pool/devnet.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_constants.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"

namespace hogd::shielded_pool {
namespace {
using Digest = std::array<uint8_t, 32>;
struct Effects {
  int64_t balance;
  Digest anchor;
  bool empty_anchor;
  std::array<Digest, 2> commitments;
  std::array<Digest, 2> nullifiers;
};
extern "C" bool shielded_validate(const uint8_t *, size_t, Effects *);
extern "C" size_t shielded_append(uint8_t *, size_t, const Digest *, size_t,
                                  Digest *);
constexpr auto invalid = InvokeErrorCode::Deterministic;
constexpr auto ok = SyscallErrorCode::kSyscallErrorCodeNone;
constexpr auto missing = SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist;
enum class Row : uint8_t { Spent, Pending, Anchor, Frontier };

StorageKeyContractData
key(Row type, Digest const &id = {})
{
  std::array<uint8_t, 33> preimage{static_cast<uint8_t>(type)};
  std::copy(id.begin(), id.end(), preimage.begin() + 1);
  return sha256(std::span(preimage));
}

// All stored rows are nonempty. Zero denotes an absent key.
x23::Async<InvokeStatus<size_t>>
read(NativeSyscallContext &ctx, StorageKeyContractData k,
     std::span<std::byte> out)
{
  RuntimeMemoryLength len{};
  auto r = co_await ctx.syscall<SyscallNo::kBytestringGet>(k, out, len);
  if (!r)
    co_return NativeContractBuilder::host_fn_error_conversion(r.error());
  if (*r == missing)
    co_return size_t{0};
  if (*r != ok || len == 0 || len > out.size())
    co_return InvokeError{invalid};
  co_return size_t{len};
}
x23::Async<InvokeStatus<void>>
write(NativeSyscallContext &ctx, StorageKeyContractData k,
      std::span<const std::byte> data)
{
  auto r = co_await ctx.syscall<SyscallNo::kBytestringSet>(k, data);
  if (!r)
    co_return NativeContractBuilder::host_fn_error_conversion(r.error());
  if (*r != ok)
    co_return InvokeError{invalid};
  co_return InvokeStatus<void>{};
}
bool
is_demo_pool(NativeSyscallContext &ctx)
{
  return ctx.handler().get_network_hash() == kNetwork &&
         ctx.handler().get_current_address() == kAddress;
}
// A logical record is contiguous within its transaction. The final chunk
// carries a completion flag so a reader can cross indexer page boundaries.
InvokeStatus<void>
log_record(NativeSyscallContext &ctx, uint8_t method,
           std::span<const uint8_t> bytes)
{
  while (!bytes.empty()) {
    Topic topic{};
    topic[0] = method;
    auto chunk =
        bytes.first(std::min<size_t>(bytes.size(), kMaxEventLength - 32));
    bytes = bytes.subspan(chunk.size());
    topic[1] = bytes.empty();
    const Topic *unused = nullptr;
    auto logged =
        ctx.direct_syscall<SyscallNo::kLogEvent>(&topic, unused, unused,
                                                 std::as_bytes(chunk));
    if (!logged)
      return NativeContractBuilder::host_fn_error_conversion(logged.error());
    if (*logged != ok)
      return InvokeError{invalid};
  }
  return {};
}
x23::Async<InvokeStatus<void>>
transact(NativeSyscallContext &ctx)
{
  const std::span packet(ctx.handler().get_calldata());
  const auto sender = ctx.handler().get_msg_sender();
  if (!sender || !is_demo_pool(ctx) || packet.size() < 33 ||
      packet.size() > 16384)
    co_return InvokeError{invalid};
  // Fixed experimental charge for a bounded two-action proof.
  if (!ctx.consume_gas(10'000'000))
    co_return InvokeError{InvokeErrorCode::OutOfGas};

  Effects effects{};
  if (!shielded_validate(packet.data(), packet.size(), &effects))
    co_return InvokeError{invalid};
  Digest marker{};
  if (!effects.empty_anchor) {
    auto found = co_await read(ctx, key(Row::Anchor, effects.anchor),
                               std::as_writable_bytes(std::span(marker)));
    if (!found)
      co_return found.error();
    if (!*found)
      co_return InvokeError{invalid};
  }
  const auto tx_hash = ctx.handler().get_source_tx_hash();
  for (const auto &nf : effects.nullifiers) {
    auto spent = key(Row::Spent, nf);
    auto found =
        co_await read(ctx, spent, std::as_writable_bytes(std::span(marker)));
    if (!found)
      co_return found.error();
    if (*found)
      co_return InvokeError{invalid};
    // Different outer transactions must produce incompatible writes even for
    // an identical payment. Reuse within one root sees its staged marker.
    auto set = co_await write(ctx, spent, std::as_bytes(std::span(tx_hash)));
    if (!set)
      co_return set.error();
  }
  auto balance = effects.balance;
  if (balance != 0) {
    ContractAddress recipient{};
    std::copy_n(packet.begin(), recipient.size(), recipient.begin());
    ContractTraitClient<itc_erc20::ERC20> token(kNativeTokenContractAddress);
    const std::tuple<int64_t, uint64_t> amount{0, balance < 0
                                                      ? uint64_t(-balance)
                                                      : uint64_t(balance)};
    auto moved =
        balance < 0
            ? co_await token.invoke_opt<u8"transfer_from">(ctx, *sender,
                                                           kAddress, amount)
            : co_await token.invoke_opt<u8"transfer">(ctx, recipient, amount);
    if (!moved)
      co_return NativeContractBuilder::host_fn_error_conversion(moved.error());
    if (!moved->has_value() || !moved->value().has_value() ||
        !moved->value()->is_ok())
      co_return InvokeError{invalid};
  }
  auto pending = co_await write(ctx, key(Row::Pending, sha256(packet)),
                                std::as_bytes(std::span(effects.commitments)));
  if (!pending)
    co_return pending.error();
  co_return log_record(ctx, 1, packet);
}

// Anyone can publish the next tree root. Every leaf comes from a previously
// verified payment. Callers supply only sorted public packet hashes.
x23::Async<InvokeStatus<void>>
finalize(NativeSyscallContext &ctx)
{
  std::span ids(ctx.handler().get_calldata());
  if (!is_demo_pool(ctx) || ids.empty() || ids.size() % 32 ||
      ids.size() > 32 * kMaxPublicationBundles)
    co_return InvokeError{invalid};
  if (!ctx.consume_gas(1'000'000 + ids.size() * 1000))
    co_return InvokeError{InvokeErrorCode::OutOfGas};
  std::array<Digest, 2 * kMaxPublicationBundles> leaves{};
  size_t count = 0;
  Digest previous{};
  while (!ids.empty()) {
    Digest id;
    std::copy_n(ids.begin(), id.size(), id.begin());
    if (count && id <= previous)
      co_return InvokeError{invalid};
    auto pending = key(Row::Pending, id);
    auto dest = std::as_writable_bytes(std::span(leaves).subspan(count, 2));
    auto found = co_await read(ctx, pending, dest);
    if (!found)
      co_return found.error();
    if (*found != dest.size())
      co_return InvokeError{invalid};
    auto removed = co_await ctx.syscall<SyscallNo::kDeleteObject>(pending);
    if (!removed)
      co_return NativeContractBuilder::host_fn_error_conversion(
          removed.error());
    if (*removed != ok)
      co_return InvokeError{invalid};
    count += 2;
    previous = id;
    ids = ids.subspan(id.size());
  }
  // Distinct publications must conflict even when they name the same batch:
  // clients reconstruct leaf positions from successful finalization receipts.
  constexpr size_t tag_size = sizeof(Digest);
  std::array<uint8_t, tag_size + 2048> frontier{};
  auto found = co_await read(ctx, key(Row::Frontier),
                             std::as_writable_bytes(std::span(frontier)));
  if (!found)
    co_return found.error();
  Digest root{};
  if (*found && *found <= tag_size)
    co_return InvokeError{invalid};
  const auto tag = ctx.handler().get_source_tx_hash();
  std::copy(tag.begin(), tag.end(), frontier.begin());
  auto len = shielded_append(frontier.data() + tag_size,
                             *found ? *found - tag_size : 0, leaves.data(),
                             count, &root);
  if (!len)
    co_return InvokeError{invalid};
  auto set =
      co_await write(ctx, key(Row::Frontier),
                     std::as_bytes(std::span(frontier).first(tag_size + len)));
  if (!set)
    co_return set.error();
  auto anchored = co_await write(ctx, key(Row::Anchor, root),
                                 std::as_bytes(std::span(root)));
  if (!anchored)
    co_return anchored.error();
  co_return log_record(ctx, 2, ctx.handler().get_calldata());
}
} // namespace
std::unique_ptr<NativeContract>
make_contract()
{
  std::unordered_map<MethodID, NativeContract::function_t> methods;
  methods.emplace(1, transact);
  methods.emplace(2, finalize);
  return std::make_unique<NativeContract>(std::move(methods));
}
} // namespace hogd::shielded_pool
