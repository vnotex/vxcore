#include "raw_folder_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef CreateFile
#undef DeleteFile
#undef CopyFile
#undef MoveFile
#endif

#include "core/content_processor/asset_utils.h"
#include "core/content_processor/content_processor.h"
#include "metadata_store.h"
#include "notebook.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "utils/utils.h"

namespace fs = std::filesystem;

namespace vxcore {

namespace {

constexpr auto kSearchCacheTtl = std::chrono::seconds(8);
constexpr size_t kMaxCachedSearchDirs = 4096;

struct SearchCacheGuard {
  std::function<void()> fn;
  ~SearchCacheGuard() {
    if (fn) {
      fn();
    }
  }
};

bool IsIgnoredRawEntryName(const std::string &name, const std::vector<std::string> &ignored) {
  if (name.empty() || name[0] == '.') {
    return true;
  }
  return !ignored.empty() && MatchesPatterns(name, ignored);
}

#ifdef _WIN32
std::wstring Utf8ToWideLocal(const std::string &utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int needed =
      MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring wide(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
  return wide;
}

std::string WideToUtf8Local(const wchar_t *wide) {
  if (!wide || wide[0] == L'\0') {
    return {};
  }
  const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) {
    return {};
  }
  std::string utf8(static_cast<size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), needed, nullptr, nullptr);
  return utf8;
}
#endif

}  // namespace

RawFolderManager::RawFolderManager(Notebook *notebook) : FolderManager(notebook) {
  assert(notebook && notebook->GetType() == NotebookType::Raw);
}

RawFolderManager::~RawFolderManager() {}

VxCoreError RawFolderManager::InitRootFolder() {
  if (!root_folder_id_.empty()) {
    return VXCORE_OK;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store || !store->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  // Check if root folder already exists in DB (parent_id is empty for root)
  auto root_folders = store->ListFolders("");
  if (notebook_->IsHeadless() && !root_folders.empty() &&
      (root_folders.size() != 1 || root_folders.front().name != "." ||
       root_folders.front().id.empty()))
    return VXCORE_ERR_DATABASE;
  for (const auto &f : root_folders) {
    if (f.name == ".") {
      root_folder_id_ = f.id;
      return VXCORE_OK;
    }
  }

  // Create synthetic root folder
  root_folder_id_ = GenerateUUID();
  auto now = GetCurrentTimestampMillis();
  StoreFolderRecord root_record;
  root_record.id = root_folder_id_;
  root_record.parent_id = "";  // NULL parent = root
  root_record.name = ".";
  root_record.created_utc = now;
  root_record.modified_utc = now;
  root_record.metadata = "{}";

  if (!store->CreateFolder(root_record)) {
    VXCORE_LOG_ERROR("InitRootFolder: Failed to create synthetic root folder");
    root_folder_id_.clear();
    return VXCORE_ERR_IO;
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::EnsureFolderAncestorChain(const std::string &folder_path) {
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  if (clean_path.empty() || clean_path == ".") {
    return VXCORE_OK;
  }
  if (notebook_->IsHeadless() && (PathFromUtf8(clean_path).has_root_path() ||
                                  CheckReparsePoint(notebook_->GetAbsolutePath(clean_path),
                                                    FileAccess::kPrivate) != ReparseState::kNo))
    return VXCORE_ERR_NOT_FOUND;

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  // Build ancestor chain and create missing folders
  auto components = SplitPathComponents(clean_path);
  std::string current_parent_id = root_folder_id_;
  std::string current_path;

  for (const auto &component : components) {
    // A previously indexed UUID can address a descendant without listing the
    // ignored parent first. Apply the same visibility rule on direct reads.
    if (notebook_->IsHeadless() &&
        IsIgnoredRawEntryName(component, notebook_->GetConfig().ignored)) {
      return VXCORE_ERR_NOT_FOUND;
    }
    current_path = current_path.empty() ? component : ConcatenatePaths(current_path, component);

    // Look for existing folder by scanning parent's children
    bool found = false;
    auto children = store->ListFolders(current_parent_id);
    for (const auto &child : children) {
      if (child.name == component) {
        current_parent_id = child.id;
        found = true;
        break;
      }
    }
    if (found) {
      continue;
    }

    // Verify directory exists on filesystem
    auto abs_path = PathFromUtf8(ConcatenatePaths(notebook_->GetRootFolder(), current_path));
    if (!fs::is_directory(abs_path)) {
      return VXCORE_ERR_NOT_FOUND;
    }

    auto now = GetCurrentTimestampMillis();
    StoreFolderRecord record;
    record.id = GenerateUUID();
    record.parent_id = current_parent_id;
    record.name = component;
    record.created_utc = now;
    record.modified_utc = now;
    record.metadata = "{}";

    if (!store->CreateFolder(record)) {
      VXCORE_LOG_ERROR("EnsureFolderAncestorChain: Failed to create folder: %s",
                       current_path.c_str());
      return VXCORE_ERR_IO;
    }

    current_parent_id = record.id;
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::SyncFolderFromFilesystem(const std::string &folder_path,
                                                       FolderContents &out_contents,
                                                       bool populate_fs_times) {
  out_contents.files.clear();
  out_contents.folders.clear();

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  const bool is_root = clean_path.empty() || clean_path == ".";

  // Get absolute filesystem path
  std::string abs_path_str = is_root ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), clean_path);
  auto abs_fs_path = PathFromUtf8(abs_path_str);

  if (!fs::is_directory(abs_fs_path)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  // Get the folder's DB id
  std::string folder_db_id;
  if (is_root) {
    folder_db_id = root_folder_id_;
  } else {
    // Find folder by traversing from root
    auto components = SplitPathComponents(clean_path);
    std::string parent_id = root_folder_id_;
    for (const auto &comp : components) {
      bool found = false;
      auto children = store->ListFolders(parent_id);
      for (const auto &child : children) {
        if (child.name == comp) {
          parent_id = child.id;
          found = true;
          break;
        }
      }
      if (!found) {
        return VXCORE_ERR_NOT_FOUND;
      }
    }
    folder_db_id = parent_id;
  }

  // Get existing DB records for this folder
  auto db_files = store->ListFiles(folder_db_id);
  auto db_folders = store->ListFolders(folder_db_id);

  // Build lookup maps
  std::map<std::string, StoreFileRecord> db_file_map;
  for (auto &f : db_files) {
    db_file_map[f.name] = std::move(f);
  }
  std::map<std::string, StoreFolderRecord> db_folder_map;
  for (auto &f : db_folders) {
    db_folder_map[f.name] = std::move(f);
  }

  // Scan filesystem
  std::set<std::string> fs_files;
  std::set<std::string> fs_folders;
  std::set<std::string> ignored_existing_files;
  std::set<std::string> ignored_existing_folders;
  const auto &ignored = notebook_->GetConfig().ignored;

  try {
    for (const auto &entry : fs::directory_iterator(abs_fs_path)) {
      std::string entry_name = PathToUtf8(entry.path().filename());
      if (notebook_->IsHeadless()) {
        const auto link = CheckReparsePoint(PathToUtf8(entry.path()));
        if (link == ReparseState::kError) return VXCORE_ERR_IO;
        if (link == ReparseState::kYes) {
          // Skip redirects without deleting previously recorded identities.
          if (db_file_map.count(entry_name)) ignored_existing_files.insert(entry_name);
          if (db_folder_map.count(entry_name)) ignored_existing_folders.insert(entry_name);
          continue;
        }
      }

      // Hidden and ignored entries still exist. They are not stale DB rows:
      // deleting one would change its ID when it becomes visible again.
      const bool is_ignored = IsIgnoredRawEntryName(entry_name, ignored);
      if (entry.is_directory()) {
        if (is_ignored) {
          ignored_existing_folders.insert(std::move(entry_name));
        } else {
          fs_folders.insert(std::move(entry_name));
        }
      } else if (entry.is_regular_file()) {
        if (is_ignored) {
          ignored_existing_files.insert(std::move(entry_name));
        } else {
          fs_files.insert(std::move(entry_name));
        }
      }
    }
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("SyncFolderFromFilesystem: Failed to iterate: %s", e.what());
    return VXCORE_ERR_IO;
  }

  auto file_exists_on_disk = [&](const std::string &name) {
    return fs_files.find(name) != fs_files.end() ||
           ignored_existing_files.find(name) != ignored_existing_files.end();
  };
  auto folder_exists_on_disk = [&](const std::string &name) {
    return fs_folders.find(name) != fs_folders.end() ||
           ignored_existing_folders.find(name) != ignored_existing_folders.end();
  };

  bool needs_db_write = false;
  for (const auto &[name, record] : db_file_map) {
    if (!file_exists_on_disk(name)) {
      needs_db_write = true;
      break;
    }
  }
  if (!needs_db_write) {
    for (const auto &[name, record] : db_folder_map) {
      if (!folder_exists_on_disk(name)) {
        needs_db_write = true;
        break;
      }
    }
  }
  if (!needs_db_write) {
    for (const auto &file_name : fs_files) {
      if (db_file_map.find(file_name) == db_file_map.end()) {
        needs_db_write = true;
        break;
      }
    }
  }
  if (!needs_db_write) {
    for (const auto &folder_name : fs_folders) {
      if (db_folder_map.find(folder_name) == db_folder_map.end()) {
        needs_db_write = true;
        break;
      }
    }
  }

  // Never publish generated IDs unless the entire reconciliation is durable.
  struct Reconciliation {
    MetadataStore *store;
    bool active = false;
    ~Reconciliation() {
      if (active) store->RollbackTransaction();
    }
  } transaction{store};
  if (needs_db_write) {
    if (!store->BeginTransaction()) return VXCORE_ERR_DATABASE;
    transaction.active = true;

    // Remove stale DB file records (files no longer on filesystem; preserve ignored-but-existing).
    for (const auto &[name, record] : db_file_map) {
      if (!file_exists_on_disk(name)) {
        if (!store->DeleteFile(record.id)) return VXCORE_ERR_DATABASE;
      }
    }

    // Remove stale DB folder records (preserve ignored-but-existing subtrees).
    for (const auto &[name, record] : db_folder_map) {
      if (!folder_exists_on_disk(name)) {
        if (!store->DeleteFolder(record.id)) return VXCORE_ERR_DATABASE;
      }
    }
  }

  // Sync files: create new DB records for new filesystem files, keep existing
  for (const auto &file_name : fs_files) {
    auto it = db_file_map.find(file_name);
    if (it != db_file_map.end()) {
      // Existing file — convert to FileRecord
      const auto &sf = it->second;
      FileRecord fr;
      fr.id = sf.id;
      fr.name = sf.name;
      // Raw notebooks: timestamps come from the filesystem (source of truth).
      fr.created_utc = sf.created_utc;
      fr.modified_utc = sf.modified_utc;
      if (populate_fs_times) {
        GetFilesystemTimes(ConcatenatePaths(abs_path_str, file_name), &fr.created_utc,
                           &fr.modified_utc);
      }
      if (!sf.metadata.empty() && sf.metadata != "{}") {
        try {
          fr.metadata = nlohmann::json::parse(sf.metadata);
        } catch (...) {
          fr.metadata = nlohmann::json::object();
        }
      } else {
        fr.metadata = nlohmann::json::object();
      }
      fr.tags = sf.tags;
      fr.attachments = sf.attachments;
      out_contents.files.push_back(std::move(fr));
    } else {
      // New file — create DB record
      auto now = GetCurrentTimestampMillis();
      StoreFileRecord new_record;
      new_record.id = GenerateUUID();
      new_record.folder_id = folder_db_id;
      new_record.name = file_name;
      new_record.created_utc = now;
      new_record.modified_utc = now;
      new_record.metadata = "{}";

      if (!store->CreateFile(new_record)) return VXCORE_ERR_DATABASE;

      FileRecord fr;
      fr.id = new_record.id;
      fr.name = file_name;
      // Raw notebooks: timestamps come from the filesystem (source of truth).
      fr.created_utc = now;
      fr.modified_utc = now;
      if (populate_fs_times) {
        GetFilesystemTimes(ConcatenatePaths(abs_path_str, file_name), &fr.created_utc,
                           &fr.modified_utc);
      }
      fr.metadata = nlohmann::json::object();
      out_contents.files.push_back(std::move(fr));
    }
  }

  // Sync folders: ensure DB records exist for filesystem folders
  if (needs_db_write) {
    for (const auto &folder_name : fs_folders) {
      auto it = db_folder_map.find(folder_name);
      if (it == db_folder_map.end()) {
        // New folder — create DB record
        auto now = GetCurrentTimestampMillis();
        StoreFolderRecord new_record;
        new_record.id = GenerateUUID();
        new_record.parent_id = folder_db_id;
        new_record.name = folder_name;
        new_record.created_utc = now;
        new_record.modified_utc = now;
        new_record.metadata = "{}";

        if (!store->CreateFolder(new_record)) return VXCORE_ERR_DATABASE;

        // Store in map for later use
        db_folder_map[folder_name] = new_record;
      }
    }

    if (!store->CommitTransaction()) return VXCORE_ERR_DATABASE;
    transaction.active = false;
  }

  return VXCORE_OK;
}

namespace {

std::string FindFolderIdByPath(MetadataStore *store, const std::string &root_folder_id,
                               const std::string &path) {
  if (path.empty() || path == ".") {
    return root_folder_id;
  }
  auto components = SplitPathComponents(path);
  std::string parent_id = root_folder_id;
  for (const auto &comp : components) {
    bool found = false;
    auto children = store->ListFolders(parent_id);
    for (const auto &child : children) {
      if (child.name == comp) {
        parent_id = child.id;
        found = true;
        break;
      }
    }
    if (!found) {
      return "";
    }
  }
  return parent_id;
}

std::string FindFileIdByPath(MetadataStore *store, const std::string &root_folder_id,
                             const std::string &file_path) {
  auto [folder_path, file_name] = SplitPath(file_path);
  std::string folder_id = FindFolderIdByPath(store, root_folder_id, folder_path);
  if (folder_id.empty()) return "";
  auto files = store->ListFiles(folder_id);
  for (const auto &f : files) {
    if (f.name == file_name) return f.id;
  }
  return "";
}

}  // namespace

VxCoreError RawFolderManager::GetFolderConfig(const std::string &folder_path,
                                              std::string &out_config_json) {
  out_config_json.clear();

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);

  // Ensure ancestor chain exists
  err = EnsureFolderAncestorChain(clean_path);
  if (err != VXCORE_OK) {
    return err;
  }

  // List contents to sync with filesystem
  FolderContents contents;
  err = SyncFolderFromFilesystem(clean_path, contents);
  if (err != VXCORE_OK) {
    return err;
  }

  auto *store = notebook_->GetMetadataStore();
  const bool is_root = clean_path.empty() || clean_path == ".";

  // Get folder record from DB
  FolderConfig config;
  if (is_root) {
    auto root_rec = store->GetFolder(root_folder_id_);
    if (root_rec.has_value()) {
      config.id = root_rec->id;
      config.name = root_rec->name;
      config.created_utc = root_rec->created_utc;
      config.modified_utc = root_rec->modified_utc;
      GetFilesystemTimes(notebook_->GetRootFolder(), &config.created_utc, &config.modified_utc);
    }
  } else {
    std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
    if (folder_id.empty()) {
      return VXCORE_ERR_NOT_FOUND;
    }
    auto folder_rec = store->GetFolder(folder_id);
    if (!folder_rec.has_value()) {
      return VXCORE_ERR_NOT_FOUND;
    }
    config.id = folder_rec->id;
    config.name = folder_rec->name;
    config.created_utc = folder_rec->created_utc;
    config.modified_utc = folder_rec->modified_utc;
    GetFilesystemTimes(ConcatenatePaths(notebook_->GetRootFolder(), clean_path),
                       &config.created_utc, &config.modified_utc);
    if (!folder_rec->metadata.empty() && folder_rec->metadata != "{}") {
      try {
        config.metadata = nlohmann::json::parse(folder_rec->metadata);
      } catch (...) {
        config.metadata = nlohmann::json::object();
      }
    }
  }

  config.files = contents.files;

  // Re-read subfolder names from DB after sync
  std::string folder_id_for_children =
      is_root ? root_folder_id_ : FindFolderIdByPath(store, root_folder_id_, clean_path);
  auto db_subfolders = store->ListFolders(folder_id_for_children);
  for (const auto &sf : db_subfolders) {
    config.folders.push_back(sf.name);
  }

  out_config_json = config.ToJson().dump();
  return VXCORE_OK;
}

VxCoreError RawFolderManager::CreateFolder(const std::string &parent_path,
                                           const std::string &folder_name,
                                           std::string &out_folder_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("RawFolderManager::CreateFolder: parent=%s, name=%s", parent_path.c_str(),
                  folder_name.c_str());

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_parent = GetCleanRelativePath(parent_path);

  // Build absolute path for the new folder
  std::string parent_abs = (clean_parent.empty() || clean_parent == ".")
                               ? notebook_->GetRootFolder()
                               : ConcatenatePaths(notebook_->GetRootFolder(), clean_parent);
  std::string new_abs = ConcatenatePaths(parent_abs, folder_name);
  auto new_fs_path = PathFromUtf8(new_abs);

  if (fs::exists(new_fs_path)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Filesystem first
  try {
    fs::create_directories(new_fs_path);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  // Ensure parent chain exists in DB
  err = EnsureFolderAncestorChain(clean_parent);
  if (err != VXCORE_OK) {
    return err;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  std::string parent_id = FindFolderIdByPath(store, root_folder_id_, clean_parent);
  if (parent_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto now = GetCurrentTimestampMillis();
  StoreFolderRecord record;
  record.id = GenerateUUID();
  record.parent_id = parent_id;
  record.name = folder_name;
  record.created_utc = now;
  record.modified_utc = now;
  record.metadata = "{}";

  if (!store->CreateFolder(record)) {
    VXCORE_LOG_WARN("Failed to write folder to MetadataStore: id=%s", record.id.c_str());
  }

  out_folder_id = record.id;
  return VXCORE_OK;
}

VxCoreError RawFolderManager::DeleteFolder(const std::string &folder_path) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("RawFolderManager::DeleteFolder: path=%s", folder_path.c_str());

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  if (clean_path.empty() || clean_path == ".") {
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::string abs_path = ConcatenatePaths(notebook_->GetRootFolder(), clean_path);
  auto fs_path = PathFromUtf8(abs_path);

  if (!fs::exists(fs_path)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  // Get folder ID before deleting
  auto *store = notebook_->GetMetadataStore();
  std::string folder_id;
  if (store) {
    folder_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
  }

  // Filesystem first — permanent delete
  try {
    fs::remove_all(fs_path);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  // DB second
  if (store && !folder_id.empty()) {
    if (!store->DeleteFolder(folder_id)) {
      VXCORE_LOG_WARN("Failed to delete folder from MetadataStore: id=%s", folder_id.c_str());
    }
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::UpdateFolderMetadata(const std::string &folder_path,
                                                   const std::string &metadata_json) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);

  // Ensure ancestor chain exists
  err = EnsureFolderAncestorChain(clean_path);
  if (err != VXCORE_OK) {
    return err;
  }

  // Validate JSON
  nlohmann::json metadata;
  try {
    metadata = nlohmann::json::parse(metadata_json);
    if (!metadata.is_object()) {
      return VXCORE_ERR_JSON_PARSE;
    }
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
  if (folder_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto record = store->GetFolder(folder_id);
  if (!record) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!store->UpdateFolder(folder_id, record->name, record->modified_utc, metadata_json)) {
    VXCORE_LOG_WARN("UpdateFolderMetadata: Failed to update folder in MetadataStore: id=%s",
                    folder_id.c_str());
    return VXCORE_ERR_IO;
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::UpdateNodeTimestamps(const std::string &node_path,
                                                   int64_t created_utc, int64_t modified_utc) {
  // Raw notebooks read node timestamps directly from the filesystem, which is
  // the source of truth; they are never stored in the metadata DB, so there is
  // nothing to update. (The only in-tree caller of the public
  // vxcore_node_update_timestamps, the VNote3 migration, always targets bundled
  // notebooks.)
  (void)node_path;
  (void)created_utc;
  (void)modified_utc;
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  return VXCORE_OK;
}

VxCoreError RawFolderManager::GetFolderMetadata(const std::string &folder_path,
                                                std::string &out_metadata_json) {
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);

  // Ensure ancestor chain exists
  err = EnsureFolderAncestorChain(clean_path);
  if (err != VXCORE_OK) {
    return err;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
  if (folder_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto record = store->GetFolder(folder_id);
  if (!record) {
    return VXCORE_ERR_NOT_FOUND;
  }

  out_metadata_json = record->metadata.empty() ? "{}" : record->metadata;
  return VXCORE_OK;
}

VxCoreError RawFolderManager::RenameFolder(const std::string &folder_path,
                                           const std::string &new_name) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("RawFolderManager::RenameFolder: path=%s, new_name=%s", folder_path.c_str(),
                  new_name.c_str());

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  if (clean_path.empty() || clean_path == ".") {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto [parent_path, old_name] = SplitPath(clean_path);
  std::string old_abs = ConcatenatePaths(notebook_->GetRootFolder(), clean_path);
  auto old_fs = PathFromUtf8(old_abs);

  if (!fs::exists(old_fs)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::string new_rel = ConcatenatePaths(parent_path, new_name);
  std::string new_abs = ConcatenatePaths(notebook_->GetRootFolder(), new_rel);
  auto new_fs = PathFromUtf8(new_abs);

  err = RenameNodePath(old_fs, new_fs);
  if (err != VXCORE_OK) {
    return err;
  }

  // DB second — update name
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
    if (!folder_id.empty()) {
      // Preserve existing node metadata (e.g. Mark colors) and the DB timestamp
      // fallback; only the name changes. Raw reads timestamps from the filesystem,
      // so rename must not bump modified.
      auto existing = store->GetFolder(folder_id);
      const std::string metadata = existing ? existing->metadata : std::string("{}");
      const int64_t modified = existing ? existing->modified_utc : GetCurrentTimestampMillis();
      if (!store->UpdateFolder(folder_id, new_name, modified, metadata)) {
        VXCORE_LOG_WARN("Failed to rename folder in MetadataStore: id=%s", folder_id.c_str());
      }
    }
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::MoveFolder(const std::string &src_path,
                                         const std::string &dest_parent_path) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("RawFolderManager::MoveFolder: src=%s, dest=%s", src_path.c_str(),
                  dest_parent_path.c_str());

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_src = GetCleanRelativePath(src_path);
  const auto clean_dest = GetCleanRelativePath(dest_parent_path);

  if (clean_src.empty() || clean_src == ".") {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto [src_parent, folder_name] = SplitPath(clean_src);
  std::string src_abs = ConcatenatePaths(notebook_->GetRootFolder(), clean_src);
  auto src_fs = PathFromUtf8(src_abs);

  if (!fs::exists(src_fs)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::string dest_folder_rel = ConcatenatePaths(clean_dest, folder_name);
  std::string dest_abs = ConcatenatePaths(notebook_->GetRootFolder(), dest_folder_rel);
  auto dest_fs = PathFromUtf8(dest_abs);

  if (fs::exists(dest_fs)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Ensure dest parent exists on filesystem
  std::string dest_parent_abs = (clean_dest.empty() || clean_dest == ".")
                                    ? notebook_->GetRootFolder()
                                    : ConcatenatePaths(notebook_->GetRootFolder(), clean_dest);
  if (!fs::is_directory(PathFromUtf8(dest_parent_abs))) {
    return VXCORE_ERR_NOT_FOUND;
  }

  // Filesystem first
  try {
    fs::rename(src_fs, dest_fs);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  // DB second — move folder to new parent
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_src);
    if (!folder_id.empty()) {
      // Ensure dest parent chain in DB
      err = EnsureFolderAncestorChain(clean_dest);
      if (err == VXCORE_OK) {
        std::string dest_parent_id = FindFolderIdByPath(store, root_folder_id_, clean_dest);
        if (!dest_parent_id.empty()) {
          if (!store->MoveFolder(folder_id, dest_parent_id)) {
            VXCORE_LOG_WARN("Failed to move folder in MetadataStore: id=%s", folder_id.c_str());
          }
        }
      }
    }
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::ProcessCopiedRawFolderTree(const std::string &dest_abs_path,
                                                         const std::string &src_rel_path,
                                                         const std::string &parent_folder_id) {
  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  const std::string &assets_folder_name = notebook_->GetConfig().assets_folder;
  const std::set<std::string> skip_dirs = {assets_folder_name, "_v_images", "vx_images",
                                           "_v_attachments", "vx_attachments"};
  ContentProcessor processor;
  auto dest_fs = PathFromUtf8(dest_abs_path);

  try {
    for (const auto &entry : fs::directory_iterator(dest_fs)) {
      std::string entry_name = PathToUtf8(entry.path().filename());

      // Skip hidden entries
      if (entry_name.empty() || entry_name[0] == '.') {
        continue;
      }

      if (entry.is_directory()) {
        // Skip special asset/legacy directories
        if (skip_dirs.count(entry_name)) {
          continue;
        }

        // Generate new folder UUID and create DB record
        std::string new_folder_id = GenerateUUID();
        auto now = GetCurrentTimestampMillis();
        StoreFolderRecord folder_record;
        folder_record.id = new_folder_id;
        folder_record.parent_id = parent_folder_id;
        folder_record.name = entry_name;
        folder_record.created_utc = now;
        folder_record.modified_utc = now;
        folder_record.metadata = "{}";
        if (!store->CreateFolder(folder_record)) {
          VXCORE_LOG_WARN("ProcessCopiedRawFolderTree: failed to create folder: %s",
                          entry_name.c_str());
        }

        // Recurse into subfolder
        std::string sub_dest_abs = ConcatenatePaths(dest_abs_path, entry_name);
        std::string sub_src_rel = ConcatenatePaths(src_rel_path, entry_name);
        VxCoreError err = ProcessCopiedRawFolderTree(sub_dest_abs, sub_src_rel, new_folder_id);
        if (err != VXCORE_OK) {
          VXCORE_LOG_WARN("ProcessCopiedRawFolderTree: failed on subfolder %s", entry_name.c_str());
          return err;
        }
      } else if (entry.is_regular_file()) {
        // Look up old UUID from the source path in MetadataStore
        std::string src_file_rel = ConcatenatePaths(src_rel_path, entry_name);
        std::string old_file_uuid = FindFileIdByPath(store, root_folder_id_, src_file_rel);

        // Generate new UUID
        std::string new_file_id = GenerateUUID();
        auto now = GetCurrentTimestampMillis();

        // Rename vx_assets/<old_uuid> → vx_assets/<new_uuid> if it exists
        if (!old_file_uuid.empty()) {
          std::string old_assets_abs =
              ConcatenatePaths(ConcatenatePaths(dest_abs_path, assets_folder_name), old_file_uuid);
          std::string new_assets_abs =
              ConcatenatePaths(ConcatenatePaths(dest_abs_path, assets_folder_name), new_file_id);
          fs::path old_assets_fs = PathFromUtf8(old_assets_abs);
          if (fs::exists(old_assets_fs) && fs::is_directory(old_assets_fs)) {
            try {
              fs::rename(old_assets_fs, PathFromUtf8(new_assets_abs));
            } catch (const std::exception &e) {
              VXCORE_LOG_WARN("ProcessCopiedRawFolderTree: failed to rename assets dir: %s",
                              e.what());
            }
          }
        }

        // Rewrite asset links in supported file types
        if (!old_file_uuid.empty()) {
          std::string ext;
          size_t dot_pos = entry_name.find_last_of('.');
          if (dot_pos != std::string::npos && dot_pos + 1 < entry_name.size()) {
            ext = entry_name.substr(dot_pos + 1);
          }

          IFileTypeHandler *handler = processor.GetHandler(ext);
          if (handler) {
            std::string content;
            VxCoreError read_err = ReadFile(entry.path(), content);
            if (read_err == VXCORE_OK) {
              std::string old_relative_assets = ConcatenatePaths(assets_folder_name, old_file_uuid);
              std::string new_relative_assets = ConcatenatePaths(assets_folder_name, new_file_id);
              std::string rewritten =
                  handler->RewriteAssetLinks(content, old_relative_assets, new_relative_assets);
              if (rewritten != content) {
                WriteFile(entry.path(), rewritten);
              }
            }
          }
        }

        // Create DB file record
        StoreFileRecord file_record;
        file_record.id = new_file_id;
        file_record.folder_id = parent_folder_id;
        file_record.name = entry_name;
        file_record.created_utc = now;
        file_record.modified_utc = now;
        file_record.metadata = "{}";
        if (!store->CreateFile(file_record)) {
          VXCORE_LOG_WARN("ProcessCopiedRawFolderTree: failed to create file: %s",
                          entry_name.c_str());
        }
      }
    }
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ProcessCopiedRawFolderTree: failed to iterate: %s", e.what());
    return VXCORE_ERR_IO;
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::CopyFolder(const std::string &src_path,
                                         const std::string &dest_parent_path,
                                         const std::string &new_name, std::string &out_folder_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("RawFolderManager::CopyFolder: src=%s, dest=%s, name=%s", src_path.c_str(),
                  dest_parent_path.c_str(), new_name.c_str());

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_src = GetCleanRelativePath(src_path);
  const auto clean_dest = GetCleanRelativePath(dest_parent_path);

  if (clean_src.empty() || clean_src == ".") {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto [src_parent, src_folder_name] = SplitPath(clean_src);
  const std::string folder_name = new_name.empty() ? src_folder_name : new_name;

  std::string src_abs = ConcatenatePaths(notebook_->GetRootFolder(), clean_src);
  auto src_fs = PathFromUtf8(src_abs);

  if (!fs::exists(src_fs)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::string dest_rel = ConcatenatePaths(clean_dest, folder_name);
  std::string dest_abs = ConcatenatePaths(notebook_->GetRootFolder(), dest_rel);
  auto dest_fs = PathFromUtf8(dest_abs);

  if (fs::exists(dest_fs)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Filesystem first — recursive copy that never follows symlinks/junctions and
  // never escapes the source tree. fs::copy(recursive) follows reparse points;
  // copy_options::skip_symlinks is also insufficient on MSVC, which classifies
  // junctions as file_type::junction rather than file_type::symlink.
  if (!CopyTreeSkipReparsePoints(src_fs, dest_fs)) {
    return VXCORE_ERR_IO;
  }

  // DB second — create new folder record with fresh UUID
  auto *store = notebook_->GetMetadataStore();
  out_folder_id = GenerateUUID();

  if (store) {
    // Ensure dest parent chain in DB
    err = EnsureFolderAncestorChain(clean_dest);
    if (err == VXCORE_OK) {
      std::string dest_parent_id = FindFolderIdByPath(store, root_folder_id_, clean_dest);
      if (!dest_parent_id.empty()) {
        auto now = GetCurrentTimestampMillis();
        StoreFolderRecord record;
        record.id = out_folder_id;
        record.parent_id = dest_parent_id;
        record.name = folder_name;
        record.created_utc = now;
        record.modified_utc = now;
        record.metadata = "{}";

        if (!store->CreateFolder(record)) {
          VXCORE_LOG_WARN("Failed to create copied folder in MetadataStore: id=%s",
                          out_folder_id.c_str());
        }
      }
    }

    // Process the copied tree: walk filesystem, regen UUIDs, rename assets, rewrite content
    ProcessCopiedRawFolderTree(dest_abs, clean_src, out_folder_id);
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::CreateFile(const std::string &folder_path,
                                         const std::string &file_name, std::string &out_file_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_folder = GetCleanRelativePath(folder_path);
  const bool is_root = clean_folder.empty() || clean_folder == ".";
  const std::string folder_abs = is_root
                                     ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), clean_folder);
  const std::string file_abs = ConcatenatePaths(folder_abs, file_name);
  auto fs_file = PathFromUtf8(file_abs);

  if (fs::exists(fs_file)) {
    VXCORE_LOG_WARN("CreateFile: file already exists");
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Filesystem first
  try {
    std::ofstream(fs_file).close();
    VXCORE_LOG_DEBUG("Created file");
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("Failed to create file");
    return VXCORE_ERR_IO;
  }

  // DB second
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    err = EnsureFolderAncestorChain(clean_folder);
    if (err != VXCORE_OK) {
      VXCORE_LOG_WARN("CreateFile: failed to ensure ancestor chain: error=%d", err);
    } else {
      std::string folder_id = FindFolderIdByPath(store, root_folder_id_, clean_folder);
      if (!folder_id.empty()) {
        auto now = GetCurrentTimestampMillis();
        out_file_id = GenerateUUID();
        StoreFileRecord record;
        record.id = out_file_id;
        record.folder_id = folder_id;
        record.name = file_name;
        record.created_utc = now;
        record.modified_utc = now;
        record.metadata = "{}";
        if (!store->CreateFile(record)) {
          VXCORE_LOG_WARN("Failed to create file in MetadataStore: id=%s", out_file_id.c_str());
        }
      }
    }
  }

  if (out_file_id.empty()) {
    out_file_id = GenerateUUID();
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::DeleteFile(const std::string &file_path) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(file_path);
  const auto [folder_path, file_name] = SplitPath(clean_path);
  VXCORE_LOG_INFO("DeleteFile: file_path=%s", clean_path.c_str());

  const bool is_root = folder_path.empty() || folder_path == ".";
  const std::string folder_abs = is_root
                                     ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), folder_path);
  const std::string file_abs = ConcatenatePaths(folder_abs, file_name);
  auto fs_file = PathFromUtf8(file_abs);

  if (!fs::exists(fs_file)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  // Filesystem first — permanent delete
  try {
    fs::remove(fs_file);
    VXCORE_LOG_DEBUG("Deleted file: %s", file_abs.c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Failed to delete file: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // DB second
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    std::string file_id = FindFileIdByPath(store, root_folder_id_, clean_path);
    if (!file_id.empty()) {
      if (!store->DeleteFile(file_id)) {
        VXCORE_LOG_WARN("Failed to delete file from MetadataStore: id=%s", file_id.c_str());
      }
    }
  }

  VXCORE_LOG_INFO("DeleteFile successful: %s", clean_path.c_str());
  return VXCORE_OK;
}

VxCoreError RawFolderManager::UpdateFileMetadata(const std::string &file_path,
                                                 const std::string &metadata_json) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(file_path);
  const auto [folder_path, file_name] = SplitPath(clean_path);

  // Ensure ancestor chain + sync
  err = EnsureFolderAncestorChain(folder_path);
  if (err != VXCORE_OK) {
    return err;
  }

  FolderContents contents;
  err = SyncFolderFromFilesystem(folder_path, contents);
  if (err != VXCORE_OK) {
    return err;
  }

  // Validate JSON
  nlohmann::json metadata;
  try {
    metadata = nlohmann::json::parse(metadata_json);
    if (!metadata.is_object()) {
      return VXCORE_ERR_JSON_PARSE;
    }
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  std::string file_id = FindFileIdByPath(store, root_folder_id_, clean_path);
  if (file_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto record = store->GetFile(file_id);
  if (!record) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!store->UpdateFile(file_id, record->name, record->modified_utc, metadata_json)) {
    VXCORE_LOG_WARN("UpdateFileMetadata: Failed to update file in MetadataStore: id=%s",
                    file_id.c_str());
    return VXCORE_ERR_IO;
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::UpdateFileTags(const std::string &file_path,
                                             const std::string &tags_json) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)tags_json;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::TagFile(const std::string &file_path, const std::string &tag_name) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)tag_name;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::UntagFile(const std::string &file_path, const std::string &tag_name) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)tag_name;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::GetFileInfo(const std::string &file_path,
                                          std::string &out_file_info_json) {
  const FileRecord *record = nullptr;
  VxCoreError err = GetFileInfo(file_path, &record);
  if (err != VXCORE_OK) {
    return err;
  }
  out_file_info_json = record->ToJson().dump();
  return VXCORE_OK;
}

VxCoreError RawFolderManager::GetFileInfo(const std::string &file_path,
                                          const FileRecord **out_record) {
  *out_record = nullptr;

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(file_path);
  const auto [folder_path, file_name] = SplitPath(clean_path);

  // Ensure ancestor chain for the parent folder
  err = EnsureFolderAncestorChain(folder_path);
  if (err != VXCORE_OK) {
    return err;
  }

  // Sync the parent folder to discover the file. Skip per-file filesystem stats
  // (populate_fs_times=false) so a single-file read does not stat every sibling;
  // we stat only the target file below.
  FolderContents contents;
  err = SyncFolderFromFilesystem(folder_path, contents, /*populate_fs_times=*/false);
  if (err != VXCORE_OK) {
    return err;
  }

  // Find the file in the synced contents
  for (const auto &f : contents.files) {
    if (f.name == file_name) {
      last_queried_file_ = f;
      // Raw notebooks read timestamps from the filesystem (source of truth); stat
      // only the target file (DB values remain the fallback on stat failure).
      GetFilesystemTimes(ConcatenatePaths(notebook_->GetRootFolder(), clean_path),
                         &last_queried_file_.created_utc, &last_queried_file_.modified_utc);
      *out_record = &last_queried_file_;
      return VXCORE_OK;
    }
  }

  return VXCORE_ERR_NOT_FOUND;
}

VxCoreError RawFolderManager::GetFileMetadata(const std::string &file_path,
                                              std::string &out_metadata_json) {
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(file_path);
  const auto [folder_path, file_name] = SplitPath(clean_path);

  // Ensure ancestor chain + sync to discover the file in DB
  err = EnsureFolderAncestorChain(folder_path);
  if (err != VXCORE_OK) {
    return err;
  }

  // Skip per-file filesystem stats: this path returns only metadata, so statting
  // every sibling to read one file's metadata would be wasteful.
  FolderContents contents;
  err = SyncFolderFromFilesystem(folder_path, contents, /*populate_fs_times=*/false);
  if (err != VXCORE_OK) {
    return err;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return VXCORE_ERR_INVALID_STATE;
  }

  std::string file_id = FindFileIdByPath(store, root_folder_id_, clean_path);
  if (file_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto record = store->GetFile(file_id);
  if (!record) {
    return VXCORE_ERR_NOT_FOUND;
  }

  out_metadata_json = record->metadata.empty() ? "{}" : record->metadata;
  return VXCORE_OK;
}

VxCoreError RawFolderManager::RenameFile(const std::string &file_path,
                                         const std::string &new_name) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(file_path);
  const auto [folder_path, old_name] = SplitPath(clean_path);
  VXCORE_LOG_INFO("Renaming file");

  const bool is_root = folder_path.empty() || folder_path == ".";
  const std::string folder_abs = is_root
                                     ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), folder_path);
  const std::string old_abs = ConcatenatePaths(folder_abs, old_name);
  const std::string new_abs = ConcatenatePaths(folder_abs, new_name);
  auto fs_old = PathFromUtf8(old_abs);
  auto fs_new = PathFromUtf8(new_abs);

  if (!fs::exists(fs_old)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  err = RenameNodePath(fs_old, fs_new);
  if (err != VXCORE_OK) {
    return err;
  }

  // DB second — UUID preserved
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    std::string file_id = FindFileIdByPath(store, root_folder_id_, clean_path);
    if (!file_id.empty()) {
      // Preserve existing node metadata (e.g. Mark colors) and the DB timestamp
      // fallback; only the name changes. Raw reads timestamps from the filesystem,
      // so rename must not bump modified.
      auto existing = store->GetFile(file_id);
      const std::string metadata = existing ? existing->metadata : std::string("{}");
      const int64_t modified = existing ? existing->modified_utc : GetCurrentTimestampMillis();
      if (!store->UpdateFile(file_id, new_name, modified, metadata)) {
        VXCORE_LOG_WARN("Failed to update file in MetadataStore: id=%s", file_id.c_str());
      }
    }
  }

  VXCORE_LOG_INFO("RenameFile successful");
  return VXCORE_OK;
}

VxCoreError RawFolderManager::MoveFile(const std::string &file_path,
                                       const std::string &dest_folder_path) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_src = GetCleanRelativePath(file_path);
  const auto clean_dest = GetCleanRelativePath(dest_folder_path);
  const auto [src_folder, file_name] = SplitPath(clean_src);
  VXCORE_LOG_INFO("MoveFile: src=%s, dest=%s", clean_src.c_str(), clean_dest.c_str());

  const bool src_is_root = src_folder.empty() || src_folder == ".";
  const std::string src_folder_abs = src_is_root
                                         ? notebook_->GetRootFolder()
                                         : ConcatenatePaths(notebook_->GetRootFolder(), src_folder);
  const std::string src_abs = ConcatenatePaths(src_folder_abs, file_name);

  const bool dest_is_root = clean_dest.empty() || clean_dest == ".";
  const std::string dest_folder_abs =
      dest_is_root ? notebook_->GetRootFolder()
                   : ConcatenatePaths(notebook_->GetRootFolder(), clean_dest);
  const std::string dest_abs = ConcatenatePaths(dest_folder_abs, file_name);

  auto fs_src = PathFromUtf8(src_abs);
  auto fs_dest = PathFromUtf8(dest_abs);

  if (!fs::exists(fs_src)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (fs::exists(fs_dest)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Filesystem first
  try {
    fs::rename(fs_src, fs_dest);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  // Move assets directory (no-op if source has no assets)
  {
    const std::string &assets_folder_name = notebook_->GetConfig().assets_folder;
    auto *store_tmp = notebook_->GetMetadataStore();
    std::string file_uuid;
    if (store_tmp) {
      file_uuid = FindFileIdByPath(store_tmp, root_folder_id_, clean_src);
    }
    if (!file_uuid.empty()) {
      std::string old_assets_abs =
          ConcatenatePaths(ConcatenatePaths(src_folder_abs, assets_folder_name), file_uuid);
      std::string new_assets_abs =
          ConcatenatePaths(ConcatenatePaths(dest_folder_abs, assets_folder_name), file_uuid);
      // Non-fatal by design: the note file has already been renamed above, so
      // aborting here would leave the file moved but its metadata pointing at
      // the old folder (the disk/metadata divergence behind issue #2729).
      // Log loudly instead so an orphaned assets dir is diagnosable.
      VxCoreError assets_err = MoveAssetsDirectory(old_assets_abs, new_assets_abs);
      if (assets_err != VXCORE_OK) {
        VXCORE_LOG_ERROR(
            "MoveFile: failed to move assets dir for %s (error=%d); the note was "
            "moved but its assets remain at %s",
            clean_src.c_str(), assets_err, old_assets_abs.c_str());
      }
    }
  }

  // Move relative-path linked files for supported file types
  {
    std::string ext;
    size_t dot_pos = file_name.find_last_of('.');
    if (dot_pos != std::string::npos && dot_pos + 1 < file_name.size()) {
      ext = file_name.substr(dot_pos + 1);
    }

    ContentProcessor processor;
    IFileTypeHandler *handler = processor.GetHandler(ext);
    if (handler) {
      std::string content;
      VxCoreError read_err = ReadFile(fs_dest, content);
      if (read_err == VXCORE_OK) {
        auto relative_paths =
            handler->DiscoverRelativeLinks(content, notebook_->GetConfig().assets_folder);
        if (!relative_paths.empty()) {
          MoveRelativeLinkedFiles(relative_paths, src_folder_abs, dest_folder_abs,
                                  notebook_->GetRootFolder(), dest_abs);
        }
      }
    }
  }

  // DB second — UUID preserved, move to new parent
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    std::string file_id = FindFileIdByPath(store, root_folder_id_, clean_src);
    if (!file_id.empty()) {
      err = EnsureFolderAncestorChain(clean_dest);
      if (err == VXCORE_OK) {
        std::string dest_folder_id = FindFolderIdByPath(store, root_folder_id_, clean_dest);
        if (!dest_folder_id.empty()) {
          if (!store->MoveFile(file_id, dest_folder_id)) {
            VXCORE_LOG_WARN("Failed to move file in MetadataStore: id=%s", file_id.c_str());
          }
        }
      }
    }
  }

  VXCORE_LOG_INFO("MoveFile successful: %s -> %s/%s", clean_src.c_str(), clean_dest.c_str(),
                  file_name.c_str());
  return VXCORE_OK;
}

VxCoreError RawFolderManager::CopyFile(const std::string &file_path,
                                       const std::string &dest_folder_path,
                                       const std::string &new_name, std::string &out_file_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_src = GetCleanRelativePath(file_path);
  const auto clean_dest = GetCleanRelativePath(dest_folder_path);
  const auto [src_folder, file_name] = SplitPath(clean_src);
  const std::string target_name = new_name.empty() ? file_name : new_name;
  VXCORE_LOG_INFO("CopyFile: src=%s, dest=%s, target=%s", clean_src.c_str(), clean_dest.c_str(),
                  target_name.c_str());

  const bool src_is_root = src_folder.empty() || src_folder == ".";
  const std::string src_folder_abs = src_is_root
                                         ? notebook_->GetRootFolder()
                                         : ConcatenatePaths(notebook_->GetRootFolder(), src_folder);
  const std::string src_abs = ConcatenatePaths(src_folder_abs, file_name);

  const bool dest_is_root = clean_dest.empty() || clean_dest == ".";
  const std::string dest_folder_abs =
      dest_is_root ? notebook_->GetRootFolder()
                   : ConcatenatePaths(notebook_->GetRootFolder(), clean_dest);
  const std::string dest_abs = ConcatenatePaths(dest_folder_abs, target_name);

  auto fs_src = PathFromUtf8(src_abs);
  auto fs_dest = PathFromUtf8(dest_abs);

  if (!fs::exists(fs_src)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (fs::exists(fs_dest)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Filesystem first
  try {
    fs::copy_file(fs_src, fs_dest);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  // DB second — FRESH UUID
  out_file_id = GenerateUUID();

  // Copy assets directory (no-op if source has no assets)
  {
    const std::string &assets_folder_name = notebook_->GetConfig().assets_folder;
    std::string old_file_uuid;
    auto *store_tmp = notebook_->GetMetadataStore();
    if (store_tmp) {
      old_file_uuid = FindFileIdByPath(store_tmp, root_folder_id_, clean_src);
    }
    if (!old_file_uuid.empty()) {
      std::string src_assets_abs =
          ConcatenatePaths(ConcatenatePaths(src_folder_abs, assets_folder_name), old_file_uuid);
      std::string dest_assets_abs =
          ConcatenatePaths(ConcatenatePaths(dest_folder_abs, assets_folder_name), out_file_id);
      // A copy has no prior irreversible rename, but the copied note's asset
      // links would dangle. Log so a broken copy is diagnosable.
      VxCoreError assets_err = CopyAssetsDirectory(src_assets_abs, dest_assets_abs);
      if (assets_err != VXCORE_OK) {
        VXCORE_LOG_ERROR(
            "CopyFile: failed to copy assets dir for %s (error=%d); the copied "
            "note's asset links will be broken",
            clean_src.c_str(), assets_err);
      }
    }
  }

  // Rewrite asset links and copy legacy images for supported file types
  {
    std::string ext;
    size_t dot_pos = target_name.find_last_of('.');
    if (dot_pos != std::string::npos && dot_pos + 1 < target_name.size()) {
      ext = target_name.substr(dot_pos + 1);
    }

    ContentProcessor processor;
    IFileTypeHandler *handler = processor.GetHandler(ext);
    if (handler) {
      std::string content;
      VxCoreError read_err = ReadFile(fs_dest, content);
      if (read_err == VXCORE_OK) {
        // Rewrite asset links from old UUID to new UUID
        std::string old_file_uuid;
        auto *store_tmp2 = notebook_->GetMetadataStore();
        if (store_tmp2) {
          old_file_uuid = FindFileIdByPath(store_tmp2, root_folder_id_, clean_src);
        }
        if (!old_file_uuid.empty()) {
          std::string old_relative_assets =
              ConcatenatePaths(notebook_->GetConfig().assets_folder, old_file_uuid);
          std::string new_relative_assets =
              ConcatenatePaths(notebook_->GetConfig().assets_folder, out_file_id);
          std::string rewritten =
              handler->RewriteAssetLinks(content, old_relative_assets, new_relative_assets);
          if (rewritten != content) {
            WriteFile(fs_dest, rewritten);
          }
        }

        // Copy relative-path linked files
        std::string updated_content;
        VxCoreError re_read_err = ReadFile(fs_dest, updated_content);
        if (re_read_err == VXCORE_OK) {
          auto relative_paths =
              handler->DiscoverRelativeLinks(updated_content, notebook_->GetConfig().assets_folder);
          if (!relative_paths.empty()) {
            CopyRelativeLinkedFiles(relative_paths, src_folder_abs, dest_folder_abs,
                                    notebook_->GetRootFolder(), src_abs);
          }
        }
      }
    }
  }

  auto *store = notebook_->GetMetadataStore();
  if (store) {
    err = EnsureFolderAncestorChain(clean_dest);
    if (err == VXCORE_OK) {
      std::string dest_folder_id = FindFolderIdByPath(store, root_folder_id_, clean_dest);
      if (!dest_folder_id.empty()) {
        auto now = GetCurrentTimestampMillis();
        StoreFileRecord record;
        record.id = out_file_id;
        record.folder_id = dest_folder_id;
        record.name = target_name;
        record.created_utc = now;
        record.modified_utc = now;
        record.metadata = "{}";
        if (!store->CreateFile(record)) {
          VXCORE_LOG_WARN("Failed to create copied file in MetadataStore: id=%s",
                          out_file_id.c_str());
        }
      }
    }
  }

  VXCORE_LOG_INFO("CopyFile successful: id=%s", out_file_id.c_str());
  return VXCORE_OK;
}

VxCoreError RawFolderManager::ImportFile(const std::string &folder_path,
                                         const std::string &external_file_path,
                                         std::string &out_file_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("ImportFile: folder=%s, external_file=%s", folder_path.c_str(),
                  external_file_path.c_str());

  const fs::path external_fs = PathFromUtf8(external_file_path);

  // Validate external file exists and is a regular file
  if (!fs::exists(external_fs)) {
    VXCORE_LOG_ERROR("ImportFile: External file not found: %s", external_file_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }
  if (!fs::is_regular_file(external_fs)) {
    VXCORE_LOG_ERROR("ImportFile: Path is not a regular file: %s", external_file_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_folder = GetCleanRelativePath(folder_path);
  const bool is_root = clean_folder.empty() || clean_folder == ".";

  // Resolve destination folder to absolute path
  const std::string dest_folder_abs =
      is_root ? notebook_->GetRootFolder()
              : ConcatenatePaths(notebook_->GetRootFolder(), clean_folder);

  // Ensure destination folder exists on filesystem
  auto dest_folder_fs = PathFromUtf8(dest_folder_abs);
  if (!fs::is_directory(dest_folder_fs)) {
    VXCORE_LOG_ERROR("ImportFile: Destination folder not found: %s", dest_folder_abs.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  // Extract filename and handle name collision
  std::string original_name = PathToUtf8(external_fs.filename());
  std::string target_name;
  err = GetAvailableName(clean_folder, original_name, target_name);
  if (err != VXCORE_OK) {
    target_name = original_name;  // Fallback
  }

  fs::path dest_path = dest_folder_fs / PathFromUtf8(target_name);

  // Filesystem first — copy the file
  try {
    fs::copy_file(external_fs, dest_path);
    VXCORE_LOG_DEBUG("ImportFile: Copied file to: %s", PathToUtf8(dest_path).c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ImportFile: Failed to copy file: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // DB second — create record with fresh UUID
  out_file_id = GenerateUUID();
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    err = EnsureFolderAncestorChain(clean_folder);
    if (err == VXCORE_OK) {
      std::string dest_folder_id = FindFolderIdByPath(store, root_folder_id_, clean_folder);
      if (!dest_folder_id.empty()) {
        auto now = GetCurrentTimestampMillis();
        StoreFileRecord record;
        record.id = out_file_id;
        record.folder_id = dest_folder_id;
        record.name = target_name;
        record.created_utc = now;
        record.modified_utc = now;
        record.metadata = "{}";
        if (!store->CreateFile(record)) {
          VXCORE_LOG_WARN("ImportFile: Failed to create file in MetadataStore: id=%s",
                          out_file_id.c_str());
        }
      }
    }
  }

  VXCORE_LOG_INFO("ImportFile: Successfully imported file: id=%s, name=%s", out_file_id.c_str(),
                  target_name.c_str());
  return VXCORE_OK;
}

VxCoreError RawFolderManager::ImportFolder(const std::string &dest_folder_path,
                                           const std::string &external_folder_path,
                                           const std::string &suffix_allowlist,
                                           std::string &out_folder_id) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  SearchCacheGuard invalidate_guard{[this]() { InvalidateSearchCache(); }};
  VXCORE_LOG_INFO("ImportFolder: dest=%s, external=%s, suffix_allowlist=%s",
                  dest_folder_path.c_str(), external_folder_path.c_str(), suffix_allowlist.c_str());

  fs::path external_path = PathFromUtf8(external_folder_path);

  // Validate external folder exists and is a directory
  if (!fs::exists(external_path)) {
    VXCORE_LOG_ERROR("ImportFolder: External folder not found: %s", external_folder_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }
  if (!fs::is_directory(external_path)) {
    VXCORE_LOG_ERROR("ImportFolder: Path is not a directory: %s", external_folder_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Reject importing from within the notebook root. This fails CLOSED: if
  // containment cannot be verified the import is rejected rather than silently
  // proceeding without a guard. See the same guard in
  // BundledFolderManager::ImportFolder.
  if (IsPathWithin(notebook_->GetRootFolder(), external_folder_path, /*on_error=*/true)) {
    VXCORE_LOG_ERROR(
        "ImportFolder: Cannot import folder from within notebook root "
        "(or containment could not be verified): %s",
        external_folder_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Canonical source root, captured once, for the per-entry containment check.
  std::error_code src_ec;
  const fs::path canonical_source_root = fs::weakly_canonical(external_path, src_ec);
  if (src_ec) {
    VXCORE_LOG_ERROR("ImportFolder: Failed to canonicalize external folder: %s (%s)",
                     external_folder_path.c_str(), src_ec.message().c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Parse suffix allowlist
  std::set<std::string> allowed_suffixes;
  if (!suffix_allowlist.empty()) {
    std::istringstream iss(suffix_allowlist);
    std::string suffix;
    while (std::getline(iss, suffix, ';')) {
      if (!suffix.empty()) {
        if (suffix[0] == '.') {
          suffix = suffix.substr(1);
        }
        std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        allowed_suffixes.insert(suffix);
      }
    }
    VXCORE_LOG_DEBUG("ImportFolder: Parsed %zu allowed suffixes", allowed_suffixes.size());
  }

  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_dest = GetCleanRelativePath(dest_folder_path);
  const bool dest_is_root = clean_dest.empty() || clean_dest == ".";
  const std::string dest_abs = dest_is_root
                                   ? notebook_->GetRootFolder()
                                   : ConcatenatePaths(notebook_->GetRootFolder(), clean_dest);

  // Determine unique target name
  std::string original_name = PathToUtf8(external_path.filename());
  std::string target_name = original_name;
  fs::path target_path = PathFromUtf8(dest_abs) / PathFromUtf8(target_name);
  if (fs::exists(target_path)) {
    int name_suffix = 1;
    while (name_suffix <= 10000) {
      target_name = original_name + "_" + std::to_string(name_suffix);
      target_path = PathFromUtf8(dest_abs) / PathFromUtf8(target_name);
      if (!fs::exists(target_path)) {
        break;
      }
      ++name_suffix;
    }
    if (name_suffix > 10000) {
      target_name = original_name + "_" + std::to_string(GetCurrentTimestampMillis());
      target_path = PathFromUtf8(dest_abs) / PathFromUtf8(target_name);
    }
  }

  // Recursive copy with suffix filtering (filesystem first).
  // Returns false on a hard IO error so the caller can report VXCORE_ERR_IO: an
  // entry that cannot be stat'ed is NOT silently dropped, which would turn a
  // truncated import into a VXCORE_OK.
  //
  // TOCTOU: these are path-based check-then-recurse guards. A source tree
  // mutated concurrently by an attacker can still race between the check and
  // the copy; closing that would need handle-relative / no-follow traversal,
  // which is not attempted here.
  std::function<bool(const fs::path &, const fs::path &)> copy_filtered =
      [&](const fs::path &src, const fs::path &dest) -> bool {
    fs::create_directories(dest);
    for (const auto &entry : fs::directory_iterator(src)) {
      const std::string entry_name = PathToUtf8(entry.path().filename());
      // Skip hidden files/folders
      if (entry_name.empty() || entry_name[0] == '.') {
        continue;
      }
      const std::string entry_utf8 = PathToUtf8(entry.path());
      // Primary defense: never follow symlinks/junctions/other reparse
      // points, for files as well as directories.
      const ReparseState reparse_state = CheckReparsePoint(entry_utf8);
      if (reparse_state == ReparseState::kError) {
        VXCORE_LOG_ERROR("ImportFolder: Failed to stat entry: %s", entry_utf8.c_str());
        return false;
      }
      if (reparse_state == ReparseState::kYes) {
        VXCORE_LOG_WARN("ImportFolder: Skipping symlink/junction/reparse point: %s",
                        entry_utf8.c_str());
        continue;
      }
      if (entry.is_directory()) {
        // Defense in depth: cannot verify containment -> outside -> skip.
        if (!IsPathWithinCanonical(canonical_source_root, entry_utf8, /*on_error=*/false)) {
          VXCORE_LOG_WARN("ImportFolder: Skipping subdirectory outside source root: %s",
                          entry_utf8.c_str());
          continue;
        }
        if (!copy_filtered(entry.path(), dest / PathFromUtf8(entry_name))) {
          return false;
        }
      } else if (entry.is_regular_file()) {
        if (!allowed_suffixes.empty()) {
          std::string ext = PathToUtf8(entry.path().extension());
          if (!ext.empty() && ext[0] == '.') {
            ext = ext.substr(1);
          }
          std::transform(ext.begin(), ext.end(), ext.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
          if (allowed_suffixes.find(ext) == allowed_suffixes.end()) {
            continue;
          }
        }
        fs::copy_file(entry.path(), dest / PathFromUtf8(entry_name),
                      fs::copy_options::overwrite_existing);
      }
    }
    return true;
  };

  try {
    if (!copy_filtered(external_path, target_path)) {
      VXCORE_LOG_ERROR("ImportFolder: Failed to copy folder: source entry unreadable");
      std::error_code rollback_ec;
      fs::remove_all(target_path, rollback_ec);
      return VXCORE_ERR_IO;
    }
    VXCORE_LOG_DEBUG("ImportFolder: Copied folder to: %s", PathToUtf8(target_path).c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ImportFolder: Failed to copy folder: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // DB second — create records for imported folder and contents
  out_folder_id = GenerateUUID();
  auto *store = notebook_->GetMetadataStore();
  if (store) {
    err = EnsureFolderAncestorChain(clean_dest);
    if (err != VXCORE_OK) {
      VXCORE_LOG_WARN("ImportFolder: Failed to ensure ancestor chain for dest: %s",
                      clean_dest.c_str());
    }

    std::string dest_folder_id = FindFolderIdByPath(store, root_folder_id_, clean_dest);
    if (dest_folder_id.empty()) {
      VXCORE_LOG_WARN("ImportFolder: Could not find dest folder in DB");
    }

    if (!store->BeginTransaction()) {
      VXCORE_LOG_ERROR("ImportFolder: Failed to begin transaction");
      return VXCORE_ERR_DATABASE;
    }

    // Everything from here to the commit runs under the guard: an exception
    // escaping with the transaction still open would strand the imported tree
    // on disk AND leave a dangling SQLite transaction that poisons the next
    // writer on this notebook.
    try {
      // Create root imported folder record
      auto now = GetCurrentTimestampMillis();
      StoreFolderRecord root_record;
      root_record.id = out_folder_id;
      root_record.parent_id = dest_folder_id;
      root_record.name = target_name;
      root_record.created_utc = now;
      root_record.modified_utc = now;
      root_record.metadata = "{}";
      if (!store->CreateFolder(root_record)) {
        VXCORE_LOG_ERROR("ImportFolder: Failed to create root folder in DB: id=%s",
                         out_folder_id.c_str());
        store->RollbackTransaction();
        return VXCORE_ERR_DATABASE;
      }

      // Recursively create DB records for all contents. Returns false on the
      // first failure so a partial index is never committed: the caller would
      // otherwise report success for a notebook whose metadata does not
      // describe the tree that was just written to disk.
      std::function<bool(const fs::path &, const std::string &)> index_db =
          [&](const fs::path &dir, const std::string &parent_id) -> bool {
        std::error_code walk_ec;
        const bool is_dir = fs::is_directory(dir, walk_ec);
        if (walk_ec) {
          VXCORE_LOG_ERROR("ImportFolder: cannot stat %s: %s", PathToUtf8(dir).c_str(),
                           walk_ec.message().c_str());
          return false;
        }
        if (!is_dir) return true;

        fs::directory_iterator it(dir, walk_ec);
        if (walk_ec) {
          VXCORE_LOG_ERROR("ImportFolder: cannot list %s: %s", PathToUtf8(dir).c_str(),
                           walk_ec.message().c_str());
          return false;
        }
        // Advance explicitly at the TOP of each iteration and check the error
        // immediately: a failed increment turns `it` into the end iterator, so
        // a check placed after the body (or in a for-loop's increment clause)
        // would never run and a truncated walk would be committed as a
        // complete index. Snapshotting the entry first also keeps `continue`
        // safe.
        while (it != fs::directory_iterator()) {
          const fs::directory_entry entry = *it;
          it.increment(walk_ec);
          if (walk_ec) {
            VXCORE_LOG_ERROR("ImportFolder: directory walk error in %s: %s",
                             PathToUtf8(dir).c_str(), walk_ec.message().c_str());
            return false;
          }

          const std::string entry_name = PathToUtf8(entry.path().filename());
          if (entry_name.empty() || entry_name[0] == '.') {
            continue;
          }
          if (entry.is_directory()) {
            std::string sub_id = GenerateUUID();
            auto ts = GetCurrentTimestampMillis();
            StoreFolderRecord sub_record;
            sub_record.id = sub_id;
            sub_record.parent_id = parent_id;
            sub_record.name = entry_name;
            sub_record.created_utc = ts;
            sub_record.modified_utc = ts;
            sub_record.metadata = "{}";
            if (!store->CreateFolder(sub_record)) {
              VXCORE_LOG_ERROR("ImportFolder: Failed to create subfolder in DB: %s",
                               entry_name.c_str());
              return false;
            }
            // Only recurse once the parent row exists, otherwise the children
            // would be attached to a folder id that was never created.
            if (!index_db(entry.path(), sub_id)) {
              return false;
            }
          } else if (entry.is_regular_file()) {
            std::string file_id = GenerateUUID();
            auto ts = GetCurrentTimestampMillis();
            StoreFileRecord file_record;
            file_record.id = file_id;
            file_record.folder_id = parent_id;
            file_record.name = entry_name;
            file_record.created_utc = ts;
            file_record.modified_utc = ts;
            file_record.metadata = "{}";
            if (!store->CreateFile(file_record)) {
              VXCORE_LOG_ERROR("ImportFolder: Failed to create file in DB: %s", entry_name.c_str());
              return false;
            }
          }
        }
        return true;
      };

      if (!index_db(target_path, out_folder_id)) {
        VXCORE_LOG_ERROR("ImportFolder: indexing failed, rolling back");
        store->RollbackTransaction();
        return VXCORE_ERR_DATABASE;
      }

      if (!store->CommitTransaction()) {
        VXCORE_LOG_ERROR("ImportFolder: Failed to commit transaction");
        store->RollbackTransaction();
        return VXCORE_ERR_DATABASE;
      }
    } catch (const std::exception &e) {
      VXCORE_LOG_ERROR("ImportFolder: indexing failed, rolling back: %s", e.what());
      store->RollbackTransaction();
      return VXCORE_ERR_IO;
    }
  }

  VXCORE_LOG_INFO("ImportFolder: Successfully imported folder: id=%s, name=%s",
                  out_folder_id.c_str(), target_name.c_str());
  return VXCORE_OK;
}

void RawFolderManager::IterateAllFiles(
    std::function<bool(const std::string &, const FileRecord &)> callback) {
  if (InitRootFolder() != VXCORE_OK) {
    return;
  }

  std::function<bool(const std::string &)> iterate_folder = [&](const std::string &fp) -> bool {
    FolderContents contents;
    VxCoreError err = ListFolderContents(fp, false, contents);
    if (err != VXCORE_OK) {
      return true;  // Skip this folder, continue iteration
    }

    for (const auto &file : contents.files) {
      if (!callback(fp, file)) {
        return false;
      }
    }

    for (const auto &folder : contents.folders) {
      std::string child_path = ConcatenatePaths(fp, folder.name);
      if (!iterate_folder(child_path)) {
        return false;
      }
    }

    return true;
  };

  iterate_folder(".");
}

VxCoreError RawFolderManager::FindFilesByTag(const std::string &tag_name,
                                             std::string &out_files_json) {
  (void)tag_name;
  (void)out_files_json;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::ListFolderContents(const std::string &folder_path,
                                                 bool include_folders_info,
                                                 FolderContents &out_contents) {
  VxCoreError err = InitRootFolder();
  if (err != VXCORE_OK) {
    return err;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  const bool is_root_list = clean_path.empty() || clean_path == ".";
  const std::string parent_abs = is_root_list
                                     ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), clean_path);

  // Ensure ancestor chain for this folder
  err = EnsureFolderAncestorChain(clean_path);
  if (err != VXCORE_OK) {
    return err;
  }

  // Sync filesystem with DB
  FolderContents synced;
  err = SyncFolderFromFilesystem(clean_path, synced);
  if (err != VXCORE_OK) {
    return err;
  }

  out_contents.files = std::move(synced.files);
  out_contents.folders.clear();

  auto *store = notebook_->GetMetadataStore();
  std::string folder_db_id = FindFolderIdByPath(store, root_folder_id_, clean_path);
  if (folder_db_id.empty()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto db_folders = store->ListFolders(folder_db_id);

  // Filter to only folders that exist on filesystem (SyncFolderFromFilesystem already cleaned
  // stale)
  const std::vector<std::string> ignored = notebook_->GetConfig().ignored;
  for (const auto &sf : db_folders) {
    if (IsIgnoredRawEntryName(sf.name, ignored)) {
      continue;
    }
    if (!include_folders_info) {
      // Name-only placeholder (critical for SearchManager traversal)
      out_contents.folders.emplace_back(sf.name);
    } else {
      nlohmann::json meta = nlohmann::json::object();
      if (!sf.metadata.empty() && sf.metadata != "{}") {
        try {
          meta = nlohmann::json::parse(sf.metadata);
        } catch (...) {
        }
      }
      int64_t created_ms = sf.created_utc;
      int64_t modified_ms = sf.modified_utc;
      GetFilesystemTimes(ConcatenatePaths(parent_abs, sf.name), &created_ms, &modified_ms);
      out_contents.folders.emplace_back(sf.id, sf.name, created_ms, modified_ms, meta);
    }
  }

  return VXCORE_OK;
}

void RawFolderManager::InvalidateSearchCache() {
  std::lock_guard<std::mutex> lock(search_cache_mutex_);
  ++search_cache_generation_;
  search_cache_.clear();
}

VxCoreError RawFolderManager::ListFolderContentsForSearch(
    const std::string &folder_path, bool include_folders_info, bool populate_timestamps,
    FolderContents &out_contents, const std::function<bool()> &is_cancelled) {
  out_contents.files.clear();
  out_contents.folders.clear();

  if (is_cancelled && is_cancelled()) {
    return VXCORE_ERR_CANCELLED;
  }

  const auto clean_path = GetCleanRelativePath(folder_path);
  const bool is_root = clean_path.empty() || clean_path == ".";
  const std::string cache_key = is_root ? "." : clean_path;
  const std::string abs_path_str = is_root
                                       ? notebook_->GetRootFolder()
                                       : ConcatenatePaths(notebook_->GetRootFolder(), clean_path);

  const std::vector<std::string> ignored = notebook_->GetConfig().ignored;
  uint64_t snapshot_gen = 0;
  std::vector<std::string> fs_files;
  std::vector<std::string> fs_folders;
  bool cache_hit = false;

  {
    std::lock_guard<std::mutex> lock(search_cache_mutex_);
    if (search_cache_ignored_ != ignored) {
      search_cache_.clear();
      search_cache_ignored_ = ignored;
      ++search_cache_generation_;
    }
    snapshot_gen = search_cache_generation_;
    if (!populate_timestamps) {
      auto it = search_cache_.find(cache_key);
      if (it != search_cache_.end()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - it->second.timestamp < kSearchCacheTtl) {
          fs_files = it->second.files;
          fs_folders = it->second.folders;
          cache_hit = true;
        } else {
          search_cache_.erase(it);
        }
      }
    }
  }

  if (!cache_hit) {
    bool cacheable = true;
#ifdef _WIN32
    const std::wstring wide_dir = Utf8ToWideLocal(abs_path_str);
    if (wide_dir.empty()) {
      return VXCORE_ERR_NOT_FOUND;
    }
    std::wstring pattern = wide_dir;
    if (pattern.back() != L'\\' && pattern.back() != L'/') {
      pattern.push_back(L'\\');
    }
    pattern.push_back(L'*');

    WIN32_FIND_DATAW ffd{};
    HANDLE hfind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch,
                                    nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hfind == INVALID_HANDLE_VALUE) {
      const DWORD err = GetLastError();
      if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
        return VXCORE_OK;
      }
      if (err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY) {
        return VXCORE_ERR_NOT_FOUND;
      }
      return VXCORE_ERR_IO;
    }

    struct FindHandleGuard {
      HANDLE h = INVALID_HANDLE_VALUE;
      ~FindHandleGuard() {
        if (h != INVALID_HANDLE_VALUE) {
          FindClose(h);
        }
      }
    } find_guard{hfind};

    size_t entry_count = 0;
    do {
      if (is_cancelled && (++entry_count & 63U) == 0 && is_cancelled()) {
        return VXCORE_ERR_CANCELLED;
      }

      const wchar_t *wname = ffd.cFileName;
      if (!wname || wname[0] == L'\0' || wname[0] == L'.') {
        continue;
      }

      const DWORD attrs = ffd.dwFileAttributes;
      if ((attrs & FILE_ATTRIBUTE_DEVICE) != 0) {
        continue;
      }

      const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
      const bool is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
      if (is_dir) {
        if (is_reparse) {
          continue;
        }
      } else if (is_reparse && (ffd.dwReserved0 == IO_REPARSE_TAG_SYMLINK ||
                                ffd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT)) {
        continue;
      }

      std::string entry_name = WideToUtf8Local(wname);
      if (IsIgnoredRawEntryName(entry_name, ignored)) {
        continue;
      }

      if (is_dir) {
        fs_folders.push_back(std::move(entry_name));
      } else {
        fs_files.push_back(std::move(entry_name));
      }
    } while (FindNextFileW(hfind, &ffd) != 0);
    const DWORD enum_err = GetLastError();
    if (enum_err != ERROR_NO_MORE_FILES) {
      VXCORE_LOG_WARN("ListFolderContentsForSearch: FindNextFileW failed: path=%s err=%lu",
                      abs_path_str.c_str(), static_cast<unsigned long>(enum_err));
      return VXCORE_ERR_IO;
    }
#else
    const auto abs_fs_path = PathFromUtf8(abs_path_str);
    std::error_code ec;
    if (!fs::is_directory(abs_fs_path, ec) || ec) {
      return VXCORE_ERR_NOT_FOUND;
    }

    fs::directory_iterator it(abs_fs_path, ec);
    if (ec) {
      VXCORE_LOG_WARN("ListFolderContentsForSearch: Failed to open directory: %s",
                      ec.message().c_str());
      return VXCORE_ERR_IO;
    }

    const fs::directory_iterator end;
    size_t entry_count = 0;
    for (; !ec && it != end; it.increment(ec)) {
      if (is_cancelled && (++entry_count & 63U) == 0 && is_cancelled()) {
        return VXCORE_ERR_CANCELLED;
      }

      std::string entry_name = PathToUtf8(it->path().filename());
      if (IsIgnoredRawEntryName(entry_name, ignored)) {
        continue;
      }
      std::error_code status_ec;
      const auto st = it->symlink_status(status_ec);
      if (status_ec) {
        cacheable = false;
        continue;
      }
      if (fs::is_symlink(st)) {
        continue;
      }

      if (st.type() == fs::file_type::directory) {
        fs_folders.push_back(std::move(entry_name));
      } else if (st.type() == fs::file_type::regular) {
        fs_files.push_back(std::move(entry_name));
      }
    }
    if (ec) {
      VXCORE_LOG_WARN("ListFolderContentsForSearch: Directory iteration failed: %s",
                      ec.message().c_str());
      return VXCORE_ERR_IO;
    }
#endif

    if (is_cancelled && is_cancelled()) {
      return VXCORE_ERR_CANCELLED;
    }

    std::sort(fs_files.begin(), fs_files.end());
    std::sort(fs_folders.begin(), fs_folders.end());

    // Generation-checked publication: never publish cancelled, incomplete, or superseded scans.
    if (cacheable) {
      std::lock_guard<std::mutex> lock(search_cache_mutex_);
      if (search_cache_generation_ == snapshot_gen && search_cache_.size() < kMaxCachedSearchDirs) {
        CachedSearchDir entry;
        entry.files = fs_files;
        entry.folders = fs_folders;
        entry.timestamp = std::chrono::steady_clock::now();
        search_cache_[cache_key] = std::move(entry);
      }
    }
  }

  out_contents.files.reserve(fs_files.size());
  for (auto &file_name : fs_files) {
    if (is_cancelled && is_cancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    FileRecord fr;
    fr.name = std::move(file_name);
    fr.metadata = nlohmann::json::object();
    if (populate_timestamps) {
      GetFilesystemTimes(ConcatenatePaths(abs_path_str, fr.name), &fr.created_utc,
                         &fr.modified_utc);
    }
    out_contents.files.push_back(std::move(fr));
  }

  out_contents.folders.reserve(fs_folders.size());
  for (auto &folder_name : fs_folders) {
    if (is_cancelled && is_cancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    if (!include_folders_info || !populate_timestamps) {
      out_contents.folders.emplace_back(std::move(folder_name));
    } else {
      int64_t created_ms = 0;
      int64_t modified_ms = 0;
      GetFilesystemTimes(ConcatenatePaths(abs_path_str, folder_name), &created_ms, &modified_ms);
      out_contents.folders.emplace_back(std::string(), std::move(folder_name), created_ms,
                                        modified_ms, nlohmann::json::object());
    }
  }

  return VXCORE_OK;
}

VxCoreError RawFolderManager::GetFileRecordForSearch(const std::string &file_path,
                                                     bool populate_timestamps,
                                                     FileRecord &out_record) {
  const auto clean_path = GetCleanRelativePath(file_path);
  if (clean_path.empty() || clean_path == ".") {
    return VXCORE_ERR_NOT_FOUND;
  }
  const std::string abs_path = ConcatenatePaths(notebook_->GetRootFolder(), clean_path);
  const auto fs_path = PathFromUtf8(abs_path);
  std::error_code ec;
  const auto st = fs::symlink_status(fs_path, ec);
  if (ec || fs::is_symlink(st) || st.type() != fs::file_type::regular) {
    return VXCORE_ERR_NOT_FOUND;
  }

  out_record = FileRecord();
  const auto [parent, name] = SplitPath(clean_path);
  (void)parent;
  out_record.name = name;
  out_record.metadata = nlohmann::json::object();
  if (populate_timestamps) {
    GetFilesystemTimes(abs_path, &out_record.created_utc, &out_record.modified_utc);
  }
  return VXCORE_OK;
}

void RawFolderManager::GetEncryptedMarkedPaths(std::unordered_set<std::string> &out_paths) {
  auto *store = notebook_->GetMetadataStore();
  if (!store || !store->IsOpen()) {
    return;
  }
  for (auto &path : store->ListEncryptedMarkedFilePaths()) {
    out_paths.insert(NormalizePathForComparison(GetCleanRelativePath(path)));
  }
}

void RawFolderManager::EnrichSearchMatch(const std::string &relative_path, bool is_folder,
                                         std::string &io_id, int64_t &io_created_utc,
                                         int64_t &io_modified_utc, bool populate_timestamps) {
  const auto clean_path = GetCleanRelativePath(relative_path);
  if (populate_timestamps && io_created_utc == 0 && io_modified_utc == 0) {
    const std::string abs_path = (clean_path.empty() || clean_path == ".")
                                     ? notebook_->GetRootFolder()
                                     : ConcatenatePaths(notebook_->GetRootFolder(), clean_path);
    GetFilesystemTimes(abs_path, &io_created_utc, &io_modified_utc);
  }

  if (!io_id.empty()) {
    return;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store || !store->IsOpen()) {
    return;
  }

  if (!is_folder) {
    if (auto record = store->GetFileByPath(clean_path)) {
      io_id = std::move(record->id);
    }
    return;
  }

  std::string root_id;
  for (const auto &f : store->ListFolders("")) {
    if (f.name == ".") {
      root_id = f.id;
      break;
    }
  }
  if (!root_id.empty()) {
    io_id = FindFolderIdByPath(store, root_id, clean_path);
  }
}
VxCoreError RawFolderManager::ListExternalNodes(const std::string &folder_path,
                                                FolderContents &out_contents) {
  (void)folder_path;
  (void)out_contents;
  // Raw notebooks don't track external nodes - all nodes are external by definition
  return VXCORE_OK;
}

void RawFolderManager::ClearCache() {
  root_folder_id_.clear();
  InvalidateSearchCache();
}

VxCoreError RawFolderManager::MoveToRecycleBin(const std::filesystem::path &source_path) {
  SearchCacheGuard cache_guard{[this]() { InvalidateSearchCache(); }};
  return FolderManager::MoveToRecycleBin(source_path);
}

VxCoreError RawFolderManager::IndexNode(const std::string &node_path) {
  (void)node_path;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::UnindexNode(const std::string &node_path) {
  (void)node_path;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::GetFileAttachments(const std::string &file_path,
                                                 std::string &out_attachments_json) {
  (void)file_path;
  (void)out_attachments_json;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::UpdateFileAttachments(const std::string &file_path,
                                                    const std::string &attachments_json) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)attachments_json;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::AddFileAttachment(const std::string &file_path,
                                                const std::string &attachment) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)attachment;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::DeleteFileAttachment(const std::string &file_path,
                                                   const std::string &attachment) {
  if (notebook_->IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }
  (void)file_path;
  (void)attachment;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawFolderManager::SetChildrenOrder(const std::string &folder_path,
                                               const std::string &ordered_json) {
  // Raw notebooks do not maintain a persisted child-order today (no vx.json
  // FolderConfig.folders / .files vectors to permute). Reorder is bundled-
  // notebook only; raw notebooks are out of scope per the vxcore AGENTS.md
  // known-gaps table for raw notebook event/structural ops.
  (void)folder_path;
  (void)ordered_json;
  return VXCORE_ERR_NOT_IMPLEMENTED;
}

}  // namespace vxcore
