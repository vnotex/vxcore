#ifndef VXCORE_METADATA_STORE_H
#define VXCORE_METADATA_STORE_H

#include <vxcore/vxcore_types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vxcore {
// Metadata store record structures (storage-agnostic)
// These mirror the core types but are used for store operations

struct StoreFolderRecord {
  std::string id;         // UUID
  std::string parent_id;  // Parent folder UUID, empty for root folders
  std::string name;
  int64_t created_utc;
  int64_t modified_utc;
  std::string metadata;  // JSON string
};

struct StoreFileRecord {
  std::string id;         // UUID
  std::string folder_id;  // Parent folder UUID
  std::string name;
  int64_t created_utc;
  int64_t modified_utc;
  std::string metadata;  // JSON string
  std::vector<std::string> tags;         // Metadata assignments only, never Markdown discoveries.
  std::vector<std::string> attachments;  // Basenames within the note's assets directory.
};

struct StoreNoteLink {
  std::string source_id;
  std::string url;
  std::string target_id;
};

struct StoreTagRecord {
  std::string name;
  std::string parent_name;  // Parent tag name, empty for root tags
  std::string metadata;     // JSON string
  bool is_explicit = true;
};

// A page of index candidates is ordered by row_id, not by path or UUID.
struct StoreTagFile {
  std::string id;
  std::string path;  // Notebook-relative, without a leading "./".
  bool encrypted;
  std::optional<int64_t> mtime;  // NULL until indexed or after invalidation.
  int64_t row_id;
};

struct StoreMarkdownTags {
  std::optional<int64_t> mtime;
  bool encrypted = false;
  std::vector<std::string> tags;
};

struct StoreTagSources {
  std::string name;
  int64_t inline_count;
  int64_t yaml_count;
  int64_t markdown_count;  // Union, not the sum of the two counts.
  int64_t manual_overlap;
};

// Tag query result
struct StoreTagQueryResult {
  std::string file_id;
  std::string folder_id;
  std::string file_name;
  std::string file_path;  // Full relative path (folder_path/file_name)
  std::vector<std::string> tags;
};

// Sync result codes
enum class SyncResultCode {
  kSuccess,
  kNoChanges,
  kConfigNotFound,
  kConfigParseError,
  kStoreError,
  kFileSystemError
};

// Abstract interface for metadata storage
// This is a write-through cache layer - config files remain ground truth
// Storage implementations (SQLite, etc.) provide fast queries
//
// Thread safety: NOT thread-safe. Caller must ensure synchronization.
class MetadataStore {
 public:
  virtual ~MetadataStore() = default;

  // --- Lifecycle ---

  // Opens/initializes the store for a notebook
  // db_path: path to store the metadata (e.g., database file)
  virtual bool Open(const std::string &db_path) = 0;

  // Closes the store
  virtual void Close() = 0;

  // Returns true if store is open and ready
  virtual bool IsOpen() const = 0;

  // Conversion-only: remove logically deleted values from backing files/WAL.
  // Caller must commit metadata updates and hold exclusive notebook IO first.
  virtual bool PurgeDeletedContent() = 0;

  // --- Transaction Management ---
  // Use transactions to batch multiple operations atomically

  virtual bool BeginTransaction() = 0;
  virtual bool CommitTransaction() = 0;
  virtual bool RollbackTransaction() = 0;

  // --- Folder Operations ---

  // Creates a folder in the store
  // Returns true on success
  virtual bool CreateFolder(const StoreFolderRecord &folder) = 0;

  // Inserts a folder WITHOUT overwriting an existing row.
  // Unlike CreateFolder (which goes through INSERT OR REPLACE), a record whose id already
  // exists is rejected with VXCORE_ERR_ALREADY_EXISTS instead of silently replacing the
  // existing row and cascade-deleting its associations. Used by bundle import, which
  // preserves ids verbatim and must fail closed on any collision.
  virtual VxCoreError InsertFolder(const StoreFolderRecord &folder) = 0;

  // Only a transaction publishing every direct file may mark a partial folder complete.
  virtual bool UpdateFolder(const std::string &folder_id, const std::string &name,
                            int64_t modified_utc, const std::string &metadata,
                            bool complete = false) = 0;

  // Deletes a folder and all its contents (files and subfolders)
  virtual bool DeleteFolder(const std::string &folder_id) = 0;

  // Gets folder by UUID
  virtual std::optional<StoreFolderRecord> GetFolder(const std::string &folder_id) = 0;

  // Gets folder by path (e.g., "notes/subfolder")
  // Empty path returns nullopt (root has no folder record)
  virtual std::optional<StoreFolderRecord> GetFolderByPath(const std::string &path) = 0;

  // Lists all child folders of a parent
  // Empty parent_id = root folders
  virtual std::vector<StoreFolderRecord> ListFolders(const std::string &parent_id) = 0;

  // Gets the relative path for a folder by traversing parent chain
  virtual std::string GetFolderPath(const std::string &folder_id) = 0;

  // Gets the relative path for a node (file or folder) by UUID
  // Returns empty string if node not found
  // For files, returns folder_path/file_name
  // For folders, returns the folder path
  virtual std::string GetNodePathById(const std::string &node_id) = 0;

  // Moves folder to new parent
  virtual bool MoveFolder(const std::string &folder_id, const std::string &new_parent_id) = 0;

  // --- File Operations ---

  // Creates a file in the store
  virtual bool CreateFile(const StoreFileRecord &file) = 0;

  // Inserts a file WITHOUT overwriting an existing row.
  // Returns VXCORE_ERR_ALREADY_EXISTS when the id is already present. See InsertFolder().
  // Attachments are NOT written here; call SetFileAttachments() separately.
  virtual VxCoreError InsertFile(const StoreFileRecord &file) = 0;

  // Updates file metadata (name, modified_utc, metadata)
  virtual bool UpdateFile(const std::string &file_id, const std::string &name, int64_t modified_utc,
                          const std::string &metadata) = 0;

  // Deletes a file
  virtual bool DeleteFile(const std::string &file_id) = 0;

  // Gets file by UUID
  virtual std::optional<StoreFileRecord> GetFile(const std::string &file_id) = 0;

  // Gets file by path (e.g., "notes/subfolder/myfile.md")
  virtual std::optional<StoreFileRecord> GetFileByPath(const std::string &path) = 0;

  // Lists all files in a folder
  virtual std::vector<StoreFileRecord> ListFiles(const std::string &folder_id) = 0;

  // Moves file to different folder
  virtual bool MoveFile(const std::string &file_id, const std::string &new_folder_id) = 0;

  // Returns normalized relative paths of files whose stored metadata has a
  // non-false "encrypted" marker. Read-only single-query helper for search.
  virtual std::vector<std::string> ListEncryptedMarkedFilePaths() { return {}; }

  // Derived edges only. False means unavailable/invalid cache, never an empty graph.
  virtual bool ReadNoteLinks(std::vector<StoreNoteLink> &out) {
    out.clear();
    return false;
  }
  virtual bool ReadNoteLinksBySource(const std::string &source_id,
                                     std::vector<StoreNoteLink> &out) {
    (void)source_id;
    out.clear();
    return false;
  }
  virtual bool ReadNoteLinksByTarget(const std::string &target_id,
                                     std::vector<StoreNoteLink> &out) {
    (void)target_id;
    out.clear();
    return false;
  }

  // --- Tag Definition Operations ---
  // Tags are defined at notebook level, stored in NotebookConfig
  // These methods sync tag definitions to the store for query support

  // Creates or updates a tag definition
  virtual bool CreateOrUpdateTag(const StoreTagRecord &tag) = 0;

  // Reconciliation retires definitions only. An explicit delete can additionally
  // remove manual memberships. Neither operation owns Markdown discoveries.
  virtual bool DeleteTag(const std::string &tag_name, bool keep_assignments = false) = 0;

  // Gets a tag by name
  virtual std::optional<StoreTagRecord> GetTag(const std::string &tag_name) = 0;

  // Lists explicit definitions and discovered tags.
  virtual std::vector<StoreTagRecord> ListTags() = 0;

  // --- File-Tag Association Operations ---

  // These four operations read or change metadata assignments only.
  virtual bool SetFileTags(const std::string &file_id, const std::vector<std::string> &tags) = 0;

  virtual bool AddTagToFile(const std::string &file_id, const std::string &tag_name) = 0;

  virtual bool RemoveTagFromFile(const std::string &file_id, const std::string &tag_name) = 0;

  virtual std::vector<std::string> GetFileTags(const std::string &file_id) = 0;

  // Replace both Markdown sources and publish the indexed mtime atomically.
  virtual bool SetMarkdownTags(const std::string &file_id,
                               const std::vector<std::string> &inline_tags,
                               const std::vector<std::string> &front_matter, int64_t mtime) = 0;
  virtual bool InvalidateMarkdownTags(const std::string &file_id) = 0;
  virtual bool InvalidateAllMarkdownTags() = 0;
  virtual bool ReadTagFiles(bool pending_only, int64_t after_row, size_t limit,
                            std::vector<StoreTagFile> &out) = 0;
  // One read-only snapshot, including files with no discoveries, keyed by file UUID.
  virtual bool ReadMarkdownTags(std::unordered_map<std::string, StoreMarkdownTags> &out) = 0;
  virtual bool ReadTagSources(const char *file_ids_json, std::vector<StoreTagSources> &out) = 0;

  // --- File-Attachment Operations ---

  // Sets all attachments for a file (replaces existing)
  virtual bool SetFileAttachments(const std::string &file_id,
                                  const std::vector<std::string> &attachments) = 0;

  // Gets all attachments for a file
  virtual std::vector<std::string> GetFileAttachments(const std::string &file_id) = 0;

  // --- Tag Query Operations ---

  // Finds files with ANY of the given tags (OR logic)
  virtual std::vector<StoreTagQueryResult> FindFilesByTagsOr(
      const std::vector<std::string> &tags) = 0;

  // Finds files with ALL of the given tags (AND logic)
  virtual std::vector<StoreTagQueryResult> FindFilesByTagsAnd(
      const std::vector<std::string> &tags) = 0;

  // Counts files for each tag
  virtual std::vector<std::pair<std::string, int>> CountFilesByTag() = 0;

  // --- Sync/Recovery Operations ---
  // These methods support rebuilding the store from config files

  // Rebuilds entire store (drops all data and re-initializes schema)
  // WARNING: This deletes all cached data!
  virtual bool RebuildAll() = 0;

  // --- Iteration ---

  // Iterates all files in the store
  // Callback receives (file_path, file_record), returns false to stop iteration
  virtual void IterateAllFiles(
      std::function<bool(const std::string &, const StoreFileRecord &)> callback) = 0;

  // --- Notebook Metadata ---
  // Key-value store for notebook-level metadata (e.g., tags_synced_utc)
  virtual std::optional<std::string> GetNotebookMetadata(const std::string &key) = 0;
  virtual bool SetNotebookMetadata(const std::string &key, const std::string &value) = 0;

  // --- Error Handling ---

  // Returns the last error message
  virtual std::string GetLastError() const = 0;
};

}  // namespace vxcore

#endif  // VXCORE_METADATA_STORE_H
