#pragma once

#include <concepts>
#include <memory>
#include <utility>

#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"

namespace hogd {

// Lock state that can live in the block's arena once committed: copy_into()
// copies a pending one there, and make_in(arena, args...) builds a fresh one.
template<typename T>
concept arena_placeable = requires(const T &pending, ValueArena &arena) {
  { pending.copy_into(arena) } -> std::same_as<T *>;
};

template<item_lock_unsized T> class PointerLock {
public:
  using change_type = typename T::change_type;

  template<typename... Args> requires std::constructible_from<T, Args...>
  PointerLock(Args &&...args)
    : owned_(std::make_unique<T>(std::forward<Args>(args)...)),
      ptr_(owned_.get())
  {}

  // Keeps T in ctx.arena if it has one, else owns it until publish().
  template<typename... Args> requires arena_placeable<T>
  explicit PointerLock(const LockContext &ctx, const Args &...args)
    : owned_(ctx.arena != nullptr ? nullptr : std::make_unique<T>(args...)),
      ptr_(ctx.arena != nullptr ? T::make_in(*ctx.arena, args...)
                                : owned_.get())
  {}

  T *get() const noexcept { return ptr_; }

  // Whether T lives in the arena, which is where an arena T keeps all it owns.
  bool owns_nothing() const { return owned_ == nullptr; }

  // Under ItemLock's mutex, before readers stop taking it: switches to a copy
  // of T in the arena and returns the owned T to free.
  std::unique_ptr<T> publish(const change_type & /*change*/,
                             const LockContext &ctx) requires arena_placeable<T>
  {
    CHECK_PTR(ctx.arena);
    ptr_ = ptr_->copy_into(*ctx.arena);
    return std::move(owned_);
  }

  HogDbStatus<int128_t> try_atomic_change_lock(const change_type *before,
                                               const change_type *after,
                                               const LockContext &ctx)
  {
    return ptr_->try_atomic_change_lock(before, after, ctx);
  }
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         change_type &after, const LockContext &ctx)
  {
    return ptr_->commit_change(did_finalize, snapshot_cost, after, ctx);
  }
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const
  {
    return ptr_->stage_committed_changes(ctx, changes);
  }

private:
  std::unique_ptr<T> owned_;
  T *ptr_;
};

} // namespace hogd
