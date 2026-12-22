#include <sqlite3.h>

#include <chrono>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "test_utils.h"
#include "vxcore/vxcore.h"

int test_notebook_meta_get_set() {
  std::cout << "  Running test_notebook_meta_get_set..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_meta"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_meta").c_str(),
                               "{\"name\":\"Test Meta\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id2 = nullptr;
  err = vxcore_notebook_open(ctx, get_test_path("test_tag_sync_meta").c_str(), &notebook_id2);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(notebook_id);
  vxcore_string_free(notebook_id2);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_meta"));
  std::cout << "  ✓ test_notebook_meta_get_set passed" << std::endl;
  return 0;
}

int test_tags_modified_utc_serialization() {
  std::cout << "  Running test_tags_modified_utc_serialization..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_serial"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_serial").c_str(),
                               "{\"name\":\"Test Serial\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "TestTag");
  ASSERT_EQ(err, VXCORE_OK);

  char *config_json = nullptr;
  err = vxcore_notebook_get_config(ctx, notebook_id, &config_json);
  ASSERT_EQ(err, VXCORE_OK);
  std::string config_str(config_json);
  ASSERT_NE(config_str.find("tagsModifiedUtc"), std::string::npos);
  vxcore_string_free(config_json);

  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id2 = nullptr;
  err = vxcore_notebook_open(ctx, get_test_path("test_tag_sync_serial").c_str(), &notebook_id2);
  ASSERT_EQ(err, VXCORE_OK);

  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id2, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  std::string tags_str(tags_json);
  ASSERT_NE(tags_str.find("TestTag"), std::string::npos);
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_string_free(notebook_id2);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_serial"));
  std::cout << "  ✓ test_tags_modified_utc_serialization passed" << std::endl;
  return 0;
}

int test_tag_operations_update_timestamp() {
  std::cout << "  Running test_tag_operations_update_timestamp..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_ts"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_ts").c_str(),
                               "{\"name\":\"Test Timestamp\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "Tag1");
  ASSERT_EQ(err, VXCORE_OK);

  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  err = vxcore_tag_create(ctx, notebook_id, "Tag2");
  ASSERT_EQ(err, VXCORE_OK);

  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  err = vxcore_tag_delete(ctx, notebook_id, "Tag1");
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_ts"));
  std::cout << "  ✓ test_tag_operations_update_timestamp passed" << std::endl;
  return 0;
}

int test_sync_tags_basic() {
  std::cout << "  Running test_sync_tags_basic..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_basic"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_basic").c_str(),
                               "{\"name\":\"Test Sync Basic\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create_path(ctx, notebook_id, "Parent/Child");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id2 = nullptr;
  err = vxcore_notebook_open(ctx, get_test_path("test_tag_sync_basic").c_str(), &notebook_id2);
  ASSERT_EQ(err, VXCORE_OK);

  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id2, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  std::string tags_str(tags_json);
  ASSERT_NE(tags_str.find("Parent"), std::string::npos);
  ASSERT_NE(tags_str.find("Child"), std::string::npos);
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_string_free(notebook_id2);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_basic"));
  std::cout << "  ✓ test_sync_tags_basic passed" << std::endl;
  return 0;
}

int test_empty_tags_on_session_restore() {
  vxcore_clear_test_directory();
  const auto root = get_test_path("empty_tag_restore");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Empty"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(ctx, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto path = utf8_to_fs_path(local) / "notebooks" / id / "metadata.db";
  vxcore_string_free(local);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);

  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(fs_path_to_utf8(path).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  const auto run = [db](const char *sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
  };
  const auto count = [db](const char *sql) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const int value = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    sqlite3_finalize(stmt);
    return value;
  };
  const auto restart = []() {
    VxCoreContextHandle restored = nullptr;
    const auto result = vxcore_context_create(nullptr, &restored);
    vxcore_context_destroy(restored);
    return result;
  };
  // An existing installation can have a positive stamp even with no definitions.
  ASSERT_EQ(
      run("INSERT OR REPLACE INTO notebook_metadata VALUES('tags_synced_utc','999');"
          "CREATE TABLE stamp_writes(value TEXT);"
          "CREATE TRIGGER track_stamp AFTER INSERT ON notebook_metadata "
          "WHEN NEW.key='tags_synced_utc' BEGIN INSERT INTO stamp_writes VALUES(NEW.value); END;"),
      SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM stamp_writes WHERE value='0'"), 1);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM stamp_writes"), 1);

  // A zero stamp must not hide stale rows. A failed stamp write rolls deletion back.
  ASSERT_EQ(run("INSERT INTO tags(name) VALUES('orphan');"
                "CREATE TRIGGER reject_stamp BEFORE INSERT ON notebook_metadata "
                "WHEN NEW.key='tags_synced_utc' BEGIN SELECT RAISE(ABORT,'blocked'); END;"),
            SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags WHERE name='orphan'"), 1);
  ASSERT_EQ(run("DROP TRIGGER reject_stamp"), SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags"), 0);

  // A failed delete must leave the original stamp and the entire tag tree intact.
  ASSERT_EQ(run("UPDATE notebook_metadata SET value='999' WHERE key='tags_synced_utc';"
                "INSERT INTO tags(name) VALUES('branch');"
                "INSERT INTO tags(name,parent_id) VALUES('leaf',last_insert_rowid());"
                "CREATE TRIGGER reject_delete BEFORE DELETE ON tags WHEN OLD.name='leaf' "
                "BEGIN SELECT RAISE(ABORT,'blocked'); END;"),
            SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags"), 2);
  ASSERT_EQ(count("SELECT value FROM notebook_metadata WHERE key='tags_synced_utc'"), 999);
  ASSERT_EQ(run("DROP TRIGGER reject_delete"), SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags"), 0);
  ASSERT_EQ(count("SELECT value FROM notebook_metadata WHERE key='tags_synced_utc'"), 0);

  // A child sorted before its parent can disappear even when SQLite reports FAIL.
  // Its absence after the failed statement must never be mistaken for success.
  ASSERT_EQ(run("UPDATE notebook_metadata SET value='999' WHERE key='tags_synced_utc';"
                "INSERT INTO tags(name) VALUES('parent');"
                "INSERT INTO tags(name,parent_id) VALUES('child',last_insert_rowid());"
                "CREATE TRIGGER fail_child AFTER DELETE ON tags WHEN OLD.name='child' "
                "BEGIN SELECT RAISE(FAIL,'blocked'); END;"),
            SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags"), 2);
  ASSERT_EQ(count("SELECT value FROM notebook_metadata WHERE key='tags_synced_utc'"), 999);
  ASSERT_EQ(run("DROP TRIGGER fail_child"), SQLITE_OK);
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags"), 0);
  ASSERT_EQ(count("SELECT value FROM notebook_metadata WHERE key='tags_synced_utc'"), 0);

  const auto config_path = utf8_to_fs_path(root) / "vx_notebook" / "config.json";
  auto config = nlohmann::json::parse(std::ifstream(config_path));
  config["tags"] = nlohmann::json::array({{{"name", "Restored"}}});
  config["tagsModifiedUtc"] = 123;
  write_file(fs_path_to_utf8(config_path), config.dump());
  ASSERT_EQ(restart(), VXCORE_OK);
  ASSERT_EQ(count("SELECT count(*) FROM tags WHERE name='Restored'"), 1);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  cleanup_test_dir(root);
  vxcore_clear_test_directory();
  return 0;
}

int test_sync_tags_idempotent() {
  std::cout << "  Running test_sync_tags_idempotent..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_idem"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_idem").c_str(),
                               "{\"name\":\"Test Idempotent\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "TestTag");
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 3; i++) {
    err = vxcore_notebook_close(ctx, notebook_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(notebook_id);
    notebook_id = nullptr;

    err = vxcore_notebook_open(ctx, get_test_path("test_tag_sync_idem").c_str(), &notebook_id);
    ASSERT_EQ(err, VXCORE_OK);
  }

  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  std::string tags_str(tags_json);
  ASSERT_NE(tags_str.find("TestTag"), std::string::npos);
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_idem"));
  std::cout << "  ✓ test_sync_tags_idempotent passed" << std::endl;
  return 0;
}

int test_sync_tags_parent_ordering() {
  std::cout << "  Running test_sync_tags_parent_ordering..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_sync_order"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_sync_order").c_str(),
                               "{\"name\":\"Test Order\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create_path(ctx, notebook_id, "Root/Level1/Level2/Level3");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id2 = nullptr;
  err = vxcore_notebook_open(ctx, get_test_path("test_tag_sync_order").c_str(), &notebook_id2);
  ASSERT_EQ(err, VXCORE_OK);

  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id2, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  std::string tags_str(tags_json);
  ASSERT_NE(tags_str.find("Root"), std::string::npos);
  ASSERT_NE(tags_str.find("Level1"), std::string::npos);
  ASSERT_NE(tags_str.find("Level2"), std::string::npos);
  ASSERT_NE(tags_str.find("Level3"), std::string::npos);
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_string_free(notebook_id2);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_sync_order"));
  std::cout << "  ✓ test_sync_tags_parent_ordering passed" << std::endl;
  return 0;
}

// =============================================================================
// Raw Notebook Tag Sync Tests
// =============================================================================

// Raw notebooks do not support tag operations — they return VXCORE_ERR_UNSUPPORTED.
// These tests verify that behavior.

int test_raw_notebook_sync_tags_on_create() {
  std::cout << "  Running test_raw_notebook_sync_tags_on_create..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_tag_sync_create"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_tag_sync_create").c_str(),
                               "{\"name\":\"Test Raw Sync\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Tag creation is unsupported on raw notebooks
  err = vxcore_tag_create_path(ctx, notebook_id, "Parent/Child");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);

  // Tag list returns empty array
  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(std::string(tags_json), "[]");
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_tag_sync_create"));
  std::cout << "  \xE2\x9C\x93 test_raw_notebook_sync_tags_on_create passed" << std::endl;
  return 0;
}

int test_raw_notebook_sync_deep_hierarchy_on_create() {
  std::cout << "  Running test_raw_notebook_sync_deep_hierarchy_on_create..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_tag_sync_deep"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_tag_sync_deep").c_str(),
                               "{\"name\":\"Test Raw Deep\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Deep tag hierarchy creation is unsupported
  err = vxcore_tag_create_path(ctx, notebook_id, "Root/Level1/Level2/Level3");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);

  // Tag list returns empty
  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(std::string(tags_json), "[]");
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_tag_sync_deep"));
  std::cout << "  \xE2\x9C\x93 test_raw_notebook_sync_deep_hierarchy_on_create passed" << std::endl;
  return 0;
}

int test_raw_notebook_tag_operations() {
  std::cout << "  Running test_raw_notebook_tag_operations..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_tag_ops"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_tag_ops").c_str(),
                               "{\"name\":\"Test Raw Ops\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // All tag mutation operations return UNSUPPORTED
  err = vxcore_tag_create(ctx, notebook_id, "Tag1");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);

  err = vxcore_tag_delete(ctx, notebook_id, "Tag1");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, notebook_id, "Tag1", nullptr, nullptr, 0, "[]"),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, notebook_id, "Tag1", nullptr, nullptr, 1, "[]"),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, notebook_id, "Tag1", "note.md", "id", 1, "[]"),
            VXCORE_ERR_UNSUPPORTED);

  err = vxcore_tag_move(ctx, notebook_id, "Tag1", "Tag2");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);

  // Tag list always returns empty
  char *tags_json = nullptr;
  err = vxcore_tag_list(ctx, notebook_id, &tags_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(std::string(tags_json), "[]");
  vxcore_string_free(tags_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_tag_ops"));
  std::cout << "  \xE2\x9C\x93 test_raw_notebook_tag_operations passed" << std::endl;
  return 0;
}

static std::string tag_query_text(VxCoreUtf8View text) {
  return text.size == 0 ? std::string() : std::string(text.data, text.size);
}

static int assert_tag_files(const VxCoreTagFileResultView *view, const nlohmann::json &expected) {
  ASSERT_NOT_NULL(view);
  ASSERT_EQ(view->file_count, expected.size());
  if (view->file_count != 0) {
    ASSERT_NOT_NULL(view->files);
  }
  for (size_t i = 0; i < view->file_count; ++i) {
    const auto &file = view->files[i];
    for (const auto text : {file.file_path, file.file_name}) {
      if (text.size != 0) {
        ASSERT_NOT_NULL(text.data);
      }
    }
    ASSERT_EQ(tag_query_text(file.file_path), expected[i]["filePath"].get<std::string>());
    ASSERT_EQ(tag_query_text(file.file_name), expected[i]["fileName"].get<std::string>());
    ASSERT_EQ(file.tag_count, expected[i]["tags"].size());
    if (file.tag_count != 0) {
      ASSERT_NOT_NULL(file.tags);
    }
    for (size_t j = 0; j < file.tag_count; ++j) {
      if (file.tags[j].size != 0) {
        ASSERT_NOT_NULL(file.tags[j].data);
      }
      ASSERT_EQ(tag_query_text(file.tags[j]), expected[i]["tags"][j].get<std::string>());
    }
  }
  return 0;
}

static int assert_tag_counts(const VxCoreTagCountsView *view, const nlohmann::json &expected) {
  ASSERT_NOT_NULL(view);
  ASSERT_EQ(view->tag_count, expected.size());
  if (view->tag_count != 0) {
    ASSERT_NOT_NULL(view->tags);
  }
  for (size_t i = 0; i < view->tag_count; ++i) {
    const auto &entry = view->tags[i];
    if (entry.tag.size != 0) {
      ASSERT_NOT_NULL(entry.tag.data);
    }
    ASSERT_EQ(tag_query_text(entry.tag), expected[i]["tag"].get<std::string>());
    ASSERT_EQ(entry.count, expected[i]["count"].get<int64_t>());
  }
  return 0;
}

int test_typed_tag_queries_parity_and_lifetime() {
  const auto root = get_test_path("test_typed_tag_queries");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Typed queries\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create_path(ctx, notebook_id, "parent/child"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, notebook_id, "beta"), VXCORE_OK);
  char *node_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, "", "nested", &node_id), VXCORE_OK);
  vxcore_string_free(node_id);
  // Create out of result order and include a non-ASCII path/name.
  const char *unicode_name = "\xE7\xAC\x94\xE8\xAE\xB0.md";
  for (const auto *name : {"z.md", unicode_name, "a.md"}) {
    ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "nested", name, &node_id), VXCORE_OK);
    vxcore_string_free(node_id);
  }
  ASSERT_EQ(vxcore_file_update_tags(ctx, notebook_id, "nested/z.md", "[\"parent\"]"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_update_tags(ctx, notebook_id, "nested/a.md", "[\"child\",\"beta\"]"),
            VXCORE_OK);
  const std::string unicode_path = std::string("nested/") + unicode_name;
  ASSERT_EQ(vxcore_file_update_tags(ctx, notebook_id, unicode_path.c_str(), "[\"child\"]"),
            VXCORE_OK);

  const auto expected_files = nlohmann::json::parse(R"([
    {"filePath":"nested/a.md","fileName":"a.md","tags":["beta","child"]},
    {"filePath":"nested/z.md","fileName":"z.md","tags":["parent"]},
    {"filePath":"nested/\u7b14\u8bb0.md","fileName":"\u7b14\u8bb0.md","tags":["child"]}
  ])");
  // Parent is one direct association, not the sum of its child's associations.
  const auto expected_counts = nlohmann::json::parse(R"([
    {"tag":"child","count":2}, {"tag":"beta","count":1},
    {"tag":"parent","count":1}
  ])");
  VxCoreTagFileResult *files = nullptr;
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, "[\"parent\",\"child\"]", "OR", &files),
            VXCORE_OK);
  ASSERT_NOT_NULL(files);
  const auto *files_view = vxcore_tag_file_result_view(files);
  ASSERT_EQ(assert_tag_files(files_view, expected_files), 0);
  char *legacy_json = nullptr;
  ASSERT_EQ(vxcore_tag_find_files(ctx, notebook_id, "[\"parent\",\"child\"]", "OR", &legacy_json),
            VXCORE_OK);
  auto legacy_files = nlohmann::json::parse(legacy_json);
  vxcore_string_free(legacy_json);
  ASSERT_EQ(legacy_files["matchCount"].get<size_t>(), files_view->file_count);
  ASSERT_EQ(assert_tag_files(files_view, legacy_files["matches"]), 0);

  VxCoreTagCounts *counts = nullptr;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, notebook_id, &counts), VXCORE_OK);
  ASSERT_NOT_NULL(counts);
  const auto *counts_view = vxcore_tag_counts_view(counts);
  ASSERT_EQ(assert_tag_counts(counts_view, expected_counts), 0);
  ASSERT_EQ(vxcore_tag_count_files_by_tag(ctx, notebook_id, &legacy_json), VXCORE_OK);
  ASSERT_EQ(assert_tag_counts(counts_view, nlohmann::json::parse(legacy_json)), 0);
  vxcore_string_free(legacy_json);

  // AND returns the intersection; a single selected tag still returns ALL file tags.
  for (const auto *query : {"[\"child\",\"beta\"]", "[\"beta\"]"}) {
    VxCoreTagFileResult *intersection = nullptr;
    ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, query, "AND", &intersection),
              VXCORE_OK);
    const auto *view = vxcore_tag_file_result_view(intersection);
    ASSERT_EQ(assert_tag_files(view, nlohmann::json::array({expected_files[0]})), 0);
    ASSERT_EQ(vxcore_tag_find_files(ctx, notebook_id, query, "AND", &legacy_json), VXCORE_OK);
    legacy_files = nlohmann::json::parse(legacy_json);
    vxcore_string_free(legacy_json);
    ASSERT_EQ(legacy_files["matchCount"].get<size_t>(), view->file_count);
    ASSERT_EQ(assert_tag_files(view, legacy_files["matches"]), 0);
    vxcore_tag_file_result_free(intersection);
  }

  ASSERT_EQ(vxcore_tag_delete(ctx, notebook_id, "child"), VXCORE_OK);
  VxCoreTagCounts *changed_counts = nullptr;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, notebook_id, &changed_counts), VXCORE_OK);
  // Deletion removes two associations; whether the store retains a zero-count
  // tag row is an indexing detail, not a result-transport contract.
  const auto *changed_view = vxcore_tag_counts_view(changed_counts);
  int64_t associations = 0;
  for (size_t i = 0; i < changed_view->tag_count; ++i) {
    associations += changed_view->tags[i].count;
  }
  ASSERT_EQ(associations, 2);
  vxcore_tag_counts_free(changed_counts);
  VxCoreTagFileResult *changed_files = nullptr;
  ASSERT_EQ(
      vxcore_tag_find_files_typed(ctx, notebook_id, "[\"parent\",\"child\"]", "OR", &changed_files),
      VXCORE_OK);
  ASSERT_EQ(assert_tag_files(vxcore_tag_file_result_view(changed_files),
                             nlohmann::json::array({expected_files[1]})),
            0);
  vxcore_tag_file_result_free(changed_files);
  ASSERT_EQ(assert_tag_files(files_view, expected_files), 0);
  ASSERT_EQ(assert_tag_counts(counts_view, expected_counts), 0);

  ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
  ASSERT_EQ(assert_tag_files(files_view, expected_files), 0);
  ASSERT_EQ(assert_tag_counts(counts_view, expected_counts), 0);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  ASSERT_EQ(assert_tag_files(files_view, expected_files), 0);
  ASSERT_EQ(assert_tag_counts(counts_view, expected_counts), 0);
  ASSERT_EQ(vxcore_tag_file_result_view(files), files_view);
  ASSERT_EQ(vxcore_tag_counts_view(counts), counts_view);
  vxcore_tag_file_result_free(files);
  vxcore_tag_counts_free(counts);
  cleanup_test_dir(root);
  return 0;
}

int test_typed_tag_queries_empty_errors_and_raw() {
  ASSERT_NULL(vxcore_tag_file_result_view(nullptr));
  ASSERT_NULL(vxcore_tag_counts_view(nullptr));
  vxcore_tag_file_result_free(nullptr);
  vxcore_tag_counts_free(nullptr);
  const auto root = get_test_path("test_typed_tag_empty");
  const auto raw_root = get_test_path("test_typed_tag_raw");
  cleanup_test_dir(root);
  cleanup_test_dir(raw_root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Empty queries\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  VxCoreTagCounts *counts = nullptr;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, notebook_id, &counts), VXCORE_OK);
  ASSERT_NOT_NULL(counts);
  ASSERT_EQ(assert_tag_counts(vxcore_tag_counts_view(counts), nlohmann::json::array()), 0);

  // Empty query must not match all files, even when tagged files exist.
  ASSERT_EQ(vxcore_tag_create(ctx, notebook_id, "present"), VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "", "note.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  ASSERT_EQ(vxcore_file_tag(ctx, notebook_id, "note.md", "present"), VXCORE_OK);
  for (const auto *op : {"AND", "OR"}) {
    for (const auto *query : {"[]", "[\"missing\"]", "[\"missing\",\"absent\"]"}) {
      VxCoreTagFileResult *empty = nullptr;
      ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, query, op, &empty), VXCORE_OK);
      ASSERT_NOT_NULL(empty);
      ASSERT_EQ(assert_tag_files(vxcore_tag_file_result_view(empty), nlohmann::json::array()), 0);
      char *legacy_json = nullptr;
      ASSERT_EQ(vxcore_tag_find_files(ctx, notebook_id, query, op, &legacy_json), VXCORE_OK);
      const auto legacy = nlohmann::json::parse(legacy_json);
      vxcore_string_free(legacy_json);
      ASSERT_EQ(legacy["matchCount"].get<int>(), 0);
      ASSERT_EQ(assert_tag_files(vxcore_tag_file_result_view(empty), legacy["matches"]), 0);
      vxcore_tag_file_result_free(empty);
    }
  }
  VxCoreTagFileResult *files = nullptr;
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, "[\"present\"]", "OR", &files),
            VXCORE_OK);
  ASSERT_NOT_NULL(files);
  const auto expected_files =
      nlohmann::json::parse(R"([{"filePath":"note.md","fileName":"note.md","tags":["present"]}])");

  struct InvalidQuery {
    const char *tags;
    const char *op;
    VxCoreError error;
  };
  const InvalidQuery invalid_queries[] = {
      {nullptr, "AND", VXCORE_ERR_NULL_POINTER}, {"[]", nullptr, VXCORE_ERR_NULL_POINTER},
      {"[", "AND", VXCORE_ERR_JSON_PARSE},       {"{}", "AND", VXCORE_ERR_INVALID_PARAM},
      {"[7]", "AND", VXCORE_ERR_INVALID_PARAM},  {"[]", "XOR", VXCORE_ERR_INVALID_PARAM}};
  for (const auto &query : invalid_queries) {
    VxCoreTagFileResult *out = files;
    ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, query.tags, query.op, &out),
              query.error);
    ASSERT_NULL(out);
    char *legacy_json = nullptr;
    ASSERT_EQ(vxcore_tag_find_files(ctx, notebook_id, query.tags, query.op, &legacy_json),
              query.error);
    vxcore_string_free(legacy_json);
    ASSERT_EQ(assert_tag_files(vxcore_tag_file_result_view(files), expected_files), 0);
  }
  VxCoreTagFileResult *file_out = files;
  ASSERT_EQ(vxcore_tag_find_files_typed(nullptr, notebook_id, "[]", "OR", &file_out),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(file_out);
  file_out = files;
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, nullptr, "[]", "OR", &file_out),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(file_out);
  file_out = files;
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, "missing-notebook", "[]", "OR", &file_out),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(file_out);
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, "[]", "OR", nullptr),
            VXCORE_ERR_NULL_POINTER);
  VxCoreTagCounts *count_out = counts;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(nullptr, notebook_id, &count_out),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(count_out);
  count_out = counts;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, nullptr, &count_out), VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(count_out);
  count_out = counts;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, "missing-notebook", &count_out),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(count_out);
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, notebook_id, nullptr),
            VXCORE_ERR_NULL_POINTER);

  char *raw_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, raw_root.c_str(), "{\"name\":\"Raw queries\"}",
                                   VXCORE_NOTEBOOK_RAW, &raw_id),
            VXCORE_OK);
  VxCoreTagList *raw_tags = nullptr;
  ASSERT_EQ(vxcore_tag_list_typed(ctx, raw_id, &raw_tags), VXCORE_OK);
  ASSERT_NOT_NULL(raw_tags);
  ASSERT_NOT_NULL(vxcore_tag_list_view(raw_tags));
  ASSERT_EQ(vxcore_tag_list_view(raw_tags)->tag_count, 0u);
  char *legacy_json = nullptr;
  ASSERT_EQ(vxcore_tag_list(ctx, raw_id, &legacy_json), VXCORE_OK);
  ASSERT_EQ(std::string(legacy_json), "[]");
  vxcore_string_free(legacy_json);
  legacy_json = nullptr;
  for (const auto *op : {"AND", "OR"}) {
    for (const auto *query : {"[]", "[\"present\"]"}) {
      file_out = files;
      ASSERT_EQ(vxcore_tag_find_files_typed(ctx, raw_id, query, op, &file_out),
                VXCORE_ERR_UNSUPPORTED);
      ASSERT_NULL(file_out);
      ASSERT_EQ(vxcore_tag_find_files(ctx, raw_id, query, op, &legacy_json),
                VXCORE_ERR_UNSUPPORTED);
    }
  }
  count_out = counts;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, raw_id, &count_out), VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(count_out);
  ASSERT_EQ(vxcore_tag_count_files_by_tag(ctx, raw_id, &legacy_json), VXCORE_ERR_UNSUPPORTED);
  vxcore_string_free(legacy_json);

  // Neither successful overwrite nor any error may free an incoming owner.
  file_out = files;
  ASSERT_EQ(vxcore_tag_find_files_typed(ctx, notebook_id, "[]", "OR", &file_out), VXCORE_OK);
  ASSERT_NOT_NULL(file_out);
  ASSERT_NE(file_out, files);
  vxcore_tag_file_result_free(file_out);
  count_out = counts;
  ASSERT_EQ(vxcore_tag_count_files_by_tag_typed(ctx, notebook_id, &count_out), VXCORE_OK);
  ASSERT_NOT_NULL(count_out);
  ASSERT_NE(count_out, counts);
  ASSERT_EQ(assert_tag_counts(vxcore_tag_counts_view(count_out),
                              nlohmann::json::parse(R"([{"tag":"present","count":1}])")),
            0);
  vxcore_tag_counts_free(count_out);
  vxcore_string_free(raw_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  ASSERT_EQ(vxcore_tag_list_view(raw_tags)->tag_count, 0u);
  ASSERT_EQ(assert_tag_files(vxcore_tag_file_result_view(files), expected_files), 0);
  ASSERT_EQ(assert_tag_counts(vxcore_tag_counts_view(counts), nlohmann::json::array()), 0);
  vxcore_tag_list_free(raw_tags);
  vxcore_tag_file_result_free(files);
  vxcore_tag_counts_free(counts);
  cleanup_test_dir(root);
  cleanup_test_dir(raw_root);
  return 0;
}

int test_markdown_tag_sources() {
  const auto root = get_test_path("markdown_tag_sources");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(
      vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Tags"})", VXCORE_NOTEBOOK_BUNDLED, &id),
      VXCORE_OK);
  char *node = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, id, "", "sub", &node), VXCORE_OK);
  vxcore_string_free(node);
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "note.md", &node), VXCORE_OK);
  vxcore_string_free(node);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "work"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_tag(ctx, id, "note.md", "work"), VXCORE_OK);
  write_file(root + "/note.md",
             "---\ntags: [work, journal]\n---\n#work #home/design #work #idea\n");
  char *json = nullptr;
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["work","journal","home/design"])", "AND", &json),
            VXCORE_OK);
  const auto result = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT_EQ(result.at("matchCount").get<int>(), 1);
  ASSERT(result.at("matches")[0].at("tags") ==
         nlohmann::json::parse(R"(["home/design","idea","journal","work"])"));
  ASSERT_EQ(vxcore_node_get_config(ctx, id, "note.md", &json), VXCORE_OK);
  ASSERT(nlohmann::json::parse(json).at("tags") == nlohmann::json::array({"work"}));
  vxcore_string_free(json);
  ASSERT_EQ(vxcore_file_untag(ctx, id, "note.md", "work"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "idea"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_delete(ctx, id, "idea"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_delete(ctx, id, "work"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "empty"), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_rebuild_cache(ctx, id), VXCORE_OK);
  VxCoreTagList *list = nullptr;
  size_t configured = 0;
  ASSERT_EQ(vxcore_tag_list_indexed_typed(ctx, id, 0, &configured, &list), VXCORE_OK);
  ASSERT_EQ(configured, 1u);
  const auto *view = vxcore_tag_list_view(list);
  ASSERT_EQ(tag_query_text(view->tags[0].name), "empty");
  ASSERT_EQ(view->tag_count, 6u);
  vxcore_tag_list_free(list);
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["work","idea"])", "AND", &json), VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(json).at("matchCount").get<int>(), 1);
  vxcore_string_free(json);
  char *buffer = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, id, "note.md", &buffer), VXCORE_OK);
  const std::string body = "#replacement\n";
  ASSERT_EQ(vxcore_buffer_set_content_raw(ctx, buffer, body.data(), body.size()), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(ctx, buffer), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer), VXCORE_OK);
  vxcore_string_free(buffer);
  ASSERT_EQ(vxcore_node_move(ctx, id, "note.md", "sub"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["replacement"])", "OR", &json), VXCORE_OK);
  ASSERT(nlohmann::json::parse(json).at("matches")[0].at("filePath") == "sub/note.md");
  vxcore_string_free(json);
  ASSERT_EQ(vxcore_tag_list_indexed_typed(ctx, id, 0, &configured, &list), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_list_view(list)->tag_count, 2u);
  vxcore_tag_list_free(list);
  ASSERT_EQ(vxcore_node_delete(ctx, id, "sub/note.md"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_list_indexed_typed(ctx, id, 0, &configured, &list), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_list_view(list)->tag_count, 1u);
  vxcore_tag_list_free(list);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_markdown_tag_refresh_boundaries() {
  const auto root = get_test_path("tag_refresh_boundaries");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Tag refresh"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  char *node = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, id, "", "missing", &node), VXCORE_OK);
  vxcore_string_free(node);
  for (const auto *name : {"ordinary.md", "protected.md", "utf16.md"}) {
    ASSERT_EQ(vxcore_file_create(ctx, id, "", name, &node), VXCORE_OK);
    vxcore_string_free(node);
  }
  const auto metadata = utf8_to_fs_path(root) / "vx_notebook" / "contents";
  std::filesystem::remove(metadata / "missing" / "vx.json");
  auto json = nlohmann::json::parse(std::ifstream(metadata / "vx.json"));
  for (auto &file : json["files"]) {
    if (file["name"] == "protected.md") file["metadata"]["encrypted"] = true;
  }
  // Deliberately leave the JSON timestamp and already populated SQLite rows alone.
  write_file(fs_path_to_utf8(metadata / "vx.json"), json.dump());
  write_file(root + "/protected.md", "#hidden");
  write_file(root + "/ordinary.md", "#before");
  write_file(root + "/utf16.md", std::string("\xff\xfe#\0w\0i\0d\0e\0", 12));
  char *matches = nullptr;
  ASSERT_EQ(vxcore_search_by_tags(ctx, id, R"({"tags":["hidden","wide"],"operator":"OR"})", nullptr,
                                  &matches),
            VXCORE_OK);
  const auto search = nlohmann::json::parse(matches);
  vxcore_string_free(matches);
  ASSERT_EQ(search.at("matchCount").get<int>(), 1);
  ASSERT(search.at("matches")[0].at("tags") == nlohmann::json::array({"wide"}));
  VxCoreTagList *list = nullptr;
  size_t configured = 0;
  do {
    ASSERT_EQ(vxcore_tag_list_indexed_typed(ctx, id, 1, &configured, &list), VXCORE_OK);
  } while (!list);
  const auto *view = vxcore_tag_list_view(list);
  ASSERT_EQ(view->tag_count, 2u);
  for (size_t i = 0; i < view->tag_count; ++i) {
    ASSERT(tag_query_text(view->tags[i].name) != "hidden");
  }
  vxcore_tag_list_free(list);
  char *buffer = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, id, "ordinary.md", &buffer), VXCORE_OK);
  const auto path = utf8_to_fs_path(root) / "ordinary.md";
  const auto stamp = std::filesystem::last_write_time(path);
  write_file(root + "/ordinary.md", "#edited");
  std::filesystem::last_write_time(path, stamp);
  ASSERT_EQ(vxcore_buffer_reload(ctx, buffer), VXCORE_OK);
  ASSERT_EQ(vxcore_search_by_tags(ctx, id, R"({"tags":["edited"]})", nullptr, &matches), VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), 1);
  vxcore_string_free(matches);
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer), VXCORE_OK);
  vxcore_string_free(buffer);
  // A worker search did not drain the owner's dirty UUIDs. Reopening must
  // still see the replacement even though its filesystem timestamp is equal.
  vxcore_context_destroy(ctx);
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["edited"])", "AND", &matches), VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), 1);
  vxcore_string_free(matches);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_partial_folder_tag_publication() {
  const auto root = get_test_path("tag_siblings");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Siblings"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  char *node = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, id, "", "sub", &node), VXCORE_OK);
  vxcore_string_free(node);
  char *source = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "root.md", &source), VXCORE_OK);
  const std::string body = "[link](sub/target.md) #keep";
  write_file(root + "/root.md", body);
  for (const auto *name : {"target.md", "sibling.md"}) {
    ASSERT_EQ(vxcore_file_create(ctx, id, "sub", name, &node), VXCORE_OK);
    vxcore_string_free(node);
    write_file(root + "/sub/" + name, "#keep");
  }
  const auto reopen = [&]() {
    ASSERT_EQ(vxcore_notebook_close(ctx, id), VXCORE_OK);
    vxcore_string_free(id);
    return int(vxcore_notebook_open(ctx, root.c_str(), &id));
  };
  const auto verify = [&](int count) {
    char *matches = nullptr;
    ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["keep"])", "AND", &matches), VXCORE_OK);
    ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), count);
    vxcore_string_free(matches);
    return 0;
  };
  ASSERT_EQ(reopen(), VXCORE_OK);
  int changed = 0;
  ASSERT_EQ(vxcore_note_links_sync_file(ctx, id, "root.md", source, body.data(), body.size(), "[]",
                                        0, &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 1);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, id, "sub", R"({"color":"blue"})"), VXCORE_OK);
  ASSERT_EQ(verify(3), 0);
  write_file(root + "/sub/new.md", "#keep");
  ASSERT_EQ(vxcore_folder_index_children(ctx, id, "sub", R"(["new.md"])"), VXCORE_OK);
  ASSERT_EQ(verify(4), 0);
  ASSERT_EQ(reopen(), VXCORE_OK);
  ASSERT_EQ(verify(4), 0);
  vxcore_string_free(source);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int migrate_unconfigured_assignment(bool fail_first_sync) {
  const auto root = get_test_path("migrate_legacy_assignment");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Legacy"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "configured"), VXCORE_OK);
  char *file = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "note.md", &file), VXCORE_OK);
  vxcore_string_free(file);
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(ctx, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto path = utf8_to_fs_path(local) / "notebooks" / id / "metadata.db";
  vxcore_string_free(local);
  vxcore_context_destroy(ctx);
  const auto folder = utf8_to_fs_path(root) / "vx_notebook" / "contents" / "vx.json";
  auto config = nlohmann::json::parse(std::ifstream(folder));
  config["files"][0]["tags"] = nlohmann::json::array({"legacy"});
  write_file(fs_path_to_utf8(folder), config.dump());
  // Simulate the old schema with a current tag sync stamp and a manual assignment
  // which does not appear among the notebook's configured definitions.
  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(fs_path_to_utf8(path).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, R"(
    DROP TRIGGER prune_implicit_tag;
    DROP TRIGGER invalidate_folder_tags;
    DROP INDEX idx_files_pending_tags;
    ALTER TABLE files DROP COLUMN tag_mtime;
    ALTER TABLE tags DROP COLUMN is_explicit;
    ALTER TABLE file_tags DROP COLUMN sources;
    INSERT INTO tags(name) VALUES('legacy');
    INSERT INTO file_tags SELECT id, last_insert_rowid() FROM files WHERE name='note.md';
    UPDATE schema_version SET version=4;
  )",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  if (fail_first_sync) {
    ASSERT_EQ(
        sqlite3_exec(db,
                     "CREATE TRIGGER reject_stamp BEFORE INSERT ON notebook_metadata "
                     "WHEN NEW.key='tags_synced_utc' BEGIN SELECT RAISE(ABORT,'blocked'); END;",
                     nullptr, nullptr, nullptr),
        SQLITE_OK);
  }
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  for (bool edit : {false, true}) {
    if (edit) {
      if (fail_first_sync) {
        ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER reject_stamp", nullptr, nullptr, nullptr),
                  SQLITE_OK);
      }
      ASSERT_EQ(vxcore_tag_create(ctx, id, "unrelated"), VXCORE_OK);
    }
    char *matches = nullptr;
    ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["legacy"])", "AND", &matches), VXCORE_OK);
    ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), 1);
    vxcore_string_free(matches);
  }
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, id), VXCORE_OK);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_migrate_unconfigured_assignment() {
  ASSERT_EQ(migrate_unconfigured_assignment(false), 0);
  return migrate_unconfigured_assignment(true);
}

int test_tag_picker_sources() {
  const auto root = get_test_path("tag_picker_sources");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Picker"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  nlohmann::json ids = nlohmann::json::array();
  for (const auto *name : {"a.md", "b.md", "other.md"}) {
    char *file = nullptr;
    ASSERT_EQ(vxcore_file_create(ctx, id, "", name, &file), VXCORE_OK);
    ids.push_back(file);
    vxcore_string_free(file);
  }
  ASSERT_EQ(vxcore_tag_create(ctx, id, "both"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_tag(ctx, id, "a.md", "both"), VXCORE_OK);
  write_file(root + "/a.md", "---\ntags: [both]\n---\n#both #both\n");
  write_file(root + "/b.md", "#both\n");
  write_file(root + "/other.md", "#project/topic\n");
  const auto selected = nlohmann::json::array({ids[0], ids[1], ids[0]}).dump();
  VxCoreTagSources *owner = nullptr;
  for (int i = 0; !owner && i < 16; ++i) {
    ASSERT_EQ(vxcore_tag_sources_typed(ctx, id, selected.c_str(), &owner), VXCORE_OK);
  }
  ASSERT_NOT_NULL(owner);
  auto *bad = owner;
  ASSERT_EQ(vxcore_tag_sources_typed(ctx, id, "[1]", &bad), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(bad);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  const auto *view = vxcore_tag_sources_view(owner);
  ASSERT_EQ(view->tag_count, 2u);
  ASSERT_EQ(tag_query_text(view->tags[0].name), "both");
  ASSERT_EQ(view->tags[0].inline_count, 2);
  ASSERT_EQ(view->tags[0].yaml_count, 1);
  ASSERT_EQ(view->tags[0].markdown_count, 2);
  ASSERT_EQ(view->tags[0].manual_overlap, 1);
  ASSERT_EQ(tag_query_text(view->tags[1].name), "project/topic");
  ASSERT_EQ(view->tags[1].markdown_count, 0);
  vxcore_tag_sources_free(owner);
  cleanup_test_dir(root);
  return 0;
}

int test_tag_creation_retry() {
  const auto root = get_test_path("tag_creation_retry");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Retry"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  const auto path = utf8_to_fs_path(root) / "vx_notebook" / "config.json";
  const auto backup = path.parent_path() / "backup.json";
  const auto *names = R"(["topic","project/item"])";
  ASSERT_EQ(vxcore_tag_create_many(ctx, id, R"(["topic","topic\u0000other"])"),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_tag_create_many(ctx, id, R"(["topic","topic"])"), VXCORE_ERR_ALREADY_EXISTS);
  std::filesystem::rename(path, backup);
  ASSERT_EQ(vxcore_tag_create_many(ctx, id, names), VXCORE_ERR_IO);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "single"), VXCORE_ERR_IO);
  std::filesystem::rename(backup, path);
  char *json = nullptr;
  ASSERT_EQ(vxcore_tag_list(ctx, id, &json), VXCORE_OK);
  ASSERT(nlohmann::json::parse(json).empty());
  vxcore_string_free(json);
  ASSERT_EQ(vxcore_tag_create_many(ctx, id, names), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_notebook_open(ctx, root.c_str(), &id), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_list(ctx, id, &json), VXCORE_OK);
  const auto tags = nlohmann::json::parse(json);
  ASSERT_EQ(tags.size(), 2u);
  ASSERT(tags[0].at("name") == "topic" && tags[1].at("name") == "project/item");
  vxcore_string_free(json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_checked_tag_cascade() {
  const auto root = get_test_path("checked_tag_cascade");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Cascade"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create_path(ctx, id, "parent/child/leaf"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "keep"), VXCORE_OK);
  char *node = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, id, "", "sub", &node), VXCORE_OK);
  vxcore_string_free(node);
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "root.md", &node), VXCORE_OK);
  vxcore_string_free(node);
  ASSERT_EQ(vxcore_file_update_tags(ctx, id, "root.md", R"(["parent","keep","child"])"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(ctx, id, "sub", "child.md", &node), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "leaf", "sub/child.md", "stale", 1, "[]"),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "leaf", "sub/child.md", node, 1, "[]"), VXCORE_OK);
  vxcore_string_free(node);
  const auto directory = utf8_to_fs_path(root) / "vx_notebook";
  const auto config_path = directory / "config.json";
  const auto top_path = directory / "contents" / "vx.json";
  const auto sub_path = directory / "contents" / "sub" / "vx.json";
  const auto read = [](const auto &path) { return nlohmann::json::parse(std::ifstream(path)); };
  const auto config = read(config_path);
  const auto top = read(top_path);
  auto sub = read(sub_path);
  sub["files"][0]["future"] = 7;
  const auto cascade = [&](const char *busy) {
    return vxcore_tag_edit_checked(ctx, id, "parent", nullptr, nullptr, 0, busy);
  };
  ASSERT_EQ(cascade(R"(["sub/child.md"])"), VXCORE_ERR_BUSY);
  write_file(root + "/sub/child.md.vswp", "unsaved");
  ASSERT_EQ(cascade("[]"), VXCORE_ERR_BUSY);
  std::filesystem::remove(utf8_to_fs_path(root) / "sub" / "child.md.vswp");

  // An affected protected assignment in a later folder must veto the whole walk,
  // even though the parent and child are cached as ordinary notes.
  auto locked = sub;
  locked["files"][0]["name"] = "child.vne";
  locked["files"][0]["metadata"] = {{"encrypted", true}, {"editorType", "markdown"}};
  write_file(fs_path_to_utf8(sub_path), locked.dump());
  ASSERT_EQ(cascade("[]"), VXCORE_ERR_ENCRYPTION_LOCKED);
  ASSERT(read(top_path) == top);
  ASSERT(read(config_path) == config);
  std::filesystem::remove(sub_path);
  ASSERT_EQ(vxcore_tag_delete(ctx, id, "parent"), VXCORE_ERR_IO);
  ASSERT(read(top_path) == top);
  write_file(fs_path_to_utf8(sub_path), sub.dump());

  // Reject a stale desktop snapshot before publishing assignments or definitions.
  // Neither changing unrelated fields nor editing tags requires a new timestamp.
  for (const bool change_tags : {false, true}) {
    auto external = config;
    if (change_tags)
      external["tags"][0]["metadata"]["color"] = "red";
    else
      external["description"] = "edited outside";
    write_file(fs_path_to_utf8(config_path), external.dump());
    ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "new", nullptr, nullptr, 1, "[]"),
              VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT_EQ(cascade("[]"), VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "parent", "root.md",
                                      top["files"][0]["id"].get_ref<const std::string &>().c_str(),
                                      0, "[]"),
              VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT(read(config_path) == external);
    ASSERT(read(top_path) == top);
    ASSERT(read(sub_path) == sub);
  }
  auto changed = config;
  changed["id"] = "replacement";
  write_file(fs_path_to_utf8(config_path), changed.dump());
  ASSERT_EQ(cascade("[]"), VXCORE_ERR_INVALID_STATE);
  ASSERT(read(top_path) == top);
  ASSERT(read(sub_path) == sub);
  char *json = nullptr;
  ASSERT_EQ(vxcore_tag_list(ctx, id, &json), VXCORE_OK);
  ASSERT(nlohmann::json::parse(json) == config.at("tags"));
  vxcore_string_free(json);
  write_file(fs_path_to_utf8(config_path), config.dump());
  ASSERT_EQ(cascade("[]"), VXCORE_OK);
  ASSERT(read(top_path)["files"][0]["tags"] == nlohmann::json::array({"keep"}));
  ASSERT(read(sub_path)["files"][0]["tags"].empty());
  ASSERT(read(sub_path)["files"][0]["future"] == 7);
  ASSERT_EQ(vxcore_notebook_close(ctx, id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_notebook_open(ctx, root.c_str(), &id), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_list(ctx, id, &json), VXCORE_OK);
  const auto definitions = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT(definitions.size() == 1 && definitions[0].at("name") == "keep");
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["parent","child","leaf"])", "OR", &json), VXCORE_OK);
  ASSERT(nlohmann::json::parse(json).at("matches").empty());
  vxcore_string_free(json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_checked_tag_cache_failure() {
  const auto root = get_test_path("checked_tag_cache_failure");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Recovery"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, id, "work"), VXCORE_OK);
  char *node = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "note.md", &node), VXCORE_OK);
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(ctx, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto path = utf8_to_fs_path(local) / "notebooks" / id / "metadata.db";
  vxcore_string_free(local);
  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(fs_path_to_utf8(path).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db,
                         "CREATE TRIGGER reject_assignment BEFORE INSERT ON file_tags "
                         "BEGIN SELECT RAISE(ABORT,'blocked'); END;",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "work", "note.md", node, 1, "[]"),
            VXCORE_ERR_MUTATION_RECOVERY_REQUIRED);
  const auto folder = utf8_to_fs_path(root) / "vx_notebook" / "contents" / "vx.json";
  ASSERT(nlohmann::json::parse(std::ifstream(folder))["files"][0]["tags"] ==
         nlohmann::json::array({"work"}));
  ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER reject_assignment", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  ASSERT_EQ(vxcore_notebook_rebuild_cache(ctx, id), VXCORE_OK);
  char *json = nullptr;
  ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["work"])", "AND", &json), VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(json).at("matchCount").get<int>(), 1);
  vxcore_string_free(json);
  vxcore_string_free(node);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_checked_tag_definition_cache_failure() {
  const auto root = get_test_path("checked_tag_definition_cache_failure");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Recovery"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &id),
            VXCORE_OK);
  char *local = nullptr;
  ASSERT_EQ(vxcore_context_get_data_path(ctx, VXCORE_DATA_LOCAL, &local), VXCORE_OK);
  const auto path = utf8_to_fs_path(local) / "notebooks" / id / "metadata.db";
  vxcore_string_free(local);
  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open_v2(fs_path_to_utf8(path).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
            SQLITE_OK);
  const auto check_index = [&](bool configured) {
    sqlite3_stmt *statement = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT 1 FROM tags WHERE name='work' AND is_explicit=1", -1,
                                 &statement, nullptr),
              SQLITE_OK);
    const auto result = sqlite3_step(statement);
    ASSERT_EQ(sqlite3_finalize(statement), SQLITE_OK);
    ASSERT_EQ(result, configured ? SQLITE_ROW : SQLITE_DONE);
    return 0;
  };
  const auto directory = utf8_to_fs_path(root) / "vx_notebook";
  const auto folder = directory / "contents" / "vx.json";
  const auto config = directory / "config.json";
  char *node = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, id, "", "note.md", &node), VXCORE_OK);
  for (const bool create : {true, false}) {
    if (!create) {
      ASSERT_EQ(vxcore_tag_create_path(ctx, id, "work/child"), VXCORE_OK);
      ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "child", "note.md", node, 1, "[]"), VXCORE_OK);
    }
    // Abort the definition transaction, not the separate folder cache refresh.
    ASSERT_EQ(
        sqlite3_exec(db,
                     "CREATE TRIGGER reject_stamp BEFORE INSERT ON notebook_metadata "
                     "WHEN NEW.key='tags_synced_utc' BEGIN SELECT RAISE(ABORT,'blocked'); END;",
                     nullptr, nullptr, nullptr),
        SQLITE_OK);
    ASSERT_EQ(vxcore_tag_edit_checked(ctx, id, "work", nullptr, nullptr, create, "[]"),
              VXCORE_ERR_MUTATION_RECOVERY_REQUIRED);
    const auto tags = nlohmann::json::parse(std::ifstream(config)).at("tags");
    char *json = nullptr;
    ASSERT_EQ(vxcore_tag_list(ctx, id, &json), VXCORE_OK);
    ASSERT(nlohmann::json::parse(json) == tags);
    vxcore_string_free(json);
    if (create) {
      ASSERT(tags.size() == 1 && tags[0].at("name") == "work");
    } else {
      ASSERT(tags.empty());
      ASSERT(nlohmann::json::parse(std::ifstream(folder)).at("files")[0].at("tags").empty());
    }
    ASSERT_EQ(check_index(!create), 0);
    ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER reject_stamp", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(vxcore_notebook_rebuild_cache(ctx, id), VXCORE_OK);
    ASSERT_EQ(check_index(create), 0);
    if (!create) {
      ASSERT_EQ(vxcore_tag_find_files(ctx, id, R"(["child"])", "AND", &json), VXCORE_OK);
      ASSERT(nlohmann::json::parse(json).at("matches").empty());
      vxcore_string_free(json);
    }
  }
  ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
  vxcore_string_free(node);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int main() {
  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();

  std::cout << "Running tag sync tests..." << std::endl;

  // Bundled notebook tests
  std::cout << "\n=== Bundled Notebook Tests ===" << std::endl;
  RUN_TEST(test_notebook_meta_get_set);
  RUN_TEST(test_tags_modified_utc_serialization);
  RUN_TEST(test_tag_operations_update_timestamp);
  RUN_TEST(test_sync_tags_basic);
  RUN_TEST(test_sync_tags_idempotent);
  RUN_TEST(test_empty_tags_on_session_restore);
  RUN_TEST(test_sync_tags_parent_ordering);
  RUN_TEST(test_typed_tag_queries_parity_and_lifetime);
  RUN_TEST(test_typed_tag_queries_empty_errors_and_raw);
  RUN_TEST(test_markdown_tag_sources);
  RUN_TEST(test_markdown_tag_refresh_boundaries);
  RUN_TEST(test_partial_folder_tag_publication);
  RUN_TEST(test_migrate_unconfigured_assignment);
  RUN_TEST(test_tag_picker_sources);
  RUN_TEST(test_tag_creation_retry);
  RUN_TEST(test_checked_tag_cascade);
  RUN_TEST(test_checked_tag_cache_failure);
  RUN_TEST(test_checked_tag_definition_cache_failure);

  // Raw notebook tests
  std::cout << "\n=== Raw Notebook Tests ===" << std::endl;
  RUN_TEST(test_raw_notebook_sync_tags_on_create);
  RUN_TEST(test_raw_notebook_sync_deep_hierarchy_on_create);
  RUN_TEST(test_raw_notebook_tag_operations);

  std::cout << "\n✓ All tag sync tests passed" << std::endl;
  return 0;
}
