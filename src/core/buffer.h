#ifndef VXCORE_BUFFER_H
#define VXCORE_BUFFER_H

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "vxcore/vxcore_types.h"

namespace vxcore {

class IBufferProvider;
class Notebook;
class StandardBufferProvider;
class MemoryBufferProvider;
class BufferSaveSnapshot;
class NoteLinkSave;
class NotebookManager;

class BufferManager;

class Buffer {
 public:
  // Constructor for notebook files
  Buffer(Notebook *notebook, const std::string &file_path);

  // Constructor for external files (absolute path)
  explicit Buffer(const std::string &absolute_path);

  // Constructor for virtual buffers (non-file-backed address)
  explicit Buffer(const std::string &address, bool virtual_flag);

  Buffer(const std::string &address, std::shared_ptr<MemoryBufferProvider> provider);

  ~Buffer();

  // Accessors
  const std::string &GetId() const { return id_; }
  Notebook *GetNotebook() const { return notebook_; }
  std::string GetNotebookId() const;
  const std::string &GetFilePath() const { return file_path_; }
  int GetRevision() const { return revision_; }
  bool IsModified() const { return modified_; }
  bool IsVirtual() const { return is_virtual_; }
  bool IsMemoryBacked() const noexcept { return is_memory_backed_; }
  bool IsReadOnly() const noexcept;
  bool CanSave() const noexcept;
  bool CanReload() const noexcept;
  std::string GetDisplayName() const;
  std::string GetEditorType() const;
  bool IsEncrypted() const noexcept { return is_encrypted_; }
  VxCoreError GetProtectionError() const noexcept { return protection_error_; }
  std::string GetAuthenticatedEditorType() const;
  VxCoreBufferState GetState() const { return state_; }
  const nlohmann::json &GetMetadata() const { return metadata_; }
  int64_t GetLastModifiedTime() const { return last_modified_time_; }
  bool IsContentLoaded() const { return content_loaded_; }
  IBufferProvider *GetProvider() const { return provider_.get(); }

  // Mutators
  void SetModified(bool modified) { modified_ = modified; }
  void SetState(VxCoreBufferState state) { state_ = state; }
  void SetMetadata(const nlohmann::json &metadata) { metadata_ = metadata; }

  // Content management methods
  VxCoreError LoadContent(const std::string &full_path);
  VxCoreError SaveContent(const std::string &full_path);
  VxCoreError PrepareSave(std::unique_ptr<BufferSaveSnapshot> &out_snapshot);
  VxCoreError PrepareNoteLinkSave(NotebookManager &manager, const void *body, size_t body_size,
                                  const std::string &utf8, const nlohmann::json &draft,
                                  const nlohmann::json &expected,
                                  std::unique_ptr<BufferSaveSnapshot> &out_snapshot);
  VxCoreError CompleteSave(BufferSaveSnapshot &snapshot);
  const std::vector<uint8_t> &GetContent() const;
  void SetContent(const std::vector<uint8_t> &data);
  VxCoreError CheckExternalChanges(const std::string &full_path);

  // Resolve full path (uses notebook root if available, else file_path as-is)
  std::string ResolveFullPath() const;

  // Backup file operations
  std::string GetBackupFilePath();
  VxCoreError WriteBackup();
  bool HasBackup();
  // Linked recovery restores the draft first; BufferManager performs its paired save.
  VxCoreError RecoverBackup(bool persist);
  void DiscardBackup();

 private:
  friend class BufferManager;  // Allow BufferManager to set ID during reload
  friend class BufferSaveSnapshot;

  // Private setter for ID (used by BufferManager when restoring from session)
  void SetId(const std::string &id) { id_ = id; }

  // Private setter for file path (used by BufferManager on rename)
  void SetFilePath(const std::string &file_path) { file_path_ = file_path; }

  // Clear cached backup file path (used after path changes)
  void ClearBackupPathCache() { backup_file_path_.clear(); }

  // Private default constructor for internal use
  Buffer();

  // Create appropriate provider based on context
  void CreateProvider();
  void RefreshProtectionState();
  StandardBufferProvider *GetProtectedProvider(VxCoreError &out_error) const noexcept;
  bool DetectEncryptedContent(const std::vector<uint8_t> &data);
  void ReplaceProtectedContent(std::vector<uint8_t> &data) noexcept;
  void UpdateProtectedTimestamp(const std::string &full_path) noexcept;

  // Return true if the on-disk file at @full_path has the same content as the
  // cached content_ (exact byte match, or equal after EOL normalization).
  // Used by CheckExternalChanges to suppress benign mtime-only changes.
  // Caller must ensure no concurrent mutation of content_ (Qt-side gate).
  bool FileContentMatchesBuffer(const std::string &full_path);

  std::string id_;
  Notebook *notebook_;       // nullptr for external files (non-owning)
  std::string file_path_;    // Relative to notebook root, or absolute for external
  int revision_;             // Content revision number
  bool modified_;            // Unsaved changes flag
  VxCoreBufferState state_;  // Buffer state (NORMAL, FILE_MISSING, etc.)
  nlohmann::json metadata_;
  std::vector<uint8_t> content_;  // Cached file content as raw bytes
  std::array<uint8_t, 32> saved_body_hash_{};
  bool has_saved_body_hash_ = false;
  int64_t last_modified_time_;    // File timestamp for change detection
  bool content_loaded_;           // True if content has been loaded from disk
  bool is_virtual_ = false;       // True if this buffer has no filesystem backing
  bool is_memory_backed_ = false;
  bool is_encrypted_ = false;     // Cached provider classification, never a key/disk lookup
  bool discovered_encryption_ = false;  // Latches unmarked ciphertext until this handle closes
  VxCoreError protection_error_ = VXCORE_OK;
  std::shared_ptr<IBufferProvider> provider_;
  std::string backup_file_path_;  // Cached backup file path (<full_path>.vswp)
};

// Execute never dereferences a Buffer or context. Each factory has an explicit
// capability: PrepareSave is memory-only; PrepareNoteLinkSave is bundled Markdown.
class BufferSaveSnapshot {
 public:
  ~BufferSaveSnapshot();
  VxCoreError Execute();
  VxCoreError GetStatus(bool &installed, bool &body_durable, bool &metadata_durable) const;

 private:
  friend class Buffer;
  enum class Stage { Prepared, Executing, Executed, Completing, Completed };
  BufferSaveSnapshot(const Buffer &buffer, std::shared_ptr<IBufferProvider> provider);
  BufferSaveSnapshot(const Buffer &buffer, std::unique_ptr<NoteLinkSave> save);
  const Buffer *const buffer_;
  const std::string buffer_id_;
  const std::shared_ptr<IBufferProvider> provider_;
  const std::string file_path_;
  std::unique_ptr<NoteLinkSave> link_save_;
  const std::vector<uint8_t> content_;
  const int revision_;
  const std::thread::id owner_thread_;
  std::atomic<Stage> stage_{Stage::Prepared};
  VxCoreError result_ = VXCORE_ERR_INVALID_STATE;
  std::atomic<bool> content_installed_{false};
};

struct BufferRecord {
  std::string id;
  std::string notebook_id;
  std::string file_path;

  BufferRecord();

  static BufferRecord FromJson(const nlohmann::json &json);
  nlohmann::json ToJson() const;
};

}  // namespace vxcore

#endif  // VXCORE_BUFFER_H
