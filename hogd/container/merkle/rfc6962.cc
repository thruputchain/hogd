#include "hogd/container/merkle/rfc6962.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

namespace {

constexpr uint8_t kLeafPrefix = 0x00;
constexpr uint8_t kNodePrefix = 0x01;

// Fewer leaves than this are not worth handing to another thread.
constexpr size_t kMinParallelLeaves = 1024;

// Runs of leaves per thread, so that one slow thread holds up little.
constexpr size_t kRunsPerThread = 4;

// SHA-256(0x01 || left || right).
SHA256Hash
node_hash(const SHA256Hash &left, const SHA256Hash &right)
{
  std::array<uint8_t, 1 + (2 * sizeof(SHA256Hash))> preimage;
  preimage[0] = kNodePrefix;
  std::memcpy(preimage.data() + 1, left.data(), left.size());
  std::memcpy(preimage.data() + 1 + left.size(), right.data(), right.size());
  return sha256(x23::BufView(preimage));
}

// Root of the tree over nodes, which must not be empty. A node is a leaf
// hash, or the root of a run of leaves that is already hashed.
SHA256Hash
root_serial(std::span<const SHA256Hash> nodes)
{
  // Roots of the perfect subtrees covering the nodes seen so far, largest
  // first: one for each set bit of their count.
  std::array<SHA256Hash, 64> stack;
  size_t depth = 0;
  for (size_t i = 0; i < nodes.size(); ++i) {
    SHA256Hash hash = nodes[i];
    // Node i completes a perfect subtree for each trailing zero of i + 1.
    for (size_t count = i + 1; (count & 1) == 0; count >>= 1) {
      hash = node_hash(stack[--depth], hash);
    }
    stack[depth++] = hash;
  }
  // The RFC's split puts each remaining subtree left of all that follow it.
  SHA256Hash hash = stack[--depth];
  while (depth > 0) {
    hash = node_hash(stack[--depth], hash);
  }
  return hash;
}

} // namespace

SHA256Hasher
Rfc6962::leaf_hasher()
{
  SHA256Hasher hasher;
  hasher.update(std::as_bytes(std::span(&kLeafPrefix, 1)));
  return hasher;
}

SHA256Hash
Rfc6962::root(std::span<const SHA256Hash> leaf_hashes, size_t num_threads)
{
  const size_t n = leaf_hashes.size();
  if (n == 0) {
    // MTH of no leaves.
    return sha256(x23::BufView());
  }
  if (num_threads <= 1 || n < 2 * kMinParallelLeaves) {
    return root_serial(leaf_hashes);
  }

  // Runs are a power of two long and aligned to it, so each is a whole
  // subtree and the tree above them is the RFC's tree over their roots.
  const size_t target_runs = kRunsPerThread * std::min(num_threads, n);
  const size_t run =
      std::bit_floor(std::max(kMinParallelLeaves, n / target_runs));
  const size_t num_runs = (n + run - 1) / run;
  std::vector<SHA256Hash> run_roots(num_runs);
  {
    // Joins every job before run_roots leaves scope, even if a submit throws.
    WorkerPool::JobScope scope;
    scope.reserve(num_runs);
    for (size_t i = 0; i < num_runs; ++i) {
      const std::span<const SHA256Hash> leaves =
          leaf_hashes.subspan(i * run, std::min(run, n - (i * run)));
      scope.submit(
          [leaves, &out = run_roots[i]] { out = root_serial(leaves); });
    }
    scope.wait();
  }
  return root_serial(run_roots);
}

} // namespace hogd
