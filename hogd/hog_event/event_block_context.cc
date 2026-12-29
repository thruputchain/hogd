#include "hogd/hog_event/event_block_context.h"

#include "hogd/hog_event/indexer_outbox.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <ios>
#include <memory>
#include <span>
#include <string_view>
#include <sys/fcntl.h>
#include <sys/uio.h> // IWYU pragma: keep
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>
#include <version>

#include "event.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/perthread.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "indexer_payload_validation.h"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/debug.h"
#include "x23/fastclock.h"
#include "x23/fileio.h"
#include "x23/serialize.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {

constexpr static size_t kBufferThreshold = 500_KiB;

#ifdef __linux__
bool
EventBlockContext::stream_writeback_enabled()
{
  static const bool enabled = [] {
    const char *value = std::getenv("HOGD_EVENT_STREAM_WRITEBACK");
    return value && std::string_view(value) == "1";
  }();
  return enabled;
}
#endif

void
EventBlockContext::warn_slow_phase(std::string_view phase, BlockID block_id,
                                   std::int64_t elapsed_ns)
{
  if (elapsed_ns > 1'000'000'000) {
    warn("slow block phase phase={} block_id={} elapsed_ns={}", phase, block_id,
         elapsed_ns);
  }
}

x23::UniqueFd
EventBlockContext::create_events_file(std::string_view work_directory,
                                      BlockID block_id)
{
  auto dir = Directory::open(work_directory);
  if (!dir) {
    panic("failed to open work directory: {}", dir.error());
  }
  auto filename = temp_events_filename(work_directory, block_id);
  // See the declaration for why a stale name is unlinked rather than opened
  // in place.
  // NOLINTNEXTLINE(misc-include-cleaner)
  int fd = open(filename.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0666);
  if (fd == -1 && errno == EEXIST) {
    if (unlink(filename.c_str()) != 0) {
      panic("failed to unlink stale temp events file '{}': {}", filename,
            strerror(errno));
    }
    // NOLINTNEXTLINE(misc-include-cleaner)
    fd = open(filename.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0666);
  }
  if (fd == -1) {
    panic("failed to open events file: {}", strerror(errno));
  }
  return x23::UniqueFd(fd);
}

EventBlockContext::EventBlockContext(std::string_view work_directory,
                                     BlockID block_id,
                                     ReusableEventBlockContextData data,
                                     x23::UniqueFd events_file)
  : trie_(std::move(data.trie)), outbound_tree_(std::move(data.outbound_tree)),
    work_directory_(work_directory), block_id_(block_id),
    buffers_(std::move(data.buffers)), events_file_(std::move(events_file))
{
  CHECK(static_cast<bool>(events_file_));
  trie_->clear();
  outbound_tree_->clear();
  {
    auto ul = buffers_.lock_threads();
    buffers_.for_each(ul, [](detail::EventContext &ctx) {
      ctx.buf.clear();
      ctx.event_count = 0;
    });
  }
}

ReusableEventBlockContextData
EventBlockContext::extract_data()
{
  return ReusableEventBlockContextData(std::move(trie_),
                                       std::move(outbound_tree_),
                                       std::move(buffers_));
}

x23::MaybeAsync<bool>
EventBlockContext::add_event(const TxEventLog &event,
                             const ProposedTransaction &body,
                             std::span<const OutboundMessage> outbound)
{
  if (open_executor_handles_.load(std::memory_order_acquire) == 0) {
    return false;
  }

  static PerThread<x23::Buf> serialize_buf;
  const size_t event_xdr_size =
      serialize_event_commitment_leaf(*serialize_buf, event,
                                      body.nondeterministic_proposal_data);

  auto data = std::as_bytes(std::span(*serialize_buf));
  // The commitment leaf is key || value.
  assert(data.size() >= 32);

  auto key = data.subspan(0, 32);
  auto value = data.subspan(32);

  // WARNING: insert must happen BEFORE write_event.  write_event may hand off
  // to a coroutine that waits, which can resume on a different thread. key and
  // value are spans into the static PerThread serialize_buf for this thread --
  // if we waited first, another coroutine on the original thread could
  // overwrite serialize_buf, leaving key/value pointing at stale or freed
  // memory.
  CHECK(trie_->insert(key, value));

  // Also before write_event: the caller's messages may not outlive this call's
  // return. A message the block already has adds nothing to the tree.
  for (const OutboundMessage &message : outbound) {
    outbound_tree_->insert(message);
  }

  // Stream the event log and its body to the events file as one pair. The pair
  // is what the indexer consumes and what restart promotion reads back, so this
  // one file is the block's whole durable record.
  //
  // Both halves go out in a single write_event() call. The staging buffer is
  // only ever flushed between calls, so a flushed chunk always holds whole
  // pairs -- which is what keeps each body associated with its event even
  // though chunks from different threads interleave in the file (#2826).
  //
  // The event half costs nothing to produce: serialize_buf already holds its
  // canonical encoding. The body is encoded once, here, rather than again when
  // the block closes.
  static PerThread<x23::Buf> pair_buf;
  pair_buf->resize_uninitialized(0);
  pair_buf->append_range(std::span(*serialize_buf).first(event_xdr_size));
  auto status = x23::try_serialize_to(&*pair_buf, body);
  CHECK(status.has_value());

  // write_event() copies pair_buf into this thread's staging buffer before it
  // returns, so pair_buf is free for reuse whichever arm comes back.
  auto written = write_event(std::span(*pair_buf));
  if (written.has_value()) {
    return true;
  }
  // Sigh: noexcept, or a failed frame alloc would destroy a live Async.
  return [](x23::MaybeAsync<void> pending) noexcept -> x23::Async<bool> {
    co_await pending;
    co_return true;
  }(std::move(written));
}

SHA256Hash
EventBlockContext::get_root_hash()
{
  trie_->generate_all_hashes(available_parallelism());
  return trie_->get_root_hash();
}

OutboundHash
EventBlockContext::get_outbound_hash() const
{
  return outbound_tree_->root_hash(available_parallelism());
}

void
EventBlockContext::sync_file(x23::CoroGuard const & /*unused*/)
{
  assert(events_file_);
  if (fsync(events_file_.get()) != 0) {
    panic("failed to fsync events file: {}", strerror(errno));
  }
}

void
EventBlockContext::publish_file(x23::CoroGuard const & /*unused*/,
                                SHA256Hash const &hash)
{
  auto old_name = temp_events_filename(work_directory_, block_id_);
  auto new_name = final_events_filename(work_directory_, hash);
  // link() rather than rename(): rename would clobber, and the destination
  // name is shared between blocks (see publish_file's declaration).  EEXIST
  // means another block already published an equally valid file under this
  // root, so keep theirs and drop ours.
  if (link(old_name.c_str(), new_name.c_str()) != 0 && errno != EEXIST) {
    panic("failed to link events file '{}' to '{}': {}", old_name, new_name,
          strerror(errno));
  }
  if (std::remove(old_name.c_str()) != 0) {
    panic("failed to remove temp events file '{}': {}", old_name,
          strerror(errno));
  }
}

void
EventBlockContext::publish_outbound_file(x23::CoroGuard const & /*unused*/,
                                         SHA256Hash const &hash)
{
  auto temp_name = temp_outbound_filename(work_directory_, block_id_);
  // A crash can leave the temp name linked to a published file, so it is
  // unlinked rather than written in place; see create_events_file().
  if (unlink(temp_name.c_str()) != 0 && errno != ENOENT) {
    panic("failed to unlink stale temp outbound file '{}': {}", temp_name,
          strerror(errno));
  }
  // NOLINTNEXTLINE(misc-include-cleaner)
  x23::UniqueFd file(
      open(temp_name.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0666));
  if (!file) {
    panic("failed to open outbound file '{}': {}", temp_name, strerror(errno));
  }
  x23::Buf bytes;
  auto status = x23::try_serialize_to(&bytes, outbound_tree_->leaves());
  CHECK(status.has_value());
  if (auto written = x23::fullwrite(file, x23::BufView(bytes)); !written) {
    panic("failed to write outbound file '{}': {}", temp_name, written.error());
  }
  if (fsync(file.get()) != 0) {
    panic("failed to fsync outbound file '{}': {}", temp_name, strerror(errno));
  }
  auto final_name = final_outbound_filename(work_directory_, hash);
  if (link(temp_name.c_str(), final_name.c_str()) != 0 && errno != EEXIST) {
    panic("failed to link outbound file '{}' to '{}': {}", temp_name,
          final_name, strerror(errno));
  }
  if (std::remove(temp_name.c_str()) != 0) {
    panic("failed to remove temp outbound file '{}': {}", temp_name,
          strerror(errno));
  }
}

x23::Detached
EventBlockContext::flush_buffer_async(std::vector<uint8_t> buf)
{
  co_await get_threadpool().bg();

  {
    x23::CoroGuard g;
    co_await g(lock_);

    if (state_ == BlockState::kAbandoned) {
      // nothing to do, just decrement the pending writes count
      if (--pending_write_count_ == 0) {
        all_writes_done_.store(true);
        // lock_ may resume us on a non-pool thread; pass the pool.
        all_writes_done_.broadcast(&get_threadpool());
      }
      co_return;
    }

    if (state_ == BlockState::kFinished) {
      panic("attempted to flush buffer after block has begun shutting down");
    }
    x23assert(state_ == BlockState::kActive ||
              state_ == BlockState::kFinishing);

    auto r = x23::fullwrite(events_file_, x23::BufView(buf));
    if (!r) [[unlikely]] {
      panic("failed to write events to file: {}", r.error());
    }
    streamed_bytes_ += buf.size();
#ifdef __linux__
    // Initiate writeback of large, already-appended ranges while the
    // executor continues to send events. This is only a hint: closing
    // still fsyncs the complete file and syncs the directory after linking.
    constexpr uint64_t kHintStride = 32ULL * 1024 * 1024;
    if (writeback_enabled_ && !writeback_active_ &&
        streamed_bytes_ - hinted_bytes_ >= kHintStride) {
      const auto start = static_cast<off_t>(hinted_bytes_);
      const auto length = static_cast<off_t>(streamed_bytes_ - hinted_bytes_);
      hinted_bytes_ = streamed_bytes_;
      const int fd = events_file_.get();
      writeback_active_ = true;
      // The pending write count pins the file until we return. Do not
      // hold the append lock during a potentially blocking hint.
      g.reset_no_yield();
      const auto hint_start = x23::fastclock::now();
      int err = 0;
      constexpr unsigned kMaxHintAttempts = 3;
      for (unsigned attempt = 0; attempt < kMaxHintAttempts; ++attempt) {
        if (writeback_test_hook_) {
          err = writeback_test_hook_(fd, start, length);
        }
        else {
          const int result =
              sync_file_range(fd, start, length, SYNC_FILE_RANGE_WRITE);
          err = result == 0 ? 0 : errno;
        }
        if (err != EINTR) {
          break;
        }
      }
      const auto hint_ns = (x23::fastclock::now() - hint_start).count();
      co_await g(lock_);
      writeback_active_ = false;
      ++log_stats.writeback_count;
      log_stats.writeback_ns += hint_ns;
      if (err == 0) {
        log_stats.writeback_bytes += length;
      }
      else if (err == ENOSYS || err == EOPNOTSUPP || err == EINVAL ||
               err == ESPIPE || err == EPERM || err == EACCES ||
               err == ENOMEM || err == EAGAIN || err == EINTR) {
        // Optional capability/resource/policy failure (or repeated signal
        // interruption): disable hints for this file, then use the stock
        // final fsync. Actual I/O errors such as EIO/ENOSPC/EDQUOT may
        // already have been reported by the hint and must fail-stop.
        writeback_enabled_ = false;
        log_stats.writeback_unsupported = true;
      }
      else {
        panic("failed to initiate event file writeback: {}", strerror(err));
      }
    }
#endif
    if (--pending_write_count_ == 0 && state_ != BlockState::kActive) {
      all_writes_done_.store(true);
      // lock_ may resume us on a non-pool thread, so pass the pool explicitly.
      all_writes_done_.broadcast(&get_threadpool());
    }
  }
  // buf clear is out of the critical section holding the lock
  buf.clear();
  co_return;
}

x23::MaybeAsync<void>
EventBlockContext::write_event(std::span<const uint8_t> data)
{
  // This part never waits, so it may use data, which can point at PerThread
  // storage: nothing here can resume on another thread.
#if __cpp_lib_containers_ranges >= 202202L
  buffers_->buf.append_range(data);
#else
  buffers_->buf.insert(buffers_->buf.end(), data.begin(), data.end());
#endif
  buffers_->event_count++;

  if (buffers_->buf.size() < kBufferThreshold) {
    return {};
  }

  // Take the buffer from this thread's slot now; the flush may resume
  // elsewhere.
  std::vector<uint8_t> buf = std::move(buffers_->buf);
  buffers_->buf.clear();
  return flush_full_buffer(std::move(buf));
}

x23::Async<void>
EventBlockContext::flush_full_buffer(std::vector<uint8_t> buf)
{
  {
    // By the time this coroutine returns, pending_write_count_ will have been
    // incremented or the state_ has already been set as kAbandoned or
    // kFinishing and we do not spawn a new detached coroutine
    x23::CoroGuard g;
    co_await g(lock_);
    if (state_ != BlockState::kActive) {
      x23assert(state_ == BlockState::kAbandoned ||
                state_ == BlockState::kFinishing);
      if (state_ == BlockState::kFinishing) {
        // finish_file_write() drains every slot under lock_, which we hold, so
        // any thread's slot will do.
        buffers_->buf.insert(buffers_->buf.end(), buf.begin(), buf.end());
      }
      co_return;
    }
    pending_write_count_++;
  }

  flush_buffer_async(std::move(buf));
}

x23::Async<void>
EventBlockContext::await_pending_writes_done()
{
  [[maybe_unused]] bool looped = false;
  while (true) {
    {
      x23::CoroGuard g;
      co_await g(lock_);
      x23assert(looped || state_ == BlockState::kActive ||
                state_ == BlockState::kAbandoned);
      if (state_ == BlockState::kActive) {
        state_ = BlockState::kFinishing;
      }
      looped = true;
      if (pending_write_count_ == 0) {
        co_return;
      }
    }
    co_await all_writes_done_.wait(false);
  }
}

x23::Async<void>
EventBlockContext::finish_file_write()
{
  x23assert(open_executor_handles_.load(std::memory_order_acquire) == 0);

  auto ts = x23::fastclock::now();
  size_t total_bytes = 0;
  size_t buffers = 0;

  co_await await_pending_writes_done();
  auto ts2 = x23::fastclock::now();
  log_stats.pending_writes_ns = (ts2 - ts).count();
  warn_slow_phase("pending_writes", block_id_, *log_stats.pending_writes_ns);

  x23::CoroGuard g;
  co_await g(lock_);
  x23assert(state_ == BlockState::kFinishing);
  state_ = BlockState::kFinished;

  {
    auto ul = buffers_.lock_threads();

    // Every thread's residual buffer in one writev() where IOV_MAX allows,
    // rather than a write() per thread.
    std::vector<iovec> iov; // NOLINT(misc-include-cleaner)
    buffers_.for_each(ul, [&iov](detail::EventContext &context) {
      iov.push_back({context.buf.data(), context.buf.size()});
    });
    for (const iovec &piece : iov) {
      total_bytes += piece.iov_len;
      buffers += piece.iov_len != 0 ? 1 : 0;
    }
    auto r = x23::fullwritev(events_file_, iov);
    if (!r) [[unlikely]] {
      panic("failed to write events to file: {}", r.error());
    }
  }

  auto ts3 = x23::fastclock::now();
  log_stats.write_events_ns = (ts3 - ts).count();
  log_stats.residual_write_ns = (ts3 - ts2).count();
  log_stats.residual_buffers = buffers;
  log_stats.residual_bytes = total_bytes;
  log_stats.payload_bytes = streamed_bytes_ + total_bytes;
  warn_slow_phase("write_events", block_id_, *log_stats.write_events_ns);
  warn_slow_phase("residual_write", block_id_, *log_stats.residual_write_ns);
  debug("time to write events: {} ns (pending writes {} ns, residual {} ns in "
        "{} buffers) total bytes at end: {}",
        (ts3 - ts).count(), (ts2 - ts).count(), (ts3 - ts2).count(), buffers,
        total_bytes);

  sync_file(g);
  auto ts4 = x23::fastclock::now();
  log_stats.sync_ns = (ts4 - ts3).count();
  warn_slow_phase("sync", block_id_, *log_stats.sync_ns);
  debug("time to sync {} ns,", (ts4 - ts3).count());
}

x23::Async<void>
EventBlockContext::finish_file(SHA256Hash const &hash)
{
  x23::CoroGuard g;
  co_await g(lock_);
  root_hash_ = hash;
  has_root_hash_ = true;
  auto ts4 = x23::fastclock::now();
  // Before the events file, so that an events file under its final name means
  // the block's outbound file is there too.
  publish_outbound_file(g, hash);
  publish_file(g, hash);
  auto ts5 = x23::fastclock::now();
  log_stats.publish_ns = (ts5 - ts4).count();
  warn_slow_phase("publish", block_id_, *log_stats.publish_ns);
  debug("time to publish file: {} ns", (ts5 - ts4).count());
  auto directory = Directory::open(work_directory_, /*create=*/false);
  if (!directory) {
    panic("failed to open events directory after rename: {}",
          directory.error());
  }
  if (auto synced = directory->sync(); !synced) {
    panic("failed to fsync events directory after rename: {}", synced.error());
  }
  file_done_.store(true);
  auto *pool = x23::ThreadPool::get_thread_pool();
  if (!pool) {
    pool = &default_threadpool();
  }
  file_done_.broadcast(pool);
}

x23::Async<void>
EventBlockContext::wait_file_done()
{
  while (!file_done_.load()) {
    co_await file_done_.wait(false);
  }
}

void
EventBlockContext::delete_events_file()
{
  events_file_.reset();
  // Only the temp file is this block's to remove.  Once published, the name is
  // content-addressed and shared with any other block that produced the same
  // event root, so it is reclaimed by refcount in EventRPCContext.
  CHECK(!has_root_hash_);
  auto name = temp_events_filename(work_directory_, block_id_);
  if (std::remove(name.c_str()) != 0) {
    warn("delete_events_file: failed to remove temp file '{}': {}", name,
         strerror(errno));
  }
}

x23::Async<void>
EventBlockContext::await_abandon()
{
  {
    x23::CoroGuard g;
    co_await g(lock_);
    state_ = BlockState::kAbandoned;
    all_executors_closed_.store(true);
    auto *pool = x23::ThreadPool::get_thread_pool();
    if (!pool) {
      pool = &default_threadpool();
    }
    all_executors_closed_.broadcast(pool);
  }
  co_await await_pending_writes_done();
  co_return;
}

EventBlockContext::~EventBlockContext()
{
  assert(state_ != BlockState::kActive);
  assert(pending_write_count_ == 0);

  trie_.reset();
}

void
EventBlockContext::executor_open_block()
{
  open_executor_handles_.fetch_add(1, std::memory_order_release);
  x23assert(all_executors_closed_.load() == false);
}

void
EventBlockContext::executor_close_block()
{
  uint32_t prev =
      open_executor_handles_.fetch_sub(1, std::memory_order_release);
  // Block ids are never reused, so an unmatched or duplicate close cannot
  // arise from RPC timing -- it is a bug in the (trusted) executor. CHECK
  // rather than x23assert: under NDEBUG the unsigned underflow would
  // silently wedge await_all_executors_closed() -- and with it every
  // subsequent close of this block -- forever.
  CHECK(prev > 0);
  if (prev == 1) {
    all_executors_closed_.store(true);
    auto *pool = x23::ThreadPool::get_thread_pool();
    if (!pool) {
      pool = &default_threadpool();
    }
    all_executors_closed_.broadcast(pool);
  }
}

x23::Async<bool>
EventBlockContext::await_all_executors_closed()
{
  while (open_executor_handles_.load(std::memory_order_acquire) > 0) {
    co_await all_executors_closed_.wait(false);
    x23::CoroGuard g;
    co_await g(lock_);
    if (state_ == BlockState::kAbandoned) {
      co_return false;
    }
  }
  co_return true; // All executors closed normally
}

std::expected<EventBlockPairs, std::string>
parse_events_file_pairs(std::span<const uint8_t> bytes, std::string_view name)
{
  // The file is a flat run of [TxEventLog][ProposedTransaction] pairs.
  // Each decoder reports how many bytes it consumed.
  EventBlockPairs pairs;
  size_t offset = 0;
  while (offset < bytes.size()) {
    TxEventLog event;
    ProposedTransaction body;
    auto used = x23::try_deserialize_from(
        &event, x23::BufViewEnd(x23::BufView(bytes.data() + offset,
                                             bytes.size() - offset)));
    if (!used) [[unlikely]] {
      return std::unexpected(
          std::format("malformed events file {}: {}", name, used.error()));
    }
    offset += *used;
    if (offset >= bytes.size()) {
      return std::unexpected(
          std::format("events file {} ends with an event log that has no "
                      "transaction body",
                      name));
    }
    used = x23::try_deserialize_from(&body,
                                     x23::BufViewEnd(
                                         x23::BufView(bytes.data() + offset,
                                                      bytes.size() - offset)));
    if (!used) [[unlikely]] {
      return std::unexpected(
          std::format("malformed events file {}: {}", name, used.error()));
    }
    offset += *used;
    pairs.event_logs.push_back(std::move(event));
    pairs.tx_bodies.push_back(std::move(body));
  }
  return pairs;
}

std::expected<EventBlockPairs, std::string>
read_final_events_file(std::string_view work_directory, SHA256Hash const &hash)
{
  const std::string name =
      EventBlockContext::final_events_filename(work_directory, hash);
  std::ifstream file(name, std::ios::binary | std::ios::ate);
  if (!file) {
    return std::unexpected(std::format("failed to open events file {}", name));
  }
  const std::streamoff size = file.tellg();
  if (size < 0) {
    return std::unexpected(std::format("failed to size events file {}", name));
  }
  // A block's pairs were bounded to the pull RPC's replay limit at
  // publication, so a larger file cannot be a valid events file.  Rejecting
  // before the allocation keeps a corrupt or sparse file a clean fail-closed
  // error instead of an unbounded allocation.
  if (std::cmp_greater(size, kMaxIndexerOutboxPayloadBytes)) {
    return std::unexpected(
        std::format("events file {} exceeds replayable payload size", name));
  }
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  file.seekg(0);
  if (size > 0 && !file.read(reinterpret_cast<char *>(bytes.data()), size)) {
    return std::unexpected(std::format("failed to read events file {}", name));
  }
  return parse_events_file_pairs(bytes, name);
}

} // namespace hogd
