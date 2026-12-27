#ifndef VXCORE_MOMO_DOCUMENT_H_
#define VXCORE_MOMO_DOCUMENT_H_

#include <cstddef>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace vxcore {

struct MomoItem {
  std::string id;
  std::string modified_at;  // Optional UTC ISO-8601; omitted from file JSON when empty.
  std::string created_at;
  std::string heading;
  std::string body;
  std::vector<std::string> tags;
  bool is_draft = false;
  size_t start_offset = 0;
  size_t end_offset = 0;

  nlohmann::json ToJson() const;
};

struct MomoDocument {
  std::string line_ending = "\n";
  std::vector<MomoItem> items;

  nlohmann::json ToJson() const;

  static std::string FormatCurrentTimestampUtc();
  static std::string FormatHeadingTimestamp(const std::string &created_at);
  static std::string DetectLineEnding(const std::string &source);
  static std::vector<std::string> ExtractInlineTags(const std::string &markdown);

  // Full parse of all memo entries in |source| (intended for browse/search).
  static MomoDocument Parse(const std::string &source);

  // O(1) tail-only draft read. Does not parse historical memos.
  static std::optional<MomoItem> ReadTrailingDraft(const std::string &source);

  // Tail-only draft save: updates/appends a trailing draft when |body| has
  // non-whitespace content, or removes an existing trailing draft when empty.
  static std::string SaveTrailingDraft(const std::string &source, const std::string &body,
                                       const std::string &created_at = "",
                                       const std::string &id = "");

  // Tail-only memo append: replaces any existing trailing draft in place as a
  // finalized memo, or appends a new finalized memo at the end of |source|.
  static std::string AppendMemo(const std::string &source, const std::string &body,
                                const std::string &created_at = "", const std::string &id = "");

  // Updates a finalized (non-draft) memo identified by unique |id| in place,
  // preserving its UTC heading and surrounding content/trailing draft, and
  // recording |modified_at| (or current UTC when empty). Returns nullopt if
  // |id| is missing, ambiguous (duplicate), a draft, or overlaps a trailing draft.
  static std::optional<std::string> UpdateMemo(const std::string &source, const std::string &id,
                                               const std::string &body,
                                               const std::string &modified_at = "");

  // Deletes a finalized (non-draft) memo identified by unique |id| cleanly,
  // preserving surrounding memos and any trailing draft byte-for-byte.
  static std::optional<std::string> DeleteMemo(const std::string &source, const std::string &id);
};

}  // namespace vxcore

#endif  // VXCORE_MOMO_DOCUMENT_H_
