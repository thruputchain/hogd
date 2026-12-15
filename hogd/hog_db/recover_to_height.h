// recover_to_height.h - backing a hog_db database out to an earlier block.

#pragma once

#include <cstddef>
#include <string_view>

#include "types.hh"

namespace hogd {

// recover_to_height deletes from the database at path the commits of every
// block above height, so that the next open recovers the block at height. It
// deletes nothing, logs the reason, and returns false if the database holds no
// block at or above height, or if its commits do not map one to one onto
// block heights.
bool recover_to_height(std::string_view path, std::size_t ram_bytes,
                       BlockHeight height);

} // namespace hogd
