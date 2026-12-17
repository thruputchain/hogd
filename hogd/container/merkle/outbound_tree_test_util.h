// outbound_tree_test_util.h - helpers shared by the tests of OutboundTree and
// of the code that fills one

#pragma once

#include <cstdint>

#include "outbound_queue.hh"

namespace hogd {

// A message whose sender and id are each one byte repeated.
inline OutboundMessage
filled_message(uint8_t sender, uint8_t message_id)
{
  OutboundMessage message;
  message.sender.fill(sender);
  message.message_id.fill(message_id);
  return message;
}

} // namespace hogd
