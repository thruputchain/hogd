// The client creates the shielded keys. The node gets only signed public
// packets.
struct DemoWallet;
extern "C" DemoWallet *shielded_wallet_new(uint32_t);
extern "C" void shielded_wallet_free(DemoWallet *);
extern "C" size_t shielded_wallet_build(DemoWallet *, uint32_t, const uint8_t *,
                                        uint8_t *);
extern "C" bool shielded_wallet_observe(DemoWallet *, const uint8_t *, size_t);

extern "C" size_t shielded_bench_packet(DemoWallet *, uint32_t, size_t,
                                        const uint8_t *, uint8_t *);

void
run_shielded_pool(unsigned batch_size)
{
  const unsigned account_count = std::max(4u, batch_size + 1);
  auto manifest = write_test_bootstrap_manifest(
      bootstrap_manifest_json(account_count, "thruput-dev-accounts",
                              "1000000000000000", false,
                              encode_base58(shielded_pool::kNetwork)));
  Defer cleanup_manifest([&] { std::filesystem::remove(manifest); });
  auto process =
      HogDevnodeProcess::start({"--bootstrap-manifest", manifest.string(),
                                "--network-config", "max_calldata_len=32768",
                                "--network-config", "max_bytestring_len=4096"});
  auto ready = process.wait_for_readiness();
  ASSERT_EQ(readiness_network_hash(ready), shielded_pool::kNetwork);
  auto scheduler = create_client<SchedulerCoord1>(ready.scheduler.host,
                                                  ready.scheduler.port, true)()
                       .value();
  auto reader = create_client<IndexerBlockExplorer1>(ready.indexer.host,
                                                     ready.indexer.port, true)()
                    .value();
  auto accounts =
      build_local_bootstrap_account_artifact(fixture_config(account_count))
          .accounts;
  auto alice = accounts[1].address;
  // Each recipient receives at a separately funded payout address so
  // replay-cache storage on either submitting wallet cannot affect its free HOG
  // balance.
  auto dave = accounts[3].address;
  auto carol = accounts[4].address;
  std::unique_ptr<DemoWallet, decltype(&shielded_wallet_free)> client(
      shielded_wallet_new(batch_size), shielded_wallet_free);
  auto next = [&](uint32_t step, ContractAddress recipient = {}) {
    Calldata packet(16384);
    const auto size = shielded_wallet_build(client.get(), step,
                                            recipient.data(), packet.data());
    if (!size)
      throw std::runtime_error("wallet could not construct payment");
    packet.resize(size);
    return packet;
  };

  using Wallet = ContractTraitMeta<default_wallet::DefaultWallet>;
  using Token = ContractTraitMeta<itc_erc20::ERC20>;
  uint64_t nonce = 0;
  auto sign_call = [&](unsigned who, ContractAddress target,
                       ContractEntrypointID method, Calldata bytes) {
    auto data = Wallet::make_calldata<u8"execute">(
        x23::Vec<x23::Vec<uint8_t, UINT32_MAX>, 16>{},
        x23::Vec<default_wallet::WalletCall, UINT32_MAX>{
            {.target = target,
             .entrypoint = method,
             .gas_limit = 40'000'000,
             .calldata = std::move(bytes)}});
    return sign_transaction(
        Transaction{
            .invocation = {.invoked_address = accounts[who].address,
                           .entrypoint = Wallet::entrypoint<u8"execute">(),
                           .gas_limit = 50'000'000,
                           .calldata = std::move(data)},
            .uniquifier = {.block_expiry_height = 1000, .nonce = ++nonce},
            .auth_claim = native_account_auth_claim(who)},
        derive_bootstrap_account_keypair("thruput-dev-accounts", who),
        shielded_pool::kNetwork);
  };
  auto receipt = [&](TransactionHash const &hash) -> TxInfo {
    auto until = std::chrono::steady_clock::now() + kIndexPollTimeout;
    do {
      auto result = reader.get_transaction_info(hash)();
      if (result.outcome() == TxInfoOutcome::TxInfoFound)
        return result.info();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < until);
    throw std::runtime_error("missing committed receipt");
  };
  auto expect_transfer = [&](TxEventLog const &log, ContractAddress from,
                             ContractAddress to, uint64_t value) {
    auto expected =
        make_event_from_cxs_struct(native_token_transfer_event_signature(),
                                   TransferEvent{.from_address = from,
                                                 .to_address = to,
                                                 .amount = {0, value}});
    ASSERT_TRUE(expected);
    ASSERT_GT(log.events.size(), 1u);
    auto const &event = log.events[0];
    EXPECT_EQ(event.contract_address, kNativeTokenContractAddress);
    EXPECT_EQ(event.num_topics, 3u);
    EXPECT_TRUE(std::ranges::equal(event.serialized_event, *expected));
  };
  auto observe = [&](TxInfo const &info) {
    Wallet::args_t<u8"execute"> args;
    auto const &indexed = info.tx.signed_tx.tx.invocation.calldata;
    if (!x23::deserialize_cxs(&args, indexed) || std::get<1>(args).size() != 1)
      throw std::runtime_error("invalid indexed wallet call");
    auto const &payment = std::get<1>(args)[0].calldata;
    if (!shielded_wallet_observe(client.get(), payment.data(), payment.size()))
      throw std::runtime_error("wallet rejected indexed payment");
  };
  auto call = [&](unsigned who, ContractAddress target,
                  ContractEntrypointID method, Calldata bytes,
                  bool success = true) {
    auto tx = sign_call(who, target, method, std::move(bytes));
    auto hash = sha256(tx.tx);
    if (submit_and_commit(scheduler, SignedTransactionBatch{std::move(tx)}) !=
        TransactionHashBatch{hash})
      throw std::runtime_error(
          std::format("transaction {} failed admission\n{}", nonce,
                      process.read_remaining_stderr()));
    auto info = receipt(hash);
    const auto &root = info.events.root_output;
    if ((root.status_code() == InvocationFrameStatusCode::Return) != success)
      throw std::runtime_error(
          std::format("unexpected receipt for transaction {}: {}", nonce,
                      x23::show(root)));
    return info;
  };
  auto balance = [&](ContractAddress owner) {
    auto info = call(1, kNativeTokenContractAddress,
                     Token::entrypoint<u8"get_balance_of">(),
                     Token::make_calldata<u8"get_balance_of">(owner));
    Wallet::return_t<u8"execute">::ok_type outputs;
    if (!x23::deserialize_cxs(&outputs,
                              info.events.root_output.return_buffer()) ||
        outputs.size() != 1)
      throw std::runtime_error("invalid wallet return");
    auto const &bytes = outputs[0];
    std::tuple<int64_t, uint64_t> value;
    if (!x23::deserialize_cxs(&value, bytes) || std::get<0>(value) != 0)
      throw std::runtime_error("invalid balance");
    return std::get<1>(value);
  };
  auto submit = [&](unsigned who, Calldata p, bool ok = true) {
    return call(who, shielded_pool::kAddress, entrypoint_from_method_id(1),
                std::move(p), ok);
  };
  // Fund contract storage separately from the test principal.
  call(1, kNativeTokenContractAddress, Token::entrypoint<u8"transfer">(),
       Token::make_calldata<u8"transfer">(shielded_pool::kAddress,
                                          make_erc20_amount(100'000'000'000)));
  // The native token contract owns the allowance row.
  call(1, kNativeTokenContractAddress, Token::entrypoint<u8"transfer">(),
       Token::make_calldata<u8"transfer">(kNativeTokenContractAddress,
                                          make_erc20_amount(100'000'000'000)));
  auto finalize = [&](std::vector<Calldata> const &packets,
                      bool success = true) {
    std::vector<SHA256Hash> hashes;
    for (const auto &p : packets)
      hashes.push_back(sha256(std::span(p)));
    std::ranges::sort(hashes);
    Calldata ids;
    for (const auto &h : hashes)
      ids.append_range(h);
    call(1, shielded_pool::kAddress, entrypoint_from_method_id(2),
         std::move(ids), success);
  };
  if (batch_size) {
#include "experiments/shielded_pool/batch_benchmark.inc"
    expect_clean_exit(process);
    return;
  }
  auto dave_before = balance(dave);
  auto carol_before = balance(carol);
  auto deposit = next(0);
  submit(1, deposit, false); // no token allowance
  call(1, kNativeTokenContractAddress,
       Token::entrypoint<u8"adjust_allowance">(),
       Token::make_calldata<u8"adjust_allowance">(shielded_pool::kAddress,
                                                  make_erc20_amount(10)));
  auto deposited = submit(1, deposit);
  expect_transfer(deposited.events, alice, shielded_pool::kAddress, 10);
  observe(deposited);
  finalize({deposit});
  auto split = next(1);
  auto invalid = split;
  invalid[invalid.size() - 200] ^= 1;
  submit(1, std::move(invalid), false);
  auto paid = submit(1, split);
  ASSERT_FALSE(paid.events.events.empty());
  EXPECT_EQ(paid.events.events.back().contract_address,
            shielded_pool::kAddress);
  observe(paid);
  submit(1, split, false);
  finalize({split});

  // Both wallets prove against exactly the same finalized commitment list.
  auto payment_a = next(2);
  auto payment_b = next(3);
  auto ta = sign_call(1, shielded_pool::kAddress, entrypoint_from_method_id(1),
                      payment_a);
  auto tb = sign_call(2, shielded_pool::kAddress, entrypoint_from_method_id(1),
                      payment_b);
  auto parallel = submit_and_commit(scheduler, SignedTransactionBatch{ta, tb});
  ASSERT_EQ(parallel.size(), 2u);
  ASSERT_TRUE(std::ranges::contains(parallel, sha256(ta.tx)));
  ASSERT_TRUE(std::ranges::contains(parallel, sha256(tb.tx)));
  auto ia = receipt(sha256(ta.tx)), ib = receipt(sha256(tb.tx));
  ASSERT_EQ(ia.height, ib.height);
  for (const auto *info : {&ia, &ib}) {
    ASSERT_EQ(info->events.root_output.status_code(),
              InvocationFrameStatusCode::Return);
    ASSERT_FALSE(info->events.events.empty());
    EXPECT_EQ(info->events.events.back().contract_address,
              shielded_pool::kAddress);
  }
  std::cout << "Independent shielded payments committed at height " << ia.height
            << '\n';
  // Use the order enforced by the batch publisher, independently of proposal
  // order.
  if (sha256(std::span(payment_b)) < sha256(std::span(payment_a)))
    std::swap(ia, ib);
  observe(ia);
  observe(ib);
  auto withdrawal = next(4, dave);
  auto other = next(5, carol);
  submit(2, withdrawal, false); // no published root for these new leaves yet
  finalize({payment_a, payment_a}, false); // rolls back the first consumption
  finalize({payment_a, payment_b});
  finalize({payment_a, payment_b}, false);
  auto redirect = withdrawal;
  std::copy(alice.begin(), alice.end(), redirect.begin());
  submit(2, std::move(redirect), false);
  // Fresh proofs and dummy actions give these withdrawals different packet
  // hashes. Only their real input note (and hence its nullifier) is shared.
  auto competing_withdrawal = next(4, dave);
  ASSERT_NE(withdrawal, competing_withdrawal);
  auto w1 = sign_call(2, shielded_pool::kAddress, entrypoint_from_method_id(1),
                      withdrawal);
  auto w2 = sign_call(1, shielded_pool::kAddress, entrypoint_from_method_id(1),
                      competing_withdrawal);
  auto accepted = submit_and_commit(scheduler, SignedTransactionBatch{w1, w2});
  ASSERT_EQ(accepted.size(), 1u);
  EXPECT_TRUE(accepted[0] == sha256(w1.tx) || accepted[0] == sha256(w2.tx));
  auto payout = receipt(accepted[0]);
  ASSERT_EQ(payout.events.root_output.status_code(),
            InvocationFrameStatusCode::Return);
  expect_transfer(payout.events, shielded_pool::kAddress, dave, 3);
  submit(2, withdrawal, false);
  auto second_payout = submit(1, other);
  expect_transfer(second_payout.events, shielded_pool::kAddress, carol, 7);
  EXPECT_EQ(balance(dave), dave_before + 3);
  EXPECT_EQ(balance(carol), carol_before + 7);
  finalize({accepted[0] == sha256(w1.tx) ? withdrawal : competing_withdrawal,
            other});
  expect_clean_exit(process);
}

TEST(HogDevnode, OrchardShieldedPayment)
{
  run_shielded_pool(0);
}

TEST(HogDevnode, DISABLED_OrchardBatchBenchmark)
{
  for (unsigned size : {1, 2, 4, 8, 16, 32}) {
    SCOPED_TRACE(std::format("batch size {}", size));
    ASSERT_NO_FATAL_FAILURE(run_shielded_pool(size));
  }
}
