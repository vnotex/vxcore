#include "buffer_manager.h"

#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <filesystem>

#include "buffer_provider.h"
#include "config_manager.h"
#include "core/event_manager.h"
#include "core/event_names.h"
#include "folder_manager.h"
#include "history_manager.h"
#include "metadata_store.h"
#include "memory_buffer_provider.h"
#include "notebook.h"
#include "notebook_manager.h"
#include "standard_buffer_provider.h"
#include "utils/buffer_read_timing.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"

namespace vxcore {

namespace {
bool IsUtf8Snapshot(const std::string &text) {
  size_t offset = 0;
  while (offset < text.size()) {
    uint32_t scalar = 0;
    if (!DecodeUtf8Scalar(text, &offset, &scalar)) return false;
  }
  return true;
}

bool IsLinkedMarkdown(const Buffer &buffer, const FileTypesConfig &types) {
  if (!buffer.GetNotebook() || buffer.GetNotebook()->GetType() != NotebookType::Bundled ||
      buffer.IsVirtual() || buffer.IsEncrypted() || !buffer.GetProvider() ||
      buffer.GetProvider()->GetFileId().empty())
    return false;
  auto suffix = PathToUtf8(PathFromUtf8(buffer.GetFilePath()).extension());
  if (!suffix.empty()) suffix.erase(0, 1);
  const auto *type = types.GetBySuffix(suffix);
  return type && type == types.GetByName("Markdown");
}

void InvalidateTags(const Buffer &buffer) {
  if (auto *notebook = buffer.GetNotebook(); notebook && buffer.GetProvider()) {
    notebook->InvalidateMarkdownTags(buffer.GetProvider()->GetFileId());
  }
}
}  // namespace

static std::optional<StoreFileRecord> TrySyncAndGetFile(Notebook *notebook, MetadataStore *store,
                                                        const std::string &file_path) {
  auto *folder_mgr = notebook->GetFolderManager();
  if (!folder_mgr) {
    VXCORE_LOG_INFO("TrySyncAndGetFile: FolderManager is null");
    return std::nullopt;
  }
  auto [parent, name] = SplitPath(file_path);
  VXCORE_LOG_INFO("TrySyncAndGetFile: syncing parent folder metadata");
  std::string config_json;
  VxCoreError err = folder_mgr->GetFolderConfig(parent, config_json);
  if (err != VXCORE_OK) {
    VXCORE_LOG_INFO("TrySyncAndGetFile: GetFolderConfig failed: %d", err);
    return std::nullopt;
  }
  auto result = store->GetFileByPath(file_path);
  if (result.has_value()) {
    VXCORE_LOG_INFO("TrySyncAndGetFile: file now found after sync: id=%s", result->id.c_str());
  }
  return result;
}

BufferManager::BufferManager(ConfigManager *config_manager, NotebookManager *notebook_manager)
    : config_manager_(config_manager), notebook_manager_(notebook_manager) {
  if (!config_manager_->IsHeadless()) LoadBuffers();
}

BufferManager::~BufferManager() {
  if (!shutdown_called_) {
    SaveBuffers();
  }
}

void BufferManager::EmitEvent(const char *event_name, const nlohmann::json &data) {
  if (event_manager_) {
    event_manager_->Emit(event_name, data);
  }
}

void BufferManager::LoadBuffers() {
  auto &session_config = config_manager_->GetSessionConfig();
  protected_buffers_.reset();
  buffers_.clear();

  // Check if session recovery is disabled
  if (!config_manager_->GetConfig().recover_last_session) {
    session_config.buffers.clear();
    VXCORE_LOG_INFO("Session recovery disabled, skipping buffer restore");
    return;
  }

  for (const auto &record : session_config.buffers) {
    VXCORE_LOG_DEBUG("LoadBuffers: processing record id=%s, notebook_id=%s, file_path=%s",
                    record.id.c_str(), record.notebook_id.c_str(), record.file_path.c_str());

    // Resolve notebook pointer if notebook_id is not empty
    Notebook *notebook = nullptr;
    if (!record.notebook_id.empty()) {
      notebook = notebook_manager_->GetNotebook(record.notebook_id);
      if (!notebook) {
        VXCORE_LOG_WARN("Skipping buffer: notebook not found: notebook_id=%s, file_path=%s",
                        record.notebook_id.c_str(), record.file_path.c_str());
        continue;
      }
    }

    // Check if file exists on disk before restoring
    std::string full_path;
    if (notebook) {
      full_path = ConcatenatePaths(notebook->GetRootFolder(), record.file_path);
    } else {
      full_path = record.file_path;
    }

    bool exists = PathExists(full_path);
    VXCORE_LOG_DEBUG("LoadBuffers: id=%s, full_path=%s, exists=%d", record.id.c_str(),
                    full_path.c_str(), exists ? 1 : 0);

    if (!exists) {
      VXCORE_LOG_WARN("Skipping buffer: file not found on disk: %s", full_path.c_str());
      continue;
    }

    std::unique_ptr<Buffer> buffer;
    if (notebook) {
      buffer = std::make_unique<Buffer>(notebook, record.file_path);
    } else {
      // External file
      buffer = std::make_unique<Buffer>(record.file_path);
    }

    // Restore the original buffer ID from session config
    if (!record.id.empty()) {
      buffer->SetId(record.id);
    }

    std::string id = buffer->GetId();
    buffers_[id] = std::move(buffer);
    if (buffers_[id]->IsEncrypted()) {
      UpdateProtectedRegistration(*buffers_[id]);
    }
    VXCORE_LOG_DEBUG("Loaded buffer: id=%s, notebook_id=%s, file_path=%s", id.c_str(),
                     record.notebook_id.c_str(), record.file_path.c_str());
  }

  VXCORE_LOG_INFO("Loaded %zu buffers from session", buffers_.size());
}

void BufferManager::UpdateSessionBuffers() {
  auto &session_config = config_manager_->GetSessionConfig();
  session_config.buffers.clear();

  for (const auto &pair : buffers_) {
    if (pair.second->IsVirtual()) {
      continue;
    }

    BufferRecord record;
    record.id = pair.second->GetId();
    record.notebook_id = pair.second->GetNotebookId();
    record.file_path = pair.second->GetFilePath();
    session_config.buffers.push_back(record);
  }

  VXCORE_LOG_DEBUG("Updated %zu buffer records in session config", session_config.buffers.size());
}

void BufferManager::SaveBuffers() {
  if (config_manager_->IsHeadless()) return;
  UpdateSessionBuffers();
  config_manager_->SaveSessionConfig();
  VXCORE_LOG_DEBUG("Saved %zu buffers to session",
                   config_manager_->GetSessionConfig().buffers.size());
}

std::string BufferManager::FindBufferByPath(const std::string &notebook_id,
                                            const std::string &file_path) {
  for (const auto &pair : buffers_) {
    const auto &buffer = pair.second;
    if (buffer->GetNotebookId() == notebook_id && buffer->GetFilePath() == file_path) {
      return buffer->GetId();
    }
  }
  return "";
}

void BufferManager::UpdatePaths(const std::string &notebook_id) {
  bool updated = false;

  for (auto &pair : buffers_) {
    auto *buffer = pair.second.get();
    if (buffer->GetNotebookId() != notebook_id) {
      continue;
    }

    auto *provider = buffer->GetProvider();
    if (!provider) {
      continue;
    }

    std::string file_id = provider->GetFileId();
    if (file_id.empty()) {
      continue;
    }

    auto *notebook = buffer->GetNotebook();
    if (!notebook) {
      continue;
    }

    auto *store = notebook->GetMetadataStore();
    if (!store) {
      continue;
    }

    std::string current_path = store->GetNodePathById(file_id);
    if (current_path.empty() || current_path == buffer->GetFilePath()) {
      continue;
    }

    std::string old_path = buffer->GetFilePath();
    buffer->SetFilePath(current_path);
    buffer->ClearBackupPathCache();
    buffer->DiscardBackup();
    const bool was_encrypted = buffer->IsEncrypted();
    provider->SetFilePath(current_path);
    buffer->RefreshProtectionState();
    if (was_encrypted || buffer->IsEncrypted()) {
      UpdateProtectedRegistration(*buffer);
    }

    VXCORE_LOG_INFO("UpdatePaths: buffer id=%s", buffer->GetId().c_str());
    updated = true;
  }

  if (updated) {
    SaveBuffers();
  }
}

VxCoreError BufferManager::OpenBuffer(const std::string &notebook_id,
                                      const std::string &file_path, std::string &out_id) {
  out_id.clear();
  if (config_manager_->IsHeadless() && notebook_id.empty()) return VXCORE_ERR_READ_ONLY;
  std::string effective_notebook_id = notebook_id;
  std::string effective_path = file_path;
  if (effective_path.rfind("vx://", 0) == 0) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Auto-resolve absolute paths to notebook-relative paths.
  if (effective_notebook_id.empty() && !IsRelativePath(effective_path)) {
    std::string resolved_nb_id;
    std::string resolved_rel_path;
    if (notebook_manager_->ResolvePathToNotebook(effective_path, resolved_nb_id,
                                                 resolved_rel_path) == VXCORE_OK) {
      effective_notebook_id = resolved_nb_id;
      effective_path = resolved_rel_path;
    }
  }

  Notebook *notebook = nullptr;
  if (!effective_notebook_id.empty()) {
    notebook = notebook_manager_->GetNotebook(effective_notebook_id);
    if (!notebook) {
      return VXCORE_ERR_NOT_FOUND;
    }
    if (notebook->IsHeadless()) {
      const auto relative = PathFromUtf8(effective_path);
      if (relative.has_root_path()) return VXCORE_ERR_INVALID_PARAM;
      bool folder = false;
      if (!notebook->IsHeadlessPathVisible(effective_path, &folder) || folder) {
        return VXCORE_ERR_NOT_FOUND;
      }
    }
  }

  std::string existing_id = FindBufferByPath(effective_notebook_id, effective_path);
  std::unique_ptr<Buffer> created;
  Buffer *buffer = nullptr;
  if (!existing_id.empty()) {
    buffer = GetBuffer(existing_id);
  } else {
    created = notebook ? std::make_unique<Buffer>(notebook, effective_path)
                       : std::make_unique<Buffer>(effective_path);
    buffer = created.get();
    // A failed notebook provider must not degrade to a loose disk read.
    if (notebook && notebook->IsHeadless() && !buffer->GetProvider()) return VXCORE_ERR_NOT_FOUND;
  }

  // Reuse the existing activity record only for protected-candidate validation.
  // Ordinary deduplication keeps the mode cached; conversion replaces handles.
  auto *store = notebook ? notebook->GetMetadataStore() : nullptr;
  std::optional<StoreFileRecord> file_record;
  if (store) {
    file_record = store->GetFileByPath(effective_path);
    if (!file_record) {
      file_record = TrySyncAndGetFile(notebook, store, effective_path);
    }
    if (file_record && !created && buffer->IsEncrypted()) {
      RefreshFileState(*buffer, effective_path, file_record->metadata);
    }
  }
  if (buffer->IsEncrypted()) {
    const auto error = EnsureProtectedContent(*buffer);
    if (error != VXCORE_OK) {
      return error;  // A failed new open destroys its candidate and retains .vswp.
    }
  }

  if (created) {
    existing_id = buffer->GetId();
    buffers_[existing_id] = std::move(created);
    if (buffer->IsEncrypted()) {
      try {
        UpdateProtectedRegistration(*buffer);
      } catch (...) {
        buffers_.erase(existing_id);
        throw;
      }
    }
  }
  if (file_record && !config_manager_->IsHeadless()) {
    RecordFileOpen(store, file_record->id);
  }
  out_id = existing_id;
  VXCORE_LOG_INFO("Opened buffer: id=%s, notebook_id=%s", out_id.c_str(),
                  effective_notebook_id.c_str());
  return VXCORE_OK;
}

VxCoreError BufferManager::EnsureProtectedContent(Buffer &buffer) {
  if (buffer.GetProtectionError() != VXCORE_OK) {
    return buffer.GetProtectionError();
  }
  if (buffer.IsContentLoaded()) {
    const auto *provider = dynamic_cast<const StandardBufferProvider *>(buffer.GetProvider());
    return provider ? provider->CheckProtectedAccess() : VXCORE_ERR_UNSUPPORTED;
  }
  if (!buffer.GetNotebook() || !notebook_manager_) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  const auto error =
      notebook_manager_->UnlockNotebookWithCachedMaster(buffer.GetNotebookId(),
                                                         buffer.GetFilePath().c_str());
  if (error != VXCORE_OK) {
    return error;
  }
  return buffer.LoadContent(buffer.ResolveFullPath());
}

void BufferManager::RefreshFileState(Buffer &buffer, const std::string &path,
                                      const std::string &metadata) {
  auto *provider = buffer.GetProvider();
  if (!provider) {
    return;
  }
  const bool was_encrypted = buffer.IsEncrypted();
  const auto parsed = metadata.empty() ? nlohmann::json()
                                      : nlohmann::json::parse(metadata, nullptr, false);
  provider->SetFileState(path, parsed);
  buffer.RefreshProtectionState();
  if (was_encrypted || buffer.IsEncrypted()) {
    UpdateProtectedRegistration(buffer);
  }
}

void BufferManager::UpdateProtectedRegistration(Buffer &buffer) {
  if (buffer.IsEncrypted()) {
    if (!protected_buffers_) {
      protected_buffers_ = std::make_unique<std::unordered_set<Buffer *>>();
    }
    protected_buffers_->insert(&buffer);
  } else if (protected_buffers_) {
    protected_buffers_->erase(&buffer);
    if (protected_buffers_->empty()) {
      protected_buffers_.reset();
    }
  }
}

bool BufferManager::HasProtectedBuffers() const noexcept {
  return protected_buffers_ && !protected_buffers_->empty();
}

VxCoreError BufferManager::OpenVirtualBuffer(const std::string &address, std::string &out_id) {
  out_id.clear();
  if (opening_memory_addresses_.count(address)) return VXCORE_ERR_ALREADY_EXISTS;
  const auto existing_id = FindBufferByPath("", address);
  if (!existing_id.empty()) {
    const auto *existing = GetBuffer(existing_id);
    if (!existing->IsVirtual() || existing->IsMemoryBacked()) return VXCORE_ERR_ALREADY_EXISTS;
    out_id = existing_id;
    return VXCORE_OK;
  }
  auto buffer = std::make_unique<Buffer>(address, true);
  out_id = buffer->GetId();
  buffers_.emplace(out_id, std::move(buffer));
  return VXCORE_OK;
}

VxCoreError BufferManager::OpenMemoryBuffer(const std::string &address,
                                           const nlohmann::json &options,
                                           const void *initial_data, size_t initial_size,
                                           VxCoreBufferContentCallbacks callbacks,
                                           std::string &out_id) {
  out_id.clear();
  if (address.rfind("vx://", 0) != 0 || address.size() == 5) return VXCORE_ERR_INVALID_PARAM;
  if (!FindBufferByPath("", address).empty() || opening_memory_addresses_.count(address)) {
    return VXCORE_ERR_ALREADY_EXISTS;
  }
  auto error = MemoryBufferProvider::ValidateOptions(options);
  if (error != VXCORE_OK) return error;
  opening_memory_addresses_.insert(address);
  struct Reservation {
    std::unordered_set<std::string> &addresses;
    const std::string &address;
    ~Reservation() { addresses.erase(address); }
  } reservation{opening_memory_addresses_, address};
  auto provider = std::make_shared<MemoryBufferProvider>(options, callbacks);
  auto buffer = std::make_unique<Buffer>(address, provider);
  error = provider->LoadInitialContent(initial_data, initial_size, buffer->content_);
  if (error != VXCORE_OK) return error;
  out_id = buffer->GetId();
  buffers_.emplace(out_id, std::move(buffer));
  return VXCORE_OK;
}

bool BufferManager::CloseBuffer(const std::string &id) {
  auto it = buffers_.find(id);
  if (it == buffers_.end()) {
    VXCORE_LOG_WARN("Cannot close non-existent buffer: id=%s", id.c_str());
    return false;
  }

  // An incomplete conversion still owns its plaintext backup precondition.
  if (!it->second->GetNotebook() ||
      !it->second->GetNotebook()->IsEncryptionRecoveryRequired()) {
    it->second->DiscardBackup();
  }
  if (it->second->IsEncrypted() && protected_buffers_) {
    protected_buffers_->erase(it->second.get());
    if (protected_buffers_->empty()) {
      protected_buffers_.reset();
    }
  }

  buffers_.erase(it);
  VXCORE_LOG_INFO("Closed buffer: id=%s", id.c_str());
  return true;
}

Buffer *BufferManager::GetBuffer(const std::string &id) {
  auto it = buffers_.find(id);
  if (it == buffers_.end()) {
    return nullptr;
  }
  return it->second.get();
}

bool BufferManager::IsVirtualBuffer(const std::string &id) const {
  auto it = buffers_.find(id);
  if (it == buffers_.end()) {
    return false;
  }

  return it->second->IsVirtual();
}

std::vector<Buffer *> BufferManager::ListBuffers() {
  std::vector<Buffer *> result;
  result.reserve(buffers_.size());
  for (const auto &pair : buffers_) {
    result.push_back(pair.second.get());
  }
  return result;
}

VxCoreError BufferManager::PrepareNoteLinkSave(const std::string &id, const void *body,
                                               size_t body_size, const std::string &utf8,
                                               const nlohmann::json &draft,
                                               const nlohmann::json &expected,
                                               std::unique_ptr<BufferSaveSnapshot> &out_snapshot) {
  out_snapshot.reset();
  auto *buffer = GetBuffer(id);
  if (!buffer) return VXCORE_ERR_BUFFER_NOT_FOUND;
  if (!IsLinkedMarkdown(*buffer, config_manager_->GetConfig().file_types)) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  if (!IsUtf8Snapshot(utf8)) return VXCORE_ERR_INVALID_PARAM;
  return buffer->PrepareNoteLinkSave(*notebook_manager_, body, body_size, utf8, draft, expected,
                                     out_snapshot);
}

VxCoreError BufferManager::CompleteSave(const std::string &id, BufferSaveSnapshot &snapshot) {
  auto *buffer = GetBuffer(id);
  if (!buffer) return VXCORE_ERR_BUFFER_NOT_FOUND;
  const auto error = buffer->CompleteSave(snapshot);
  bool installed = false, body_durable = false, metadata_durable = false;
  const bool durable =
      snapshot.GetStatus(installed, body_durable, metadata_durable) == VXCORE_OK && body_durable;
  if (durable) InvalidateTags(*buffer);
  if (error == VXCORE_OK && durable && metadata_durable) {
    if (installed && !buffer->IsModified()) buffer->DiscardBackup();
    EmitEvent(events::kFileSaved,
              {{kJsonKeyNotebookId, buffer->GetNotebookId()}, {"path", buffer->GetFilePath()}});
  }
  return error;
}

VxCoreError BufferManager::SaveBuffer(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot save: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (buffer->IsReadOnly()) return VXCORE_ERR_READ_ONLY;

  if (buffer->IsVirtual() && !buffer->IsMemoryBacked()) return VXCORE_OK;
  if (buffer->IsMemoryBacked()) return buffer->SaveContent({});

  // Bidirectional links are synchronized on buffer close/replacement and Graph
  // View open, not during ordinary buffer saves.

  // Resolve full path for saving
  std::string full_path = buffer->ResolveFullPath();
  if (full_path.empty()) {
    VXCORE_LOG_ERROR("Cannot save: failed to resolve path for buffer: id=%s", id.c_str());
    return VXCORE_ERR_IO;
  }
  const auto error = buffer->SaveContent(full_path);
  if (error != VXCORE_OK) {
    return error;
  }

  VXCORE_LOG_INFO("Saved buffer: id=%s, revision=%d", id.c_str(), buffer->GetRevision());

  // Clean up backup file after successful save
  if (buffer->GetState() == VXCORE_BUFFER_NORMAL) {
    buffer->DiscardBackup();
  }

  // Emit file.saved for sync + plugin subscribers (skip external/non-notebook buffers).
  const std::string nb_id = buffer->GetNotebookId();
  if (!nb_id.empty()) {
    InvalidateTags(*buffer);
    EmitEvent(events::kFileSaved,
              {{kJsonKeyNotebookId, nb_id}, {"path", buffer->GetFilePath()}});
  }

  return VXCORE_OK;
}

VxCoreError BufferManager::ReloadBuffer(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot reload: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }

  if (buffer->IsVirtual() && !buffer->IsMemoryBacked()) return VXCORE_OK;
  if (buffer->IsMemoryBacked()) return buffer->LoadContent({});

  // Resolve full path for loading
  std::string full_path = buffer->ResolveFullPath();
  if (full_path.empty()) {
    VXCORE_LOG_ERROR("Cannot reload: failed to resolve path for buffer: id=%s", id.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }
  if (buffer->IsEncrypted() && !buffer->IsContentLoaded()) {
    return EnsureProtectedContent(*buffer);
  }
  const auto error = buffer->LoadContent(full_path);
  if (buffer->IsEncrypted()) {
    UpdateProtectedRegistration(*buffer);
  }
  if (error != VXCORE_OK) {
    return error;
  }
  if (buffer->GetNotebook() && !buffer->IsEncrypted()) {
    InvalidateTags(*buffer);
    EmitEvent(events::kFileReloaded,
              {{kJsonKeyNotebookId, buffer->GetNotebookId()}, {"path", buffer->GetFilePath()}});
  }

  return VXCORE_OK;
}

VxCoreError BufferManager::CheckExternalChanges(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot check external changes: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }

  if (buffer->IsVirtual()) {
    return VXCORE_OK;
  }

  std::string full_path = buffer->ResolveFullPath();
  if (full_path.empty()) {
    VXCORE_LOG_ERROR("Cannot check external changes: failed to resolve path for buffer: id=%s",
                     id.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }
  const auto error = buffer->CheckExternalChanges(full_path);
  if (buffer->IsEncrypted()) {
    UpdateProtectedRegistration(*buffer);
  }
  return error;
}

VxCoreError BufferManager::GetBufferContent(const std::string &id, const void **out_data,
                                            size_t *out_size) {
  if (!out_data || !out_size) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_data = nullptr;
  *out_size = 0;

  using ReadStage = BufferReadTiming::Stage;
  BufferReadTiming::Step step(ReadStage::Lookup);
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot get content: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (auto *timing = BufferReadTiming::Current()) {
    timing->SetBufferState(buffer->IsContentLoaded(), buffer->IsEncrypted());
  }

  if (buffer->IsEncrypted()) {
    step.Next(ReadStage::ProtectedLoad);
    const auto error = EnsureProtectedContent(*buffer);
    if (error != VXCORE_OK) {
      return error;
    }
  }

  // Lazy load content if not yet loaded
  if (!buffer->IsContentLoaded()) {
    step.Next(ReadStage::Resolve);
    std::string full_path = buffer->ResolveFullPath();
    if (full_path.empty()) {
      VXCORE_LOG_ERROR("Cannot load content: failed to resolve path for buffer: id=%s", id.c_str());
      return VXCORE_ERR_NOT_FOUND;
    }
    step.Next(ReadStage::Load);
    const auto error = buffer->LoadContent(full_path);
    if (buffer->IsEncrypted()) {
      if (auto *timing = BufferReadTiming::Current()) {
        timing->MarkProtected();
      }
      UpdateProtectedRegistration(*buffer);
    }
    if (error != VXCORE_OK) {
      return error;
    }
  }

  step.Next(ReadStage::Expose);
  *out_data = buffer->GetContent().data();
  *out_size = buffer->GetContent().size();
  if (auto *timing = BufferReadTiming::Current()) {
    timing->SetBytes(*out_size);
  }
  return VXCORE_OK;
}

VxCoreError BufferManager::SetBufferContent(const std::string &id, const void *data, size_t size) {
  if (!data && size != 0) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot set content: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (buffer->IsReadOnly()) return VXCORE_ERR_READ_ONLY;
  if (buffer->GetNotebook() && buffer->GetNotebook()->IsEncryptionRecoveryRequired()) {
    return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  }

  // Direct native writers can replace a lazily opened buffer without getting
  // its body first. Offline publication still needs an exact saved baseline.
  if (buffer->GetNotebook() && buffer->GetNotebook()->IsHeadless() && !buffer->IsContentLoaded()) {
    const auto error = buffer->LoadContent(buffer->ResolveFullPath());
    if (error != VXCORE_OK) return error;
  }

  if (buffer->IsEncrypted()) {
    const auto error = EnsureProtectedContent(*buffer);
    if (error != VXCORE_OK) {
      return error;
    }
    // Copy borrowed input before erasing the old content; input may alias it.
    std::vector<uint8_t> new_content(size);
    if (size != 0) {
      std::memcpy(new_content.data(), data, size);
    }
    buffer->ReplaceProtectedContent(new_content);
    buffer->SetContent(buffer->GetContent());
    return VXCORE_OK;
  }

  // Copy data into buffer's content vector
  std::vector<uint8_t> new_content(size);
  if (size != 0) {
    std::memcpy(new_content.data(), data, size);
  }

  buffer->SetContent(new_content);
  VXCORE_LOG_DEBUG("Set buffer content: id=%s, %zu bytes", id.c_str(), size);
  return VXCORE_OK;
}

VxCoreError BufferManager::WriteBackup(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot write backup: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (buffer->GetNotebook() && buffer->GetNotebook()->CheckWritable() != VXCORE_OK) {
    return buffer->GetNotebook()->CheckWritable();
  }

  VxCoreError err = buffer->WriteBackup();
  VXCORE_LOG_INFO("Write backup for buffer: id=%s, err=%d", id.c_str(), static_cast<int>(err));
  return err;
}

VxCoreError BufferManager::HasBackup(const std::string &id, bool &out_has_backup) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot check backup: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }

  out_has_backup = buffer->HasBackup();
  VXCORE_LOG_DEBUG("Checked backup for buffer: id=%s, has_backup=%d", id.c_str(),
                   out_has_backup ? 1 : 0);
  return VXCORE_OK;
}

VxCoreError BufferManager::RecoverBackup(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot recover backup: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (buffer->GetNotebook() && buffer->GetNotebook()->CheckWritable() != VXCORE_OK) {
    return buffer->GetNotebook()->CheckWritable();
  }

  if (buffer->IsEncrypted()) {
    const auto error = EnsureProtectedContent(*buffer);
    if (error != VXCORE_OK) {
      return error;
    }
  }
  const bool linked = IsLinkedMarkdown(*buffer, config_manager_->GetConfig().file_types);
  VxCoreError err = buffer->RecoverBackup(!linked);
  if (err == VXCORE_OK && linked) err = SaveBuffer(id);
  if (buffer->IsEncrypted()) {
    UpdateProtectedRegistration(*buffer);
  }
  VXCORE_LOG_INFO("Recover backup for buffer: id=%s, err=%d", id.c_str(), static_cast<int>(err));
  return err;
}

VxCoreError BufferManager::DiscardBackup(const std::string &id) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot discard backup: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }
  if (buffer->GetNotebook() && buffer->GetNotebook()->CheckWritable() != VXCORE_OK) {
    return buffer->GetNotebook()->CheckWritable();
  }

  if (buffer->IsMemoryBacked()) return VXCORE_ERR_UNSUPPORTED;
  buffer->DiscardBackup();
  VXCORE_LOG_INFO("Discarded backup for buffer: id=%s", id.c_str());
  return VXCORE_OK;
}

VxCoreError BufferManager::GetBackupPath(const std::string &id, std::string &out_path) {
  auto *buffer = GetBuffer(id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot get backup path: buffer not found: id=%s", id.c_str());
    return VXCORE_ERR_BUFFER_NOT_FOUND;
  }

  out_path = buffer->GetBackupFilePath();
  if (buffer->IsMemoryBacked()) return VXCORE_ERR_UNSUPPORTED;
  VXCORE_LOG_DEBUG("Got backup path for buffer: id=%s, path=%s", id.c_str(), out_path.c_str());
  return VXCORE_OK;
}

void BufferManager::CloseBuffersForNotebook(const std::string &notebook_id) {
  const auto *notebook = notebook_manager_ ? notebook_manager_->GetNotebook(notebook_id) : nullptr;
  if (notebook && notebook->IsSyncApplyInProgress()) return;
  std::vector<std::string> to_close;

  // Collect buffer IDs to close
  for (const auto &pair : buffers_) {
    if (pair.second->GetNotebookId() == notebook_id) {
      to_close.push_back(pair.first);
    }
  }

  // Close collected buffers
  for (const auto &id : to_close) {
    CloseBuffer(id);
  }

  if (!to_close.empty()) {
    VXCORE_LOG_INFO("Closed %zu buffers for notebook: id=%s", to_close.size(), notebook_id.c_str());
  }
}

IBufferProvider *BufferManager::GetProvider(const std::string &buffer_id) {
  auto *buffer = GetBuffer(buffer_id);
  if (!buffer) {
    VXCORE_LOG_ERROR("Cannot get provider: buffer not found: id=%s", buffer_id.c_str());
    return nullptr;
  }

  return buffer->GetProvider();
}

}  // namespace vxcore
