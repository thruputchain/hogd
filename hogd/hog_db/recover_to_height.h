// recover_to_height.h - backing a hog_db database out to an earlier block.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "types.hh"

namespace hogd {

// The number of blocks that recover_to_height can always back out.
inline constexpr std::uint64_t kRecoverableBlocks = 1;

// recover_to_height deletes from the database at path the commits of every
// block above height. If the database cannot recover to height, it returns
// false before it deletes anything. It can always back out kRecoverableBlocks
// blocks. Backing out more can fail, because ramdb deletes old history.
bool recover_to_height(std::string_view path, std::size_t ram_bytes,
                       BlockHeight height);

} // namespace hogd
