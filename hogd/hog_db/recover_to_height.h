// recover_to_height.h - backing a hog_db database out to an earlier block.

#pragma once

#include <cstddef>
#include <string_view>

#include "hogd/hog_db/rust_ramdb.h"
#include "types.hh"

namespace hogd {

// recover_to_height deletes from the database at path the commits of every
// block above height. If the database cannot recover to height, it returns
// false before it deletes anything. A database cannot recover below its newest
// snapshot, because ramdb deletes the log files that a snapshot covers.
bool recover_to_height(std::string_view path, std::size_t ram_bytes,
                       BlockHeight height,
                       RamdbBackend backend = RustRamdb::default_backend());

} // namespace hogd
