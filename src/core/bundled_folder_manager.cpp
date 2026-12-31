#include "bundled_folder_manager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef CreateFile
#undef DeleteFile
#undef MoveFile
#undef CopyFile
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <vxcore/notebook_json_keys.h>

#include "bundled_notebook.h"
#include "core/content_processor/asset_utils.h"
#include "core/content_processor/content_processor.h"
#include "core/event_names.h"
#include "encryptednote.h"
#include "encryptionkeysource.h"
#include "filetype_config.h"
#include "history_manager.h"
#include "metadata_store.h"
#include "node_transfer.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "utils/utils.h"

namespace vxcore {

namespace fs = std::filesystem;

static bool HasEncryptedSuffix(const std::string &name) {
  const auto size = name.size();
  return size >= 4 && name[size - 4] == '.' &&
         std::tolower(static_cast<unsigned char>(name[size - 3])) == 'v' &&
         std::tolower(static_cast<unsigned char>(name[size - 2])) == 'n' &&
         std::tolower(static_cast<unsigned char>(name[size - 1])) == 'e';
}
namespace {

// Missing index metadata cannot certify a subtree as ordinary. Inspect every
// physical entry, without following directory links or hydrating cloud files.
VxCoreError CheckUnindexedContentProtection(const fs::path &path) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory) return VXCORE_OK;
  if (ec) return VXCORE_ERR_IO;
  if (status.type() == fs::file_type::not_found) return VXCORE_OK;
  const auto reparse = CheckReparsePoint(PathToUtf8(path));
  if (reparse == ReparseState::kError) return VXCORE_ERR_IO;
  bool directory = fs::is_directory(status);
  if (reparse == ReparseState::kYes) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
      return VXCORE_ERR_IO;
    }
    directory = false;
#else
    return VXCORE_ERR_IO;
#endif
  } else if (!directory && !fs::is_regular_file(status)) {
    return VXCORE_ERR_IO;
  }
  if (!directory) {
    auto name = PathToUtf8(path.filename());
    if (name.size() >= 5 &&
        std::equal(name.end() - 5, name.end(), ".vswp",
                   [](unsigned char a, char b) { return std::tolower(a) == b; })) {
      name.resize(name.size() - 5);
    }
    return HasEncryptedSuffix(name) ? VXCORE_ERR_ENCRYPTION_FORMAT : VXCORE_OK;
  }
  for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
    const auto error = CheckUnindexedContentProtection(it->path());
    if (error != VXCORE_OK) return error;
  }
  return ec ? VXCORE_ERR_IO : VXCORE_OK;
}

// Helper to convert FolderConfig to StoreFolderRecord
StoreFolderRecord ToStoreFolderRecord(const FolderConfig &config, const std::string &parent_id) {
  StoreFolderRecord record;
  record.id = config.id;
  record.parent_id = parent_id;
  record.name = config.name;
  record.created_utc = config.created_utc;
  record.modified_utc = config.modified_utc;
  record.metadata = config.metadata.dump();
  return record;
}

// Helper to convert FileRecord to StoreFileRecord
StoreFileRecord ToStoreFileRecord(const FileRecord &file, const std::string &folder_id) {
  StoreFileRecord record;
  record.id = file.id;
  record.folder_id = folder_id;
  record.name = file.name;
  record.created_utc = file.created_utc;
  record.modified_utc = file.modified_utc;
  record.metadata = file.metadata.dump();
  record.tags = file.tags;
  record.attachments = file.attachments;
  return record;
}

// Helper to sync files from config to store (add/update/delete orphans)
// - Deletes files in store that no longer exist in config
// - Creates new files that exist in config but not in store
// - Updates existing files if they differ
bool SyncFilesToStore(MetadataStore *store, const std::string &folder_id,
                      const std::vector<FileRecord> &config_files) {
  if (!store) {
    return false;
  }

  // Get existing files from store
  std::vector<StoreFileRecord> store_files = store->ListFiles(folder_id);

  // Build set of config file IDs for quick lookup
  std::unordered_set<std::string> config_file_ids;
  for (const auto &file : config_files) {
    config_file_ids.insert(file.id);
  }

  // Delete orphaned files (in store but not in config)
  for (const auto &store_file : store_files) {
    if (config_file_ids.find(store_file.id) == config_file_ids.end()) {
      VXCORE_LOG_DEBUG("SyncFilesToStore: Deleting orphaned file: id=%s", store_file.id.c_str());
      if (!store->DeleteFile(store_file.id)) {
        VXCORE_LOG_WARN("SyncFilesToStore: Failed to delete orphaned file: id=%s",
                        store_file.id.c_str());
        return false;
      }
    }
  }

  // Build map of store file IDs for quick lookup
  std::unordered_map<std::string, const StoreFileRecord *> store_file_map;
  for (const auto &store_file : store_files) {
    store_file_map[store_file.id] = &store_file;
  }

  // Add or update files from config
  for (const auto &file : config_files) {
    auto it = store_file_map.find(file.id);
    if (it != store_file_map.end()) {
      // File exists in store - update it
      if (!store->UpdateFile(file.id, file.name, file.modified_utc, file.metadata.dump())) {
        VXCORE_LOG_WARN("SyncFilesToStore: Failed to update file: id=%s", file.id.c_str());
        return false;
      }
      // Also update tags
      if (!store->SetFileTags(file.id, file.tags)) {
        VXCORE_LOG_WARN("SyncFilesToStore: Failed to update file tags: id=%s", file.id.c_str());
        return false;
      }
      if (it->second->attachments != file.attachments &&
          !store->SetFileAttachments(file.id, file.attachments)) {
        VXCORE_LOG_WARN("SyncFilesToStore: Failed to update file attachments: id=%s",
                        file.id.c_str());
        return false;
      }
    } else {
      // File doesn't exist in store - create it
      StoreFileRecord file_record = ToStoreFileRecord(file, folder_id);
      if (!store->CreateFile(file_record)) {
        VXCORE_LOG_WARN("SyncFilesToStore: Failed to create file: id=%s", file.id.c_str());
        return false;
      }
    }
  }
  return true;
}

}  // namespace

BundledFolderManager::BundledFolderManager(Notebook *notebook) : FolderManager(notebook) {
  assert(notebook && notebook->GetType() == NotebookType::Bundled);
  // @notebook is not fully initialized yet.
}

BundledFolderManager::~BundledFolderManager() {}

VxCoreError BundledFolderManager::InitOnCreation() {
  const std::string folder_path(".");
  std::unique_ptr<FolderConfig> root_config;
  VxCoreError err = LoadFolderConfig(folder_path, root_config);
  if (err == VXCORE_OK) {
    // Root config already exists on disk — unexpected on a fresh creation
    // path. This can happen if a prior creation attempt partially succeeded
    // (e.g., wrote vx_notebook/contents/vx.json but crashed before completing
    // the rest of init). Refuse rather than silently overwriting; the caller
    // can decide whether to retry with a clean slate.
    VXCORE_LOG_ERROR(
        "InitOnCreation: root folder config already exists at notebook root; "
        "refusing to overwrite. Did a prior init attempt crash mid-flight?");
    return VXCORE_ERR_ALREADY_EXISTS;
  }
  if (err != VXCORE_ERR_NOT_FOUND) {
    VXCORE_LOG_ERROR("InitOnCreation: unexpected error loading root config: err=%d", err);
    return err;
  }
  root_config.reset(new FolderConfig(folder_path));
  err = SaveFolderConfig(folder_path, *root_config);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to create root folder config: error=%d", err);
    return err;
  }

  // Write-through to MetadataStore: create root folder record
  // Root folder has empty parent_id
  if (auto *store = notebook_->GetMetadataStore()) {
    StoreFolderRecord root_record = ToStoreFolderRecord(*root_config, "");
    if (!store->CreateFolder(root_record)) {
      VXCORE_LOG_WARN("Failed to create root folder in MetadataStore: id=%s",
                      root_config->id.c_str());
    }
  }

  CacheConfig(folder_path, std::move(root_config));
  return VXCORE_OK;
}

std::string BundledFolderManager::GetConfigPath(const std::string &folder_path) const {
  fs::path metadata_folder = PathFromUtf8(notebook_->GetMetadataFolder());
  fs::path config_path = metadata_folder / "contents";

  if (!folder_path.empty() && folder_path != ".") {
    config_path /= PathFromUtf8(folder_path);
  }

  config_path /= "vx.json";
  return PathToUtf8(config_path);
}

std::string BundledFolderManager::GetContentPath(const std::string &folder_path) const {
  fs::path content_path = PathFromUtf8(notebook_->GetRootFolder());

  if (!folder_path.empty() && folder_path != ".") {
    content_path /= PathFromUtf8(folder_path);
  }

  return PathToUtf8(content_path);
}

namespace {
std::string CanonicalizeMoveDirPath(std::string path) {
#ifdef _WIN32
  std::replace(path.begin(), path.end(), '\\', '/');
#endif
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  while (path.size() >= 2 && path.compare(path.size() - 2, 2, "/.") == 0) {
    path.erase(path.size() - 2);
    while (path.size() > 1 && path.back() == '/') {
      path.pop_back();
    }
  }
  return (path.empty() || path == "/") ? std::string(".") : path;
}

std::string NormalizeCacheKey(const std::string &folder_path) {
  return NormalizePathForComparison(CanonicalizeMoveDirPath(folder_path));
}
}  // namespace

FolderConfig *BundledFolderManager::GetCachedConfig(const std::string &folder_path) {
  auto it = config_cache_.find(NormalizeCacheKey(folder_path));
  if (it != config_cache_.end()) {
    return it->second.get();
  }
  return nullptr;
}

void BundledFolderManager::CacheConfig(const std::string &folder_path,
                                       std::unique_ptr<FolderConfig> config) {
  config_cache_[NormalizeCacheKey(folder_path)] = std::move(config);
}

void BundledFolderManager::InvalidateCache(const std::string &folder_path) {
  config_cache_.erase(NormalizeCacheKey(folder_path));
}

FileRecord *BundledFolderManager::FindFileRecord(FolderConfig &config,
                                                 const std::string &file_name) {
  for (auto &file : config.files) {
    if (file.name == file_name) {
      return &file;
    }
  }
  return nullptr;
}

VxCoreError BundledFolderManager::LoadFolderConfig(const std::string &folder_path,
                                                   std::unique_ptr<FolderConfig> &out_config) {
  out_config.reset();

  std::string config_path = GetConfigPath(folder_path);
  fs::path config_file_path = PathFromUtf8(config_path);
  if (notebook_->IsHeadless() &&
      (!notebook_->IsHeadlessPathVisible(folder_path) ||
       CheckReparsePoint(config_path, FileAccess::kPrivate) != ReparseState::kNo)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::error_code ec;
  if (!fs::exists(config_file_path, ec)) {
    if (ec) return VXCORE_ERR_IO;
    return VXCORE_ERR_NOT_FOUND;
  }

  std::ifstream file(config_file_path);
  if (!file.is_open()) {
    return VXCORE_ERR_IO;
  }

  try {
    nlohmann::json json;
    file >> json;
    out_config = std::make_unique<FolderConfig>(FolderConfig::FromJson(json));
    if (notebook_->IsHeadless()) {
      // Validate before lazy indexing joins names to the metadata root or publishes
      // paths in the UUID index. Never normalize a traversal into a different node.
      const auto valid = [](const std::string &name) {
        return !name.empty() && name != "." && name != ".." &&
               name.find_first_of("/\\:\0", 0, 4) == std::string::npos;
      };
      for (const auto &folder : out_config->folders) {
        if (!valid(folder)) return VXCORE_ERR_INVALID_PARAM;
      }
      for (const auto &record : out_config->files) {
        if (!valid(record.name)) return VXCORE_ERR_INVALID_PARAM;
      }
      // This is a private in-memory discovery view. A mutation must always
      // edit the complete authoritative JSON, never serialize this projection.
      const auto hidden = [&](const std::string &name) {
        return !notebook_->IsHeadlessPathVisible(ConcatenatePaths(folder_path, name));
      };
      auto &folders = out_config->folders;
      folders.erase(std::remove_if(folders.begin(), folders.end(), hidden), folders.end());
      auto &files = out_config->files;
      files.erase(std::remove_if(files.begin(), files.end(),
                                 [&](const FileRecord &record) { return hidden(record.name); }),
                  files.end());
    }
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::SaveFolderConfig(const std::string &folder_path,
                                                   const FolderConfig &config) {
  std::string config_path = GetConfigPath(folder_path);

  fs::path config_file_path = PathFromUtf8(config_path);
  fs::path config_dir = config_file_path.parent_path();

  try {
    if (!fs::exists(config_dir)) {
      fs::create_directories(config_dir);
    }

    std::ofstream file(config_file_path);
    if (!file.is_open()) {
      VXCORE_LOG_ERROR("SaveFolderConfig: cannot open metadata for writing");
      return VXCORE_ERR_IO;
    }

    nlohmann::json json = config.ToJson();
    file << json.dump(2);
    file.close();
    if (file.fail()) {
      VXCORE_LOG_ERROR("SaveFolderConfig: metadata write failed");
      return VXCORE_ERR_IO;
    }
    EmitEvent(events::kFolderConfigChanged,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("SaveFolderConfig: metadata write exception");
    return VXCORE_ERR_IO;
  }
}

VxCoreError BundledFolderManager::GetFolderConfig(const std::string &folder_path,
                                                  std::string &out_config_json) {
  out_config_json.clear();
  const auto clean_folder_path = GetCleanRelativePath(folder_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }
  out_config_json = config->ToJson().dump();
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFolderConfig(const std::string &folder_path,
                                                  FolderConfig **out_config,
                                                  const std::string *parent_id) {
  *out_config = nullptr;

  const std::string canonical_path = CanonicalizeMoveDirPath(GetCleanRelativePath(folder_path));
  FolderConfig *cached = GetCachedConfig(canonical_path);
  if (cached) {
    // Once it is in cache, we assume that it is up-to-date in store.
    *out_config = cached;
    return VXCORE_OK;
  }

  std::unique_ptr<FolderConfig> config;
  VxCoreError error = LoadFolderConfig(canonical_path, config);
  if (error != VXCORE_OK) {
    return error;
  }

  *out_config = config.get();
  CacheConfig(canonical_path, std::move(config));

  SyncFolderToStore(canonical_path, **out_config,
                    parent_id ? *parent_id : GetParentFolderId(canonical_path));
  return VXCORE_OK;
}

namespace {
VxCoreError ImportExists(const fs::path &path, bool &exists);
VxCoreError ImportWriteAtomic(const fs::path &path, const std::string &bytes, bool no_replace);
}  // namespace

// A cached config can authorize an edit only if it still describes the disk
// image. Patch that image, not the typed projection, to retain extension fields.
struct BundledFolderManager::FolderEdit {
  fs::path path;
  std::string before;
  nlohmann::json json;
  FolderConfig *cached = nullptr;

  VxCoreError Check() const;
  VxCoreError Publish() const;
};

VxCoreError BundledFolderManager::CreateFolder(const std::string &parent_path,
                                               const std::string &folder_name,
                                               std::string &out_folder_id) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  VXCORE_LOG_INFO("Creating folder: parent=%s, name=%s", parent_path.c_str(), folder_name.c_str());
  VXCORE_LOG_DEBUG("CreateFolder: folder_name bytes=[%s] len=%zu", folder_name.c_str(),
                   folder_name.size());

  const auto clean_parent_path = GetCleanRelativePath(parent_path);

  std::string content_path = GetContentPath(clean_parent_path);
  fs::path folder_path = PathFromUtf8(content_path) / PathFromUtf8(folder_name);

  if (fs::exists(folder_path)) {
    VXCORE_LOG_WARN("Folder already exists: %s", PathToUtf8(folder_path).c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  FolderEdit parent;
  VxCoreError error = PrepareFolderEdit(clean_parent_path, parent);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to get parent folder config: parent=%s, error=%d",
                     clean_parent_path.c_str(), error);
    return error;
  }

  auto *parent_config = parent.cached;
  auto it = std::find(parent_config->folders.begin(), parent_config->folders.end(), folder_name);
  if (it != parent_config->folders.end() || FindFileRecord(*parent_config, folder_name)) {
    VXCORE_LOG_WARN("Folder already exists in config: %s", folder_name.c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  const auto folder_relative_path = ConcatenatePaths(clean_parent_path, folder_name);
  const auto config_path = PathFromUtf8(GetConfigPath(folder_relative_path));
  bool occupied = false;
  error = ImportExists(config_path.parent_path(), occupied);
  if (error != VXCORE_OK) return error;
  if (occupied) return VXCORE_ERR_ALREADY_EXISTS;

  auto new_config = std::make_unique<FolderConfig>(folder_name);
  parent.json[kJsonKeyFolders].push_back(folder_name);
  parent.json[kJsonKeyModifiedUtc] = new_config->modified_utc;
  error = parent.Check();
  if (error != VXCORE_OK) {
    InvalidateCache(clean_parent_path);
    return error;
  }

  try {
    if (!fs::create_directory(folder_path)) return VXCORE_ERR_ALREADY_EXISTS;
    VXCORE_LOG_DEBUG("Created folder directory: %s", PathToUtf8(folder_path).c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Failed to create folder directory: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // Never replace a pre-existing child index. Publish the parent membership
  // last, and notify listeners only once both images and the cache agree.
  std::error_code ec;
  if (!fs::create_directory(config_path.parent_path(), ec) || ec ||
      ImportWriteAtomic(config_path, new_config->ToJson().dump(2), true) != VXCORE_OK ||
      parent.Publish() != VXCORE_OK) {
    InvalidateCache(clean_parent_path);
    InvalidateCache(folder_relative_path);
    return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  }
  parent_config->folders.push_back(folder_name);
  parent_config->modified_utc = new_config->modified_utc;
  out_folder_id = new_config->id;

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    // Use parent folder's ID (root folder also has an ID now)
    StoreFolderRecord store_record = ToStoreFolderRecord(*new_config, parent_config->id);
    if (!store->CreateFolder(store_record)) {
      VXCORE_LOG_WARN("Failed to write folder to MetadataStore: id=%s", out_folder_id.c_str());
    }
  }

  CacheConfig(folder_relative_path, std::move(new_config));
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_parent_path}});
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder_relative_path}});
  VXCORE_LOG_INFO("Folder created successfully: id=%s", out_folder_id.c_str());
  VXCORE_LOG_DEBUG("CreateFolder: emitting folder.created notebook_id=%s path=%s",
                   notebook_->GetId().c_str(), folder_relative_path.c_str());
  EmitEvent(events::kFolderCreated,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder_relative_path}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::DeleteFolder(const std::string &folder_path) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  VXCORE_LOG_INFO("Deleting folder: path=%s", folder_path.c_str());

  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  const std::string content_path = GetContentPath(clean_folder_path);
  const std::string config_path = GetConfigPath(clean_folder_path);
  const fs::path content_fs_path = PathFromUtf8(content_path);
  const fs::path config_fs_path = PathFromUtf8(config_path);

  // A folder whose on-disk content was removed outside VNote is a "phantom":
  // it must still be DELETABLE (the index entry is stale and the user wants it
  // gone), so we must NOT hard-fail here just because the content dir is absent.
  // Use the folder-specific on-disk check (IsDirectory) rather than fs::exists:
  // if some unrelated FILE now sits at the folder's path, it is NOT this
  // folder's content and must not be swept into the recycle bin.
  const bool content_exists = FolderContentExistsOnDisk(clean_folder_path);
  // Guard the contract for genuinely-unindexed paths: if there is neither
  // content NOR metadata for this path, it was never a real node -> NOT_FOUND
  // (and we must emit no folder.deleted event for a node that never existed).
  if (!content_exists && !fs::exists(config_fs_path)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  // Get the folder ID before we invalidate cache and delete
  std::string folder_id;
  FolderConfig *folder_config = nullptr;
  if (GetFolderConfig(clean_folder_path, &folder_config) == VXCORE_OK && folder_config) {
    folder_id = folder_config->id;
  }
  if (content_exists) {
    bool encrypted = false;
    const auto protection = ContainsEncryptedNotes(clean_folder_path, encrypted, true);
    if (protection != VXCORE_OK) return protection;
    if (encrypted) return RecycleProtectedNode(clean_folder_path, true);
  }

  InvalidateCache(clean_folder_path);

  const auto [parent_path, folder_name] = SplitPath(clean_folder_path);
  FolderConfig *parent_config = nullptr;
  VxCoreError error = GetFolderConfig(parent_path, &parent_config);
  if (error != VXCORE_OK) {
    return error;
  }
  auto it = std::find(parent_config->folders.begin(), parent_config->folders.end(), folder_name);
  if (it != parent_config->folders.end()) {
    parent_config->folders.erase(it);
    parent_config->modified_utc = GetCurrentTimestampMillis();
    error = SaveFolderConfig(parent_path, *parent_config);
    if (error != VXCORE_OK) {
      return error;
    }
  }

  try {
    // Move content folder to recycle bin instead of permanent delete.
    // For a phantom (content already gone) there is nothing to move/remove;
    // skip straight to metadata cleanup below.
    if (content_exists) {
      VxCoreError move_error = MoveToRecycleBin(content_fs_path);
      if (move_error != VXCORE_OK) {
        VXCORE_LOG_WARN("Failed to move folder to recycle bin, falling back to delete: %s",
                        content_path.c_str());
        fs::remove_all(content_fs_path);
      }
    }

    // Always permanently delete the config folder (vx.json metadata)
    if (fs::exists(config_fs_path)) {
      fs::remove_all(config_fs_path.parent_path());
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore(); store && !folder_id.empty()) {
      if (!store->DeleteFolder(folder_id)) {
        VXCORE_LOG_WARN("Failed to delete folder from MetadataStore: id=%s", folder_id.c_str());
      }
    }

    VXCORE_LOG_INFO("Folder deleted successfully: path=%s", clean_folder_path.c_str());
    EmitEvent(events::kFolderDeleted,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_folder_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError BundledFolderManager::UpdateFolderMetadata(const std::string &folder_path,
                                                       const std::string &metadata_json) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  try {
    nlohmann::json metadata = nlohmann::json::parse(metadata_json);
    if (!metadata.is_object()) {
      return VXCORE_ERR_JSON_PARSE;
    }

    config->metadata = metadata;
    config->modified_utc = GetCurrentTimestampMillis();

    error = SaveFolderConfig(clean_folder_path, *config);
    if (error != VXCORE_OK) {
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      if (!store->UpdateFolder(config->id, config->name, config->modified_utc,
                               config->metadata.dump())) {
        VXCORE_LOG_WARN("Failed to update folder in MetadataStore: id=%s", config->id.c_str());
      }
    }

    EmitEvent(events::kFolderMetadataUpdated,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_folder_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::UpdateNodeTimestamps(const std::string &node_path,
                                                       int64_t created_utc, int64_t modified_utc) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  if (created_utc <= 0 && modified_utc <= 0) {
    return VXCORE_OK;  // Nothing to update
  }

  const auto clean_path = GetCleanRelativePath(node_path);

  // Try as file first (files are more common)
  const auto [folder_path, file_name] = SplitPath(clean_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (file) {
    // It's a file
    if (created_utc > 0) {
      file->created_utc = created_utc;
    }
    if (modified_utc > 0) {
      file->modified_utc = modified_utc;
    }

    error = SaveFolderConfig(folder_path, *config);
    if (error != VXCORE_OK) {
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      if (!store->UpdateFile(file->id, file->name, file->modified_utc, file->metadata.dump())) {
        VXCORE_LOG_WARN("Failed to update file timestamps in MetadataStore: id=%s",
                        file->id.c_str());
      }
    }

    return VXCORE_OK;
  }

  // Try as folder — clean_path itself is the folder
  config = nullptr;
  error = GetFolderConfig(clean_path, &config);
  if (error != VXCORE_OK) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (created_utc > 0) {
    config->created_utc = created_utc;
  }
  if (modified_utc > 0) {
    config->modified_utc = modified_utc;
  }

  error = SaveFolderConfig(clean_path, *config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    if (!store->UpdateFolder(config->id, config->name, config->modified_utc,
                             config->metadata.dump())) {
      VXCORE_LOG_WARN("Failed to update folder timestamps in MetadataStore: id=%s",
                      config->id.c_str());
    }
  }

  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFolderMetadata(const std::string &folder_path,
                                                    std::string &out_metadata_json) {
  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  out_metadata_json = config->metadata.dump();
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::RenameFolder(const std::string &folder_path,
                                               const std::string &new_name) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  VXCORE_LOG_INFO("RenameFolder: folder_path=%s, new_name=%s", folder_path.c_str(),
                  new_name.c_str());
  VXCORE_LOG_DEBUG("RenameFolder: new_name bytes=[%s] len=%zu", new_name.c_str(), new_name.size());

  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  const auto [parent_path, old_name] = SplitPath(clean_folder_path);
  const std::string old_content_path = GetContentPath(clean_folder_path);
  const std::string old_config_path = GetConfigPath(clean_folder_path);
  const fs::path old_content_path_fs = PathFromUtf8(old_content_path);
  const fs::path old_config_path_fs = PathFromUtf8(old_config_path);

  if (!fs::exists(old_content_path_fs)) {
    // Distinguish a phantom (indexed in metadata but content deleted on disk)
    // from a genuinely-unindexed or externally-removed path by reloading the
    // authoritative parent vx.json from disk.
    bool is_folder = false;
    VxCoreError recheck = ReloadAndCheckIndexed(clean_folder_path, &is_folder);
    if (recheck != VXCORE_OK) {
      return recheck;
    }
    if (!is_folder) {
      return VXCORE_ERR_NOT_FOUND;
    }
    if (!fs::exists(old_content_path_fs)) {
      return VXCORE_ERR_NODE_NOT_EXISTS;
    }
  }

  const std::string new_folder_path = ConcatenatePaths(parent_path, new_name);
  const std::string new_content_path = GetContentPath(new_folder_path);
  const std::string new_config_path = GetConfigPath(new_folder_path);
  const fs::path new_content_path_fs = PathFromUtf8(new_content_path);
  const fs::path new_config_path_fs = PathFromUtf8(new_config_path);

  FolderEdit parent;
  VxCoreError error = PrepareFolderEdit(parent_path, parent);
  if (error != VXCORE_OK) {
    return error;
  }

  auto *parent_config = parent.cached;
  auto it = std::find(parent_config->folders.begin(), parent_config->folders.end(), old_name);
  if (it == parent_config->folders.end()) {
    return VXCORE_ERR_NOT_FOUND;
  }
  if (std::find(parent_config->folders.begin(), parent_config->folders.end(), new_name) !=
          parent_config->folders.end() ||
      FindFileRecord(*parent_config, new_name)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  FolderEdit folder;
  error = PrepareFolderEdit(clean_folder_path, folder);
  if (error != VXCORE_OK) {
    return error;
  }

  const auto now = GetCurrentTimestampMillis();
  parent.json[kJsonKeyFolders][static_cast<size_t>(it - parent_config->folders.begin())] = new_name;
  parent.json[kJsonKeyModifiedUtc] = now;
  folder.json[kJsonKeyName] = new_name;
  folder.json[kJsonKeyModifiedUtc] = now;
  error = parent.Check();
  if (error == VXCORE_OK) error = folder.Check();
  if (error != VXCORE_OK) {
    InvalidateCache(parent_path);
    InvalidateCache(clean_folder_path);
    return error;
  }

  const fs::path old_config_dir = old_config_path_fs.parent_path();
  const fs::path new_config_dir = new_config_path_fs.parent_path();
  error = RenameNodePath(old_content_path_fs, new_content_path_fs);
  if (error != VXCORE_OK) {
    return error;
  }

  // Descendant folder configs live beneath this directory too.
  error = RenameNodePath(old_config_dir, new_config_dir);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("RenameFolder: failed to rename metadata from %s to %s: error=%d",
                     clean_folder_path.c_str(), new_folder_path.c_str(), error);
    const auto rollback_error = RenameNodePath(new_content_path_fs, old_content_path_fs);
    if (rollback_error != VXCORE_OK) {
      VXCORE_LOG_ERROR("RenameFolder: failed to restore content from %s to %s: error=%d",
                       new_content_path.c_str(), old_content_path.c_str(), rollback_error);
    }
    return VXCORE_ERR_IO;
  }

  folder.path = folder.path.parent_path().parent_path() / new_config_dir.filename() /
                new_config_path_fs.filename();
  error = folder.Publish();
  if (error == VXCORE_OK) error = parent.Publish();
  if (error == VXCORE_OK) {
    *it = new_name;
    parent_config->modified_utc = now;
    if (auto *store = notebook_->GetMetadataStore()) {
      if (!store->UpdateFolder(folder.cached->id, new_name, now, folder.cached->metadata.dump())) {
        VXCORE_LOG_WARN("Failed to update folder in MetadataStore: id=%s",
                        folder.cached->id.c_str());
      }
    }
  } else {
    InvalidateCache(parent_path);
  }

  // Cached descendants must not remain accessible through the old path.
  const std::string norm_old = NormalizeCacheKey(clean_folder_path);
  const std::string norm_new = NormalizeCacheKey(new_folder_path);
  const auto is_in_subtree = [](const std::string &path, const std::string &root) {
    return path == root || (path.size() > root.size() && path[root.size()] == '/' &&
                            path.compare(0, root.size(), root) == 0);
  };
  for (auto cached = config_cache_.begin(); cached != config_cache_.end();) {
    if (is_in_subtree(cached->first, norm_old) || is_in_subtree(cached->first, norm_new)) {
      cached = config_cache_.erase(cached);
    } else {
      ++cached;
    }
  }

  if (error != VXCORE_OK) return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", new_folder_path}});
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", parent_path}});
  VXCORE_LOG_INFO("RenameFolder successful: folder renamed from %s to %s",
                  clean_folder_path.c_str(), new_folder_path.c_str());
  return VXCORE_OK;
}

namespace {
VxCoreError LoadFolderConfigStrictFromDisk(const fs::path &root, const fs::path &config_path,
                                           FolderConfig &out_config);
bool AffectedConfigsHaveUniqueIds(const std::vector<const FolderConfig *> &configs);
bool AffectedConfigsMatchStoreOwnership(
    MetadataStore *store, const std::vector<std::pair<std::string, const FolderConfig *>> &configs);
}  // namespace

VxCoreError BundledFolderManager::ReadFolderConfigDirect(const std::string &folder_path,
                                                         FolderConfig &out_config) const {
  return LoadFolderConfigStrictFromDisk(PathFromUtf8(notebook_->GetRootFolder()),
                                        PathFromUtf8(GetConfigPath(folder_path)), out_config);
}

VxCoreError BundledFolderManager::MoveFolder(const std::string &src_path,
                                             const std::string &dest_parent_path) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_src_path = CanonicalizeMoveDirPath(GetCleanRelativePath(src_path));
  const auto clean_dest_parent_path =
      CanonicalizeMoveDirPath(GetCleanRelativePath(dest_parent_path));
  const auto [src_parent_path, folder_name] = SplitPath(clean_src_path);
  const std::string dest_path = ConcatenatePaths(clean_dest_parent_path, folder_name);

  auto invalidate_subtree = [&](const std::string &prefix) {
    const std::string norm_prefix = NormalizeCacheKey(prefix);
    if (norm_prefix == ".") {
      config_cache_.erase(".");
      return;
    }
    const std::string norm_child_prefix = norm_prefix + "/";
    for (auto it = config_cache_.begin(); it != config_cache_.end();) {
      const std::string norm_key = NormalizePathForComparison(it->first);
      if (norm_key == norm_prefix || norm_key.rfind(norm_child_prefix, 0) == 0) {
        it = config_cache_.erase(it);
      } else {
        ++it;
      }
    }
  };

  VXCORE_LOG_INFO("MoveFolder: src_path=%s, dest_parent_path=%s", src_path.c_str(),
                  dest_parent_path.c_str());

  const std::string src_content_path = GetContentPath(clean_src_path);
  const std::string src_config_path = GetConfigPath(clean_src_path);
  const fs::path src_content_path_fs = PathFromUtf8(src_content_path);
  const fs::path src_config_path_fs = PathFromUtf8(src_config_path);

  if (!fs::exists(src_content_path_fs)) {
    // Distinguish a phantom (indexed in metadata but content deleted on disk)
    // from a genuinely-unindexed path without triggering lazy SyncFolderToStore.
    std::unique_ptr<FolderConfig> existing_config;
    if (LoadFolderConfig(clean_src_path, existing_config) == VXCORE_OK && existing_config) {
      return VXCORE_ERR_NODE_NOT_EXISTS;
    }
    return VXCORE_ERR_NOT_FOUND;
  }

  const std::string dest_content_path = GetContentPath(dest_path);
  const std::string dest_config_path = GetConfigPath(dest_path);
  const fs::path dest_content_path_fs = PathFromUtf8(dest_content_path);
  const fs::path dest_config_path_fs = PathFromUtf8(dest_config_path);

  if (fs::exists(dest_content_path_fs)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Non-recursive, strict disk-authoritative preflight before any GetFolderConfig()
  // lazy sync can overwrite MetadataStore ownership or accept malformed configs.
  const fs::path root_fs = PathFromUtf8(notebook_->GetRootFolder());
  FolderConfig strict_src_parent;
  VxCoreError error = LoadFolderConfigStrictFromDisk(
      root_fs, PathFromUtf8(GetConfigPath(src_parent_path)), strict_src_parent);
  if (error != VXCORE_OK) {
    return error;
  }
  const bool same_parent = NormalizePathForComparison(clean_dest_parent_path) ==
                           NormalizePathForComparison(src_parent_path);
  FolderConfig strict_dest_parent;
  if (same_parent) {
    strict_dest_parent = strict_src_parent;
  } else {
    error = LoadFolderConfigStrictFromDisk(
        root_fs, PathFromUtf8(GetConfigPath(clean_dest_parent_path)), strict_dest_parent);
    if (error != VXCORE_OK) {
      return error;
    }
  }
  FolderConfig strict_folder;
  error = LoadFolderConfigStrictFromDisk(root_fs, src_config_path_fs, strict_folder);
  if (error != VXCORE_OK) {
    return error;
  }

  std::map<std::string, std::pair<std::string, FolderConfig>> ancestor_configs;
  std::unordered_set<std::string> seen_norm_paths = {NormalizePathForComparison(src_parent_path),
                                                     NormalizePathForComparison(clean_src_path)};
  if (!same_parent) {
    seen_norm_paths.insert(NormalizePathForComparison(clean_dest_parent_path));
  }

  // Validate and collect distinct ancestor chains of source and destination parents.
  auto collect_ancestors = [&](const std::string &folder_rel) -> VxCoreError {
    std::string cur = folder_rel;
    while (!cur.empty() && cur != ".") {
      const auto [parent_rel, _] = SplitPath(cur);
      const std::string norm_parent = NormalizePathForComparison(parent_rel);
      if (seen_norm_paths.insert(norm_parent).second) {
        FolderConfig ancestor_cfg;
        const VxCoreError anc_err = LoadFolderConfigStrictFromDisk(
            root_fs, PathFromUtf8(GetConfigPath(parent_rel)), ancestor_cfg);
        if (anc_err != VXCORE_OK) return anc_err;
        ancestor_configs.emplace(norm_parent, std::make_pair(parent_rel, std::move(ancestor_cfg)));
      }
      cur = parent_rel;
    }
    return VXCORE_OK;
  };
  error = collect_ancestors(src_parent_path);
  if (error == VXCORE_OK && !same_parent) error = collect_ancestors(clean_dest_parent_path);
  if (error != VXCORE_OK) {
    return error;
  }

  std::vector<const FolderConfig *> affected_configs = {&strict_src_parent, &strict_folder};
  std::vector<std::pair<std::string, const FolderConfig *>> owned_configs = {
      {src_parent_path, &strict_src_parent}, {clean_src_path, &strict_folder}};
  if (!same_parent) {
    affected_configs.push_back(&strict_dest_parent);
    owned_configs.emplace_back(clean_dest_parent_path, &strict_dest_parent);
  }
  for (const auto &[norm_path, entry] : ancestor_configs) {
    affected_configs.push_back(&entry.second);
    owned_configs.emplace_back(entry.first, &entry.second);
  }
  if (!AffectedConfigsHaveUniqueIds(affected_configs) ||
      !AffectedConfigsMatchStoreOwnership(notebook_->GetMetadataStore(), owned_configs)) {
    VXCORE_LOG_ERROR("MoveFolder: duplicate or conflicting node id in affected configs for '%s'",
                     clean_src_path.c_str());
    return VXCORE_ERR_INVALID_STATE;
  }

  InvalidateCache(src_parent_path);
  InvalidateCache(clean_dest_parent_path);
  invalidate_subtree(clean_src_path);
  invalidate_subtree(dest_path);

  FolderConfig *src_parent_config = &strict_src_parent;
  FolderConfig *dest_parent_config = same_parent ? &strict_src_parent : &strict_dest_parent;
  FolderConfig *folder_config = &strict_folder;
  auto it =
      std::find(src_parent_config->folders.begin(), src_parent_config->folders.end(), folder_name);
  if (it == src_parent_config->folders.end()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto dest_it = std::find(dest_parent_config->folders.begin(), dest_parent_config->folders.end(),
                           folder_name);
  if (dest_it != dest_parent_config->folders.end() ||
      FindFileRecord(*dest_parent_config, folder_name)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  const auto src_config_dir = src_config_path_fs.parent_path();
  const auto dest_config_dir = dest_config_path_fs.parent_path();
  if (fs::exists(dest_config_dir)) return VXCORE_ERR_ALREADY_EXISTS;
  error = RenameNoReplace(src_content_path_fs, dest_content_path_fs);
  if (error != VXCORE_OK) return error;
  error = RenameNoReplace(src_config_dir, dest_config_dir);
  if (error != VXCORE_OK) {
    return RenameNoReplace(dest_content_path_fs, src_content_path_fs) == VXCORE_OK
               ? error
               : VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  }

  src_parent_config->folders.erase(it);
  src_parent_config->modified_utc = GetCurrentTimestampMillis();
  error = SaveFolderConfig(src_parent_path, *src_parent_config);
  if (error != VXCORE_OK) {
    return error;
  }

  dest_parent_config->folders.push_back(folder_name);
  dest_parent_config->modified_utc = GetCurrentTimestampMillis();
  error = SaveFolderConfig(clean_dest_parent_path, *dest_parent_config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Write-through to MetadataStore (non-recursively ensuring ancestor/moved rows on cold store).
  if (auto *store = notebook_->GetMetadataStore()) {
    std::function<bool(const std::string &, const FolderConfig *)> ensure_folder =
        [&](const std::string &rel, const FolderConfig *known) -> bool {
      const FolderConfig *cfg = known;
      if (!cfg) {
        auto it_anc = ancestor_configs.find(NormalizePathForComparison(rel));
        if (it_anc != ancestor_configs.end()) {
          cfg = &it_anc->second.second;
        } else if (NormalizePathForComparison(rel) == NormalizePathForComparison(src_parent_path)) {
          cfg = src_parent_config;
        } else {
          return false;
        }
      }
      if (store->GetFolder(cfg->id)) return true;
      std::string parent_id;
      if (rel != "." && !rel.empty()) {
        const auto [p_rel, _] = SplitPath(rel);
        const FolderConfig *p_cfg = nullptr;
        auto it_p = ancestor_configs.find(NormalizePathForComparison(p_rel));
        if (it_p != ancestor_configs.end()) {
          p_cfg = &it_p->second.second;
        } else if (NormalizePathForComparison(p_rel) ==
                   NormalizePathForComparison(src_parent_path)) {
          p_cfg = src_parent_config;
        } else {
          return false;
        }
        if (!ensure_folder(p_rel, p_cfg)) return false;
        parent_id = p_cfg->id;
      }
      auto rec = ToStoreFolderRecord(*cfg, parent_id);
      rec.modified_utc = -1;
      return store->CreateFolder(rec);
    };
    if (ensure_folder(clean_dest_parent_path, dest_parent_config)) {
      auto existing_folder = store->GetFolder(folder_config->id);
      if (!existing_folder) {
        auto rec = ToStoreFolderRecord(*folder_config, dest_parent_config->id);
        rec.modified_utc = -1;
        if (!store->CreateFolder(rec)) {
          VXCORE_LOG_WARN("Failed to create moved folder in MetadataStore: id=%s",
                          folder_config->id.c_str());
        }
      } else if (!store->MoveFolder(folder_config->id, dest_parent_config->id)) {
        VXCORE_LOG_WARN("Failed to move folder in MetadataStore: id=%s", folder_config->id.c_str());
      } else if (existing_folder->modified_utc < folder_config->modified_utc) {
        // Preserve stale sync watermark (including -1 or older positive timestamps) so
        // moving an unsynced folder never marks it fresh in MetadataStore.
        store->UpdateFolder(folder_config->id, existing_folder->name, existing_folder->modified_utc,
                            existing_folder->metadata);
      }
    }
  }

  InvalidateCache(src_parent_path);
  InvalidateCache(clean_dest_parent_path);
  invalidate_subtree(clean_src_path);
  invalidate_subtree(dest_path);

  VXCORE_LOG_INFO("MoveFolder successful: folder moved from %s to %s", clean_src_path.c_str(),
                  dest_path.c_str());
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::ContainsEncryptedNotes(const std::string &folder_path,
                                                         bool &out_contains,
                                                         bool allow_missing_config) {
  out_contains = false;
  FolderConfig *config = nullptr;
  auto error = GetFolderConfig(folder_path, &config);
  if (error == VXCORE_ERR_NOT_FOUND && allow_missing_config) {
    // Never discard surviving descendant metadata whose protection records we
    // cannot traverse. An absent or empty metadata directory has no such records.
    const auto metadata = PathFromUtf8(GetConfigPath(folder_path)).parent_path();
    std::error_code ec;
    const auto status = fs::symlink_status(metadata, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return VXCORE_ERR_IO;
    if (!ec && status.type() != fs::file_type::not_found) {
      if (CheckReparsePoint(PathToUtf8(metadata)) != ReparseState::kNo ||
          !fs::is_directory(status)) {
        return VXCORE_ERR_IO;
      }
      const bool empty = fs::is_empty(metadata, ec);
      if (ec) return VXCORE_ERR_IO;
      if (!empty) return VXCORE_ERR_NOT_FOUND;
    }
    return CheckUnindexedContentProtection(PathFromUtf8(GetContentPath(folder_path)));
  }
  if (error != VXCORE_OK) return error;
  for (const auto &file : config->files) {
    const auto protection = file.CheckProtectionMetadata();
    if (protection == VXCORE_ERR_ENCRYPTION_FORMAT) return protection;
    if (protection == VXCORE_ERR_ENCRYPTION_LOCKED) out_contains = true;
  }
  for (const auto &child : config->folders) {
    bool encrypted = false;
    error = ContainsEncryptedNotes(ConcatenatePaths(folder_path, child), encrypted,
                                   allow_missing_config);
    if (error != VXCORE_OK) return error;
    out_contains = out_contains || encrypted;
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::CopyFolder(const std::string &src_path,
                                             const std::string &dest_parent_path,
                                             const std::string &new_name,
                                             std::string &out_folder_id) {
  if (notebook_->CheckWritable() != VXCORE_OK) return notebook_->CheckWritable();
  ClearCache();
  const auto source = GetCleanRelativePath(src_path);
  const auto destination = GetCleanRelativePath(dest_parent_path);
  const auto name = new_name.empty() ? PathFilename(source) : new_name;
  nlohmann::json pending_events;
  // One transfer implementation owns the complete old-to-new UUID map, including
  // forward references into descendants, assets and protected-copy key handling.
  const auto error = NodeTransfer::CopyWithinNotebook(notebook_, source, destination, name,
                                                      out_folder_id, pending_events);
  for (const auto &event : pending_events) {
    EmitEvent(event.at("name").get_ref<const std::string &>().c_str(), event.at("data"));
  }
  return error;
}

VxCoreError BundledFolderManager::CreateFile(const std::string &folder_path,
                                             const std::string &file_name,
                                             std::string &out_file_id) {
  out_file_id.clear();
  const auto folder = GetCleanRelativePath(folder_path);
  if (folder.empty()) return VXCORE_ERR_INVALID_PARAM;
  return ChangeFile(CanonicalizeMoveDirPath(folder), {}, file_name, &out_file_id);
}

VxCoreError BundledFolderManager::DeleteFile(const std::string &file_path) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  VXCORE_LOG_INFO("DeleteFile: file_path=%s", clean_file_path.c_str());

  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  auto it = std::find_if(config->files.begin(), config->files.end(),
                         [&file_name](const FileRecord &file) { return file.name == file_name; });

  if (it == config->files.end()) {
    return VXCORE_ERR_NOT_FOUND;
  }
  const auto protection = it->CheckProtectionMetadata();
  if (protection != VXCORE_OK) {
    return protection == VXCORE_ERR_ENCRYPTION_LOCKED ? RecycleProtectedNode(clean_file_path, false)
                                                      : protection;
  }

  // Save the file ID before erasing
  std::string file_id = it->id;

  config->files.erase(it);
  config->modified_utc = GetCurrentTimestampMillis();
  error = SaveFolderConfig(folder_path, *config);
  if (error != VXCORE_OK) {
    return error;
  }

  try {
    std::string content_path = GetContentPath(folder_path);
    fs::path fs_file_path = PathFromUtf8(content_path) / PathFromUtf8(file_name);

    // Move to recycle bin instead of permanent delete
    VxCoreError move_error = MoveToRecycleBin(fs_file_path);
    if (move_error != VXCORE_OK) {
      VXCORE_LOG_WARN("Failed to move file to recycle bin, falling back to delete: %s",
                      PathToUtf8(fs_file_path).c_str());
      fs::remove(fs_file_path);
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore(); !file_id.empty()) {
      if (!store->DeleteFile(file_id)) {
        VXCORE_LOG_WARN("Failed to delete file from MetadataStore: id=%s", file_id.c_str());
      }
    }

    VXCORE_LOG_INFO("DeleteFile successful: file %s deleted", clean_file_path.c_str());
    EmitEvent(events::kFileDeleted,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError BundledFolderManager::UpdateFileMetadata(const std::string &file_path,
                                                     const std::string &metadata_json) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    nlohmann::json metadata = nlohmann::json::parse(metadata_json);
    if (!metadata.is_object()) {
      return VXCORE_ERR_JSON_PARSE;
    }

    file->metadata = metadata;
    file->modified_utc = GetCurrentTimestampMillis();

    config->modified_utc = file->modified_utc;

    error = SaveFolderConfig(folder_path, *config);
    if (error != VXCORE_OK) {
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      if (!store->UpdateFile(file->id, file->name, file->modified_utc, file->metadata.dump())) {
        notebook_->InvalidateMarkdownTags(file->id);
        VXCORE_LOG_WARN("Failed to update file in MetadataStore: id=%s", file->id.c_str());
      }
    }

    EmitEvent(events::kFileMetadataUpdated,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::UpdateFileTags(const std::string &file_path,
                                                 const std::string &tags_json) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    nlohmann::json tags = nlohmann::json::parse(tags_json);
    if (!tags.is_array()) {
      return VXCORE_ERR_JSON_PARSE;
    }

    std::vector<std::string> new_tags = tags.get<std::vector<std::string>>();

    // Preserve existing orphan assignments, but never introduce a new undefined name.
    // Validate against the old assignment list before mutating it.
    for (const auto &tag_name : new_tags) {
      if (!notebook_->FindTag(tag_name) &&
          std::find(file->tags.begin(), file->tags.end(), tag_name) == file->tags.end()) {
        return VXCORE_ERR_INVALID_PARAM;
      }
    }

    file->tags = new_tags;
    file->modified_utc = GetCurrentTimestampMillis();

    config->modified_utc = file->modified_utc;

    error = SaveFolderConfig(folder_path, *config);
    if (error != VXCORE_OK) {
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      if (!store->SetFileTags(file->id, file->tags)) {
        VXCORE_LOG_WARN("Failed to set file tags in MetadataStore: id=%s", file->id.c_str());
      }
    }

    EmitEvent(
        events::kFileTagsReplaced,
        {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}, {"tags", new_tags}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::TagFile(const std::string &file_path,
                                          const std::string &tag_name) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!notebook_->FindTag(tag_name)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  auto it = std::find(file->tags.begin(), file->tags.end(), tag_name);
  if (it != file->tags.end()) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  file->tags.push_back(tag_name);
  file->modified_utc = GetCurrentTimestampMillis();
  config->modified_utc = file->modified_utc;

  error = SaveFolderConfig(folder_path, *config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    if (!store->AddTagToFile(file->id, tag_name)) {
      VXCORE_LOG_WARN("Failed to add tag to file in MetadataStore: id=%s, tag=%s", file->id.c_str(),
                      tag_name.c_str());
    }
  }

  EmitEvent(
      events::kFileTagged,
      {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}, {"tag", tag_name}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::UntagFile(const std::string &file_path,
                                            const std::string &tag_name) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  auto it = std::find(file->tags.begin(), file->tags.end(), tag_name);
  if (it == file->tags.end()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  file->tags.erase(it);
  file->modified_utc = GetCurrentTimestampMillis();
  config->modified_utc = file->modified_utc;

  error = SaveFolderConfig(folder_path, *config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    if (!store->RemoveTagFromFile(file->id, tag_name)) {
      VXCORE_LOG_WARN("Failed to remove tag from file in MetadataStore: id=%s, tag=%s",
                      file->id.c_str(), tag_name.c_str());
    }
  }

  EmitEvent(
      events::kFileUntagged,
      {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}, {"tag", tag_name}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFileInfo(const std::string &file_path,
                                              std::string &out_file_info_json) {
  const FileRecord *record = nullptr;
  VxCoreError error = GetFileInfo(file_path, &record);
  if (error != VXCORE_OK) {
    return error;
  }
  out_file_info_json = record->ToJson().dump();
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFileInfo(const std::string &file_path,
                                              const FileRecord **out_record) {
  *out_record = nullptr;

  const auto clean_file_path = GetCleanRelativePath(file_path);
  const auto [folder_path, file_name] = SplitPath(clean_file_path);

  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  *out_record = file;
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFileMetadata(const std::string &file_path,
                                                  std::string &out_metadata_json) {
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  out_metadata_json = file->metadata.dump();
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::RenameFile(const std::string &file_path,
                                             const std::string &new_name) {
  const auto [folder, old_name] = SplitPath(GetCleanRelativePath(file_path));
  if (old_name.empty()) return VXCORE_ERR_INVALID_PARAM;
  return ChangeFile(folder, old_name, new_name, nullptr);
}

VxCoreError BundledFolderManager::MoveFile(const std::string &src_file_path,
                                           const std::string &dest_folder_path, bool managed) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_src_file_path = GetCleanRelativePath(src_file_path);
  const auto clean_dest_folder_path =
      CanonicalizeMoveDirPath(GetCleanRelativePath(dest_folder_path));
  const auto [src_folder_path, file_name] = SplitPath(clean_src_file_path);
  VXCORE_LOG_INFO("MoveFile: src_file_path=%s, dest_folder_path=%s", clean_src_file_path.c_str(),
                  clean_dest_folder_path.c_str());

  // Non-recursive, strict disk-authoritative preflight before any GetFolderConfig()
  // lazy sync can overwrite MetadataStore ownership or accept malformed configs.
  const fs::path root_fs = PathFromUtf8(notebook_->GetRootFolder());
  FolderConfig strict_src;
  VxCoreError error = LoadFolderConfigStrictFromDisk(
      root_fs, PathFromUtf8(GetConfigPath(src_folder_path)), strict_src);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("MoveFile: cannot load source folder config: path=%s, error=%d",
                     src_folder_path.c_str(), error);
    return error;
  }

  const FileRecord *strict_file = FindFileRecord(strict_src, file_name);
  if (!strict_file) {
    VXCORE_LOG_ERROR(
        "MoveFile: no metadata record for '%s' in source folder '%s' "
        "(vx.json and disk may have drifted)",
        file_name.c_str(), src_folder_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  const bool same_folder = NormalizePathForComparison(src_folder_path) ==
                           NormalizePathForComparison(clean_dest_folder_path);
  FolderConfig strict_dest;
  std::vector<const FolderConfig *> affected_configs = {&strict_src};
  std::vector<std::pair<std::string, const FolderConfig *>> owned_configs = {
      {src_folder_path, &strict_src}};
  if (!same_folder) {
    error = LoadFolderConfigStrictFromDisk(
        root_fs, PathFromUtf8(GetConfigPath(clean_dest_folder_path)), strict_dest);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("MoveFile: cannot load destination folder config: path=%s, error=%d",
                       clean_dest_folder_path.c_str(), error);
      return error;
    }
    affected_configs.push_back(&strict_dest);
    owned_configs.emplace_back(clean_dest_folder_path, &strict_dest);
  }
  std::map<std::string, std::pair<std::string, FolderConfig>> ancestor_configs;
  std::unordered_set<std::string> seen_norm_paths = {NormalizePathForComparison(src_folder_path)};
  if (!same_folder) {
    seen_norm_paths.insert(NormalizePathForComparison(clean_dest_folder_path));
  }

  // Validate and collect distinct ancestor chains of source and destination folders
  // (shared across ordinary and protected file moves).
  auto collect_ancestors = [&](const std::string &folder_rel) -> VxCoreError {
    std::string cur = folder_rel;
    while (!cur.empty() && cur != ".") {
      const auto [parent_rel, _] = SplitPath(cur);
      const std::string norm_parent = NormalizePathForComparison(parent_rel);
      if (seen_norm_paths.insert(norm_parent).second) {
        FolderConfig ancestor_cfg;
        const VxCoreError anc_err = LoadFolderConfigStrictFromDisk(
            root_fs, PathFromUtf8(GetConfigPath(parent_rel)), ancestor_cfg);
        if (anc_err != VXCORE_OK) return anc_err;
        ancestor_configs.emplace(norm_parent, std::make_pair(parent_rel, std::move(ancestor_cfg)));
      }
      cur = parent_rel;
    }
    return VXCORE_OK;
  };
  error = collect_ancestors(src_folder_path);
  if (error == VXCORE_OK && !same_folder) error = collect_ancestors(clean_dest_folder_path);
  if (error != VXCORE_OK) {
    return error;
  }
  for (const auto &[norm_path, entry] : ancestor_configs) {
    affected_configs.push_back(&entry.second);
    owned_configs.emplace_back(entry.first, &entry.second);
  }
  if (!AffectedConfigsHaveUniqueIds(affected_configs) ||
      !AffectedConfigsMatchStoreOwnership(notebook_->GetMetadataStore(), owned_configs)) {
    VXCORE_LOG_ERROR("MoveFile: duplicate or conflicting node id in affected configs for '%s'",
                     clean_src_file_path.c_str());
    return VXCORE_ERR_INVALID_STATE;
  }

  InvalidateCache(src_folder_path);
  InvalidateCache(clean_dest_folder_path);

  const auto protection = strict_file->CheckProtectionMetadata();
  if (protection != VXCORE_OK) {
    return !managed && protection == VXCORE_ERR_ENCRYPTION_LOCKED
               ? MoveProtectedFile(clean_src_file_path, clean_dest_folder_path)
               : protection;
  }

  FolderConfig *src_config = &strict_src;
  FileRecord *file = FindFileRecord(*src_config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }
  FolderConfig *dest_config = same_folder ? &strict_src : &strict_dest;
  FileRecord *existing_file = FindFileRecord(*dest_config, file_name);
  if (existing_file || std::find(dest_config->folders.begin(), dest_config->folders.end(),
                                 file_name) != dest_config->folders.end()) {
    // NOTE: distinct from the on-disk collision below — this one means the
    // destination vx.json ALREADY lists the name, which can happen without a
    // corresponding file on disk. Keep the two messages distinguishable.
    VXCORE_LOG_ERROR(
        "MoveFile: destination folder '%s' already has a metadata record named "
        "'%s'",
        clean_dest_folder_path.c_str(), file_name.c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  const std::string src_content_path = GetContentPath(src_folder_path);
  const std::string dest_content_path = GetContentPath(clean_dest_folder_path);
  fs::path src_fs_path = PathFromUtf8(src_content_path) / PathFromUtf8(file_name);
  fs::path dest_fs_path = PathFromUtf8(dest_content_path) / PathFromUtf8(file_name);

  std::error_code stat_ec;
  const bool src_on_disk = fs::exists(src_fs_path, stat_ec);
  if (stat_ec) {
    VXCORE_LOG_ERROR("MoveFile: cannot stat source %s: %s", PathToUtf8(src_fs_path).c_str(),
                     stat_ec.message().c_str());
    return VXCORE_ERR_IO;
  }
  if (!src_on_disk) {
    VXCORE_LOG_ERROR("MoveFile: source file listed in vx.json but missing on disk: %s",
                     PathToUtf8(src_fs_path).c_str());
    return VXCORE_ERR_NODE_NOT_EXISTS;
  }

  const bool dest_on_disk = fs::exists(dest_fs_path, stat_ec);
  if (stat_ec) {
    VXCORE_LOG_ERROR("MoveFile: cannot stat destination %s: %s", PathToUtf8(dest_fs_path).c_str(),
                     stat_ec.message().c_str());
    return VXCORE_ERR_IO;
  }
  if (dest_on_disk) {
    VXCORE_LOG_ERROR("MoveFile: a file already exists on disk at %s",
                     PathToUtf8(dest_fs_path).c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  if (managed) {
    error = NodeTransfer::MoveManagedFileData(notebook_, clean_src_file_path,
                                              clean_dest_folder_path, file->id);
    if (error != VXCORE_OK) return error;
  } else {
    error = RenameNoReplace(src_fs_path, dest_fs_path);
    if (error != VXCORE_OK) return error;
    // Legacy interactive moves commit metadata even if ancillary files could
    // not be migrated. Owner commands never enter this best-effort path.
    const std::string &assets_folder_name = notebook_->GetConfig().assets_folder;
    std::string old_assets_abs =
        ConcatenatePaths(ConcatenatePaths(src_content_path, assets_folder_name), file->id);
    std::string new_assets_abs =
        ConcatenatePaths(ConcatenatePaths(dest_content_path, assets_folder_name), file->id);
    VxCoreError assets_err = MoveAssetsDirectory(old_assets_abs, new_assets_abs);
    if (assets_err != VXCORE_OK) {
      VXCORE_LOG_ERROR(
          "MoveFile: failed to move assets dir for %s (error=%d); the note was "
          "moved but its assets remain at %s",
          clean_src_file_path.c_str(), assets_err, old_assets_abs.c_str());
    }
  }

  // Move relative-path linked files for supported file types
  if (!managed) {
    std::string ext;
    size_t dot_pos = file_name.find_last_of('.');
    if (dot_pos != std::string::npos && dot_pos + 1 < file_name.size()) {
      ext = file_name.substr(dot_pos + 1);
    }

    ContentProcessor processor;
    IFileTypeHandler *handler = processor.GetHandler(ext);
    if (handler) {
      std::string content;
      VxCoreError read_err = ReadFile(dest_fs_path, content);
      if (read_err == VXCORE_OK) {
        auto relative_paths =
            handler->DiscoverRelativeLinks(content, notebook_->GetConfig().assets_folder);
        if (FilterIndexedRelativeLinks(relative_paths, src_content_path) != VXCORE_OK)
          relative_paths.clear();  // An uncertain inventory never authorizes moving a target note.
        if (!relative_paths.empty()) {
          std::string src_dir = PathToGenericUtf8(PathFromUtf8(src_content_path));
          std::string dest_dir = PathToGenericUtf8(PathFromUtf8(dest_content_path));
          MoveRelativeLinkedFiles(relative_paths, src_dir, dest_dir, notebook_->GetRootFolder(),
                                  PathToGenericUtf8(dest_fs_path));
        }
      }
    }
  }

  FileRecord file_copy = *file;
  file_copy.modified_utc = GetCurrentTimestampMillis();

  auto it = std::find_if(src_config->files.begin(), src_config->files.end(),
                         [&file_name](const FileRecord &f) { return f.name == file_name; });
  if (it == src_config->files.end()) {
    // Defensive: FindFileRecord matched above, so this should be unreachable.
    // erase(end()) would be undefined behaviour, so bail loudly instead.
    VXCORE_LOG_ERROR(
        "MoveFile: record for '%s' vanished from source config after the file was "
        "already renamed to %s; metadata is now out of sync with disk",
        file_name.c_str(), PathToUtf8(dest_fs_path).c_str());
    return VXCORE_ERR_INVALID_STATE;
  }
  src_config->files.erase(it);
  src_config->modified_utc = file_copy.modified_utc;
  error = SaveFolderConfig(src_folder_path, *src_config);
  if (error != VXCORE_OK) {
    // The file is ALREADY renamed on disk at this point, so a failure here is
    // exactly the disk/metadata divergence behind issue #2729. Log it loudly.
    VXCORE_LOG_ERROR(
        "MoveFile: failed to save source folder config '%s' (error=%d) AFTER the "
        "file was moved to %s; vx.json still lists it in the old folder",
        src_folder_path.c_str(), error, PathToUtf8(dest_fs_path).c_str());
    return error;
  }

  dest_config->files.push_back(file_copy);
  dest_config->modified_utc = file_copy.modified_utc;
  error = SaveFolderConfig(clean_dest_folder_path, *dest_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR(
        "MoveFile: failed to save destination folder config '%s' (error=%d) AFTER "
        "the file was moved to %s; the note is now listed in neither folder",
        clean_dest_folder_path.c_str(), error, PathToUtf8(dest_fs_path).c_str());
    return error;
  }

  InvalidateCache(src_folder_path);
  InvalidateCache(clean_dest_folder_path);
  // Write-through to MetadataStore (non-recursively ensuring dest ancestor/file row on cold store).
  if (auto *store = notebook_->GetMetadataStore()) {
    std::function<bool(const std::string &, const FolderConfig *)> ensure_folder =
        [&](const std::string &rel, const FolderConfig *known) -> bool {
      const FolderConfig *cfg = known;
      if (!cfg) {
        auto it_anc = ancestor_configs.find(NormalizePathForComparison(rel));
        if (it_anc != ancestor_configs.end()) {
          cfg = &it_anc->second.second;
        } else if (NormalizePathForComparison(rel) == NormalizePathForComparison(src_folder_path)) {
          cfg = src_config;
        } else {
          return false;
        }
      }
      if (store->GetFolder(cfg->id)) return true;
      std::string parent_id;
      if (rel != "." && !rel.empty()) {
        const auto [p_rel, _] = SplitPath(rel);
        const FolderConfig *p_cfg = nullptr;
        auto it_p = ancestor_configs.find(NormalizePathForComparison(p_rel));
        if (it_p != ancestor_configs.end()) {
          p_cfg = &it_p->second.second;
        } else if (NormalizePathForComparison(p_rel) ==
                   NormalizePathForComparison(src_folder_path)) {
          p_cfg = src_config;
        } else {
          return false;
        }
        if (!ensure_folder(p_rel, p_cfg)) return false;
        parent_id = p_cfg->id;
      }
      auto rec = ToStoreFolderRecord(*cfg, parent_id);
      rec.modified_utc = -1;
      return store->CreateFolder(rec);
    };
    if (ensure_folder(clean_dest_folder_path, dest_config)) {
      if (!store->GetFile(file_copy.id)) {
        if (!store->CreateFile(ToStoreFileRecord(file_copy, dest_config->id))) {
          VXCORE_LOG_WARN("Failed to create moved file in MetadataStore: id=%s",
                          file_copy.id.c_str());
        }
      } else if (!store->MoveFile(file_copy.id, dest_config->id)) {
        VXCORE_LOG_WARN("Failed to move file in MetadataStore: id=%s", file_copy.id.c_str());
      }
    }
  }

  VXCORE_LOG_INFO("MoveFile successful: file moved from %s to %s", clean_src_file_path.c_str(),
                  ConcatenatePaths(clean_dest_folder_path, file_name).c_str());
  EmitEvent(events::kFileMoved, {{kJsonKeyNotebookId, notebook_->GetId()},
                                 {"oldPath", clean_src_file_path},
                                 {"newPath", ConcatenatePaths(clean_dest_folder_path, file_name)}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::CopyFile(const std::string &src_file_path,
                                           const std::string &dest_folder_path,
                                           const std::string &new_name, std::string &out_file_id) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  ClearCache();
  const auto clean_src_file_path = GetCleanRelativePath(src_file_path);
  const auto clean_dest_folder_path = GetCleanRelativePath(dest_folder_path);

  const auto [src_folder_path, file_name] = SplitPath(clean_src_file_path);
  const std::string target_name = new_name.empty() ? file_name : new_name;
  VXCORE_LOG_INFO("Copying file: src=%s, dest=%s, new_name=%s", clean_src_file_path.c_str(),
                  clean_dest_folder_path.c_str(), target_name.c_str());

  FolderConfig *src_config = nullptr;
  VxCoreError error = GetFolderConfig(src_folder_path, &src_config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*src_config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }
  const auto protection = file->CheckProtectionMetadata();
  if (protection != VXCORE_OK) {
    if (protection != VXCORE_ERR_ENCRYPTION_LOCKED) return protection;
    nlohmann::json events;
    error = NodeTransfer::CopyWithinNotebook(notebook_, clean_src_file_path, clean_dest_folder_path,
                                             target_name, out_file_id, events);
    for (const auto &event : events) {
      EmitEvent(event.at("name").get_ref<const std::string &>().c_str(), event.at("data"));
    }
    return error;
  }
  std::vector<NoteLinkBinding> copy_bindings;
  error = NoteLinks::ReadBindings(file->metadata, copy_bindings);
  if (error != VXCORE_OK) return error;

  FolderConfig *dest_config = nullptr;
  error = GetFolderConfig(clean_dest_folder_path, &dest_config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *existing_file = FindFileRecord(*dest_config, target_name);
  if (existing_file) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  const std::string src_content_path = GetContentPath(src_folder_path);
  const std::string dest_content_path = GetContentPath(clean_dest_folder_path);
  fs::path src_fs_path = PathFromUtf8(src_content_path) / PathFromUtf8(file_name);
  fs::path dest_fs_path = PathFromUtf8(dest_content_path) / PathFromUtf8(target_name);

  if (!fs::exists(src_fs_path)) {
    return VXCORE_ERR_NODE_NOT_EXISTS;
  }

  if (fs::exists(dest_fs_path)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  try {
    fs::copy_file(src_fs_path, dest_fs_path);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }

  FileRecord new_file = *file;
  new_file.id = GenerateUUID();
  new_file.name = target_name;
  new_file.created_utc = GetCurrentTimestampMillis();
  new_file.modified_utc = new_file.created_utc;
  for (auto &binding : copy_bindings) {
    if (binding.target_id == file->id) binding.target_id = new_file.id;
  }
  error = NoteLinks::MergeBindings(new_file.metadata, copy_bindings);
  if (error != VXCORE_OK) return error;

  out_file_id = new_file.id;

  // Copy assets directory (no-op if source has no assets)
  {
    const std::string &assets_folder_name = notebook_->GetConfig().assets_folder;
    std::string src_assets_abs =
        ConcatenatePaths(ConcatenatePaths(src_content_path, assets_folder_name), file->id);
    std::string dest_assets_abs =
        ConcatenatePaths(ConcatenatePaths(dest_content_path, assets_folder_name), new_file.id);
    // A copy has no prior irreversible rename, but the copied note's asset
    // links would dangle. Log so a broken copy is diagnosable.
    VxCoreError assets_err = CopyAssetsDirectory(src_assets_abs, dest_assets_abs);
    if (assets_err != VXCORE_OK) {
      VXCORE_LOG_ERROR(
          "CopyFile: failed to copy assets dir for %s (error=%d); the copied "
          "note's asset links will be broken",
          clean_src_file_path.c_str(), assets_err);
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
      VxCoreError read_err = ReadFile(dest_fs_path, content);
      if (read_err == VXCORE_OK) {
        // Rewrite asset links from old UUID to new UUID
        std::string old_relative_assets =
            ConcatenatePaths(notebook_->GetConfig().assets_folder, file->id);
        std::string new_relative_assets =
            ConcatenatePaths(notebook_->GetConfig().assets_folder, new_file.id);
        std::string rewritten =
            handler->RewriteAssetLinks(content, old_relative_assets, new_relative_assets);
        if (rewritten != content) {
          WriteFile(dest_fs_path, rewritten);
        }

        // Copy relative-path linked files
        // Use the (possibly rewritten) content from dest file
        std::string updated_content;
        VxCoreError re_read_err = ReadFile(dest_fs_path, updated_content);
        if (re_read_err == VXCORE_OK) {
          auto relative_paths =
              handler->DiscoverRelativeLinks(updated_content, notebook_->GetConfig().assets_folder);
          if (FilterIndexedRelativeLinks(relative_paths, src_content_path) != VXCORE_OK)
            relative_paths.clear();
          if (!relative_paths.empty()) {
            std::string src_dir = PathToGenericUtf8(PathFromUtf8(src_content_path));
            std::string dest_dir = PathToGenericUtf8(PathFromUtf8(dest_content_path));
            CopyRelativeLinkedFiles(relative_paths, src_dir, dest_dir, notebook_->GetRootFolder(),
                                    PathToGenericUtf8(src_fs_path));
          }
        }
      }
    }
  }

  dest_config->files.push_back(new_file);
  dest_config->modified_utc = new_file.created_utc;
  error = SaveFolderConfig(clean_dest_folder_path, *dest_config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    StoreFileRecord file_record = ToStoreFileRecord(new_file, dest_config->id);
    if (!store->CreateFile(file_record)) {
      VXCORE_LOG_WARN("Failed to create file in MetadataStore: id=%s", out_file_id.c_str());
    }
  }

  VXCORE_LOG_INFO("File copied successfully: id=%s", out_file_id.c_str());
  return VXCORE_OK;
}

void BundledFolderManager::IterateAllFiles(
    std::function<bool(const std::string &, const FileRecord &)> callback) {
  std::function<bool(const std::string &)> iterate_folder = [&](const std::string &fp) {
    FolderConfig *config = nullptr;
    VxCoreError error = GetFolderConfig(fp, &config);
    if (error != VXCORE_OK) {
      return true;
    }

    for (const auto &file : config->files) {
      if (!callback(fp, file)) {
        return false;
      }
    }

    for (const auto &folder_name : config->folders) {
      std::string child_path = ConcatenatePaths(fp, folder_name);
      if (!iterate_folder(child_path)) {
        return false;
      }
    }

    return true;
  };

  iterate_folder(".");
}

VxCoreError BundledFolderManager::FindFilesByTag(const std::string &tag_name,
                                                 std::string &out_files_json) {
  nlohmann::json files_array = nlohmann::json::array();

  IterateAllFiles(
      [&tag_name, &files_array](const std::string &folder_path, const FileRecord &file) {
        (void)folder_path;
        if (std::find(file.tags.begin(), file.tags.end(), tag_name) != file.tags.end()) {
          files_array.push_back(file.ToJson());
        }
        return true;
      });

  out_files_json = files_array.dump();
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::ListFolderContents(const std::string &folder_path,
                                                     bool include_folders_info,
                                                     FolderContents &out_contents) {
  const auto clean_folder_path = GetCleanRelativePath(folder_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  bool reloaded_parent = false;
  while (true) {
    out_contents.files = config->files;
    out_contents.folders.clear();
    out_contents.folders.reserve(config->folders.size());
    bool retry_after_reload = false;

    for (const auto &subfolder_name : config->folders) {
      if (include_folders_info == false) {
        out_contents.folders.emplace_back(subfolder_name);
        continue;
      }
      std::string subfolder_path = ConcatenatePaths(clean_folder_path, subfolder_name);
      FolderConfig *subfolder_config = nullptr;
      error = GetFolderConfig(subfolder_path, &subfolder_config);
      if (error == VXCORE_OK && subfolder_config) {
        out_contents.folders.emplace_back(
            subfolder_config->id, subfolder_config->name, subfolder_config->created_utc,
            subfolder_config->modified_utc, subfolder_config->metadata);
      } else if (!reloaded_parent) {
        // A missing child vx.json may mean the parent's cached vx.json is stale
        // (e.g. external sync removed the subfolder). Reload the parent once.
        reloaded_parent = true;
        VxCoreError reload_err = ReloadFolderFromDisk(clean_folder_path);
        if (reload_err != VXCORE_OK) {
          return reload_err;
        }
        error = GetFolderConfig(clean_folder_path, &config);
        if (error != VXCORE_OK) {
          return error;
        }
        retry_after_reload = true;
        break;
      } else if (!NodeContentExistsOnDisk(subfolder_path, true)) {
        // Still indexed in fresh parent vx.json, child vx.json missing, and
        // content missing on disk: surface minimal entry so caller can flag it.
        out_contents.folders.emplace_back(subfolder_name);
      }
    }

    if (!retry_after_reload) {
      break;
    }
  }

  return VXCORE_OK;
}

VxCoreError BundledFolderManager::ListFolderContentsForSearch(
    const std::string &folder_path, bool include_folders_info, bool, FolderContents &out_contents,
    const std::function<bool()> &is_cancelled) {
  // Workers must not populate the owner's config cache or trigger SQLite write-through.
  if (is_cancelled && is_cancelled()) return VXCORE_ERR_CANCELLED;
  const auto path = GetCleanRelativePath(folder_path);
  std::unique_ptr<FolderConfig> config;
  auto error = LoadFolderConfig(path, config);
  if (error != VXCORE_OK) return error;
  out_contents.files = std::move(config->files);
  out_contents.folders.clear();
  out_contents.folders.reserve(config->folders.size());
  for (const auto &name : config->folders) {
    if (is_cancelled && is_cancelled()) return VXCORE_ERR_CANCELLED;
    if (!IsSingleName(name) || name == "." || name == "..") continue;
    if (!include_folders_info) {
      out_contents.folders.emplace_back(name);
      continue;
    }
    std::unique_ptr<FolderConfig> child;
    const auto child_path = ConcatenatePaths(path, name);
    if (LoadFolderConfig(child_path, child) == VXCORE_OK) {
      out_contents.folders.emplace_back(child->id, child->name, child->created_utc,
                                        child->modified_utc, child->metadata);
    } else if (!NodeContentExistsOnDisk(child_path, true)) {
      out_contents.folders.emplace_back(name);
    }
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFileRecordForSearch(const std::string &file_path, bool,
                                                         FileRecord &out_record) {
  return ReadFileRecordDirect(file_path, out_record);
}

VxCoreError BundledFolderManager::PrepareTagFolder(const std::string &path,
                                                   const std::string &parent_id,
                                                   std::unique_ptr<FolderConfig> &config,
                                                   bool force_sync) {
  const auto error = LoadFolderConfig(path, config);
  if (error != VXCORE_OK) return error;
  return SyncFolderToStore(path, *config, parent_id, force_sync, false) ? VXCORE_OK
                                                                        : VXCORE_ERR_DATABASE;
}

void BundledFolderManager::ClearCache() { config_cache_.clear(); }

void BundledFolderManager::InvalidateFolderCache(const std::string &folder_path) {
  InvalidateCache(GetCleanRelativePath(folder_path));
}

VxCoreError BundledFolderManager::ReloadFolderFromDisk(const std::string &folder_path) {
  const auto clean_folder_path = CanonicalizeMoveDirPath(GetCleanRelativePath(folder_path));
  InvalidateCache(clean_folder_path);

  std::unique_ptr<FolderConfig> config;
  VxCoreError error = LoadFolderConfig(clean_folder_path, config);
  if (error != VXCORE_OK) {
    return error;
  }

  FolderConfig *raw_config = config.get();
  CacheConfig(clean_folder_path, std::move(config));
  SyncFolderToStore(clean_folder_path, *raw_config, GetParentFolderId(clean_folder_path),
                    /*force_sync=*/true);
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::ReloadAndCheckIndexed(const std::string &relative_path,
                                                        bool *out_is_folder) {
  const auto clean_path = CanonicalizeMoveDirPath(GetCleanRelativePath(relative_path));
  if (clean_path.empty() || clean_path == ".") {
    VxCoreError error = ReloadFolderFromDisk(".");
    if (error != VXCORE_OK) {
      return error;
    }
    if (out_is_folder) {
      *out_is_folder = true;
    }
    return VXCORE_OK;
  }

  const auto [parent_path, node_name] = SplitPath(clean_path);
  VxCoreError error = ReloadFolderFromDisk(parent_path);
  if (error != VXCORE_OK) {
    return error;
  }

  FolderConfig *parent_config = GetCachedConfig(parent_path);
  if (!parent_config) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (FindFileRecord(*parent_config, node_name) != nullptr) {
    if (out_is_folder) {
      *out_is_folder = false;
    }
    return VXCORE_OK;
  }

  const bool is_folder = std::find(parent_config->folders.begin(), parent_config->folders.end(),
                                   node_name) != parent_config->folders.end();
  InvalidateCache(clean_path);
  if (is_folder) {
    if (out_is_folder) {
      *out_is_folder = true;
    }
    return VXCORE_OK;
  }

  return VXCORE_ERR_NOT_FOUND;
}
VxCoreError BundledFolderManager::SyncMetadataStoreFromConfigs() {
  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    VXCORE_LOG_ERROR("SyncMetadataStoreFromConfigs: MetadataStore not available");
    return VXCORE_ERR_INVALID_STATE;
  }

  VXCORE_LOG_INFO("SyncMetadataStoreFromConfigs: Starting sync from config files");

  // Preserve device-local completion history, including on a failed partial apply.
  const auto last_sync = store->GetNotebookMetadata("last_sync_utc");
  const auto history = store->GetNotebookMetadata(kMetaKeyHistory);
  if (!store->BeginTransaction()) return VXCORE_ERR_IO;
  struct RebuildTransaction {
    MetadataStore *store;
    BundledFolderManager *manager;
    bool committed = false;
    ~RebuildTransaction() {
      if (!committed) {
        store->RollbackTransaction();
        manager->ClearCache();
      }
    }
  } transaction{store, this};
  if (!store->RebuildAll()) {
    return VXCORE_ERR_IO;
  }

  // Helper to recursively sync folders
  // Returns true on success, false on failure
  std::function<bool(const std::string &, const std::string &)> sync_folder =
      [&](const std::string &folder_path, const std::string &parent_folder_id) -> bool {
    std::unique_ptr<FolderConfig> config;
    VxCoreError error = LoadFolderConfig(folder_path, config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_WARN("SyncMetadataStoreFromConfigs: Failed to load config for folder: %s",
                      folder_path.c_str());
      return false;
    }
    bool success = true;

    // Create folder record in store
    StoreFolderRecord folder_record = ToStoreFolderRecord(*config, parent_folder_id);
    if (!store->CreateFolder(folder_record)) {
      VXCORE_LOG_WARN("SyncMetadataStoreFromConfigs: Failed to create folder in store: %s",
                      config->id.c_str());
      return false;
    }

    // Create file records in store
    for (const auto &file : config->files) {
      StoreFileRecord file_record = ToStoreFileRecord(file, config->id);
      if (!store->CreateFile(file_record)) {
        VXCORE_LOG_WARN("SyncMetadataStoreFromConfigs: Failed to create file in store: %s",
                        file.id.c_str());
        return false;
      }
    }

    // Recursively sync subfolders
    for (const auto &subfolder_name : config->folders) {
      std::string subfolder_path = ConcatenatePaths(folder_path, subfolder_name);
      if (!sync_folder(subfolder_path, config->id)) {
        success = false;
        VXCORE_LOG_WARN("SyncMetadataStoreFromConfigs: Failed to sync subfolder: %s",
                        subfolder_path.c_str());
      }
    }
    if (success) CacheConfig(folder_path, std::move(config));

    return success;
  };

  // Start from root folder with empty parent_id
  bool success = sync_folder(".", "");
  if (success && !store->SetNotebookMetadata("note_links_cache_complete", "1")) success = false;
  if (last_sync && !store->SetNotebookMetadata("last_sync_utc", *last_sync)) success = false;
  if (history && !store->SetNotebookMetadata(kMetaKeyHistory, *history)) success = false;
  if (!success) {
    return VXCORE_ERR_IO;
  }
  if (!store->CommitTransaction()) {
    return VXCORE_ERR_IO;
  }
  transaction.committed = true;
  return VXCORE_OK;
}

// ---------------------------------------------------------------------------
// Folder-bundle import: authoritative id oracle + journaled attach + recovery.
// ---------------------------------------------------------------------------

namespace {

constexpr const char *kImportStagingDirName = "vx_import";
constexpr const char *kImportJournalFileName = "journal.json";
constexpr size_t kImportImageLimit = 8 * 1024 * 1024;
constexpr size_t kImportJournalLimit = 64 * 1024 * 1024;
constexpr size_t kImportIdLimit = 100000;
constexpr unsigned kImportDepthLimit = 64;

bool ImportName(const std::string &name) {
  return !name.empty() && name != "." && name != ".." && IsSingleName(name) &&
         name.find_first_of("/\\:") == std::string::npos && name.find('\0') == std::string::npos &&
         name.back() != '.' && name.back() != ' ';
}

bool ImportRelative(const std::string &value) {
  if (value == ".") return true;
  const auto path = PathFromUtf8(value);
  if (value.empty() || path.is_absolute() || path.has_root_name()) return false;
  unsigned depth = 0;
  for (const auto &part : path) {
    if (!ImportName(PathToUtf8(part)) || ++depth > kImportDepthLimit) return false;
  }
  return PathToGenericUtf8(path) == value;
}

VxCoreError ImportExists(const fs::path &path, bool &exists) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory ||
      (!ec && status.type() == fs::file_type::not_found)) {
    exists = false;
    return VXCORE_OK;
  }
  exists = fs::exists(status);
  return ec ? VXCORE_ERR_IO : VXCORE_OK;
}

// Inspect every component beneath the notebook, not just the final entry.
VxCoreError ImportSafePath(const fs::path &root, const fs::path &path, bool allow_missing = false,
                           bool allow_unavailable_identity = false) {
  const auto base = root.lexically_normal();
  const auto candidate = path.lexically_normal();
  if (!base.is_absolute() || !candidate.is_absolute()) return VXCORE_ERR_INVALID_PARAM;
  for (const auto &part : path)
    if (part == "..") return VXCORE_ERR_INVALID_PARAM;
  const auto mismatch = std::mismatch(base.begin(), base.end(), candidate.begin(), candidate.end());
  if (mismatch.first != base.end()) return VXCORE_ERR_INVALID_PARAM;
  const auto check_entry = [&](const fs::path &entry, bool &out_is_directory) -> VxCoreError {
    if (!allow_unavailable_identity) {
      FileIdentity identity;
      const auto err = GetFileIdentity(entry, identity);
      if (err != VXCORE_OK) return err;
      out_is_directory = identity.directory;
      return VXCORE_OK;
    }
    const auto probe = ProbeFileIdentity(entry, FileAccess::kDefault);
    if (probe.status == FileIdentityProbeStatus::kError) return probe.error;
    out_is_directory = probe.directory;
    return VXCORE_OK;
  };
  bool is_directory = false;
  auto error = check_entry(base, is_directory);
  if (error != VXCORE_OK || !is_directory) return VXCORE_ERR_IO;
  auto current = base;
  const auto relative = candidate.lexically_relative(base);
  for (auto it = relative.begin(); it != relative.end(); ++it) {
    if (*it == ".") continue;
    current /= *it;
    bool exists = false;
    error = ImportExists(current, exists);
    if (error != VXCORE_OK) return error;
    if (!exists) {
      if (!allow_missing) {
        VXCORE_LOG_WARN("ImportSafePath: path does not exist: %s", PathToUtf8(current).c_str());
      }
      return allow_missing ? VXCORE_OK : VXCORE_ERR_NOT_FOUND;
    }
    error = check_entry(current, is_directory);
    if (error != VXCORE_OK) return error;
    auto next = it;
    if (++next != relative.end() && !is_directory) {
      VXCORE_LOG_WARN("ImportSafePath: intermediate path is not a directory: %s",
                      PathToUtf8(current).c_str());
      return VXCORE_ERR_INVALID_STATE;
    }
  }
  return VXCORE_OK;
}

VxCoreError ImportReadBytes(const fs::path &path, std::string &bytes,
                            size_t limit = kImportImageLimit,
                            bool allow_unavailable_identity = false) {
  bytes.clear();
  if (!allow_unavailable_identity) {
    FileIdentity identity;
    if (GetFileIdentity(path, identity) != VXCORE_OK || identity.directory || identity.links != 1)
      return VXCORE_ERR_IO;
  } else {
    const auto probe = ProbeFileIdentity(path, FileAccess::kDefault);
    if (probe.status == FileIdentityProbeStatus::kError || probe.directory ||
        (probe.status == FileIdentityProbeStatus::kOk ? probe.links != 1 : probe.links > 1))
      return VXCORE_ERR_IO;
  }
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) return VXCORE_ERR_IO;
  const auto size = input.tellg();
  if (size < 0 || static_cast<uint64_t>(size) > limit) {
    VXCORE_LOG_WARN("ImportReadBytes: file exceeds limit or invalid size: path=%s size=%lld",
                    PathToUtf8(path).c_str(), static_cast<long long>(size));
    return VXCORE_ERR_INVALID_STATE;
  }
  bytes.resize(static_cast<size_t>(size));
  input.seekg(0);
  if (!bytes.empty()) input.read(&bytes[0], static_cast<std::streamsize>(bytes.size()));
  if (!input || input.peek() != std::char_traits<char>::eof() || input.bad()) return VXCORE_ERR_IO;
  return VXCORE_OK;
}

bool ImportId(const std::string &id) {
  return !id.empty() && id.size() <= 127 && id.find('\0') == std::string::npos;
}

VxCoreError ImportParseConfig(const std::string &bytes, FolderConfig &config,
                              nlohmann::json *out_json = nullptr,
                              const fs::path *source_path = nullptr) {
  const std::string path_str = source_path ? PathToUtf8(*source_path) : std::string("<unknown>");
  try {
    auto json = nlohmann::json::parse(bytes);
    if (!json.is_object() || !json.contains("id") || !json["id"].is_string() ||
        !ImportId(json["id"].get<std::string>()) || !json.contains("name") ||
        !json["name"].is_string() || !json.contains("files") || !json["files"].is_array() ||
        !json.contains("folders") || !json["folders"].is_array()) {
      VXCORE_LOG_WARN("ImportParseConfig: malformed vx.json structure: path=%s", path_str.c_str());
      return VXCORE_ERR_INVALID_STATE;
    }
    std::unordered_set<std::string> names;
    for (const auto &entry : json["folders"]) {
      if (!entry.is_string()) {
        VXCORE_LOG_WARN("ImportParseConfig: non-string folder entry in %s", path_str.c_str());
        return VXCORE_ERR_INVALID_STATE;
      }
      const auto name = entry.get<std::string>();
      if (!ImportName(name) || !names.insert(name).second) {
        VXCORE_LOG_WARN("ImportParseConfig: invalid or duplicate folder name '%s' in %s",
                        name.c_str(), path_str.c_str());
        return VXCORE_ERR_INVALID_STATE;
      }
    }
    for (const auto &entry : json["files"]) {
      if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() ||
          !ImportId(entry["id"].get<std::string>()) || !entry.contains("name") ||
          !entry["name"].is_string()) {
        VXCORE_LOG_WARN("ImportParseConfig: malformed file entry in %s", path_str.c_str());
        return VXCORE_ERR_INVALID_STATE;
      }
      const auto name = entry["name"].get<std::string>();
      if (!ImportName(name) || !names.insert(name).second) {
        VXCORE_LOG_WARN("ImportParseConfig: invalid or duplicate file name '%s' in %s",
                        name.c_str(), path_str.c_str());
        return VXCORE_ERR_INVALID_STATE;
      }
    }
    config = FolderConfig::FromJson(json);
    if (out_json) *out_json = std::move(json);
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError LoadFolderConfigStrictFromDisk(const fs::path &root, const fs::path &config_path,
                                           FolderConfig &out_config) {
  auto err = ImportSafePath(root, config_path);
  if (err != VXCORE_OK) return err;
  std::string bytes;
  err = ImportReadBytes(config_path, bytes);
  if (err != VXCORE_OK) return err;
  return ImportParseConfig(bytes, out_config, nullptr, &config_path);
}

bool AffectedConfigsHaveUniqueIds(const std::vector<const FolderConfig *> &configs) {
  std::unordered_set<std::string> seen;
  for (const auto *cfg : configs) {
    if (!cfg) continue;
    if (!ImportId(cfg->id) || !seen.insert(cfg->id).second) return false;
    for (const auto &f : cfg->files) {
      if (!ImportId(f.id) || !seen.insert(f.id).second) return false;
    }
  }
  return true;
}

bool AffectedConfigsMatchStoreOwnership(
    MetadataStore *store,
    const std::vector<std::pair<std::string, const FolderConfig *>> &configs) {
  if (!store) return true;
  for (const auto &[rel_path, cfg] : configs) {
    if (!cfg) continue;
    if (store->GetFile(cfg->id)) return false;
    if (store->GetFolder(cfg->id)) {
      const auto stored_path = store->GetFolderPath(cfg->id);
      const auto expected_path = rel_path.empty() ? "." : CleanPath(rel_path);
      if (NormalizePathForComparison(stored_path.empty() ? "." : CleanPath(stored_path)) !=
          NormalizePathForComparison(expected_path)) {
        return false;
      }
    }
    for (const auto &f : cfg->files) {
      if (store->GetFolder(f.id)) return false;
      if (const auto stored = store->GetFile(f.id)) {
        if (stored->folder_id != cfg->id ||
            NormalizePathForComparison(stored->name) != NormalizePathForComparison(f.name)) {
          return false;
        }
      }
    }
  }
  return true;
}

struct ImportFolderRecord {
  std::string path;
  std::string parent_id;
  FolderConfig config;
};

// The disk tree, never SQLite, supplies ownership and reachability evidence.
VxCoreError ImportScan(const fs::path &root, const fs::path &metadata, const std::string &relative,
                       const std::string &parent_id, std::vector<ImportFolderRecord> &folders,
                       std::vector<std::string> &ids, unsigned depth = 0,
                       size_t id_limit = kImportIdLimit, bool retain_configs = true) {
  if (depth > kImportDepthLimit || !ImportRelative(relative) || ids.size() >= id_limit) {
    VXCORE_LOG_WARN("ImportScan: invalid depth/relative/id_limit: relative=%s depth=%u ids=%zu",
                    relative.c_str(), depth, ids.size());
    return VXCORE_ERR_INVALID_STATE;
  }
  const auto config_path = metadata / "vx.json";
  auto error = ImportSafePath(root, config_path);
  if (error != VXCORE_OK) return error;
  std::string bytes;
  error = ImportReadBytes(config_path, bytes);
  if (error != VXCORE_OK) return error;
  FolderConfig config;
  error = ImportParseConfig(bytes, config, nullptr, &config_path);
  if (error != VXCORE_OK) return error;
  if (config.files.size() > id_limit - ids.size() - 1) return VXCORE_ERR_INVALID_STATE;
  ids.push_back(config.id);
  for (const auto &file : config.files) ids.push_back(file.id);
  if (!retain_configs) {
    for (const auto &child : config.folders) {
      error = ImportScan(root, metadata / PathFromUtf8(child), ConcatenatePaths(relative, child),
                         config.id, folders, ids, depth + 1, id_limit, false);
      if (error != VXCORE_OK) return error;
    }
    return VXCORE_OK;
  }
  const auto index = folders.size();
  folders.push_back({relative, parent_id, std::move(config)});
  // Reacquire by index after recursion; vector growth invalidates references.
  for (size_t child_index = 0; child_index < folders[index].config.folders.size(); ++child_index) {
    const auto &child = folders[index].config.folders[child_index];
    error = ImportScan(root, metadata / PathFromUtf8(child), ConcatenatePaths(relative, child),
                       folders[index].config.id, folders, ids, depth + 1, id_limit);
    if (error != VXCORE_OK) return error;
  }
  return VXCORE_OK;
}

bool ImportUniqueIds(const std::vector<std::string> &ids) {
  return std::unordered_set<std::string>(ids.begin(), ids.end()).size() == ids.size();
}

VxCoreError ImportValidateTree(const fs::path &path, unsigned depth = 0, uint64_t device = 0) {
  FileIdentity identity;
  auto error = GetFileIdentity(path, identity);
  if (error != VXCORE_OK) return error;
  if (device != 0 && identity.device != device) return VXCORE_ERR_INVALID_STATE;
  if (!identity.directory) return identity.links == 1 ? VXCORE_OK : VXCORE_ERR_INVALID_STATE;
  if (depth > kImportDepthLimit) return VXCORE_ERR_INVALID_STATE;
  std::error_code ec;
  for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
    error = ImportValidateTree(it->path(), depth + 1, identity.device);
    if (error != VXCORE_OK) return error;
  }
  return ec ? VXCORE_ERR_IO : VXCORE_OK;
}

nlohmann::json ImportIdentityJson(const FileIdentity &identity) {
  return {{"device", identity.device},
          {"low", identity.low},
          {"high", identity.high},
          {"links", identity.links},
          {"directory", identity.directory}};
}

bool ImportParseIdentity(const nlohmann::json &json, FileIdentity &identity) {
  if (!json.is_object()) return false;
  for (const auto *key : {"device", "low", "high", "links"}) {
    if (!json.contains(key) || !json[key].is_number_unsigned()) return false;
  }
  if (!json.contains("directory") || json["directory"] != true) return false;
  identity.device = json["device"].get<uint64_t>();
  identity.low = json["low"].get<uint64_t>();
  identity.high = json["high"].get<uint64_t>();
  identity.links = json["links"].get<uint64_t>();
  identity.directory = true;
  return identity.links != 0 && identity.SameObject(identity);
}

VxCoreError ImportWriteAtomic(const fs::path &path, const std::string &bytes,
                              bool no_replace = false) {
  AtomicFileWriter writer(path);
  auto error = writer.Open();
  if (error == VXCORE_OK) error = writer.Write(bytes.data(), bytes.size());
  if (error == VXCORE_OK) error = no_replace ? writer.CommitNoReplace() : writer.Commit();
  if (error == VXCORE_OK && !no_replace) error = FlushDirectory(path.parent_path());
  return error;
}

VxCoreError ImportMove(const fs::path &from, const fs::path &to) {
  VxCoreError error = VXCORE_ERR_IO;
  for (int attempt = 0; attempt < 5; ++attempt) {
    error = RenameNoReplace(from, to);
    if (error == VXCORE_OK) break;
#ifdef _WIN32
    const auto native_error = GetLastError();
    if ((native_error != ERROR_SHARING_VIOLATION && native_error != ERROR_LOCK_VIOLATION) ||
        attempt == 4)
      return error;
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
#else
    return error;
#endif
  }
  if (error == VXCORE_OK) error = FlushDirectory(to.parent_path());
  if (error == VXCORE_OK) error = FlushDirectory(from.parent_path());
  return error;
}

VxCoreError ImportRemoveOwned(const fs::path &path, const FileIdentity &owned) {
  bool exists = false;
  auto error = ImportExists(path, exists);
  if (error != VXCORE_OK || !exists) return error;
  FileIdentity actual;
  if (GetFileIdentity(path, actual) != VXCORE_OK || !owned.SameObject(actual))
    return VXCORE_ERR_INVALID_STATE;
  error = ImportValidateTree(path);
  if (error != VXCORE_OK) return error;
  std::error_code ec;
  fs::remove_all(path, ec);
  if (ec) return VXCORE_ERR_IO;
  return FlushDirectory(path.parent_path());
}

VxCoreError ImportLoadAncestors(const fs::path &root, const fs::path &metadata,
                                const std::string &path, std::vector<ImportFolderRecord> &ancestors,
                                std::string &bytes, nlohmann::json &json) {
  if (!ImportRelative(path)) return VXCORE_ERR_INVALID_PARAM;
  auto relative = std::string(".");
  auto directory = metadata;
  std::string parent_id;
  auto load = [&]() {
    auto error = ImportSafePath(root, directory / "vx.json");
    if (error == VXCORE_OK) error = ImportSafePath(root, root / PathFromUtf8(relative));
    if (error != VXCORE_OK) return error;
    FileIdentity identity;
    if (GetFileIdentity(root / PathFromUtf8(relative), identity) != VXCORE_OK ||
        !identity.directory)
      return VXCORE_ERR_INVALID_STATE;
    error = ImportReadBytes(directory / "vx.json", bytes);
    if (error != VXCORE_OK) return error;
    FolderConfig config;
    error = ImportParseConfig(bytes, config, &json);
    if (error != VXCORE_OK) return error;
    ancestors.push_back({relative, parent_id, std::move(config)});
    return VXCORE_OK;
  };
  auto error = load();
  if (error != VXCORE_OK || path == ".") return error;
  for (const auto &component : PathFromUtf8(path)) {
    const auto name = PathToUtf8(component);
    const auto &parent = ancestors.back().config;
    if (std::find(parent.folders.begin(), parent.folders.end(), name) == parent.folders.end())
      return VXCORE_ERR_NOT_FOUND;
    parent_id = parent.id;
    relative = ConcatenatePaths(relative, name);
    directory /= component;
    error = load();
    if (error != VXCORE_OK) return error;
  }
  return VXCORE_OK;
}

VxCoreError ImportStoreFolders(MetadataStore *store, const std::vector<ImportFolderRecord> &folders,
                               bool insert_only,
                               const std::vector<ImportFolderRecord> *ancestors = nullptr) {
  if (!store) return VXCORE_ERR_INVALID_STATE;
  if (!store->BeginTransaction()) return VXCORE_ERR_DATABASE;
  VxCoreError error = VXCORE_OK;
  if (ancestors) {
    for (const auto &entry : *ancestors) {
      if (!insert_only && !folders.empty() && entry.config.id == folders.front().config.id)
        continue;
      // Never REPLACE an ancestor: cascading deletes would discard its entire subtree.
      if (store->GetFolder(entry.config.id)) continue;
      auto ancestor = ToStoreFolderRecord(entry.config, entry.parent_id);
      ancestor.modified_utc = -1;
      if (store->InsertFolder(ancestor) != VXCORE_OK) {
        return store->RollbackTransaction() ? VXCORE_ERR_DATABASE : VXCORE_ERR_INVALID_STATE;
      }
    }
  }
  for (const auto &entry : folders) {
    const auto &config = entry.config;
    const auto record = ToStoreFolderRecord(config, entry.parent_id);
    if (!insert_only && store->GetFolder(record.id)) {
      if (!store->UpdateFolder(record.id, record.name, record.modified_utc, record.metadata,
                               true) ||
          !SyncFilesToStore(store, config.id, config.files)) {
        error = VXCORE_ERR_DATABASE;
        break;
      }
      continue;
    }
    error = store->InsertFolder(record);
    if (error != VXCORE_OK) break;
    for (const auto &file : config.files) {
      const auto file_record = ToStoreFileRecord(file, config.id);
      error = insert_only ? store->InsertFile(file_record)
                          : (store->CreateFile(file_record) ? VXCORE_OK : VXCORE_ERR_DATABASE);
      if (error != VXCORE_OK) break;
      if (!store->SetFileTags(file.id, file.tags) ||
          !store->SetFileAttachments(file.id, file.attachments)) {
        error = VXCORE_ERR_DATABASE;
        break;
      }
    }
    if (error != VXCORE_OK) break;
  }
  if (error == VXCORE_OK && store->CommitTransaction()) return VXCORE_OK;
  if (!store->RollbackTransaction()) return VXCORE_ERR_INVALID_STATE;
  return error == VXCORE_OK ? VXCORE_ERR_DATABASE : error;
}

VxCoreError ImportRepairStore(MetadataStore *store,
                              const std::vector<ImportFolderRecord> &folders) {
  if (!store) return VXCORE_ERR_INVALID_STATE;
  const auto last_sync = store->GetNotebookMetadata("last_sync_utc");
  if (!store->BeginTransaction()) return VXCORE_ERR_DATABASE;
  bool ok = store->RebuildAll();
  for (const auto &entry : folders) {
    if (!ok) break;
    ok = store->CreateFolder(ToStoreFolderRecord(entry.config, entry.parent_id));
    for (const auto &file : entry.config.files) {
      if (!ok) break;
      ok = store->CreateFile(ToStoreFileRecord(file, entry.config.id)) &&
           store->SetFileAttachments(file.id, file.attachments);
    }
  }
  if (ok && last_sync) ok = store->SetNotebookMetadata("last_sync_utc", *last_sync);
  if (ok && store->CommitTransaction()) return VXCORE_OK;
  return store->RollbackTransaction() ? VXCORE_ERR_DATABASE : VXCORE_ERR_INVALID_STATE;
}

// Keep the journal until every owned payload and store operation has settled.
VxCoreError ImportCleanup(const fs::path &directory, const FileIdentity &identity,
                          const std::string &journal_bytes) {
  FileIdentity actual;
  if (GetFileIdentity(directory, actual) != VXCORE_OK || !identity.SameObject(actual))
    return VXCORE_ERR_INVALID_STATE;
  std::error_code ec;
  for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().filename() != kImportJournalFileName) return VXCORE_ERR_INVALID_STATE;
  }
  if (ec) return VXCORE_ERR_IO;
  std::string current;
  auto error = ImportReadBytes(directory / kImportJournalFileName, current, kImportJournalLimit);
  if (error != VXCORE_OK || current != journal_bytes) return VXCORE_ERR_INVALID_STATE;
  if (!fs::remove(directory / kImportJournalFileName, ec) || ec) return VXCORE_ERR_IO;
  if (!fs::remove(directory, ec) || ec) {
    // A concurrent entry/sharing failure must not turn a failed cleanup into a
    // journal-less private tree. Never replace a concurrently installed journal.
    const auto restored =
        ImportWriteAtomic(directory / kImportJournalFileName, journal_bytes, true);
    return restored == VXCORE_OK ? VXCORE_ERR_IO : restored;
  }
  return FlushDirectory(directory.parent_path());
}

}  // namespace

VxCoreError BundledFolderManager::PrepareFolderEdit(const std::string &folder_path,
                                                    FolderEdit &edit) {
  edit.path = PathFromUtf8(GetConfigPath(folder_path));
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  auto error = ImportSafePath(root, edit.path);
  if (error != VXCORE_OK) return error;
  // Desktop registrations may have an aliased ancestor above the notebook.
  // Resolve only that prefix, keeping the private writer's no-follow checks
  // on the notebook itself and every component beneath it.
  std::error_code ec;
  const auto physical_parent = fs::canonical(root.parent_path(), ec);
  if (ec) return VXCORE_ERR_IO;
  edit.path = physical_parent / edit.path.lexically_relative(root.parent_path());
  error = ImportReadBytes(edit.path, edit.before, static_cast<size_t>(-1));
  FolderConfig disk;
  if (error == VXCORE_OK) error = ImportParseConfig(edit.before, disk, &edit.json, &edit.path);
  if (error != VXCORE_OK) {
    InvalidateCache(folder_path);
    return error;
  }
  if (!AffectedConfigsHaveUniqueIds({&disk})) return VXCORE_ERR_INVALID_STATE;
  error = GetFolderConfig(folder_path, &edit.cached);
  if (error != VXCORE_OK) return error;

  // The containing folder's timestamp need not change when a hook or sync
  // rewrites a sibling. Compare all modeled fields without reserializing them.
  const auto fields = [](const auto &node) {
    return std::tie(node.id, node.name, node.created_utc, node.modified_utc, node.metadata);
  };
  const auto same_file = [&](const FileRecord &a, const FileRecord &b) {
    return fields(a) == fields(b) && a.tags == b.tags && a.attachments == b.attachments;
  };
  const auto &cached = *edit.cached;
  if (fields(cached) != fields(disk) || cached.folders != disk.folders ||
      !std::equal(cached.files.begin(), cached.files.end(), disk.files.begin(), disk.files.end(),
                  same_file)) {
    InvalidateCache(folder_path);
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::FolderEdit::Check() const {
  std::string current;
  const auto error = ImportReadBytes(path, current, static_cast<size_t>(-1));
  if (error != VXCORE_OK) return error;
  return current == before ? VXCORE_OK : VXCORE_ERR_FILE_CHANGED_OUTSIDE;
}

VxCoreError BundledFolderManager::FolderEdit::Publish() const {
  const auto bytes = json.dump(2);
  AtomicFileWriter writer(path, FileAccess::kPrivate);
  auto error = writer.Open();
  if (error == VXCORE_OK) error = writer.Write(bytes.data(), bytes.size());
  if (error == VXCORE_OK) error = writer.Commit([this] { return Check(); });
  return error;
}

VxCoreError BundledFolderManager::ChangeFile(const std::string &folder, const std::string &old_name,
                                             const std::string &name, std::string *out_id) {
  auto error = CheckFileChange(folder, old_name, name);
  if (error != VXCORE_OK) return error;

  // Edit the authoritative JSON, including unknown fields, rather than
  // serializing a potentially stale cached folder over another writer's data.
  FolderConfigChange change;
  change.path = PathFromUtf8(GetConfigPath(folder));
  const bool allow_unavailable_identity = !notebook_->IsHeadless();
  error = ImportSafePath(PathFromUtf8(notebook_->GetRootFolder()), change.path, false,
                         allow_unavailable_identity);
  if (error != VXCORE_OK) return error;
  error = ImportReadBytes(change.path, change.before, static_cast<size_t>(-1),
                          allow_unavailable_identity);
  if (error != VXCORE_OK) return error;
  FolderConfig disk;
  nlohmann::json json;
  error = ImportParseConfig(change.before, disk, &json, &change.path);
  if (error != VXCORE_OK) return error;
  if (!AffectedConfigsHaveUniqueIds({&disk})) return VXCORE_ERR_INVALID_STATE;
  const auto key = NormalizePathForComparison(name);
  for (const auto &child : disk.folders) {
    if (NormalizePathForComparison(child) == key) return VXCORE_ERR_ALREADY_EXISTS;
  }
  for (const auto &child : disk.files) {
    if (child.name != old_name && NormalizePathForComparison(child.name) == key)
      return VXCORE_ERR_ALREADY_EXISTS;
  }

  FolderConfig *cached = nullptr;
  error = GetFolderConfig(folder, &cached);
  if (error != VXCORE_OK) return error;
  if (cached->id != disk.id) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  const bool create = old_name.empty();
  FileRecord *file = nullptr;
  if (create) {
    file = &disk.files.emplace_back(name);
    json[kJsonKeyFiles].push_back(file->ToJson());
  } else {
    file = FindFileRecord(disk, old_name);
    if (!file) {
      InvalidateCache(folder);
      return VXCORE_ERR_NOT_FOUND;
    }
    const auto *previous = FindFileRecord(*cached, old_name);
    if (!previous || previous->id != file->id) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    const auto protection = file->CheckProtectionMetadata();
    if (protection != VXCORE_OK && protection != VXCORE_ERR_ENCRYPTION_LOCKED) return protection;
    file->name = name;
    if (protection == VXCORE_ERR_ENCRYPTION_LOCKED && file->CheckProtectionMetadata() != protection)
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    std::error_code ec;
    const auto source = PathFromUtf8(GetContentPath(folder)) / PathFromUtf8(old_name);
    const auto status = fs::symlink_status(source, ec);
    if (ec == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found)
      return VXCORE_ERR_NODE_NOT_EXISTS;
    if (ec || !fs::is_regular_file(status)) return VXCORE_ERR_IO;
    file->modified_utc = GetCurrentTimestampMillis();
    auto &entry = json[kJsonKeyFiles][static_cast<size_t>(file - disk.files.data())];
    entry[kJsonKeyName] = name;
    entry[kJsonKeyModifiedUtc] = file->modified_utc;
  }
  disk.modified_utc = file->modified_utc;
  json[kJsonKeyModifiedUtc] = disk.modified_utc;
  change.after = json.dump(2);
  auto record = ToStoreFileRecord(*file, disk.id);
  error = CommitFileChange(folder, old_name, record, &change);
  if (error != VXCORE_OK) {
    InvalidateCache(folder);
    return error;
  }
  if (notebook_->IsHeadless()) {
    // The disk snapshot also contains entries outside this registration.
    InvalidateCache(folder);
  } else {
    *cached = std::move(disk);
  }
  if (out_id) *out_id = std::move(record.id);
  try {
    const auto target = ConcatenatePaths(folder, name);
    EmitEvent(events::kFolderConfigChanged,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder}});
    if (create) {
      EmitEvent(events::kFileCreated, {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", target}});
    } else {
      EmitEvent(events::kFileMoved, {{kJsonKeyNotebookId, notebook_->GetId()},
                                     {"oldPath", ConcatenatePaths(folder, old_name)},
                                     {"newPath", target}});
    }
  } catch (const std::exception &) {
    // A failing event listener cannot turn a durable mutation into a clean rejection.
    return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::SaveFolderConfigAtomic(const std::string &folder_path,
                                                         const FolderConfig &config,
                                                         bool emit_event) {
  const fs::path path = PathFromUtf8(GetConfigPath(folder_path));
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec) {
    return VXCORE_ERR_IO;
  }
  const auto error = WriteFileAtomic(path, config.ToJson().dump(2));
  if (error == VXCORE_OK && emit_event) {
    EmitEvent(events::kFolderConfigChanged,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder_path}});
  }
  return error;
}

VxCoreError BundledFolderManager::CollectAllNodeIds(std::vector<std::string> &out_ids) {
  out_ids.clear();
  std::vector<ImportFolderRecord> folders;
  const auto error = ImportScan(PathFromUtf8(notebook_->GetRootFolder()),
                                PathFromUtf8(GetConfigPath(".")).parent_path(), ".", "", folders,
                                out_ids, 0, static_cast<size_t>(-1), false);
  if (error != VXCORE_OK) return error;
  return ImportUniqueIds(out_ids) ? VXCORE_OK : VXCORE_ERR_INVALID_STATE;
}

VxCoreError BundledFolderManager::CollectNodeInventory(std::vector<NoteLinkNode> &out_nodes) {
  return CollectNodeInventoryAtRoot(notebook_->GetId(), notebook_->GetRootFolder(),
                                    PathToUtf8(PathFromUtf8(GetConfigPath(".")).parent_path()),
                                    out_nodes);
}

VxCoreError BundledFolderManager::CollectNodeInventoryAtRoot(const std::string &notebook_id,
                                                             const std::string &root,
                                                             const std::string &metadata_root,
                                                             std::vector<NoteLinkNode> &out_nodes) {
  out_nodes.clear();
  std::vector<ImportFolderRecord> folders;
  std::vector<std::string> ids;
  const auto error = ImportScan(PathFromUtf8(root), PathFromUtf8(metadata_root), ".", "", folders,
                                ids, 0, static_cast<size_t>(-1));
  if (error != VXCORE_OK) return error;
  out_nodes.reserve(ids.size());
  for (auto &folder : folders) {
    out_nodes.push_back(
        {notebook_id, folder.config.id, folder.path, true, std::move(folder.config.metadata)});
    for (auto &file : folder.config.files) {
      out_nodes.push_back({notebook_id, file.id,
                           CleanPath(ConcatenatePaths(folder.path, file.name)), false,
                           std::move(file.metadata)});
    }
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::FilterIndexedRelativeLinks(std::vector<std::string> &paths,
                                                             const std::string &source_directory) {
  if (paths.empty()) return VXCORE_OK;
  const fs::path root_fs = PathFromUtf8(notebook_->GetRootFolder()).lexically_normal();
  const fs::path src_dir_fs = PathFromUtf8(source_directory).lexically_normal();
  const fs::path metadata_root = PathFromUtf8(GetConfigPath(".")).parent_path();

  // Non-recursive, disk-authoritative per-folder cache for the duration of this call.
  std::unordered_map<std::string, FolderConfig> folder_cache;
  std::unordered_set<std::string> broken_folders;
  auto load_folder_direct = [&](const std::string &rel_folder,
                                const FolderConfig **out_cfg) -> VxCoreError {
    *out_cfg = nullptr;
    auto it = folder_cache.find(rel_folder);
    if (it != folder_cache.end()) {
      *out_cfg = &it->second;
      return VXCORE_OK;
    }
    if (broken_folders.count(rel_folder)) {
      return VXCORE_ERR_INVALID_STATE;
    }
    const fs::path config_path =
        (rel_folder == "." ? metadata_root : (metadata_root / PathFromUtf8(rel_folder))) /
        "vx.json";
    auto err = ImportSafePath(root_fs, config_path);
    if (err != VXCORE_OK) {
      broken_folders.insert(rel_folder);
      return err;
    }
    std::string bytes;
    err = ImportReadBytes(config_path, bytes);
    if (err != VXCORE_OK) {
      broken_folders.insert(rel_folder);
      return err;
    }
    FolderConfig cfg;
    err = ImportParseConfig(bytes, cfg, nullptr, &config_path);
    if (err != VXCORE_OK) {
      broken_folders.insert(rel_folder);
      return err;
    }
    auto [inserted, _] = folder_cache.emplace(rel_folder, std::move(cfg));
    *out_cfg = &inserted->second;
    return VXCORE_OK;
  };

  const FolderConfig *root_cfg = nullptr;
  const auto root_err = load_folder_direct(".", &root_cfg);
  if (root_err != VXCORE_OK || !root_cfg) {
    return root_err != VXCORE_OK ? root_err : VXCORE_ERR_INVALID_STATE;
  }

  auto is_indexed_or_uncertain = [&](const std::string &rel_link) -> bool {
    const fs::path target_fs = (src_dir_fs / PathFromUtf8(rel_link)).lexically_normal();
    const fs::path rel_fs = target_fs.lexically_relative(root_fs);
    if (rel_fs.empty()) {
      return false;
    }
    std::vector<std::string> segments;
    for (const auto &part : rel_fs) {
      const std::string seg = PathToUtf8(part);
      if (seg.empty() || seg == ".") continue;
      if (seg == "..") {
        // Escapes notebook root: not an indexed notebook node.
        return false;
      }
      segments.push_back(seg);
    }
    if (segments.empty()) {
      // Notebook root itself is indexed.
      return true;
    }

    const FolderConfig *current_cfg = root_cfg;
    std::string current_rel = ".";
    for (size_t i = 0; i + 1 < segments.size(); ++i) {
      const std::string norm_dir = NormalizePathForComparison(segments[i]);
      auto dir_it = std::find_if(
          current_cfg->folders.begin(), current_cfg->folders.end(),
          [&](const std::string &f) { return NormalizePathForComparison(f) == norm_dir; });
      if (dir_it == current_cfg->folders.end()) {
        // Ancestor is not listed as an indexed folder -> genuinely unindexed path.
        return false;
      }
      current_rel = ConcatenatePaths(current_rel, *dir_it);
      const FolderConfig *next_cfg = nullptr;
      const auto err = load_folder_direct(current_rel, &next_cfg);
      if (err != VXCORE_OK || !next_cfg) {
        // Ancestor is indexed in its parent vx.json, but its own vx.json is missing/unreadable.
        // Fail closed: treat targets under broken indexed folders as protected, never as assets.
        VXCORE_LOG_WARN(
            "FilterIndexedRelativeLinks: preserving link '%s' under unreadable indexed folder '%s'",
            rel_link.c_str(), current_rel.c_str());
        return true;
      }
      current_cfg = next_cfg;
    }

    const std::string norm_leaf = NormalizePathForComparison(segments.back());
    if (std::any_of(current_cfg->files.begin(), current_cfg->files.end(), [&](const FileRecord &f) {
          return NormalizePathForComparison(f.name) == norm_leaf;
        })) {
      return true;
    }
    if (std::any_of(
            current_cfg->folders.begin(), current_cfg->folders.end(),
            [&](const std::string &f) { return NormalizePathForComparison(f) == norm_leaf; })) {
      return true;
    }
    return false;
  };

  paths.erase(std::remove_if(paths.begin(), paths.end(), is_indexed_or_uncertain), paths.end());
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::CompleteNoteLinkSave(const std::string &path) {
  VxCoreError result = VXCORE_OK;
  try {
    const auto parent = SplitPath(path).first;
    InvalidateCache(parent);
    std::unique_ptr<FolderConfig> config;
    result = LoadFolderConfig(parent, config);
    auto *store = notebook_->GetMetadataStore();
    if (result == VXCORE_OK && store) {
      const auto *file = FindFileRecord(*config, PathFilename(path));
      const auto stored_folder = store->GetFolder(config->id);
      if (!file)
        result = VXCORE_ERR_NOT_FOUND;
      else if (!stored_folder) {
        // Non-recursive ancestor folder population: ensure only the chain from
        // root to `parent` exists in SQLite without walking unrelated folders.
        std::vector<std::string> chain;
        chain.push_back(".");
        if (!parent.empty() && parent != ".") {
          std::string acc;
          for (const auto &part : PathFromUtf8(parent)) {
            const auto name = PathToUtf8(part);
            if (name.empty() || name == ".") continue;
            acc = acc.empty() ? name : acc + "/" + name;
            chain.push_back(acc);
          }
        }
        if (!store->BeginTransaction()) {
          result = VXCORE_ERR_DATABASE;
        } else {
          struct CacheTransaction {
            MetadataStore *store;
            bool committed = false;
            ~CacheTransaction() {
              if (!committed) {
                try {
                  store->RollbackTransaction();
                } catch (...) {
                }
              }
            }
          } transaction{store};
          bool ok = true;
          std::string parent_id;
          for (const auto &dir : chain) {
            std::unique_ptr<FolderConfig> dir_cfg;
            if (LoadFolderConfig(dir, dir_cfg) != VXCORE_OK || !dir_cfg) {
              ok = false;
              break;
            }
            if (!store->GetFolder(dir_cfg->id)) {
              auto ancestor = ToStoreFolderRecord(*dir_cfg, parent_id);
              // Only the linked file is published below, not its siblings.
              ancestor.modified_utc = -1;
              if (!store->CreateFolder(ancestor)) {
                ok = false;
                break;
              }
            }
            parent_id = dir_cfg->id;
          }
          if (ok) ok = store->CreateFile(ToStoreFileRecord(*file, config->id));
          transaction.committed = ok && store->CommitTransaction();
          if (!transaction.committed) result = VXCORE_ERR_DATABASE;
        }
      } else if (!store->BeginTransaction())
        result = VXCORE_ERR_DATABASE;
      else {
        struct CacheTransaction {
          MetadataStore *store;
          bool committed = false;
          ~CacheTransaction() {
            if (!committed) {
              try {
                store->RollbackTransaction();
              } catch (...) {
              }
            }
          }
        } transaction{store};
        const bool updated = store->CreateFile(ToStoreFileRecord(*file, config->id));
        transaction.committed = updated && store->CommitTransaction();
        if (!transaction.committed) result = VXCORE_ERR_DATABASE;
      }
      // A partial path lookup must not suppress lazy sibling publication on the
      // next metadata edit. Only reuse a complete folder's cached configuration.
      if (result == VXCORE_OK && stored_folder && stored_folder->modified_utc >= 0)
        CacheConfig(parent, std::move(config));
    } else if (!store)
      result = VXCORE_ERR_DATABASE;
    if (result != VXCORE_OK) {
      InvalidateCache(parent);
      if (store) store->SetNotebookMetadata("note_links_cache_complete", "0");
    }
    EmitEvent(events::kFolderConfigChanged,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", parent}});
    EmitEvent(events::kFileMetadataUpdated,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", path}});
  } catch (...) {
    // The authorized body/config publication is already durable. Cache failure
    // is not permission to roll back it or leave the editor falsely dirty.
    try {
      ClearCache();
      if (auto *store = notebook_->GetMetadataStore()) {
        store->SetNotebookMetadata("note_links_cache_complete", "0");
      }
    } catch (...) {
    }
    result = VXCORE_ERR_DATABASE;
  }
  return result;
}

VxCoreError BundledFolderManager::DetectNodeTypeDirect(const std::string &path,
                                                       NodeType &out_type) const {
  const auto clean = GetCleanRelativePath(path);
  if (!notebook_->IsHeadlessPathVisible(clean)) return VXCORE_ERR_NOT_FOUND;
  if (clean.empty() || clean == ".") {
    out_type = NodeType::Folder;
    return VXCORE_OK;
  }
  const auto [parent_path, name] = SplitPath(clean);
  const auto parent_cfg_path = PathFromUtf8(GetConfigPath(parent_path));
  if (fs::exists(parent_cfg_path)) {
    std::ifstream input(parent_cfg_path, std::ios::binary);
    if (input.is_open()) {
      try {
        nlohmann::json json;
        input >> json;
        if (json.is_object()) {
          const auto cfg = FolderConfig::FromJson(json);
          for (const auto &f : cfg.files) {
            if (f.name == name) {
              out_type = NodeType::File;
              return VXCORE_OK;
            }
          }
          if (std::find(cfg.folders.begin(), cfg.folders.end(), name) != cfg.folders.end()) {
            out_type = NodeType::Folder;
            return VXCORE_OK;
          }
        }
      } catch (const std::exception &) {
        // Fall through to folder config check / NOT_FOUND.
      }
    }
  }
  if (fs::exists(PathFromUtf8(GetConfigPath(clean)))) {
    out_type = NodeType::Folder;
    return VXCORE_OK;
  }
  return VXCORE_ERR_NOT_FOUND;
}

VxCoreError BundledFolderManager::ReadFileRecordDirect(const std::string &file_path,
                                                       FileRecord &out_record,
                                                       std::string *out_parent_id) const {
  out_record = {};
  if (out_parent_id) out_parent_id->clear();
  const auto clean = GetCleanRelativePath(file_path);
  if (clean.empty() || clean == ".") return VXCORE_ERR_INVALID_PARAM;
  if (!notebook_->IsHeadlessPathVisible(clean)) return VXCORE_ERR_NOT_FOUND;
  const auto [folder_path, file_name] = SplitPath(clean);
  const auto config_path = PathFromUtf8(GetConfigPath(folder_path));
  std::error_code ec;
  if (!fs::exists(config_path, ec)) return ec ? VXCORE_ERR_IO : VXCORE_ERR_NOT_FOUND;
  std::ifstream input(config_path, std::ios::binary);
  if (!input.is_open()) return VXCORE_ERR_IO;
  try {
    nlohmann::json json;
    input >> json;
    if (!json.is_object() || !json.contains(kJsonKeyFiles) || !json[kJsonKeyFiles].is_array()) {
      return VXCORE_ERR_INVALID_STATE;
    }
    const auto config = FolderConfig::FromJson(json);
    for (const auto &file : config.files) {
      if (file.name == file_name) {
        out_record = file;
        if (out_parent_id) *out_parent_id = config.id;
        return VXCORE_OK;
      }
    }
    return VXCORE_ERR_NOT_FOUND;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::SyncFileLinksAtomic(const std::string &file_path,
                                                      const std::string &expected_source_id,
                                                      const std::vector<NoteLinkBinding> &bindings,
                                                      bool &out_changed) {
  out_changed = false;
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean = GetCleanRelativePath(file_path);
  if (clean.empty() || clean == "." || expected_source_id.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto [folder_path, file_name] = SplitPath(clean);
  const auto config_path = PathFromUtf8(GetConfigPath(folder_path));
  if (!fs::exists(config_path)) return VXCORE_ERR_NOT_FOUND;
  std::ifstream input(config_path, std::ios::binary | std::ios::ate);
  if (!input.is_open()) return VXCORE_ERR_IO;
  const auto size = input.tellg();
  if (size < 0) return VXCORE_ERR_IO;
  std::string raw(static_cast<size_t>(size), '\0');
  input.seekg(0);
  if (!raw.empty() && !input.read(raw.data(), static_cast<std::streamsize>(raw.size()))) {
    return VXCORE_ERR_IO;
  }
  input.close();

  auto json = nlohmann::json::parse(raw, nullptr, false);
  if (!json.is_object() || !json.contains(kJsonKeyFiles) || !json[kJsonKeyFiles].is_array()) {
    VXCORE_LOG_WARN("SyncFileLinksAtomic: malformed vx.json: path=%s",
                    PathToUtf8(config_path).c_str());
    return VXCORE_ERR_INVALID_STATE;
  }
  nlohmann::json *record = nullptr;
  for (auto &entry : json[kJsonKeyFiles]) {
    if (!entry.is_object()) continue;
    if (entry.value(kJsonKeyName, std::string()) == file_name) {
      if (entry.value(kJsonKeyId, std::string()) != expected_source_id) {
        return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
      }
      record = &entry;
      break;
    }
  }
  if (!record) return VXCORE_ERR_NOT_FOUND;
  if (FileRecord::FromJson(*record).CheckProtectionMetadata() != VXCORE_OK) {
    return VXCORE_ERR_UNSUPPORTED;
  }

  const auto old_metadata = record->value(kJsonKeyMetadata, nlohmann::json::object());
  auto new_metadata = old_metadata;
  if (!new_metadata.is_object()) new_metadata = nlohmann::json::object();
  const auto merge_err = NoteLinks::MergeBindings(new_metadata, bindings);
  if (merge_err != VXCORE_OK) return merge_err;

  if (new_metadata == old_metadata) {
    // Zero disk write to vx.json when metadata.links is unchanged. Still verify
    // that the SQLite cache for this source matches; repair only on mismatch.
    if (auto *store = notebook_->GetMetadataStore(); store && store->IsOpen()) {
      std::vector<StoreNoteLink> cached;
      bool match = store->ReadNoteLinksBySource(expected_source_id, cached) &&
                   cached.size() == bindings.size();
      if (match) {
        std::vector<StoreNoteLink> expected_rows;
        expected_rows.reserve(bindings.size());
        for (const auto &b : bindings)
          expected_rows.push_back({expected_source_id, b.url, b.target_id});
        std::sort(expected_rows.begin(), expected_rows.end(),
                  [](const StoreNoteLink &a, const StoreNoteLink &b) { return a.url < b.url; });
        for (size_t i = 0; i < cached.size(); ++i) {
          if (cached[i].url != expected_rows[i].url ||
              cached[i].target_id != expected_rows[i].target_id) {
            match = false;
            break;
          }
        }
      }
      if (!match) {
        CompleteNoteLinkSave(clean);
      }
    }
    return VXCORE_OK;
  }

  (*record)[kJsonKeyMetadata] = std::move(new_metadata);
  const auto now = GetCurrentTimestampMillis();
  (*record)[kJsonKeyModifiedUtc] = now;
  json[kJsonKeyModifiedUtc] = now;
  const auto write_err = WriteFileAtomic(config_path, json.dump(2), FileAccess::kPrivate);
  if (write_err != VXCORE_OK) return write_err;
  out_changed = true;
  CompleteNoteLinkSave(clean);
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::AttachImportedFolder(const std::string &dest_folder_path,
                                                       const std::string &name,
                                                       const std::string &staging_dir,
                                                       std::string &out_folder_id) {
  out_folder_id.clear();
  if (notebook_->CheckWritable() != VXCORE_OK) return notebook_->CheckWritable();
  const auto dest = dest_folder_path.empty() ? std::string(".") : dest_folder_path;
  if (!ImportName(name) || !ImportRelative(dest)) return VXCORE_ERR_INVALID_PARAM;
  const auto root = PathFromUtf8(notebook_->GetRootFolder()).lexically_normal();
  const auto staging_root = PathFromUtf8(notebook_->GetMetadataFolder()) / kImportStagingDirName;
  const auto staging = PathFromUtf8(staging_dir).lexically_normal();
  if (staging.parent_path() != staging_root.lexically_normal() ||
      !ImportName(PathToUtf8(staging.filename())))
    return VXCORE_ERR_INVALID_PARAM;
  auto error = ImportSafePath(root, staging);
  if (error != VXCORE_OK) return error;
  FileIdentity stage_identity, content_identity, metadata_identity, parent_identity;
  if (GetFileIdentity(staging, stage_identity) != VXCORE_OK || !stage_identity.directory)
    return VXCORE_ERR_INVALID_STATE;
  for (const auto *part : {"content", "metadata"}) {
    error = ImportSafePath(root, staging / part);
    if (error != VXCORE_OK) return error;
  }
  if (GetFileIdentity(staging / "content", content_identity) != VXCORE_OK ||
      GetFileIdentity(staging / "metadata", metadata_identity) != VXCORE_OK ||
      !content_identity.directory || !metadata_identity.directory)
    return VXCORE_ERR_INVALID_STATE;
  std::error_code ec;
  for (fs::directory_iterator it(staging, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().filename() != "content" && it->path().filename() != "metadata")
      return VXCORE_ERR_ALREADY_EXISTS;
  }
  if (ec) return VXCORE_ERR_IO;
  for (const auto *part : {"content", "metadata"}) {
    error = ImportValidateTree(staging / part, 0, stage_identity.device);
    if (error != VXCORE_OK) return error;
  }
  std::vector<std::string> existing_ids;
  error = CollectAllNodeIds(existing_ids);
  if (error != VXCORE_OK) return error;
  std::string before;
  nlohmann::json after_json;
  std::vector<ImportFolderRecord> ancestors;
  error = ImportLoadAncestors(root, PathFromUtf8(GetConfigPath(".")).parent_path(), dest, ancestors,
                              before, after_json);
  if (error != VXCORE_OK) return error;
  auto &before_config = ancestors.back().config;
  if (std::find(before_config.folders.begin(), before_config.folders.end(), name) !=
          before_config.folders.end() ||
      FindFileRecord(before_config, name))
    return VXCORE_ERR_ALREADY_EXISTS;
  const auto child = ConcatenatePaths(dest, name);
  const auto content_target = PathFromUtf8(GetContentPath(child));
  const auto metadata_target = PathFromUtf8(GetConfigPath(child)).parent_path();
  for (const auto &path : {content_target, metadata_target}) {
    error = ImportSafePath(root, path.parent_path());
    if (error != VXCORE_OK) return error;
    if (GetFileIdentity(path.parent_path(), parent_identity) != VXCORE_OK ||
        !parent_identity.directory || parent_identity.device != stage_identity.device ||
        content_identity.device != stage_identity.device ||
        metadata_identity.device != stage_identity.device)
      return VXCORE_ERR_INVALID_STATE;
    bool exists = false;
    error = ImportExists(path, exists);
    if (error != VXCORE_OK) return error;
    if (exists) return VXCORE_ERR_ALREADY_EXISTS;
  }
  std::vector<ImportFolderRecord> imported;
  std::vector<std::string> ids;
  error = ImportScan(root, staging / "metadata", child, before_config.id, imported, ids);
  if (error != VXCORE_OK) return error;
  if (!ImportUniqueIds(ids) || imported.front().config.name != name)
    return VXCORE_ERR_INVALID_STATE;
  const std::unordered_set<std::string> existing(existing_ids.begin(), existing_ids.end());
  for (const auto &id : ids)
    if (existing.count(id)) return VXCORE_ERR_ALREADY_EXISTS;
  // Every indexed content node must be ordinary and present. Opaque, unindexed
  // files remain untouched; the caller owns the stricter bundle policy.
  for (const auto &entry : imported) {
    const auto relative = PathFromUtf8(entry.path).lexically_relative(PathFromUtf8(child));
    const auto directory = staging / "content" / relative;
    FileIdentity identity;
    if (GetFileIdentity(directory, identity) != VXCORE_OK || !identity.directory)
      return VXCORE_ERR_INVALID_STATE;
    for (const auto &file : entry.config.files) {
      if (GetFileIdentity(directory / PathFromUtf8(file.name), identity) != VXCORE_OK ||
          identity.directory || identity.links != 1)
        return VXCORE_ERR_INVALID_STATE;
    }
  }
  const auto parent_path = PathFromUtf8(GetConfigPath(dest));
  after_json["folders"].push_back(name);
  after_json["modifiedUtc"] = GetCurrentTimestampMillis();
  // The checked store transaction stages this same final timestamp; recovery
  // restores the authoritative before-state if parent publication never happens.
  before_config.modified_utc = after_json["modifiedUtc"].get<int64_t>();
  const auto after = after_json.dump(2);
  if (after.size() > kImportImageLimit) return VXCORE_ERR_INVALID_STATE;
  nlohmann::json journal = {{"schema", 2},
                            {"notebookId", notebook_->GetId()},
                            {"phase", "init"},
                            {"destPath", dest},
                            {"finalName", name},
                            {"parentId", before_config.id},
                            {"rootFolderId", imported.front().config.id},
                            {"ids", ids},
                            {"parentConfigBytes", before},
                            {"parentAfterBytes", after},
                            {"stagingIdentity", ImportIdentityJson(stage_identity)},
                            {"contentIdentity", ImportIdentityJson(content_identity)},
                            {"metadataIdentity", ImportIdentityJson(metadata_identity)}};
  auto journal_bytes = journal.dump();
  if (journal_bytes.size() > kImportJournalLimit - 5) return VXCORE_ERR_INVALID_STATE;
  error = ImportWriteAtomic(staging / kImportJournalFileName, journal_bytes, true);
  if (error != VXCORE_OK) return error;
  const auto failed = [&](VxCoreError original) {
    ClearCache();
    bool committed = false;
    const auto recovered = CompleteImport(staging, committed);
    return recovered == VXCORE_OK ? original : recovered;
  };
  error = ImportMove(staging / "content", content_target);
  if (error != VXCORE_OK) return failed(error);
  error = ImportMove(staging / "metadata", metadata_target);
  if (error != VXCORE_OK) return failed(error);
  error = ImportStoreFolders(notebook_->GetMetadataStore(), imported, true, &ancestors);
  if (error != VXCORE_OK) return failed(error);
  // Intent is immutable: no intermediate phase is needed to decide ownership.
  // Recheck the exact precondition immediately before the single commit point.
  std::string actual;
  error = ImportReadBytes(parent_path, actual);
  if (error != VXCORE_OK || actual != before) return failed(VXCORE_ERR_INVALID_STATE);
  FileIdentity published_content, published_metadata;
  if (GetFileIdentity(content_target, published_content) != VXCORE_OK ||
      GetFileIdentity(metadata_target, published_metadata) != VXCORE_OK ||
      !content_identity.SameObject(published_content) ||
      !metadata_identity.SameObject(published_metadata))
    return failed(VXCORE_ERR_INVALID_STATE);
  error = ImportWriteAtomic(parent_path, after);
  ClearCache();
  if (error != VXCORE_OK) return failed(error);  // rename may already have published
  error = ImportReadBytes(parent_path, actual);
  if (error != VXCORE_OK || actual != after) return failed(VXCORE_ERR_INVALID_STATE);
  // Do not cache the destination as fully loaded: the import publishes its
  // ancestor chain but not the destination's pre-existing direct files.
  for (auto &entry : imported)
    CacheConfig(entry.path, std::make_unique<FolderConfig>(std::move(entry.config)));
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", dest}});
  journal["phase"] = "committed";
  journal_bytes = journal.dump();
  error = ImportWriteAtomic(staging / kImportJournalFileName, journal_bytes);
  // A failed receipt is an error, even when the actual commit is provable.
  // Leave the immutable intent for recovery; never roll back a visible cohort.
  if (error != VXCORE_OK) return error;
  out_folder_id = journal["rootFolderId"].get<std::string>();
  EmitEvent(events::kFolderCreated, {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", child}});
  const auto cleanup = ImportCleanup(staging, stage_identity, journal_bytes);
  if (cleanup != VXCORE_OK)
    VXCORE_LOG_WARN("Import: committed staging cleanup deferred (%d)", cleanup);
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::CompleteImport(const fs::path &directory, bool &committed) {
  committed = false;
  const auto root = PathFromUtf8(notebook_->GetRootFolder()).lexically_normal();
  const auto staging_root = PathFromUtf8(notebook_->GetMetadataFolder()) / kImportStagingDirName;
  if (directory.parent_path().lexically_normal() != staging_root.lexically_normal())
    return VXCORE_ERR_INVALID_STATE;
  auto error = ImportSafePath(root, directory / kImportJournalFileName);
  if (error != VXCORE_OK) return error;
  FileIdentity stage_identity;
  if (GetFileIdentity(directory, stage_identity) != VXCORE_OK || !stage_identity.directory)
    return VXCORE_ERR_INVALID_STATE;
  std::string journal_bytes;
  error = ImportReadBytes(directory / kImportJournalFileName, journal_bytes, kImportJournalLimit);
  if (error != VXCORE_OK) return error;
  try {
    auto journal = nlohmann::json::parse(journal_bytes);
    if (!journal.is_object()) return VXCORE_ERR_JSON_PARSE;
    for (const auto *key : {"phase", "destPath", "finalName", "rootFolderId", "parentConfigBytes"})
      if (!journal.contains(key) || !journal[key].is_string()) return VXCORE_ERR_INVALID_STATE;
    const bool schema2 = journal.contains("schema");
    if (schema2 && journal["schema"] != 2) return VXCORE_ERR_INVALID_STATE;
    const auto phase = journal["phase"].get<std::string>();
    if (phase != "init" && phase != "content" && phase != "metadata" && phase != "db" &&
        phase != "committed")
      return VXCORE_ERR_INVALID_STATE;
    const auto dest = journal["destPath"].get<std::string>();
    const auto name = journal["finalName"].get<std::string>();
    const auto root_id = journal["rootFolderId"].get<std::string>();
    const auto before = journal["parentConfigBytes"].get<std::string>();
    if (!ImportRelative(dest) || !ImportName(name) || !ImportId(root_id) ||
        before.size() > kImportImageLimit || !journal.contains("ids") ||
        !journal["ids"].is_array() || journal["ids"].empty() ||
        journal["ids"].size() > kImportIdLimit)
      return VXCORE_ERR_INVALID_STATE;
    std::unordered_set<std::string> ids;
    for (const auto &entry : journal["ids"]) {
      if (!entry.is_string()) return VXCORE_ERR_INVALID_STATE;
      const auto id = entry.get<std::string>();
      if (!ImportId(id) || !ids.insert(id).second) return VXCORE_ERR_INVALID_STATE;
    }
    if (!ids.count(root_id)) return VXCORE_ERR_INVALID_STATE;
    FolderConfig before_config;
    nlohmann::json before_json;
    error = ImportParseConfig(before, before_config, &before_json);
    if (error != VXCORE_OK || ids.count(before_config.id) ||
        std::find(before_config.folders.begin(), before_config.folders.end(), name) !=
            before_config.folders.end() ||
        FindFileRecord(before_config, name))
      return VXCORE_ERR_INVALID_STATE;
    const auto child = ConcatenatePaths(dest, name);
    const auto content_target = PathFromUtf8(GetContentPath(child)).lexically_normal();
    const auto metadata_target =
        PathFromUtf8(GetConfigPath(child)).parent_path().lexically_normal();
    FileIdentity content_identity, metadata_identity;
    if (schema2) {
      if (journal.size() != 13) return VXCORE_ERR_INVALID_STATE;
      for (const auto *key : {"notebookId", "parentId", "parentAfterBytes"})
        if (!journal.contains(key) || !journal[key].is_string()) return VXCORE_ERR_INVALID_STATE;
      if (journal["notebookId"] != notebook_->GetId() || journal["parentId"] != before_config.id ||
          !journal.contains("stagingIdentity") || !journal.contains("contentIdentity") ||
          !journal.contains("metadataIdentity"))
        return VXCORE_ERR_INVALID_STATE;
      FileIdentity recorded_stage;
      if (!ImportParseIdentity(journal["stagingIdentity"], recorded_stage) ||
          !recorded_stage.SameObject(stage_identity) ||
          !ImportParseIdentity(journal["contentIdentity"], content_identity) ||
          !ImportParseIdentity(journal["metadataIdentity"], metadata_identity) ||
          content_identity.device != stage_identity.device ||
          metadata_identity.device != stage_identity.device)
        return VXCORE_ERR_INVALID_STATE;
      const auto after = journal["parentAfterBytes"].get<std::string>();
      if (after.size() > kImportImageLimit) return VXCORE_ERR_INVALID_STATE;
      FolderConfig after_config;
      nlohmann::json after_json;
      if (ImportParseConfig(after, after_config, &after_json) != VXCORE_OK)
        return VXCORE_ERR_INVALID_STATE;
      before_json["folders"].push_back(name);
      if (!after_json.contains("modifiedUtc") || !after_json["modifiedUtc"].is_number_integer())
        return VXCORE_ERR_INVALID_STATE;
      before_json["modifiedUtc"] = after_json["modifiedUtc"];
      if (before_json != after_json) return VXCORE_ERR_INVALID_STATE;
    } else {
      // Only the exact old shape is accepted. Absolute fields are checked, never
      // used as authority for deletion, even when phase claims commitment.
      if (journal.size() != 8) return VXCORE_ERR_INVALID_STATE;
      for (const auto *key : {"contentTarget", "metadataTarget"})
        if (!journal.contains(key) || !journal[key].is_string()) return VXCORE_ERR_INVALID_STATE;
      if (PathFromUtf8(journal["contentTarget"].get<std::string>()).lexically_normal() !=
              content_target ||
          PathFromUtf8(journal["metadataTarget"].get<std::string>()).lexically_normal() !=
              metadata_target)
        return VXCORE_ERR_INVALID_STATE;
    }
    std::vector<ImportFolderRecord> current;
    std::vector<std::string> current_ids;
    error = ImportScan(root, PathFromUtf8(GetConfigPath(".")).parent_path(), ".", "", current,
                       current_ids, 0, static_cast<size_t>(-1));
    if (error != VXCORE_OK) return error;
    if (!ImportUniqueIds(current_ids)) return VXCORE_ERR_INVALID_STATE;
    const auto found =
        std::find_if(current.begin(), current.end(),
                     [&](const ImportFolderRecord &entry) { return entry.config.id == root_id; });
    // Schema2 committed receipts remain proof after a later rename/move/delete.
    // This branch never deletes live data, so old target identities may be gone.
    committed = schema2 && phase == "committed";
    if (!committed && found != current.end()) {
      if (schema2) {
        FileIdentity actual_content, actual_metadata;
        const auto live_content = PathFromUtf8(GetContentPath(found->path));
        const auto live_metadata = PathFromUtf8(GetConfigPath(found->path)).parent_path();
        committed = ImportSafePath(root, live_content) == VXCORE_OK &&
                    ImportSafePath(root, live_metadata) == VXCORE_OK &&
                    GetFileIdentity(live_content, actual_content) == VXCORE_OK &&
                    GetFileIdentity(live_metadata, actual_metadata) == VXCORE_OK &&
                    content_identity.SameObject(actual_content) &&
                    metadata_identity.SameObject(actual_metadata);
      } else {
        std::unordered_set<std::string> cohort;
        const auto prefix = found->path + "/";
        for (const auto &entry : current) {
          if (entry.path != found->path && entry.path.compare(0, prefix.size(), prefix) != 0)
            continue;
          cohort.insert(entry.config.id);
          for (const auto &file : entry.config.files) cohort.insert(file.id);
        }
        committed = std::all_of(ids.begin(), ids.end(),
                                [&](const std::string &id) { return cohort.count(id); });
        if (committed) {
          error = ImportSafePath(root, PathFromUtf8(GetContentPath(found->path)));
          if (error != VXCORE_OK) return error;
          error = ImportValidateTree(PathFromUtf8(GetContentPath(found->path)));
          if (error != VXCORE_OK) return error;
        }
      }
    }
    if (committed) {
      // Upgrade a proven old receipt before acknowledging recoverability. If
      // cleanup is blocked, even later deletion must not make it ambiguous.
      if (!schema2) {
        if (GetFileIdentity(PathFromUtf8(GetContentPath(found->path)), content_identity) !=
                VXCORE_OK ||
            GetFileIdentity(PathFromUtf8(GetConfigPath(found->path)).parent_path(),
                            metadata_identity) != VXCORE_OK ||
            !content_identity.directory || !metadata_identity.directory ||
            content_identity.device != stage_identity.device ||
            metadata_identity.device != stage_identity.device)
          return VXCORE_ERR_INVALID_STATE;
        auto expected = nlohmann::json::parse(before);
        expected["folders"].push_back(name);
        expected["modifiedUtc"] = GetCurrentTimestampMillis();
        journal.erase("contentTarget");
        journal.erase("metadataTarget");
        journal["schema"] = 2;
        journal["notebookId"] = notebook_->GetId();
        journal["parentId"] = before_config.id;
        journal["parentAfterBytes"] = expected.dump(2);
        journal["stagingIdentity"] = ImportIdentityJson(stage_identity);
        journal["contentIdentity"] = ImportIdentityJson(content_identity);
        journal["metadataIdentity"] = ImportIdentityJson(metadata_identity);
      }
      if (!schema2 || phase != "committed") {
        journal["phase"] = "committed";
        journal_bytes = journal.dump();
        if (journal_bytes.size() > kImportJournalLimit ||
            journal["parentAfterBytes"].get_ref<const std::string &>().size() > kImportImageLimit)
          return VXCORE_ERR_INVALID_STATE;
        error = ImportWriteAtomic(directory / kImportJournalFileName, journal_bytes);
        if (error != VXCORE_OK) return error;
      }
      // Repair current metadata, not the original cohort: later legitimate edits
      // and deletions must never be undone by stale derived rows or journal data.
      ClearCache();
      error = ImportRepairStore(notebook_->GetMetadataStore(), current);
      if (error != VXCORE_OK) return error;
      for (auto &entry : current)
        CacheConfig(entry.path, std::make_unique<FolderConfig>(std::move(entry.config)));
      const auto cleanup = ImportCleanup(directory, stage_identity, journal_bytes);
      if (cleanup != VXCORE_OK)
        VXCORE_LOG_WARN("Import: committed recovery cleanup deferred (%d)", cleanup);
      return VXCORE_OK;
    }
    const auto parent =
        std::find_if(current.begin(), current.end(), [&](const ImportFolderRecord &entry) {
          return entry.path == dest && entry.config.id == before_config.id;
        });
    if (parent == current.end()) return VXCORE_ERR_INVALID_STATE;
    std::string actual_before;
    error = ImportReadBytes(PathFromUtf8(GetConfigPath(dest)), actual_before);
    if (error != VXCORE_OK || actual_before != before) return VXCORE_ERR_INVALID_STATE;
    for (const auto &id : current_ids)
      if (ids.count(id)) return VXCORE_ERR_INVALID_STATE;
    const std::array<std::pair<fs::path, FileIdentity>, 4> owned = {
        {{content_target, content_identity},
         {metadata_target, metadata_identity},
         {directory / "content", content_identity},
         {directory / "metadata", metadata_identity}}};
    // Validate EVERY prospective removal before the first destructive action.
    for (const auto &entry : owned) {
      error = ImportSafePath(root, entry.first, true);
      if (error != VXCORE_OK) return error;
      bool exists = false;
      error = ImportExists(entry.first, exists);
      if (error != VXCORE_OK) return error;
      if (!exists) continue;
      // Old journals cannot positively identify a precommit tree. Quarantine it.
      FileIdentity actual;
      if (!schema2 || GetFileIdentity(entry.first, actual) != VXCORE_OK ||
          !entry.second.SameObject(actual))
        return VXCORE_ERR_INVALID_STATE;
      error = ImportValidateTree(entry.first);
      if (error != VXCORE_OK) return error;
      if (entry.first == metadata_target || entry.first == directory / "metadata") {
        std::vector<ImportFolderRecord> cohort;
        std::vector<std::string> cohort_ids;
        error = ImportScan(root, entry.first, child, before_config.id, cohort, cohort_ids);
        if (error != VXCORE_OK || cohort.front().config.id != root_id ||
            !ImportUniqueIds(cohort_ids) ||
            std::unordered_set<std::string>(cohort_ids.begin(), cohort_ids.end()) != ids)
          return VXCORE_ERR_INVALID_STATE;
      }
    }
    ClearCache();
    // Repair rows before removal; a failed DB rollback must retain all evidence.
    error = ImportRepairStore(notebook_->GetMetadataStore(), current);
    if (error != VXCORE_OK) return error;
    for (auto &entry : current)
      CacheConfig(entry.path, std::make_unique<FolderConfig>(std::move(entry.config)));
    for (const auto &entry : owned) {
      error = ImportRemoveOwned(entry.first, entry.second);
      if (error != VXCORE_OK) return error;
    }
    // Parent bytes were already authoritative. Never restore an old snapshot.
    return ImportCleanup(directory, stage_identity, journal_bytes);
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::RecoverImports(int *out_recovered_count) {
  if (out_recovered_count) *out_recovered_count = 0;
  if (notebook_->CheckWritable() != VXCORE_OK) return notebook_->CheckWritable();
  const auto staging_root = PathFromUtf8(notebook_->GetMetadataFolder()) / kImportStagingDirName;
  bool exists = false;
  auto error = ImportExists(staging_root, exists);
  if (error != VXCORE_OK || !exists) return error;
  error = ImportSafePath(PathFromUtf8(notebook_->GetRootFolder()), staging_root);
  if (error != VXCORE_OK) return error;
  std::vector<fs::path> journals;
  std::error_code ec;
  for (fs::directory_iterator it(staging_root, ec), end; !ec && it != end; it.increment(ec)) {
    FileIdentity identity;
    if (GetFileIdentity(it->path(), identity) != VXCORE_OK || !identity.directory)
      return VXCORE_ERR_INVALID_STATE;
    error = ImportExists(it->path() / kImportJournalFileName, exists);
    if (error != VXCORE_OK) return error;
    if (exists) journals.push_back(it->path());
  }
  if (ec) return VXCORE_ERR_IO;
  for (const auto &directory : journals) {
    bool committed = false;
    error = CompleteImport(directory, committed);
    if (error != VXCORE_OK) return error;
    if (out_recovered_count) ++*out_recovered_count;
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::RecoverTransfers(int *out_recovered_count) {
  return NodeTransfer::Recover(notebook_, out_recovered_count);
}

std::string BundledFolderManager::GetParentFolderId(const std::string &folder_path) {
  if (folder_path.empty() || folder_path == ".") {
    return "";  // Root folder has no parent
  }

  const auto [parent_path, folder_name] = SplitPath(folder_path);
  (void)folder_name;  // Unused

  FolderConfig *parent_config = nullptr;
  VxCoreError error = GetFolderConfig(parent_path, &parent_config);
  if (error == VXCORE_OK && parent_config) {
    return parent_config->id;
  }

  VXCORE_LOG_ERROR("GetParentFolderId: Parent folder not found: %s", parent_path.c_str());
  return "";  // Parent not found
}

bool BundledFolderManager::SyncFolderToStore(const std::string &folder_path,
                                             const FolderConfig &config,
                                             const std::string &parent_folder_id, bool force_sync,
                                             bool recursive) {
  auto *store = notebook_->GetMetadataStore();
  if (!store) {
    return false;
  }

  // Check staleness by comparing config.modified_utc against stored folder's modified_utc
  auto db_folder = store->GetFolder(config.id);
  if (!force_sync && db_folder.has_value() && config.modified_utc <= db_folder->modified_utc) {
    // Folder is up-to-date, no sync needed
    VXCORE_LOG_TRACE("SyncFolderToStore: Folder up-to-date: id=%s, path=%s", config.id.c_str(),
                     folder_path.c_str());
    return true;
  }

  VXCORE_LOG_INFO("SyncFolderToStore: Syncing folder: id=%s, path=%s", config.id.c_str(),
                  folder_path.c_str());

  // Publish the direct file set and its completion watermark together. Commit
  // before descending so recursive lazy synchronization never nests BEGIN.
  if (!store->BeginTransaction()) {
    VXCORE_LOG_WARN("SyncFolderToStore: Failed to begin cache transaction");
    return false;
  }
  struct CacheTransaction {
    MetadataStore *store;
    bool committed = false;
    ~CacheTransaction() {
      if (!committed) store->RollbackTransaction();
    }
  } transaction{store};

  // Reuse db_folder from staleness check (folder exists if db_folder has value)
  if (db_folder.has_value()) {
    // Update existing folder
    if (!store->UpdateFolder(config.id, config.name, config.modified_utc, config.metadata.dump(),
                             true)) {
      VXCORE_LOG_WARN("SyncFolderToStore: Failed to update folder: id=%s", config.id.c_str());
      return false;
    }
  } else {
    // Create new folder
    StoreFolderRecord folder_record = ToStoreFolderRecord(config, parent_folder_id);
    if (!store->CreateFolder(folder_record)) {
      VXCORE_LOG_WARN("SyncFolderToStore: Failed to create folder in store: id=%s",
                      config.id.c_str());
      return false;
    }
  }

  // Stop on the first failed statement: SQLite may already have rolled back
  // after an IO error, so subsequent writes must not escape into autocommit.
  if (!SyncFilesToStore(store, config.id, config.files)) return false;
  if (force_sync) {
    // Reconcile orphaned child folders (present in store but removed from vx.json).
    std::unordered_set<std::string> config_folder_names(config.folders.begin(),
                                                        config.folders.end());
    for (const auto &store_folder : store->ListFolders(config.id)) {
      if (config_folder_names.find(store_folder.name) == config_folder_names.end()) {
        if (!store->DeleteFolder(store_folder.id)) {
          VXCORE_LOG_WARN("SyncFolderToStore: Failed to delete orphaned folder: id=%s",
                          store_folder.id.c_str());
          return false;
        }
      }
    }
  }
  if (!store->CommitTransaction()) {
    VXCORE_LOG_WARN("SyncFolderToStore: Failed to commit cache transaction");
    return false;
  }
  transaction.committed = true;
  if (!recursive) return true;

  // Recursively sync subfolders
  // GetFolderConfig performs each child's lazy publication after this folder's
  // transaction has committed; its explicit parent ID avoids parent lookup recursion.
  for (const auto &subfolder_name : config.folders) {
    std::string subfolder_path = ConcatenatePaths(folder_path, subfolder_name);
    FolderConfig *subfolder_config;
    // Will call SyncFolderToStore recursively if necessary.
    VxCoreError error = GetFolderConfig(subfolder_path, &subfolder_config, &config.id);
    if (error != VXCORE_OK || !subfolder_config) {
      VXCORE_LOG_WARN("SyncFolderToStore: Failed to load subfolder config: %s",
                      subfolder_path.c_str());
      continue;  // Best-effort: skip this subfolder
    }
  }
  VXCORE_LOG_DEBUG("SyncFolderToStore: Completed sync for folder: id=%s, path=%s",
                   config.id.c_str(), folder_path.c_str());
  return true;
}

std::string BundledFolderManager::GetRecycleBinPath() const {
  const std::string &configured_path = notebook_->GetConfig().recycle_bin_folder;
  if (!IsRelativePath(configured_path)) {
    return CleanPath(configured_path);
  }

  return CleanFsPath(PathFromUtf8(notebook_->GetRootFolder()) / PathFromUtf8(configured_path));
}

std::string BundledFolderManager::GenerateUniqueRecycleBinName(const std::string &name) const {
  fs::path recycle_bin_path = PathFromUtf8(GetRecycleBinPath());
  fs::path dest_path = recycle_bin_path / PathFromUtf8(name);

  std::error_code ec;
  if (!fs::exists(dest_path, ec) && !ec) {
    return name;
  }

  // Extract base name and extension
  std::string base_name = name;
  std::string extension;
  size_t dot_pos = name.find_last_of('.');
  if (dot_pos != std::string::npos && dot_pos > 0) {
    base_name = name.substr(0, dot_pos);
    extension = name.substr(dot_pos);
  }

  // Try _1, _2, _3, etc. until we find a unique name
  int suffix = 1;
  while (true) {
    std::string new_name = base_name + "_" + std::to_string(suffix) + extension;
    dest_path = recycle_bin_path / PathFromUtf8(new_name);
    // Treat a failed probe as "occupied" so a query error can never hand back a
    // colliding name that would overwrite an existing recycle-bin entry.
    if (!fs::exists(dest_path, ec) && !ec) {
      return new_name;
    }
    ++suffix;
    if (suffix > 10000) {
      // Safety limit to prevent infinite loop
      VXCORE_LOG_ERROR("GenerateUniqueRecycleBinName: Too many conflicts for %s", name.c_str());
      return base_name + "_" + std::to_string(GetCurrentTimestampMillis()) + extension;
    }
  }
}

VxCoreError BundledFolderManager::MoveToRecycleBin(const std::filesystem::path &source_path) {
  std::error_code src_ec;
  if (!fs::exists(source_path, src_ec)) {
    if (src_ec) {
      VXCORE_LOG_ERROR("MoveToRecycleBin: Cannot stat source %s: %s",
                       PathToUtf8(source_path).c_str(), src_ec.message().c_str());
      return VXCORE_ERR_IO;
    }
    VXCORE_LOG_WARN("MoveToRecycleBin: Source does not exist: %s", PathToUtf8(source_path).c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  fs::path recycle_bin_path = PathFromUtf8(GetRecycleBinPath());

  // Ensure recycle bin directory exists
  try {
    if (!fs::exists(recycle_bin_path)) {
      fs::create_directories(recycle_bin_path);
      VXCORE_LOG_INFO("MoveToRecycleBin: Created recycle bin at %s",
                      PathToUtf8(recycle_bin_path).c_str());
    }
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("MoveToRecycleBin: Failed to create recycle bin: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // Generate unique name in recycle bin
  std::string original_name = PathToUtf8(source_path.filename());
  std::string unique_name = GenerateUniqueRecycleBinName(original_name);
  fs::path dest_path = recycle_bin_path / PathFromUtf8(unique_name);
  const auto reparse_state = CheckReparsePoint(PathToUtf8(source_path));
  const auto deleted_at = fs::file_time_type::clock::now();
  std::error_code timestamp_ec;
  if (reparse_state == ReparseState::kNo) {
    fs::last_write_time(source_path, deleted_at, timestamp_ec);
    if (timestamp_ec) {
      VXCORE_LOG_WARN("MoveToRecycleBin: Failed to stamp source %s: %s",
                      PathToUtf8(source_path).c_str(), timestamp_ec.message().c_str());
    }
  }

  // Rename is atomic and handles the common same-volume case. Absolute recycle-bin paths may
  // target another volume, where rename is unsupported; fall back to a checked copy then remove.
  std::error_code move_ec;
  fs::rename(source_path, dest_path, move_ec);
  if (!move_ec) {
    if (reparse_state == ReparseState::kNo) {
      timestamp_ec.clear();
      fs::last_write_time(dest_path, deleted_at, timestamp_ec);
      if (timestamp_ec) {
        VXCORE_LOG_WARN("MoveToRecycleBin: Failed to stamp destination %s: %s",
                        PathToUtf8(dest_path).c_str(), timestamp_ec.message().c_str());
      }
    }
    VXCORE_LOG_INFO("MoveToRecycleBin: Moved %s to %s", PathToUtf8(source_path).c_str(),
                    PathToUtf8(dest_path).c_str());
    return VXCORE_OK;
  }

  if (reparse_state != ReparseState::kNo) {
    VXCORE_LOG_ERROR("MoveToRecycleBin: Cannot copy reparse point %s after rename failed: %s",
                     PathToUtf8(source_path).c_str(), move_ec.message().c_str());
    return VXCORE_ERR_IO;
  }

  std::error_code type_ec;
  const bool is_directory = fs::is_directory(source_path, type_ec);
  if (type_ec) {
    VXCORE_LOG_ERROR("MoveToRecycleBin: Cannot stat source type %s: %s",
                     PathToUtf8(source_path).c_str(), type_ec.message().c_str());
    return VXCORE_ERR_IO;
  }

  bool copied = false;
  if (is_directory) {
    std::error_code create_ec;
    if (!fs::create_directory(dest_path, create_ec) || create_ec) {
      VXCORE_LOG_ERROR("MoveToRecycleBin: Failed to reserve destination %s: %s",
                       PathToUtf8(dest_path).c_str(), create_ec.message().c_str());
      return VXCORE_ERR_IO;
    }
    copied = CopyTreeSkipReparsePoints(source_path, dest_path);
  } else {
    std::error_code copy_ec;
    copied = fs::copy_file(source_path, dest_path, fs::copy_options::none, copy_ec);
    if (copy_ec) {
      VXCORE_LOG_ERROR("MoveToRecycleBin: Failed to copy %s to %s: %s",
                       PathToUtf8(source_path).c_str(), PathToUtf8(dest_path).c_str(),
                       copy_ec.message().c_str());
    }
  }

  if (!copied) {
    if (is_directory) {
      std::error_code cleanup_ec;
      fs::remove_all(dest_path, cleanup_ec);
    }
    return VXCORE_ERR_IO;
  }

  std::error_code remove_ec;
  fs::remove_all(source_path, remove_ec);
  if (remove_ec) {
    VXCORE_LOG_ERROR("MoveToRecycleBin: Copied but failed to remove source %s: %s",
                     PathToUtf8(source_path).c_str(), remove_ec.message().c_str());
    return VXCORE_ERR_IO;
  }
  timestamp_ec.clear();
  fs::last_write_time(dest_path, deleted_at, timestamp_ec);
  if (timestamp_ec) {
    VXCORE_LOG_WARN("MoveToRecycleBin: Failed to stamp destination %s: %s",
                    PathToUtf8(dest_path).c_str(), timestamp_ec.message().c_str());
  }

  VXCORE_LOG_INFO("MoveToRecycleBin: Copied across volumes %s to %s",
                  PathToUtf8(source_path).c_str(), PathToUtf8(dest_path).c_str());
  return VXCORE_OK;
}

std::string BundledFolderManager::GenerateUniqueFileName(const std::string &folder_abs_path,
                                                         const std::string &desired_name) const {
  fs::path folder_path = PathFromUtf8(folder_abs_path);
  fs::path dest_path = folder_path / PathFromUtf8(desired_name);

  if (!fs::exists(dest_path)) {
    return desired_name;
  }

  // Extract base name and extension
  std::string base_name = desired_name;
  std::string extension;
  size_t dot_pos = desired_name.find_last_of('.');
  if (dot_pos != std::string::npos && dot_pos > 0) {
    base_name = desired_name.substr(0, dot_pos);
    extension = desired_name.substr(dot_pos);
  }

  // Try _1, _2, _3, etc. until we find a unique name
  int suffix = 1;
  while (true) {
    std::string new_name = base_name + "_" + std::to_string(suffix) + extension;
    dest_path = folder_path / PathFromUtf8(new_name);
    if (!fs::exists(dest_path)) {
      return new_name;
    }
    ++suffix;
    if (suffix > 10000) {
      // Safety limit to prevent infinite loop
      VXCORE_LOG_ERROR("GenerateUniqueFileName: Too many conflicts for %s", desired_name.c_str());
      return base_name + "_" + std::to_string(GetCurrentTimestampMillis()) + extension;
    }
  }
}

VxCoreError BundledFolderManager::ImportFile(const std::string &folder_path,
                                             const std::string &external_file_path,
                                             std::string &out_file_id) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  if (HasEncryptedSuffix(external_file_path)) return VXCORE_ERR_UNSUPPORTED;
  VXCORE_LOG_INFO("ImportFile: folder=%s, external_file=%s", folder_path.c_str(),
                  external_file_path.c_str());
  const fs::path external_file_path_fs = PathFromUtf8(external_file_path);

  // Validate external file exists
  if (!fs::exists(external_file_path_fs)) {
    VXCORE_LOG_ERROR("ImportFile: External file not found: %s", external_file_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!fs::is_regular_file(external_file_path_fs)) {
    VXCORE_LOG_ERROR("ImportFile: Path is not a regular file: %s", external_file_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  // Get folder config to ensure destination exists
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("ImportFile: Failed to get folder config: folder=%s, error=%d",
                     clean_folder_path.c_str(), error);
    return error;
  }

  // Get destination content path and determine unique file name
  std::string content_path = GetContentPath(clean_folder_path);
  fs::path source_path = external_file_path_fs;
  std::string original_name = PathToUtf8(source_path.filename());
  std::string target_name = GenerateUniqueFileName(content_path, original_name);
  fs::path dest_path = PathFromUtf8(content_path) / PathFromUtf8(target_name);

  // Check if file with this name already exists in config (shouldn't happen after unique name gen)
  if (FindFileRecord(*config, target_name)) {
    VXCORE_LOG_WARN("ImportFile: File already exists in config: %s", target_name.c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Copy the external file to notebook folder
  try {
    fs::copy_file(external_file_path_fs, dest_path);
    VXCORE_LOG_DEBUG("ImportFile: Copied file to: %s", PathToUtf8(dest_path).c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ImportFile: Failed to copy file: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // Add file to folder config
  const auto ts = GetCurrentTimestampMillis();
  config->files.emplace_back(target_name);
  config->files.back().created_utc = ts;
  config->files.back().modified_utc = ts;
  config->modified_utc = ts;

  error = SaveFolderConfig(clean_folder_path, *config);
  if (error != VXCORE_OK) {
    // Rollback: delete the copied file
    try {
      fs::remove(dest_path);
    } catch (const std::exception &) {
      VXCORE_LOG_WARN("ImportFile: Failed to rollback copied file");
    }
    return error;
  }

  out_file_id = config->files.back().id;

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    StoreFileRecord file_record = ToStoreFileRecord(config->files.back(), config->id);
    if (!store->CreateFile(file_record)) {
      VXCORE_LOG_WARN("ImportFile: Failed to create file in MetadataStore: id=%s",
                      out_file_id.c_str());
    }
  }

  VXCORE_LOG_INFO("ImportFile: Successfully imported file: id=%s, name=%s", out_file_id.c_str(),
                  target_name.c_str());
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::ImportFolder(const std::string &dest_folder_path,
                                               const std::string &external_folder_path,
                                               const std::string &suffix_allowlist,
                                               std::string &out_folder_id) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  VXCORE_LOG_INFO("ImportFolder: dest=%s, external=%s, suffix_allowlist=%s",
                  dest_folder_path.c_str(), external_folder_path.c_str(), suffix_allowlist.c_str());

  // Require absolute path for external folder
  fs::path external_path = PathFromUtf8(external_folder_path);
  if (!external_path.is_absolute()) {
    VXCORE_LOG_ERROR("ImportFolder: External folder path must be absolute: %s",
                     external_folder_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Validate external folder exists and is a directory
  if (!fs::exists(external_path)) {
    VXCORE_LOG_ERROR("ImportFolder: External folder not found: %s", external_folder_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!fs::is_directory(external_path)) {
    VXCORE_LOG_ERROR("ImportFolder: Path is not a directory: %s", external_folder_path.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Reject importing a folder from within the notebook root to prevent circular
  // copies. This fails CLOSED: if containment cannot be verified (permission
  // denied, cyclic link, device error) the import is rejected rather than
  // silently proceeding without a guard.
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

  // Parse suffix allowlist into a set of lowercase extensions
  std::set<std::string> allowed_suffixes;
  if (!suffix_allowlist.empty()) {
    std::istringstream iss(suffix_allowlist);
    std::string suffix;
    while (std::getline(iss, suffix, ';')) {
      if (!suffix.empty()) {
        // Normalize: remove leading dot if present, convert to lowercase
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
  const auto clean_dest_path = GetCleanRelativePath(dest_folder_path);

  // Get destination folder config to ensure it exists
  FolderConfig *dest_config = nullptr;
  VxCoreError error = GetFolderConfig(clean_dest_path, &dest_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("ImportFolder: Failed to get dest folder config: folder=%s, error=%d",
                     clean_dest_path.c_str(), error);
    return error;
  }

  // Get destination content path and determine unique folder name
  std::string dest_content_path = GetContentPath(clean_dest_path);
  fs::path dest_content_fs_path = PathFromUtf8(dest_content_path);
  fs::path source_path = external_path;
  std::string original_name = PathToUtf8(source_path.filename());
  std::string target_name = original_name;

  // Generate unique name if folder already exists
  fs::path target_path = dest_content_fs_path / PathFromUtf8(target_name);
  if (fs::exists(target_path)) {
    int suffix = 1;
    while (suffix <= 10000) {
      target_name = original_name + "_" + std::to_string(suffix);
      target_path = dest_content_fs_path / PathFromUtf8(target_name);
      if (!fs::exists(target_path)) {
        break;
      }
      ++suffix;
    }
    if (suffix > 10000) {
      target_name = original_name + "_" + std::to_string(GetCurrentTimestampMillis());
      target_path = dest_content_fs_path / PathFromUtf8(target_name);
    }
  }

  // Check if folder with this name already exists in config
  auto it = std::find(dest_config->folders.begin(), dest_config->folders.end(), target_name);
  if (it != dest_config->folders.end()) {
    VXCORE_LOG_WARN("ImportFolder: Folder already exists in config: %s", target_name.c_str());
    return VXCORE_ERR_ALREADY_EXISTS;
  }

  // Copy the external folder to notebook folder recursively (with suffix filtering).
  // Returns false on a hard IO error so the caller can report VXCORE_ERR_IO: an
  // entry that cannot be stat'ed is NOT silently dropped, which would turn a
  // truncated import into a VXCORE_OK.
  //
  // TOCTOU: these are path-based check-then-recurse guards. A source tree
  // mutated concurrently by an attacker can still race between the check and
  // the copy; closing that would need handle-relative / no-follow traversal,
  // which is not attempted here.
  VxCoreError copy_error = VXCORE_ERR_IO;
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
        if (HasEncryptedSuffix(entry_name)) {
          copy_error = VXCORE_ERR_UNSUPPORTED;
          return false;
        }
        // Apply suffix filter if allowlist is specified
        if (!allowed_suffixes.empty()) {
          std::string ext = PathToUtf8(entry.path().extension());
          if (!ext.empty() && ext[0] == '.') {
            ext = ext.substr(1);
          }
          std::transform(ext.begin(), ext.end(), ext.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
          if (allowed_suffixes.find(ext) == allowed_suffixes.end()) {
            continue;  // Skip files not in allowlist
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
      return copy_error;
    }
    VXCORE_LOG_DEBUG("ImportFolder: Copied folder to: %s", PathToUtf8(target_path).c_str());
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ImportFolder: Failed to copy folder: %s", e.what());
    return VXCORE_ERR_IO;
  }

  // Add folder to destination's folder list
  dest_config->folders.push_back(target_name);
  dest_config->modified_utc = GetCurrentTimestampMillis();
  error = SaveFolderConfig(clean_dest_path, *dest_config);
  if (error != VXCORE_OK) {
    // Rollback: delete the copied folder
    try {
      fs::remove_all(target_path);
    } catch (const std::exception &) {
      VXCORE_LOG_WARN("ImportFolder: Failed to rollback copied folder");
    }
    return error;
  }

  // Create folder config for the imported folder (index it)
  const auto imported_folder_path = ConcatenatePaths(clean_dest_path, target_name);
  std::unique_ptr<FolderConfig> new_config(new FolderConfig(target_name));

  // Recursively scan and index the imported folder contents
  std::function<VxCoreError(const std::string &, FolderConfig &)> index_contents =
      [&](const std::string &rel_path, FolderConfig &config) -> VxCoreError {
    std::string abs_path = GetContentPath(rel_path);
    fs::path abs_fs_path = PathFromUtf8(abs_path);
    const bool is_root = (rel_path.empty() || rel_path == ".");

    try {
      for (const auto &entry : fs::directory_iterator(abs_fs_path)) {
        std::string entry_name = PathToUtf8(entry.path().filename());

        if (entry.is_directory()) {
          if (entry_name.empty() || entry_name[0] == '.' ||
              (is_root && entry_name == BundledNotebook::kMetadataFolderName)) {
            continue;
          }

          // Add subfolder to config
          config.folders.push_back(entry_name);

          // Create and save config for subfolder
          std::string subfolder_rel_path = ConcatenatePaths(rel_path, entry_name);
          std::unique_ptr<FolderConfig> subfolder_config(new FolderConfig(entry_name));

          // Recursively index subfolder contents
          VxCoreError err = index_contents(subfolder_rel_path, *subfolder_config);
          if (err != VXCORE_OK) {
            VXCORE_LOG_WARN("ImportFolder: Failed to index subfolder: %s",
                            subfolder_rel_path.c_str());
            // Continue with other entries
          }

          err = SaveFolderConfig(subfolder_rel_path, *subfolder_config);
          if (err != VXCORE_OK) {
            VXCORE_LOG_WARN("ImportFolder: Failed to save subfolder config: %s",
                            subfolder_rel_path.c_str());
          }

          // Write subfolder to MetadataStore
          if (auto *store = notebook_->GetMetadataStore()) {
            StoreFolderRecord store_record = ToStoreFolderRecord(*subfolder_config, config.id);
            if (!store->CreateFolder(store_record)) {
              VXCORE_LOG_WARN("ImportFolder: Failed to write subfolder to MetadataStore: id=%s",
                              subfolder_config->id.c_str());
            }

            // Write subfolder's files to MetadataStore
            for (const auto &file : subfolder_config->files) {
              StoreFileRecord file_record = ToStoreFileRecord(file, subfolder_config->id);
              if (!store->CreateFile(file_record)) {
                VXCORE_LOG_WARN("ImportFolder: Failed to write file to MetadataStore: id=%s",
                                file.id.c_str());
              }
            }
          }

          CacheConfig(subfolder_rel_path, std::move(subfolder_config));

        } else if (entry.is_regular_file()) {
          // Skip hidden files
          if (entry_name.empty() || entry_name[0] == '.') {
            continue;
          }

          // Add file to config
          const auto ts = GetCurrentTimestampMillis();
          config.files.emplace_back(entry_name);
          config.files.back().created_utc = ts;
          config.files.back().modified_utc = ts;
        }
      }
    } catch (const std::exception &e) {
      VXCORE_LOG_ERROR("ImportFolder: Failed to scan directory: %s, error: %s", abs_path.c_str(),
                       e.what());
      return VXCORE_ERR_IO;
    }

    return VXCORE_OK;
  };

  // Index contents of the imported folder
  error = index_contents(imported_folder_path, *new_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_WARN("ImportFolder: Some contents failed to index, continuing...");
    // Continue anyway - partial import is better than no import
  }

  // Save the imported folder's config
  error = SaveFolderConfig(imported_folder_path, *new_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("ImportFolder: Failed to save imported folder config: error=%d", error);
    return error;
  }

  out_folder_id = new_config->id;

  // Write-through to MetadataStore
  if (auto *store = notebook_->GetMetadataStore()) {
    StoreFolderRecord folder_record = ToStoreFolderRecord(*new_config, dest_config->id);
    if (!store->CreateFolder(folder_record)) {
      VXCORE_LOG_WARN("ImportFolder: Failed to write folder to MetadataStore: id=%s",
                      out_folder_id.c_str());
    }

    // Write files of the imported folder to MetadataStore
    for (const auto &file : new_config->files) {
      StoreFileRecord file_record = ToStoreFileRecord(file, new_config->id);
      if (!store->CreateFile(file_record)) {
        VXCORE_LOG_WARN("ImportFolder: Failed to write file to MetadataStore: id=%s",
                        file.id.c_str());
      }
    }
  }

  CacheConfig(imported_folder_path, std::move(new_config));

  VXCORE_LOG_INFO("ImportFolder: Successfully imported folder: id=%s, name=%s",
                  out_folder_id.c_str(), target_name.c_str());
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::IndexChildren(const std::string &folder_path,
                                                const std::string &names_json) {
  if (notebook_->CheckWritable() != VXCORE_OK) return notebook_->CheckWritable();
  if (names_json.size() > kImportImageLimit) return VXCORE_ERR_INVALID_PARAM;
  nlohmann::json names;
  try {
    names = nlohmann::json::parse(names_json);
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
  if (!names.is_array() || names.size() > 10000) return VXCORE_ERR_INVALID_PARAM;
  if (names.empty()) return VXCORE_OK;
  const auto parent_path = folder_path.empty() ? std::string(".") : folder_path;
  if (!ImportRelative(parent_path)) return VXCORE_ERR_INVALID_PARAM;
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto metadata = PathFromUtf8(GetConfigPath(".")).parent_path();
  std::vector<ImportFolderRecord> ancestors;
  std::string before;
  nlohmann::json parent_json;
  auto error = ImportLoadAncestors(root, metadata, parent_path, ancestors, before, parent_json);
  if (error != VXCORE_OK) return error;
  const auto &parent = ancestors.back().config;
  std::unordered_set<std::string> indexed_names(parent.folders.begin(), parent.folders.end());
  for (const auto &file : parent.files) indexed_names.insert(file.name);
  using IdentityKey = std::tuple<uint64_t, uint64_t, uint64_t, bool>;
  const auto key = [](const FileIdentity &identity) {
    return IdentityKey(identity.device, identity.low, identity.high, identity.directory);
  };
  std::set<IdentityKey> identities;
  const auto content_parent = PathFromUtf8(GetContentPath(parent_path));
  for (const auto &name : indexed_names) {
    const auto path = content_parent / PathFromUtf8(name);
    bool exists = false;
    error = ImportExists(path, exists);
    if (error != VXCORE_OK) return error;
    if (!exists) continue;
    FileIdentity identity;
    error = GetFileIdentity(path, identity);
    if (error != VXCORE_OK) return error;
    identities.insert(key(identity));
  }
  FileIdentity notebook_metadata;
  if (GetFileIdentity(PathFromUtf8(notebook_->GetMetadataFolder()), notebook_metadata) != VXCORE_OK)
    return VXCORE_ERR_IO;
  struct Child {
    std::string name;
    FileIdentity source;
    fs::path metadata;
    std::string bytes;
    FileIdentity owned;
    bool created = false;
  };
  std::vector<Child> children;
  children.reserve(names.size());
  size_t folder_count = 0;
  // Validate the entire request, including aliases and private metadata residue,
  // before making any child config or changing any parent metadata.
  for (const auto &entry : names) {
    if (!entry.is_string()) return VXCORE_ERR_INVALID_PARAM;
    auto name = entry.get<std::string>();
    if (!ImportName(name)) return VXCORE_ERR_INVALID_PARAM;
    if (!indexed_names.insert(name).second) return VXCORE_ERR_ALREADY_EXISTS;
    FileIdentity identity;
    error = ImportSafePath(root, content_parent / PathFromUtf8(name));
    if (error != VXCORE_OK) return error;
    error = GetFileIdentity(content_parent / PathFromUtf8(name), identity);
    if (error != VXCORE_OK) return error;
    if ((!identity.directory && identity.links != 1) || identity.SameObject(notebook_metadata))
      return VXCORE_ERR_INVALID_PARAM;
    if (!identities.insert(key(identity)).second) return VXCORE_ERR_ALREADY_EXISTS;
    const auto child_metadata =
        PathFromUtf8(GetConfigPath(ConcatenatePaths(parent_path, name))).parent_path();
    bool exists = false;
    error = ImportExists(child_metadata, exists);
    if (error != VXCORE_OK) return error;
    if (exists) {
      // Files live solely in the parent's array. A source file may have the
      // same basename as that array's own config, without owning that config.
      FileIdentity occupied, parent_config_identity;
      if (identity.directory || GetFileIdentity(child_metadata, occupied) != VXCORE_OK ||
          GetFileIdentity(PathFromUtf8(GetConfigPath(parent_path)), parent_config_identity) !=
              VXCORE_OK ||
          !occupied.SameObject(parent_config_identity))
        return VXCORE_ERR_ALREADY_EXISTS;
    }
    children.push_back({std::move(name), identity, child_metadata, {}, {}, false});
    if (identity.directory) ++folder_count;
  }
  std::vector<ImportFolderRecord> records;
  records.reserve(folder_count + 1);
  records.push_back(ancestors.back());
  const auto now = GetCurrentTimestampMillis();
  for (auto &child : children) {
    if (child.source.directory) {
      FolderConfig config(child.name);
      child.bytes = config.ToJson().dump(2);
      parent_json["folders"].push_back(child.name);
      records.front().config.folders.push_back(child.name);
      records.push_back({ConcatenatePaths(parent_path, child.name), parent.id, std::move(config)});
    } else {
      FileRecord file(child.name);
      file.created_utc = now;
      file.modified_utc = now;
      parent_json["files"].push_back(file.ToJson());
      records.front().config.files.push_back(std::move(file));
    }
  }
  parent_json["modifiedUtc"] = now;
  records.front().config.modified_utc = now;
  const auto after = parent_json.dump(2);
  if (after.size() > kImportImageLimit) return VXCORE_ERR_INVALID_PARAM;
  const auto config_path = PathFromUtf8(GetConfigPath(parent_path));
  const auto cleanup = [&](VxCoreError original) {
    InvalidateCache(parent_path);
    std::string actual;
    if (ImportReadBytes(config_path, actual) != VXCORE_OK || actual != before)
      return VXCORE_ERR_INVALID_STATE;
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      if (!it->created) continue;
      FileIdentity identity;
      if (GetFileIdentity(it->metadata, identity) != VXCORE_OK || !it->owned.SameObject(identity))
        return VXCORE_ERR_INVALID_STATE;
      std::error_code ec;
      for (fs::directory_iterator entry(it->metadata, ec), end; !ec && entry != end;
           entry.increment(ec)) {
        if (entry->path().filename() != "vx.json") return VXCORE_ERR_INVALID_STATE;
      }
      if (ec) return VXCORE_ERR_IO;
      bool exists = false;
      auto checked = ImportExists(it->metadata / "vx.json", exists);
      if (checked != VXCORE_OK) return checked;
      if (exists) {
        checked = ImportReadBytes(it->metadata / "vx.json", actual);
        if (checked != VXCORE_OK || actual != it->bytes) return VXCORE_ERR_INVALID_STATE;
        if (!fs::remove(it->metadata / "vx.json", ec) || ec) return VXCORE_ERR_IO;
      }
      if (!fs::remove(it->metadata, ec) || ec) return VXCORE_ERR_IO;
      checked = FlushDirectory(it->metadata.parent_path());
      if (checked != VXCORE_OK) return checked;
    }
    return original;
  };
  for (auto &child : children) {
    if (!child.source.directory) continue;
    std::error_code ec;
    if (!fs::create_directory(child.metadata, ec) || ec) return cleanup(VXCORE_ERR_IO);
    child.created = true;
    if (GetFileIdentity(child.metadata, child.owned) != VXCORE_OK) return cleanup(VXCORE_ERR_IO);
    error = ImportWriteAtomic(child.metadata / "vx.json", child.bytes, true);
    if (error != VXCORE_OK) return cleanup(error);
  }
  if (folder_count) {
    error = FlushDirectory(config_path.parent_path());
    if (error != VXCORE_OK) return cleanup(error);
  }
  for (const auto &child : children) {
    FileIdentity identity;
    if (GetFileIdentity(content_parent / PathFromUtf8(child.name), identity) != VXCORE_OK ||
        !child.source.SameObject(identity))
      return cleanup(VXCORE_ERR_INVALID_STATE);
  }
  std::string actual;
  error = ImportReadBytes(config_path, actual);
  if (error != VXCORE_OK || actual != before) return cleanup(VXCORE_ERR_INVALID_STATE);
  const auto published = ImportWriteAtomic(config_path, after);
  InvalidateCache(parent_path);
  for (const auto &entry : records) InvalidateCache(entry.path);
  error = ImportReadBytes(config_path, actual);
  if (error != VXCORE_OK) return published == VXCORE_OK ? error : published;
  if (actual == before) return cleanup(published == VXCORE_OK ? VXCORE_ERR_IO : published);
  // A published/ambiguous parent must retain every potentially referenced child.
  if (actual != after) return VXCORE_ERR_INVALID_STATE;
  error = ImportStoreFolders(notebook_->GetMetadataStore(), records, false, &ancestors);
  if (error != VXCORE_OK) return error;
  for (auto &entry : records)
    CacheConfig(entry.path, std::make_unique<FolderConfig>(std::move(entry.config)));
  if (published != VXCORE_OK) return published;
  EmitEvent(events::kFolderConfigChanged,
            {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", parent_path}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::IndexNode(const std::string &node_path) {
  if (notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_path = GetCleanRelativePath(node_path);
  VXCORE_LOG_INFO("IndexNode: path=%s", clean_path.c_str());

  // Get parent folder path and node name
  const auto [parent_path, node_name] = SplitPath(clean_path);

  // Get content path to check filesystem
  std::string content_path = GetContentPath(clean_path);
  fs::path content_fs_path = PathFromUtf8(content_path);

  // Check if node exists on filesystem
  if (!fs::exists(content_fs_path)) {
    VXCORE_LOG_WARN("IndexNode: Node does not exist on filesystem: %s", content_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  // Get parent folder config
  FolderConfig *parent_config = nullptr;
  VxCoreError error = GetFolderConfig(parent_path, &parent_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("IndexNode: Failed to get parent folder config: path=%s, error=%d",
                     parent_path.c_str(), error);
    return error;
  }

  // Determine if it's a file or folder
  bool is_directory = fs::is_directory(content_fs_path);

  if (is_directory) {
    // Check if folder is already indexed
    auto it = std::find(parent_config->folders.begin(), parent_config->folders.end(), node_name);
    if (it != parent_config->folders.end()) {
      VXCORE_LOG_WARN("IndexNode: Folder already indexed: %s", node_name.c_str());
      return VXCORE_ERR_ALREADY_EXISTS;
    }

    // Create a new FolderConfig for the folder
    std::unique_ptr<FolderConfig> new_config(new FolderConfig(node_name));
    error = SaveFolderConfig(clean_path, *new_config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("IndexNode: Failed to save folder config: error=%d", error);
      return error;
    }

    // Add folder to parent's folder list
    parent_config->folders.push_back(node_name);
    parent_config->modified_utc = GetCurrentTimestampMillis();
    error = SaveFolderConfig(parent_path, *parent_config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("IndexNode: Failed to save parent folder config: error=%d", error);
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      StoreFolderRecord store_record = ToStoreFolderRecord(*new_config, parent_config->id);
      if (!store->CreateFolder(store_record)) {
        VXCORE_LOG_WARN("IndexNode: Failed to write folder to MetadataStore: id=%s",
                        new_config->id.c_str());
      }
    }

    CacheConfig(clean_path, std::move(new_config));
    VXCORE_LOG_INFO("IndexNode: Folder indexed successfully: path=%s", clean_path.c_str());
  } else {
    // It's a file
    // Check if file is already indexed
    if (FindFileRecord(*parent_config, node_name)) {
      VXCORE_LOG_WARN("IndexNode: File already indexed: %s", node_name.c_str());
      return VXCORE_ERR_ALREADY_EXISTS;
    }

    // Add file to parent folder's file list
    const auto ts = GetCurrentTimestampMillis();
    parent_config->files.emplace_back(node_name);
    parent_config->files.back().created_utc = ts;
    parent_config->files.back().modified_utc = ts;
    parent_config->modified_utc = ts;

    error = SaveFolderConfig(parent_path, *parent_config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("IndexNode: Failed to save parent folder config: error=%d", error);
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore()) {
      StoreFileRecord file_record =
          ToStoreFileRecord(parent_config->files.back(), parent_config->id);
      if (!store->CreateFile(file_record)) {
        VXCORE_LOG_WARN("IndexNode: Failed to create file in MetadataStore: id=%s",
                        parent_config->files.back().id.c_str());
      }
    }

    VXCORE_LOG_INFO("IndexNode: File indexed successfully: path=%s", clean_path.c_str());
  }

  return VXCORE_OK;
}

VxCoreError BundledFolderManager::UnindexNode(const std::string &node_path) {
  if (notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_path = GetCleanRelativePath(node_path);
  VXCORE_LOG_INFO("UnindexNode: path=%s", clean_path.c_str());

  // Get parent folder path and node name
  const auto [parent_path, node_name] = SplitPath(clean_path);

  // Reload parent folder config from disk so we never overwrite external
  // vx.json changes (e.g. cloud sync) from a stale in-memory cache.
  VxCoreError error = ReloadFolderFromDisk(parent_path);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("UnindexNode: Failed to reload parent folder config: path=%s, error=%d",
                     parent_path.c_str(), error);
    return error;
  }

  // Get freshly loaded parent folder config
  FolderConfig *parent_config = nullptr;
  error = GetFolderConfig(parent_path, &parent_config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("UnindexNode: Failed to get parent folder config: path=%s, error=%d",
                     parent_path.c_str(), error);
    return error;
  }

  // Check if it's a folder first
  auto folder_it =
      std::find(parent_config->folders.begin(), parent_config->folders.end(), node_name);
  if (folder_it != parent_config->folders.end()) {
    // It's an indexed folder - get its ID before removing (falling back to
    // MetadataStore if the child's vx.json is already missing on disk).
    InvalidateCache(clean_path);
    FolderConfig *folder_config = nullptr;
    error = GetFolderConfig(clean_path, &folder_config);
    std::string folder_id;
    if (error == VXCORE_OK && folder_config) {
      folder_id = folder_config->id;
    } else if (auto *store = notebook_->GetMetadataStore()) {
      if (auto db_folder = store->GetFolderByPath(clean_path); db_folder.has_value()) {
        folder_id = db_folder->id;
      }
    }
    // Remove folder from parent's folder list
    parent_config->folders.erase(folder_it);
    parent_config->modified_utc = GetCurrentTimestampMillis();
    error = SaveFolderConfig(parent_path, *parent_config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("UnindexNode: Failed to save parent folder config: error=%d", error);
      return error;
    }

    // Delete the folder's vx.json config file (metadata only, not filesystem content)
    std::string config_path = GetConfigPath(clean_path);
    fs::path config_fs_path = PathFromUtf8(config_path);
    try {
      if (fs::exists(config_fs_path)) {
        fs::remove_all(config_fs_path.parent_path());
      }
    } catch (const std::exception &e) {
      VXCORE_LOG_WARN("UnindexNode: Failed to delete folder config: %s", e.what());
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore(); !folder_id.empty()) {
      if (!store->DeleteFolder(folder_id)) {
        VXCORE_LOG_WARN("UnindexNode: Failed to delete folder from MetadataStore: id=%s",
                        folder_id.c_str());
      }
    }

    InvalidateCache(clean_path);
    VXCORE_LOG_INFO("UnindexNode: Folder unindexed successfully: path=%s", clean_path.c_str());
    return VXCORE_OK;
  }

  // Check if it's a file
  auto file_it =
      std::find_if(parent_config->files.begin(), parent_config->files.end(),
                   [&node_name](const FileRecord &file) { return file.name == node_name; });
  if (file_it != parent_config->files.end()) {
    // Save the file ID before erasing
    std::string file_id = file_it->id;

    // Remove file from parent folder's file list
    parent_config->files.erase(file_it);
    parent_config->modified_utc = GetCurrentTimestampMillis();
    error = SaveFolderConfig(parent_path, *parent_config);
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("UnindexNode: Failed to save parent folder config: error=%d", error);
      return error;
    }

    // Write-through to MetadataStore
    if (auto *store = notebook_->GetMetadataStore(); !file_id.empty()) {
      if (!store->DeleteFile(file_id)) {
        VXCORE_LOG_WARN("UnindexNode: Failed to delete file from MetadataStore: id=%s",
                        file_id.c_str());
      }
    }

    VXCORE_LOG_INFO("UnindexNode: File unindexed successfully: path=%s", clean_path.c_str());
    return VXCORE_OK;
  }

  // Node not found in metadata
  VXCORE_LOG_WARN("UnindexNode: Node not found in metadata: %s", clean_path.c_str());
  return VXCORE_ERR_NOT_FOUND;
}

VxCoreError BundledFolderManager::ListExternalNodes(const std::string &folder_path,
                                                    FolderContents &out_contents) {
  const auto clean_path = GetCleanRelativePath(folder_path);

  // Clear output
  out_contents.files.clear();
  out_contents.folders.clear();

  // Get folder config (indexed items)
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_path, &config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("ListExternalNodes: Failed to get folder config: path=%s, error=%d",
                     clean_path.c_str(), error);
    return error;
  }

  // Build sets of indexed items for fast lookup
  std::set<std::string> indexed_files;
  std::set<std::string> indexed_folders;
  for (const auto &file : config->files) {
    indexed_files.insert(file.name);
  }
  for (const auto &folder_name : config->folders) {
    indexed_folders.insert(folder_name);
  }

  // Get filesystem content path
  std::string content_path = GetContentPath(clean_path);
  fs::path content_fs_path = PathFromUtf8(content_path);
  if (!fs::exists(content_fs_path)) {
    VXCORE_LOG_WARN("ListExternalNodes: Content path does not exist: %s", content_path.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  // Check if assets/attachments folders should be skipped (only if single name)
  const NotebookConfig &nb_config = notebook_->GetConfig();
  const bool need_check_assets_folder = IsSingleName(nb_config.assets_folder);

  const bool is_root = clean_path.empty() || clean_path == ".";

  // Scan filesystem and find unindexed items
  try {
    for (const auto &entry : fs::directory_iterator(content_fs_path)) {
      std::string entry_name = PathToUtf8(entry.path().filename());
      if (notebook_->IsHeadless() &&
          !notebook_->IsHeadlessPathVisible(ConcatenatePaths(clean_path, entry_name)))
        continue;

      // Skip hidden files/folders (starting with '.')
      if (entry_name.empty() || entry_name[0] == '.') {
        continue;
      }

      // Skip metadata folder (only at root)
      if (is_root && entry_name == BundledNotebook::kMetadataFolderName) {
        continue;
      }

      // Skip assets folder (attachments are now stored in assets folder)
      if (need_check_assets_folder && entry_name == nb_config.assets_folder) {
        continue;
      }

      // Skip legacy VNote metadata directories at any level
      if (entry.is_directory() && (entry_name == "vx_images" || entry_name == "vx_attachments" ||
                                   entry_name == "_v_images" || entry_name == "_v_attachments")) {
        continue;
      }

      // Skip entries matching notebook ignore patterns.
      if (!nb_config.ignored.empty() && MatchesPatterns(entry_name, nb_config.ignored)) {
        continue;
      }

      if (entry.is_directory()) {
        // Check if folder is NOT indexed
        if (indexed_folders.find(entry_name) == indexed_folders.end()) {
          // External folder - create a minimal FolderRecord
          FolderRecord record;
          record.name = entry_name;
          // No ID since it's not indexed
          out_contents.folders.push_back(record);
        }
      } else if (entry.is_regular_file()) {
        // Check if file is NOT indexed
        if (indexed_files.find(entry_name) == indexed_files.end()) {
          // External file - create a minimal FileRecord
          FileRecord record;
          record.name = entry_name;
          // No ID since it's not indexed
          out_contents.files.push_back(record);
        }
      }
    }
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("ListExternalNodes: Failed to iterate directory: %s", e.what());
    return VXCORE_ERR_IO;
  }

  return VXCORE_OK;
}

VxCoreError BundledFolderManager::GetFileAttachments(const std::string &file_path,
                                                     std::string &out_attachments_json) {
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  nlohmann::json attachments_json = file->attachments;
  out_attachments_json = attachments_json.dump();

  return VXCORE_OK;
}

VxCoreError BundledFolderManager::SaveFileAttachmentsAtomic(
    const std::string &folder_path, const std::string &file_name,
    const std::vector<std::string> &attachments) {
  // Never publish speculative state into the cache. Read and edit the disk JSON
  // so unrelated records (including unknown fields) survive this replacement.
  InvalidateCache(folder_path);
  const auto path = PathFromUtf8(GetConfigPath(folder_path));
  std::string bytes;
  auto error = ImportReadBytes(path, bytes, static_cast<size_t>(-1));
  if (error != VXCORE_OK) return error;
  try {
    auto json = nlohmann::json::parse(bytes);
    auto config = FolderConfig::FromJson(json);
    auto *file = FindFileRecord(config, file_name);
    if (!file) return VXCORE_ERR_NOT_FOUND;
    bool changed = false;
    const auto now = GetCurrentTimestampMillis();
    for (auto &entry : json["files"]) {
      if (entry.value("name", std::string()) != file_name) continue;
      entry["attachments"] = attachments;
      entry["modifiedUtc"] = now;
      changed = true;
      break;
    }
    if (!changed) return VXCORE_ERR_INVALID_STATE;
    json["modifiedUtc"] = now;
    const auto after = json.dump(2);
    const auto published = ImportWriteAtomic(path, after);
    // A rename/flush error can be post-publication. Repair only what a binary
    // readback actually shows; subsequent getters reload that same disk truth.
    error = ImportReadBytes(path, bytes, static_cast<size_t>(-1));
    if (error != VXCORE_OK) return published == VXCORE_OK ? error : published;
    config = FolderConfig::FromJson(nlohmann::json::parse(bytes));
    file = FindFileRecord(config, file_name);
    if (!file) return VXCORE_ERR_INVALID_STATE;
    auto *store = notebook_->GetMetadataStore();
    if (!store || !store->BeginTransaction()) return VXCORE_ERR_DATABASE;
    const bool stored =
        store->UpdateFolder(config.id, config.name, config.modified_utc, config.metadata.dump()) &&
        store->CreateFile(ToStoreFileRecord(*file, config.id)) &&
        store->SetFileTags(file->id, file->tags) &&
        store->SetFileAttachments(file->id, file->attachments);
    if (!stored || !store->CommitTransaction())
      return store->RollbackTransaction() ? VXCORE_ERR_DATABASE : VXCORE_ERR_INVALID_STATE;
    CacheConfig(folder_path, std::make_unique<FolderConfig>(std::move(config)));
    if (published != VXCORE_OK) return published;
    if (bytes != after) return VXCORE_ERR_INVALID_STATE;
    EmitEvent(events::kFolderConfigChanged,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", folder_path}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::UpdateFileAttachments(const std::string &file_path,
                                                        const std::string &attachments_json) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    nlohmann::json attachments = nlohmann::json::parse(attachments_json);
    if (!attachments.is_array()) {
      return VXCORE_ERR_JSON_PARSE;
    }

    std::vector<std::string> new_attachments = attachments.get<std::vector<std::string>>();
    if (!FileRecord::NormalizeAttachments(new_attachments, file->id)) {
      return VXCORE_ERR_INVALID_PARAM;
    }

    error = SaveFileAttachmentsAtomic(folder_path, file_name, new_attachments);
    if (error != VXCORE_OK) return error;

    EmitEvent(events::kFileAttachmentsReplaced, {{kJsonKeyNotebookId, notebook_->GetId()},
                                                 {"path", clean_file_path},
                                                 {"attachments", new_attachments}});
    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  }
}

VxCoreError BundledFolderManager::AddFileAttachment(const std::string &file_path,
                                                    const std::string &attachment) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }
  std::string name = attachment;
  if (!FileRecord::NormalizeAttachmentName(name, file->id)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Deduplication: check if attachment already exists
  auto it = std::find(file->attachments.begin(), file->attachments.end(), name);
  if (it != file->attachments.end()) {
    // Already exists, nothing to do
    return VXCORE_OK;
  }

  auto attachments = file->attachments;
  attachments.push_back(name);
  error = SaveFileAttachmentsAtomic(folder_path, file_name, attachments);
  if (error != VXCORE_OK) return error;

  EmitEvent(
      events::kFileAttached,
      {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}, {"attachment", name}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::DeleteFileAttachment(const std::string &file_path,
                                                       const std::string &attachment) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  const auto clean_file_path = GetCleanRelativePath(file_path);

  const auto [folder_path, file_name] = SplitPath(clean_file_path);
  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  FileRecord *file = FindFileRecord(*config, file_name);
  if (!file) {
    return VXCORE_ERR_NOT_FOUND;
  }
  std::string name = attachment;
  if (!FileRecord::NormalizeAttachmentName(name, file->id)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Find and remove the attachment
  auto it = std::find(file->attachments.begin(), file->attachments.end(), name);
  if (it == file->attachments.end()) {
    // Not found, nothing to do
    return VXCORE_OK;
  }

  auto attachments = file->attachments;
  attachments.erase(attachments.begin() + std::distance(file->attachments.begin(), it));
  error = SaveFileAttachmentsAtomic(folder_path, file_name, attachments);
  if (error != VXCORE_OK) return error;

  EmitEvent(
      events::kFileDetached,
      {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", clean_file_path}, {"attachment", name}});
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::SetChildrenOrder(const std::string &folder_path,
                                                   const std::string &ordered_json) {
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }

  // Parse the JSON payload. Empty / malformed / non-object → invalid param.
  nlohmann::json payload;
  try {
    payload = nlohmann::json::parse(ordered_json);
  } catch (const std::exception &e) {
    VXCORE_LOG_WARN("SetChildrenOrder: failed to parse ordered_json: %s", e.what());
    return VXCORE_ERR_INVALID_PARAM;
  }
  if (!payload.is_object()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const bool has_folders = payload.contains("folders");
  const bool has_files = payload.contains("files");
  if (!has_folders && !has_files) {
    // Nothing to do; treat as a clean no-op (no write, no event).
    return VXCORE_OK;
  }

  std::vector<std::string> new_folders;
  std::vector<std::string> new_files;
  try {
    if (has_folders) {
      if (!payload["folders"].is_array()) {
        return VXCORE_ERR_INVALID_PARAM;
      }
      new_folders = payload["folders"].get<std::vector<std::string>>();
    }
    if (has_files) {
      if (!payload["files"].is_array()) {
        return VXCORE_ERR_INVALID_PARAM;
      }
      new_files = payload["files"].get<std::vector<std::string>>();
    }
  } catch (const std::exception &e) {
    VXCORE_LOG_WARN("SetChildrenOrder: folders/files entries must be strings: %s", e.what());
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto clean_folder_path = GetCleanRelativePath(folder_path);

  FolderConfig *config = nullptr;
  VxCoreError error = GetFolderConfig(clean_folder_path, &config);
  if (error != VXCORE_OK) {
    return error;
  }

  // Permutation check (per sub-array if present) — multiset comparison so
  // duplicate names would be detected too (though folder/file names are
  // unique within a folder by construction). Mismatch leaves disk untouched.
  if (has_folders) {
    std::vector<std::string> current = config->folders;
    std::vector<std::string> submitted = new_folders;
    if (current.size() != submitted.size()) {
      VXCORE_LOG_WARN("SetChildrenOrder: folders length mismatch (current=%zu, submitted=%zu)",
                      current.size(), submitted.size());
      return VXCORE_ERR_PERMUTATION_MISMATCH;
    }
    std::sort(current.begin(), current.end());
    std::sort(submitted.begin(), submitted.end());
    if (current != submitted) {
      VXCORE_LOG_WARN("SetChildrenOrder: folders is not a permutation of existing children");
      return VXCORE_ERR_PERMUTATION_MISMATCH;
    }
  }
  if (has_files) {
    std::vector<std::string> current;
    current.reserve(config->files.size());
    for (const auto &file : config->files) {
      current.push_back(file.name);
    }
    std::vector<std::string> submitted = new_files;
    if (current.size() != submitted.size()) {
      VXCORE_LOG_WARN("SetChildrenOrder: files length mismatch (current=%zu, submitted=%zu)",
                      current.size(), submitted.size());
      return VXCORE_ERR_PERMUTATION_MISMATCH;
    }
    std::sort(current.begin(), current.end());
    std::sort(submitted.begin(), submitted.end());
    if (current != submitted) {
      VXCORE_LOG_WARN("SetChildrenOrder: files is not a permutation of existing children");
      return VXCORE_ERR_PERMUTATION_MISMATCH;
    }
  }

  // No-op detection: every present sub-array already matches current order.
  bool folders_unchanged = true;
  bool files_unchanged = true;
  if (has_folders) {
    folders_unchanged = (new_folders == config->folders);
  }
  if (has_files) {
    if (config->files.size() != new_files.size()) {
      files_unchanged = false;
    } else {
      for (size_t i = 0; i < new_files.size(); ++i) {
        if (config->files[i].name != new_files[i]) {
          files_unchanged = false;
          break;
        }
      }
    }
  }
  if (folders_unchanged && files_unchanged) {
    // No write, no event — disk truly untouched.
    return VXCORE_OK;
  }

  // Reorder in-place via vector reassignment (NOT push_back).
  if (has_folders && !folders_unchanged) {
    config->folders = new_folders;
  }
  if (has_files && !files_unchanged) {
    std::vector<FileRecord> reordered;
    reordered.reserve(new_files.size());
    for (const auto &name : new_files) {
      FileRecord *rec = FindFileRecord(*config, name);
      if (!rec) {
        // Should be unreachable: permutation check above guarantees presence.
        VXCORE_LOG_ERROR("SetChildrenOrder: missing FileRecord for permuted name=%s", name.c_str());
        return VXCORE_ERR_PERMUTATION_MISMATCH;
      }
      reordered.push_back(*rec);
    }
    config->files = std::move(reordered);
  }
  config->modified_utc = GetCurrentTimestampMillis();

  // Persist via the canonical save path (fires folder.config_changed for
  // auto-sync wakeup) and then emit our dedicated structural event.
  error = SaveFolderConfig(clean_folder_path, *config);
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("SetChildrenOrder: SaveFolderConfig failed: error=%d", error);
    return error;
  }

  nlohmann::json event_payload = {
      {kJsonKeyNotebookId, notebook_->GetId()},
      {"path", clean_folder_path},
  };
  if (has_folders && !folders_unchanged) {
    event_payload["folders"] = new_folders;
  }
  if (has_files && !files_unchanged) {
    event_payload["files"] = new_files;
  }
  EmitEvent(events::kFolderChildrenReordered, event_payload);
  return VXCORE_OK;
}

bool BundledFolderManager::FileContentExistsOnDisk(const std::string &relative_path) const {
  const std::string content_path = GetContentPath(relative_path);
  return IsRegularFile(content_path);
}

bool BundledFolderManager::FolderContentExistsOnDisk(const std::string &relative_path) const {
  const std::string content_path = GetContentPath(relative_path);
  return IsDirectory(content_path);
}

bool BundledFolderManager::NodeContentExistsOnDisk(const std::string &relative_path,
                                                   bool is_folder) const {
  return is_folder ? FolderContentExistsOnDisk(relative_path)
                   : FileContentExistsOnDisk(relative_path);
}

namespace {

using EncryptionJson = nlohmann::json;
constexpr size_t kEncryptionJournalLimit = 64 * 1024 * 1024;

bool EncryptionExactKeys(const EncryptionJson &value, std::initializer_list<const char *> keys) {
  if (!value.is_object() || value.size() != keys.size()) {
    return false;
  }
  for (const auto *key : keys) {
    if (!value.contains(key)) {
      return false;
    }
  }
  return true;
}

bool ParseEncryptionJson(const std::string &bytes, EncryptionJson &out) {
  if (bytes.size() > kEncryptionJournalLimit) {
    return false;
  }
  bool duplicate = false;
  std::vector<std::set<std::string>> objects;
  out = EncryptionJson::parse(
      bytes,
      [&](int, EncryptionJson::parse_event_t event, EncryptionJson &value) {
        if (event == EncryptionJson::parse_event_t::object_start) {
          objects.emplace_back();
        } else if (event == EncryptionJson::parse_event_t::key) {
          if (objects.empty() || !objects.back().insert(value.get<std::string>()).second) {
            duplicate = true;
          }
        } else if (event == EncryptionJson::parse_event_t::object_end) {
          objects.pop_back();
        }
        return true;
      },
      false);
  return !duplicate && !out.is_discarded() && out.is_object();
}

std::string EncryptionHex(const EncryptedNote::Fingerprint &hash) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result(64, '0');
  for (size_t i = 0; i < hash.size(); ++i) {
    result[2 * i] = digits[hash[i] >> 4];
    result[2 * i + 1] = digits[hash[i] & 15];
  }
  return result;
}

bool EncryptionValidHash(const std::string &value) {
  return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

VxCoreError EncryptionReadConfigBytes(const fs::path &path, std::string &out) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) return VXCORE_ERR_IO;
  const auto size = input.tellg();
  if (size < 0) return VXCORE_ERR_IO;
  out.resize(static_cast<size_t>(size));
  input.seekg(0);
  if (!out.empty()) input.read(&out[0], static_cast<std::streamsize>(out.size()));
  if (!input || input.peek() != std::char_traits<char>::eof() || input.bad()) {
    out.clear();
    return VXCORE_ERR_IO;
  }
  return VXCORE_OK;
}

VxCoreError EncryptionHashFile(const fs::path &path, std::string &out) {
  EncryptedNote::Fingerprint hash;
  const auto error = EncryptedNote::FingerprintObject(path, hash);
  if (error == VXCORE_OK) {
    out = EncryptionHex(hash);
  }
  return error;
}

std::string EncryptionHashBytes(const std::string &bytes) {
  EncryptedNote::Fingerprint hash;
  if (EncryptedNote::FingerprintBytes(bytes.data(), bytes.size(), hash) != VXCORE_OK) {
    return {};
  }
  return EncryptionHex(hash);
}

bool EncryptionRelativePath(const std::string &value, bool root_allowed = false) {
  if (value.empty() || value.find('\0') != std::string::npos ||
      value.find('\\') != std::string::npos || value.find(':') != std::string::npos) {
    return false;
  }
  const auto path = PathFromUtf8(value);
  if (path.empty() || path.is_absolute() || path.has_root_name() || path.has_root_directory()) {
    return false;
  }
  if (value == ".") {
    return root_allowed;
  }
  for (const auto &part : path) {
    if (part == "." || part == ".." || part.empty()) {
      return false;
    }
  }
  return PathToGenericUtf8(path.lexically_normal()) == value;
}

// Aliases above the notebook are allowed, but the root and every descendant
// must be link-free. External paths (configured recycle destinations) retain
// filesystem-root-to-leaf inspection, including Windows junction/reparse checks.
VxCoreError EncryptionSafePath(const fs::path &notebook_root, const fs::path &path,
                               bool allow_missing = false) {
  if (notebook_root.empty() || !notebook_root.is_absolute() || path.empty() ||
      !path.is_absolute()) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  // Reject traversal before normalization or an early missing-descendant success.
  for (const auto *input : {&notebook_root, &path}) {
    for (const auto &part : *input) {
      if (part == "..") return VXCORE_ERR_INVALID_PARAM;
    }
  }
  auto root = notebook_root.lexically_normal();
  if (root.filename().empty() && root != root.root_path()) root = root.parent_path();
  const auto candidate = path.lexically_normal();
  const auto mismatch = std::mismatch(root.begin(), root.end(), candidate.begin(), candidate.end());
  const bool within = mismatch.first == root.end();
  const auto inspect = [](const fs::path &current, bool require_directory) -> VxCoreError {
    std::error_code ec;
    const auto status = fs::symlink_status(current, ec);
    if (ec == std::errc::no_such_file_or_directory ||
        (!ec && status.type() == fs::file_type::not_found)) {
      return VXCORE_ERR_NODE_NOT_EXISTS;
    }
    if (ec) return VXCORE_ERR_IO;
    if (fs::is_symlink(status)) return VXCORE_ERR_INVALID_PARAM;
    const auto reparse = CheckReparsePoint(PathToUtf8(current));
    if (reparse != ReparseState::kNo) {
      return reparse == ReparseState::kYes ? VXCORE_ERR_INVALID_PARAM : VXCORE_ERR_IO;
    }
    if (require_directory && !fs::is_directory(status)) return VXCORE_ERR_INVALID_PARAM;
    return VXCORE_OK;
  };
  const auto root_error = inspect(root, true);
  if (root_error != VXCORE_OK) return root_error;
  fs::path current = within ? root : candidate.root_path();
  const auto suffix = within ? candidate.lexically_relative(root) : candidate.relative_path();
  for (const auto &part : suffix) {
    if (part == "." || part.empty()) continue;
    current /= part;
    const auto error = inspect(current, false);
    if (error == VXCORE_ERR_NODE_NOT_EXISTS) {
      return allow_missing ? VXCORE_OK : error;
    }
    if (error != VXCORE_OK) return error;
  }
  return VXCORE_OK;
}

bool EncryptionExists(const fs::path &path, bool &exists) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) {
    exists = false;
    return true;
  }
  exists = fs::exists(status);
  return !ec;
}

bool EncryptionMatches(const fs::path &notebook_root, const fs::path &path,
                       const std::string &hash) {
  if (!EncryptionValidHash(hash) || EncryptionSafePath(notebook_root, path) != VXCORE_OK) {
    return false;
  }
  std::error_code ec;
  if (!fs::is_regular_file(path, ec) || ec) {
    return false;
  }
  std::string actual;
  return EncryptionHashFile(path, actual) == VXCORE_OK && actual == hash;
}

#ifndef _WIN32
bool EncryptionFlushDirectory(const fs::path &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    return false;
  }
  const bool flushed = ::fsync(fd) == 0;
  const bool closed = ::close(fd) == 0;
  return flushed && closed;
}

bool EncryptionFlushAncestors(fs::path directory, const fs::path &root) {
  for (;;) {
    if (!EncryptionFlushDirectory(directory)) {
      return false;
    }
    if (directory.lexically_normal() == root.lexically_normal()) {
      return true;
    }
    const auto parent = directory.parent_path();
    if (parent == directory || parent.empty()) {
      return false;
    }
    directory = parent;
  }
}
#endif

// Only owned transaction staging (ciphertext or explicitly authorized plaintext)
// is removed here. Live sources are cleaned up as hash-checked regular files.
bool EncryptionRemoveStaging(const fs::path &notebook_root, const fs::path &directory) {
  if (EncryptionSafePath(notebook_root, directory) != VXCORE_OK) {
    return false;
  }
  std::error_code ec;
  std::vector<fs::path> children;
  for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
    if (EncryptionSafePath(notebook_root, it->path()) != VXCORE_OK || !it->is_regular_file(ec) ||
        ec) {
      return false;
    }
    if (it->path().filename() != fs::path("journal.json")) {
      children.push_back(it->path());
    }
  }
  if (ec) {
    return false;
  }
  for (const auto &child : children) {
    fs::remove(child, ec);
    if (ec) {
      return false;
    }
  }
  fs::remove(directory / "journal.json", ec);
  if (ec) {
    return false;
  }
#ifndef _WIN32
  if (!EncryptionFlushDirectory(directory)) {
    return false;
  }
#endif
  fs::remove(directory, ec);
#ifndef _WIN32
  if (!ec && !EncryptionFlushDirectory(directory.parent_path())) {
    return false;
  }
#endif
  return !ec;
}

VxCoreError CopyTransactionFile(const fs::path &notebook_root, const fs::path &source,
                                const fs::path &destination) {
  if (EncryptionSafePath(notebook_root, source) != VXCORE_OK ||
      EncryptionSafePath(notebook_root, destination, true) != VXCORE_OK) {
    return VXCORE_ERR_IO;
  }
  std::error_code ec;
  fs::create_directories(destination.parent_path(), ec);
  if (ec) {
    return VXCORE_ERR_IO;
  }
  std::ifstream input(source, std::ios::binary);
  if (!input) {
    return VXCORE_ERR_IO;
  }
  AtomicFileWriter writer(destination);
  auto error = writer.Open();
  std::array<char, EncryptedNote::kRecordBytes> bytes;
  while (error == VXCORE_OK) {
    input.read(bytes.data(), bytes.size());
    if (input.bad() || (input.fail() && !input.eof())) {
      return VXCORE_ERR_IO;
    }
    error = writer.Write(bytes.data(), static_cast<size_t>(input.gcount()));
    if (input.eof()) {
      return error == VXCORE_OK ? writer.Commit() : error;
    }
  }
  return error;
}

// The source was flushed by AtomicFileWriter inside the owned transaction directory.
// Never publish plaintext using a replacing rename/copy, even after an absence check.
VxCoreError PublishPlaintextTransactionFile(const fs::path &notebook_root, const fs::path &source,
                                            const fs::path &destination) {
  if (EncryptionSafePath(notebook_root, source) != VXCORE_OK ||
      EncryptionSafePath(notebook_root, destination, true) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(notebook_root), PathToUtf8(source), false) ||
      !IsPathWithin(PathToUtf8(notebook_root), PathToUtf8(destination), false)) {
    return VXCORE_ERR_IO;
  }
  std::error_code ec;
  if (!fs::is_regular_file(source, ec) || ec) {
    return VXCORE_ERR_IO;
  }
#ifdef _WIN32
  if (!MoveFileExW(source.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
    const auto error = GetLastError();
    return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ? VXCORE_ERR_ALREADY_EXISTS
                                                                       : VXCORE_ERR_IO;
  }
#else
  // Keep the flushed staging link until committed cleanup. No replacing fallback.
  fs::create_hard_link(source, destination, ec);
  if (ec) {
    return ec == std::errc::file_exists ? VXCORE_ERR_ALREADY_EXISTS : VXCORE_ERR_IO;
  }
  if (!EncryptionFlushAncestors(destination.parent_path(), notebook_root)) {
    return VXCORE_ERR_IO;
  }
#endif
  return VXCORE_OK;
}

struct EncryptionPlaintext final {
  EncryptionJson manifest;
  std::vector<uint8_t> body;
  ~EncryptionPlaintext() {
    EncryptedNote::WipeJson(manifest);
    EncryptedNote::WipeBytes(body);
  }
};

// Conversion changes one hash-checked parent config, not the notebook's identity namespace.
// Reject local duplicates and foreign cached owners without loading unrelated folder configs.
bool EncryptionOwnsNoteIdentity(Notebook &notebook, const FolderConfig &config,
                                const std::string &parent_path, const std::string &file_id,
                                const std::string &source_name, const std::string &target_name,
                                int expected_count) {
  if (config.id == file_id ||
      std::count_if(config.files.begin(), config.files.end(),
                    [&](const FileRecord &file) { return file.id == file_id; }) != expected_count) {
    return false;
  }
  if (auto *store = notebook.GetMetadataStore()) {
    if (store->GetFolder(file_id) || store->GetFile(config.id)) return false;
    if (store->GetFolder(config.id)) {
      const auto stored_path = store->GetFolderPath(config.id);
      const auto expected_path = parent_path.empty() ? "." : CleanPath(parent_path);
      if ((stored_path.empty() ? "." : CleanPath(stored_path)) != expected_path) return false;
    }
    if (const auto file = store->GetFile(file_id)) {
      if (expected_count == 0 || file->folder_id != config.id ||
          (file->name != source_name && file->name != target_name))
        return false;
    }
  }
  return true;
}

// No config copies or attachment names are journaled. Rebuild the exact
// postcondition from the still-live, hash-checked precondition config.
bool EncryptionTransformConfig(FolderConfig &config, const EncryptionJson &journal) {
  const std::string source = journal.at("sourcePath").get<std::string>();
  const std::string target = journal.at("targetPath").get<std::string>();
  const std::string id = journal.at("fileId").get<std::string>();
  const auto modified = journal.at("modifiedUtc").get<int64_t>();
  const bool unprotect = journal.value("operation", std::string()) == "unprotect";
  if (unprotect && (source.empty() || std::find(config.folders.begin(), config.folders.end(),
                                                PathFilename(target)) != config.folders.end())) {
    return false;
  }
  FileRecord *record = nullptr;
  for (auto &file : config.files) {
    if (file.name == PathFilename(target) ||
        (file.id == id && (source.empty() || (unprotect && file.name != PathFilename(source))))) {
      return false;
    }
    if (!source.empty() && file.name == PathFilename(source)) {
      if (record || file.id != id ||
          file.CheckProtectionMetadata() !=
              (unprotect ? VXCORE_ERR_ENCRYPTION_LOCKED : VXCORE_OK) ||
          (unprotect && file.metadata.at(kJsonKeyEditorType) != journal.at("editorType"))) {
        return false;
      }
      record = &file;
    }
  }
  if (source.empty()) {
    config.files.emplace_back();
    record = &config.files.back();
    record->id = id;
    record->created_utc = modified;
    record->metadata = EncryptionJson::object();
  }
  if (!record || !record->metadata.is_object()) {
    return false;
  }
  record->name = PathFilename(target);
  record->modified_utc = modified;
  if (unprotect) {
    record->metadata.erase(kJsonKeyEncrypted);
    record->metadata.erase(kJsonKeyEditorType);
    if (record->CheckProtectionMetadata() != VXCORE_OK) {
      return false;
    }
  } else {
    // The existing journal before-image restores links on rollback. Successful
    // protect and completion recovery erase only this reserved plaintext member.
    record->metadata.erase(kJsonKeyLinks);
    record->metadata[kJsonKeyEncrypted] = true;
    record->metadata[kJsonKeyEditorType] = journal.at("editorType");
  }
  config.modified_utc = modified;
  return true;
}

// Exclusive same-filesystem relocation, including rollback. Never replace an
// occupied destination and never fall back to copying then deleting a body.
VxCoreError MoveTrashFile(const fs::path &source, const fs::path &destination, bool &moved,
                          bool &residue) {
  moved = false;
  residue = false;
#ifdef _WIN32
  if (!MoveFileExW(source.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
    const auto error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
      return VXCORE_ERR_ALREADY_EXISTS;
    return error == ERROR_NOT_SAME_DEVICE ? VXCORE_ERR_UNSUPPORTED : VXCORE_ERR_IO;
  }
  moved = true;
#else
  std::error_code ec;
  fs::create_hard_link(source, destination, ec);
  if (ec) {
    if (ec == std::errc::file_exists) return VXCORE_ERR_ALREADY_EXISTS;
    return ec == std::errc::cross_device_link ? VXCORE_ERR_UNSUPPORTED : VXCORE_ERR_IO;
  }
  residue = true;
  if (!EncryptionFlushDirectory(destination.parent_path()) || ::unlink(source.c_str()) != 0) {
    // Source is still live. Removing our additional link cannot destroy its bytes.
    if (::unlink(destination.c_str()) == 0) residue = false;
    return VXCORE_ERR_IO;
  }
  moved = true;
  residue = false;
  if (!EncryptionFlushDirectory(source.parent_path())) return VXCORE_ERR_IO;
#endif
  return VXCORE_OK;
}

}  // namespace

VxCoreError BundledFolderManager::TrashFile(const std::string &file_path, bool &out_trashed,
                                            bool &out_recovery_required) {
  out_trashed = false;
  out_recovery_required = false;
  if (!notebook_) return VXCORE_ERR_INVALID_STATE;
  auto error = notebook_->CheckWritable();
  if (error != VXCORE_OK) return error;
  if (file_path == ".") return VXCORE_ERR_UNSUPPORTED;
  if (!EncryptionRelativePath(file_path)) return VXCORE_ERR_INVALID_PARAM;

  try {
    const auto root = PathFromUtf8(notebook_->GetRootFolder());
    const auto source = root / PathFromUtf8(file_path);
    for (const auto &part : PathFromUtf8(file_path)) {
      const auto name = PathToUtf8(part);
      if (name.back() == '.' || name.back() == ' ' ||
          name.find_first_of("<>\"|?*") != std::string::npos)
        return VXCORE_ERR_INVALID_PARAM;
    }
    if ((error = EncryptionSafePath(root, source)) != VXCORE_OK) return error;
    std::error_code ec;
    if (fs::is_directory(source, ec)) return VXCORE_ERR_UNSUPPORTED;
    if (ec || !fs::is_regular_file(source, ec) || ec) return VXCORE_ERR_IO;
    const auto source_permissions = fs::status(source, ec).permissions();
    if (ec) return VXCORE_ERR_IO;
    if ((source_permissions & (fs::perms::owner_write | fs::perms::group_write |
                               fs::perms::others_write)) == fs::perms::none)
      return VXCORE_ERR_PERMISSION_DENIED;

    const auto [parent, name] = SplitPath(file_path);
    const auto config_path = PathFromUtf8(GetConfigPath(parent));
    if ((error = EncryptionSafePath(root, config_path)) != VXCORE_OK) return error;
    std::string before;
    if ((error = ReadFile(config_path, before)) != VXCORE_OK) return error;
    auto json = nlohmann::json::parse(before);
    if (!json.is_object() || !json.contains(kJsonKeyFiles) || !json[kJsonKeyFiles].is_array())
      return VXCORE_ERR_INVALID_STATE;
    const auto config = FolderConfig::FromJson(json);
    const auto it = std::find_if(config.files.begin(), config.files.end(),
                                 [&](const FileRecord &file) { return file.name == name; });
    if (it == config.files.end()) return VXCORE_ERR_NOT_FOUND;
    if (it->CheckProtectionMetadata() != VXCORE_OK) return VXCORE_ERR_UNSUPPORTED;
    if (config.id.empty() || it->id.empty() ||
        std::count_if(config.files.begin(), config.files.end(),
                      [&](const FileRecord &file) { return file.name == name; }) != 1 ||
        !EncryptionOwnsNoteIdentity(*notebook_, config, parent, it->id, name, name, 1))
      return VXCORE_ERR_INVALID_STATE;
    std::string prefix;
    if ((error = ReadFileHead(source, 8, prefix)) != VXCORE_OK) return error;
    if (prefix.compare(0, 7, "VNOTEE1") == 0) return VXCORE_ERR_UNSUPPORTED;

    // Read the authoritative config directly: GetFolderConfig can lazily repair
    // the store, which is forbidden on a rejected strict-trash request.
    auto *store = notebook_->GetMetadataStore();
    if (!store || !store->IsOpen()) return VXCORE_ERR_INVALID_STATE;
    for (const auto &part : PathFromUtf8(notebook_->GetConfig().recycle_bin_folder)) {
      if (part == "..") return VXCORE_ERR_INVALID_PARAM;
    }
    const auto recycle = PathFromUtf8(GetRecycleBinPath());
    if (notebook_->GetConfig().recycle_bin_folder.empty() || recycle == root ||
        IsPathWithin(PathToUtf8(source), PathToUtf8(recycle), false))
      return VXCORE_ERR_INVALID_PARAM;
    if ((error = EncryptionSafePath(root, recycle, true)) != VXCORE_OK) return error;
    fs::create_directories(recycle, ec);
    if (ec || EncryptionSafePath(root, recycle) != VXCORE_OK) return VXCORE_ERR_IO;
    const auto directory = recycle / PathFromUtf8(name + ".trash-" + GenerateUUID());
    const auto contents = directory / "contents";
    const auto payload = contents / PathFromUtf8(name);
    const auto manifest_path = directory / "vx_trash.json";
    const auto index = static_cast<size_t>(std::distance(config.files.begin(), it));
    const nlohmann::json manifest = {{"version", 1},
                                     {"notebookId", notebook_->GetId()},
                                     {"parentPath", parent},
                                     {"parentId", config.id},
                                     {"file", json[kJsonKeyFiles][index]}};
    json[kJsonKeyFiles].erase(index);
    json[kJsonKeyModifiedUtc] = GetCurrentTimestampMillis();
    const auto after = json.dump(2);
    const nlohmann::json file_event = {{kJsonKeyNotebookId, notebook_->GetId()},
                                       {"path", file_path}};
    const nlohmann::json config_event = {{kJsonKeyNotebookId, notebook_->GetId()},
                                         {"path", parent}};
    if (!fs::create_directory(directory, ec) || ec) return VXCORE_ERR_ALREADY_EXISTS;

    bool moved = false;
    bool residue = false;
    bool published = false;
    bool transaction = false;
    auto cleanup = [&]() {
      // Only our journal and empty directory, never any note body or unknown file.
      if (EncryptionSafePath(root, directory) != VXCORE_OK) return;
      std::error_code cleanup_ec;
      fs::remove(manifest_path, cleanup_ec);
      fs::remove(contents, cleanup_ec);
      fs::remove(directory, cleanup_ec);
    };
    auto rollback = [&](VxCoreError failure) {
      bool reconciled = true;
      if (transaction) {
        reconciled = store->RollbackTransaction();
        transaction = false;
      }
      if (published) {
        std::string current;
        if (EncryptionSafePath(root, config_path) == VXCORE_OK &&
            ReadFile(config_path, current) == VXCORE_OK && current == after &&
            WriteFileAtomic(config_path, before) == VXCORE_OK) {
          published = false;
        } else {
          reconciled = false;
        }
      }
      if (moved && reconciled) {
        std::string current;
        if (EncryptionSafePath(root, config_path) != VXCORE_OK ||
            ReadFile(config_path, current) != VXCORE_OK || current != before)
          reconciled = false;
      }
      if (moved && reconciled) {
        bool restored = false;
        bool restore_residue = false;
        if (EncryptionSafePath(root, payload) != VXCORE_OK ||
            EncryptionSafePath(root, source, true) != VXCORE_OK ||
            MoveTrashFile(payload, source, restored, restore_residue) != VXCORE_OK) {
          reconciled = false;
        }
        if (restored) moved = false;
        residue = residue || restore_residue;
      }
      out_recovery_required = !reconciled || moved || residue || published;
      if (!out_recovery_required) cleanup();
      if (published) {
        InvalidateCache(parent);
        EmitEvent(events::kFolderConfigChanged, config_event);
      }
      if (moved) {
        EmitEvent(events::kFileDeleted, file_event);
      }
      return failure;
    };
    try {
      if (!fs::create_directory(contents, ec) || ec) return rollback(VXCORE_ERR_IO);
      error = WriteFileAtomic(manifest_path, manifest.dump(2));
      if (error != VXCORE_OK) return rollback(error);
#ifndef _WIN32
      if (!EncryptionFlushDirectory(directory) || !EncryptionFlushDirectory(recycle))
        return rollback(VXCORE_ERR_IO);
#endif
      if (!store->BeginTransaction()) return rollback(VXCORE_ERR_DATABASE);
      transaction = true;
      // Recheck paths and metadata after preparation, before the first note mutation.
      std::string current;
      if (EncryptionSafePath(root, source) != VXCORE_OK ||
          EncryptionSafePath(root, payload, true) != VXCORE_OK ||
          EncryptionSafePath(root, config_path) != VXCORE_OK ||
          ReadFile(config_path, current) != VXCORE_OK || current != before)
        return rollback(VXCORE_ERR_INVALID_STATE);
      error = MoveTrashFile(source, payload, moved, residue);
      if (error != VXCORE_OK) return rollback(error);
      if (!store->DeleteFile(it->id) ||
          (store->GetFolder(config.id) &&
           !store->UpdateFolder(config.id, config.name, json[kJsonKeyModifiedUtc].get<int64_t>(),
                                config.metadata.dump())))
        return rollback(VXCORE_ERR_DATABASE);
      if (EncryptionSafePath(root, config_path) != VXCORE_OK ||
          ReadFile(config_path, current) != VXCORE_OK || current != before)
        return rollback(VXCORE_ERR_INVALID_STATE);
      error = WriteFileAtomic(config_path, after);
      if (error != VXCORE_OK) return rollback(error);
      published = true;
#ifndef _WIN32
      if (!EncryptionFlushDirectory(config_path.parent_path())) return rollback(VXCORE_ERR_IO);
#endif
      if (!store->CommitTransaction()) return rollback(VXCORE_ERR_DATABASE);
      transaction = false;
    } catch (...) {
      // Rollback failures never discard the payload or the identity manifest.
      try {
        return rollback(VXCORE_ERR_IO);
      } catch (...) {
        out_recovery_required = true;
        return VXCORE_ERR_IO;
      }
    }
    InvalidateCache(parent);
    out_trashed = true;
    // A recycle entry's retention age starts now, not at the note's old save time.
    fs::last_write_time(directory, fs::file_time_type::clock::now(), ec);
    EmitEvent(events::kFolderConfigChanged, config_event);
    EmitEvent(events::kFileDeleted, file_event);
    return VXCORE_OK;
  } catch (...) {
    // Once committed, event-publication failure cannot turn trash into no change.
    return out_trashed ? VXCORE_OK : VXCORE_ERR_IO;
  }
}

VxCoreError BundledFolderManager::ProtectNote(const std::string &file_path, const void *body,
                                              size_t body_size, const std::string &source_sha256,
                                              const FileTypesConfig &file_types,
                                              std::string &out_path) {
  out_path.clear();
  if (!EncryptionValidHash(source_sha256)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto path = GetCleanRelativePath(file_path);
  if (!EncryptionRelativePath(path)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto parts = SplitPath(path);
  const auto dot = parts.second.find_last_of('.');
  const auto *type = file_types.GetBySuffix(
      dot == std::string::npos ? parts.second : parts.second.substr(dot + 1));
  const auto editor = type ? ToLowerString(type->name) : std::string();
  if (editor != "markdown" && editor != "text" && editor != "mindmap") {
    return VXCORE_ERR_UNSUPPORTED;
  }
  return CommitEncryptedNote(path, parts.first, parts.second, editor, body, body_size,
                             source_sha256, out_path);
}

VxCoreError BundledFolderManager::UnprotectNote(const std::string &file_path, const void *body,
                                                size_t body_size, const std::string &source_sha256,
                                                const FileTypesConfig &file_types,
                                                std::string &out_path) {
  out_path.clear();
  auto error = notebook_->CheckWritable();
  if (error != VXCORE_OK) return error;
  auto *encryption = notebook_->GetEncryption();
  if (!encryption) return VXCORE_ERR_ENCRYPTION_LOCKED;
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto metadata = PathFromUtf8(notebook_->GetMetadataFolder());
  if ((!body && body_size) || !EncryptionValidHash(source_sha256) || file_path.empty() ||
      file_path.find('\0') != std::string::npos) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto input = PathFromUtf8(file_path);
  for (const auto &part : input) {
    if (part == "..") return VXCORE_ERR_INVALID_PARAM;
  }
  if (input.is_absolute() && !IsPathWithin(PathToUtf8(root), PathToUtf8(input), false)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto source_path = GetCleanRelativePath(file_path);
  if (!EncryptionRelativePath(source_path) || !HasEncryptedSuffix(source_path)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto parts = SplitPath(source_path);
  const auto &parent = parts.first;
  const auto target_path = source_path.substr(0, source_path.size() - 4);
  const auto name = PathFilename(target_path);
  if (!EncryptionRelativePath(target_path) || !IsSingleName(name) || name == "." || name == ".." ||
      HasEncryptedSuffix(name) || name.find(':') != std::string::npos ||
      CleanPath(SplitPath(target_path).first) != parent) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  const auto source = PathFromUtf8(notebook_->GetAbsolutePath(source_path));
  const auto target = PathFromUtf8(notebook_->GetAbsolutePath(target_path));
  const auto backup = PathFromUtf8(PathToUtf8(source) + ".vswp");
  const auto target_backup = PathFromUtf8(PathToUtf8(target) + ".vswp");
  const auto config_path = PathFromUtf8(GetConfigPath(parent));
  if (EncryptionSafePath(root, source) != VXCORE_OK ||
      EncryptionSafePath(root, target, true) != VXCORE_OK ||
      EncryptionSafePath(root, target_backup, true) != VXCORE_OK ||
      EncryptionSafePath(root, config_path) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(source), false) ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(target), false) ||
      IsPathWithin(PathToUtf8(metadata), PathToUtf8(source), true) ||
      IsPathWithin(PathToUtf8(metadata), PathToUtf8(target), true)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  std::error_code ec;
  if (!fs::is_regular_file(source, ec) || ec) return VXCORE_ERR_INVALID_PARAM;
  std::string config_bytes;
  if (EncryptionReadConfigBytes(config_path, config_bytes) != VXCORE_OK) return VXCORE_ERR_IO;
  EncryptionJson config_json;
  if (!ParseEncryptionJson(config_bytes, config_json)) return VXCORE_ERR_ENCRYPTION_FORMAT;
  auto config = FolderConfig::FromJson(config_json);
  auto *record = FindFileRecord(config, parts.second);
  if (!record) return VXCORE_ERR_NOT_FOUND;
  if (record->CheckProtectionMetadata() != VXCORE_ERR_ENCRYPTION_LOCKED ||
      !EncryptedNote::IsCanonicalUuid(record->id)) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  if (std::count_if(config.files.begin(), config.files.end(),
                    [&](const FileRecord &file) { return file.name == parts.second; }) != 1) {
    return VXCORE_ERR_INVALID_STATE;
  }
  const auto file_id = record->id;
  if (!EncryptionOwnsNoteIdentity(*notebook_, config, parent, file_id, parts.second, "", 1)) {
    return VXCORE_ERR_INVALID_STATE;
  }
  bool exists = false;
  for (const auto &destination : {target, target_backup}) {
    if (!EncryptionExists(destination, exists)) return VXCORE_ERR_IO;
    if (exists) return VXCORE_ERR_ALREADY_EXISTS;
  }
  if (FindFileRecord(config, name) ||
      std::find(config.folders.begin(), config.folders.end(), name) != config.folders.end()) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }
  if (!EncryptionMatches(root, source, source_sha256)) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  std::unique_ptr<EncryptionKeySource> key_source;
  error = EncryptionKeySource::Read(source, metadata, key_source);
  if (error != VXCORE_OK) return error;
  const auto &header = *key_source->Header();
  if (header.kind != "note" ||
      (key_source->IsLegacy() && key_source->Envelope().notebook_id != notebook_->GetId())) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  std::shared_ptr<const EncryptedNote::Key> notebook_key;
  EncryptedNote::KeyEnvelope envelope;
  error = encryption->AcquireNotebookKey(notebook_key, &envelope, &header);
  if (error != VXCORE_OK) return error;
  if (!EncryptedNote::SameEnvelope(envelope, key_source->Envelope())) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  EncryptedNote::Key note_key;
  error = EncryptedNote::UnwrapNoteKey(envelope.notebook_id, envelope.notebook_key_id,
                                       *notebook_key, header, note_key);
  if (error != VXCORE_OK) return error;
  EncryptionPlaintext plaintext;
  EncryptedNote::Fingerprint fingerprint;
  error = EncryptedNote::ReadNoteSnapshot(source, header, note_key, plaintext.body,
                                          plaintext.manifest, &fingerprint);
  if (error != VXCORE_OK) return error;
  if (EncryptionHex(fingerprint) != source_sha256) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  const auto editor = plaintext.manifest.at(kJsonKeyEditorType).get<std::string>();
  if (record->metadata.at(kJsonKeyEditorType) != editor) return VXCORE_ERR_ENCRYPTION_FORMAT;
  const auto dot = name.find_last_of('.');
  const auto *type = file_types.GetBySuffix(dot == std::string::npos ? name : name.substr(dot + 1));
  if (!type || ToLowerString(type->name) != editor) return VXCORE_ERR_UNSUPPORTED;

  EncryptionJson preconditions = EncryptionJson::array();
  if (key_source->IsLegacy()) {
    const auto key_path = metadata / "encryption.vne";
    std::string key_hash;
    if ((error = EncryptionHashFile(key_path, key_hash)) != VXCORE_OK) return error;
    // Bind the legacy journal to these exact key-file bytes before revalidation.
    if ((error = key_source->Revalidate()) != VXCORE_OK) return error;
    preconditions.push_back({{"path", PathToGenericUtf8(key_path)}, {"sha256", key_hash}});
  }
  preconditions.push_back({{"path", PathToGenericUtf8(source)}, {"sha256", source_sha256}});
  EncryptionJson cleanup = {{{"path", source_path}, {"sha256", source_sha256}}};
  bool captured_backup = false;
  if (!EncryptionExists(backup, captured_backup)) return VXCORE_ERR_IO;
  if (captured_backup) {
    if (!body) return VXCORE_ERR_INVALID_STATE;
    std::string hash;
    if (EncryptionSafePath(root, backup) != VXCORE_OK) return VXCORE_ERR_INVALID_PARAM;
    if (!fs::is_regular_file(backup, ec) || ec) return VXCORE_ERR_INVALID_PARAM;
    if ((error = EncryptionHashFile(backup, hash)) != VXCORE_OK) return error;
    preconditions.push_back({{"path", PathToGenericUtf8(backup)}, {"sha256", hash}});
    cleanup.push_back({{"path", source_path + ".vswp"}, {"sha256", hash}});
  }
  std::string transaction_id;
  std::string object_id;
  if ((error = EncryptedNote::GenerateIdentity(transaction_id)) != VXCORE_OK ||
      (error = EncryptedNote::GenerateIdentity(object_id)) != VXCORE_OK) {
    return error;
  }
  const auto directory = metadata / "vx_transfer" / "encryption" / PathFromUtf8(transaction_id);
  if (EncryptionSafePath(root, directory, true) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(directory), false)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  EncryptionJson journal = {{"version", key_source->IsLegacy() ? 3 : 4},
                            {"operation", "unprotect"},
                            {"transactionId", transaction_id},
                            {"notebookId", notebook_->GetId()},
                            {"phase", "prepared"},
                            {"parentPath", parent},
                            {"sourcePath", source_path},
                            {"targetPath", target_path},
                            {"fileId", file_id},
                            {"documentId", header.document_id},
                            {"editorType", editor},
                            {"modifiedUtc", GetCurrentTimestampMillis()},
                            {"beforeConfigSha256", EncryptionHashBytes(config_bytes)},
                            {"afterConfigSha256", ""},
                            {"objects", EncryptionJson::array()},
                            {"preconditions", std::move(preconditions)},
                            {"cleanup", std::move(cleanup)}};
  if (!EncryptionTransformConfig(config, journal)) return VXCORE_ERR_INVALID_STATE;
  journal["afterConfigSha256"] = EncryptionHashBytes(config.ToJson().dump(2));
  std::string result = target_path;
  // An override changes only the final bytes, never authentication. Do not copy it.
  if (body) EncryptedNote::WipeBytes(plaintext.body);
  const void *final_body = body ? body : plaintext.body.data();
  const size_t final_size = body ? body_size : plaintext.body.size();
  bool prepared = false;
  bool made_directory = false;
  const auto fail = [&](VxCoreError failure) {
    if (prepared) {
      notebook_->SetEncryptionRecoveryRequired(true);
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    if (made_directory && !EncryptionRemoveStaging(root, directory)) {
      notebook_->SetEncryptionRecoveryRequired(true);
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    return failure;
  };
  try {
    fs::create_directories(directory.parent_path(), ec);
    if (ec || !fs::create_directory(directory, ec) || ec) return VXCORE_ERR_IO;
    made_directory = true;
    const auto staged = directory / PathFromUtf8(object_id + ".plain");
    {
      AtomicFileWriter writer(staged);
      error = writer.Open();
      if (error == VXCORE_OK) error = writer.Write(final_body, final_size);
      if (error == VXCORE_OK) error = writer.Commit();
    }
    if (error != VXCORE_OK) return fail(error);
    std::string hash;
    if ((error = EncryptionHashFile(staged, hash)) != VXCORE_OK) return fail(error);
    journal["objects"].push_back(
        {{"objectId", object_id}, {"kind", "plaintext"}, {"sha256", hash}});
    if ((error = key_source->Revalidate()) != VXCORE_OK) return fail(error);
    if (!EncryptionMatches(root, config_path, journal["beforeConfigSha256"].get<std::string>())) {
      return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    }
    for (const auto &condition : journal["preconditions"]) {
      if (!EncryptionMatches(root, PathFromUtf8(condition["path"].get<std::string>()),
                             condition["sha256"].get<std::string>())) {
        return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
      }
    }
    if (!EncryptionExists(backup, exists) || exists != captured_backup) {
      return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    }
    for (const auto &destination : {target, target_backup}) {
      if (!EncryptionExists(destination, exists)) return fail(VXCORE_ERR_IO);
      if (exists) return fail(VXCORE_ERR_ALREADY_EXISTS);
      if (EncryptionSafePath(root, destination, true) != VXCORE_OK) {
        return fail(VXCORE_ERR_INVALID_PARAM);
      }
    }
#ifndef _WIN32
    for (const auto &dir :
         {directory, directory.parent_path(), metadata / "vx_transfer", metadata}) {
      if (!EncryptionFlushDirectory(dir)) return fail(VXCORE_ERR_IO);
    }
#endif
    error = WriteFileAtomic(directory / "journal.json", journal.dump());
    if (error != VXCORE_OK) {
      bool journal_exists = false;
      prepared = !EncryptionExists(directory / "journal.json", journal_exists) || journal_exists;
      return fail(error);
    }
    prepared = true;
    notebook_->SetEncryptionRecoveryRequired(true);
#ifndef _WIN32
    if (!EncryptionFlushDirectory(directory)) return fail(VXCORE_ERR_IO);
#endif
    if ((error = CompleteEncryptionTransaction(directory, journal)) != VXCORE_OK) {
      return fail(error);
    }
    notebook_->SetEncryptionRecoveryRequired(false);
    out_path = std::move(result);
    try {
      EmitEvent(events::kFolderConfigChanged,
                {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", parent}});
      EmitEvent(events::kFileSaved,
                {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", target_path}});
    } catch (...) {
      VXCORE_LOG_ERROR("Unprotected note committed; mutation listener failed");
    }
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return fail(VXCORE_ERR_OUT_OF_MEMORY);
  } catch (...) {
    return fail(VXCORE_ERR_IO);
  }
}

VxCoreError BundledFolderManager::CreateEncryptedNote(
    const std::string &parent_path, const std::string &name, const std::string &editor_type,
    const void *body, size_t body_size, const FileTypesConfig &file_types, std::string &out_id) {
  out_id.clear();
  const auto dot = name.find_last_of('.');
  const auto *type = file_types.GetBySuffix(dot == std::string::npos ? name : name.substr(dot + 1));
  if (!type || ToLowerString(type->name) != editor_type) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  const auto parent = GetCleanRelativePath(parent_path);
  return CommitEncryptedNote("", parent, name, editor_type, body, body_size, "", out_id);
}

VxCoreError BundledFolderManager::CommitEncryptedNote(
    const std::string &source_path, const std::string &parent_path, const std::string &name,
    const std::string &editor_type, const void *body, size_t body_size,
    const std::string &source_sha256, std::string &out_result) {
  out_result.clear();
  if (notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }
  if ((!body && body_size) || !EncryptionRelativePath(parent_path, true) || !IsSingleName(name) ||
      name == "." || name == ".." || name.find(':') != std::string::npos ||
      name.find('\0') != std::string::npos ||
      (editor_type != "markdown" && editor_type != "text" && editor_type != "mindmap") ||
      PathToUtf8(PathFromUtf8(name).extension()) == ".vne") {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *encryption = notebook_->GetEncryption();
  if (!encryption) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  std::shared_ptr<const EncryptedNote::Key> notebook_key;
  EncryptedNote::KeyEnvelope envelope;
  auto error = encryption->AcquireNotebookKey(notebook_key, &envelope);
  if (error != VXCORE_OK) {
    return error;
  }
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto metadata = PathFromUtf8(notebook_->GetMetadataFolder());
  const auto config_path = PathFromUtf8(GetConfigPath(parent_path));
  const auto target_path = ConcatenatePaths(parent_path, name + ".vne");
  const auto target = PathFromUtf8(notebook_->GetAbsolutePath(target_path));
  if (EncryptionSafePath(root, config_path) != VXCORE_OK ||
      EncryptionSafePath(root, target, true) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(target), false) ||
      IsPathWithin(PathToUtf8(metadata), PathToUtf8(target), true)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  bool exists = false;
  if (!EncryptionExists(target, exists)) {
    return VXCORE_ERR_IO;
  }
  if (exists) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }
  std::string config_bytes;
  if (EncryptionReadConfigBytes(config_path, config_bytes) != VXCORE_OK) {
    return VXCORE_ERR_IO;
  }
  EncryptionJson config_json;
  if (!ParseEncryptionJson(config_bytes, config_json)) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  FolderConfig config = FolderConfig::FromJson(config_json);
  FileRecord *source_record = source_path.empty() ? nullptr : FindFileRecord(config, name);
  if (!source_path.empty() && !source_record) {
    return VXCORE_ERR_NOT_FOUND;
  }
  if (source_record && source_record->CheckProtectionMetadata() != VXCORE_OK) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  std::string file_id = source_record ? source_record->id : std::string();
  if (source_record && !EncryptedNote::IsCanonicalUuid(file_id)) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  if (!source_record && (error = EncryptedNote::GenerateIdentity(file_id)) != VXCORE_OK) {
    return error;
  }
  if (!EncryptionOwnsNoteIdentity(*notebook_, config, parent_path, file_id,
                                  source_record ? name : "", "", source_record ? 1 : 0)) {
    return source_record ? VXCORE_ERR_INVALID_STATE : VXCORE_ERR_ALREADY_EXISTS;
  }
  EncryptionJson preconditions = EncryptionJson::array();
  EncryptionJson cleanup = EncryptionJson::array();
  const auto add_source = [&](const fs::path &path, const std::string &hash, bool remove) {
    std::string relative;
    if (remove) {
      std::error_code ec;
      relative = PathToGenericUtf8(fs::relative(path, root, ec));
      if (ec || !EncryptionRelativePath(relative)) return false;
    }
    preconditions.push_back({{"path", PathToGenericUtf8(path)}, {"sha256", hash}});
    if (remove) {
      cleanup.push_back({{"path", relative}, {"sha256", hash}});
    }
    return true;
  };
  if (source_record) {
    const auto source = PathFromUtf8(notebook_->GetAbsolutePath(source_path));
    const auto &hash = source_sha256;
    if (!EncryptionMatches(root, source, hash)) {
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    }
    if (!add_source(source, hash, true)) return VXCORE_ERR_INVALID_PARAM;
    const auto backup = PathFromUtf8(PathToUtf8(source) + ".vswp");
    if (!EncryptionExists(backup, exists)) {
      return VXCORE_ERR_IO;
    }
    if (exists) {
      std::string backup_hash;
      if (EncryptionSafePath(root, backup) != VXCORE_OK ||
          EncryptionHashFile(backup, backup_hash) != VXCORE_OK) {
        return VXCORE_ERR_IO;
      }
      if (!add_source(backup, backup_hash, true)) return VXCORE_ERR_INVALID_PARAM;
    }
  }
  EncryptionPlaintext plaintext;
  plaintext.manifest = {{kJsonKeyEditorType, editor_type}};
  if ((error = EncryptedNote::ValidateNoteManifest(plaintext.manifest)) != VXCORE_OK) {
    return error;
  }
  std::string transaction_id;
  std::string document_id;
  EncryptedNote::Key note_key;
  if ((error = EncryptedNote::GenerateIdentity(transaction_id)) != VXCORE_OK ||
      (error = EncryptedNote::GenerateIdentity(document_id)) != VXCORE_OK ||
      (error = EncryptedNote::GenerateKey(note_key)) != VXCORE_OK) {
    return error;
  }
  const auto directory = metadata / "vx_transfer" / "encryption" / PathFromUtf8(transaction_id);
  if (EncryptionSafePath(root, directory, true) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(directory), false)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  EncryptionJson journal = {{"version", 4},
                            {"operation", "protect"},
                            {"transactionId", transaction_id},
                            {"notebookId", notebook_->GetId()},
                            {"phase", "prepared"},
                            {"parentPath", parent_path},
                            {"sourcePath", source_path},
                            {"targetPath", target_path},
                            {"fileId", file_id},
                            {"documentId", document_id},
                            {"editorType", editor_type},
                            {"modifiedUtc", GetCurrentTimestampMillis()},
                            {"beforeConfigSha256", EncryptionHashBytes(config_bytes)},
                            {"afterConfigSha256", ""},
                            {"objects", EncryptionJson::array()},
                            {"preconditions", std::move(preconditions)},
                            {"cleanup", std::move(cleanup)}};
  if (!EncryptionTransformConfig(config, journal)) {
    return VXCORE_ERR_INVALID_STATE;
  }
  journal["afterConfigSha256"] = EncryptionHashBytes(config.ToJson().dump(2));
  // Allocate the successful result before publication too.
  std::string result = source_path.empty() ? file_id : target_path;
  plaintext.body.resize(body_size);
  if (body_size) {
    std::memcpy(plaintext.body.data(), body, body_size);
  }
  bool prepared = false;
  bool made_directory = false;
  const auto fail = [&](VxCoreError failure) {
    if (prepared) {
      notebook_->SetEncryptionRecoveryRequired(true);
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    if (made_directory && !EncryptionRemoveStaging(root, directory)) {
      notebook_->SetEncryptionRecoveryRequired(true);
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    return failure;
  };
  try {
    std::error_code ec;
    fs::create_directories(directory.parent_path(), ec);
    if (ec || !fs::create_directory(directory, ec) || ec) {
      return VXCORE_ERR_IO;
    }
    made_directory = true;
    EncryptedNote::ObjectHeader note_header;
    const auto staged_note = directory / "note.vne";
    error = EncryptedNote::WriteNoteSnapshot(staged_note, envelope, *notebook_key, note_key,
                                             document_id, plaintext.body, plaintext.manifest,
                                             &note_header);
    if (error == VXCORE_OK) {
      error = EncryptedNote::VerifyObject(staged_note, note_header, note_key);
    }
    if (error != VXCORE_OK) {
      return fail(error);
    }
    const auto note_stage = directory / PathFromUtf8(note_header.object_id + ".vne");
    fs::rename(staged_note, note_stage, ec);
    if (ec) {
      return fail(VXCORE_ERR_IO);
    }
    std::string note_hash;
    if ((error = EncryptionHashFile(note_stage, note_hash)) != VXCORE_OK) {
      return fail(error);
    }
    journal["objects"].push_back(
        {{"objectId", note_header.object_id}, {"kind", "note"}, {"sha256", note_hash}});
    // Recheck every captured source and the complete metadata identity immediately
    // before preparation, while originals still exist and no live target is touched.
    if (!EncryptionMatches(root, config_path, journal["beforeConfigSha256"].get<std::string>())) {
      return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    }
    for (const auto &condition : journal["preconditions"]) {
      if (!EncryptionMatches(root, PathFromUtf8(condition["path"].get<std::string>()),
                             condition["sha256"].get<std::string>())) {
        return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
      }
    }
    if (!source_path.empty()) {
      const auto backup = PathFromUtf8(notebook_->GetAbsolutePath(source_path) + ".vswp");
      const bool captured =
          std::any_of(journal["preconditions"].begin(), journal["preconditions"].end(),
                      [&](const EncryptionJson &condition) {
                        return condition["path"] == PathToGenericUtf8(backup);
                      });
      if (!EncryptionExists(backup, exists) || (exists && !captured)) {
        return fail(VXCORE_ERR_FILE_CHANGED_OUTSIDE);
      }
    }
#ifndef _WIN32
    for (const auto &dir :
         {directory, directory.parent_path(), metadata / "vx_transfer", metadata}) {
      if (!EncryptionFlushDirectory(dir)) {
        return fail(VXCORE_ERR_IO);
      }
    }
#endif
    error = WriteFileAtomic(directory / "journal.json", journal.dump());
    if (error != VXCORE_OK) {
      // Atomic replacement can have succeeded even if the final directory flush
      // failed. Never erase a possibly durable prepared intent in that case.
      bool journal_exists = false;
      prepared = !EncryptionExists(directory / "journal.json", journal_exists) || journal_exists;
      return fail(error);
    }
    prepared = true;
    notebook_->SetEncryptionRecoveryRequired(true);
#ifndef _WIN32
    if (!EncryptionFlushDirectory(directory)) {
      return fail(VXCORE_ERR_IO);
    }
#endif
    error = CompleteEncryptionTransaction(directory, journal);
    if (error != VXCORE_OK) {
      return fail(error);
    }
    notebook_->SetEncryptionRecoveryRequired(false);
    out_result = std::move(result);
    // Facts only after cleanup and journal removal; no premature rename callback.
    try {
      EmitEvent(events::kFolderConfigChanged,
                {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", parent_path}});
      EmitEvent(source_path.empty() ? events::kFileCreated : events::kFileSaved,
                {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", target_path}});
    } catch (...) {
      VXCORE_LOG_ERROR("Encrypted note committed; mutation listener failed");
    }
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return fail(VXCORE_ERR_OUT_OF_MEMORY);
  } catch (...) {
    return fail(VXCORE_ERR_IO);
  }
}

VxCoreError BundledFolderManager::CompleteEncryptionTransaction(const fs::path &directory,
                                                                EncryptionJson &journal) {
  notebook_->SetEncryptionRecoveryRequired(true);
  if (journal.is_object() && journal.value("operation", EncryptionJson()) == "relocate") {
    return CompleteProtectedRelocation(directory, journal);
  }
  const auto recovery = VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  if (!journal.is_object() || !journal.contains("version") ||
      !journal["version"].is_number_integer()) {
    return recovery;
  }
  const bool self_contained = journal["version"] == 4;
  const bool unprotect = (journal["version"] == 3 || self_contained) &&
                         journal.value("operation", EncryptionJson()) == "unprotect";
  if (self_contained && !unprotect && journal.value("operation", EncryptionJson()) != "protect") {
    return recovery;
  }
  if (unprotect || self_contained) {
    if (!EncryptionExactKeys(
            journal,
            {"version", "operation", "transactionId", "notebookId", "phase", "parentPath",
             "sourcePath", "targetPath", "fileId", "documentId", "editorType", "modifiedUtc",
             "beforeConfigSha256", "afterConfigSha256", "objects", "preconditions", "cleanup"})) {
      return recovery;
    }
  } else if (journal["version"] != 2 ||
             !EncryptionExactKeys(
                 journal, {"version", "transactionId", "notebookId", "phase", "parentPath",
                           "sourcePath", "targetPath", "fileId", "documentId", "editorType",
                           "modifiedUtc", "beforeConfigSha256", "afterConfigSha256", "objects",
                           "preconditions", "cleanup"})) {
    return recovery;
  }
  if (!journal["modifiedUtc"].is_number_integer() || journal["modifiedUtc"].get<int64_t>() <= 0 ||
      !journal["objects"].is_array() || !journal["preconditions"].is_array() ||
      !journal["cleanup"].is_array()) {
    return recovery;
  }
  for (const auto *field :
       {"transactionId", "notebookId", "phase", "parentPath", "sourcePath", "targetPath", "fileId",
        "documentId", "editorType", "beforeConfigSha256", "afterConfigSha256"}) {
    if (!journal[field].is_string()) {
      return recovery;
    }
  }
  const auto parent = journal["parentPath"].get<std::string>();
  const auto source = journal["sourcePath"].get<std::string>();
  const auto target = journal["targetPath"].get<std::string>();
  const auto file_id = journal["fileId"].get<std::string>();
  const auto transaction_id = journal["transactionId"].get<std::string>();
  const auto document_id = journal["documentId"].get<std::string>();
  const auto phase = journal["phase"].get<std::string>();
  const auto before_hash = journal["beforeConfigSha256"].get<std::string>();
  const auto after_hash = journal["afterConfigSha256"].get<std::string>();
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto metadata = PathFromUtf8(notebook_->GetMetadataFolder());
  const auto expected_directory =
      metadata / "vx_transfer" / "encryption" / PathFromUtf8(transaction_id);
  if (journal["notebookId"] != notebook_->GetId() ||
      !EncryptedNote::IsCanonicalUuid(transaction_id) || !EncryptedNote::IsCanonicalUuid(file_id) ||
      !EncryptedNote::IsCanonicalUuid(document_id) || !EncryptionRelativePath(parent, true) ||
      !EncryptionRelativePath(target) ||
      (unprotect
           ? (!EncryptionRelativePath(source) || !HasEncryptedSuffix(source) ||
              target != source.substr(0, source.size() - 4) || HasEncryptedSuffix(target) ||
              CleanPath(SplitPath(source).first) != parent)
           : ((!source.empty() && (!EncryptionRelativePath(source) || target != source + ".vne")) ||
              PathToUtf8(PathFromUtf8(target).extension()) != ".vne")) ||
      CleanPath(SplitPath(target).first) != parent ||
      (journal["editorType"] != "markdown" && journal["editorType"] != "text" &&
       journal["editorType"] != "mindmap") ||
      (phase != "prepared" && phase != "publishing" && phase != "committed") ||
      !EncryptionValidHash(before_hash) || !EncryptionValidHash(after_hash) ||
      EncryptionSafePath(root, directory) != VXCORE_OK ||
      directory.lexically_normal() != expected_directory.lexically_normal()) {
    return recovery;
  }
  const auto target_absolute = PathFromUtf8(notebook_->GetAbsolutePath(target));
  const auto source_absolute =
      unprotect ? PathFromUtf8(notebook_->GetAbsolutePath(source)) : fs::path();
  const auto target_backup =
      unprotect ? PathFromUtf8(PathToUtf8(target_absolute) + ".vswp") : fs::path();
  if (unprotect) {
    bool exists = false;
    if (EncryptionSafePath(root, source_absolute, true) != VXCORE_OK ||
        !IsPathWithin(PathToUtf8(root), PathToUtf8(source_absolute), false) ||
        IsPathWithin(PathToUtf8(metadata), PathToUtf8(source_absolute), true) ||
        EncryptionSafePath(root, target_backup, true) != VXCORE_OK ||
        !EncryptionExists(target_backup, exists) || exists) {
      return recovery;
    }
  }
  const auto config_path = PathFromUtf8(GetConfigPath(parent));
  if (EncryptionSafePath(root, target_absolute, true) != VXCORE_OK ||
      EncryptionSafePath(root, config_path) != VXCORE_OK ||
      !IsPathWithin(PathToUtf8(root), PathToUtf8(target_absolute), false) ||
      IsPathWithin(PathToUtf8(metadata), PathToUtf8(target_absolute), true)) {
    return recovery;
  }
  std::string config_bytes;
  if (EncryptionReadConfigBytes(config_path, config_bytes) != VXCORE_OK) {
    return recovery;
  }
  const auto current_hash = EncryptionHashBytes(config_bytes);
  const bool published = current_hash == after_hash;
  if (!published && (phase == "committed" || current_hash != before_hash)) {
    return recovery;
  }
  EncryptionJson parsed_config;
  if (!ParseEncryptionJson(config_bytes, parsed_config)) {
    return recovery;
  }
  auto config = FolderConfig::FromJson(parsed_config);
  if (!published && (!EncryptionTransformConfig(config, journal) ||
                     EncryptionHashBytes(config.ToJson().dump(2)) != after_hash)) {
    return recovery;
  }
  auto *record = FindFileRecord(config, PathFilename(target));
  if (!record || record->id != file_id ||
      record->CheckProtectionMetadata() != (unprotect ? VXCORE_OK : VXCORE_ERR_ENCRYPTION_LOCKED)) {
    return recovery;
  }
  if (unprotect) {
    if (record->metadata.contains(kJsonKeyEncrypted) ||
        record->metadata.contains(kJsonKeyEditorType) ||
        std::count_if(config.files.begin(), config.files.end(),
                      [&](const FileRecord &file) { return file.name == PathFilename(target); }) !=
            1 ||
        FindFileRecord(config, PathFilename(source)) ||
        std::find(config.folders.begin(), config.folders.end(), PathFilename(target)) !=
            config.folders.end()) {
      return recovery;
    }
  }
  if (!EncryptionOwnsNoteIdentity(*notebook_, config, parent, file_id,
                                  source.empty() ? "" : PathFilename(source), PathFilename(target),
                                  1)) {
    return recovery;
  }
  std::map<std::string, std::string> conditions;
  for (const auto &condition : journal["preconditions"]) {
    if (!EncryptionExactKeys(condition, {"path", "sha256"}) || !condition["path"].is_string() ||
        !condition["sha256"].is_string()) {
      return recovery;
    }
    const auto path = condition["path"].get<std::string>();
    const auto hash = condition["sha256"].get<std::string>();
    std::error_code ec;
    const auto canonical = fs::weakly_canonical(PathFromUtf8(path), ec);
    if (path.find('\0') != std::string::npos || !PathFromUtf8(path).is_absolute() ||
        (unprotect && (path != PathToGenericUtf8(PathFromUtf8(path).lexically_normal()) ||
                       EncryptionSafePath(root, PathFromUtf8(path), true) != VXCORE_OK ||
                       !IsPathWithin(PathToUtf8(root), path, false))) ||
        ec || !EncryptionValidHash(hash) ||
        !conditions.emplace(PathToGenericUtf8(canonical), hash).second ||
        (!published && !EncryptionMatches(root, PathFromUtf8(path), hash))) {
      return recovery;
    }
  }
  std::set<std::string> cleanup_paths;
  for (const auto &entry : journal["cleanup"]) {
    if (!EncryptionExactKeys(entry, {"path", "sha256"}) || !entry["path"].is_string() ||
        !entry["sha256"].is_string()) {
      return recovery;
    }
    const auto path = entry["path"].get<std::string>();
    const auto hash = entry["sha256"].get<std::string>();
    const auto absolute = PathFromUtf8(notebook_->GetAbsolutePath(path));
    const auto condition = conditions.find(PathToGenericUtf8(fs::weakly_canonical(absolute)));
    if (source.empty() || !EncryptionRelativePath(path) || !cleanup_paths.insert(path).second ||
        condition == conditions.end() || condition->second != hash ||
        (path != source && path != source + ".vswp") ||
        EncryptionSafePath(root, absolute, true) != VXCORE_OK) {
      return recovery;
    }
    bool exists = false;
    if (!EncryptionExists(absolute, exists) ||
        (exists && !EncryptionMatches(root, absolute, hash)) || (!exists && !published)) {
      return recovery;
    }
  }
  if (self_contained) {
    // V4 binds only the replaced body and its optional backup. No vault is consulted.
    if ((!source.empty() && !cleanup_paths.count(source)) ||
        conditions.size() != cleanup_paths.size() ||
        (source.empty() && (!conditions.empty() || !cleanup_paths.empty()))) {
      return recovery;
    }
  } else {
    const auto key_condition =
        conditions.find(PathToGenericUtf8(fs::weakly_canonical(metadata / "encryption.vne")));
    if (key_condition == conditions.end() ||
        !EncryptionMatches(root, metadata / "encryption.vne", key_condition->second) ||
        (!source.empty() && !cleanup_paths.count(source)) ||
        conditions.size() != cleanup_paths.size() + 1 ||
        (source.empty() && (conditions.size() != 1 || !cleanup_paths.empty()))) {
      return recovery;
    }
  }
  if (unprotect && !published) {
    // The hash-checked encrypted original still binds the authenticated document ID.
    // Once metadata and cleanup are durable, recovery needs neither this body nor keys.
    EncryptedNote::ObjectHeader header;
    if (EncryptedNote::ReadObjectHeader(source_absolute, header) != VXCORE_OK ||
        header.kind != "note" || header.document_id != document_id ||
        (self_contained && header.version != 2)) {
      return recovery;
    }
  }
  if (journal["objects"].size() != 1) return recovery;
  for (const auto &object : journal["objects"]) {
    if (!EncryptionExactKeys(object, {"objectId", "kind", "sha256"}) ||
        !object["objectId"].is_string() || !object["kind"].is_string() ||
        !object["sha256"].is_string()) {
      return recovery;
    }
    const auto id = object["objectId"].get<std::string>();
    const auto kind = object["kind"].get<std::string>();
    const auto hash = object["sha256"].get<std::string>();
    if (!EncryptedNote::IsCanonicalUuid(id) || !EncryptionValidHash(hash) ||
        kind != (unprotect ? "plaintext" : "note")) {
      return recovery;
    }
    const auto &live = target_absolute;
    const auto staged = directory / PathFromUtf8(id + (unprotect ? ".plain" : ".vne"));
    if (cleanup_paths.count(RelativePath(PathToUtf8(root), PathToUtf8(live))) ||
        EncryptionSafePath(root, live, true) != VXCORE_OK) {
      return recovery;
    }
    bool live_exists = false;
    if (!EncryptionExists(live, live_exists) ||
        (live_exists && !EncryptionMatches(root, live, hash)) ||
        (!live_exists && (published || !EncryptionMatches(root, staged, hash)))) {
      return recovery;
    }
    if (unprotect) {
      // Plaintext is validated by its exact confirmed bytes, never as an envelope.
      bool staged_exists = false;
      if (EncryptionSafePath(root, staged, true) != VXCORE_OK ||
          !EncryptionExists(staged, staged_exists) ||
          (staged_exists && !EncryptionMatches(root, staged, hash))) {
        return recovery;
      }
    } else {
      // The exact staged ciphertext was authenticated before journal publication.
      EncryptedNote::ObjectHeader header;
      if (EncryptedNote::ReadObjectHeader(live_exists ? live : staged, header) != VXCORE_OK ||
          header.kind != kind || header.document_id != document_id || header.object_id != id ||
          (self_contained && header.version != 2)) {
        return recovery;
      }
    }
  }
  if (!source.empty()) {
    const auto backup = PathFromUtf8(notebook_->GetAbsolutePath(source) + ".vswp");
    bool exists = false;
    if (!EncryptionExists(backup, exists) ||
        (exists && !conditions.count(PathToGenericUtf8(fs::weakly_canonical(backup))))) {
      return recovery;
    }
  }
  if (!published) {
    journal["phase"] = "publishing";
    if (WriteFileAtomic(directory / "journal.json", journal.dump()) != VXCORE_OK) {
      return recovery;
    }
#ifndef _WIN32
    if (!EncryptionFlushDirectory(directory)) {
      return recovery;
    }
#endif
    if (unprotect) {
      const auto &object = journal["objects"].front();
      const auto staged =
          directory / PathFromUtf8(object["objectId"].get<std::string>() + ".plain");
      bool exists = false;
      bool backup_exists = false;
      if (EncryptionSafePath(root, target_backup, true) != VXCORE_OK ||
          !EncryptionExists(target_backup, backup_exists) || backup_exists ||
          !EncryptionExists(target_absolute, exists) ||
          (!exists &&
           PublishPlaintextTransactionFile(root, staged, target_absolute) != VXCORE_OK) ||
          !EncryptionMatches(root, target_absolute, object["sha256"].get<std::string>())) {
        return recovery;
      }
    } else {
      for (const auto &object : journal["objects"]) {
        const auto id = object["objectId"].get<std::string>();
        const auto &live = target_absolute;
        bool exists = false;
        if (!EncryptionExists(live, exists) ||
            (!exists &&
             CopyTransactionFile(root, directory / PathFromUtf8(id + ".vne"), live) != VXCORE_OK) ||
            !EncryptionMatches(root, live, object["sha256"].get<std::string>())) {
          return recovery;
        }
#ifndef _WIN32
        if (!EncryptionFlushAncestors(live.parent_path(), root)) {
          return recovery;
        }
#endif
      }
    }
    if (unprotect) {
      // Recheck all live preconditions immediately before metadata publication.
      for (const auto &condition : journal["preconditions"]) {
        if (!EncryptionMatches(root, PathFromUtf8(condition["path"].get<std::string>()),
                               condition["sha256"].get<std::string>())) {
          return recovery;
        }
      }
      bool exists = false;
      const auto backup = PathFromUtf8(PathToUtf8(source_absolute) + ".vswp");
      if (EncryptionSafePath(root, target_backup, true) != VXCORE_OK ||
          !EncryptionExists(target_backup, exists) || exists || !EncryptionExists(backup, exists) ||
          (exists && !cleanup_paths.count(source + ".vswp"))) {
        return recovery;
      }
    }
    if (!EncryptionMatches(root, config_path, before_hash) ||
        SaveFolderConfigAtomic(parent, config, false) != VXCORE_OK) {
      return recovery;
    }
  }
#ifndef _WIN32
  if (!EncryptionFlushAncestors(config_path.parent_path(), root)) {
    return recovery;
  }
#endif
  // Update the disposable metadata index before source cleanup, including its
  // independent attachment table. Any DB failure retains the recovery journal.
  InvalidateCache(parent);
  if (auto *store = notebook_->GetMetadataStore()) {
    const auto parent_id = GetParentFolderId(parent);
    if (parent != "." && parent_id.empty()) {
      return recovery;
    }
    if (!store->BeginTransaction()) {
      return recovery;
    }
    auto parent_record = ToStoreFolderRecord(config, parent_id);
    parent_record.modified_utc = -1;  // Conversion publishes only this note.
    const bool folder_stored =
        store->GetFolder(config.id)
            ? store->UpdateFolder(config.id, config.name, config.modified_utc,
                                  parent_record.metadata)
            : store->InsertFolder(parent_record) == VXCORE_OK;
    const bool stored = store->GetFile(file_id).has_value()
                            ? store->UpdateFile(file_id, record->name, record->modified_utc,
                                                record->metadata.dump())
                            : store->CreateFile(ToStoreFileRecord(*record, config.id));
    if (!folder_stored || !stored || !store->SetFileTags(file_id, record->tags) ||
        !store->SetFileAttachments(file_id, record->attachments) || !store->CommitTransaction()) {
      store->RollbackTransaction();
      return recovery;
    }
    if (!store->PurgeDeletedContent()) {
      return recovery;
    }
  }
  for (const auto &entry : journal["cleanup"]) {
    const auto absolute =
        PathFromUtf8(notebook_->GetAbsolutePath(entry["path"].get<std::string>()));
    bool exists = false;
    if (!EncryptionExists(absolute, exists)) {
      return recovery;
    }
    if (exists) {
      if (!EncryptionMatches(root, absolute, entry["sha256"].get<std::string>())) {
        return recovery;
      }
      std::error_code ec;
      // Bypass recycle: the authenticated replacement is already durable.
      if (!fs::remove(absolute, ec) || ec) {
        return recovery;
      }
    }
#ifndef _WIN32
    if (!EncryptionFlushDirectory(absolute.parent_path())) {
      return recovery;
    }
#endif
  }
  journal["phase"] = "committed";
  if (WriteFileAtomic(directory / "journal.json", journal.dump()) != VXCORE_OK) {
    return recovery;
  }
#ifndef _WIN32
  if (!EncryptionFlushDirectory(directory)) {
    return recovery;
  }
#endif
  if (!EncryptionRemoveStaging(root, directory)) {
    // A failed directory flush after unlinking the journal is uncertainty, not
    // rollback. Re-establish committed recovery evidence whenever storage allows.
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (!ec) {
      (void)WriteFileAtomic(directory / "journal.json", journal.dump());
    }
    return recovery;
  }
  return VXCORE_OK;
}

VxCoreError BundledFolderManager::RecoverEncryptionTransactions(const fs::path &directory,
                                                                int *out_recovered_count) {
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  if (out_recovered_count) {
    *out_recovered_count = 0;
  }
  if (notebook_->IsSyncApplyInProgress()) return notebook_->CheckWritable();
  notebook_->SetEncryptionRecoveryRequired(true);
  try {
    const auto expected =
        PathFromUtf8(notebook_->GetMetadataFolder()) / "vx_transfer" / "encryption";
    if (directory.lexically_normal() != expected.lexically_normal() ||
        EncryptionSafePath(root, directory) != VXCORE_OK) {
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    std::error_code ec;
    std::vector<fs::path> transactions;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
      if (EncryptionSafePath(root, it->path()) != VXCORE_OK || !it->is_directory(ec) || ec ||
          !EncryptedNote::IsCanonicalUuid(PathToUtf8(it->path().filename()))) {
        return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
      }
      transactions.push_back(it->path());
    }
    if (ec) {
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    }
    int recovered = 0;
    for (const auto &transaction : transactions) {
      const auto journal_path = transaction / "journal.json";
      bool exists = false;
      if (!EncryptionExists(journal_path, exists)) {
        return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
      }
      if (!exists) {
        // No prepared intent: discard owned staging, including explicitly authorized
        // unprotect plaintext. Originals are still live, or only completed residue remains.
        if (!EncryptionRemoveStaging(root, transaction)) {
          return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
        }
        continue;
      }
      std::string bytes;
      EncryptionJson journal;
      if (EncryptionSafePath(root, journal_path) != VXCORE_OK ||
          fs::file_size(journal_path, ec) > kEncryptionJournalLimit || ec ||
          ReadFile(journal_path, bytes) != VXCORE_OK || !ParseEncryptionJson(bytes, journal) ||
          CompleteEncryptionTransaction(transaction, journal) != VXCORE_OK) {
        return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
      }
      ++recovered;
    }
    // Keep the empty reserved parent: its discovery is folded into the transfer
    // traversal, never an additional encryption probe on ordinary notebook opens.
    notebook_->SetEncryptionRecoveryRequired(false);
    if (out_recovered_count) {
      *out_recovered_count = recovered;
    }
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  }
}

namespace {

EncryptionJson NewRelocationJournal(Notebook *notebook) {
  return {{"operation", "relocate"},
          {"version", 2},
          {"notebookId", notebook->GetId()},
          {"files", EncryptionJson::array()},
          {"configs", EncryptionJson::array()},
          {"directories", EncryptionJson::array()}};
}

VxCoreError AddRelocationFile(const fs::path &notebook_root, EncryptionJson &journal,
                              const fs::path &source, const fs::path &target, bool retain = false) {
  if (source.lexically_normal() == target.lexically_normal()) return VXCORE_OK;
  if (EncryptionSafePath(notebook_root, source) != VXCORE_OK ||
      EncryptionSafePath(notebook_root, target, true) != VXCORE_OK)
    return VXCORE_ERR_INVALID_PARAM;
  bool exists = false;
  if (!EncryptionExists(target, exists)) return VXCORE_ERR_IO;
  if (exists) return VXCORE_ERR_ALREADY_EXISTS;
  std::string hash;
  const auto error = EncryptionHashFile(source, hash);
  if (error != VXCORE_OK) return error;
  journal["files"].push_back({{"source", PathToUtf8(source)},
                              {"target", PathToUtf8(target)},
                              {"sha256", hash},
                              {"retain", retain}});
  return VXCORE_OK;
}

VxCoreError AddRelocationTree(const fs::path &notebook_root, EncryptionJson &journal,
                              const fs::path &source, const fs::path &target) {
  if (source.lexically_normal() == target.lexically_normal()) return VXCORE_OK;
  bool exists = false;
  if (!EncryptionExists(source, exists)) return VXCORE_ERR_IO;
  if (!exists) return VXCORE_OK;
  if (EncryptionSafePath(notebook_root, source) != VXCORE_OK) return VXCORE_ERR_INVALID_PARAM;
  std::error_code ec;
  if (!fs::is_directory(source, ec) || ec) return VXCORE_ERR_INVALID_PARAM;
  journal["directories"].push_back(
      {{"source", PathToUtf8(source)}, {"target", PathToUtf8(target)}});
  for (fs::directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
    if (EncryptionSafePath(notebook_root, it->path()) != VXCORE_OK) return VXCORE_ERR_INVALID_PARAM;
    VxCoreError error;
    if (it->is_directory(ec) && !ec) {
      error = AddRelocationTree(notebook_root, journal, it->path(), target / it->path().filename());
    } else if (it->is_regular_file(ec) && !ec) {
      error = AddRelocationFile(notebook_root, journal, it->path(), target / it->path().filename());
    } else {
      return VXCORE_ERR_INVALID_PARAM;
    }
    if (error != VXCORE_OK) return error;
  }
  return ec ? VXCORE_ERR_IO : VXCORE_OK;
}

VxCoreError AddRelocationConfig(EncryptionJson &journal, const fs::path &path,
                                const EncryptionJson &config) {
  bool exists = false;
  if (!EncryptionExists(path, exists)) return VXCORE_ERR_IO;
  std::string before;
  if (exists) {
    const auto error = EncryptionHashFile(path, before);
    if (error != VXCORE_OK) return error;
  }
  const auto after = config.dump(2);
  journal["configs"].push_back({{"path", PathToUtf8(path)},
                                {"before", before},
                                {"after", after},
                                {"sha256", EncryptionHashBytes(after)}});
  return VXCORE_OK;
}

}  // namespace

VxCoreError BundledFolderManager::MoveProtectedFile(const std::string &path,
                                                    const std::string &destination_folder) {
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto parts = SplitPath(path);
  if (parts.first == destination_folder) return VXCORE_OK;
  FolderConfig source_config, destination_config;
  auto error =
      LoadFolderConfigStrictFromDisk(root, PathFromUtf8(GetConfigPath(parts.first)), source_config);
  if (error == VXCORE_OK) {
    error = LoadFolderConfigStrictFromDisk(root, PathFromUtf8(GetConfigPath(destination_folder)),
                                           destination_config);
  }
  if (error != VXCORE_OK) return error;
  const auto *record = FindFileRecord(source_config, parts.second);
  if (!record) return VXCORE_ERR_NOT_FOUND;
  if (FindFileRecord(destination_config, parts.second)) return VXCORE_ERR_ALREADY_EXISTS;
  const auto target = ConcatenatePaths(destination_folder, parts.second);
  const auto old_assets = PathFromUtf8(GetPublicAssetsFolder(path)) / PathFromUtf8(record->id);
  const auto new_assets = PathFromUtf8(GetPublicAssetsFolder(target)) / PathFromUtf8(record->id);
  auto journal = NewRelocationJournal(notebook_);
  error = AddRelocationFile(root, journal, PathFromUtf8(GetContentPath(path)),
                            PathFromUtf8(GetContentPath(target)));
  if (error == VXCORE_OK) error = AddRelocationTree(root, journal, old_assets, new_assets);
  const auto backup = PathFromUtf8(GetContentPath(path) + ".vswp");
  bool exists = false;
  if (!EncryptionExists(backup, exists)) return VXCORE_ERR_IO;
  if (error == VXCORE_OK && exists) {
    error =
        AddRelocationFile(root, journal, backup, PathFromUtf8(GetContentPath(target) + ".vswp"));
  }
  destination_config.files.push_back(*record);
  source_config.files.erase(
      std::remove_if(source_config.files.begin(), source_config.files.end(),
                     [&](const FileRecord &file) { return file.id == record->id; }),
      source_config.files.end());
  source_config.modified_utc = destination_config.modified_utc = GetCurrentTimestampMillis();
  if (error == VXCORE_OK)
    error = AddRelocationConfig(journal, PathFromUtf8(GetConfigPath(parts.first)),
                                source_config.ToJson());
  if (error == VXCORE_OK)
    error = AddRelocationConfig(journal, PathFromUtf8(GetConfigPath(destination_folder)),
                                destination_config.ToJson());
  if (error == VXCORE_OK) {
    // Validate ancestor chains of source and destination before committing the journal
    // so missing affected ancestors fail cleanly pre-publication without recovery lockout.
    auto validate_ancestors = [&](const std::string &folder_rel) -> VxCoreError {
      std::string cur = folder_rel;
      while (!cur.empty() && cur != ".") {
        const auto [parent_rel, _] = SplitPath(cur);
        FolderConfig ancestor_cfg;
        const VxCoreError anc_err = LoadFolderConfigStrictFromDisk(
            root, PathFromUtf8(GetConfigPath(parent_rel)), ancestor_cfg);
        if (anc_err != VXCORE_OK) return anc_err;
        cur = parent_rel;
      }
      return VXCORE_OK;
    };
    error = validate_ancestors(parts.first);
    if (error == VXCORE_OK) error = validate_ancestors(destination_folder);
  }
  if (error == VXCORE_OK) error = CommitProtectedRelocation(journal);
  if (error == VXCORE_OK) {
    EmitEvent(events::kFileMoved,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"oldPath", path}, {"newPath", target}});
  }
  return error;
}

VxCoreError BundledFolderManager::RecycleProtectedNode(const std::string &path, bool folder) {
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto parts = SplitPath(path);
  FolderConfig *parent = nullptr;
  auto error = GetFolderConfig(parts.first, &parent);
  if (error != VXCORE_OK) return error;
  auto parent_config = *parent;
  const auto recycle = PathFromUtf8(GetRecycleBinPath()) / PathFromUtf8(GenerateUUID());
  // Preserve the original ancestor depth and configured asset prefix. A locked
  // body must remain byte-exact even when assets_folder contains ".." components.
  const auto portable_path = folder ? path : parts.first == "." ? "Recovered" : parts.first;
  const auto content = recycle / PathFromUtf8(portable_path);
  const auto metadata = recycle / "vx_notebook";
  auto journal = NewRelocationJournal(notebook_);
  bool needs_legacy_key = false;
  std::vector<std::unique_ptr<EncryptionKeySource>> key_sources;
  const auto capture_key_source = [&](const std::string &note_path,
                                      const FileRecord &record) -> VxCoreError {
    const auto protection = record.CheckProtectionMetadata();
    if (protection == VXCORE_OK) return VXCORE_OK;
    if (protection != VXCORE_ERR_ENCRYPTION_LOCKED) return protection;
    std::unique_ptr<EncryptionKeySource> source;
    auto result = EncryptionKeySource::Read(PathFromUtf8(GetContentPath(note_path)),
                                            PathFromUtf8(notebook_->GetMetadataFolder()), source);
    if (result != VXCORE_OK) return result;
    if (source->Header()->kind != "note" ||
        (source->IsLegacy() && source->Envelope().notebook_id != notebook_->GetId())) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
    needs_legacy_key = needs_legacy_key || source->IsLegacy();
    key_sources.push_back(std::move(source));
    return VXCORE_OK;
  };
  if (folder) {
    const auto source_content = PathFromUtf8(GetContentPath(path));
    error = AddRelocationTree(root, journal, source_content, content);
    if (error == VXCORE_OK)
      error = AddRelocationTree(root, journal, PathFromUtf8(GetConfigPath(path)).parent_path(),
                                metadata / "contents" / PathFromUtf8(path));
    // Assets already inside the selected subtree are copied with it. Other
    // owned assets retain their notebook-relative paths inside the portable bundle.
    std::function<VxCoreError(const std::string &)> collect_assets =
        [&](const std::string &folder_path) -> VxCoreError {
      FolderConfig *config = nullptr;
      auto result = GetFolderConfig(folder_path, &config);
      if (result != VXCORE_OK) return result;
      for (const auto &record : config->files) {
        const auto note_path = ConcatenatePaths(folder_path, record.name);
        result = capture_key_source(note_path, record);
        if (result != VXCORE_OK) return result;
        const auto assets = PathFromUtf8(GetAssetsFolder(note_path));
        if (!IsPathWithin(notebook_->GetRootFolder(), PathToUtf8(assets), false)) {
          return VXCORE_ERR_INVALID_PARAM;
        }
        if (!IsPathWithin(PathToUtf8(source_content), PathToUtf8(assets), true)) {
          const auto relative = assets.lexically_normal().lexically_relative(root);
          result = AddRelocationTree(root, journal, assets, recycle / relative);
          if (result != VXCORE_OK) return result;
        }
      }
      for (const auto &child : config->folders) {
        result = collect_assets(ConcatenatePaths(folder_path, child));
        if (result != VXCORE_OK) return result;
      }
      return VXCORE_OK;
    };
    if (error == VXCORE_OK) error = collect_assets(path);
    parent_config.folders.erase(
        std::remove(parent_config.folders.begin(), parent_config.folders.end(), parts.second),
        parent_config.folders.end());
  } else {
    const auto *record = FindFileRecord(parent_config, parts.second);
    if (!record) return VXCORE_ERR_NOT_FOUND;
    error = capture_key_source(path, *record);
    if (error != VXCORE_OK) return error;
    FolderConfig recovered(PathFilename(portable_path));
    recovered.files.push_back(*record);
    const auto old_assets = PathFromUtf8(GetAssetsFolder(path)).lexically_normal();
    const auto new_assets =
        (content / PathFromUtf8(notebook_->GetConfig().assets_folder) / PathFromUtf8(record->id))
            .lexically_normal();
    if (!IsPathWithin(PathToUtf8(recycle), PathToUtf8(new_assets), false)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    error = AddRelocationFile(root, journal, PathFromUtf8(GetContentPath(path)),
                              content / PathFromUtf8(parts.second));
    if (error == VXCORE_OK) error = AddRelocationTree(root, journal, old_assets, new_assets);
    const auto backup = PathFromUtf8(GetContentPath(path) + ".vswp");
    bool exists = false;
    if (!EncryptionExists(backup, exists)) return VXCORE_ERR_IO;
    if (error == VXCORE_OK && exists) {
      error =
          AddRelocationFile(root, journal, backup, content / PathFromUtf8(parts.second + ".vswp"));
    }
    if (error == VXCORE_OK)
      error = AddRelocationConfig(journal,
                                  metadata / "contents" / PathFromUtf8(portable_path) / "vx.json",
                                  recovered.ToJson());
    parent_config.files.erase(
        std::remove_if(parent_config.files.begin(), parent_config.files.end(),
                       [&](const FileRecord &file) { return file.name == parts.second; }),
        parent_config.files.end());
  }
  NotebookConfig portable;
  portable.id = notebook_->GetId();
  portable.name = notebook_->GetConfig().name;
  portable.assets_folder = notebook_->GetConfig().assets_folder;
  portable.tags = notebook_->GetConfig().tags;
  portable.tags_modified_utc = notebook_->GetConfig().tags_modified_utc;
  if (error == VXCORE_OK)
    error = AddRelocationConfig(journal, metadata / "config.json", portable.ToJson());
  auto child_path = portable_path;
  while (error == VXCORE_OK && child_path != ".") {
    const auto ancestor = SplitPath(child_path);
    FolderConfig config(ancestor.first == "." ? "." : PathFilename(ancestor.first));
    config.folders.push_back(ancestor.second);
    const auto config_path = metadata / "contents" / PathFromUtf8(ancestor.first) / "vx.json";
    error = AddRelocationConfig(journal, config_path, config.ToJson());
    child_path = ancestor.first;
  }
  if (error == VXCORE_OK && needs_legacy_key)
    error = AddRelocationFile(root, journal,
                              PathFromUtf8(notebook_->GetMetadataFolder()) / "encryption.vne",
                              metadata / "encryption.vne", true);
  for (const auto &source : key_sources) {
    if (error != VXCORE_OK) break;
    error = source->Revalidate();
  }
  parent_config.modified_utc = GetCurrentTimestampMillis();
  if (error == VXCORE_OK)
    error = AddRelocationConfig(journal, PathFromUtf8(GetConfigPath(parts.first)),
                                parent_config.ToJson());
  if (error == VXCORE_OK) error = CommitProtectedRelocation(journal);
  if (error == VXCORE_OK) {
    EmitEvent(folder ? events::kFolderDeleted : events::kFileDeleted,
              {{kJsonKeyNotebookId, notebook_->GetId()}, {"path", path}});
  }
  return error;
}

VxCoreError BundledFolderManager::CommitProtectedRelocation(EncryptionJson &journal) {
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto directory = PathFromUtf8(notebook_->GetMetadataFolder()) / "vx_transfer" /
                         "encryption" / PathFromUtf8(GenerateUUID());
  std::error_code ec;
  if (EncryptionSafePath(root, directory, true) != VXCORE_OK) return VXCORE_ERR_INVALID_PARAM;
  fs::create_directories(directory, ec);
  if (ec) return VXCORE_ERR_IO;
  const auto bytes = journal.dump();
  if (bytes.size() > kEncryptionJournalLimit ||
      WriteFileAtomic(directory / "journal.json", bytes) != VXCORE_OK) {
    EncryptionRemoveStaging(root, directory);
    return VXCORE_ERR_IO;
  }
  notebook_->SetEncryptionRecoveryRequired(true);
  const auto error = CompleteProtectedRelocation(directory, journal);
  if (error == VXCORE_OK) notebook_->SetEncryptionRecoveryRequired(false);
  return error;
}

VxCoreError BundledFolderManager::CompleteProtectedRelocation(const fs::path &directory,
                                                              EncryptionJson &journal) {
  const auto root = PathFromUtf8(notebook_->GetRootFolder());
  const auto failed = VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  if (!EncryptionExactKeys(
          journal, {"operation", "version", "notebookId", "files", "configs", "directories"}) ||
      journal["version"] != 2 || journal["notebookId"] != notebook_->GetId() ||
      !journal["files"].is_array() || !journal["configs"].is_array() ||
      !journal["directories"].is_array())
    return failed;
  const auto safe = [&](const fs::path &path) {
    return path.is_absolute() && EncryptionSafePath(root, path, true) == VXCORE_OK &&
           (IsPathWithin(notebook_->GetRootFolder(), PathToUtf8(path), false) ||
            IsPathWithin(GetRecycleBinPath(), PathToUtf8(path), false));
  };
  std::set<std::string> targets;
  for (const auto &file : journal["files"]) {
    if (!EncryptionExactKeys(file, {"source", "target", "sha256", "retain"}) ||
        !file["source"].is_string() || !file["target"].is_string() || !file["sha256"].is_string() ||
        !file["retain"].is_boolean())
      return failed;
    const auto source = PathFromUtf8(file["source"].get<std::string>());
    const auto target = PathFromUtf8(file["target"].get<std::string>());
    const auto hash = file["sha256"].get<std::string>();
    if (!safe(source) || !safe(target) || !targets.insert(PathToUtf8(target)).second) return failed;
    bool exists = false;
    if (!EncryptionExists(target, exists) ||
        (exists ? !EncryptionMatches(root, target, hash) : !EncryptionMatches(root, source, hash)))
      return failed;
  }
  for (const auto &config : journal["configs"]) {
    if (!EncryptionExactKeys(config, {"path", "before", "after", "sha256"})) return failed;
    const auto path = PathFromUtf8(config.at("path").get<std::string>());
    const auto after = config.at("after").get<std::string>();
    const auto hash = config.at("sha256").get<std::string>();
    bool exists = false;
    if (!safe(path) || !targets.insert(PathToUtf8(path)).second ||
        EncryptionHashBytes(after) != hash || !EncryptionExists(path, exists))
      return failed;
    const auto before = config.at("before").get<std::string>();
    if (exists ? (!EncryptionMatches(root, path, hash) && !EncryptionMatches(root, path, before))
               : !before.empty())
      return failed;
  }
  for (const auto &entry : journal["directories"]) {
    if (!EncryptionExactKeys(entry, {"source", "target"})) return failed;
    const auto target = PathFromUtf8(entry.at("target").get<std::string>());
    if (!safe(target) || !safe(PathFromUtf8(entry.at("source").get<std::string>()))) return failed;
    std::error_code ec;
    fs::create_directories(target, ec);
    if (ec) return failed;
  }
  for (const auto &file : journal["files"]) {
    const auto target = PathFromUtf8(file["target"].get<std::string>());
    const auto hash = file["sha256"].get<std::string>();
    if (EncryptionMatches(root, target, hash)) continue;
    if (CopyTransactionFile(root, PathFromUtf8(file["source"].get<std::string>()), target) !=
            VXCORE_OK ||
        !EncryptionMatches(root, target, hash))
      return failed;
  }
  for (const auto &config : journal["configs"]) {
    const auto path = PathFromUtf8(config["path"].get<std::string>());
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec || (!EncryptionMatches(root, path, config["sha256"].get<std::string>()) &&
               WriteFileAtomic(path, config["after"].get<std::string>()) != VXCORE_OK))
      return failed;
  }
  config_cache_.clear();
  {
    auto *store = notebook_->GetMetadataStore();
    if (!store) return failed;
    const fs::path metadata_root =
        PathFromUtf8(GetConfigPath(".")).parent_path().lexically_normal();
    struct AffectedFolder {
      std::string rel_path;
      FolderConfig config;
    };
    std::vector<AffectedFolder> affected;
    std::unordered_map<std::string, std::pair<std::string, FileRecord>> after_files;
    try {
      for (const auto &entry : journal["configs"]) {
        const fs::path cfg_dir =
            PathFromUtf8(entry["path"].get<std::string>()).parent_path().lexically_normal();
        const fs::path rel_fs = cfg_dir.lexically_relative(metadata_root);
        if (rel_fs.empty()) continue;
        std::string rel_path = PathToGenericUtf8(rel_fs);
        if (rel_path == ".." || rel_path.rfind("../", 0) == 0) {
          // Recycle-bin or non-live metadata config: not part of the live MetadataStore.
          continue;
        }
        if (rel_path == ".") {
          rel_path = ".";
        } else {
          rel_path = GetCleanRelativePath(rel_path);
        }
        FolderConfig after_cfg =
            FolderConfig::FromJson(nlohmann::json::parse(entry["after"].get<std::string>()));
        for (const auto &f : after_cfg.files) {
          if (!after_files.emplace(f.id, std::make_pair(after_cfg.id, f)).second) {
            return failed;
          }
        }
        affected.push_back({std::move(rel_path), std::move(after_cfg)});
      }
    } catch (const std::exception &) {
      return failed;
    }

    if (!store->BeginTransaction()) return failed;
    bool committed = false;
    struct StoreTxGuard {
      MetadataStore *s;
      bool &ok;
      ~StoreTxGuard() {
        if (!ok) s->RollbackTransaction();
      }
    } tx_guard{store, committed};

    std::function<bool(const std::string &, const FolderConfig *)> ensure_folder =
        [&](const std::string &rel_path, const FolderConfig *known_cfg) -> bool {
      std::unique_ptr<FolderConfig> loaded;
      const FolderConfig *cfg = known_cfg;
      if (!cfg) {
        if (LoadFolderConfig(rel_path, loaded) != VXCORE_OK || !loaded) return false;
        cfg = loaded.get();
      }
      std::string parent_id;
      if (rel_path != "." && !rel_path.empty()) {
        const auto [parent_rel, _] = SplitPath(rel_path);
        std::unique_ptr<FolderConfig> parent_loaded;
        const FolderConfig *parent_cfg = nullptr;
        for (const auto &af : affected) {
          if (af.rel_path == parent_rel) {
            parent_cfg = &af.config;
            break;
          }
        }
        if (!parent_cfg) {
          if (LoadFolderConfig(parent_rel, parent_loaded) != VXCORE_OK || !parent_loaded) {
            return false;
          }
          parent_cfg = parent_loaded.get();
        }
        if (!ensure_folder(parent_rel, parent_cfg)) return false;
        parent_id = parent_cfg->id;
      }
      if (!store->GetFolder(cfg->id)) {
        auto folder_rec = ToStoreFolderRecord(*cfg, parent_id);
        // Leave sync watermark stale for newly created ancestors whose direct files
        // have not been synced here, so the next SyncFolderToStore populates them.
        folder_rec.modified_utc = -1;
        if (!store->CreateFolder(folder_rec)) return false;
      }
      return true;
    };

    for (const auto &af : affected) {
      if (!ensure_folder(af.rel_path, &af.config)) return failed;
      if (!store->UpdateFolder(af.config.id, af.config.name, af.config.modified_utc,
                               af.config.metadata.dump(), true)) {
        return failed;
      }
      const std::unordered_set<std::string> keep_folders(af.config.folders.begin(),
                                                         af.config.folders.end());
      for (const auto &sf : store->ListFolders(af.config.id)) {
        if (keep_folders.find(sf.name) == keep_folders.end()) {
          if (!store->DeleteFolder(sf.id)) return failed;
        }
      }
      for (const auto &sf : store->ListFiles(af.config.id)) {
        if (after_files.find(sf.id) == after_files.end()) {
          if (!store->DeleteFile(sf.id)) return failed;
        }
      }
    }

    for (const auto &[file_id, target_entry] : after_files) {
      const auto &[dest_folder_id, file_rec] = target_entry;
      if (const auto existing = store->GetFile(file_id)) {
        if (existing->folder_id != dest_folder_id) {
          if (!store->MoveFile(file_id, dest_folder_id)) return failed;
        }
        if (!store->UpdateFile(file_rec.id, file_rec.name, file_rec.modified_utc,
                               file_rec.metadata.dump())) {
          return failed;
        }
        if (existing->tags != file_rec.tags && !store->SetFileTags(file_rec.id, file_rec.tags)) {
          return failed;
        }
        if (existing->attachments != file_rec.attachments &&
            !store->SetFileAttachments(file_rec.id, file_rec.attachments)) {
          return failed;
        }
      } else {
        if (!store->CreateFile(ToStoreFileRecord(file_rec, dest_folder_id))) return failed;
      }
    }

    if (!store->CommitTransaction()) return failed;
    committed = true;
  }
  for (const auto &file : journal["files"]) {
    if (file["retain"].get<bool>()) continue;
    const auto source = PathFromUtf8(file["source"].get<std::string>());
    bool exists = false;
    if (!EncryptionExists(source, exists)) return failed;
    if (exists) {
      if (!EncryptionMatches(root, source, file["sha256"].get<std::string>())) return failed;
      std::error_code ec;
      if (!fs::remove(source, ec) || ec) return failed;
    }
  }
  for (auto it = journal["directories"].rbegin(); it != journal["directories"].rend(); ++it) {
    const auto path = PathFromUtf8(it->at("source").get<std::string>());
    if (!safe(path)) return failed;
    std::error_code ec;
    fs::remove(path, ec);  // Empty directories only; unrelated contents are never removed.
    if (ec && ec != std::errc::no_such_file_or_directory) return failed;
  }
  return EncryptionRemoveStaging(root, directory) ? VXCORE_OK : failed;
}

}  // namespace vxcore
