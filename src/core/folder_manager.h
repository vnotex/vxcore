#ifndef VXCORE_FOLDER_MANAGER_H
#define VXCORE_FOLDER_MANAGER_H

#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_set>

#include "folder.h"
#include "notebook.h"
#include "utils/file_utils.h"
#include "vxcore/vxcore_types.h"

namespace vxcore {

class EventManager;
class Notebook;
struct StoreFileRecord;

class FolderManager {
 public:
  explicit FolderManager(Notebook *notebook) : notebook_(notebook) {}

  virtual ~FolderManager() = default;

  void SetEventManager(EventManager *event_manager) { event_manager_ = event_manager; }

  virtual VxCoreError InitOnCreation() { return VXCORE_OK; }

  // Called on open, before discovery can reconcile names with the identity store.
  // Headless readers exclude interrupted changes; only desktop open repairs them.
  VxCoreError RecoverOfflineChange();

  virtual VxCoreError GetFolderConfig(const std::string &folder_path,
                                      std::string &out_config_json) = 0;

  virtual VxCoreError CreateFolder(const std::string &parent_path, const std::string &folder_name,
                                   std::string &out_folder_id) = 0;

  // Create all folders in the path if they don't exist.
  // Returns the ID of the final (leaf) folder.
  virtual VxCoreError CreateFolderPath(const std::string &folder_path, std::string &out_folder_id);

  virtual VxCoreError DeleteFolder(const std::string &folder_path) = 0;

  virtual VxCoreError UpdateFolderMetadata(const std::string &folder_path,
                                           const std::string &metadata_json) = 0;

  // Update timestamps on a node (file or folder).
  // If created_utc <= 0, the existing created_utc is preserved.
  // If modified_utc <= 0, the existing modified_utc is preserved.
  virtual VxCoreError UpdateNodeTimestamps(const std::string &node_path, int64_t created_utc,
                                           int64_t modified_utc) = 0;

  virtual VxCoreError GetFolderMetadata(const std::string &folder_path,
                                        std::string &out_metadata_json) = 0;

  virtual VxCoreError RenameFolder(const std::string &folder_path, const std::string &new_name) = 0;

  virtual VxCoreError MoveFolder(const std::string &src_path,
                                 const std::string &dest_parent_path) = 0;

  virtual VxCoreError CopyFolder(const std::string &src_path, const std::string &dest_parent_path,
                                 const std::string &new_name, std::string &out_folder_id) = 0;

  virtual VxCoreError CreateFile(const std::string &folder_path, const std::string &file_name,
                                 std::string &out_file_id) = 0;

  virtual VxCoreError DeleteFile(const std::string &file_path) = 0;

  // Opt-in strict trash capability. Never dispatch through DeleteFile or the
  // legacy MoveToRecycleBin fallback. Failure keeps source or recoverable bytes;
  // recovery_required distinguishes an unresolved partial mutation from rollback.
  virtual VxCoreError TrashFile(const std::string &file_path, bool &out_trashed,
                                bool &out_recovery_required) {
    (void)file_path;
    out_trashed = false;
    out_recovery_required = false;
    return VXCORE_ERR_UNSUPPORTED;
  }

  // Move a node to recycle bin when supported by notebook type.
  // Default implementation falls back to permanent deletion.
  virtual VxCoreError MoveToRecycleBin(const std::filesystem::path &source_path);

  virtual VxCoreError UpdateFileMetadata(const std::string &file_path,
                                         const std::string &metadata_json) = 0;

  virtual VxCoreError UpdateFileTags(const std::string &file_path,
                                     const std::string &tags_json) = 0;

  virtual VxCoreError TagFile(const std::string &file_path, const std::string &tag_name) = 0;

  virtual VxCoreError UntagFile(const std::string &file_path, const std::string &tag_name) = 0;

  // Get file attachments as JSON array
  virtual VxCoreError GetFileAttachments(const std::string &file_path,
                                         std::string &out_attachments_json) = 0;

  // Update file attachments from JSON array
  virtual VxCoreError UpdateFileAttachments(const std::string &file_path,
                                            const std::string &attachments_json) = 0;

  // Add a single attachment to a file (with deduplication)
  virtual VxCoreError AddFileAttachment(const std::string &file_path,
                                        const std::string &attachment) = 0;

  // Delete a single attachment from a file
  virtual VxCoreError DeleteFileAttachment(const std::string &file_path,
                                           const std::string &attachment) = 0;

  virtual VxCoreError GetFileInfo(const std::string &file_path,
                                  std::string &out_file_info_json) = 0;

  virtual VxCoreError GetFileInfo(const std::string &file_path, const FileRecord **out_record) = 0;

  virtual VxCoreError GetFileMetadata(const std::string &file_path,
                                      std::string &out_metadata_json) = 0;

  virtual VxCoreError RenameFile(const std::string &file_path, const std::string &new_name) = 0;

  virtual VxCoreError MoveFile(const std::string &src_file_path,
                               const std::string &dest_folder_path) = 0;

  virtual VxCoreError CopyFile(const std::string &src_file_path,
                               const std::string &dest_folder_path, const std::string &new_name,
                               std::string &out_file_id) = 0;

  virtual VxCoreError ImportFile(const std::string &folder_path,
                                 const std::string &external_file_path,
                                 std::string &out_file_id) = 0;

  virtual VxCoreError ImportFolder(const std::string &dest_folder_path,
                                   const std::string &external_folder_path,
                                   const std::string &suffix_allowlist,
                                   std::string &out_folder_id) = 0;

  virtual void IterateAllFiles(
      std::function<bool(const std::string &, const FileRecord &)> callback) = 0;

  virtual VxCoreError FindFilesByTag(const std::string &tag_name, std::string &out_files_json) = 0;

  // Index a filesystem node (file or folder) into metadata.
  // The node must exist on filesystem but not be tracked in metadata.
  virtual VxCoreError IndexNode(const std::string &node_path) = 0;

  // Remove a node from metadata without touching filesystem.
  virtual VxCoreError UnindexNode(const std::string &node_path) = 0;

  struct FolderContents {
    std::vector<FileRecord> files;
    std::vector<FolderRecord> folders;
  };

  virtual VxCoreError ListFolderContents(const std::string &folder_path, bool include_folders_info,
                                         FolderContents &out_contents) = 0;

  // Lightweight read-only folder listing for search traversal.
  // Defaults to ListFolderContents(); raw notebooks override this to scan the
  // filesystem directly without mutating SQLite metadata, polling @is_cancelled
  // between entries and returning VXCORE_ERR_CANCELLED if triggered.
  virtual VxCoreError ListFolderContentsForSearch(const std::string &folder_path,
                                                  bool include_folders_info,
                                                  bool populate_timestamps,
                                                  FolderContents &out_contents,
                                                  const std::function<bool()> &is_cancelled = {}) {
    (void)populate_timestamps;
    if (is_cancelled && is_cancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    return ListFolderContents(folder_path, include_folders_info, out_contents);
  }

  // Lightweight read-only single-file lookup for explicit-input search.
  // Defaults to GetFileInfo(); raw notebooks override to avoid SQLite sync.
  virtual VxCoreError GetFileRecordForSearch(const std::string &file_path, bool populate_timestamps,
                                             FileRecord &out_record) {
    (void)populate_timestamps;
    const FileRecord *record = nullptr;
    const VxCoreError err = GetFileInfo(file_path, &record);
    if (err != VXCORE_OK) {
      return err;
    }
    if (record) {
      out_record = *record;
    }
    return VXCORE_OK;
  }

  // Populates @out_paths with normalized relative paths of files carrying an
  // "encrypted" metadata marker in the store (read-only). Default is a no-op.
  virtual void GetEncryptedMarkedPaths(std::unordered_set<std::string> &out_paths) {
    (void)out_paths;
  }

  // Optional read-only metadata enrichment for retained search matches (e.g.
  // filesystem timestamps and existing cached UUIDs for raw notebooks).
  virtual void EnrichSearchMatch(const std::string &relative_path, bool is_folder,
                                 std::string &io_id, int64_t &io_created_utc,
                                 int64_t &io_modified_utc, bool populate_timestamps = true) {
    (void)relative_path;
    (void)is_folder;
    (void)io_id;
    (void)io_created_utc;
    (void)io_modified_utc;
    (void)populate_timestamps;
  }

  // Atomically rewrite the order of a folder's children (files / subfolders)
  // in its persisted config. The submitted JSON has shape:
  //   {"folders":["<name1>", ...], "files":["<name1>", ...]}
  // Either key is OPTIONAL; a missing key means "do NOT touch that sub-array".
  // When a key IS present, its array MUST be an EXACT permutation of the
  // folder's existing children of that kind (no add / remove / rename — use
  // the dedicated APIs for those). A mismatch returns
  // VXCORE_ERR_PERMUTATION_MISMATCH and leaves disk untouched.
  //
  // A no-op (every present sub-array already matches the current order
  // exactly) returns VXCORE_OK WITHOUT writing to disk and WITHOUT emitting
  // any event.
  //
  // On the success path the implementation persists the new order via the
  // notebook-type's normal "save folder config" path (so the umbrella
  // folder.config_changed event still fires for auto-sync) and ALSO emits
  // the dedicated folder.children_reordered structural event.
  virtual VxCoreError SetChildrenOrder(const std::string &folder_path,
                                       const std::string &ordered_json) = 0;

  // List external (unindexed) filesystem nodes in a folder.
  // External nodes exist on filesystem but are not tracked in metadata.
  // Returns files and folders that are present on disk but not in FolderConfig.
  virtual VxCoreError ListExternalNodes(const std::string &folder_path,
                                        FolderContents &out_contents) = 0;

  virtual void ClearCache() = 0;

  // Invalidate any cached index metadata for @folder_path so the next read
  // reloads it from disk. Default is a no-op (e.g. raw notebooks have no
  // per-folder vx.json cache).
  virtual void InvalidateFolderCache(const std::string &folder_path) { (void)folder_path; }

  // Reload @folder_path's index metadata from disk (invalidating cache and
  // reconciling derived store state). Default is a no-op returning VXCORE_OK.
  virtual VxCoreError ReloadFolderFromDisk(const std::string &folder_path) {
    (void)folder_path;
    return VXCORE_OK;
  }

  // Re-validates whether @relative_path is still indexed by reloading the
  // authoritative index (vx.json) from disk. For non-root folders, verifies
  // membership in the freshly loaded parent folder's index (not merely a
  // surviving child vx.json). Reconciles the derived store for the reloaded
  // parent. Default returns VXCORE_OK (raw notebooks have no vx.json).
  virtual VxCoreError ReloadAndCheckIndexed(const std::string &relative_path,
                                            bool *out_is_folder = nullptr) {
    (void)relative_path;
    (void)out_is_folder;
    return VXCORE_OK;
  }

  // Get the public assets folder path for a file.
  // The path is resolved based on notebook's assetsFolder config and file's parent folder.
  // Config can be: simple folder name, relative path, or absolute path.
  std::string GetPublicAssetsFolder(const std::string &file_path) const;

  // Get the concrete assets folder path for a file (public folder + file's UUID).
  // Returns empty string if file not found.
  std::string GetAssetsFolder(const std::string &file_path);

  // Get an available name for a new node (file or folder) in a folder.
  // If new_name is available, returns it directly.
  // If new_name exists, tries new_name_1, new_name_2, etc. until an available name is found.
  // For files with extensions, the suffix is inserted before the extension (e.g., file_1.txt).
  // folder_path: Path relative to notebook root ("." for root)
  // new_name: Desired name for the new node
  // out_available_name: Receives the available name
  VxCoreError GetAvailableName(const std::string &folder_path, const std::string &new_name,
                               std::string &out_available_name);

  // Returns whether the node's CONTENT currently exists on disk with the
  // expected type (file vs folder). The default implementation returns true
  // ("do not gate"), so notebook types that self-heal or do not track on-disk
  // presence (e.g. raw notebooks) are unaffected without any change. Bundled
  // notebooks override this to detect indexed-but-missing nodes.
  virtual bool NodeContentExistsOnDisk(const std::string &relative_path, bool is_folder) const {
    (void)relative_path;
    (void)is_folder;
    return true;
  }

 protected:
  // Blocks subsequent operations; not evidence that any particular note was published.
  bool OfflineChangePending() const { return offline_change_pending_; }

  inline std::string GetCleanRelativePath(const std::string &path) const {
    return notebook_->GetCleanRelativePath(path);
  }

  // Empty old_name denotes a new file. Authorize the exact operation before
  // consulting the index, then publish content and its identity together.
  VxCoreError CheckFileChange(const std::string &folder, const std::string &old_name,
                              const std::string &name) const;
  struct FolderConfigChange {
    std::filesystem::path path;
    std::string before, after;
  };
  VxCoreError CommitFileChange(const std::string &folder, const std::string &old_name,
                               const StoreFileRecord &file,
                               const FolderConfigChange *config = nullptr);

  void EmitEvent(const char *event_name, const nlohmann::json &data);

  Notebook *notebook_ = nullptr;
  EventManager *event_manager_ = nullptr;

 private:
  bool offline_change_pending_ = false;
};

}  // namespace vxcore

#endif
