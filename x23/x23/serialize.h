// -*-C++-*-

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <format>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <ranges>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>

#include <x23/debug.h>
#include <x23/err.h>
#include <x23/utility.h>
#include <x23/vec.h>
#include <x23/x23.h>

namespace x23 {

// Attempt to deserialize an invalid binary XDR representation.
struct XdrBadInput : XdrException {
  using XdrException::XdrException;
};

enum class XdrErrorCode {
  kTruncated = 1,
  kNonCanonical,
  kBadDiscriminant,
  kLengthExceeded,
  kRecursionLimit,
  kTrailingData,
};

class XdrErrorCategory : public std::error_category {
public:
  const char *name() const noexcept override { return "xdr"; }
  std::string message(int code) const override;
};

struct XdrError : public ErrorBase {
  constexpr explicit XdrError(XdrErrorCode code) : code_(code) {}

  constexpr XdrErrorCode code() const { return code_; }
  constexpr int raw_code() const { return std::to_underlying(code_); }
  static const std::error_category &category()
  {
    static const XdrErrorCategory cat;
    return cat;
  }

private:
  XdrErrorCode code_;
};

constexpr bool
operator==(const XdrError &lhs, XdrErrorCode rhs)
{
  return lhs.code() == rhs;
}

template<typename T> using XdrStatus = std::expected<T, XdrError>;

// Load an integral from memory in big-endian order.  Makes no
// assumptions about the alignment of p.  gcc and clang can often
// compile this to a single movebe instruction on x86, or else a load
// followed by a bswap.  So this is at least as good as doing
// std::byteswap(*static_cast<T*>(p)) on endian x86, while also being
// correct on architectures with greater pointer-alignment
// constraints.  (As a bonus, we don't need a separate, untested
// version of the code for big-endian machines.)
template<std::integral T>
inline T
getbe(const void *p)
{
  return [p = static_cast<const uint8_t *>(p)]<size_t... I>(
             std::index_sequence<I...>) -> T {
    return ((T(p[I]) << 8 * (sizeof(T) - I - 1)) | ...);
  }(std::make_index_sequence<sizeof(T)>{});
}

// Store an integral into memory in big-endian order, with no
// assumptions about pointer alignment.  See the comment on getbe.
template<std::integral T>
inline void
putbe(void *p, T val) noexcept
{
  if constexpr (std::endian::native == std::endian::little) {
    val = std::byteswap(val);
    memcpy(p, &val, sizeof(val));
  }
  else if constexpr (std::endian::native == std::endian::big)
    memcpy(p, &val, sizeof(val));
  else
    [val, p = static_cast<uint8_t *>(p)]<std::size_t... I>(
        std::index_sequence<I...>) {
      ((p[I] = val >> 8 * (sizeof(T) - I - 1)), ...);
    }(std::make_index_sequence<sizeof(T)>{});
}

namespace detail {

constexpr size_t kNoBound = std::numeric_limits<std::ptrdiff_t>::max();

struct SizeBounds {
  size_t min_;
  size_t max_;

  constexpr SizeBounds(size_t both) noexcept : min_(both), max_(both) {}
  constexpr SizeBounds(size_t min, size_t max) noexcept : min_(min), max_(max)
  {}

  constexpr SizeBounds operator+(size_t n) const noexcept
  {
    return {min_ + n, uplus(max_, n)};
  }
  constexpr SizeBounds operator+(const SizeBounds &other) const noexcept
  {
    return {min_ + other.min_, uplus(max_, other.max_)};
  }
  constexpr SizeBounds operator*(size_t n) const noexcept
  {
    return {min_ * n, umul(max_, n)};
  }
  constexpr SizeBounds zero_to(size_t n) const noexcept
  {
    return {0, umul(n, max_)};
  }

  constexpr bool operator==(const SizeBounds &) const noexcept = default;

  static constexpr size_t umul(size_t a, size_t b) noexcept
  {
    if (a == 0)
      return 0;
    if (b > kNoBound / a)
      return kNoBound;
    return a * b;
  }
  static constexpr size_t uplus(size_t a, size_t b) noexcept
  {
    if (b > kNoBound - a)
      return kNoBound;
    return a + b;
  }
};

template<typename X, typename... Blacklist>
consteval SizeBounds
xdr_size_bounds()
{
  using enum XdrCategory;
  if constexpr (is_boxed_leaf<X>)
    return xdr_size_bounds<typename X::value_type, Blacklist...>();
  else if constexpr (is_one_of<X, Blacklist...> || !is_xdr_type<X>)
    // If X is in Blacklist, it means we have a recursive or
    // mutually-recursive type, so it could go on forever.  (min
    // doesn't matter because in any recursive type there's a Ptr or
    // Vec already determining min.)  If X is not an XDR type, then
    // it's a type with a custom serializer, so we don't care about
    // size bounds for deserialization anyway.
    return {0, kNoBound};
  else if constexpr (is_xdr_cat<X, kPrimitive, kEnum>)
    return sizeof(X) <= 4 ? 4 : 8;
  else if constexpr (is_xdr_cat<X, kOpaqueArray>)
    return (std::tuple_size<X>::value + 3UZ) & ~3UZ;
  else if constexpr (is_xdr_cat<X, kString, kOpaqueVec>) {
    constexpr size_t kMaxSize = std::min(X::kMaxSize, kMaxXdrSize);
    return {4, kMaxSize > kNoBound - 7 ? kNoBound : (kMaxSize + 7UZ) & ~3UZ};
  }
  else if constexpr (is_xdr_cat<X, kArray>)
    return xdr_size_bounds<typename X::value_type, Blacklist..., X>() *
           std::tuple_size<X>::value;
  else if constexpr (is_xdr_cat<X, kVec, kPtr>)
    return xdr_size_bounds<typename X::value_type, Blacklist..., X>().zero_to(
               X::max_size()) +
           4;
  else if constexpr (is_xdr_struct<X>)
    return []<size_t... I>(std::index_sequence<I...>) {
      return (SizeBounds{0} + ... +
              xdr_size_bounds<std::tuple_element_t<I, X>, Blacklist..., X>());
    }(std::make_index_sequence<std::tuple_size_v<X>>{});
  else if constexpr (is_xdr_union<X>) {
    using ops = union_ops<X>;
    return []<size_t... I>(std::index_sequence<I...>) {
      SizeBounds ret{ops::meta::has_void ? 0 : kNoBound, 0};
      for (auto b : std::initializer_list<SizeBounds>{
               xdr_size_bounds<typename ops::template union_element_t<I + 1>,
                               Blacklist..., X>()...}) {
        ret.min_ = std::min(ret.min_, b.min_);
        ret.max_ = std::max(ret.max_, b.max_);
      }
      return ret + 4;
    }(std::make_index_sequence<ops::union_size - 1>{});
  }
}

// True if the size of a marshaled X is independent of its value.
template<typename X>
consteval bool
has_fixed_size()
{
  SizeBounds b = xdr_size_bounds<X>();
  return b.min_ == b.max_;
}

template<is_xdr_type X> requires (has_fixed_size<X>())
consteval size_t
size_of_fixed()
{
  return xdr_size_bounds<X>().max_;
}

template<is_xdr_struct X>
constexpr auto kMaxFieldSize = []<size_t... I>(std::index_sequence<I...>) {
  return std::array<size_t, sizeof...(I)>{
      xdr_size_bounds<std::tuple_element_t<I, X>>().max_...};
}(std::make_index_sequence<std::tuple_size_v<X>>{});

template<is_xdr_struct X>
consteval size_t
first_unsafe_field(size_t nbytes, size_t cur_field = 0)
{
  while (cur_field < kMaxFieldSize<X>.size()) {
    if (size_t n = kMaxFieldSize<X>[cur_field]; n <= nbytes)
      nbytes -= n;
    else
      break;
    cur_field++;
  }
  return cur_field;
}

} // namespace detail

// Number of bytes required to marshal a data structure in XDR format.
template<is_xdr_type X>
constexpr size_t
xdr_size(const X &x)
{
  using enum XdrCategory;
  if constexpr (detail::has_fixed_size<X>())
    return detail::size_of_fixed<X>();
  else if constexpr (is_xdr_cat<X, kString, kOpaqueVec>)
    return (x.size() + 7UZ) & ~3UZ;
  else if constexpr (is_xdr_cat<X, kPtr, kVec, kArray>) {
    constexpr size_t sizesize = category<X> == kArray ? 0UZ : 4UZ;
    if constexpr (detail::has_fixed_size<typename X::value_type>())
      return sizesize +
             x.size() * detail::size_of_fixed<typename X::value_type>();
    else {
      size_t size = sizesize;
      for (const auto &e : x)
        size += xdr_size(e);
      return size;
    }
  }
  else if constexpr (is_xdr_union<X>)
    return 4 +
           union_visit_arm([](const auto &a) { return xdr_size(a); }, x, 0UZ);
  else if constexpr (is_xdr_struct<X>) {
    size_t size = 0;
    visit_fields([&size](const auto &x) { size += xdr_size(x); }, x);
    return size;
  }
}

inline size_t
xdr_size(std::monostate /*unused*/)
{
  return 0;
}

inline void
xdr_serialize(auto &&, const std::monostate &)
{}

template<typename... T>
inline void
xdr_serialize(auto &&s, const std::tuple<T...> &t)
    requires requires { (s(std::declval<T>()), ...); }
{
  apply(t, [&s](const auto &...args) { (s(args), ...); });
}

namespace detail {
struct Serializer;

template<typename T>
concept has_custom_serializer = requires(Serializer s, const T t) {
  { xdr_size(t) } -> std::same_as<size_t>;
  xdr_serialize(s, t);
};

struct Serializer {
  uint8_t *p;

  Serializer(uint8_t *p0) noexcept : p(p0) {}
  Serializer(const Serializer &) = delete;

  void put32(uint32_t v)
  {
    putbe(p, v);
    p += 4;
  }
  void put64(uint64_t v)
  {
    putbe(p, v);
    p += 8;
  }
  void put_size(size_t n) { put32(n); }
  void putbytes(const void *buf, size_t len)
  {
    if (len) {
      size_t padded = (len + 3) & ~3UZ;
      // Zero the final word first so padding needs no separate copy path.
      putbe(p + padded - 4, uint32_t{0});
      memcpy(p, buf, len);
      p += padded;
    }
  }

  void operator()(bool b) { put32(b); }
  void operator()(is_xdr_cat<XdrCategory::kPrimitive> auto x)
      requires (sizeof(x) == 4)
  {
    put32(std::bit_cast<uint32_t>(x));
  }
  void operator()(is_xdr_cat<XdrCategory::kPrimitive> auto x)
      requires (sizeof(x) == 8)
  {
    put64(std::bit_cast<uint64_t>(x));
  }
  void operator()(is_xdr_enum auto e) { put32(uint32_t(e)); }

  template<is_xdr_cat<XdrCategory::kOpaqueVec, XdrCategory::kString> X>
  void operator()(const X &s)
  {
    size_t len = s.size();
    const auto *data = s.data();
    put32(len);
    putbytes(data, len);
  }
  template<is_xdr_cat<XdrCategory::kOpaqueArray> X> void operator()(const X &s)
  {
    putbytes(s.data(), s.size());
  }

  template<is_xdr_cat<XdrCategory::kVec> X> void operator()(const X &v)
  {
    put32(v.size());
    put_elements(v);
  }
  template<is_xdr_cat<XdrCategory::kPtr> X> void operator()(const X &v)
  {
    if (v) {
      put32(1);
      (*this)(*v);
    }
    else
      put32(0);
  }
  void operator()(const is_xdr_cat<XdrCategory::kArray> auto &a)
  {
    put_elements(a);
  }

  template<typename Range> void put_elements(const Range &r)
  {
    for (const auto &e : r)
      (*this)(e);
  }

  template<is_xdr_struct X> void operator()(const X &x)
  {
    visit_fields(*this, x);
  }
  template<typename T> requires is_boxed_leaf<Box<T>>
  void operator()(const Box<T> &b)
  {
    (*this)(*b);
  }
  template<is_xdr_union X> void operator()(const X &u)
  {
    if (!union_valid(u)) [[unlikely]]
      panic("Attempt to serialize {} with invalid discriminant {}",
            xdr_meta<X>::type_name, get<0>(u));
    put32(uint32_t(get<0>(u)));
    union_visit_arm(*this, u);
  }
  template<has_custom_serializer T> requires (!is_xdr_type<T>)
  void operator()(const T &t)
  {
    xdr_serialize(*this, t);
  }
};
} // namespace detail

template<typename X>
concept is_xdr_serializable =
    is_xdr_type<X> || detail::has_custom_serializer<X>;

static_assert(is_xdr_serializable<std::monostate>);

template<x23::is_xdr_serializable X, size_t E>
size_t
xdr_size(const span<X, E> &s)
{
  constexpr size_t kSizeSize = E == std::dynamic_extent ? 4 : 0;
  if constexpr (requires {
                  {
                    x23::detail::size_of_fixed<X>()
                  } -> std::convertible_to<size_t>;
                })
    return kSizeSize + (s.size() * x23::detail::size_of_fixed<X>());
  size_t ret = kSizeSize;
  for (const auto &e : s)
    ret += xdr_size(e);
  return ret;
}

template<is_xdr_serializable X, size_t E>
void
xdr_serialize(auto &serializer, span<X, E> s)
{
  if constexpr (E == std::dynamic_extent)
    serializer.put_size(s.size());
  serializer.put_elements(s);
}

static_assert(is_xdr_serializable<span<int32_t>>);
static_assert(is_xdr_serializable<span<int32_t, 4>>);

inline size_t
xdr_size(BufView v)
{
  return (v.size() + 7UZ) & ~3UZ;
}

inline void
xdr_serialize(auto &serializer, BufView v)
{
  size_t len = v.size();
  serializer.put_size(len);
  serializer.putbytes(v.data(), len);
}

static_assert(is_xdr_serializable<BufView>);

template<size_t N, typename A>
struct serialize_equiv<Vec<uint8_t, N, A>, BufView> : std::true_type {};

template<typename X, size_t N, typename T> requires serializes_like<T, X>
struct serialize_equiv<Vec<X, N>, span<T>> : std::true_type {};

template<typename X, size_t N, typename T> requires serializes_like<T, X>
struct serialize_equiv<std::array<X, N>, span<T, N>> : std::true_type {};

static_assert(serializes_like<span<const int32_t>, Vec<int32_t>>);

template<typename T>
inline size_t
xdr_size(const XdrSharedPtr<T> &p)
{
  if (p) {
    return 4UZ + x23::xdr_size(*p);
  }
  return 4UZ;
}

template<typename T>
inline void
xdr_serialize(auto &serializer, const XdrSharedPtr<T> &p)
{
  if (p) {
    serializer.put32(1);
    serializer(*p);
  }
  else {
    serializer.put32(0);
  }
}

template<is_xdr_serializable T>
inline size_t
xdr_size(BorrowedPtr<T> p)
{
  if (p)
    return 4UZ + xdr_size(*p);
  return 4UZ;
}

template<is_xdr_serializable T>
void
xdr_serialize(auto &serializer, BorrowedPtr<T> p)
{
  if (p) {
    serializer.put32(1);
    serializer(*p);
  }
  else
    serializer.put32(0);
}

template<typename X, serializes_like<X> T>
struct serialize_equiv<Ptr<X>, BorrowedPtr<T>> : std::true_type {};

template<is_xdr_serializable T>
inline size_t
xdr_size(const Box<T> &b)
{
  return xdr_size(*b);
}

template<is_xdr_serializable T>
void
xdr_serialize(auto &serializer, const Box<T> &b)
{
  serializer(*b);
}

template<typename X, serializes_like<X> T>
struct serialize_equiv<X, Box<T>> : std::true_type {};

// A non-owning span that serializes a member projection of each element.
// Dynamic extent (default) includes a size prefix and serializes like Vec;
// fixed extent omits the prefix and serializes like std::array.
//
// Example:
//   ProjectedView<SignedTransaction, &SignedTransaction::tx>
// wraps a span<const SignedTransaction> but serializes identically to
// Vec<Transaction>, without copying the Transaction objects.
template<typename Container, auto MemberPtr, size_t E = std::dynamic_extent>
struct ProjectedView {
  using projected_type =
      std::remove_cvref_t<decltype(std::declval<const Container &>().*
                                   MemberPtr)>;

  span<const Container, E> data_;

  ProjectedView() = default;
  explicit ProjectedView(span<const Container, E> s) : data_(s) {}

  size_t size() const { return data_.size(); }
};

template<typename C, auto M, size_t E>
requires is_xdr_serializable<typename ProjectedView<C, M, E>::projected_type>
size_t
xdr_size(const ProjectedView<C, M, E> &ps)
{
  using P = typename ProjectedView<C, M, E>::projected_type;
  constexpr size_t kSizeSize = E == std::dynamic_extent ? 4 : 0;
  if constexpr (requires {
                  {
                    x23::detail::size_of_fixed<P>()
                  } -> std::convertible_to<size_t>;
                })
    return kSizeSize + ps.size() * x23::detail::size_of_fixed<P>();
  size_t ret = kSizeSize;
  for (const auto &e : ps.data_)
    ret += xdr_size(e.*M);
  return ret;
}

template<typename C, auto M, size_t E>
requires is_xdr_serializable<typename ProjectedView<C, M, E>::projected_type>
void
xdr_serialize(auto &serializer, const ProjectedView<C, M, E> &ps)
{
  if constexpr (E == std::dynamic_extent)
    serializer.put_size(ps.size());
  for (const auto &e : ps.data_)
    serializer(e.*M);
}

template<typename X, size_t N, typename C, auto M>
requires serializes_like<typename ProjectedView<C, M>::projected_type, X>
struct serialize_equiv<Vec<X, N>, ProjectedView<C, M>> : std::true_type {};

template<typename X, size_t N, typename C, auto M>
requires serializes_like<typename ProjectedView<C, M, N>::projected_type, X>
struct serialize_equiv<std::array<X, N>, ProjectedView<C, M, N>>
  : std::true_type {};

namespace detail {

// Trust xdr_size only when the type bounds cover wire counts and arithmetic.
template<typename X>
consteval bool
can_use_xdr_size()
{
  using enum XdrCategory;
  if constexpr (!is_xdr_type<X> || std::same_as<std::remove_cv_t<X>, BufView> ||
                xdr_size_bounds<X>().max_ == kNoBound)
    return false;
  else if constexpr (is_boxed_leaf<X>)
    return can_use_xdr_size<typename X::value_type>();
  else if constexpr (is_xdr_cat<X, kString>)
    return std::same_as<std::remove_cv_t<X>, BoundedStr<X::kMaxSize>> &&
           X::max_size() <= kMaxXdrSize;
  else if constexpr (is_xdr_cat<X, kOpaqueVec>)
    return is_vec<std::remove_cv_t<X>> && X::max_size() <= kMaxXdrSize;
  // Keep byte ranges on the outlined, vectorizable sizing path.
  else if constexpr (is_xdr_cat<X, kVec>)
    return is_vec<std::remove_cv_t<X>> && X::max_size() <= kMaxXdrSize &&
           !is_xdr_cat<typename X::value_type, kString, kOpaqueVec> &&
           can_use_xdr_size<typename X::value_type>();
  else if constexpr (is_xdr_cat<X, kArray>)
    return !is_xdr_cat<typename X::value_type, kString, kOpaqueVec> &&
           can_use_xdr_size<typename X::value_type>();
  else if constexpr (is_xdr_cat<X, kPtr>)
    return can_use_xdr_size<typename X::value_type>();
  else if constexpr (is_xdr_struct<X>)
    return []<size_t... I>(std::index_sequence<I...>) {
      return (can_use_xdr_size<std::tuple_element_t<I, X>>() && ...);
    }(std::make_index_sequence<std::tuple_size_v<X>>{});
  else if constexpr (is_xdr_union<X>) {
    using ops = union_ops<X>;
    return []<size_t... I>(std::index_sequence<I...>) {
      return (
          can_use_xdr_size<typename ops::template union_element_t<I + 1>>() &&
          ...);
    }(std::make_index_sequence<ops::union_size - 1>{});
  }
  else
    return true;
}

// Counts the same writes as Serializer, checking lengths before allocation.
struct SerializationSizer {
  size_t size_ = 0;
  size_t limit_;
  bool valid_ = true;

  explicit SerializationSizer(size_t limit) : limit_(limit) {}

  void add(size_t n)
  {
    if (!valid_)
      return;
    if (n > limit_ - size_) [[unlikely]]
      valid_ = false;
    else
      size_ += n;
  }

  void put32(uint32_t) { add(4); }
  void put64(uint64_t) { add(8); }
  void put_size(size_t n)
  {
    if (n > kMaxXdrSize) [[unlikely]]
      valid_ = false;
    else
      add(4);
  }
  void putbytes(const void *, size_t n)
  {
    add(n);
    add((4 - n % 4) % 4);
  }
  void opaque(size_t n)
  {
    if (n > std::min(kMaxXdrSize, SIZE_MAX - 7)) [[unlikely]]
      valid_ = false;
    else
      add((n + 7) & ~3UZ);
  }

  template<typename X> void add_fixed(size_t count)
  {
    constexpr size_t kSize = size_of_fixed<X>();
    if constexpr (kSize != 0) {
      if (count > (limit_ - size_) / kSize) [[unlikely]]
        valid_ = false;
      else
        add(count * kSize);
    }
  }

  // Keep SIMD sizing constants out of the subsequent payload-copy loop.
  template<typename X>
  [[gnu::noinline]] static XdrStatus<size_t>
  opaque_elements_size(std::span<const X> r, size_t limit)
  {
    if constexpr (can_use_xdr_size<X>()) {
      if (r.size() <= limit / xdr_size_bounds<X>().max_) {
        size_t size = 0;
        for (const auto &e : r)
          size += xdr_size(e);
        return size;
      }
    }
    size_t size = 0;
    // Bound rejection latency and keep each valid batch's sum in size_t.
    constexpr size_t kBatchSize = 64;
    auto rest = r;
    while (!rest.empty()) {
      auto batch = rest.first(std::min(rest.size(), kBatchSize));
      size_t bytes = 0, lengths = 0;
      for (const auto &e : batch) {
        size_t n = e.size();
        lengths |= n;
        bytes += (n + 7UZ) & ~3UZ;
      }
      if (lengths > kMaxXdrSize || bytes > limit - size) [[unlikely]]
        return XdrError{XdrErrorCode::kLengthExceeded};
      size += bytes;
      rest = rest.subspan(batch.size());
    }
    return size;
  }

  template<typename Range> void put_elements(const Range &r)
  {
    if (!valid_)
      return;
    using X = std::remove_cvref_t<decltype(*std::begin(r))>;
    if constexpr (is_xdr_cat<X, XdrCategory::kString,
                             XdrCategory::kOpaqueVec>) {
      if constexpr (sizeof(size_t) > sizeof(uint32_t) && !has_fixed_size<X>() &&
                    std::ranges::contiguous_range<const Range> &&
                    (is_vec<X> || std::same_as<X, BufView> ||
                     std::same_as<X, BoundedStr<X::kMaxSize>>)) {
        auto size =
            opaque_elements_size(std::span<const X>(std::ranges::data(r),
                                                    std::ranges::size(r)),
                                 limit_ - size_);
        if (size)
          size_ += *size;
        else
          valid_ = false;
        return;
      }
    }
    if constexpr (can_use_xdr_size<X>() && has_fixed_size<X>())
      add_fixed<X>(r.size());
    else
      for (const auto &e : r) {
        (*this)(e);
        if (!valid_) [[unlikely]]
          break;
      }
  }

  template<is_xdr_type X> void operator()(const X &x)
  {
    using enum XdrCategory;
    if (!valid_)
      return;
    if constexpr (can_use_xdr_size<X>()) {
      size_t n = xdr_size(x);
      if (xdr_size_bounds<X>().max_ <= limit_ - size_)
        size_ += n;
      else
        add(n);
    }
    else if constexpr (is_boxed_leaf<X>)
      (*this)(*x);
    else if constexpr (is_xdr_cat<X, kString, kOpaqueVec>) {
      opaque(x.size());
    }
    else if constexpr (is_xdr_cat<X, kVec, kPtr, kArray>) {
      if constexpr (!is_xdr_cat<X, kArray>)
        put_size(x.size());
      put_elements(x);
    }
    else if constexpr (is_xdr_struct<X>)
      visit_fields(*this, x);
    else if constexpr (is_xdr_union<X>) {
      add(4);
      union_visit_arm(*this, x);
    }
  }

  void operator()(BufView x) { opaque(x.size()); }

  template<is_xdr_serializable X, size_t E> void operator()(span<X, E> x)
  {
    if constexpr (E == std::dynamic_extent)
      put_size(x.size());
    put_elements(x);
  }

  template<typename C, auto M, size_t E>
  void operator()(const ProjectedView<C, M, E> &x)
  {
    if constexpr (E == std::dynamic_extent)
      put_size(x.size());
    if (!valid_)
      return;
    using X = typename ProjectedView<C, M, E>::projected_type;
    if constexpr (can_use_xdr_size<X>() && has_fixed_size<X>())
      add_fixed<X>(x.size());
    else
      for (const auto &e : x.data_) {
        (*this)(e.*M);
        if (!valid_) [[unlikely]]
          break;
      }
  }

  template<has_custom_serializer X> requires (!is_xdr_type<X>)
  void operator()(const X &x)
  {
    if (valid_)
      xdr_serialize(*this, x);
  }

  [[nodiscard]] XdrStatus<size_t> result() const
  {
    if (!valid_) [[unlikely]]
      return XdrError{XdrErrorCode::kLengthExceeded};
    return size_;
  }
};

} // namespace detail

// Length errors leave the output unchanged. Allocation failures still throw;
// invalid union state is a programmer error. Custom serializers run twice.
// Keep fresh destinations visible through the allocation path.
template<size_t N>
[[nodiscard, gnu::always_inline]] inline XdrStatus<void>
try_serialize_to(Vec<uint8_t, N> *bufp, const is_xdr_serializable auto &...x)
{
  detail::SerializationSizer size{bufp->max_size() - bufp->size()};
  (size(x), ...);
  auto xsize = size.result();
  if (!xsize) [[unlikely]]
    return xsize.error();
  size_t old_size = bufp->size();
  bufp->resize_uninitialized(old_size + *xsize);
  detail::Serializer s{bufp->data() + old_size};
  (s(x), ...);
  return {};
}

[[nodiscard]] inline XdrStatus<Buf>
try_serialize(const is_xdr_serializable auto &...x)
{
  XdrStatus<Buf> ret;
  if (auto status = try_serialize_to(&*ret, x...); !status) [[unlikely]]
    ret = status.error();
  return ret;
}

inline void
serialize_to(Buf *bufp, const is_xdr_serializable auto &x)
{
  if (auto status = try_serialize_to(bufp, x); !status) [[unlikely]]
    throw XdrLengthError("{}", status.error());
}

[[gnu::always_inline]] inline Buf
serialize(const is_xdr_serializable auto &...x)
{
  Buf ret;
  if (auto status = try_serialize_to(&ret, x...); !status) [[unlikely]]
    throw XdrLengthError("{}", status.error());
  return ret;
}

// This is like a BufView, but where it might be safe to read some
// number of bytes beyond the end of the buffer to bufend().
class BufViewEnd : public BufView {
public:
  BufViewEnd(const Buf &b) noexcept
    : BufView(b), bufend_(b.data() + b.capacity())
  {}
  BufViewEnd(BufView b) noexcept : BufView(b), bufend_{data() + size()} {}
  BufViewEnd(BufView b, const uint8_t *be) noexcept : BufView(b), bufend_(be) {}
  BufViewEnd(BufView b, const Buf &container) noexcept
    : BufView(b),
      bufend_(b.data() ? container.data() + container.capacity() : nullptr)
  {
#ifndef NDEBUG
    if (data()) {
      x23assert(data() >= container.data());
      x23assert(data() + size() <= container.data() + container.size());
    }
#endif // !NDEBUG
  }

  const uint8_t *bufend() const noexcept { return bufend_; }

private:
  const uint8_t *bufend_;
};

namespace detail {

// Dummy type representing a set of types
template<typename... T> struct type_sequence {};

// Get the types of all fields in a struct or union, or the elements
// of a vector/array/pointer, represented as a type_sequence.
template<is_xdr_type X>
consteval auto
get_field_types()
{
  using enum XdrCategory;
  if constexpr (is_boxed_leaf<X>)
    return get_field_types<typename X::value_type>();
  else if constexpr (is_xdr_cat<X, kPtr, kVec, kArray>)
    return type_sequence<typename X::value_type>{};
  else if constexpr (is_xdr_cat<X, kStruct>)
    return []<size_t... I>(std::index_sequence<I...>) {
      return type_sequence<std::tuple_element_t<I, X>...>{};
    }(std::make_index_sequence<std::tuple_size_v<X>>{});
  else if constexpr (is_xdr_cat<X, kUnion>) {
    using ops = union_ops<X>;
    return []<size_t... I>(std::index_sequence<I...>) {
      return type_sequence<typename ops::template union_element_t<I>...>{};
    }(std::make_index_sequence<ops::union_size>{});
  }
  else
    return type_sequence<>{};
}

// True if an instance of Inner can be found anywhere inside an Outer
// or, recursively, inside any field of Outer.
template<is_xdr_type Outer, is_xdr_type Inner = Outer, typename... Stop>
consteval bool
xdr_contains()
{
  // Prevent infinite recursion
  if constexpr (is_one_of<Outer, Stop...>)
    return false;
  else
    return []<typename... T>(type_sequence<T...>) {
      if constexpr (is_one_of<Inner, T...>)
        return true;
      else
        return (xdr_contains<T, Inner, Stop..., Outer>() || ...);
    }(get_field_types<Outer>());
}

template<is_xdr_type X, typename... Stop>
consteval bool
xdr_contains_recursive()
{
  if constexpr (is_one_of<X, Stop...>)
    return true;
  else
    return []<typename... T>(type_sequence<T...>) {
      return (xdr_contains_recursive<T, Stop..., X>() || ...);
    }(get_field_types<X>());
}

} // namespace detail

// True if type X is an XDR struct or union that contains itself
// recursively.
template<typename X>
concept is_recursive_xdr =
    is_xdr_cat<X, XdrCategory::kStruct, XdrCategory::kUnion> &&
    detail::xdr_contains<X>();

template<typename X>
concept contains_recursive_xdr =
    is_xdr_type<X> && detail::xdr_contains_recursive<X>();

// Default maximum nesting depth of recursive structs/unions during decoding.
// Non-recursive wrappers do not count. Override per call when needed; changes
// to this process-wide default must not race with deserialization.
extern size_t deserialization_recursion_limit;

// Specialize for a vector, string or opaque type to bound its length at decode
// time by a runtime value: the length prefix is checked against max_len()
// before anything is allocated.  Key it on a type no other field shares, and
// make sure every translation unit decoding that type sees the
// specialization.
//
//   template<> struct x23::decode_limits<x23::XdrVec<Token>> {
//     static std::uint32_t max_len();
//   };
template<typename X> struct decode_limits {};

namespace detail {

struct DeserializationRecursionChecker {
  size_t recursion_limit_;
  XdrStatus<void> recurse(this auto &&self)
  {
    if (!self.recursion_limit_) [[unlikely]]
      return self.fail(XdrErrorCode::kRecursionLimit);
    --self.recursion_limit_;
    return {};
  }
};

template<bool CheckRecursion>
struct Deserializer
  : public std::conditional_t<CheckRecursion, DeserializationRecursionChecker,
                              std::monostate> {
  const uint8_t *p;
  const uint8_t *const e;  // end of valid input (might read beyond)
  const uint8_t *const ee; // end of buffer (shouldn't read beyond)

  Deserializer(BufViewEnd b, size_t recursion_limit) noexcept
    : Deserializer(b.data(), b.data() + b.size(), b.bufend(), recursion_limit)
  {}
  Deserializer(const uint8_t *p0, const uint8_t *e0, const uint8_t *ee0,
               size_t recursion_limit) noexcept
    : p(p0), e(e0), ee(ee0)
  {
    if constexpr (CheckRecursion)
      this->recursion_limit_ = recursion_limit;
  }

  // Speculative reads can use the readable tail, but success requires all
  // consumed bytes to belong to the logical input.
  XdrStatus<void> check() const
  {
    if (p > e) [[unlikely]] {
      if (p > ee) {
        static const char msg[] = "x23::Deserializer: buffer overrun";
        [[maybe_unused]] size_t r = write(2, msg, sizeof(msg) - 1);
        assert(r == sizeof(msg) - 1);
        std::terminate();
      }
      return XdrError{XdrErrorCode::kTruncated};
    }
    return {};
  }

  XdrStatus<void> need(size_t n) const
  {
    if constexpr (sizeof(size_t) == 4) {
      if (n > PTRDIFF_MAX)
        return XdrError{XdrErrorCode::kLengthExceeded};
    }
    if (e - p < std::ptrdiff_t(n)) [[unlikely]]
      return XdrError{XdrErrorCode::kTruncated};
    return {};
  }

  template<bool Safe> XdrStatus<uint32_t> get32()
  {
    if constexpr (Safe)
      if (auto status = need(4); !status) [[unlikely]]
        return status.error();
    auto ret = getbe<uint32_t>(p);
    p += 4;
    return ret;
  }
  template<bool Safe> XdrStatus<uint64_t> get64()
  {
    if constexpr (Safe)
      if (auto status = need(8); !status) [[unlikely]]
        return status.error();
    auto ret = getbe<uint64_t>(p);
    p += 8;
    return ret;
  }

  template<bool Safe> XdrStatus<void> go(bool &b)
  {
    auto val = get32<Safe>();
    if (!val) [[unlikely]]
      return val.error();
    if (*val > 1) [[unlikely]]
      return fail(XdrErrorCode::kNonCanonical);
    b = *val;
    return {};
  }
  template<bool Safe, is_xdr_cat<XdrCategory::kPrimitive, XdrCategory::kEnum> X>
  XdrStatus<void> go(X &x)
  {
    static_assert(sizeof(x) == 4 || sizeof(x) == 8);
    if constexpr (sizeof(x) == 4) {
      auto val = get32<Safe>();
      if (!val) [[unlikely]]
        return val.error();
      if constexpr (is_xdr_cat<X, XdrCategory::kEnum>)
        x = static_cast<X>(*val);
      else
        x = std::bit_cast<X>(*val);
    }
    else {
      auto val = get64<Safe>();
      if (!val) [[unlikely]]
        return val.error();
      x = std::bit_cast<X>(*val);
    }
    return {};
  }

  XdrStatus<void> check_trailing_zeros(size_t rem) const
  {
    constexpr auto swaple = [](uint32_t v) consteval -> uint32_t {
      return std::endian::native == std::endian::little ? std::byteswap(v) : v;
    };
    constexpr std::array<uint32_t, 4> masks{swaple(0), swaple(0xffffff),
                                            swaple(0xffff), swaple(0xff)};
    uint32_t w;
    std::memcpy(&w, p - 4, 4);
    if (w & masks[rem]) [[unlikely]]
      return fail(XdrErrorCode::kNonCanonical);
    return {};
  }
  template<bool Safe, is_xdr_cat<XdrCategory::kOpaqueArray> X>
  XdrStatus<void> go(X &x)
  {
    constexpr size_t size = std::tuple_size_v<X>, rem = size % 4;
    if constexpr (rem == 0) {
      if constexpr (Safe)
        if (auto status = need(x.size()); !status) [[unlikely]]
          return status;
      if constexpr (size > 0) {
        memcpy(x.data(), p, size);
        p += size;
      }
    }
    else {
      constexpr size_t binlen = (x.size() + 3UZ) & ~3UZ;
      static_assert(binlen > 0);
      if constexpr (Safe)
        if (auto status = need(binlen); !status) [[unlikely]]
          return status;
      memcpy(x.data(), p, size);
      p += binlen;
      return check_trailing_zeros(rem);
    }
    return {};
  }
  template<bool Safe,
           is_xdr_cat<XdrCategory::kString, XdrCategory::kOpaqueVec> X>
  XdrStatus<void> go(X &x)
  {
    auto count = get32<Safe>();
    if (!count) [[unlikely]]
      return count.error();
    uint32_t size = *count;
    if (auto status = check_length(x, size); !status) [[unlikely]]
      return status;
    size_t rem = size % 4;
    if (rem == 0) {
      if constexpr (Safe)
        if (auto status = need(size); !status) [[unlikely]]
          return status;
      if constexpr (requires { x.resize_uninitialized(size); }) {
        x.resize_uninitialized(size);
        if (size) {
          memcpy(x.data(), p, size);
          p += size;
        }
      }
      else {
        static_assert(!requires { x.resize_uninitialized(size); } &&
                      is_xdr_cat<X, XdrCategory::kOpaqueVec>);
        x = X(p, size);
        if (size)
          p += size;
      }
    }
    else {
      std::size_t binlen = (size + 3UZ) & ~3UZ;
      if constexpr (Safe)
        if (auto status = need(binlen); !status) [[unlikely]]
          return status;
      if constexpr (requires { x.resize_uninitialized(size); }) {
        x.resize_uninitialized(size);
        memcpy(x.data(), p, size);
      }
      else {
        static_assert(!requires { x.resize_uninitialized(size); } &&
                      is_xdr_cat<X, XdrCategory::kOpaqueVec>);
        x = X(p, size);
      }
      p += binlen;
      return check_trailing_zeros(rem);
    }
    return {};
  }

  // Reject the count before allocating or changing the destination.
  template<typename X>
  XdrStatus<void> check_length(const X &x, size_t size) const
  {
    if (size > x.max_size()) [[unlikely]]
      return fail(XdrErrorCode::kLengthExceeded);
    if constexpr (requires { decode_limits<X>::max_len(); })
      if (size > decode_limits<X>::max_len()) [[unlikely]]
        return fail(XdrErrorCode::kLengthExceeded);
    return {};
  }

  bool unsafe_ok(SizeBounds b) const { return ee - p >= ptrdiff_t(b.max_); }

  template<bool Safe, is_xdr_cat<XdrCategory::kArray> X>
  XdrStatus<void> go(X &x)
  {
    if (!Safe || unsafe_ok(xdr_size_bounds<X>())) {
      for (auto &e : x)
        if (auto status = go<false>(e); !status) [[unlikely]]
          return status;
    }
    else {
      for (auto &e : x)
        if (auto status = go<true>(e); !status) [[unlikely]]
          return status;
    }
    return {};
  }

  template<bool Safe, is_xdr_cat<XdrCategory::kVec> X> XdrStatus<void> go(X &x)
  {
    auto count = get32<Safe>();
    if (!count) [[unlikely]]
      return count.error();
    size_t size = *count;
    if (auto status = check_length(x, size); !status) [[unlikely]]
      return status;
    x.resize(0);
    // Don't let bad input exhaust memory, but 64kB usually enough.
    x.reserve(
        std::min<uint32_t>(size, 0x1'0000 / sizeof(typename X::value_type)));
    if (!Safe ||
        unsafe_ok(xdr_size_bounds<typename X::value_type>().zero_to(size))) {
      for (; size; --size) {
        x.resize_uninitialized(x.size() + 1);
        if (auto status = go<false>(x.back()); !status) [[unlikely]]
          return status;
      }
    }
    else {
      for (; size; --size) {
        x.resize_uninitialized(x.size() + 1);
        if (auto status = go<true>(x.back()); !status) [[unlikely]]
          return status;
      }
    }
    return {};
  }
  template<bool Safe, is_xdr_cat<XdrCategory::kPtr> X> XdrStatus<void> go(X &x)
  {
    bool b;
    if (auto status = go<Safe>(b); !status) [[unlikely]]
      return status;
    x.resize(b);
    if (b)
      return go<Safe>(*x);
    return {};
  }

  template<bool Safe, typename T> requires is_boxed_leaf<Box<T>>
  XdrStatus<void> go(Box<T> &b)
  {
    return go<Safe>(*b);
  }

  template<bool Safe, is_xdr_struct X> XdrStatus<void> go(X &x)
  {
    constexpr SizeBounds kSB = xdr_size_bounds<X>();
    if constexpr (std::tuple_size_v<X> == 0)
      return {};
    else {
      if constexpr (CheckRecursion && is_recursive_xdr<X>)
        if (auto status = this->recurse(); !status) [[unlikely]]
          return status;
      XdrStatus<void> status;
      if (!Safe || unsafe_ok(kSB))
        visit_fields(
            [this, &status](auto &field) {
              if (status)
                status = this->go<false>(field);
            },
            x);
      else if constexpr (kSB.min_ <
                         xdr_size_bounds<std::tuple_element_t<0, X>>().max_)
        visit_fields(
            [this, &status](auto &field) {
              if (status)
                status = this->go<true>(field);
            },
            x);
      // If we are Safe, but the minimum size of the whole structure is
      // greater than the maximum size of field 0, then we might as well
      // check once against the minimum size of the structure and then
      // unmarshal the first few fields unsafely.  That optimizes the
      // case of a structure that starts with a bunch of integers and
      // ends with a vector, like call_body.
      else if (ee - p < ptrdiff_t(kSB.min_))
        return XdrError{XdrErrorCode::kTruncated};
      else {
        constexpr auto kUF = first_unsafe_field<X>(kSB.min_);
        [this, &x, &status]<size_t... I>(std::index_sequence<I...>) {
          ((status = this->go<(I >= kUF)>(get<I>(x))) && ...);
        }(std::make_index_sequence<std::tuple_size_v<X>>{});
      }
      if constexpr (CheckRecursion && is_recursive_xdr<X>)
        this->recursion_limit_++;
      return status;
    }
  }
  template<bool Safe, is_xdr_union X> XdrStatus<void> go(X &x)
  {
    if constexpr (CheckRecursion && is_recursive_xdr<X>)
      if (auto status = this->recurse(); !status) [[unlikely]]
        return status;
    using ops = union_ops<X>;
    typename ops::discriminant_type d;
    // go(bool&) rejects values other than 0 and 1; a static_cast would
    // collapse every nonzero value to true.
    if constexpr (std::is_same_v<decltype(d), bool>) {
      if (auto status = go<Safe>(d); !status) [[unlikely]]
        return status;
    }
    else {
      auto val = get32<Safe>();
      if (!val) [[unlikely]]
        return val.error();
      d = static_cast<decltype(d)>(*val);
    }
    union_set_discriminant(x, d);
    if (ops::index(x) == -1) [[unlikely]]
      return fail(XdrErrorCode::kBadDiscriminant);
    auto status =
        union_visit_arm([this](auto &arm) { return this->go<Safe>(arm); }, x,
                        XdrStatus<void>{});
    if constexpr (CheckRecursion && is_recursive_xdr<X>)
      this->recursion_limit_++;
    return status;
  }

  XdrError fail(XdrErrorCode code) const
  {
    // Errors in speculative tail bytes must be reported as truncation.
    if (auto status = check(); !status)
      return status.error();
    return XdrError{code};
  }
};

} // namespace detail

// The destination may be partially updated on failure. Invalid input returns
// an error; allocation failures still propagate from the destination's storage.
template<is_xdr_type Xout>
[[nodiscard]] inline XdrStatus<size_t>
try_deserialize_from(Xout *out, BufViewEnd buf,
                     size_t recursion_limit = deserialization_recursion_limit)
{
  detail::Deserializer<contains_recursive_xdr<Xout>> d(buf, recursion_limit);
  if (auto status = d.template go<true>(*out); !status) [[unlikely]]
    return status.error();
  if (auto status = d.check(); !status) [[unlikely]]
    return status.error();
  return d.p - buf.data();
}

template<is_xdr_type Xout>
[[nodiscard]] inline XdrStatus<void>
try_deserialize(Xout *out, BufViewEnd buf,
                size_t recursion_limit = deserialization_recursion_limit)
{
  if (buf.size() % 4)
    return XdrError{XdrErrorCode::kNonCanonical};
  auto used = try_deserialize_from(out, buf, recursion_limit);
  if (!used) [[unlikely]]
    return used.error();
  if (*used != buf.size())
    return XdrError{XdrErrorCode::kTrailingData};
  return {};
}

template<is_xdr_type Xout>
size_t
deserialize_from(Xout *out, BufViewEnd buf,
                 size_t recursion_limit = deserialization_recursion_limit)
{
  auto result = try_deserialize_from(out, buf, recursion_limit);
  if (!result) {
    if (result.error() == XdrErrorCode::kRecursionLimit)
      throw XdrBadInput("x23::Deserializer: exceeded recursion limit of {}",
                        recursion_limit);
    throw XdrBadInput("x23::Deserializer: {}", result.error());
  }
  return *result;
}

template<is_xdr_type Xout>
inline void
deserialize(Xout *out, BufViewEnd buf,
            size_t recursion_limit = deserialization_recursion_limit)
{
  if (auto result = try_deserialize(out, buf, recursion_limit); !result) {
    if (result.error() == XdrErrorCode::kRecursionLimit)
      throw XdrBadInput("x23::Deserializer: exceeded recursion limit of {}",
                        recursion_limit);
    throw XdrBadInput("x23::Deserializer: {}", result.error());
  }
}

} // namespace x23
