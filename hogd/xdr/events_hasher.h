#pragma once

#include <span>

#include "event.hh"
#include "hogd/base/log.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/lthash16.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

// Computes a block's EventsHash: the SHA-256 of an LtHash16 over an element
// XDR(TxEventLog) || XDR(NondeterministicProposalData) for each transaction.
// Transactions may be added in any order, and partial hashers summed.
class EventsHasher {
public:
  // Adds one transaction by its XDR(TxEventLog) and
  // XDR(NondeterministicProposalData). A repeat changes the hash.
  void add(x23::BufView event_log, x23::BufView nondeterministic_data)
  {
    hash_.add(event_log, nondeterministic_data);
  }

  void add(const TxEventLog &event_log,
           const NondeterministicProposalData &nondeterministic_data)
  {
    auto event_log_xdr = x23::try_serialize(event_log);
    CHECK(event_log_xdr.has_value());
    auto nondeterministic_xdr = x23::try_serialize(nondeterministic_data);
    CHECK(nondeterministic_xdr.has_value());
    add(*event_log_xdr, *nondeterministic_xdr);
  }

  EventsHasher &operator+=(const EventsHasher &other)
  {
    hash_ += other.hash_;
    return *this;
  }

  void reset() { hash_.reset(); }

  EventsHash digest() const
  {
    return sha256(std::as_bytes(std::span(hash_.state())));
  }

private:
  LtHash16 hash_;
};

} // namespace hogd
