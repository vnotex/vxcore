#include "notebook_manager.h"

#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "buffer_manager.h"
#include "bundled_folder_manager.h"
#include "bundled_notebook.h"
#include "config_manager.h"
#include "core/event_manager.h"
#include "core/event_names.h"
#include "core/folder_manager.h"
#include "encryptionkeysource.h"
#include "metadata_store.h"
#include "node_transfer.h"
#include "raw_notebook.h"
#include "sync/sync_encryption_guard.h"
#include "sync/sync_types.h"
#include "sync/webdav/webdav_state.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "utils/utils.h"

namespace vxcore {

namespace {

using Encryption = EncryptedNote;
namespace fs = std::filesystem;

fs::path EncryptionKeyPath(const Notebook &notebook) {
  return PathFromUtf8(notebook.GetMetadataFolder()) / "encryption.vne";
}

VxCoreError EntryExists(const fs::path &path, bool &exists) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory) {
    exists = false;
    return VXCORE_OK;
  }
  if (ec) {
    return VXCORE_ERR_IO;
  }
  exists = status.type() != fs::file_type::not_found;
  return VXCORE_OK;
}

VxCoreError CheckNotebookIdentity(const Notebook &notebook, bool writable,
                                  fs::path &out_root, nlohmann::json *out_config = nullptr) {
  if (writable) {
    const auto error = notebook.CheckWritable();
    if (error != VXCORE_OK) return error;
  }
  if (notebook.GetType() != NotebookType::Bundled) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  if (!Encryption::IsCanonicalUuid(notebook.GetId())) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  const auto root = PathFromUtf8(notebook.GetRootFolder());
  const auto metadata = PathFromUtf8(notebook.GetMetadataFolder());
  for (const auto &path : {root, metadata, metadata / "config.json"}) {
    const auto state = CheckReparsePoint(PathToUtf8(path));
    if (state != ReparseState::kNo) {
      return state == ReparseState::kError ? VXCORE_ERR_IO : VXCORE_ERR_INVALID_STATE;
    }
  }
  std::error_code ec;
  out_root = fs::canonical(root, ec);
  if (ec) {
    return VXCORE_ERR_IO;
  }
  nlohmann::json config;
  auto error = LoadJsonFile(metadata / "config.json", config);
  if (error != VXCORE_OK) {
    return error;
  }
  if (!config.is_object() || !config.contains(kJsonKeyId) ||
      config[kJsonKeyId] != notebook.GetId()) {
    return VXCORE_ERR_INVALID_STATE;
  }
  if (config.contains(kJsonKeyEncryptionInitialized) &&
      config.at(kJsonKeyEncryptionInitialized).is_boolean() == false) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  if (out_config) *out_config = std::move(config);
  return VXCORE_OK;
}

VxCoreError ReadNotebookEnvelope(const Notebook &notebook, Encryption::KeyEnvelope &envelope) {
  auto error = CheckNotebookEncryptionSyncState(notebook.GetMetadataFolder());
  if (error != VXCORE_OK) return error;
  const auto path = EncryptionKeyPath(notebook);
  bool exists = false;
  error = EntryExists(path, exists);
  if (error != VXCORE_OK || !exists) {
    return error != VXCORE_OK ? error : VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  }
  if (CheckReparsePoint(PathToUtf8(path)) != ReparseState::kNo) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    return ec ? VXCORE_ERR_IO : VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  error = Encryption::ReadKeyEnvelope(path, envelope);
  if (error == VXCORE_OK && envelope.notebook_id != notebook.GetId()) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  return error;
}

struct EncryptionCandidate {
  std::string relative_path;
  fs::path absolute_path;
  std::string file_id;
  std::string editor_type;
  bool encrypted = false;
};

VxCoreError ReadEncryptionCandidate(Notebook &notebook, const char *file_path,
                                     EncryptionCandidate &out_candidate) {
  if (!file_path) return VXCORE_ERR_NULL_POINTER;
  if (!*file_path) return VXCORE_ERR_INVALID_PARAM;
  EncryptionCandidate candidate;
  candidate.relative_path = notebook.GetCleanRelativePath(file_path);
  const auto relative = PathFromUtf8(candidate.relative_path);
  if (relative.empty() || relative.is_absolute() || relative.has_root_name()) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  for (const auto &part : relative) {
    if (part == ".." || part == ".") return VXCORE_ERR_INVALID_PARAM;
  }
  if (!notebook.IsHeadlessPathVisible(candidate.relative_path)) return VXCORE_ERR_NOT_FOUND;
  candidate.absolute_path = PathFromUtf8(notebook.GetAbsolutePath(candidate.relative_path));
  if (!IsPathWithin(notebook.GetRootFolder(), PathToUtf8(candidate.absolute_path), false)) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  auto current = PathFromUtf8(notebook.GetRootFolder());
  for (const auto &part : relative) {
    current /= part;
    if (CheckReparsePoint(PathToUtf8(current)) != ReparseState::kNo) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
  }
  const bool suffix = relative.extension() == ".vne";
  const FileRecord *record = nullptr;
  const auto error = notebook.GetFolderManager()->GetFileInfo(candidate.relative_path, &record);
  if (error != VXCORE_OK) {
    return suffix && error == VXCORE_ERR_NOT_FOUND ? VXCORE_ERR_ENCRYPTION_FORMAT : error;
  }
  if (!record) return VXCORE_ERR_ENCRYPTION_FORMAT;
  candidate.file_id = record->id;
  if (record->metadata.is_object() && record->metadata.contains(kJsonKeyEncrypted)) {
    const auto &marker = record->metadata.at(kJsonKeyEncrypted);
    if (!marker.is_boolean()) return VXCORE_ERR_ENCRYPTION_FORMAT;
    candidate.encrypted = marker.get<bool>();
  }
  if (suffix != candidate.encrypted) return VXCORE_ERR_ENCRYPTION_FORMAT;
  if (candidate.encrypted) {
    const auto editor = record->metadata.find(kJsonKeyEditorType);
    if (editor == record->metadata.end() ||
        (*editor != "markdown" && *editor != "text" && *editor != "mindmap")) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
    candidate.editor_type = editor->get<std::string>();
  }
  out_candidate = std::move(candidate);
  return VXCORE_OK;
}

VxCoreError ReadEncryptionSource(Notebook &notebook, const char *file_path,
                                  std::unique_ptr<EncryptionKeySource> &out_source,
                                  EncryptionCandidate &out_candidate) {
  if (file_path) {
    const auto error = ReadEncryptionCandidate(notebook, file_path, out_candidate);
    if (error != VXCORE_OK) return error;
    if (!out_candidate.encrypted) return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  auto error = EncryptionKeySource::Read(out_candidate.absolute_path,
                                         PathFromUtf8(notebook.GetMetadataFolder()), out_source);
  if (error != VXCORE_OK) return error;
  // v2 may retain an origin notebook identity after portable recovery. Only the
  // legacy vault is required to belong to the currently registered notebook.
  if ((out_source->IsLegacy() && out_source->Envelope().notebook_id != notebook.GetId()) ||
      (file_path && (!out_source->Header() || out_source->Header()->kind != "note"))) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  return VXCORE_OK;
}

VxCoreError RevalidateEncryptionSource(Notebook &notebook, const fs::path &root,
                                        const EncryptionCandidate &candidate,
                                        const EncryptionKeySource &source) {
  fs::path current_root;
  auto error = CheckNotebookIdentity(notebook, false, current_root);
  if (error != VXCORE_OK) return error;
  if (current_root != root) return VXCORE_ERR_INVALID_STATE;
  if (!candidate.relative_path.empty()) {
    EncryptionCandidate current;
    error = ReadEncryptionCandidate(notebook, candidate.relative_path.c_str(), current);
    if (error != VXCORE_OK) return error;
    if (current.absolute_path != candidate.absolute_path ||
        current.file_id != candidate.file_id || current.editor_type != candidate.editor_type ||
        current.encrypted != candidate.encrypted) {
      return VXCORE_ERR_INVALID_STATE;
    }
  }
  return source.Revalidate();
}

VxCoreError AuthenticateSelectedNote(const EncryptionKeySource &source,
                                      const Encryption::Key &notebook_key) {
  if (!source.Header()) return VXCORE_OK;
  Encryption::Key note_key;
  const auto &envelope = source.Envelope();
  return Encryption::UnwrapNoteKey(envelope.notebook_id, envelope.notebook_key_id,
                                    notebook_key, *source.Header(), note_key);
}

VxCoreError AcquireSourceKey(const NotebookEncryption *owner, const EncryptionKeySource &source,
                              std::shared_ptr<const Encryption::Key> &out_key) {
  if (!owner) return VXCORE_ERR_ENCRYPTION_LOCKED;
  Encryption::KeyEnvelope authenticated;
  Encryption::ObjectHeader legacy_selector;
  const auto *header = source.Header();
  if (!header) {
    legacy_selector.notebook_key_id = source.Envelope().notebook_key_id;
    header = &legacy_selector;
  }
  auto error = owner->AcquireNotebookKey(out_key, &authenticated, header);
  if (error == VXCORE_OK && !Encryption::SameEnvelope(authenticated, source.Envelope())) {
    out_key.reset();
    return VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
  }
  return error;
}

VxCoreError EnsureEncryptedGitAttributes(const Notebook &notebook) {
  const auto path = PathFromUtf8(notebook.GetRootFolder()) / ".gitattributes";
  bool exists = false;
  auto error = EntryExists(path, exists);
  if (error != VXCORE_OK) {
    return error;
  }
  std::string bytes;
  if (exists) {
    if (CheckReparsePoint(PathToUtf8(path)) != ReparseState::kNo) {
      return VXCORE_ERR_INVALID_STATE;
    }
    // Generic ReadFile intentionally retains its ordinary text-mode semantics.
    // Encryption policy edits must preserve existing CRLF and every unrelated byte.
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
      return VXCORE_ERR_IO;
    }
    const auto size = input.tellg();
    if (size < 0) {
      return VXCORE_ERR_IO;
    }
    bytes.resize(static_cast<size_t>(size));
    input.seekg(0);
    if (!bytes.empty()) {
      input.read(&bytes[0], static_cast<std::streamsize>(bytes.size()));
    }
    if (!input) {
      return VXCORE_ERR_IO;
    }
    if (input.peek() != std::char_traits<char>::eof() || input.bad()) {
      return VXCORE_ERR_IO;
    }
  }
  // Only the last effective line is accepted: a preceding rule could be overridden
  // by later user rules. Appending preserves every existing byte and makes this
  // initialization's binary policy take precedence in this attributes file.
  const std::string rule = "*.vne -text -diff -merge";
  std::string last_line;
  std::istringstream lines(bytes);
  for (std::string line; std::getline(lines, line);) {
    const auto first = line.find_first_not_of(" \t\r");
    if (first != std::string::npos && line[first] != '#') {
      const auto last = line.find_last_not_of(" \t\r");
      last_line = line.substr(first, last - first + 1);
    }
  }
  if (last_line == rule) {
    return VXCORE_OK;
  }
  if (!bytes.empty() && bytes.back() != '\n') {
    bytes.push_back('\n');
  }
  bytes += rule + "\n";
  return WriteFileAtomic(path, bytes);
}

// Only roll back a newly claimed profile directory. Never clean up an existing
// binding, a replacement, or any files in the notebook itself.
struct PendingMetadata {
  fs::path path;
  FileIdentity identity;
  bool owned = false;

  VxCoreError Claim(const fs::path &parent, const std::string &id) {
    auto destination = parent / PathFromUtf8(id);
    bool exists = false;
    const auto probe = EntryExists(destination, exists);
    if (probe != VXCORE_OK) return probe;
    if (exists) return VXCORE_ERR_ALREADY_EXISTS;
    path = parent / (".clone-" + GenerateUUID());
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec || !fs::create_directory(path, ec)) return VXCORE_ERR_IO;
    if (GetFileIdentity(path, identity) != VXCORE_OK || !identity.directory) return VXCORE_ERR_IO;
    owned = true;
    const auto installed = RenameNoReplace(path, destination);
    if (installed != VXCORE_OK) return installed;
    path.swap(destination);
    return VXCORE_OK;
  }

  ~PendingMetadata() {
    if (!owned) return;
    FileIdentity current;
    if (GetFileIdentity(path, current) != VXCORE_OK || !identity.SameObject(current)) return;
    std::error_code ec;
    fs::remove_all(path, ec);
    if (ec) VXCORE_LOG_ERROR("Failed to remove unpublished notebook metadata");
  }
};

bool SafeOwnerId(const std::string &id) {
  return !id.empty() && id.size() <= NotebookManager::kOwnerIdLimit &&
         std::all_of(id.begin(), id.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
         });
}

bool Overlap(std::string_view a, std::string_view b) {
  if (a.size() > b.size()) std::swap(a, b);
  return b.substr(0, a.size()) == a && (a.size() == b.size() || b[a.size()] == '/');
}

VxCoreError CheckBackups(const fs::path &root) {
  for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
    const auto &path = it->path();
    if (ToLowerString(PathToUtf8(path.extension())) == ".vswp") return VXCORE_ERR_BUSY;
    const auto state = CheckReparsePoint(PathToUtf8(path));
    if (state == ReparseState::kError) return VXCORE_ERR_IO;
    if (state == ReparseState::kYes || path.filename() == BundledNotebook::kMetadataFolderName)
      it.disable_recursion_pending();
  }
  return VXCORE_OK;
}

}  // namespace

struct NotebookManager::EncryptionSetup {
  struct Prepared {
    std::string notebook_id;
    std::string source_notebook_id;
    fs::path root;
    fs::path source_root;
    std::shared_ptr<NotebookEncryption> owner;
    std::shared_ptr<NotebookEncryption> source_owner;
    Encryption::KeyEnvelope envelope;
    Encryption::KeyEnvelope source_envelope;
    std::shared_ptr<const Encryption::Key> source_notebook_key;
    std::shared_ptr<const Encryption::Key> master_key;
    std::shared_ptr<const Encryption::Key> notebook_key;
  };
  // Empty after commit/free. Retain just this shell until context teardown so an
  // old handle can never alias a newly allocated setup during this context lifetime.
  std::unique_ptr<Prepared> prepared;
};

struct NotebookManager::EncryptionSession {
  struct MasterKeyEntry {
    // vaultId is the map key. These are public authenticated password-envelope
    // fields only; never retain a password or derived KEK in the session.
    std::array<unsigned char, 16> salt;
    Encryption::WrappedKey master_key;
    std::shared_ptr<const Encryption::Key> key;

    MasterKeyEntry(const Encryption::KeyEnvelope &envelope,
                   std::shared_ptr<const Encryption::Key> value)
        : salt(envelope.salt), master_key(envelope.master_key), key(std::move(value)) {}

    bool Matches(const Encryption::KeyEnvelope &envelope) const noexcept {
      return salt == envelope.salt && master_key.nonce == envelope.master_key.nonce &&
             master_key.ciphertext == envelope.master_key.ciphertext;
    }
  };
  std::mutex mutex;
  std::map<std::string, MasterKeyEntry> master_keys;
  std::vector<std::shared_ptr<NotebookEncryption>> owners;
  std::map<EncryptionSetup *, std::unique_ptr<EncryptionSetup>> setups;
  size_t active_operations = 0;
  bool publishing = false;
  bool locking = false;

  struct Operation {
    EncryptionSession &session;
    bool active = false;
    explicit Operation(EncryptionSession &value) : session(value) {
      std::lock_guard<std::mutex> lock(session.mutex);
      if (!session.locking) {
        ++session.active_operations;
        active = true;
      }
    }
    ~Operation() {
      if (active) {
        std::lock_guard<std::mutex> lock(session.mutex);
        --session.active_operations;
      }
    }
  };
};

std::shared_ptr<NotebookManager::EncryptionSession>
NotebookManager::GetEncryptionSession(bool create) const {
  auto session = std::atomic_load(&encryption_session_);
  if (!session && create) {
    auto candidate = std::make_shared<EncryptionSession>();
    if (std::atomic_compare_exchange_strong(&encryption_session_, &session, candidate)) {
      session = std::move(candidate);
    }
  }
  return session;
}

VxCoreError NotebookManager::RegisterEncryptionOwner(Notebook &notebook,
                                                     EncryptionSession &session) {
  NotebookEncryption *owner = nullptr;
  auto error = notebook.EnsureEncryption(owner);
  if (error != VXCORE_OK) {
    return error;
  }
  std::lock_guard<std::mutex> lock(session.mutex);
  for (const auto &entry : session.owners) {
    if (entry.get() == owner) {
      return VXCORE_OK;
    }
  }
  session.owners.push_back(std::atomic_load(&notebook.encryption_));
  return VXCORE_OK;
}

VxCoreError NotebookManager::InstallMasterKey(
    const Encryption::KeyEnvelope &authenticated_envelope, Encryption::Key &&master_key) {
  const auto &vault_id = authenticated_envelope.vault_id;
  if (!Encryption::IsCanonicalUuid(vault_id)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  if (!master_key.IsValid()) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  try {
    auto session = GetEncryptionSession(true);
    auto key = std::make_shared<Encryption::Key>(std::move(master_key));
    std::lock_guard<std::mutex> lock(session->mutex);
    if (session->locking || session->publishing) {
      return VXCORE_ERR_INVALID_STATE;
    }
    const auto found = session->master_keys.find(vault_id);
    if (found != session->master_keys.end()) {
      return found->second.Matches(authenticated_envelope) &&
                     Encryption::KeysEqual(*found->second.key, *key)
                 ? VXCORE_OK : VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
    }
    session->master_keys.emplace(vault_id,
                                 EncryptionSession::MasterKeyEntry(authenticated_envelope,
                                                                    std::move(key)));
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

VxCoreError NotebookManager::AcquireMasterKey(
    const std::string &vault_id, std::shared_ptr<const Encryption::Key> &out_key) const {
  out_key.reset();
  if (!Encryption::IsCanonicalUuid(vault_id)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto session = GetEncryptionSession(false);
  if (!session) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  std::lock_guard<std::mutex> lock(session->mutex);
  const auto found = session->master_keys.find(vault_id);
  if (session->locking || found == session->master_keys.end()) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  out_key = found->second.key;
  return VXCORE_OK;
}

VxCoreError NotebookManager::LockMasterKeys() { return LockAllEncryption(); }

VxCoreError NotebookManager::LockAllEncryption() {
  auto session = GetEncryptionSession(false);
  if (!session) return VXCORE_OK;
  decltype(EncryptionSession::master_keys) master_keys;
  std::unique_lock<std::mutex> lock(session->mutex);
  if (session->active_operations || session->publishing || session->locking) {
    return VXCORE_ERR_INVALID_STATE;
  }
  for (const auto &entry : session->setups) {
    if (entry.second->prepared) return VXCORE_ERR_INVALID_STATE;
  }
  std::vector<decltype(NotebookEncryption::notebook_keys_)> notebook_keys(session->owners.size());
  std::vector<std::unique_lock<std::mutex>> owner_locks;
  owner_locks.reserve(session->owners.size());
  for (const auto &owner : session->owners) owner_locks.emplace_back(owner->mutex_);
  // Hold every sparse owner lock before checking any key: no lease can appear
  // between an earlier preflight and detachment of a later owner's entire ring.
  for (const auto &entry : session->master_keys) {
    if (entry.second.key.use_count() != 1) return VXCORE_ERR_INVALID_STATE;
  }
  for (const auto &owner : session->owners) {
    if (owner->locking_) return VXCORE_ERR_INVALID_STATE;
    for (const auto &entry : owner->notebook_keys_) {
      if (entry.second.key.use_count() != 1) return VXCORE_ERR_INVALID_STATE;
    }
  }
  session->locking = true;
  for (size_t index = 0; index < session->owners.size(); ++index) {
    auto &owner = session->owners[index];
    owner->locking_ = true;
    notebook_keys[index].swap(owner->notebook_keys_);
    owner->default_key_id_.clear();
  }
  master_keys.swap(session->master_keys);
  owner_locks.clear();
  lock.unlock();
  notebook_keys.clear();
  master_keys.clear();  // Wipe guarded allocations without any registry mutex held.
  lock.lock();
  for (const auto &owner : session->owners) {
    std::lock_guard<std::mutex> owner_lock(owner->mutex_);
    owner->locking_ = false;
  }
  session->locking = false;
  return VXCORE_OK;
}

VxCoreError NotebookManager::ReconcileNotebookEncryption(const std::string &notebook_id,
                                                          bool confirm_uninitialized) {
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  fs::path root;
  nlohmann::json persisted;
  auto error = CheckNotebookIdentity(*notebook, false, root, &persisted);
  if (error != VXCORE_OK) return error;
  bool key_exists = false;
  error = EntryExists(EncryptionKeyPath(*notebook), key_exists);
  if (error != VXCORE_OK) return error;
  auto config = NotebookConfig::FromJson(persisted);
  if (key_exists) {
    Encryption::KeyEnvelope envelope;
    error = ReadNotebookEnvelope(*notebook, envelope);
    if (error != VXCORE_OK) return error;
    if (config.encryption_initialized == true) return VXCORE_OK;
  } else {
    error = CheckNotebookEncryptionSyncState(notebook->GetMetadataFolder());
    if (error != VXCORE_OK) return error;
    if (config.encryption_initialized == true) return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    if (config.encryption_initialized == false) return VXCORE_OK;
    if (!confirm_uninitialized) return VXCORE_ERR_INVALID_STATE;
  }
  // The private writer enforces writability only on this actual publication path.
  config.encryption_initialized = key_exists;
  return static_cast<BundledNotebook *>(notebook)->PersistConfig(config, true);
}

VxCoreError NotebookManager::PrepareNotebookEncryption(
    const std::string &notebook_id, const std::string &source_notebook_id,
    const void *password, size_t password_size, EncryptionSetup *&out_setup) {
  out_setup = nullptr;
  if ((!password && password_size) || notebook_id.empty()) {
    return !password && password_size ? VXCORE_ERR_NULL_POINTER : VXCORE_ERR_INVALID_PARAM;
  }
  auto session = GetEncryptionSession(true);
  EncryptionSession::Operation operation(*session);
  if (!operation.active) return VXCORE_ERR_INVALID_STATE;
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  auto prepared = std::make_unique<EncryptionSetup::Prepared>();
  auto error = CheckNotebookIdentity(*notebook, true, prepared->root);
  if (error == VXCORE_OK) error = RegisterEncryptionOwner(*notebook, *session);
  if (error != VXCORE_OK) return error;
  prepared->notebook_id = notebook_id;
  prepared->owner = std::atomic_load(&notebook->encryption_);
  Encryption::Key master_key, notebook_key;
  if (source_notebook_id.empty()) {
    error = Encryption::PrepareNewKeys(notebook_id, password, password_size,
                                       prepared->envelope, master_key, notebook_key);
    if (error == VXCORE_OK) {
      prepared->master_key = std::make_shared<Encryption::Key>(std::move(master_key));
    }
  } else {
    if (source_notebook_id == notebook_id) return VXCORE_ERR_INVALID_PARAM;
    auto *source = GetNotebook(source_notebook_id);
    if (!source) return VXCORE_ERR_NOT_FOUND;
    error = CheckNotebookIdentity(*source, false, prepared->source_root);
    if (error == VXCORE_OK) error = RegisterEncryptionOwner(*source, *session);
    if (error != VXCORE_OK) return error;
    prepared->source_notebook_id = source_notebook_id;
    prepared->source_owner = std::atomic_load(&source->encryption_);
    error = prepared->source_owner->AcquireNotebookKey(prepared->source_notebook_key,
                                                        &prepared->source_envelope);
    if (error != VXCORE_OK) return error;
    if (password_size) {
      Encryption::Key source_key;
      error = Encryption::UnlockKeys(prepared->source_envelope,
                                     prepared->source_envelope.notebook_id, password,
                                     password_size, master_key, source_key);
      if (error == VXCORE_OK &&
          !Encryption::KeysEqual(source_key, *prepared->source_notebook_key)) {
        return VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
      }
      if (error == VXCORE_OK) {
        prepared->master_key = std::make_shared<Encryption::Key>(std::move(master_key));
      }
    } else {
      error = AcquireMasterKey(prepared->source_envelope.vault_id, prepared->master_key);
    }
    if (error == VXCORE_OK) {
      error = Encryption::PrepareNotebookKeys(prepared->source_envelope, *prepared->master_key,
                                              notebook_id, prepared->envelope, notebook_key);
    }
  }
  if (error != VXCORE_OK) return error;
  prepared->notebook_key = std::make_shared<Encryption::Key>(std::move(notebook_key));
  auto setup = std::make_unique<EncryptionSetup>();
  setup->prepared = std::move(prepared);
  auto *handle = setup.get();
  {
    std::lock_guard<std::mutex> lock(session->mutex);
    session->setups.emplace(handle, std::move(setup));
  }
  out_setup = handle;
  return VXCORE_OK;
}

VxCoreError NotebookManager::InstallEncryptionKeys(
    Notebook &notebook, EncryptionSession &session, const Encryption::KeyEnvelope &envelope,
    std::shared_ptr<const Encryption::Key> master_key,
    std::shared_ptr<const Encryption::Key> notebook_key, bool ensure_attributes) {
  auto owner = std::atomic_load(&notebook.encryption_);
  if (!owner || !master_key || !master_key->IsValid() ||
      !notebook_key || !notebook_key->IsValid()) {
    return VXCORE_ERR_ENCRYPTION_LOCKED;
  }
  // Reserve the MK node before installing anything. A publication reservation
  // excludes competing registry installs/Lock All without holding locks over IO.
  decltype(EncryptionSession::master_keys) pending_master;
  pending_master.emplace(envelope.vault_id,
                         EncryptionSession::MasterKeyEntry(envelope, std::move(master_key)));
  {
    std::lock_guard<std::mutex> lock(session.mutex);
    if (session.locking || session.publishing) return VXCORE_ERR_INVALID_STATE;
    const auto found = session.master_keys.find(envelope.vault_id);
    if (found != session.master_keys.end() &&
        (!found->second.Matches(envelope) ||
         !Encryption::KeysEqual(*found->second.key, *pending_master.begin()->second.key))) {
      return VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
    }
    session.publishing = true;
  }
  struct Publication {
    EncryptionSession &session;
    ~Publication() {
      std::lock_guard<std::mutex> lock(session.mutex);
      session.publishing = false;
    }
  } publication{session};
  // Only the ring's public API installs NKs; existing leased keys are never
  // replaced. All allocating/authenticating work precedes the sole disk change.
  const auto error = owner->InstallNotebookKey(envelope, std::move(notebook_key));
  if (error != VXCORE_OK) return error;
  {
    std::lock_guard<std::mutex> lock(session.mutex);
    if (session.master_keys.find(envelope.vault_id) == session.master_keys.end()) {
      session.master_keys.insert(pending_master.extract(pending_master.begin()));
    }
  }
  return ensure_attributes ? EnsureEncryptedGitAttributes(notebook) : VXCORE_OK;
}

VxCoreError NotebookManager::CommitNotebookEncryption(EncryptionSetup *setup) {
  auto session = GetEncryptionSession(false);
  if (!session || !setup) return VXCORE_ERR_INVALID_PARAM;
  EncryptionSession::Operation operation(*session);
  if (!operation.active) return VXCORE_ERR_INVALID_STATE;
  std::unique_ptr<EncryptionSetup::Prepared> prepared;
  {
    std::lock_guard<std::mutex> lock(session->mutex);
    const auto found = session->setups.find(setup);
    if (found == session->setups.end() || !found->second->prepared) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    prepared = std::move(found->second->prepared);
  }
  // Every exit consumes an owned handle. Contexts remain ephemeral: never write
  // encryption.vne or promote the legacy encryptionInitialized marker.
  auto *notebook = GetNotebook(prepared->notebook_id);
  if (!notebook || notebook->GetEncryption() != prepared->owner.get()) {
    return VXCORE_ERR_INVALID_STATE;
  }
  fs::path root;
  auto error = CheckNotebookIdentity(*notebook, true, root);
  if (error != VXCORE_OK) return error;
  if (root != prepared->root) return VXCORE_ERR_INVALID_STATE;
  if (!prepared->source_notebook_id.empty()) {
    auto *source = GetNotebook(prepared->source_notebook_id);
    if (!source || source->GetEncryption() != prepared->source_owner.get()) {
      return VXCORE_ERR_INVALID_STATE;
    }
    error = CheckNotebookIdentity(*source, false, root);
    if (error != VXCORE_OK) return error;
    if (root != prepared->source_root) return VXCORE_ERR_INVALID_STATE;
    Encryption::ObjectHeader selector;
    selector.version = 2;
    selector.notebook_key_id = prepared->source_envelope.notebook_key_id;
    selector.envelope = prepared->source_envelope;
    std::shared_ptr<const Encryption::Key> source_key;
    error = prepared->source_owner->AcquireNotebookKey(source_key, nullptr, &selector);
    if (error != VXCORE_OK) return error;
    if (source_key != prepared->source_notebook_key) return VXCORE_ERR_INVALID_STATE;
  }
  return InstallEncryptionKeys(*notebook, *session, prepared->envelope,
                                prepared->master_key, prepared->notebook_key, true);
}

void NotebookManager::FreeEncryptionSetup(EncryptionSetup *setup) {
  auto session = GetEncryptionSession(false);
  if (!session || !setup) {
    return;
  }
  // Count the wipe as an active operation, so Lock All cannot report success
  // after detachment but before the final guarded allocation has been erased.
  EncryptionSession::Operation operation(*session);
  std::unique_ptr<EncryptionSetup::Prepared> prepared;
  {
    std::lock_guard<std::mutex> lock(session->mutex);
    const auto found = session->setups.find(setup);
    if (found != session->setups.end()) {
      prepared = std::move(found->second->prepared);
    }
  }
}

VxCoreError NotebookManager::UnlockNotebookEncryption(const std::string &notebook_id,
                                                       const void *password,
                                                       size_t password_size,
                                                       const char *file_path) {
  if (!password && password_size) return VXCORE_ERR_NULL_POINTER;
  auto session = GetEncryptionSession(true);
  EncryptionSession::Operation operation(*session);
  if (!operation.active) return VXCORE_ERR_INVALID_STATE;
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  fs::path root;
  auto error = CheckNotebookIdentity(*notebook, false, root);
  EncryptionCandidate candidate;
  std::unique_ptr<EncryptionKeySource> source;
  if (error == VXCORE_OK) error = ReadEncryptionSource(*notebook, file_path, source, candidate);
  if (error != VXCORE_OK) return error;
  const auto &envelope = source->Envelope();
  Encryption::Key master_key, notebook_key;
  // Embedded envelopes carry their authenticated origin identity, independent of
  // the current containing notebook. No registry mutex or IO gate covers this KDF.
  error = Encryption::UnlockKeys(envelope, envelope.notebook_id, password, password_size,
                                 master_key, notebook_key);
  if (error == VXCORE_OK) error = AuthenticateSelectedNote(*source, notebook_key);
  if (error != VXCORE_OK) return error;
  // Recheck identity, candidate metadata/path and complete source after the KDF.
  error = RevalidateEncryptionSource(*notebook, root, candidate, *source);
  if (error == VXCORE_OK) error = RegisterEncryptionOwner(*notebook, *session);
  if (error != VXCORE_OK) return error;
  return InstallEncryptionKeys(*notebook, *session, envelope,
                                std::make_shared<Encryption::Key>(std::move(master_key)),
                                std::make_shared<Encryption::Key>(std::move(notebook_key)));
}

VxCoreError NotebookManager::UnlockNotebookWithCachedMaster(const std::string &notebook_id,
                                                           const char *file_path) {
  // Protected candidates only. Public password unlock still authenticates the
  // supplied password even when an equivalent MK/NK is already in memory.
  try {
    auto *notebook = GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    fs::path root;
    auto error = CheckNotebookIdentity(*notebook, false, root);
    EncryptionCandidate candidate;
    std::unique_ptr<EncryptionKeySource> source;
    if (error == VXCORE_OK) error = ReadEncryptionSource(*notebook, file_path, source, candidate);
    if (error != VXCORE_OK) return error;
    auto session = GetEncryptionSession(false);
    if (!session) return VXCORE_ERR_ENCRYPTION_LOCKED;
    EncryptionSession::Operation operation(*session);
    if (!operation.active) return VXCORE_ERR_INVALID_STATE;
    std::shared_ptr<const Encryption::Key> cached_notebook_key;
    error = AcquireSourceKey(notebook->GetEncryption(), *source, cached_notebook_key);
    if (error == VXCORE_OK) {
      error = AuthenticateSelectedNote(*source, *cached_notebook_key);
      return error == VXCORE_OK ? RevalidateEncryptionSource(*notebook, root, candidate, *source)
                               : error;
    }
    if (error != VXCORE_ERR_ENCRYPTION_LOCKED) return error;
    const auto &envelope = source->Envelope();
    std::shared_ptr<const Encryption::Key> master_key;
    {
      std::lock_guard<std::mutex> lock(session->mutex);
      const auto found = session->master_keys.find(envelope.vault_id);
      if (found == session->master_keys.end()) return VXCORE_ERR_ENCRYPTION_LOCKED;
      if (!found->second.Matches(envelope)) return VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
      master_key = found->second.key;
    }
    Encryption::Key notebook_key;
    error = Encryption::UnlockNotebookKey(envelope, *master_key, notebook_key);
    if (error == VXCORE_OK) error = AuthenticateSelectedNote(*source, notebook_key);
    if (error == VXCORE_OK) error = RevalidateEncryptionSource(*notebook, root, candidate, *source);
    if (error == VXCORE_OK) error = RegisterEncryptionOwner(*notebook, *session);
    if (error != VXCORE_OK) return error;
    return InstallEncryptionKeys(*notebook, *session, envelope, std::move(master_key),
                                  std::make_shared<Encryption::Key>(std::move(notebook_key)));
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

VxCoreError NotebookManager::GetEncryptionStatus(const std::string &notebook_id,
                                                  const char *file_path,
                                                  std::string &out_status_json) {
  out_status_json.clear();
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  fs::path root;
  nlohmann::json config;
  auto error = CheckNotebookIdentity(*notebook, false, root, &config);
  if (error != VXCORE_OK) return error;
  EncryptionCandidate candidate;
  if (file_path) {
    error = ReadEncryptionCandidate(*notebook, file_path, candidate);
    if (error != VXCORE_OK) return error;
  }
  Encryption::KeyEnvelope envelope;
  bool initialized = false;
  bool unlocked = false;
  int version = 0;
  if (candidate.encrypted) {
    std::unique_ptr<EncryptionKeySource> source;
    error = EncryptionKeySource::Read(candidate.absolute_path,
                                       PathFromUtf8(notebook->GetMetadataFolder()), source);
    if (error != VXCORE_OK) return error;
    if (!source->Header() || source->Header()->kind != "note" ||
        (source->IsLegacy() && source->Envelope().notebook_id != notebook_id)) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
    envelope = source->Envelope();
    version = source->Header()->version;
    initialized = true;
    std::shared_ptr<const Encryption::Key> key;
    error = AcquireSourceKey(notebook->GetEncryption(), *source, key);
    if (error != VXCORE_OK && error != VXCORE_ERR_ENCRYPTION_LOCKED &&
        error != VXCORE_ERR_ENCRYPTION_AUTH_FAILED) return error;
    unlocked = error == VXCORE_OK;
  } else {
    // A creation/status query describes the in-memory default first. It never
    // resolves an empty-path source or turns legacy-only errors into a v2 gate.
    if (auto *owner = notebook->GetEncryption()) {
      std::shared_ptr<const Encryption::Key> key;
      error = owner->AcquireNotebookKey(key, &envelope);
      if (error != VXCORE_OK && error != VXCORE_ERR_ENCRYPTION_LOCKED) return error;
      initialized = unlocked = error == VXCORE_OK;
    }
    if (!initialized) {
      Encryption::KeyEnvelope legacy;
      if (ReadNotebookEnvelope(*notebook, legacy) == VXCORE_OK) {
        envelope = std::move(legacy);
        initialized = true;
      }
    }
  }
  nlohmann::json status{{kJsonKeyInitialized, initialized},
                        {kJsonKeyEncryptionInitialized,
                         config.value(kJsonKeyEncryptionInitialized, nlohmann::json())},
                        {kJsonKeyUnlocked, unlocked},
                        {kJsonKeyEncrypted, candidate.encrypted},
                        {kJsonKeyVaultId, envelope.vault_id}};
  if (candidate.encrypted) status[kJsonKeyVersion] = version;
  out_status_json = status.dump();
  return VXCORE_OK;
}

VxCoreError NotebookManager::MigrateNoteEncryption(const std::string &notebook_id,
                                                   const char *file_path,
                                                   BufferManager &buffer_manager) {
  if (!file_path) return VXCORE_ERR_NULL_POINTER;
  if (!*file_path) return VXCORE_ERR_INVALID_PARAM;
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  fs::path root;
  auto error = CheckNotebookIdentity(*notebook, true, root);
  EncryptionCandidate candidate;
  std::unique_ptr<EncryptionKeySource> source;
  if (error == VXCORE_OK) error = ReadEncryptionSource(*notebook, file_path, source, candidate);
  if (error != VXCORE_OK) return error;
  // A v2 note needs no mutation, even if an existing buffer already owns it.
  if (source->Header()->version == 2) return source->Revalidate();
  // Caller maintenance prevents new loads while this preflight and migration run.
  // Compare filesystem identity too, so path aliases cannot bypass a live lease.
  for (const auto *buffer : buffer_manager.ListBuffers()) {
    if (buffer->IsVirtual() || !buffer->IsContentLoaded() ||
        buffer->GetNotebookId() != notebook_id) continue;
    const auto path = PathFromUtf8(notebook->GetAbsolutePath(buffer->GetFilePath()));
    std::error_code ec;
    if (path == candidate.absolute_path || fs::equivalent(path, candidate.absolute_path, ec)) {
      return VXCORE_ERR_INVALID_STATE;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) return VXCORE_ERR_IO;
  }
  auto session = GetEncryptionSession(false);
  if (!session) return VXCORE_ERR_ENCRYPTION_LOCKED;
  EncryptionSession::Operation operation(*session);
  if (!operation.active) return VXCORE_ERR_INVALID_STATE;
  std::shared_ptr<const Encryption::Key> notebook_key;
  error = AcquireSourceKey(notebook->GetEncryption(), *source, notebook_key);
  if (error == VXCORE_ERR_ENCRYPTION_LOCKED) {
    error = UnlockNotebookWithCachedMaster(notebook_id, file_path);
    if (error == VXCORE_OK) {
      error = AcquireSourceKey(notebook->GetEncryption(), *source, notebook_key);
    }
  }
  if (error != VXCORE_OK) return error;
  error = RevalidateEncryptionSource(*notebook, root, candidate, *source);
  if (error != VXCORE_OK) return error;
  // Reserve event data before publication. The codec reports a durable backup
  // rewrite even if the later note rewrite fails; every actual mutation is dirty.
  const nlohmann::json event{{kJsonKeyNotebookId, notebook_id}, {"path", candidate.relative_path}};
  bool changed = false;
  error = Encryption::MigrateNote(candidate.absolute_path, source->Envelope(), *notebook_key, changed);
  if (changed && event_manager_) {
    try {
      event_manager_->Emit(events::kFileSaved, event);
    } catch (...) {
      VXCORE_LOG_ERROR("Encrypted note migration committed; mutation listener failed");
    }
  }
  return error;
}

NotebookManager::NotebookManager(ConfigManager *config_manager, VxCoreNotebookAdmission admission,
                                 void *admission_userdata)
    : config_manager_(config_manager),
      admission_(admission),
      admission_userdata_(admission_userdata) {}

NotebookManager::~NotebookManager() = default;

VxCoreError NotebookManager::ReserveRoot(const std::string &root_folder) const {
  if (!admission_) return VXCORE_OK;
  if (root_folder.find('\0') != std::string::npos) return VXCORE_ERR_INVALID_PARAM;
  return admission_(root_folder.c_str(), admission_userdata_) == 1 ? VXCORE_OK : VXCORE_ERR_BUSY;
}

VxCoreError NotebookManager::AdmitNotebook(const std::string &root_folder) const {
  if (config_manager_->IsHeadless()) return VXCORE_ERR_READ_ONLY;
  return ReserveRoot(root_folder);
}

VxCoreError NotebookManager::PrepareOfflineWrite(const std::string &notebook_id, std::string source,
                                                 std::string target) {
  if (!config_manager_->IsHeadless() || !admission_ ||
      config_manager_->GetOwnerMode() != ConfigManager::OwnerMode::None)
    return VXCORE_ERR_INVALID_STATE;
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  notebook->offline_source_.clear();
  notebook->offline_target_.clear();
  const auto error = notebook->ValidateOfflineFiles(source, target);
  if (error != VXCORE_OK) return error;
  if (notebook->GetType() == NotebookType::Bundled) {
    const auto pending = static_cast<BundledNotebook *>(notebook)->RecordOfflineWrite(
        target.empty() ? source : target, dav_url_normalizer_);
    if (pending != VXCORE_OK) return pending;
  }
  notebook->offline_source_ = std::move(source);
  notebook->offline_target_ = std::move(target);
  return VXCORE_OK;
}

VxCoreError NotebookManager::CheckOwnerBinding(const NotebookRecord &target,
                                               const nlohmann::json &session, bool existing) const {
  if (!SafeOwnerId(target.id)) return VXCORE_ERR_INVALID_STATE;
  const auto root = PathFromUtf8(target.root_folder);
  if (!root.is_absolute() || root == root.root_path() || Notebook::IsHeadlessControlPath(root))
    return VXCORE_ERR_INVALID_PARAM;
  const auto key = [](const fs::path &path) {
    auto result = Notebook::HeadlessPathKey(CleanFsPath(path));
    if (!result.empty() && result.back() == '/') result.pop_back();
    return result;
  };
  const auto target_key = key(root);
  const auto local = PathFromUtf8(config_manager_->GetLocalDataPath());
  private_io::Validate(local / "notebooks" / PathFromUtf8(target.id), true);
  const auto profile = key(fs::weakly_canonical(local));
  const auto metadata = key(local / "notebooks" / PathFromUtf8(target.id));
  if (key(fs::weakly_canonical(root)) != target_key || Overlap(target_key, profile) ||
      Overlap(target_key,
              key(fs::weakly_canonical(PathFromUtf8(config_manager_->GetAppDataPath())))))
    return VXCORE_ERR_ALREADY_EXISTS;
  const auto identity = Notebook::HeadlessPathKey(target.id);
  const auto conflict = [&](const std::string &id, const std::string &path) {
    if (Notebook::HeadlessPathKey(id) == identity) return true;
    if (path.find('\0') != std::string::npos) return true;
    const auto other = PathFromUtf8(path);
    if (!other.is_absolute()) return true;
    const auto boundary = key(other);
    if (Overlap(target_key, boundary) || Overlap(metadata, boundary)) return true;
    const auto physical = key(fs::weakly_canonical(other));
    return Overlap(target_key, physical) || Overlap(metadata, physical);
  };
  // Discovery may have hidden a phantom, a duplicate or a registration of an
  // unknown type. None of these grants permission to reuse its root or ID.
  bool matched = false;
  for (const auto &entry : session.at("notebooks")) {
    const auto record = NotebookRecord::FromJson(entry);
    if (existing && !matched && record.id == target.id && record.type == target.type &&
        CleanPath(record.root_folder) == CleanPath(target.root_folder)) {
      if (entry.contains(kJsonKeyReadOnly) && !entry.at(kJsonKeyReadOnly).is_boolean())
        return VXCORE_ERR_INVALID_STATE;
      if (!target.read_only && record.read_only) return VXCORE_ERR_READ_ONLY;
      matched = true;
      continue;
    }
    if (conflict(record.id, record.root_folder)) return VXCORE_ERR_ALREADY_EXISTS;
    // A restored directory may have a different on-disk ID from its stale
    // record. Discovery deliberately leaves it unopened; it still owns both
    // identities until the desktop reconciles the registration.
    if (entry.contains(kJsonKeyType) && entry.at(kJsonKeyType) == "bundled" &&
        !notebooks_.count(record.id) && private_io::IsDirectory(PathFromUtf8(record.root_folder))) {
      const auto admission = ReserveRoot(record.root_folder);
      if (admission != VXCORE_OK) return admission;
      const auto config =
          PathFromUtf8(record.root_folder) / BundledNotebook::kMetadataFolderName / "config.json";
      if (private_io::IsRegularFile(config)) {
        nlohmann::json current;
        if (LoadJsonFile(config, current) == VXCORE_OK && current.is_object() &&
            current.contains(kJsonKeyId) && current.at(kJsonKeyId).is_string() &&
            Notebook::HeadlessPathKey(current.at(kJsonKeyId).get<std::string>()) == identity)
          return VXCORE_ERR_ALREADY_EXISTS;
      }
    }
  }
  if (existing && !matched) return VXCORE_ERR_INVALID_STATE;
  for (const auto &item : notebooks_) {
    if (existing && item.first == target.id) continue;
    if (conflict(item.first, item.second->GetRootFolder())) return VXCORE_ERR_ALREADY_EXISTS;
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::CheckOwnerState(const Notebook &book, bool closing) const {
  if (book.IsSyncApplyInProgress() || book.IsEncryptionRecoveryRequired())
    return VXCORE_ERR_INVALID_STATE;
  NotebookRecord record;
  record.id = book.GetId();
  record.root_folder = book.GetRootFolder();
  record.type = book.GetType();
  record.read_only = book.ReadOnlyFlag();
  nlohmann::json session;
  auto error = config_manager_->ReadRegistrationSession(session);
  if (error != VXCORE_OK) return error;
  error = CheckOwnerBinding(record, session, true);
  if (error != VXCORE_OK) return error;
  const auto root = PathFromUtf8(book.GetRootFolder());
  if (!private_io::IsDirectory(root) || private_io::Exists(book.OfflineChangePath()))
    return VXCORE_ERR_INVALID_STATE;
  if (book.GetType() == NotebookType::Raw) {
    if (private_io::Exists(root / BundledNotebook::kMetadataFolderName))
      return VXCORE_ERR_INVALID_STATE;
  } else {
    const auto &bundled = static_cast<const BundledNotebook &>(book);
    if (closing) {
      const auto &config = book.GetConfig();
      const auto destination =
          SyncRouteIdentity(config.sync_backend, config.sync_remote_url, dav_url_normalizer_);
      error = bundled.CheckOfflineRoute(destination, dav_url_normalizer_);
      if (error != VXCORE_OK) return error;
    }
    error = bundled.CheckOwnerState(closing);
    if (error != VXCORE_OK) return error;

    // A retained source can have its only move proof at the destination. A
    // pending peer is deliberately absent from ordinary headless discovery.
    for (const auto &entry : session.at("notebooks")) {
      const auto peer = NotebookRecord::FromJson(entry);
      if (peer.id == record.id || !entry.contains(kJsonKeyType) ||
          entry.at(kJsonKeyType) != "bundled")
        continue;
      error = CheckMoveReceipts(record.id, peer);
      if (error != VXCORE_OK) return error;
    }
  }
  return closing ? CheckBackups(root) : VXCORE_OK;
}

VxCoreError NotebookManager::CheckMoveReceipts(const std::string &id,
                                               const NotebookRecord &peer) const {
  if (peer.type != NotebookType::Bundled) return VXCORE_OK;
  const auto transfer =
      PathFromUtf8(peer.root_folder) / BundledNotebook::kMetadataFolderName / "vx_transfer";
  if (!private_io::Exists(transfer) || private_io::IsEmpty(transfer)) return VXCORE_OK;
  if (!private_io::IsRegularFile(transfer.parent_path() / "config.json"))
    return VXCORE_ERR_INVALID_STATE;
  BundledNotebook probe(config_manager_->GetLocalDataPath(), peer.root_folder);
  if (probe.LoadConfig() != VXCORE_OK || probe.GetId() != peer.id) return VXCORE_ERR_INVALID_STATE;
  NodeTransferPendingMoves moves;
  if (NodeTransfer::CollectPendingMoves(&probe, moves) != VXCORE_OK)
    return VXCORE_ERR_INVALID_STATE;
  for (const auto &token : moves.resume_tokens) {
    if (token.at("sourceNotebookId") == id || token.at("destinationNotebookId") == id)
      return VXCORE_ERR_INVALID_STATE;
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::CheckTransferState(const std::string &id) {
  const auto *book = GetNotebook(id);
  if (!book) return VXCORE_ERR_NOT_FOUND;
  if (book->GetType() != NotebookType::Bundled) return VXCORE_OK;
  // A retained source need not have its own receipt. Inspect both ends,
  // including peers with no open metadata store. A prepared transfer's own
  // staging directory is not a receipt: it has no journal until commit.
  for (const auto &root : excluded_bundle_roots_) {
    const auto metadata = PathFromUtf8(root) / BundledNotebook::kMetadataFolderName;
    // The grant cannot authorize opening this notebook to identify the source.
    if (BundledNotebook::TransferPending(metadata)) return VXCORE_ERR_INVALID_STATE;
  }
  for (const auto &record : config_manager_->GetSessionConfig().notebooks) {
    const auto error = CheckMoveReceipts(id, record);
    if (error != VXCORE_OK) return error;
  }
  for (const auto &peer : unavailable_bundles_) {
    const auto error = CheckMoveReceipts(id, peer);
    if (error != VXCORE_OK) return error;
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::CheckOwnerClose(const std::string &id) {
  const auto *book = GetNotebook(id);
  if (!book) return VXCORE_ERR_NOT_FOUND;
  try {
    const auto error = CheckOwnerState(*book, true);
    return error == VXCORE_OK || error == VXCORE_ERR_BUSY ? error : VXCORE_ERR_INVALID_STATE;
  } catch (const fs::filesystem_error &) {
    return VXCORE_ERR_INVALID_STATE;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_INVALID_STATE;
  } catch (const webdav::Failure &) {
    return VXCORE_ERR_INVALID_STATE;
  }
}

VxCoreError NotebookManager::PrepareOwnerMutation(const std::string &id) {
  auto *book = GetNotebook(id);
  if (!book) return VXCORE_ERR_NOT_FOUND;
  if (book->ReadOnlyFlag()) return VXCORE_ERR_READ_ONLY;
  if (!book->IsHeadless()) return VXCORE_OK;
  if (!book->nested_roots_.empty()) return VXCORE_ERR_ALREADY_EXISTS;
  auto error = CheckOwnerState(*book, false);
  if (error != VXCORE_OK) return error;
  if (book->GetType() == NotebookType::Bundled) {
    error = static_cast<BundledNotebook *>(book)->PrepareOwnerMutation(dav_url_normalizer_);
    if (error != VXCORE_OK) return error;
  }
  // This is a single-command owner, not a new desktop context. Raw discovery
  // already owns its identity DB and a runtime-only backup ignore policy.
  book->headless_ = false;
  return VXCORE_OK;
}

VxCoreError NotebookManager::RegisterOwnerNotebook(const std::string &path, const std::string &name,
                                                   NotebookType type, bool create, std::string &id,
                                                   bool &created) {
  const bool bundled = type == NotebookType::Bundled;
  if ((create || !bundled) && name.find_first_not_of(" \t\r\n") == std::string::npos)
    return VXCORE_ERR_INVALID_PARAM;
  auto root = PathFromUtf8(path);
  if (!root.is_absolute() || std::find(root.begin(), root.end(), "..") != root.end())
    return VXCORE_ERR_INVALID_PARAM;
  root = root.lexically_normal();
  if (!root.has_filename()) root = root.parent_path();
  if (root == root.root_path() || Notebook::IsHeadlessControlPath(root))
    return VXCORE_ERR_INVALID_PARAM;
  const auto clean = CleanFsPath(root);
  auto error = ReserveRoot(clean);
  if (error != VXCORE_OK) return error;
  const auto status = private_io::Status(root);
  if (!status.exists && !create) return VXCORE_ERR_NOT_FOUND;
  if (status.exists && (!status.directory || (create && !private_io::IsEmpty(root))))
    return VXCORE_ERR_ALREADY_EXISTS;
  const auto local = config_manager_->GetLocalDataPath();
  const auto metadata = root / BundledNotebook::kMetadataFolderName;
  NotebookConfig config;
  config.name = name;
  if (!create && bundled) {
    if (!private_io::IsRegularFile(metadata / "config.json")) return VXCORE_ERR_NOT_FOUND;
    BundledNotebook probe(local, clean);
    error = probe.LoadConfig();
    if (error != VXCORE_OK) return error;
    id = probe.GetId();
    if (!SafeOwnerId(id) || probe.GetConfig().name.empty()) return VXCORE_ERR_INVALID_STATE;
    if (private_io::Exists(probe.OfflineChangePath())) return VXCORE_ERR_INVALID_STATE;
    error = probe.CheckOwnerState(true);
    if (error != VXCORE_OK) return error;
    error = probe.ValidateIndex();
    if (error != VXCORE_OK) return error;
  } else {
    if (!bundled && private_io::Exists(metadata)) return VXCORE_ERR_ALREADY_EXISTS;
    id = config.id = GenerateUUID();
  }
  NotebookRecord record;
  record.id = id;
  record.root_folder = clean;
  record.type = type;
  nlohmann::json session;
  error = config_manager_->ReadRegistrationSession(session);
  if (error != VXCORE_OK) return error;
  error = CheckOwnerBinding(record, session, false);
  if (error != VXCORE_OK) return error;

  // Stage the record, runtime map node and event before atomic publication.
  session.at("notebooks").push_back(record.ToJson());
  auto &records = config_manager_->GetSessionConfig().notebooks;
  records.reserve(records.size() + 1);
  const nlohmann::json event{{kJsonKeyNotebookId, id}};
  PendingMetadata pending;
  const auto parent = PathFromUtf8(local) / "notebooks";
  private_io::CreateDirectories(parent);
  error = pending.Claim(parent, id);
  if (error != VXCORE_OK) return error;
  if (create && !status.exists) {
    private_io::CreateDirectories(root.parent_path());
    if (!private_io::MakeDirectory(root)) return VXCORE_ERR_ALREADY_EXISTS;
    created = true;
  }
  decltype(notebooks_) staged;
  auto &book = staged[id];
  if (create && bundled) {
    error = BundledNotebook::Create(local, clean, &config, book);
    created = created || private_io::Exists(metadata);
  } else if (bundled) {
    error = BundledNotebook::Open(local, clean, book, config_manager_->IsHeadless() ? &id : nullptr,
                                  &id);
  } else {
    error = RawNotebook::Create(local, clean, &config, book);
  }
  if (error != VXCORE_OK) return error;
  if (book->GetId() != id) return VXCORE_ERR_INVALID_STATE;
  book->headless_ = config_manager_->IsHeadless();
  book->SetEventManager(event_manager_);
  book->GetFolderManager()->SetEventManager(event_manager_);
  error = config_manager_->SaveRegistrationSession(session);
  if (error != VXCORE_OK) return error;
  pending.owned = false;
  records.push_back(std::move(record));
  notebooks_.merge(staged);
  if (event_manager_) {
    try {
      event_manager_->Emit(events::kNotebookOpened, event);
    } catch (...) {
      VXCORE_LOG_ERROR("Notebook registered; open listener failed");
    }
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::LoadHeadlessNotebooks(const char *const *notebook_ids, size_t count) {
  auto &records = config_manager_->GetSessionConfig().notebooks;
  if (notebook_ids && count == 0) {
    records.clear();
    return VXCORE_OK;
  }
  std::unordered_set<std::string_view> allowed;
  for (size_t i = 0; i < count; ++i) allowed.emplace(notebook_ids[i]);

  // Count both spellings before filtering grants. Only resolve directory
  // boundaries here; never open a notebook, read its config or acquire a
  // reservation on the strength of an alias.
  const auto root_key = [](const fs::path &path) {
    auto key = Notebook::HeadlessPathKey(CleanFsPath(path));
    if (!key.empty() && key.back() == '/') key.pop_back();
    return key;
  };
  std::unordered_map<std::string, size_t> ids;
  std::map<std::string, size_t, std::less<>> roots;
  const auto index_root = [&](NotebookRecord &record) {
    if (record.root_folder.find('\0') != std::string::npos) return false;
    const auto root = PathFromUtf8(record.root_folder);
    if (!root.is_absolute()) return false;
    ++ids[NormalizePathForComparison(record.id)];
    const auto key = root_key(root);
    ++roots[key];
    std::error_code ec;
    const auto physical = fs::canonical(root, ec);
    if (ec) {
      // A missing desktop registration still reserves its name. Distinguish
      // ordinary absence from a dangling link or an unreadable ancestor.
      if (ec != std::errc::no_such_file_or_directory || private_io::Exists(root)) return false;
      record.id.clear();
      return true;
    }
    if (!private_io::IsDirectory(physical)) return false;
    if (physical == root) return true;
    auto boundary = root_key(physical);
    if (boundary != key) {
      ++roots[std::move(boundary)];
      record.id.clear();  // Boundary only, never a new grant to the resolved path.
    }
    return true;
  };
  try {
    for (auto &record : records) {
      if (index_root(record)) continue;
      records.clear();
      return VXCORE_OK;
    }
  } catch (const fs::filesystem_error &) {
    // An unresolved alias could point into any otherwise eligible notebook.
    records.clear();
    return VXCORE_OK;
  }
  const auto excluded = [&](const NotebookRecord &record) {
    if (notebook_ids && !allowed.count(record.id)) {
      if (record.type == NotebookType::Bundled && !record.id.empty())
        excluded_bundle_roots_.push_back(record.root_folder);
      return true;
    }
    if (!IsSingleName(record.id) || record.id == "." || record.id == ".." ||
        record.id.find_first_of(":\0", 0, 2) != std::string::npos ||
        ids.at(NormalizePathForComparison(record.id)) != 1)
      return true;
    try {
      // Reject relative, traversing, aliased and non-directory registrations.
      const auto root = PathFromUtf8(record.root_folder);
      const auto key = root_key(root);
      if (roots.at(key) != 1 || root == root.root_path() || Notebook::IsHeadlessControlPath(root))
        return true;
      if (record.type == NotebookType::Bundled) {
        // Even an ordinary sibling save can update the bundled metadata tree.
        const auto control =
            key + '/' + Notebook::HeadlessPathKey(BundledNotebook::kMetadataFolderName);
        if (roots.count(control)) return true;
        const auto prefix = control + '/';
        const auto it = roots.lower_bound(prefix);
        if (it != roots.end() && it->first.compare(0, prefix.size(), prefix) == 0) return true;
      }
      return !private_io::IsDirectory(root);
    } catch (const fs::filesystem_error &) {
      return true;
    }
  };
  records.erase(std::remove_if(records.begin(), records.end(), excluded), records.end());
  for (const auto &record : records) {
    const auto error = ReserveRoot(record.root_folder);
    if (error != VXCORE_OK) return error;
  }

  const auto local = config_manager_->GetLocalDataPath();
  const auto unavailable = [&](const NotebookRecord &record) {
    std::unique_ptr<Notebook> notebook;
    try {
      const auto error =
          record.type == NotebookType::Raw
              ? RawNotebook::Open(local, record.root_folder, record.id, notebook, true)
              : BundledNotebook::Open(local, record.root_folder, notebook, &record.id);
      if (error != VXCORE_OK) return true;
    } catch (const fs::filesystem_error &) {
      return true;
    }
    // Never inherit the ancestor's grant, even when the child was unavailable
    // or filtered out. Conversely the child's own grant cannot authorize a
    // mutation in an ancestor's (possibly synced or read-only) tree.
    const auto key = root_key(PathFromUtf8(record.root_folder));
    bool nested = false;
    for (auto pos = key.rfind('/'); pos != std::string::npos; pos = key.rfind('/', pos - 1)) {
      if (roots.count(std::string_view(key).substr(0, pos))) {
        nested = true;
        break;
      }
      if (pos == 0) break;
    }
    const auto prefix = key + '/';
    for (auto it = roots.lower_bound(prefix);
         it != roots.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
      notebook->nested_roots_.push_back(it->first.substr(prefix.size()));
    notebook->SetReadOnly(record.read_only || nested);
    notebook->SetTrusted(record.trusted);
    notebooks_.emplace(record.id, std::move(notebook));
    return false;
  };
  records.erase(std::remove_if(records.begin(), records.end(),
                               [&](const NotebookRecord &record) {
                                 if (!unavailable(record)) return false;
                                 if (record.type == NotebookType::Bundled)
                                   unavailable_bundles_.push_back(record);
                                 return true;
                               }),
                records.end());
  return VXCORE_OK;
}

VxCoreError NotebookManager::LoadOpenNotebooks(const char *const *notebook_ids, size_t count) {
  if (config_manager_->IsHeadless()) return LoadHeadlessNotebooks(notebook_ids, count);
  auto &session_config = config_manager_->GetSessionConfig();
  const auto local_data_folder = config_manager_->GetLocalDataPath();
  // Acquire the entire set first. Even opening the first desktop notebook can
  // recover a transaction or migrate a database before another root is busy.
  if (admission_) {
    for (const auto &record : session_config.notebooks) {
      const auto error = ReserveRoot(CleanPath(record.root_folder));
      if (error != VXCORE_OK) return error;
    }
  }

  // Deterministic reconcile/dedupe: build a fresh record list where exactly one
  // record survives per cleaned root, a loadable record always wins over a
  // phantom, and a stale persisted id is healed against the loaded config.json
  // id. Phantoms (failed-to-load, e.g. folder not yet hydrated by OneDrive) are
  // preserved so a notebook is never silently lost.
  std::vector<NotebookRecord> reconciled;
  reconciled.reserve(session_config.notebooks.size());
  std::unordered_map<std::string, size_t> root_index;   // cleaned root -> index in reconciled
  std::unordered_map<std::string, bool> root_loaded;     // cleaned root -> slot is loaded vs phantom
  bool changed = false;

  for (const auto &record : session_config.notebooks) {
    const auto started = std::chrono::steady_clock::now();
    const std::string root_clean = CleanPath(record.root_folder);

    std::unique_ptr<Notebook> notebook;
    switch (record.type) {
      case NotebookType::Bundled: {
        auto error = BundledNotebook::Open(local_data_folder, root_clean, notebook);
        if (error != VXCORE_OK) {
          VXCORE_LOG_ERROR("Failed to load bundled notebook: root_folder=%s, error=%d",
                           record.root_folder.c_str(), error);
        }
        break;
      }
      case NotebookType::Raw: {
        auto error = RawNotebook::Open(local_data_folder, root_clean, record.id, notebook);
        if (error != VXCORE_OK) {
          VXCORE_LOG_ERROR("Failed to load raw notebook: root_folder=%s, error=%d",
                           record.root_folder.c_str(), error);
        }
        break;
      }
      default:
        VXCORE_LOG_ERROR("Skip invalid notebook type: %d", static_cast<int>(record.type));
        break;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    VXCORE_LOG_INFO("[startup] stage=notebook_open id=%s loaded=%d step_ms=%.3f", record.id.c_str(),
                    notebook ? 1 : 0, std::chrono::duration<double, std::milli>(elapsed).count());

    if (notebook) {
      // T15: re-apply the persisted per-device read-only flag before the
      // notebook is published to the manager's map, so a downstream
      // GetNotebook(id)->IsReadOnly() sees the same state the session was
      // shut down in. Missing field is back-compat (defaults to false).
      notebook->SetReadOnly(record.read_only);

      // Reconcile a stale persisted id against the ground-truth id loaded from
      // config.json (the root_folder is the stable identity on this device).
      NotebookRecord kept = record;
      bool trusted = record.trusted && !record.id.empty() && record.id == notebook->GetId();
      kept.trusted = trusted;
      if (kept.trusted != record.trusted) {
        changed = true;
      }
      if (record.id != notebook->GetId()) {
        VXCORE_LOG_WARN("LoadOpenNotebooks: reconciling stale record id %s -> %s for root=%s",
                        record.id.c_str(), notebook->GetId().c_str(), root_clean.c_str());
        kept.id = notebook->GetId();
        changed = true;
      }

      VXCORE_LOG_INFO("Loaded open notebook: id=%s, root_folder=%s, read_only=%d",
                      notebook->GetId().c_str(), notebook->GetRootFolder().c_str(),
                      record.read_only ? 1 : 0);

      if (root_clean.empty()) {
        // Malformed empty root: always keep, never dedupe/overwrite.
        reconciled.push_back(std::move(kept));
      } else {
        auto found = root_index.find(root_clean);
        if (found == root_index.end()) {
          // Root unseen: append and remember its slot as loaded.
          root_index[root_clean] = reconciled.size();
          root_loaded[root_clean] = true;
          reconciled.push_back(std::move(kept));
        } else if (!root_loaded[root_clean]) {
          // Existing slot is a phantom: a loadable record replaces it.
          reconciled[found->second] = std::move(kept);
          root_loaded[root_clean] = true;
          changed = true;
        } else {
          // Keep the first record, but no duplicate may grant trust on its own.
          auto &retained = reconciled[found->second];
          trusted = trusted && retained.trusted;
          retained.trusted = trusted;
          changed = true;
        }
      }

      // The incoming object wins the runtime map even when its record was
      // deduplicated, so publish the aggregate rather than its individual flag.
      notebook->SetTrusted(trusted);
      notebooks_[notebook->GetId()] = std::move(notebook);
    } else {
      // Phantom: KEEP the record (a load failure is often transient) but dedupe
      // duplicate phantoms / phantoms shadowed by a same-root loaded record.
      if (root_clean.empty()) {
        // Malformed empty root: always keep, never dedupe.
        VXCORE_LOG_WARN("LoadOpenNotebooks: keeping unloaded (phantom) record id=%s root=%s",
                        record.id.c_str(), root_clean.c_str());
        reconciled.push_back(record);
      } else if (root_index.find(root_clean) == root_index.end()) {
        // Root unseen: keep the phantom and remember its slot.
        VXCORE_LOG_WARN("LoadOpenNotebooks: keeping unloaded (phantom) record id=%s root=%s",
                        record.id.c_str(), root_clean.c_str());
        root_index[root_clean] = reconciled.size();
        root_loaded[root_clean] = false;
        reconciled.push_back(record);
      } else {
        // A loaded or earlier phantom for the same root already represents it.
        changed = true;
      }
    }
  }

  if (changed) {
    session_config.notebooks = std::move(reconciled);
    config_manager_->SaveSessionConfig();
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::CreateNotebook(const std::string &root_folder, NotebookType type,
                                            const std::string &config_json,
                                            std::string &out_notebook_id) {
  VXCORE_LOG_INFO("Creating notebook: root_folder=%s, type=%d", root_folder.c_str(),
                  static_cast<int>(type));

  const auto root_folder_clean = CleanPath(root_folder);
  const auto admission = AdmitNotebook(root_folder_clean);
  if (admission != VXCORE_OK) return admission;

  try {
    auto rootPath = PathFromUtf8(root_folder_clean);
    if (!std::filesystem::exists(rootPath)) {
      std::filesystem::create_directories(rootPath);
      VXCORE_LOG_DEBUG("Created root directory: %s", root_folder_clean.c_str());
    } else if (type == NotebookType::Bundled &&
               // Notebook::kConfigFileName is protected/unreachable here; use the
               // literal "config.json" (its value, defined in notebook.cpp).
               IsRegularFile(ConcatenatePaths(
                   ConcatenatePaths(root_folder_clean, BundledNotebook::kMetadataFolderName),
                   "config.json"))) {
      VXCORE_LOG_WARN(
          "CreateNotebook: '%s' already holds a bundled notebook; treating as re-add, "
          "preserving existing id",
          root_folder_clean.c_str());
      return OpenNotebook(root_folder, out_notebook_id);
    }

    const auto local_data_folder = config_manager_->GetLocalDataPath();

    // At least there should be name.
    assert(!config_json.empty());
    nlohmann::json json = nlohmann::json::parse(config_json);
    auto config = NotebookConfig::FromJson(json);
    config.id.clear();

    std::unique_ptr<Notebook> notebook;
    switch (type) {
      case NotebookType::Bundled: {
        auto err = BundledNotebook::Create(local_data_folder, root_folder_clean, &config, notebook);
        if (err != VXCORE_OK) {
          VXCORE_LOG_ERROR("Failed to create bundled notebook: root_folder=%s, error=%d",
                           root_folder_clean.c_str(), err);
          return err;
        }
        break;
      }
      case NotebookType::Raw: {
        auto err = RawNotebook::Create(local_data_folder, root_folder_clean, &config, notebook);
        if (err != VXCORE_OK) {
          VXCORE_LOG_ERROR("Failed to create raw notebook: root_folder=%s, error=%d",
                           root_folder_clean.c_str(), err);
          return err;
        }
        break;
      }
      default:
        VXCORE_LOG_ERROR("Invalid notebook type: %d", static_cast<int>(type));
        return VXCORE_ERR_INVALID_PARAM;
    }

    auto err = UpdateNotebookRecord(*notebook);
    if (err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to save notebook record after creation: id=%s, error=%d",
                       notebook->GetId().c_str(), err);
      return err;
    }

    out_notebook_id = notebook->GetId();
    if (event_manager_ && notebook->GetFolderManager()) {
      notebook->GetFolderManager()->SetEventManager(event_manager_);
      notebook->SetEventManager(event_manager_);
    }
    notebooks_[out_notebook_id] = std::move(notebook);

    VXCORE_LOG_INFO("Notebook created successfully: id=%s", out_notebook_id.c_str());
    if (event_manager_) {
      event_manager_->Emit(events::kNotebookOpened, {{kJsonKeyNotebookId, out_notebook_id}});
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    VXCORE_LOG_ERROR("JSON parse error while creating notebook: %s", e.what());
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::filesystem::filesystem_error &e) {
    VXCORE_LOG_ERROR("Filesystem error while creating notebook: %s", e.what());
    return VXCORE_ERR_IO;
  } catch (...) {
    VXCORE_LOG_ERROR("Unknown error while creating notebook");
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError NotebookManager::OpenNotebook(const std::string &root_folder,
                                          std::string &out_notebook_id,
                                          const std::string *downloaded_id) {
  VXCORE_LOG_INFO("Opening notebook: root_folder=%s", root_folder.c_str());
  const auto root_folder_clean = CleanPath(root_folder);
  const auto admission = AdmitNotebook(root_folder_clean);
  if (admission != VXCORE_OK) return admission;
  if (downloaded_id) {
    // The ID also names the local metadata directory. Reject aliases and
    // collisions before constructing a notebook or opening its database.
    const auto &id = *downloaded_id;
    if (!IsSingleName(id) || id == "." || id == ".." ||
        id.find_first_of(":\0", 0, 2) != std::string::npos)
      return VXCORE_ERR_INVALID_STATE;
#ifdef _WIN32
    if (id.back() == '.' || id.back() == ' ') return VXCORE_ERR_INVALID_STATE;
#endif
    const auto id_key = NormalizePathForComparison(id);
    const auto root_key = NormalizePathForComparison(root_folder_clean);
    const auto conflicts = [&](const std::string &registered_id, const std::string &root) {
      return NormalizePathForComparison(registered_id) == id_key ||
             NormalizePathForComparison(CleanPath(root)) == root_key;
    };
    for (const auto &entry : notebooks_) {
      if (conflicts(entry.first, entry.second->GetRootFolder())) return VXCORE_ERR_ALREADY_EXISTS;
    }
    // Unavailable session records still own their metadata and credentials.
    for (const auto &record : config_manager_->GetSessionConfig().notebooks) {
      if (conflicts(record.id, record.root_folder)) return VXCORE_ERR_ALREADY_EXISTS;
    }
  } else if (auto *notebook = FindNotebookByRootFolder(root_folder_clean)) {
    out_notebook_id = notebook->GetId();
    VXCORE_LOG_DEBUG("Notebook already open: id=%s", out_notebook_id.c_str());
    return VXCORE_OK;
  }

  auto rootPath = PathFromUtf8(root_folder_clean);
  if (!std::filesystem::exists(rootPath)) {
    VXCORE_LOG_WARN("Notebook root folder not found: %s", root_folder_clean.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  // The notebook and its SQLite handles must close before rollback.
  PendingMetadata pending;
  if (downloaded_id) {
    const auto parent = PathFromUtf8(config_manager_->GetLocalDataPath()) / "notebooks";
    const auto error = pending.Claim(parent, *downloaded_id);
    if (error != VXCORE_OK) return error;
  }

  std::unique_ptr<Notebook> notebook;
  auto err = BundledNotebook::Open(config_manager_->GetLocalDataPath(), root_folder_clean, notebook,
                                   nullptr, downloaded_id);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to load bundled notebook: root_folder=%s, error=%d",
                     root_folder_clean.c_str(), err);
    return err;
  }

  // A registered phantom may have become available again. Restore approval
  // only when every same-root record still identifies this exact notebook.
  bool found_record = false;
  bool trusted = true;
  for (const auto &record : config_manager_->GetSessionConfig().notebooks) {
    if (CleanPath(record.root_folder) != root_folder_clean) {
      continue;
    }
    found_record = true;
    trusted = trusted && record.trusted && !record.id.empty() && record.id == notebook->GetId() &&
              record.type == notebook->GetType();
  }
  notebook->SetTrusted(found_record && trusted);

  err = UpdateNotebookRecord(*notebook);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to save notebook record after open: id=%s, error=%d",
                     notebook->GetId().c_str(), err);
    return err;
  }

  out_notebook_id = notebook->GetId();
  if (event_manager_ && notebook->GetFolderManager()) {
    notebook->GetFolderManager()->SetEventManager(event_manager_);
    notebook->SetEventManager(event_manager_);
  }
  notebooks_[out_notebook_id] = std::move(notebook);
  pending.owned = false;

  VXCORE_LOG_INFO("Notebook open successfully: id=%s", out_notebook_id.c_str());
  if (event_manager_) {
    event_manager_->Emit(events::kNotebookOpened, {{kJsonKeyNotebookId, out_notebook_id}});
  }
  return VXCORE_OK;
}

VxCoreError NotebookManager::CloseNotebook(const std::string &notebook_id) {
  if (!config_manager_->CanRegister()) return VXCORE_ERR_READ_ONLY;
  VXCORE_LOG_INFO("Closing notebook: id=%s", notebook_id.c_str());

  auto it = notebooks_.find(notebook_id);
  if (it == notebooks_.end()) {
    VXCORE_LOG_WARN("Notebook not found for closing: id=%s", notebook_id.c_str());
    return VXCORE_ERR_NOT_FOUND;
  }
  if (it->second->IsSyncApplyInProgress()) return VXCORE_ERR_SYNC_IN_PROGRESS;

  // Match by id OR cleaned root so stale records are removed as well. Collect
  // indexes before moving anything: allocation/path failures leave state intact.
  const std::string root_clean = CleanPath(it->second->GetRootFolder());
  auto &records = config_manager_->GetSessionConfig().notebooks;
  std::vector<std::pair<size_t, NotebookRecord>> removed_records;
  for (size_t index = 0; index < records.size(); ++index) {
    if (records[index].id == notebook_id || CleanPath(records[index].root_folder) == root_clean) {
      removed_records.emplace_back(index, NotebookRecord{});
    }
  }
  nlohmann::json session;
  // Profile-owned desktop registrations also retain fields outside the core
  // session schema. Legacy unowned contexts and duplicate reconciliation keep
  // their existing snapshot policy.
  const bool patch_registration =
      config_manager_->IsHeadless() || (admission_ && removed_records.size() == 1);
  if (patch_registration) {
    if (removed_records.size() != 1) return VXCORE_ERR_INVALID_STATE;
    const auto error = config_manager_->ReadRegistrationSession(session);
    if (error != VXCORE_OK) return error;
    auto &entries = session.at("notebooks");
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto &entry) {
      return entry.contains(kJsonKeyId) && entry.at(kJsonKeyId) == notebook_id;
    });
    if (found == entries.end()) return VXCORE_ERR_INVALID_STATE;
    entries.erase(found);
  }

  size_t kept_count = 0;
  size_t removed_index = 0;
  for (size_t index = 0; index < records.size(); ++index) {
    if (removed_index < removed_records.size() && removed_records[removed_index].first == index) {
      removed_records[removed_index++].second = std::move(records[index]);
    } else {
      if (kept_count != index) {
        records[kept_count] = std::move(records[index]);
      }
      ++kept_count;
    }
  }
  records.erase(records.begin() + kept_count, records.end());

  auto error = patch_registration ? config_manager_->SaveRegistrationSession(session)
                                  : config_manager_->SaveSessionConfig();
  if (error != VXCORE_OK) {
    // Erase retained the original capacity; restoring in index order neither
    // allocates nor changes the relative order of any notebook records.
    for (auto &removed : removed_records) {
      records.insert(records.begin() + removed.first, std::move(removed.second));
    }
    return error;
  }

  // Forget trust durably before runtime teardown or deleting local data.
  it->second->Close();
  DeleteNotebookLocalData(*it->second);
  notebooks_.erase(it);

  VXCORE_LOG_INFO("Notebook closed successfully: id=%s", notebook_id.c_str());
  if (event_manager_) {
    event_manager_->Emit(events::kNotebookClosed, {{kJsonKeyNotebookId, notebook_id}});
  }
  return VXCORE_OK;
}

void NotebookManager::DeleteNotebookLocalData(const Notebook &notebook) {
  const auto local_data_folder = notebook.GetLocalDataFolder();

  if (std::filesystem::exists(PathFromUtf8(local_data_folder))) {
    VXCORE_LOG_INFO("Deleting notebook local data: id=%s, path=%s", notebook.GetId().c_str(),
                    local_data_folder.c_str());
    std::error_code ec;
    std::filesystem::remove_all(PathFromUtf8(local_data_folder), ec);
    if (ec) {
      VXCORE_LOG_ERROR("Failed to delete notebook local data: id=%s, path=%s, error=%s",
                       notebook.GetId().c_str(), local_data_folder.c_str(), ec.message().c_str());
    } else {
      VXCORE_LOG_DEBUG("Notebook local data deleted: id=%s, path=%s", notebook.GetId().c_str(),
                       local_data_folder.c_str());
    }
  }
}

VxCoreError NotebookManager::GetNotebookConfig(const std::string &notebook_id,
                                               std::string &out_config_json) {
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    nlohmann::json json = ToNotebookConfig(*notebook);
    out_config_json = json.dump();
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

nlohmann::json NotebookManager::ToNotebookConfig(const Notebook &notebook) const {
  nlohmann::json json = notebook.GetConfig().ToJson();
  json[kJsonKeyRootFolder] = notebook.GetRootFolder();
  json[kJsonKeyType] = notebook.GetTypeStr();
  return json;
}

VxCoreError NotebookManager::UpdateNotebookConfig(const std::string &notebook_id,
                                                  const std::string &config_json) {
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) {
    return VXCORE_ERR_NOT_FOUND;
  }

  try {
    nlohmann::json json = nlohmann::json::parse(config_json);
    NotebookConfig config = NotebookConfig::FromJson(json);
    config.id = notebook_id;

    VxCoreError err = notebook->UpdateConfig(config);
    if (err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to update notebook config: id=%s, error=%d", notebook_id.c_str(),
                       err);
      return err;
    }

    err = UpdateNotebookRecord(*notebook);
    if (err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to update notebook record after config update: id=%s, error=%d",
                       notebook_id.c_str(), err);
      return err;
    }

    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError NotebookManager::ListNotebooks(std::string &out_notebooks_json) {
  try {
    nlohmann::json jsonArray = nlohmann::json::array();

    for (const auto &pair : notebooks_) {
      nlohmann::json item = ToNotebookConfig(*pair.second);
      jsonArray.push_back(item);
    }

    out_notebooks_json = jsonArray.dump();
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

Notebook *NotebookManager::GetNotebook(const std::string &notebook_id) {
  auto it = notebooks_.find(notebook_id);
  if (it == notebooks_.end()) {
    return nullptr;
  }
  return it->second.get();
}

VxCoreError NotebookManager::UpdateNotebookRecord(const Notebook &notebook) {
  auto &records = config_manager_->GetSessionConfig().notebooks;
  const auto root = CleanPath(notebook.GetRootFolder());
  // Stage the canonical upsert separately. Neither a serialization failure nor
  // a failed atomic replacement may change the live registration set.
  std::vector<NotebookRecord> next;
  next.reserve(records.size() + 1);
  for (const auto &record : records) {
    if (record.id != notebook.GetId() && CleanPath(record.root_folder) != root)
      next.push_back(record);
  }
  auto &record = next.emplace_back();
  record.id = notebook.GetId();
  record.root_folder = notebook.GetRootFolder();
  record.type = notebook.GetType();
  record.read_only = notebook.ReadOnlyFlag();
  record.trusted = notebook.IsTrusted();
  records.swap(next);
  const auto error = config_manager_->SaveSessionConfig();
  if (error != VXCORE_OK) records.swap(next);
  return error;
}

void NotebookManager::RecordNotebookReadOnly(const std::string &notebook_id, bool read_only) {
  // T14: best-effort persistence of the per-device RO flag. The runtime
  // flag has already been mutated on the Notebook by the caller via
  // SetReadOnly; this method just mirrors it into the persisted
  // NotebookRecord so the next session restore picks it up.
  auto *notebook = GetNotebook(notebook_id);
  if (!notebook) {
    VXCORE_LOG_WARN("RecordNotebookReadOnly: notebook not found id=%s", notebook_id.c_str());
    return;
  }
  // Defensive: callers should have already called SetReadOnly, but to make
  // this method usable from any path (T14 calls it after SetReadOnly; future
  // callers might pass through) we honor the explicit flag rather than
  // re-reading notebook->IsReadOnly().
  notebook->SetReadOnly(read_only);
  // UpdateNotebookRecord reads notebook->IsReadOnly() into record->read_only
  // and rewrites session.json. Failure (e.g. disk full) logs through the
  // SaveSessionConfig path -- we don't propagate because the runtime flag
  // is already correct and the caller (vxcore_notebook_open_ex) has already
  // succeeded; failing here would orphan the registered notebook.
  VxCoreError err = UpdateNotebookRecord(*notebook);
  if (err != VXCORE_OK) {
    VXCORE_LOG_WARN("RecordNotebookReadOnly: UpdateNotebookRecord failed for id=%s, err=%d",
                    notebook_id.c_str(), err);
  }
}

VxCoreError NotebookManager::SetNotebookTrusted(const std::string &notebook_id, bool trusted) {
  auto *notebook = GetNotebook(notebook_id);
  auto *record = FindNotebookRecord(notebook_id);
  if (!notebook || !record || record->id != notebook->GetId() ||
      record->type != notebook->GetType() ||
      CleanPath(record->root_folder) != CleanPath(notebook->GetRootFolder())) {
    return VXCORE_ERR_NOT_FOUND;
  }
  if (notebook->IsTrusted() == trusted && record->trusted == trusted) {
    return VXCORE_OK;
  }

  const bool previous_trust = record->trusted;
  record->trusted = trusted;
  auto error = config_manager_->SaveSessionConfig();
  if (error != VXCORE_OK) {
    record->trusted = previous_trust;
    return error;
  }
  notebook->SetTrusted(trusted);
  return VXCORE_OK;
}

NotebookRecord *NotebookManager::FindNotebookRecord(const std::string &id) {
  auto &session_config = config_manager_->GetSessionConfig();
  auto it = std::find_if(session_config.notebooks.begin(), session_config.notebooks.end(),
                         [&id](const NotebookRecord &r) { return r.id == id; });

  if (it != session_config.notebooks.end()) {
    return &(*it);
  }

  return nullptr;
}

Notebook *NotebookManager::FindNotebookByRootFolder(const std::string &root_folder) {
  for (const auto &pair : notebooks_) {
    if (pair.second->GetRootFolder() == root_folder) {
      return pair.second.get();
    }
  }
  return nullptr;
}

VxCoreError NotebookManager::ResolvePathToNotebook(const std::string &absolute_path,
                                                   std::string &out_notebook_id,
                                                   std::string &out_relative_path) {
  const std::string clean_path = CleanPath(absolute_path);
  auto abs_path = PathFromUtf8(clean_path);

  // Iterate through all open notebooks and find which one contains this path.
  for (const auto &pair : notebooks_) {
    const std::string &root_folder = pair.second->GetRootFolder();
    auto root_path = PathFromUtf8(root_folder);

    // Check if absolute_path starts with root_folder.
    auto [root_end, path_pos] =
        std::mismatch(root_path.begin(), root_path.end(), abs_path.begin(), abs_path.end());

    if (root_end == root_path.end()) {
      // Compute relative path.
      std::filesystem::path relative;
      for (; path_pos != abs_path.end(); ++path_pos) {
        relative /= *path_pos;
      }
      auto candidate = CleanFsPath(relative);
      if (!pair.second->IsHeadlessPathVisible(candidate)) continue;
      out_notebook_id = pair.first;
      out_relative_path = std::move(candidate);

      VXCORE_LOG_DEBUG("Resolved path %s to notebook %s, relative path %s", clean_path.c_str(),
                       out_notebook_id.c_str(), out_relative_path.c_str());
      return VXCORE_OK;
    }
  }

  VXCORE_LOG_DEBUG("Path %s not found in any open notebook", clean_path.c_str());
  return VXCORE_ERR_NOT_FOUND;
}

namespace {
bool NoteLinkNodeExists(const Notebook &notebook, const NoteLinkNode &node) {
  if (notebook.IsHeadless()) {
    bool folder = false;
    return notebook.IsHeadlessPathVisible(node.path, &folder) && folder == node.is_folder;
  }
  auto path = PathFromUtf8(notebook.GetRootFolder());
  FileIdentity identity;
  if (GetFileIdentity(path, identity) != VXCORE_OK || !identity.directory) return false;
  for (const auto &part : PathFromUtf8(node.path)) {
    if (part == ".") continue;
    if (part == "..") return false;
    path /= part;
    if (GetFileIdentity(path, identity) != VXCORE_OK) return false;
  }
  return identity.directory == node.is_folder;
}

std::unordered_set<std::string> PendingMoveConflicts(const nlohmann::json &token,
                                                     const std::vector<NoteLinkNode> &inventory) {
  struct Paths {
    std::string source, destination;
    bool folder;
  };
  std::unordered_map<std::string, Paths> expected;
  const auto source_notebook = token.at("sourceNotebookId").get<std::string>();
  const auto destination_notebook = token.at("destinationNotebookId").get<std::string>();
  const auto source = token.at("sourceRelativePath").get<std::string>();
  const auto destination = token.at("destinationRelativePath").get<std::string>();
  const bool folder = token.at("isFolder").get<bool>();
  for (const auto *kind : {"files", "folders"}) {
    for (const auto &entry : token.at(kind)) {
      const auto relative = entry.at("relativePath").get<std::string>();
      const auto id = entry.at("source").at(kJsonKeyId).get<std::string>();
      const bool descendant = folder && relative != ".";
      expected.emplace(
          id, Paths{descendant ? CleanPath(ConcatenatePaths(source, relative)) : source,
                    descendant ? CleanPath(ConcatenatePaths(destination, relative)) : destination,
                    std::string(kind) == "folders"});
    }
  }
  std::unordered_set<std::string> conflicts;
  for (const auto &node : inventory) {
    const auto paths = expected.find(node.id);
    if (paths == expected.end()) continue;
    if (node.is_folder != paths->second.folder ||
        !((node.notebook_id == source_notebook && node.path == paths->second.source) ||
          (node.notebook_id == destination_notebook && node.path == paths->second.destination)))
      conflicts.insert(node.id);
  }
  return conflicts;
}
}  // namespace

VxCoreError NotebookManager::ResolveNoteLinks(const std::vector<NoteLinkNode> &inventory,
                                              std::map<std::string, NoteLinkLocation> &out) {
  out.clear();
  for (const auto &node : inventory) {
    const auto inserted = out.emplace(node.id, NoteLinkLocation{});
    auto &location = inserted.first->second;
    if (!inserted.second) {
      location = NoteLinkLocation{};
      location.target_id = node.id;
      location.status = NoteLinkStatus::Ambiguous;
      continue;
    }
    location.target_id = node.id;
    auto *notebook = GetNotebook(node.notebook_id);
    if (!notebook || !NoteLinkNodeExists(*notebook, node)) continue;
    location.status = NoteLinkStatus::Unique;
    location.notebook_id = node.notebook_id;
    location.path = node.path;
    location.is_folder = node.is_folder;
  }
  for (auto *notebook : GetOpenBundledNotebooks()) {
    NodeTransferPendingMoves pending;
    const auto error = NodeTransfer::CollectPendingMoves(notebook, pending, this);
    if (error != VXCORE_OK) {
      out.clear();
      return error;
    }
    std::vector<std::unordered_set<std::string>> conflicts;
    conflicts.reserve(pending.resume_tokens.size());
    for (const auto &token : pending.resume_tokens)
      conflicts.push_back(PendingMoveConflicts(token, inventory));
    for (const auto &entry : pending.node_token_indices) {
      const auto &token = pending.resume_tokens.at(entry.second);
      auto &location = out[entry.first];
      location = NoteLinkLocation{};
      location.target_id = entry.first;
      location.status = conflicts.at(entry.second).count(entry.first) ? NoteLinkStatus::Ambiguous
                                                                      : NoteLinkStatus::PendingMove;
      location.notebook_id = token.value("destinationNotebookId", notebook->GetId());
      location.pending_transfer_id = token.value("destinationTransferId", std::string());
    }
  }
  return VXCORE_OK;
}

const std::vector<std::string> &NotebookManager::GetTextEncodings() const {
  return config_manager_->GetConfig().search.encodings;
}

std::string NotebookManager::GetFileTypeName(const std::string &path) const {
  const auto name = PathFilename(path);
  const auto dot = name.find_last_of('.');
  const auto *type = config_manager_->GetConfig().file_types.GetBySuffix(
      dot == std::string::npos ? name : name.substr(dot + 1));
  return type ? ToLowerString(type->name) : std::string();
}

bool NotebookManager::IsMarkdownPath(const std::string &path) const {
  return GetFileTypeName(path) == "markdown";
}

VxCoreError NotebookManager::RegisterNoteLinkExtractor(const std::string &file_type_name,
                                                       VxCoreNoteLinkExtractorFn extractor,
                                                       void *user_data) {
  const auto lower = ToLowerString(file_type_name);
  if (lower.empty() || lower == "markdown") {
    return VXCORE_ERR_INVALID_PARAM;
  }
  std::lock_guard<std::mutex> lock(note_link_extractors_mutex_);
  if (!extractor) {
    note_link_extractors_.erase(lower);
  } else {
    note_link_extractors_[lower] = NoteLinkExtractor{extractor, user_data};
  }
  return VXCORE_OK;
}

bool NotebookManager::IsLinkTrackableType(const std::string &lower_file_type_name) const {
  if (lower_file_type_name == "markdown") return true;
  std::lock_guard<std::mutex> lock(note_link_extractors_mutex_);
  return note_link_extractors_.find(lower_file_type_name) != note_link_extractors_.end();
}

bool NotebookManager::IsLinkTrackablePath(const std::string &path) const {
  return IsLinkTrackableType(GetFileTypeName(path));
}

NoteLinkExtractorMap NotebookManager::SnapshotNoteLinkExtractors() const {
  std::lock_guard<std::mutex> lock(note_link_extractors_mutex_);
  return note_link_extractors_;
}

VxCoreError NotebookManager::ExtractNoteLinks(const std::string &file_type_name,
                                              const std::string &utf8,
                                              std::vector<NoteLinkSpan> &out) const {
  const auto extractors = SnapshotNoteLinkExtractors();
  return NoteLinks::ExtractSpans(extractors, ToLowerString(file_type_name), utf8, out);
}

NoteLinkLocation NotebookManager::ResolveNoteLinkFast(const std::string &node_id) {
  NoteLinkLocation result;
  result.target_id = node_id;
  if (node_id.empty()) return result;
  for (auto *notebook : GetOpenBundledNotebooks()) {
    nlohmann::json pending;
    if (NodeTransfer::FindPendingMove(notebook, node_id, pending, this) != VXCORE_OK) {
      result.status = NoteLinkStatus::RecoveryError;
      return result;
    }
    if (pending.is_object() && !pending.empty()) {
      // Only the recorded source and destination may share a pending identity. A third
      // notebook can contain an uncached clone, so SQLite alone cannot rule it out.
      std::vector<NoteLinkNode> inventory;
      if (CollectNodeInventory(inventory) != VXCORE_OK) {
        result.status = NoteLinkStatus::RecoveryError;
        return result;
      }
      if (PendingMoveConflicts(pending, inventory).count(node_id)) {
        result.status = NoteLinkStatus::Ambiguous;
        return result;
      }
      result.status = NoteLinkStatus::PendingMove;
      result.notebook_id = pending.value("destinationNotebookId", notebook->GetId());
      result.pending_transfer_id = pending.value("destinationTransferId", std::string());
      return result;
    }
  }
  for (auto *notebook : GetOpenBundledNotebooks()) {
    auto *store = notebook->GetMetadataStore();
    if (!store || !store->IsOpen()) {
      result.status = NoteLinkStatus::RecoveryError;
      return result;
    }
    const auto file = store->GetFile(node_id);
    const auto folder = store->GetFolder(node_id);
    if (file.has_value() && folder.has_value()) {
      result.status = NoteLinkStatus::Ambiguous;
      result.notebook_id.clear();
      result.path.clear();
      return result;
    }
    if (file.has_value() || folder.has_value()) {
      if (result.status == NoteLinkStatus::Unique) {
        result.status = NoteLinkStatus::Ambiguous;
        result.notebook_id.clear();
        result.path.clear();
        return result;
      }
      const bool is_folder = folder.has_value();
      std::string rel_path = store->GetNodePathById(node_id);
      if (is_folder && rel_path.empty()) rel_path = ".";
      NoteLinkNode node;
      node.notebook_id = notebook->GetId();
      node.id = node_id;
      node.path = rel_path;
      node.is_folder = is_folder;
      if (NoteLinkNodeExists(*notebook, node)) {
        result.status = NoteLinkStatus::Unique;
        result.notebook_id = notebook->GetId();
        result.path = std::move(rel_path);
        result.is_folder = is_folder;
      }
    }
  }
  return result;
}

std::vector<Notebook *> NotebookManager::GetOpenBundledNotebooks() {
  std::vector<Notebook *> result;
  for (const auto &entry : notebooks_) {
    if (entry.second->GetType() == NotebookType::Bundled) result.push_back(entry.second.get());
  }
  return result;
}
VxCoreError NotebookManager::CollectNodeInventory(std::vector<NoteLinkNode> &out_nodes) {
  out_nodes.clear();
  // Read fresh authoritative metadata on every operation. No lazy-cache watermark
  // can certify an uncached identity or an externally replaced vx.json.
  for (auto *notebook : GetOpenBundledNotebooks()) {
    std::vector<NoteLinkNode> nodes;
    auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager());
    if (!folders) return VXCORE_ERR_INVALID_STATE;
    const auto error = folders->CollectNodeInventory(nodes);
    if (error != VXCORE_OK) {
      out_nodes.clear();
      return error;
    }
    if (notebook->IsHeadless()) {
      nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                                 [&](const NoteLinkNode &node) {
                                   return !NoteLinkNodeExists(*notebook, node);
                                 }),
                  nodes.end());
    }
    for (auto &node : nodes) {
      if (node.is_folder) continue;
      node.file_type_name = GetFileTypeName(node.path);
    }
    out_nodes.insert(out_nodes.end(), std::make_move_iterator(nodes.begin()),
                     std::make_move_iterator(nodes.end()));
  }
  return VXCORE_OK;
}

NoteLinkLocation NotebookManager::ResolveNoteLink(const std::string &node_id) {
  std::vector<NoteLinkNode> nodes;
  if (CollectNodeInventory(nodes) != VXCORE_OK) {
    NoteLinkLocation result;
    result.target_id = node_id;
    result.status = NoteLinkStatus::RecoveryError;
    return result;
  }
  return ResolveNoteLink(node_id, nodes);
}

NoteLinkLocation NotebookManager::ResolveNoteLink(const std::string &node_id,
                                                  const std::vector<NoteLinkNode> &inventory) {
  NoteLinkLocation result;
  result.target_id = node_id;
  if (node_id.empty()) return result;
  for (auto *notebook : GetOpenBundledNotebooks()) {
    nlohmann::json pending;
    if (NodeTransfer::FindPendingMove(notebook, node_id, pending, this) != VXCORE_OK) {
      result.status = NoteLinkStatus::RecoveryError;
      return result;
    }
    if (pending.is_object() && !pending.empty()) {
      if (PendingMoveConflicts(pending, inventory).count(node_id)) {
        result.status = NoteLinkStatus::Ambiguous;
        return result;
      }
      result.status = NoteLinkStatus::PendingMove;
      result.notebook_id = pending.value("destinationNotebookId", notebook->GetId());
      result.pending_transfer_id = pending.value("destinationTransferId", std::string());
      return result;
    }
  }
  const NoteLinkNode *candidate = nullptr;
  for (const auto &node : inventory) {
    if (node.id != node_id) continue;
    if (candidate) {
      result.status = NoteLinkStatus::Ambiguous;
      return result;
    }
    candidate = &node;
  }
  if (!candidate) return result;
  auto *notebook = GetNotebook(candidate->notebook_id);
  if (!notebook || !NoteLinkNodeExists(*notebook, *candidate)) return result;
  result.status = NoteLinkStatus::Unique;
  result.notebook_id = candidate->notebook_id;
  result.path = candidate->path;
  result.is_folder = candidate->is_folder;
  return result;
}

VxCoreError NotebookManager::ResolveNodeById(const std::string &node_id,
                                             std::string &out_notebook_id,
                                             std::string &out_relative_path) {
  out_notebook_id.clear();
  out_relative_path.clear();
  auto location = ResolveNoteLink(node_id);
  if (location.status != NoteLinkStatus::Unique && location.status != NoteLinkStatus::Unavailable)
    return VXCORE_ERR_INVALID_STATE;

  // Raw notebooks own their UUIDs in the local store, not the bundled link inventory.
  // Count only physically present raw records; stale rows must not veto a live match.
  const auto accept = [&location](const Notebook &notebook, std::string path, bool folder) {
    if (PathFromUtf8(path).has_root_path()) return true;
    NoteLinkNode node;
    node.path = std::move(path);
    node.is_folder = folder;
    if (!NoteLinkNodeExists(notebook, node)) return true;
    if (location.status == NoteLinkStatus::Unique) return false;
    location.status = NoteLinkStatus::Unique;
    location.notebook_id = notebook.GetId();
    location.path = std::move(node.path);
    location.is_folder = folder;
    return true;
  };
  for (const auto &entry : notebooks_) {
    auto &notebook = *entry.second;
    if (notebook.GetType() != NotebookType::Raw) continue;
    auto *store = notebook.GetMetadataStore();
    if (!store || !store->IsOpen()) return VXCORE_ERR_INVALID_STATE;

    // Query both tables: GetNodePathById alone gives folders precedence and can hide
    // a file/folder UUID collision. An empty path is valid only for the raw root.
    if (const auto folder = store->GetFolder(node_id)) {
      auto path = store->GetNodePathById(node_id);
      if (path.empty() && (!folder->parent_id.empty() || folder->name != "."))
        return VXCORE_ERR_INVALID_STATE;
      if (!accept(notebook, std::move(path), true)) return VXCORE_ERR_INVALID_STATE;
    }
    if (const auto file = store->GetFile(node_id)) {
      const auto parent = store->GetFolder(file->folder_id);
      if (!parent) return VXCORE_ERR_INVALID_STATE;
      auto path = store->GetNodePathById(file->folder_id);
      if (path.empty() && (!parent->parent_id.empty() || parent->name != "."))
        return VXCORE_ERR_INVALID_STATE;
      if (!path.empty()) path += '/';
      path += file->name;
      if (!accept(notebook, std::move(path), false)) return VXCORE_ERR_INVALID_STATE;
    }
  }
  if (location.status != NoteLinkStatus::Unique) return VXCORE_ERR_NOT_FOUND;
  out_notebook_id = std::move(location.notebook_id);
  out_relative_path = std::move(location.path);
  return VXCORE_OK;
}

void NotebookManager::SetEventManager(EventManager *event_manager) {
  event_manager_ = event_manager;
  // Propagate to existing notebooks and their folder managers
  for (auto &pair : notebooks_) {
    if (!pair.second) {
      continue;
    }
    pair.second->SetEventManager(event_manager_);
    if (auto *fm = pair.second->GetFolderManager()) {
      fm->SetEventManager(event_manager_);
    }
  }
}

}  // namespace vxcore
