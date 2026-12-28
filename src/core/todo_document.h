#ifndef VXCORE_TODO_DOCUMENT_H
#define VXCORE_TODO_DOCUMENT_H

#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace vxcore {

struct TodoSourceRange {
  int start = -1;
  int end = -1;

  bool IsValid() const { return start >= 0 && end >= start; }
  int Length() const { return IsValid() ? end - start : 0; }
};

struct TodoSourceEdit {
  TodoSourceRange range;
  std::string expected;
  std::string replacement;
};

struct TodoDiagnostic {
  int line = 1;
  std::string code;
  std::string message;
};

struct TodoTaskFields {
  std::string title;
  bool checked = false;
  bool important = false;
  std::string due;     // YYYY-MM-DD or empty.
  std::string my_day;  // YYYY-MM-DD or empty.
  std::vector<std::string> tags;
  std::string note;
};

struct TodoStep {
  std::string title;
  bool checked = false;
  TodoSourceRange range;
  TodoSourceRange title_range;
  TodoSourceRange checkbox_range;
  std::string continuation_indent;
};

struct TodoItem {
  std::string key;
  std::string id;
  std::string anchor;
  std::string list_key;
  TodoTaskFields fields;
  std::string created_at;    // ISO 8601 string or empty.
  std::string completed_at;  // ISO 8601 string or empty.
  nlohmann::json properties = nlohmann::json::object();
  std::vector<TodoStep> steps;
  int line = 1;
  int end_line = 1;

  // Internal UTF-8 byte ranges.
  TodoSourceRange range;
  TodoSourceRange title_range;
  TodoSourceRange checkbox_range;
  TodoSourceRange metadata_range;
  TodoSourceRange note_range;
  std::vector<TodoSourceRange> comment_ranges;
  int metadata_insertion = -1;
  int note_insertion = -1;
  int step_insertion = -1;
  std::string continuation_indent;
};

struct TodoGroup {
  static constexpr const char *kDefaultTitle = "Default";

  std::string key;
  std::string id;
  std::string title;
  nlohmann::json properties = nlohmann::json::object();
  int first_list = 0;
  int list_count = 0;
  bool setext = false;
  bool implicit = false;
  bool is_default = false;
  int end_line = 1;
  int line = 1;

  // Internal UTF-8 byte ranges.
  TodoSourceRange range;
  TodoSourceRange heading_range;
  TodoSourceRange title_range;
  TodoSourceRange title_syntax_range;
  TodoSourceRange metadata_range;
  std::vector<TodoSourceRange> comment_ranges;
  int metadata_insertion = -1;
  int list_insertion = -1;
};

struct TodoList {
  std::string key;
  std::string id;
  std::string title;
  std::string description;
  nlohmann::json properties = nlohmann::json::object();
  std::vector<TodoItem> items;
  int group_index = -1;
  bool setext = false;
  int line = 1;
  int end_line = 1;

  // Internal UTF-8 byte ranges.
  TodoSourceRange range;
  TodoSourceRange heading_range;
  TodoSourceRange title_range;
  TodoSourceRange title_syntax_range;
  TodoSourceRange metadata_range;
  TodoSourceRange description_range;
  std::vector<TodoSourceRange> comment_ranges;
  int metadata_insertion = -1;
  int description_insertion = -1;
  int task_insertion = -1;
};

struct TodoDocument;

struct TodoOperationResult {
  bool ok = false;
  bool changed = false;
  std::string content;
  std::string created_key;
  std::string select_key;
  std::string expand_group_key;
  bool typing = false;
  std::unordered_map<std::string, std::string> key_map;
  nlohmann::json document_json;
  std::string error_code;
  std::string error_message;
  int diagnostic_line = 0;
  std::string diagnostic_code;
  std::string diagnostic_message;

  nlohmann::json ToJson() const;
};

struct TodoArchiveResult {
  bool ok = false;
  bool has_completed = false;
  std::string archive_content;
  std::string remaining_content;
  std::unordered_map<std::string, std::string> key_map;
  nlohmann::json document_json;
  std::string error_code;
  std::string error_message;

  nlohmann::json ToJson() const;
};

struct TodoDocument {
  std::string source;
  std::string line_ending = "\n";
  std::vector<TodoGroup> groups;
  std::vector<TodoList> lists;
  std::vector<TodoDiagnostic> diagnostics;
  nlohmann::json properties = nlohmann::json::object();

  // Internal UTF-8 byte ranges.
  TodoSourceRange metadata_range;
  std::vector<TodoSourceRange> comment_ranges;
  int metadata_insertion = 0;

  bool IsValid() const { return diagnostics.empty(); }
  int GetCompletedTaskCount() const;

  const TodoGroup *FindGroup(const std::string &key) const;
  const TodoGroup *DefaultGroup() const;
  const TodoGroup *GroupForList(const TodoList &list) const;
  const TodoList *FindList(const std::string &key) const;
  const TodoList *DefaultTaskList() const;
  const TodoItem *FindItem(const std::string &key, const TodoList **out_list = nullptr) const;
  const TodoItem *FindItemByAnchor(const std::string &anchor,
                                   const TodoList **out_list = nullptr) const;

  std::string Text(const TodoSourceRange &range) const;
  int LineAt(int byte_pos) const;
  TodoSourceEdit Edit(const TodoSourceRange &range, const std::string &replacement) const;
  TodoSourceEdit TitleEdit(const TodoGroup &group, const std::string &title) const;
  TodoSourceEdit TitleEdit(const TodoList &list, const std::string &title) const;
  TodoSourceEdit TitleEdit(const TodoItem &item, const std::string &title) const;
  TodoSourceEdit TitleEdit(const TodoStep &step, const std::string &title) const;

  nlohmann::json ToJson() const;

  static TodoDocument Parse(const std::string &source);
  static std::string EncodeMetadata(const std::string &kind, const nlohmann::json &properties);
  static std::string QuoteMarkdown(const std::string &markdown, const std::string &indent = "",
                                   const std::string &line_ending = "\n");
  static bool ApplyEdits(const std::string &source, const std::vector<TodoSourceEdit> &edits,
                         std::string &out_result, std::string *out_error_code = nullptr,
                         std::string *out_error = nullptr);
  static TodoOperationResult ApplyOperation(const std::string &source, const nlohmann::json &op);
  static TodoArchiveResult BuildCompletedTaskArchive(const std::string &source);
};

}  // namespace vxcore

#endif  // VXCORE_TODO_DOCUMENT_H
