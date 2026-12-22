#include "sqlite_metadata_store.h"

#include <sqlite3.h>

#include "db_manager.h"
#include "file_db.h"
#include "notebook_db.h"
#include "tag_db.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace vxcore {
namespace db {

// Strips the root folder prefix ("." or "./") from paths returned by FileDb::GetFolderPath().
// The root folder is stored with name "." in the database, so paths for root-level items
// start with "." or "./" which must be removed to produce clean relative paths.
static std::string StripRootPrefix(const std::string &path) {
  if (path.size() >= 2 && path[0] == '.' && path[1] == '/') {
    return path.substr(2);
  }
  if (path == ".") {
    return "";  // Root folder itself
  }
  return path;
}

SqliteMetadataStore::SqliteMetadataStore()
    : db_manager_(std::make_unique<DbManager>()),
      file_db_(nullptr),
      tag_db_(nullptr),
      notebook_db_(nullptr) {}

SqliteMetadataStore::~SqliteMetadataStore() { Close(); }

// --- Lifecycle ---

bool SqliteMetadataStore::Open(const std::string &db_path) { return Open(db_path, false); }

bool SqliteMetadataStore::Open(const std::string &db_path, bool existing_only) {
  if (IsOpen()) {
    Close();
  }

  if (!db_manager_->Open(db_path, existing_only)) {
    last_error_ = "Failed to open database: " + db_manager_->GetLastError();
    VXCORE_LOG_ERROR("%s", last_error_.c_str());
    return false;
  }

  if (!(existing_only ? db_manager_->HasCurrentSchema() : db_manager_->InitializeSchema())) {
    last_error_ = "Failed to initialize schema: " + db_manager_->GetLastError();
    VXCORE_LOG_ERROR("%s", last_error_.c_str());
    db_manager_->Close();
    return false;
  }

  // Create FileDb and TagDb with the open database handle
  file_db_ = std::make_unique<FileDb>(db_manager_->GetHandle());
  tag_db_ = std::make_unique<TagDb>(db_manager_->GetHandle());
  notebook_db_ = std::make_unique<NotebookDb>(db_manager_->GetHandle());

  VXCORE_LOG_DEBUG("SqliteMetadataStore opened: %s", db_path.c_str());
  return true;
}

void SqliteMetadataStore::Close() {
  file_db_.reset();
  tag_db_.reset();
  notebook_db_.reset();
  db_manager_->Close();
  VXCORE_LOG_DEBUG("SqliteMetadataStore closed");
}

bool SqliteMetadataStore::IsOpen() const { return db_manager_->IsOpen(); }

bool SqliteMetadataStore::PurgeDeletedContent() {
  sqlite3 *db = db_manager_->GetHandle();
  if (!db || sqlite3_get_autocommit(db) == 0) {
    last_error_ = "Metadata compaction requires an open store outside a transaction";
    return false;
  }
  auto checkpoint = [&]() {
    const int result =
        sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
    if (result != SQLITE_OK) {
      last_error_ = "Metadata checkpoint failed: " + db_manager_->GetLastError();
      return false;
    }
    return true;
  };
  if (!checkpoint()) return false;
  // Rebuild only live rows; do not enable secure_delete for future ordinary writes.
  // Logical removal must have committed before this conversion-only operation.
  if (sqlite3_exec(db, "VACUUM", nullptr, nullptr, nullptr) != SQLITE_OK) {
    last_error_ = "Metadata compaction failed: " + db_manager_->GetLastError();
    return false;
  }
  return checkpoint();
}

// --- Transaction Management ---

bool SqliteMetadataStore::BeginTransaction() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }
  return db_manager_->BeginTransaction();
}

bool SqliteMetadataStore::CommitTransaction() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }
  return db_manager_->CommitTransaction();
}

bool SqliteMetadataStore::RollbackTransaction() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }
  return db_manager_->RollbackTransaction();
}

// --- Internal Helpers ---

int64_t SqliteMetadataStore::GetFolderDbId(const std::string &folder_uuid) {
  if (folder_uuid.empty()) {
    return -1;  // Root folder
  }
  auto folder = file_db_->GetFolderByUuid(folder_uuid);
  return folder ? folder->id : -1;
}

int64_t SqliteMetadataStore::GetFileDbId(const std::string &file_uuid) {
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db_manager_->GetHandle(), "SELECT id FROM files WHERE uuid = ?", -1, &stmt,
                         nullptr) != SQLITE_OK)
    return -1;
  const bool found =
      sqlite3_bind_text(stmt, 1, file_uuid.c_str(), -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_step(stmt) == SQLITE_ROW;
  const auto id = found ? sqlite3_column_int64(stmt, 0) : -1;
  sqlite3_finalize(stmt);
  return id;
}

std::string SqliteMetadataStore::GetFolderUuid(int64_t folder_db_id) {
  if (folder_db_id == -1) {
    return "";  // Root folder
  }
  auto folder = file_db_->GetFolder(folder_db_id);
  return folder ? folder->uuid : "";
}

std::string SqliteMetadataStore::GetFileUuid(int64_t file_db_id) {
  auto file = file_db_->GetFile(file_db_id);
  return file ? file->uuid : "";
}

StoreFolderRecord SqliteMetadataStore::ToStoreFolderRecord(const DbFolderRecord &db_record) {
  StoreFolderRecord record;
  record.id = db_record.uuid;
  record.parent_id = GetFolderUuid(db_record.parent_id);
  record.name = db_record.name;
  record.created_utc = db_record.created_utc;
  record.modified_utc = db_record.modified_utc;
  record.metadata = db_record.metadata;
  return record;
}

StoreFileRecord SqliteMetadataStore::ToStoreFileRecord(const DbFileRecord &db_record) {
  StoreFileRecord record;
  record.id = db_record.uuid;
  record.folder_id = GetFolderUuid(db_record.folder_id);
  record.name = db_record.name;
  record.created_utc = db_record.created_utc;
  record.modified_utc = db_record.modified_utc;
  record.metadata = db_record.metadata;
  record.tags = db_record.tags;
  record.attachments = db_record.attachments;
  return record;
}

// --- Folder Operations ---

bool SqliteMetadataStore::CreateFolder(const StoreFolderRecord &folder) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t parent_db_id = GetFolderDbId(folder.parent_id);

  int64_t folder_id =
      file_db_->CreateOrUpdateFolder(folder.id, parent_db_id, folder.name, folder.created_utc,
                                     folder.modified_utc, folder.metadata);
  if (folder_id == -1) {
    last_error_ = "Failed to create folder: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

VxCoreError SqliteMetadataStore::InsertFolder(const StoreFolderRecord &folder) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return VXCORE_ERR_INVALID_STATE;
  }

  int64_t parent_db_id = GetFolderDbId(folder.parent_id);
  if (parent_db_id == -1 && !folder.parent_id.empty()) {
    last_error_ = "Parent folder not found: " + folder.parent_id;
    return VXCORE_ERR_NOT_FOUND;
  }

  bool conflict = false;
  int64_t folder_db_id =
      file_db_->InsertFolder(folder.id, parent_db_id, folder.name, folder.created_utc,
                             folder.modified_utc, folder.metadata, &conflict);
  if (folder_db_id == -1) {
    last_error_ = "Failed to insert folder: " + file_db_->GetLastError();
    return conflict ? VXCORE_ERR_ALREADY_EXISTS : VXCORE_ERR_DATABASE;
  }

  return VXCORE_OK;
}

bool SqliteMetadataStore::UpdateFolder(const std::string &folder_id, const std::string &name,
                                       int64_t modified_utc, const std::string &metadata,
                                       bool complete) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  // Single query to get folder by UUID (instead of GetFolderDbId + GetFolder)
  auto existing = file_db_->GetFolderByUuid(folder_id);
  if (!existing) {
    last_error_ = "Folder not found: " + folder_id;
    return false;
  }

  if (!complete && existing->modified_utc == -1) modified_utc = -1;
  // Early return if nothing changed (skip unnecessary DB write)
  if (existing->name == name && existing->modified_utc == modified_utc &&
      existing->metadata == metadata) {
    return true;  // No changes needed
  }

  // Use FileDb::UpdateFolder which now handles metadata and sync timestamps
  if (!file_db_->UpdateFolder(existing->id, name, modified_utc, metadata)) {
    last_error_ = "Failed to update folder: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

bool SqliteMetadataStore::DeleteFolder(const std::string &folder_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFolderDbId(folder_id);
  if (db_id == -1) {
    last_error_ = "Folder not found: " + folder_id;
    return false;
  }

  if (!file_db_->DeleteFolder(db_id)) {
    last_error_ = "Failed to delete folder: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

std::optional<StoreFolderRecord> SqliteMetadataStore::GetFolder(const std::string &folder_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return std::nullopt;
  }

  auto db_folder = file_db_->GetFolderByUuid(folder_id);
  if (!db_folder) {
    return std::nullopt;
  }

  return ToStoreFolderRecord(*db_folder);
}

std::optional<StoreFolderRecord> SqliteMetadataStore::GetFolderByPath(const std::string &path) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return std::nullopt;
  }

  auto db_folder = file_db_->GetFolderByPath(path);
  if (!db_folder) {
    return std::nullopt;
  }

  return ToStoreFolderRecord(*db_folder);
}

std::vector<StoreFolderRecord> SqliteMetadataStore::ListFolders(const std::string &parent_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  int64_t parent_db_id = GetFolderDbId(parent_id);
  auto db_folders = file_db_->ListFolders(parent_db_id);

  std::vector<StoreFolderRecord> result;
  result.reserve(db_folders.size());
  for (const auto &db_folder : db_folders) {
    result.push_back(ToStoreFolderRecord(db_folder));
  }
  return result;
}

std::string SqliteMetadataStore::GetFolderPath(const std::string &folder_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return "";
  }

  int64_t db_id = GetFolderDbId(folder_id);
  if (db_id == -1) {
    return "";
  }

  return file_db_->GetFolderPath(db_id);
}

std::string SqliteMetadataStore::GetNodePathById(const std::string &node_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return "";
  }

  // Try folder first
  auto folder = file_db_->GetFolderByUuid(node_id);
  if (folder) {
    return StripRootPrefix(file_db_->GetFolderPath(folder->id));
  }

  // Try file
  auto file = file_db_->GetFileByUuid(node_id);
  if (file) {
    std::string folder_path = StripRootPrefix(file_db_->GetFolderPath(file->folder_id));
    if (folder_path.empty()) {
      return file->name;  // File in root
    }
    return folder_path + "/" + file->name;
  }

  return "";  // Not found
}

bool SqliteMetadataStore::MoveFolder(const std::string &folder_id,
                                     const std::string &new_parent_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFolderDbId(folder_id);
  if (db_id == -1) {
    last_error_ = "Folder not found: " + folder_id;
    return false;
  }

  int64_t new_parent_db_id = GetFolderDbId(new_parent_id);

  if (!file_db_->MoveFolder(db_id, new_parent_db_id)) {
    last_error_ = "Failed to move folder: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

std::vector<std::string> SqliteMetadataStore::ListEncryptedMarkedFilePaths() {
  if (!IsOpen()) {
    return {};
  }
  return file_db_->ListEncryptedMarkedFilePaths();
}

// --- File Operations ---

bool SqliteMetadataStore::CreateFile(const StoreFileRecord &file) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t folder_db_id = GetFolderDbId(file.folder_id);
  if (folder_db_id == -1 && !file.folder_id.empty()) {
    last_error_ = "Parent folder not found: " + file.folder_id;
    return false;
  }

  int64_t file_id = file_db_->CreateOrUpdateFile(file.id, folder_db_id, file.name, file.created_utc,
                                                 file.modified_utc, file.metadata);
  if (file_id == -1) {
    last_error_ = "Failed to create file: " + file_db_->GetLastError();
    return false;
  }

  // Set tags if any
  if (!file.tags.empty()) {
    if (!file_db_->SetFileTags(file_id, file.tags)) {
      last_error_ = "Failed to set file tags: " + file_db_->GetLastError();
      return false;
    }
  }
  if (!file.attachments.empty() && !file_db_->SetFileAttachments(file_id, file.attachments)) {
    last_error_ = "Failed to set file attachments: " + file_db_->GetLastError();
    return false;
  }

  return file_db_->ReplaceNoteLinks(file.id, file.name, file.metadata);
}

VxCoreError SqliteMetadataStore::InsertFile(const StoreFileRecord &file) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return VXCORE_ERR_INVALID_STATE;
  }

  int64_t folder_db_id = GetFolderDbId(file.folder_id);
  if (folder_db_id == -1 && !file.folder_id.empty()) {
    last_error_ = "Parent folder not found: " + file.folder_id;
    return VXCORE_ERR_NOT_FOUND;
  }

  bool conflict = false;
  int64_t file_db_id = file_db_->InsertFile(file.id, folder_db_id, file.name, file.created_utc,
                                            file.modified_utc, file.metadata, &conflict);
  if (file_db_id == -1) {
    last_error_ = "Failed to insert file: " + file_db_->GetLastError();
    return conflict ? VXCORE_ERR_ALREADY_EXISTS : VXCORE_ERR_DATABASE;
  }

  if (!file.tags.empty()) {
    if (!file_db_->SetFileTags(file_db_id, file.tags)) {
      last_error_ = "Failed to set file tags: " + file_db_->GetLastError();
      return VXCORE_ERR_DATABASE;
    }
  }

  return file_db_->ReplaceNoteLinks(file.id, file.name, file.metadata) ? VXCORE_OK
                                                                       : VXCORE_ERR_DATABASE;
}

bool SqliteMetadataStore::UpdateFile(const std::string &file_id, const std::string &name,
                                     int64_t modified_utc, const std::string &metadata) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  // Single query to get file by UUID (instead of GetFileDbId + GetFile)
  auto existing = file_db_->GetFileByUuid(file_id);
  if (!existing) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  // Early return if nothing changed (skip unnecessary DB write)
  if (existing->name == name && existing->modified_utc == modified_utc &&
      existing->metadata == metadata) {
    return true;  // No changes needed
  }

  // Preserve associations and the row ID while refreshing authoritative metadata.
  if (!file_db_->UpdateFileMetadata(existing->id, name, modified_utc, metadata)) {
    last_error_ = "Failed to update file: " + file_db_->GetLastError();
    return false;
  }

  return file_db_->ReplaceNoteLinks(file_id, name, metadata);
}

bool SqliteMetadataStore::ReadNoteLinks(std::vector<StoreNoteLink> &out) {
  out.clear();
  return IsOpen() && file_db_->ReadNoteLinks(out);
}

bool SqliteMetadataStore::ReadNoteLinksBySource(const std::string &source_id,
                                                std::vector<StoreNoteLink> &out) {
  out.clear();
  return IsOpen() && file_db_->ReadNoteLinksBySource(source_id, out);
}

bool SqliteMetadataStore::ReadNoteLinksByTarget(const std::string &target_id,
                                                std::vector<StoreNoteLink> &out) {
  out.clear();
  return IsOpen() && file_db_->ReadNoteLinksByTarget(target_id, out);
}

bool SqliteMetadataStore::DeleteFile(const std::string &file_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  if (!file_db_->DeleteFile(db_id)) {
    last_error_ = "Failed to delete file: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

std::optional<StoreFileRecord> SqliteMetadataStore::GetFile(const std::string &file_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return std::nullopt;
  }

  auto db_file = file_db_->GetFileByUuid(file_id);
  if (!db_file) {
    return std::nullopt;
  }

  return ToStoreFileRecord(*db_file);
}

std::optional<StoreFileRecord> SqliteMetadataStore::GetFileByPath(const std::string &path) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return std::nullopt;
  }

  // Split path into folder path and file name
  std::string clean_path = CleanPath(path);
  auto [folder_path, file_name] = SplitPath(clean_path);

  // Get folder DB ID
  int64_t folder_db_id = -1;
  if (!folder_path.empty() && folder_path != ".") {
    auto folder = file_db_->GetFolderByPath(folder_path);
    if (!folder) {
      return std::nullopt;  // Folder not found
    }
    folder_db_id = folder->id;
  } else {
    // Root folder: find the folder with parent_id IS NULL
    auto root_folders = file_db_->ListFolders(-1);
    if (!root_folders.empty()) {
      folder_db_id = root_folders[0].id;
    }
  }

  // Get file by name in folder
  auto db_file = file_db_->GetFileByName(folder_db_id, file_name);
  if (!db_file) {
    return std::nullopt;
  }

  return ToStoreFileRecord(*db_file);
}

std::vector<StoreFileRecord> SqliteMetadataStore::ListFiles(const std::string &folder_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  int64_t folder_db_id = GetFolderDbId(folder_id);
  auto db_files = file_db_->ListFiles(folder_db_id);

  std::vector<StoreFileRecord> result;
  result.reserve(db_files.size());
  for (const auto &db_file : db_files) {
    result.push_back(ToStoreFileRecord(db_file));
  }
  return result;
}

bool SqliteMetadataStore::MoveFile(const std::string &file_id, const std::string &new_folder_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  int64_t new_folder_db_id = GetFolderDbId(new_folder_id);

  if (!file_db_->MoveFile(db_id, new_folder_db_id)) {
    last_error_ = "Failed to move file: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

// --- Tag Definition Operations ---

bool SqliteMetadataStore::CreateOrUpdateTag(const StoreTagRecord &tag) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  // Get parent_id from parent_name
  int64_t parent_id = -1;
  if (!tag.parent_name.empty()) {
    auto parent_tag = tag_db_->GetTag(tag.parent_name);
    if (parent_tag && parent_tag->is_explicit) {
      parent_id = parent_tag->id;
    }
  }

  int64_t tag_id = tag_db_->CreateOrUpdateTag(tag.name, parent_id, tag.metadata);
  if (tag_id == -1) {
    last_error_ = "Failed to create/update tag: " + tag_db_->GetLastError();
    return false;
  }

  return true;
}

bool SqliteMetadataStore::DeleteTag(const std::string &tag_name, bool keep_assignments) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  auto tag = tag_db_->GetTag(tag_name);
  if (!tag) {
    last_error_ = "Tag not found: " + tag_name;
    return false;
  }

  if (!tag_db_->DeleteTag(tag->id, keep_assignments)) {
    last_error_ = "Failed to delete tag: " + tag_db_->GetLastError();
    return false;
  }

  return true;
}

std::optional<StoreTagRecord> SqliteMetadataStore::GetTag(const std::string &tag_name) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return std::nullopt;
  }

  auto db_tag = tag_db_->GetTag(tag_name);
  if (!db_tag) {
    return std::nullopt;
  }

  StoreTagRecord record;
  record.name = db_tag->name;
  record.metadata = db_tag->metadata;
  record.is_explicit = db_tag->is_explicit;

  // Get parent name if has parent
  if (db_tag->parent_id != -1) {
    auto parent = tag_db_->GetTagById(db_tag->parent_id);
    if (parent) {
      record.parent_name = parent->name;
    }
  }

  return record;
}

std::vector<StoreTagRecord> SqliteMetadataStore::ListTags() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  auto db_tags = tag_db_->ListAllTags();

  // Build a map of id -> name for parent lookup
  std::unordered_map<int64_t, std::string> id_to_name;
  for (const auto &db_tag : db_tags) {
    id_to_name[db_tag.id] = db_tag.name;
  }

  std::vector<StoreTagRecord> result;
  result.reserve(db_tags.size());
  for (const auto &db_tag : db_tags) {
    StoreTagRecord record;
    record.name = db_tag.name;
    record.metadata = db_tag.metadata;
    record.is_explicit = db_tag.is_explicit;
    if (db_tag.parent_id != -1) {
      auto it = id_to_name.find(db_tag.parent_id);
      if (it != id_to_name.end()) {
        record.parent_name = it->second;
      }
    }
    result.push_back(record);
  }
  return result;
}

// --- File-Tag Association Operations ---

bool SqliteMetadataStore::SetFileTags(const std::string &file_id,
                                      const std::vector<std::string> &tags) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  if (!file_db_->SetFileTags(db_id, tags)) {
    last_error_ = "Failed to set file tags: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

bool SqliteMetadataStore::AddTagToFile(const std::string &file_id, const std::string &tag_name) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  if (!file_db_->AddTagToFile(db_id, tag_name)) {
    last_error_ = "Failed to add tag to file: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

bool SqliteMetadataStore::RemoveTagFromFile(const std::string &file_id,
                                            const std::string &tag_name) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  if (!file_db_->RemoveTagFromFile(db_id, tag_name)) {
    last_error_ = "Failed to remove tag from file: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

std::vector<std::string> SqliteMetadataStore::GetFileTags(const std::string &file_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    return {};
  }

  return file_db_->GetFileTags(db_id);
}

bool SqliteMetadataStore::SetMarkdownTags(const std::string &file_id,
                                          const std::vector<std::string> &inline_tags,
                                          const std::vector<std::string> &front_matter,
                                          int64_t mtime) {
  return IsOpen() && file_db_->SetMarkdownTags(file_id, inline_tags, front_matter, mtime);
}

bool SqliteMetadataStore::InvalidateMarkdownTags(const std::string &file_id) {
  return IsOpen() && file_db_->InvalidateMarkdownTags(file_id);
}

bool SqliteMetadataStore::InvalidateAllMarkdownTags() {
  return IsOpen() && sqlite3_exec(db_manager_->GetHandle(),
                                  "UPDATE files SET tag_mtime=NULL WHERE tag_mtime IS NOT NULL",
                                  nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool SqliteMetadataStore::ReadTagFiles(bool pending_only, int64_t after_row, size_t limit,
                                       std::vector<StoreTagFile> &out) {
  out.clear();
  return IsOpen() && file_db_->ReadTagFiles(pending_only, after_row, limit, out);
}

bool SqliteMetadataStore::ReadMarkdownTags(
    std::unordered_map<std::string, StoreMarkdownTags> &out) {
  out.clear();
  return IsOpen() && file_db_->ReadMarkdownTags(out);
}

bool SqliteMetadataStore::ReadTagSources(const char *file_ids_json,
                                         std::vector<StoreTagSources> &out) {
  out.clear();
  if (!IsOpen()) return false;
  // One row per (file, tag) makes COUNT(*) the union. Restrict the aggregation
  // to selected UUIDs and include other discovered names as suggestions only.
  constexpr auto sql = R"(
    WITH selected AS (
      SELECT tag_id, sum((sources & 2) != 0) AS inline_count,
             sum((sources & 4) != 0) AS yaml_count, count(*) AS markdown_count,
             sum(sources & 1) AS manual_overlap
      FROM file_tags WHERE (sources & 6) != 0 AND file_id IN (
        SELECT f.id FROM json_each(?1) ids JOIN files f ON f.uuid = ids.value
      ) GROUP BY tag_id
    )
    SELECT t.name, s.inline_count, s.yaml_count, s.markdown_count, s.manual_overlap
    FROM tags t LEFT JOIN selected s ON s.tag_id = t.id
    WHERE s.tag_id IS NOT NULL OR (NOT t.is_explicit AND EXISTS (
      SELECT 1 FROM file_tags WHERE tag_id = t.id AND (sources & 6) != 0
    )) ORDER BY t.name
  )";
  sqlite3_stmt *raw = nullptr;
  if (sqlite3_prepare_v2(db_manager_->GetHandle(), sql, -1, &raw, nullptr) != SQLITE_OK)
    return false;
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
  if (sqlite3_bind_text(raw, 1, file_ids_json, -1, SQLITE_STATIC) != SQLITE_OK) return false;
  int rc;
  while ((rc = sqlite3_step(raw)) == SQLITE_ROW) {
    out.push_back({reinterpret_cast<const char *>(sqlite3_column_text(raw, 0)),
                   sqlite3_column_int64(raw, 1), sqlite3_column_int64(raw, 2),
                   sqlite3_column_int64(raw, 3), sqlite3_column_int64(raw, 4)});
  }
  if (rc != SQLITE_DONE) out.clear();
  return rc == SQLITE_DONE;
}

// --- File-Attachment Operations ---

bool SqliteMetadataStore::SetFileAttachments(const std::string &file_id,
                                             const std::vector<std::string> &attachments) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    last_error_ = "File not found: " + file_id;
    return false;
  }

  if (!file_db_->SetFileAttachments(db_id, attachments)) {
    last_error_ = "Failed to set file attachments: " + file_db_->GetLastError();
    return false;
  }

  return true;
}

std::vector<std::string> SqliteMetadataStore::GetFileAttachments(const std::string &file_id) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  int64_t db_id = GetFileDbId(file_id);
  if (db_id == -1) {
    return {};
  }

  return file_db_->GetFileAttachments(db_id);
}

// --- Tag Query Operations ---

std::vector<StoreTagQueryResult> SqliteMetadataStore::FindFilesByTagsOr(
    const std::vector<std::string> &tags) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  auto db_results = tag_db_->FindFilesByTagsOr(tags);

  std::vector<StoreTagQueryResult> results;
  results.reserve(db_results.size());
  for (const auto &db_result : db_results) {
    StoreTagQueryResult result;
    result.file_id = GetFileUuid(db_result.file_id);
    result.folder_id = GetFolderUuid(db_result.folder_id);
    result.file_name = db_result.file_name;
    result.tags = db_result.tags;

    // Compute file_path
    std::string folder_path = StripRootPrefix(file_db_->GetFolderPath(db_result.folder_id));
    if (folder_path.empty()) {
      result.file_path = result.file_name;
    } else {
      result.file_path = folder_path + "/" + result.file_name;
    }

    results.push_back(result);
  }
  return results;
}

std::vector<StoreTagQueryResult> SqliteMetadataStore::FindFilesByTagsAnd(
    const std::vector<std::string> &tags) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  auto db_results = tag_db_->FindFilesByTagsAnd(tags);

  std::vector<StoreTagQueryResult> results;
  results.reserve(db_results.size());
  for (const auto &db_result : db_results) {
    StoreTagQueryResult result;
    result.file_id = GetFileUuid(db_result.file_id);
    result.folder_id = GetFolderUuid(db_result.folder_id);
    result.file_name = db_result.file_name;
    result.tags = db_result.tags;

    // Compute file_path
    std::string folder_path = StripRootPrefix(file_db_->GetFolderPath(db_result.folder_id));
    if (folder_path.empty()) {
      result.file_path = result.file_name;
    } else {
      result.file_path = folder_path + "/" + result.file_name;
    }

    results.push_back(result);
  }
  return results;
}

std::vector<std::pair<std::string, int>> SqliteMetadataStore::CountFilesByTag() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return {};
  }

  return tag_db_->CountFilesByTag();
}

// --- Sync/Recovery Operations ---

bool SqliteMetadataStore::RebuildAll() {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return false;
  }

  if (!db_manager_->RebuildDatabase()) {
    last_error_ = "Failed to rebuild database: " + db_manager_->GetLastError();
    return false;
  }

  VXCORE_LOG_DEBUG("MetadataStore rebuilt (all data cleared)");
  return true;
}

// --- Iteration ---

void SqliteMetadataStore::IterateAllFiles(
    std::function<bool(const std::string &, const StoreFileRecord &)> callback) {
  if (!IsOpen()) {
    last_error_ = "Store not open";
    return;
  }

  // Get all files by iterating all folders
  std::function<void(int64_t)> iterate_folder = [&](int64_t folder_db_id) {
    // Get folder path
    std::string folder_path = file_db_->GetFolderPath(folder_db_id);

    // Iterate files in this folder
    auto files = file_db_->ListFiles(folder_db_id);
    for (const auto &db_file : files) {
      StoreFileRecord record = ToStoreFileRecord(db_file);
      std::string file_path = folder_path.empty() ? record.name : folder_path + "/" + record.name;

      if (!callback(file_path, record)) {
        return;  // Stop iteration
      }
    }

    // Recurse into subfolders
    auto subfolders = file_db_->ListFolders(folder_db_id);
    for (const auto &subfolder : subfolders) {
      iterate_folder(subfolder.id);
    }
  };

  // Start from root (-1)
  iterate_folder(-1);
}

std::optional<std::string> SqliteMetadataStore::GetNotebookMetadata(const std::string &key) {
  return notebook_db_->GetMetadata(key);
}

bool SqliteMetadataStore::SetNotebookMetadata(const std::string &key, const std::string &value) {
  return notebook_db_->SetMetadata(key, value);
}

// --- Error Handling ---

std::string SqliteMetadataStore::GetLastError() const { return last_error_; }

}  // namespace db
}  // namespace vxcore
