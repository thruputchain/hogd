#include <gtest/gtest.h>

#include <algorithm>
#include <cassert>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "auth_claim.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/item_view.h"
#include "hogd/hog_exec/runtime/item/snapshot_storage_item.h"
#include "hogd/hog_exec/runtime/test_util/block_snapshot_server.h"
#include "hogd/hog_exec/runtime/test_util/queue_util.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

class ItemViewTest : public ::testing::Test {
protected:
  void SetUp() override
  {
    // We call [server_.start_server()] before constructing [db_proxy_] because
    // we need to pass [server_]'s port to the proxy.
    server_.start_server(/*port=*/0);
    db_proxy_ = std::make_unique<DatabaseProxy>(
        LocalMockDB{.read_port_number_ = server_.port()});
    concurrent_entries_ =
        std::make_unique<ConcurrentQueueEntries>(AddressAndKey{}, BlockID{1},
                                                 *db_proxy_);
  }

  BlockSnapshotServer server_ = BlockSnapshotServer(/*block_id=*/1);

  std::unique_ptr<DatabaseProxy> db_proxy_;
  // The concurrent entries of the one key these tests use.
  std::unique_ptr<ConcurrentQueueEntries> concurrent_entries_;
  // Holds the bytes of the bytestring items the tests build.
  ItemArena arena_;

  std::unique_ptr<SnapshotStorageItem> make_empty_item()
  {
    assert(db_proxy_);
    AddressAndKey addrkey{};
    auto entry =
        SnapshotStorageItem::make_variant(std::nullopt, addrkey.key, arena_);
    CHECK(entry.has_value());
    return std::make_unique<SnapshotStorageItem>(std::move(entry).value(),
                                                 std::move(addrkey), BlockID{1},
                                                 *db_proxy_);
  }

  std::unique_ptr<SnapshotStorageItem> make_rcq_item()
  {
    AddressAndKey addrkey{};
    auto entry = SnapshotStorageItem::make_variant(
        WireStorageItem(StorageItemType::kItemTypeRetrocausalQueue),
        addrkey.key, arena_);
    CHECK(entry.has_value());
    return std::make_unique<SnapshotStorageItem>(std::move(entry).value(),
                                                 std::move(addrkey), BlockID{1},
                                                 *db_proxy_);
  }

  static void check_eq(QueueEntry const &value, uint32_t expected)
  {
    ASSERT_EQ(value.size(), sizeof(expected));
    ASSERT_EQ(read_entry(value), expected);
  }

  static uint32_t read_entry(QueueEntry const &value)
  {
    assert(value.size() == sizeof(uint32_t));
    uint32_t entry;
    std::memcpy(&entry, value.data(), sizeof(entry));
    return entry;
  }

  template<size_t MaxSize>
  static std::vector<uint32_t>
  read_entries(x23::Vec<QueueEntry, MaxSize> const &entries)
  {
    std::vector<uint32_t> out;
    out.reserve(entries.size());
    for (auto const &entry : entries) {
      out.push_back(read_entry(entry));
    }
    // get_delta() shuffles concurrent consumes in debug builds,
    // so sort for deterministic comparison.
    std::ranges::sort(out);
    return out;
  }
};

TEST_F(ItemViewTest, Exists)
{
  ItemView proxy;
  ASSERT_FALSE(proxy.template get<BytestringItem>());

  Bytestring bytes{0, 1, 2, 3};
  const auto *get_res = proxy.template get<BytestringItem>();
  ASSERT_FALSE(get_res);

  BytestringItem write1(bytes);

  EXPECT_TRUE(proxy.set(write1));

  ASSERT_TRUE(proxy.template get<BytestringItem>());
}

TEST_F(ItemViewTest, SetBytestring)
{
  ItemView proxy;

  Bytestring bytes{0, 1, 2, 3}, bytes2{3, 2, 1, 0};
  EXPECT_TRUE(proxy.set(BytestringItem(bytes)));

  const auto *get_res = proxy.template get<BytestringItem>();
  ASSERT_TRUE(get_res);
  EXPECT_TRUE(std::ranges::equal(get_res->bytes(), bytes));

  EXPECT_TRUE(proxy.set(BytestringItem(bytes2)));
  ASSERT_TRUE(get_res = proxy.template get<BytestringItem>());
  EXPECT_TRUE(std::ranges::equal(get_res->bytes(), bytes2));
}

TEST_F(ItemViewTest, NNIntSetAddPositiveSet)
{
  ItemView proxy;

  ASSERT_FALSE(proxy.template get<NNIntItem>());
  EXPECT_TRUE(
      proxy.set(NNIntItem(to_xdr(int128_t(100)), to_xdr(int128_t(10)))));

  const auto *get_res = proxy.template get<NNIntItem>();

  ASSERT_TRUE(get_res);
  EXPECT_EQ(get_res->base_value_, to_xdr(int128_t(100)));
  EXPECT_EQ(get_res->add_value_, to_xdr(int128_t(10)));

  EXPECT_FALSE(proxy.template get<BytestringItem>());
}

TEST_F(ItemViewTest, NNIntSetAddValidation)
{
  ItemView proxy;
  ASSERT_FALSE(proxy.template get<NNIntItem>());

  EXPECT_TRUE(
      proxy.set(NNIntItem(to_xdr(int128_t(100)), to_xdr(int128_t(-10)))));
  EXPECT_FALSE(
      proxy.set(NNIntItem(to_xdr(int128_t(100)), to_xdr(int128_t(-110)))));
  EXPECT_TRUE(
      proxy.set(NNIntItem(to_xdr(int128_t(100)), to_xdr(int128_t(-100)))));

  EXPECT_TRUE(proxy.set(NNIntItem(to_xdr(int128_t(-10)), to_xdr(int128_t(1)))));
  EXPECT_TRUE(proxy.set(NNIntItem(to_xdr(int128_t(-10)), to_xdr(int128_t(0)))));
  EXPECT_FALSE(
      proxy.set(NNIntItem(to_xdr(int128_t(-10)), to_xdr(int128_t(-1)))));

  EXPECT_TRUE(proxy.set(NNIntItem(to_xdr(int128_t(0)), to_xdr(int128_t(0)))));
  EXPECT_FALSE(proxy.set(NNIntItem(to_xdr(int128_t(0)), to_xdr(int128_t(-1)))));
}

TEST_F(ItemViewTest, RCQRead)
{
  auto item = make_rcq_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  // set up data in db to read
  auto queue = make_queue({
      {make_test_queue_entry(1)},
      {make_test_queue_entry(2), make_test_queue_entry(3)},

      {make_test_queue_entry(4), make_test_queue_entry(5)},

      {make_test_queue_entry(6)},
  });

  server_->impl()->setup_create_queue(AddressAndKey{}, std::move(queue));
  ExecutionModeData execution_mode_data = ProposalModeData();

  auto check_item = [&](std::optional<uint8_t> const &expected_entry,
                        bool advance_cursor) {
    auto r = rcq_item.get_next_item(execution_mode_data, advance_cursor)();
    ASSERT_TRUE(r.has_value());
    if (expected_entry) {
      ASSERT_NE(r.value(), nullptr);
      EXPECT_EQ(*r.value(), make_test_queue_entry(expected_entry.value()));
    }
    else {
      EXPECT_EQ(r.value(), nullptr);
    }
  };

  check_item(1, false);
  check_item(1, false);
  check_item(1, false);
  check_item(1, true);
  check_item(2, false);
  check_item(2, false);
  check_item(2, true);
  check_item(3, false);
  check_item(3, true);
  check_item(4, true);
  check_item(5, false);
  check_item(5, true);
  check_item(6, true);
  check_item(std::nullopt, true);
  check_item(std::nullopt, true);

  // behavior is to read self entries before concurrent entries

  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(8));
  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(9));

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(7)).has_value());

  check_item(7, false);
  check_item(7, true);
  check_item(8, false);
  check_item(8, true);
  check_item(9, false);

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(10)).has_value());

  check_item(10, false);
  check_item(10, true);

  check_item(9, false);
  check_item(9, true);

  check_item(std::nullopt, true);
  check_item(std::nullopt, true);

  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(11));

  check_item(11, false);
  check_item(11, true);
  check_item(std::nullopt, true);
  check_item(std::nullopt, true);

  // Check that we get the exact same pattern during validation
  ExecutionModeData validation_mode_data = ExecutionModeData(
      std::in_place_type_t<ValidationModeData>(),
      std::get<ProposalModeData>(execution_mode_data).proposal_data());

  auto validate_rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  auto check_item_validation = [&](std::optional<uint8_t> const &expected_entry,
                                   bool advance_cursor) {
    auto r =
        validate_rcq_item.get_next_item(validation_mode_data, advance_cursor)();
    ASSERT_TRUE(r.has_value());
    if (expected_entry) {
      ASSERT_NE(r.value(), nullptr);
      EXPECT_EQ(*r.value(), make_test_queue_entry(expected_entry.value()));
    }
    else {
      EXPECT_EQ(r.value(), nullptr);
    }
  };

  // exact same sequence of read and write operations as above
  // but in validation mode, so we should get the exact same result

  check_item_validation(1, false);
  check_item_validation(1, false);
  check_item_validation(1, false);
  check_item_validation(1, true);
  check_item_validation(2, false);
  check_item_validation(2, false);
  check_item_validation(2, true);
  check_item_validation(3, false);
  check_item_validation(3, true);
  check_item_validation(4, true);
  check_item_validation(5, false);
  check_item_validation(5, true);
  check_item_validation(6, true);
  check_item_validation(std::nullopt, true);
  check_item_validation(std::nullopt, true);

  ASSERT_TRUE(
      validate_rcq_item.insert_entry(make_test_queue_entry(7)).has_value());

  check_item_validation(7, false);
  check_item_validation(7, true);
  check_item_validation(8, false);
  check_item_validation(8, true);
  check_item_validation(9, false);

  ASSERT_TRUE(
      validate_rcq_item.insert_entry(make_test_queue_entry(10)).has_value());

  check_item_validation(10, false);
  check_item_validation(10, true);

  check_item_validation(9, false);
  check_item_validation(9, true);

  check_item_validation(std::nullopt, true);
  check_item_validation(std::nullopt, true);

  check_item_validation(11, false);
  check_item_validation(11, true);
  check_item_validation(std::nullopt, true);
  check_item_validation(std::nullopt, true);

  EXPECT_TRUE(
      std::get<ValidationModeData>(validation_mode_data).check_all_consumed());
}

TEST_F(ItemViewTest, CrossTypeOverwriteNNIntToBytestring)
{
  ItemView proxy;

  // Write an NNInt item
  EXPECT_TRUE(proxy.set(NNIntItem(to_xdr(int128_t(42)), to_xdr(int128_t(10)))));
  ASSERT_TRUE(proxy.template get<NNIntItem>());
  EXPECT_EQ(proxy.template get<NNIntItem>()->base_value_, to_xdr(int128_t(42)));

  // Overwrite with a BytestringItem on the same ItemView
  Bytestring bytes{0xDE, 0xAD, 0xBE, 0xEF};
  EXPECT_TRUE(proxy.set(BytestringItem(bytes)));

  // After overwrite, NNIntItem should be gone
  ASSERT_EQ(proxy.template get<NNIntItem>(), nullptr);

  // BytestringItem should be present with the new value
  const auto *bs = proxy.template get<BytestringItem>();
  ASSERT_TRUE(bs);
  EXPECT_TRUE(std::ranges::equal(bs->bytes(), bytes));

  // get_delta should produce a bytestring delta (not NNInt)
  auto [delta, flags] = proxy.get_delta();
  ASSERT_TRUE(delta.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_EQ(delta->type(), StorageDeltaType::kDeltaTypeBytestringSet);
}

constexpr StorageDeltaFlagSet kNoFlags =
    std::to_underlying(StorageDeltaFlags::None);
constexpr StorageDeltaFlagSet kExclusive =
    std::to_underlying(StorageDeltaFlags::ExclusiveLock);

TEST_F(ItemViewTest, FlagsNeedAPendingWrite)
{
  ItemView proxy;
  EXPECT_FALSE(proxy.has_pending_write());
  EXPECT_FALSE(proxy.set_flags(kExclusive));
  EXPECT_EQ(proxy.flags(), kNoFlags);

  // A deletion is a write, so flags attach to it.
  EXPECT_TRUE(proxy.set(DeletedItem{}));
  EXPECT_TRUE(proxy.has_pending_write());
  EXPECT_TRUE(proxy.set_flags(kExclusive));
  EXPECT_EQ(proxy.flags(), kExclusive);
}

TEST_F(ItemViewTest, WritesKeepFlags)
{
  ItemView proxy;
  ASSERT_TRUE(proxy.set(BytestringItem(Bytestring{1, 2})));
  ASSERT_TRUE(proxy.set_flags(kExclusive));

  // A write of another type and a rejected write both leave the flags alone.
  EXPECT_TRUE(proxy.set(NNIntItem(to_xdr(int128_t(5)), to_xdr(int128_t(1)))));
  EXPECT_FALSE(proxy.set(NNIntItem(to_xdr(int128_t(5)), to_xdr(int128_t(-6)))));
  EXPECT_EQ(proxy.flags(), kExclusive);

  auto [delta, flags] = proxy.get_delta();
  ASSERT_TRUE(delta.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_EQ(delta->type(), StorageDeltaType::kDeltaTypeNonnegativeIntSetAdd);
  EXPECT_EQ(flags, kExclusive);
}

TEST_F(ItemViewTest, SetFlagsAddsAndClearFlagsRemoves)
{
  ItemView proxy;
  ASSERT_TRUE(proxy.set(BytestringItem(Bytestring{1})));

  ASSERT_TRUE(proxy.set_flags(kExclusive));
  EXPECT_TRUE(proxy.set_flags(kNoFlags));
  EXPECT_TRUE(proxy.set_flags(kExclusive));
  EXPECT_EQ(proxy.flags(), kExclusive);

  proxy.clear_flags();
  EXPECT_EQ(proxy.flags(), kNoFlags);
  EXPECT_EQ(proxy.get_delta().second, kNoFlags);
  // Clearing drops the flags, not the write.
  EXPECT_TRUE(proxy.template get<BytestringItem>());
}

TEST_F(ItemViewTest, FrameCopiesCarryFlags)
{
  // A frame works on a copy of its parent's view and copies it back only on
  // success, so a flag change must travel with the copy and nowhere else.
  ItemView parent;
  ASSERT_TRUE(parent.set(BytestringItem(Bytestring{1})));

  ItemView child = parent;
  ASSERT_TRUE(child.set_flags(kExclusive));
  EXPECT_EQ(parent.flags(), kNoFlags);

  parent = child;
  EXPECT_EQ(parent.flags(), kExclusive);
}

TEST_F(ItemViewTest, FrameCopiesShareBytestring)
{
  // #4303: a frame's copy of its parent's view shares the bytestring.
  Bytestring const payload(4096, 0x5a);
  ItemView parent;
  ASSERT_TRUE(parent.set(BytestringItem(payload)));
  auto const *parent_data =
      parent.template get<BytestringItem>()->bytes().data();

  ItemView child = parent;
  child.clear_flags();
  EXPECT_EQ(child.template get<BytestringItem>()->bytes().data(), parent_data);

  // Overwriting the child replaces its item and leaves the parent's alone.
  ASSERT_TRUE(child.set(BytestringItem(Bytestring{1})));
  EXPECT_TRUE(std::ranges::equal(child.template get<BytestringItem>()->bytes(),
                                 Bytestring{1}));
  auto const parent_bytes = parent.template get<BytestringItem>()->bytes();
  EXPECT_EQ(parent_bytes.data(), parent_data);
  EXPECT_TRUE(std::ranges::equal(parent_bytes, payload));
}

TEST_F(ItemViewTest, FrameCopiesOfAuthDataChangeIndependently)
{
  // Auth-data changes go through a mutable pointer, so copies must not share
  // state (unlike BytestringItem).
  ItemView parent;
  AddressAuthDataItem item;
  item.change_public_key(0, PublicKeyConfigOpt{});
  ASSERT_TRUE(parent.set(item));

  ItemView child = parent;
  auto *child_item = child.template get<AddressAuthDataItem>();
  ASSERT_TRUE(child_item);
  child_item->change_public_key(1, PublicKeyConfigOpt{});
  child_item->set_required_weight(Weight{2});

  auto parent_delta = parent.get_delta().first;
  ASSERT_TRUE(parent_delta.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(parent_delta->auth_data_change().auth_data_change_signers.size(),
            1U);
  EXPECT_FALSE(parent_delta->auth_data_change().new_required_weight);

  auto child_delta = child.get_delta().first;
  ASSERT_TRUE(child_delta.has_value());
  EXPECT_EQ(child_delta->auth_data_change().auth_data_change_signers.size(),
            2U);
  ASSERT_TRUE(child_delta->auth_data_change().new_required_weight);
  EXPECT_EQ(*child_delta->auth_data_change().new_required_weight, Weight{2});
  // NOLINTEND(bugprone-unchecked-optional-access)

  // The item that was set is a copy too, and is just as unaffected.
  auto item_delta = item.get_delta();
  EXPECT_EQ(item_delta.auth_data_change().auth_data_change_signers.size(), 1U);
}

TEST_F(ItemViewTest, FrameCopiesShareAuthKeys)
{
  // #5111: a frame's copy of its parent's auth view shares the keys.
  ItemView parent;
  AddressAuthDataItem item;
  item.change_public_key(0, PublicKeyConfigOpt{});
  ASSERT_TRUE(parent.set(item));
  auto const *parent_key =
      parent.template get<AddressAuthDataItem>()->public_key_change(0);
  ASSERT_TRUE(parent_key);

  ItemView child = parent;
  auto *child_item = child.template get<AddressAuthDataItem>();
  EXPECT_EQ(child_item->public_key_change(0), parent_key);

  // Changing the child's key replaces it and leaves the parent's alone.
  child_item->change_public_key(0, PublicKeyConfigOpt{});
  EXPECT_NE(child_item->public_key_change(0), parent_key);
  EXPECT_EQ(parent.template get<AddressAuthDataItem>()->public_key_change(0),
            parent_key);
}

// NOLINTBEGIN(bugprone-unchecked-optional-access)
TEST_F(ItemViewTest, FrameCopiesShareQueueEntries)
{
  // #5312: a frame's copy of its parent's queue shares the inserted entries.
  auto item = make_rcq_item();
  auto parent = RetrocausalQueueItem(*item);
  ASSERT_TRUE(parent.insert_entry(make_test_queue_entry(1)).has_value());
  ExecutionModeData mode = ProposalModeData();
  auto parent_entry = parent.get_next_item(mode, /*advance_cursor=*/false)();
  ASSERT_TRUE(parent_entry.has_value() && parent_entry.value() != nullptr);

  auto child = parent;
  auto child_entry = child.get_next_item(mode, /*advance_cursor=*/false)();
  ASSERT_TRUE(child_entry.has_value());
  EXPECT_EQ(child_entry.value(), parent_entry.value());

  // The child's inserts leave the parent's alone.
  ASSERT_TRUE(child.insert_entry(make_test_queue_entry(2)).has_value());
  EXPECT_EQ(read_entries(
                parent.get_delta().retrocausal_queue().insert.added_entries),
            (std::vector<uint32_t>{1}));
}

TEST_F(ItemViewTest, RCQInsertOverflow)
{
  auto item = make_rcq_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);
  for (int i = 0; i < kRetrocausalQueueBlockEntriesMaxLen; i++) {
    ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(i)).has_value());
  }
  ASSERT_FALSE(rcq_item.insert_entry(make_test_queue_entry(0)).has_value());

  // Now check the ordering
  ExecutionModeData mode = ProposalModeData();

  for (int i = 0; i < kRetrocausalQueueBlockEntriesMaxLen; i++) {
    auto res = rcq_item.get_next_item(mode, true)();
    ASSERT_TRUE(res.has_value() && res.value() != nullptr);
    auto const &val = *res.value();
    check_eq(val, i);
  }
  auto res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() == nullptr);
}

TEST_F(ItemViewTest, CurrentBlockConsumeOrder)
{
  auto item = make_rcq_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(1)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(2)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(3)).has_value());

  ExecutionModeData mode = ProposalModeData();

  auto check_read = [&](uint8_t expect, bool advance_cursor) {
    auto res = rcq_item.get_next_item(mode, advance_cursor)();
    ASSERT_TRUE(res.has_value() && res.value() != nullptr);
    auto const &val = *res.value();
    check_eq(val, expect);
  };

  check_read(1, false);

  check_read(1, true);
  check_read(2, true);

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(4)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(5)).has_value());
  check_read(3, true);
  check_read(4, false);
  check_read(4, true);
  check_read(5, true);
}

TEST_F(ItemViewTest, CurrentBlockInsertConsumeSelfDelta)
{
  auto item = make_rcq_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(1)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(2)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(3)).has_value());

  ExecutionModeData mode = ProposalModeData();

  auto check_read = [&](uint8_t expect, bool advance_cursor) {
    auto res = rcq_item.get_next_item(mode, advance_cursor)();
    ASSERT_TRUE(res.has_value() && res.value() != nullptr);
    auto const &val = *res.value();
    check_eq(val, expect);
  };

  check_read(1, false);

  auto delta = rcq_item.get_delta();
  ASSERT_EQ(delta.type(), StorageDeltaType::kDeltaTypeRetrocausalQueue);
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqNoConsume);
  ASSERT_EQ(delta.retrocausal_queue().insert.added_entries.size(), 3);

  check_read(1, true);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.type(), StorageDeltaType::kDeltaTypeRetrocausalQueue);
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  ASSERT_EQ(
      delta.retrocausal_queue().consume.delta()->current_block_consumed.size(),
      0);
  ASSERT_EQ(delta.retrocausal_queue().insert.added_entries.size(), 2);
  check_eq(delta.retrocausal_queue().insert.added_entries[0], 2);
  check_eq(delta.retrocausal_queue().insert.added_entries[1], 3);

  check_read(2, true);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.type(), StorageDeltaType::kDeltaTypeRetrocausalQueue);
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  ASSERT_EQ(
      delta.retrocausal_queue().consume.delta()->current_block_consumed.size(),
      0);
  ASSERT_EQ(delta.retrocausal_queue().insert.added_entries.size(), 1);
  check_eq(delta.retrocausal_queue().insert.added_entries[0], 3);

  check_read(3, true);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.type(), StorageDeltaType::kDeltaTypeRetrocausalQueue);
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  ASSERT_EQ(
      delta.retrocausal_queue().consume.delta()->current_block_consumed.size(),
      0);
  ASSERT_EQ(delta.retrocausal_queue().insert.added_entries.size(), 0);
}

TEST_F(ItemViewTest, PastBlockConsumeDeltaTracksBlockBoundaries)
{
  auto item = make_rcq_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  auto queue = make_queue({
      {make_test_queue_entry(1), make_test_queue_entry(2)},
      {make_test_queue_entry(3), make_test_queue_entry(4)},
  });

  server_->impl()->setup_create_queue(AddressAndKey{}, std::move(queue));

  ExecutionModeData mode = ProposalModeData();

  auto res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 1);

  auto delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.max_fully_consumed_block_number,
            0);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.partial_consumed_number,
            1);
  EXPECT_TRUE(delta.retrocausal_queue()
                  .consume.delta()
                  ->current_block_consumed.empty());
  EXPECT_TRUE(delta.retrocausal_queue().insert.added_entries.empty());

  res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 2);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.max_fully_consumed_block_number,
            1);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.partial_consumed_number,
            0);

  res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 3);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.max_fully_consumed_block_number,
            1);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.partial_consumed_number,
            1);
  EXPECT_TRUE(delta.retrocausal_queue()
                  .consume.delta()
                  ->current_block_consumed.empty());
}

TEST_F(ItemViewTest, CurrentBlockConcurrentConsumeAppearsInDelta)
{
  auto item = make_empty_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(7));
  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(8));

  ExecutionModeData mode = ProposalModeData();

  auto res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 7);

  auto delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.max_fully_consumed_block_number,
            0);
  EXPECT_EQ(delta.retrocausal_queue()
                .consume.delta()
                ->past_block_consume.partial_consumed_number,
            0);
  EXPECT_EQ(
      read_entries(
          delta.retrocausal_queue().consume.delta()->current_block_consumed),
      (std::vector<uint32_t>{7}));
  EXPECT_TRUE(delta.retrocausal_queue().insert.added_entries.empty());

  res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 8);

  delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(
      read_entries(
          delta.retrocausal_queue().consume.delta()->current_block_consumed),
      (std::vector<uint32_t>{7, 8}));
  EXPECT_TRUE(delta.retrocausal_queue().insert.added_entries.empty());
}

TEST_F(ItemViewTest,
       MixedCurrentBlockDeltaKeepsConcurrentConsumesAndLiveSelfInserts)
{
  auto item = make_empty_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(20));

  ExecutionModeData mode = ProposalModeData();

  auto res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 20);

  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(1)).has_value());
  ASSERT_TRUE(rcq_item.insert_entry(make_test_queue_entry(2)).has_value());

  res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 1);

  auto delta = rcq_item.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqConsume);
  EXPECT_EQ(
      read_entries(
          delta.retrocausal_queue().consume.delta()->current_block_consumed),
      (std::vector<uint32_t>{20}));
  ASSERT_EQ(delta.retrocausal_queue().insert.added_entries.size(), 1);
  check_eq(delta.retrocausal_queue().insert.added_entries[0], 2);
}

TEST_F(ItemViewTest, ReplacementItemPreservesConcurrentConsumeDelta)
{
  auto item = make_empty_item();
  auto rcq_item = RetrocausalQueueItem(*item, *concurrent_entries_);

  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(42));
  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(99));

  ExecutionModeData mode = ProposalModeData();

  auto res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 42);

  res = rcq_item.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 99);

  auto replacement = RetrocausalQueueItem::make_replacement_item(
      *concurrent_entries_,
      concurrent_entries_->get_retrocausally_consumed_entries(
          rcq_item.get_retrocausally_consumed_count()));
  auto delta = replacement.get_delta();

  // HogDb places the past-block consume for a replacement; only the
  // concurrent entries consumed before it go on the wire.
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqReplaceConsume);
  EXPECT_EQ(read_entries(
                delta.retrocausal_queue().consume.current_block_consumed()),
            (std::vector<uint32_t>{42, 99}));
  EXPECT_TRUE(delta.retrocausal_queue().insert.added_entries.empty());
}

// A replaced key's queue is built without its snapshot: inserting and
// consuming its own entries reads nothing, and the consume of the committed
// queue is left to HogDb.
TEST_F(ItemViewTest, ReplacementItemReadsOwnEntriesFirst)
{
  auto replacement =
      RetrocausalQueueItem::make_replacement_item(*concurrent_entries_, {});
  EXPECT_TRUE(replacement.replacement_reads_concurrent_entry_next())
      << "with no entries of its own, a read reaches concurrent entries";

  auto delta = replacement.get_delta();
  EXPECT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqReplace);

  ASSERT_TRUE(replacement.insert_entry(make_test_queue_entry(7)).has_value());
  ASSERT_TRUE(replacement.insert_entry(make_test_queue_entry(8)).has_value());
  EXPECT_FALSE(replacement.replacement_reads_concurrent_entry_next());

  ExecutionModeData mode = ProposalModeData();
  auto res = replacement.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 7);
  EXPECT_FALSE(replacement.replacement_reads_concurrent_entry_next())
      << "entry 8 is still unconsumed";
  res = replacement.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 8);
  EXPECT_TRUE(replacement.replacement_reads_concurrent_entry_next());

  // The self consume makes this transaction the consumer.
  delta = replacement.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqReplaceConsume);
  EXPECT_TRUE(
      delta.retrocausal_queue().consume.current_block_consumed().empty());
  EXPECT_TRUE(delta.retrocausal_queue().insert.added_entries.empty());
}

// Past-block entries of the snapshot are never read through a replacement:
// it reads concurrent entries without the key's snapshot item.
TEST_F(ItemViewTest, ReplacementItemSkipsSnapshotBlocks)
{
  auto stored = make_queue({{make_test_queue_entry(1)}});
  server_->impl()->setup_create_queue(AddressAndKey{}, std::move(stored));
  server_->impl()->setup_add_concurrent_rcq_item(AddressAndKey{},
                                                 make_test_queue_entry(5));

  AddressAndKey addrkey{};
  WireStorageItem wire(StorageItemType::kItemTypeRetrocausalQueue);
  wire.metadata().live_entries = 1;
  wire.metadata().max_live_block_num = 1;
  auto entry =
      SnapshotStorageItem::make_variant(std::move(wire), addrkey.key, arena_);
  ASSERT_TRUE(entry.has_value());
  auto snapshot =
      std::make_unique<SnapshotStorageItem>(std::move(entry).value(),
                                            std::move(addrkey), BlockID{1},
                                            *db_proxy_);

  // Read through an ordinary queue, the snapshot's block entry comes first.
  RetrocausalQueueItem committed(*snapshot, *concurrent_entries_);
  ExecutionModeData peek_mode = ProposalModeData();
  auto peeked = committed.get_next_item(peek_mode, false)();
  ASSERT_TRUE(peeked.has_value() && peeked.value() != nullptr);
  check_eq(*peeked.value(), 1);

  auto replacement =
      RetrocausalQueueItem::make_replacement_item(*concurrent_entries_, {});

  ExecutionModeData mode = ProposalModeData();
  auto res = replacement.get_next_item(mode, true)();
  ASSERT_TRUE(res.has_value() && res.value() != nullptr);
  check_eq(*res.value(), 5);

  auto delta = replacement.get_delta();
  ASSERT_EQ(delta.retrocausal_queue().consume.status(),
            RetrocausalQueueConsume::kRcqReplaceConsume);
  EXPECT_EQ(read_entries(
                delta.retrocausal_queue().consume.current_block_consumed()),
            (std::vector<uint32_t>{5}));
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
