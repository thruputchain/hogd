// Uses the devnode process fixture so the wallet/garbler and the validator
// have separate address spaces. Every transition is signed, committed and
// checked against the indexer receipt before the next call is submitted.
TEST(HogDevnode, PrivateInferenceBulk)
{
  const char *session = std::getenv("PRIVATE_INFERENCE_SESSION");
  if (!session)
    GTEST_SKIP() << "set PRIVATE_INFERENCE_SESSION to a packed session";
  const std::filesystem::path dir(session);
  auto manifest = write_test_bootstrap_manifest(
      bootstrap_manifest_json(1, "thruput-dev-accounts", "1000000000000000",
                              false,
                              encode_base58(private_inference::kNetwork)));
  Defer cleanup([&] { std::filesystem::remove(manifest); });
  auto process =
      HogDevnodeProcess::start({"--bootstrap-manifest", manifest.string(),
                                "--network-config", "max_calldata_len=1600000",
                                "--network-config", "max_bytestring_len=4096"});
  auto ready = process.wait_for_readiness();
  ASSERT_EQ(readiness_network_hash(ready), private_inference::kNetwork);
  auto scheduler = create_client<SchedulerCoord1>(ready.scheduler.host,
                                                  ready.scheduler.port, true)()
                       .value();
  auto reader = create_client<IndexerBlockExplorer1>(ready.indexer.host,
                                                     ready.indexer.port, true)()
                    .value();
  using Wallet = ContractTraitMeta<default_wallet::DefaultWallet>;
  using Token = ContractTraitMeta<itc_erc20::ERC20>;
  auto signing = derive_bootstrap_account_keypair("thruput-dev-accounts", 1);
  auto wallet = build_local_bootstrap_account_artifact(fixture_config(1))
                    .accounts[1]
                    .address;
  uint64_t txnonce = 0, gas = 0;
  auto send = [&](ContractAddress target, ContractEntrypointID method,
                  Calldata data) {
    SCOPED_TRACE(std::format("signed transaction {}", txnonce));
    auto calldata = Wallet::make_calldata<u8"execute">(
        x23::Vec<x23::Vec<uint8_t, UINT32_MAX>, 16>{},
        x23::Vec<default_wallet::WalletCall, UINT32_MAX>{
            default_wallet::WalletCall{.target = target,
                                       .entrypoint = method,
                                       .gas_limit = 500'000'000,
                                       .calldata = std::move(data)}});
    auto signed_tx = sign_transaction(
        Transaction{.invocation =
                        Invocation{.invoked_address = wallet,
                                   .entrypoint =
                                       Wallet::entrypoint<u8"execute">(),
                                   .gas_limit = 900'000'000,
                                   .calldata = std::move(calldata)},
                    .uniquifier =
                        Uniquifier{.block_expiry_height =
                                       std::numeric_limits<BlockHeight>::max(),
                                   .nonce = txnonce++},
                    .auth_claim = native_account_auth_claim()},
        signing, private_inference::kNetwork);
    auto hash = sha256(signed_tx.tx);
    if (submit_and_commit(scheduler,
                          SignedTransactionBatch{std::move(signed_tx)}) !=
        TransactionHashBatch{hash})
      throw std::runtime_error(
          std::format("submission failed at transaction {}", txnonce));
    const auto deadline = std::chrono::steady_clock::now() + kIndexPollTimeout;
    do {
      auto result = reader.get_transaction_info(hash)();
      if (result.outcome() == TxInfoOutcome::TxInfoFound) {
        auto const &e = result.info().events;
        if (e.exec_result != ExecResult::ExecResultOK ||
            e.root_output.status_code() != InvocationFrameStatusCode::Return)
          throw std::runtime_error(std::format("transaction {} failed: {}",
                                               txnonce,
                                               x23::show(e.root_output)));
        gas += e.gas_consumed;
        using Outputs = Wallet::return_t<u8"execute">::ok_type;
        Outputs outputs;
        if (!x23::deserialize_cxs(&outputs, e.root_output.return_buffer()) ||
            outputs.size() != 1)
          throw std::runtime_error("invalid wallet output");
        return std::move(outputs.front());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("receipt timeout");
  };
  send(kNativeTokenContractAddress, Token::entrypoint<u8"transfer">(),
       Token::make_calldata<u8"transfer">(private_inference::kAddress,
                                          make_erc20_amount(100'000'000'000)));
  auto call = [&](uint64_t op, auto const &payload) {
    Calldata bytes(8, 0); // session zero on a fresh test chain
    bytes.append_range(payload);
    return send(private_inference::kAddress, entrypoint_from_method_id(op),
                std::move(bytes));
  };
  call(1, read_file(dir / "bulk.open"));
  std::ifstream input(dir / "bulk.calls", std::ios::binary);
  if (!input)
    throw std::runtime_error("bulk packet missing");
  uint32_t frames = 0;
  while (input.peek() != EOF) {
    uint32_t n{};
    if (!input.read(reinterpret_cast<char *>(&n), 4) || n <= 32 ||
        n > 1'500'032)
      throw std::runtime_error("invalid bulk frame");
    std::vector<uint8_t> frame(n);
    if (!input.read(reinterpret_cast<char *>(frame.data()), n))
      throw std::runtime_error("short bulk frame");
    call(2, frame);
    ++frames;
    if (frames % 256 == 0)
      std::cerr << "committed " << frames << " bulk evaluations\n";
  }
  auto decoder = read_file(dir / "decoder.private");
  ASSERT_TRUE(decoder.size() == 34 * 12 || decoder.size() == 34 * 36);
  Calldata registers;
  for (size_t i = 0; i < decoder.size(); i += 34) {
    registers.push_back(static_cast<uint8_t>(decoder[i]));
    registers.push_back(static_cast<uint8_t>(decoder[i + 1]));
  }
  auto labels = call(3, registers);
  ASSERT_EQ(labels.size(), registers.size() * 8);
  const size_t width = decoder.size() / (34 * 4);
  std::array<unsigned, 4> tokens{};
  for (size_t bit = 0; bit < 4 * width; ++bit) {
    auto label = labels.data() + 16 * bit;
    auto choices = decoder.data() + 34 * bit + 2;
    if (std::memcmp(label, choices + 16, 16) == 0)
      tokens[bit / width] |= 1u << (bit % width);
    else
      ASSERT_EQ(std::memcmp(label, choices, 16), 0)
          << "invalid label for output bit " << bit;
  }
  call(4, Calldata{});
  std::cerr << std::format(
      "decoded {} {} {} {} from {} committed bulk evaluations, {} gas\n",
      tokens[0], tokens[1], tokens[2], tokens[3], frames, gas);
  expect_clean_exit(process);
}
