#include <gtest/gtest.h>

#include <future>
#include <string>
#include <thread>

#include "hogd/base/dag_progress.h"
#include "x23/dag.h"
#include "x23/threadpool.h"

namespace hogd {
namespace {

TEST(DagProgressTest, NamesTheRunningNodes)
{
  x23::ThreadPool pool(2);
  x23::Dag dag("progress", pool);
  std::promise<void> started;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  auto slow = dag.cpu<void>("wait transfer data", [&] {
    started.set_value();
    released.wait();
  });
  dag.cpu<void>("create snapshot", dag.after(slow), [] {});

  EXPECT_EQ(describe_dag_progress(dag),
            "running nothing; 0 done, 2 not started");

  std::thread runner([&] { dag.run()(); });
  started.get_future().wait();
  const std::string running = describe_dag_progress(dag);
  EXPECT_EQ(running.rfind("running 'wait transfer data' for ", 0), 0U)
      << running;
  EXPECT_NE(running.find("; 0 done, 1 not started"), std::string::npos)
      << running;

  release.set_value();
  runner.join();
  EXPECT_EQ(describe_dag_progress(dag),
            "running nothing; 2 done, 0 not started");
}

} // namespace
} // namespace hogd
