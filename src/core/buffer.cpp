#include "buffer.h"

#include <sodium.h>
#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <stdexcept>

#include "buffer_provider.h"
#include "encryptednote.h"
#include "external_buffer_provider.h"
#include "memory_buffer_provider.h"
#include "note_link_save.h"
#include "notebook.h"
#include "standard_buffer_provider.h"
#include "utils/buffer_read_timing.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"

namespace vxcore {

namespace {
struct ProtectedContentWiper {
  std::vector<uint8_t> &content;
  ~ProtectedContentWiper() { EncryptedNote::WipeBytes(content); }
};

template <typename Function>
VxCoreError ProtectedBufferOperation(Function &&function) {
  try {
    return function();
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::length_error &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  } catch (const std::filesystem::filesystem_error &) {
    return VXCORE_ERR_IO;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

// A short-lived writer has no editor or recovery buffer left after exit. Never
// truncate the saved note. Desktop providers retain their in-place link semantics.
VxCoreError SaveOffline(const Notebook &notebook, const std::string &relative,
                        const std::string &full_path, const std::vector<uint8_t> &bytes,
                        const EncryptedNote::Fingerprint &expected) {
  const auto path = PathFromUtf8(full_path);
  FileIdentity original, current;
  auto error = GetFileIdentity(path, original, FileAccess::kPrivate);
  if (error != VXCORE_OK) return error;
  AtomicFileWriter writer(path, FileAccess::kPrivate);
  error = writer.Open(AtomicFileWriter::Staging::Note);
  if (error != VXCORE_OK) return error;
  error = writer.Write(bytes.data(), bytes.size());
  if (error != VXCORE_OK) return error;
  VXCORE_LOG_DEBUG("Staged offline note content");
  // The queue verified that the loaded raw bytes matched the caller's
  // validator. Recheck that same baseline after staging, including on retries:
  // an in-place editor can change the bytes without changing file identity.
  return writer.Commit([&]() -> VxCoreError {
    const auto check = notebook.CheckFileWrite(relative, {});
    if (check != VXCORE_OK) return check;
    EncryptedNote::Fingerprint actual;
    const auto read = EncryptedNote::FingerprintObject(path, actual);
    if (read != VXCORE_OK) return read;
    if (actual != expected || GetFileIdentity(path, current, FileAccess::kPrivate) != VXCORE_OK ||
        !original.SameObject(current) || current.links != 1)
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    return VXCORE_OK;
  });
}

// Collapse CRLF and lone CR to a single LF so two byte streams that differ only
// in line-ending convention compare equal. Used by the external-change detector
// to tolerate line-ending-only rewrites from external editors. (VNote's git sync
// backend sets core.autocrlf=false, so sync itself does not rewrite EOLs, but
// third-party tools might.)
std::vector<uint8_t> NormalizeEol(const std::vector<uint8_t> &data) {
  std::vector<uint8_t> out;
  out.reserve(data.size());
  for (size_t i = 0; i < data.size(); ++i) {
    uint8_t c = data[i];
    if (c == '\r') {
      out.push_back('\n');
      if (i + 1 < data.size() && data[i + 1] == '\n') {
        ++i;  // Skip the LF of a CRLF pair.
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}
}  // namespace

Buffer::Buffer()
    : notebook_(nullptr),
      revision_(0),
      modified_(false),
      state_(VXCORE_BUFFER_NORMAL),
      last_modified_time_(0),
      content_loaded_(false) {
  id_ = GenerateUUID();
}

Buffer::Buffer(Notebook *notebook, const std::string &file_path)
    : notebook_(notebook),
      file_path_(file_path),
      revision_(0),
      modified_(false),
      state_(VXCORE_BUFFER_NORMAL),
      last_modified_time_(0),
      content_loaded_(false) {
  id_ = GenerateUUID();
  CreateProvider();
}

Buffer::Buffer(const std::string &absolute_path)
    : notebook_(nullptr),
      file_path_(absolute_path),
      revision_(0),
      modified_(false),
      state_(VXCORE_BUFFER_NORMAL),
      last_modified_time_(0),
      content_loaded_(false) {
  id_ = GenerateUUID();
  CreateProvider();
}

Buffer::Buffer(const std::string &address, bool virtual_flag)
    : notebook_(nullptr),
      file_path_(address),
      revision_(0),
      modified_(false),
      state_(VXCORE_BUFFER_NORMAL),
      last_modified_time_(0),
      content_loaded_(true),
      is_virtual_(virtual_flag) {
  id_ = GenerateUUID();
}

Buffer::Buffer(const std::string &address, std::shared_ptr<MemoryBufferProvider> provider)
    : Buffer(address, true) {
  provider_ = std::move(provider);
  is_memory_backed_ = true;
}

bool Buffer::IsReadOnly() const noexcept {
  return is_memory_backed_ && provider_->IsReadOnly();
}

bool Buffer::CanSave() const noexcept {
  return provider_ ? provider_->CanSave() : !is_virtual_ && !is_encrypted_;
}

bool Buffer::CanReload() const noexcept {
  return provider_ ? provider_->CanReload() : !is_virtual_ && !is_encrypted_;
}

std::string Buffer::GetDisplayName() const {
  return is_memory_backed_ ? static_cast<MemoryBufferProvider *>(provider_.get())->GetDisplayName()
                           : std::string();
}

std::string Buffer::GetEditorType() const {
  return is_memory_backed_ ? static_cast<MemoryBufferProvider *>(provider_.get())->GetEditorType()
                           : GetAuthenticatedEditorType();
}

Buffer::~Buffer() {
  if (is_encrypted_) {
    EncryptedNote::WipeBytes(content_);
  }
}

void Buffer::RefreshProtectionState() {
  if (discovered_encryption_) {
    return;
  }
  const bool encrypted = provider_ ? provider_->IsEncrypted()
                                  : file_path_.size() >= 4 &&
                                        file_path_.compare(file_path_.size() - 4, 4, ".vne") == 0;
  if (content_loaded_ && encrypted != is_encrypted_) {
    // Conversion replaces handles. A changed live classification must not turn
    // cached plaintext into an authenticated document or downgrade protected IO.
    discovered_encryption_ = true;
    is_encrypted_ = true;
    protection_error_ = VXCORE_ERR_ENCRYPTION_FORMAT;
    state_ = VXCORE_BUFFER_FILE_CHANGED;
    return;
  }
  is_encrypted_ = encrypted;
  protection_error_ = provider_ ? provider_->GetProtectionError()
                               : encrypted ? VXCORE_ERR_ENCRYPTION_FORMAT : VXCORE_OK;
  if (encrypted && (!notebook_ || notebook_->GetType() != NotebookType::Bundled)) {
    protection_error_ = VXCORE_ERR_UNSUPPORTED;
  }
}

StandardBufferProvider *Buffer::GetProtectedProvider(VxCoreError &out_error) const noexcept {
  out_error = protection_error_;
  if (out_error != VXCORE_OK) {
    return nullptr;
  }
  auto *provider = dynamic_cast<StandardBufferProvider *>(provider_.get());
  if (!provider || !provider->IsEncrypted()) {
    out_error = VXCORE_ERR_UNSUPPORTED;
    return nullptr;
  }
  out_error = provider->GetProtectionError();
  return out_error == VXCORE_OK ? provider : nullptr;
}

std::string Buffer::GetAuthenticatedEditorType() const {
  if (!is_encrypted_ || !content_loaded_) {
    return {};
  }
  VxCoreError error;
  auto *provider = GetProtectedProvider(error);
  return provider ? provider->GetAuthenticatedEditorType() : std::string();
}

bool Buffer::DetectEncryptedContent(const std::vector<uint8_t> &data) {
  if (data.size() < 8 ||
      (std::memcmp(data.data(), "VNOTEE1\0", 8) != 0 &&
       std::memcmp(data.data(), "VNEKEY1\0", 8) != 0)) {
    return false;
  }
  discovered_encryption_ = true;
  is_encrypted_ = true;
  protection_error_ = notebook_ && notebook_->GetType() == NotebookType::Bundled
                          ? VXCORE_ERR_ENCRYPTION_FORMAT : VXCORE_ERR_UNSUPPORTED;
  state_ = VXCORE_BUFFER_FILE_CHANGED;
  return true;
}

void Buffer::ReplaceProtectedContent(std::vector<uint8_t> &data) noexcept {
  if (&data != &content_) {
    EncryptedNote::WipeBytes(content_);
    content_.swap(data);
  }
}

void Buffer::UpdateProtectedTimestamp(const std::string &full_path) noexcept {
  // Publication already succeeded. An unavailable timestamp must not turn a
  // durable protected save into a reported failure; fingerprints detect changes.
  try {
    std::error_code error;
    const auto time = std::filesystem::last_write_time(PathFromUtf8(full_path), error);
    if (!error) {
      last_modified_time_ =
          std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
    }
  } catch (...) {
  }
}

std::string Buffer::GetNotebookId() const { return notebook_ ? notebook_->GetId() : ""; }

std::string Buffer::ResolveFullPath() const {
  if (is_memory_backed_) return {};
  if (is_virtual_) {
    return file_path_;
  }

  if (!notebook_) {
    // External file - file_path is absolute
    return file_path_;
  }
  return ConcatenatePaths(notebook_->GetRootFolder(), file_path_);
}

std::string Buffer::GetBackupFilePath() {
  if (is_virtual_) {
    return "";
  }

  if (backup_file_path_.empty()) {
    // Use the UTF-8-safe CleanPath(std::string) rather than
    // CleanFsPath(std::string): the latter implicitly converts the narrow
    // std::string to std::filesystem::path using the active ANSI code page,
    // which throws "No mapping for the Unicode character exists in the target
    // multi-byte code page" on non-ASCII paths (CJK, full-width（）, etc.) on
    // Windows. That throw propagated out of the save/move path and surfaced as
    // a spurious "Failed to move" error while leaving assets behind (issue
    // #2721).
    backup_file_path_ = CleanPath(ResolveFullPath() + ".vswp");
  }
  return backup_file_path_;
}

VxCoreError Buffer::WriteBackup() {
  if (is_memory_backed_) return VXCORE_ERR_UNSUPPORTED;
  if (is_virtual_) {
    return VXCORE_OK;
  }
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }

  if (!content_loaded_) {
    return is_encrypted_ ? (protection_error_ != VXCORE_OK ? protection_error_
                                                         : VXCORE_ERR_ENCRYPTION_LOCKED)
                         : VXCORE_ERR_INVALID_STATE;
  }

  if (is_encrypted_) {
    return ProtectedBufferOperation([&]() {
      VxCoreError error;
      auto *provider = GetProtectedProvider(error);
      if (!provider) {
        return error;
      }
      error = provider->WriteEncryptedBackup(content_, revision_);
      if (error == VXCORE_ERR_FILE_CHANGED_OUTSIDE) {
        state_ = VXCORE_BUFFER_FILE_CHANGED;
      }
      return error;
    });
  }

  try {
    const std::string backup_path = GetBackupFilePath();
    const auto backup_fs_path = PathFromUtf8(backup_path);
    const std::string header = "vnotex_backup_file " + ResolveFullPath() + "|";

    std::ofstream file(backup_fs_path, std::ios::binary);
    if (!file.is_open()) {
      return VXCORE_ERR_IO;
    }

    if (!file.write(header.data(), static_cast<std::streamsize>(header.size()))) {
      return VXCORE_ERR_IO;
    }

    if (!content_.empty() && !file.write(reinterpret_cast<const char *>(content_.data()),
                                         static_cast<std::streamsize>(content_.size()))) {
      return VXCORE_ERR_IO;
    }

    file.close();
    if (file.fail()) {
      return VXCORE_ERR_IO;
    }

    VXCORE_LOG_DEBUG("Wrote backup for buffer: id=%s", id_.c_str());
    return VXCORE_OK;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("Failed to write backup for buffer: id=%s", id_.c_str());
    return VXCORE_ERR_IO;
  }
}

bool Buffer::HasBackup() {
  if (is_virtual_) {
    return false;
  }

  return std::filesystem::exists(PathFromUtf8(GetBackupFilePath()));
}

VxCoreError Buffer::RecoverBackup(bool persist) {
  if (is_memory_backed_) return VXCORE_ERR_UNSUPPORTED;
  if (is_virtual_) {
    return VXCORE_OK;
  }
  if (notebook_ && notebook_->CheckWritable() != VXCORE_OK) {
    return notebook_->CheckWritable();
  }

  if (is_encrypted_) {
    return ProtectedBufferOperation([&]() {
      VxCoreError error;
      auto *provider = GetProtectedProvider(error);
      if (!provider) {
        return error;
      }
      const auto full_path = ResolveFullPath();
      std::vector<uint8_t> candidate;
      ProtectedContentWiper wipe{candidate};
      int recovered_revision = revision_;
      error = provider->RecoverEncryptedBackup(candidate, recovered_revision);
      if (error != VXCORE_OK) {
        if (error == VXCORE_ERR_FILE_CHANGED_OUTSIDE) {
          state_ = VXCORE_BUFFER_FILE_CHANGED;
        }
        return error;
      }
      // The provider authenticates and durably publishes before we adopt bytes.
      ReplaceProtectedContent(candidate);
      content_loaded_ = true;
      modified_ = false;
      revision_ = std::max(revision_, recovered_revision) + 2;
      state_ = VXCORE_BUFFER_NORMAL;
      UpdateProtectedTimestamp(full_path);
      return VXCORE_OK;
    });
  }

  if (!HasBackup()) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    const std::string backup_path = GetBackupFilePath();
    std::filesystem::path fs_path = PathFromUtf8(backup_path);

    // Read backup file content in a scoped block to ensure the file handle is
    // closed before we attempt to delete the backup file (required on Windows).
    std::vector<uint8_t> backup_content;
    {
      std::ifstream file(fs_path, std::ios::binary | std::ios::ate);
      if (!file.is_open()) {
        return VXCORE_ERR_IO;
      }

      std::streamsize size = file.tellg();
      if (size < 0) {
        return VXCORE_ERR_IO;
      }

      file.seekg(0, std::ios::beg);

      backup_content.resize(static_cast<size_t>(size));
      if (size > 0 && !file.read(reinterpret_cast<char *>(backup_content.data()), size)) {
        return VXCORE_ERR_IO;
      }
    }  // file handle closed here

    if (DetectEncryptedContent(backup_content)) {
      return protection_error_;
    }

    const auto separator_it =
        std::find(backup_content.begin(), backup_content.end(), static_cast<uint8_t>('|'));
    if (separator_it == backup_content.end()) {
      return VXCORE_ERR_IO;
    }

    content_.assign(separator_it + 1, backup_content.end());
    content_loaded_ = true;
    modified_ = true;
    revision_++;
    if (!persist) return VXCORE_OK;

    const auto error = SaveContent(ResolveFullPath());
    if (error != VXCORE_OK) {
      return error;
    }

    if (!std::filesystem::remove(PathFromUtf8(backup_path))) {
      return VXCORE_ERR_IO;
    }

    VXCORE_LOG_INFO("Recovered backup file: %s", backup_path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Failed to recover backup for %s: %s", ResolveFullPath().c_str(), e.what());
    return VXCORE_ERR_IO;
  }
}

void Buffer::DiscardBackup() {
  if (is_virtual_ || (notebook_ && notebook_->CheckWritable() != VXCORE_OK)) {
    return;
  }

  try {
    const std::string backup_path = GetBackupFilePath();
    if (std::filesystem::exists(PathFromUtf8(backup_path)) &&
        std::filesystem::remove(PathFromUtf8(backup_path))) {
      VXCORE_LOG_DEBUG("Discarded backup for buffer: id=%s", id_.c_str());
    }
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("Failed to discard backup for buffer: id=%s", id_.c_str());
  }
}

void Buffer::CreateProvider() {
  if (!notebook_) {
    // External file
    try {
      provider_ = std::make_shared<ExternalBufferProvider>(file_path_);
      VXCORE_LOG_DEBUG("Created ExternalBufferProvider for: %s", file_path_.c_str());
    } catch (const std::exception &e) {
      VXCORE_LOG_ERROR("Failed to create ExternalBufferProvider: %s", e.what());
    }
    RefreshProtectionState();
    return;
  }

  // Notebook file. Both bundled and raw notebooks support assets via the
  // StandardBufferProvider (generic FolderManager capabilities). Attachment
  // methods internally gate to bundled notebooks; raw stays UNSUPPORTED.
  try {
    provider_ = std::make_shared<StandardBufferProvider>(notebook_, file_path_);
    VXCORE_LOG_DEBUG("Created StandardBufferProvider: buffer id=%s", id_.c_str());
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("Failed to create StandardBufferProvider: buffer id=%s", id_.c_str());
  }
  RefreshProtectionState();
}

VxCoreError Buffer::LoadContent(const std::string &full_path) {
  if (is_memory_backed_) {
    const auto error = provider_->LoadContent(full_path, content_);
    if (error != VXCORE_OK) return error;
    content_loaded_ = true;
    modified_ = false;
    ++revision_;
    state_ = VXCORE_BUFFER_NORMAL;
    return VXCORE_OK;
  }
  if (is_virtual_) {
    return VXCORE_OK;
  }

  if (is_encrypted_) {
    return ProtectedBufferOperation([&]() {
      VxCoreError error;
      auto *provider = GetProtectedProvider(error);
      if (!provider) {
        return error;
      }
      std::vector<uint8_t> candidate;
      ProtectedContentWiper wipe{candidate};
      error = provider_->LoadContent(full_path, candidate);
      if (error != VXCORE_OK) {
        return error;
      }
      ReplaceProtectedContent(candidate);
      content_loaded_ = true;
      modified_ = false;
      revision_++;
      state_ = VXCORE_BUFFER_NORMAL;
      UpdateProtectedTimestamp(full_path);
      return VXCORE_OK;
    });
  }

  try {
    using ReadStage = BufferReadTiming::Stage;
    BufferReadTiming::Step step(ReadStage::Provider);
    // Metadata-free notebook files have no asset provider but retain ordinary body IO.
    const auto error = provider_ ? provider_->LoadContent(full_path, content_)
                                 : LoadBufferFileContent(full_path, content_);
    if (error != VXCORE_OK) {
      state_ = VXCORE_BUFFER_FILE_MISSING;
      return error;
    }

    step.Next(ReadStage::Classify);
    // Classification consumes only bytes obtained by the existing load.
    if (DetectEncryptedContent(content_)) {
      content_.clear();
      content_loaded_ = false;
      return protection_error_;
    }

    // Update last modified time
    step.Next(ReadStage::Mtime);
    auto ftime = std::filesystem::last_write_time(PathFromUtf8(full_path));
    step.Next(ReadStage::Publish);
    last_modified_time_ =
        std::chrono::duration_cast<std::chrono::milliseconds>(ftime.time_since_epoch()).count();
    state_ = VXCORE_BUFFER_NORMAL;
    modified_ = false;
    content_loaded_ = true;
    if (notebook_ && (notebook_->IsHeadless() || notebook_->GetType() == NotebookType::Bundled)) {
      step.Next(ReadStage::Hash);
      crypto_hash_sha256(saved_body_hash_.data(), content_.data(), content_.size());
      has_saved_body_hash_ = true;
      step.Next(ReadStage::Publish);
    }
    revision_++;
    step.Next(ReadStage::Logger);
    VXCORE_LOG_DEBUG("Loaded buffer content: id=%s, revision=%d", id_.c_str(), revision_);
    return VXCORE_OK;
  } catch (const std::exception &) {
    state_ = VXCORE_BUFFER_FILE_MISSING;
    VXCORE_LOG_ERROR("Exception loading buffer content: id=%s", id_.c_str());
    content_.clear();
    return VXCORE_ERR_IO;
  }
}

VxCoreError Buffer::SaveContent(const std::string &full_path) {
  if (is_memory_backed_) {
    const auto error = provider_->SaveContent(full_path, content_);
    state_ = error == VXCORE_OK ? VXCORE_BUFFER_NORMAL : VXCORE_BUFFER_SAVE_FAILED;
    if (error == VXCORE_OK) modified_ = false;
    return error;
  }
  if (is_virtual_) {
    return VXCORE_OK;
  }
  if (notebook_) {
    const auto error = notebook_->CheckFileWrite(file_path_, {});
    if (error != VXCORE_OK) return error;
  }

  if (is_encrypted_) {
    const auto error = ProtectedBufferOperation([&]() {
      VxCoreError result;
      auto *provider = GetProtectedProvider(result);
      if (!provider) {
        return result;
      }
      if (!content_loaded_) {
        return VXCORE_ERR_ENCRYPTION_LOCKED;
      }
      return provider_->SaveContent(full_path, content_);
    });
    if (error != VXCORE_OK) {
      state_ = error == VXCORE_ERR_FILE_CHANGED_OUTSIDE ? VXCORE_BUFFER_FILE_CHANGED
                                                      : VXCORE_BUFFER_SAVE_FAILED;
      return error;
    }
    state_ = VXCORE_BUFFER_NORMAL;
    modified_ = false;
    revision_++;
    UpdateProtectedTimestamp(full_path);
    return VXCORE_OK;
  }

  try {
    const bool offline = notebook_ && notebook_->IsHeadless();
    if (offline && !has_saved_body_hash_) return VXCORE_ERR_INVALID_STATE;
    const auto error =
        offline     ? SaveOffline(*notebook_, file_path_, full_path, content_, saved_body_hash_)
        : provider_ ? provider_->SaveContent(full_path, content_)
                    : SaveBufferFileContent(full_path, content_);
    if (error != VXCORE_OK) {
      state_ = offline && error == VXCORE_ERR_FILE_CHANGED_OUTSIDE ? VXCORE_BUFFER_FILE_CHANGED
                                                                   : VXCORE_BUFFER_SAVE_FAILED;
      return error;
    }
    auto ftime = std::filesystem::last_write_time(PathFromUtf8(full_path));
    last_modified_time_ =
        std::chrono::duration_cast<std::chrono::milliseconds>(ftime.time_since_epoch()).count();

    state_ = VXCORE_BUFFER_NORMAL;
    modified_ = false;
    if (offline || (notebook_ && notebook_->GetType() == NotebookType::Bundled)) {
      crypto_hash_sha256(saved_body_hash_.data(), content_.data(), content_.size());
      has_saved_body_hash_ = true;
    }
    revision_++;
    VXCORE_LOG_DEBUG("Saved buffer content: id=%s, revision=%d", id_.c_str(), revision_);
    return VXCORE_OK;
  } catch (const std::exception &) {
    state_ = VXCORE_BUFFER_SAVE_FAILED;
    VXCORE_LOG_ERROR("Exception saving buffer content: id=%s", id_.c_str());
    return VXCORE_ERR_IO;
  }
}

BufferSaveSnapshot::BufferSaveSnapshot(const Buffer &buffer,
                                       std::shared_ptr<IBufferProvider> provider)
    : buffer_(&buffer),
      buffer_id_(buffer.GetId()),
      provider_(std::move(provider)),
      file_path_(buffer.GetFilePath()),
      content_(buffer.GetContent()),
      revision_(buffer.GetRevision()),
      owner_thread_(std::this_thread::get_id()) {}

BufferSaveSnapshot::BufferSaveSnapshot(const Buffer &buffer, std::unique_ptr<NoteLinkSave> save)
    : buffer_(&buffer),
      buffer_id_(buffer.GetId()),
      provider_(buffer.provider_),
      file_path_(buffer.GetFilePath()),
      link_save_(std::move(save)),
      revision_(buffer.GetRevision()),
      owner_thread_(std::this_thread::get_id()) {}

BufferSaveSnapshot::~BufferSaveSnapshot() = default;

VxCoreError Buffer::PrepareNoteLinkSave(NotebookManager &manager, const void *body,
                                        size_t body_size, const std::string &utf8,
                                        const nlohmann::json &draft, const nlohmann::json &expected,
                                        std::unique_ptr<BufferSaveSnapshot> &out_snapshot) {
  out_snapshot.reset();
  if (is_virtual_ || is_memory_backed_ || is_encrypted_ || !notebook_ || !provider_) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  std::unique_ptr<NoteLinkSave> save;
  const auto error = NoteLinkSave::Prepare(manager, *notebook_, file_path_, provider_->GetFileId(),
                                           body, body_size, utf8, draft, expected, save);
  if (error != VXCORE_OK) return error;
  if (has_saved_body_hash_ && !save->MatchesBase(saved_body_hash_)) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  out_snapshot.reset(new BufferSaveSnapshot(*this, std::move(save)));
  return VXCORE_OK;
}

VxCoreError Buffer::PrepareSave(std::unique_ptr<BufferSaveSnapshot> &out_snapshot) {
  out_snapshot.reset();
  if (!is_memory_backed_) return VXCORE_ERR_UNSUPPORTED;
  if (IsReadOnly()) return VXCORE_ERR_READ_ONLY;
  if (!CanSave()) return VXCORE_ERR_UNSUPPORTED;
  out_snapshot.reset(new BufferSaveSnapshot(*this, provider_));
  return VXCORE_OK;
}

VxCoreError BufferSaveSnapshot::Execute() {
  auto expected = Stage::Prepared;
  if (!stage_.compare_exchange_strong(expected, Stage::Executing, std::memory_order_acq_rel)) {
    return VXCORE_ERR_INVALID_STATE;
  }
  try {
    // Linked saves own only disk values; memory providers contain callback exceptions.
    result_ = link_save_ ? link_save_->Execute() : provider_->SaveContent({}, content_);
  } catch (const std::bad_alloc &) {
    result_ = VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    result_ = VXCORE_ERR_IO;
  }
  stage_.store(Stage::Executed, std::memory_order_release);
  return result_;
}

VxCoreError BufferSaveSnapshot::GetStatus(bool &installed, bool &body_durable,
                                          bool &metadata_durable) const {
  installed = body_durable = metadata_durable = false;
  const auto stage = stage_.load(std::memory_order_acquire);
  if (stage != Stage::Executed && stage != Stage::Completed) return VXCORE_ERR_INVALID_STATE;
  installed = content_installed_.load(std::memory_order_relaxed);
  body_durable = link_save_ ? link_save_->BodyDurable() : result_ == VXCORE_OK;
  metadata_durable = link_save_ && link_save_->MetadataDurable();
  return VXCORE_OK;
}

VxCoreError Buffer::CompleteSave(BufferSaveSnapshot &snapshot) {
  if (snapshot.owner_thread_ != std::this_thread::get_id() || snapshot.buffer_ != this ||
      snapshot.buffer_id_ != id_ || snapshot.provider_.get() != provider_.get() ||
      snapshot.file_path_ != file_path_) {
    return VXCORE_ERR_INVALID_STATE;
  }
  auto expected = BufferSaveSnapshot::Stage::Executed;
  if (!snapshot.stage_.compare_exchange_strong(expected, BufferSaveSnapshot::Stage::Completing,
                                               std::memory_order_acq_rel)) {
    return VXCORE_ERR_INVALID_STATE;
  }
  if (snapshot.link_save_) {
    if (snapshot.link_save_->BodyDurable()) {
      const auto &body = snapshot.link_save_->GetBody();
      crypto_hash_sha256(saved_body_hash_.data(), body.data(), body.size());
      has_saved_body_hash_ = true;
    }
    // Publish only authoritative disk truth, never the caller's newer editor state.
    snapshot.link_save_->PublishCache(*notebook_);
    if (snapshot.revision_ == revision_) {
      content_ = snapshot.link_save_->TakeBody();
      content_loaded_ = true;
      ++revision_;
      snapshot.content_installed_ = true;
      modified_ = snapshot.result_ != VXCORE_OK;
      state_ = snapshot.result_ == VXCORE_OK                         ? VXCORE_BUFFER_NORMAL
               : snapshot.result_ == VXCORE_ERR_FILE_CHANGED_OUTSIDE ? VXCORE_BUFFER_FILE_CHANGED
                                                                     : VXCORE_BUFFER_SAVE_FAILED;
      if (snapshot.result_ == VXCORE_OK) UpdateProtectedTimestamp(ResolveFullPath());
    }
  } else {
    state_ = snapshot.result_ == VXCORE_OK ? VXCORE_BUFFER_NORMAL : VXCORE_BUFFER_SAVE_FAILED;
    if (snapshot.result_ == VXCORE_OK && snapshot.revision_ == revision_) modified_ = false;
  }
  snapshot.stage_.store(BufferSaveSnapshot::Stage::Completed, std::memory_order_release);
  return snapshot.result_;
}

const std::vector<uint8_t> &Buffer::GetContent() const { return content_; }

void Buffer::SetContent(const std::vector<uint8_t> &data) {
  if (is_encrypted_) {
    if (&data != &content_) {
      // Copy before wiping: callers may pass GetContent() or otherwise borrow it.
      std::vector<uint8_t> candidate(data);
      ProtectedContentWiper wipe{candidate};
      ReplaceProtectedContent(candidate);
    }
  } else {
    content_ = data;
  }
  modified_ = true;
  content_loaded_ = true;
  revision_++;
  VXCORE_LOG_DEBUG("Content updated (revision %d, %zu bytes)", revision_, content_.size());
}

VxCoreError Buffer::CheckExternalChanges(const std::string &full_path) {
  if (is_virtual_) {
    return VXCORE_OK;
  }

  // Skip check for buffers that haven't loaded content yet (e.g., session-restored inactive tabs).
  // Their last_modified_time_ is 0 (constructor default), so any real mtime would differ,
  // causing a false positive FILE_CHANGED state.
  if (!content_loaded_ && last_modified_time_ == 0) {
    return VXCORE_OK;
  }

  if (is_encrypted_) {
    return ProtectedBufferOperation([&]() {
      VxCoreError error;
      auto *provider = GetProtectedProvider(error);
      if (!provider) {
        return error;
      }
      bool matches = false;
      error = provider->CheckEncryptedSnapshot(matches);
      if (error != VXCORE_OK) {
        state_ = error == VXCORE_ERR_NODE_NOT_EXISTS || error == VXCORE_ERR_NOT_FOUND
                     ? VXCORE_BUFFER_FILE_MISSING : VXCORE_BUFFER_FILE_CHANGED;
        return error;
      }
      if (!matches) {
        state_ = VXCORE_BUFFER_FILE_CHANGED;
      } else if (state_ == VXCORE_BUFFER_FILE_CHANGED || state_ == VXCORE_BUFFER_FILE_MISSING) {
        state_ = VXCORE_BUFFER_NORMAL;
      }
      return VXCORE_OK;
    });
  }

  try {
    std::filesystem::path fs_path = PathFromUtf8(full_path);
    if (!std::filesystem::exists(fs_path)) {
      if (state_ != VXCORE_BUFFER_FILE_MISSING) {
        state_ = VXCORE_BUFFER_FILE_MISSING;
        VXCORE_LOG_WARN("Buffer file no longer exists: id=%s", id_.c_str());
      }
      return VXCORE_OK;
    }

    // Get current file modification time
    auto ftime = std::filesystem::last_write_time(fs_path);
    int64_t current_mtime =
        std::chrono::duration_cast<std::chrono::milliseconds>(ftime.time_since_epoch()).count();

    if (current_mtime == last_modified_time_) {
      // mtime matches our last known stamp: nothing changed on disk.
      if (state_ == VXCORE_BUFFER_FILE_CHANGED || state_ == VXCORE_BUFFER_FILE_MISSING) {
        state_ = VXCORE_BUFFER_NORMAL;  // File restored to normal state.
      }
      return VXCORE_OK;
    }

    // mtime differs from our stamp. A bare mtime bump is frequently benign and
    // must NOT, by itself, be reported as an external modification. Common benign
    // sources: VNote's own worker-thread save re-stamp racing this check, the git
    // sync backend rewriting the working tree with byte-identical content during
    // checkout/rebase, Windows lazy metadata flush, antivirus / cloud-sync touches.
    // Only a real CONTENT difference is a true external edit, so confirm by
    // comparing the on-disk bytes against our in-memory content_ before flagging.
    //
    // Thread-safety: the consumer (Qt-side BufferService) gates this check so it
    // never runs while a save worker mutates content_ for this buffer; content_
    // is therefore stable for the duration of the comparison below.
    if (FileContentMatchesBuffer(full_path)) {
      // Benign mtime change: refresh the stamp and stay NORMAL. The stamp is
      // refreshed ONLY on confirmed content equality, so a real, still-unresolved
      // external edit keeps flagging on every subsequent check until resolved.
      last_modified_time_ = current_mtime;
      if (state_ == VXCORE_BUFFER_FILE_CHANGED || state_ == VXCORE_BUFFER_FILE_MISSING) {
        state_ = VXCORE_BUFFER_NORMAL;
      }
      return VXCORE_OK;
    }

    // Real external modification: content differs. Leave last_modified_time_
    // UNTOUCHED so repeated checks keep flagging until the user resolves it.
    state_ = VXCORE_BUFFER_FILE_CHANGED;
    VXCORE_LOG_DEBUG("Buffer file changed externally: id=%s", id_.c_str());
    return is_encrypted_ ? protection_error_ : VXCORE_OK;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("Exception checking buffer file changes: id=%s", id_.c_str());
    return VXCORE_ERR_IO;
  }
}

bool Buffer::FileContentMatchesBuffer(const std::string &full_path) {
  std::filesystem::path fs_path = PathFromUtf8(full_path);
  std::ifstream file(fs_path, std::ios::binary | std::ios::ate);
  if (!file.is_open()) {
    return false;  // Unreadable → treat as differing (caller will flag CHANGED).
  }

  std::streamsize size = file.tellg();
  if (size < 0) {
    return false;
  }
  file.seekg(0, std::ios::beg);

  std::vector<uint8_t> disk(static_cast<size_t>(size));
  if (size > 0 && !file.read(reinterpret_cast<char *>(disk.data()), size)) {
    return false;
  }

  if (DetectEncryptedContent(disk)) {
    return false;
  }

  // Fast path: exact byte equality. Covers identical-content rewrites (git
  // checkout, self-save re-stamp race, lazy mtime flush) without normalization.
  if (disk.size() == content_.size() && std::equal(disk.begin(), disk.end(), content_.begin())) {
    return true;
  }

  // Slow path: EOL-insensitive comparison so a line-ending-only rewrite by an
  // external tool is treated as benign.
  return NormalizeEol(disk) == NormalizeEol(content_);
}

BufferRecord::BufferRecord() {}

BufferRecord BufferRecord::FromJson(const nlohmann::json &json) {
  BufferRecord record;
  if (json.contains(kJsonKeyId) && json[kJsonKeyId].is_string()) {
    record.id = json[kJsonKeyId].get<std::string>();
  }
  if (json.contains(kJsonKeyNotebookId) && json[kJsonKeyNotebookId].is_string()) {
    record.notebook_id = json[kJsonKeyNotebookId].get<std::string>();
  }
  if (json.contains("filePath") && json["filePath"].is_string()) {
    record.file_path = json["filePath"].get<std::string>();
  }
  return record;
}

nlohmann::json BufferRecord::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  json[kJsonKeyId] = id;
  json[kJsonKeyNotebookId] = notebook_id;
  json["filePath"] = file_path;
  return json;
}

}  // namespace vxcore
