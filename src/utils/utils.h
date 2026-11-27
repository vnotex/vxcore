#ifndef VXCORE_CORE_UTILS_H_
#define VXCORE_CORE_UTILS_H_

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace vxcore {

std::string GenerateUUID();

int64_t GetCurrentTimestampMillis();

// Strict decoding for ordinary on-disk text. BOMs take precedence; malformed
// UTF-16 never falls back to another encoding. Does not normalize line endings.
bool DecodeText(const std::string &input, const std::vector<std::string> &encodings,
                std::string &output);
bool DecodeUtf8Scalar(const std::string &text, size_t *offset, uint32_t *scalar);

template <typename EnumT>
bool HasFlag(EnumT flags, EnumT flag) {
  static_assert(std::is_enum<EnumT>::value, "HasFlag requires enum type");
  using UnderlyingT = typename std::underlying_type<EnumT>::type;
  return (static_cast<UnderlyingT>(flags) & static_cast<UnderlyingT>(flag)) ==
         static_cast<UnderlyingT>(flag);
}

}  // namespace vxcore

#endif
