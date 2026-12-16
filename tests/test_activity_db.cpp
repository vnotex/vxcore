// test_activity_db: DB-internal tests for ActivityDb (Pattern B).
//
// Direct-compiles db/activity_db.cpp + db/db_manager.cpp + needed utils; links
// sqlite3 + nlohmann_json. Exercises schema init/migration, UPSERT increments,
// range aggregation, hot-file ranking, retain-on-delete, and migration no-op.

#include <sqlite3.h>

#include <nlohmann/json.hpp>

#include <string>

#include "db/activity_db.h"
#include "db/db_manager.h"
#include "test_utils.h"

using vxcore::db::ActivityDb;
using vxcore::db::DbManager;

namespace {

std::string DbPath() { return get_test_path("activity_db/activity.db"); }

void FreshDir() {
  cleanup_test_dir(get_test_path("activity_db"));
  create_directory(get_test_path("activity_db"));
}

int test_schema_init_and_version() {
  std::cout << "  Running test_schema_init_and_version..." << std::endl;
  FreshDir();

  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());
  ASSERT_EQ(adb.GetSchemaVersion(), ActivityDb::kActivitySchemaVersion);

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_migration_noop_on_same_version() {
  std::cout << "  Running test_migration_noop_on_same_version..." << std::endl;
  FreshDir();

  {
    DbManager db;
    ASSERT_TRUE(db.Open(DbPath()));
    ActivityDb adb(db.GetHandle());
    ASSERT_TRUE(adb.InitializeSchema());
    // Seed a row so we can verify data survives a second init.
    ASSERT_TRUE(adb.IncrementDaily("2026-07-10", "notes_created", 3));
  }

  // Re-open and re-init: must be a no-op that preserves data.
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());
  ASSERT_EQ(adb.GetSchemaVersion(), ActivityDb::kActivitySchemaVersion);

  std::string json = adb.GetRange("2026-07-10", "2026-07-10");
  auto j = nlohmann::json::parse(json);
  ASSERT_EQ(j["notesCreated"].get<int>(), 3);

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_daily_upsert_increments() {
  std::cout << "  Running test_daily_upsert_increments..." << std::endl;
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());

  ASSERT_TRUE(adb.IncrementDaily("2026-07-10", "notes_created", 1));
  ASSERT_TRUE(adb.IncrementDaily("2026-07-10", "notes_created", 1));
  ASSERT_TRUE(adb.IncrementDaily("2026-07-10", "notes_read", 5));
  ASSERT_TRUE(adb.IncrementDaily("2026-07-10", "notes_edited", 2));
  ASSERT_TRUE(adb.AddFocusTime("2026-07-10", 1000));
  ASSERT_TRUE(adb.AddFocusTime("2026-07-10", 500));

  // Invalid column rejected.
  ASSERT_FALSE(adb.IncrementDaily("2026-07-10", "bogus; DROP TABLE", 1));

  auto j = nlohmann::json::parse(adb.GetRange("2026-07-10", "2026-07-10"));
  ASSERT_EQ(j["notesCreated"].get<int>(), 2);
  ASSERT_EQ(j["notesRead"].get<int>(), 5);
  ASSERT_EQ(j["notesEdited"].get<int>(), 2);
  ASSERT_EQ(j["activeMs"].get<int>(), 1500);
  ASSERT_EQ(j["daily"].size(), 1u);

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_range_aggregation() {
  std::cout << "  Running test_range_aggregation..." << std::endl;
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());

  adb.IncrementDaily("2026-07-08", "notes_read", 1);
  adb.IncrementDaily("2026-07-09", "notes_read", 2);
  adb.IncrementDaily("2026-07-10", "notes_read", 4);
  // Outside range.
  adb.IncrementDaily("2026-07-20", "notes_read", 100);

  auto j = nlohmann::json::parse(adb.GetRange("2026-07-08", "2026-07-10"));
  ASSERT_EQ(j["notesRead"].get<int>(), 7);
  ASSERT_EQ(j["daily"].size(), 3u);

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_hot_files_ranking() {
  std::cout << "  Running test_hot_files_ranking..." << std::endl;
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());

  // file A: 2 reads + 1 edit = 3 (across two days)
  adb.UpsertFileActivity("2026-07-09", "nb1", "A", "a.md", 1, 0);
  adb.UpsertFileActivity("2026-07-10", "nb1", "A", "a.md", 1, 1);
  // file B: 10 reads = 10
  adb.UpsertFileActivity("2026-07-10", "nb1", "B", "b.md", 10, 0);
  // file C outside window
  adb.UpsertFileActivity("2026-07-01", "nb1", "C", "c.md", 50, 0);

  auto j = nlohmann::json::parse(adb.GetHotFiles("2026-07-08", "2026-07-11", 10));
  ASSERT_EQ(j["files"].size(), 2u);
  // B (score 10) ranks first, then A (score 3).
  ASSERT_EQ(j["files"][0]["fileId"].get<std::string>(), std::string("B"));
  ASSERT_EQ(j["files"][0]["score"].get<int>(), 10);
  ASSERT_EQ(j["files"][1]["fileId"].get<std::string>(), std::string("A"));
  ASSERT_EQ(j["files"][1]["score"].get<int>(), 3);

  // Limit honored.
  auto j1 = nlohmann::json::parse(adb.GetHotFiles("2026-07-08", "2026-07-11", 1));
  ASSERT_EQ(j1["files"].size(), 1u);

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_file_history_and_retain_on_delete() {
  std::cout << "  Running test_file_history_and_retain_on_delete..." << std::endl;
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());

  adb.UpsertFileActivity("2026-07-09", "nb1", "A", "old/a.md", 1, 0);
  adb.UpsertFileActivity("2026-07-10", "nb1", "A", "old/a.md", 0, 2);
  // Simulate a rename/move: path updates but rows retained.
  ASSERT_TRUE(adb.UpdateFilePath("nb1", "A", "new/a.md"));

  auto j = nlohmann::json::parse(adb.GetFileHistory("nb1", "A"));
  ASSERT_EQ(j["totalReads"].get<int>(), 1);
  ASSERT_EQ(j["totalEdits"].get<int>(), 2);
  ASSERT_EQ(j["daily"].size(), 2u);
  // Path was refreshed on all rows (retain-on-delete keeps last-known path).
  ASSERT_EQ(j["daily"][0]["path"].get<std::string>(), std::string("new/a.md"));

  std::cout << "  ✓ passed" << std::endl;
  return 0;
}

int test_view_state_v1_migration_and_malformed_rows() {
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());
  ASSERT_TRUE(adb.AddFocusTime("2026-07-11", 42));
  ASSERT_TRUE(adb.UpsertFileActivity("2026-07-11", "nb", "id", "file.md", 3, 4));
  // Reproduce a v1 database with both kinds of real accumulated activity.
  ASSERT_EQ(sqlite3_exec(db.GetHandle(),
                         "DROP TABLE file_view_states; UPDATE schema_version SET version=1;",
                         nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_TRUE(adb.InitializeSchema());
  ASSERT_EQ(adb.GetSchemaVersion(), 2);
  ASSERT_TRUE(adb.UpsertViewState("nb", "id", "markdown.edit", 1, R"({"cursorLine":5})", 20));
  ASSERT_TRUE(adb.UpsertViewState("nb", "id", "markdown.read", 1, R"({"topLine":7})", 21));
  ASSERT_TRUE(adb.UpsertViewState("nb", "id", "markdown.edit", 2, R"({"cursorLine":9})", 22));
  ASSERT_TRUE(adb.InitializeSchema());
  const auto daily = nlohmann::json::parse(adb.GetRange("2026-07-11", "2026-07-11"));
  ASSERT_EQ(daily["activeMs"].get<int>(), 42);
  const auto history = nlohmann::json::parse(adb.GetFileHistory("nb", "id"));
  ASSERT_EQ(history["totalReads"].get<int>(), 3);
  ASSERT_EQ(history["totalEdits"].get<int>(), 4);

  ASSERT_EQ(sqlite3_exec(db.GetHandle(), R"(
    INSERT INTO file_view_states VALUES ('nb','id','broken',1,'{',23),
                                        ('nb','id','invalid',1,'[]',23),
                                        ('nb','id','bad-version',-1,'{}',23);
  )", nullptr, nullptr, nullptr), SQLITE_OK);
  nlohmann::json states;
  ASSERT_TRUE(adb.GetViewStates("nb", "id", states));
  ASSERT_EQ(states.size(), 2u);
  ASSERT_EQ(states["markdown.edit"]["version"].get<int>(), 2);
  ASSERT_EQ(states["markdown.edit"]["state"]["cursorLine"].get<int>(), 9);
  ASSERT_EQ(states["markdown.read"]["state"]["topLine"].get<int>(), 7);
  ASSERT_TRUE(adb.GetViewStates("other", "id", states));
  ASSERT_TRUE(states.empty());
  return 0;
}

int test_view_state_retention_groups_by_document() {
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());
  // 9,999 ordinary files and two documents with the same UUID in different
  // notebooks. The newest document has an even older sibling surface.
  ASSERT_EQ(sqlite3_exec(db.GetHandle(), R"(
    WITH RECURSIVE ids(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM ids WHERE n<9999)
    INSERT INTO file_view_states SELECT 'nb', n, 'text', 1, '{}', n+10 FROM ids;
  )", nullptr, nullptr, nullptr), SQLITE_OK);
  ASSERT_TRUE(adb.UpsertViewState("old", "id", "markdown.read", 1, "{}", 2));
  ASSERT_TRUE(adb.UpsertViewState("old", "id", "markdown.edit", 1, "{}", 3));
  ASSERT_TRUE(adb.UpsertViewState("new", "id", "markdown.read", 1, "{}", 1));
  ASSERT_TRUE(adb.UpsertViewState("new", "id", "markdown.edit", 1, "{}", 10010));
  ASSERT_TRUE(adb.PruneViewStates());
  nlohmann::json states;
  ASSERT_TRUE(adb.GetViewStates("old", "id", states));
  ASSERT_TRUE(states.empty());
  ASSERT_TRUE(adb.GetViewStates("new", "id", states));
  ASSERT_EQ(states.size(), 2u);
  ASSERT_TRUE(adb.GetViewStates("nb", "1", states));
  ASSERT_EQ(states.size(), 1u);
  return 0;
}

int test_view_state_batch_rollback_and_retry() {
  FreshDir();
  DbManager db;
  ASSERT_TRUE(db.Open(DbPath()));
  ActivityDb adb(db.GetHandle());
  ASSERT_TRUE(adb.InitializeSchema());
  ASSERT_EQ(sqlite3_exec(db.GetHandle(), R"(
    CREATE TRIGGER reject_view BEFORE INSERT ON file_view_states
    BEGIN SELECT RAISE(ABORT, 'write failed'); END;
  )", nullptr, nullptr, nullptr), SQLITE_OK);
  const auto flush = [&] {
    ActivityDb::Batch batch(db);
    return batch.IsActive() && adb.AddFocusTime("2026-07-11", 42) &&
           adb.UpsertFileActivity("2026-07-11", "nb", "id", "file.md", 1, 0) &&
           adb.UpsertViewState("nb", "id", "text", 1, R"({"cursorLine":3})", 42) &&
           batch.Commit();
  };
  ASSERT_FALSE(flush());
  ASSERT_TRUE(sqlite3_get_autocommit(db.GetHandle()));
  ASSERT_EQ(sqlite3_exec(db.GetHandle(), "DROP TRIGGER reject_view;", nullptr, nullptr, nullptr),
            SQLITE_OK);
  ASSERT_TRUE(flush());
  const auto daily = nlohmann::json::parse(adb.GetRange("2026-07-11", "2026-07-11"));
  ASSERT_EQ(daily["activeMs"].get<int>(), 42);
  const auto history = nlohmann::json::parse(adb.GetFileHistory("nb", "id"));
  ASSERT_EQ(history["totalReads"].get<int>(), 1);
  nlohmann::json states;
  ASSERT_TRUE(adb.GetViewStates("nb", "id", states));
  ASSERT_EQ(states["text"]["state"]["cursorLine"].get<int>(), 3);
  return 0;
}

}  // namespace

int main() {
  RUN_TEST(test_schema_init_and_version);
  RUN_TEST(test_migration_noop_on_same_version);
  RUN_TEST(test_daily_upsert_increments);
  RUN_TEST(test_range_aggregation);
  RUN_TEST(test_hot_files_ranking);
  RUN_TEST(test_file_history_and_retain_on_delete);
  RUN_TEST(test_view_state_v1_migration_and_malformed_rows);
  RUN_TEST(test_view_state_retention_groups_by_document);
  RUN_TEST(test_view_state_batch_rollback_and_retry);
  std::cout << "All test_activity_db tests passed" << std::endl;
  return 0;
}
