// Uses the devnode process fixture so the wallet/garbler and the validator
// have separate address spaces. Every transition is signed, committed and
// checked against the indexer receipt before the next transaction is submitted.
TEST(HogDevnode, PrivateInferenceBulk)
{
  const char *session = std::getenv("PRIVATE_INFERENCE_SESSION");
  if (!session)
    GTEST_SKIP() << "set PRIVATE_INFERENCE_SESSION to a packed session";
  const std::filesystem::path dir(session);
  const auto packet_env = std::getenv("PRIVATE_INFERENCE_PACKET_DIR");
  const std::filesystem::path packet =
      packet_env ? std::filesystem::path(packet_env) : dir;
  const bool shared = std::filesystem::exists(dir / "tables.ready");
  auto opening = read_file(packet / "bulk.open");
  auto network = private_inference::kNetwork;
  if (shared) {
    ASSERT_EQ(opening.size(), 656u);
    std::copy_n(opening.begin() + 48, network.size(), network.begin());
    ASSERT_TRUE(private_inference::is_shared_network(network));
  }
  const bool wide = network == private_inference::kLongNetwork;
  const char *window_arg = std::getenv("PRIVATE_INFERENCE_WINDOW");
  unsigned window = window_arg ? std::stoul(window_arg) : (shared ? 4 : 1);
  ASSERT_GE(window, 1u);
  ASSERT_LE(window, 16u);
  auto manifest = write_test_bootstrap_manifest(
      bootstrap_manifest_json(1, "thruput-dev-accounts", "1000000000000000",
                              false, encode_base58(network)));
  Defer cleanup([&] { std::filesystem::remove(manifest); });
  // The process fixture can kill the child on an assertion failure; own its
  // temporary subtree here so failed large runs also release their history.
  const auto scratch = make_test_data_dir();
  ASSERT_TRUE(std::filesystem::create_directory(scratch));
  Defer cleanup_scratch([&] {
    std::error_code error;
    std::filesystem::remove_all(scratch, error);
    EXPECT_FALSE(error) << error.message();
  });
  auto process =
      HogDevnodeProcess::start({"--bootstrap-manifest", manifest.string(),
                                "--network-config", "max_calldata_len=1600000",
                                "--network-config", "max_bytestring_len=4096"},
                               {{"TMPDIR", scratch.string()},
                                {"PRIVATE_INFERENCE_SESSION", ""},
                                {"PRIVATE_INFERENCE_PACKET_DIR", ""},
                                {"PRIVATE_INFERENCE_EXPECTED", ""}});
  auto ready = process.wait_for_readiness();
  ASSERT_EQ(readiness_network_hash(ready), network);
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
  BlockHeight committed_height =
      1; // the fixture starts immediately after genesis
  using Calls = x23::Vec<default_wallet::WalletCall, UINT32_MAX>;
  using Clock = std::chrono::steady_clock;
  BlockRpcProfile rpc;
  Clock::duration commit_time{}, receipt_time{}, wallet_time{};
  auto send_calls = [&](Calls calls, bool expect_abort) {
    auto prepare_start = Clock::now();
    auto count = calls.size();
    SCOPED_TRACE(std::format("signed transaction {}", txnonce));
    auto calldata = Wallet::make_calldata<u8"execute">(
        x23::Vec<x23::Vec<uint8_t, UINT32_MAX>, 16>{}, std::move(calls));
    auto signed_tx = sign_transaction(
        Transaction{.invocation =
                        Invocation{.invoked_address = wallet,
                                   .entrypoint =
                                       Wallet::entrypoint<u8"execute">(),
                                   .gas_limit = 900'000'000,
                                   .calldata = std::move(calldata)},
                    .uniquifier = Uniquifier{.block_expiry_height =
                                                 committed_height + 100,
                                             .nonce = txnonce++},
                    .auth_claim = native_account_auth_claim()},
        signing, network);
    auto hash = sha256(signed_tx.tx);
    auto start = Clock::now();
    wallet_time += start - prepare_start;
    if (submit_and_commit(scheduler,
                          SignedTransactionBatch{std::move(signed_tx)},
                          &rpc) != TransactionHashBatch{hash})
      throw std::runtime_error(
          std::format("submission failed at transaction {}", txnonce));
    auto committed = Clock::now();
    commit_time += committed - start;
    const auto deadline = std::chrono::steady_clock::now() + kIndexPollTimeout;
    do {
      auto result = reader.get_transaction_info(hash)();
      if (result.outcome() == TxInfoOutcome::TxInfoFound) {
        receipt_time += Clock::now() - committed;
        committed_height = result.info().height;
        auto const &e = result.info().events;
        if (expect_abort) {
          if (e.root_output.status_code() != InvocationFrameStatusCode::Abort)
            throw std::runtime_error("expected a rejected wallet call");
          return Wallet::return_t<u8"execute">::ok_type::value_type{};
        }
        if (e.exec_result != ExecResult::ExecResultOK ||
            e.root_output.status_code() != InvocationFrameStatusCode::Return)
          throw std::runtime_error(std::format("transaction {} failed: {}",
                                               txnonce,
                                               x23::show(e.root_output)));
        gas += e.gas_consumed;
        using Outputs = Wallet::return_t<u8"execute">::ok_type;
        Outputs outputs;
        if (!x23::deserialize_cxs(&outputs, e.root_output.return_buffer()) ||
            outputs.size() != count ||
            (count > 1 && !std::ranges::all_of(outputs, [](auto const &r) {
               return r.empty();
             })))
          throw std::runtime_error("invalid wallet output");
        return std::move(outputs.front());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("receipt timeout");
  };
  auto make_call = [](ContractAddress target, ContractEntrypointID method,
                      Calldata data) {
    return default_wallet::WalletCall{.target = target,
                                      .entrypoint = method,
                                      .gas_limit = 500'000'000,
                                      .calldata = std::move(data)};
  };
  auto send = [&](ContractAddress target, ContractEntrypointID method,
                  Calldata data, bool abort = false) {
    return send_calls(Calls{make_call(target, method, std::move(data))}, abort);
  };
  send(kNativeTokenContractAddress, Token::entrypoint<u8"transfer">(),
       Token::make_calldata<u8"transfer">(private_inference::kAddress,
                                          make_erc20_amount(100'000'000'000)));
  auto call = [&](uint64_t op, auto const &payload, bool expect_abort = false) {
    Calldata bytes(8, 0); // session zero on a fresh test chain
    bytes.append_range(payload);
    return send(private_inference::kAddress, entrypoint_from_method_id(op),
                std::move(bytes), expect_abort);
  };
  if (shared && std::getenv("PRIVATE_INFERENCE_CHECK_INVALID")) {
    auto wrong_schedule = opening;
    wrong_schedule.at(48) ^= 1;
    call(1, wrong_schedule, true);
    // Commit to deliberately malformed batches so they get past the hash check.
    auto reject = [&](Calldata frame) {
      auto digest = sha256(std::span(frame));
      auto invalid = opening;
      std::copy(digest.begin(), digest.end(), invalid.begin() + 16);
      call(1, invalid);
      call(2, frame, true);
      EXPECT_EQ(call(5, Calldata{}), Calldata(digest.begin(), digest.end()));
      call(4, Calldata{});
    };
    Calldata frame(36, 0);
    frame[32] = 1;
    reject(frame); // terminating the schedule after just one gate
    frame[0] = 1;
    frame.resize(36 + 64, 0);
    reject(frame); // even an AND can consume only 32 bytes
  }
  call(1, opening);
  std::ifstream input(packet / "bulk.calls", std::ios::binary);
  if (!input)
    throw std::runtime_error("bulk packet missing");
  Calls pending;
  size_t pending_bytes = 0;
  auto flush = [&] {
    if (!pending.empty()) {
      send_calls(std::move(pending), false);
      pending = {};
      pending_bytes = 0;
    }
  };
  const char *prefix_arg = std::getenv("PRIVATE_INFERENCE_BENCH_FRAMES");
  const unsigned prefix = prefix_arg ? std::stoul(prefix_arg) : 0;
  auto report = [&] {
    auto seconds = [](Clock::duration t) {
      return std::chrono::duration<double>(t).count();
    };
    std::cerr << std::format(
        "wallet encode/sign/hash {:.3f}s submit {:.3f}s tip {:.3f}s propose "
        "{:.3f}s prepare commit {:.3f}s commit RPC {:.3f}s\n",
        seconds(wallet_time), seconds(rpc.submit), seconds(rpc.tip),
        seconds(rpc.propose), seconds(rpc.prepare_commit), seconds(rpc.commit));
    auto logs = process.read_remaining_stderr();
    auto pos = logs.rfind("inference CPU profile:");
    if (pos != std::string::npos)
      std::cerr << logs.substr(pos, logs.find('\n', pos) - pos) << '\n';
    std::cerr << std::format(
        "window {} transactions {} submit/commit {:.3f}s receipt {:.3f}s\n",
        window, txnonce, std::chrono::duration<double>(commit_time).count(),
        std::chrono::duration<double>(receipt_time).count());
  };
  uint32_t frames = 0;
  while (input.peek() != EOF) {
    uint32_t n{};
    if (!input.read(reinterpret_cast<char *>(&n), 4) || n <= 32 ||
        n > 1'500'032)
      throw std::runtime_error("invalid bulk frame");
    std::vector<uint8_t> frame(n);
    if (!input.read(reinterpret_cast<char *>(frame.data()), n))
      throw std::runtime_error("short bulk frame");
    if (frames == 0) {
      call(3, Calldata(wide ? 3 : 2, 0),
           true); // withhold output until the final frame
      frame.back() ^= 1;
      call(2, frame, true);
      frame.back() ^= 1;
      call(2, frame);
      call(2, frame, true); // reject replay after commit
    }
    else {
      if (pending.size() == window || pending_bytes + n + 64 > 1'500'100)
        flush();
      Calldata payload(8, 0);
      payload.append_range(frame);
      pending.push_back(make_call(private_inference::kAddress,
                                  entrypoint_from_method_id(2),
                                  std::move(payload)));
      pending_bytes += n + 64;
    }
    ++frames;
    if (prefix && frames == prefix) {
      flush();
      EXPECT_EQ(call(5, Calldata{}),
                Calldata(frame.begin(), frame.begin() + 32));
      call(4, Calldata{});
      report();
      expect_clean_exit(process);
      return;
    }
    if (frames % 256 == 0)
      std::cerr << "processed " << frames << " bulk evaluations\n";
  }
  flush();
  auto decoder = read_file(dir / "decoder.private");
  const size_t reg_bytes = wide ? 3 : 2;
  const size_t record = reg_bytes + 32;
  const size_t output_tokens = wide ? 100 : 4;
  const size_t width = decoder.size() == 34 * 12 && !wide ? 3 : 9;
  ASSERT_EQ(decoder.size(), record * output_tokens * width);
  std::vector<unsigned> tokens(output_tokens);
  for (size_t start = 0; start < tokens.size() * width; start += 64) {
    const size_t count = std::min<size_t>(64, tokens.size() * width - start);
    Calldata registers;
    for (size_t bit = start; bit < start + count; ++bit)
      for (size_t j = 0; j < reg_bytes; ++j)
        registers.push_back(decoder[bit * record + j]);
    auto labels = call(3, registers);
    ASSERT_EQ(labels.size(), count * 16);
    for (size_t i = 0; i < count; ++i) {
      const auto bit = start + i;
      const auto *choices = decoder.data() + bit * record + reg_bytes;
      const auto *active = labels.data() + 16 * i;
      if (std::memcmp(active, choices + 16, 16) == 0)
        tokens[bit / width] |= 1u << (bit % width);
      else
        ASSERT_EQ(std::memcmp(active, choices, 16), 0)
            << "invalid output label at bit " << bit;
    }
  }
  call(4, Calldata{});
  std::string decoded;
  for (auto token : tokens) {
    if (!decoded.empty())
      decoded += ' ';
    decoded += std::to_string(token);
  }
  std::cerr << std::format(
      "decoded {} from {} committed bulk evaluations, {} gas\n", decoded,
      frames, gas);
  report();
  if (const char *expected = std::getenv("PRIVATE_INFERENCE_EXPECTED"))
    EXPECT_EQ(decoded, std::string(expected));
  expect_clean_exit(process);
}
