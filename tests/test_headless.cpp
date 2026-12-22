#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "test_reparse_utils.h"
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

struct Local {
  Admission admission;
  Context context;

  int Start(const char *const *ids = nullptr, size_t count = 0) {
    ASSERT_EQ(vxcore_context_begin_startup(&context.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_set_notebook_admission(context.handle, Admission::Reserve, &admission),
              VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(context.handle, ids, count), VXCORE_OK);
    return 0;
  }

  int StartOwner(bool registration) {
    ASSERT_EQ(vxcore_context_begin_startup(&context.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_set_notebook_admission(context.handle, Admission::Reserve, &admission),
              VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_owner_startup(context.handle, registration), VXCORE_OK);
    return 0;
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

  int Seed(bool writable_raw = false, bool keep_cache = false) {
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
      if (writable_raw) {
        for (const auto &id : {book, plain}) {
          ASSERT_EQ(vxcore_folder_create_path(ctx, id.c_str(), "one/two", &value), VXCORE_OK);
          vxcore_string_free(value);
        }
      }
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
    if (!keep_cache) fs::remove_all(local / "notebooks" / book);
    write_file(fs_path_to_utf8(app_config), R"({"autoSyncDebounceSeconds":77,"future":true})");
    auto json = Json::parse(Read(session));
    ASSERT_EQ(json["buffers"].size(), 1u);
    ASSERT_EQ(json["workspaces"].size(), 1u);
    records = json["notebooks"];
    ASSERT_EQ(records.size(), 2u);
    ASSERT_TRUE(records[0]["id"] == book && records[1]["id"] == plain);
    records[0]["trusted"] = true;
    records[1]["readOnly"] = !writable_raw;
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

int RawWriteInterlocks() {
  Fixture f;
  ASSERT_EQ(f.Seed(true), 0);
  Local owner;
  ASSERT_EQ(owner.Start(), 0);
  auto ctx = owner.context.handle;
  const auto id = f.plain.c_str();
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", "ignored.md"),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "one/two/ignored.md"),
            VXCORE_ERR_UNSUPPORTED);
  const auto backup = f.raw / "target.md.vswp";
  write_file(fs_path_to_utf8(backup), "desktop draft");
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", "target.md"),
            VXCORE_ERR_BUSY);
  ASSERT_EQ(vxcore_node_rename(ctx, id, "saved.md", "target.md"), VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(Read(backup), std::string("desktop draft"));
  ASSERT_EQ(Read(f.raw / "saved.md"), std::string("saved needle"));
  ASSERT_FALSE(fs::exists(f.raw / "target.md"));
  return f.Unchanged();
}

int NestedRawRegistration() {
  Fixture f;
  ASSERT_EQ(f.Seed(true), 0);
  const auto parent = f.plain.c_str();
  const auto child = f.book.c_str();
  const auto root = f.raw / "one" / "private";
  fs::rename(f.bundled, root);
  const auto config = root / "vx_notebook" / "config.json";
  const auto index = root / "vx_notebook" / "contents" / "vx.json";
  const auto index_bytes = Read(index);
  write_file(fs_path_to_utf8(root / "saved.md"), "private needle");
  const auto controls = f.raw / "one" / "two" / "VX_Notebook";
  fs::create_directory(controls);
  write_file(fs_path_to_utf8(controls / "state.md"), "private needle");
  fs::create_directory(f.raw / "one" / "private-sibling");
  write_file(fs_path_to_utf8(root / "other.md"), "private needle");
  fs::create_hard_link(root / "other.md", f.raw / "linked.md");
  const auto internal = fs_path_to_utf8(f.raw / "alias");
  ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(root), internal));

  // Before the child is registered, the parent can acquire a second UUID for
  // its body. The boundary must hide that previously indexed identity too.
  char *text = nullptr;
  std::string stale;
  {
    Local before;
    ASSERT_EQ(before.Start(&parent, 1), 0);
    ASSERT_EQ(vxcore_folder_list_children(before.context.handle, parent, "one/private", &text),
              VXCORE_OK);
    const auto listing = Json::parse(Take(text));
    ASSERT_EQ(listing["files"].size(), 1u);
    stale = listing["files"][0]["id"].get<std::string>();
    ASSERT_FALSE(stale.empty());
  }

  auto session = Json::parse(f.session_bytes);
  // A desktop registration can point *into* the parent from outside it. The
  // client uses the ordinary path, never traversing a link itself.
  const auto external = f.base / "external";
  ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(root), fs_path_to_utf8(external)));
  enum class Child { Ungranted, ExternalAlias, ReadOnly, Synced };
  for (const auto mode : {Child::Ungranted, Child::ExternalAlias, Child::ReadOnly, Child::Synced}) {
    const bool aliased = mode == Child::ExternalAlias;
    const bool restricted = mode == Child::Ungranted || aliased;
    session["notebooks"][0]["rootFolder"] =
        normalize_path(fs_path_to_utf8(aliased ? external : root));
    session["notebooks"][0]["readOnly"] = mode == Child::ReadOnly;
    f.session_bytes = session.dump(3) + "\r\n";
    write_file(fs_path_to_utf8(f.session), f.session_bytes);
    auto metadata = Json::parse(f.config_bytes);
    if (mode == Child::Synced) {
      metadata["syncEnabled"] = true;
      metadata["syncBackend"] = "git";
      metadata["syncRemoteUrl"] = "file:///private-route";
    }
    const auto bytes = metadata.dump();
    write_file(fs_path_to_utf8(config), bytes);
    {
      Local local;
      ASSERT_EQ(restricted ? local.Start(&parent, 1) : local.Start(), 0);
      auto ctx = local.context.handle;
      ASSERT_EQ(local.admission.roots.size(), restricted ? 1u : 2u);
      if (restricted) ASSERT_TRUE(f.records[1]["rootFolder"] == local.admission.roots.front());
      ASSERT_EQ(vxcore_context_get_session_config(ctx, &text), VXCORE_OK);
      ASSERT_EQ(Json::parse(Take(text))["notebooks"].size(), restricted ? 1u : 2u);
      ASSERT_EQ(vxcore_node_get_path_by_id(ctx, parent, stale.c_str(), &text),
                VXCORE_ERR_NOT_FOUND);
      char *book = nullptr;
      ASSERT_EQ(vxcore_node_resolve_by_id(ctx, stale.c_str(), &book, &text), VXCORE_ERR_NOT_FOUND);
      ASSERT_EQ(vxcore_folder_list_children(ctx, parent, "one", &text), VXCORE_OK);
      const auto listed = Json::parse(Take(text));
      ASSERT_EQ(listed["folders"].size(), 2u);
      for (const auto &folder : listed["folders"])
        ASSERT_TRUE(folder["name"] == "two" || folder["name"] == "private-sibling");
      ASSERT_EQ(vxcore_folder_list_children(ctx, parent, "one/private", &text),
                VXCORE_ERR_NOT_FOUND);
      ASSERT_EQ(vxcore_node_get_config(ctx, parent, "one/private/saved.md", &text),
                VXCORE_ERR_NOT_FOUND);
      for (const auto *path :
           {"one/private/saved.md", "one/two/VX_Notebook/state.md",
            "one/private/vx_notebook/config.json", "linked.md", "alias/saved.md"}) {
        ASSERT_EQ(vxcore_buffer_open(ctx, parent, path, &text), VXCORE_ERR_NOT_FOUND);
        ASSERT_NE(vxcore_notebook_prepare_offline_write(ctx, parent, path, ""), VXCORE_OK);
      }
      ASSERT_EQ(
          vxcore_search_content(ctx, parent, R"({"pattern":"private needle"})", nullptr, &text),
          VXCORE_OK);
      ASSERT_TRUE(Json::parse(Take(text))["matches"].empty());
      ASSERT_EQ(
          vxcore_search_content(
              ctx, parent, R"({"pattern":"private needle"})",
              R"({"files":["one/private/saved.md","linked.md"],"folders":["one/two/VX_Notebook"]})",
              &text),
          VXCORE_OK);
      ASSERT_TRUE(Json::parse(Take(text))["matches"].empty());
      ASSERT_NE(vxcore_notebook_prepare_offline_write(ctx, parent, "", "one/private/new.md"),
                VXCORE_OK);
      ASSERT_NE(vxcore_file_create(ctx, parent, "one/private", "new.md", &text), VXCORE_OK);
      ASSERT_NE(vxcore_notebook_prepare_offline_write(ctx, parent, "one/private/saved.md",
                                                      "one/private/moved.md"),
                VXCORE_OK);
      ASSERT_NE(vxcore_node_rename(ctx, parent, "one/private/saved.md", "moved.md"), VXCORE_OK);
      ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, parent, "", "one/two/vx_notebook/x.md"),
                VXCORE_ERR_UNSUPPORTED);
      if (restricted) {
        ASSERT_EQ(vxcore_notebook_get_config(ctx, child, &text), VXCORE_ERR_NOT_FOUND);
      } else {
        ASSERT_EQ(vxcore_node_get_path_by_id(ctx, child, f.bundled_file.c_str(), &text), VXCORE_OK);
        ASSERT_EQ(Take(text), std::string("saved.md"));
        ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, child, "saved.md", ""),
                  VXCORE_ERR_READ_ONLY);
        ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, child, &text), VXCORE_OK);
        ASSERT_NULL(text);
      }
      // A prefix-sharing sibling remains writable even with restricted discovery.
      if (restricted) {
        const auto *name = aliased ? "alias-ok.md" : "ok.md";
        const auto path = std::string("one/private-sibling/") + name;
        ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, parent, "", path.c_str()), VXCORE_OK);
        ASSERT_EQ(vxcore_file_create(ctx, parent, "one/private-sibling", name, &text), VXCORE_OK);
        vxcore_string_free(text);
        ASSERT_TRUE(fs::is_regular_file(f.raw / path));
      }
      ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
    }
    ASSERT_EQ(Read(f.session), f.session_bytes);
    ASSERT_EQ(Read(config), bytes);
    ASSERT_EQ(Read(index), index_bytes);
    ASSERT_EQ(Read(root / "saved.md"), std::string("private needle"));
    ASSERT_EQ(Read(controls / "state.md"), std::string("private needle"));
    ASSERT_FALSE(fs::exists(root / "new.md"));
    ASSERT_FALSE(fs::exists(root / "moved.md"));
    ASSERT_FALSE(fs::exists(f.local / "notebooks" / f.book));
  }
  vxcore_test::remove_reparse_dir(internal);
  vxcore_test::remove_reparse_dir(fs_path_to_utf8(external));

  // With only the child granted, a read-only ancestor still blocks publication.
  session["notebooks"][1]["readOnly"] = true;
  ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(f.raw), fs_path_to_utf8(external)));
  for (const auto &registered : {f.raw, external}) {
    session["notebooks"][1]["rootFolder"] = normalize_path(fs_path_to_utf8(registered));
    f.session_bytes = session.dump();
    write_file(fs_path_to_utf8(f.session), f.session_bytes);
    Local selected;
    ASSERT_EQ(selected.Start(&child, 1), 0);
    ASSERT_EQ(selected.admission.roots.size(), 1u);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(selected.context.handle, child, "", "new.md"),
              VXCORE_ERR_READ_ONLY);
  }
  vxcore_test::remove_reparse_dir(fs_path_to_utf8(external));
  ASSERT_EQ(Read(f.session), f.session_bytes);
  ASSERT_FALSE(fs::exists(root / "new.md"));
  return 0;
}

int AmbiguousRegistration() {
  Fixture f;
  ASSERT_EQ(f.Seed(true), 0);
  const auto parent = f.plain.c_str();
  const auto alias = fs_path_to_utf8(f.base / "external");
  auto session = Json::parse(f.session_bytes);
  session["notebooks"][0]["rootFolder"] = normalize_path(alias);
  f.session_bytes = session.dump();
  write_file(fs_path_to_utf8(f.session), f.session_bytes);
  // Neither a second spelling of the same root nor a dangling junction
  // establishes a safe boundary for the selected registration.
  for (const auto &target : {f.raw, f.base / "missing"}) {
    ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(target), alias));
    Local local;
    ASSERT_EQ(local.Start(&parent, 1), 0);
    ASSERT_TRUE(local.admission.roots.empty());
    char *text = nullptr;
    ASSERT_EQ(vxcore_notebook_list(local.context.handle, &text), VXCORE_OK);
    ASSERT_TRUE(Json::parse(Take(text)).empty());
    vxcore_test::remove_reparse_dir(alias);
  }
  return f.Unchanged();
}

int NestedBundledRegistration() {
  Fixture f;
  ASSERT_EQ(f.Seed(true), 0);
  const auto parent = f.book.c_str();
  const auto child = f.bundled / "one" / "two";
  ASSERT_TRUE(fs::remove(child));
  fs::rename(f.raw, child);
  auto session = Json::parse(f.session_bytes);
  session["notebooks"][1]["rootFolder"] = normalize_path(fs_path_to_utf8(child));
  f.session_bytes = session.dump();
  write_file(fs_path_to_utf8(f.session), f.session_bytes);
  const auto index = f.bundled / "vx_notebook" / "contents" / "one" / "vx.json";
  const auto before = Json::parse(Read(index));
  ASSERT_FALSE(before["folders"].empty());
  const auto db = Read(f.raw_db);
  {
    Local local;
    ASSERT_EQ(local.Start(&parent, 1), 0);
    auto ctx = local.context.handle;
    char *text = nullptr;
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, parent, "", "one/two/new.md"),
              VXCORE_ERR_NOT_FOUND);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, parent, "", "one/allowed.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(ctx, parent, "one", "allowed.md", &text), VXCORE_OK);
    vxcore_string_free(text);
    ASSERT_EQ(vxcore_folder_list_children(ctx, parent, "one", &text), VXCORE_OK);
    const auto listing = Json::parse(Take(text));
    ASSERT_TRUE(listing["folders"].empty());
    ASSERT_TRUE(listing["files"][0]["name"] == "allowed.md");
    ASSERT_EQ(vxcore_buffer_open(ctx, parent, "one/two/saved.md", &text), VXCORE_ERR_NOT_FOUND);
  }
  ASSERT_TRUE(Json::parse(Read(index))["folders"] == before["folders"]);
  ASSERT_TRUE(Read(f.raw_db) == db);
  ASSERT_FALSE(fs::exists(child / "new.md"));
  return f.Unchanged();
}

int WriteAdmission() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  char *text = nullptr;
  const auto id = f.book.c_str();
  {
    Context unowned;
    ASSERT_EQ(vxcore_context_begin_startup(&unowned.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_headless_startup(unowned.handle, nullptr, 0), VXCORE_OK);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(unowned.handle, id, "", "new.md"),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_file_create(unowned.handle, id, ".", "new.md", &text), VXCORE_ERR_READ_ONLY);
  }
  {
    Local selected;
    ASSERT_EQ(selected.Start(&id, 1), 0);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(selected.context.handle, f.plain.c_str(),
                                                    "saved.md", ""),
              VXCORE_ERR_NOT_FOUND);
  }
  {
    Local owner;
    ASSERT_EQ(owner.Start(), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, f.plain.c_str(), "saved.md", ""),
              VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "../raw/saved.md", ""),
              VXCORE_ERR_INVALID_PARAM);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "saved.md.vswp"),
              VXCORE_ERR_UNSUPPORTED);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "new.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(ctx, id, ".", "wrong.md", &text), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_file_create(ctx, f.plain.c_str(), ".", "new.md", &text), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_notebook_update_config(ctx, id, R"({"name":"changed"})"),
              VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_node_delete(ctx, id, "saved.md"), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_buffer_open(ctx, id, "saved.md", &text), VXCORE_OK);
    const auto buffer = Take(text);
    ASSERT_EQ(vxcore_buffer_save(ctx, buffer.c_str()), VXCORE_ERR_READ_ONLY);
    const auto source = f.bundled / "saved.md.vswp";
    const auto target = f.bundled / "new.md.vswp";
    write_file(fs_path_to_utf8(target), "target recovery");
    ASSERT_EQ(vxcore_file_create(ctx, id, ".", "new.md", &text), VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "new.md"), VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", "new.md"),
              VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", ""), VXCORE_OK);
    write_file(fs_path_to_utf8(source), "unsaved desktop content");
    ASSERT_EQ(vxcore_buffer_save(ctx, buffer.c_str()), VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_buffer_write_backup(ctx, buffer.c_str()), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_buffer_recover_backup(ctx, buffer.c_str()), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_buffer_discard_backup(ctx, buffer.c_str()), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_buffer_close(ctx, buffer.c_str()), VXCORE_OK);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", ""), VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", "other.md"),
              VXCORE_ERR_BUSY);
    ASSERT_EQ(Read(source), std::string("unsaved desktop content"));
    ASSERT_EQ(Read(target), std::string("target recovery"));
  }
  ASSERT_EQ(Read(f.bundled / "saved.md"), std::string("saved needle"));
  ASSERT_FALSE(fs::exists(f.bundled / "wrong.md"));
  ASSERT_FALSE(fs::exists(f.bundled / "new.md"));
  ASSERT_FALSE(fs::exists(f.raw / "new.md"));
  return f.Unchanged();
}

#ifndef _WIN32
int ReadOnlyBodyDoesNotStrandJournal() {
  Fixture f;
  ASSERT_EQ(f.Seed(true), 0);
  const auto note = f.bundled / "saved.md";
  const auto mode = fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read;
  const auto id = f.book.c_str();
  char *text = nullptr;
  {
    Local owner;
    ASSERT_EQ(owner.Start(), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "saved.md", ""), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_open(ctx, id, "saved.md", &text), VXCORE_OK);
    const auto buffer = Take(text);
    VxCoreBufferSaveHandle save = nullptr;
    ASSERT_EQ(vxcore_buffer_prepare_note_link_save(ctx, buffer.c_str(), "new", 3, "new", 3, "[]",
                                                   "[]", &save),
              VXCORE_OK);
    fs::permissions(note, mode);
    const auto error = vxcore_buffer_execute_save(save);
    vxcore_buffer_save_free(save);
    ASSERT_EQ(error, VXCORE_ERR_PERMISSION_DENIED);
  }
  const auto transactions = f.bundled / "vx_notebook" / "vx_transfer";
  ASSERT_TRUE(!fs::exists(transactions) || fs::is_empty(transactions));
  for (const bool offline : {true, false}) {
    Context restart;
    ASSERT_EQ(vxcore_context_begin_startup(&restart.handle), VXCORE_OK);
    ASSERT_EQ(offline ? vxcore_context_finish_headless_startup(restart.handle, nullptr, 0)
                      : vxcore_context_finish_startup(restart.handle),
              VXCORE_OK);
    ASSERT_EQ(vxcore_node_get_path_by_id(restart.handle, id, f.bundled_file.c_str(), &text),
              VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("saved.md"));
    ASSERT_EQ(Read(note), std::string("saved needle"));
    ASSERT_TRUE((fs::status(note).permissions() & fs::perms::mask) == mode);
  }
  return 0;
}
#endif

int WriteRestart() {
  for (bool warm : {false, true}) {
    Fixture f;
    ASSERT_EQ(f.Seed(true, warm), 0);
    std::string created_book, created_raw;
    char *text = nullptr;
    {
      Local owner;
      ASSERT_EQ(owner.Start(), 0);
      auto ctx = owner.context.handle;
      for (const auto &id : {f.book, f.plain}) {
        const auto key = id.c_str();
        ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, key, "", "one/two/new.md"), VXCORE_OK);
        ASSERT_EQ(vxcore_file_create(ctx, key, "one/two", "new.md", &text), VXCORE_OK);
        (id == f.book ? created_book : created_raw) = Take(text);
#ifndef _WIN32
        const auto note = (id == f.book ? f.bundled : f.raw) / "saved.md";
        const auto mode = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read;
        fs::permissions(note, mode);
#endif
        ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, key, "saved.md", ""), VXCORE_OK);
        ASSERT_EQ(vxcore_buffer_open(ctx, key, "saved.md", &text), VXCORE_OK);
        const auto buffer = Take(text);
        const std::string content = "updated\r\n";
        if (id == f.book) {
          VxCoreBufferSaveHandle save = nullptr;
          ASSERT_EQ(vxcore_buffer_prepare_note_link_save(ctx, buffer.c_str(), content.data(),
                                                         content.size(), content.data(),
                                                         content.size(), "[]", "[]", &save),
                    VXCORE_OK);
          ASSERT_EQ(vxcore_buffer_execute_save(save), VXCORE_OK);
          ASSERT_EQ(vxcore_buffer_complete_save(ctx, buffer.c_str(), save), VXCORE_OK);
          vxcore_buffer_save_free(save);
        } else {
          ASSERT_EQ(
              vxcore_buffer_set_content_raw(ctx, buffer.c_str(), content.data(), content.size()),
              VXCORE_OK);
          ASSERT_EQ(vxcore_buffer_save(ctx, buffer.c_str()), VXCORE_OK);
        }
#ifndef _WIN32
        ASSERT_TRUE((fs::status(note).permissions() & fs::perms::mask) == mode);
#endif
        ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, key, "saved.md", "moved.md"),
                  VXCORE_OK);
        ASSERT_EQ(vxcore_node_rename(ctx, key, "saved.md", "moved.md"), VXCORE_OK);
        ASSERT_EQ(vxcore_buffer_close(ctx, buffer.c_str()), VXCORE_OK);
        ASSERT_EQ(Read((id == f.book ? f.bundled : f.raw) / "moved.md"), content);
        ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, key, &text), VXCORE_OK);
        ASSERT_NULL(text);
      }
      ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
    }
    ASSERT_EQ(Read(f.session), f.session_bytes);
    ASSERT_EQ(Read(f.config), f.config_bytes);
    ASSERT_EQ(Read(f.app_config), std::string(R"({"autoSyncDebounceSeconds":77,"future":true})"));
    ASSERT_FALSE(fs::exists(f.local / "activity.db"));
    for (bool headless : {true, false}) {
      Context restart;
      ASSERT_EQ(vxcore_context_begin_startup(&restart.handle), VXCORE_OK);
      auto ctx = restart.handle;
      ASSERT_EQ(headless ? vxcore_context_finish_headless_startup(ctx, nullptr, 0)
                         : vxcore_context_finish_startup(ctx),
                VXCORE_OK);
      for (const auto &id : {f.book, f.plain}) {
        const auto &created = id == f.book ? created_book : created_raw;
        const auto &renamed = id == f.book ? f.bundled_file : f.raw_file;
        ASSERT_EQ(vxcore_node_get_path_by_id(ctx, id.c_str(), created.c_str(), &text), VXCORE_OK);
        ASSERT_EQ(Take(text), std::string("one/two/new.md"));
        ASSERT_EQ(vxcore_node_get_path_by_id(ctx, id.c_str(), renamed.c_str(), &text), VXCORE_OK);
        ASSERT_EQ(Take(text), std::string("moved.md"));
      }
    }
  }
  return 0;
}

// A valid empty local repository exercises libgit2's existing-repository open
// branch. No remote is created or contacted by these tests.
void SeedGit(const fs::path &directory, const std::string &url) {
  fs::create_directories(directory / "refs" / "heads");
  fs::create_directories(directory / "objects");
  write_file(fs_path_to_utf8(directory / "HEAD"), "ref: refs/heads/main\n");
  write_file(fs_path_to_utf8(directory / "config"),
             "[core]\n\trepositoryformatversion = 0\n\tbare = false\n\tworktree = ../..\n"
             "[remote \"origin\"]\n\turl = " +
                 url + "\n");
}

int UnsafeSyncState() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  const auto sync = f.bundled / "vx_notebook" / "vx_sync";
  SeedGit(sync, "file:///unused");
  const auto rebase = sync / "rebase-merge";
  fs::create_directory(rebase);
  const auto dav = sync / "webdav";
  const auto pending = dav / "pending.json";
  Local owner;
  ASSERT_EQ(owner.Start(), 0);
  auto ctx = owner.context.handle;
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, f.book.c_str(), "saved.md", ""),
            VXCORE_ERR_SYNC_IN_PROGRESS);
  ASSERT_TRUE(fs::remove(rebase));
  fs::create_directory(dav);
  Json state = {{"version", 1},
                {"notebookId", f.book},
                {"remoteUrl", "https://example.org/dav/"},
                {"usernameHash", std::string(64, 'a')}};
  Json journal = state;
  state["entries"] = state["conflicts"] = Json::object();
  journal["operationId"] = f.bundled_file;
  journal["operations"] = Json::array();
  write_file(fs_path_to_utf8(dav / "state.json"), state.dump());
  write_file(fs_path_to_utf8(pending), journal.dump());
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, f.book.c_str(), "saved.md", ""),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_EQ(Read(pending), journal.dump());
  ASSERT_FALSE(fs::exists(f.local / "offline"));
  return f.Unchanged();
}

int OfflineSyncLifecycle() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  const auto id = f.book.c_str();
  const auto storage = f.local / "offline";
  const auto sync = f.bundled / "vx_notebook" / "vx_sync";
  const std::string remote = "file:///private-route";
  auto config = Json::parse(f.config_bytes);
  config["syncEnabled"] = true;
  config["syncBackend"] = "git";
  config["syncRemoteUrl"] = remote;
  config["autoSyncEnabled"] = false;
  f.config_bytes = config.dump();
  write_file(fs_path_to_utf8(f.config), f.config_bytes);
  char *text = nullptr;
  std::string first, latest;
  fs::path marker;
  {
    Local owner;
    ASSERT_EQ(owner.Start(), 0);
    auto ctx = owner.context.handle;
    const auto metadata = f.bundled / "vx_notebook" / "contents" / "vx.json";
    const auto before = Read(metadata);
    write_file(fs_path_to_utf8(storage), "not a directory");
    ASSERT_NE(vxcore_notebook_prepare_offline_write(ctx, id, "", "new.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(ctx, id, ".", "new.md", &text), VXCORE_ERR_READ_ONLY);
    ASSERT_FALSE(fs::exists(f.bundled / "new.md"));
    ASSERT_EQ(Read(metadata), before);
    ASSERT_TRUE(fs::remove(storage));
    // A crash or hook veto after this call leaves a conservative dirty intent.
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "vetoed.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
    ASSERT_NOT_NULL(text);
    first = Take(text);
    ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, first.c_str()), VXCORE_ERR_READ_ONLY);
    ASSERT_FALSE(fs::exists(sync));
  }
  ASSERT_EQ(f.Unchanged(), 0);
  for (const auto &entry : fs::directory_iterator(storage)) {
    if (entry.path().extension() == ".json") marker = entry.path();
  }
  ASSERT_FALSE(marker.empty());
  const auto bytes = Read(marker);
  ASSERT_TRUE(bytes.find("private-route") == std::string::npos);
  {
    Local owner;
    ASSERT_EQ(owner.Start(), 0);
    auto ctx = owner.context.handle;
    write_file(fs_path_to_utf8(marker), "{broken");
    ASSERT_NE(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
    ASSERT_NULL(text);
    ASSERT_NE(vxcore_notebook_prepare_offline_write(ctx, id, "", "new.md"), VXCORE_OK);
    ASSERT_EQ(Read(marker), std::string("{broken"));
    write_file(fs_path_to_utf8(marker), bytes);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "new.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(ctx, id, ".", "new.md", &text), VXCORE_OK);
    vxcore_string_free(text);
    ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
    ASSERT_NOT_NULL(text);
    latest = Take(text);
    ASSERT_NE(first, latest);
  }
  ASSERT_EQ(f.Unchanged(), 0);
  const auto current = Read(marker);
  const auto moved = f.base / "different-root";
  fs::rename(f.bundled, moved);
  auto session = Json::parse(f.session_bytes);
  session["notebooks"][0]["rootFolder"] = fs_path_to_utf8(moved);
  write_file(fs_path_to_utf8(f.session), session.dump());
  {
    Local owner;
    ASSERT_EQ(owner.Start(), 0);
    ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(owner.context.handle, id, &text),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_NULL(text);
  }
  fs::rename(moved, f.bundled);
  write_file(fs_path_to_utf8(f.session), f.session_bytes);
  SeedGit(sync, remote);
  Context desktop;
  ASSERT_EQ(vxcore_context_create(nullptr, &desktop.handle), VXCORE_OK);
  auto ctx = desktop.handle;
  ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "another.md"),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
  ASSERT_NOT_NULL(text);
  ASSERT_EQ(Take(text), latest);
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_ERR_SYNC_NOT_ENABLED);
  const auto route = Json({{"backend", "git"}, {"remoteUrl", remote}}).dump();
  ASSERT_EQ(vxcore_sync_enable(ctx, id, route.c_str(), nullptr), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, first.c_str()), VXCORE_ERR_INVALID_STATE);
  config["syncEnabled"] = false;
  write_file(fs_path_to_utf8(marker), "interrupted");
  ASSERT_NE(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_OK);
  ASSERT_EQ(Read(marker), std::string("interrupted"));
  write_file(fs_path_to_utf8(marker), current);
  ASSERT_EQ(vxcore_notebook_update_config(ctx, id, config.dump().c_str()), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_ERR_SYNC_NOT_ENABLED);
  config["syncEnabled"] = true;
  config["syncRemoteUrl"] = "file:///different";
  ASSERT_EQ(vxcore_notebook_update_config(ctx, id, config.dump().c_str()), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(text);
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(Read(marker), current);
  ASSERT_EQ(vxcore_notebook_update_config(ctx, id, f.config_bytes.c_str()), VXCORE_OK);
  write_file(fs_path_to_utf8(f.config), config.dump());  // Changed outside the live owner.
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(Read(marker), current);
  write_file(fs_path_to_utf8(f.config), f.config_bytes);
  ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, latest.c_str()), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
  ASSERT_NULL(text);
  ASSERT_FALSE(fs::exists(f.bundled / "vetoed.md"));
  return 0;
}

int OwnerModes() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  const auto book = f.book.c_str();
  const auto target = fs_path_to_utf8(f.base / "new");
  char *text = nullptr;
  bool created = false, trashed = false, recovery = false;
  {
    Context unsecured;
    ASSERT_EQ(vxcore_context_begin_startup(&unsecured.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_context_finish_owner_startup(unsecured.handle, true),
              VXCORE_ERR_INVALID_STATE);
  }
  {
    Local ordinary;
    ASSERT_EQ(ordinary.Start(&book, 1), 0);
    auto ctx = ordinary.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, book), VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, target.c_str(), "New", VXCORE_NOTEBOOK_BUNDLED,
                                             true, &text, &created),
              VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_notebook_check_owner_close(ctx, book), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, book, "saved.md", ""), VXCORE_OK);
    ASSERT_EQ(vxcore_node_trash(ctx, book, "saved.md", &trashed, &recovery), VXCORE_ERR_READ_ONLY);
  }
  for (bool registration : {true, false}) {
    Local command;
    ASSERT_EQ(command.StartOwner(registration), 0);
    auto ctx = command.context.handle;
    ASSERT_EQ(vxcore_buffer_list(ctx, &text), VXCORE_OK);
    ASSERT_TRUE(Json::parse(Take(text)).empty());
    ASSERT_EQ(vxcore_workspace_list(ctx, &text), VXCORE_OK);
    ASSERT_TRUE(Json::parse(Take(text)).empty());
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, book, "saved.md", ""),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_folder_create(ctx, book, ".", "blocked", &text), VXCORE_ERR_READ_ONLY);
    if (registration) {
      ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, book), VXCORE_ERR_INVALID_STATE);
      command.admission.deny = command.admission.roots.size() + 1;
      ASSERT_EQ(vxcore_notebook_owner_register(ctx, target.c_str(), "New", VXCORE_NOTEBOOK_BUNDLED,
                                               true, &text, &created),
                VXCORE_ERR_BUSY);
    } else {
      ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, f.plain.c_str()), VXCORE_ERR_READ_ONLY);
      ASSERT_EQ(vxcore_notebook_close(ctx, book), VXCORE_ERR_READ_ONLY);
    }
  }
  ASSERT_FALSE(created || trashed || recovery || path_exists(target));
  ASSERT_EQ(Read(f.bundled / "saved.md"), std::string("saved needle"));
  return f.Unchanged();
}

int OwnerRegistration() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  const auto target = fs_path_to_utf8(f.base / "owner");
  const auto missing = fs_path_to_utf8(f.base / "missing");
  const auto raw = fs_path_to_utf8(f.base / "existing");
  fs::create_directory(utf8_to_fs_path(raw));
  write_file(fs_path_to_utf8(f.base / "existing" / "raw.md"), "raw content");
  auto original = Json::parse(f.session_bytes);
  original["notebooks"][0]["future"] = Json::array({1, "unchanged"});
  original["notebooks"].push_back(
      {{"id", "phantom"}, {"type", "bundled"}, {"rootFolder", missing}, {"future", true}});
  write_file(fs_path_to_utf8(f.session), original.dump());
  std::string id, plain;
  char *text = nullptr;
  bool created = false;
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(true), 0);
    auto ctx = owner.context.handle;
    for (const auto &path : {missing, raw, fs_path_to_utf8(f.bundled / "nested")}) {
      ASSERT_EQ(vxcore_notebook_owner_register(ctx, path.c_str(), "New", VXCORE_NOTEBOOK_BUNDLED,
                                               true, &text, &created),
                VXCORE_ERR_ALREADY_EXISTS);
      ASSERT_NULL(text);
      ASSERT_FALSE(created);
    }
    ASSERT_FALSE(path_exists(missing));
    ASSERT_FALSE(fs::exists(f.bundled / "nested"));
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, target.c_str(), "New", VXCORE_NOTEBOOK_BUNDLED,
                                             true, &text, &created),
              VXCORE_OK);
    id = Take(text);
    ASSERT_TRUE(created);
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, raw.c_str(), "existing", VXCORE_NOTEBOOK_RAW,
                                             false, &text, &created),
              VXCORE_OK);
    plain = Take(text);
    ASSERT_FALSE(created);
    bool trusted = true;
    ASSERT_EQ(vxcore_notebook_is_trusted(ctx, id.c_str(), &trusted), VXCORE_OK);
    ASSERT_FALSE(trusted);
    ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
  }
  const auto saved = Json::parse(Read(f.session));
  auto expected = original;
  for (const auto &key : {id, plain}) {
    const auto &record = saved.at("notebooks").at(expected["notebooks"].size());
    ASSERT_TRUE(record["id"] == key && record["trusted"] == false);
    expected["notebooks"].push_back(record);
  }
  ASSERT_TRUE(saved == expected);
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(true), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_list(ctx, &text), VXCORE_OK);
    ASSERT_EQ(Json::parse(Take(text)).size(), 4u);
    const auto backup = f.base / "existing" / "raw.md.vswp";
    write_file(fs_path_to_utf8(backup), "unsaved");
    ASSERT_EQ(vxcore_notebook_check_owner_close(ctx, plain.c_str()), VXCORE_ERR_BUSY);
    ASSERT_EQ(vxcore_notebook_close(ctx, plain.c_str()), VXCORE_ERR_BUSY);
    ASSERT_EQ(Read(backup), std::string("unsaved"));
    ASSERT_TRUE(fs::remove(backup));
    for (const auto &key : {id, plain}) {
      ASSERT_EQ(vxcore_notebook_check_owner_close(ctx, key.c_str()), VXCORE_OK);
      ASSERT_EQ(vxcore_notebook_close(ctx, key.c_str()), VXCORE_OK);
      ASSERT_FALSE(fs::exists(f.local / "notebooks" / key));
    }
  }
  ASSERT_TRUE(Json::parse(Read(f.session)) == original);
  ASSERT_EQ(Read(f.base / "existing" / "raw.md"), std::string("raw content"));
  const auto metadata = f.base / "owner" / "vx_notebook" / "config.json";
  ASSERT_TRUE(Json::parse(Read(metadata))["id"] == id);
  original["notebooks"].back()["id"] = id;
  write_file(fs_path_to_utf8(f.session), original.dump());
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(true), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, target.c_str(), "", VXCORE_NOTEBOOK_BUNDLED,
                                             false, &text, &created),
              VXCORE_ERR_ALREADY_EXISTS);
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, target.c_str(), "owner", VXCORE_NOTEBOOK_RAW,
                                             false, &text, &created),
              VXCORE_ERR_ALREADY_EXISTS);
    ASSERT_FALSE(fs::exists(f.local / "notebooks" / id));
  }
  ASSERT_TRUE(Json::parse(Read(f.session)) == original);
  ASSERT_FALSE(fs::exists(f.local / "activity.db"));
  return 0;
}

int OwnerMutationRestart() {
  Fixture f;
  ASSERT_EQ(f.Seed(true, true), 0);
  const auto id = f.book.c_str();
  char *text = nullptr;
  std::string child;
  {
    Local offline;
    ASSERT_EQ(offline.Start(), 0);
    auto ctx = offline.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_offline_write(ctx, id, "", "one/two/child.md"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(ctx, id, "one/two", "child.md", &text), VXCORE_OK);
    child = Take(text);
  }
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(false), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, id), VXCORE_OK);
    ASSERT_EQ(vxcore_folder_create(ctx, f.plain.c_str(), ".", "blocked", &text),
              VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_node_get_path_by_id(ctx, id, child.c_str(), &text), VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("one/two/child.md"));
    ASSERT_EQ(vxcore_node_rename(ctx, id, "one", "renamed"), VXCORE_OK);
    ASSERT_EQ(vxcore_node_move_managed(ctx, id, "saved.md", "renamed/two"), VXCORE_OK);
  }
  ASSERT_EQ(Read(f.session), f.session_bytes);
  ASSERT_FALSE(fs::exists(f.local / "activity.db"));
  {
    Context desktop;
    ASSERT_EQ(vxcore_context_create(nullptr, &desktop.handle), VXCORE_OK);
    ASSERT_EQ(vxcore_node_get_path_by_id(desktop.handle, id, child.c_str(), &text), VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("renamed/two/child.md"));
    ASSERT_EQ(vxcore_node_get_path_by_id(desktop.handle, id, f.bundled_file.c_str(), &text),
              VXCORE_OK);
    ASSERT_EQ(Take(text), std::string("renamed/two/saved.md"));
  }
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(false), 0);
    auto ctx = owner.context.handle;
    bool trashed = false, recovery = false;
    ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, f.plain.c_str()), VXCORE_OK);
    ASSERT_EQ(vxcore_node_trash(ctx, f.plain.c_str(), "saved.md", &trashed, &recovery),
              VXCORE_ERR_UNSUPPORTED);
    ASSERT_FALSE(trashed || recovery);
    ASSERT_EQ(Read(f.raw / "saved.md"), std::string("saved needle"));
    ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, id), VXCORE_OK);
    ASSERT_EQ(vxcore_node_trash(ctx, id, "renamed/two/saved.md", &trashed, &recovery), VXCORE_OK);
    ASSERT_TRUE(trashed && !recovery);
    ASSERT_FALSE(fs::exists(f.bundled / "renamed" / "two" / "saved.md"));
    ASSERT_EQ(vxcore_notebook_get_recycle_bin_path(ctx, id, &text), VXCORE_OK);
    bool payload = false;
    for (const auto &entry : fs::recursive_directory_iterator(utf8_to_fs_path(Take(text)))) {
      if (entry.is_regular_file() && Read(entry.path()) == "saved needle") payload = true;
    }
    ASSERT_TRUE(payload);
  }
  Context restart;
  ASSERT_EQ(vxcore_context_create(nullptr, &restart.handle), VXCORE_OK);
  ASSERT_NE(vxcore_node_get_path_by_id(restart.handle, id, f.bundled_file.c_str(), &text),
            VXCORE_OK);
  return 0;
}

int OwnerPendingSync() {
  Fixture f;
  ASSERT_EQ(f.Seed(), 0);
  auto config = Json::parse(f.config_bytes);
  config["syncEnabled"] = true;
  config["syncBackend"] = "git";
  config["syncRemoteUrl"] = "file:///unused";
  write_file(fs_path_to_utf8(f.config), config.dump());
  const auto id = f.book.c_str();
  char *text = nullptr;
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(false), 0);
    auto ctx = owner.context.handle;
    ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, id), VXCORE_OK);
    ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id, &text), VXCORE_OK);
    ASSERT_NOT_NULL(text);
    const auto generation = Take(text);
    ASSERT_EQ(vxcore_notebook_ack_offline_sync(ctx, id, generation.c_str()), VXCORE_ERR_READ_ONLY);
    ASSERT_EQ(vxcore_folder_create(ctx, id, ".", "created", &text), VXCORE_OK);
    vxcore_string_free(text);
  }
  fs::path marker;
  for (const auto &entry : fs::directory_iterator(f.local / "offline")) {
    if (entry.path().extension() == ".json") marker = entry.path();
  }
  ASSERT_FALSE(marker.empty());
  write_file(fs_path_to_utf8(marker), "malformed");
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(false), 0);
    auto ctx = owner.context.handle;
    ASSERT_NE(vxcore_notebook_prepare_owner_mutation(ctx, id), VXCORE_OK);
    ASSERT_EQ(vxcore_folder_create(ctx, id, ".", "rejected", &text), VXCORE_ERR_READ_ONLY);
  }
  config["syncEnabled"] = false;
  write_file(fs_path_to_utf8(f.config), config.dump());
  {
    Local owner;
    ASSERT_EQ(owner.StartOwner(true), 0);
    ASSERT_EQ(vxcore_notebook_check_owner_close(owner.context.handle, id),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_notebook_close(owner.context.handle, id), VXCORE_ERR_INVALID_STATE);
  }
  ASSERT_EQ(Read(f.session), f.session_bytes);
  ASSERT_EQ(Read(marker), std::string("malformed"));
  ASSERT_TRUE(fs::is_directory(f.bundled / "created"));
  ASSERT_FALSE(fs::exists(f.bundled / "rejected"));
  return 0;
}

int OwnerTransferIntents() {
  Fixture f;
  ASSERT_EQ(f.Seed(true, true), 0);
  const auto peer = f.base / "peer";
  const auto root = fs_path_to_utf8(peer);
  const auto config = peer / "vx_notebook" / "config.json";
  fs::copy(f.bundled, peer, fs::copy_options::recursive);
  char *text = nullptr;
  bool created = false;
  const std::string legacy = "legacy-Book_01";
  auto metadata = Json::parse(Read(config));
  {
    Local registration;
    ASSERT_EQ(registration.StartOwner(true), 0);
    auto ctx = registration.context.handle;
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, root.c_str(), "", VXCORE_NOTEBOOK_BUNDLED, false,
                                             &text, &created),
              VXCORE_ERR_ALREADY_EXISTS);
    metadata["id"] = "../outside";
    write_file(fs_path_to_utf8(config), metadata.dump());
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, root.c_str(), "", VXCORE_NOTEBOOK_BUNDLED, false,
                                             &text, &created),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_FALSE(fs::exists(f.local / "outside"));
    metadata["id"] = legacy;
    write_file(fs_path_to_utf8(config), metadata.dump());
    ASSERT_EQ(vxcore_notebook_owner_register(ctx, root.c_str(), "", VXCORE_NOTEBOOK_BUNDLED, false,
                                             &text, &created),
              VXCORE_OK);
    ASSERT_EQ(Take(text), legacy);
    ASSERT_FALSE(created);
  }
  const auto session = Read(f.session);
  for (const auto &path : {f.config, config}) {
    auto current = Json::parse(Read(path));
    current["syncEnabled"] = true;
    current["syncBackend"] = "git";
    current["syncRemoteUrl"] = "file:///unused/" + current.at("id").get<std::string>();
    write_file(fs_path_to_utf8(path), current.dump());
  }
  std::vector<std::string> intents;
  {
    Local mutation;
    ASSERT_EQ(mutation.StartOwner(false), 0);
    auto ctx = mutation.context.handle;
    for (const auto &id : {f.book, legacy}) {
      ASSERT_EQ(vxcore_notebook_prepare_owner_mutation(ctx, id.c_str()), VXCORE_OK);
      ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(ctx, id.c_str(), &text), VXCORE_OK);
      ASSERT_NOT_NULL(text);
      intents.push_back(Take(text));
    }
    ASSERT_NE(intents.front(), intents.back());
    // A cancelled transfer must leave both durable generations, not replay work.
  }
  Local restart;
  ASSERT_EQ(restart.StartOwner(true), 0);
  size_t index = 0;
  for (const auto &id : {f.book, legacy}) {
    ASSERT_EQ(vxcore_notebook_get_pending_offline_sync(restart.context.handle, id.c_str(), &text),
              VXCORE_OK);
    ASSERT_NOT_NULL(text);
    ASSERT_EQ(Take(text), intents.at(index++));
    ASSERT_EQ(vxcore_notebook_check_owner_close(restart.context.handle, id.c_str()),
              VXCORE_ERR_INVALID_STATE);
  }
  ASSERT_EQ(Read(f.session), session);
  ASSERT_EQ(Read(peer / "saved.md"), Read(f.bundled / "saved.md"));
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
  RUN_TEST(RawWriteInterlocks);
  RUN_TEST(NestedRawRegistration);
  RUN_TEST(AmbiguousRegistration);
  RUN_TEST(NestedBundledRegistration);
  RUN_TEST(WriteAdmission);
#ifndef _WIN32
  RUN_TEST(ReadOnlyBodyDoesNotStrandJournal);
#endif
  RUN_TEST(WriteRestart);
  RUN_TEST(UnsafeSyncState);
  RUN_TEST(OfflineSyncLifecycle);
  RUN_TEST(OwnerModes);
  RUN_TEST(OwnerRegistration);
  RUN_TEST(OwnerMutationRestart);
  RUN_TEST(OwnerPendingSync);
  RUN_TEST(OwnerTransferIntents);
  return 0;
}
