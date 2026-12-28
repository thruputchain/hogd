#include <gtest/gtest.h>

#include <atomic>
#include <latch>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

#include "hogd/base/perthread_arc.h"

namespace hogd {

TEST(PerThreadARCTest, BasicUsage)
{
  PerThreadARC<int> arc(1);

  EXPECT_TRUE(arc.try_acquire_reference());
  EXPECT_TRUE(arc.try_acquire_reference());
  EXPECT_FALSE(arc.release_reference());
  EXPECT_FALSE(arc.initiate_shutdown());
  EXPECT_TRUE(arc.release_reference());
}

TEST(PerThreadARCTest, NoReferences)
{
  PerThreadARC<int> arc;
  EXPECT_TRUE(arc.initiate_shutdown());
}

TEST(PerThreadARCTest, NeverModifiedObject)
{
  PerThreadARC<int> arc(1);
}

TEST(PerThreadARCTest, NotShutdownObject)
{
  PerThreadARC<int> arc(1);
  EXPECT_TRUE(arc.try_acquire_reference());
  EXPECT_FALSE(arc.release_reference());
}

TEST(PerThreadARCTest, TryAcquireAfterShutdown)
{
  PerThreadARC<int> arc{};
  EXPECT_TRUE(arc.try_acquire_reference());
  EXPECT_FALSE(arc.initiate_shutdown());
  EXPECT_FALSE(arc.try_acquire_reference());
  EXPECT_TRUE(arc.release_reference());
}

TEST(PerThreadARCTest, DifferentThreadsAcquireAndRelease)
{
  PerThreadARC<int> arc{};

  std::atomic<bool> done{false};
  std::atomic<bool> t1_done{false};
  std::atomic<bool> t2_done{false};

  std::jthread t1([&] {
    EXPECT_TRUE(arc.try_acquire_reference());
    EXPECT_TRUE(arc.try_acquire_reference());
    t1_done.store(true);
    t1_done.notify_all();
    done.wait(false);
  });

  std::jthread t2([&] {
    EXPECT_FALSE(arc.release_reference());
    t2_done.store(true);
    t2_done.notify_all();
    done.wait(false);
  });

  t1_done.wait(false);
  t2_done.wait(false);

  EXPECT_FALSE(arc.initiate_shutdown());
  EXPECT_TRUE(arc.release_reference());

  done.store(true);
  done.notify_all();
}

// Test PerThreadARCRef basic usage
TEST(PerThreadARCRefTest, BasicUsage)
{
  PerThreadARC<int> arc(42);
  EXPECT_TRUE(arc.try_acquire_reference());

  {
    PerThreadARCRef<int> ref(&arc);

    // Test pointer-like dereference
    EXPECT_EQ(*ref, 42);
    *ref = 100;
    EXPECT_EQ(*ref, 100);

    // Test arrow operator
    int *ptr = ref.operator->();
    EXPECT_EQ(*ptr, 100);

    // Test bool conversion
    EXPECT_TRUE(ref);

    // Release reference before destruction
    EXPECT_FALSE(ref.release_reference());
  }

  EXPECT_TRUE(arc.initiate_shutdown());
}

TEST(PerThreadARCRefTest, NullPointer)
{
  PerThreadARCRef<int> ref(nullptr);

  // Null pointer should be false in bool context
  EXPECT_FALSE(ref);

  // Should not be active, so destructor should not assert
  // (active_ is false for null pointer)
}

TEST(PerThreadARCRefTest, MoveSemantics)
{
  PerThreadARC<int> arc(99);
  EXPECT_TRUE(arc.try_acquire_reference());

  {
    PerThreadARCRef<int> ref1(&arc);
    EXPECT_EQ(*ref1, 99);
    EXPECT_TRUE(ref1);

    // Move constructor
    PerThreadARCRef<int> ref2(std::move(ref1));
    EXPECT_EQ(*ref2, 99);
    EXPECT_TRUE(ref2);
    // ref1 is moved-from (active_ is false), but arc_ is still non-null
    // so bool conversion still returns true, but destructor won't assert

    EXPECT_FALSE(ref2.release_reference());
  }

  EXPECT_TRUE(arc.initiate_shutdown());
}

TEST(PerThreadARCRefTest, ConstAccess)
{
  PerThreadARC<int> arc(123);
  EXPECT_TRUE(arc.try_acquire_reference());

  PerThreadARCRef<int> ref(&arc);

  {

    auto const &rr = ref;

    // Test const dereference
    EXPECT_EQ(*rr, 123);

    // Test const arrow operator
    const int *ptr = rr.operator->();
    EXPECT_EQ(*ptr, 123);
  }

  EXPECT_FALSE((ref.release_reference()));

  EXPECT_TRUE(arc.initiate_shutdown());
}

// Regression: release_reference() on a fresh thread (one that has never touched
// this ARC) transiently sets the threadlocal refcount to kUninitializedValue-1
// via fetch_sub before acquiring the thread lock. If initiate_shutdown()
// iterates threadlocals in that window, it must tolerate this transient value.
TEST(PerThreadARCTest, ShutdownRacesWithCrossThreadRelease)
{
  for (int iter = 0; iter < 1000; iter++) {
    PerThreadARC<int> arc(0);
    ASSERT_TRUE(arc.try_acquire_reference());

    std::atomic<int> barrier{0};
    std::atomic<bool> t_released{false};
    std::atomic<bool> shutdown_done{false};

    std::jthread t([&] {
      barrier.fetch_add(1, std::memory_order_release);
      while (barrier.load(std::memory_order_acquire) < 2) {
      }
      bool r = arc.release_reference();
      t_released.store(r, std::memory_order_release);
      // Keep thread alive until shutdown completes so TLS cleanup
      // sees kShutdownValue (Refcount destructor asserts count_ <= 0).
      shutdown_done.wait(false, std::memory_order_acquire);
    });

    barrier.fetch_add(1, std::memory_order_release);
    while (barrier.load(std::memory_order_acquire) < 2) {
    }
    bool shutdown_result = arc.initiate_shutdown();
    shutdown_done.store(true, std::memory_order_release);
    shutdown_done.notify_all();

    t.join();

    bool t_rel = t_released.load(std::memory_order_acquire);
    EXPECT_NE(shutdown_result, t_rel) << "iteration " << iter;
  }
}

// Same race but for try_acquire_reference: fetch_add on a fresh thread
// transiently sets the threadlocal to kUninitializedValue+1 before the lock.
TEST(PerThreadARCTest, ShutdownRacesWithCrossThreadAcquire)
{
  for (int iter = 0; iter < 1000; iter++) {
    PerThreadARC<int> arc(0);

    std::atomic<int> barrier{0};
    std::atomic<bool> shutdown_done{false};

    std::jthread t([&] {
      barrier.fetch_add(1, std::memory_order_release);
      while (barrier.load(std::memory_order_acquire) < 2) {
      }
      if (arc.try_acquire_reference()) {
        arc.release_reference();
      }
      shutdown_done.wait(false, std::memory_order_acquire);
    });

    barrier.fetch_add(1, std::memory_order_release);
    while (barrier.load(std::memory_order_acquire) < 2) {
    }
    arc.initiate_shutdown();
    shutdown_done.store(true, std::memory_order_release);
    shutdown_done.notify_all();
    t.join();
    // PerThreadARC destructor validates shutdown_pending_refcount_ == 0.
  }
}

// Verify that kUninitializedValue±2 is structurally impossible: the first
// try_acquire or release from a fresh thread completes the slow path (which
// initializes the threadlocal to kInitializedValue±1) before returning.
// A second sequential op on the same thread therefore never starts from
// kUninitializedValue, so the threadlocal cannot transiently hold ±2.
// All ops from T complete before initiate_shutdown to avoid the ±1 race.
TEST(PerThreadARCTest, SequentialOpsFromFreshThreadCannotReachPlusMinus2)
{
  {
    PerThreadARC<int> arc(0);
    std::atomic<bool> ops_done{false};
    std::atomic<bool> shutdown_done{false};
    std::jthread t([&] {
      EXPECT_TRUE(arc.try_acquire_reference());
      EXPECT_TRUE(arc.try_acquire_reference());
      EXPECT_FALSE(arc.release_reference());
      EXPECT_FALSE(arc.release_reference());
      ops_done.store(true, std::memory_order_release);
      ops_done.notify_all();
      shutdown_done.wait(false, std::memory_order_acquire);
    });
    ops_done.wait(false, std::memory_order_acquire);
    EXPECT_TRUE(arc.initiate_shutdown());
    shutdown_done.store(true, std::memory_order_release);
    shutdown_done.notify_all();
    t.join();
  }
  {
    PerThreadARC<int> arc(0);
    ASSERT_TRUE(arc.try_acquire_reference());
    ASSERT_TRUE(arc.try_acquire_reference());
    std::atomic<bool> ops_done{false};
    std::atomic<bool> shutdown_done{false};
    std::jthread t([&] {
      EXPECT_FALSE(arc.release_reference());
      EXPECT_FALSE(arc.release_reference());
      ops_done.store(true, std::memory_order_release);
      ops_done.notify_all();
      shutdown_done.wait(false, std::memory_order_acquire);
    });
    ops_done.wait(false, std::memory_order_acquire);
    EXPECT_TRUE(arc.initiate_shutdown());
    shutdown_done.store(true, std::memory_order_release);
    shutdown_done.notify_all();
    t.join();
  }
}

// Regression (issue #3217): race initiate_shutdown() against the release of
// the last outstanding reference. Once initiate_shutdown() publishes readiness
// the last releaser is authorized to destroy the ARC, so the initiator must
// retain ownership across its own remaining accesses to the object (notably
// is_shutdown_ready_.notify_all()). Whichever party drains the pending count to
// zero owns destruction; exactly one of the two must claim it, and teardown
// must be clean (the ARC destructor asserts shutdown_pending_refcount_ == 0).
TEST(PerThreadARCTest, InitiateShutdownRacesWithLastRelease)
{
  for (int iter = 0; iter < 1000; iter++) {
    auto *arc = new PerThreadARC<int>(0);

    std::atomic<int> barrier{0};
    std::atomic<bool> acquired{false};
    std::atomic<bool> shutdown_done{false};
    std::atomic<int> owners{0};

    std::jthread worker([&] {
      ASSERT_TRUE(arc->try_acquire_reference());
      acquired.store(true, std::memory_order_release);
      acquired.notify_all();

      barrier.fetch_add(1, std::memory_order_release);
      while (barrier.load(std::memory_order_acquire) < 2) {
      }
      if (arc->release_reference()) {
        owners.fetch_add(1, std::memory_order_relaxed);
        delete arc;
      }
      // Stay alive until initiate_shutdown() has drained this thread's slot, so
      // TLS teardown never observes a live refcount.
      shutdown_done.wait(false, std::memory_order_acquire);
    });

    acquired.wait(false, std::memory_order_acquire);

    barrier.fetch_add(1, std::memory_order_release);
    while (barrier.load(std::memory_order_acquire) < 2) {
    }
    if (arc->initiate_shutdown()) {
      owners.fetch_add(1, std::memory_order_relaxed);
      delete arc;
    }
    shutdown_done.store(true, std::memory_order_release);
    shutdown_done.notify_all();

    worker.join();
    EXPECT_EQ(owners.load(std::memory_order_relaxed), 1)
        << "iteration " << iter;
  }
}

TEST(PerThreadARCTest, ReleaseSynchronizesBeforeRemoteSlotTeardown)
{
  auto arc = std::make_unique<PerThreadARC<int>>(0);
  PerThreadARC<int> *raw_arc = arc.get();
  ASSERT_TRUE(raw_arc->try_acquire_reference());

  std::atomic<bool> released{false};
  bool shutdown_result = false;

  std::jthread t([&] {
    while (!released.load(std::memory_order_relaxed)) {
      std::this_thread::yield();
    }

    shutdown_result = raw_arc->initiate_shutdown();
    arc.reset();
  });

  EXPECT_FALSE(raw_arc->release_reference());
  released.store(true, std::memory_order_relaxed);
  t.join();

  EXPECT_TRUE(shutdown_result);
}

// Regression for the teardown use-after-free that aborted RpcLoadgenEventTest /
// ERC20ExperimentTest at perthread_arc.h:243. A thread that touched the ARC and
// exited before initiate_shutdown() drained its slot used to trip
// CHECK(count_ <= 0) in TLS teardown; ~Refcount() now folds the slot instead.
TEST(PerThreadARCTest, ThreadExitBeforeShutdownDoesNotAbort)
{
  auto arc = std::make_unique<PerThreadARC<int>>(0);
  std::thread worker([&] {
    arc->try_acquire_reference();
    arc->release_reference();
  });
  worker.join(); // thread exit folds a zero net delta instead of aborting
  EXPECT_TRUE(arc->initiate_shutdown());
}

// Cross-thread fold site: acquire on one worker, release on another leaves
// imbalanced slots (+1 / -1) with a zero aggregate. Both exit before shutdown,
// so both fold sites must run for the ARC to see a zero refcount.
TEST(PerThreadARCTest, CrossThreadRefsFoldOnThreadExit)
{
  auto arc = std::make_unique<PerThreadARC<int>>(0);
  std::thread acquirer([&] { arc->try_acquire_reference(); });
  acquirer.join();
  std::thread releaser([&] { arc->release_reference(); });
  releaser.join();
  EXPECT_TRUE(arc->initiate_shutdown());
}

TEST(PerThreadARCRefTest, ReleaseReportsTheLastReferenceAfterShutdown)
{
  PerThreadARC<int> arc(7);
  auto first = arc.try_acquire();
  auto second = arc.try_acquire();
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(first->get(), 7);

  EXPECT_FALSE(arc.initiate_shutdown());
  EXPECT_EQ(arc.try_acquire(), nullptr);

  EXPECT_FALSE(PerThreadARC<int>::release(std::move(first)));
  EXPECT_TRUE(PerThreadARC<int>::release(std::move(second)));
}

TEST(PerThreadARCCacheTest, VisitHitsOnlyOnTheInsertingThread)
{
  PerThreadARC<int> arc(7);
  PerThreadARCCache<int, int> cache;
  auto read = [](PerThreadARC<int> &value) { return value.get(); };

  EXPECT_EQ(cache.visit(1, read), std::nullopt);
  cache.insert(1, &arc);
  EXPECT_EQ(cache.visit(1, read), 7);

  std::optional<int> other_thread_saw = 0;
  std::thread other([&] { other_thread_saw = cache.visit(1, read); });
  other.join();
  EXPECT_EQ(other_thread_saw, std::nullopt);
}

TEST(PerThreadARCCacheTest, EraseDropsTheKeyFromEveryThread)
{
  PerThreadARC<int> arc(7);
  PerThreadARCCache<int, int> cache;
  auto read = [](PerThreadARC<int> &value) { return value.get(); };
  cache.insert(1, &arc);

  // The other thread stays alive across the erase, so its own cache entry is
  // the one checked.
  std::latch inserted(1);
  std::latch erased(1);
  std::optional<int> other_thread_saw = 0;
  std::thread other([&] {
    cache.insert(1, &arc);
    inserted.count_down();
    erased.wait();
    other_thread_saw = cache.visit(1, read);
  });
  inserted.wait();
  cache.erase(1);
  erased.count_down();
  other.join();

  EXPECT_EQ(cache.visit(1, read), std::nullopt);
  EXPECT_EQ(other_thread_saw, std::nullopt);
}

} // namespace hogd
