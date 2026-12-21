#include "file_db.h"

#include <sqlite3.h>

#include <chrono>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>

#include "core/folder.h"
#include "core/note_links.h"
#include "tag_db.h"

namespace vxcore {
namespace db {

namespace {

// Split path into components by '/' separator
// Note: Paths should be cleaned (normalized to '/') before calling this function
std::vector<std::string> SplitPath(const std::string &path) {
  std::vector<std::string> components;
  size_t start = 0;
  size_t end = path.find('/');
  while (end != std::string::npos) {
    if (end != start) {
      components.push_back(path.substr(start, end - start));
    }
    start = end + 1;
    end = path.find('/', start);
  }
  if (start < path.size()) {
    components.push_back(path.substr(start));
  }
  return components;
}

constexpr int kMetadata = 1;
constexpr int kInline = 2;
constexpr int kFrontMatter = 4;
constexpr int kMarkdown = kInline | kFrontMatter;

bool IsProtected(const char *name, const char *metadata) {
  auto json = !metadata || !*metadata || std::string_view(metadata) == "{}"
                  ? nlohmann::json::object()
                  : nlohmann::json::parse(metadata, nullptr, false);
  return !NoteLinks::IsOrdinarySource({"", "", name, false, std::move(json)});
}

const char *ColumnText(sqlite3_stmt *stmt, int column) {
  return reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
}

std::optional<int64_t> ReadMtime(sqlite3_stmt *stmt, int column) {
  if (sqlite3_column_type(stmt, column) == SQLITE_NULL) return std::nullopt;
  return sqlite3_column_int64(stmt, column);
}

// Delete exhausted memberships first: an intermediate zero mask is never valid.
bool ClearTagSources(sqlite3 *db, int64_t file_id, int mask, const char *name = nullptr) {
  const char *statements[] = {
      "DELETE FROM file_tags WHERE file_id = ?1 AND (sources & ~?2) = 0 "
      "AND (?3 IS NULL OR tag_id = (SELECT id FROM tags WHERE name = ?3))",
      "UPDATE file_tags SET sources = sources & ~?2 WHERE file_id = ?1 AND (sources & ?2) != 0 "
      "AND (?3 IS NULL OR tag_id = (SELECT id FROM tags WHERE name = ?3))"};
  for (const char *sql : statements) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    const bool ok = sqlite3_bind_int64(stmt, 1, file_id) == SQLITE_OK &&
                    sqlite3_bind_int(stmt, 2, mask) == SQLITE_OK &&
                    sqlite3_bind_text(stmt, 3, name, -1, SQLITE_STATIC) == SQLITE_OK &&
                    sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (!ok) return false;
  }
  return true;
}

// A file assignment is not a notebook definition. Legacy metadata can refer to
// an undefined name, which must survive definition reconciliation on rebuild.
bool AddTagSource(sqlite3 *db, int64_t file_id, int source, const std::string *names,
                  size_t count) {
  if (!count) return true;
  sqlite3_stmt *tag = nullptr;
  sqlite3_stmt *link = nullptr;
  bool ok = sqlite3_prepare_v2(db,
                               "INSERT INTO tags(name, is_explicit) SELECT ?1, 0 "
                               "WHERE NOT EXISTS (SELECT 1 FROM tags WHERE name = ?1)",
                               -1, &tag, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(
                db,
                "INSERT INTO file_tags(file_id, tag_id, sources) VALUES(?1, "
                "(SELECT id FROM tags WHERE name = ?2), ?3) "
                "ON CONFLICT(file_id,tag_id) DO UPDATE SET sources = sources | excluded.sources",
                -1, &link, nullptr) == SQLITE_OK &&
            sqlite3_bind_int64(link, 1, file_id) == SQLITE_OK &&
            sqlite3_bind_int(link, 3, source) == SQLITE_OK;
  for (size_t i = 0; ok && i < count; ++i) {
    sqlite3_reset(tag);
    sqlite3_reset(link);
    ok = sqlite3_bind_text(tag, 1, names[i].c_str(), -1, SQLITE_STATIC) == SQLITE_OK &&
         sqlite3_step(tag) == SQLITE_DONE &&
         sqlite3_bind_text(link, 2, names[i].c_str(), -1, SQLITE_STATIC) == SQLITE_OK &&
         sqlite3_step(link) == SQLITE_DONE;
  }
  sqlite3_finalize(tag);
  sqlite3_finalize(link);
  return ok;
}

}  // namespace

FileDb::FileDb(sqlite3 *db) : db_(db) {}

std::string FileDb::GetLastError() const { return sqlite3_errmsg(db_); }

// --- Folder Operations ---

int64_t FileDb::CreateFolder(int64_t parent_id, const std::string &name, int64_t created_utc,
                             int64_t modified_utc) {
  // First insert with placeholder values
  const char *sql =
      "INSERT INTO folders (parent_id, name, created_utc, modified_utc, uuid, metadata) "
      "VALUES (?, ?, ?, ?, 'temp', '');";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  // Bind parameters (parent_id = -1 means NULL for root folders)
  if (parent_id == -1) {
    sqlite3_bind_null(stmt, 1);
  } else {
    sqlite3_bind_int64(stmt, 1, parent_id);
  }
  sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 3, created_utc);
  sqlite3_bind_int64(stmt, 4, modified_utc);

  rc = sqlite3_step(stmt);
  int64_t folder_id = -1;
  if (rc == SQLITE_DONE) {
    folder_id = sqlite3_last_insert_rowid(db_);
  }
  sqlite3_finalize(stmt);

  if (folder_id == -1) {
    return -1;
  }

  // Update with ID-based unique values
  const char *update_sql = "UPDATE folders SET uuid = ? WHERE id = ?;";
  rc = sqlite3_prepare_v2(db_, update_sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  std::string uuid = "_folder_" + std::to_string(folder_id);
  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, folder_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return (rc == SQLITE_DONE) ? folder_id : -1;
}

int64_t FileDb::CreateOrUpdateFolder(const std::string &uuid, int64_t parent_id,
                                     const std::string &name, int64_t created_utc,
                                     int64_t modified_utc, const std::string &metadata) {
  const char *sql =
      "INSERT OR REPLACE INTO folders (uuid, parent_id, name, created_utc, modified_utc, "
      "metadata) "
      "VALUES (?, ?, ?, ?, ?, ?);";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  if (parent_id == -1) {
    sqlite3_bind_null(stmt, 2);
  } else {
    sqlite3_bind_int64(stmt, 2, parent_id);
  }
  sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, created_utc);
  sqlite3_bind_int64(stmt, 5, modified_utc);
  sqlite3_bind_text(stmt, 6, metadata.c_str(), -1, SQLITE_TRANSIENT);
  // 6 parameters: uuid, parent_id, name, created_utc, modified_utc, metadata

  rc = sqlite3_step(stmt);
  int64_t folder_id = -1;
  if (rc == SQLITE_DONE) {
    folder_id = sqlite3_last_insert_rowid(db_);
  }

  sqlite3_finalize(stmt);
  return folder_id;
}

int64_t FileDb::InsertFolder(const std::string &uuid, int64_t parent_id, const std::string &name,
                             int64_t created_utc, int64_t modified_utc, const std::string &metadata,
                             bool *out_conflict) {
  if (out_conflict) {
    *out_conflict = false;
  }

  // Plain INSERT: a uuid collision must surface as an error, never replace an existing row.
  const char *sql =
      "INSERT INTO folders (uuid, parent_id, name, created_utc, modified_utc, metadata) "
      "VALUES (?, ?, ?, ?, ?, ?);";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  if (parent_id == -1) {
    sqlite3_bind_null(stmt, 2);
  } else {
    sqlite3_bind_int64(stmt, 2, parent_id);
  }
  sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, created_utc);
  sqlite3_bind_int64(stmt, 5, modified_utc);
  sqlite3_bind_text(stmt, 6, metadata.c_str(), -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  int64_t folder_id = -1;
  if (rc == SQLITE_DONE) {
    folder_id = sqlite3_last_insert_rowid(db_);
  } else if (out_conflict && (rc == SQLITE_CONSTRAINT ||
                              sqlite3_extended_errcode(db_) == SQLITE_CONSTRAINT_UNIQUE)) {
    *out_conflict = true;
  }

  sqlite3_finalize(stmt);
  return folder_id;
}

std::optional<DbFolderRecord> FileDb::GetFolder(int64_t folder_id) {
  const char *sql =
      "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
      "WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt, 1, folder_id);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFolderRecord folder;
  folder.id = sqlite3_column_int64(stmt, 0);
  folder.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  folder.parent_id =
      sqlite3_column_type(stmt, 2) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 2);
  folder.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  folder.created_utc = sqlite3_column_int64(stmt, 4);
  folder.modified_utc = sqlite3_column_int64(stmt, 5);
  folder.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));

  sqlite3_finalize(stmt);
  return folder;
}

std::optional<DbFolderRecord> FileDb::GetFolderByUuid(const std::string &uuid) {
  const char *sql =
      "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
      "WHERE uuid = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFolderRecord folder;
  folder.id = sqlite3_column_int64(stmt, 0);
  folder.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  folder.parent_id =
      sqlite3_column_type(stmt, 2) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 2);
  folder.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  folder.created_utc = sqlite3_column_int64(stmt, 4);
  folder.modified_utc = sqlite3_column_int64(stmt, 5);
  folder.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));

  sqlite3_finalize(stmt);
  return folder;
}

std::optional<DbFolderRecord> FileDb::GetFolderByName(int64_t parent_id, const std::string &name) {
  const char *sql;
  if (parent_id == -1) {
    sql =
        "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
        "WHERE parent_id IS NULL AND name = ?;";
  } else {
    sql =
        "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
        "WHERE parent_id = ? AND name = ?;";
  }

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  if (parent_id == -1) {
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_int64(stmt, 1, parent_id);
    sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  }

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFolderRecord folder;
  folder.id = sqlite3_column_int64(stmt, 0);
  folder.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  folder.parent_id =
      sqlite3_column_type(stmt, 2) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 2);
  folder.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  folder.created_utc = sqlite3_column_int64(stmt, 4);
  folder.modified_utc = sqlite3_column_int64(stmt, 5);
  folder.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));

  sqlite3_finalize(stmt);
  return folder;
}

std::optional<DbFolderRecord> FileDb::GetFolderByPath(const std::string &path) {
  // Handle empty path or root
  if (path.empty() || path == ".") {
    return std::nullopt;  // Root has no folder record
  }

  // Split path into components (expects cleaned path with "/" separator)
  std::vector<std::string> parts = SplitPath(path);
  if (parts.empty()) {
    return std::nullopt;
  }

  // Check for "." root folder (production DBs have one as the root container)
  int64_t parent_id = -1;  // Default: start from NULL (backward compat)
  auto root_folders = ListFolders(-1);
  for (const auto &rf : root_folders) {
    if (rf.name == ".") {
      parent_id = rf.id;
      break;
    }
  }

  std::optional<DbFolderRecord> folder;

  for (const auto &part : parts) {
    folder = GetFolderByName(parent_id, part);
    if (!folder.has_value()) {
      return std::nullopt;  // Path component not found
    }
    parent_id = folder->id;
  }

  return folder;
}

bool FileDb::UpdateFolder(int64_t folder_id, const std::string &name, int64_t modified_utc,
                          const std::string &metadata) {
  const char *sql = "UPDATE folders SET name = ?, modified_utc = ?, metadata = ? WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, modified_utc);
  sqlite3_bind_text(stmt, 3, metadata.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, folder_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

bool FileDb::DeleteFolder(int64_t folder_id) {
  // Foreign key cascade will handle deletion of children
  const char *sql = "DELETE FROM folders WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_int64(stmt, 1, folder_id);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

std::vector<DbFolderRecord> FileDb::ListFolders(int64_t parent_id) {
  const char *sql;
  if (parent_id == -1) {
    sql =
        "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
        "WHERE parent_id IS NULL ORDER BY name;";
  } else {
    sql =
        "SELECT id, uuid, parent_id, name, created_utc, modified_utc, metadata FROM folders "
        "WHERE parent_id = ? ORDER BY name;";
  }

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return {};
  }

  if (parent_id != -1) {
    sqlite3_bind_int64(stmt, 1, parent_id);
  }

  std::vector<DbFolderRecord> folders;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    DbFolderRecord folder;
    folder.id = sqlite3_column_int64(stmt, 0);
    folder.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
    folder.parent_id =
        sqlite3_column_type(stmt, 2) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 2);
    folder.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
    folder.created_utc = sqlite3_column_int64(stmt, 4);
    folder.modified_utc = sqlite3_column_int64(stmt, 5);
    folder.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
    folders.push_back(folder);
  }

  sqlite3_finalize(stmt);
  return folders;
}

std::string FileDb::GetFolderPath(int64_t folder_id) {
  std::vector<std::string> path_parts;

  int64_t current_id = folder_id;
  while (current_id != -1) {
    auto folder = GetFolder(current_id);
    if (!folder.has_value()) {
      break;
    }
    path_parts.push_back(folder->name);
    current_id = folder->parent_id;
  }

  // Build path from root to leaf (reverse the collected parts)
  std::string result;
  for (auto it = path_parts.rbegin(); it != path_parts.rend(); ++it) {
    if (!result.empty()) {
      result += "/";
    }
    result += *it;
  }

  return result;
}

bool FileDb::MoveFolder(int64_t folder_id, int64_t new_parent_id) {
  // Check for cycle: new_parent_id cannot be folder_id or any descendant of folder_id
  if (new_parent_id == folder_id) {
    return false;  // Cannot move folder to itself
  }

  // Check if new_parent_id is a descendant of folder_id
  int64_t current = new_parent_id;
  while (current != -1) {
    if (current == folder_id) {
      return false;  // Would create cycle
    }
    auto parent = GetFolder(current);
    if (!parent.has_value()) {
      break;
    }
    current = parent->parent_id;
  }

  const char *sql = "UPDATE folders SET parent_id = ?, modified_utc = ? WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  if (new_parent_id == -1) {
    sqlite3_bind_null(stmt, 1);
  } else {
    sqlite3_bind_int64(stmt, 1, new_parent_id);
  }

  // Get current timestamp for modified_utc
  auto now = std::chrono::system_clock::now();
  auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
  sqlite3_bind_int64(stmt, 2, millis.count());
  sqlite3_bind_int64(stmt, 3, folder_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

bool FileDb::MoveFile(int64_t file_id, int64_t new_folder_id) {
  const char *sql =
      "UPDATE files SET folder_id = ?, modified_utc = ?, tag_mtime = NULL WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_int64(stmt, 1, new_folder_id);

  // Get current timestamp for modified_utc
  auto now = std::chrono::system_clock::now();
  auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
  sqlite3_bind_int64(stmt, 2, millis.count());
  sqlite3_bind_int64(stmt, 3, file_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

// --- File Operations ---

int64_t FileDb::CreateFile(int64_t folder_id, const std::string &name, int64_t created_utc,
                           int64_t modified_utc, const std::vector<std::string> &tags) {
  // First insert with placeholder UUID
  const char *sql =
      "INSERT INTO files (folder_id, name, created_utc, modified_utc, uuid, metadata) "
      "VALUES (?, ?, ?, ?, 'temp', '');";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_int64(stmt, 1, folder_id);
  sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 3, created_utc);
  sqlite3_bind_int64(stmt, 4, modified_utc);

  rc = sqlite3_step(stmt);
  int64_t file_id = -1;
  if (rc == SQLITE_DONE) {
    file_id = sqlite3_last_insert_rowid(db_);
  }
  sqlite3_finalize(stmt);

  if (file_id == -1) {
    return -1;
  }

  // Update with ID-based unique UUID
  const char *update_sql = "UPDATE files SET uuid = ? WHERE id = ?;";
  rc = sqlite3_prepare_v2(db_, update_sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  std::string uuid = "_file_" + std::to_string(file_id);
  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, file_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    return -1;
  }

  // Add tags
  if (!tags.empty()) {
    SetFileTags(file_id, tags);
  }

  return file_id;
}

int64_t FileDb::CreateOrUpdateFile(const std::string &uuid, int64_t folder_id,
                                   const std::string &name, int64_t created_utc,
                                   int64_t modified_utc, const std::string &metadata) {
  const char *sql =
      "INSERT OR REPLACE INTO files (uuid, folder_id, name, created_utc, modified_utc, metadata, "
      "attachments) "
      "VALUES (?, ?, ?, ?, ?, ?, ?);";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, folder_id);
  sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, created_utc);
  sqlite3_bind_int64(stmt, 5, modified_utc);
  sqlite3_bind_text(stmt, 6, metadata.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 7, "[]", -1, SQLITE_TRANSIENT);  // Empty attachments array

  rc = sqlite3_step(stmt);
  int64_t file_id = -1;
  if (rc == SQLITE_DONE) {
    file_id = sqlite3_last_insert_rowid(db_);
  }

  sqlite3_finalize(stmt);
  return file_id;
}

int64_t FileDb::InsertFile(const std::string &uuid, int64_t folder_id, const std::string &name,
                           int64_t created_utc, int64_t modified_utc, const std::string &metadata,
                           bool *out_conflict) {
  if (out_conflict) {
    *out_conflict = false;
  }

  // Plain INSERT: a uuid collision must surface as an error, never replace an existing row.
  // Attachments are persisted separately via SetFileAttachments().
  const char *sql =
      "INSERT INTO files (uuid, folder_id, name, created_utc, modified_utc, metadata, "
      "attachments) "
      "VALUES (?, ?, ?, ?, ?, ?, ?);";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return -1;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, folder_id);
  sqlite3_bind_text(stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 4, created_utc);
  sqlite3_bind_int64(stmt, 5, modified_utc);
  sqlite3_bind_text(stmt, 6, metadata.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 7, "[]", -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  int64_t file_id = -1;
  if (rc == SQLITE_DONE) {
    file_id = sqlite3_last_insert_rowid(db_);
  } else if (out_conflict && (rc == SQLITE_CONSTRAINT ||
                              sqlite3_extended_errcode(db_) == SQLITE_CONSTRAINT_UNIQUE)) {
    *out_conflict = true;
  }

  sqlite3_finalize(stmt);
  return file_id;
}

std::optional<DbFileRecord> FileDb::GetFile(int64_t file_id) {
  const char *sql =
      "SELECT id, uuid, folder_id, name, created_utc, modified_utc, metadata, attachments FROM "
      "files "
      "WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt, 1, file_id);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFileRecord file;
  file.id = sqlite3_column_int64(stmt, 0);
  file.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  file.folder_id = sqlite3_column_int64(stmt, 2);
  file.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  file.created_utc = sqlite3_column_int64(stmt, 4);
  file.modified_utc = sqlite3_column_int64(stmt, 5);
  file.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
  file.tags = GetFileTags(file_id);
  file.attachments = GetFileAttachments(file_id);

  sqlite3_finalize(stmt);
  return file;
}

std::optional<DbFileRecord> FileDb::GetFileByUuid(const std::string &uuid) {
  const char *sql =
      "SELECT id, uuid, folder_id, name, created_utc, modified_utc, metadata, attachments FROM "
      "files "
      "WHERE uuid = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFileRecord file;
  file.id = sqlite3_column_int64(stmt, 0);
  file.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  file.folder_id = sqlite3_column_int64(stmt, 2);
  file.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  file.created_utc = sqlite3_column_int64(stmt, 4);
  file.modified_utc = sqlite3_column_int64(stmt, 5);
  file.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
  file.tags = GetFileTags(file.id);
  file.attachments = GetFileAttachments(file.id);

  sqlite3_finalize(stmt);
  return file;
}

std::optional<DbFileRecord> FileDb::GetFileByName(int64_t folder_id, const std::string &name) {
  const char *sql =
      "SELECT id, uuid, folder_id, name, created_utc, modified_utc, metadata, attachments FROM "
      "files "
      "WHERE folder_id = ? AND name = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt, 1, folder_id);
  sqlite3_bind_text(stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return std::nullopt;
  }

  DbFileRecord file;
  file.id = sqlite3_column_int64(stmt, 0);
  file.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  file.folder_id = sqlite3_column_int64(stmt, 2);
  file.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
  file.created_utc = sqlite3_column_int64(stmt, 4);
  file.modified_utc = sqlite3_column_int64(stmt, 5);
  file.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
  file.tags = GetFileTags(file.id);
  file.attachments = GetFileAttachments(file.id);

  sqlite3_finalize(stmt);
  return file;
}

bool FileDb::UpdateFile(int64_t file_id, const std::string &name, int64_t modified_utc,
                        const std::vector<std::string> &tags) {
  TagSavepoint changes(db_);
  if (!changes.IsOpen()) return false;
  const char *sql = "UPDATE files SET name = ?, modified_utc = ?, tag_mtime = NULL WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, modified_utc);
  sqlite3_bind_int64(stmt, 3, file_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    return false;
  }

  return (!IsProtected(name.c_str(), nullptr) || ClearTagSources(db_, file_id, kMarkdown)) &&
         SetFileTags(file_id, tags) && changes.Commit();
}

bool FileDb::DeleteFile(int64_t file_id) {
  // Delete file (cascade will handle file_tags)
  const char *sql = "DELETE FROM files WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_int64(stmt, 1, file_id);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

std::vector<DbFileRecord> FileDb::ListFiles(int64_t folder_id) {
  const char *sql =
      "SELECT id, uuid, folder_id, name, created_utc, modified_utc, metadata, attachments FROM "
      "files "
      "WHERE folder_id = ? ORDER BY name;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return {};
  }

  sqlite3_bind_int64(stmt, 1, folder_id);

  std::vector<DbFileRecord> files;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    DbFileRecord file;
    file.id = sqlite3_column_int64(stmt, 0);
    file.uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
    file.folder_id = sqlite3_column_int64(stmt, 2);
    file.name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
    file.created_utc = sqlite3_column_int64(stmt, 4);
    file.modified_utc = sqlite3_column_int64(stmt, 5);
    file.metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
    file.tags = GetFileTags(file.id);
    file.attachments = GetFileAttachments(file.id);
    files.push_back(file);
  }

  sqlite3_finalize(stmt);
  return files;
}

bool FileDb::UpdateFileMetadata(int64_t file_id, const std::string &name, int64_t modified_utc,
                                const std::string &metadata) {
  TagSavepoint changes(db_);
  if (!changes.IsOpen()) return false;
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(
          db_, "UPDATE files SET name=?,modified_utc=?,metadata=?,tag_mtime=NULL WHERE id=?", -1,
          &statement, nullptr) != SQLITE_OK)
    return false;
  const bool ok =
      sqlite3_bind_text(statement, 1, name.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 2, modified_utc) == SQLITE_OK &&
      sqlite3_bind_text(statement, 3, metadata.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 4, file_id) == SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_DONE;
  sqlite3_finalize(statement);
  return ok &&
         (!IsProtected(name.c_str(), metadata.c_str()) ||
          ClearTagSources(db_, file_id, kMarkdown)) &&
         changes.Commit();
}

bool FileDb::ReplaceNoteLinks(const std::string &source_id, const std::string &name,
                              const std::string &metadata) {
  auto json = nlohmann::json::parse(metadata.empty() ? "{}" : metadata, nullptr, false);
  NoteLinkNode node{"", "", name, false, std::move(json)};
  std::vector<NoteLinkBinding> bindings;
  // Protected/malformed source classification never exposes plaintext edges.
  if (NoteLinks::IsOrdinarySource(node) &&
      NoteLinks::ReadBindings(node.metadata, bindings) != VXCORE_OK)
    return false;
  if (sqlite3_exec(db_, "SAVEPOINT note_link_rows", nullptr, nullptr, nullptr) != SQLITE_OK)
    return false;
  sqlite3_stmt *statement = nullptr;
  bool ok = sqlite3_prepare_v2(db_, "DELETE FROM file_links WHERE source_file_uuid=?", -1,
                               &statement, nullptr) == SQLITE_OK;
  if (ok) {
    ok = sqlite3_bind_text(statement, 1, source_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
         sqlite3_step(statement) == SQLITE_DONE;
  }
  sqlite3_finalize(statement);
  statement = nullptr;
  if (ok && !bindings.empty()) {
    ok = sqlite3_prepare_v2(
             db_, "INSERT INTO file_links(source_file_uuid,url,target_uuid) VALUES(?,?,?)", -1,
             &statement, nullptr) == SQLITE_OK;
    for (const auto &binding : bindings) {
      if (!ok) break;
      sqlite3_reset(statement);
      ok =
          sqlite3_bind_text(statement, 1, source_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
          sqlite3_bind_text(statement, 2, binding.url.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
          sqlite3_bind_text(statement, 3, binding.target_id.c_str(), -1, SQLITE_TRANSIENT) ==
              SQLITE_OK &&
          sqlite3_step(statement) == SQLITE_DONE;
    }
    sqlite3_finalize(statement);
  }
  if (!ok) sqlite3_exec(db_, "ROLLBACK TO note_link_rows", nullptr, nullptr, nullptr);
  const bool released =
      sqlite3_exec(db_, "RELEASE note_link_rows", nullptr, nullptr, nullptr) == SQLITE_OK;
  return ok && released;
}

bool FileDb::ReadNoteLinks(std::vector<StoreNoteLink> &out) {
  out.clear();
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(
          db_,
          "SELECT source_file_uuid,url,target_uuid FROM file_links ORDER BY source_file_uuid,url",
          -1, &statement, nullptr) != SQLITE_OK)
    return false;
  int result;
  while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
    out.push_back({reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)),
                   reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)),
                   reinterpret_cast<const char *>(sqlite3_column_text(statement, 2))});
  }
  sqlite3_finalize(statement);
  if (result != SQLITE_DONE) out.clear();
  return result == SQLITE_DONE;
}

bool FileDb::ReadNoteLinksBySource(const std::string &source_id, std::vector<StoreNoteLink> &out) {
  out.clear();
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(
          db_,
          "SELECT source_file_uuid,url,target_uuid FROM file_links WHERE source_file_uuid=? "
          "ORDER BY url",
          -1, &statement, nullptr) != SQLITE_OK)
    return false;
  bool bound =
      sqlite3_bind_text(statement, 1, source_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
  int result = SQLITE_ERROR;
  if (bound) {
    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
      out.push_back({reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)),
                     reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)),
                     reinterpret_cast<const char *>(sqlite3_column_text(statement, 2))});
    }
  }
  sqlite3_finalize(statement);
  if (result != SQLITE_DONE) out.clear();
  return result == SQLITE_DONE;
}

bool FileDb::ReadNoteLinksByTarget(const std::string &target_id, std::vector<StoreNoteLink> &out) {
  out.clear();
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(
          db_,
          "SELECT source_file_uuid,url,target_uuid FROM file_links WHERE target_uuid=? "
          "ORDER BY source_file_uuid,url",
          -1, &statement, nullptr) != SQLITE_OK)
    return false;
  bool bound =
      sqlite3_bind_text(statement, 1, target_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
  int result = SQLITE_ERROR;
  if (bound) {
    while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
      out.push_back({reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)),
                     reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)),
                     reinterpret_cast<const char *>(sqlite3_column_text(statement, 2))});
    }
  }
  sqlite3_finalize(statement);
  if (result != SQLITE_DONE) out.clear();
  return result == SQLITE_DONE;
}

// --- File-Tag Relationship Operations ---

bool FileDb::AddTagToFile(int64_t file_id, const std::string &tag_name) {
  TagSavepoint changes(db_);
  return changes.IsOpen() && AddTagSource(db_, file_id, kMetadata, &tag_name, 1) &&
         changes.Commit();
}

bool FileDb::RemoveTagFromFile(int64_t file_id, const std::string &tag_name) {
  TagSavepoint changes(db_);
  return changes.IsOpen() && ClearTagSources(db_, file_id, kMetadata, tag_name.c_str()) &&
         changes.Commit();
}

bool FileDb::SetFileTags(int64_t file_id, const std::vector<std::string> &tags) {
  TagSavepoint changes(db_);
  return changes.IsOpen() && ClearTagSources(db_, file_id, kMetadata) &&
         AddTagSource(db_, file_id, kMetadata, tags.data(), tags.size()) && changes.Commit();
}

bool FileDb::SetMarkdownTags(const std::string &uuid, const std::vector<std::string> &inline_tags,
                             const std::vector<std::string> &front_matter, int64_t mtime) {
  TagSavepoint changes(db_);
  if (!changes.IsOpen()) return false;
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(
          db_, "UPDATE files SET tag_mtime = ? WHERE uuid = ? RETURNING id, name, metadata", -1,
          &stmt, nullptr) != SQLITE_OK)
    return false;
  const bool found = sqlite3_bind_int64(stmt, 1, mtime) == SQLITE_OK &&
                     sqlite3_bind_text(stmt, 2, uuid.c_str(), -1, SQLITE_STATIC) == SQLITE_OK &&
                     sqlite3_step(stmt) == SQLITE_ROW;
  const auto id = found ? sqlite3_column_int64(stmt, 0) : -1;
  // A file may have been converted since the indexer read the candidate page.
  const bool ok = found &&
                  ((inline_tags.empty() && front_matter.empty()) ||
                   !IsProtected(ColumnText(stmt, 1), ColumnText(stmt, 2))) &&
                  sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok && ClearTagSources(db_, id, kMarkdown) &&
         AddTagSource(db_, id, kInline, inline_tags.data(), inline_tags.size()) &&
         AddTagSource(db_, id, kFrontMatter, front_matter.data(), front_matter.size()) &&
         changes.Commit();
}

bool FileDb::InvalidateMarkdownTags(const std::string &uuid) {
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(
          db_, "UPDATE files SET tag_mtime = NULL WHERE uuid = ? AND tag_mtime IS NOT NULL", -1,
          &stmt, nullptr) != SQLITE_OK)
    return false;
  const bool ok = sqlite3_bind_text(stmt, 1, uuid.c_str(), -1, SQLITE_STATIC) == SQLITE_OK &&
                  sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_finalize(stmt);
  return ok;
}

bool FileDb::ReadTagFiles(bool pending_only, int64_t after_row, size_t limit,
                          std::vector<StoreTagFile> &out) {
  out.clear();
  // Walk ancestors only for the selected files. A warm pending lookup visits
  // neither the folder tree nor files outside the partial index.
  std::string sql = R"(
    SELECT f.id, f.uuid, f.tag_mtime, f.name, f.metadata, (
      WITH RECURSIVE paths(folder_id, path) AS (
        SELECT f.folder_id, f.name
        UNION ALL
        SELECT d.parent_id, CASE WHEN d.parent_id IS NULL AND d.name = '.' THEN p.path
                                  ELSE d.name || '/' || p.path END
        FROM paths p JOIN folders d ON d.id = p.folder_id
      ) SELECT path FROM paths WHERE folder_id IS NULL
    ) FROM files f
  )";
  sql += pending_only ? " INDEXED BY idx_files_pending_tags WHERE f.tag_mtime IS NULL AND f.id > ?"
                      : " WHERE f.id > ?";
  sql += " ORDER BY f.id LIMIT ?";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return false;
  const bool bound = sqlite3_bind_int64(stmt, 1, after_row) == SQLITE_OK &&
                     sqlite3_bind_int64(stmt, 2, static_cast<int64_t>(limit)) == SQLITE_OK;
  int rc = SQLITE_ERROR;
  while (bound && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const auto *path = ColumnText(stmt, 5);
    if (!path) break;
    out.push_back({ColumnText(stmt, 1), path, IsProtected(ColumnText(stmt, 3), ColumnText(stmt, 4)),
                   ReadMtime(stmt, 2), sqlite3_column_int64(stmt, 0)});
  }
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) out.clear();
  return rc == SQLITE_DONE;
}

bool FileDb::ReadMarkdownTags(std::unordered_map<std::string, StoreMarkdownTags> &out) {
  out.clear();
  const char *sql =
      "SELECT f.id, f.uuid, f.tag_mtime, f.name, f.metadata, t.name FROM files f "
      "LEFT JOIN file_tags ft ON ft.file_id = f.id AND (ft.sources & 6) != 0 "
      "LEFT JOIN tags t ON t.id = ft.tag_id ORDER BY f.id, t.name";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  StoreMarkdownTags *current = nullptr;
  int64_t last_id = -1;
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const auto id = sqlite3_column_int64(stmt, 0);
    if (!current || last_id != id) {
      last_id = id;
      current = &out[ColumnText(stmt, 1)];
      current->mtime = ReadMtime(stmt, 2);
      current->encrypted = IsProtected(ColumnText(stmt, 3), ColumnText(stmt, 4));
    }
    const auto *name = ColumnText(stmt, 5);
    if (name && !current->encrypted) current->tags.emplace_back(name);
  }
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) out.clear();
  return rc == SQLITE_DONE;
}

std::vector<std::string> FileDb::GetFileTags(int64_t file_id) {
  const char *sql =
      "SELECT t.name FROM tags t "
      "JOIN file_tags ft ON t.id = ft.tag_id "
      "WHERE ft.file_id = ? AND (ft.sources & 1) != 0 ORDER BY t.name;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return {};
  }

  sqlite3_bind_int64(stmt, 1, file_id);

  std::vector<std::string> tags;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    tags.push_back(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
  }

  sqlite3_finalize(stmt);
  return tags;
}

std::vector<std::string> FileDb::GetFileAttachments(int64_t file_id) {
  const char *sql = "SELECT attachments, uuid FROM files WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return {};
  }

  sqlite3_bind_int64(stmt, 1, file_id);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return {};
  }

  std::vector<std::string> attachments;
  const char *json_str = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
  if (json_str && json_str[0] != '\0') {
    try {
      nlohmann::json j = nlohmann::json::parse(json_str);
      if (j.is_array()) {
        attachments = j.get<std::vector<std::string>>();
        const char *uuid = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
        FileRecord::NormalizeAttachments(attachments, uuid ? uuid : "");
      }
    } catch (...) {
      // Ignore parse errors, return empty vector
    }
  }

  sqlite3_finalize(stmt);
  return attachments;
}

bool FileDb::SetFileAttachments(int64_t file_id, const std::vector<std::string> &attachments) {
  const char *sql = "UPDATE files SET attachments = ? WHERE id = ?;";

  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  // Serialize attachments to JSON array
  nlohmann::json j = attachments;
  std::string json_str = j.dump();

  sqlite3_bind_text(stmt, 1, json_str.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, file_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

std::vector<std::string> FileDb::ListEncryptedMarkedFilePaths() {
  const char *sql =
      "WITH RECURSIVE folder_paths(id, path) AS ("
      "  SELECT id, CASE WHEN name = '.' THEN '' ELSE name END"
      "  FROM folders WHERE parent_id IS NULL "
      "  UNION ALL "
      "  SELECT f.id, CASE WHEN fp.path = '' THEN f.name ELSE fp.path || '/' || f.name END"
      "  FROM folders f JOIN folder_paths fp ON f.parent_id = fp.id"
      ") "
      "SELECT fp.path, fi.name, fi.metadata "
      "FROM files fi JOIN folder_paths fp ON fi.folder_id = fp.id "
      "WHERE fi.metadata IS NOT NULL AND fi.metadata != '' AND fi.metadata != '{}';";
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    return {};
  }

  std::vector<std::string> paths;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *folder_ptr = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    const char *name_ptr = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
    const char *meta_ptr = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
    if (!name_ptr || !meta_ptr || meta_ptr[0] == '\0') {
      continue;
    }
    try {
      const auto meta = nlohmann::json::parse(meta_ptr);
      const auto marker = meta.find("encrypted");
      if (marker != meta.end() && !(marker->is_boolean() && !marker->get<bool>())) {
        if (folder_ptr && folder_ptr[0] != '\0') {
          paths.push_back(std::string(folder_ptr) + "/" + name_ptr);
        } else {
          paths.push_back(std::string(name_ptr));
        }
      }
    } catch (...) {
    }
  }
  sqlite3_finalize(stmt);
  return paths;
}

}  // namespace db
}  // namespace vxcore
