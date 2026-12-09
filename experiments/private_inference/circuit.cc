// Clear-bit execution and exact gate census of the private inference circuit.
// Keep secret values inside EMP integers, including LUT addresses and tokens.
#include "backend.h"
#include "emp-tool/circuits/signed_int.h"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using inference::Context;
Context ctx;

template<int N> using Int = emp::Int_T<Context, N>;
using Wide = Int<64>;
using Word = Int<16>;
using Vector = std::vector<Word>;
template<int N>
Int<N>
constant(int64_t v)
{
  return Int<N>::constant(ctx, v);
}

// Input contains only the pinned, public, integer model representation.
struct Reader {
  std::ifstream in;
  int positions = 8;
  explicit Reader(const char *path) : in(path, std::ios::binary)
  {
    char magic[8];
    if (!in.read(magic, 8))
      throw std::runtime_error("short integer model");
    if (std::string_view(magic, 8) == "GH2PC002") {
      positions = number();
      if (positions < 5 || positions > 512)
        throw std::runtime_error("invalid model context length");
    }
    else if (std::string_view(magic, 8) != "GH2PC001")
      throw std::runtime_error("invalid integer model");
  }
  int32_t number()
  {
    unsigned char b[4];
    if (!in.read(reinterpret_cast<char *>(b), 4))
      throw std::runtime_error("short model");
    uint32_t n = uint32_t(b[0]) | (uint32_t(b[1]) << 8) |
                 (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
    return std::bit_cast<int32_t>(n);
  }
  std::vector<int32_t> numbers(size_t n)
  {
    std::vector<int32_t> result(n);
    for (auto &v : result)
      v = number();
    return result;
  }
};

template<int N>
Int<N>
scaled(const Int<N> &x, int coefficient)
{
  auto sum = constant<N>(0);
  for (unsigned bits = std::abs(coefficient); bits; bits &= bits - 1)
    sum = sum + (x << std::countr_zero(bits));
  return coefficient < 0 ? -sum : sum;
}

template<int N>
Int<N>
rounded_shift(Int<N> x, int bits)
{
  return bits ? (x + constant<N>(int64_t(1) << (bits - 1))) >> bits : x;
}

template<int N>
Int<N>
clamp(Int<N> x, int lo, int hi)
{
  auto low = constant<N>(lo), high = constant<N>(hi);
  return x.select(x < low, low).select(x > high, high);
}
template<int N>
Word
narrow(Int<N> x)
{
  return clamp(x, -32768, 32767).template trunc<16>();
}

struct Matrix {
  int rows, cols, shift;
  std::vector<int32_t> weights;
  Matrix(Reader &r, int rows, int cols)
    : rows(rows), cols(cols), shift(r.number()), weights(r.numbers(rows * cols))
  {
    if (shift < 0 || shift > 22 ||
        !std::all_of(weights.begin(), weights.end(),
                     [](int w) { return w >= -127 && w <= 127; }))
      throw std::runtime_error("invalid quantization");
  }
  Vector apply(const Vector &xs) const
  {
    Vector result(rows);
    // A column uses one private activation with many public weights. Compute
    // each magnitude once; accumulate negative weights by subtraction.
    std::vector<Int<32>> sums(rows, constant<32>(0));
    for (int col = 0; col < cols; ++col) {
      std::array<Int<32>, 128> products;
      std::array<bool, 128> computed{};
      for (int row = 0; row < rows; ++row) {
        const int weight = weights[row * cols + col];
        if (!weight)
          continue;
        const int magnitude = std::abs(weight);
        if (!computed[magnitude]) {
          products[magnitude] = scaled(xs[col].sext<32>(), magnitude);
          computed[magnitude] = true;
        }
        sums[row] = weight > 0 ? sums[row] + products[magnitude]
                               : sums[row] - products[magnitude];
      }
    }
    for (int row = 0; row < rows; ++row)
      result[row] = narrow(rounded_shift(sums[row], shift));
    return result;
  }
};

// Restoring, fixed-iteration square root for positive inputs below 2^52.
Wide
isqrt(Wide value)
{
  auto root = constant<64>(0);
  for (int i = 50; i >= 0; i -= 2) {
    auto bit = constant<64>(int64_t(1) << i);
    auto trial = root + bit;
    auto take = value >= trial;
    value = value.select(take, value - trial);
    root = (root >> 1).select(take, (root >> 1) + bit);
  }
  return root;
}

// Convert EMP's signed truncating quotient into round-to-nearest, ties up.
// For a negative numerator use -(((-n) + (d-1)/2) / d).
Wide
divide_round(Wide n, Wide d)
{
  const auto neg = n[63];
  auto magnitude = n.select(neg, -n);
  auto bias = (d >> 1).select(neg, (d - constant<64>(1)) >> 1);
  auto q = (magnitude + bias) / d;
  return q.select(neg, -q);
}

Vector
rms(const Vector &x, const std::vector<int32_t> &weights)
{
  auto sum = constant<64>(0);
  for (auto v : x) {
    auto e = v.sext<32>();
    sum = sum + (e * e).sext<64>();
  }
  auto root = isqrt(((sum >> 6) + constant<64>(10)) << 20);
  Vector result;
  for (size_t i = 0; i < x.size(); ++i)
    result.push_back(
        narrow(divide_round(scaled(x[i].sext<64>(), weights[i]) << 10, root)));
  return result;
}

// A reduced binary decision diagram for a public lookup table. An edge's
// low bit complements the selected value. Only public table entries determine
// the graph. Every invocation evaluates all its nodes in the same order.
template<int N> class Lookup {
  struct Node {
    unsigned bit, low, high;
  };
  std::vector<Node> nodes;
  std::array<unsigned, N> outputs{};

public:
  Lookup(const std::vector<int32_t> &table, unsigned count, unsigned offset = 0,
         unsigned stride = 1)
  {
    unsigned size = std::bit_ceil(count);
    std::vector<unsigned> edges(size * N);
    for (unsigned i = 0; i < size; ++i) {
      auto value = static_cast<uint32_t>(
          table.at(offset + stride * std::min(i, count - 1)));
      for (int j = 0; j < N; ++j)
        edges[i * N + j] = (value >> j) & 1U;
    }
    for (unsigned bit = 0; size > 1; ++bit, size /= 2) {
      std::map<std::pair<unsigned, unsigned>, unsigned> ids;
      for (unsigned i = 0; i < size / 2; ++i)
        for (int j = 0; j < N; ++j) {
          auto low = edges[2 * i * N + j], high = edges[(2 * i + 1) * N + j];
          unsigned sign = low & 1U;
          if (low != high) {
            auto [it, added] = ids.try_emplace({low ^ sign, high ^ sign},
                                               2 * (nodes.size() + 1));
            if (added)
              nodes.push_back({bit, low ^ sign, high ^ sign});
            low = it->second ^ sign;
          }
          edges[i * N + j] = low;
        }
    }
    std::copy_n(edges.begin(), N, outputs.begin());
  }
  template<int M> Int<N> operator()(const Int<M> &index) const
  {
    std::vector<inference::Wire> values;
    values.reserve(nodes.size() + 1);
    values.emplace_back(false);
    auto value = [&](unsigned edge) {
      return edge & 1U ? ctx.not_gate(values[edge / 2]) : values[edge / 2];
    };
    for (auto node : nodes) {
      auto low = value(node.low);
      auto const &select = index.w[node.bit];
      if (node.high == (node.low ^ 1U))
        values.push_back(ctx.xor_gate(low, select));
      else {
        auto diff = ctx.xor_gate(low, value(node.high));
        values.push_back(ctx.xor_gate(low, ctx.and_gate(select, diff)));
      }
    }
    auto out = constant<N>(0);
    for (int j = 0; j < N; ++j)
      out.w[j] = value(outputs[j]);
    return out;
  }
};

void
rotate(Vector &v, int pos, const std::vector<int32_t> &cos,
       const std::vector<int32_t> &sin)
{
  for (size_t i = 0; i < v.size(); i += 2) {
    const int j = 4 * pos + (i % 8) / 2;
    auto a = v[i].sext<32>(), b = v[i + 1].sext<32>();
    v[i] = narrow(rounded_shift(scaled(a, cos[j]) - scaled(b, sin[j]), 10));
    v[i + 1] = narrow(rounded_shift(scaled(a, sin[j]) + scaled(b, cos[j]), 10));
  }
}

struct Layer {
  std::vector<int32_t> att_norm;
  Matrix q, k, v, o;
  std::vector<int32_t> ff_norm;
  Matrix w1, w2, w3;
  std::vector<Vector> keys, values;
  explicit Layer(Reader &r)
    : att_norm(r.numbers(64)), q(r, 64, 64), k(r, 32, 64), v(r, 32, 64),
      o(r, 64, 64), ff_norm(r.numbers(64)), w1(r, 172, 64), w2(r, 64, 172),
      w3(r, 172, 64)
  {}
};

Vector
attention(const Vector &q, const Layer &l, const Lookup<32> &exp)
{
  Vector out;
  for (int head = 0; head < 8; ++head) {
    const int start = (head / 2) * 8;
    std::vector<Wide> dots;
    for (const auto &keys : l.keys) {
      auto sum = constant<64>(0);
      for (int j = 0; j < 8; ++j)
        sum = sum + (q[head * 8 + j].sext<32>() * keys[start + j].sext<32>())
                        .sext<64>();
      dots.push_back(sum);
    }
    auto maximum = dots.front();
    for (size_t t = 1; t < dots.size(); ++t)
      maximum = maximum.select(dots[t] > maximum, dots[t]);
    std::vector<Int<32>> probabilities;
    auto total = constant<64>(0);
    for (auto dot : dots) {
      auto i = clamp(rounded_shift(scaled(maximum - dot, 370728), 34), 0, 1024);
      auto p = exp(i);
      probabilities.push_back(p);
      total = total + p.sext<64>();
    }
    for (int j = 0; j < 8; ++j) {
      auto sum = constant<64>(0);
      for (size_t t = 0; t < dots.size(); ++t)
        sum = sum +
              probabilities[t].sext<64>() * l.values[t][start + j].sext<64>();
      out.push_back(narrow(divide_round(sum, total)));
    }
  }
  return out;
}

void
residual(Vector &x, const Vector &y)
{
  for (size_t i = 0; i < x.size(); ++i)
    x[i] = narrow(x[i].sext<32>() + y[i].sext<32>());
}

int
clear_id(Word id)
{
  int n = 0;
  for (int i = 0; i < 9; ++i)
    n |= int(ctx.decode(id.w[i])) << i;
  return n;
}

void
generate(Reader &r, char **ids)
{
  auto embedding = r.numbers(512 * 64), cos = r.numbers(4 * r.positions),
       sin = r.numbers(4 * r.positions);
  std::vector<Layer> layers;
  for (int i = 0; i < 5; ++i)
    layers.emplace_back(r);
  auto final_norm = r.numbers(64);
  Matrix output(r, 512, 64);
  const Lookup<32> exp(r.numbers(1025), 1025);
  const Lookup<16> silu(r.numbers(4097), 4097);
  std::vector<Lookup<16>> embeddings;
  for (int i = 0; i < 64; ++i)
    embeddings.emplace_back(embedding, 512, i, 64);
  if (r.in.peek() != std::ifstream::traits_type::eof())
    throw std::runtime_error("trailing data");

  std::vector<Word> tokens{constant<16>(1)};
  for (int i = 0; i < 4; ++i) {
    const auto num = std::stoi(ids[i]);
    if (num < 0 || num >= 512)
      throw std::runtime_error("invalid token ID");
    auto token = constant<16>(num);
    for (int bit = 0; bit < 9; ++bit)
      token.w[bit] = ctx.input((num >> bit) & 1); // private input wires
    tokens.push_back(token);
  }
  for (int pos = 0; pos < r.positions; ++pos) {
    Vector x;
    for (int i = 0; i < 64; ++i)
      x.push_back(embeddings[i](tokens[pos]));
    for (auto &l : layers) {
      auto a = rms(x, l.att_norm), k = l.k.apply(a);
      rotate(k, pos, cos, sin);
      l.keys.push_back(k);
      l.values.push_back(l.v.apply(a));
      // Before the first prediction, later positions consume only the final
      // layer's cached keys and values for this position.
      if (pos < 4 && &l == &layers.back())
        continue;
      auto q = l.q.apply(a);
      rotate(q, pos, cos, sin);
      residual(x, l.o.apply(attention(q, l, exp)));
      auto f = rms(x, l.ff_norm), gate = l.w1.apply(f), value = l.w3.apply(f);
      for (int i = 0; i < 172; ++i) {
        auto index = clamp(rounded_shift(gate[i].sext<32>(), 4), -2048, 2048) +
                     constant<32>(2048);
        auto act = silu(index);
        value[i] =
            narrow(rounded_shift(act.sext<32>() * value[i].sext<32>(), 10));
      }
      residual(x, l.w2.apply(value));
    }
    if (pos >= 4) {
      auto scores = output.apply(rms(x, final_norm));
      auto best = scores[0], id = constant<16>(0);
      for (int i = 1; i < 512; ++i) {
        auto take = scores[i] > best;
        id = id.select(take, constant<16>(i));
        best = best.select(take, scores[i]);
      }
      tokens.push_back(id);
    }
  }
  for (size_t i = 5; i < tokens.size(); ++i) {
    int id = clear_id(tokens[i]);
    if (!ctx.packet)
      std::cout << id << " ";
  }
  std::cout << "\nAND " << ctx.ands << " XOR " << ctx.xors << " table_bytes "
            << ctx.ands * 32 << " peak_live_labels " << inference::arena.peak
            << "\n";
}
} // namespace

int
main(int argc, char **argv)
{
  if (argc == 4 && std::string_view(argv[2]) == "--build-schedule") {
    Reader r(argv[1]);
    inference::Wiring wiring(argv[3], r.positions > 8);
    ctx.wiring = &wiring;
    ctx.start(false);
    char dummy[] = "0";
    std::array<char *, 4> ids{dummy, dummy, dummy, dummy};
    generate(r, ids.data());
    wiring.finish();
    return 0;
  }
  if (argc == 4 && (std::string_view(argv[2]) == "--export" ||
                    std::string_view(argv[2]) == "--export-shared")) {
    std::array<std::string, 4> input;
    std::array<char *, 4> ids;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (!(std::cin >> input[i]))
        return 2;
      ids[i] = input[i].data();
    }
    Reader r(argv[1]);
    inference::Transcript packet(argv[3],
                                 std::string_view(argv[2]) == "--export-shared",
                                 r.positions > 8);
    ctx.packet = &packet;
    ctx.start(true);
    generate(r, ids.data());
    packet.finish();
    return 0;
  }
  if (argc != 6 && !(argc == 7 && std::string_view(argv[6]) == "--garble")) {
    std::cerr << "usage: inference_circuit MODEL t0 t1 t2 t3 [--garble]\n"
                 "       inference_circuit MODEL --export NEW_DIRECTORY "
                 "(reads four token IDs from stdin)\n";
    return 2;
  }
  ctx.start(argc == 7);
  Reader r(argv[1]);
  generate(r, argv + 2);
}
