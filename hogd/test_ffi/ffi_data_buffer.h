#pragma once

#include <cstring>
#include <expected>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/test_ffi/test_bindings.h"
#include "x23/serialize.h"
#include "x23/x23.h"

// Utility methods for working with objects serialized to pass across the FFI
// boundary.

namespace hogd {

constexpr FFIDataBuffer kNullBuffer = FFIDataBuffer{.data = nullptr, .len = 0};

inline FFIDataBuffer
make_new_data_buffer(uint64_t len)
{
  if (len == 0) {
    return FFIDataBuffer{.data = nullptr, .len = 0};
  }
  return FFIDataBuffer{.data = new uint8_t[len], .len = len};
}

inline TestFFIErrorCode
free_ffi_data_buffer(FFIDataBuffer buffer) noexcept
{
  if (buffer.data == nullptr && buffer.len != 0) {
    return kTestFFIErrorCodeInvalidPointer;
  }
  delete[] buffer.data;
  return kTestFFIErrorCodeNone;
}

template<x23::is_xdr_type T>
std::expected<FFIDataBuffer, TestFFIErrorCode>
serialize_to_ffi_data_buffer(T const &value) noexcept
{
  auto serialized = x23::try_serialize(value);
  if (!serialized.has_value()) {
    error("error serializing to ffi data buffer: {}", serialized.error());
    return std::unexpected(kTestFFIErrorCodeUnrecoverableError);
  }
  auto buffer = make_new_data_buffer(serialized->size());
  std::memcpy(buffer.data, serialized->data(), serialized->size());
  return buffer;
}

} // namespace hogd
