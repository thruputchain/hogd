#include "hogd/hog_exec/runtime/event_log.h"

#include <cassert>
#include <cstddef>

#include "event.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

x23::Vec<TxEmittedEvent>
EventLog::to_vec(Mark from) const
{
  assert(from.bytes <= wire_.size() && from.count <= count_);
  x23::Vec<TxEmittedEvent> out;
  out.reserve(count_ - from.count);
  x23::BufView rest = wire().subspan(from.bytes);
  while (!rest.empty()) {
    rest = rest.subspan(x23::deserialize_from(&out.emplace_back(), rest));
  }
  assert(out.size() == count_ - from.count);
  return out;
}

} // namespace hogd
