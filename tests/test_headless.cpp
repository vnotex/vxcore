#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "test_utils.h"
#include "vxcore/vxcore.h"

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

std::string Read(const fs::path &path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string Take(char *text) {
  std::string value(text);
  vxcore_string_free(text);
  return value;
}

struct Context {
  VxCoreContextHandle handle = nullptr;
  ~Context() { vxcore_context_destroy(handle); }
};

struct Admission {
  std::vector<std::string> roots;
  size_t deny = 0;

  static int Reserve(const char *root, void *data) {
    auto &self = *static_cast<Admission *>(data);
    self.roots.emplace_back(root);
    return self.roots.size() != self.deny;
  }
};

struct Fixture {
  const fs::path base = fs::canonical(fs::temp_directory_path()) / "vxcore_headless";
  const fs::path bundled = base / "bundled", raw = base / "raw";
  const fs::path config = bundled / "vx_notebook" / "config.json";
  fs::path local, session, app_config, raw_db;
  std::string book, plain, bundled_file, raw_file, ignored_file;
  std::string session_bytes, config_bytes;
  Json records;

  Fixture() {
    vxcore_clear_test_directory();
    cleanup_test_dir(fs_path_to_utf8(base));
  }
  ~Fixture() {
    cleanup_test_dir(fs_path_to_utf8(base));
    vxcore_clear_test_directory();
  }

  int Seed() {
    char *value = nullptr;
    {
      Context desktop;
      ASSERT_EQ(vxcore_context_create(nullptr, &desktop.handle), VXCORE_OK);
      auto ctx = desktop.handle;
      ASSERT_EQ(vxcore_context_get_data_path(ctx, VXCORE_DATA_LOCAL, &value), VXCORE_OK);
      local = utf8_to_fs_path(Take(value));
      session = local / "vxsession.json";
      ASSERT_EQ(vxcore_context_get_config_path(ctx, &value), VXCORE_OK);
      app_config = utf8_to_fs_path(Take(value));
      ASSERT_EQ(vxcore_notebook_create(ctx, fs_path_to_utf8(bundled).c_str(), R"({"name":"Book"})",
                                       VXCORE_NOTEBOOK_BUNDLED, &value),
                VXCORE_OK);
      book = Take(value);
      ASSERT_EQ(vxcore_notebook_create(ctx, fs_path_to_utf8(raw).c_str(), R"({"name":"Plain"})",
                                       VXCORE_NOTEBOOK_RAW, &value),
                VXCORE_OK);
      plain = Take(value);
      raw_db = local / "notebooks" / plain / "metadata.db";
      ASSERT_EQ(vxcore_file_create(ctx, book.c_str(), ".", "saved.md", &value), VXCORE_OK);
      bundled_file = Take(value);
      ASSERT_EQ(vxcore_file_create(ctx, plain.c_str(), ".", "saved.md", &value), VXCORE_OK);
      raw_file = Take(value);
      ASSERT_EQ(vxcore_file_create(ctx, plain.c_str(), ".", "ignored.md", &value), VXCORE_OK);
      ignored_file = Take(value);
      ASSERT_EQ(vxcore_notebook_update_config(ctx, plain.c_str(),
                                              R"({"name":"Plain","ignored":["ignored.md"]})"),
                VXCORE_OK);
      for (const auto &root : {bundled, raw}) {
        write_file(fs_path_to_utf8(root / "saved.md"), "saved needle");
      }
      write_file(fs_path_to_utf8(raw / "ignored.md"), "hidden needle");
      ASSERT_EQ(vxcore_buffer_open(ctx, book.c_str(), "saved.md", &value), VXCORE_OK);
      const auto buffer = Take(value);
      ASSERT_EQ(vxcore_workspace_create(ctx, "Desktop", &value), VXCORE_OK);
      const auto workspace = Take(value);
      ASSERT_EQ(vxcore_workspace_add_buffer(ctx, workspace.c_str(), buffer.c_str()), VXCORE_OK);
      ASSERT_EQ(vxcore_workspace_set_current(ctx, workspace.c_str()), VXCORE_OK);
      ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
    }
    ASSERT_TRUE(fs::is_regular_file(raw_db));
    fs::remove(local / "activity.db");
    fs::remove_all(local / "notebooks" / book);
    write_file(fs_path_to_utf8(app_config), R"({"autoSyncDebounceSeconds":77,"future":true})");
    auto json = Json::parse(Read(session));
    ASSERT_EQ(json["buffers"].size(), 1u);
    ASSERT_EQ(json["workspaces"].size(), 1u);
    records = json["notebooks"];
    ASSERT_EQ(records.size(), 2u);
    ASSERT_TRUE(records[0]["id"] == book && records[1]["id"] == plain);
    records[0]["trusted"] = true;
    records[1]["readOnly"] = true;
    json["notebooks"] = records;
    json["unknownDesktopField"] = "preserve";
    session_bytes = json.dump(3) + "\r\n";
    write_file(fs_path_to_utf8(session), session_bytes);
    auto metadata = Json::parse(Read(config));
    metadata["tags"] = Json::array({{{"name", "legacy"}}});
    metadata.erase("tagsModifiedUtc");
    config_bytes = metadata.dump(3) + "\n";
    write_file(fs_path_to_utf8(config), config_bytes);
    return 0;
  }

  int Unchanged() const {
    ASSERT_EQ(Read(session), session_bytes);
    ASSERT_EQ(Read(app_config), std::string(R"({"autoSyncDebounceSeconds":77,"future":true})"));
    ASSERT_EQ(Read(config), config_bytes);
    ASSERT_FALSE(fs::exists(local / "notebooks" / book));
    ASSERT_FALSE(fs::exists(local / "activity.db"));
    return 0;
  }
};

int SavedReads() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  char *text = nullptr;
  for (const auto &root : {f.bundled, f.raw}) {
    write_file(fs_path_to_utf8(root / "saved.md.vswp"), "desktop backup");
  }
  {
    Context owner;
    ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
    auto ctx = owner.handle;
    ASSERT_EQ(vxcore_context_finish_headless_startup(ctx, nullptr, 0), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_startup(ctx), VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_context_get_config(ctx, &text), VXCORE_OK);
    ASSERT_TRUE(Json::parse(Take(text))["autoSyncDebounceSeconds"] == 77);
    ASSERT_EQ(vxcore_workspace_list(ctx, &text), VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("[]"));
    ASSERT_EQ(vxcore_buffer_list(ctx, &text), VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("[]"));
    ASSERT_EQ(vxcore_context_update_config(ctx, "{}"), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_context_update_config_by_name(ctx, VXCORE_DATA_LOCAL, "vxsession", "{}"),
              VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_context_update_config_by_name(ctx, VXCORE_DATA_APP, "vxcore", "{}"),
              VXCORE_ERR_READ_ONLY);
    for (const auto &id : {f.book, f.plain}) {
      const auto &file = id == f.book ? f.bundled_file : f.raw_file;
      bool flag = false;
      ASSERT_EQ(vxcore_notebook_is_read_only(ctx, id.c_str(), &flag), VXCORE_OK);
      ASSERT_EQ(flag, id == f.plain);
      ASSERT_EQ(vxcore_notebook_is_trusted(ctx, id.c_str(), &flag), VXCORE_OK);
      ASSERT_EQ(flag, id == f.book);
      ASSERT_EQ(vxcore_node_get_path_by_id(ctx, id.c_str(), file.c_str(), &text), VXCORE_OK);
      ASSERT_EQ(Take(text), std::string("saved.md"));
      ASSERT_EQ(vxcore_folder_list_children(ctx, id.c_str(), ".", &text), VXCORE_OK);
      const auto listing = Json::parse(Take(text));
      ASSERT_EQ(listing["files"].size(), 1u);
      ASSERT_TRUE(listing["files"][0]["id"] == file);
      ASSERT_EQ(vxcore_search_content(ctx, id.c_str(), R"({"pattern":"needle"})", nullptr, &text),
                VXCORE_OK);
      const auto result = Json::parse(Take(text));
      ASSERT_EQ(result["matches"].size(), 1u);
      ASSERT_TRUE(result["matches"][0]["id"] == file);
      ASSERT_EQ(vxcore_buffer_open(ctx, id.c_str(), "saved.md", &text), VXCORE_OK);
      const auto buffer = Take(text);
      const void *data = nullptr;
      size_t size = 0;
      ASSERT_EQ(vxcore_buffer_get_content_raw(ctx, buffer.c_str(), &data, &size), VXCORE_OK);
      ASSERT_EQ(std::string(static_cast<const char *>(data), size), std::string("saved needle"));
      ASSERT_EQ(vxcore_buffer_close(ctx, buffer.c_str()), VXCORE_OK);
      ASSERT_EQ(vxcore_file_create(ctx, id.c_str(), ".", "forbidden.md", &text),
                VXCORE_ERR_READ_ONLY);
    }
    ASSERT_EQ(f.Unchanged(), 0);
    ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
    ASSERT_EQ(vxcore_cancel_shutdown(ctx), VXCORE_OK);
    ASSERT_EQ(f.Unchanged(), 0);
  }
  ASSERT_EQ(f.Unchanged(), 0);
  for (const auto &root : {f.bundled, f.raw}) {
    ASSERT_EQ(Read(root / "saved.md.vswp"), std::string("desktop backup"));
    ASSERT_TRUE(fs::remove(root / "saved.md.vswp"));
    ASSERT_FALSE(fs::exists(root / "forbidden.md"));
  }
  // Re-enable the existing ignored file and make sure reconciliation did not
  // erase its identity while it was out of view.
  Context desktop;
  ASSERT_EQ(vxcore_context_create(nullptr, &desktop.handle), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_set_read_only(desktop.handle, f.plain.c_str(), false), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_update_config(desktop.handle, f.plain.c_str(), R"({"name":"Plain"})"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_list_children(desktop.handle, f.plain.c_str(), ".", &text), VXCORE_OK);
  const auto listing = Json::parse(Take(text));
  ASSERT_EQ(listing["files"].size(), 2u);
  for (const auto &file : listing["files"]) {
    ASSERT_TRUE(file["id"] == (file["name"] == "ignored.md" ? f.ignored_file : f.raw_file));
  }
  return 0;
}

int RestrictedDiscovery() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  char *text = nullptr;
  const char *ids[] = {f.book.c_str()};
  for (size_t count : {0u, 1u}) {
    Admission admission;
    Context client;
    ASSERT_EQ(vxcore_context_begin_startup(&client.handle), VXCORE_OK);
    auto ctx = client.handle;
    ASSERT_EQ(vxcore_context_set_notebook_admission(ctx, Admission::Reserve, &admission),
              VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(ctx, ids, count), VXCORE_OK);
    ASSERT_EQ(admission.roots.size(), count);
    if (count) ASSERT_TRUE(f.records[0]["rootFolder"] == admission.roots.front());
    ASSERT_EQ(vxcore_notebook_list(ctx, &text), VXCORE_OK);
    ASSERT_EQ(Json::parse(Take(text)).size(), count);
    ASSERT_EQ(vxcore_context_get_session_config(ctx, &text), VXCORE_OK);
    ASSERT_EQ(Json::parse(Take(text))["notebooks"].size(), count);
    ASSERT_EQ(vxcore_notebook_get_config(ctx, f.plain.c_str(), &text), VXCORE_ERR_NOT_FOUND);
    ASSERT_EQ(vxcore_notebook_open(ctx, fs_path_to_utf8(f.raw).c_str(), &text),
              VXCORE_ERR_READ_ONLY);
  }
  ASSERT_EQ(f.Unchanged(), 0);
  auto changed = Json::parse(f.config_bytes);
  changed["id"] = "replacement";
  f.config_bytes = changed.dump();
  write_file(fs_path_to_utf8(f.config), f.config_bytes);
  {
    Context client;
    ASSERT_EQ(vxcore_context_begin_startup(&client.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(client.handle, ids, 1), VXCORE_OK);
    ASSERT_EQ(vxcore_notebook_list(client.handle, &text), VXCORE_OK);
    ASSERT_TRUE(Json::parse(Take(text)).empty());
  }
  ASSERT_FALSE(fs::exists(f.local / "notebooks" / "replacement"));
  ASSERT_EQ(f.Unchanged(), 0);
  for (const char *field : {"id", "rootFolder"}) {
    auto conflicting = f.records;
    conflicting[1][field] = conflicting[0][field];
    f.session_bytes = Json({{"notebooks", conflicting}}).dump();
    write_file(fs_path_to_utf8(f.session), f.session_bytes);
    Admission admission;
    Context client;
    ASSERT_EQ(vxcore_context_begin_startup(&client.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_set_notebook_admission(client.handle, Admission::Reserve, &admission),
              VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(client.handle, ids, 1), VXCORE_OK);
    ASSERT_TRUE(admission.roots.empty());
  }
  auto unsafe = f.records;
  unsafe[0]["id"] = "../escaped";
  unsafe[1]["rootFolder"] = "relative";
  f.session_bytes = Json({{"notebooks", unsafe}}).dump();
  write_file(fs_path_to_utf8(f.session), f.session_bytes);
  {
    Admission admission;
    Context owner;
    ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_set_notebook_admission(owner.handle, Admission::Reserve, &admission),
              VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(owner.handle, nullptr, 0), VXCORE_OK);
    ASSERT_TRUE(admission.roots.empty());
  }
  return f.Unchanged();
}

int NoRecoveryOrMigration() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  const auto journal = f.bundled / "vx_notebook" / "vx_transfer" / "pending" / "journal.json";
  fs::create_directories(journal.parent_path());
  write_file(fs_path_to_utf8(journal), "pending");
  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open(fs_path_to_utf8(f.raw_db).c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "UPDATE schema_version SET version=0", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  const auto before = Read(f.raw_db);
  ASSERT_FALSE(before.empty());
  for (bool missing : {false, true}) {
    if (missing) fs::remove(f.raw_db);
    {
      Context owner;
      ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
      ASSERT_EQ(vxcore_context_finish_headless_startup(owner.handle, nullptr, 0), VXCORE_OK);
      char *text = nullptr;
      ASSERT_EQ(vxcore_notebook_list(owner.handle, &text), VXCORE_OK);
      ASSERT_TRUE(Json::parse(Take(text)).empty());
    }
    if (missing)
      ASSERT_FALSE(fs::exists(f.raw_db));
    else
      ASSERT_TRUE(Read(f.raw_db) == before);
    ASSERT_EQ(Read(journal), std::string("pending"));
    ASSERT_EQ(f.Unchanged(), 0);
  }
  return 0;
}

int AdmissionFailure() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  for (bool headless : {false, true}) {
    {
      Admission admission;
      admission.deny = 2;
      Context owner;
      ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
      auto ctx = owner.handle;
      ASSERT_EQ(vxcore_context_set_notebook_admission(ctx, Admission::Reserve, &admission),
                VXCORE_OK);
      ASSERT_EQ(headless ? vxcore_context_finish_headless_startup(ctx, nullptr, 0)
                         : vxcore_context_finish_startup(ctx),
                VXCORE_ERR_BUSY);
      ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
    }
    ASSERT_EQ(f.Unchanged(), 0);
  }
  f.session_bytes = "{invalid";
  write_file(fs_path_to_utf8(f.session), f.session_bytes);
  {
    Context owner;
    ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(owner.handle, nullptr, 0),
              VXCORE_ERR_JSON_PARSE);
    ASSERT_EQ(vxcore_prepare_shutdown(owner.handle), VXCORE_OK);
    ASSERT_EQ(
        vxcore_context_update_config_by_name(owner.handle, VXCORE_DATA_LOCAL, "vxsession", "{}"),
        VXCORE_ERR_READ_ONLY);
  }
  ASSERT_EQ(f.Unchanged(), 0);
  fs::remove(f.session);
  {
    Context owner;
    ASSERT_EQ(vxcore_context_begin_startup(&owner.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(owner.handle, nullptr, 0), VXCORE_OK);
    ASSERT_EQ(vxcore_prepare_shutdown(owner.handle), VXCORE_OK);
  }
  ASSERT_FALSE(fs::exists(f.session));
  return 0;
}

int LaterAdmission() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  fs::remove(f.session);
  Admission admission;
  Context desktop;
  ASSERT_EQ(vxcore_context_begin_startup(&desktop.handle), VXCORE_OK);
  auto ctx = desktop.handle;
  ASSERT_EQ(vxcore_context_set_notebook_admission(ctx, Admission::Reserve, &admission), VXCORE_OK);
  ASSERT_EQ(vxcore_context_finish_startup(ctx), VXCORE_OK);
  ASSERT_EQ(vxcore_context_set_notebook_admission(ctx, Admission::Reserve, &admission),
            VXCORE_ERR_INVALID_STATE);
  char *id = nullptr;
  const auto target = f.base / "new";
  const auto path = fs_path_to_utf8(target);
  admission.deny = 1;
  ASSERT_EQ(
      vxcore_notebook_create(ctx, path.c_str(), R"({"name":"New"})", VXCORE_NOTEBOOK_BUNDLED, &id),
      VXCORE_ERR_BUSY);
  ASSERT_FALSE(fs::exists(target));
  admission.deny = 2;
  ASSERT_EQ(vxcore_notebook_open(ctx, fs_path_to_utf8(f.bundled).c_str(), &id), VXCORE_ERR_BUSY);
  ASSERT_FALSE(fs::exists(f.local / "notebooks" / f.book));
  fs::create_directory(target);
  admission.deny = 3;
  ASSERT_EQ(vxcore_sync_clone(ctx, path.c_str(),
                              R"({"backend":"git","remoteUrl":"file:///unused"})", nullptr, &id),
            VXCORE_ERR_BUSY);
  ASSERT_TRUE(fs::is_empty(target));
  ASSERT_EQ(admission.roots.back(), path);
  ASSERT_FALSE(fs::exists(f.session));
  return 0;
}
}  // namespace

int main() {
#ifndef _WIN32
  // macOS's temporary directory can be an alias of /private/var.
  const auto temp = fs::canonical(fs::temp_directory_path());
  ASSERT_EQ(setenv("TMPDIR", temp.c_str(), 1), 0);
#endif
  vxcore_set_test_mode(1);
  RUN_TEST(SavedReads);
  RUN_TEST(RestrictedDiscovery);
  RUN_TEST(NoRecoveryOrMigration);
  RUN_TEST(AdmissionFailure);
  RUN_TEST(LaterAdmission);
  return 0;
}
