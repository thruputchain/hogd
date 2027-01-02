#include <gtest/gtest.h>

#include <span>
#include <utility>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "auth_rpc.hh"
#include "auth_server_test_framework.h"
#include "hogd/auth_claim/signature_preimage.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_auth/mock_dbauth_rpc.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/vec.h"
#include "x23/x23.h"

// clang-tidy's dataflow does not treat ASSERT_TRUE(x.has_value()) as a guard,
// so it flags the subsequent unchecked *x. These tests only dereference
// optionals after asserting presence; suppress the check file-wide.
// NOLINTBEGIN(bugprone-unchecked-optional-access)

namespace hogd {

namespace {

std::pair<PublicKey, SecretKey>
make_key_pair()
{
  auto [pk, sk] = ed25519_keygen();
  PublicKey key(CryptographicScheme::Ed25519);
  key.ed25519() = pk;
  SecretKey secret_key(CryptographicScheme::Ed25519);
  secret_key.ed25519() = sk;
  return {key, secret_key};
}

constexpr AuthClaim
make_self_individual_key_claim(uint8_t id)
{
  AuthClaim claim(AuthClaimType::kSourceAddressAuthData);
  claim.source_address_claim().allowed_keys = static_cast<uint32_t>(1) << id;
  claim.source_address_claim().required_weight = 1;
  return claim;
}

// NOLINTBEGIN(bugprone-unchecked-optional-access)
constexpr DecoratedSignature
make_signature(SecretKey sk, Transaction const &tx, uint32_t public_key_id)
{
  DecoratedSignature signature;
  signature.public_key_id = public_key_id;
  signature.signature = Signature(CryptographicScheme::Ed25519);
  signature.signature.ed25519() =
      ed25519_sign(sk.ed25519(), transaction_signature_preimage(
                                     AuthServerTestFramework::kNetworkHash, tx))
          .value();
  return signature;
}
// NOLINTEND(bugprone-unchecked-optional-access)

void
add_pk_to_auth_data(AddressAuthData &auth_data, uint8_t id, PublicKey const &pk)
{
  auth_data.public_keys[id] = x23::Ptr<PublicKeyConfig>(
      new PublicKeyConfig{.key = pk, .max_weight = 100});
}

AuthClaim
make_pubkey_claim(PubkeyAccountPreimage const &preimage)
{
  AuthClaim claim(AuthClaimType::kPubkeySignature);
  claim.pubkey_preimage() = preimage;
  return claim;
}

} // namespace

class AuthVerifyTest : public ::testing::Test, public AuthServerTestFramework {
protected:
private:
};

TEST_F(AuthVerifyTest, EmptyBatchDoesNotWaitForInitialization)
{
  EXPECT_TRUE(auth_server().verify_transactions(0, {}, 4)().empty());
}

TEST_F(AuthVerifyTest, SnapshotForksUseOnlyTheirOwnChanges)
{
  const auto account = make_test_address(4);
  auto [left_key, left_secret] = make_key_pair();
  auto [right_key, right_secret] = make_key_pair();
  auto change = [&](const PublicKey &key, BlockHeight height) {
    AddressAuthData row{.required_weight = 1, .last_written_height = height};
    add_pk_to_auth_data(row, 0, key);
    return KeyChange{.address = account,
                     .auth_data = x23::Ptr<AddressAuthData>(std::move(row))};
  };
  auto signing = [&](const SecretKey &key) {
    SignedTransaction tx{};
    tx.tx.invocation.invoked_address = account;
    tx.tx.auth_claim = make_self_individual_key_claim(0);
    tx.signatures.push_back(make_signature(key, tx.tx, 0));
    return tx;
  };
  const SignedTransactionBatch txs{signing(left_secret), signing(right_secret)};
  const std::span<const SignedTransaction> batch(txs.data(), txs.size());
  auto &auth = auth_server();
  auth.register_auth_data_updates(1, KeyChangeBatch{change(right_key, 1)})();
  const auto ok = AuthErrorCode::kAuthSuccess;
  const auto bad = AuthErrorCode::kAuthFailed;
  const auto error = AuthErrorCode::kAuthInternal;
  const AuthErrorCodeBatch left{ok, bad}, right{bad, ok},
      unavailable{error, error};
  auto check = [&](BlockHeight height, BlockID tip, BlockID id) {
    return auth.verify_snapshot_transactions(height, tip, id, batch)();
  };

  ASSERT_TRUE(auth.stage_snapshot_auth(
      20, 10,
      {.height = 2, .chunk_count = 2, .changes = {change(left_key, 2)}}));
  auto partial = auth.verify_snapshot_transactions(1, 10, 20, batch);
  EXPECT_FALSE(partial.operator co_await().await_ready());
  EXPECT_TRUE(auth.stage_snapshot_auth(
      20, 10, {.height = 2, .chunk_index = 1, .chunk_count = 2}));
  EXPECT_EQ(partial(), left);
  auto waiting = auth.verify_snapshot_transactions(1, 10, 31, batch);
  EXPECT_FALSE(waiting.operator co_await().await_ready());
  EXPECT_TRUE(
      auth.stage_snapshot_auth(31, 21, {.height = 3, .chunk_count = 1}));
  EXPECT_FALSE(waiting.operator co_await().await_ready());
  EXPECT_TRUE(auth.stage_snapshot_auth(
      21, 10,
      {.height = 2, .chunk_count = 1, .changes = {change(right_key, 2)}}));
  EXPECT_EQ(waiting(), right);
  ASSERT_TRUE(
      auth.stage_snapshot_auth(30, 20, {.height = 3, .chunk_count = 1}));
  EXPECT_EQ(check(1, 10, 30), left);
  EXPECT_EQ(check(1, 10, 31), right);
  EXPECT_EQ(check(1, 11, 30), unavailable);
  EXPECT_EQ(auth.verify_transactions(1, batch)(), right);
  auth.discard_snapshot_auth(21, 2);
  EXPECT_EQ(check(1, 10, 31), unavailable);
  EXPECT_EQ(check(1, 10, 30), left);

  ASSERT_TRUE(auth.stage_snapshot_auth(
      40, 30,
      {.height = 4, .chunk_count = 1, .changes = {change(right_key, 4)}}));
  auto next = auth.verify_snapshot_transactions(2, 20, 40, batch);
  auto obsolete = auth.verify_snapshot_transactions(1, 10, 99, batch);
  EXPECT_FALSE(next.operator co_await().await_ready());
  EXPECT_FALSE(obsolete.operator co_await().await_ready());
  auth.register_auth_data_updates(2, KeyChangeBatch{change(left_key, 2)})();
  EXPECT_EQ(next(), right);
  const AuthErrorCodeBatch stale(batch.size(),
                                 AuthErrorCode::kAuthStaleBlockHeight);
  EXPECT_EQ(obsolete(), stale);
  EXPECT_EQ(auth.verify_transactions(2, batch)(), left);
  EXPECT_EQ(check(1, 10, 20), stale);
  EXPECT_EQ(check(2, 21, 40), unavailable);
  auth.discard_snapshot_auth(20, 2);
  EXPECT_EQ(check(2, 20, 40), right);
  EXPECT_EQ(mock_db().lookup_count(), 0UL);
}

TEST_F(AuthVerifyTest, DiscardBeforeDeliveryWakesChildrenAndRejectsLateChunks)
{
  auto &auth = auth_server();
  auth.register_auth_data_updates(0, KeyChangeBatch{})();
  SignedTransaction tx{};
  const auto batch = std::span(&tx, 1);
  ASSERT_TRUE(
      auth.stage_snapshot_auth(12, 11, {.height = 2, .chunk_count = 1}));
  auto pending = auth.verify_snapshot_transactions(0, 10, 12, batch);
  EXPECT_FALSE(pending.operator co_await().await_ready());
  auth.discard_snapshot_auth(11, 1);
  const AuthErrorCodeBatch error{AuthErrorCode::kAuthInternal};
  EXPECT_EQ(pending(), error);
  EXPECT_FALSE(
      auth.stage_snapshot_auth(11, 10, {.height = 1, .chunk_count = 1}));
  EXPECT_FALSE(
      auth.stage_snapshot_auth(13, 12, {.height = 3, .chunk_count = 1}));
  EXPECT_EQ(auth.verify_snapshot_transactions(0, 10, 13, batch)(), error);
  EXPECT_EQ(mock_db().lookup_count(), 0UL);
}

TEST_F(AuthVerifyTest, LostSnapshotUpdateNeverFallsBackToCommittedData)
{
  auto &auth = auth_server();
  auth.register_auth_data_updates(0, KeyChangeBatch{})();
  SignedTransaction tx{};
  auto pending =
      auth.verify_snapshot_transactions(0, 10, 11, std::span(&tx, 1));
  EXPECT_FALSE(pending.operator co_await().await_ready());
  EXPECT_EQ(pending(), AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
  EXPECT_EQ(mock_db().lookup_count(), 0UL);
}

TEST_F(AuthVerifyTest, SnapshotPubkeyClaimNeedsExplicitDeletion)
{
  auto [pk, sk] = make_key_pair();
  const auto preimage = make_pubkey_account_preimage(pk, 42);
  auto address = pubkey_auth_address(preimage);
  ASSERT_TRUE(address);
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = *address;
  tx.tx.auth_claim = make_pubkey_claim(preimage);
  tx.pubkey_claim_key = pk;
  tx.signatures.push_back(make_signature(sk, tx.tx, 0));

  auto &auth = auth_server();
  auth.register_auth_data_updates(0, KeyChangeBatch{})();
  auto check = [&](BlockID id) {
    return auth.verify_snapshot_transactions(0, 10, id, std::span(&tx, 1))();
  };
  ASSERT_TRUE(
      auth.stage_snapshot_auth(11, 10, {.height = 1, .chunk_count = 1}));
  EXPECT_EQ(check(11), AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
  ASSERT_TRUE(auth.stage_snapshot_auth(
      12, 10,
      {.height = 1, .chunk_count = 1, .changes = {{*address, nullptr}}}));
  EXPECT_EQ(check(12), AuthErrorCodeBatch{AuthErrorCode::kAuthSuccess});
  auto future = make_test_auth_data(0);
  future.last_written_height = 3;
  EXPECT_FALSE(auth.stage_snapshot_auth(
      13, 10,
      {.height = 1,
       .chunk_count = 1,
       .changes = {{*address, x23::Ptr<AddressAuthData>(future)}}}));
  EXPECT_EQ(check(13), AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
  EXPECT_EQ(mock_db().lookup_count(), 0UL);
}

TEST_F(AuthVerifyTest, VerifyTransaction)
{
  ContractAddress address = make_test_address(8);

  AddressAuthData auth_data{};
  auto [pk, sk] = make_key_pair();
  add_pk_to_auth_data(auth_data, 0, pk);

  auth_data.required_weight = 1;

  mock_db().increment_height(); // height 1
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  Transaction tx{};
  tx.invocation.invoked_address = address;
  tx.auth_claim = make_self_individual_key_claim(0);

  SignedTransaction stx{};
  stx.tx = tx;
  stx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> stx_vec{stx};
  x23::span<SignedTransaction> stx_span(stx_vec);
  auto result = auth_server().verify_transactions(1, stx_span)();
  ASSERT_EQ(result.size(), 1);
  EXPECT_EQ(result[0], AuthErrorCode::kAuthSuccess);
}

TEST_F(AuthVerifyTest, VerifyMultipleTransaction)
{
  ContractAddress address1 = make_test_address(8);
  ContractAddress address2 = make_test_address(9);

  AddressAuthData auth_data1{};
  AddressAuthData auth_data2{};

  auto [pk1, sk1] = make_key_pair();
  auto [pk2, sk2] = make_key_pair();

  add_pk_to_auth_data(auth_data1, 0, pk1);
  add_pk_to_auth_data(auth_data2, 0, pk2);

  auth_data1.required_weight = 1;

  auth_data2.required_weight = 1;

  // address3 has no auth data
  ContractAddress address3 = make_test_address(10);

  mock_db().set(address1, auth_data1);
  mock_db().set(address2, auth_data2);
  mock_db().set(address3, AddressAuthData{});
  mock_db().compute_key_changes_for_current_height();

  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  Transaction tx1{};
  tx1.invocation.invoked_address = address1;
  tx1.auth_claim = make_self_individual_key_claim(0);

  Transaction tx2{};
  tx2.invocation.invoked_address = address2;
  tx2.auth_claim = make_self_individual_key_claim(0);

  Transaction tx3{};
  tx3.invocation.invoked_address = address3;
  tx3.auth_claim = make_self_individual_key_claim(0);

  // tx1 is signed by the wrong key
  SignedTransaction stx1{};
  stx1.tx = tx1;
  stx1.signatures.push_back(make_signature(sk2, tx1, /*public_key_id=*/0));

  SignedTransaction stx2{};
  stx2.tx = tx2;
  stx2.signatures.push_back(make_signature(sk2, tx2, /*public_key_id=*/0));

  SignedTransaction stx3{};
  stx3.tx = tx3;
  stx3.signatures.push_back(make_signature(sk2, tx3, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> stx_vec;
  // Exercise both inline and multi-chunk verification with mixed outcomes.
  // Repeating this pattern spans the production minimum chunk width.
  for (size_t i = 0; i < AuthServer::kMinTxsPerVerifyChunk; ++i) {
    stx_vec.push_back(stx1);
    stx_vec.push_back(stx2);
    stx_vec.push_back(stx3);
  }
  x23::span<SignedTransaction> stx_span(stx_vec);
  for (size_t parallelism : {1U, 2U, 8U}) {
    auto result = auth_server().verify_transactions(0, stx_span, parallelism)();
    ASSERT_EQ(result.size(), stx_vec.size());
    for (size_t i = 0; i < result.size(); i += 3) {
      EXPECT_EQ(result[i], AuthErrorCode::kAuthFailed);
      EXPECT_EQ(result[i + 1], AuthErrorCode::kAuthSuccess);
      EXPECT_EQ(result[i + 2], AuthErrorCode::kAuthFailed);
    }
  }

  // batch verify
  EXPECT_EQ(auth_server().verify_batch(0, {stx1, stx2, stx3})(),
            AuthErrorCode::kAuthFailed);
  EXPECT_EQ(auth_server().verify_batch(0, {stx2, stx3})(),
            AuthErrorCode::kAuthFailed);
  EXPECT_EQ(auth_server().verify_batch(0, {stx2, stx2, stx2})(),
            AuthErrorCode::kAuthSuccess);
}

TEST_F(AuthVerifyTest, MixedCachedAndColdSignedTransactions)
{
  const ContractAddress warm_address = make_test_address(8);
  auto [warm_pk, warm_sk] = make_key_pair();
  AddressAuthData warm_auth_data{};
  add_pk_to_auth_data(warm_auth_data, 0, warm_pk);
  warm_auth_data.required_weight = 1;
  mock_db().set(warm_address, warm_auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();
  mock_db().address_should_be_cached(warm_address);

  auto make_signed = [](ContractAddress address, const SecretKey &sk) {
    SignedTransaction tx{};
    tx.tx.invocation.invoked_address = address;
    tx.tx.auth_claim = make_self_individual_key_claim(0);
    tx.signatures.push_back(make_signature(sk, tx.tx, /*public_key_id=*/0));
    return tx;
  };
  const SignedTransaction warm_good = make_signed(warm_address, warm_sk);

  // Each size starts with a different, genuinely uncached account.
  uint8_t cold_id = 9;
  for (size_t repeats : {size_t{1}, AuthServer::kMinTxsPerVerifyChunk}) {
    const ContractAddress cold_address = make_test_address(cold_id++);
    auto [cold_pk, cold_sk] = make_key_pair();
    AddressAuthData cold_auth_data{};
    add_pk_to_auth_data(cold_auth_data, 0, cold_pk);
    cold_auth_data.required_weight = 1;
    mock_db().set(cold_address, cold_auth_data);

    const SignedTransaction cold_good = make_signed(cold_address, cold_sk);
    const SignedTransaction cold_bad = make_signed(cold_address, warm_sk);
    x23::Vec<SignedTransaction> txs;
    for (size_t i = 0; i < repeats; ++i) {
      txs.push_back(warm_good);
      txs.push_back(cold_bad);
      txs.push_back(cold_good);
    }
    const size_t lookups_before = mock_db().lookup_count();
    const auto results = auth_server().verify_transactions(0, txs, 4)();
    ASSERT_EQ(results.size(), txs.size());
    for (size_t i = 0; i < results.size(); i += 3) {
      EXPECT_EQ(results[i], AuthErrorCode::kAuthSuccess);
      EXPECT_EQ(results[i + 1], AuthErrorCode::kAuthFailed);
      EXPECT_EQ(results[i + 2], AuthErrorCode::kAuthSuccess);
    }
    // Only the distinct cold account is fetched, even with repeated good
    // and bad signatures in different chunks. Its cache entry is reusable.
    EXPECT_EQ(mock_db().lookup_count(), lookups_before + 1);
    mock_db().address_should_be_cached(cold_address);
    EXPECT_EQ(auth_server().verify_transactions(0, txs, 4)(), results);
    EXPECT_EQ(mock_db().lookup_count(), lookups_before + 1);
  }
}

TEST_F(AuthVerifyTest, PubkeyClaimNoAuthEntry)
{
  auto [pk, sk] = make_key_pair();
  PubkeyAccountPreimage preimage = make_pubkey_account_preimage(pk, 42);

  // No auth data is registered for the derived address.
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  auto derived_address = pubkey_auth_address(preimage);
  ASSERT_TRUE(derived_address.has_value());

  Transaction tx{};
  tx.invocation.invoked_address = *derived_address;
  tx.auth_claim = make_pubkey_claim(preimage);

  SignedTransaction stx{};
  stx.tx = tx;
  stx.pubkey_claim_key = pk;
  stx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> stx_vec{stx};
  x23::span<SignedTransaction> stx_span(stx_vec);
  auto result = auth_server().verify_transactions(0, stx_span)();
  ASSERT_EQ(result.size(), 1);
  EXPECT_EQ(result[0], AuthErrorCode::kAuthSuccess);

  EXPECT_EQ(auth_server().verify_batch(0, {stx})(),
            AuthErrorCode::kAuthSuccess);

  // A bad signature still fails.
  auto [pk2, sk2] = make_key_pair();
  SignedTransaction bad_stx{};
  bad_stx.tx = tx;
  bad_stx.pubkey_claim_key = pk;
  bad_stx.signatures.push_back(make_signature(sk2, tx, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> bad_vec{bad_stx};
  x23::span<SignedTransaction> bad_span(bad_vec);
  auto bad_result = auth_server().verify_transactions(0, bad_span)();
  ASSERT_EQ(bad_result.size(), 1);
  EXPECT_EQ(bad_result[0], AuthErrorCode::kAuthFailed);
}

// Results stay in transaction order whether verify_transactions() verifies a
// call inline (one chunk) or splits it over the pool.
TEST_F(AuthVerifyTest, VerifyTransactionsInlineAndSplit)
{
  auto [pk, sk] = make_key_pair();
  auto [pk2, sk2] = make_key_pair();
  PubkeyAccountPreimage preimage = make_pubkey_account_preimage(pk, 42);

  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  auto derived_address = pubkey_auth_address(preimage);
  ASSERT_TRUE(derived_address.has_value());
  Transaction tx{};
  tx.invocation.invoked_address = *derived_address;
  tx.auth_claim = make_pubkey_claim(preimage);

  SignedTransaction good{};
  good.tx = tx;
  good.pubkey_claim_key = pk;
  good.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0));
  SignedTransaction bad = good;
  bad.signatures[0] = make_signature(sk2, tx, /*public_key_id=*/0);

  // One call that fits in a chunk, and one split into three.
  for (size_t count : {AuthServer::kMinTxsPerVerifyChunk - 1,
                       (3 * AuthServer::kMinTxsPerVerifyChunk) + 5}) {
    x23::Vec<SignedTransaction> stx_vec;
    for (size_t i = 0; i < count; i++) {
      stx_vec.push_back(i % 7 == 3 ? bad : good);
    }
    x23::span<SignedTransaction> stx_span(stx_vec);
    auto result =
        auth_server().verify_transactions(0, stx_span, /*max_parallelism=*/8)();
    ASSERT_EQ(result.size(), count);
    for (size_t i = 0; i < count; i++) {
      EXPECT_EQ(result[i], i % 7 == 3 ? AuthErrorCode::kAuthFailed
                                      : AuthErrorCode::kAuthSuccess)
          << "count " << count << " index " << i;
    }
  }
}

TEST_F(AuthVerifyTest, PubkeyClaimRejectedOnceAuthDataRegistered)
{
  auto [pk, sk] = make_key_pair();
  PubkeyAccountPreimage preimage = make_pubkey_account_preimage(pk, 42);
  auto derived_address = pubkey_auth_address(preimage);
  ASSERT_TRUE(derived_address.has_value());
  ContractAddress address = *derived_address;

  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  Transaction tx{};
  tx.invocation.invoked_address = address;
  tx.auth_claim = make_pubkey_claim(preimage);

  SignedTransaction stx{};
  stx.tx = tx;
  stx.pubkey_claim_key = pk;
  stx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> stx_vec{stx};
  x23::span<SignedTransaction> stx_span(stx_vec);

  // Valid at height 0 (no auth entry).
  auto result0 = auth_server().verify_transactions(0, stx_span)();
  ASSERT_EQ(result0.size(), 1);
  EXPECT_EQ(result0[0], AuthErrorCode::kAuthSuccess);

  // Register auth data for the address at height 1.
  AddressAuthData auth_data{};
  add_pk_to_auth_data(auth_data, 0, pk);
  auth_data.required_weight = 1;
  mock_db().increment_height(); // height 1
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  // The same pubkey-claim tx is now rejected.
  auto result1 = auth_server().verify_transactions(1, stx_span)();
  ASSERT_EQ(result1.size(), 1);
  EXPECT_EQ(result1[0], AuthErrorCode::kAuthFailed);

  EXPECT_EQ(auth_server().verify_batch(1, {stx})(), AuthErrorCode::kAuthFailed);
}

TEST_F(AuthVerifyTest, PubkeyClaimAcceptedOnceAuthDataDeleted)
{
  auto [pk, sk] = make_key_pair();
  PubkeyAccountPreimage preimage = make_pubkey_account_preimage(pk, 42);
  auto derived_address = pubkey_auth_address(preimage);
  ASSERT_TRUE(derived_address.has_value());
  ContractAddress address = *derived_address;

  AddressAuthData auth_data{};
  add_pk_to_auth_data(auth_data, 0, pk);
  auth_data.required_weight = 1;
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  Transaction pubkey_tx{};
  pubkey_tx.invocation.invoked_address = address;
  pubkey_tx.auth_claim = make_pubkey_claim(preimage);
  SignedTransaction pubkey_stx{};
  pubkey_stx.tx = pubkey_tx;
  pubkey_stx.pubkey_claim_key = pk;
  pubkey_stx.signatures.push_back(
      make_signature(sk, pubkey_tx, /*public_key_id=*/0));

  Transaction source_tx{};
  source_tx.invocation.invoked_address = address;
  source_tx.auth_claim = make_self_individual_key_claim(0);
  SignedTransaction source_stx{};
  source_stx.tx = source_tx;
  source_stx.signatures.push_back(
      make_signature(sk, source_tx, /*public_key_id=*/0));

  x23::Vec<SignedTransaction> stx_vec{pubkey_stx, source_stx};
  x23::span<SignedTransaction> stx_span(stx_vec);

  // Registered accounts must use their source-address auth data.
  auto result0 = auth_server().verify_transactions(0, stx_span)();
  ASSERT_EQ(result0.size(), 2);
  EXPECT_EQ(result0[0], AuthErrorCode::kAuthFailed);
  EXPECT_EQ(result0[1], AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(auth_server().verify_batch(0, {pubkey_stx})(),
            AuthErrorCode::kAuthFailed);
  EXPECT_EQ(auth_server().verify_batch(0, {source_stx})(),
            AuthErrorCode::kAuthSuccess);

  // Deleting the auth entry reverses which claim type is accepted.
  mock_db().increment_height(); // height 1
  mock_db().delete_address(address);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  auto result1 = auth_server().verify_transactions(1, stx_span)();
  ASSERT_EQ(result1.size(), 2);
  EXPECT_EQ(result1[0], AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(result1[1], AuthErrorCode::kAuthFailed);
  EXPECT_EQ(auth_server().verify_batch(1, {pubkey_stx})(),
            AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(auth_server().verify_batch(1, {source_stx})(),
            AuthErrorCode::kAuthFailed);
}

TEST_F(AuthVerifyTest, ParallelVerifyTransactionsMapDataRace)
{
  constexpr size_t kNumAddresses = 4;
  constexpr size_t kTxsPerAddress = AuthServer::kMinTxsPerVerifyChunk;
  constexpr size_t kTotalTxs = kNumAddresses * kTxsPerAddress;
  constexpr size_t kMaxParallelism = 4;
  // Enough transactions that the call splits into kMaxParallelism chunks.
  static_assert(kTotalTxs / AuthServer::kMinTxsPerVerifyChunk >=
                kMaxParallelism);

  ContractAddress addresses[kNumAddresses];
  std::pair<PublicKey, SecretKey> keys[kNumAddresses];

  for (size_t i = 0; i < kNumAddresses; i++) {
    addresses[i] = make_test_address(static_cast<uint8_t>(20 + i));

    auto [pk, sk] = make_key_pair();
    keys[i] = {pk, sk};

    AddressAuthData auth_data{};
    add_pk_to_auth_data(auth_data, 0, pk);
    auth_data.required_weight = 1;

    mock_db().set(addresses[i], auth_data);
  }

  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  x23::Vec<SignedTransaction> stx_vec;
  for (size_t i = 0; i < kTotalTxs; i++) {
    const size_t addr_idx = i % kNumAddresses;

    Transaction tx{};
    tx.invocation.invoked_address = addresses[addr_idx];
    tx.auth_claim = make_self_individual_key_claim(0);

    SignedTransaction stx{};
    stx.tx = tx;
    stx.signatures.push_back(make_signature(keys[addr_idx].second, tx, 0));
    stx_vec.push_back(std::move(stx));
  }

  x23::span<SignedTransaction> stx_span(stx_vec);
  const auto result =
      auth_server().verify_transactions(0, stx_span, kMaxParallelism)();

  ASSERT_EQ(result.size(), kTotalTxs);
  for (AuthErrorCode status : result) {
    EXPECT_EQ(status, AuthErrorCode::kAuthSuccess);
  }
}

// Admission through the auth server for the behavior
// AuthClaimTests.ZeroRequiredWeightAuthDataAcceptsUnsignedSourceClaim pins: a
// present row with required_weight 0 is cached like any other and admits an
// unsigned source-address claim, while a row with threshold 1 and a missing row
// reject it. Genesis ceremony transactions reach the genesis root this way.
//
// Reported on issue #3069 and confirmed working-as-intended; this test pins
// that behavior.
TEST_F(AuthVerifyTest, ZeroRequiredWeightAuthDataAdmitsUnsignedSourceClaim)
{
  ContractAddress zero_weight_address = make_test_address(11);
  ContractAddress one_weight_address = make_test_address(12);
  ContractAddress missing_address = make_test_address(13);

  AddressAuthData zero_weight_auth_data{};
  AddressAuthData one_weight_auth_data{};
  one_weight_auth_data.required_weight = 1;

  mock_db().set(zero_weight_address, zero_weight_auth_data);
  mock_db().set(one_weight_address, one_weight_auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  auto make_unsigned_stx = [](ContractAddress const &address) {
    SignedTransaction stx{};
    stx.tx.invocation.invoked_address = address;
    stx.tx.auth_claim = AuthClaim(AuthClaimType::kSourceAddressAuthData);
    stx.tx.auth_claim.source_address_claim().allowed_keys = 0;
    stx.tx.auth_claim.source_address_claim().required_weight = 0;
    return stx;
  };
  SignedTransaction zero_weight_stx = make_unsigned_stx(zero_weight_address);
  SignedTransaction one_weight_stx = make_unsigned_stx(one_weight_address);
  SignedTransaction missing_stx = make_unsigned_stx(missing_address);

  x23::Vec<SignedTransaction> stx_vec{zero_weight_stx, one_weight_stx,
                                      missing_stx};
  x23::span<SignedTransaction> stx_span(stx_vec);
  auto result = auth_server().verify_transactions(0, stx_span)();
  ASSERT_EQ(result.size(), 3);
  EXPECT_EQ(result[0], AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(result[1], AuthErrorCode::kAuthFailed);
  EXPECT_EQ(result[2], AuthErrorCode::kAuthFailed);

  EXPECT_EQ(auth_server().verify_batch(0, {zero_weight_stx})(),
            AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(auth_server().verify_batch(0, {one_weight_stx})(),
            AuthErrorCode::kAuthFailed);
  EXPECT_EQ(auth_server().verify_batch(0, {missing_stx})(),
            AuthErrorCode::kAuthFailed);
}

} // namespace hogd

// NOLINTEND(bugprone-unchecked-optional-access)
