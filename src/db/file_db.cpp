#include "file_db.h"

#include <sqlite3.h>

#include <chrono>
#include <nlohmann/json.hpp>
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
  const char *sql = "UPDATE files SET folder_id = ?, modified_utc = ? WHERE id = ?;";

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
  const char *sql = "UPDATE files SET name = ?, modified_utc = ? WHERE id = ?;";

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

  // Update tags
  return SetFileTags(file_id, tags);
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
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(db_, "UPDATE files SET name=?,modified_utc=?,metadata=? WHERE id=?", -1,
                         &statement, nullptr) != SQLITE_OK)
    return false;
  const bool ok =
      sqlite3_bind_text(statement, 1, name.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 2, modified_utc) == SQLITE_OK &&
      sqlite3_bind_text(statement, 3, metadata.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 4, file_id) == SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_DONE;
  sqlite3_finalize(statement);
  return ok;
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
  TagDb tag_db(db_);
  int64_t tag_id = tag_db.GetOrCreateTag(tag_name);
  if (tag_id == -1) {
    return false;
  }

  const char *sql = "INSERT OR IGNORE INTO file_tags (file_id, tag_id) VALUES (?, ?);";
  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_int64(stmt, 1, file_id);
  sqlite3_bind_int64(stmt, 2, tag_id);

  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return rc == SQLITE_DONE;
}

bool FileDb::SetFileTags(int64_t file_id, const std::vector<std::string> &tags) {
  // Delete existing tags
  const char *delete_sql = "DELETE FROM file_tags WHERE file_id = ?;";
  sqlite3_stmt *stmt = nullptr;
  int rc = sqlite3_prepare_v2(db_, delete_sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    return false;
  }

  sqlite3_bind_int64(stmt, 1, file_id);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    return false;
  }

  // Insert new tags
  const char *insert_sql = "INSERT INTO file_tags (file_id, tag_id) VALUES (?, ?);";
  TagDb tag_db(db_);

  for (const auto &tag_name : tags) {
    int64_t tag_id = tag_db.GetOrCreateTag(tag_name);
    if (tag_id == -1) {
      return false;
    }

    rc = sqlite3_prepare_v2(db_, insert_sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
      return false;
    }

    sqlite3_bind_int64(stmt, 1, file_id);
    sqlite3_bind_int64(stmt, 2, tag_id);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
      return false;
    }
  }

  return true;
}

std::vector<std::string> FileDb::GetFileTags(int64_t file_id) {
  const char *sql =
      "SELECT t.name FROM tags t "
      "JOIN file_tags ft ON t.id = ft.tag_id "
      "WHERE ft.file_id = ? ORDER BY t.name;";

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
