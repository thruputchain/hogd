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

// Fewer leaves than this are not worth handing to another thread.
constexpr size_t kMinParallelLeaves = 1024;

// Runs of leaves per thread, so that one slow thread holds up little.
constexpr size_t kRunsPerThread = 4;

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
      hash = Rfc6962::node_hash(stack[--depth], hash);
    }
    stack[depth++] = hash;
  }
  // The RFC's split puts each remaining subtree left of all that follow it.
  SHA256Hash hash = stack[--depth];
  while (depth > 0) {
    hash = Rfc6962::node_hash(stack[--depth], hash);
  }
  return hash;
}

} // namespace

SHA256Hash
Rfc6962::empty_root()
{
  return sha256(x23::BufView());
}

SHA256Hash
Rfc6962::leaf_hash(std::span<const std::byte> leaf)
{
  SHA256Hasher hasher;
  hasher.update(std::as_bytes(std::span(&kLeafPrefix, 1)));
  hasher.update(leaf);
  return hasher.finalize();
}

SHA256Hash
Rfc6962::node_hash(const SHA256Hash &left, const SHA256Hash &right)
{
  std::array<uint8_t, 1 + (2 * sizeof(SHA256Hash))> preimage;
  preimage[0] = kNodePrefix;
  std::memcpy(preimage.data() + 1, left.data(), left.size());
  std::memcpy(preimage.data() + 1 + left.size(), right.data(), right.size());
  return sha256(x23::BufView(preimage));
}

SHA256Hash
Rfc6962::root(std::span<const SHA256Hash> leaf_hashes, size_t num_threads)
{
  const size_t n = leaf_hashes.size();
  if (n == 0) {
    return empty_root();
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

std::vector<SHA256Hash>
Rfc6962::audit_path(std::span<const SHA256Hash> leaf_hashes, size_t index)
{
  CHECK_LT(index, leaf_hashes.size());

  // PATH(m, D[n]) of the RFC from the root down: keep the half with the leaf
  // and record the root of the other. That collects the path highest first.
  std::vector<SHA256Hash> path;
  size_t begin = 0;
  size_t end = leaf_hashes.size();
  while (end - begin > 1) {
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
Rfc6962::verify_audit_path(const SHA256Hash &root_hash,
                           const SHA256Hash &leaf_hash, uint64_t leaf_index,
                           uint64_t tree_size,
                           std::span<const SHA256Hash> audit_path)
{
  // RFC 9162, section 2.1.3.2. fn is the position at its level of the node
  // being rebuilt, and sn that of the last node there.
  if (leaf_index >= tree_size) {
    return false;
  }
  uint64_t fn = leaf_index;
  uint64_t sn = tree_size - 1;
  SHA256Hash hash = leaf_hash;
  for (const SHA256Hash &sibling : audit_path) {
    if (sn == 0) {
      return false;
    }
    if ((fn & 1) != 0 || fn == sn) {
      hash = node_hash(sibling, hash);
      // A last node with no sibling rises unchanged until it is a right
      // child. Skip those levels.
      while ((fn & 1) == 0 && fn != 0) {
        fn >>= 1;
        sn >>= 1;
      }
    }
    else {
      hash = node_hash(hash, sibling);
    }
    fn >>= 1;
    sn >>= 1;
  }
  return sn == 0 && hash == root_hash;
}

} // namespace hogd
