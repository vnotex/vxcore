#include "todo_document.h"

#include <cmark.h>
#include <sodium.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_set>

#include "utils/utils.h"

namespace vxcore {
namespace {

bool IsAsciiDigit(char ch) { return ch >= '0' && ch <= '9'; }

bool IsUtf8Continuation(unsigned char b) { return (b & 0xC0u) == 0x80u; }

// Decodes one UTF-8 scalar at *pos, validating minimal encoding and rejecting surrogates.
bool DecodeUtf8Scalar(const std::string &s, size_t *pos, uint32_t *out_cp) {
  if (*pos >= s.size()) {
    return false;
  }
  const unsigned char b0 = static_cast<unsigned char>(s[*pos]);
  if (b0 < 0x80u) {
    *out_cp = b0;
    *pos += 1;
    return true;
  }
  if ((b0 & 0xE0u) == 0xC0u) {
    if (*pos + 1 >= s.size()) return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    if (!IsUtf8Continuation(b1)) return false;
    const uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
    if (cp < 0x80u) return false;
    *out_cp = cp;
    *pos += 2;
    return true;
  }
  if ((b0 & 0xF0u) == 0xE0u) {
    if (*pos + 2 >= s.size()) return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[*pos + 2]);
    if (!IsUtf8Continuation(b1) || !IsUtf8Continuation(b2)) return false;
    const uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
    if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
    *out_cp = cp;
    *pos += 3;
    return true;
  }
  if ((b0 & 0xF8u) == 0xF0u) {
    if (*pos + 3 >= s.size()) return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[*pos + 2]);
    const unsigned char b3 = static_cast<unsigned char>(s[*pos + 3]);
    if (!IsUtf8Continuation(b1) || !IsUtf8Continuation(b2) || !IsUtf8Continuation(b3)) return false;
    const uint32_t cp =
        ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
    if (cp < 0x10000u || cp > 0x10FFFFu) return false;
    *out_cp = cp;
    *pos += 4;
    return true;
  }
  return false;
}

bool IsValidUtf8(const std::string &s) {
  size_t pos = 0;
  uint32_t cp = 0;
  while (pos < s.size()) {
    if (!DecodeUtf8Scalar(s, &pos, &cp)) {
      return false;
    }
  }
  return true;
}

// Unicode whitespace check matching Qt QChar::isSpace() for common ASCII & Unicode spaces.
bool IsUnicodeSpace(uint32_t cp) {
  if (cp == ' ' || (cp >= 0x09u && cp <= 0x0Du)) return true;
  if (cp == 0x85u || cp == 0xA0u || cp == 0x1680u || cp == 0x2028u || cp == 0x2029u ||
      cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u) {
    return true;
  }
  if (cp >= 0x2000u && cp <= 0x200Au) return true;
  return false;
}

std::string TrimUtf8(const std::string &s) {
  size_t start = 0;
  while (start < s.size()) {
    size_t next = start;
    uint32_t cp = 0;
    if (!DecodeUtf8Scalar(s, &next, &cp) || !IsUnicodeSpace(cp)) {
      break;
    }
    start = next;
  }
  size_t end = s.size();
  while (end > start) {
    size_t prev = end - 1;
    while (prev > start && IsUtf8Continuation(static_cast<unsigned char>(s[prev]))) {
      --prev;
    }
    size_t probe = prev;
    uint32_t cp = 0;
    if (!DecodeUtf8Scalar(s, &probe, &cp) || probe != end || !IsUnicodeSpace(cp)) {
      break;
    }
    end = prev;
  }
  return s.substr(start, end - start);
}

bool ContainsLineOrParaSep(const std::string &s) {
  // U+2028 (E2 80 A8) or U+2029 (E2 80 A9).
  for (size_t i = 0; i + 2 < s.size(); ++i) {
    if (static_cast<unsigned char>(s[i]) == 0xE2u &&
        static_cast<unsigned char>(s[i + 1]) == 0x80u &&
        (static_cast<unsigned char>(s[i + 2]) == 0xA8u ||
         static_cast<unsigned char>(s[i + 2]) == 0xA9u)) {
      return true;
    }
  }
  return false;
}

bool IsSingleLine(const std::string &s) {
  if (s.find('\n') != std::string::npos || s.find('\r') != std::string::npos) {
    return false;
  }
  return !ContainsLineOrParaSep(s);
}

std::string NormalizeLineEndingsLf(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < s.size() && s[i + 1] == '\n') {
        ++i;
      }
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

void AppendUtf8Scalar(std::string &out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

struct CaseFoldRange {
  uint32_t from;
  uint32_t to;
  uint8_t step;
  int32_t delta;
};

// Complete Unicode 16.0.0 CaseFolding.txt (C + S) simple case-folding table (210 ranges, 1484
// scalars).
uint32_t SimpleFoldCaseScalar(uint32_t cp) {
  static constexpr CaseFoldRange kTable[] = {
      {0x41u, 0x5au, 1, 32},         {0xb5u, 0xb5u, 1, 775},        {0xc0u, 0xd6u, 1, 32},
      {0xd8u, 0xdeu, 1, 32},         {0x100u, 0x12eu, 2, 1},        {0x132u, 0x136u, 2, 1},
      {0x139u, 0x147u, 2, 1},        {0x14au, 0x176u, 2, 1},        {0x178u, 0x178u, 1, -121},
      {0x179u, 0x17du, 2, 1},        {0x17fu, 0x17fu, 1, -268},     {0x181u, 0x181u, 1, 210},
      {0x182u, 0x184u, 2, 1},        {0x186u, 0x186u, 1, 206},      {0x187u, 0x187u, 1, 1},
      {0x189u, 0x18au, 1, 205},      {0x18bu, 0x18bu, 1, 1},        {0x18eu, 0x18eu, 1, 79},
      {0x18fu, 0x18fu, 1, 202},      {0x190u, 0x190u, 1, 203},      {0x191u, 0x191u, 1, 1},
      {0x193u, 0x193u, 1, 205},      {0x194u, 0x194u, 1, 207},      {0x196u, 0x196u, 1, 211},
      {0x197u, 0x197u, 1, 209},      {0x198u, 0x198u, 1, 1},        {0x19cu, 0x19cu, 1, 211},
      {0x19du, 0x19du, 1, 213},      {0x19fu, 0x19fu, 1, 214},      {0x1a0u, 0x1a4u, 2, 1},
      {0x1a6u, 0x1a6u, 1, 218},      {0x1a7u, 0x1a7u, 1, 1},        {0x1a9u, 0x1a9u, 1, 218},
      {0x1acu, 0x1acu, 1, 1},        {0x1aeu, 0x1aeu, 1, 218},      {0x1afu, 0x1afu, 1, 1},
      {0x1b1u, 0x1b2u, 1, 217},      {0x1b3u, 0x1b5u, 2, 1},        {0x1b7u, 0x1b7u, 1, 219},
      {0x1b8u, 0x1b8u, 1, 1},        {0x1bcu, 0x1bcu, 1, 1},        {0x1c4u, 0x1c4u, 1, 2},
      {0x1c5u, 0x1c5u, 1, 1},        {0x1c7u, 0x1c7u, 1, 2},        {0x1c8u, 0x1c8u, 1, 1},
      {0x1cau, 0x1cau, 1, 2},        {0x1cbu, 0x1dbu, 2, 1},        {0x1deu, 0x1eeu, 2, 1},
      {0x1f1u, 0x1f1u, 1, 2},        {0x1f2u, 0x1f4u, 2, 1},        {0x1f6u, 0x1f6u, 1, -97},
      {0x1f7u, 0x1f7u, 1, -56},      {0x1f8u, 0x21eu, 2, 1},        {0x220u, 0x220u, 1, -130},
      {0x222u, 0x232u, 2, 1},        {0x23au, 0x23au, 1, 10795},    {0x23bu, 0x23bu, 1, 1},
      {0x23du, 0x23du, 1, -163},     {0x23eu, 0x23eu, 1, 10792},    {0x241u, 0x241u, 1, 1},
      {0x243u, 0x243u, 1, -195},     {0x244u, 0x244u, 1, 69},       {0x245u, 0x245u, 1, 71},
      {0x246u, 0x24eu, 2, 1},        {0x345u, 0x345u, 1, 116},      {0x370u, 0x372u, 2, 1},
      {0x376u, 0x376u, 1, 1},        {0x37fu, 0x37fu, 1, 116},      {0x386u, 0x386u, 1, 38},
      {0x388u, 0x38au, 1, 37},       {0x38cu, 0x38cu, 1, 64},       {0x38eu, 0x38fu, 1, 63},
      {0x391u, 0x3a1u, 1, 32},       {0x3a3u, 0x3abu, 1, 32},       {0x3c2u, 0x3c2u, 1, 1},
      {0x3cfu, 0x3cfu, 1, 8},        {0x3d0u, 0x3d0u, 1, -30},      {0x3d1u, 0x3d1u, 1, -25},
      {0x3d5u, 0x3d5u, 1, -15},      {0x3d6u, 0x3d6u, 1, -22},      {0x3d8u, 0x3eeu, 2, 1},
      {0x3f0u, 0x3f0u, 1, -54},      {0x3f1u, 0x3f1u, 1, -48},      {0x3f4u, 0x3f4u, 1, -60},
      {0x3f5u, 0x3f5u, 1, -64},      {0x3f7u, 0x3f7u, 1, 1},        {0x3f9u, 0x3f9u, 1, -7},
      {0x3fau, 0x3fau, 1, 1},        {0x3fdu, 0x3ffu, 1, -130},     {0x400u, 0x40fu, 1, 80},
      {0x410u, 0x42fu, 1, 32},       {0x460u, 0x480u, 2, 1},        {0x48au, 0x4beu, 2, 1},
      {0x4c0u, 0x4c0u, 1, 15},       {0x4c1u, 0x4cdu, 2, 1},        {0x4d0u, 0x52eu, 2, 1},
      {0x531u, 0x556u, 1, 48},       {0x10a0u, 0x10c5u, 1, 7264},   {0x10c7u, 0x10c7u, 1, 7264},
      {0x10cdu, 0x10cdu, 1, 7264},   {0x13f8u, 0x13fdu, 1, -8},     {0x1c80u, 0x1c80u, 1, -6222},
      {0x1c81u, 0x1c81u, 1, -6221},  {0x1c82u, 0x1c82u, 1, -6212},  {0x1c83u, 0x1c84u, 1, -6210},
      {0x1c85u, 0x1c85u, 1, -6211},  {0x1c86u, 0x1c86u, 1, -6204},  {0x1c87u, 0x1c87u, 1, -6180},
      {0x1c88u, 0x1c88u, 1, 35267},  {0x1c89u, 0x1c89u, 1, 1},      {0x1c90u, 0x1cbau, 1, -3008},
      {0x1cbdu, 0x1cbfu, 1, -3008},  {0x1e00u, 0x1e94u, 2, 1},      {0x1e9bu, 0x1e9bu, 1, -58},
      {0x1e9eu, 0x1e9eu, 1, -7615},  {0x1ea0u, 0x1efeu, 2, 1},      {0x1f08u, 0x1f0fu, 1, -8},
      {0x1f18u, 0x1f1du, 1, -8},     {0x1f28u, 0x1f2fu, 1, -8},     {0x1f38u, 0x1f3fu, 1, -8},
      {0x1f48u, 0x1f4du, 1, -8},     {0x1f59u, 0x1f5fu, 2, -8},     {0x1f68u, 0x1f6fu, 1, -8},
      {0x1f88u, 0x1f8fu, 1, -8},     {0x1f98u, 0x1f9fu, 1, -8},     {0x1fa8u, 0x1fafu, 1, -8},
      {0x1fb8u, 0x1fb9u, 1, -8},     {0x1fbau, 0x1fbbu, 1, -74},    {0x1fbcu, 0x1fbcu, 1, -9},
      {0x1fbeu, 0x1fbeu, 1, -7173},  {0x1fc8u, 0x1fcbu, 1, -86},    {0x1fccu, 0x1fccu, 1, -9},
      {0x1fd3u, 0x1fd3u, 1, -7235},  {0x1fd8u, 0x1fd9u, 1, -8},     {0x1fdau, 0x1fdbu, 1, -100},
      {0x1fe3u, 0x1fe3u, 1, -7219},  {0x1fe8u, 0x1fe9u, 1, -8},     {0x1feau, 0x1febu, 1, -112},
      {0x1fecu, 0x1fecu, 1, -7},     {0x1ff8u, 0x1ff9u, 1, -128},   {0x1ffau, 0x1ffbu, 1, -126},
      {0x1ffcu, 0x1ffcu, 1, -9},     {0x2126u, 0x2126u, 1, -7517},  {0x212au, 0x212au, 1, -8383},
      {0x212bu, 0x212bu, 1, -8262},  {0x2132u, 0x2132u, 1, 28},     {0x2160u, 0x216fu, 1, 16},
      {0x2183u, 0x2183u, 1, 1},      {0x24b6u, 0x24cfu, 1, 26},     {0x2c00u, 0x2c2fu, 1, 48},
      {0x2c60u, 0x2c60u, 1, 1},      {0x2c62u, 0x2c62u, 1, -10743}, {0x2c63u, 0x2c63u, 1, -3814},
      {0x2c64u, 0x2c64u, 1, -10727}, {0x2c67u, 0x2c6bu, 2, 1},      {0x2c6du, 0x2c6du, 1, -10780},
      {0x2c6eu, 0x2c6eu, 1, -10749}, {0x2c6fu, 0x2c6fu, 1, -10783}, {0x2c70u, 0x2c70u, 1, -10782},
      {0x2c72u, 0x2c72u, 1, 1},      {0x2c75u, 0x2c75u, 1, 1},      {0x2c7eu, 0x2c7fu, 1, -10815},
      {0x2c80u, 0x2ce2u, 2, 1},      {0x2cebu, 0x2cedu, 2, 1},      {0x2cf2u, 0x2cf2u, 1, 1},
      {0xa640u, 0xa66cu, 2, 1},      {0xa680u, 0xa69au, 2, 1},      {0xa722u, 0xa72eu, 2, 1},
      {0xa732u, 0xa76eu, 2, 1},      {0xa779u, 0xa77bu, 2, 1},      {0xa77du, 0xa77du, 1, -35332},
      {0xa77eu, 0xa786u, 2, 1},      {0xa78bu, 0xa78bu, 1, 1},      {0xa78du, 0xa78du, 1, -42280},
      {0xa790u, 0xa792u, 2, 1},      {0xa796u, 0xa7a8u, 2, 1},      {0xa7aau, 0xa7aau, 1, -42308},
      {0xa7abu, 0xa7abu, 1, -42319}, {0xa7acu, 0xa7acu, 1, -42315}, {0xa7adu, 0xa7adu, 1, -42305},
      {0xa7aeu, 0xa7aeu, 1, -42308}, {0xa7b0u, 0xa7b0u, 1, -42258}, {0xa7b1u, 0xa7b1u, 1, -42282},
      {0xa7b2u, 0xa7b2u, 1, -42261}, {0xa7b3u, 0xa7b3u, 1, 928},    {0xa7b4u, 0xa7c2u, 2, 1},
      {0xa7c4u, 0xa7c4u, 1, -48},    {0xa7c5u, 0xa7c5u, 1, -42307}, {0xa7c6u, 0xa7c6u, 1, -35384},
      {0xa7c7u, 0xa7c9u, 2, 1},      {0xa7cbu, 0xa7cbu, 1, -42343}, {0xa7ccu, 0xa7ccu, 1, 1},
      {0xa7d0u, 0xa7d0u, 1, 1},      {0xa7d6u, 0xa7dau, 2, 1},      {0xa7dcu, 0xa7dcu, 1, -42561},
      {0xa7f5u, 0xa7f5u, 1, 1},      {0xab70u, 0xabbfu, 1, -38864}, {0xfb05u, 0xfb05u, 1, 1},
      {0xff21u, 0xff3au, 1, 32},     {0x10400u, 0x10427u, 1, 40},   {0x104b0u, 0x104d3u, 1, 40},
      {0x10570u, 0x1057au, 1, 39},   {0x1057cu, 0x1058au, 1, 39},   {0x1058cu, 0x10592u, 1, 39},
      {0x10594u, 0x10595u, 1, 39},   {0x10c80u, 0x10cb2u, 1, 64},   {0x10d50u, 0x10d65u, 1, 32},
      {0x118a0u, 0x118bfu, 1, 32},   {0x16e40u, 0x16e5fu, 1, 32},   {0x1e900u, 0x1e921u, 1, 34},
  };
  constexpr size_t kCount = sizeof(kTable) / sizeof(kTable[0]);
  size_t lo = 0;
  size_t hi = kCount;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (cp < kTable[mid].from) {
      hi = mid;
    } else if (cp > kTable[mid].to) {
      lo = mid + 1;
    } else {
      return ((cp - kTable[mid].from) % kTable[mid].step == 0)
                 ? static_cast<uint32_t>(static_cast<int32_t>(cp) + kTable[mid].delta)
                 : cp;
    }
  }
  return cp;
}

// Unicode simple case-folding for tag deduplication (preserves first-occurrence spelling/order).
std::string FoldCaseUtf8(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  size_t pos = 0;
  uint32_t cp = 0;
  while (pos < s.size()) {
    const size_t start = pos;
    if (!DecodeUtf8Scalar(s, &pos, &cp)) {
      out.push_back(s[start]);
      pos = start + 1;
      continue;
    }
    const uint32_t folded = SimpleFoldCaseScalar(cp);
    if (folded == cp) {
      out.append(s, start, pos - start);
    } else {
      AppendUtf8Scalar(out, folded);
    }
  }
  return out;
}

bool ContainsNul(const std::string &s) { return s.find('\0') != std::string::npos; }

std::string TrailingLineEnding(const std::string &s) {
  if (s.size() >= 2 && s[s.size() - 2] == '\r' && s[s.size() - 1] == '\n') {
    return "\r\n";
  }
  if (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    return std::string(1, s.back());
  }
  return {};
}

std::string ReplaceLfWithLineEnding(const std::string &s, const std::string &le) {
  if (le == "\n" || le.empty()) {
    return s;
  }
  std::string out;
  out.reserve(s.size() + 16);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r') {
      out += le;
      if (i + 1 < s.size() && s[i + 1] == '\n') {
        ++i;
      }
    } else if (s[i] == '\n') {
      out += le;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::vector<std::string> EditedTags(const std::vector<std::string> &tags) {
  std::vector<std::string> result;
  std::unordered_set<std::string> seen;
  for (const auto &tag : tags) {
    const std::string trimmed = TrimUtf8(tag);
    if (trimmed.empty()) continue;
    const std::string folded = FoldCaseUtf8(trimmed);
    if (seen.insert(folded).second) {
      result.push_back(trimmed);
    }
  }
  return result;
}

bool IsLeapYear(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

int DaysInMonth(int y, int m) {
  static constexpr int kDays[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) return 0;
  return (m == 2 && IsLeapYear(y)) ? 29 : kDays[m];
}

bool IsValidIsoDate(const std::string &s) {
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
  for (size_t i : {0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u}) {
    if (!IsAsciiDigit(s[i])) return false;
  }
  const int y = std::stoi(s.substr(0, 4));
  const int m = std::stoi(s.substr(5, 2));
  const int d = std::stoi(s.substr(8, 2));
  return y >= 1 && m >= 1 && m <= 12 && d >= 1 && d <= DaysInMonth(y, m);
}

bool IsValidIsoTimestamp(const std::string &s) {
  // YYYY-MM-DDTHH:MM:SS(.s{1,3})?(Z|[+-]HH:MM)
  if (s.size() < 20) return false;
  if (!IsValidIsoDate(s.substr(0, 10)) || s[10] != 'T') return false;
  if (!IsAsciiDigit(s[11]) || !IsAsciiDigit(s[12]) || s[13] != ':' || !IsAsciiDigit(s[14]) ||
      !IsAsciiDigit(s[15]) || s[16] != ':' || !IsAsciiDigit(s[17]) || !IsAsciiDigit(s[18])) {
    return false;
  }
  const int hh = std::stoi(s.substr(11, 2));
  const int mm = std::stoi(s.substr(14, 2));
  const int ss = std::stoi(s.substr(17, 2));
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return false;
  size_t pos = 19;
  if (pos < s.size() && s[pos] == '.') {
    ++pos;
    size_t digits = 0;
    while (pos < s.size() && IsAsciiDigit(s[pos])) {
      ++pos;
      ++digits;
    }
    if (digits < 1 || digits > 3) return false;
  }
  if (pos >= s.size()) return false;
  if (s[pos] == 'Z') {
    return pos + 1 == s.size();
  }
  if (s[pos] == '+' || s[pos] == '-') {
    if (pos + 6 != s.size() || s[pos + 3] != ':') return false;
    if (!IsAsciiDigit(s[pos + 1]) || !IsAsciiDigit(s[pos + 2]) || !IsAsciiDigit(s[pos + 4]) ||
        !IsAsciiDigit(s[pos + 5])) {
      return false;
    }
    const int oh = std::stoi(s.substr(pos + 1, 2));
    const int om = std::stoi(s.substr(pos + 4, 2));
    return oh >= 0 && oh <= 23 && om >= 0 && om <= 59;
  }
  return false;
}

std::string FormatCurrentTimestampUtcMs() {
  const auto now = std::chrono::system_clock::now();
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &t);
#else
  gmtime_r(&t, &utc);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900,
                utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec,
                static_cast<int>(ms.count()));
  return buf;
}

std::string Sha256Hex(const std::string &bytes) {
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256(digest.data(), reinterpret_cast<const unsigned char *>(bytes.data()),
                     bytes.size());
  std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex{};
  sodium_bin2hex(hex.data(), hex.size(), digest.data(), digest.size());
  return hex.data();
}

std::string NormalizedAnchorPayload(const std::string &utf8) {
  std::string out;
  out.reserve(utf8.size());
  for (size_t i = 0; i < utf8.size(); ++i) {
    const unsigned char b = static_cast<unsigned char>(utf8[i]);
    if (b == '\r') {
      out.push_back('\n');
      if (i + 1 < utf8.size() && utf8[i + 1] == '\n') {
        ++i;
      }
    } else if (b == 0xC2u && i + 1 < utf8.size() &&
               static_cast<unsigned char>(utf8[i + 1]) == 0xA0u) {
      // U+00A0 NBSP -> ASCII space.
      out.push_back(' ');
      ++i;
    } else if (b == 0xE2u && i + 2 < utf8.size() &&
               static_cast<unsigned char>(utf8[i + 1]) == 0x80u &&
               (static_cast<unsigned char>(utf8[i + 2]) == 0xA8u ||
                static_cast<unsigned char>(utf8[i + 2]) == 0xA9u)) {
      // U+2028 / U+2029 -> '\n'.
      out.push_back('\n');
      i += 2;
    } else {
      out.push_back(utf8[i]);
    }
  }
  return out;
}

std::optional<std::string> EncodeMarkdownText(const std::string &text, cmark_text_context ctx) {
  if (!IsValidUtf8(text)) {
    return std::nullopt;
  }
  if (ctx != CMARK_TEXT_PARAGRAPH && ContainsLineOrParaSep(text)) {
    return std::nullopt;
  }
  constexpr int kOptions = CMARK_OPT_VIEWER | CMARK_OPT_LINKIFY;
  std::unique_ptr<char, void (*)(void *)> result(
      cmark_text_to_markdown(text.data(), text.size(), ctx, kOptions),
      cmark_get_default_mem_allocator()->free);
  if (!result) {
    return std::nullopt;
  }
  return std::string(result.get());
}

bool IsUtf8Boundary(const std::string &source, int pos) {
  if (pos < 0 || static_cast<size_t>(pos) > source.size()) {
    return false;
  }
  if (static_cast<size_t>(pos) < source.size() &&
      IsUtf8Continuation(static_cast<unsigned char>(source[pos]))) {
    return false;
  }
  if (pos > 0 && static_cast<size_t>(pos) < source.size() && source[pos - 1] == '\r' &&
      source[pos] == '\n') {
    return false;
  }
  return true;
}

struct SourceLine {
  int start = 0;
  int end = 0;
  int next = 0;
  int utf16_start = 0;
  std::vector<int> byte_boundaries;  // byte offset relative to line start -> absolute byte offset
};

class SourceLines {
 public:
  explicit SourceLines(const std::string &source) : source_(source) {
    int start = 0;
    int utf16_total = 0;
    do {
      SourceLine line;
      line.start = start;
      line.utf16_start = utf16_total;
      line.byte_boundaries.push_back(start);
      int pos = start;
      while (static_cast<size_t>(pos) < source_.size() && source_[pos] != '\r' &&
             source_[pos] != '\n') {
        size_t next = static_cast<size_t>(pos);
        uint32_t cp = 0;
        if (!DecodeUtf8Scalar(source_, &next, &cp)) {
          valid_ = false;
          next = static_cast<size_t>(pos) + 1;
          cp = 0xFFFDu;
        }
        const int bytes = static_cast<int>(next) - pos;
        for (int i = 1; i < bytes; ++i) {
          line.byte_boundaries.push_back(-1);
        }
        pos = static_cast<int>(next);
        line.byte_boundaries.push_back(pos);
        utf16_total += (cp >= 0x10000u) ? 2 : 1;
      }
      line.end = pos;
      if (static_cast<size_t>(pos) < source_.size()) {
        const bool crlf = source_[pos] == '\r' && static_cast<size_t>(pos + 1) < source_.size() &&
                          source_[pos + 1] == '\n';
        pos += crlf ? 2 : 1;
        utf16_total += crlf ? 2 : 1;
      }
      line.next = pos;
      lines_.push_back(std::move(line));
      if (pos == start || static_cast<size_t>(pos) == source_.size()) {
        break;
      }
      start = pos;
    } while (true);
  }

  int Position(int line_num, int column, bool inclusive_end = false) const {
    if (line_num < 1 || line_num > static_cast<int>(lines_.size())) {
      return -1;
    }
    const auto &line = lines_[line_num - 1];
    const int byte = column - (inclusive_end ? 0 : 1);
    return byte >= 0 && byte < static_cast<int>(line.byte_boundaries.size())
               ? line.byte_boundaries[byte]
               : -1;
  }

  int Utf16Offset(int byte_pos) const {
    if (byte_pos <= 0) return 0;
    // Binary search for line containing byte_pos.
    auto it = std::upper_bound(lines_.begin(), lines_.end(), byte_pos,
                               [](int pos, const SourceLine &l) { return pos < l.start; });
    if (it != lines_.begin()) {
      --it;
    }
    int utf16 = it->utf16_start;
    size_t p = static_cast<size_t>(it->start);
    const size_t target = std::min<size_t>(static_cast<size_t>(byte_pos), source_.size());
    while (p < target) {
      uint32_t cp = 0;
      if (!DecodeUtf8Scalar(source_, &p, &cp)) {
        ++p;
        utf16 += 1;
      } else {
        utf16 += (cp >= 0x10000u) ? 2 : 1;
      }
    }
    return utf16;
  }

  bool IsSetextUnderline(const std::string &line) const {
    size_t i = 0;
    int spaces = 0;
    while (i < line.size() && line[i] == ' ' && spaces < 3) {
      ++i;
      ++spaces;
    }
    if (i >= line.size() || (line[i] != '=' && line[i] != '-')) {
      return false;
    }
    const char ch = line[i];
    while (i < line.size() && line[i] == ch) {
      ++i;
    }
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      ++i;
    }
    return i == line.size();
  }

  int EndLine(cmark_node *node) const {
    const int first = cmark_node_get_start_line(node);
    if (cmark_node_get_type(node) == CMARK_NODE_HTML_BLOCK) {
      const char *literal = cmark_node_get_literal(node);
      int last = first;
      if (literal) {
        for (const char *ch = literal; *ch; ++ch) {
          if (*ch == '\n' && ch[1]) {
            ++last;
          }
        }
      }
      return last;
    }
    int sl = 0, sc = 0, el = 0, ec = 0;
    if (cmark_node_get_type(node) == CMARK_NODE_HEADING &&
        !cmark_node_get_syntax_extent(node, &sl, &sc, &el, &ec)) {
      for (int line = first + 1;
           line <= cmark_node_get_end_line(node) && line <= static_cast<int>(lines_.size());
           ++line) {
        if (IsSetextUnderline(Text(line))) {
          return line;
        }
      }
    }
    return cmark_node_get_end_line(node);
  }

  TodoSourceRange NodeRange(cmark_node *node) const {
    if (cmark_node_get_type(node) == CMARK_NODE_HTML_BLOCK ||
        cmark_node_get_type(node) == CMARK_NODE_HEADING) {
      return FullRange(node);
    }
    return {Position(cmark_node_get_start_line(node), cmark_node_get_start_column(node)),
            Position(cmark_node_get_end_line(node), cmark_node_get_end_column(node), true)};
  }

  TodoSourceRange FullRange(cmark_node *node) const {
    const int first = cmark_node_get_start_line(node);
    const int last = EndLine(node);
    if (first < 1 || last < first || last > static_cast<int>(lines_.size())) {
      return {};
    }
    return {lines_[first - 1].start, lines_[last - 1].next};
  }
  int EndLineForHalfOpenRange(int start, int end, int fallback_line) const {
    if (end <= start || lines_.empty()) {
      return fallback_line;
    }
    auto it =
        std::lower_bound(lines_.begin(), lines_.end(), end,
                         [](const SourceLine &line, int target) { return line.next < target; });
    if (it == lines_.end()) {
      return static_cast<int>(lines_.size());
    }
    const int line_num = static_cast<int>(it - lines_.begin()) + 1;
    return std::max(fallback_line, line_num);
  }

  std::string Text(int line_num) const {
    const auto &line = lines_[line_num - 1];
    return source_.substr(line.start, line.end - line.start);
  }

  const std::string &source_;
  std::vector<SourceLine> lines_;
  bool valid_ = true;
};

int VisualColumn(const std::string &text, int end_byte) {
  int column = 0;
  size_t pos = 0;
  const size_t limit = std::min<size_t>(static_cast<size_t>(end_byte), text.size());
  while (pos < limit) {
    if (text[pos] == '\t') {
      column = (column / 4 + 1) * 4;
      ++pos;
    } else {
      uint32_t cp = 0;
      if (!DecodeUtf8Scalar(text, &pos, &cp)) {
        ++pos;
      }
      column += 1;
    }
  }
  return column;
}

std::string StripIndent(const std::string &text, int columns) {
  size_t index = 0;
  int column = 0;
  while (index < text.size() && column < columns && (text[index] == ' ' || text[index] == '\t')) {
    column = text[index] == '\t' ? (column / 4 + 1) * 4 : column + 1;
    ++index;
  }
  const int pad = std::max(0, column - columns);
  return std::string(static_cast<size_t>(pad), ' ') + text.substr(index);
}

std::string InlineText(cmark_node *node) {
  std::string result;
  for (auto *child = cmark_node_first_child(node); child; child = cmark_node_next(child)) {
    switch (cmark_node_get_type(child)) {
      case CMARK_NODE_TEXT:
      case CMARK_NODE_CODE:
      case CMARK_NODE_FORMULA_INLINE:
        if (const char *lit = cmark_node_get_literal(child)) {
          result += lit;
        }
        break;
      case CMARK_NODE_SOFTBREAK:
      case CMARK_NODE_LINEBREAK:
        result.push_back('\n');
        break;
      case CMARK_NODE_HTML_INLINE:
        break;
      default:
        result += InlineText(child);
        break;
    }
  }
  return result;
}

enum class CommentKind { Ordinary, File, Group, List, Item, Invalid };

CommentKind ClassifyComment(const std::string &body) {
  if (body.rfind("todo:", 0) == 0) return CommentKind::File;
  if (body.rfind("todo-group:", 0) == 0) return CommentKind::Group;
  if (body.rfind("todo-list:", 0) == 0) return CommentKind::List;
  if (body.rfind("todo-item:", 0) == 0) return CommentKind::Item;
  return CommentKind::Ordinary;
}

struct ParsedComment {
  CommentKind kind = CommentKind::Invalid;
  TodoSourceRange range;
  nlohmann::json properties = nlohmann::json::object();
  std::string created_at;
  std::string completed_at;
  int line = 1;
};

class TodoParser {
 public:
  explicit TodoParser(const std::string &source) : lines_(source) {
    document_.source = source;
    covered_.assign(lines_.lines_.size(), false);
    for (const auto &line : lines_.lines_) {
      if (line.next != line.end) {
        document_.line_ending = source.substr(line.end, line.next - line.end);
        break;
      }
    }
  }

  TodoDocument Parse() {
    if (!lines_.valid_) {
      Error(1, "invalid_utf8", "Source contains invalid UTF-8.");
      return std::move(document_);
    }
    std::unique_ptr<cmark_node, decltype(&cmark_node_free)> root(
        cmark_parse_document(document_.source.data(), document_.source.size(),
                             CMARK_OPT_TASKLISTS | CMARK_OPT_SOURCE_SYNTAX),
        &cmark_node_free);
    if (!root) {
      Error(1, "cmark_failed", "Markdown parsing failed.");
      return std::move(document_);
    }
    for (auto *node = cmark_node_first_child(root.get()); node; node = cmark_node_next(node)) {
      const auto type = cmark_node_get_type(node);
      if (type == CMARK_NODE_HEADING && cmark_node_get_heading_level(node) == 1) {
        ParseGroup(node);
      } else if (type == CMARK_NODE_HEADING && cmark_node_get_heading_level(node) == 2) {
        ParseList(node);
      } else if (type == CMARK_NODE_HTML_BLOCK) {
        ParseRootComment(node);
      } else if (type == CMARK_NODE_LIST && cmark_node_get_list_type(node) == CMARK_BULLET_LIST &&
                 current_list_ >= 0) {
        auto &list = document_.lists[current_list_];
        for (auto *item = cmark_node_first_child(node); item; item = cmark_node_next(item)) {
          list.items.push_back(ParseItem(item));
        }
      } else if (type == CMARK_NODE_BLOCK_QUOTE && current_list_ >= 0) {
        auto &list = document_.lists[current_list_];
        if (list.description_range.IsValid() || !list.items.empty()) {
          Error(node, "list_description_order",
                "A list allows one description blockquote before its tasks.");
        } else {
          list.description_range = lines_.FullRange(node);
          list.description = DecodeQuote(node, 0);
        }
        Cover(node);
      } else {
        Error(node, "unsupported_block",
              "Unsupported document block; use H1 groups, H2 lists, and checkbox tasks under H2.");
        Cover(node);
      }
    }
    FinishList(static_cast<int>(document_.source.size()));
    FinishGroup(static_cast<int>(document_.source.size()));
    AssignIdentities();
    for (size_t i = 0; i < lines_.lines_.size(); ++i) {
      if (!covered_[i] && !TrimUtf8(lines_.Text(static_cast<int>(i) + 1)).empty()) {
        Error(static_cast<int>(i) + 1, "unowned_source",
              "Unowned source text (including reference definitions) is not supported.");
      }
    }
    std::stable_sort(
        document_.diagnostics.begin(), document_.diagnostics.end(),
        [](const TodoDiagnostic &a, const TodoDiagnostic &b) { return a.line < b.line; });
    return std::move(document_);
  }

 private:
  void Error(int line, const char *code, const char *message) {
    document_.diagnostics.push_back({std::max(1, line), code, message});
  }

  void Error(cmark_node *node, const char *code, const char *message) {
    Error(cmark_node_get_start_line(node), code, message);
  }

  void Cover(cmark_node *node) {
    if (!lines_.NodeRange(node).IsValid()) {
      Error(node, "invalid_utf8_boundary",
            "Markdown source positions must lie on UTF-8 codepoint boundaries.");
    }
    const int first = cmark_node_get_start_line(node);
    const int last = lines_.EndLine(node);
    for (int line = std::max(1, first); line <= last && line <= static_cast<int>(covered_.size());
         ++line) {
      covered_[line - 1] = true;
    }
  }

  bool WhitespaceBetween(int start, int end) const {
    if (start < 0 || end < start || static_cast<size_t>(end) > document_.source.size()) {
      return false;
    }
    size_t pos = static_cast<size_t>(start);
    while (pos < static_cast<size_t>(end)) {
      uint32_t cp = 0;
      if (!DecodeUtf8Scalar(document_.source, &pos, &cp) || !IsUnicodeSpace(cp)) {
        return false;
      }
    }
    return true;
  }

  void CheckInlineMetadata(cmark_node *node) {
    for (auto *child = cmark_node_first_child(node); child; child = cmark_node_next(child)) {
      if (cmark_node_get_type(child) == CMARK_NODE_HTML_INLINE) {
        const char *lit = cmark_node_get_literal(child);
        const std::string html = lit ? TrimUtf8(lit) : std::string();
        if (html.rfind("<!--", 0) == 0 &&
            ClassifyComment(TrimUtf8(html.substr(4))) != CommentKind::Ordinary) {
          Error(child, "inline_metadata",
                "Owned metadata must occupy its own line immediately after its owner.");
        }
      }
      CheckInlineMetadata(child);
    }
  }

  ParsedComment ParseComment(cmark_node *node) {
    ParsedComment comment;
    comment.range = lines_.FullRange(node);
    comment.line = cmark_node_get_start_line(node);
    Cover(node);
    const std::string raw = TrimUtf8(document_.Text(comment.range));
    size_t pos = 0;
    bool found = false;
    while (pos < raw.size()) {
      while (pos < raw.size()) {
        size_t next = pos;
        uint32_t cp = 0;
        if (!DecodeUtf8Scalar(raw, &next, &cp) || !IsUnicodeSpace(cp)) break;
        pos = next;
      }
      if (pos == raw.size()) break;
      if (raw.compare(pos, 4, "<!--") != 0) {
        Error(node, "raw_html_block",
              "Only opaque HTML comments, not raw HTML blocks, are supported.");
        return comment;
      }
      const size_t close = raw.find("-->", pos + 4);
      if (close == std::string::npos) {
        Error(node, "unterminated_comment", "Unterminated HTML comment.");
        return comment;
      }
      const std::string body = TrimUtf8(raw.substr(pos + 4, close - pos - 4));
      const CommentKind kind = ClassifyComment(body);
      if (kind != CommentKind::Ordinary) {
        if (found || pos != 0 || close + 3 != raw.size() ||
            cmark_node_get_start_line(node) != lines_.EndLine(node)) {
          Error(node, "multiline_metadata", "Owned metadata must be a single whole-line comment.");
          return comment;
        }
        comment.kind = kind;
        const size_t colon = body.find(':');
        try {
          const auto json = nlohmann::json::parse(body.substr(colon + 1));
          if (!json.is_object()) {
            Error(node, "invalid_metadata_json", "Metadata must contain a valid JSON object.");
          } else {
            comment.properties = json;
            ValidateProperties(comment);
          }
        } catch (...) {
          Error(node, "invalid_metadata_json", "Metadata must contain a valid JSON object.");
        }
        return comment;
      }
      found = true;
      pos = close + 3;
    }
    if (found) {
      comment.kind = CommentKind::Ordinary;
    } else {
      Error(node, "raw_html_block",
            "Only opaque HTML comments, not raw HTML blocks, are supported.");
    }
    return comment;
  }

  void ValidateProperties(ParsedComment &comment) {
    const auto &props = comment.properties;
    if (comment.kind == CommentKind::File) {
      if (!props.contains("version") || !props["version"].is_number() ||
          props["version"].get<double>() != 1.0) {
        Error(comment.line, "invalid_version", "The TODO format version must be the integer 1.");
      }
      return;
    }
    if (props.contains("id")) {
      if (!props["id"].is_string() || props["id"].get<std::string>().empty() ||
          ContainsNul(props["id"].get<std::string>())) {
        Error(comment.line, "invalid_owner_id",
              "An owner ID must be a nonempty string without NUL bytes.");
      }
    }
    if (comment.kind == CommentKind::Group && props.contains("default") &&
        !props["default"].is_boolean()) {
      Error(comment.line, "invalid_group_default", "Group default must be a boolean.");
    }
    if (comment.kind == CommentKind::List && props.contains("icon") && !props["icon"].is_string()) {
      Error(comment.line, "invalid_list_icon", "List icon must be a string.");
    }
    if (comment.kind != CommentKind::Item) {
      return;
    }
    if (props.contains("important") && !props["important"].is_boolean()) {
      Error(comment.line, "invalid_task_important", "Task importance must be a boolean.");
    }
    for (const char *key : {"due", "myDay"}) {
      if (!props.contains(key)) continue;
      if (!props[key].is_string() || !IsValidIsoDate(props[key].get<std::string>())) {
        Error(comment.line, "invalid_task_date",
              "Task dates must be valid calendar dates in YYYY-MM-DD form.");
      }
    }
    auto parse_ts = [&](const char *key, std::string *dest, const char *code, const char *msg) {
      if (!props.contains(key)) return;
      if (props[key].is_string()) {
        const std::string text = props[key].get<std::string>();
        if (IsValidIsoTimestamp(text)) {
          *dest = text;
          return;
        }
      }
      Error(comment.line, code, msg);
    };
    parse_ts("createdAt", &comment.created_at, "invalid_created_at",
             "Task creation timestamps must be valid ISO 8601 dates and times with an explicit UTC "
             "or numeric offset.");
    parse_ts("completedAt", &comment.completed_at, "invalid_completed_at",
             "Task completion timestamps must be valid ISO 8601 dates and times with an explicit "
             "UTC or numeric offset.");
    if (props.contains("tags")) {
      const auto &tags = props["tags"];
      bool valid = tags.is_array();
      if (valid) {
        for (const auto &tag : tags) {
          if (!tag.is_string() || tag.get<std::string>().empty() ||
              ContainsNul(tag.get<std::string>())) {
            valid = false;
            break;
          }
        }
      }
      if (!valid) {
        Error(comment.line, "invalid_task_tags", "Task tags must be an array of nonempty strings.");
      }
    }
  }

  template <typename Owner>
  void ParseHeading(cmark_node *node, Owner &owner) {
    owner.heading_range = lines_.FullRange(node);
    owner.range = {owner.heading_range.start, -1};
    owner.metadata_insertion = owner.heading_range.end;
    const int first_line = cmark_node_get_start_line(node);
    owner.line = first_line;
    const auto &line = lines_.lines_[first_line - 1];
    const std::string opening = lines_.Text(first_line);
    int sl = 0, sc = 0, el = 0, ec = 0;
    if (cmark_node_get_syntax_extent(node, &sl, &sc, &el, &ec)) {
      owner.title_syntax_range = {lines_.Position(sl, sc), lines_.Position(el, ec)};
      // Match ^ {0,3}#{1,2}(?:[ \t]+|$)
      size_t p = 0;
      int spaces = 0;
      while (p < opening.size() && opening[p] == ' ' && spaces < 3) {
        ++p;
        ++spaces;
      }
      int hashes = 0;
      while (p < opening.size() && opening[p] == '#' && hashes < 2) {
        ++p;
        ++hashes;
      }
      bool atx_ok = (hashes >= 1 && hashes <= 2);
      if (atx_ok && p < opening.size()) {
        if (opening[p] == ' ' || opening[p] == '\t') {
          while (p < opening.size() && (opening[p] == ' ' || opening[p] == '\t')) {
            ++p;
          }
        } else {
          atx_ok = false;
        }
      }
      if (!atx_ok || !owner.title_syntax_range.IsValid()) {
        Error(node, "invalid_heading_positions", "Invalid heading source positions.");
      } else {
        int start = static_cast<int>(p);
        int end = static_cast<int>(opening.size());
        while (end > start) {
          size_t prev = static_cast<size_t>(end - 1);
          while (prev > static_cast<size_t>(start) &&
                 IsUtf8Continuation(static_cast<unsigned char>(opening[prev]))) {
            --prev;
          }
          size_t probe = prev;
          uint32_t cp = 0;
          if (!DecodeUtf8Scalar(opening, &probe, &cp) || probe != static_cast<size_t>(end) ||
              !IsUnicodeSpace(cp)) {
            break;
          }
          end = static_cast<int>(prev);
        }
        // Check closing hashes: [ \t]+#+[ \t]*$
        int cend = static_cast<int>(opening.size());
        while (cend > 0 && (opening[cend - 1] == ' ' || opening[cend - 1] == '\t')) {
          --cend;
        }
        int hstart = cend;
        while (hstart > 0 && opening[hstart - 1] == '#') {
          --hstart;
        }
        if (hstart < cend && hstart > 0 &&
            (opening[hstart - 1] == ' ' || opening[hstart - 1] == '\t')) {
          int sstart = hstart;
          while (sstart > 0 && (opening[sstart - 1] == ' ' || opening[sstart - 1] == '\t')) {
            --sstart;
          }
          end = sstart;
          start = std::min(start, end);
        }
        owner.title_range = {line.start + start, line.start + std::max(start, end)};
      }
    } else {
      owner.setext = true;
      size_t start = 0;
      while (start < opening.size()) {
        size_t next = start;
        uint32_t cp = 0;
        if (!DecodeUtf8Scalar(opening, &next, &cp) || !IsUnicodeSpace(cp)) break;
        start = next;
      }
      size_t end = opening.size();
      while (end > start) {
        size_t prev = end - 1;
        while (prev > start && IsUtf8Continuation(static_cast<unsigned char>(opening[prev]))) {
          --prev;
        }
        size_t probe = prev;
        uint32_t cp = 0;
        if (!DecodeUtf8Scalar(opening, &probe, &cp) || probe != end || !IsUnicodeSpace(cp)) {
          break;
        }
        end = prev;
      }
      owner.title_range = {line.start + static_cast<int>(start),
                           line.start + static_cast<int>(end)};
      owner.title_syntax_range = {line.start, line.end};
      if (lines_.EndLine(node) != first_line + 1) {
        Error(node, "multiline_heading", "Group and list titles must occupy one logical line.");
      }
    }
    owner.title = InlineText(node);
    if (owner.title.find('\n') != std::string::npos) {
      Error(node, "multiline_heading", "Group and list titles must occupy one logical line.");
    }
    if (cmark_node_get_content_start_line(node) != first_line) {
      Error(node, "reference_before_heading",
            "Reference definitions cannot precede a group or list title.");
    }
    CheckInlineMetadata(node);
    Cover(node);
  }

  void FinishList(int end) {
    if (current_list_ >= 0) {
      auto &list = document_.lists[current_list_];
      list.range.end = end;
      list.end_line = lines_.EndLineForHalfOpenRange(list.range.start, end, list.line);
      list.task_insertion = end;
      current_list_ = -1;
    }
  }

  void FinishGroup(int end) {
    if (!document_.groups.empty()) {
      auto &group = document_.groups.back();
      group.range.end = end;
      group.end_line = lines_.EndLineForHalfOpenRange(group.range.start, end, group.line);
      group.list_insertion = end;
    }
  }

  void ParseGroup(cmark_node *node) {
    TodoGroup group;
    ParseHeading(node, group);
    FinishList(group.range.start);
    FinishGroup(group.range.start);
    group.first_list = static_cast<int>(document_.lists.size());
    document_.groups.push_back(std::move(group));
  }

  void ParseList(cmark_node *node) {
    TodoList list;
    ParseHeading(node, list);
    FinishList(list.range.start);
    if (document_.groups.empty()) {
      TodoGroup group;
      group.key = "default:";
      group.title = TodoGroup::kDefaultTitle;
      group.range = {list.range.start, -1};
      group.line = list.line;
      group.implicit = true;
      group.is_default = true;
      document_.groups.push_back(std::move(group));
    }
    list.group_index = static_cast<int>(document_.groups.size()) - 1;
    list.description_insertion = list.metadata_insertion;
    ++document_.groups.back().list_count;
    current_list_ = static_cast<int>(document_.lists.size());
    document_.lists.push_back(std::move(list));
  }

  void ParseRootComment(cmark_node *node) {
    const auto comment = ParseComment(node);
    if (comment.kind == CommentKind::Ordinary) {
      if (current_list_ >= 0) {
        document_.lists[current_list_].comment_ranges.push_back(comment.range);
      } else if (!document_.groups.empty()) {
        document_.groups.back().comment_ranges.push_back(comment.range);
      } else {
        document_.comment_ranges.push_back(comment.range);
      }
    } else if (comment.kind == CommentKind::File && document_.groups.empty() &&
               !document_.metadata_range.IsValid()) {
      document_.metadata_range = comment.range;
      document_.properties = comment.properties;
    } else if (comment.kind == CommentKind::Group && !document_.groups.empty() &&
               current_list_ < 0) {
      auto &group = document_.groups.back();
      if (group.metadata_range.IsValid() ||
          !WhitespaceBetween(group.metadata_insertion, comment.range.start)) {
        Error(node, "group_metadata_slot",
              "Group metadata must immediately follow its H1 and occur only once.");
      } else {
        group.metadata_range = comment.range;
        group.properties = comment.properties;
        group.is_default = comment.properties.contains("default") &&
                           comment.properties["default"].is_boolean() &&
                           comment.properties["default"].get<bool>();
      }
    } else if (comment.kind == CommentKind::List && current_list_ >= 0) {
      auto &list = document_.lists[current_list_];
      if (list.metadata_range.IsValid() ||
          !WhitespaceBetween(list.metadata_insertion, comment.range.start)) {
        Error(node, "list_metadata_slot",
              "List metadata must immediately follow its H2 and occur only once.");
      } else {
        list.metadata_range = comment.range;
        list.properties = comment.properties;
        list.description_insertion = comment.range.end;
      }
    } else if (comment.kind != CommentKind::Invalid) {
      Error(node, "metadata_slot", "Owned metadata is duplicated or in the wrong structural slot.");
    }
  }

  bool ParseOpening(cmark_node *node, std::string &title, bool &checked,
                    TodoSourceRange &title_range, TodoSourceRange &checkbox_range,
                    std::string &indent) {
    const int line_num = cmark_node_get_start_line(node);
    const std::string line = lines_.Text(line_num);
    // Match ^[ \t]*[-+*]([ \t]+)\[([ xX])\](?:[ \t]+(.*)|$)
    size_t p = 0;
    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
    bool matched = false;
    int state_pos = -1;
    int title_start = -1;
    if (p < line.size() && (line[p] == '-' || line[p] == '+' || line[p] == '*')) {
      ++p;
      const size_t sp_start = p;
      while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
      if (p > sp_start && p + 2 < line.size() && line[p] == '[' &&
          (line[p + 1] == ' ' || line[p + 1] == 'x' || line[p + 1] == 'X') && line[p + 2] == ']') {
        state_pos = static_cast<int>(p + 1);
        p += 3;
        if (p == line.size()) {
          matched = true;
          title_start = static_cast<int>(line.size());
        } else if (line[p] == ' ' || line[p] == '\t') {
          while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
          matched = true;
          title_start = static_cast<int>(p);
        }
      }
    }
    auto *paragraph = cmark_node_first_child(node);
    const int state = cmark_node_get_task_checked(node);
    const bool empty_title =
        matched && TrimUtf8(line.substr(static_cast<size_t>(title_start))).empty();
    if (!matched || !paragraph || cmark_node_get_type(paragraph) != CMARK_NODE_PARAGRAPH ||
        (state < 0 && !empty_title)) {
      Error(node, "non_checkbox_item", "Every task or step list entry must be a checkbox item.");
      Cover(node);
      return false;
    }
    const int offset = lines_.lines_[line_num - 1].start;
    checkbox_range = {offset + state_pos, offset + state_pos + 1};
    int title_end = static_cast<int>(line.size());
    while (title_end > title_start) {
      size_t prev = static_cast<size_t>(title_end - 1);
      while (prev > static_cast<size_t>(title_start) &&
             IsUtf8Continuation(static_cast<unsigned char>(line[prev]))) {
        --prev;
      }
      size_t probe = prev;
      uint32_t cp = 0;
      if (!DecodeUtf8Scalar(line, &probe, &cp) || probe != static_cast<size_t>(title_end) ||
          !IsUnicodeSpace(cp)) {
        break;
      }
      title_end = static_cast<int>(prev);
    }
    title_range = {offset + title_start, offset + title_end};
    indent = std::string(static_cast<size_t>(VisualColumn(line, state_pos - 1)), ' ');
    checked = state < 0 ? (line[state_pos] != ' ') : (state != 0);
    title = empty_title ? std::string() : InlineText(paragraph);
    if (cmark_node_get_start_line(paragraph) != line_num ||
        cmark_node_get_content_start_line(paragraph) != line_num ||
        cmark_node_get_end_line(paragraph) != line_num || title.find('\n') != std::string::npos) {
      const int offending = cmark_node_get_end_line(paragraph) > line_num ? line_num + 1 : line_num;
      Error(offending, "multiline_task_title",
            "Task and step titles must occupy only their opening line; quote body prose.");
    }
    CheckInlineMetadata(paragraph);
    Cover(paragraph);
    covered_[line_num - 1] = true;
    return true;
  }

  TodoItem ParseItem(cmark_node *node) {
    TodoItem item;
    item.range = lines_.FullRange(node);
    const int opening_line = cmark_node_get_start_line(node);
    item.line = opening_line;
    item.end_line = lines_.EndLineForHalfOpenRange(item.range.start, item.range.end, item.line);
    item.metadata_insertion = lines_.lines_[opening_line - 1].next;
    item.note_insertion = item.metadata_insertion;
    item.step_insertion = item.range.end;
    if (!ParseOpening(node, item.fields.title, item.fields.checked, item.title_range,
                      item.checkbox_range, item.continuation_indent)) {
      return item;
    }
    for (auto *child = cmark_node_next(cmark_node_first_child(node)); child;
         child = cmark_node_next(child)) {
      switch (cmark_node_get_type(child)) {
        case CMARK_NODE_HTML_BLOCK: {
          const auto comment = ParseComment(child);
          if (comment.kind == CommentKind::Ordinary) {
            item.comment_ranges.push_back(comment.range);
          } else if (comment.kind == CommentKind::Item && !item.metadata_range.IsValid() &&
                     WhitespaceBetween(item.metadata_insertion, comment.range.start)) {
            const std::string line = lines_.Text(comment.line);
            size_t ind = 0;
            while (ind < line.size() && (line[ind] == ' ' || line[ind] == '\t')) ++ind;
            if (VisualColumn(line, static_cast<int>(ind)) !=
                static_cast<int>(item.continuation_indent.size())) {
              Error(child, "task_metadata_indent",
                    "Task metadata must use the bullet's continuation indentation.");
            }
            item.metadata_range = comment.range;
            item.properties = comment.properties;
            item.created_at = comment.created_at;
            item.completed_at = comment.completed_at;
            item.note_insertion = comment.range.end;
          } else if (comment.kind != CommentKind::Invalid) {
            Error(child, "task_metadata_slot",
                  "Task metadata must immediately follow its title and occur only once.");
          }
          break;
        }
        case CMARK_NODE_BLOCK_QUOTE:
          if (item.note_range.IsValid()) {
            Error(child, "multiple_task_notes", "A task allows only one direct note blockquote.");
          } else {
            item.note_range = lines_.FullRange(child);
            item.fields.note =
                DecodeQuote(child, static_cast<int>(item.continuation_indent.size()));
          }
          Cover(child);
          break;
        case CMARK_NODE_LIST:
          if (cmark_node_get_list_type(child) != CMARK_BULLET_LIST) {
            Error(child, "ordered_steps", "Steps must be unordered checkbox items.");
            Cover(child);
            break;
          }
          for (auto *step_node = cmark_node_first_child(child); step_node;
               step_node = cmark_node_next(step_node)) {
            TodoStep step;
            step.range = lines_.FullRange(step_node);
            if (ParseOpening(step_node, step.title, step.checked, step.title_range,
                             step.checkbox_range, step.continuation_indent)) {
              if (auto *extra = cmark_node_next(cmark_node_first_child(step_node))) {
                Error(extra, "step_extra_blocks",
                      "Steps contain only a title and checkbox, not body blocks or deeper steps.");
                Cover(step_node);
              }
            }
            item.steps.push_back(std::move(step));
          }
          break;
        default:
          Error(child, "unsupported_task_body",
                "Task body prose must be quoted; only metadata, one note, and steps are "
                "supported.");
          Cover(child);
          break;
      }
    }
    if (item.properties.contains("important") && item.properties["important"].is_boolean()) {
      item.fields.important = item.properties["important"].get<bool>();
    }
    if (item.properties.contains("due") && item.properties["due"].is_string()) {
      const std::string d = item.properties["due"].get<std::string>();
      if (IsValidIsoDate(d)) item.fields.due = d;
    }
    if (item.properties.contains("myDay") && item.properties["myDay"].is_string()) {
      const std::string d = item.properties["myDay"].get<std::string>();
      if (IsValidIsoDate(d)) item.fields.my_day = d;
    }
    if (item.properties.contains("tags") && item.properties["tags"].is_array()) {
      for (const auto &tag : item.properties["tags"]) {
        if (tag.is_string()) {
          item.fields.tags.push_back(tag.get<std::string>());
        }
      }
    }
    return item;
  }

  std::string DecodeQuote(cmark_node *node, int indent) const {
    std::string out;
    const int first = cmark_node_get_start_line(node);
    const int last = cmark_node_get_end_line(node);
    for (int i = first; i <= last; ++i) {
      if (i > first) out.push_back('\n');
      std::string line = StripIndent(lines_.Text(i), indent);
      size_t pos = 0;
      while (pos < 3 && pos < line.size() && line[pos] == ' ') ++pos;
      if (pos < line.size() && line[pos] == '>') {
        ++pos;
        if (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        line.erase(0, pos);
      }
      out += line;
    }
    return out;
  }

  void AssignIdentity(const nlohmann::json &props, const TodoSourceRange &range,
                      const TodoSourceRange &meta_range, std::string &id, std::string &key) {
    id = (props.contains("id") && props["id"].is_string()) ? props["id"].get<std::string>()
                                                           : std::string();
    key = id.empty() ? ("source:" + std::to_string(lines_.Utf16Offset(range.start))) : ("id:" + id);
    if (!id.empty()) {
      if (!ids_.insert(id).second) {
        Error(document_.LineAt(meta_range.start), "duplicate_id",
              "Group, list, and task IDs must be unique in this file.");
      }
    }
  }

  void AssignIdentities() {
    bool has_default = false;
    for (auto &group : document_.groups) {
      if (!group.implicit) {
        AssignIdentity(group.properties, group.range, group.metadata_range, group.id, group.key);
      }
      if (group.is_default) {
        if (has_default) {
          Error(document_.LineAt(group.metadata_range.start), "multiple_default_groups",
                "Only one Default group is permitted, including leading ungrouped lists.");
        }
        has_default = true;
      }
      for (int i = group.first_list; i < group.first_list + group.list_count; ++i) {
        auto &list = document_.lists[i];
        AssignIdentity(list.properties, list.range, list.metadata_range, list.id, list.key);
        for (auto &item : list.items) {
          AssignIdentity(item.properties, item.range, item.metadata_range, item.id, item.key);
          item.list_key = list.key;
          if (!item.id.empty()) {
            item.anchor = item.key;
          } else {
            item.anchor =
                item.key + ":" + Sha256Hex(NormalizedAnchorPayload(document_.Text(item.range)));
          }
        }
      }
    }
  }

  TodoDocument document_;
  SourceLines lines_;
  std::vector<bool> covered_;
  std::unordered_set<std::string> ids_;
  int current_list_ = -1;
};

TodoSourceEdit EncodedTitleEdit(const TodoDocument &doc, const TodoSourceRange &range,
                                const std::string &title, cmark_text_context ctx) {
  auto replacement = EncodeMarkdownText(title, ctx);
  if (!replacement.has_value()) {
    return {};
  }
  if (range.IsValid() && range.Length() == 0 && !replacement->empty()) {
    if (range.start > 0) {
      const char prev = doc.source[range.start - 1];
      if (prev == '#' || prev == ']') {
        replacement->insert(replacement->begin(), ' ');
      }
    }
    if (static_cast<size_t>(range.end) < doc.source.size() && doc.source[range.end] == '#') {
      replacement->push_back(' ');
    }
  }
  return doc.Edit(range, *replacement);
}

template <typename Owner>
TodoSourceEdit HeadingTitleEdit(const TodoDocument &doc, const Owner &owner,
                                const std::string &title, int level) {
  if (owner.setext && !title.empty() && TrimUtf8(title).empty()) {
    return {};
  }
  if (owner.setext && title.empty()) {
    std::string ending;
    const std::string heading = doc.Text(owner.heading_range);
    if (heading.size() >= 2 && heading.compare(heading.size() - 2, 2, "\r\n") == 0) {
      ending = "\r\n";
    } else if (!heading.empty() && heading.back() == '\n') {
      ending = "\n";
    } else if (!heading.empty() && heading.back() == '\r') {
      ending = "\r";
    }
    return doc.Edit(owner.heading_range, std::string(static_cast<size_t>(level), '#') + ending);
  }
  return EncodedTitleEdit(doc, owner.title_range, title,
                          owner.setext ? CMARK_TEXT_SETEXT_HEADING : CMARK_TEXT_ATX_HEADING);
}

// --- Mutation helpers (ported from TodoViewWindowController) ---

std::string RuntimeKey(const std::string &id) { return "id:" + id; }

bool AppendTitleLine(std::string &out, const std::string &title, cmark_text_context ctx) {
  auto encoded = EncodeMarkdownText(title, ctx);
  if (!encoded.has_value()) {
    return false;
  }
  out += *encoded;
  out.push_back('\n');
  return true;
}

std::optional<std::string> GroupBlock(const std::string &title, const std::string &id,
                                      bool is_default = false) {
  nlohmann::json props = nlohmann::json::object();
  props["id"] = id;
  if (is_default) {
    props["default"] = true;
  }
  std::string block = "# ";
  if (!AppendTitleLine(block, title, CMARK_TEXT_ATX_HEADING)) {
    return std::nullopt;
  }
  block += TodoDocument::EncodeMetadata("todo-group", props);
  block.push_back('\n');
  return block;
}

std::optional<std::string> ListBlock(const std::string &title, const std::string &id,
                                     bool is_default = false) {
  nlohmann::json props = nlohmann::json::object();
  props["id"] = id;
  if (is_default) {
    props["default"] = true;
  }
  std::string block = "## ";
  if (!AppendTitleLine(block, title, CMARK_TEXT_ATX_HEADING)) {
    return std::nullopt;
  }
  block += TodoDocument::EncodeMetadata("todo-list", props);
  block.push_back('\n');
  return block;
}

void SetOptional(nlohmann::json &props, const char *name, const nlohmann::json &value,
                 bool present) {
  if (present) {
    props[name] = value;
  } else {
    props.erase(name);
  }
}

std::optional<std::string> TaskBlock(const TodoTaskFields &fields, const std::string &id,
                                     const std::string &now_utc) {
  nlohmann::json props = nlohmann::json::object();
  props["id"] = id;
  props["createdAt"] = now_utc;
  SetOptional(props, "completedAt", now_utc, fields.checked);
  SetOptional(props, "important", true, fields.important);
  SetOptional(props, "due", fields.due, !fields.due.empty());
  SetOptional(props, "myDay", fields.my_day, !fields.my_day.empty());
  const auto tags = EditedTags(fields.tags);
  SetOptional(props, "tags", nlohmann::json(tags), !tags.empty());

  std::string block = fields.checked ? "- [x] " : "- [ ] ";
  if (!AppendTitleLine(block, fields.title, CMARK_TEXT_TASK_ITEM)) {
    return std::nullopt;
  }
  block += "  " + TodoDocument::EncodeMetadata("todo-item", props) + "\n";
  if (!fields.note.empty()) {
    block += "\n" + TodoDocument::QuoteMarkdown(fields.note, "  ");
  }
  return block;
}

std::string SeparatedBlock(const std::string &source, int position, std::string block,
                           bool blank_before = true, bool blank_after = true,
                           const std::string &le = "\n") {
  if (block.empty()) return {};
  const std::string ending = le.empty() ? "\n" : le;
  const auto ends_with_eol = [&](int pos) -> bool {
    return pos > 0 && (source[pos - 1] == '\n' || source[pos - 1] == '\r');
  };
  const auto ends_with_blank_line = [&](int pos) -> bool {
    if (pos >= 4 && source.compare(pos - 4, 4, "\r\n\r\n") == 0) return true;
    if (pos >= 2 && source.compare(pos - 2, 2, "\n\n") == 0) return true;
    if (pos >= 2 && source.compare(pos - 2, 2, "\r\r") == 0) return true;
    return false;
  };
  std::string prefix;
  if (position > 0) {
    if (!ends_with_eol(position)) {
      prefix += ending;
    }
    if (blank_before && !ends_with_blank_line(position)) {
      prefix += ending;
    }
  }
  if (block.size() < ending.size() ||
      block.compare(block.size() - ending.size(), ending.size(), ending) != 0) {
    block += ending;
  }
  const std::string double_ending = ending + ending;
  if (blank_after && (block.size() < double_ending.size() ||
                      block.compare(block.size() - double_ending.size(), double_ending.size(),
                                    double_ending) != 0)) {
    block += ending;
  }
  return prefix + block;
}

TodoSourceEdit InsertBlock(const TodoDocument &doc, int position,
                           const std::optional<std::string> &block) {
  if (!block.has_value()) {
    return {};
  }
  const std::string formatted = ReplaceLfWithLineEnding(*block, doc.line_ending);
  return doc.Edit({position, position},
                  SeparatedBlock(doc.source, position, formatted, true, true, doc.line_ending));
}

bool MergeEdits(std::vector<TodoSourceEdit> &edits) {
  std::stable_sort(edits.begin(), edits.end(),
                   [](const TodoSourceEdit &a, const TodoSourceEdit &b) {
                     return a.range.start < b.range.start;
                   });
  std::vector<TodoSourceEdit> merged;
  merged.reserve(edits.size());
  for (const auto &edit : edits) {
    if (!edit.range.IsValid()) {
      return false;
    }
    if (edit.expected == edit.replacement) {
      continue;
    }
    if (!merged.empty() && merged.back().range.start == edit.range.start) {
      auto &prev = merged.back();
      if (prev.range.Length() && edit.range.Length()) {
        return false;
      }
      if (!prev.range.Length() && edit.range.Length()) {
        prev.range = edit.range;
        prev.expected = edit.expected;
        prev.replacement += edit.replacement;
      } else if (prev.range.Length()) {
        prev.replacement.insert(0, edit.replacement);
      } else {
        prev.replacement += edit.replacement;
      }
    } else {
      merged.push_back(edit);
    }
  }
  edits = std::move(merged);
  return true;
}

int MappedPosition(const std::vector<TodoSourceEdit> &edits, int position,
                   bool include_insertion = true) {
  int delta = 0;
  for (const auto &edit : edits) {
    const auto &r = edit.range;
    if (r.start > position || (!include_insertion && r.start == position)) {
      break;
    }
    if (r.end <= position) {
      delta += static_cast<int>(edit.replacement.size()) - r.Length();
    } else if (r.start == position && !edit.replacement.empty()) {
      return position + delta;
    } else {
      return -1;
    }
  }
  return position + delta;
}

struct Relocation {
  TodoSourceRange range;
  int destination = -1;
  std::string payload;
  std::vector<TodoSourceEdit> local_edits;
};

struct Change {
  std::vector<TodoSourceEdit> edits;
  std::unordered_map<std::string, std::string> explicit_keys;
  std::vector<Relocation> relocations;
  std::string created_key;
  std::string select_key;
  std::string expand_group_key;
  bool typing = false;
};

void EnsureHeader(const TodoDocument &doc, Change &change) {
  if (!doc.metadata_range.IsValid()) {
    const std::string le = doc.line_ending.empty() ? "\n" : doc.line_ending;
    const std::string header =
        TodoDocument::EncodeMetadata("todo", nlohmann::json{{"version", 1}}) + le + le;
    change.edits.push_back(doc.Edit({doc.metadata_insertion, doc.metadata_insertion}, header));
  }
}

void AppendMetadata(const TodoDocument &doc, Change &change, const std::string &kind,
                    const nlohmann::json &props, const TodoSourceRange &range, int insertion,
                    const std::string &indent = "") {
  const std::string le = doc.line_ending.empty() ? "\n" : doc.line_ending;
  std::string text = indent + TodoDocument::EncodeMetadata(kind, props);
  if (range.IsValid()) {
    const std::string existing = doc.Text(range);
    text += TrailingLineEnding(existing);
    change.edits.push_back(doc.Edit(range, text));
  } else {
    if (insertion > 0 && doc.source[insertion - 1] != '\n' && doc.source[insertion - 1] != '\r') {
      text.insert(0, le);
    }
    text += le;
    change.edits.push_back(doc.Edit({insertion, insertion}, text));
  }
}

std::string EnsureGroupIdentity(const TodoDocument &doc, Change &change, const TodoGroup &group) {
  if (!group.id.empty()) return group.key;
  auto it = change.explicit_keys.find(group.key);
  if (it != change.explicit_keys.end()) return it->second;
  const std::string id = GenerateUUID();
  if (group.implicit) {
    change.edits.push_back(InsertBlock(doc, group.range.start, GroupBlock(group.title, id, true)));
  } else {
    nlohmann::json props = group.properties;
    props["id"] = id;
    AppendMetadata(doc, change, "todo-group", props, group.metadata_range,
                   group.metadata_insertion);
  }
  const std::string key = RuntimeKey(id);
  change.explicit_keys[group.key] = key;
  return key;
}

std::string EnsureDefaultGroup(const TodoDocument &doc, Change &change, int *out_insertion) {
  if (const auto *group = doc.DefaultGroup()) {
    *out_insertion = group->list_insertion;
    return EnsureGroupIdentity(doc, change, *group);
  }
  *out_insertion = static_cast<int>(doc.source.size());
  const std::string id = GenerateUUID();
  change.edits.push_back(
      InsertBlock(doc, *out_insertion, GroupBlock(TodoGroup::kDefaultTitle, id, true)));
  return RuntimeKey(id);
}

std::string EnsureListIdentity(const TodoDocument &doc, Change &change, const TodoList &list) {
  if (!list.id.empty()) return list.key;
  auto it = change.explicit_keys.find(list.key);
  if (it != change.explicit_keys.end()) return it->second;
  const std::string id = GenerateUUID();
  nlohmann::json props = list.properties;
  props["id"] = id;
  AppendMetadata(doc, change, "todo-list", props, list.metadata_range, list.metadata_insertion);
  const std::string key = RuntimeKey(id);
  change.explicit_keys[list.key] = key;
  return key;
}

void EnsureListOwners(const TodoDocument &doc, Change &change, const TodoList &list) {
  EnsureGroupIdentity(doc, change, *doc.GroupForList(list));
  EnsureListIdentity(doc, change, list);
}

std::string EnsureItemIdentity(const TodoDocument &doc, Change &change, const TodoItem &item) {
  if (!item.id.empty()) return item.key;
  auto it = change.explicit_keys.find(item.key);
  if (it != change.explicit_keys.end()) return it->second;
  const std::string id = GenerateUUID();
  nlohmann::json props = item.properties;
  props["id"] = id;
  AppendMetadata(doc, change, "todo-item", props, item.metadata_range, item.metadata_insertion,
                 item.continuation_indent);
  const std::string key = RuntimeKey(id);
  change.explicit_keys[item.key] = key;
  return key;
}

void InsertTaskBlock(const TodoDocument &doc, Change &change, const TodoList *list,
                     std::optional<std::string> block, const TodoItem *before = nullptr,
                     bool is_relocated = false) {
  int position = 0;
  const std::string le = doc.line_ending.empty() ? "\n" : doc.line_ending;
  if (list) {
    EnsureListOwners(doc, change, *list);
    position = before ? before->range.start : list->task_insertion;
    if (is_relocated) {
      if (block.has_value()) {
        change.edits.push_back(doc.Edit(
            {position, position}, SeparatedBlock(doc.source, position, *block, true, true, le)));
      } else {
        change.edits.push_back({});
      }
      return;
    }
  } else {
    EnsureDefaultGroup(doc, change, &position);
    auto heading = ListBlock("Tasks", GenerateUUID(), true);
    if (!heading.has_value() || !block.has_value()) {
      block = std::nullopt;
    } else if (is_relocated) {
      std::string combined = ReplaceLfWithLineEnding(*heading, le) + le + *block;
      change.edits.push_back(
          doc.Edit({position, position},
                   SeparatedBlock(doc.source, position, std::move(combined), true, true, le)));
      return;
    } else {
      block = *heading + "\n" + *block;
    }
  }
  change.edits.push_back(InsertBlock(doc, position, block));
}

// Builds O(N) complete key remapping with explicit "" deletion tombstones for every key
// in `old_doc` that changed or was deleted.
std::unordered_map<std::string, std::string> BuildKeyMap(
    const TodoDocument &old_doc, const TodoDocument &new_doc,
    const std::vector<TodoSourceEdit> &edits,
    const std::unordered_map<std::string, std::string> &explicit_keys,
    const std::vector<Relocation> &relocations) {
  std::unordered_map<int, std::string> new_group_by_start;
  std::unordered_set<std::string> new_group_keys;
  for (const auto &g : new_doc.groups) {
    new_group_by_start[g.range.start] = g.key;
    new_group_keys.insert(g.key);
  }
  std::unordered_map<int, std::string> new_list_by_start;
  std::unordered_set<std::string> new_list_keys;
  for (const auto &l : new_doc.lists) {
    new_list_by_start[l.range.start] = l.key;
    new_list_keys.insert(l.key);
  }
  std::unordered_map<int, std::string> new_item_by_start;
  std::unordered_set<std::string> new_item_keys;
  for (const auto &l : new_doc.lists) {
    for (const auto &it : l.items) {
      new_item_by_start[it.range.start] = it.key;
      new_item_keys.insert(it.key);
    }
  }

  // Prefix sums of edit deltas for O(log E) position mapping.
  std::vector<int> prefix_deltas(edits.size() + 1, 0);
  for (size_t i = 0; i < edits.size(); ++i) {
    prefix_deltas[i + 1] =
        prefix_deltas[i] + static_cast<int>(edits[i].replacement.size()) - edits[i].range.Length();
  }

  auto map_sorted = [&](int position, bool include_insertion) -> int {
    auto it =
        std::lower_bound(edits.begin(), edits.end(), position,
                         [](const TodoSourceEdit &e, int pos) { return e.range.start < pos; });
    size_t idx = static_cast<size_t>(it - edits.begin());
    // Check the immediately preceding edit (range.start < position) for overlap.
    if (idx > 0) {
      const auto &prev = edits[idx - 1];
      if (prev.range.end > position) {
        return -1;
      }
    }
    int delta = prefix_deltas[idx];
    if (include_insertion) {
      while (idx < edits.size() && edits[idx].range.start == position) {
        const auto &e = edits[idx];
        if (e.range.end <= position) {
          delta += static_cast<int>(e.replacement.size()) - e.range.Length();
          ++idx;
        } else if (!e.replacement.empty()) {
          return position + delta;
        } else {
          return -1;
        }
      }
    }
    return position + delta;
  };

  // Precompute relocation destination base offsets once before the owner loop.
  std::vector<int> reloc_dest_base(relocations.size(), -1);
  for (size_t r = 0; r < relocations.size(); ++r) {
    const auto &reloc = relocations[r];
    auto it =
        std::lower_bound(edits.begin(), edits.end(), reloc.destination,
                         [](const TodoSourceEdit &e, int pos) { return e.range.start < pos; });
    for (; it != edits.end() && it->range.start == reloc.destination; ++it) {
      const size_t payload = it->replacement.find(reloc.payload);
      if (payload != std::string::npos) {
        reloc_dest_base[r] = map_sorted(reloc.destination, false) + static_cast<int>(payload);
        break;
      }
    }
  }

  auto map_pos = [&](int original) -> int {
    for (size_t r = 0; r < relocations.size(); ++r) {
      const auto &reloc = relocations[r];
      if (original >= reloc.range.start && original < reloc.range.end) {
        if (reloc_dest_base[r] < 0) return -1;
        const int local = MappedPosition(reloc.local_edits, original - reloc.range.start);
        return (local >= 0) ? (reloc_dest_base[r] + local) : -1;
      }
    }
    return map_sorted(original, true);
  };
  std::unordered_map<std::string, std::string> result;
  auto remap_one = [&](const std::string &old_key, int old_start,
                       const std::unordered_map<int, std::string> &by_start,
                       const std::unordered_set<std::string> &new_keys) {
    auto exp = explicit_keys.find(old_key);
    if (exp != explicit_keys.end()) {
      result[old_key] = exp->second;
      return;
    }
    if (old_key.rfind("source:", 0) == 0) {
      const int mapped = map_pos(old_start);
      auto found = by_start.find(mapped);
      result[old_key] = (found != by_start.end()) ? found->second : std::string();
      return;
    }
    if (old_key == "default:") {
      result[old_key] = new_keys.count("default:") ? "default:" : std::string();
      return;
    }
    // Persisted id: key.
    if (!new_keys.count(old_key)) {
      result[old_key] = std::string();
    }
  };

  for (const auto &g : old_doc.groups) {
    remap_one(g.key, g.range.start, new_group_by_start, new_group_keys);
  }
  for (const auto &l : old_doc.lists) {
    remap_one(l.key, l.range.start, new_list_by_start, new_list_keys);
    for (const auto &it : l.items) {
      remap_one(it.key, it.range.start, new_item_by_start, new_item_keys);
    }
  }
  return result;
}

TodoOperationResult MakeError(const char *code, const char *message) {
  TodoOperationResult r;
  r.ok = false;
  r.error_code = code;
  r.error_message = message;
  return r;
}

TodoOperationResult CommitChange(const TodoDocument &snapshot, Change &change) {
  if (!MergeEdits(change.edits)) {
    return MakeError("conflicting_edits", "Conflicting source edits were rejected.");
  }
  if (change.edits.empty()) {
    TodoOperationResult r;
    r.ok = true;
    r.changed = false;
    r.content = snapshot.source;
    r.document_json = snapshot.ToJson();
    return r;
  }
  std::string tentative;
  std::string err_code;
  std::string err_msg;
  if (!TodoDocument::ApplyEdits(snapshot.source, change.edits, tentative, &err_code, &err_msg)) {
    TodoOperationResult r;
    r.ok = false;
    r.error_code = err_code;
    r.error_message = err_msg;
    return r;
  }
  TodoDocument parsed = TodoDocument::Parse(tentative);
  if (!parsed.IsValid()) {
    TodoOperationResult r;
    r.ok = false;
    r.error_code = "invalid_result_document";
    r.diagnostic_line = parsed.diagnostics.front().line;
    r.diagnostic_code = parsed.diagnostics.front().code;
    r.diagnostic_message = parsed.diagnostics.front().message;
    r.error_message = "Line " + std::to_string(r.diagnostic_line) + ": " + r.diagnostic_message;
    return r;
  }
  TodoOperationResult r;
  r.ok = true;
  r.changed = true;
  r.content = std::move(tentative);
  r.created_key = change.created_key;
  r.select_key = change.select_key;
  r.expand_group_key = change.expand_group_key;
  r.typing = change.typing;
  r.key_map = BuildKeyMap(snapshot, parsed, change.edits, change.explicit_keys, change.relocations);
  r.document_json = parsed.ToJson();
  return r;
}

bool ParseTaskFieldsJson(const nlohmann::json &j, TodoTaskFields &out, std::string &err_msg) {
  if (!j.is_object()) {
    err_msg = "Task fields must be a JSON object.";
    return false;
  }
  if (j.contains("title")) {
    if (!j["title"].is_string()) {
      err_msg = "Task title must be a string.";
      return false;
    }
    out.title = j["title"].get<std::string>();
    if (ContainsNul(out.title)) {
      err_msg = "Task title must not contain NUL bytes.";
      return false;
    }
  }
  if (j.contains("checked")) {
    if (!j["checked"].is_boolean()) {
      err_msg = "Task checked must be a boolean.";
      return false;
    }
    out.checked = j["checked"].get<bool>();
  }
  if (j.contains("important")) {
    if (!j["important"].is_boolean()) {
      err_msg = "Task important must be a boolean.";
      return false;
    }
    out.important = j["important"].get<bool>();
  }
  if (j.contains("due")) {
    if (!j["due"].is_string()) {
      err_msg = "Task due must be a string.";
      return false;
    }
    out.due = j["due"].get<std::string>();
    if (ContainsNul(out.due) || (!out.due.empty() && !IsValidIsoDate(out.due))) {
      err_msg = "Task due must be empty or YYYY-MM-DD.";
      return false;
    }
  }
  if (j.contains("myDay")) {
    if (!j["myDay"].is_string()) {
      err_msg = "Task myDay must be a string.";
      return false;
    }
    out.my_day = j["myDay"].get<std::string>();
    if (ContainsNul(out.my_day) || (!out.my_day.empty() && !IsValidIsoDate(out.my_day))) {
      err_msg = "Task myDay must be empty or YYYY-MM-DD.";
      return false;
    }
  }
  if (j.contains("tags")) {
    if (!j["tags"].is_array()) {
      err_msg = "Task tags must be an array of strings.";
      return false;
    }
    out.tags.clear();
    for (const auto &t : j["tags"]) {
      if (!t.is_string()) {
        err_msg = "Task tags must contain only strings.";
        return false;
      }
      std::string tag = t.get<std::string>();
      if (ContainsNul(tag)) {
        err_msg = "Task tags must not contain NUL bytes.";
        return false;
      }
      out.tags.push_back(std::move(tag));
    }
  }
  if (j.contains("note")) {
    if (!j["note"].is_string()) {
      err_msg = "Task note must be a string.";
      return false;
    }
    out.note = j["note"].get<std::string>();
    if (ContainsNul(out.note)) {
      err_msg = "Task note must not contain NUL bytes.";
      return false;
    }
  }
  return true;
}

bool GetOptionalString(const nlohmann::json &j, const char *key, std::string &out) {
  if (!j.contains(key) || j[key].is_null()) {
    out.clear();
    return true;
  }
  if (!j[key].is_string()) return false;
  out = j[key].get<std::string>();
  if (ContainsNul(out)) return false;
  return true;
}

bool GetRequiredString(const nlohmann::json &j, const char *key, std::string &out) {
  if (!j.contains(key) || !j[key].is_string()) return false;
  out = j[key].get<std::string>();
  if (ContainsNul(out)) return false;
  return true;
}

bool GetRequiredInt(const nlohmann::json &j, const char *key, int &out) {
  if (!j.contains(key) || !j[key].is_number_integer()) return false;
  if (j[key].is_number_unsigned()) {
    const uint64_t u = j[key].get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) return false;
    out = static_cast<int>(u);
    return true;
  }
  const int64_t v = j[key].get<int64_t>();
  if (v < static_cast<int64_t>(std::numeric_limits<int>::min()) ||
      v > static_cast<int64_t>(std::numeric_limits<int>::max())) {
    return false;
  }
  out = static_cast<int>(v);
  return true;
}
bool GetRequiredBool(const nlohmann::json &j, const char *key, bool &out) {
  if (!j.contains(key) || !j[key].is_boolean()) return false;
  out = j[key].get<bool>();
  return true;
}

}  // namespace

// --- Public TodoDocument methods ---

TodoDocument TodoDocument::Parse(const std::string &source) { return TodoParser(source).Parse(); }

std::string TodoDocument::EncodeMetadata(const std::string &kind,
                                         const nlohmann::json &properties) {
  const std::string json = properties.dump();
  std::string escaped;
  escaped.reserve(json.size());
  bool in_string = false;
  bool backslash = false;
  for (const char ch : json) {
    if (in_string && !backslash && (ch == '<' || ch == '>' || ch == '-')) {
      escaped += (ch == '<') ? "\\u003c" : (ch == '>' ? "\\u003e" : "\\u002d");
    } else {
      escaped.push_back(ch);
    }
    if (in_string && !backslash && ch == '\\') {
      backslash = true;
    } else {
      if (!backslash && ch == '"') {
        in_string = !in_string;
      }
      backslash = false;
    }
  }
  return "<!-- " + kind + ": " + escaped + " -->";
}

std::string TodoDocument::QuoteMarkdown(const std::string &markdown, const std::string &indent,
                                        const std::string &line_ending) {
  if (markdown.empty()) return {};
  const std::string normalized = NormalizeLineEndingsLf(markdown);
  std::string result;
  size_t pos = 0;
  while (true) {
    const size_t nl = normalized.find('\n', pos);
    const std::string line =
        (nl == std::string::npos) ? normalized.substr(pos) : normalized.substr(pos, nl - pos);
    result += indent;
    result.push_back('>');
    if (!line.empty()) {
      result.push_back(' ');
      result += line;
    }
    result += line_ending;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return result;
}

bool TodoDocument::ApplyEdits(const std::string &source, const std::vector<TodoSourceEdit> &edits,
                              std::string &out_result, std::string *out_error_code,
                              std::string *out_error) {
  auto reject = [&](const char *code, const char *msg) {
    if (out_error_code) *out_error_code = code;
    if (out_error) *out_error = msg;
    return false;
  };
  std::vector<const TodoSourceEdit *> ordered;
  ordered.reserve(edits.size());
  for (const auto &edit : edits) {
    const auto &r = edit.range;
    if (!r.IsValid() || !IsUtf8Boundary(source, r.start) || !IsUtf8Boundary(source, r.end) ||
        source.compare(static_cast<size_t>(r.start), static_cast<size_t>(r.Length()),
                       edit.expected) != 0) {
      return reject("edit_mismatch", "The source snapshot no longer matches the requested edit.");
    }
    ordered.push_back(&edit);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const auto *a, const auto *b) { return a->range.start < b->range.start; });
  for (size_t i = 1; i < ordered.size(); ++i) {
    const auto &prev = ordered[i - 1]->range;
    const auto &curr = ordered[i]->range;
    if (prev.end > curr.start || prev.start == curr.start) {
      return reject("overlapping_edits", "Overlapping source edits are not permitted.");
    }
  }
  size_t final_size = source.size();
  for (const auto *edit : ordered) {
    final_size = final_size - static_cast<size_t>(edit->range.Length()) + edit->replacement.size();
  }
  std::string result;
  result.reserve(final_size);
  size_t cursor = 0;
  for (const auto *edit : ordered) {
    const size_t start = static_cast<size_t>(edit->range.start);
    const size_t end = static_cast<size_t>(edit->range.end);
    result.append(source, cursor, start - cursor);
    result.append(edit->replacement);
    cursor = end;
  }
  result.append(source, cursor, source.size() - cursor);
  out_result = std::move(result);
  if (out_error_code) out_error_code->clear();
  if (out_error) out_error->clear();
  return true;
}

int TodoDocument::GetCompletedTaskCount() const {
  int count = 0;
  for (const auto &list : lists) {
    for (const auto &item : list.items) {
      if (item.fields.checked) ++count;
    }
  }
  return count;
}

const TodoGroup *TodoDocument::FindGroup(const std::string &key) const {
  for (const auto &g : groups) {
    if (g.key == key) return &g;
  }
  return nullptr;
}

const TodoGroup *TodoDocument::DefaultGroup() const {
  for (const auto &g : groups) {
    if (g.is_default) return &g;
  }
  return nullptr;
}

const TodoGroup *TodoDocument::GroupForList(const TodoList &list) const {
  return (list.group_index >= 0 && list.group_index < static_cast<int>(groups.size()))
             ? &groups[list.group_index]
             : nullptr;
}

const TodoList *TodoDocument::FindList(const std::string &key) const {
  for (const auto &l : lists) {
    if (l.key == key) return &l;
  }
  return nullptr;
}

const TodoList *TodoDocument::DefaultTaskList() const {
  for (const auto &l : lists) {
    if (l.properties.contains("default") && l.properties["default"].is_boolean() &&
        l.properties["default"].get<bool>()) {
      return &l;
    }
  }
  return nullptr;
}

const TodoItem *TodoDocument::FindItem(const std::string &key, const TodoList **out_list) const {
  if (out_list) *out_list = nullptr;
  for (const auto &l : lists) {
    for (const auto &it : l.items) {
      if (it.key == key) {
        if (out_list) *out_list = &l;
        return &it;
      }
    }
  }
  return nullptr;
}

const TodoItem *TodoDocument::FindItemByAnchor(const std::string &anchor,
                                               const TodoList **out_list) const {
  if (out_list) *out_list = nullptr;
  if (anchor.empty()) return nullptr;
  static constexpr std::string_view kSourcePrefix = "source:";
  if (anchor.rfind(kSourcePrefix, 0) == 0) {
    const size_t second = anchor.find(':', kSourcePrefix.size());
    if (second != std::string::npos && second > kSourcePrefix.size()) {
      const std::string key = anchor.substr(0, second);
      const TodoList *list = nullptr;
      const TodoItem *item = FindItem(key, &list);
      if (!item || !item->id.empty() || item->anchor != anchor) {
        return nullptr;
      }
      if (out_list) *out_list = list;
      return item;
    }
  }
  return FindItem(anchor, out_list);
}

std::string TodoDocument::Text(const TodoSourceRange &range) const {
  return (range.IsValid() && static_cast<size_t>(range.end) <= source.size())
             ? source.substr(static_cast<size_t>(range.start), static_cast<size_t>(range.Length()))
             : std::string();
}

int TodoDocument::LineAt(int byte_pos) const {
  int line = 1;
  const size_t limit = std::min<size_t>(static_cast<size_t>(std::max(0, byte_pos)), source.size());
  for (size_t i = 0; i < limit; ++i) {
    if (source[i] == '\r') {
      ++line;
      if (i + 1 < limit && source[i + 1] == '\n') ++i;
    } else if (source[i] == '\n') {
      ++line;
    }
  }
  return line;
}

TodoSourceEdit TodoDocument::Edit(const TodoSourceRange &range,
                                  const std::string &replacement) const {
  return {range, Text(range), replacement};
}

TodoSourceEdit TodoDocument::TitleEdit(const TodoGroup &group, const std::string &title) const {
  return HeadingTitleEdit(*this, group, title, 1);
}

TodoSourceEdit TodoDocument::TitleEdit(const TodoList &list, const std::string &title) const {
  return HeadingTitleEdit(*this, list, title, 2);
}

TodoSourceEdit TodoDocument::TitleEdit(const TodoItem &item, const std::string &title) const {
  return EncodedTitleEdit(*this, item.title_range, title, CMARK_TEXT_TASK_ITEM);
}

TodoSourceEdit TodoDocument::TitleEdit(const TodoStep &step, const std::string &title) const {
  return EncodedTitleEdit(*this, step.title_range, title, CMARK_TEXT_TASK_ITEM);
}

nlohmann::json TodoDocument::ToJson() const {
  nlohmann::json out = nlohmann::json::object();
  out["lineEnding"] = line_ending;
  out["properties"] = properties;

  nlohmann::json diags = nlohmann::json::array();
  for (const auto &d : diagnostics) {
    diags.push_back({{"line", d.line}, {"code", d.code}, {"message", d.message}});
  }
  out["diagnostics"] = std::move(diags);

  nlohmann::json grp_arr = nlohmann::json::array();
  for (const auto &g : groups) {
    grp_arr.push_back({{"key", g.key},
                       {"id", g.id},
                       {"title", g.title},
                       {"properties", g.properties},
                       {"firstList", g.first_list},
                       {"listCount", g.list_count},
                       {"setext", g.setext},
                       {"implicit", g.implicit},
                       {"isDefault", g.is_default},
                       {"line", g.line},
                       {"endLine", g.end_line}});
  }
  out["groups"] = std::move(grp_arr);

  nlohmann::json list_arr = nlohmann::json::array();
  for (const auto &l : lists) {
    nlohmann::json item_arr = nlohmann::json::array();
    for (const auto &it : l.items) {
      nlohmann::json step_arr = nlohmann::json::array();
      for (const auto &s : it.steps) {
        step_arr.push_back({{"title", s.title}, {"checked", s.checked}});
      }
      item_arr.push_back({{"key", it.key},
                          {"id", it.id},
                          {"anchor", it.anchor},
                          {"listKey", it.list_key},
                          {"title", it.fields.title},
                          {"checked", it.fields.checked},
                          {"important", it.fields.important},
                          {"due", it.fields.due},
                          {"myDay", it.fields.my_day},
                          {"tags", it.fields.tags},
                          {"note", it.fields.note},
                          {"createdAt", it.created_at},
                          {"completedAt", it.completed_at},
                          {"properties", it.properties},
                          {"line", it.line},
                          {"endLine", it.end_line},
                          {"steps", std::move(step_arr)}});
    }
    list_arr.push_back({{"key", l.key},
                        {"id", l.id},
                        {"title", l.title},
                        {"description", l.description},
                        {"properties", l.properties},
                        {"groupIndex", l.group_index},
                        {"setext", l.setext},
                        {"line", l.line},
                        {"endLine", l.end_line},
                        {"items", std::move(item_arr)}});
  }
  out["lists"] = std::move(list_arr);
  return out;
}

nlohmann::json TodoOperationResult::ToJson() const {
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = ok;
  if (ok) {
    j["changed"] = changed;
    j["content"] = content;
    j["createdKey"] = created_key;
    j["selectKey"] = select_key;
    j["expandGroupKey"] = expand_group_key;
    j["typing"] = typing;
    j["keyMap"] = key_map;
    j["document"] = document_json;
  } else {
    j["errorCode"] = error_code;
    j["error"] = error_message;
    if (diagnostic_line > 0) {
      j["diagnosticLine"] = diagnostic_line;
      j["diagnosticCode"] = diagnostic_code;
      j["diagnosticMessage"] = diagnostic_message;
    }
  }
  return j;
}

nlohmann::json TodoArchiveResult::ToJson() const {
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = ok;
  if (ok) {
    j["hasCompleted"] = has_completed;
    j["archiveContent"] = archive_content;
    j["remainingContent"] = remaining_content;
    j["keyMap"] = key_map;
    j["document"] = document_json;
  } else {
    j["errorCode"] = error_code;
    j["error"] = error_message;
  }
  return j;
}

TodoArchiveResult TodoDocument::BuildCompletedTaskArchive(const std::string &source) {
  TodoArchiveResult res;
  const TodoDocument doc = Parse(source);
  if (!doc.IsValid()) {
    res.ok = false;
    res.error_code = "invalid_document";
    res.error_message = "Cannot archive completed tasks from an invalid TODO document.";
    return res;
  }
  if (doc.groups.empty()) {
    res.ok = true;
    res.has_completed = false;
    res.remaining_content = source;
    res.document_json = doc.ToJson();
    return res;
  }

  std::string archive = doc.source.substr(0, static_cast<size_t>(doc.groups.front().range.start));
  std::vector<TodoSourceEdit> removals;
  for (const auto &group : doc.groups) {
    bool copied_group = false;
    for (int idx = group.first_list; idx < group.first_list + group.list_count; ++idx) {
      const auto &list = doc.lists[idx];
      const bool any_completed = std::any_of(list.items.begin(), list.items.end(),
                                             [](const TodoItem &it) { return it.fields.checked; });
      if (!any_completed) continue;
      if (!copied_group) {
        const int first_list_start = doc.lists[group.first_list].range.start;
        archive.append(doc.source, static_cast<size_t>(group.range.start),
                       static_cast<size_t>(first_list_start - group.range.start));
        copied_group = true;
      }
      int pos = list.range.start;
      for (const auto &item : list.items) {
        archive.append(doc.source, static_cast<size_t>(pos),
                       static_cast<size_t>(item.range.start - pos));
        if (item.fields.checked) {
          archive.append(doc.source, static_cast<size_t>(item.range.start),
                         static_cast<size_t>(item.range.Length()));
          removals.push_back(doc.Edit(item.range, ""));
        }
        pos = item.range.end;
      }
      archive.append(doc.source, static_cast<size_t>(pos),
                     static_cast<size_t>(list.range.end - pos));
    }
  }
  if (removals.empty()) {
    res.ok = true;
    res.has_completed = false;
    res.remaining_content = source;
    res.document_json = doc.ToJson();
    return res;
  }
  if (!Parse(archive).IsValid()) {
    res.ok = false;
    res.error_code = "invalid_archive";
    res.error_message = "Archive content failed TODO validation.";
    return res;
  }
  std::string remaining;
  std::string err_code;
  std::string err_msg;
  if (!ApplyEdits(doc.source, removals, remaining, &err_code, &err_msg)) {
    res.ok = false;
    res.error_code = err_code;
    res.error_message = err_msg;
    return res;
  }
  TodoDocument remaining_doc = Parse(remaining);
  if (!remaining_doc.IsValid()) {
    res.ok = false;
    res.error_code = "invalid_result_document";
    res.error_message = "Remaining document after archive failed TODO validation.";
    return res;
  }
  res.ok = true;
  res.has_completed = true;
  res.archive_content = std::move(archive);
  res.remaining_content = std::move(remaining);
  res.key_map = BuildKeyMap(doc, remaining_doc, removals, {}, {});
  res.document_json = remaining_doc.ToJson();
  return res;
}

TodoOperationResult TodoDocument::ApplyOperation(const std::string &source,
                                                 const nlohmann::json &op) {
  if (!op.is_object() || !op.contains("op") || !op["op"].is_string()) {
    return MakeError("invalid_operation", "Operation must be a JSON object with a string 'op'.");
  }
  const TodoDocument snapshot = Parse(source);
  if (!snapshot.IsValid()) {
    TodoOperationResult r;
    r.ok = false;
    r.error_code = "invalid_source_document";
    r.diagnostic_line = snapshot.diagnostics.front().line;
    r.diagnostic_code = snapshot.diagnostics.front().code;
    r.diagnostic_message = snapshot.diagnostics.front().message;
    r.error_message = "Line " + std::to_string(r.diagnostic_line) + ": " + r.diagnostic_message;
    return r;
  }

  std::string now_utc;
  if (!GetOptionalString(op, "nowUtc", now_utc)) {
    return MakeError("invalid_operation", "'nowUtc' must be a string.");
  }
  if (now_utc.empty()) {
    now_utc = FormatCurrentTimestampUtcMs();
  } else if (!IsValidIsoTimestamp(now_utc)) {
    return MakeError("invalid_operation", "'nowUtc' must be a valid ISO 8601 timestamp.");
  }

  const std::string kind = op["op"].get<std::string>();

  // --- Groups (4) ---
  if (kind == "add_group") {
    std::string title;
    if (!GetRequiredString(op, "title", title)) {
      return MakeError("invalid_operation", "'title' is required.");
    }
    if (TrimUtf8(title).empty() || !IsSingleLine(title)) {
      return MakeError("invalid_group_title", "A new group needs a nonempty, single-line title.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    const std::string id = GenerateUUID();
    const int pos = static_cast<int>(snapshot.source.size());
    change.edits.push_back(InsertBlock(snapshot, pos, GroupBlock(title, id)));
    change.created_key = RuntimeKey(id);
    return CommitChange(snapshot, change);
  }

  if (kind == "rename_group") {
    std::string group_key, title;
    if (!GetRequiredString(op, "groupKey", group_key) || !GetRequiredString(op, "title", title)) {
      return MakeError("invalid_operation", "'groupKey' and 'title' are required.");
    }
    const auto *group = snapshot.FindGroup(group_key);
    if (!group || !IsSingleLine(title)) {
      return MakeError("invalid_group_rename",
                       "The group is missing or its title contains a line break.");
    }
    if (group->title == title) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    if (group->implicit) {
      const std::string id = GenerateUUID();
      change.edits.push_back(
          InsertBlock(snapshot, group->range.start, GroupBlock(title, id, true)));
      change.explicit_keys[group->key] = RuntimeKey(id);
    } else {
      change.edits.push_back(snapshot.TitleEdit(*group, title));
      EnsureGroupIdentity(snapshot, change, *group);
    }
    change.typing = true;
    return CommitChange(snapshot, change);
  }

  if (kind == "ungroup_lists") {
    std::string group_key;
    if (!GetRequiredString(op, "groupKey", group_key)) {
      return MakeError("invalid_operation", "'groupKey' is required.");
    }
    const auto *group = snapshot.FindGroup(group_key);
    if (!group || group->is_default) {
      return MakeError("invalid_ungroup", "Choose an existing custom group to ungroup.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    change.explicit_keys[group->key] = "";
    const auto *fallback = snapshot.DefaultGroup();
    if (!fallback) {
      if (!group->list_count && group->comment_ranges.empty()) {
        change.edits.push_back(snapshot.Edit(group->range, ""));
      } else {
        auto block = GroupBlock(TodoGroup::kDefaultTitle, GenerateUUID(), true);
        if (!block.has_value()) {
          return MakeError("invalid_group_title",
                           "A new group needs a nonempty, single-line title.");
        }
        change.edits.push_back(snapshot.Edit(
            group->heading_range, ReplaceLfWithLineEnding(*block, snapshot.line_ending)));
        if (group->metadata_range.IsValid()) {
          change.edits.push_back(snapshot.Edit(group->metadata_range, ""));
        }
      }
      return CommitChange(snapshot, change);
    }
    EnsureGroupIdentity(snapshot, change, *fallback);
    const int body_start =
        group->list_count ? snapshot.lists[group->first_list].range.start : group->range.end;
    if (!group->comment_ranges.empty()) {
      const TodoSourceRange preamble_range{group->heading_range.end, body_start};
      std::string preamble = snapshot.Text(preamble_range);
      if (group->metadata_range.IsValid()) {
        preamble.erase(static_cast<size_t>(group->metadata_range.start - preamble_range.start),
                       static_cast<size_t>(group->metadata_range.Length()));
      }
      const int pos = fallback->implicit
                          ? fallback->range.start
                          : (fallback->metadata_range.IsValid() ? fallback->metadata_range.end
                                                                : fallback->heading_range.end);
      change.edits.push_back(snapshot.Edit(
          {pos, pos},
          SeparatedBlock(snapshot.source, pos, preamble, false, false, snapshot.line_ending)));
    }
    if (group->list_count) {
      const TodoSourceRange body_range{body_start, group->range.end};
      const std::string body = snapshot.Text(body_range);
      const int dest = fallback->list_insertion;
      change.relocations.push_back({body_range, dest, body, {}});
      change.edits.push_back(snapshot.Edit(
          {dest, dest},
          SeparatedBlock(snapshot.source, dest, body, true, true, snapshot.line_ending)));
    }
    change.edits.push_back(snapshot.Edit(group->range, ""));
    return CommitChange(snapshot, change);
  }

  if (kind == "move_group") {
    std::string group_key, before_key;
    if (!GetRequiredString(op, "groupKey", group_key) ||
        !GetOptionalString(op, "beforeGroupKey", before_key)) {
      return MakeError("invalid_operation", "'groupKey' is required.");
    }
    const auto *group = snapshot.FindGroup(group_key);
    const auto *before = before_key.empty() ? nullptr : snapshot.FindGroup(before_key);
    if (!group || (!before_key.empty() && !before)) {
      return MakeError("missing_move_group", "The source or destination group no longer exists.");
    }
    const int dest = before ? before->range.start : static_cast<int>(snapshot.source.size());
    if (before == group || dest == group->range.end) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    Change owned;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, owned, *group);
    change.explicit_keys = owned.explicit_keys;
    for (auto &edit : owned.edits) {
      edit.range.start -= group->range.start;
      edit.range.end -= group->range.start;
    }
    MergeEdits(owned.edits);
    std::string block, err_code, err_msg;
    if (!ApplyEdits(snapshot.Text(group->range), owned.edits, block, &err_code, &err_msg)) {
      return MakeError(err_code.c_str(), err_msg.c_str());
    }
    change.relocations.push_back({group->range, dest, block, owned.edits});
    change.edits.push_back(snapshot.Edit(group->range, ""));
    std::string inserted =
        SeparatedBlock(snapshot.source, dest, block, true, true, snapshot.line_ending);
    if (before && before->implicit) {
      const std::string default_id = GenerateUUID();
      auto default_block = GroupBlock(TodoGroup::kDefaultTitle, default_id, true);
      if (!default_block.has_value()) {
        return MakeError("invalid_group_title", "A new group needs a nonempty, single-line title.");
      }
      const std::string le = snapshot.line_ending.empty() ? "\n" : snapshot.line_ending;
      inserted += ReplaceLfWithLineEnding(*default_block, le) + le;
      change.explicit_keys[before->key] = RuntimeKey(default_id);
    }
    change.edits.push_back(snapshot.Edit({dest, dest}, inserted));
    return CommitChange(snapshot, change);
  }

  // --- Lists (7) ---
  if (kind == "add_list") {
    std::string title, group_key;
    if (!GetRequiredString(op, "title", title) || !GetOptionalString(op, "groupKey", group_key)) {
      return MakeError("invalid_operation", "'title' is required.");
    }
    if (TrimUtf8(title).empty() || !IsSingleLine(title)) {
      return MakeError("invalid_list_title", "A new list needs a nonempty, single-line title.");
    }
    const auto *group = group_key.empty() ? nullptr : snapshot.FindGroup(group_key);
    if (!group_key.empty() && !group) {
      return MakeError("missing_destination_group", "Choose an existing destination group.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    int pos = 0;
    if (group) {
      EnsureGroupIdentity(snapshot, change, *group);
      pos = group->list_insertion;
    } else {
      EnsureDefaultGroup(snapshot, change, &pos);
    }
    const std::string id = GenerateUUID();
    change.edits.push_back(InsertBlock(snapshot, pos, ListBlock(title, id)));
    change.created_key = RuntimeKey(id);
    return CommitChange(snapshot, change);
  }

  if (kind == "rename_list") {
    std::string list_key, title;
    if (!GetRequiredString(op, "listKey", list_key) || !GetRequiredString(op, "title", title)) {
      return MakeError("invalid_operation", "'listKey' and 'title' are required.");
    }
    const auto *list = snapshot.FindList(list_key);
    if (!list || !IsSingleLine(title)) {
      return MakeError("invalid_list_rename",
                       "The list is missing or its title contains a line break.");
    }
    if (list->title == title) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, change, *snapshot.GroupForList(*list));
    change.edits.push_back(snapshot.TitleEdit(*list, title));
    EnsureListIdentity(snapshot, change, *list);
    change.typing = true;
    return CommitChange(snapshot, change);
  }

  if (kind == "set_list_description") {
    std::string list_key, markdown;
    if (!GetRequiredString(op, "listKey", list_key) ||
        !GetRequiredString(op, "markdown", markdown)) {
      return MakeError("invalid_operation", "'listKey' and 'markdown' are required.");
    }
    const auto *list = snapshot.FindList(list_key);
    if (!list) {
      return MakeError("missing_list", "The list no longer exists.");
    }
    const std::string normalized = NormalizeLineEndingsLf(markdown);
    if (list->description == normalized) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    const std::string le = snapshot.line_ending.empty() ? "\n" : snapshot.line_ending;
    std::string quote = QuoteMarkdown(normalized, "", le);
    if (list->description_range.IsValid()) {
      const std::string existing = snapshot.Text(list->description_range);
      const std::string existing_eol = TrailingLineEnding(existing);
      if (!quote.empty() && quote.size() >= le.size() &&
          quote.compare(quote.size() - le.size(), le.size(), le) == 0) {
        quote.erase(quote.size() - le.size());
        quote += existing_eol;
      }
      change.edits.push_back(snapshot.Edit(list->description_range, quote));
    } else {
      change.edits.push_back(snapshot.Edit(
          {list->description_insertion, list->description_insertion},
          SeparatedBlock(snapshot.source, list->description_insertion, quote, true, true, le)));
    }
    change.typing = true;
    return CommitChange(snapshot, change);
  }

  if (kind == "set_list_icon") {
    std::string list_key, icon;
    if (!GetRequiredString(op, "listKey", list_key) || !GetRequiredString(op, "icon", icon)) {
      return MakeError("invalid_operation", "'listKey' and 'icon' are required.");
    }
    const auto *list = snapshot.FindList(list_key);
    if (!list || !IsSingleLine(icon)) {
      return MakeError("invalid_list_icon",
                       "The list is missing or its icon contains a line break.");
    }
    const std::string existing_icon =
        (list->properties.contains("icon") && list->properties["icon"].is_string())
            ? list->properties["icon"].get<std::string>()
            : std::string();
    if (existing_icon == icon) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, change, *snapshot.GroupForList(*list));
    nlohmann::json props = list->properties;
    if (list->id.empty()) {
      const std::string id = GenerateUUID();
      props["id"] = id;
      change.explicit_keys[list->key] = RuntimeKey(id);
    }
    SetOptional(props, "icon", icon, !icon.empty());
    AppendMetadata(snapshot, change, "todo-list", props, list->metadata_range,
                   list->metadata_insertion);
    return CommitChange(snapshot, change);
  }

  if (kind == "remove_list") {
    std::string list_key;
    if (!GetRequiredString(op, "listKey", list_key)) {
      return MakeError("invalid_operation", "'listKey' is required.");
    }
    const auto *list = snapshot.FindList(list_key);
    if (!list) {
      return MakeError("missing_list", "The list no longer exists.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, change, *snapshot.GroupForList(*list));
    change.edits.push_back(snapshot.Edit(list->range, ""));
    return CommitChange(snapshot, change);
  }

  if (kind == "duplicate_list") {
    std::string list_key, copy_title;
    if (!GetRequiredString(op, "listKey", list_key) ||
        !GetOptionalString(op, "copyTitle", copy_title)) {
      return MakeError("invalid_operation", "'listKey' is required.");
    }
    const auto *list = snapshot.FindList(list_key);
    if (!list) {
      return MakeError("missing_list", "The list no longer exists.");
    }
    if (copy_title.empty()) {
      const std::string base = TrimUtf8(list->title).empty() ? "Untitled list" : list->title;
      copy_title = base + " (copy)";
    }
    Change change;
    Change copied;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, change, *snapshot.GroupForList(*list));
    copied.edits.push_back(snapshot.TitleEdit(*list, copy_title));
    const std::string id = GenerateUUID();
    nlohmann::json props = list->properties;
    props["id"] = id;
    props.erase("default");
    AppendMetadata(snapshot, copied, "todo-list", props, list->metadata_range,
                   list->metadata_insertion);
    for (const auto &item : list->items) {
      nlohmann::json iprops = item.properties;
      iprops["id"] = GenerateUUID();
      iprops["createdAt"] = now_utc;
      AppendMetadata(snapshot, copied, "todo-item", iprops, item.metadata_range,
                     item.metadata_insertion, item.continuation_indent);
    }
    for (auto &edit : copied.edits) {
      edit.range.start -= list->range.start;
      edit.range.end -= list->range.start;
    }
    if (!MergeEdits(copied.edits)) {
      return MakeError("conflicting_edits", "Conflicting source edits were rejected.");
    }
    std::string block, err_code, err_msg;
    if (!ApplyEdits(snapshot.Text(list->range), copied.edits, block, &err_code, &err_msg)) {
      return MakeError(err_code.c_str(), err_msg.c_str());
    }
    const int pos = list->range.end;
    change.edits.push_back(snapshot.Edit(
        {pos, pos}, SeparatedBlock(snapshot.source, pos, block, true, true, snapshot.line_ending)));
    change.created_key = RuntimeKey(id);
    return CommitChange(snapshot, change);
  }

  if (kind == "move_list") {
    std::string list_key, group_key, before_key;
    if (!GetRequiredString(op, "listKey", list_key) ||
        !GetOptionalString(op, "groupKey", group_key) ||
        !GetOptionalString(op, "beforeListKey", before_key)) {
      return MakeError("invalid_operation", "'listKey' is required.");
    }
    const auto *list = snapshot.FindList(list_key);
    const auto *group = group_key.empty() ? snapshot.DefaultGroup() : snapshot.FindGroup(group_key);
    const auto *before = before_key.empty() ? nullptr : snapshot.FindList(before_key);
    if (!list || (!group_key.empty() && !group) ||
        (!before_key.empty() && (!before || snapshot.GroupForList(*before) != group))) {
      return MakeError("missing_move_list",
                       "The source or destination list/group no longer exists.");
    }
    const auto *source_group = snapshot.GroupForList(*list);
    int dest = before ? before->range.start
                      : (group ? group->list_insertion : static_cast<int>(snapshot.source.size()));
    if (source_group == group && (before == list || dest == list->range.end)) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    Change owned;
    EnsureHeader(snapshot, change);
    EnsureGroupIdentity(snapshot, change, *source_group);
    const std::string dest_group = group ? EnsureGroupIdentity(snapshot, change, *group)
                                         : EnsureDefaultGroup(snapshot, change, &dest);
    EnsureListIdentity(snapshot, owned, *list);
    for (const auto &kv : owned.explicit_keys) {
      change.explicit_keys[kv.first] = kv.second;
    }
    for (auto &edit : owned.edits) {
      edit.range.start -= list->range.start;
      edit.range.end -= list->range.start;
    }
    MergeEdits(owned.edits);
    std::string block, err_code, err_msg;
    if (!ApplyEdits(snapshot.Text(list->range), owned.edits, block, &err_code, &err_msg)) {
      return MakeError(err_code.c_str(), err_msg.c_str());
    }
    change.relocations.push_back({list->range, dest, block, owned.edits});
    change.edits.push_back(snapshot.Edit(list->range, ""));
    change.edits.push_back(snapshot.Edit(
        {dest, dest},
        SeparatedBlock(snapshot.source, dest, block, true, true, snapshot.line_ending)));
    change.expand_group_key = dest_group;
    return CommitChange(snapshot, change);
  }

  // --- Tasks (6) ---
  if (kind == "add_task") {
    std::string list_key;
    if (!GetOptionalString(op, "listKey", list_key) || !op.contains("fields")) {
      return MakeError("invalid_operation", "'fields' is required.");
    }
    TodoTaskFields fields;
    std::string ferr;
    if (!ParseTaskFieldsJson(op["fields"], fields, ferr)) {
      return MakeError("invalid_operation", ferr.c_str());
    }
    if (TrimUtf8(fields.title).empty() || !IsSingleLine(fields.title)) {
      return MakeError("invalid_task_title", "A new task needs a nonempty, single-line title.");
    }
    const auto *list = list_key.empty() ? snapshot.DefaultTaskList() : snapshot.FindList(list_key);
    if (!list_key.empty() && !list) {
      return MakeError("missing_destination_list", "Choose an existing destination list.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    const std::string id = GenerateUUID();
    auto block = TaskBlock(fields, id, now_utc);
    if (!block.has_value()) {
      return MakeError("invalid_task_title", "A new task needs a nonempty, single-line title.");
    }
    change.created_key = RuntimeKey(id);
    change.select_key = change.created_key;
    InsertTaskBlock(snapshot, change, list, std::move(block));
    return CommitChange(snapshot, change);
  }

  auto apply_update_task = [&](const TodoList *list, const TodoItem *item,
                               const TodoTaskFields &fields) -> TodoOperationResult {
    if (!item || !IsSingleLine(fields.title)) {
      return MakeError("invalid_task_update",
                       "The task is missing or its title contains a line break.");
    }
    const auto &old = item->fields;
    const std::string note = NormalizeLineEndingsLf(fields.note);
    const bool title_changed = old.title != fields.title;
    const bool checked_changed = old.checked != fields.checked;
    const bool important_changed = old.important != fields.important;
    const bool due_changed = old.due != fields.due;
    const bool day_changed = old.my_day != fields.my_day;
    const bool tags_edited = old.tags != fields.tags;
    const auto tags = tags_edited ? EditedTags(fields.tags) : old.tags;
    const bool tags_changed = old.tags != tags;
    const bool note_changed = old.note != note;
    if (!title_changed && !checked_changed && !important_changed && !due_changed && !day_changed &&
        !tags_changed && !note_changed) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    if (title_changed) {
      change.edits.push_back(snapshot.TitleEdit(*item, fields.title));
    }
    if (checked_changed) {
      change.edits.push_back(snapshot.Edit(item->checkbox_range, fields.checked ? "x" : " "));
    }
    nlohmann::json props = item->properties;
    if (item->id.empty()) {
      const std::string id = GenerateUUID();
      props["id"] = id;
      change.explicit_keys[item->key] = RuntimeKey(id);
    }
    if (checked_changed) {
      SetOptional(props, "completedAt", now_utc, fields.checked);
    }
    if (important_changed) {
      SetOptional(props, "important", true, fields.important);
    }
    if (due_changed) {
      SetOptional(props, "due", fields.due, !fields.due.empty());
    }
    if (day_changed) {
      SetOptional(props, "myDay", fields.my_day, !fields.my_day.empty());
    }
    if (tags_changed) {
      SetOptional(props, "tags", nlohmann::json(tags), !tags.empty());
    }
    if (props != item->properties) {
      AppendMetadata(snapshot, change, "todo-item", props, item->metadata_range,
                     item->metadata_insertion, item->continuation_indent);
    }
    if (note_changed) {
      const std::string le = snapshot.line_ending.empty() ? "\n" : snapshot.line_ending;
      std::string quote = QuoteMarkdown(note, item->continuation_indent, le);
      if (item->note_range.IsValid()) {
        const std::string existing = snapshot.Text(item->note_range);
        const std::string existing_eol = TrailingLineEnding(existing);
        if (!quote.empty() && quote.size() >= le.size() &&
            quote.compare(quote.size() - le.size(), le.size(), le) == 0) {
          quote.erase(quote.size() - le.size());
          quote += existing_eol;
        }
        change.edits.push_back(snapshot.Edit(item->note_range, quote));
      } else {
        change.edits.push_back(snapshot.Edit(
            {item->note_insertion, item->note_insertion},
            SeparatedBlock(snapshot.source, item->note_insertion, quote, true, true, le)));
      }
    }
    change.typing = !checked_changed && !important_changed && !due_changed && !day_changed &&
                    !tags_changed && (title_changed != note_changed);
    return CommitChange(snapshot, change);
  };

  if (kind == "set_task_in_my_day") {
    std::string item_key, today;
    bool in_my_day = false;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredBool(op, "inMyDay", in_my_day) ||
        !GetOptionalString(op, "today", today)) {
      return MakeError("invalid_operation", "'itemKey' and 'inMyDay' are required.");
    }
    if (in_my_day && !IsValidIsoDate(today)) {
      return MakeError("invalid_operation", "'today' (YYYY-MM-DD) is required when inMyDay=true.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item) {
      return MakeError("missing_task", "The task no longer exists.");
    }
    TodoTaskFields fields = item->fields;
    fields.my_day = in_my_day ? today : std::string();
    return apply_update_task(list, item, fields);
  }

  if (kind == "update_task") {
    std::string item_key;
    if (!GetRequiredString(op, "itemKey", item_key) || !op.contains("fields")) {
      return MakeError("invalid_operation", "'itemKey' and 'fields' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item) {
      return MakeError("invalid_task_update",
                       "The task is missing or its title contains a line break.");
    }
    TodoTaskFields fields = item->fields;
    std::string ferr;
    if (!ParseTaskFieldsJson(op["fields"], fields, ferr)) {
      return MakeError("invalid_operation", ferr.c_str());
    }
    return apply_update_task(list, item, fields);
  }

  if (kind == "remove_task") {
    std::string item_key;
    if (!GetRequiredString(op, "itemKey", item_key)) {
      return MakeError("invalid_operation", "'itemKey' is required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item) {
      return MakeError("missing_task", "The task no longer exists.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    change.edits.push_back(snapshot.Edit(item->range, ""));
    return CommitChange(snapshot, change);
  }

  if (kind == "duplicate_task") {
    std::string item_key, copy_title;
    if (!GetRequiredString(op, "itemKey", item_key) ||
        !GetOptionalString(op, "copyTitle", copy_title)) {
      return MakeError("invalid_operation", "'itemKey' is required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || !list) {
      return MakeError("missing_task", "The task no longer exists.");
    }
    if (copy_title.empty()) {
      const std::string base =
          TrimUtf8(item->fields.title).empty() ? "Untitled task" : item->fields.title;
      copy_title = base + " (copy)";
    }
    Change change;
    Change copied;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    copied.edits.push_back(snapshot.TitleEdit(*item, copy_title));
    const std::string id = GenerateUUID();
    nlohmann::json props = item->properties;
    props["id"] = id;
    props["createdAt"] = now_utc;
    AppendMetadata(snapshot, copied, "todo-item", props, item->metadata_range,
                   item->metadata_insertion, item->continuation_indent);
    for (auto &edit : copied.edits) {
      edit.range.start -= item->range.start;
      edit.range.end -= item->range.start;
    }
    if (!MergeEdits(copied.edits)) {
      return MakeError("conflicting_edits", "Conflicting source edits were rejected.");
    }
    std::string block, err_code, err_msg;
    if (!ApplyEdits(snapshot.Text(item->range), copied.edits, block, &err_code, &err_msg)) {
      return MakeError(err_code.c_str(), err_msg.c_str());
    }
    const int pos = item->range.end;
    change.created_key = RuntimeKey(id);
    change.select_key = change.created_key;
    change.edits.push_back(snapshot.Edit(
        {pos, pos}, SeparatedBlock(snapshot.source, pos, block, true, true, snapshot.line_ending)));
    return CommitChange(snapshot, change);
  }

  if (kind == "move_task") {
    std::string item_key, list_key, before_key;
    if (!GetRequiredString(op, "itemKey", item_key) ||
        !GetOptionalString(op, "listKey", list_key) ||
        !GetOptionalString(op, "beforeItemKey", before_key)) {
      return MakeError("invalid_operation", "'itemKey' is required.");
    }
    const TodoList *source_list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &source_list);
    const auto *list = list_key.empty() ? snapshot.DefaultTaskList() : snapshot.FindList(list_key);
    const auto *before = before_key.empty() ? nullptr : snapshot.FindItem(before_key);
    if (!item || (!list_key.empty() && !list) ||
        (!before_key.empty() && (!list || !before || before->list_key != list->key))) {
      return MakeError("missing_move_task", "The task or its move destination no longer exists.");
    }
    if (list == source_list &&
        (before == item || (before && item != &list->items.back() && before == item + 1))) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    if (list == source_list && !before && item == &list->items.back()) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    Change owned;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *source_list);
    EnsureItemIdentity(snapshot, owned, *item);
    for (const auto &kv : owned.explicit_keys) {
      change.explicit_keys[kv.first] = kv.second;
    }
    for (auto &edit : owned.edits) {
      edit.range.start -= item->range.start;
      edit.range.end -= item->range.start;
    }
    MergeEdits(owned.edits);
    std::string block, err_code, err_msg;
    if (!ApplyEdits(snapshot.Text(item->range), owned.edits, block, &err_code, &err_msg)) {
      return MakeError(err_code.c_str(), err_msg.c_str());
    }
    change.edits.push_back(snapshot.Edit(item->range, ""));
    InsertTaskBlock(snapshot, change, list, std::move(block), before, true);
    return CommitChange(snapshot, change);
  }

  // --- Steps (5) ---
  if (kind == "add_step") {
    std::string item_key, title;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredString(op, "title", title)) {
      return MakeError("invalid_operation", "'itemKey' and 'title' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || TrimUtf8(title).empty() || !IsSingleLine(title)) {
      return MakeError("invalid_step_title",
                       "A new step needs an existing task and a nonempty, single-line title.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    EnsureItemIdentity(snapshot, change, *item);
    std::string block = item->continuation_indent + "- [ ] ";
    if (!AppendTitleLine(block, title, CMARK_TEXT_TASK_ITEM)) {
      return MakeError("invalid_step_title",
                       "A new step needs an existing task and a nonempty, single-line title.");
    }
    change.edits.push_back(InsertBlock(snapshot, item->step_insertion, block));
    return CommitChange(snapshot, change);
  }

  if (kind == "update_step") {
    std::string item_key, title;
    int index = -1;
    bool checked = false;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredInt(op, "index", index) ||
        !GetRequiredString(op, "title", title) || !GetRequiredBool(op, "checked", checked)) {
      return MakeError("invalid_operation",
                       "'itemKey', 'index', 'title', and 'checked' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || index < 0 || index >= static_cast<int>(item->steps.size()) ||
        !IsSingleLine(title)) {
      return MakeError("invalid_step_update",
                       "The step no longer exists or its title contains a line break.");
    }
    const auto &step = item->steps[index];
    if (step.title == title && step.checked == checked) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    EnsureItemIdentity(snapshot, change, *item);
    if (step.title != title) {
      change.edits.push_back(snapshot.TitleEdit(step, title));
    }
    if (step.checked != checked) {
      change.edits.push_back(snapshot.Edit(step.checkbox_range, checked ? "x" : " "));
    }
    change.typing = (step.checked == checked);
    return CommitChange(snapshot, change);
  }

  if (kind == "remove_step") {
    std::string item_key;
    int index = -1;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredInt(op, "index", index)) {
      return MakeError("invalid_operation", "'itemKey' and 'index' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || index < 0 || index >= static_cast<int>(item->steps.size())) {
      return MakeError("missing_step", "The step no longer exists.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    EnsureItemIdentity(snapshot, change, *item);
    change.edits.push_back(snapshot.Edit(item->steps[index].range, ""));
    return CommitChange(snapshot, change);
  }

  if (kind == "promote_step") {
    std::string item_key;
    int index = -1;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredInt(op, "index", index)) {
      return MakeError("invalid_operation", "'itemKey' and 'index' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || index < 0 || index >= static_cast<int>(item->steps.size()) ||
        item->steps[index].checked) {
      return MakeError("invalid_promote_step",
                       "Only an existing, incomplete step can be promoted.");
    }
    const auto &step = item->steps[index];
    if (TrimUtf8(step.title).empty() || !IsSingleLine(step.title)) {
      return MakeError("invalid_task_title", "A new task needs a nonempty, single-line title.");
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    EnsureItemIdentity(snapshot, change, *item);
    TodoTaskFields fields;
    fields.title = step.title;
    const int pos = list->task_insertion;
    change.edits.push_back(snapshot.Edit(step.range, ""));
    change.edits.push_back(InsertBlock(snapshot, pos, TaskBlock(fields, GenerateUUID(), now_utc)));
    return CommitChange(snapshot, change);
  }

  if (kind == "move_step") {
    std::string item_key;
    int from = -1, to = -1;
    if (!GetRequiredString(op, "itemKey", item_key) || !GetRequiredInt(op, "from", from) ||
        !GetRequiredInt(op, "to", to)) {
      return MakeError("invalid_operation", "'itemKey', 'from', and 'to' are required.");
    }
    const TodoList *list = nullptr;
    const auto *item = snapshot.FindItem(item_key, &list);
    if (!item || from < 0 || from >= static_cast<int>(item->steps.size()) || to < 0 ||
        to >= static_cast<int>(item->steps.size())) {
      return MakeError("invalid_move_step", "The step move is out of range.");
    }
    if (from == to) {
      Change empty;
      return CommitChange(snapshot, empty);
    }
    Change change;
    EnsureHeader(snapshot, change);
    EnsureListOwners(snapshot, change, *list);
    EnsureItemIdentity(snapshot, change, *item);
    const auto &step = item->steps[from];
    const int dest = (to < from) ? item->steps[to].range.start : item->steps[to].range.end;
    change.edits.push_back(snapshot.Edit(step.range, ""));
    change.edits.push_back(
        snapshot.Edit({dest, dest}, SeparatedBlock(snapshot.source, dest, snapshot.Text(step.range),
                                                   false, false, snapshot.line_ending)));
    return CommitChange(snapshot, change);
  }

  return MakeError("unknown_operation", "Unknown TODO operation.");
}

}  // namespace vxcore
