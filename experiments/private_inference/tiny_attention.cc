// Fixed four-position hard causal attention. The query (last token) indexes
// the public QK score matrix, and ties select the most recent value. The
// learned categorical output head consumes the residual and attended token.
#include "backend.h"
#include "emp-tool/circuits/signed_int.h"
#include <array>
#include <fstream>
#include <iostream>

namespace {
using Ctx = inference::Context;
using Token = emp::Int_T<Ctx, 4>; // positive 3-bit token or attention score
using Table = std::array<unsigned char, 64>;

Token
lookup(Ctx &ctx, const Table &weights, const Token &row, const Token &col)
{
  std::array<Token, 64> tree;
  for (size_t i = 0; i < tree.size(); ++i)
    tree[i] = Token::constant(ctx, weights[i]);
  for (int bit = 0, n = 64; n > 1; ++bit, n /= 2) {
    auto sel = bit < 3 ? col[bit] : row[bit - 3];
    for (int i = 0; i < n / 2; ++i)
      tree[i] = tree[2 * i].select(sel, tree[2 * i + 1]);
  }
  return tree[0];
}
} // namespace

int
main(int argc, char **argv)
{
  if (argc != 3)
    return 2;
  std::ifstream model(argv[1], std::ios::binary);
  Table scores, head;
  for (auto table : {&scores, &head}) {
    if (!model.read(reinterpret_cast<char *>(table->data()), table->size()) ||
        *std::max_element(table->begin(), table->end()) > 7)
      return 2;
  }
  if (model.peek() != EOF)
    return 2;
  inference::Transcript packet(argv[2]);
  Ctx ctx;
  ctx.packet = &packet;
  ctx.start(true);
  std::vector<Token> tokens;
  for (int pos = 0; pos < 4; ++pos) {
    int id;
    if (!(std::cin >> id) || id < 0 || id > 7)
      return 2;
    auto t = Token::constant(ctx, 0);
    for (int bit = 0; bit < 3; ++bit)
      t.w[bit] = ctx.input((id >> bit) & 1);
    tokens.push_back(t);
  }
  for (int pos = 3; pos < 7; ++pos) {
    auto query = tokens[pos], value = query;
    auto best = lookup(ctx, scores, query, value);
    for (int j = pos - 1; j >= pos - 3; --j) {
      auto score = lookup(ctx, scores, query, tokens[j]);
      auto take = score > best;
      value = value.select(take, tokens[j]);
      best = best.select(take, score);
    }
    tokens.push_back(lookup(ctx, head, query, value));
  }
  for (int pos = 4; pos < 8; ++pos)
    for (int bit = 0; bit < 3; ++bit)
      ctx.decode(tokens[pos].w[bit]);
  packet.finish();
  std::cout << ctx.ands << " ANDs, " << ctx.xors << " XORs, "
            << inference::arena.peak << " live registers\n";
}
