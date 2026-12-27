#include <cstdlib>
#include <cstring>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "test_utils.h"
#include "vxcore/vxcore.h"

using nlohmann::json;

namespace {

std::string CallAppendMemo(const std::string &source, const std::string &body,
                           const char *created_at = nullptr, const char *id = nullptr) {
  char *out = nullptr;
  const VxCoreError err = vxcore_momo_append_memo(source.data(), source.size(), body.data(),
                                                  body.size(), created_at, id, &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "CallAppendMemo failed with err=" << err << std::endl;
    std::exit(1);
  }
  std::string result(out);
  vxcore_string_free(out);
  return result;
}

std::string CallSaveDraft(const std::string &source, const std::string &body,
                          const char *created_at = nullptr, const char *id = nullptr) {
  char *out = nullptr;
  const VxCoreError err = vxcore_momo_save_draft(source.data(), source.size(), body.data(),
                                                 body.size(), created_at, id, &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "CallSaveDraft failed with err=" << err << std::endl;
    std::exit(1);
  }
  std::string result(out);
  vxcore_string_free(out);
  return result;
}

json CallParse(const std::string &source) {
  char *out = nullptr;
  const VxCoreError err = vxcore_momo_parse(source.data(), source.size(), &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "CallParse failed with err=" << err << std::endl;
    std::exit(1);
  }
  json result = json::parse(out);
  vxcore_string_free(out);
  return result;
}

json CallReadDraft(const std::string &source) {
  char *out = nullptr;
  const VxCoreError err = vxcore_momo_read_draft(source.data(), source.size(), &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "CallReadDraft failed with err=" << err << std::endl;
    std::exit(1);
  }
  json result = json::parse(out);
  vxcore_string_free(out);
  return result;
}
int test_empty_and_null_guards() {
  char *out = reinterpret_cast<char *>(0x1);
  ASSERT_EQ(vxcore_momo_parse(nullptr, 0, nullptr), VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(vxcore_momo_parse(nullptr, 5, &out), VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(out);

  out = reinterpret_cast<char *>(0x1);
  const char with_nul[] = {'a', '\0', 'b'};
  ASSERT_EQ(vxcore_momo_parse(with_nul, sizeof(with_nul), &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  out = reinterpret_cast<char *>(0x1);
  ASSERT_EQ(vxcore_momo_read_draft(with_nul, sizeof(with_nul), &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  out = reinterpret_cast<char *>(0x1);
  ASSERT_EQ(vxcore_momo_save_draft("", 0, with_nul, sizeof(with_nul), nullptr, nullptr, &out),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  out = reinterpret_cast<char *>(0x1);
  ASSERT_EQ(vxcore_momo_append_memo("", 0, with_nul, sizeof(with_nul), nullptr, nullptr, &out),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  const json empty_doc = CallParse("");
  ASSERT_EQ(empty_doc["lineEnding"], "\n");
  ASSERT_TRUE(empty_doc["items"].is_array());
  ASSERT_TRUE(empty_doc["items"].empty());

  const json no_draft = CallReadDraft("");
  ASSERT_TRUE(no_draft.is_null());
  return 0;
}

int test_append_and_parse_round_trip() {
  std::string doc = CallAppendMemo("", "First memo with #idea and #work/project.",
                                   "2026-12-28T10:00:00Z", "id-1");
  doc = CallAppendMemo(doc, "## Subheading inside memo\n\nSecond memo #中文标签 #2026",
                       "2026-12-28T11:30:45Z", "id-2");

  // Heading is the single source of truth for UTC createdAt; JSON comment must not duplicate it
  // or emit modifiedAt for unmodified memos.
  ASSERT_EQ(doc.find("createdAt"), std::string::npos);
  ASSERT_EQ(doc.find("modifiedAt"), std::string::npos);
  ASSERT_TRUE(CallReadDraft(doc).is_null());

  const json parsed = CallParse(doc);
  ASSERT_EQ(parsed["items"].size(), static_cast<size_t>(2));

  const auto &first = parsed["items"][0];
  ASSERT_EQ(first["id"], "id-1");
  ASSERT_EQ(first["createdAt"], "2026-12-28T10:00:00Z");
  ASSERT_EQ(first["heading"], "2026-12-28 10:00:00");
  ASSERT_EQ(first["body"], "First memo with #idea and #work/project.");
  ASSERT_FALSE(first["isDraft"].get<bool>());
  ASSERT_EQ(first["tags"], json::array({"idea", "work/project"}));

  const auto &second = parsed["items"][1];
  ASSERT_EQ(second["id"], "id-2");
  ASSERT_EQ(second["createdAt"], "2026-12-28T11:30:45Z");
  ASSERT_EQ(second["heading"], "2026-12-28 11:30:45");
  ASSERT_EQ(second["body"], "## Subheading inside memo\n\nSecond memo #中文标签 #2026");
  ASSERT_FALSE(first.contains("modifiedAt"));
  ASSERT_FALSE(second.contains("modifiedAt"));

  // Optional modifiedAt in JSON comment is parsed when present.
  const std::string edited =
      "## 2026-12-28 10:00:00\n"
      "<!-- momo-item: {\"id\":\"id-edited\",\"modifiedAt\":\"2026-12-28T12:00:00Z\"} -->\n\n"
      "Edited body\n";
  const json parsed_edited = CallParse(edited);
  ASSERT_EQ(parsed_edited["items"].size(), static_cast<size_t>(1));
  ASSERT_EQ(parsed_edited["items"][0]["createdAt"], "2026-12-28T10:00:00Z");
  ASSERT_EQ(parsed_edited["items"][0]["modifiedAt"], "2026-12-28T12:00:00Z");
  ASSERT_FALSE(second["isDraft"].get<bool>());
  ASSERT_EQ(second["tags"], json::array({"中文标签", "2026"}));
  return 0;
}

int test_inline_tag_filtering() {
  const std::string body =
      "# HeadingNotTag\n"
      "Real #alpha and #beta/sub and duplicate #alpha.\n"
      "Inline `#code_tag` and ``#double_code`` must be ignored.\n"
      "Mid-word foo#bar, C#, [link](https://example.com/#frag), <https://a.b/#auto>.\n"
      "<!-- #comment_tag -->\n"
      "```markdown\n"
      "#fenced_tag\n"
      "```\n"
      "\n"
      "    #indented_code_tag\n"
      "Trailing punct #gamma, #delta。 #bad//slash #/leading";

  const std::string doc = CallAppendMemo("", body, "2026-12-28T12:00:00Z", "id-tags");
  const json parsed = CallParse(doc);
  ASSERT_EQ(parsed["items"].size(), static_cast<size_t>(1));
  ASSERT_EQ(parsed["items"][0]["tags"], json::array({"alpha", "beta/sub", "gamma", "delta"}));
  return 0;
}

int test_draft_lifecycle_and_tail_safety() {
  const std::string base = CallAppendMemo("", "Finalized memo 1", "2026-12-28T09:00:00Z", "m-1");

  // Save a trailing draft.
  const std::string with_draft =
      CallSaveDraft(base, "Unfinished #draft_tag", "2026-12-28T09:05:00Z", "d-1");
  const json draft1 = CallReadDraft(with_draft);
  ASSERT_TRUE(draft1.is_object());
  ASSERT_EQ(draft1["id"], "d-1");
  ASSERT_EQ(draft1["createdAt"], "2026-12-28T09:05:00Z");
  ASSERT_EQ(draft1["body"], "Unfinished #draft_tag");
  ASSERT_EQ(draft1["tags"], json::array({"draft_tag"}));
  ASSERT_TRUE(draft1["isDraft"].get<bool>());

  // Parse() and ReadTrailingDraft() must agree on draft body (no trailer leakage).
  const json parsed_with_draft = CallParse(with_draft);
  ASSERT_EQ(parsed_with_draft["items"].size(), static_cast<size_t>(2));
  ASSERT_EQ(parsed_with_draft["items"][1]["body"], draft1["body"]);
  ASSERT_TRUE(parsed_with_draft["items"][1]["isDraft"].get<bool>());

  // Updating draft preserves id and createdAt when omitted.
  const std::string updated_draft = CallSaveDraft(with_draft, "Updated draft body");
  const json draft2 = CallReadDraft(updated_draft);
  ASSERT_EQ(draft2["id"], "d-1");
  ASSERT_EQ(draft2["createdAt"], "2026-12-28T09:05:00Z");
  ASSERT_EQ(draft2["body"], "Updated draft body");

  // Clearing draft restores exact finalized prefix.
  const std::string cleared = CallSaveDraft(updated_draft, "   \n  ");
  ASSERT_TRUE(CallReadDraft(cleared).is_null());
  ASSERT_EQ(cleared, base);

  // Appending memo when a trailing draft exists finalizes it in place (reusing id).
  const std::string finalized =
      CallAppendMemo(updated_draft, "Finalized from draft", "2026-12-28T09:10:00Z", nullptr);
  ASSERT_TRUE(CallReadDraft(finalized).is_null());
  const json parsed_final = CallParse(finalized);
  ASSERT_EQ(parsed_final["items"].size(), static_cast<size_t>(2));
  ASSERT_EQ(parsed_final["items"][0]["id"], "m-1");
  ASSERT_EQ(parsed_final["items"][0]["body"], "Finalized memo 1");
  ASSERT_EQ(parsed_final["items"][1]["id"], "d-1");
  ASSERT_EQ(parsed_final["items"][1]["createdAt"], "2026-12-28T09:10:00Z");
  ASSERT_EQ(parsed_final["items"][1]["body"], "Finalized from draft");
  ASSERT_FALSE(parsed_final["items"][1]["isDraft"].get<bool>());
  return 0;
}

int test_unclosed_fences_and_spoofed_markers() {
  // Memo with unclosed code fence and spoofed momo markers must not corrupt next memo.
  const std::string tricky_body =
      "Literal marker outside fence:\n"
      "## 2099-01-01 00:00:00\n"
      "<!-- momo-item: {\"id\":\"spoof\",\"createdAt\":\"2099-01-01T00:00:00Z\",\"draft\":true} "
      "-->\n"
      "<!-- momo-draft-end: {\"id\":\"spoof\",\"length\":10} -->\n"
      "```cpp\n"
      "int x = 1;";

  std::string doc = CallAppendMemo("", tricky_body, "2026-12-28T13:00:00Z", "m-tricky");
  ASSERT_TRUE(CallReadDraft(doc).is_null());

  doc = CallAppendMemo(doc, "Clean memo after tricky one", "2026-12-28T13:05:00Z", "m-clean");
  const json parsed = CallParse(doc);
  ASSERT_EQ(parsed["items"].size(), static_cast<size_t>(2));
  ASSERT_EQ(parsed["items"][0]["id"], "m-tricky");
  ASSERT_EQ(parsed["items"][1]["id"], "m-clean");
  ASSERT_EQ(parsed["items"][1]["body"], "Clean memo after tricky one");

  // Malformed EOF draft trailer must fail closed and never delete finalized memos.
  const std::string tampered = doc + "<!-- momo-draft-end: {\"id\":\"m-clean\",\"lines\":2} -->\n";
  ASSERT_TRUE(CallReadDraft(tampered).is_null());
  const std::string after_clear = CallSaveDraft(tampered, "");
  ASSERT_EQ(after_clear, tampered);

  // Wrong-typed JSON fields must not throw or crash.
  const std::string bad_types =
      "## 2026-12-28 13:00:00\n"
      "<!-- momo-item: {\"id\":123,\"createdAt\":false,\"draft\":\"yes\"} -->\n"
      "<!-- momo-draft-end: {\"id\":123,\"lines\":2} -->\n";
  ASSERT_TRUE(CallReadDraft(bad_types).is_null());
  const json parsed_bad = CallParse(bad_types);
  ASSERT_EQ(parsed_bad["items"].size(), static_cast<size_t>(1));
  ASSERT_EQ(parsed_bad["items"][0]["id"], "");
  ASSERT_FALSE(parsed_bad["items"][0]["isDraft"].get<bool>());
  return 0;
}

int test_crlf_preservation_and_json_escaping() {
  const std::string crlf_base =
      "## 2026-12-28 08:00:00\r\n"
      "<!-- momo-item: {\"id\":\"crlf-1\",\"createdAt\":\"2026-12-28T08:00:00Z\"} -->\r\n"
      "\r\n"
      "Line 1\r\nLine 2\r\n";

  const std::string with_draft =
      CallSaveDraft(crlf_base, "Draft line A\nDraft line B", "2026-12-28T08:10:00Z", "a<b>--c");
  // Must use CRLF throughout.
  ASSERT_EQ(with_draft.find("\r\n"), static_cast<size_t>(22));
  const json draft = CallReadDraft(with_draft);
  ASSERT_TRUE(draft.is_object());
  ASSERT_EQ(draft["id"], "a<b>--c");
  ASSERT_EQ(draft["body"], "Draft line A\r\nDraft line B");

  const json parsed = CallParse(with_draft);
  ASSERT_EQ(parsed["lineEnding"], "\r\n");
  ASSERT_EQ(parsed["items"].size(), static_cast<size_t>(2));
  ASSERT_EQ(parsed["items"][1]["id"], "a<b>--c");
  return 0;
}

int test_draft_survives_lf_to_crlf_conversion() {
  const std::string lf_draft =
      CallSaveDraft("", "Line 1 #tag\nLine 2\n\nLine 4", "2026-12-28T15:00:00Z", "lf-to-crlf");
  std::string crlf_converted;
  for (const char ch : lf_draft) {
    if (ch == '\n') {
      crlf_converted += "\r\n";
    } else {
      crlf_converted += ch;
    }
  }
  const json draft = CallReadDraft(crlf_converted);
  ASSERT_TRUE(draft.is_object());
  ASSERT_EQ(draft["id"], "lf-to-crlf");
  ASSERT_EQ(draft["body"], "Line 1 #tag\r\nLine 2\r\n\r\nLine 4");
  ASSERT_EQ(draft["tags"], json::array({"tag"}));

  const std::string finalized =
      CallAppendMemo(crlf_converted, "Finalized after CRLF", "2026-12-28T15:05:00Z", nullptr);
  ASSERT_TRUE(CallReadDraft(finalized).is_null());
  const json parsed = CallParse(finalized);
  ASSERT_EQ(parsed["items"].size(), static_cast<size_t>(1));
  ASSERT_EQ(parsed["items"][0]["id"], "lf-to-crlf");
  ASSERT_EQ(parsed["items"][0]["body"], "Finalized after CRLF");
  return 0;
}

}  // namespace

int main() {
  RUN_TEST(test_empty_and_null_guards);
  RUN_TEST(test_append_and_parse_round_trip);
  RUN_TEST(test_inline_tag_filtering);
  RUN_TEST(test_draft_lifecycle_and_tail_safety);
  RUN_TEST(test_unclosed_fences_and_spoofed_markers);
  RUN_TEST(test_crlf_preservation_and_json_escaping);
  RUN_TEST(test_draft_survives_lf_to_crlf_conversion);
  std::cout << "All momo tests passed" << std::endl;
  return 0;
}
