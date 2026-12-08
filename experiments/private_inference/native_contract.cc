// Optional bulk implementation for the isolated inference devnet. The entire
// public transcript arrives as contract calldata. Persist only active labels,
// the public EMP seed, a gate counter, and the remaining transcript digest.
#include "experiments/private_inference/native_network.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include <array>
#include <bitset>
#include <cstring>
#include <openssl/aes.h>
#include <vector>

namespace hogd::private_inference {
namespace {
using Bytes = std::span<const uint8_t>;
using Label = unsigned __int128;
using Page = std::array<Label, 256>;
constexpr size_t kPages = 256;
constexpr size_t kHeader = 16 + 32 + 8 + 32; // seed, root, counter, page bitmap
constexpr size_t kMaxCode = 1'500'000;
constexpr auto kInvalid = InvokeErrorCode::Deterministic;
constexpr auto kMissing = SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist;
constexpr auto kOk = SyscallErrorCode::kSyscallErrorCodeNone;
static_assert(std::endian::native == std::endian::little);

template<typename T>
T
load(const uint8_t *p)
{
  T out;
  std::memcpy(&out, p, sizeof(T));
  return out;
}

Label
half_gate(Label seed, uint64_t gid, Label a, Label b, const uint8_t *table)
{
  Label key = seed ^ (Label(gid) << 64);
  Label hi = a >> 64, lo = uint64_t(b);
  Label left = ((a ^ hi) << 64) | hi;
  Label right = (lo << 64) | (lo ^ (b >> 64));
  Label h1, h2;
  AES_KEY cipher;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  AES_set_encrypt_key(reinterpret_cast<unsigned char *>(&key), 128, &cipher);
  AES_encrypt(reinterpret_cast<unsigned char *>(&left),
              reinterpret_cast<unsigned char *>(&h1), &cipher);
  AES_encrypt(reinterpret_cast<unsigned char *>(&right),
              reinterpret_cast<unsigned char *>(&h2), &cipher);
#pragma GCC diagnostic pop
  return h1 ^ left ^ h2 ^ right ^ ((0 - (a & 1)) & load<Label>(table)) ^
         ((0 - (b & 1)) & (a ^ load<Label>(table + 16)));
}

StorageKeyContractData
key(ContractAddress const &owner, Bytes nonce, uint16_t page)
{
  SHA256Hasher h;
  h.update(std::span<const std::byte>(std::as_bytes(std::span(owner))));
  h.update(std::as_bytes(nonce));
  h.update(std::as_bytes(std::span(&page, 1)));
  return h.finalize();
}

x23::Async<InvokeStatus<bool>>
read(NativeSyscallContext &ctx, StorageKeyContractData k,
     std::span<std::byte> out)
{
  RuntimeMemoryLength length{};
  auto r = co_await ctx.syscall<SyscallNo::kBytestringGet>(k, out, length);
  if (!r)
    co_return NativeContractBuilder::host_fn_error_conversion(r.error());
  if (*r == kMissing)
    co_return false;
  if (*r != kOk || length != out.size())
    co_return InvokeError{kInvalid};
  co_return true;
}
x23::Async<InvokeStatus<void>>
write(NativeSyscallContext &ctx, StorageKeyContractData k,
      std::span<const std::byte> data)
{
  auto r = co_await ctx.syscall<SyscallNo::kBytestringSet>(k, data);
  if (!r)
    co_return NativeContractBuilder::host_fn_error_conversion(r.error());
  if (*r != kOk)
    co_return InvokeError{kInvalid};
  co_return InvokeStatus<void>{};
}

enum class Op { Open = 1, Step, Result, Close, Status };
x23::Async<InvokeStatus<void>>
invoke(NativeSyscallContext &ctx, Op op)
{
  Bytes data(ctx.handler().get_calldata());
  if (ctx.handler().get_network_hash() != kNetwork ||
      ctx.handler().get_current_address() != kAddress || data.size() < 8 ||
      data.size() > kMaxCode + 40)
    co_return InvokeError{kInvalid};
  if (!ctx.consume_gas(2000 + data.size() * 16))
    co_return InvokeError{InvokeErrorCode::OutOfGas};
  auto sender = ctx.handler().get_msg_sender();
  if (!sender)
    co_return InvokeError{kInvalid};
  auto nonce = data.first(8);
  auto page_key = [&](uint16_t p) { return key(*sender, nonce, p); };
  auto header_key = page_key(kPages);
  data = data.subspan(8);
  std::array<uint8_t, kHeader> header{};
  auto found =
      co_await read(ctx, header_key, std::as_writable_bytes(std::span(header)));
  if (!found)
    co_return found.error();
  if (*found == (op == Op::Open))
    co_return InvokeError{kInvalid};
  if (op == Op::Open) {
    if (data.size() <= 48 || data.size() > 48 + sizeof(Page) ||
        (data.size() - 48) % 16)
      co_return InvokeError{kInvalid};
    std::copy_n(data.begin(), 48, header.begin());
    if (std::all_of(header.begin() + 16, header.begin() + 48,
                    [](auto b) { return b == 0; }))
      co_return InvokeError{kInvalid};
    Page first{};
    std::memcpy(first.data(), data.data() + 48, data.size() - 48);
    auto r = co_await write(ctx, page_key(0), std::as_bytes(std::span(first)));
    if (!r)
      co_return r.error();
    header[56] = 1;
  }
  else if (op == Op::Status) {
    if (!data.empty())
      co_return InvokeError{kInvalid};
    ctx.handler().set_return_buffer(ReturnBuffer(header.begin() + 16,
                                                 header.begin() + 48),
                                    false);
    co_return InvokeStatus<void>{};
  }
  else if (op == Op::Close) {
    if (!data.empty())
      co_return InvokeError{kInvalid};
    for (unsigned i = 0; i <= kPages; ++i) {
      if (i < kPages && !(header[56 + i / 8] & (1u << (i % 8))))
        continue;
      auto r = co_await ctx.syscall<SyscallNo::kDeleteObject>(page_key(i));
      if (!r)
        co_return NativeContractBuilder::host_fn_error_conversion(r.error());
      if (*r != kOk)
        co_return InvokeError{kInvalid};
    }
    co_return InvokeStatus<void>{};
  }
  else {
    if (!ctx.consume_gas(100000))
      co_return InvokeError{InvokeErrorCode::OutOfGas};
    std::vector<Page> pages(kPages);
    std::bitset<kPages> used, dirty;
    auto reg = [&](uint16_t i) -> Label & { return pages[i / 256][i % 256]; };
    auto root = std::span(header).subspan<16, 32>();
    if (op == Op::Step) {
      if (data.size() <= 32 ||
          !std::ranges::equal(sha256(std::span(data)), root))
        co_return InvokeError{kInvalid};
      std::copy_n(data.begin(), 32, root.begin());
      data = data.subspan(32);
      for (size_t pos = 0; pos < data.size();) {
        size_t n = data[pos] == 0 ? 7 : 39;
        if (data[pos] > 1 || data.size() - pos < n)
          co_return InvokeError{kInvalid};
        for (unsigned j : {1, 3, 5})
          used.set(load<uint16_t>(&data[pos + j]) / 256);
        pos += n;
      }
    }
    else {
      if (!std::ranges::all_of(root, [](auto b) { return b == 0; }) ||
          data.empty() || data.size() > 2 * 64 || data.size() % 2)
        co_return InvokeError{kInvalid};
      for (size_t pos = 0; pos < data.size(); pos += 2)
        used.set(load<uint16_t>(&data[pos]) / 256);
    }
    for (unsigned p = 0; p < kPages; ++p) {
      if (!used[p] || !(header[56 + p / 8] & (1u << (p % 8))))
        continue;
      auto r = co_await read(ctx, page_key(p),
                             std::as_writable_bytes(std::span(pages[p])));
      if (!r)
        co_return r.error();
      if (!*r)
        co_return InvokeError{kInvalid};
    }
    if (op == Op::Result) {
      ReturnBuffer out;
      out.resize(data.size() * 8);
      for (size_t pos = 0; pos < data.size(); pos += 2)
        std::memcpy(&out[pos * 8], &reg(load<uint16_t>(&data[pos])), 16);
      ctx.handler().set_return_buffer(std::move(out), false);
      co_return InvokeStatus<void>{};
    }
    uint64_t gid = load<uint64_t>(header.data() + 48);
    Label seed = load<Label>(header.data());
    for (size_t pos = 0; pos < data.size();) {
      auto a = reg(load<uint16_t>(&data[pos + 1])),
           b = reg(load<uint16_t>(&data[pos + 3]));
      auto d = load<uint16_t>(&data[pos + 5]);
      dirty.set(d / 256);
      if (data[pos] == 0) {
        reg(d) = a ^ b;
        pos += 7;
      }
      else {
        if (gid == UINT64_MAX)
          co_return InvokeError{kInvalid};
        reg(d) = half_gate(seed, gid++, a, b, &data[pos + 7]);
        pos += 39;
      }
    }
    for (unsigned p = 0; p < kPages; ++p) {
      if (!dirty[p])
        continue;
      auto r =
          co_await write(ctx, page_key(p), std::as_bytes(std::span(pages[p])));
      if (!r)
        co_return r.error();
      header[56 + p / 8] |= 1u << (p % 8);
    }
    std::memcpy(header.data() + 48, &gid, 8);
  }
  co_return co_await write(ctx, header_key, std::as_bytes(std::span(header)));
}
} // namespace
std::unique_ptr<NativeContract>
make_bulk_evaluator()
{
  std::unordered_map<MethodID, NativeContract::function_t> methods;
  for (auto op : {Op::Open, Op::Step, Op::Result, Op::Close, Op::Status})
    methods.emplace(static_cast<MethodID>(op), [op](NativeSyscallContext &ctx) {
      return invoke(ctx, op);
    });
  return std::make_unique<NativeContract>(std::move(methods));
}
} // namespace hogd::private_inference
