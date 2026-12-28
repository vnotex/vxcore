#include <iostream>
#include <nlohmann/json.hpp>
#include <string>

#include "test_utils.h"
#include "vxcore/vxcore.h"

using nlohmann::json;

namespace {

json CallParse(const std::string &source) {
  char *out = nullptr;
  const VxCoreError err = vxcore_todo_parse(source.data(), source.size(), &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "vxcore_todo_parse failed: " << err << std::endl;
    std::abort();
  }
  json parsed = json::parse(out);
  vxcore_string_free(out);
  return parsed;
}

json CallOp(const std::string &source, const json &op) {
  const std::string op_str = op.dump();
  char *out = nullptr;
  const VxCoreError err =
      vxcore_todo_apply_operation(source.data(), source.size(), op_str.data(), op_str.size(), &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "vxcore_todo_apply_operation failed: " << err << std::endl;
    std::abort();
  }
  json parsed = json::parse(out);
  vxcore_string_free(out);
  return parsed;
}

json CallArchive(const std::string &source) {
  char *out = nullptr;
  const VxCoreError err = vxcore_todo_build_archive(source.data(), source.size(), &out);
  if (err != VXCORE_OK || !out) {
    std::cerr << "vxcore_todo_build_archive failed: " << err << std::endl;
    std::abort();
  }
  json parsed = json::parse(out);
  vxcore_string_free(out);
  return parsed;
}

int test_abi_guards() {
  char *out = reinterpret_cast<char *>(0x1);
  ASSERT_EQ(vxcore_todo_parse("", 0, nullptr), VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(vxcore_todo_parse(nullptr, 5, &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  const std::string with_nul("a\0b", 3);
  ASSERT_EQ(vxcore_todo_parse(with_nul.data(), with_nul.size(), &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(out);

  ASSERT_EQ(vxcore_todo_apply_operation("", 0, nullptr, 0, &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_todo_apply_operation("", 0, "{bad", 4, &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_todo_apply_operation("", 0, "{}", 2, nullptr), VXCORE_ERR_NULL_POINTER);

  ASSERT_EQ(vxcore_todo_build_archive("", 0, nullptr), VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(vxcore_todo_build_archive(with_nul.data(), with_nul.size(), &out),
            VXCORE_ERR_INVALID_PARAM);

  ASSERT_EQ(vxcore_todo_encode_metadata(nullptr, "{}", 2, &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_todo_encode_metadata("todo", "[]", 2, &out), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_todo_quote_markdown(with_nul.data(), with_nul.size(), "", "\n", &out),
            VXCORE_ERR_INVALID_PARAM);

  // Unknown operation returns ok=false JSON cleanly.
  const json unknown = CallOp("", {{"op", "no_such_op"}});
  ASSERT_FALSE(unknown["ok"].get<bool>());
  ASSERT_EQ(unknown["errorCode"], "unknown_operation");
  return 0;
}

int test_parse_diagnostics_and_unicode_anchors() {
  // Leading CJK + emoji (4-byte UTF-8 = 2 UTF-16 code units) + NBSP before an ID-less task.
  // Verify synthetic key uses UTF-16 offset for legacy anchor compatibility.
  // "## 中文😀\n\n- [ ] Task\xC2\xA0One\n"
  // UTF-16 count before '-': '#' (1), '#' (2), ' ' (3), '中' (4), '文' (5), '😀' (7), '\n' (8),
  // '\n' (9) => UTF-16 offset = 9 (whereas UTF-8 byte offset = 15).
  const std::string src = "## 中文😀\n\n- [ ] Task\xC2\xA0One\n";
  const json doc = CallParse(src);
  ASSERT_TRUE(doc["diagnostics"].empty());
  ASSERT_EQ(doc["groups"].size(), static_cast<size_t>(1));
  ASSERT_TRUE(doc["groups"][0]["implicit"].get<bool>());
  ASSERT_EQ(doc["groups"][0]["key"], "default:");
  ASSERT_EQ(doc["lists"].size(), static_cast<size_t>(1));
  ASSERT_EQ(doc["lists"][0]["items"].size(), static_cast<size_t>(1));
  const auto &item = doc["lists"][0]["items"][0];
  ASSERT_EQ(item["key"], "source:9");
  ASSERT_EQ(item["line"], 3);
  const std::string anchor = item["anchor"].get<std::string>();
  ASSERT_TRUE(anchor.rfind("source:9:", 0) == 0);
  ASSERT_EQ(anchor.size(), std::string("source:9:").size() + 64);

  // Same content with ASCII space instead of NBSP produces the exact same SHA-256 hash.
  const std::string src_space = "## 中文😀\n\n- [ ] Task One\n";
  ASSERT_EQ(CallParse(src_space)["lists"][0]["items"][0]["anchor"], anchor);

  // Diagnostics: duplicate ID, bad version, bad date.
  const std::string bad =
      "<!-- todo: {\"version\":2} -->\n"
      "## L\n"
      "<!-- todo-list: {\"id\":\"dup\"} -->\n"
      "- [ ] A\n"
      "  <!-- todo-item: {\"id\":\"dup\",\"due\":\"2026-02-30\"} -->\n";
  const json bad_doc = CallParse(bad);
  ASSERT_EQ(bad_doc["diagnostics"].size(), static_cast<size_t>(3));
  return 0;
}

int test_all_22_operations_and_archive() {
  std::string doc;
  const std::string ts = "2026-12-28T10:00:00.123Z";

  // 1. add_group
  json r = CallOp(doc, {{"op", "add_group"}, {"title", "Work"}, {"nowUtc", ts}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["changed"].get<bool>());
  const std::string g_work = r["createdKey"].get<std::string>();
  doc = r["content"].get<std::string>();

  // 2. rename_group (typing=true)
  r = CallOp(doc, {{"op", "rename_group"}, {"groupKey", g_work}, {"title", "Work 2"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["typing"].get<bool>());
  doc = r["content"].get<std::string>();

  // 3. add_list
  r = CallOp(doc, {{"op", "add_list"}, {"title", "Inbox"}, {"groupKey", g_work}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string l_inbox = r["createdKey"].get<std::string>();
  doc = r["content"].get<std::string>();

  // 4. rename_list
  r = CallOp(doc, {{"op", "rename_list"}, {"listKey", l_inbox}, {"title", "Sprint"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["typing"].get<bool>());
  doc = r["content"].get<std::string>();

  // 5. set_list_description
  r = CallOp(
      doc, {{"op", "set_list_description"}, {"listKey", l_inbox}, {"markdown", "Line 1\nLine 2"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["description"], "Line 1\nLine 2");
  doc = r["content"].get<std::string>();

  // 6. set_list_icon
  r = CallOp(doc, {{"op", "set_list_icon"}, {"listKey", l_inbox}, {"icon", "🚀"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["properties"]["icon"], "🚀");
  doc = r["content"].get<std::string>();

  // 7. add_task (selectKey set, createdAt uses millisecond UTC)
  r = CallOp(doc, {{"op", "add_task"},
                   {"listKey", l_inbox},
                   {"nowUtc", ts},
                   {"fields",
                    {{"title", "Ship vxcore"},
                     {"checked", false},
                     {"important", true},
                     {"due", "2026-12-31"},
                     {"tags", json::array({"Core", "core", "C++"})},
                     {"note", "First note"}}}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string t1 = r["createdKey"].get<std::string>();
  ASSERT_EQ(r["selectKey"], t1);
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["createdAt"], ts);
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["tags"], json::array({"Core", "C++"}));
  doc = r["content"].get<std::string>();

  // 8. update_task (typing=true for title-only; typing=false when checked changes)
  r = CallOp(doc, {{"op", "update_task"},
                   {"itemKey", t1},
                   {"nowUtc", ts},
                   {"fields",
                    {{"title", "Ship vxcore v2"},
                     {"checked", false},
                     {"important", true},
                     {"due", "2026-12-31"},
                     {"tags", json::array({"Core", "C++"})},
                     {"note", "First note"}}}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["typing"].get<bool>());
  doc = r["content"].get<std::string>();

  // 9. set_task_in_my_day
  r = CallOp(
      doc,
      {{"op", "set_task_in_my_day"}, {"itemKey", t1}, {"inMyDay", true}, {"today", "2026-12-28"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["myDay"], "2026-12-28");
  doc = r["content"].get<std::string>();

  // 10-14. steps: add_step, update_step, move_step, promote_step, remove_step
  r = CallOp(doc, {{"op", "add_step"}, {"itemKey", t1}, {"title", "Step A"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "add_step"}, {"itemKey", t1}, {"title", "Step B"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "update_step"},
                   {"itemKey", t1},
                   {"index", 0},
                   {"title", "Step A1"},
                   {"checked", false}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["typing"].get<bool>());
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "move_step"}, {"itemKey", t1}, {"from", 0}, {"to", 1}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["steps"][0]["title"], "Step B");
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "promote_step"}, {"itemKey", t1}, {"index", 0}, {"nowUtc", ts}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["selectKey"].get<std::string>().empty());
  ASSERT_EQ(r["document"]["lists"][0]["items"].size(), static_cast<size_t>(2));
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "remove_step"}, {"itemKey", t1}, {"index", 0}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["document"]["lists"][0]["items"][0]["steps"].empty());
  doc = r["content"].get<std::string>();

  // 15. duplicate_task
  r = CallOp(doc, {{"op", "duplicate_task"},
                   {"itemKey", t1},
                   {"copyTitle", "Ship vxcore v2 (copy)"},
                   {"nowUtc", ts}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string t_dup = r["createdKey"].get<std::string>();
  ASSERT_EQ(r["selectKey"], t_dup);
  doc = r["content"].get<std::string>();

  // 16. move_task
  r = CallOp(
      doc, {{"op", "move_task"}, {"itemKey", t_dup}, {"listKey", l_inbox}, {"beforeItemKey", t1}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["key"], t_dup);
  doc = r["content"].get<std::string>();

  // 17. remove_task (keyMap tombstone)
  r = CallOp(doc, {{"op", "remove_task"}, {"itemKey", t_dup}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["keyMap"][t_dup], "");
  doc = r["content"].get<std::string>();

  // 18. duplicate_list
  r = CallOp(doc, {{"op", "duplicate_list"},
                   {"listKey", l_inbox},
                   {"copyTitle", "Sprint (copy)"},
                   {"nowUtc", ts}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string l_copy = r["createdKey"].get<std::string>();
  doc = r["content"].get<std::string>();

  // 19. add second group + move_group
  r = CallOp(doc, {{"op", "add_group"}, {"title", "Personal"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string g_personal = r["createdKey"].get<std::string>();
  doc = r["content"].get<std::string>();
  r = CallOp(doc, {{"op", "move_group"}, {"groupKey", g_personal}, {"beforeGroupKey", g_work}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["groups"][0]["key"], g_personal);
  doc = r["content"].get<std::string>();

  // 20. move_list (sets expandGroupKey)
  r = CallOp(
      doc,
      {{"op", "move_list"}, {"listKey", l_copy}, {"groupKey", g_personal}, {"beforeListKey", ""}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["expandGroupKey"], g_personal);
  doc = r["content"].get<std::string>();

  // 21. remove_list
  r = CallOp(doc, {{"op", "remove_list"}, {"listKey", l_copy}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["keyMap"][l_copy], "");
  doc = r["content"].get<std::string>();

  // 22. ungroup_lists
  r = CallOp(doc, {{"op", "ungroup_lists"}, {"groupKey", g_work}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["keyMap"][g_work], "");
  doc = r["content"].get<std::string>();

  // Complete t1 and verify archive builder.
  r = CallOp(doc, {{"op", "update_task"},
                   {"itemKey", t1},
                   {"nowUtc", ts},
                   {"fields",
                    {{"title", "Ship vxcore v2"},
                     {"checked", true},
                     {"important", true},
                     {"due", "2026-12-31"},
                     {"myDay", "2026-12-28"},
                     {"tags", json::array({"Core", "C++"})},
                     {"note", "First note"}}}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_FALSE(r["typing"].get<bool>());
  doc = r["content"].get<std::string>();

  const json arch = CallArchive(doc);
  ASSERT_TRUE(arch["ok"].get<bool>());
  ASSERT_TRUE(arch["hasCompleted"].get<bool>());
  ASSERT_EQ(arch["keyMap"][t1], "");
  ASSERT_EQ(CallParse(arch["archiveContent"].get<std::string>())["lists"][0]["items"].size(),
            static_cast<size_t>(1));
  ASSERT_EQ(arch["document"]["lists"][0]["items"].size(), static_cast<size_t>(1));
  return 0;
}

int test_encode_metadata_and_quote() {
  char *out = nullptr;
  const std::string props = R"({"id":"a->b","big":9007199254740993})";
  ASSERT_EQ(vxcore_todo_encode_metadata("todo-item", props.data(), props.size(), &out), VXCORE_OK);
  ASSERT_NOT_NULL(out);
  const std::string comment(out);
  vxcore_string_free(out);
  ASSERT_TRUE(comment.find("\\u002d\\u003e") != std::string::npos);
  ASSERT_TRUE(comment.find("9007199254740993") != std::string::npos);

  const std::string md = "Line 1\r\n\r\nLine 3";
  ASSERT_EQ(vxcore_todo_quote_markdown(md.data(), md.size(), "  ", "\r\n", &out), VXCORE_OK);
  ASSERT_NOT_NULL(out);
  ASSERT_EQ(std::string(out), "  > Line 1\r\n  >\r\n  > Line 3\r\n");
  vxcore_string_free(out);
  return 0;
}

int test_crlf_endline_and_line_ending_preservation() {
  // Consecutive CRLF tasks must have non-overlapping inclusive endLine values.
  const std::string crlf_src = "## A\r\n- [ ] One\r\n- [ ] Two\r\n";
  const json parsed = CallParse(crlf_src);
  ASSERT_TRUE(parsed["diagnostics"].empty());
  ASSERT_EQ(parsed["lineEnding"].get<std::string>(), "\r\n");
  ASSERT_EQ(parsed["lists"][0]["line"].get<int>(), 1);
  ASSERT_EQ(parsed["lists"][0]["endLine"].get<int>(), 3);
  ASSERT_EQ(parsed["lists"][0]["items"][0]["line"].get<int>(), 2);
  ASSERT_EQ(parsed["lists"][0]["items"][0]["endLine"].get<int>(), 2);
  ASSERT_EQ(parsed["lists"][0]["items"][1]["line"].get<int>(), 3);
  ASSERT_EQ(parsed["lists"][0]["items"][1]["endLine"].get<int>(), 3);

  // Semantic metadata, note, and description edits preserve CRLF.
  const std::string item0_key = parsed["lists"][0]["items"][0]["key"].get<std::string>();
  const std::string list_key = parsed["lists"][0]["key"].get<std::string>();
  json r = CallOp(crlf_src, {{"op", "set_list_description"},
                             {"listKey", list_key},
                             {"markdown", "Desc line 1\nDesc line 2"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  std::string crlf_doc = r["content"].get<std::string>();
  for (size_t i = 0; i < crlf_doc.size(); ++i) {
    if (crlf_doc[i] == '\n') {
      ASSERT_TRUE(i > 0 && crlf_doc[i - 1] == '\r');
    }
  }

  // Bare-CR metadata replacement must preserve its '\r' terminator and not join lines.
  const std::string cr_src =
      "<!-- todo: {\"version\":1} -->\r\r## A\r<!-- todo-list: {\"id\":\"l1\"} -->\r\r"
      "- [ ] One\r  <!-- todo-item: {\"id\":\"t1\"} -->\r- [ ] Two\r";
  r = CallOp(cr_src, {{"op", "set_task_in_my_day"},
                      {"itemKey", "id:t1"},
                      {"inMyDay", true},
                      {"today", "2026-12-28"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["lists"][0]["items"].size(), static_cast<size_t>(2));
  ASSERT_EQ(r["content"].get<std::string>().find('\n'), std::string::npos);

  // Unterminated EOF metadata replacement stays unterminated.
  const std::string eof_src =
      "<!-- todo: {\"version\":1} -->\n\n## A\n<!-- todo-list: {\"id\":\"l1\"} -->\n\n"
      "- [ ] One\n  <!-- todo-item: {\"id\":\"t1\"} -->";
  r = CallOp(eof_src, {{"op", "set_task_in_my_day"},
                       {"itemKey", "id:t1"},
                       {"inMyDay", true},
                       {"today", "2026-12-28"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string eof_out = r["content"].get<std::string>();
  ASSERT_TRUE(!eof_out.empty() && eof_out.back() != '\n' && eof_out.back() != '\r');
  return 0;
}

int test_unicode_tags_nul_rejection_step_overflow_and_partial_update() {
  const std::string src =
      "<!-- todo: {\"version\":1} -->\n\n"
      "## Work\n<!-- todo-list: {\"id\":\"l1\"} -->\n\n"
      "- [x] Done task\n"
      "  <!-- todo-item: {\"id\":\"t1\",\"important\":true,\"due\":\"2026-12-31\","
      "\"myDay\":\"2026-12-28\",\"tags\":[\"Keep\"]} -->\n"
      "  > Existing note\n"
      "  - [ ] Step 0\n";

  // Partial update_task (title-only) must preserve existing checked/important/due/myDay/tags/note.
  json r = CallOp(
      src,
      {{"op", "update_task"}, {"itemKey", "id:t1"}, {"fields", {{"title", "Renamed done task"}}}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const json &updated_item = r["document"]["lists"][0]["items"][0];
  ASSERT_EQ(updated_item["title"].get<std::string>(), "Renamed done task");
  ASSERT_TRUE(updated_item["checked"].get<bool>());
  ASSERT_TRUE(updated_item["important"].get<bool>());
  ASSERT_EQ(updated_item["due"].get<std::string>(), "2026-12-31");
  ASSERT_EQ(updated_item["myDay"].get<std::string>(), "2026-12-28");
  ASSERT_EQ(updated_item["tags"].size(), static_cast<size_t>(1));
  ASSERT_EQ(updated_item["tags"][0].get<std::string>(), "Keep");
  ASSERT_EQ(updated_item["note"].get<std::string>(), "Existing note");

  // Unicode 16.0.0 C+S simple case-folding tag deduplication (Cyrillic, Greek final sigma,
  // Kelvin sign, capital sharp S U+1E9E -> U+00DF, Greek U+1F88 -> U+1F80, Cyrillic U+1C89 ->
  // U+1C8A), preserving first-occurrence spelling and order.
  r = CallOp(src, {{"op", "update_task"},
                   {"itemKey", "id:t1"},
                   {"fields",
                    {{"tags", json::array({"\xD0\xA0\xD0\xB0\xD0\xB1\xD0\xBE\xD1\x82\xD0\xB0",
                                           "\xD1\x80\xD0\xB0\xD0\xB1\xD0\xBE\xD1\x82\xD0\xB0",
                                           "\xCE\x9F\xCE\xA3", "\xCE\xBF\xCF\x82", "\xE2\x84\xAA",
                                           "k", "\xE1\xBA\x9E", "\xC3\x9F", "\xE1\xBE\x88",
                                           "\xE1\xBE\x80", "\xE1\xB2\x89", "\xE1\xB2\x8A"})}}}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const json &tags = r["document"]["lists"][0]["items"][0]["tags"];
  ASSERT_EQ(tags.size(), static_cast<size_t>(6));
  ASSERT_EQ(tags[0].get<std::string>(), "\xD0\xA0\xD0\xB0\xD0\xB1\xD0\xBE\xD1\x82\xD0\xB0");
  ASSERT_EQ(tags[1].get<std::string>(), "\xCE\x9F\xCE\xA3");
  ASSERT_EQ(tags[2].get<std::string>(), "\xE2\x84\xAA");
  ASSERT_EQ(tags[3].get<std::string>(), "\xE1\xBA\x9E");
  ASSERT_EQ(tags[4].get<std::string>(), "\xE1\xBE\x88");
  ASSERT_EQ(tags[5].get<std::string>(), "\xE1\xB2\x89");

  // JSON-escaped \u0000 in note/description/title must be rejected by the semantic ABI.
  for (const std::string &bad_op :
       {std::string(R"({"op":"update_task","itemKey":"id:t1","fields":{"note":"a\u0000b"}})"),
        std::string(R"({"op":"set_list_description","listKey":"id:l1","markdown":"x\u0000y"})"),
        std::string(R"({"op":"rename_list","listKey":"id:l1","title":"bad\u0000name"})")}) {
    char *out = nullptr;
    ASSERT_EQ(
        vxcore_todo_apply_operation(src.data(), src.size(), bad_op.data(), bad_op.size(), &out),
        VXCORE_OK);
    ASSERT_NOT_NULL(out);
    const json resp = json::parse(out);
    vxcore_string_free(out);
    ASSERT_FALSE(resp["ok"].get<bool>());
  }

  // Out-of-range 64-bit step index (2^32) must NOT narrow to 0 and touch step 0.
  r = CallOp(src, {{"op", "remove_step"}, {"itemKey", "id:t1"}, {"index", 4294967296LL}});
  ASSERT_FALSE(r["ok"].get<bool>());
  r = CallOp(src, {{"op", "promote_step"}, {"itemKey", "id:t1"}, {"index", 4294967296LL}});
  ASSERT_FALSE(r["ok"].get<bool>());
  r = CallOp(src, {{"op", "update_step"},
                   {"itemKey", "id:t1"},
                   {"index", 4294967296LL},
                   {"title", "Hacked"},
                   {"checked", true}});
  ASSERT_FALSE(r["ok"].get<bool>());
  r = CallOp(src, {{"op", "move_step"}, {"itemKey", "id:t1"}, {"from", 4294967296LL}, {"to", 0}});
  ASSERT_FALSE(r["ok"].get<bool>());

  // Parsed owner ID containing escaped NUL must fail validation with a diagnostic.
  const std::string bad_id_src =
      "<!-- todo: {\"version\":1} -->\n\n## A\n<!-- todo-list: {\"id\":\"a\\u0000b\"} -->\n";
  const json bad_parsed = CallParse(bad_id_src);
  ASSERT_FALSE(bad_parsed["diagnostics"].empty());
  // Parsed task tag containing escaped NUL must also fail validation with a diagnostic.
  const std::string bad_tag_src =
      "<!-- todo: {\"version\":1} -->\n\n## A\n- [ ] Task\n"
      "  <!-- todo-item: {\"id\":\"t1\",\"tags\":[\"a\\u0000b\"]} -->\n";
  const json bad_tag_parsed = CallParse(bad_tag_src);
  ASSERT_FALSE(bad_tag_parsed["diagnostics"].empty());

  // Moving a named group before an implicit Default group must materialize Default so its lists
  // are NOT reassigned to the moved group.
  const std::string move_before_implicit =
      "## Inbox\n- [ ] A\n\n# Work\n<!-- todo-group: {\"id\":\"work\"} -->\n\n## Projects\n";
  r = CallOp(move_before_implicit,
             {{"op", "move_group"}, {"groupKey", "id:work"}, {"beforeGroupKey", "default:"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_EQ(r["document"]["groups"].size(), static_cast<size_t>(2));
  ASSERT_EQ(r["document"]["groups"][0]["title"].get<std::string>(), "Work");
  ASSERT_EQ(r["document"]["groups"][1]["isDefault"].get<bool>(), true);
  ASSERT_EQ(r["document"]["lists"].size(), static_cast<size_t>(2));
  ASSERT_EQ(r["document"]["lists"][0]["title"].get<std::string>(), "Projects");
  ASSERT_EQ(r["document"]["lists"][0]["groupIndex"].get<int>(), 0);
  ASSERT_EQ(r["document"]["lists"][1]["title"].get<std::string>(), "Inbox");
  ASSERT_EQ(r["document"]["lists"][1]["groupIndex"].get<int>(), 1);

  // Mixed-ending relocation of a list with an ID-less child task must preserve synthetic keyMap.
  const std::string mixed_src =
      "<!-- todo: {\"version\":1} -->\r\n\r\n"
      "## First\r\n- [ ] One\r\n\r\n"
      "## Second\n- [ ] Two\n";
  const json mixed_parsed = CallParse(mixed_src);
  const std::string second_list_key = mixed_parsed["lists"][1]["key"].get<std::string>();
  const std::string first_list_key = mixed_parsed["lists"][0]["key"].get<std::string>();
  const std::string second_task_key =
      mixed_parsed["lists"][1]["items"][0]["key"].get<std::string>();
  r = CallOp(mixed_src, {{"op", "move_list"},
                         {"listKey", second_list_key},
                         {"groupKey", "default:"},
                         {"beforeListKey", first_list_key}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string remapped_task = r["keyMap"][second_task_key].get<std::string>();
  ASSERT_FALSE(remapped_task.empty());
  ASSERT_EQ(r["document"]["lists"][0]["items"][0]["key"].get<std::string>(), remapped_task);
  // Mixed-ending move_task must preserve the relocated LF task body verbatim (no LF -> CRLF
  // rewrite inside the moved task's note/steps).
  const std::string mixed_task_src =
      "<!-- todo: {\"version\":1} -->\r\n\r\n"
      "## A\r\n<!-- todo-list: {\"id\":\"la\"} -->\r\n\r\n"
      "- [ ] One\r\n  <!-- todo-item: {\"id\":\"t1\"} -->\r\n\r\n"
      "## B\r\n<!-- todo-list: {\"id\":\"lb\"} -->\r\n\r\n"
      "- [ ] Two\n  <!-- todo-item: {\"id\":\"t2\"} -->\n  > LF note\n  - [ ] LF step\n";
  const std::string expected_task_body =
      "- [ ] Two\n  <!-- todo-item: {\"id\":\"t2\"} -->\n  > LF note\n  - [ ] LF step\n";
  r = CallOp(mixed_task_src, {{"op", "move_task"}, {"itemKey", "id:t2"}, {"listKey", "id:la"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  ASSERT_TRUE(r["content"].get<std::string>().find(expected_task_body) != std::string::npos);

  // CRLF ungrouping without an existing Default group must not introduce bare LF.
  const std::string crlf_ungroup =
      "<!-- todo: {\"version\":1} -->\r\n\r\n"
      "# Work\r\n<!-- todo-group: {\"id\":\"w\"} -->\r\n\r\n"
      "## Tasks\r\n- [ ] Item\r\n";
  r = CallOp(crlf_ungroup, {{"op", "ungroup_lists"}, {"groupKey", "id:w"}});
  ASSERT_TRUE(r["ok"].get<bool>());
  const std::string ungrouped = r["content"].get<std::string>();
  for (size_t i = 0; i < ungrouped.size(); ++i) {
    if (ungrouped[i] == '\n') {
      ASSERT_TRUE(i > 0 && ungrouped[i - 1] == '\r');
    }
  }
  return 0;
}

}  // namespace

int main() {
  RUN_TEST(test_abi_guards);
  RUN_TEST(test_parse_diagnostics_and_unicode_anchors);
  RUN_TEST(test_all_22_operations_and_archive);
  RUN_TEST(test_encode_metadata_and_quote);
  RUN_TEST(test_crlf_endline_and_line_ending_preservation);
  RUN_TEST(test_unicode_tags_nul_rejection_step_overflow_and_partial_update);
  std::cout << "All todo tests passed" << std::endl;
  return 0;
}
