#include <algorithm>
#include <gtest/gtest.h>

#include <cstddef> // NOLINT(misc-include-cleaner)
#include <cstdint> // NOLINT(misc-include-cleaner)
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <rocksdb/advanced_cache.h> // NOLINT(misc-include-cleaner)
// NOLINTNEXTLINE(misc-header-include-cycle)
#include <rocksdb/filter_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/perf_context.h>
#include <rocksdb/perf_level.h>
#include <rocksdb/status.h>
#include <rocksdb/table.h>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "event.hh"
#include "hogd/base/test.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/event_cursor.h"
#include "hogd/hog_indexer/rocks_db.h"
#include "hogd/hog_indexer/rocks_db_test_support.h"
#include "hogd/hog_indexer/status.h"
#include "indexer.hh"
#include "pagination.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

namespace {

struct ScopedPerfCounting {
  rocksdb::PerfLevel previous = rocksdb::GetPerfLevel();
  ScopedPerfCounting()
  {
    rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
  }
  ~ScopedPerfCounting() { rocksdb::SetPerfLevel(previous); }
};

} // namespace

// basic tests on open/close db ops
// NOLINTNEXTLINE(misc-use-internal-linkage)
class IndexDBTest : public ::testing::Test {
protected:
  void SetUp() override
  {
    // Ensure the test directory exists for the database under test
    std::filesystem::create_directories(tmp_dir_.directory());
  }

  TmpDir tmp_dir_;

  static rocksdb::Status drop_contract_index(IndexDB &db)
  {
    return RocksDbTestSupport::drop_column_family(*db.db_,
                                                  db.contract_cf_handle_);
  }

  static void check_table_options(const IndexDB &db)
  {
    const auto tx_options = db.db_->GetOptions(db.tx_cf_handle_);
    const auto *tx_table =
        tx_options.table_factory->GetOptions<rocksdb::BlockBasedTableOptions>();
    ASSERT_NE(tx_table, nullptr);
    ASSERT_NE(tx_table->filter_policy, nullptr);
    EXPECT_STREQ(tx_table->filter_policy->Name(), "bloomfilter");
    ASSERT_NE(tx_table->block_cache, nullptr);
    EXPECT_EQ(tx_table->block_cache->GetCapacity(), 256U * 1024 * 1024);
    for (auto *cf : {db.db_->DefaultColumnFamily(), db.tx_cf_handle_,
                     db.contract_cf_handle_}) {
      const auto options = db.db_->GetOptions(cf);
      const auto *table =
          options.table_factory->GetOptions<rocksdb::BlockBasedTableOptions>();
      ASSERT_NE(table, nullptr);
      EXPECT_EQ(table->filter_policy, tx_table->filter_policy);
      EXPECT_EQ(table->block_cache, tx_table->block_cache);
      EXPECT_TRUE(table->whole_key_filtering);
      EXPECT_FALSE(table->cache_index_and_filter_blocks);
    }
  }
};

TEST_F(IndexDBTest, TableOptionsOnCreateAndOpen)
{
  {
    auto db = IndexDB::make_new(tmp_dir_.directory());
    if (!db.has_value()) {
      FAIL() << "Failed to create database";
    }
    check_table_options(*db);
  }
  auto db = IndexDB::open(tmp_dir_.directory());
  if (!db.has_value()) {
    FAIL() << "Failed to open database";
  }
  check_table_options(*db);
}

// Test creating a new database
TEST_F(IndexDBTest, CreateNew)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());
  EXPECT_TRUE(db->is_open());
}

TEST_F(IndexDBTest, ClampEventsLimitDefaultsAndCaps)
{
  EXPECT_EQ(IndexDB::clamp_events_limit(0), IndexDB::kEventsDefaultLimit);
  EXPECT_EQ(IndexDB::clamp_events_limit(1), 1U);
  EXPECT_EQ(IndexDB::clamp_events_limit(IndexDB::kEventsMaxLimit),
            IndexDB::kEventsMaxLimit);
  EXPECT_EQ(IndexDB::clamp_events_limit(IndexDB::kEventsMaxLimit + 1),
            IndexDB::kEventsMaxLimit);
  EXPECT_EQ(IndexDB::clamp_events_limit(1'000'000), IndexDB::kEventsMaxLimit);
}

// Test that creating a new database fails if one already exists
TEST_F(IndexDBTest, CreateNewFailsIfExists)
{
  {
    auto db1 = IndexDB::make_new(tmp_dir_.directory());
    ASSERT_TRUE(db1.has_value());
  }

  // Try to create another database at the same path (should fail)
  auto db2 = IndexDB::make_new(tmp_dir_.directory());
  EXPECT_FALSE(db2.has_value());
  EXPECT_EQ(db2.error(), IndexerErrorCode::kDBAlreadyExists);
}

// Test opening an existing database
TEST_F(IndexDBTest, OpenExisting)
{
  // Create a database first
  {
    auto db = IndexDB::make_new(tmp_dir_.directory());
    ASSERT_TRUE(db.has_value());
  }

  // Now open it
  auto db = IndexDB::open(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());
  EXPECT_TRUE(db->is_open());
}

// Test that opening a non-existent database fails
TEST_F(IndexDBTest, OpenNonExistent)
{
  auto db = IndexDB::open(tmp_dir_.directory());
  EXPECT_FALSE(db.has_value());
  EXPECT_EQ(db.error(), IndexerErrorCode::kDBNotFound);
}

// A daemon's data directory usually exists before the daemon does: a
// deployment script, or the CI control server clearing and recreating its
// work directory, gets there first. That must still be a fresh database
// rather than the kDBNotFound the previous [exists] dispatch produced,
// which every caller turns into a startup panic (#3890).
TEST_F(IndexDBTest, OpenOrMakeNewCreatesInPreCreatedEmptyDirectory)
{
  ASSERT_TRUE(std::filesystem::exists(tmp_dir_.directory()));

  {
    auto created = IndexDB::open_or_make_new(tmp_dir_.directory());
    ASSERT_TRUE(created.has_value()) << created.error();
    EXPECT_TRUE(created->is_open());
  }

  // What it created is a database, not just a directory it tolerated.
  auto opened = IndexDB::open(tmp_dir_.directory());
  ASSERT_TRUE(opened.has_value()) << opened.error();
  EXPECT_TRUE(opened->is_open());
}

// A path with nothing at it is created too, as before.
TEST_F(IndexDBTest, OpenOrMakeNewCreatesAtMissingPath)
{
  const std::filesystem::path path =
      std::filesystem::path(tmp_dir_.directory()) / "indexer-db";
  ASSERT_FALSE(std::filesystem::exists(path));

  auto created = IndexDB::open_or_make_new(path);
  ASSERT_TRUE(created.has_value()) << created.error();
  EXPECT_TRUE(created->is_open());
}

// A path that does hold a database is opened, not refused as already
// existing.
TEST_F(IndexDBTest, OpenOrMakeNewOpensExistingDatabase)
{
  {
    auto created = IndexDB::make_new(tmp_dir_.directory());
    ASSERT_TRUE(created.has_value());
  }

  auto reopened = IndexDB::open_or_make_new(tmp_dir_.directory());
  ASSERT_TRUE(reopened.has_value()) << reopened.error();
  EXPECT_TRUE(reopened->is_open());
}

// Only an empty directory is created into. A directory holding anything
// else -- a database whose CURRENT file is gone reads exactly like this --
// is refused, rather than having a fresh database written over the top of
// whatever is in there.
TEST_F(IndexDBTest, OpenOrMakeNewRefusesNonEmptyDirectoryWithoutDatabase)
{
  {
    std::ofstream residue(std::filesystem::path(tmp_dir_.directory()) /
                          "000123.sst");
    ASSERT_TRUE(residue.good());
  }

  auto db = IndexDB::open_or_make_new(tmp_dir_.directory());
  EXPECT_FALSE(db.has_value());
  // No database was initialized over the top of it.
  EXPECT_FALSE(std::filesystem::exists(
      std::filesystem::path(tmp_dir_.directory()) / "CURRENT"));
}

// Test consuming events and looking them up by transaction
TEST_F(IndexDBTest, ConsumeAndLookupTxEvents)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  // Create test events
  BlockHeight block_height = 100;
  SHA256Hash tx_hash1, tx_hash2;
  std::ranges::fill(tx_hash1, 0x01);
  std::ranges::fill(tx_hash2, 0x02);

  ContractAddress contract_addr1, contract_addr2;
  std::ranges::fill(contract_addr1, 0xAA);
  std::ranges::fill(contract_addr2, 0xBB);

  TxEventLog event_log1{};
  event_log1.tx_hash = tx_hash1;
  TxEmittedEvent event1;
  event1.contract_address = contract_addr1;
  event1.num_topics = 0;
  event1.serialized_event.resize(10);
  std::ranges::fill(event1.serialized_event, 0x11);
  event_log1.events.push_back(event1);

  TxEventLog event_log2{};
  event_log2.tx_hash = tx_hash2;
  TxEmittedEvent event2;
  event2.contract_address = contract_addr2;
  event2.num_topics = 1;
  event2.serialized_event.resize(32);
  std::ranges::fill(event2.serialized_event, 0x22);
  event_log2.events.push_back(event2);

  std::vector<TxEventLog> events = {event_log1, event_log2};

  // Consume events
  auto result = db->consume_events(block_height, events, {});
  ASSERT_TRUE(result.has_value());

  // Lookup first transaction
  auto lookup1 = db->get_tx_record(tx_hash1);
  ASSERT_TRUE(lookup1.has_value());
  EXPECT_EQ(lookup1->height, block_height);
  EXPECT_EQ(lookup1->events.tx_hash, tx_hash1);
  EXPECT_EQ(lookup1->events.events.size(), 1);
  EXPECT_EQ(lookup1->events.events[0].contract_address, contract_addr1);

  // Lookup second transaction
  auto lookup2 = db->get_tx_record(tx_hash2);
  ASSERT_TRUE(lookup2.has_value());
  EXPECT_EQ(lookup2->height, block_height);
  EXPECT_EQ(lookup2->events.tx_hash, tx_hash2);
  EXPECT_EQ(lookup2->events.events.size(), 1);
  EXPECT_EQ(lookup2->events.events[0].contract_address, contract_addr2);

  // Lookup non-existent transaction
  SHA256Hash tx_hash3;
  std::ranges::fill(tx_hash3, 0x03);
  auto lookup3 = db->get_tx_record(tx_hash3);
  EXPECT_FALSE(lookup3.has_value());
  EXPECT_EQ(lookup3.error(), IndexerErrorCode::kDBNotFound);

  // Test is_tx_included
  auto included1 = db->get_tx_record(tx_hash1);
  ASSERT_TRUE(included1.has_value());

  auto included3 = db->get_tx_record(tx_hash3);
  ASSERT_FALSE(included3.has_value());
  EXPECT_EQ(included3.error(), IndexerErrorCode::kDBNotFound);
}

TEST_F(IndexDBTest, FailedContractIngestRemovesTemporaryFiles)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());
  const auto dropped = drop_contract_index(*db);
  ASSERT_TRUE(dropped.ok()) << dropped.ToString();

  TxEventLog log{};
  log.events.emplace_back();
  const auto consumed = db->consume_events(10, std::vector{log}, {});
  ASSERT_FALSE(consumed.has_value());
  EXPECT_EQ(consumed.error(), IndexerErrorCode::kInternal);
  for (const auto &entry :
       std::filesystem::directory_iterator(tmp_dir_.directory())) {
    const auto name = entry.path().filename().string();
    EXPECT_FALSE(name.starts_with("tx_index_") ||
                 name.starts_with("contract_index_"))
        << name;
  }
}

// Read an SST-backed record, then check its payloads after the database closes.
TEST_F(IndexDBTest, TransactionRecordOwnsDecodedPayloads)
{
  ProposedTransaction body{};
  body.signed_tx.tx.uniquifier.nonce = 42;
  body.signed_tx.tx.invocation.calldata.resize(256);
  std::ranges::fill(body.signed_tx.tx.invocation.calldata, 0x5A);
  TxEventLog log{};
  log.tx_hash = sha256(body.signed_tx.tx);
  TxEmittedEvent event{};
  event.serialized_event.resize(1024);
  std::ranges::fill(event.serialized_event, 0xA5);
  for (int i = 0; i < 64; ++i) {
    log.events.push_back(event);
  }

  auto record = [&] {
    auto db = IndexDB::make_new(tmp_dir_.directory());
    if (!db) {
      ADD_FAILURE() << "Could not create index database";
      return IndexerStatus<IndexDB::TxRecord>(db.error());
    }
    auto consumed = db->consume_events(10, std::vector{log}, std::vector{body});
    if (!consumed) {
      ADD_FAILURE() << "Could not ingest transaction";
      return IndexerStatus<IndexDB::TxRecord>(consumed.error());
    }
    return db->get_tx_record(log.tx_hash);
  }();

  ASSERT_TRUE(record);
  EXPECT_EQ(record->height, 10);
  EXPECT_EQ(record->tx, body);
  EXPECT_EQ(record->events, log);
}

// -------------------------------------------------------------------
// get_events tests
// -------------------------------------------------------------------

// NOLINTBEGIN(misc-include-cleaner)
namespace {

// Build a TxEmittedEvent with num_topics topics (each uniformly filled
// with the given byte), plus 4 bytes of payload.  serialized_event
// layout is num_topics * 32 bytes of topic data followed by payload.
TxEmittedEvent
make_event(ContractAddress const &contract, uint32_t num_topics,
           uint8_t topic_fill_start)
{
  TxEmittedEvent e;
  e.contract_address = contract;
  e.num_topics = num_topics;
  e.serialized_event.resize((num_topics * 32) + 4);
  for (uint32_t t = 0; t < num_topics; ++t) {
    for (size_t i = 0; i < 32; ++i) {
      e.serialized_event[(t * 32) + i] = topic_fill_start + t;
    }
  }
  // Payload bytes
  for (size_t i = 0; i < 4; ++i) {
    e.serialized_event[(num_topics * 32) + i] = 0xAB;
  }
  return e;
}

Topic
topic_filled(uint8_t fill)
{
  Topic t;
  std::ranges::fill(t, fill);
  return t;
}

// Build an EventQuery with sensible defaults.
EventQuery
make_query(EventFilterList filters, IterationOrder order,
           BlockAnchor const &anchor, uint32_t limit = 50)
{
  EventQuery q;
  q.filters = std::move(filters);
  q.order = order;
  q.anchor = anchor;
  q.limit = limit;
  return q;
}

BlockAnchor
anchor_at_height(BlockHeight h)
{
  BlockAnchor a(BlockAnchorKind::AnchorAtHeight);
  a.height() = h;
  return a;
}

EventFilter
filter_with_contracts_no_topics(std::initializer_list<ContractAddress> addrs)
{
  EventFilter f;
  for (auto const &a : addrs) {
    f.contract_addresses.push_back(a);
  }
  return f;
}

} // namespace

TEST_F(IndexDBTest, GetEventsSingleFilterAscending)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx1, tx2;
  std::ranges::fill(tx1, 0x01);
  std::ranges::fill(tx2, 0x02);

  // Block 10: one event; block 11: two events.
  TxEventLog event_log1{};
  event_log1.tx_hash = tx1;
  event_log1.events.push_back(make_event(addr, 0, 0));

  TxEventLog event_log2{};
  event_log2.tx_hash = tx2;
  event_log2.events.push_back(make_event(addr, 0, 0));
  event_log2.events.push_back(make_event(addr, 0, 0));

  ASSERT_TRUE(db->consume_events(10, std::vector{event_log1}, {}));
  ASSERT_TRUE(db->consume_events(11, std::vector{event_log2}, {}));

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));

  auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
  ASSERT_TRUE(page.has_value());
  ASSERT_EQ(page->events.size(), 3);
  EXPECT_EQ(page->events[0].block_height, 10);
  EXPECT_EQ(page->events[1].block_height, 11);
  EXPECT_EQ(page->events[1].sequence_number, 0);
  EXPECT_EQ(page->events[2].block_height, 11);
  EXPECT_EQ(page->events[2].sequence_number, 1);
  EXPECT_EQ(page->latest_block, 11);
  // Full exhaustion: cursor is empty.
  EXPECT_TRUE(page->cursor.empty());
}

TEST_F(IndexDBTest, GetEventsDescendingFromEnd)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx1, tx2;
  std::ranges::fill(tx1, 0x01);
  std::ranges::fill(tx2, 0x02);

  TxEventLog event_log1{};
  event_log1.tx_hash = tx1;
  event_log1.events.push_back(make_event(addr, 0, 0));

  TxEventLog event_log2{};
  event_log2.tx_hash = tx2;
  event_log2.events.push_back(make_event(addr, 0, 0));

  ASSERT_TRUE(db->consume_events(10, std::vector{event_log1}, {}));
  ASSERT_TRUE(db->consume_events(11, std::vector{event_log2}, {}));

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));

  auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderDescending,
                 BlockAnchor(BlockAnchorKind::AnchorAtEnd)));
  ASSERT_TRUE(page.has_value());
  ASSERT_EQ(page->events.size(), 2);
  EXPECT_EQ(page->events[0].block_height, 11);
  EXPECT_EQ(page->events[1].block_height, 10);
}

TEST_F(IndexDBTest, GetEventsPaginationWithCursor)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);

  // Five blocks each with one matching event.
  for (int i = 0; i < 5; ++i) {
    SHA256Hash tx;
    std::ranges::fill(tx, 0x10 + i);
    TxEventLog log{};
    log.tx_hash = tx;
    log.events.push_back(make_event(addr, 0, 0));
    ASSERT_TRUE(db->consume_events(10 + i, std::vector{log}, {}));
  }

  EventFilterList filters1;
  filters1.push_back(filter_with_contracts_no_topics({addr}));

  // First page: ascending from beginning, limit=2.
  auto page1 = db->get_events(
      make_query(std::move(filters1), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning),
                 /*limit=*/2));
  ASSERT_TRUE(page1.has_value());
  ASSERT_EQ(page1->events.size(), 2);
  EXPECT_EQ(page1->events[0].block_height, 10);
  EXPECT_EQ(page1->events[1].block_height, 11);
  ASSERT_FALSE(page1->cursor.empty());

  // Second page: same filter, cursor passed back.
  EventFilterList filters2;
  filters2.push_back(filter_with_contracts_no_topics({addr}));
  EventQuery q2 =
      make_query(std::move(filters2), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning),
                 /*limit=*/2);
  q2.cursor = page1->cursor;
  auto page2 = db->get_events(q2);
  ASSERT_TRUE(page2.has_value());
  ASSERT_EQ(page2->events.size(), 2);
  EXPECT_EQ(page2->events[0].block_height, 12);
  EXPECT_EQ(page2->events[1].block_height, 13);
  ASSERT_FALSE(page2->cursor.empty());

  // Third page exhausts.
  EventFilterList filters3;
  filters3.push_back(filter_with_contracts_no_topics({addr}));
  EventQuery q3 =
      make_query(std::move(filters3), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning),
                 /*limit=*/2);
  q3.cursor = page2->cursor;
  auto page3 = db->get_events(q3);
  ASSERT_TRUE(page3.has_value());
  ASSERT_EQ(page3->events.size(), 1);
  EXPECT_EQ(page3->events[0].block_height, 14);
  EXPECT_TRUE(page3->cursor.empty());
}

TEST_F(IndexDBTest, EventCursorBindsCanonicalFilterSetsAndTopicPositions)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress first{}, second{};
  std::ranges::fill(first, 0xA1);
  std::ranges::fill(second, 0xB2);
  for (uint8_t i = 0; i < 4; ++i) {
    TxEventLog log{};
    std::ranges::fill(log.tx_hash, i + 1);
    log.events.push_back(make_event(i % 2 == 0 ? first : second, 3, 0x10));
    ASSERT_TRUE(db->consume_events(10 + i, TxEventLogBatch{log}, {}));
  }
  EventFilter matching{};
  matching.contract_addresses = {first, second};
  matching.topics.topic0 = {topic_filled(0x10), topic_filled(0x20)};
  matching.topics.topic1 = {topic_filled(0x11), topic_filled(0x21)};
  matching.topics.topic2 = {topic_filled(0x12), topic_filled(0x22)};
  EventFilter other{};
  other.contract_addresses = {second};
  other.topics.topic0 = {topic_filled(0x30)};
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    SCOPED_TRACE(static_cast<int>(order));
    const bool ascending = order == IterationOrder::IterationOrderAscending;
    auto query =
        make_query(EventFilterList{matching, other}, order,
                   BlockAnchor(ascending ? BlockAnchorKind::AnchorAtBeginning
                                         : BlockAnchorKind::AnchorAtEnd),
                   1);
    const auto first_page = db->get_events(query);
    ASSERT_TRUE(first_page && !first_page->cursor.empty());
    query.cursor = first_page->cursor;
    query.limit = 2;
    const auto expected = db->get_events(query);
    ASSERT_TRUE(expected);
    ASSERT_EQ(expected->events.size(), 2);

    // Address/topic alternatives and filter groups are sets. Reordering and
    // duplicates must not invalidate a continuation or change its results.
    auto equivalent = matching;
    equivalent.contract_addresses = {second, first, second};
    equivalent.topics.topic0 = {topic_filled(0x20), topic_filled(0x10),
                                topic_filled(0x20)};
    equivalent.topics.topic1 = {topic_filled(0x21), topic_filled(0x11),
                                topic_filled(0x21)};
    equivalent.topics.topic2 = {topic_filled(0x22), topic_filled(0x12),
                                topic_filled(0x22)};
    auto resumed = query;
    resumed.filters = {other, equivalent, other};
    const auto actual = db->get_events(resumed);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->events, expected->events);
    EXPECT_EQ(actual->cursor, expected->cursor);
    EXPECT_EQ(actual->latest_block, expected->latest_block);

    std::vector<EventFilterList> changed;
    auto different_address = matching;
    different_address.contract_addresses = {first};
    changed.push_back({different_address, other});
    auto different_topic = matching;
    different_topic.topics.topic2 = {topic_filled(0x22)};
    changed.push_back({different_topic, other});
    auto different_position = matching;
    std::swap(different_position.topics.topic0,
              different_position.topics.topic1);
    changed.push_back({different_position, other});
    auto different_grouping = matching;
    different_grouping.topics.topic0 = other.topics.topic0;
    auto regrouped_other = other;
    regrouped_other.topics.topic0 = matching.topics.topic0;
    changed.push_back({different_grouping, regrouped_other});
    changed.push_back({matching});
    changed.emplace_back();
    auto no_addresses = matching;
    no_addresses.contract_addresses.clear();
    changed.push_back({no_addresses, other});
    for (size_t i = 0; i < changed.size(); ++i) {
      SCOPED_TRACE(i);
      resumed.filters = changed[i];
      const auto invalid = db->get_events(resumed);
      ASSERT_FALSE(invalid);
      EXPECT_EQ(invalid.error().code(), IndexerErrorCode::kInvalidCursor);
    }
  }
}

TEST_F(IndexDBTest, GetEventsTopicFilterPartialMatch)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx;
  std::ranges::fill(tx, 0x01);

  // Two events on the same contract:
  //   ev[0]: num_topics=1, topic0 = 0x10 fill
  //   ev[1]: num_topics=3, topic0 = 0x20, topic1 = 0x21, topic2 = 0x22
  // Filter specifies topic0 == 0x20 only.  ev[1] should match (even
  // though it has extra topics); ev[0] should NOT (topic0 differs).
  TxEventLog log{};
  log.tx_hash = tx;
  log.events.push_back(make_event(addr, 1, 0x10));
  log.events.push_back(make_event(addr, 3, 0x20));
  ASSERT_TRUE(db->consume_events(5, std::vector{log}, {}));

  EventFilter f;
  f.contract_addresses.push_back(addr);
  f.topics.topic0.push_back(topic_filled(0x20));
  EventFilterList filters;
  filters.push_back(f);

  auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
  ASSERT_TRUE(page.has_value());
  ASSERT_EQ(page->events.size(), 1);
  EXPECT_EQ(page->events[0].sequence_number, 1);
}

TEST_F(IndexDBTest, GetEventsOrAcrossFilters)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  // Wallet-style use case: "transfers to OR from me".  We fake it
  // with two filters that differ by topic1 vs topic2.
  ContractAddress token;
  std::ranges::fill(token, 0xAA);

  // Three events, all on `token`:
  //   ev[0]: topic0=0x10 (wrong), topic1=0x42 (me)
  //   ev[1]: topic0=0x10, topic1=0x42 (me), topic2=0x99
  //   ev[2]: topic0=0x10, topic1=0x99, topic2=0x42 (me)
  // With topic0 wrong in ev[0], it shouldn't match; ev[1] matches
  // "me in topic1"; ev[2] matches "me in topic2".
  //
  // But make_event fills all topics with a linear pattern so we
  // need a more careful constructor for this: inline below.
  auto make_event_manual = [&](uint32_t n,
                               std::initializer_list<uint8_t> topic_fills) {
    TxEmittedEvent e;
    e.contract_address = token;
    e.num_topics = n;
    e.serialized_event.resize(n * 32);
    size_t idx = 0;
    for (uint8_t f : topic_fills) {
      for (size_t i = 0; i < 32; ++i) {
        e.serialized_event[(idx * 32) + i] = f;
      }
      ++idx;
    }
    return e;
  };

  SHA256Hash tx;
  std::ranges::fill(tx, 0x01);
  TxEventLog log{};
  log.tx_hash = tx;
  log.events.push_back(make_event_manual(2, {0x55, 0x42}));       // ev[0]
  log.events.push_back(make_event_manual(3, {0x10, 0x42, 0x99})); // ev[1]
  log.events.push_back(make_event_manual(3, {0x10, 0x99, 0x42})); // ev[2]
  ASSERT_TRUE(db->consume_events(5, std::vector{log}, {}));

  // Transfer-topic value 0x10, me 0x42.
  Topic transfer_topic = topic_filled(0x10);
  Topic me_topic = topic_filled(0x42);

  EventFilter from_me;
  from_me.contract_addresses.push_back(token);
  from_me.topics.topic0.push_back(transfer_topic);
  from_me.topics.topic1.push_back(me_topic);

  EventFilter to_me;
  to_me.contract_addresses.push_back(token);
  to_me.topics.topic0.push_back(transfer_topic);
  to_me.topics.topic2.push_back(me_topic);

  EventFilterList filters;
  filters.push_back(from_me);
  filters.push_back(to_me);

  auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
  ASSERT_TRUE(page.has_value());
  ASSERT_EQ(page->events.size(), 2);
  EXPECT_EQ(page->events[0].sequence_number, 1);
  EXPECT_EQ(page->events[1].sequence_number, 2);
}

TEST_F(IndexDBTest, GetEventsDedupContractAcrossFilters)
{
  // Two filters both include the same contract.  An event on that
  // contract that matches both filters' topics must be emitted
  // exactly once.
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx;
  std::ranges::fill(tx, 0x01);

  TxEventLog log{};
  log.tx_hash = tx;
  log.events.push_back(make_event(addr, 0, 0));
  ASSERT_TRUE(db->consume_events(1, std::vector{log}, {}));

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));
  filters.push_back(filter_with_contracts_no_topics({addr}));

  auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(page->events.size(), 1);
}

TEST_F(IndexDBTest, GetEventsRejectsEmptyFilters)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  EventQuery q;
  q.order = IterationOrder::IterationOrderAscending;
  q.anchor = BlockAnchor(BlockAnchorKind::AnchorAtBeginning);
  q.limit = 10;
  // q.filters is empty.

  auto page = db->get_events(q);
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(page->events.size(), 0);
  EXPECT_TRUE(page->cursor.empty());
}

TEST_F(IndexDBTest, GetEventsRejectsEmptyContractAddresses)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  EventFilterList filters;
  filters.push_back(EventFilter{}); // contract_addresses empty
  EventQuery q;
  q.filters = filters;
  q.order = IterationOrder::IterationOrderAscending;
  q.anchor = BlockAnchor(BlockAnchorKind::AnchorAtBeginning);
  q.limit = 10;

  auto page = db->get_events(q);
  ASSERT_TRUE(page.has_value());
  EXPECT_EQ(page->events.size(), 0);
}

TEST_F(IndexDBTest, GetEventsAnchorAtHeightInclusive)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  for (int h : {5, 6, 7}) {
    SHA256Hash tx;
    std::ranges::fill(tx, static_cast<uint8_t>(h));
    TxEventLog log{};
    log.tx_hash = tx;
    log.events.push_back(make_event(addr, 0, 0));
    ASSERT_TRUE(db->consume_events(h, std::vector{log}, {}));
  }

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));
  auto page = db->get_events(make_query(std::move(filters),
                                        IterationOrder::IterationOrderAscending,
                                        anchor_at_height(6)));
  ASSERT_TRUE(page.has_value());
  // Anchor=6 inclusive, ascending -> blocks 6 and 7.
  ASSERT_EQ(page->events.size(), 2);
  EXPECT_EQ(page->events[0].block_height, 6);
  EXPECT_EQ(page->events[1].block_height, 7);
}

// Parity port of the legacy ConsumeAndLookupContractEvents test.
// Mixed-contract events within a single TxEventLog (the loop in
// consume_events indexes per-event, not per-tx); per-contract
// filtering returns the right counts and orderings; a contract
// with no events yields an empty page.
TEST_F(IndexDBTest, GetEventsMultiContractInOneTx)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  BlockHeight block_height = 200;
  SHA256Hash tx_hash1, tx_hash2;
  std::ranges::fill(tx_hash1, 0x10);
  std::ranges::fill(tx_hash2, 0x20);

  ContractAddress contract_addr1, contract_addr2;
  std::ranges::fill(contract_addr1, 0xCC);
  std::ranges::fill(contract_addr2, 0xDD);

  // First tx: two events, both from contract1.
  TxEventLog event_log1{};
  event_log1.tx_hash = tx_hash1;
  event_log1.events.push_back(make_event(contract_addr1, 0, 0));
  event_log1.events.push_back(make_event(contract_addr1, 2, 0));

  // Second tx: one event from contract1 (seq 0), one from
  // contract2 (seq 1), interleaved within the same TxEventLog.
  TxEventLog event_log2{};
  event_log2.tx_hash = tx_hash2;
  event_log2.events.push_back(make_event(contract_addr1, 1, 0));
  event_log2.events.push_back(make_event(contract_addr2, 0, 0));

  ASSERT_TRUE(db->consume_events(block_height,
                                 std::vector{event_log1, event_log2}, {}));

  // Query contract1: expect 3 events (tx1 seq 0, tx1 seq 1, tx2 seq 0).
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({contract_addr1}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 3);
    EXPECT_EQ(page->events[0].tx_hash, tx_hash1);
    EXPECT_EQ(page->events[0].sequence_number, 0);
    EXPECT_EQ(page->events[0].emitted_event.contract_address, contract_addr1);
    EXPECT_EQ(page->events[1].tx_hash, tx_hash1);
    EXPECT_EQ(page->events[1].sequence_number, 1);
    EXPECT_EQ(page->events[1].emitted_event.contract_address, contract_addr1);
    EXPECT_EQ(page->events[2].tx_hash, tx_hash2);
    EXPECT_EQ(page->events[2].sequence_number, 0);
    EXPECT_EQ(page->events[2].emitted_event.contract_address, contract_addr1);
  }

  // Query contract2: expect 1 event (tx2 seq 1, since the contract2
  // event was the second in event_log2's events vector).
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({contract_addr2}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 1);
    EXPECT_EQ(page->events[0].tx_hash, tx_hash2);
    EXPECT_EQ(page->events[0].sequence_number, 1);
    EXPECT_EQ(page->events[0].emitted_event.contract_address, contract_addr2);
  }

  // Query a contract address with no events: expect an empty page.
  {
    ContractAddress contract_addr3;
    std::ranges::fill(contract_addr3, 0xEE);
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({contract_addr3}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
    ASSERT_TRUE(page.has_value());
    EXPECT_TRUE(page->events.empty());
    EXPECT_TRUE(page->cursor.empty());
  }
}

TEST_F(IndexDBTest, GetEventsLatestBlockTracking)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  // Initial: no ingestion, latest is 0.
  EXPECT_EQ(*db->latest_block(), 0);

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx;
  std::ranges::fill(tx, 0x01);
  TxEventLog log{};
  log.tx_hash = tx;
  log.events.push_back(make_event(addr, 0, 0));

  ASSERT_TRUE(db->consume_events(42, std::vector{log}, {}));
  EXPECT_EQ(*db->latest_block(), 42);

  // A height at or below the watermark is treated as already seen
  // and skipped; the watermark holds.
  SHA256Hash tx2;
  std::ranges::fill(tx2, 0x02);
  TxEventLog event_log2{};
  event_log2.tx_hash = tx2;
  event_log2.events.push_back(make_event(addr, 0, 0));
  ASSERT_TRUE(db->consume_events(10, std::vector{event_log2}, {}));
  EXPECT_EQ(*db->latest_block(), 42);
}

// A legacy watermark remains authoritative even when its index key is not
// lexicographically last.
TEST_F(IndexDBTest, LegacyWatermarkWithoutDurableProgressReopensLegacyMode)
{
  // Low address, high block.
  ContractAddress addr_low;
  std::ranges::fill(addr_low, 0x01);
  SHA256Hash tx_low;
  std::ranges::fill(tx_low, 0x10);
  TxEventLog log_low{};
  log_low.tx_hash = tx_low;
  log_low.events.push_back(make_event(addr_low, 0, 0));

  // High address, low block.
  ContractAddress addr_high;
  std::ranges::fill(addr_high, 0xFF);
  SHA256Hash tx_high;
  std::ranges::fill(tx_high, 0x20);
  TxEventLog log_high{};
  log_high.tx_hash = tx_high;
  log_high.events.push_back(make_event(addr_high, 0, 0));

  {
    auto db = IndexDB::make_new(tmp_dir_.directory());
    ASSERT_TRUE(db.has_value());
    ASSERT_TRUE(db->consume_events(100, std::vector{log_high}, {}));
    ASSERT_TRUE(db->consume_events(101, std::vector{log_low}, {}));
    EXPECT_EQ(*db->latest_block(), 101);
  }

  // Recognized legacy metadata reopens for reads and continued legacy ingest.
  // Strict epoch initialization remains blocked until an explicit migration.
  auto db = IndexDB::open(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());
  EXPECT_EQ(*db->latest_block(), 101);
  EXPECT_TRUE(db->get_tx_record(tx_low).has_value());
  EXPECT_TRUE(db->get_tx_record(tx_high).has_value());

  SHA256Hash tx_next;
  std::ranges::fill(tx_next, 0x30);
  TxEventLog log_next{};
  log_next.tx_hash = tx_next;
  log_next.events.push_back(make_event(addr_low, 0, 0));
  ASSERT_TRUE(db->consume_events(102, std::vector{log_next}, {}));
  EXPECT_EQ(*db->latest_block(), 102);
  EXPECT_TRUE(db->get_tx_record(tx_next).has_value());
}

// A truly fresh database has neither progress, identities, nor a legacy
// watermark and reopens as uninitialized.
TEST_F(IndexDBTest, FreshDatabaseReopensUninitialized)
{
  {
    auto db = IndexDB::make_new(tmp_dir_.directory());
    ASSERT_TRUE(db.has_value());
    EXPECT_EQ(*db->latest_block(), 0);
  }
  auto db = IndexDB::open(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());
  EXPECT_EQ(*db->latest_block(), 0);
}

TEST_F(IndexDBTest, GetEventsInvalidCursorOrderReturnsInvalidCursor)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx1, tx2;
  std::ranges::fill(tx1, 0x01);
  std::ranges::fill(tx2, 0x02);

  TxEventLog event_log1{};
  event_log1.tx_hash = tx1;
  event_log1.events.push_back(make_event(addr, 0, 0));

  TxEventLog event_log2{};
  event_log2.tx_hash = tx2;
  event_log2.events.push_back(make_event(addr, 0, 0));

  ASSERT_TRUE(db->consume_events(5, std::vector{event_log1}, {}));
  ASSERT_TRUE(db->consume_events(10, std::vector{event_log2}, {}));

  EventCursorPayload payload{};
  payload.method = HistoryCursorMethod::CursorEvents;
  payload.query_hash = cursor::event_query_hash(
      EventFilterList{filter_with_contracts_no_topics({addr})});
  payload.schema_version = cursor::kCursorVersion;
  payload.order = static_cast<IterationOrder>(2);
  payload.block_height = 10;
  payload.tx_hash = tx2;
  payload.sequence_number = 0;
  payload.max_block_height = 10;
  std::string encoded = cursor::encode(payload);

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));
  EventQuery query =
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 BlockAnchor(BlockAnchorKind::AnchorAtBeginning));
  query.cursor.append_range(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t *>(encoded.data()), encoded.size()));

  auto page = db->get_events(query);
  ASSERT_FALSE(page.has_value());
  EXPECT_EQ(page.error().code(), IndexerErrorCode::kInvalidCursor);
}

TEST_F(IndexDBTest, GetEventsCursorlessInvalidOrderReturnsEmpty)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  SHA256Hash tx1;
  std::ranges::fill(tx1, 0x01);

  TxEventLog event_log{};
  event_log.tx_hash = tx1;
  event_log.events.push_back(make_event(addr, 0, 0));

  ASSERT_TRUE(db->consume_events(10, std::vector{event_log}, {}));

  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr}));
  auto page = db->get_events(make_query(std::move(filters),
                                        static_cast<IterationOrder>(2),
                                        anchor_at_height(10)));
  ASSERT_TRUE(page.has_value());
  EXPECT_TRUE(page->events.empty());
  EXPECT_TRUE(page->cursor.empty());
}

namespace {

// One-event TxEventLog for `addr` whose tx hash is uniformly `fill`.
TxEventLog
log_with_tx(ContractAddress const &addr, uint8_t fill)
{
  SHA256Hash tx;
  std::ranges::fill(tx, fill);
  TxEventLog log{};
  log.tx_hash = tx;
  log.events.push_back(make_event(addr, 0, 0));
  return log;
}

} // namespace

TEST_F(IndexDBTest, OutOfOrderIngestHoldsWatermarkUntilGapFills)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);

  // First block defines the base; no need to start at 0.
  ASSERT_TRUE(db->consume_events(7, std::vector{log_with_tx(addr, 0x01)}, {}));
  EXPECT_EQ(*db->latest_block(), 7);

  // Block 9 arrives before block 8: ingested but the watermark holds.
  ASSERT_TRUE(db->consume_events(9, std::vector{log_with_tx(addr, 0x03)}, {}));
  EXPECT_EQ(*db->latest_block(), 7);

  // The gap fills; the watermark drains through the buffered height.
  ASSERT_TRUE(db->consume_events(8, std::vector{log_with_tx(addr, 0x02)}, {}));
  EXPECT_EQ(*db->latest_block(), 9);
}

TEST_F(IndexDBTest, DuplicateIngestIsSkippedEntirely)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);

  ASSERT_TRUE(db->consume_events(7, std::vector{log_with_tx(addr, 0x01)}, {}));

  // Same height again with different content: ignored, success
  // returned, and the conflicting rows are NOT ingested (served
  // history is immutable).
  ASSERT_TRUE(db->consume_events(7, std::vector{log_with_tx(addr, 0x02)}, {}));
  EXPECT_EQ(*db->latest_block(), 7);
  SHA256Hash tx2;
  std::ranges::fill(tx2, 0x02);
  EXPECT_FALSE(db->get_tx_record(tx2).has_value());

  // Below the base: also treated as already-seen.
  ASSERT_TRUE(db->consume_events(3, std::vector{log_with_tx(addr, 0x04)}, {}));
  EXPECT_EQ(*db->latest_block(), 7);
  SHA256Hash tx4;
  std::ranges::fill(tx4, 0x04);
  EXPECT_FALSE(db->get_tx_record(tx4).has_value());
}

TEST_F(IndexDBTest, GetEventsDoesNotServeAboveContiguousWatermark)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);

  ASSERT_TRUE(db->consume_events(10, std::vector{log_with_tx(addr, 0x01)}, {}));
  // Out-of-order: block 12 lands before block 11.
  ASSERT_TRUE(db->consume_events(12, std::vector{log_with_tx(addr, 0x03)}, {}));
  ASSERT_EQ(*db->latest_block(), 10);

  // Ascending full scan stops at the watermark: block 12's rows are
  // ingested but not servable, and the page reports exhaustion
  // (empty cursor) at a consistent cut.
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({addr}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 1);
    EXPECT_EQ(page->events[0].block_height, 10);
    EXPECT_TRUE(page->cursor.empty());
    EXPECT_EQ(page->latest_block, 10);
  }

  // Descending from an explicit anchor above the watermark clamps
  // down to it instead of exposing the pending block.
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({addr}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderDescending,
                   anchor_at_height(12)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 1);
    EXPECT_EQ(page->events[0].block_height, 10);
  }

  // Once the gap fills, everything becomes servable.
  ASSERT_TRUE(db->consume_events(11, std::vector{log_with_tx(addr, 0x02)}, {}));
  ASSERT_EQ(*db->latest_block(), 12);
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({addr}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   BlockAnchor(BlockAnchorKind::AnchorAtBeginning)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 3);
    EXPECT_EQ(page->events[0].block_height, 10);
    EXPECT_EQ(page->events[1].block_height, 11);
    EXPECT_EQ(page->events[2].block_height, 12);
  }
}

TEST_F(IndexDBTest, GetEventsNegativeAnchorIsValidated)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db.has_value());

  ContractAddress addr;
  std::ranges::fill(addr, 0xAA);
  ASSERT_TRUE(db->consume_events(5, std::vector{log_with_tx(addr, 0x01)}, {}));

  // Descending from below the retained range: empty page; the
  // anchor must NOT wrap to the top of the key range and return the
  // newest event.
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({addr}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderDescending,
                   anchor_at_height(-1)));
    ASSERT_TRUE(page.has_value());
    EXPECT_TRUE(page->events.empty());
    EXPECT_TRUE(page->cursor.empty());
  }

  // Ascending from below the retained range clamps up to
  // oldest_block() and serves normally.
  {
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({addr}));
    auto page = db->get_events(
        make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                   anchor_at_height(-1)));
    ASSERT_TRUE(page.has_value());
    ASSERT_EQ(page->events.size(), 1);
    EXPECT_EQ(page->events[0].block_height, 5);
  }
}

// A receipt overwritten at a second height must fail the whole page rather
// than splice the replacement payload into the earlier event-index position.
TEST_F(IndexDBTest, GetEventsShadowedReceiptBlockMismatchFailsPage)
{
  ContractAddress addr_c, addr_d;
  std::ranges::fill(addr_c, 0xC0);
  std::ranges::fill(addr_d, 0xD0);
  SHA256Hash tx;
  std::ranges::fill(tx, 0x42);
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  TxEventLog at_10{};
  at_10.tx_hash = tx;
  at_10.events.push_back(make_event(addr_c, 0, 0));
  TxEventLog at_11{};
  at_11.tx_hash = tx;
  at_11.events.push_back(make_event(addr_d, 0, 0));
  ASSERT_TRUE(db->consume_events(10, std::vector{at_10}, {}));
  ASSERT_TRUE(db->consume_events(11, std::vector{at_11}, {}));
  EventFilterList filters;
  filters.push_back(filter_with_contracts_no_topics({addr_c}));
  const auto page = db->get_events(
      make_query(std::move(filters), IterationOrder::IterationOrderAscending,
                 anchor_at_height(10)));
  ASSERT_FALSE(page);
  EXPECT_EQ(page.error().code(), IndexerErrorCode::kInternal);
}

// NOLINTEND(misc-include-cleaner)

// Real emitted cursors exercise the continuation path, including late pages
// that would otherwise walk most of the dense block again.
TEST_F(IndexDBTest, HistoryCursorsSeekDirectlyWithinDenseBlock)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress address{};
  std::ranges::fill(address, 0xAA);
  std::vector<ProposedTransaction> bodies;
  std::vector<TxEventLog> logs;
  std::vector<SHA256Hash> hashes;
  constexpr std::uint64_t kCount = 64;
  for (std::uint64_t i = 0; i < kCount; ++i) {
    ProposedTransaction body{};
    body.signed_tx.tx.invocation.invoked_address = address;
    body.signed_tx.tx.uniquifier.nonce = i;
    TxEventLog log{};
    log.tx_hash = sha256(body.signed_tx.tx);
    log.events.push_back(make_event(address, 0, 0));
    hashes.push_back(log.tx_hash);
    bodies.push_back(body);
    logs.push_back(log);
  }
  ASSERT_TRUE(db->consume_events(10, logs, bodies));
  std::ranges::sort(hashes);
  ScopedPerfCounting counting;
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    SCOPED_TRACE(static_cast<int>(order));
    const bool ascending = order == IterationOrder::IterationOrderAscending;
    auto expected = hashes;
    if (!ascending)
      std::ranges::reverse(expected);
    EventFilterList filters;
    filters.push_back(filter_with_contracts_no_topics({address}));
    auto events =
        make_query(std::move(filters), order,
                   BlockAnchor(ascending ? BlockAnchorKind::AnchorAtBeginning
                                         : BlockAnchorKind::AnchorAtEnd),
                   1);
    AddressTransactionQuery roots{};
    roots.address = address;
    roots.order = order;
    roots.anchor = events.anchor;
    roots.limit = 1;
    for (size_t i = 0; i < expected.size(); ++i) {
      SCOPED_TRACE(i);
      auto *perf = rocksdb::get_perf_context();
      perf->Reset();
      const auto event_page = db->get_events(events);
      const auto event_steps =
          perf->iter_seek_count + perf->iter_next_count + perf->iter_prev_count;
      ASSERT_TRUE(event_page);
      ASSERT_EQ(event_page->events.size(), 1);
      EXPECT_EQ(event_page->events.front().tx_hash, expected[i]);
      EXPECT_GT(event_steps, 0);
      EXPECT_LE(event_steps, 4);
      events.cursor = event_page->cursor;
      EXPECT_EQ(events.cursor.empty(), i + 1 == expected.size());

      perf->Reset();
      const auto root_page = db->get_transactions_by_address(roots);
      const auto root_steps =
          perf->iter_seek_count + perf->iter_next_count + perf->iter_prev_count;
      ASSERT_TRUE(root_page);
      ASSERT_EQ(root_page->refs.size(), 1);
      EXPECT_EQ(root_page->refs.front().tx_hash, expected[i]);
      EXPECT_GT(root_steps, 0);
      EXPECT_LE(root_steps, 4);
      // Refs come from ROOT_TX keys without reading tx_index rows.
      EXPECT_EQ(perf->get_read_bytes, 0);
      roots.cursor = root_page->cursor;
      EXPECT_EQ(roots.cursor.empty(), i + 1 == expected.size());
    }
  }
}

TEST_F(IndexDBTest, EventCandidateBudgetCountsUniquePositionsBeforeTopics)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress first{}, second{};
  std::ranges::fill(first, 0xAA);
  std::ranges::fill(second, 0xBB);
  TxEventLog log{};
  std::ranges::fill(log.tx_hash, 0x42);
  constexpr uint32_t kCount = 7;
  for (uint32_t i = 0; i < kCount; ++i) {
    log.events.push_back(
        make_event(i % 2 == 0 ? first : second, 1, i % 3 == 0 ? 0x11 : 0x22));
  }
  ASSERT_TRUE(db->consume_events(10, std::vector{log}, {}));
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    for (const auto topic : {uint8_t{0x11}, uint8_t{0xFF}}) {
      SCOPED_TRACE(topic);
      SCOPED_TRACE(static_cast<int>(order));
      const bool ascending = order == IterationOrder::IterationOrderAscending;
      EventFilter filter =
          filter_with_contracts_no_topics({first, second, first});
      filter.topics.topic0.push_back(topic_filled(topic));
      EventFilterList filters{filter, filter};
      filters.push_back(filter_with_contracts_no_topics({second}));
      filters.back().topics.topic0 = filter.topics.topic0;
      auto query =
          make_query(std::move(filters), order,
                     BlockAnchor(ascending ? BlockAnchorKind::AnchorAtBeginning
                                           : BlockAnchorKind::AnchorAtEnd));
      for (uint32_t page_index = 0; page_index < kCount; ++page_index) {
        const uint32_t sequence =
            ascending ? page_index : kCount - 1 - page_index;
        const auto page = db->get_events(query, 1);
        ASSERT_TRUE(page);
        const bool matches = topic == 0x11 && sequence % 3 == 0;
        ASSERT_EQ(page->events.size(), matches ? 1 : 0);
        if (matches) {
          EXPECT_EQ(page->events.front().sequence_number, sequence);
        }
        EXPECT_EQ(page->cursor.empty(), page_index + 1 == kCount);
        if (!page->cursor.empty()) {
          EXPECT_NE(page->cursor, query.cursor);
          const auto decoded =
              cursor::decode(std::string_view(reinterpret_cast<const char *>(
                                                  page->cursor.data()),
                                              page->cursor.size()));
          if (!decoded) {
            ADD_FAILURE() << "Could not decode event cursor";
            return;
          }
          EXPECT_EQ(decoded->sequence_number, sequence);
          EXPECT_EQ(decoded->tx_hash, log.tx_hash);
        }
        query.cursor = page->cursor;
      }
    }
  }
}

TEST_F(IndexDBTest, EventResultLimitStopsBeforeCandidateBudget)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress address{};
  std::ranges::fill(address, 0xAA);
  TxEventLog log{};
  std::ranges::fill(log.tx_hash, 0x42);
  for (unsigned i = 0; i < 4; ++i)
    log.events.push_back(make_event(address, 0, 0));
  ASSERT_TRUE(db->consume_events(10, std::vector{log}, {}));
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    SCOPED_TRACE(static_cast<int>(order));
    const bool ascending = order == IterationOrder::IterationOrderAscending;
    auto query =
        make_query(EventFilterList{filter_with_contracts_no_topics({address})},
                   order,
                   BlockAnchor(ascending ? BlockAnchorKind::AnchorAtBeginning
                                         : BlockAnchorKind::AnchorAtEnd),
                   1);
    for (uint32_t i = 0; i < 4; ++i) {
      const auto page = db->get_events(query, 3);
      ASSERT_TRUE(page);
      ASSERT_EQ(page->events.size(), 1);
      EXPECT_EQ(page->events.front().sequence_number, ascending ? i : 3 - i);
      EXPECT_EQ(page->cursor.empty(), i == 3);
      query.cursor = page->cursor;
    }
    query.cursor.clear();
    query.limit = 50;
    const auto zero_budget = db->get_events(query, 0);
    ASSERT_TRUE(zero_budget);
    ASSERT_EQ(zero_budget->events.size(), 1);
    EXPECT_FALSE(zero_budget->cursor.empty());
  }
}

// Cursor validation and overlapping address streams must share the same
// decoded record. Crossing a transaction boundary must replace that record.
TEST_F(IndexDBTest, EventCacheLoadsEachTransactionOncePerPage)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress first{}, second{};
  std::ranges::fill(first, 0xAA);
  std::ranges::fill(second, 0xBB);
  constexpr uint32_t kEvents = 5;
  constexpr uint32_t kTotal = 2 * kEvents;
  std::vector<TxEventLog> logs(2);
  for (size_t tx = 0; tx < logs.size(); ++tx) {
    std::ranges::fill(logs[tx].tx_hash, static_cast<uint8_t>(0x10 + tx));
    for (uint32_t seq = 0; seq < kEvents; ++seq) {
      auto event = make_event(seq % 2 == 0 ? first : second, 1, 0x11);
      logs[tx].events.push_back(std::move(event));
    }
  }
  ASSERT_TRUE(db->consume_events(10, logs, {}));
  // Legacy ingestion stores a default body when none was supplied.
  const auto record_bytes = sizeof(BlockHeight) +
                            x23::serialize(ProposedTransaction{}).size() +
                            x23::serialize(logs.front()).size();
  ScopedPerfCounting counting;
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    for (const bool match : {false, true}) {
      SCOPED_TRACE(static_cast<int>(order));
      SCOPED_TRACE(match);
      const bool ascending = order == IterationOrder::IterationOrderAscending;
      auto filter = filter_with_contracts_no_topics({first, second, first});
      filter.topics.topic0.push_back(topic_filled(match ? 0x11 : 0xFF));
      auto query =
          make_query(EventFilterList{filter, filter}, order,
                     BlockAnchor(ascending ? BlockAnchorKind::AnchorAtBeginning
                                           : BlockAnchorKind::AnchorAtEnd),
                     3);
      uint32_t offset = 0;
      while (offset < kTotal) {
        const uint32_t scanned = std::min(match ? 3U : 4U, kTotal - offset);
        // Include the previous candidate loaded while checking the cursor.
        const uint32_t first_record = (offset == 0 ? 0 : offset - 1) / kEvents;
        const uint32_t last_record = (offset + scanned - 1) / kEvents;
        auto *perf = rocksdb::get_perf_context();
        perf->Reset();
        const auto page = db->get_events(query, 4);
        ASSERT_TRUE(page);
        EXPECT_EQ(perf->get_read_bytes,
                  (last_record - first_record + 1) * record_bytes);
        ASSERT_EQ(page->events.size(), match ? scanned : 0);
        for (uint32_t i = 0; i < page->events.size(); ++i) {
          const uint32_t position =
              ascending ? offset + i : kTotal - offset - i - 1;
          EXPECT_EQ(page->events[i].tx_hash, logs[position / kEvents].tx_hash);
          EXPECT_EQ(page->events[i].sequence_number, position % kEvents);
          EXPECT_EQ(page->events[i].emitted_event.contract_address,
                    position % kEvents % 2 == 0 ? first : second);
        }
        offset += scanned;
        EXPECT_EQ(page->cursor.empty(), offset == kTotal);
        query.cursor = page->cursor;
      }
    }
  }
}

TEST_F(IndexDBTest, EventCacheLoadsMaximumReceiptOnceForNonmatchingScan)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress address{};
  std::ranges::fill(address, 0xAA);
  TxEventLog log{};
  std::ranges::fill(log.tx_hash, 0x42);
  for (uint32_t i = 0; i < kMaxEventsPerTransaction; ++i) {
    auto event = make_event(address, 1, 0x11);
    event.serialized_event.resize(kMaxEventLength);
    log.events.push_back(std::move(event));
  }
  ASSERT_TRUE(db->consume_events(10, std::vector{log}, {}));
  const auto record_bytes = sizeof(BlockHeight) +
                            x23::serialize(ProposedTransaction{}).size() +
                            x23::serialize(log).size();
  ScopedPerfCounting counting;
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    auto filter = filter_with_contracts_no_topics({address});
    filter.topics.topic0.push_back(topic_filled(0xFF));
    const auto query =
        make_query(EventFilterList{filter}, order,
                   BlockAnchor(order == IterationOrder::IterationOrderAscending
                                   ? BlockAnchorKind::AnchorAtBeginning
                                   : BlockAnchorKind::AnchorAtEnd));
    auto *perf = rocksdb::get_perf_context();
    perf->Reset();
    const auto page = db->get_events(query);
    ASSERT_TRUE(page);
    EXPECT_TRUE(page->events.empty());
    EXPECT_TRUE(page->cursor.empty());
    EXPECT_EQ(perf->get_read_bytes, record_bytes);
  }
}

// A cache hit must still validate the selected event, before topic filtering
// or cursor advancement. Both directions encounter a valid event first.
TEST_F(IndexDBTest, EventCacheRejectsCorruptLaterEvent)
{
  auto db = IndexDB::make_new(tmp_dir_.directory());
  ASSERT_TRUE(db);
  ContractAddress address{};
  std::ranges::fill(address, 0xAA);
  TxEventLog log{};
  std::ranges::fill(log.tx_hash, 0x42);
  for (uint32_t i = 0; i < 3; ++i) {
    log.events.push_back(make_event(address, 1, 0x11));
  }
  log.events[1].num_topics = kMaxTopics + 1;
  ASSERT_TRUE(db->consume_events(10, std::vector{log}, {}));
  for (const auto order : {IterationOrder::IterationOrderAscending,
                           IterationOrder::IterationOrderDescending}) {
    auto filter = filter_with_contracts_no_topics({address});
    filter.topics.topic0.push_back(topic_filled(0xFF));
    auto query =
        make_query(EventFilterList{filter}, order,
                   BlockAnchor(order == IterationOrder::IterationOrderAscending
                                   ? BlockAnchorKind::AnchorAtBeginning
                                   : BlockAnchorKind::AnchorAtEnd));
    const auto initial = db->get_events(query);
    ASSERT_FALSE(initial);
    EXPECT_EQ(initial.error().code(), IndexerErrorCode::kInternal);
    const auto first = db->get_events(query, 1);
    ASSERT_TRUE(first);
    EXPECT_TRUE(first->events.empty());
    ASSERT_FALSE(first->cursor.empty());
    query.cursor = first->cursor;
    const auto continued = db->get_events(query);
    ASSERT_FALSE(continued);
    EXPECT_EQ(continued.error().code(), IndexerErrorCode::kInternal);
  }
}

} // namespace hogd
