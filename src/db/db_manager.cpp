#include "db_manager.h"

#include <sqlite3.h>

#include "db_schema.h"
#include "utils/logger.h"

namespace vxcore {
namespace db {

DbManager::DbManager() : db_(nullptr), db_path_() {}

DbManager::~DbManager() { Close(); }

bool DbManager::Open(const std::string &db_path, bool existing_only) {
  if (db_ != nullptr) {
    VXCORE_LOG_WARN("Database already open, closing previous connection");
    Close();
  }

  VXCORE_LOG_DEBUG("Opening database: %s", db_path.c_str());

  const int flags = SQLITE_OPEN_READWRITE | (existing_only ? 0 : SQLITE_OPEN_CREATE);
  int rc = sqlite3_open_v2(db_path.c_str(), &db_, flags, nullptr);
  if (rc != SQLITE_OK) {
    std::string error = GetLastError();
    VXCORE_LOG_ERROR("Failed to open database '%s': %s", db_path.c_str(), error.c_str());
    Close();
    return false;
  }

  db_path_ = db_path;

  // Enable foreign keys
  char* err_msg = nullptr;
  rc = sqlite3_exec(db_, "PRAGMA foreign_keys = ON;", nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to enable foreign keys: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    Close();
    return false;
  }

  if (existing_only) {
    // Reconciliation must never publish IDs that SQLite couldn't store.
    if (sqlite3_db_readonly(db_, "main") == 0) return true;
    Close();
    return false;
  }

  // Enable WAL mode for better concurrency
  rc = sqlite3_exec(db_, "PRAGMA journal_mode = WAL;", nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to enable WAL mode: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    Close();
    return false;
  }

  VXCORE_LOG_DEBUG("Database opened successfully: %s", db_path.c_str());
  return true;
}

void DbManager::Close() {
  if (db_ != nullptr) {
    VXCORE_LOG_DEBUG("Closing database: %s", db_path_.c_str());
    int rc = sqlite3_close_v2(db_);
    if (rc != SQLITE_OK) {
      VXCORE_LOG_WARN("Error closing database: %s", GetLastError().c_str());
    }
    db_ = nullptr;
    db_path_.clear();
  }
}

bool DbManager::IsOpen() const { return db_ != nullptr; }

std::string DbManager::GetPath() const { return db_path_; }

bool DbManager::HasCurrentSchema() const {
  // Unlike InitializeSchema this must not create missing tables, run upgrades
  // or stamp a partial database as current. Validate the columns without scans.
  sqlite3_stmt *stmt = nullptr;
  const bool current = sqlite3_prepare_v2(db_, "SELECT version FROM schema_version", -1, &stmt,
                                          nullptr) == SQLITE_OK &&
                       sqlite3_step(stmt) == SQLITE_ROW &&
                       sqlite3_column_type(stmt, 0) == SQLITE_INTEGER &&
                       sqlite3_column_int64(stmt, 0) == schema::kCurrentSchemaVersion &&
                       sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  if (!current) return false;
  return sqlite3_exec(db_, R"(
    SELECT id,uuid,parent_id,name,created_utc,modified_utc,metadata FROM folders LIMIT 0;
    SELECT id,uuid,folder_id,name,created_utc,modified_utc,metadata,attachments,tag_mtime
      FROM files LIMIT 0;
    SELECT id,name,parent_id,metadata,is_explicit FROM tags LIMIT 0;
    SELECT file_id,tag_id,sources FROM file_tags LIMIT 0;
    SELECT source_file_uuid,url,target_uuid FROM file_links LIMIT 0;
    SELECT key,value FROM notebook_metadata LIMIT 0;
  )",
                      nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool DbManager::InitializeSchema() {
  if (!IsOpen()) {
    VXCORE_LOG_ERROR("Cannot initialize schema: database not open");
    return false;
  }

  const auto execute = [this](const char *sql) {
    return sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
  };
  if (!execute("SAVEPOINT metadata_schema")) return false;

  // Older versions inserted one row per distinct version instead of replacing the old row.
  sqlite3_stmt* stmt = nullptr;
  bool ok = execute(schema::kCreateSchemaVersionTable) &&
            sqlite3_prepare_v2(db_, "SELECT COALESCE(MAX(version), 0) FROM schema_version", -1,
                               &stmt, nullptr) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW;
  const int version = ok ? sqlite3_column_int(stmt, 0) : 0;
  sqlite3_finalize(stmt);

  if (ok && version > schema::kCurrentSchemaVersion) {
    VXCORE_LOG_ERROR("Unsupported metadata schema version: %d", version);
    ok = false;
  }
  if (ok && version > 0 && version < 5) ok = execute(schema::kUpgradeToV5);
  if (ok) ok = execute(schema::GetInitializationScript().c_str());
  if (ok && version > 0 && version < 5) {
    // The old stamp cannot distinguish configured definitions from assignment-only
    // names. Reconcile once before the stale folders republish their memberships.
    ok = execute("DELETE FROM notebook_metadata WHERE key='tags_synced_utc'");
  }
  if (ok && version != schema::kCurrentSchemaVersion) {
    const std::string stamp = "DELETE FROM schema_version; INSERT INTO schema_version VALUES (" +
                              std::to_string(schema::kCurrentSchemaVersion) + ");";
    ok = execute(stamp.c_str());
  }
  if (!ok || !execute("RELEASE metadata_schema")) {
    VXCORE_LOG_ERROR("Failed to initialize metadata schema: %s", GetLastError().c_str());
    execute("ROLLBACK TO metadata_schema; RELEASE metadata_schema");
    return false;
  }

  VXCORE_LOG_DEBUG("Database schema initialized (version %d)", schema::kCurrentSchemaVersion);
  return true;
}

bool DbManager::RebuildDatabase() {
  if (!IsOpen()) {
    VXCORE_LOG_ERROR("Cannot rebuild database: database not open");
    return false;
  }

  VXCORE_LOG_DEBUG("Rebuilding database: %s", db_path_.c_str());

  // Drop all tables using centralized schema definition
  std::string drop_script = schema::GetDropAllTablesScript();

  char* err_msg = nullptr;
  int rc = sqlite3_exec(db_, drop_script.c_str(), nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to drop tables: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    return false;
  }

  // Recreate schema
  bool success = InitializeSchema();
  if (success) {
    VXCORE_LOG_DEBUG("Database rebuilt successfully");
  }
  return success;
}

bool DbManager::BeginTransaction() {
  if (!IsOpen()) {
    VXCORE_LOG_ERROR("Cannot begin transaction: database not open");
    return false;
  }

  char* err_msg = nullptr;
  int rc = sqlite3_exec(db_, "BEGIN TRANSACTION;", nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to begin transaction: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    return false;
  }
  return true;
}

bool DbManager::CommitTransaction() {
  if (!IsOpen()) {
    VXCORE_LOG_ERROR("Cannot commit transaction: database not open");
    return false;
  }

  char* err_msg = nullptr;
  int rc = sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to commit transaction: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    return false;
  }
  return true;
}

bool DbManager::RollbackTransaction() {
  if (!IsOpen()) {
    VXCORE_LOG_ERROR("Cannot rollback transaction: database not open");
    return false;
  }

  char* err_msg = nullptr;
  int rc = sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string error = err_msg ? err_msg : GetLastError();
    VXCORE_LOG_ERROR("Failed to rollback transaction: %s", error.c_str());
    if (err_msg) {
      sqlite3_free(err_msg);
    }
    return false;
  }
  return true;
}

std::string DbManager::GetLastError() const {
  if (db_ != nullptr) {
    return sqlite3_errmsg(db_);
  }
  return "Database not open";
}

}  // namespace db
}  // namespace vxcore
