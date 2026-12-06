#include <sqlite3.h>

#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

#include "test_utils.h"
#include "vxcore/vxcore.h"

namespace {
using Json = nlohmann::json;
std::string Text(VxCoreUtf8View text) { return std::string(text.data ? text.data : "", text.size); }
std::string Bytes(const std::string &path) {
  std::ifstream input(utf8_to_fs_path(path), std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
Json ReadJson(const std::string &path) { return Json::parse(Bytes(path)); }

struct Fixture {
  VxCoreContextHandle context = nullptr;
  std::map<std::string, std::string> roots;
  explicit Fixture() { vxcore_context_create(nullptr, &context); }
  ~Fixture() {
    if (context) {
      for (const auto &entry : roots) vxcore_notebook_close(context, entry.first.c_str());
      vxcore_context_destroy(context);
    }
    for (const auto &entry : roots) cleanup_test_dir(entry.second);
  }
  std::string Notebook(const std::string &name, VxCoreNotebookType type = VXCORE_NOTEBOOK_BUNDLED) {
    const auto root = get_test_path("note_links_" + name);
    cleanup_test_dir(root);
    char *id = nullptr;
    if (vxcore_notebook_create(context, root.c_str(), "{\"name\":\"Links\"}", type, &id) !=
        VXCORE_OK)
      return {};
    const std::string result = id;
    vxcore_string_free(id);
    roots.emplace(result, root);
    return result;
  }
  std::string File(const std::string &notebook, const std::string &name, const std::string &body,
                   const std::string &parent = ".") {
    char *id = nullptr;
    if (parent != ".") {
      if (vxcore_folder_create_path(context, notebook.c_str(), parent.c_str(), &id) != VXCORE_OK)
        return {};
      vxcore_string_free(id);
      id = nullptr;
    }
    if (vxcore_file_create(context, notebook.c_str(), parent.c_str(), name.c_str(), &id) !=
        VXCORE_OK)
      return {};
    const std::string result = id;
    vxcore_string_free(id);
    write_file(roots.at(notebook) + "/" + (parent == "." ? "" : parent + "/") + name, body);
    return result;
  }
  std::string Config(const std::string &notebook, const std::string &parent = ".") const {
    return roots.at(notebook) + "/vx_notebook/contents/" + (parent == "." ? "" : parent + "/") +
           "vx.json";
  }
  void Metadata(const std::string &notebook, const std::string &id, const Json &metadata,
                const std::string &parent = ".") {
    auto config = ReadJson(Config(notebook, parent));
    for (auto &file : config["files"])
      if (file["id"] == id) file["metadata"] = metadata;
    write_file(Config(notebook, parent), config.dump(2));
  }
  Json Metadata(const std::string &notebook, const std::string &id,
                const std::string &parent = ".") const {
    const auto config = ReadJson(Config(notebook, parent));
    for (const auto &file : config["files"])
      if (file["id"] == id) return file.value("metadata", Json::object());
    return nullptr;
  }
};

int ParseEffectiveDefinitions() {
  const std::string text =
      "\xef\xbb\xbf# 标题\r\n\r\n"
      "[全][r] ![图][r] [r][] [r]\r\n\r\n"
      "> [r]: <target%20name.md#part> \"title\"\r\n\r\n"
      "[r]: shadow.md\r\n[unused]: never.md\r\n"
      "[other]: target%20name.md#part\r\n\r\n[separate][other]\r\n\r\n"
      "`[code](code.md)` <a href=\"html.md\">html</a> [[wiki]]\r\n";
  VxCoreNoteLinkParseResult *owner = nullptr;
  ASSERT_EQ(vxcore_note_links_parse(text.data(), text.size(), &owner), VXCORE_OK);
  const auto *view = vxcore_note_link_parse_result_view(owner);
  ASSERT_NOT_NULL(view);
  ASSERT_EQ(view->count, size_t(5));
  const auto definition = text.find("<target%20name.md#part>");
  for (size_t i = 0; i < 4; ++i) {
    const auto &span = view->spans[i];
    ASSERT_TRUE(span.is_reference);
    ASSERT_EQ(Text(span.url), "target%20name.md#part");
    ASSERT_EQ(span.destination_start, definition);
    ASSERT_EQ(text.substr(span.destination_start, span.destination_end - span.destination_start),
              "<target%20name.md#part>");
    ASSERT_TRUE(span.source_start < span.source_end && span.source_end <= text.size());
  }
  ASSERT_FALSE(view->spans[0].is_image);
  ASSERT_TRUE(view->spans[1].is_image);
  ASSERT_NE(view->spans[4].destination_start, definition);
  // One raw definition edit affects four uses, not the unused/shadowed definitions.
  auto repaired = text;
  repaired.replace(definition, std::string("<target%20name.md#part>").size(), "<new.md#part>");
  ASSERT_TRUE(repaired.find("[r]: shadow.md") != std::string::npos);
  ASSERT_TRUE(repaired.find("[unused]: never.md") != std::string::npos);
  ASSERT_TRUE(repaired.find("[other]: target%20name.md#part") != std::string::npos);
  vxcore_note_link_parse_result_free(owner);
  ASSERT_NULL(vxcore_note_link_parse_result_view(nullptr));
  vxcore_note_link_parse_result_free(nullptr);
  return 0;
}

int ParseInlineEscapesAndContainers() {
  const std::string text =
      "\xef\xbb\xbf> - [é😀](<A&amp;B%20C.md#片段> \"title\")\r\n"
      ">   [escape](a\\(b\\).md)\r\n\r\n"
      "[empty]() ![image](picture.png)\r\n";
  VxCoreNoteLinkParseResult *owner = nullptr;
  ASSERT_EQ(vxcore_note_links_parse(text.data(), text.size(), &owner), VXCORE_OK);
  const auto *view = vxcore_note_link_parse_result_view(owner);
  ASSERT_EQ(view->count, size_t(4));
  ASSERT_EQ(Text(view->spans[0].url), "A&B%20C.md#片段");
  ASSERT_EQ(text.substr(view->spans[0].destination_start,
                        view->spans[0].destination_end - view->spans[0].destination_start),
            "<A&amp;B%20C.md#片段>");
  ASSERT_EQ(Text(view->spans[1].url), "a(b).md");
  ASSERT_EQ(text.substr(view->spans[1].destination_start,
                        view->spans[1].destination_end - view->spans[1].destination_start),
            "a\\(b\\).md");
  ASSERT_EQ(view->spans[2].destination_start, size_t(-1));
  ASSERT_TRUE(view->spans[3].is_image);
  vxcore_note_link_parse_result_free(owner);
  owner = reinterpret_cast<VxCoreNoteLinkParseResult *>(1);
  ASSERT_EQ(vxcore_note_links_parse(nullptr, 3, &owner), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(owner);
  return 0;
}

int RefreshPreservesTruthAndRebuilds() {
  Fixture f;
  ASSERT_NOT_NULL(f.context);
  const auto nb = f.Notebook("truth");
  ASSERT_FALSE(nb.empty());
  const auto target = f.File(nb, "target name.md", "target");
  const auto replacement = f.File(nb, "missing.md", "different identity");
  const std::string missing_id = "550e8400-e29b-41d4-a716-446655440000";
  const std::string body =
      "[one](target%20name.md#part) [again](target%20name.md#part)\n"
      "[old](missing.md) ![image](missing.md) [web](https://example.com/) [anchor](#here)\n"
      "`[code](missing.md)` <a href=\"missing.md\">html</a>\n";
  const auto source = f.File(nb, "source.md", body);
  ASSERT_FALSE(source.empty());
  const Json baseline = {
      {"color", "blue"},
      {"unknown", {{"nested", Json::array({1, 2})}}},
      {"links",
       Json::array({{{"url", "missing.md"}, {"targetId", missing_id}, {"futureField", 42}}})}};
  f.Metadata(nb, source, baseline);
  VxCoreNoteLinkRefreshResult *refresh = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &refresh), VXCORE_OK);
  ASSERT_NOT_NULL(refresh);
  bool changed = false;
  for (size_t i = 0; i < vxcore_note_link_refresh_result_view(refresh)->count; ++i) {
    const auto &entry = vxcore_note_link_refresh_result_view(refresh)->entries[i];
    ASSERT_EQ(entry.error, VXCORE_OK);
    if (Text(entry.source_id) == source) {
      changed = entry.changed;
      ASSERT_EQ(entry.unavailable_count, size_t(1));
    }
  }
  ASSERT_TRUE(changed);
  vxcore_note_link_refresh_result_free(refresh);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), body);
  const auto registered = f.Metadata(nb, source);
  ASSERT_EQ(registered["unknown"], baseline["unknown"]);
  ASSERT_EQ(registered["color"], "blue");
  ASSERT_EQ(registered["links"].size(), size_t(2));
  ASSERT_EQ(registered["links"][1]["targetId"], missing_id);
  ASSERT_NE(registered["links"][1]["targetId"], replacement);
  ASSERT_EQ(registered["links"][1]["futureField"], 42);

  VxCoreNoteLinkQueryResult *outgoing = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &outgoing), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(outgoing)->count, size_t(2));
  vxcore_note_link_query_result_free(outgoing);
  VxCoreNoteLinkQueryResult *incoming = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, target.c_str(), true, &incoming), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(incoming)->count, size_t(1));
  ASSERT_EQ(Text(vxcore_note_link_query_result_view(incoming)->edges[0].source_id), source);
  vxcore_note_link_query_result_free(incoming);

  ASSERT_EQ(vxcore_node_rename(f.context, nb.c_str(), "target name.md", "renamed.md"), VXCORE_OK);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), body);
  ASSERT_EQ(f.Metadata(nb, source), registered);
  VxCoreNoteLinkLocation *location = nullptr;
  ASSERT_EQ(vxcore_note_links_resolve(f.context, target.c_str(), &location), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_location_view(location)->status, VXCORE_NOTE_LINK_UNIQUE);
  ASSERT_EQ(Text(vxcore_note_link_location_view(location)->path), "renamed.md");
  vxcore_note_link_location_free(location);

  // Rebuilding must not scan this now unrelated body or invent bindings for it.
  write_file(f.roots.at(nb) + "/source.md", "body externally changed; no links\n");
  ASSERT_EQ(vxcore_notebook_rebuild_cache(f.context, nb.c_str()), VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &outgoing), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(outgoing)->count, size_t(2));
  vxcore_note_link_query_result_free(outgoing);
  ASSERT_EQ(f.Metadata(nb, source), registered);
  // Explicit reconciliation, unlike rebuild/open, may remove the last occurrence.
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &refresh), VXCORE_OK);
  const auto *removed = vxcore_note_link_refresh_result_view(refresh);
  bool source_changed = false;
  for (size_t i = 0; i < removed->count; ++i) {
    ASSERT_EQ(removed->entries[i].error, VXCORE_OK);
    if (Text(removed->entries[i].source_id) == source) source_changed = removed->entries[i].changed;
  }
  ASSERT_TRUE(source_changed);
  vxcore_note_link_refresh_result_free(refresh);
  VxCoreNoteLinkBindings *bindings = nullptr;
  ASSERT_EQ(
      vxcore_note_links_get_bindings(f.context, nb.c_str(), "source.md", source.c_str(), &bindings),
      VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_bindings_view(bindings)->count, size_t(0));
  vxcore_note_link_bindings_free(bindings);
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &outgoing), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(outgoing)->count, size_t(0));
  vxcore_note_link_query_result_free(outgoing);
  ASSERT_EQ(f.Metadata(nb, source)["unknown"], baseline["unknown"]);
  return 0;
}

int InvalidBindingsAndSourceIdentityFailClosed() {
  Fixture f;
  const auto nb = f.Notebook("invalid");
  const auto source = f.File(nb, "source.md", "[x](target.md)");
  const auto target = f.File(nb, "target.md", "target");
  const Json invalid = {{"untouched", 7},
                        {"links", Json::array({{{"url", "target.md"}, {"targetId", target}},
                                               {{"url", "target.md"}, {"targetId", source}}})}};
  f.Metadata(nb, source, invalid);
  const auto before = Bytes(f.Config(nb));
  VxCoreNoteLinkBindings *bindings = reinterpret_cast<VxCoreNoteLinkBindings *>(1);
  ASSERT_EQ(
      vxcore_note_links_get_bindings(f.context, nb.c_str(), "source.md", source.c_str(), &bindings),
      VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(bindings);
  ASSERT_EQ(
      vxcore_note_links_get_bindings(f.context, nb.c_str(), "source.md", target.c_str(), &bindings),
      VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(bindings);
  VxCoreNoteLinkRefreshResult *refresh = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &refresh), VXCORE_OK);
  bool rejected = false;
  const auto *view = vxcore_note_link_refresh_result_view(refresh);
  for (size_t i = 0; i < view->count; ++i)
    if (Text(view->entries[i].source_id) == source)
      rejected = view->entries[i].error == VXCORE_ERR_INVALID_STATE;
  ASSERT_TRUE(rejected);
  ASSERT_EQ(Bytes(f.Config(nb)), before);
  vxcore_note_link_refresh_result_free(refresh);
  return 0;
}

int InventoryFindsUncachedAndCrossTypeDuplicates() {
  Fixture f;
  const auto a = f.Notebook("identity_a");
  const auto b = f.Notebook("identity_b");
  const auto target = f.File(a, "target.md", "one");
  const auto clone = f.File(b, "clone.md", "two");
  auto config = ReadJson(f.Config(b));
  config["files"][0]["id"] = target;  // Deliberately edited out-of-band in vx.json.
  write_file(f.Config(b), config.dump(2));
  // After rebuild (or on a cold DB), DB-first resolution detects the duplicate.
  ASSERT_EQ(vxcore_notebook_rebuild_cache(f.context, b.c_str()), VXCORE_OK);
  VxCoreNoteLinkLocation *location = nullptr;
  ASSERT_EQ(vxcore_note_links_resolve(f.context, target.c_str(), &location), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_location_view(location)->status, VXCORE_NOTE_LINK_AMBIGUOUS);
  vxcore_note_link_location_free(location);
  char *notebook_id = nullptr, *path = nullptr;
  ASSERT_EQ(vxcore_node_resolve_by_id(f.context, target.c_str(), &notebook_id, &path),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(notebook_id);
  ASSERT_NULL(path);
  config["files"][0]["id"] = clone;
  config["id"] = target;  // Root-folder/file collisions use the same namespace.
  write_file(f.Config(b), config.dump(2));
  ASSERT_EQ(vxcore_notebook_rebuild_cache(f.context, b.c_str()), VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_resolve(f.context, target.c_str(), &location), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_location_view(location)->status, VXCORE_NOTE_LINK_AMBIGUOUS);
  vxcore_note_link_location_free(location);
  return 0;
}

int SingleFileSyncIgnoresUnrelatedMalformedFolder() {
  Fixture f;
  const auto nb = f.Notebook("targeted_sync");
  const auto target = f.File(nb, "target.md", "target");
  const auto source = f.File(nb, "source.md", "[x](target.md)\n");
  // Create an unrelated folder with a malformed vx.json (trailing space name).
  ASSERT_FALSE(f.File(nb, "other.md", "other", "unrelated").empty());
  auto bad_cfg = ReadJson(f.Config(nb, "unrelated"));
  bad_cfg["files"][0]["name"] = "legacy trailing space ";
  write_file(f.Config(nb, "unrelated"), bad_cfg.dump(2));

  // Targeted sync of source.md must succeed without touching unrelated/vx.json.
  const std::string body = "[x](target.md)\n";
  int changed = 0;
  ASSERT_EQ(vxcore_note_links_sync_file(f.context, nb.c_str(), "source.md", source.c_str(),
                                        body.data(), body.size(), "[]", 0, &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 1);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["targetId"], target);

  // Second sync with identical bindings is a zero-write no-op.
  const auto config_before = Bytes(f.Config(nb));
  changed = 1;
  ASSERT_EQ(vxcore_note_links_sync_file(f.context, nb.c_str(), "source.md", source.c_str(),
                                        body.data(), body.size(), "[]", 0, &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 0);
  ASSERT_EQ(Bytes(f.Config(nb)), config_before);

  // If DB write-through fails during single-file sync, vx.json still commits
  // best-effort, and subsequent DB-only Query explicitly reports VXCORE_ERR_DATABASE
  // so the caller can prompt the user to rebuild the DB from JSON metadata.
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(f.context, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto db_path = std::string(local) + "/notebooks/" + nb + "/metadata.db";
  vxcore_string_free(local);
  sqlite3 *raw_db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &raw_db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw_db, sqlite3_close);
  ASSERT_EQ(sqlite3_exec(raw_db,
                         "CREATE TRIGGER fail_sync_links BEFORE INSERT ON file_links BEGIN "
                         "SELECT RAISE(FAIL,'forced'); END;",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  const std::string body2 = "[y](target.md#s2)\n";
  changed = 0;
  ASSERT_EQ(vxcore_note_links_sync_file(f.context, nb.c_str(), "source.md", source.c_str(),
                                        body2.data(), body2.size(), "[]", 1, &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 1);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["url"], "target.md#s2");
  VxCoreNoteLinkQueryResult *q = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &q), VXCORE_ERR_DATABASE);
  ASSERT_NULL(q);
  return 0;
}

int RefreshDefersDirtyAndRejectsChangedConfig() {
  Fixture f;
  const auto nb = f.Notebook("refresh_guards");
  const auto target = f.File(nb, "target.md", "target");
  const auto source = f.File(nb, "source.md", "[target](target.md)");
  const char *deferred[] = {source.c_str()};
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), deferred, 1, &result), VXCORE_OK);
  bool deferred_seen = false;
  const auto *view = vxcore_note_link_refresh_result_view(result);
  for (size_t i = 0; i < view->count; ++i)
    if (Text(view->entries[i].source_id) == source) deferred_seen = view->entries[i].deferred;
  ASSERT_TRUE(deferred_seen);
  ASSERT_FALSE(f.Metadata(nb, source).contains("links"));
  vxcore_note_link_refresh_result_free(result);

  VxCoreNoteLinkRefreshHandle handle = nullptr;
  ASSERT_EQ(vxcore_note_links_prepare_refresh(f.context, nb.c_str(), nullptr, 0, &handle),
            VXCORE_OK);
  f.Metadata(nb, source, Json{{"external", "edit"}});
  const auto before = Bytes(f.Config(nb));
  ASSERT_EQ(vxcore_note_links_execute_refresh(handle), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_note_links_complete_refresh(f.context, handle, &result),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result);
  ASSERT_EQ(Bytes(f.Config(nb)), before);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), "[target](target.md)");
  vxcore_note_links_free_refresh(handle);
  ASSERT_FALSE(target.empty());
  return 0;
}

int RefreshPreservesRawConfigAndBodyPreconditions() {
  Fixture f;
  const auto nb = f.Notebook("refresh_raw_snapshots");
  const auto target = f.File(nb, "target.md", "target");
  const std::string first_body =
      "\xef\xbb\xbf[one](target.md)\r\n\x1a\r\n[after](target.md#after)\r\n";
  const std::string second_body = "[two](target.md)\r\n";
  const auto first = f.File(nb, "first.md", first_body);
  const auto second = f.File(nb, "second.md", second_body);
  const auto lf_config = ReadJson(f.Config(nb)).dump(2);
  std::string crlf_config;
  for (char byte : lf_config) {
    if (byte == '\n') crlf_config.push_back('\r');
    crlf_config.push_back(byte);
  }
  write_file(f.Config(nb), crlf_config);
  VxCoreNoteLinkRefreshHandle handle = nullptr;
  ASSERT_EQ(vxcore_note_links_prepare_refresh(f.context, nb.c_str(), nullptr, 0, &handle),
            VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_execute_refresh(handle), VXCORE_OK);
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_complete_refresh(f.context, handle, &result), VXCORE_OK);
  const auto *view = vxcore_note_link_refresh_result_view(result);
  size_t changed = 0;
  for (size_t i = 0; i < view->count; ++i) {
    ASSERT_EQ(view->entries[i].error, VXCORE_OK);
    if (view->entries[i].changed) ++changed;
  }
  ASSERT_EQ(changed, size_t(2));
  vxcore_note_link_refresh_result_free(result);
  vxcore_note_links_free_refresh(handle);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/first.md"), first_body);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/second.md"), second_body);
  ASSERT_EQ(f.Metadata(nb, first)["links"].size(), size_t(2));
  ASSERT_EQ(f.Metadata(nb, second)["links"][0]["targetId"], target);

  // Even a formatting-only external config edit invalidates the exact admitted
  // precondition; parsing to the same metadata must not authorize replacement.
  auto current = ReadJson(f.Config(nb));
  const auto compact = current.dump();
  write_file(f.Config(nb), compact);
  ASSERT_EQ(vxcore_note_links_prepare_refresh(f.context, nb.c_str(), nullptr, 0, &handle),
            VXCORE_OK);
  const auto externally_formatted = current.dump(4);
  write_file(f.Config(nb), externally_formatted);
  ASSERT_EQ(vxcore_note_links_execute_refresh(handle), VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_complete_refresh(f.context, handle, &result), VXCORE_OK);
  view = vxcore_note_link_refresh_result_view(result);
  ASSERT_EQ(view->count, size_t(3));
  for (size_t i = 0; i < view->count; ++i) {
    ASSERT_EQ(view->entries[i].error, VXCORE_ERR_INVALID_STATE);
    ASSERT_FALSE(view->entries[i].changed);
  }
  ASSERT_EQ(Bytes(f.Config(nb)), externally_formatted);
  vxcore_note_link_refresh_result_free(result);
  vxcore_note_links_free_refresh(handle);
  return 0;
}

int RefreshDecodesWithoutReencodingBodies() {
  Fixture f;
  const auto nb = f.Notebook("codec");
  const auto target = f.File(nb, "target.md", "target");
  const std::string ascii = "[target](target.md)\r\n";
  std::string utf16("\xff\xfe", 2);
  for (char c : ascii) {
    utf16.push_back(c);
    utf16.push_back('\0');
  }
  const auto source = f.File(nb, "utf16.md", utf16);
  const auto chinese_target = f.File(nb, "中.md", "target");
  const std::string gb_body = "[x](\xd6\xd0.md)\r\n";
  const auto gb_source = f.File(nb, "gb.md", gb_body);
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &result), VXCORE_OK);
  vxcore_note_link_refresh_result_free(result);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/utf16.md"), utf16);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/gb.md"), gb_body);
  ASSERT_EQ(f.Metadata(nb, gb_source)["links"][0]["targetId"], chinese_target);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["targetId"], target);
  // Malformed UTF-16 must not fall back and erase an established binding.
  write_file(f.roots.at(nb) + "/utf16.md", std::string("\xff\xfe\x00\xd8", 4));
  const auto before = f.Metadata(nb, source);
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &result), VXCORE_OK);
  vxcore_note_link_refresh_result_free(result);
  ASSERT_EQ(f.Metadata(nb, source), before);
  return 0;
}

int PairedSaveRegistersAndViewsOwnTheirLifetime() {
  Fixture f;
  const auto nb = f.Notebook("paired");
  const auto target = f.File(nb, "target.md", "target");
  const auto source = f.File(nb, "source.md", "");
  char *buffer = nullptr;
  ASSERT_EQ(vxcore_buffer_open(f.context, nb.c_str(), "source.md", &buffer), VXCORE_OK);
  const std::string body = "[target](target.md)\n";
  VxCoreBufferSaveHandle save = nullptr;
  ASSERT_EQ(vxcore_buffer_prepare_note_link_save(f.context, buffer, body.data(), body.size(),
                                                 body.data(), body.size(), "[]", "[]", &save),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(save), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_complete_save(f.context, buffer, save), VXCORE_OK);
  vxcore_buffer_save_free(save);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), body);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["targetId"], target);
  VxCoreNoteLinkBindings *bindings = nullptr;
  ASSERT_EQ(
      vxcore_note_links_get_bindings(f.context, nb.c_str(), "source.md", source.c_str(), &bindings),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(f.context, buffer), VXCORE_OK);
  vxcore_string_free(buffer);
  ASSERT_EQ(vxcore_notebook_close(f.context, nb.c_str()), VXCORE_OK);
  // Explicit close removes the disposable DB. Rebuilding the DB after reopen reconstructs edges from vx.json.
  char *reopened = nullptr;
  ASSERT_EQ(vxcore_notebook_open(f.context, f.roots.at(nb).c_str(), &reopened), VXCORE_OK);
  ASSERT_EQ(std::string(reopened), nb);
  vxcore_string_free(reopened);
  ASSERT_EQ(vxcore_notebook_rebuild_cache(f.context, nb.c_str()), VXCORE_OK);
  VxCoreNoteLinkQueryResult *query = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, target.c_str(), true, &query), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(query)->count, size_t(1));
  vxcore_note_link_query_result_free(query);
  ASSERT_EQ(vxcore_notebook_close(f.context, nb.c_str()), VXCORE_OK);
  vxcore_context_destroy(f.context);
  f.context = nullptr;
  ASSERT_EQ(vxcore_note_link_bindings_view(bindings)->count, size_t(1));
  ASSERT_EQ(Text(vxcore_note_link_bindings_view(bindings)->bindings[0].target_id), target);
  vxcore_note_link_bindings_free(bindings);
  return 0;
}

int ProtectionErasesOnlyOutgoingMetadata() {
  Fixture f;
  const auto nb = f.Notebook("protect");
  const auto source = f.File(nb, "source.md", "");
  const auto target = f.File(nb, "target.md", "target");
  const Json metadata = {{"unknown", {{"kept", true}}},
                         {"links", Json::array({{{"url", "target.md"}, {"targetId", target}}})}};
  f.Metadata(nb, source, metadata);
  ASSERT_EQ(vxcore_notebook_rebuild_cache(f.context, nb.c_str()), VXCORE_OK);
  VxCoreEncryptionSetupHandle setup = nullptr;
  const std::string password = "note-link-protection-test";
  ASSERT_EQ(vxcore_encryption_prepare_notebook(f.context, nb.c_str(), nullptr, password.data(),
                                               password.size(), &setup),
            VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_commit_notebook(f.context, setup), VXCORE_OK);
  vxcore_encryption_free_setup(f.context, setup);
  char *encrypted_path = nullptr;
  ASSERT_EQ(
      vxcore_encryption_protect_note(
          f.context, nb.c_str(), "source.md", "", 0,
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", &encrypted_path),
      VXCORE_OK);
  ASSERT_EQ(std::string(encrypted_path), "source.md.vne");
  vxcore_string_free(encrypted_path);
  const auto protected_metadata = f.Metadata(nb, source);
  ASSERT_FALSE(protected_metadata.contains("links"));
  ASSERT_EQ(protected_metadata["unknown"], metadata["unknown"]);
  ASSERT_EQ(protected_metadata["encrypted"], true);
  VxCoreNoteLinkQueryResult *query = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &query), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(query)->count, size_t(0));
  vxcore_note_link_query_result_free(query);
  VxCoreNoteLinkBindings *bindings = nullptr;
  ASSERT_EQ(vxcore_note_links_get_bindings(f.context, nb.c_str(), "source.md.vne", source.c_str(),
                                           &bindings),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(bindings);
  const auto referring = f.File(nb, "referring.md", "[protected](source.md.vne)");
  const auto encrypted_bytes = Bytes(f.roots.at(nb) + "/source.md.vne");
  VxCoreNoteLinkRefreshResult *refresh = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &refresh), VXCORE_OK);
  vxcore_note_link_refresh_result_free(refresh);
  ASSERT_EQ(f.Metadata(nb, referring)["links"][0]["targetId"], source);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md.vne"), encrypted_bytes);
  ASSERT_FALSE(f.Metadata(nb, source).contains("links"));
  return 0;
}

int SameNotebookCopiesRemapOnlyInternalTargets() {
  Fixture f;
  const auto nb = f.Notebook("same_notebook");
  const auto external = f.File(nb, "external.md", "outside");
  const auto source =
      f.File(nb, "source.md", "[inside](target.md) [outside](../external.md)\n", "Original");
  char *target_raw = nullptr;
  ASSERT_EQ(vxcore_file_create(f.context, nb.c_str(), "Original", "target.md", &target_raw),
            VXCORE_OK);
  const std::string target = target_raw;
  vxcore_string_free(target_raw);
  f.Metadata(nb, source,
             Json{{"links", Json::array({{{"url", "target.md"}, {"targetId", target}},
                                         {{"url", "../external.md"}, {"targetId", external}}})}},
             "Original");
  char *copied_id = nullptr;
  ASSERT_EQ(vxcore_node_copy(f.context, nb.c_str(), "Original", ".", "Copied", &copied_id),
            VXCORE_OK);
  vxcore_string_free(copied_id);
  const auto copied = ReadJson(f.Config(nb, "Copied"));
  std::string copied_source, copied_target;
  for (const auto &file : copied["files"]) {
    if (file["name"] == "source.md") copied_source = file["id"].get<std::string>();
    if (file["name"] == "target.md") copied_target = file["id"].get<std::string>();
  }
  ASSERT_FALSE(copied_source.empty());
  ASSERT_FALSE(copied_target.empty());
  ASSERT_NE(copied_source, source);
  ASSERT_NE(copied_target, target);
  const auto links = std::as_const(f).Metadata(nb, copied_source, "Copied")["links"];
  std::map<std::string, std::string> copied_bindings;
  for (const auto &binding : links)
    ASSERT_TRUE(copied_bindings
                    .emplace(binding.at("url").get<std::string>(),
                             binding.at("targetId").get<std::string>())
                    .second);
  ASSERT_EQ(copied_bindings.size(), size_t(2));
  ASSERT_EQ(copied_bindings.at("target.md"), copied_target);
  ASSERT_EQ(copied_bindings.at("../external.md"), external);
  const auto before = Bytes(f.roots.at(nb) + "/Copied/source.md");
  ASSERT_EQ(before, Bytes(f.roots.at(nb) + "/Original/source.md"));
  ASSERT_EQ(vxcore_node_move(f.context, nb.c_str(), "Copied/source.md", "."), VXCORE_OK);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), before);
  ASSERT_EQ(f.Metadata(nb, copied_source)["links"], links);
  // A source move must never move an indexed relative-link target as an asset.
  ASSERT_TRUE(path_exists(f.roots.at(nb) + "/Copied/target.md"));
  ASSERT_FALSE(path_exists(f.roots.at(nb) + "/target.md"));
  VxCoreNoteLinkLocation *location = nullptr;
  ASSERT_EQ(vxcore_note_links_resolve(f.context, copied_source.c_str(), &location), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_location_view(location)->status, VXCORE_NOTE_LINK_UNIQUE);
  ASSERT_EQ(Text(vxcore_note_link_location_view(location)->path), "source.md");
  vxcore_note_link_location_free(location);
  return 0;
}

int CacheFailureCannotRevokeAuthoritativeRefresh() {
  Fixture f;
  const auto nb = f.Notebook("cache_failure");
  const auto target = f.File(nb, "target.md", "target");
  const std::string body = "[x](target.md)";
  const auto source = f.File(nb, "source.md", body);
  auto config = ReadJson(f.Config(nb));
  for (auto &file : config["files"]) {
    if (file["id"] == source) {
      file["tags"] = Json::array({"kept-tag"});
      file["attachments"] = Json::array({"diagram.png"});
    }
  }
  write_file(f.Config(nb), config.dump(2));
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(f.context, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto database_path = std::string(local) + "/notebooks/" + nb + "/metadata.db";
  vxcore_string_free(local);
  sqlite3 *raw_db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(database_path.c_str(), &raw_db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw_db, sqlite3_close);
  ASSERT_EQ(sqlite3_exec(raw_db,
                         "CREATE TRIGGER reject_link_cache BEFORE INSERT ON file_links BEGIN "
                         "SELECT RAISE(FAIL,'test cache failure'); END;",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  VxCoreNoteLinkRefreshHandle handle = nullptr;
  ASSERT_EQ(vxcore_note_links_prepare_refresh(f.context, nb.c_str(), nullptr, 0, &handle),
            VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_execute_refresh(handle), VXCORE_OK);
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_complete_refresh(f.context, handle, &result), VXCORE_OK);
  vxcore_note_link_refresh_result_free(result);
  vxcore_note_links_free_refresh(handle);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["targetId"], target);
  const auto committed_config = ReadJson(f.Config(nb));
  for (const auto &file : committed_config["files"]) {
    if (file["id"] != source) continue;
    ASSERT_EQ(file["tags"], Json::array({"kept-tag"}));
    ASSERT_EQ(file["attachments"], Json::array({"diagram.png"}));
  }
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), body);
  // The next graph read drops/recreates the failed disposable table (and trigger)
  // from metadata rather than showing empty/stale rows or rescanning the body.
  write_file(f.roots.at(nb) + "/source.md", "no occurrence in current body");
  VxCoreNoteLinkQueryResult *query = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, source.c_str(), false, &query), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(query)->count, size_t(1));
  ASSERT_EQ(Text(vxcore_note_link_query_result_view(query)->edges[0].target.target_id), target);
  vxcore_note_link_query_result_free(query);
  sqlite3_stmt *raw_statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(raw_db,
                               "SELECT attachments,(SELECT count(*) FROM file_tags WHERE "
                               "file_id=files.id) FROM files WHERE uuid=?",
                               -1, &raw_statement, nullptr),
            SQLITE_OK);
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw_statement,
                                                                       sqlite3_finalize);
  ASSERT_EQ(sqlite3_bind_text(raw_statement, 1, source.c_str(), -1, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(raw_statement), SQLITE_ROW);
  ASSERT_EQ(Json::parse(reinterpret_cast<const char *>(sqlite3_column_text(raw_statement, 0))),
            Json::array({"diagram.png"}));
  ASSERT_EQ(sqlite3_column_int(raw_statement, 1), 1);
  return 0;
}

int ConfiguredMarkdownSuffixUsesTheSameGraph() {
  Fixture f;
  const auto nb = f.Notebook("custom_suffix");
  char *types_json = nullptr;
  ASSERT_EQ(vxcore_filetype_list(f.context, &types_json), VXCORE_OK);
  const std::string original = types_json;
  vxcore_string_free(types_json);
  auto types = Json::parse(original);
  char *markdown_json = nullptr;
  ASSERT_EQ(vxcore_filetype_get_by_name(f.context, "markdown", &markdown_json), VXCORE_OK);
  const auto markdown_name = Json::parse(markdown_json).at("name");
  vxcore_string_free(markdown_json);
  bool updated = false;
  for (auto &type : types) {
    if (type.at("name") != markdown_name) continue;
    type["suffixes"].push_back("custommd");
    updated = true;
  }
  ASSERT_TRUE(updated);
  ASSERT_EQ(vxcore_filetype_set(f.context, types.dump().c_str()), VXCORE_OK);
  char *custom_type_json = nullptr;
  ASSERT_EQ(vxcore_filetype_get_by_suffix(f.context, "custommd", &custom_type_json), VXCORE_OK);
  const auto custom_type = Json::parse(custom_type_json);
  vxcore_string_free(custom_type_json);
  ASSERT_EQ(custom_type.at("name"), markdown_name);
  const auto target = f.File(nb, "target.md", "target");
  const auto source = f.File(nb, "source.custommd", "[x](target.md)");
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &result), VXCORE_OK);
  bool refreshed_source = false;
  const auto *refresh_view = vxcore_note_link_refresh_result_view(result);
  for (size_t i = 0; i < refresh_view->count; ++i) {
    ASSERT_EQ(refresh_view->entries[i].error, VXCORE_OK);
    if (Text(refresh_view->entries[i].source_id) == source)
      refreshed_source = refresh_view->entries[i].changed;
  }
  ASSERT_TRUE(refreshed_source);
  vxcore_note_link_refresh_result_free(result);
  ASSERT_EQ(f.Metadata(nb, source)["links"][0]["targetId"], target);
  VxCoreNoteLinkQueryResult *query = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, target.c_str(), true, &query), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_query_result_view(query)->count, size_t(1));
  vxcore_note_link_query_result_free(query);
  ASSERT_EQ(vxcore_filetype_set(f.context, original.c_str()), VXCORE_OK);
  return 0;
}

int SnapshotBindingIsReadOnlyAndSurvivesPathReuse() {
  Fixture f;
  const auto nb = f.Notebook("admission");
  const auto source = f.File(nb, "source.md", "");
  const auto target = f.File(nb, "target.md", "original");
  const auto config_before = Bytes(f.Config(nb));
  const std::string snapshot = "[x](target.md)";
  VxCoreNoteLinkBindings *bindings = nullptr;
  ASSERT_EQ(vxcore_note_links_bind_snapshot(f.context, nb.c_str(), "source.md", source.c_str(),
                                            snapshot.data(), snapshot.size(), "[]", &bindings),
            VXCORE_OK);
  const auto *view = vxcore_note_link_bindings_view(bindings);
  ASSERT_EQ(view->count, size_t(1));
  ASSERT_EQ(Text(view->bindings[0].target_id), target);
  const std::string captured = Json::array({{{"url", Text(view->bindings[0].url)},
                                             {"targetId", Text(view->bindings[0].target_id)}}})
                                   .dump();
  vxcore_note_link_bindings_free(bindings);
  ASSERT_EQ(Bytes(f.Config(nb)), config_before);
  ASSERT_EQ(Bytes(f.roots.at(nb) + "/source.md"), "");
  ASSERT_EQ(vxcore_node_rename(f.context, nb.c_str(), "target.md", "moved.md"), VXCORE_OK);
  const auto replacement = f.File(nb, "target.md", "replacement");
  ASSERT_NE(target, replacement);
  ASSERT_EQ(vxcore_note_links_bind_snapshot(f.context, nb.c_str(), "source.md", source.c_str(),
                                            snapshot.data(), snapshot.size(), captured.c_str(),
                                            &bindings),
            VXCORE_OK);
  ASSERT_EQ(Text(vxcore_note_link_bindings_view(bindings)->bindings[0].target_id), target);
  vxcore_note_link_bindings_free(bindings);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(nb) + "/moved.md")));
  ASSERT_EQ(vxcore_note_links_bind_snapshot(f.context, nb.c_str(), "source.md", source.c_str(),
                                            snapshot.data(), snapshot.size(), captured.c_str(),
                                            &bindings),
            VXCORE_OK);
  ASSERT_EQ(Text(vxcore_note_link_bindings_view(bindings)->bindings[0].target_id), target);
  vxcore_note_link_bindings_free(bindings);
  ASSERT_FALSE(f.Metadata(nb, source).contains("links"));
  return 0;
}

int CheckNodeResolution(Fixture &f, const std::string &id, VxCoreError expected,
                        const std::string &notebook = {}, const std::string &relative = {}) {
  char *resolved_notebook = reinterpret_cast<char *>(1);
  char *resolved_path = reinterpret_cast<char *>(1);
  const auto error =
      vxcore_node_resolve_by_id(f.context, id.c_str(), &resolved_notebook, &resolved_path);
  if (error != VXCORE_OK) {
    ASSERT_EQ(error, expected);
    ASSERT_NULL(resolved_notebook);
    ASSERT_NULL(resolved_path);
    return 0;
  }
  std::unique_ptr<char, decltype(&vxcore_string_free)> owned_notebook(resolved_notebook,
                                                                      vxcore_string_free);
  std::unique_ptr<char, decltype(&vxcore_string_free)> owned_path(resolved_path,
                                                                  vxcore_string_free);
  ASSERT_EQ(error, expected);
  ASSERT_NOT_NULL(resolved_notebook);
  ASSERT_NOT_NULL(resolved_path);
  ASSERT_EQ(std::string(resolved_notebook), notebook);
  ASSERT_EQ(std::string(resolved_path), relative);
  return 0;
}

int CheckBufferResolution(Fixture &f, const std::string &id, VxCoreError expected,
                          const std::string &notebook = {}, const std::string &relative = {}) {
  char *buffer = reinterpret_cast<char *>(1);
  const auto error = vxcore_buffer_open_by_node_id(f.context, id.c_str(), &buffer);
  if (error != VXCORE_OK) {
    ASSERT_EQ(error, expected);
    ASSERT_NULL(buffer);
    return 0;
  }
  std::unique_ptr<char, decltype(&vxcore_string_free)> owned_buffer(buffer, vxcore_string_free);
  ASSERT_EQ(error, expected);
  ASSERT_NOT_NULL(buffer);
  char *info = nullptr;
  ASSERT_EQ(vxcore_buffer_get(f.context, buffer, &info), VXCORE_OK);
  std::unique_ptr<char, decltype(&vxcore_string_free)> owned_info(info, vxcore_string_free);
  ASSERT_NOT_NULL(info);
  const auto node = Json::parse(info);
  ASSERT_EQ(node["notebookId"].get<std::string>(), notebook);
  ASSERT_EQ(node["filePath"].get<std::string>(), relative);
  ASSERT_EQ(vxcore_buffer_close(f.context, buffer), VXCORE_OK);
  return 0;
}

int ChangeRawUuid(Fixture &f, const std::string &notebook, const std::string &old_id,
                  const std::string &new_id, bool folder = false) {
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(f.context, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto path = std::string(local) + "/notebooks/" + notebook + "/metadata.db";
  vxcore_string_free(local);
  sqlite3 *raw_db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(path.c_str(), &raw_db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw_db, sqlite3_close);
  sqlite3_stmt *raw_statement = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(raw_db,
                               folder ? "UPDATE folders SET uuid = ? WHERE uuid = ?"
                                      : "UPDATE files SET uuid = ? WHERE uuid = ?",
                               -1, &raw_statement, nullptr),
            SQLITE_OK);
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw_statement,
                                                                       sqlite3_finalize);
  ASSERT_EQ(sqlite3_bind_text(raw_statement, 1, new_id.c_str(), -1, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_bind_text(raw_statement, 2, old_id.c_str(), -1, SQLITE_STATIC), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(raw_statement), SQLITE_DONE);
  ASSERT_EQ(sqlite3_changes(raw_db), 1);
  return 0;
}

int GenericResolutionIncludesRawFilesAndFolders() {
  Fixture f;
  const auto raw = f.Notebook("raw_identity", VXCORE_NOTEBOOK_RAW);
  ASSERT_FALSE(raw.empty());
  const auto file = f.File(raw, "source.md", "raw body\n", "nested");
  ASSERT_FALSE(file.empty());
  char *root_json = nullptr, *folder_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(f.context, raw.c_str(), "", &root_json), VXCORE_OK);
  ASSERT_EQ(vxcore_node_get_config(f.context, raw.c_str(), "nested", &folder_json), VXCORE_OK);
  const auto root = Json::parse(root_json)["id"].get<std::string>();
  const auto folder = Json::parse(folder_json)["id"].get<std::string>();
  vxcore_string_free(root_json);
  vxcore_string_free(folder_json);
  ASSERT_FALSE(root.empty());
  ASSERT_FALSE(folder.empty());
  ASSERT_EQ(CheckNodeResolution(f, root, VXCORE_OK, raw, ""), 0);
  ASSERT_EQ(CheckNodeResolution(f, folder, VXCORE_OK, raw, "nested"), 0);
  ASSERT_EQ(CheckNodeResolution(f, file, VXCORE_OK, raw, "nested/source.md"), 0);
  ASSERT_EQ(CheckBufferResolution(f, root, VXCORE_ERR_NOT_FOUND), 0);
  ASSERT_EQ(CheckBufferResolution(f, folder, VXCORE_ERR_NOT_FOUND), 0);
  ASSERT_EQ(CheckBufferResolution(f, file, VXCORE_OK, raw, "nested/source.md"), 0);
  ASSERT_EQ(vxcore_node_rename(f.context, raw.c_str(), "nested/source.md", "renamed.md"),
            VXCORE_OK);
  ASSERT_EQ(CheckNodeResolution(f, file, VXCORE_OK, raw, "nested/renamed.md"), 0);
  ASSERT_EQ(CheckBufferResolution(f, file, VXCORE_OK, raw, "nested/renamed.md"), 0);
  ASSERT_EQ(Bytes(f.roots.at(raw) + "/nested/renamed.md"), "raw body\n");

  VxCoreNoteLinkLocation *location = nullptr;
  ASSERT_EQ(vxcore_note_links_resolve(f.context, file.c_str(), &location), VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_location_view(location)->status, VXCORE_NOTE_LINK_UNAVAILABLE);
  vxcore_note_link_location_free(location);
  ASSERT_FALSE(path_exists(f.roots.at(raw) + "/vx_notebook/contents/vx.json"));
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(raw) + "/nested/renamed.md")));
  ASSERT_EQ(CheckNodeResolution(f, file, VXCORE_ERR_NOT_FOUND), 0);
  ASSERT_EQ(CheckBufferResolution(f, file, VXCORE_ERR_NOT_FOUND), 0);
  return 0;
}

int GenericResolutionRejectsRawAndMixedCollisions() {
  Fixture f;
  const auto raw = f.Notebook("raw_collision_a", VXCORE_NOTEBOOK_RAW);
  const auto other = f.Notebook("raw_collision_b", VXCORE_NOTEBOOK_RAW);
  const auto bundled = f.Notebook("raw_collision_bundled");
  ASSERT_FALSE(raw.empty());
  ASSERT_FALSE(other.empty());
  ASSERT_FALSE(bundled.empty());
  const auto target = f.File(raw, "source.md", "raw body");
  const auto clone = f.File(other, "clone.md", "other body");
  const auto bundled_file = f.File(bundled, "bundled.md", "bundled body");
  ASSERT_FALSE(target.empty());
  ASSERT_FALSE(clone.empty());
  ASSERT_FALSE(bundled_file.empty());
  ASSERT_EQ(ChangeRawUuid(f, other, clone, target), 0);
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_EQ(CheckBufferResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(other) + "/clone.md")));
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_OK, raw, "source.md"), 0);

  auto config = ReadJson(f.Config(bundled));
  config["files"][0]["id"] = target;
  write_file(f.Config(bundled), config.dump(2));
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_EQ(CheckBufferResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(raw) + "/source.md")));
  // Stale raw UUID rows must not veto the live bundled identity.
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_OK, bundled, "bundled.md"), 0);
  write_file(f.roots.at(raw) + "/source.md", "raw body");
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(bundled) + "/bundled.md")));
  // Conversely, a missing bundled body does not make a live raw node ambiguous.
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_OK, raw, "source.md"), 0);
  ASSERT_EQ(CheckBufferResolution(f, target, VXCORE_OK, raw, "source.md"), 0);

  char *folder = nullptr;
  ASSERT_EQ(vxcore_folder_create(f.context, raw.c_str(), "", "collision", &folder), VXCORE_OK);
  const std::string folder_id = folder;
  vxcore_string_free(folder);
  ASSERT_EQ(ChangeRawUuid(f, raw, folder_id, target, true), 0);
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_EQ(CheckBufferResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(f.roots.at(raw) + "/collision")));
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_OK, raw, "source.md"), 0);

  write_file(f.Config(bundled), "{invalid metadata");
  ASSERT_EQ(CheckNodeResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_EQ(CheckBufferResolution(f, target, VXCORE_ERR_INVALID_STATE), 0);
  ASSERT_EQ(Bytes(f.roots.at(raw) + "/source.md"), "raw body");
  return 0;
}

int RawSourcesNeverAcquireMetadata() {
  Fixture f;
  const auto nb = f.Notebook("raw", VXCORE_NOTEBOOK_RAW);
  ASSERT_FALSE(nb.empty());
  write_file(f.roots.at(nb) + "/source.md", "[target](target.md)");
  VxCoreNoteLinkRefreshResult *result = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &result),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(result);
  ASSERT_FALSE(path_exists(f.roots.at(nb) + "/vx_notebook/contents/vx.json"));
  return 0;
}

VxCoreError FakeMindMapExtractor(const char *utf8, size_t size, VxCoreNoteLinkEmitFn emit,
                                 void *emit_ctx, void *) {
  std::string text(utf8 ? utf8 : "", size);
  if (text.find("MALFORMED") != std::string::npos) return VXCORE_ERR_JSON_PARSE;
  auto parsed = nlohmann::json::parse(text, nullptr, false);
  if (!parsed.is_array()) return VXCORE_ERR_JSON_PARSE;
  for (const auto &entry : parsed) {
    const auto url = entry.value("url", std::string());
    const auto node_id = entry.value("nodeId", std::string());
    const auto topic = entry.value("topic", std::string());
    VxCoreNoteLinkExtractedSpan span{};
    span.url = url.data();
    span.url_size = url.size();
    span.source_start = std::string::npos;
    span.source_end = std::string::npos;
    span.destination_start = std::string::npos;
    span.destination_end = std::string::npos;
    span.node_id = node_id.data();
    span.node_id_size = node_id.size();
    span.context = topic.data();
    span.context_size = topic.size();
    const auto err = emit(emit_ctx, &span);
    if (err != VXCORE_OK) return err;
  }
  return VXCORE_OK;
}

int PluggableExtractorsSyncQueryRefreshAndFailClosed() {
  Fixture f;
  const auto nb = f.Notebook("nb");
  ASSERT_FALSE(nb.empty());
  const auto target = f.File(nb, "target.md", "# Target\n");
  const std::string map_body =
      R"([{"nodeId":"n1","topic":"Topic 1","url":"target.md#h1"},{"nodeId":"n2","topic":"Topic 2","url":"target.md#h1"}])";
  const auto map_id = f.File(nb, "map.mmm", map_body);
  ASSERT_FALSE(target.empty());
  ASSERT_FALSE(map_id.empty());

  // Before registration, MindMap is not trackable.
  ASSERT_EQ(vxcore_note_links_is_trackable_path(f.context, "map.mmm"), 0);
  ASSERT_EQ(vxcore_note_links_is_trackable_path(f.context, "target.md"), 1);

  // Register extractor for MindMap.
  ASSERT_EQ(vxcore_note_links_register_extractor(f.context, "MindMap", &FakeMindMapExtractor, nullptr),
            VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_is_trackable_path(f.context, "map.mmm"), 1);

  // ParseForType returns node_id and context.
  VxCoreNoteLinkParseResult *parsed = nullptr;
  ASSERT_EQ(vxcore_note_links_parse_for_type(f.context, "MindMap", map_body.data(), map_body.size(),
                                             &parsed),
            VXCORE_OK);
  const auto *pv = vxcore_note_link_parse_result_view(parsed);
  ASSERT_EQ(pv->count, 2u);
  ASSERT_EQ(Text(pv->spans[0].node_id), "n1");
  ASSERT_EQ(Text(pv->spans[0].context), "Topic 1");
  ASSERT_EQ(Text(pv->spans[1].node_id), "n2");
  vxcore_note_link_parse_result_free(parsed);

  // SyncFile writes metadata.links into vx.json and SQLite cache.
  int changed = 0;
  ASSERT_EQ(vxcore_note_links_sync_file(f.context, nb.c_str(), "map.mmm", map_id.c_str(),
                                        map_body.data(), map_body.size(), "[]", 0, &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 1);

  // Query incoming links to target.md finds map.mmm.
  VxCoreNoteLinkQueryResult *query = nullptr;
  ASSERT_EQ(vxcore_note_links_query(f.context, target.c_str(), true, &query), VXCORE_OK);
  const auto *qv = vxcore_note_link_query_result_view(query);
  ASSERT_EQ(qv->count, 1u);
  ASSERT_EQ(Text(qv->edges[0].source_id), map_id);
  ASSERT_EQ(Text(qv->edges[0].url), "target.md#h1");
  vxcore_note_link_query_result_free(query);

  // Malformed file during refresh must fail closed and preserve persisted metadata.links.
  write_file(f.roots.at(nb) + "/map.mmm", "MALFORMED");
  VxCoreNoteLinkRefreshResult *refresh = nullptr;
  ASSERT_EQ(vxcore_note_links_refresh(f.context, nb.c_str(), nullptr, 0, &refresh), VXCORE_OK);
  bool saw_map_error = false;
  const auto *rv = vxcore_note_link_refresh_result_view(refresh);
  for (size_t i = 0; i < rv->count; ++i) {
    if (Text(rv->entries[i].source_id) == map_id) {
      saw_map_error = rv->entries[i].error != VXCORE_OK && rv->entries[i].changed == 0;
    }
  }
  vxcore_note_link_refresh_result_free(refresh);
  ASSERT_TRUE(saw_map_error);

  // Persisted bindings survived the failed refresh untouched.
  VxCoreNoteLinkBindings *bindings = nullptr;
  ASSERT_EQ(vxcore_note_links_get_bindings(f.context, nb.c_str(), "map.mmm", map_id.c_str(),
                                           &bindings),
            VXCORE_OK);
  ASSERT_EQ(vxcore_note_link_bindings_view(bindings)->count, 1u);
  vxcore_note_link_bindings_free(bindings);

  // Unregistering cleans up.
  ASSERT_EQ(vxcore_note_links_register_extractor(f.context, "MindMap", nullptr, nullptr), VXCORE_OK);
  ASSERT_EQ(vxcore_note_links_is_trackable_path(f.context, "map.mmm"), 0);
  return 0;
}
}  // namespace

int main() {
  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();
  RUN_TEST(ParseEffectiveDefinitions);
  RUN_TEST(ParseInlineEscapesAndContainers);
  RUN_TEST(RefreshPreservesTruthAndRebuilds);
  RUN_TEST(InvalidBindingsAndSourceIdentityFailClosed);
  RUN_TEST(InventoryFindsUncachedAndCrossTypeDuplicates);
  RUN_TEST(RefreshDefersDirtyAndRejectsChangedConfig);
  RUN_TEST(RefreshPreservesRawConfigAndBodyPreconditions);
  RUN_TEST(RefreshDecodesWithoutReencodingBodies);
  RUN_TEST(PairedSaveRegistersAndViewsOwnTheirLifetime);
  RUN_TEST(ProtectionErasesOnlyOutgoingMetadata);
  RUN_TEST(SameNotebookCopiesRemapOnlyInternalTargets);
  RUN_TEST(CacheFailureCannotRevokeAuthoritativeRefresh);
  RUN_TEST(ConfiguredMarkdownSuffixUsesTheSameGraph);
  RUN_TEST(SnapshotBindingIsReadOnlyAndSurvivesPathReuse);
  RUN_TEST(GenericResolutionIncludesRawFilesAndFolders);
  RUN_TEST(GenericResolutionRejectsRawAndMixedCollisions);
  RUN_TEST(RawSourcesNeverAcquireMetadata);
  RUN_TEST(SingleFileSyncIgnoresUnrelatedMalformedFolder);
  RUN_TEST(PluggableExtractorsSyncQueryRefreshAndFailClosed);
  return 0;
}
