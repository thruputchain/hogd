#include "hogd/container/merkle/rfc6962.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

namespace {

constexpr uint8_t kLeafPrefix = 0x00;
constexpr uint8_t kNodePrefix = 0x01;

// A subtree of fewer leaves than this is hashed by one thread: below it, the
// cost of handing the work to the pool outweighs the hashing saved.
constexpr size_t kMinParallelLeaves = 1024;

// Root of the tree over nodes, which must not be empty. A node here is the
// root of some subtree: a leaf hash, or, when the caller has already hashed
// runs of leaves, the root of each run.
SHA256Hash
root_serial(std::span<const SHA256Hash> nodes)
{
  // The roots of the perfect subtrees that cover the nodes seen so far,
  // largest first: one for each set bit of their count.
  std::array<SHA256Hash, 64> stack;
  size_t depth = 0;
  for (size_t i = 0; i < nodes.size(); ++i) {
    SHA256Hash hash = nodes[i];
    // Node i completes a perfect subtree for each trailing zero of i + 1, so
    // the stack never holds two subtrees of the same size.
    for (size_t count = i + 1; (count & 1) == 0; count >>= 1) {
      hash = rfc6962_node_hash(stack[--depth], hash);
    }
    stack[depth++] = hash;
  }
  // A count that is not a power of two leaves several subtrees. The RFC's
  // split puts each to the left of everything after it.
  SHA256Hash hash = stack[--depth];
  while (depth > 0) {
    hash = rfc6962_node_hash(stack[--depth], hash);
  }
  return hash;
}

} // namespace

SHA256Hash
rfc6962_empty_root()
{
  return sha256(x23::BufView());
}

SHA256Hash
rfc6962_leaf_hash(std::span<const std::byte> leaf)
{
  SHA256Hasher hasher;
  hasher.update(std::as_bytes(std::span(&kLeafPrefix, 1)));
  hasher.update(leaf);
  return hasher.finalize();
}

SHA256Hash
rfc6962_node_hash(const SHA256Hash &left, const SHA256Hash &right)
{
  std::array<uint8_t, 1 + (2 * sizeof(SHA256Hash))> preimage;
  preimage[0] = kNodePrefix;
  std::memcpy(preimage.data() + 1, left.data(), left.size());
  std::memcpy(preimage.data() + 1 + left.size(), right.data(), right.size());
  return sha256(x23::BufView(preimage));
}

SHA256Hash
rfc6962_root(std::span<const SHA256Hash> leaf_hashes, size_t num_threads)
{
  const size_t n = leaf_hashes.size();
  if (n == 0) {
    return rfc6962_empty_root();
  }
  if (num_threads <= 1 || n < 2 * kMinParallelLeaves) {
    return root_serial(leaf_hashes);
  }

  // Cut the leaves into runs of a power of two, aligned to that power. The
  // RFC's split is always at a power of two at least as large, so it never
  // falls inside a run: each run is a whole subtree of the tree, and the
  // tree above the runs is the RFC's tree over their roots. That holds for a
  // short last run too, whose root is the RFC's root of those leaves.
  // A few runs for each thread, so that one slow thread holds up little.
  const size_t target_runs = 4 * std::min(num_threads, n);
  const size_t run =
      std::bit_floor(std::max(kMinParallelLeaves, n / target_runs));
  const size_t num_runs = (n + run - 1) / run;
  std::vector<SHA256Hash> run_roots(num_runs);
  {
    // JobScope joins every job before run_roots can leave scope, even if a
    // submit() throws partway through the loop.
    WorkerPool::JobScope scope;
    scope.reserve(num_runs);
    for (size_t i = 0; i < num_runs; ++i) {
      const std::span<const SHA256Hash> leaves =
          leaf_hashes.subspan(i * run, std::min(run, n - (i * run)));
      scope.submit(
          [leaves, &root = run_roots[i]] { root = root_serial(leaves); });
    }
    scope.wait();
  }
  return root_serial(run_roots);
}

std::vector<SHA256Hash>
rfc6962_audit_path(std::span<const SHA256Hash> leaf_hashes, size_t index)
{
  CHECK_LT(index, leaf_hashes.size());

  // PATH(m, D[n]) of the RFC, followed from the root down to the leaf. Each
  // step keeps the half that holds the leaf and records the root of the
  // other, so the path comes out highest first.
  std::vector<SHA256Hash> path;
  size_t begin = 0;
  size_t end = leaf_hashes.size();
  while (end - begin > 1) {
    // The largest power of two smaller than the number of leaves left.
    const size_t split = begin + std::bit_floor(end - begin - 1);
    if (index < split) {
      path.push_back(root_serial(leaf_hashes.subspan(split, end - split)));
      end = split;
    }
    else {
      path.push_back(root_serial(leaf_hashes.subspan(begin, split - begin)));
      begin = split;
    }
  }
  std::ranges::reverse(path);
  return path;
}

bool
rfc6962_verify_audit_path(const SHA256Hash &root, const SHA256Hash &leaf_hash,
                          uint64_t leaf_index, uint64_t tree_size,
                          std::span<const SHA256Hash> audit_path)
{
  // The algorithm of RFC 9162, section 2.1.3.2, which verifies the paths of
  // RFC 6962 without needing the tree. fn is the position of the node being
  // rebuilt at its level and sn the position of the last node there.
  if (leaf_index >= tree_size) {
    return false;
  }
  uint64_t fn = leaf_index;
  uint64_t sn = tree_size - 1;
  SHA256Hash hash = leaf_hash;
  for (const SHA256Hash &sibling : audit_path) {
    if (sn == 0) {
      // Already at the root: the path is too long.
      return false;
    }
    if ((fn & 1) != 0 || fn == sn) {
      hash = rfc6962_node_hash(sibling, hash);
      // A last node with no sibling was carried up unchanged until it became
      // a right child. Skip the levels it was carried through.
      while ((fn & 1) == 0 && fn != 0) {
        fn >>= 1;
        sn >>= 1;
      }
    }
    else {
      hash = rfc6962_node_hash(hash, sibling);
    }
    fn >>= 1;
    sn >>= 1;
  }
  return sn == 0 && hash == root;
}

} // namespace hogd
