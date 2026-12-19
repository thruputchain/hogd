#pragma once

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/fcntl.h>
#include <sys/types.h>
#include <utility>
#include <vector>

#include "event.hh"
#include "event_outbox_internal.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/perthread.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/container/merkle/node.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "indexer.hh"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/threadpool.h"

namespace hogd {

namespace detail {
struct EventContext {
  std::vector<uint8_t> buf;
  uint32_t event_count = 0;
};

// An event log paired with the transaction body that produced it.  The two are
// stored together in a single PerThread container (rather than in two separate
// PerThread<T> containers) so they are always flattened in one shared traversal
// order at commit.  Keeping them in independent PerThread containers allowed
// the per-index body/event association to cross, because PerThread<T> registers
// threads in a type-local order that can differ between T's (see issue #2826).
struct EventWithBody {
  TxEventLog event;
  ProposedTransaction body;
};

} // namespace detail

using EventWithBodyBatch = std::vector<detail::EventWithBody>;

struct ReusableEventBlockContextData {
  ReusableEventBlockContextData(std::unique_ptr<MerkleTriePrefix> trie,
                                std::unique_ptr<OutboundTree> outbound_tree,
                                PerThread<detail::EventContext> buffers)
    : trie(std::move(trie)), outbound_tree(std::move(outbound_tree)),
      buffers(std::move(buffers))
  {}

  std::unique_ptr<MerkleTriePrefix> trie;
  std::unique_ptr<OutboundTree> outbound_tree;
  PerThread<detail::EventContext> buffers;

  ReusableEventBlockContextData(
      ReusableEventBlockContextData &&other) noexcept = default;
  ReusableEventBlockContextData &
  operator=(ReusableEventBlockContextData &&other) noexcept = default;

  ReusableEventBlockContextData(ReusableEventBlockContextData const &) = delete;
  ReusableEventBlockContextData &
  operator=(ReusableEventBlockContextData const &) = delete;
};

// The event logs and transaction bodies a block streamed to its events file.
struct EventBlockPairs {
  TxEventLogBatch event_logs;
  ProposedTransactionBatch tx_bodies;
};

// Parses the byte contents of a finalized events file: a flat sequence of
// [TxEventLog][ProposedTransaction] pairs with no header or counts. [name] is
// used in diagnostics only.
std::expected<EventBlockPairs, std::string>
parse_events_file_pairs(std::span<const uint8_t> bytes, std::string_view name);

// Reads back a finalized events file, which is a flat sequence of
// [TxEventLog][ProposedTransaction] pairs.
//
// The file is content-addressed by the block's event root, which is exactly
// the finalized ProposalHeader.events_hash, so promotion can open the right
// file directly instead of searching. Pair order follows whichever per-thread
// buffer flushed first and is not significant: the indexer does not depend on
// it, and promotion re-derives the event and transaction roots from the pairs.
std::expected<EventBlockPairs, std::string>
read_final_events_file(std::string_view work_directory, SHA256Hash const &hash);

class EventBlockContext {
public:
  // Open initializes before publishing the context. Close owns these fields
  // until its operation reservation is released; its file-write task is joined
  // before then. Commit reads them while holding its operation reservation.
  struct BlockLogStats {
    std::optional<std::int64_t> open_lock_wait_ns;
    std::optional<std::int64_t> close_lock_wait_ns;
    std::optional<std::int64_t> commit_lock_wait_ns;
    std::optional<std::int64_t> write_events_ns;
    std::optional<std::int64_t> pending_writes_ns;
    std::optional<std::int64_t> residual_write_ns;
    std::optional<size_t> residual_buffers;
    // Bytes in the close-time residual write; earlier buffer flushes are
    // not counted (the old "total bytes at end" value).
    std::optional<size_t> residual_bytes;
    uint64_t payload_bytes = 0;
    size_t writeback_count = 0;
    uint64_t writeback_bytes = 0;
    uint64_t writeback_ns = 0;
    bool writeback_unsupported = false;
    std::optional<std::int64_t> sync_ns;
    std::optional<std::int64_t> publish_ns;
    std::optional<double> wait_executors_closed_s;
    std::optional<double> wait_lock_s;
    std::optional<double> prepare_context_and_async_s;
    std::optional<double> close_total_s;
    std::optional<std::int64_t> close_total_ns;
  } log_stats;

#ifdef __linux__
  // Test-only syscall replacement. Install before opening executor handles.
  // Return zero on success, otherwise an errno value.
  void
  set_stream_writeback_test_hook(std::function<int(int, off_t, off_t)> hook)
  {
    writeback_enabled_ = true;
    writeback_test_hook_ = std::move(hook);
  }
#endif

  static void warn_slow_phase(std::string_view phase, BlockID block_id,
                              std::int64_t elapsed_ns);
  static std::string temp_events_filename(std::string_view work_directory,
                                          BlockID block_id)
  {
    return std::string(work_directory) + "/" + std::to_string(block_id) +
           ".events_temp";
  }
  static std::string final_events_filename(std::string_view work_directory,
                                           SHA256Hash hash)
  {
    return std::string(work_directory) + "/" +
           encode_hex(std::as_bytes(std::span(hash))) + ".events";
  }
  static std::string temp_outbound_filename(std::string_view work_directory,
                                            BlockID block_id)
  {
    return std::string(work_directory) + "/" + std::to_string(block_id) +
           ".outbound_temp";
  }
  // The block's outbound messages, beside its events file and under the same
  // event root.
  static std::string final_outbound_filename(std::string_view work_directory,
                                             SHA256Hash hash)
  {
    return std::string(work_directory) + "/" +
           encode_hex(std::as_bytes(std::span(hash))) + ".outbound";
  }

  // Creates this block's temp events file, <block_id>.events_temp, and
  // returns it open for writing.  Fail-stops on any error.
  //
  // The temp name is only unique among live blocks: block ids are
  // process-local, so a crash can leave a temp file behind under a name a
  // later run reuses.  Worse than a stale tail, that leftover can be a hard
  // link to a PUBLISHED events file -- publish_file() links the final name
  // before unlinking the temp name, and a crash between the two leaves both
  // names on one inode -- so opening it in place (with O_TRUNC or otherwise)
  // would corrupt the published file through the shared inode.  Unlinking the
  // stale name first breaks any such link, and O_EXCL guarantees this block
  // writes a fresh, empty inode of its own.
  //
  // This is a separate step from construction so EventRPCContext can do the
  // disk I/O before it takes its global lock: a constructor that opened the
  // file itself would put a syscall on every open_block() critical section.
  static x23::UniqueFd create_events_file(std::string_view work_directory,
                                          BlockID block_id);

  // [events_file] is the descriptor create_events_file() returned for this
  // block.
  EventBlockContext(std::string_view work_directory, BlockID block_id,
                    x23::UniqueFd events_file)
    : trie_(std::make_unique<MerkleTriePrefix>(
          /*alocator_type=*/Allocator<Node>::Type::kBump)),
      outbound_tree_(std::make_unique<OutboundTree>()),
      work_directory_(work_directory), block_id_(block_id),
      events_file_(std::move(events_file))
  {
    CHECK(static_cast<bool>(events_file_));
  }

  EventBlockContext(std::string_view work_directory, BlockID block_id,
                    ReusableEventBlockContextData data,
                    x23::UniqueFd events_file);

  ReusableEventBlockContextData extract_data();

  // Gives up the events file descriptor without closing it.  The block must
  // be settled: nothing writes to the file once it is published or abandoned.
  //
  // This exists so the descriptor can be closed outside EventRPCContext's
  // global lock.  Unlinking a name whose descriptor is still open only drops
  // the directory entry; the kernel frees the file's blocks at the last
  // close, and for a large events file that is milliseconds of filesystem
  // work.  Letting ~EventBlockContext close it inside the lock made every
  // concurrent open_block() wait on it.
  x23::UniqueFd take_events_fd() noexcept { return std::move(events_file_); }

  ~EventBlockContext();

  // Returns false if no executor handle is open (i.e. executor_open_block()
  // was not called). Events must only be emitted while an executor handle is
  // held.
  //
  // Keep [body] paired with its event log for the durable indexer outbox. Its
  // nondeterministic proposal data, but not its signature wrapper, is hashed
  // into the consensus event trie.
  //
  // [outbound] is the transaction's outbound messages, for the block's
  // outbound tree, which finish_file() writes beside the events file.
  x23::MaybeAsync<bool> add_event(const TxEventLog &event,
                                  const ProposedTransaction &body,
                                  std::span<const OutboundMessage> outbound);
  SHA256Hash get_root_hash();
  // The root of the block's outbound tree (ProposalHeader::outbound_hash):
  // every message add_event() was given, each once.
  OutboundHash get_outbound_hash() const;
  x23::Async<void> finish_file_write();
  x23::Async<void> finish_file(SHA256Hash const &hash);

  x23::Async<void> wait_file_done();
  void delete_events_file();

  // Set once the block has published its events file; the name is shared, so
  // reclamation is EventRPCContext's job rather than this context's.
  bool has_root_hash() const { return has_root_hash_; }
  SHA256Hash const &root_hash() const
  {
    CHECK(has_root_hash_);
    return root_hash_;
  }

  void set_block_height(BlockHeight h)
  {
    CHECK_EQ(block_height_, -1);
    block_height_ = h;
  }
  BlockHeight block_height() const
  {
    CHECK_NE(block_height_, -1);
    return block_height_;
  }

  x23::Async<void> await_abandon();
  x23::Async<bool> is_abandoned()
  {
    x23::CoroGuard g;
    co_await g(lock_);
    co_return state_ == BlockState::kAbandoned;
  }

  // Executor handle tracking - count of executors with open handles to this
  // block
  void executor_open_block();
  // Fail-stops (CHECK) on a close with no open handle: block ids are never
  // reused, so an unmatched close is an executor bug, and letting the count
  // underflow would wedge await_all_executors_closed() forever.
  void executor_close_block();
  // Waits for all executors to close.
  // Returns true if all executors closed normally, false if block was abandoned
  x23::Async<bool> await_all_executors_closed();

  void set_closing() { closing_.store(true, std::memory_order_release); }
  bool closing() { return closing_.load(std::memory_order_acquire); }

private:
  // Appends [data] to this thread's staging buffer. Comes back in the value
  // arm unless the buffer reached kBufferThreshold, in which case the full
  // buffer has already been taken from the slot and the Async arm flushes it.
  x23::MaybeAsync<void> write_event(std::span<const uint8_t> data);
  x23::Async<void> flush_full_buffer(std::vector<uint8_t> buf);

  // Flush the current thread's buffer to the file.
  // WILL PANIC if the block has begun shutting down
  // (i.e. if finish_file_write() has been called).
  // That would indicate a race between the block finishing
  // and a call to add_event().  We must synchronize those calls,
  // so that we do not nondeterministically exclude events from the block.
  x23::Detached flush_buffer_async(std::vector<uint8_t> buf);
  void sync_file(x23::CoroGuard const &g);
  // Publishes the temp file under its content-addressed name, first writer
  // wins.
  //
  // The name is many-to-one over blocks, not one-to-one: every empty block
  // shares one name (the empty-trie root is a constant), and two identical
  // nominations share one.  So the file is not owned by the block that created
  // it, and a link() that treats EEXIST as success is what keeps it immutable
  // once published -- a rename would let a later block silently replace an
  // earlier block's durable record.
  //
  // An already-present file is equally valid, not necessarily byte-identical:
  // a shared event root pins the event logs and the nondeterministic proposal
  // data, but pair order follows per-thread flush order, and the signature
  // wrappers are outside both consensus roots.  Which copy survives is
  // therefore not observable to anything that validates against the header.
  //
  // Because the name outlives its creator, no block may unlink it on its own
  // authority.  EventRPCContext refcounts the name across live block contexts
  // and reclaims it when the last holder is torn down.
  void publish_file(x23::CoroGuard const & /*unused*/, SHA256Hash const &hash);
  // Writes the outbound tree's leaves as <event root>.outbound the same way: a
  // temp file of this block's, then a link that keeps a file already there.
  void publish_outbound_file(x23::CoroGuard const & /*unused*/,
                             SHA256Hash const &hash);

  static x23::ThreadPool &get_threadpool()
  {
    auto *threadpool = x23::ThreadPool::get_thread_pool();
    if (!threadpool) {
      threadpool = &default_threadpool();
    }
    return *threadpool;
  }

  std::atomic<bool> closing_ = false;

  x23::Async<void> await_pending_writes_done();

  std::unique_ptr<MerkleTriePrefix> trie_;
  std::unique_ptr<OutboundTree> outbound_tree_;
  std::string work_directory_;
  BlockID block_id_;

  PerThread<detail::EventContext> buffers_;

  // State transitions:
  // kActive -> kFinishing -> kFinished
  // kActive -> kAbandoned
  //
  // Finishing or Abandoned signals the add_event method
  // to stop dispatching async event writes.
  enum class BlockState : int32_t {
    kActive,
    kAbandoned,
    kFinishing,
    kFinished,
  };

  x23::CoroLock lock_;
  BlockState state_ = BlockState::kActive;
  uint32_t pending_write_count_ = 0;

  x23::CoroFutex<bool> all_writes_done_ = false;

  // Executor handle tracking - count of executors with open handles
  std::atomic<uint32_t> open_executor_handles_ = 0;
  x23::CoroFutex<bool> all_executors_closed_ = false;

  x23::UniqueFd events_file_;
  // Protected by lock_. Never substitutes for final file fsync.
  uint64_t streamed_bytes_ = 0;
#ifdef __linux__
  static bool stream_writeback_enabled();
  bool writeback_enabled_ = stream_writeback_enabled();
  uint64_t hinted_bytes_ = 0;
  bool writeback_active_ = false;
  std::function<int(int, off_t, off_t)> writeback_test_hook_;
#endif
  BlockHeight block_height_ = -1;
  SHA256Hash root_hash_{};
  bool has_root_hash_ = false;
  x23::CoroFutex<bool> file_done_ = false;
};

} // namespace hogd
