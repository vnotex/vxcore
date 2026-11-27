#include "utils.h"

#include <cctype>
#include <chrono>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <iconv.h>
#endif
namespace vxcore {

std::string NormalizeEncodingName(const std::string &name) {
  std::string normalized;
  normalized.reserve(name.size());
  for (unsigned char ch : name) {
    if (ch != '-' && ch != '_' && !std::isspace(ch)) {
      normalized.push_back(static_cast<char>(std::toupper(ch)));
    }
  }
  return normalized;
}

bool DecodeUtf8Scalar(const std::string &text, size_t *offset, uint32_t *scalar) {
  const size_t i = *offset;
  if (i >= text.size()) {
    return false;
  }

  const auto byte = [&text](size_t index) { return static_cast<unsigned char>(text[index]); };
  const unsigned char first = byte(i);
  if (first <= 0x7F) {
    *scalar = first;
    *offset = i + 1;
    return true;
  }

  size_t length = 0;
  uint32_t value = 0;
  if (first >= 0xC2 && first <= 0xDF) {
    length = 2;
    value = first & 0x1F;
  } else if (first >= 0xE0 && first <= 0xEF) {
    length = 3;
    value = first & 0x0F;
  } else if (first >= 0xF0 && first <= 0xF4) {
    length = 4;
    value = first & 0x07;
  } else {
    return false;
  }

  if (i + length > text.size()) {
    return false;
  }
  for (size_t j = 1; j < length; ++j) {
    const unsigned char continuation = byte(i + j);
    if ((continuation & 0xC0) != 0x80) {
      return false;
    }
    value = (value << 6) | (continuation & 0x3F);
  }

  if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) ||
      (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF) {
    return false;
  }

  *scalar = value;
  *offset = i + length;
  return true;
}

bool IsValidUtf8(const std::string &text) {
  size_t offset = 0;
  while (offset < text.size()) {
    uint32_t scalar = 0;
    if (!DecodeUtf8Scalar(text, &offset, &scalar)) {
      return false;
    }
  }
  return true;
}
bool DecodeGb18030(const std::string &input, std::string &output) {
  if (input.empty()) {
    output.clear();
    return true;
  }

#ifdef _WIN32
  if (input.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
    return false;
  }
  constexpr UINT kGb18030CodePage = 54936;
  const int input_size = static_cast<int>(input.size());
  const int wide_size = MultiByteToWideChar(kGb18030CodePage, MB_ERR_INVALID_CHARS, input.data(),
                                            input_size, nullptr, 0);
  if (wide_size <= 0) {
    return false;
  }

  std::wstring wide(static_cast<size_t>(wide_size), L'\0');
  if (MultiByteToWideChar(kGb18030CodePage, MB_ERR_INVALID_CHARS, input.data(), input_size,
                          wide.data(), wide_size) != wide_size) {
    return false;
  }

  const int utf8_size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_size,
                                            nullptr, 0, nullptr, nullptr);
  if (utf8_size <= 0) {
    return false;
  }
  output.resize(static_cast<size_t>(utf8_size));
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_size, output.data(),
                             utf8_size, nullptr, nullptr) == utf8_size;
#else
  iconv_t converter = iconv_open("UTF-8", "GB18030");
  if (converter == reinterpret_cast<iconv_t>(-1)) {
    return false;
  }

  std::vector<char> converted(input.size() * 4 + 16);
  char *input_ptr = const_cast<char *>(input.data());
  size_t input_left = input.size();
  char *output_ptr = converted.data();
  size_t output_left = converted.size();
  const size_t result = iconv(converter, &input_ptr, &input_left, &output_ptr, &output_left);
  iconv_close(converter);
  if (result != 0 || input_left != 0) {
    return false;
  }

  output.assign(converted.data(), converted.size() - output_left);
  return true;
#endif
}

bool DecodeText(const std::string &input, const std::vector<std::string> &encodings,
                std::string &output) {
  output.clear();
  if (input.size() >= 2 && ((static_cast<unsigned char>(input[0]) == 0xff &&
                             static_cast<unsigned char>(input[1]) == 0xfe) ||
                            (static_cast<unsigned char>(input[0]) == 0xfe &&
                             static_cast<unsigned char>(input[1]) == 0xff))) {
    if (input.size() % 2 != 0) return false;
    const bool little = static_cast<unsigned char>(input[0]) == 0xff;
    auto unit = [&](size_t offset) -> uint32_t {
      const auto a = static_cast<unsigned char>(input[offset]);
      const auto b = static_cast<unsigned char>(input[offset + 1]);
      return little ? a | (b << 8) : (a << 8) | b;
    };
    output.reserve(input.size());
    for (size_t i = 2; i < input.size(); i += 2) {
      uint32_t scalar = unit(i);
      if (scalar >= 0xd800 && scalar <= 0xdbff) {
        if (i + 3 >= input.size()) {
          output.clear();
          return false;
        }
        const auto low = unit(i + 2);
        if (low < 0xdc00 || low > 0xdfff) {
          output.clear();
          return false;
        }
        scalar = 0x10000 + ((scalar - 0xd800) << 10) + low - 0xdc00;
        i += 2;
      } else if (scalar >= 0xdc00 && scalar <= 0xdfff) {
        output.clear();
        return false;
      }
      if (scalar <= 0x7f)
        output.push_back(static_cast<char>(scalar));
      else if (scalar <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (scalar >> 6)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
      } else if (scalar <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (scalar >> 12)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
      } else {
        output.push_back(static_cast<char>(0xf0 | (scalar >> 18)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
      }
    }
    return true;
  }
  const bool bom = input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xef &&
                   static_cast<unsigned char>(input[1]) == 0xbb &&
                   static_cast<unsigned char>(input[2]) == 0xbf;
  if (bom) {
    if (!IsValidUtf8(input)) return false;
    output.assign(input, 3, std::string::npos);
    return true;
  }
  for (const auto &encoding : encodings) {
    const std::string normalized = NormalizeEncodingName(encoding);
    if (normalized == "UTF8" && IsValidUtf8(input)) {
      output = input;
      return true;
    }
    if (normalized == "GB18030" && DecodeGb18030(input, output)) return true;
  }
  output.clear();
  return false;
}
std::string GenerateUUID() {
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  static std::random_device rd;
  static std::mt19937 gen(rd());
  static std::uniform_int_distribution<> dis(0, 15);
  static std::uniform_int_distribution<> dis2(8, 11);

  std::stringstream ss;
  ss << std::hex;
  for (int i = 0; i < 8; i++) {
    ss << dis(gen);
  }
  ss << "-";
  for (int i = 0; i < 4; i++) {
    ss << dis(gen);
  }
  ss << "-4";
  for (int i = 0; i < 3; i++) {
    ss << dis(gen);
  }
  ss << "-";
  ss << dis2(gen);
  for (int i = 0; i < 3; i++) {
    ss << dis(gen);
  }
  ss << "-";
  for (int i = 0; i < 12; i++) {
    ss << dis(gen);
  }
  return ss.str();
}

int64_t GetCurrentTimestampMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace vxcore
