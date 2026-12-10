// The devnode and wallet are new for each size. Setup and indexed receipt
// checks are outside the measured submit/propose/commit interval.
using Clock = std::chrono::steady_clock;
auto ms = [](auto elapsed) {
  return std::chrono::duration<double, std::milli>(elapsed).count();
};
auto build = [&](uint32_t phase, size_t i) {
  Calldata packet(16384);
  auto size =
      shielded_bench_packet(client.get(), phase, i,
                            accounts.back().address.data(), packet.data());
  if (!size)
    throw std::runtime_error("benchmark wallet could not build proof");
  packet.resize(size);
  return packet;
};
auto packet_id = [](const Calldata &p) { return sha256(std::span(p)); };
call(1, kNativeTokenContractAddress, Token::entrypoint<u8"adjust_allowance">(),
     Token::make_calldata<u8"adjust_allowance">(shielded_pool::kAddress,
                                                make_erc20_amount(batch_size)));
std::vector<Calldata> deposits;
for (unsigned i = 0; i < batch_size; i += 2) {
  deposits.push_back(build(0, i));
  submit(1, deposits.back());
}
std::ranges::sort(deposits, {}, packet_id);
finalize(deposits);
for (auto const &p : deposits)
  ASSERT_TRUE(shielded_wallet_observe(client.get(), p.data(), p.size()));

std::vector<Calldata> packets;
SignedTransactionBatch payments;
std::vector<SHA256Hash> txids;
double wallet_ms = 0;
for (unsigned i = 0; i < batch_size; ++i) {
  auto start = Clock::now();
  packets.push_back(build(1, i));
  wallet_ms += ms(Clock::now() - start);
  payments.push_back(sign_call(i + 1, shielded_pool::kAddress,
                               entrypoint_from_method_id(1), packets.back()));
  txids.push_back(sha256(payments.back().tx));
}
// Keep submitting only outstanding transactions if a proposal reaches a cap.
size_t first_count = 0;
double first_block_ms = 0, all_blocks_ms = 0;
unsigned payment_blocks = 0;
std::map<SHA256Hash, TxInfo> indexed;
while (!payments.empty()) {
  auto start = Clock::now();
  auto accepted = submit_and_commit(scheduler, payments);
  double elapsed = ms(Clock::now() - start);
  ASSERT_FALSE(accepted.empty()) << process.read_remaining_stderr();
  if (payment_blocks++ == 0) {
    first_count = accepted.size();
    first_block_ms = elapsed;
  }
  all_blocks_ms += elapsed;
  for (const auto &hash : accepted) {
    auto info = receipt(hash);
    ASSERT_EQ(info.events.root_output.status_code(),
              InvocationFrameStatusCode::Return);
    ASSERT_FALSE(info.events.events.empty());
    ASSERT_EQ(info.events.events.back().contract_address,
              shielded_pool::kAddress);
    ASSERT_TRUE(indexed.emplace(hash, std::move(info)).second);
  }
  SignedTransactionBatch remaining;
  for (auto &tx : payments)
    if (!indexed.contains(sha256(tx.tx)))
      remaining.push_back(std::move(tx));
  payments = std::move(remaining);
}
ASSERT_EQ(indexed.size(), batch_size);
std::vector<size_t> order;
for (size_t i = 0; i < packets.size(); ++i)
  order.push_back(i);
std::ranges::sort(order, {}, [&](size_t i) { return packet_id(packets[i]); });
std::vector<double> publication_ms;
BlockHeight last_published{};
for (size_t begin = 0; begin < order.size();
     begin += shielded_pool::kMaxPublicationBundles) {
  Calldata ids;
  auto end =
      std::min(order.size(), begin + shielded_pool::kMaxPublicationBundles);
  for (size_t j = begin; j < end; ++j)
    ids.append_range(packet_id(packets[order[j]]));
  auto tx = sign_call(1, shielded_pool::kAddress, entrypoint_from_method_id(2),
                      std::move(ids));
  auto expected = sha256(tx.tx);
  auto start = Clock::now();
  auto committed =
      submit_and_commit(scheduler, SignedTransactionBatch{std::move(tx)});
  publication_ms.push_back(ms(Clock::now() - start));
  ASSERT_EQ(committed, TransactionHashBatch{expected});
  auto published = receipt(expected);
  ASSERT_EQ(published.events.root_output.status_code(),
            InvocationFrameStatusCode::Return);
  last_published = published.height;
  for (size_t j = begin; j < end; ++j)
    observe(indexed.at(txids[order[j]]));
}
// Probe the recipient at the end of the publication queue outside all block
// timers.
size_t probe = order.back();
auto payout = submit(1, build(2, probe));
expect_transfer(payout.events, shielded_pool::kAddress, accounts.back().address,
                1);
ASSERT_EQ(payout.height, last_published + 1);
std::cout << std::format(
    "BATCH n={} first={} payment_blocks={} first_ms={:.3f} all_ms={:.3f} "
    "wallet_ms={:.3f} publication_ms=",
    batch_size, first_count, payment_blocks, first_block_ms, all_blocks_ms,
    wallet_ms);
for (auto value : publication_ms)
  std::cout << std::format("{:.3f} ", value);
std::cout << "spend_blocks=" << payout.height - indexed.at(txids[probe]).height
          << std::endl;
