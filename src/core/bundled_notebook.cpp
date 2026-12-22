#include "bundled_notebook.h"

#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "bundled_folder_manager.h"
#include "event_manager.h"
#include "event_names.h"
#include "metadata_store.h"
#include "sync/sync_encryption_guard.h"
#include "sync/sync_json_keys.h"
#include "sync/sync_types.h"
#include "sync/webdav/webdav_state.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace vxcore {
namespace {

namespace fs = std::filesystem;

constexpr const char *kStructuralChange = "structure.dirty";

bool ValidCacheEntry(const fs::path &entry, const std::string &path) {
  if (entry.filename() == kStructuralChange) return path == "1";
  return !path.empty() && entry.stem() == webdav::HashBytes(path) &&
         !PathFromUtf8(path).has_root_path() &&
         path.find_first_of(":\\\0", 0, 3) == std::string::npos && path == CleanPath(path) &&
         path != ".." && path.rfind("../", 0) != 0;
}

// Transfers, note-link saves, encryption and imports leave private transaction
// directories. Only the desktop may resolve them. The shared encryption parent
// can legitimately remain empty after the last transaction completes.
bool RecoveryPending(const fs::path &metadata) {
  const auto imports = metadata / "vx_import";
  const auto status = private_io::Status(imports);
  if (status.exists && (!status.directory || !private_io::IsEmpty(imports))) return true;
  return BundledNotebook::TransferPending(metadata);
}

// The local profile already exists. Flush the directory entry as well as the
// atomic file within it, including after a previous interrupted preparation.
VxCoreError EnsureOfflineDirectory(const fs::path &path) {
  private_io::MakeDirectory(path);
  return FlushDirectory(path.parent_path(), FileAccess::kPrivate);
}

// Bind the nonce to both the registration and the actual directory. Never put
// the remote URL (which can contain credentials) or notebook path in the marker.
std::string OfflineMarker(const Notebook &notebook, const std::string &generation,
                          const std::string &destination) {
  FileIdentity root;
  webdav::Check(
      GetFileIdentity(PathFromUtf8(notebook.GetRootFolder()), root, FileAccess::kPrivate));
  webdav::Require(root.directory);
  const auto &config = notebook.GetConfig();
  const auto binding = webdav::HashBytes(
      nlohmann::json::array({1, generation, config.id,
                             NormalizePathForComparison(CleanPath(notebook.GetRootFolder())),
                             root.device, root.low, root.high, config.sync_backend, destination})
          .dump());
  return nlohmann::json({{"version", 1}, {"generation", generation}, {"binding", binding}}).dump();
}

int64_t FileTimeToUnixMillis(const fs::file_time_type &file_time) {
  const auto system_time = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
      file_time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
  return static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(system_time.time_since_epoch())
          .count());
}

bool GetEntryUnixMillis(const fs::path &path, ReparseState reparse_state, int64_t *out_millis) {
  if (reparse_state == ReparseState::kNo) {
    std::error_code ec;
    const auto modified_time = fs::last_write_time(path, ec);
    if (ec) {
      return false;
    }
    *out_millis = FileTimeToUnixMillis(modified_time);
    return true;
  }

#ifdef _WIN32
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  FILETIME modified_time;
  const BOOL succeeded = GetFileTime(handle, nullptr, nullptr, &modified_time);
  CloseHandle(handle);
  if (!succeeded) {
    return false;
  }
  ULARGE_INTEGER ticks;
  ticks.LowPart = modified_time.dwLowDateTime;
  ticks.HighPart = modified_time.dwHighDateTime;
  constexpr uint64_t windows_epoch_offset_100ns = 116444736000000000ULL;
  if (ticks.QuadPart < windows_epoch_offset_100ns) {
    return false;
  }
  *out_millis = static_cast<int64_t>((ticks.QuadPart - windows_epoch_offset_100ns) / 10000);
  return true;
#else
  struct stat status;
  if (lstat(path.c_str(), &status) != 0) {
    return false;
  }
  *out_millis = static_cast<int64_t>(status.st_mtime) * 1000;
  return true;
#endif
}

VxCoreError RemoveRecycleBinEntry(const fs::path &path, const std::atomic_bool &cancelled,
                                  bool *out_changed, bool *out_complete) {
  *out_complete = false;
  if (cancelled.load(std::memory_order_relaxed)) {
    return VXCORE_ERR_CANCELLED;
  }

  const ReparseState reparse_state = CheckReparsePoint(PathToUtf8(path));
  if (reparse_state == ReparseState::kError) {
    VXCORE_LOG_WARN("CleanupRecycleBin: Failed to inspect %s", PathToUtf8(path).c_str());
    return VXCORE_ERR_IO;
  }

  std::error_code ec;
  if (reparse_state == ReparseState::kYes || !fs::is_directory(path, ec)) {
    if (ec) {
      VXCORE_LOG_WARN("CleanupRecycleBin: Failed to inspect entry %s: %s", PathToUtf8(path).c_str(),
                      ec.message().c_str());
      return VXCORE_ERR_IO;
    }
    const bool removed = fs::remove(path, ec);
    if (ec) {
      VXCORE_LOG_WARN("CleanupRecycleBin: Failed to remove entry %s: %s", PathToUtf8(path).c_str(),
                      ec.message().c_str());
      return VXCORE_ERR_IO;
    }
    *out_changed = *out_changed || removed;
    *out_complete = true;
    return VXCORE_OK;
  }

  VxCoreError result = VXCORE_OK;
  fs::directory_iterator iterator(path, ec);
  if (ec) {
    VXCORE_LOG_WARN("CleanupRecycleBin: Failed to enumerate %s: %s", PathToUtf8(path).c_str(),
                    ec.message().c_str());
    return VXCORE_ERR_IO;
  }

  const fs::directory_iterator end;
  while (iterator != end) {
    if (cancelled.load(std::memory_order_relaxed)) {
      return VXCORE_ERR_CANCELLED;
    }

    const fs::path child_path = iterator->path();
    iterator.increment(ec);
    if (ec) {
      VXCORE_LOG_WARN("CleanupRecycleBin: Failed to continue enumerating %s: %s",
                      PathToUtf8(path).c_str(), ec.message().c_str());
      result = VXCORE_ERR_IO;
      break;
    }

    bool child_complete = false;
    const VxCoreError child_error =
        RemoveRecycleBinEntry(child_path, cancelled, out_changed, &child_complete);
    if (child_error == VXCORE_ERR_CANCELLED) {
      return child_error;
    }
    if (child_error != VXCORE_OK) {
      result = VXCORE_ERR_IO;
    }
  }

  if (cancelled.load(std::memory_order_relaxed)) {
    return VXCORE_ERR_CANCELLED;
  }

  const bool removed = fs::remove(path, ec);
  if (ec) {
    VXCORE_LOG_WARN("CleanupRecycleBin: Failed to remove directory %s: %s",
                    PathToUtf8(path).c_str(), ec.message().c_str());
    return VXCORE_ERR_IO;
  }
  *out_changed = *out_changed || removed;
  *out_complete = true;
  return result;
}

}  // namespace

const char *BundledNotebook::kMetadataFolderName = "vx_notebook";

bool BundledNotebook::TransferPending(const fs::path &metadata) {
  const auto transfers = metadata / "vx_transfer";
  if (!private_io::Exists(transfers)) return false;
  for (const auto &entry : fs::directory_iterator(transfers)) {
    if (entry.path().filename() != "encryption" || !private_io::IsDirectory(entry.path()) ||
        !private_io::IsEmpty(entry.path()))
      return true;
  }
  return false;
}

BundledNotebook::BundledNotebook(const std::string &local_data_folder,
                                 const std::string &root_folder)
    : Notebook(local_data_folder, root_folder, NotebookType::Bundled) {
  folder_manager_ = std::make_unique<BundledFolderManager>(this);
}

VxCoreError BundledNotebook::Create(const std::string &local_data_folder,
                                    const std::string &root_folder,
                                    const NotebookConfig *overridden_config,
                                    std::unique_ptr<Notebook> &out_notebook) {
  auto notebook =
      std::unique_ptr<BundledNotebook>(new BundledNotebook(local_data_folder, root_folder));
  if (overridden_config) {
    notebook->config_ = *overridden_config;
  }
  auto error = notebook->InitOnCreation();
  if (error != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to init bundled notebook on creation: root=%s, error=%d",
                     root_folder.c_str(), error);
    return error;
  }
  out_notebook = std::move(notebook);
  return VXCORE_OK;
}

VxCoreError BundledNotebook::InitOnCreation() {
  EnsureId();
  config_.encryption_initialized = false;

  try {
    auto localDataPath = PathFromUtf8(GetLocalDataFolder());
    std::filesystem::create_directories(localDataPath);

    auto metadataPath = PathFromUtf8(GetMetadataFolder());
    std::filesystem::create_directories(metadataPath);
  } catch (const std::filesystem::filesystem_error &) {
    VXCORE_LOG_ERROR("Failed to create bundled notebook meta folders: root=%s",
                     root_folder_.c_str());
    return VXCORE_ERR_IO;
  }

  auto err = PersistConfig(config_, true);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to save bundled notebook config: root=%s, error=%d",
                     root_folder_.c_str(), err);
    return err;
  }

  // Initialize MetadataStore
  err = InitMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to initialize MetadataStore: root=%s, error=%d", root_folder_.c_str(),
                     err);
    return err;
  }

  // Sync tags from NotebookConfig to MetadataStore
  err = SyncTagsToMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_WARN("Tag sync failed on creation: root=%s, error=%d", root_folder_.c_str(), err);
    // Continue anyway - tags will be synced on next open
  }

  err = folder_manager_->InitOnCreation();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to initialize bundled notebook folder manager: root=%s, error=%d",
                     root_folder_.c_str(), err);
  }
  return err;
}

VxCoreError BundledNotebook::Open(const std::string &local_data_folder,
                                  const std::string &root_folder,
                                  std::unique_ptr<Notebook> &out_notebook,
                                  const std::string *headless_id,
                                  const std::string *downloaded_id) {
  auto notebook =
      std::unique_ptr<BundledNotebook>(new BundledNotebook(local_data_folder, root_folder));
  if (headless_id && !private_io::IsRegularFile(PathFromUtf8(notebook->GetConfigPath()))) {
    return VXCORE_ERR_NOT_FOUND;
  }
  auto err = notebook->LoadConfig();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to load bundled notebook config: root=%s, error=%d",
                     root_folder.c_str(), err);
    return err;
  }
  if (downloaded_id && notebook->GetId() != *downloaded_id) return VXCORE_ERR_INVALID_STATE;

  if (headless_id) {
    if (notebook->GetId() != *headless_id) return VXCORE_ERR_NOT_FOUND;
    const auto metadata = PathFromUtf8(notebook->GetMetadataFolder());
    if (RecoveryPending(metadata)) return VXCORE_ERR_INVALID_STATE;
    notebook->headless_ = true;
    err = notebook->InitMetadataStore();
    if (err != VXCORE_OK) return err;
    err = notebook->GetFolderManager()->RecoverOfflineChange();
    if (err != VXCORE_OK) return err;
    err = notebook->SyncTagsToMetadataStore();
    if (err != VXCORE_OK) return err;
    out_notebook = std::move(notebook);
    return VXCORE_OK;
  }

  try {
    auto localDataPath = PathFromUtf8(notebook->GetLocalDataFolder());
    std::filesystem::create_directories(localDataPath);

    auto metadataPath = PathFromUtf8(notebook->GetMetadataFolder());
    std::filesystem::create_directories(metadataPath);
  } catch (const std::filesystem::filesystem_error &) {
    VXCORE_LOG_ERROR("Failed to create bundled notebook meta folders: root=%s",
                     notebook->root_folder_.c_str());
    return VXCORE_ERR_IO;
  }

  // Initialize MetadataStore
  err = notebook->InitMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to initialize MetadataStore on open: root=%s, error=%d",
                     root_folder.c_str(), err);
    return err;
  }

  err = notebook->GetFolderManager()->RecoverOfflineChange();
  if (err != VXCORE_OK) return err;

  // Repair transfer/import journals before tag synchronization. Transfer
  // recovery may restore notebook config bytes containing tag definitions.
  if (auto *bundled_folder_manager =
          dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager())) {
    int transfer_recovered = 0;
    const VxCoreError transfer_recover_err =
        bundled_folder_manager->RecoverTransfers(&transfer_recovered);
    if (transfer_recover_err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Transfer recovery failed on open: root=%s, error=%d", root_folder.c_str(),
                       transfer_recover_err);
      return transfer_recover_err;
    }
    if (transfer_recovered > 0) {
      err = notebook->LoadConfig();
      if (err != VXCORE_OK) {
        return err;
      }
      if (downloaded_id && notebook->GetId() != *downloaded_id) return VXCORE_ERR_INVALID_STATE;
      VXCORE_LOG_INFO("Recovered %d incomplete node transfer(s) on open: root=%s",
                      transfer_recovered, root_folder.c_str());
    }

    int recovered = 0;
    const VxCoreError recover_err = bundled_folder_manager->RecoverImports(&recovered);
    if (recover_err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Import recovery failed on open: root=%s, error=%d", root_folder.c_str(),
                       recover_err);
      return recover_err;
    } else if (recovered > 0) {
      VXCORE_LOG_INFO("Recovered %d incomplete folder import(s) on open: root=%s", recovered,
                      root_folder.c_str());
    }
  }

  // Sync tags from the recovered NotebookConfig to MetadataStore if needed.
  err = notebook->SyncTagsToMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_WARN("Tag sync failed on open: root=%s, error=%d", root_folder.c_str(), err);
    // Continue anyway - tags will be synced on next open or RebuildCache
  }

  // Refresh the persistent index before restoring buffers or serving UUIDs.
  // Structural changes can invalidate every path in a moved subtree.
  bool structural = false;
  try {
    err = notebook->RefreshOfflineCache(structural);
  } catch (const webdav::Failure &failure) {
    err = failure.error;
  } catch (const fs::filesystem_error &) {
    err = VXCORE_ERR_IO;
  }
  if (err != VXCORE_OK) {
    VXCORE_LOG_WARN("Offline metadata refresh pending: error=%d", err);
    if (structural) return err;
  }

  out_notebook = std::move(notebook);
  return VXCORE_OK;
}

fs::path BundledNotebook::OfflineCacheDirectory() const {
  const auto key =
      nlohmann::json::array({GetId(), NormalizePathForComparison(CleanPath(root_folder_))});
  return PathFromUtf8(local_data_folder_) / "offline" / ("cache-" + webdav::HashBytes(key.dump()));
}

fs::path BundledNotebook::OfflineSyncPath() const {
  return PathFromUtf8(local_data_folder_) / "offline" / (webdav::HashBytes(GetId()) + ".json");
}

VxCoreError BundledNotebook::CheckOfflineRoute(const std::string &destination,
                                               VxCoreDavUrlNormalizer normalize) const {
  const auto path = PathFromUtf8(GetConfigPath());
  if (!private_io::IsRegularFile(path)) return VXCORE_ERR_NOT_FOUND;
  nlohmann::json current;
  const auto error = LoadJsonFile(path, current);
  if (error != VXCORE_OK) return error;
  if (!current.is_object() || current.at(kJsonKeyId) != GetId() ||
      current.value(kJsonKeySyncEnabled, false) != config_.sync_enabled ||
      current.value(kJsonKeySyncBackend, std::string()) != config_.sync_backend)
    return VXCORE_ERR_INVALID_STATE;
  const auto url = current.value(kJsonKeySyncRemoteUrl, std::string());
  if (url != config_.sync_remote_url &&
      SyncRouteIdentity(config_.sync_backend, url, normalize) != destination)
    return VXCORE_ERR_INVALID_STATE;
  if (config_.sync_enabled && (config_.sync_backend.empty() || config_.sync_remote_url.empty()))
    return VXCORE_ERR_INVALID_STATE;
  return VXCORE_OK;
}

VxCoreError BundledNotebook::PendingOfflineSync(std::string &generation, const char *acknowledge,
                                                const std::string &destination,
                                                VxCoreDavUrlNormalizer normalize) const {
  const auto path = OfflineSyncPath();
  if (!private_io::Exists(path)) return acknowledge ? VXCORE_ERR_NOT_FOUND : VXCORE_OK;
  if (!config_.sync_enabled) return VXCORE_ERR_SYNC_NOT_ENABLED;
  if (ReadOnlyFlag()) return VXCORE_ERR_READ_ONLY;
  const auto error = CheckOfflineRoute(destination, normalize);
  if (error != VXCORE_OK) return error;
  FileIdentity identity;
  if (GetFileIdentity(path, identity, FileAccess::kPrivate) != VXCORE_OK || identity.directory ||
      identity.links != 1)
    return VXCORE_ERR_INVALID_STATE;
  const auto bytes = webdav::ReadBytes(path, 512, FileAccess::kPrivate);
  const auto marker = nlohmann::json::parse(bytes);
  generation = marker.at("generation").get<std::string>();
  if (!EncryptedNote::IsCanonicalUuid(generation) ||
      bytes != OfflineMarker(*this, generation, destination))
    return VXCORE_ERR_INVALID_STATE;
  if (!acknowledge) return VXCORE_OK;
  if (generation != acknowledge) return VXCORE_ERR_INVALID_STATE;
  if (!private_io::Remove(path)) return VXCORE_ERR_NOT_FOUND;
  return FlushDirectory(path.parent_path(), FileAccess::kPrivate);
}

VxCoreError BundledNotebook::CheckOwnerState(bool closing) const {
  if (RecoveryPending(PathFromUtf8(GetMetadataFolder()))) return VXCORE_ERR_INVALID_STATE;
  if ((closing || !config_.sync_enabled) && private_io::Exists(OfflineSyncPath()))
    return VXCORE_ERR_INVALID_STATE;
  const auto cache = OfflineCacheDirectory();
  bool valid = true;
  if (private_io::Exists(cache)) {
    private_io::VisitDirectory(cache, [&](const fs::path &entry) {
      if (entry.extension() == ".dirty" &&
          !ValidCacheEntry(entry, webdav::ReadBytes(entry, 128 * 1024, FileAccess::kPrivate)))
        valid = false;
    });
  }
  if (!valid) return VXCORE_ERR_INVALID_STATE;
  return closing ? CheckNotebookSyncReconfiguration(GetMetadataFolder()) : VXCORE_OK;
}

VxCoreError BundledNotebook::ValidateIndex() {
  // Validate all authoritative metadata paths and IDs before a recursive load.
  std::vector<std::string> ids;
  return static_cast<BundledFolderManager *>(GetFolderManager())->CollectAllNodeIds(ids);
}

VxCoreError BundledNotebook::PrepareOwnerMutation(VxCoreDavUrlNormalizer normalize) {
  auto error = ValidateIndex();
  if (error != VXCORE_OK) return error;
  error = RecordOfflineWrite({}, normalize);
  if (error != VXCORE_OK) return error;

  // Discovery's filtered folder objects must never be written back. Warm the
  // private DB from complete authoritative configs, including any M6 edits.
  // Keep legacy tag timestamp backfill disabled until preparation is complete.
  auto *folders = static_cast<BundledFolderManager *>(GetFolderManager());
  folders->ClearCache();
  struct RestoreDiscovery {
    bool &flag;
    ~RestoreDiscovery() { flag = true; }
  };
  {
    RestoreDiscovery restore{headless_};
    headless_ = false;
    error = folders->SyncMetadataStoreFromConfigs();
  }
  if (error != VXCORE_OK) return error;
  ResetTagIndex();
  error = SyncTagsToMetadataStore(true);
  if (error != VXCORE_OK) folders->ClearCache();
  return error;
}

VxCoreError BundledNotebook::RecordOfflineWrite(const std::string &path,
                                                VxCoreDavUrlNormalizer normalize) {
  if (RecoveryPending(PathFromUtf8(GetMetadataFolder()))) return VXCORE_ERR_BUSY;
  auto error = CheckNotebookSyncReconfiguration(GetMetadataFolder());
  if (error != VXCORE_OK) return error;
  const auto destination =
      SyncRouteIdentity(config_.sync_backend, config_.sync_remote_url, normalize);
  error = CheckOfflineRoute(destination, normalize);
  if (error != VXCORE_OK) return error;
  if (!path.empty()) {
    const auto *folders = static_cast<BundledFolderManager *>(GetFolderManager());
    FileIdentity config;
    error = GetFileIdentity(PathFromUtf8(folders->TransferGetConfigPath(SplitPath(path).first)),
                            config, FileAccess::kPrivate);
    if (error != VXCORE_OK) return error;
    if (config.directory || config.links != 1) return VXCORE_ERR_UNSUPPORTED;
  }

  const auto cache = OfflineCacheDirectory();
  error = EnsureOfflineDirectory(cache.parent_path());
  if (error != VXCORE_OK) return error;
  if (config_.sync_enabled) {
    // Never overwrite an unreadable intent or silently reassign it to another remote.
    std::string previous;
    error = PendingOfflineSync(previous, nullptr, destination, normalize);
    if (error != VXCORE_OK) return error;
    error = WriteFileAtomic(OfflineSyncPath(), OfflineMarker(*this, webdav::NewId(), destination),
                            FileAccess::kPrivate);
    if (error != VXCORE_OK) return error;
  }
  error = EnsureOfflineDirectory(cache);
  if (error != VXCORE_OK) return error;
  if (path.empty()) return WriteFileAtomic(cache / kStructuralChange, "1", FileAccess::kPrivate);
  return WriteFileAtomic(cache / (webdav::HashBytes(path) + ".dirty"), path, FileAccess::kPrivate);
}

VxCoreError BundledNotebook::RefreshOfflineCache(bool &structural_change) {
  const auto directory = OfflineCacheDirectory();
  if (!private_io::Exists(directory)) return VXCORE_OK;
  auto *folders = static_cast<BundledFolderManager *>(GetFolderManager());
  std::unordered_set<std::string> refreshed;
  std::vector<fs::path> entries;
  private_io::VisitDirectory(directory, [&](const fs::path &entry) {
    if (entry.filename() == kStructuralChange) structural_change = true;
    if (entry.extension() == ".dirty") entries.push_back(entry);
  });
  const auto structural = directory / kStructuralChange;
  if (structural_change) {
    if (!ValidCacheEntry(structural, webdav::ReadBytes(structural, 1, FileAccess::kPrivate)))
      return VXCORE_ERR_INVALID_STATE;
    auto error = ValidateIndex();
    if (error != VXCORE_OK) return error;
    error = RebuildCache();
    if (error != VXCORE_OK) return error;
    // This generation supersedes file intents even when their old parents
    // no longer exist. Remove the full invalidation last for crash safety.
    for (const auto &entry : entries) {
      if (entry.filename() != kStructuralChange) private_io::Remove(entry);
    }
    private_io::Remove(structural);
    if (private_io::IsEmpty(directory)) private_io::Remove(directory);
    return VXCORE_OK;
  }
  for (const auto &entry : entries) {
    const auto path = webdav::ReadBytes(entry, 128 * 1024, FileAccess::kPrivate);
    if (!ValidCacheEntry(entry, path)) return VXCORE_ERR_INVALID_STATE;
    const auto parent = SplitPath(path).first;
    if (refreshed.insert(parent).second) {
      // A cold cache needs the ancestor UUID chain, but not unrelated subtrees.
      // Force the final folder even when a rename shared its previous millisecond.
      std::string folder = ".", parent_id;
      const auto relative = PathFromUtf8(parent);
      auto component = relative.begin();
      for (;;) {
        const bool leaf = folder == parent || parent.empty();
        if (!private_io::IsRegularFile(PathFromUtf8(folders->TransferGetConfigPath(folder))))
          return VXCORE_ERR_NOT_FOUND;
        std::unique_ptr<FolderConfig> config;
        const auto error = folders->PrepareTagFolder(folder, parent_id, config, leaf);
        if (error != VXCORE_OK) return error;
        if (leaf) break;
        const auto child = PathToUtf8(*component++);
        if (std::find(config->folders.begin(), config->folders.end(), child) ==
            config->folders.end())
          return VXCORE_ERR_NOT_FOUND;
        parent_id = std::move(config->id);
        folder = ConcatenatePaths(folder, child);
      }
    }
    // A vetoed create or a superseded rename has no file at this path. The
    // refreshed folder, not the intent, determines what actually committed.
    const auto file = metadata_store_->GetFileByPath(path);
    if (file && !metadata_store_->InvalidateMarkdownTags(file->id)) return VXCORE_ERR_DATABASE;
    private_io::Remove(entry);
  }
  if (private_io::IsEmpty(directory)) private_io::Remove(directory);
  return VXCORE_OK;
}

std::string BundledNotebook::GetMetadataFolder() const {
  return ConcatenatePaths(root_folder_, kMetadataFolderName);
}

std::string BundledNotebook::GetConfigPath() const {
  return ConcatenatePaths(GetMetadataFolder(), kConfigFileName);
}

VxCoreError BundledNotebook::LoadConfig() {
  const std::string cfg_path = GetConfigPath();
  std::ifstream file(PathFromUtf8(cfg_path));
  if (!file.is_open()) {
    const int saved_errno = errno;
    const bool exists = PathExists(cfg_path);
    const bool is_regular = IsRegularFile(cfg_path);
    VXCORE_LOG_WARN(
        "LoadConfig: open failed for cfg_path=%s exists=%d is_regular=%d errno=%d (%s) "
        "[hint: if path is under OneDrive, check 'Always keep on this device']",
        cfg_path.c_str(), exists ? 1 : 0, is_regular ? 1 : 0, saved_errno,
        std::strerror(saved_errno));
    return VXCORE_ERR_IO;
  }

  try {
    nlohmann::json json;
    file >> json;
    auto config = NotebookConfig::FromJson(json);
    if (config.id.empty()) {
      return VXCORE_ERR_INVALID_STATE;
    }
    config_ = config;
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError BundledNotebook::UpdateConfig(const NotebookConfig &config) {
  return PersistConfig(config, false);
}

std::string BundledNotebook::SerializeConfig(const nlohmann::json &persisted) {
  auto serialized = persisted.dump(2);
#ifdef _WIN32
  // Preserve the previous text-mode stream's formatting newlines on Windows.
  // JSON string newlines are escaped and must remain untouched.
  std::string windows_serialized;
  windows_serialized.reserve(serialized.size() +
                             std::count(serialized.cbegin(), serialized.cend(), '\n'));
  for (const char ch : serialized) {
    if (ch == '\n') windows_serialized += '\r';
    windows_serialized += ch;
  }
  return windows_serialized;
#else
  return serialized;
#endif
}

VxCoreError BundledNotebook::PersistConfig(const NotebookConfig &config,
                                           bool update_encryption_marker) {
  if (CheckWritable() != VXCORE_OK) { return CheckWritable(); }

  assert(config_.id == config.id);

  try {
    // Copy before publication: callers may pass config_ itself during creation/tag updates.
    auto candidate = config;
    nlohmann::json persisted = nlohmann::json::object();
    std::error_code ec;
    const bool exists = std::filesystem::exists(PathFromUtf8(GetConfigPath()), ec);
    if (ec || (!exists && !update_encryption_marker)) return VXCORE_ERR_IO;
    if (exists) {
      const auto error = LoadJsonFile(PathFromUtf8(GetConfigPath()), persisted);
      if (error != VXCORE_OK) return error;
      if (!persisted.is_object() || persisted.value(kJsonKeyId, std::string()) != config_.id) {
        return VXCORE_ERR_INVALID_STATE;
      }
      std::optional<bool> current;
      if (persisted.contains(kJsonKeyEncryptionInitialized)) {
        const auto &marker = persisted.at(kJsonKeyEncryptionInitialized);
        if (!marker.is_boolean()) return VXCORE_ERR_JSON_PARSE;
        current = marker.get<bool>();
      }
      // Even internal tag edits may carry a stale false marker. Ordinary config
      // edits preserve fresh disk state, including unknown; initialized is sticky.
      if (!update_encryption_marker || current == true) {
        candidate.encryption_initialized = current;
      }
    }
    // Preserve unrelated persisted fields, including fields from newer consumers.
    const auto fields = candidate.ToJson();
    const bool tags_changed = metadata_store_ && persisted[kJsonKeyTags] != fields.at(kJsonKeyTags);
    persisted.update(fields);
    const auto error = WriteFileAtomic(PathFromUtf8(GetConfigPath()), SerializeConfig(persisted));
    if (error != VXCORE_OK) return error;
    config_ = std::move(candidate);
    // Ordinary config edits retain their best-effort cache policy.
    OnConfigPublished(tags_changed);
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError BundledNotebook::ReloadAfterSync() {
  try {
    std::ifstream file(PathFromUtf8(GetConfigPath()), std::ios::binary);
    if (!file) return VXCORE_ERR_IO;
    const auto json = nlohmann::json::parse(file);
    if (!json.is_object()) return VXCORE_ERR_INVALID_STATE;
    auto candidate = NotebookConfig::FromJson(json);
    if (!EncryptedNote::IsCanonicalUuid(candidate.id) || candidate.id != config_.id ||
        candidate.name.empty()) {
      return VXCORE_ERR_INVALID_STATE;
    }
    // Apply has already restored this device's routing in the installed representation.
    // Do not use UpdateConfig: refresh is not a new local mutation.
    config_ = std::move(candidate);
    folder_manager_->ClearCache();
    return RebuildCache();
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError BundledNotebook::RebuildCache() {
  auto *bundled_folder_manager = dynamic_cast<BundledFolderManager *>(folder_manager_.get());
  if (!bundled_folder_manager) {
    VXCORE_LOG_ERROR("RebuildCache: folder_manager is not BundledFolderManager");
    return VXCORE_ERR_INVALID_STATE;
  }
  const auto error = bundled_folder_manager->SyncMetadataStoreFromConfigs();
  if (error != VXCORE_OK) return error;
  ResetTagIndex();
  return SyncTagsToMetadataStore(true);
}

std::string BundledNotebook::GetRecycleBinPath() const {
  auto *bundled_folder_manager = dynamic_cast<BundledFolderManager *>(folder_manager_.get());
  if (!bundled_folder_manager) {
    VXCORE_LOG_ERROR("GetRecycleBinPath: folder_manager is not BundledFolderManager");
    return "";
  }
  return bundled_folder_manager->GetRecycleBinPath();
}

VxCoreError BundledNotebook::EmptyRecycleBin() {
  if (CheckWritable() != VXCORE_OK) { return CheckWritable(); }

  std::string recycle_bin_path = GetRecycleBinPath();
  try {
    auto rb_path = PathFromUtf8(recycle_bin_path);
    if (!std::filesystem::exists(rb_path)) {
      return VXCORE_OK;  // Nothing to empty
    }
    for (const auto &entry : std::filesystem::directory_iterator(rb_path)) {
      std::filesystem::remove_all(entry.path());
    }
    VXCORE_LOG_INFO("EmptyRecycleBin: Cleared recycle bin at %s", recycle_bin_path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("EmptyRecycleBin: Failed to empty recycle bin: %s", e.what());
    return VXCORE_ERR_IO;
  }
}

VxCoreError BundledNotebook::CleanupRecycleBinPath(const std::string &recycle_bin_path,
                                                   int64_t cutoff_utc_ms,
                                                   const std::atomic_bool &cancelled,
                                                   int *out_removed_count, bool *out_changed) {
  int removed_count = 0;
  bool changed = false;
  if (out_removed_count) {
    *out_removed_count = 0;
  }
  if (out_changed) {
    *out_changed = false;
  }
  if (recycle_bin_path.empty() || cutoff_utc_ms < 0) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const fs::path recycle_bin = PathFromUtf8(recycle_bin_path);
  std::error_code ec;
  const bool exists = fs::exists(recycle_bin, ec);
  if (ec) {
    VXCORE_LOG_WARN("CleanupRecycleBin: Failed to inspect recycle bin %s: %s",
                    recycle_bin_path.c_str(), ec.message().c_str());
    return VXCORE_ERR_IO;
  }
  if (!exists) {
    return VXCORE_OK;
  }

  VxCoreError result = VXCORE_OK;
  fs::directory_iterator iterator(recycle_bin, ec);
  if (ec) {
    VXCORE_LOG_WARN("CleanupRecycleBin: Failed to enumerate recycle bin %s: %s",
                    recycle_bin_path.c_str(), ec.message().c_str());
    return VXCORE_ERR_IO;
  }

  const fs::directory_iterator end;
  while (iterator != end) {
    if (cancelled.load(std::memory_order_relaxed)) {
      result = VXCORE_ERR_CANCELLED;
      break;
    }

    const fs::path entry_path = iterator->path();
    iterator.increment(ec);
    if (ec) {
      VXCORE_LOG_WARN("CleanupRecycleBin: Failed to continue enumerating %s: %s",
                      recycle_bin_path.c_str(), ec.message().c_str());
      result = VXCORE_ERR_IO;
      break;
    }

    const ReparseState reparse_state = CheckReparsePoint(PathToUtf8(entry_path));
    int64_t modified_utc_ms = 0;
    if (reparse_state == ReparseState::kError ||
        !GetEntryUnixMillis(entry_path, reparse_state, &modified_utc_ms)) {
      VXCORE_LOG_WARN("CleanupRecycleBin: Failed to read timestamp for %s",
                      PathToUtf8(entry_path).c_str());
      result = VXCORE_ERR_IO;
      continue;
    }
    if (modified_utc_ms >= cutoff_utc_ms) {
      continue;
    }

    bool complete = false;
    const VxCoreError remove_error =
        RemoveRecycleBinEntry(entry_path, cancelled, &changed, &complete);
    if (complete) {
      ++removed_count;
    }
    if (remove_error == VXCORE_ERR_CANCELLED) {
      result = remove_error;
      break;
    }
    if (remove_error != VXCORE_OK) {
      result = VXCORE_ERR_IO;
    }
  }

  if (cancelled.load(std::memory_order_relaxed)) {
    result = VXCORE_ERR_CANCELLED;
  }
  if (out_removed_count) {
    *out_removed_count = removed_count;
  }
  if (out_changed) {
    *out_changed = changed;
  }
  return result;
}

}  // namespace vxcore
