// Optional bulk implementation for the isolated inference devnet. The entire
// public transcript arrives as contract calldata. Persist only active labels,
// the public EMP seed, a gate counter, and the remaining transcript digest.
#include "experiments/private_inference/long_schedule.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <openssl/aes.h>
#include <vector>

namespace hogd::private_inference {
namespace {
template<size_t Bytes>
std::span<const uint8_t>
load_schedule(NetworkHash const &expected)
{
  static const auto program = [&expected] {
    auto path = std::getenv("HOGD_INFERENCE_SCHEDULE");
    std::ifstream file(path ? path : "", std::ios::binary | std::ios::ate);
    if (file.tellg() != static_cast<std::streamoff>(Bytes))
      throw std::runtime_error("missing or incorrect inference schedule size");
    auto buf = std::make_unique_for_overwrite<uint8_t[]>(Bytes);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(buf.get()), Bytes) ||
        sha256(std::span<const uint8_t>(buf.get(), Bytes)) != expected)
      throw std::runtime_error("invalid inference schedule digest");
    return buf;
  }();
  return {program.get(), Bytes};
}
} // namespace
std::span<const uint8_t>
installed_schedule(NetworkHash const &network)
{
  if (network == kSharedNetwork)
    return load_schedule<4'899'099'212>(kSharedNetwork);
  if (network == kReducedNetwork)
    return load_schedule<4'180'611'778>(kReducedNetwork);
  throw std::runtime_error("unknown inference schedule");
}
void
verify_schedule(NetworkHash const &network)
{
  if (network == kLongNetwork)
    (void)long_schedule();
  else
    (void)installed_schedule(network);
}
namespace {
// Optional process-wide profiling on the isolated devnet. Timers never feed
// contract state, return values, or metering.
using Timer = std::chrono::steady_clock;
struct Profile {
  std::atomic<int64_t> fetch_ns{}, evaluate_ns{}, store_ns{};
  std::atomic<int64_t> hash_ns{}, wire_ns{}, scan_ns{};
  static void record(std::atomic<int64_t> &total, Timer::time_point start)
  {
    total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Timer::now() - start)
                        .count(),
                    std::memory_order_relaxed);
  }
};
using Bytes = std::span<const uint8_t>;
using Label = unsigned __int128;
using Page = std::array<Label, 256>;
constexpr size_t kLongPages = 4096;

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
  static const bool profile = std::getenv("HOGD_INFERENCE_PROFILE") != nullptr;
  static Profile times;
  const auto &network = ctx.handler().get_network_hash();
  const bool wide = network == kLongNetwork;
  const size_t page_count = wide ? kLongPages : 256;
  const size_t header_size = 56 + page_count / 8;
  const size_t id_size = wide ? 3 : 2;
  const size_t instruction_size = 1 + 3 * id_size;
  auto id = [wide](const uint8_t *p) -> uint32_t {
    return load<uint16_t>(p) | (wide ? (uint32_t(p[2]) << 16) : 0);
  };
  const bool shared = is_shared_network(network);
  if ((!shared && ctx.handler().get_network_hash() != kNetwork) ||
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
  auto header_key = page_key(page_count);
  data = data.subspan(8);
  std::array<uint8_t, 56 + kLongPages / 8 + 8> storage{};
  auto header =
      std::span(storage).first(shared ? header_size + 8 : header_size);
  auto found =
      co_await read(ctx, header_key, std::as_writable_bytes(std::span(header)));
  if (!found)
    co_return found.error();
  if (op == Op::Status) {
    if (!data.empty())
      co_return InvokeError{kInvalid};
    ReturnBuffer commitment;
    if (*found)
      commitment.append_range(std::span(header).subspan<16, 32>());
    ctx.handler().set_return_buffer(std::move(commitment), false);
    co_return InvokeStatus<void>{};
  }
  if (*found == (op == Op::Open))
    co_return InvokeError{kInvalid};
  if (op == Op::Open) {
    size_t prefix = shared ? 80 : 48;
    if (shared && (data.size() != 80 + 36 * 16 ||
                   !std::ranges::equal(data.subspan(48, 32), network)))
      co_return InvokeError{kInvalid};
    if (data.size() <= 48 || data.size() > 48 + sizeof(Page) ||
        (data.size() - 48) % 16)
      co_return InvokeError{kInvalid};
    std::copy_n(data.begin(), 48, header.begin());
    if (std::all_of(header.begin() + 16, header.begin() + 48,
                    [](auto b) { return b == 0; }))
      co_return InvokeError{kInvalid};
    Page first{};
    std::memcpy(first.data(), data.data() + prefix, data.size() - prefix);
    auto r = co_await write(ctx, page_key(0), std::as_bytes(std::span(first)));
    if (!r)
      co_return r.error();
    header[56] = 1;
  }
  else if (op == Op::Close) {
    if (profile)
      std::fprintf(
          stderr,
          "inference CPU profile: page reads %.3fs gate evaluation "
          "%.3fs page writes %.3fs frame hash %.3fs wiring %.3fs scan %.3fs\n",
          times.fetch_ns.load() * 1e-9, times.evaluate_ns.load() * 1e-9,
          times.store_ns.load() * 1e-9, times.hash_ns.load() * 1e-9,
          times.wire_ns.load() * 1e-9, times.scan_ns.load() * 1e-9);
    if (!data.empty())
      co_return InvokeError{kInvalid};
    for (unsigned i = 0; i <= page_count; ++i) {
      if (i < page_count && !(header[56 + i / 8] & (1u << (i % 8))))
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
    auto pages = std::make_unique_for_overwrite<Page[]>(page_count);
    std::bitset<kLongPages> used, dirty;
    auto reg = [&](uint32_t i) -> Label & { return pages[i / 256][i % 256]; };
    auto root = std::span(header).subspan<16, 32>();
    std::vector<uint8_t> interleaved;
    if (op == Op::Step) {
      auto phase = profile ? Timer::now() : Timer::time_point{};
      if (data.size() <= 32 ||
          !std::ranges::equal(sha256(std::span(data)), root))
        co_return InvokeError{kInvalid};
      if (profile) {
        Profile::record(times.hash_ns, phase);
        phase = Timer::now();
      }
      std::copy_n(data.begin(), 32, root.begin());
      data = data.subspan(32);
      if (shared) {
        if (data.size() < 4)
          co_return InvokeError{kInvalid};
        auto count = load<uint32_t>(data.data());
        auto cursor = load<uint64_t>(header.data() + header_size);
        auto program = wide ? Bytes{} : installed_schedule(network);
        const size_t gate_total =
            (wide ? kLongScheduleBytes : program.size()) / instruction_size;
        if (!count || count > 400000 || cursor > gate_total ||
            count > gate_total - cursor ||
            (cursor + count == gate_total) !=
                std::ranges::all_of(root, [](auto b) { return b == 0; }))
          co_return InvokeError{kInvalid};
        if (!ctx.consume_gas(16ULL * instruction_size * count))
          co_return InvokeError{InvokeErrorCode::OutOfGas};
        std::vector<uint8_t> slice;
        if (wide) {
          slice = long_schedule().read(cursor * instruction_size,
                                       count * instruction_size);
          program = slice;
        }
        else
          program = program.subspan(cursor * instruction_size,
                                    count * instruction_size);
        data = data.subspan(4);
        interleaved.reserve(count * instruction_size + data.size());
        for (uint32_t i = 0; i < count; ++i) {
          auto gate = program.subspan(i * instruction_size, instruction_size);
          interleaved.insert(interleaved.end(), gate.begin(), gate.end());
          if (gate[0]) {
            if (data.size() < 32)
              co_return InvokeError{kInvalid};
            interleaved.insert(interleaved.end(), data.begin(),
                               data.begin() + 32);
            data = data.subspan(32);
          }
        }
        if (!data.empty())
          co_return InvokeError{kInvalid};
        cursor += count;
        std::memcpy(header.data() + header_size, &cursor, 8);
        data = interleaved;
      }
      if (profile) {
        Profile::record(times.wire_ns, phase);
        phase = Timer::now();
      }
      for (size_t pos = 0; pos < data.size();) {
        size_t n = instruction_size + (data[pos] ? 32 : 0);
        if (data[pos] > 1 || data.size() - pos < n)
          co_return InvokeError{kInvalid};
        for (unsigned j = 0; j < 3; ++j) {
          auto page = id(&data[pos + 1 + j * id_size]) / 256;
          if (page >= page_count)
            co_return InvokeError{kInvalid};
          used.set(page);
        }
        pos += n;
      }
      if (profile)
        Profile::record(times.scan_ns, phase);
    }
    else {
      if (!std::ranges::all_of(root, [](auto b) { return b == 0; }) ||
          data.empty() || data.size() > id_size * 64 || data.size() % id_size)
        co_return InvokeError{kInvalid};
      for (size_t pos = 0; pos < data.size(); pos += id_size) {
        auto page = id(&data[pos]) / 256;
        if (page >= page_count)
          co_return InvokeError{kInvalid};
        used.set(page);
      }
    }
    auto start = profile ? Timer::now() : Timer::time_point{};
    for (unsigned p = 0; p < page_count; ++p) {
      if (!used[p])
        continue;
      if (!(header[56 + p / 8] & (1u << (p % 8)))) {
        pages[p] = {};
        continue;
      }
      auto r = co_await read(ctx, page_key(p),
                             std::as_writable_bytes(std::span(pages[p])));
      if (!r)
        co_return r.error();
      if (!*r)
        co_return InvokeError{kInvalid};
    }
    if (profile)
      Profile::record(times.fetch_ns, start);
    if (op == Op::Result) {
      ReturnBuffer out;
      out.resize(data.size() / id_size * 16);
      for (size_t pos = 0; pos < data.size(); pos += id_size)
        std::memcpy(&out[pos / id_size * 16], &reg(id(&data[pos])), 16);
      ctx.handler().set_return_buffer(std::move(out), false);
      co_return InvokeStatus<void>{};
    }
    uint64_t gid = load<uint64_t>(header.data() + 48);
    if (profile)
      start = Timer::now();
    Label seed = load<Label>(header.data());
    for (size_t pos = 0; pos < data.size();) {
      auto a = reg(id(&data[pos + 1])), b = reg(id(&data[pos + 1 + id_size]));
      auto d = id(&data[pos + 1 + 2 * id_size]);
      dirty.set(d / 256);
      if (data[pos] == 0) {
        reg(d) = a ^ b;
        pos += instruction_size;
      }
      else {
        if (gid == UINT64_MAX)
          co_return InvokeError{kInvalid};
        reg(d) = half_gate(seed, gid++, a, b, &data[pos + instruction_size]);
        pos += instruction_size + 32;
      }
    }
    if (profile) {
      Profile::record(times.evaluate_ns, start);
      start = Timer::now();
    }
    for (unsigned p = 0; p < page_count; ++p) {
      if (!dirty[p])
        continue;
      auto r =
          co_await write(ctx, page_key(p), std::as_bytes(std::span(pages[p])));
      if (!r)
        co_return r.error();
      header[56 + p / 8] |= 1u << (p % 8);
    }
    if (profile)
      Profile::record(times.store_ns, start);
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
