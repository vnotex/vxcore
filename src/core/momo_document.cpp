#include "core/momo_document.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <unordered_set>

#include "utils/utils.h"

namespace vxcore {

namespace {

struct LineSpan {
  size_t start = 0;
  size_t end = 0;   // Excludes line ending.
  size_t next = 0;  // Includes line ending.
};

struct FenceState {
  bool active = false;
  char marker = 0;
  size_t length = 0;
};

struct TrailingDraftSpan {
  MomoItem item;
  size_t prefix_end = 0;  // End of finalized content before draft separator.
};

bool IsAsciiSpace(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }

bool IsBlankLine(const std::string &text, size_t start, size_t end) {
  for (size_t i = start; i < end; ++i) {
    if (text[i] != ' ' && text[i] != '\t') {
      return false;
    }
  }
  return true;
}

std::string TrimAscii(const std::string &text) {
  size_t start = 0;
  while (start < text.size() && IsAsciiSpace(text[start])) {
    ++start;
  }
  size_t end = text.size();
  while (end > start && IsAsciiSpace(text[end - 1])) {
    --end;
  }
  return text.substr(start, end - start);
}

std::string TrimTrailingNewlines(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

std::vector<LineSpan> SplitLines(const std::string &source) {
  std::vector<LineSpan> lines;
  size_t pos = 0;
  while (pos < source.size()) {
    LineSpan span;
    span.start = pos;
    while (pos < source.size() && source[pos] != '\r' && source[pos] != '\n') {
      ++pos;
    }
    span.end = pos;
    if (pos < source.size()) {
      if (source[pos] == '\r' && pos + 1 < source.size() && source[pos + 1] == '\n') {
        pos += 2;
      } else {
        pos += 1;
      }
    }
    span.next = pos;
    lines.push_back(span);
  }
  return lines;
}

// Updates CommonMark fenced code block state for a single line (without line ending).
// Returns true if this line opened or closed a fence, or is inside a fence.
bool UpdateFenceState(const std::string &line, FenceState &state) {
  size_t indent = 0;
  while (indent < line.size() && indent < 4 && line[indent] == ' ') {
    ++indent;
  }
  if (indent >= 4) {
    return state.active;
  }
  if (!state.active) {
    if (indent < line.size() && (line[indent] == '`' || line[indent] == '~')) {
      const char ch = line[indent];
      size_t count = 0;
      while (indent + count < line.size() && line[indent + count] == ch) {
        ++count;
      }
      if (count >= 3) {
        // CommonMark: backtick fence info string cannot contain backticks.
        if (ch == '`') {
          for (size_t i = indent + count; i < line.size(); ++i) {
            if (line[i] == '`') {
              return false;
            }
          }
        }
        state.active = true;
        state.marker = ch;
        state.length = count;
        return true;
      }
    }
    return false;
  }

  // Currently inside a fence: check for closing fence.
  if (indent < line.size() && line[indent] == state.marker) {
    size_t count = 0;
    while (indent + count < line.size() && line[indent + count] == state.marker) {
      ++count;
    }
    if (count >= state.length) {
      bool only_spaces = true;
      for (size_t i = indent + count; i < line.size(); ++i) {
        if (line[i] != ' ' && line[i] != '\t') {
          only_spaces = false;
          break;
        }
      }
      if (only_spaces) {
        state.active = false;
        state.marker = 0;
        state.length = 0;
        return true;
      }
    }
  }
  return true;
}

// Encodes metadata JSON in an HTML comment using TodoDocument's escaping rules
// so '<', '>', '-' inside JSON strings can never break the HTML comment.
std::string EncodeMetadataComment(const std::string &kind, const nlohmann::json &properties) {
  const std::string json = properties.dump();
  std::string escaped;
  escaped.reserve(json.size());
  bool in_string = false;
  bool backslash = false;
  for (const char ch : json) {
    if (in_string && !backslash && (ch == '<' || ch == '>' || ch == '-')) {
      escaped += ch == '<' ? "\\u003c" : ch == '>' ? "\\u003e" : "\\u002d";
    } else {
      escaped += ch;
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

bool ParseMetadataComment(const std::string &line, const std::string &expected_kind,
                          nlohmann::json &out_json) {
  const std::string trimmed = TrimAscii(line);
  const std::string prefix = "<!-- " + expected_kind + ":";
  if (trimmed.size() < prefix.size() + 3) {
    return false;
  }
  if (trimmed.compare(0, prefix.size(), prefix) != 0) {
    return false;
  }
  if (trimmed.compare(trimmed.size() - 3, 3, "-->") != 0) {
    return false;
  }
  const std::string inner = trimmed.substr(prefix.size(), trimmed.size() - prefix.size() - 3);
  if (inner.find("-->") != std::string::npos) {
    return false;
  }
  auto parsed = nlohmann::json::parse(inner, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  out_json = std::move(parsed);
  return true;
}

std::string GetStringField(const nlohmann::json &obj, const char *key) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return "";
}

bool GetBoolField(const nlohmann::json &obj, const char *key) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return false;
}

bool ParseH2HeadingLine(const std::string &line, std::string &out_title) {
  if (line.size() < 3 || line[0] != '#' || line[1] != '#' || (line[2] != ' ' && line[2] != '\t')) {
    return false;
  }
  out_title = TrimAscii(line.substr(3));
  return true;
}

std::string NormalizeToLineEnding(const std::string &text, const std::string &line_ending) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        ++i;
      }
      out += line_ending;
    } else if (text[i] == '\n') {
      out += line_ending;
    } else {
      out += text[i];
    }
  }
  return out;
}

// Prepares user Markdown body for embedding in a .momo entry:
// 1. Normalizes line endings and trims trailing blank lines.
// 2. Escapes reserved comment markers outside fenced code blocks so body text
//    cannot spoof entry boundaries or EOF draft trailers.
// 3. Auto-closes any unclosed fenced code block so an unfinished fence cannot
//    swallow subsequent memos in Markdown viewers or Parse().
std::string SanitizeMemoBody(const std::string &body, const std::string &line_ending) {
  const std::string normalized = TrimTrailingNewlines(NormalizeToLineEnding(body, "\n"));
  if (normalized.empty()) {
    return "";
  }
  const auto lines = SplitLines(normalized);
  FenceState fence;
  std::string result;
  result.reserve(normalized.size() + 16);

  for (size_t i = 0; i < lines.size(); ++i) {
    std::string line = normalized.substr(lines[i].start, lines[i].end - lines[i].start);
    const bool was_in_fence = fence.active;
    const bool is_fence_or_inside = UpdateFenceState(line, fence);
    if (!was_in_fence && !is_fence_or_inside) {
      size_t first = 0;
      while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) {
        ++first;
      }
      if (line.compare(first, 15, "<!-- momo-item:") == 0 ||
          line.compare(first, 20, "<!-- momo-draft-end:") == 0) {
        line.replace(first, 4, "&lt;!--");
      }
    }
    if (i > 0) {
      result += line_ending;
    }
    result += line;
  }

  if (fence.active) {
    result += line_ending;
    result += std::string(fence.length, fence.marker);
  }
  return result;
}

std::string ExtractBodySlice(const std::string &raw) {
  // Strip at most one leading blank line separating metadata comment from body.
  size_t pos = 0;
  if (pos < raw.size()) {
    size_t line_end = pos;
    while (line_end < raw.size() && raw[line_end] != '\r' && raw[line_end] != '\n') {
      ++line_end;
    }
    if (IsBlankLine(raw, pos, line_end)) {
      if (line_end < raw.size()) {
        if (raw[line_end] == '\r' && line_end + 1 < raw.size() && raw[line_end + 1] == '\n') {
          pos = line_end + 2;
        } else {
          pos = line_end + 1;
        }
      } else {
        pos = line_end;
      }
    }
  }
  return TrimTrailingNewlines(raw.substr(pos));
}

bool IsDigit(char ch) { return ch >= '0' && ch <= '9'; }

// Derives canonical ISO-8601 UTC ("YYYY-MM-DDTHH:MM:SSZ") from a UTC heading
// timestamp ("YYYY-MM-DD HH:MM:SS" or "YYYY-MM-DDTHH:MM:SSZ").
std::string ParseCreatedAtFromHeading(const std::string &heading) {
  if (heading.size() >= 19 && IsDigit(heading[0]) && IsDigit(heading[1]) && IsDigit(heading[2]) &&
      IsDigit(heading[3]) && heading[4] == '-' && IsDigit(heading[5]) && IsDigit(heading[6]) &&
      heading[7] == '-' && IsDigit(heading[8]) && IsDigit(heading[9]) &&
      (heading[10] == ' ' || heading[10] == 'T') && IsDigit(heading[11]) && IsDigit(heading[12]) &&
      heading[13] == ':' && IsDigit(heading[14]) && IsDigit(heading[15]) && heading[16] == ':' &&
      IsDigit(heading[17]) && IsDigit(heading[18])) {
    std::string iso = heading.substr(0, 19);
    iso[10] = 'T';
    iso += 'Z';
    return iso;
  }
  return "";
}

std::string FormatEntry(const std::string &heading, const std::string &id, bool is_draft,
                        const std::string &sanitized_body, const std::string &line_ending,
                        const std::string &modified_at = "",
                        const std::string &fallback_created_at = "") {
  nlohmann::json meta = nlohmann::json::object();
  meta["id"] = id;
  if (!fallback_created_at.empty()) {
    meta["createdAt"] = fallback_created_at;
  }
  if (!modified_at.empty()) {
    meta["modifiedAt"] = modified_at;
  }
  if (is_draft) {
    meta["draft"] = true;
  }
  std::string entry =
      "## " + heading + line_ending + EncodeMetadataComment("momo-item", meta) + line_ending;
  size_t line_count = 2;
  if (!sanitized_body.empty()) {
    entry += line_ending + sanitized_body + line_ending;
    line_count += 1;  // Separating blank line.
    line_count += SplitLines(sanitized_body).size();
  }

  if (is_draft) {
    nlohmann::json trailer = nlohmann::json::object();
    trailer["id"] = id;
    trailer["lines"] = line_count;
    entry += EncodeMetadataComment("momo-draft-end", trailer) + line_ending;
  }
  return entry;
}

// Tail-only validated lookup of a trailing draft entry.
// Inspects only the last non-empty line and jumps directly back by the verified
// byte length—never scans or parses historical memos.
std::optional<TrailingDraftSpan> FindTrailingDraftSpan(const std::string &source) {
  if (source.empty()) {
    return std::nullopt;
  }

  // Locate the last non-empty line (skipping only trailing CR/LF).
  size_t line_end = source.size();
  while (line_end > 0 && (source[line_end - 1] == '\n' || source[line_end - 1] == '\r')) {
    --line_end;
  }
  if (line_end == 0) {
    return std::nullopt;
  }
  size_t line_start = line_end;
  while (line_start > 0 && source[line_start - 1] != '\n' && source[line_start - 1] != '\r') {
    --line_start;
  }

  const std::string last_line = source.substr(line_start, line_end - line_start);
  nlohmann::json trailer;
  if (!ParseMetadataComment(last_line, "momo-draft-end", trailer)) {
    return std::nullopt;
  }
  const std::string trailer_id = GetStringField(trailer, "id");
  const auto lines_it = trailer.find("lines");
  if (trailer_id.empty() || lines_it == trailer.end() || !lines_it->is_number_unsigned()) {
    return std::nullopt;
  }
  const uint64_t draft_lines = lines_it->get<uint64_t>();
  if (draft_lines < 2) {
    return std::nullopt;
  }

  // Walk backward exactly |draft_lines| physical lines from |line_start|.
  // Line count is invariant across LF/CRLF/CR line-ending conversions.
  size_t entry_start = line_start;
  for (uint64_t walked = 0; walked < draft_lines; ++walked) {
    if (entry_start == 0) {
      return std::nullopt;
    }
    if (entry_start >= 2 && source[entry_start - 2] == '\r' && source[entry_start - 1] == '\n') {
      entry_start -= 2;
    } else if (source[entry_start - 1] == '\n' || source[entry_start - 1] == '\r') {
      entry_start -= 1;
    } else {
      return std::nullopt;
    }
    while (entry_start > 0 && source[entry_start - 1] != '\n' && source[entry_start - 1] != '\r') {
      --entry_start;
    }
  }

  // Parse the first two lines of the draft block to verify heading + metadata.
  size_t l1_end = entry_start;
  while (l1_end < line_start && source[l1_end] != '\r' && source[l1_end] != '\n') {
    ++l1_end;
  }
  std::string heading;
  if (!ParseH2HeadingLine(source.substr(entry_start, l1_end - entry_start), heading)) {
    return std::nullopt;
  }
  size_t l2_start = l1_end;
  if (l2_start < line_start) {
    if (source[l2_start] == '\r' && l2_start + 1 < line_start && source[l2_start + 1] == '\n') {
      l2_start += 2;
    } else {
      l2_start += 1;
    }
  } else {
    return std::nullopt;
  }
  size_t l2_end = l2_start;
  while (l2_end < line_start && source[l2_end] != '\r' && source[l2_end] != '\n') {
    ++l2_end;
  }
  nlohmann::json item_meta;
  if (!ParseMetadataComment(source.substr(l2_start, l2_end - l2_start), "momo-item", item_meta)) {
    return std::nullopt;
  }
  if (!GetBoolField(item_meta, "draft") || GetStringField(item_meta, "id") != trailer_id) {
    return std::nullopt;
  }

  size_t body_start = l2_end;
  if (body_start < line_start) {
    if (source[body_start] == '\r' && body_start + 1 < line_start &&
        source[body_start + 1] == '\n') {
      body_start += 2;
    } else {
      body_start += 1;
    }
  }

  TrailingDraftSpan result;
  result.item.id = trailer_id;
  const std::string parsed_ts = ParseCreatedAtFromHeading(heading);
  result.item.created_at = parsed_ts.empty() ? GetStringField(item_meta, "createdAt") : parsed_ts;
  result.item.modified_at = GetStringField(item_meta, "modifiedAt");
  result.item.heading = heading;
  result.item.body = ExtractBodySlice(source.substr(body_start, line_start - body_start));
  result.item.tags = MomoDocument::ExtractInlineTags(result.item.body);
  result.item.is_draft = true;
  result.item.start_offset = entry_start;
  result.item.end_offset = source.size();

  // Compute prefix_end by trimming blank lines that only separated this draft
  // from the preceding finalized memo (preserving a single trailing newline on
  // non-empty finalized content).
  size_t prefix_end = entry_start;
  while (prefix_end > 0) {
    size_t prev_end = prefix_end;
    if (prev_end >= 2 && source[prev_end - 2] == '\r' && source[prev_end - 1] == '\n') {
      prev_end -= 2;
    } else if (source[prev_end - 1] == '\n' || source[prev_end - 1] == '\r') {
      prev_end -= 1;
    } else {
      break;
    }
    size_t prev_start = prev_end;
    while (prev_start > 0 && source[prev_start - 1] != '\n' && source[prev_start - 1] != '\r') {
      --prev_start;
    }
    if (IsBlankLine(source, prev_start, prev_end)) {
      prefix_end = prev_start;
    } else {
      break;
    }
  }
  result.prefix_end = prefix_end;
  return result;
}

std::string JoinWithEntry(const std::string &prefix, const std::string &entry,
                          const std::string &line_ending) {
  if (prefix.empty()) {
    return entry;
  }
  // Ensure exactly one blank line between existing content and the new entry.
  std::string out = TrimTrailingNewlines(prefix);
  if (out.empty()) {
    return entry;
  }
  out += line_ending;
  out += line_ending;
  out += entry;
  return out;
}

bool IsTagTerminator(uint32_t scalar) {
  if (scalar <= 0x20 || scalar == 0x7F || scalar == 0x00A0 || scalar == 0x3000) {
    return true;
  }
  if (scalar < 0x80) {
    const char ch = static_cast<char>(scalar);
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
        ch == '_' || ch == '-' || ch == '/') {
      return false;
    }
    return true;
  }
  // CJK punctuation and full-width ASCII punctuation ranges.
  if ((scalar >= 0x3001 && scalar <= 0x303F) || (scalar >= 0xFF01 && scalar <= 0xFF0F) ||
      (scalar >= 0xFF1A && scalar <= 0xFF20) || (scalar >= 0xFF3B && scalar <= 0xFF40) ||
      (scalar >= 0xFF5B && scalar <= 0xFF65) || scalar == 0x2018 || scalar == 0x2019 ||
      scalar == 0x201C || scalar == 0x201D || scalar == 0x2026) {
    return true;
  }
  return false;
}

bool IsValidTag(const std::string &tag) {
  if (tag.empty() || tag.front() == '/' || tag.back() == '/') {
    return false;
  }
  if (tag.find("//") != std::string::npos) {
    return false;
  }
  return true;
}

}  // namespace

nlohmann::json MomoItem::ToJson() const {
  nlohmann::json obj{{"id", id},
                     {"createdAt", created_at},
                     {"heading", heading},
                     {"body", body},
                     {"tags", tags},
                     {"isDraft", is_draft},
                     {"startOffset", start_offset},
                     {"endOffset", end_offset}};
  if (!modified_at.empty()) {
    obj["modifiedAt"] = modified_at;
  }
  return obj;
}

nlohmann::json MomoDocument::ToJson() const {
  nlohmann::json items_json = nlohmann::json::array();
  for (const auto &item : items) {
    items_json.push_back(item.ToJson());
  }
  return nlohmann::json{{"lineEnding", line_ending}, {"items", std::move(items_json)}};
}

std::string MomoDocument::FormatCurrentTimestampUtc() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm utc_tm{};
#if defined(_WIN32)
  gmtime_s(&utc_tm, &t);
#else
  gmtime_r(&t, &utc_tm);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", utc_tm.tm_year + 1900,
                utc_tm.tm_mon + 1, utc_tm.tm_mday, utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec);
  return std::string(buf);
}

std::string MomoDocument::FormatHeadingTimestamp(const std::string &created_at) {
  const std::string ts = created_at.empty() ? FormatCurrentTimestampUtc() : created_at;
  if (ts.size() >= 19 && ts[4] == '-' && ts[7] == '-' && (ts[10] == 'T' || ts[10] == ' ') &&
      ts[13] == ':' && ts[16] == ':') {
    std::string heading = ts.substr(0, 19);
    heading[10] = ' ';
    return heading;
  }
  return ts;
}

std::string MomoDocument::DetectLineEnding(const std::string &source) {
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] == '\r') {
      if (i + 1 < source.size() && source[i + 1] == '\n') {
        return "\r\n";
      }
      return "\r";
    }
    if (source[i] == '\n') {
      return "\n";
    }
  }
  return "\n";
}

std::vector<std::string> MomoDocument::ExtractInlineTags(const std::string &markdown) {
  std::vector<std::string> tags;
  if (markdown.empty()) {
    return tags;
  }
  std::unordered_set<std::string> seen;
  const auto lines = SplitLines(markdown);
  FenceState fence;
  bool prev_blank = true;
  bool in_html_comment = false;

  for (const auto &span : lines) {
    const std::string line = markdown.substr(span.start, span.end - span.start);
    if (IsBlankLine(markdown, span.start, span.end)) {
      prev_blank = true;
      continue;
    }

    const bool was_in_fence = fence.active;
    const bool is_fence_or_inside = UpdateFenceState(line, fence);
    if (was_in_fence || is_fence_or_inside) {
      prev_blank = false;
      continue;
    }

    // Skip 4-space / tab indented code blocks after a blank line.
    if (prev_blank && ((line.size() >= 1 && line[0] == '\t') ||
                       (line.size() >= 4 && line[0] == ' ' && line[1] == ' ' && line[2] == ' ' &&
                        line[3] == ' '))) {
      continue;
    }
    prev_blank = false;

    size_t i = 0;
    // Skip ATX heading prefix (e.g. "### Title").
    size_t leading = 0;
    while (leading < line.size() && leading < 3 && line[leading] == ' ') {
      ++leading;
    }
    if (leading < line.size() && line[leading] == '#') {
      size_t hashes = 0;
      while (leading + hashes < line.size() && line[leading + hashes] == '#' && hashes <= 6) {
        ++hashes;
      }
      if (hashes >= 1 && hashes <= 6 &&
          (leading + hashes == line.size() || line[leading + hashes] == ' ' ||
           line[leading + hashes] == '\t')) {
        i = leading + hashes;
      }
    }

    while (i < line.size()) {
      if (in_html_comment) {
        const size_t close = line.find("-->", i);
        if (close == std::string::npos) {
          break;
        }
        i = close + 3;
        in_html_comment = false;
        continue;
      }

      if (line.compare(i, 4, "<!--") == 0) {
        in_html_comment = true;
        i += 4;
        continue;
      }

      // Skip inline code spans (`...`).
      if (line[i] == '`') {
        size_t ticks = 0;
        while (i + ticks < line.size() && line[i + ticks] == '`') {
          ++ticks;
        }
        const std::string closer(ticks, '`');
        size_t search = i + ticks;
        bool closed = false;
        while (search < line.size()) {
          const size_t found = line.find(closer, search);
          if (found == std::string::npos) {
            break;
          }
          // Ensure exact tick run length.
          size_t run = found;
          while (run < line.size() && line[run] == '`') {
            ++run;
          }
          if (run - found == ticks) {
            i = run;
            closed = true;
            break;
          }
          search = run;
        }
        if (!closed) {
          i += ticks;
        }
        continue;
      }

      // Skip Markdown link destinations `](...)`.
      if (line[i] == ']' && i + 1 < line.size() && line[i + 1] == '(') {
        i += 2;
        int depth = 1;
        while (i < line.size() && depth > 0) {
          if (line[i] == '\\' && i + 1 < line.size()) {
            i += 2;
            continue;
          }
          if (line[i] == '(') {
            ++depth;
          } else if (line[i] == ')') {
            --depth;
          }
          ++i;
        }
        continue;
      }

      // Skip autolinks `<http://...>` or `<https://...>`.
      if (line[i] == '<' &&
          (line.compare(i + 1, 7, "http://") == 0 || line.compare(i + 1, 8, "https://") == 0)) {
        const size_t close = line.find('>', i + 1);
        if (close != std::string::npos) {
          i = close + 1;
          continue;
        }
      }

      if (line[i] == '#') {
        const bool boundary_before = (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t');
        if (boundary_before && i + 1 < line.size() && line[i + 1] != '#') {
          const size_t tag_start = i + 1;
          size_t cursor = tag_start;
          while (cursor < line.size()) {
            size_t next = cursor;
            uint32_t scalar = 0;
            if (!DecodeUtf8Scalar(line, &next, &scalar) || IsTagTerminator(scalar)) {
              break;
            }
            cursor = next;
          }
          std::string candidate = line.substr(tag_start, cursor - tag_start);
          while (!candidate.empty() && candidate.back() == '/') {
            candidate.pop_back();
          }
          if (IsValidTag(candidate) && seen.insert(candidate).second) {
            tags.push_back(std::move(candidate));
          }
          i = cursor;
          continue;
        }
      }

      ++i;
    }
  }

  return tags;
}

MomoDocument MomoDocument::Parse(const std::string &source) {
  MomoDocument doc;
  doc.line_ending = DetectLineEnding(source);
  if (source.empty()) {
    return doc;
  }

  const auto lines = SplitLines(source);
  FenceState fence;

  struct RawEntry {
    MomoItem item;
    size_t body_start = 0;
  };
  std::vector<RawEntry> entries;

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string line = source.substr(lines[i].start, lines[i].end - lines[i].start);
    const bool was_in_fence = fence.active;
    const bool is_fence_or_inside = UpdateFenceState(line, fence);
    if (was_in_fence || is_fence_or_inside) {
      continue;
    }

    std::string heading;
    if (i + 1 < lines.size() && ParseH2HeadingLine(line, heading)) {
      const std::string next_line =
          source.substr(lines[i + 1].start, lines[i + 1].end - lines[i + 1].start);
      nlohmann::json meta;
      if (ParseMetadataComment(next_line, "momo-item", meta)) {
        if (!entries.empty()) {
          entries.back().item.end_offset = lines[i].start;
        }
        RawEntry entry;
        entry.item.id = GetStringField(meta, "id");
        const std::string parsed_ts = ParseCreatedAtFromHeading(heading);
        entry.item.created_at = parsed_ts.empty() ? GetStringField(meta, "createdAt") : parsed_ts;
        entry.item.modified_at = GetStringField(meta, "modifiedAt");
        entry.item.heading = std::move(heading);
        entry.item.is_draft = GetBoolField(meta, "draft");
        entry.item.start_offset = lines[i].start;
        entry.body_start = lines[i + 1].next;
        entries.push_back(std::move(entry));
        ++i;  // Consume metadata line.
      }
    }
  }

  if (!entries.empty()) {
    entries.back().item.end_offset = source.size();
  }

  // If the final entry is a draft with a matching EOF momo-draft-end trailer,
  // exclude the trailer line from its body so Parse() and ReadTrailingDraft() agree.
  const auto trailing_draft = FindTrailingDraftSpan(source);

  doc.items.reserve(entries.size());
  for (size_t idx = 0; idx < entries.size(); ++idx) {
    auto &entry = entries[idx];
    size_t body_end = entry.item.end_offset;
    if (idx + 1 == entries.size() && trailing_draft.has_value() &&
        entry.item.start_offset == trailing_draft->item.start_offset && entry.item.is_draft &&
        entry.item.id == trailing_draft->item.id) {
      // Strip the trailer line from the raw body range.
      size_t line_end = source.size();
      while (line_end > entry.body_start &&
             (source[line_end - 1] == '\n' || source[line_end - 1] == '\r')) {
        --line_end;
      }
      size_t line_start = line_end;
      while (line_start > entry.body_start && source[line_start - 1] != '\n' &&
             source[line_start - 1] != '\r') {
        --line_start;
      }
      body_end = line_start;
    }
    if (body_end >= entry.body_start) {
      entry.item.body =
          ExtractBodySlice(source.substr(entry.body_start, body_end - entry.body_start));
    }
    entry.item.tags = ExtractInlineTags(entry.item.body);
    doc.items.push_back(std::move(entry.item));
  }

  return doc;
}

std::optional<MomoItem> MomoDocument::ReadTrailingDraft(const std::string &source) {
  const auto span = FindTrailingDraftSpan(source);
  if (!span.has_value()) {
    return std::nullopt;
  }
  return span->item;
}

std::string MomoDocument::SaveTrailingDraft(const std::string &source, const std::string &body,
                                            const std::string &created_at, const std::string &id) {
  const std::string line_ending = DetectLineEnding(source);
  const auto existing = FindTrailingDraftSpan(source);
  const std::string prefix = existing.has_value() ? source.substr(0, existing->prefix_end) : source;

  if (TrimAscii(body).empty()) {
    return prefix;
  }

  const std::string use_id =
      !id.empty() ? id
                  : (existing.has_value() && !existing->item.id.empty() ? existing->item.id
                                                                        : GenerateUUID());
  const std::string use_created_at =
      !created_at.empty() ? created_at
                          : (existing.has_value() && !existing->item.created_at.empty()
                                 ? existing->item.created_at
                                 : FormatCurrentTimestampUtc());
  const std::string heading = FormatHeadingTimestamp(use_created_at);
  const std::string sanitized = SanitizeMemoBody(body, line_ending);
  const std::string entry = FormatEntry(heading, use_id, true, sanitized, line_ending);
  return JoinWithEntry(prefix, entry, line_ending);
}

std::string MomoDocument::AppendMemo(const std::string &source, const std::string &body,
                                     const std::string &created_at, const std::string &id) {
  const std::string line_ending = DetectLineEnding(source);
  const auto existing = FindTrailingDraftSpan(source);
  const std::string prefix = existing.has_value() ? source.substr(0, existing->prefix_end) : source;

  const std::string use_id =
      !id.empty() ? id
                  : (existing.has_value() && !existing->item.id.empty() ? existing->item.id
                                                                        : GenerateUUID());
  const std::string use_created_at = !created_at.empty() ? created_at : FormatCurrentTimestampUtc();
  const std::string heading = FormatHeadingTimestamp(use_created_at);
  const std::string sanitized = SanitizeMemoBody(body, line_ending);
  const std::string entry = FormatEntry(heading, use_id, false, sanitized, line_ending);
  return JoinWithEntry(prefix, entry, line_ending);
}

namespace {

bool HasAmbiguousReservedBoundary(const std::string &source, size_t start_offset,
                                  size_t end_offset) {
  if (start_offset >= end_offset || end_offset > source.size()) {
    return false;
  }
  const std::string range = source.substr(start_offset, end_offset - start_offset);
  const auto lines = SplitLines(range);
  FenceState fence;
  bool saw_marker_in_fence = false;
  // Lines 0 and 1 are this entry's own heading and metadata comment.
  for (size_t i = 2; i < lines.size(); ++i) {
    const std::string line = range.substr(lines[i].start, lines[i].end - lines[i].start);
    const bool was_in_fence = fence.active;
    UpdateFenceState(line, fence);
    if (!was_in_fence && fence.active) {
      saw_marker_in_fence = false;
      continue;
    }
    if (was_in_fence && !fence.active) {
      // Properly closed fence: any markers inside were legitimate code examples.
      saw_marker_in_fence = false;
      continue;
    }
    const std::string trimmed = TrimAscii(line);
    const bool is_reserved =
        trimmed.rfind("<!-- momo-item:", 0) == 0 || trimmed.rfind("<!-- momo-draft-end", 0) == 0;
    if (is_reserved) {
      if (fence.active) {
        saw_marker_in_fence = true;
      } else {
        return true;
      }
    }
  }
  return fence.active && saw_marker_in_fence;
}

const MomoItem *FindUniqueFinalizedTarget(const MomoDocument &doc, const std::string &source,
                                          const std::string &id,
                                          const std::optional<TrailingDraftSpan> &trailing_draft) {
  if (trailing_draft.has_value() && trailing_draft->item.id == id) {
    return nullptr;
  }
  const MomoItem *target = nullptr;
  size_t match_count = 0;
  for (const auto &item : doc.items) {
    if (item.id == id) {
      target = &item;
      ++match_count;
    }
  }
  if (match_count != 1 || !target || target->is_draft ||
      target->start_offset > target->end_offset || target->end_offset > source.size()) {
    return nullptr;
  }
  if (trailing_draft.has_value() && target->end_offset > trailing_draft->item.start_offset) {
    return nullptr;
  }
  if (HasAmbiguousReservedBoundary(source, target->start_offset, target->end_offset)) {
    return nullptr;
  }
  return target;
}

}  // namespace

std::optional<std::string> MomoDocument::UpdateMemo(const std::string &source,
                                                    const std::string &id, const std::string &body,
                                                    const std::string &modified_at) {
  if (id.empty() || TrimAscii(body).empty()) {
    return std::nullopt;
  }
  const MomoDocument doc = Parse(source);
  const auto trailing_draft = FindTrailingDraftSpan(source);

  const MomoItem *target = FindUniqueFinalizedTarget(doc, source, id, trailing_draft);
  if (!target) {
    return std::nullopt;
  }

  const std::string line_ending = doc.line_ending;
  const std::string use_modified_at =
      !modified_at.empty() ? modified_at : FormatCurrentTimestampUtc();
  const std::string sanitized = SanitizeMemoBody(body, line_ending);
  const std::string fallback_created_at =
      ParseCreatedAtFromHeading(target->heading).empty() ? target->created_at : std::string();
  const std::string replacement = FormatEntry(target->heading, target->id, false, sanitized,
                                              line_ending, use_modified_at, fallback_created_at);

  // Half-open [start_offset, end_offset) preserves suffix starting at end_offset.
  const std::string prefix = source.substr(0, target->start_offset);
  const std::string suffix = source.substr(target->end_offset);
  std::string result = prefix + replacement;
  if (!suffix.empty()) {
    result += line_ending;
    result += suffix;
  }
  return result;
}

std::optional<std::string> MomoDocument::DeleteMemo(const std::string &source,
                                                    const std::string &id) {
  if (id.empty()) {
    return std::nullopt;
  }
  const MomoDocument doc = Parse(source);
  const auto trailing_draft = FindTrailingDraftSpan(source);

  const MomoItem *target = FindUniqueFinalizedTarget(doc, source, id, trailing_draft);
  if (!target) {
    return std::nullopt;
  }

  const std::string prefix = source.substr(0, target->start_offset);
  const std::string suffix = source.substr(target->end_offset);
  if (prefix.empty()) {
    return suffix;
  }
  if (suffix.empty()) {
    const std::string trimmed = TrimTrailingNewlines(prefix);
    if (trimmed.empty()) {
      return std::string();
    }
    return trimmed + doc.line_ending;
  }
  return prefix + suffix;
}

}  // namespace vxcore
