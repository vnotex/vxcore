#ifndef VXCORE_BUNDLED_FOLDER_MANAGER_H
#define VXCORE_BUNDLED_FOLDER_MANAGER_H

#include <filesystem>
#include <map>
#include <memory>
#include <string>

#include "folder.h"
#include "folder_manager.h"
#include "note_links.h"
#include "vxcore/vxcore_types.h"

namespace vxcore {

class Notebook;
class NodeTransfer;
struct FileTypesConfig;

class BundledFolderManager : public FolderManager {
 public:
  explicit BundledFolderManager(Notebook *notebook);
  ~BundledFolderManager() override;

  VxCoreError InitOnCreation() override;

  VxCoreError GetFolderConfig(const std::string &folder_path,
                              std::string &out_config_json) override;

  VxCoreError CreateFolder(const std::string &parent_path, const std::string &folder_name,
                           std::string &out_folder_id) override;

  VxCoreError DeleteFolder(const std::string &folder_path) override;

  VxCoreError UpdateFolderMetadata(const std::string &folder_path,
                                   const std::string &metadata_json) override;

  VxCoreError UpdateNodeTimestamps(const std::string &node_path, int64_t created_utc,
                                   int64_t modified_utc) override;

  VxCoreError GetFolderMetadata(const std::string &folder_path,
                                std::string &out_metadata_json) override;

  VxCoreError RenameFolder(const std::string &folder_path, const std::string &new_name) override;

  VxCoreError MoveFolder(const std::string &src_path, const std::string &dest_parent_path) override;

  VxCoreError CopyFolder(const std::string &src_path, const std::string &dest_parent_path,
                         const std::string &new_name, std::string &out_folder_id) override;

  VxCoreError CreateFile(const std::string &folder_path, const std::string &file_name,
                         std::string &out_file_id) override;

  VxCoreError DeleteFile(const std::string &file_path) override;

  VxCoreError TrashFile(const std::string &file_path, bool &out_trashed,
                        bool &out_recovery_required) override;

  VxCoreError UpdateFileMetadata(const std::string &file_path,
                                 const std::string &metadata_json) override;

  VxCoreError UpdateFileTags(const std::string &file_path, const std::string &tags_json) override;

  VxCoreError TagFile(const std::string &file_path, const std::string &tag_name) override;

  VxCoreError UntagFile(const std::string &file_path, const std::string &tag_name) override;

  VxCoreError GetFileAttachments(const std::string &file_path,
                                 std::string &out_attachments_json) override;

  VxCoreError UpdateFileAttachments(const std::string &file_path,
                                    const std::string &attachments_json) override;

  VxCoreError AddFileAttachment(const std::string &file_path,
                                const std::string &attachment) override;

  VxCoreError DeleteFileAttachment(const std::string &file_path,
                                   const std::string &attachment) override;

  VxCoreError GetFileInfo(const std::string &file_path, std::string &out_file_info_json) override;

  VxCoreError GetFileInfo(const std::string &file_path, const FileRecord **out_record) override;

  VxCoreError GetFileMetadata(const std::string &file_path,
                              std::string &out_metadata_json) override;

  VxCoreError RenameFile(const std::string &file_path, const std::string &new_name) override;

  VxCoreError MoveFile(const std::string &src_file_path,
                       const std::string &dest_folder_path) override {
    return MoveFile(src_file_path, dest_folder_path, false);
  }
  VxCoreError MoveFile(const std::string &src_file_path, const std::string &dest_folder_path,
                       bool managed);

  VxCoreError CopyFile(const std::string &src_file_path, const std::string &dest_folder_path,
                       const std::string &new_name, std::string &out_file_id) override;

  VxCoreError ImportFile(const std::string &folder_path, const std::string &external_file_path,
                         std::string &out_file_id) override;

  VxCoreError ImportFolder(const std::string &dest_folder_path,
                           const std::string &external_folder_path,
                           const std::string &suffix_allowlist,
                           std::string &out_folder_id) override;

  void IterateAllFiles(
      std::function<bool(const std::string &, const FileRecord &)> callback) override;

  VxCoreError FindFilesByTag(const std::string &tag_name, std::string &out_files_json) override;

  VxCoreError ListFolderContents(const std::string &folder_path, bool include_folders_info,
                                 FolderContents &out_contents) override;

  VxCoreError ListFolderContentsForSearch(const std::string &folder_path, bool include_folders_info,
                                          bool populate_timestamps, FolderContents &out_contents,
                                          const std::function<bool()> &is_cancelled) override;
  VxCoreError GetFileRecordForSearch(const std::string &file_path, bool populate_timestamps,
                                     FileRecord &out_record) override;
  // Owner-only: publish one folder, leaving its children for the next index step.
  VxCoreError PrepareTagFolder(const std::string &path, const std::string &parent_id,
                               std::unique_ptr<FolderConfig> &config, bool force_sync = false);

  VxCoreError SetChildrenOrder(const std::string &folder_path,
                               const std::string &ordered_json) override;

  void ClearCache() override;
  void InvalidateFolderCache(const std::string &folder_path) override;
  VxCoreError ReloadFolderFromDisk(const std::string &folder_path) override;
  VxCoreError ReloadAndCheckIndexed(const std::string &relative_path,
                                    bool *out_is_folder = nullptr) override;

  VxCoreError IndexNode(const std::string &node_path) override;

  // Index only the requested existing immediate children; never changes content bytes.
  VxCoreError IndexChildren(const std::string &folder_path, const std::string &names_json);

  VxCoreError UnindexNode(const std::string &node_path) override;

  VxCoreError ListExternalNodes(const std::string &folder_path,
                                FolderContents &out_contents) override;

  // Explicitly rebuilds the derived store from authoritative vx.json files.
  // Normal notebook open uses lazy synchronization, not this full rebuild.
  VxCoreError SyncMetadataStoreFromConfigs();

  // Collects EVERY node id (folder AND file, root folder included) by walking
  // the on-disk vx.json tree. NEVER consults the MetadataStore: bundled
  // notebooks populate it lazily, so the store cannot prove an id's absence.
  // This is the authoritative id oracle used to reject import collisions.
  VxCoreError CollectAllNodeIds(std::vector<std::string> &out_ids);
  VxCoreError CollectNodeInventory(std::vector<NoteLinkNode> &out_nodes);
  static VxCoreError CollectNodeInventoryAtRoot(const std::string &notebook_id,
                                                const std::string &root,
                                                const std::string &metadata_root,
                                                std::vector<NoteLinkNode> &out_nodes);
  // Owner-thread publication after body/config durability. Cache errors never
  // roll back authoritative bytes; graph readers rebuild before exposing rows.
  VxCoreError CompleteNoteLinkSave(const std::string &path);

  // Non-recursive direct read of a single file record from its parent vx.json.
  // Never calls SyncFolderToStore or traverses unrelated folders.
  VxCoreError ReadFileRecordDirect(const std::string &file_path, FileRecord &out_record,
                                   std::string *out_parent_id = nullptr) const;
  VxCoreError ReadFolderConfigDirect(const std::string &folder_path,
                                     FolderConfig &out_config) const;
  // Side-effect-free, disk-authoritative node type detection for bundled paths.
  // Reads only the parent/target vx.json directly without cache or MetadataStore mutation.
  VxCoreError DetectNodeTypeDirect(const std::string &path, NodeType &out_type) const;

  // Atomic single-file metadata.links update in its parent vx.json + targeted
  // SQLite write-through (ensuring ancestor folder rows non-recursively).
  VxCoreError SyncFileLinksAtomic(const std::string &file_path,
                                  const std::string &expected_source_id,
                                  const std::vector<NoteLinkBinding> &bindings, bool &out_changed);
  // Attaches a STAGED imported folder bundle to @dest_folder_path under @name.
  // See vxcore_folder_attach_imported() in the public header for the full
  // contract; this implements the journaled commit protocol.
  VxCoreError AttachImportedFolder(const std::string &dest_folder_path, const std::string &name,
                                   const std::string &staging_dir, std::string &out_folder_id);

  // Resolves import intent from actual disk state, repairs the derived store,
  // and preserves ambiguous journals. Called during writable notebook open.
  VxCoreError RecoverImports(int *out_recovered_count);

  // Recovers private cross-notebook transfer publication/removal journals.
  VxCoreError RecoverTransfers(int *out_recovered_count);

  // The caller quiesces views/buffers and holds maintenance then notebook IO.
  // Old buffers remain alive until the durable replacement is published.
  VxCoreError ProtectNote(const std::string &file_path, const void *body, size_t body_size,
                          const std::string &source_sha256, const FileTypesConfig &file_types,
                          std::string &out_path);
  // Requires explicit caller confirmation of plaintext storage. nullptr/0 uses the
  // authenticated persisted body; a nonnull pointer supplies even an empty override.
  VxCoreError UnprotectNote(const std::string &file_path, const void *body, size_t body_size,
                            const std::string &source_sha256, const FileTypesConfig &file_types,
                            std::string &out_path);
  VxCoreError CreateEncryptedNote(const std::string &parent_path, const std::string &name,
                                  const std::string &editor_type, const void *body,
                                  size_t body_size, const FileTypesConfig &file_types,
                                  std::string &out_id);
  // Invoked only when existing transfer discovery encounters its encryption child.
  VxCoreError RecoverEncryptionTransactions(const std::filesystem::path &directory,
                                            int *out_recovered_count);

  // Returns the path to the recycle bin folder
  std::string GetRecycleBinPath() const;

  // Bridges the private FileContentExistsOnDisk / FolderContentExistsOnDisk
  // helpers to the FolderManager base interface so the C-API layer (which only
  // holds a FolderManager*) can gate read/access operations on bundled nodes
  // whose content has disappeared from disk.
  bool NodeContentExistsOnDisk(const std::string &relative_path, bool is_folder) const override;

  // Internal transaction surface for NodeTransfer. These are deliberately not
  // added to FolderManager because raw cross-notebook transfer is unsupported.
  VxCoreError TransferGetFolderConfig(const std::string &folder_path, FolderConfig **out_config) {
    return GetFolderConfig(folder_path, out_config);
  }
  VxCoreError TransferSaveFolderConfigAtomic(const std::string &folder_path,
                                             const FolderConfig &config) {
    return SaveFolderConfigAtomic(folder_path, config);
  }
  std::string TransferGetConfigPath(const std::string &folder_path) const {
    return GetConfigPath(folder_path);
  }
  std::string TransferGetContentPath(const std::string &folder_path) const {
    return GetContentPath(folder_path);
  }
  void TransferInvalidateCache(const std::string &folder_path) { InvalidateCache(folder_path); }

  VxCoreError ContainsEncryptedNotes(const std::string &folder_path, bool &out_contains,
                                     bool allow_missing_config);

 private:
  struct FolderEdit;
  VxCoreError PrepareFolderEdit(const std::string &folder_path, FolderEdit &edit);
  VxCoreError ChangeFile(const std::string &folder, const std::string &old_name,
                         const std::string &name, std::string *out_id);
  VxCoreError RecycleProtectedNode(const std::string &path, bool folder);
  VxCoreError MoveProtectedFile(const std::string &path, const std::string &destination_folder);
  VxCoreError CommitProtectedRelocation(nlohmann::json &journal);
  VxCoreError CompleteProtectedRelocation(const std::filesystem::path &directory,
                                          nlohmann::json &journal);
  VxCoreError CommitEncryptedNote(const std::string &source_path, const std::string &parent_path,
                                  const std::string &name, const std::string &editor_type,
                                  const void *body, size_t body_size,
                                  const std::string &source_sha256, std::string &out_result);
  VxCoreError CompleteEncryptionTransaction(const std::filesystem::path &directory,
                                            nlohmann::json &journal);
  VxCoreError CompleteImport(const std::filesystem::path &directory, bool &committed);
  VxCoreError SaveFileAttachmentsAtomic(const std::string &folder_path,
                                        const std::string &file_name,
                                        const std::vector<std::string> &attachments);
  VxCoreError GetFolderConfig(const std::string &folder_path, FolderConfig **out_config,
                              const std::string *parent_id = nullptr);
  VxCoreError LoadFolderConfig(const std::string &folder_path,
                               std::unique_ptr<FolderConfig> &out_config);
  VxCoreError SaveFolderConfig(const std::string &folder_path, const FolderConfig &config);

  // Atomically replaces a config; the existing desktop save policy is unchanged.
  // Callers must invalidate speculative cache state on any publication error.
  VxCoreError SaveFolderConfigAtomic(const std::string &folder_path, const FolderConfig &config,
                                     bool emit_event = true);

  std::string GetConfigPath(const std::string &folder_path) const;
  std::string GetContentPath(const std::string &folder_path) const;

  void CacheConfig(const std::string &folder_path, std::unique_ptr<FolderConfig> config);
  FolderConfig *GetCachedConfig(const std::string &folder_path);
  void InvalidateCache(const std::string &folder_path);

  FileRecord *FindFileRecord(FolderConfig &config, const std::string &file_name);

  // Sync a single folder's data to MetadataStore after loading from vx.json
  // This is the lazy sync implementation - called when a folder is accessed
  bool SyncFolderToStore(const std::string &folder_path, const FolderConfig &config,
                         const std::string &parent_folder_id, bool force_sync = false,
                         bool recursive = true);

  // Get the parent folder's ID (UUID) for a given folder path
  std::string GetParentFolderId(const std::string &folder_path);

  // Ordinary note targets are identities, not legacy assets to move alongside a source.
  VxCoreError FilterIndexedRelativeLinks(std::vector<std::string> &paths,
                                         const std::string &source_directory);

  // Check if a file's content exists on disk at the expected location.
  // Returns true IFF the on-disk content path is a regular file.
  bool FileContentExistsOnDisk(const std::string &relative_path) const;

  // Check if a folder's content exists on disk at the expected location.
  // Returns true IFF the on-disk content path is a directory.
  bool FolderContentExistsOnDisk(const std::string &relative_path) const;

  // Recycle bin helpers
  std::string GenerateUniqueRecycleBinName(const std::string &name) const;
  std::string GenerateUniqueFileName(const std::string &folder_abs_path,
                                     const std::string &desired_name) const;
  VxCoreError MoveToRecycleBin(const std::filesystem::path &source_path);
  std::map<std::string, std::unique_ptr<FolderConfig>> config_cache_;
};

}  // namespace vxcore

#endif
