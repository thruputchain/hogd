#pragma once

#include <cassert>
#include <cstddef>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "contract.hh"
#include "executor_to_db_rpc.hh"
#include "hogd/crypto/crypto.h"
#include "x23/x23.h"

namespace hogd {

class BorrowedContractBatch {
public:
  using value_type = Contract;
  using hash_set_t = std::unordered_set<SHA256Hash, SipHash24Hasher>;
  using contract_map_t =
      std::unordered_map<SHA256Hash, const Contract *, SipHash24Hasher>;

  // NOLINTNEXTLINE(readability-identifier-naming)
  class const_iterator {
    using hash_iterator = hash_set_t::const_iterator;

  public:
    const_iterator(hash_iterator it, hash_iterator end,
                   contract_map_t const &map)
      : it_(it), end_(end), map_(&map)
    {
      skip_missing();
    }

    Contract const &operator*() const
    {
      assert(contract_ != nullptr);
      return *contract_;
    }
    const_iterator &operator++()
    {
      ++it_;
      skip_missing();
      return *this;
    }

    friend bool operator==(const_iterator const &a, const_iterator const &b)
    {
      return a.it_ == b.it_;
    }

  private:
    // Moves to the first hash at or after it_ that the map holds.
    void skip_missing()
    {
      for (; it_ != end_; ++it_) {
        if (auto found = map_->find(*it_); found != map_->end()) {
          contract_ = found->second;
          return;
        }
      }
      contract_ = nullptr;
    }

    hash_iterator it_;
    hash_iterator end_;
    contract_map_t const *map_ = nullptr;
    // The contract at it_, or nullptr at the end.
    Contract const *contract_ = nullptr;
  };

  BorrowedContractBatch(hash_set_t const &hashes,
                        contract_map_t const &contracts)
    : hashes_(&hashes), contracts_(&contracts)
  {}

  static constexpr size_t max_size() noexcept
  {
    return NewContractBatch::max_size();
  }
  size_t size() const
  {
    size_t out = 0;
    for (auto const &hash : *hashes_) {
      if (contracts_->contains(hash)) {
        ++out;
      }
    }
    return out;
  }
  const_iterator begin() const
  {
    return const_iterator(hashes_->begin(), hashes_->end(), *contracts_);
  }
  const_iterator end() const
  {
    return const_iterator(hashes_->end(), hashes_->end(), *contracts_);
  }

private:
  hash_set_t const *hashes_;
  contract_map_t const *contracts_;
};

} // namespace hogd

namespace x23 {

template<> struct xdr_meta<hogd::BorrowedContractBatch> {
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr XdrCategory category = XdrCategory::kVec;
};

template<>
struct serialize_equiv<hogd::NewContractBatch, hogd::BorrowedContractBatch>
  : std::true_type {};

} // namespace x23
