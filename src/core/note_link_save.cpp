#include "note_link_save.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <set>
#include <string_view>

#include "bundled_folder_manager.h"
#include "config_manager.h"
#include "folder.h"
#include "note_links.h"
#include "notebook.h"
#include "notebook_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"
#include "vxcore/notebook_json_keys.h"

namespace vxcore {
namespace {
namespace fs = std::filesystem;

std::string Hash(const void *bytes, size_t size) {
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256(digest.data(), static_cast<const unsigned char *>(bytes), size);
  std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex{};
  sodium_bin2hex(hex.data(), hex.size(), digest.data(), digest.size());
  return hex.data();
}

VxCoreError ReadBytes(const fs::path &path, std::string &out) {
  private_io::Validate(path);
  FileIdentity identity;
  auto error = GetFileIdentity(path, identity);
  if (error != VXCORE_OK) return error;
  if (identity.directory || identity.links != 1) {
    VXCORE_LOG_WARN("NoteLinkSave::ReadBytes: invalid file identity path=%s dir=%d links=%llu",
                    PathToUtf8(path).c_str(), identity.directory ? 1 : 0,
                    static_cast<unsigned long long>(identity.links));
    return VXCORE_ERR_INVALID_STATE;
  }
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return VXCORE_ERR_IO;
  const auto size = file.tellg();
  if (size < 0) return VXCORE_ERR_IO;
  out.resize(static_cast<size_t>(size));
  file.seekg(0);
  return out.empty() || file.read(out.data(), static_cast<std::streamsize>(out.size()))
             ? VXCORE_OK
             : VXCORE_ERR_IO;
}

bool SafeRelativePath(const std::string &value) {
  if (value.empty() || value.find('\0') != std::string::npos ||
      value.find('\\') != std::string::npos || value.find(':') != std::string::npos)
    return false;
  const auto path = PathFromUtf8(value);
  if (!path.is_relative() || path.has_root_path() || CleanFsPath(path) != value) return false;
  for (const auto &part : path) {
    if (part == "." || part == ".." || part == "vx_notebook") return false;
  }
  return true;
}

bool OrdinaryBytes(const void *data, size_t size) {
  if (size < 8) return true;
  const auto *bytes = static_cast<const char *>(data);
  return std::string_view(bytes, 8) != std::string_view("VNOTEE1\0", 8) &&
         std::string_view(bytes, 8) != std::string_view("VNEKEY1\0", 8);
}

VxCoreError HashBody(const fs::path &path, std::string &out) {
  private_io::Validate(path);
  FileIdentity identity;
  auto error = GetFileIdentity(path, identity);
  if (error != VXCORE_OK) return error;
  if (identity.directory || identity.links != 1) {
    VXCORE_LOG_WARN("NoteLinkSave::HashBody: invalid file identity path=%s dir=%d links=%llu",
                    PathToUtf8(path).c_str(), identity.directory ? 1 : 0,
                    static_cast<unsigned long long>(identity.links));
    return VXCORE_ERR_INVALID_STATE;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) return VXCORE_ERR_IO;
  crypto_hash_sha256_state state;
  crypto_hash_sha256_init(&state);
  std::array<unsigned char, 65536> chunk;
  bool first = true;
  while (file) {
    file.read(reinterpret_cast<char *>(chunk.data()), chunk.size());
    const auto count = static_cast<size_t>(file.gcount());
    if (first && !OrdinaryBytes(chunk.data(), count)) return VXCORE_ERR_UNSUPPORTED;
    first = false;
    crypto_hash_sha256_update(&state, chunk.data(), count);
  }
  if (!file.eof()) return VXCORE_ERR_IO;
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256_final(&state, digest.data());
  std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex{};
  sodium_bin2hex(hex.data(), hex.size(), digest.data(), digest.size());
  out = hex.data();
  return VXCORE_OK;
}

nlohmann::json *SourceRecord(nlohmann::json &config, const std::string &name,
                             const std::string &id) {
  if (!config.is_object() || !config.contains(kJsonKeyId) || !config[kJsonKeyId].is_string() ||
      config[kJsonKeyId].get<std::string>().empty() || !config.contains(kJsonKeyFiles) ||
      !config[kJsonKeyFiles].is_array())
    return nullptr;
  nlohmann::json *found = nullptr;
  for (auto &file : config[kJsonKeyFiles]) {
    if (!file.is_object() || !file.contains(kJsonKeyName) || !file[kJsonKeyName].is_string() ||
        !file.contains(kJsonKeyId) || !file[kJsonKeyId].is_string())
      return nullptr;
    if (file[kJsonKeyName] == name || file[kJsonKeyId] == id) {
      if (found || file[kJsonKeyName] != name || file[kJsonKeyId] != id) return nullptr;
      found = &file;
    }
  }
  return found;
}

VxCoreError ReadArray(const nlohmann::json &array, std::vector<NoteLinkBinding> &out) {
  if (!array.is_array()) return VXCORE_ERR_INVALID_PARAM;
  return NoteLinks::ReadBindings(nlohmann::json{{kJsonKeyLinks, array}}, out);
}

std::map<std::string, std::string> BindingMap(const std::vector<NoteLinkBinding> &bindings) {
  std::map<std::string, std::string> result;
  for (const auto &binding : bindings) result.emplace(binding.url, binding.target_id);
  return result;
}

// No current source paths are inspected, including after rename or later edits.
VxCoreError ValidateArtifacts(const fs::path &directory, const nlohmann::json &journal) {
  std::string current;
  auto error = ReadBytes(directory / "journal.json", current);
  if (error != VXCORE_OK) return error;
  if (nlohmann::json::parse(current, nullptr, false) != journal) return VXCORE_ERR_INVALID_STATE;
  if (journal["phase"] == "prepared" || private_io::Exists(directory / "body.new")) {
    error = HashBody(directory / "body.new", current);
    if (error != VXCORE_OK) return error;
    if (current != journal["newBodyHash"]) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  for (const auto &entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename();
    if (name != "body.new" && name != "journal.json") return VXCORE_ERR_INVALID_STATE;
    private_io::Validate(entry.path());
    FileIdentity identity;
    error = GetFileIdentity(entry.path(), identity);
    if (error != VXCORE_OK) return error;
    if (identity.directory || identity.links != 1) return VXCORE_ERR_INVALID_STATE;
  }
  return VXCORE_OK;
}

VxCoreError CheckCurrentPair(const fs::path &body_path, const fs::path &config_path,
                             const nlohmann::json &journal, bool *body_is_new = nullptr) {
  std::string hash, config;
  auto error = HashBody(body_path, hash);
  if (error != VXCORE_OK) return error;
  error = ReadBytes(config_path, config);
  if (error != VXCORE_OK) return error;
  if ((hash != journal["oldBodyHash"] && hash != journal["newBodyHash"]) ||
      (config != journal["oldConfig"] && config != journal["newConfig"])) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  if (journal["phase"] == "committed" &&
      (hash != journal["newBodyHash"] || config != journal["newConfig"])) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  if (body_is_new) *body_is_new = hash == journal["newBodyHash"];
  return VXCORE_OK;
}

// Both normal publication and recovery replace a user note. The transaction's
// private body.new, journal and folder metadata retain private staging.
VxCoreError PublishBody(const fs::path &body_path, const fs::path &config_path,
                        const nlohmann::json &journal, const void *data, size_t size,
                        const std::function<VxCoreError()> &prepare_journal = {}) {
  AtomicFileWriter writer(body_path, FileAccess::kPrivate);
  auto error = writer.Open(AtomicFileWriter::Staging::Note);
  if (error == VXCORE_OK) error = writer.Write(data, size);
  if (error != VXCORE_OK) return error;
  // Commit flushes the stage and applies ownership/mode before invoking
  // this guard. A predictable denial must not leave a recovery obligation.
  bool prepared = !prepare_journal;
  return writer.Commit([&]() -> VxCoreError {
    if (!prepared) {
      auto check = CheckCurrentPair(body_path, config_path, journal);
      if (check != VXCORE_OK) return check;
      check = prepare_journal();
      if (check != VXCORE_OK) return check;
      prepared = true;
    }
    return CheckCurrentPair(body_path, config_path, journal);
  });
}

// Owned values only: terminal receipts prove earlier pairs, not current paths.
VxCoreError ValidateJournal(const std::string &notebook_id, const fs::path &transfer_root,
                            const fs::path &directory, const nlohmann::json &journal) {
  if (!journal.is_object()) return VXCORE_ERR_INVALID_STATE;
  static const std::set<std::string> keys = {
      "kind",     "version",  "phase",       "transactionId", "notebookId", "filePath",
      "sourceId", "parentId", "oldBodyHash", "newBodyHash",   "oldConfig",  "newConfig"};
  if (journal.size() != keys.size()) return VXCORE_ERR_INVALID_STATE;
  for (const auto &key : keys) {
    if (!journal.contains(key) || (key != "version" && !journal[key].is_string())) {
      return VXCORE_ERR_INVALID_STATE;
    }
  }
  if (journal["kind"] != "linkSave" || !journal["version"].is_number_integer() ||
      journal["version"] != 1 || journal["sourceId"].get<std::string>().empty() ||
      journal["parentId"].get<std::string>().empty() ||
      (journal["phase"] != "prepared" && journal["phase"] != "committed") ||
      journal["notebookId"] != notebook_id ||
      journal["transactionId"] != PathToUtf8(directory.filename()) ||
      directory.parent_path().lexically_normal() != transfer_root.lexically_normal()) {
    return VXCORE_ERR_INVALID_STATE;
  }
  const auto path = journal["filePath"].get<std::string>();
  if (!SafeRelativePath(path)) return VXCORE_ERR_INVALID_STATE;
  private_io::Validate(directory);
  auto old_config = nlohmann::json::parse(journal["oldConfig"].get<std::string>(), nullptr, false);
  auto new_config = nlohmann::json::parse(journal["newConfig"].get<std::string>(), nullptr, false);
  const auto source_id = journal["sourceId"].get<std::string>();
  auto *old_record = SourceRecord(old_config, SplitPath(path).second, source_id);
  auto *new_record = SourceRecord(new_config, SplitPath(path).second, source_id);
  if (!old_record || !new_record || old_config[kJsonKeyId] != journal["parentId"] ||
      new_config[kJsonKeyId] != journal["parentId"] ||
      FileRecord::FromJson(*old_record).CheckProtectionMetadata() != VXCORE_OK ||
      FileRecord::FromJson(*new_record).CheckProtectionMetadata() != VXCORE_OK) {
    return VXCORE_ERR_INVALID_STATE;
  }
  auto old_metadata = old_record->value(kJsonKeyMetadata, nlohmann::json::object());
  const auto new_metadata = new_record->value(kJsonKeyMetadata, nlohmann::json::object());
  std::vector<NoteLinkBinding> old_bindings, new_bindings;
  if (NoteLinks::ReadBindings(old_metadata, old_bindings) != VXCORE_OK ||
      NoteLinks::ReadBindings(new_metadata, new_bindings) != VXCORE_OK ||
      NoteLinks::MergeBindings(old_metadata, new_bindings) != VXCORE_OK) {
    return VXCORE_ERR_INVALID_STATE;
  }
  (*old_record)[kJsonKeyMetadata] = std::move(old_metadata);
  if (!new_config.contains(kJsonKeyModifiedUtc) ||
      !new_config[kJsonKeyModifiedUtc].is_number_integer()) {
    return VXCORE_ERR_INVALID_STATE;
  }
  old_config[kJsonKeyModifiedUtc] = new_config[kJsonKeyModifiedUtc];
  if (old_config != new_config) return VXCORE_ERR_INVALID_STATE;
  for (const char *key : {"oldBodyHash", "newBodyHash"}) {
    const auto hash = journal[key].get<std::string>();
    if (hash.size() != crypto_hash_sha256_BYTES * 2 ||
        hash.find_first_not_of("0123456789abcdef") != std::string::npos) {
      return VXCORE_ERR_INVALID_STATE;
    }
  }
  return ValidateArtifacts(directory, journal);
}

template <typename Function>
VxCoreError RecoveryResult(Function &&function) {
  try {
    const auto error = function();
    return error == VXCORE_OK || error == VXCORE_ERR_OUT_OF_MEMORY
               ? error
               : VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED;
  }
}

VxCoreError CleanupTerminal(const fs::path &directory, const nlohmann::json &journal) {
  const auto valid = RecoveryResult([&]() { return ValidateArtifacts(directory, journal); });
  if (valid != VXCORE_OK) return valid;
  // Only removal/flush errors after successful ownership checks are deferrable.
  auto cleanup = [&]() {
    std::error_code ec;
    fs::remove(directory / "body.new", ec);
    if (ec) return VXCORE_ERR_IO;
    auto error = FlushDirectory(directory);
    if (error != VXCORE_OK) return error;
    fs::remove(directory / "journal.json", ec);
    if (ec) return VXCORE_ERR_IO;
    error = FlushDirectory(directory);
    if (error != VXCORE_OK) return error;
    fs::remove(directory, ec);
    return ec ? VXCORE_ERR_IO : FlushDirectory(directory.parent_path());
  };
  const auto error = cleanup();
  if (error != VXCORE_OK)
    VXCORE_LOG_WARN("NoteLinkSave: terminal journal cleanup deferred (error=%d)", error);
  return VXCORE_OK;
}

VxCoreError CheckPendingSave(const std::string &notebook_id, const fs::path &root,
                             const std::string &path, const std::string &source_id) {
  if (!private_io::Exists(root)) return VXCORE_OK;
  private_io::Validate(root);
  for (const auto &entry : fs::directory_iterator(root)) {
    private_io::Validate(entry.path());
    if (!fs::is_directory(entry.symlink_status())) return VXCORE_ERR_INVALID_STATE;
    const auto journal_path = entry.path() / "journal.json";
    if (!private_io::Exists(journal_path)) continue;
    std::string bytes;
    auto error = ReadBytes(journal_path, bytes);
    if (error != VXCORE_OK) return error;
    const auto journal = nlohmann::json::parse(bytes, nullptr, false);
    if (!journal.is_object()) return VXCORE_ERR_INVALID_STATE;
    if (journal.value("kind", std::string()) != "linkSave") continue;
    error = ValidateJournal(notebook_id, root, entry.path(), journal);
    if (error != VXCORE_OK) return error;
    if (SplitPath(journal["filePath"].get<std::string>()).first != SplitPath(path).first &&
        journal["sourceId"] != source_id)
      continue;
    if (journal["phase"] != "committed") return VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED;
    error = CleanupTerminal(entry.path(), journal);
    if (error != VXCORE_OK) return error;
  }
  return VXCORE_OK;
}
}  // namespace

VxCoreError NoteLinkSave::Prepare(NotebookManager &manager, Notebook &notebook,
                                  const std::string &path, const std::string &source_id,
                                  const void *body, size_t body_size, const std::string &utf8,
                                  const nlohmann::json &draft, const nlohmann::json &expected,
                                  std::unique_ptr<NoteLinkSave> &out_save) {
  out_save.reset();
  auto *folders = dynamic_cast<BundledFolderManager *>(notebook.GetFolderManager());
  if (!folders || source_id.empty()) return VXCORE_ERR_UNSUPPORTED;
  auto error = notebook.CheckFileWrite(path, {});
  if (error != VXCORE_OK) return error;
  if ((!body && body_size) || !SafeRelativePath(path)) return VXCORE_ERR_INVALID_PARAM;
  if (!OrdinaryBytes(body, body_size)) return VXCORE_ERR_UNSUPPORTED;
  auto save = std::make_unique<NoteLinkSave>();
  save->notebook_id_ = notebook.GetId();
  save->path_ = path;
  save->body_path_ = PathFromUtf8(notebook.GetAbsolutePath(path));
  const auto parent = SplitPath(path).first;
  save->config_path_ = PathFromUtf8(folders->TransferGetConfigPath(parent));
  private_io::Validate(save->body_path_);
  private_io::Validate(save->config_path_);
  if (!IsPathWithin(notebook.GetRootFolder(), PathToUtf8(save->body_path_), false) ||
      !IsPathWithin(notebook.GetMetadataFolder(), PathToUtf8(save->config_path_), false)) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  error = ReadBytes(save->config_path_, save->old_config_);
  if (error != VXCORE_OK) return error;
  auto config = nlohmann::json::parse(save->old_config_, nullptr, false);
  auto *record = SourceRecord(config, SplitPath(path).second, source_id);
  if (!record) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  if (FileRecord::FromJson(*record).CheckProtectionMetadata() != VXCORE_OK) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  auto metadata = record->value(kJsonKeyMetadata, nlohmann::json::object());
  std::vector<NoteLinkBinding> current, baseline, bindings, reconciled;
  error = NoteLinks::ReadBindings(metadata, current);
  if (error != VXCORE_OK) return error;
  error = ReadArray(expected, baseline);
  if (error != VXCORE_OK) return error;
  const auto current_map = BindingMap(current);
  if (current_map != BindingMap(baseline)) return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  error = ReadArray(draft, bindings);
  if (error != VXCORE_OK) return error;
  for (const auto &binding : bindings) {
    const auto it = current_map.find(binding.url);
    if (it != current_map.end() && it->second != binding.target_id) {
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    }
  }
  error =
      NoteLinks::Reconcile(manager, notebook.GetId(), path, source_id, utf8, bindings, reconciled);
  if (error != VXCORE_OK) return error;
  error = NoteLinks::MergeBindings(metadata, reconciled);
  if (error != VXCORE_OK) return error;
  (*record)[kJsonKeyMetadata] = std::move(metadata);
  config[kJsonKeyModifiedUtc] = GetCurrentTimestampMillis();
  save->new_config_ = config.dump(2);
  error = HashBody(save->body_path_, save->old_body_hash_);
  if (error != VXCORE_OK) return error;
  if (body_size) {
    const auto *data = static_cast<const uint8_t *>(body);
    save->body_.assign(data, data + body_size);
  }
  const auto transaction_id = GenerateUUID();
  save->directory_ =
      PathFromUtf8(notebook.GetMetadataFolder()) / "vx_transfer" / PathFromUtf8(transaction_id);
  save->journal_ = {{"kind", "linkSave"},
                    {"version", 1},
                    {"phase", "prepared"},
                    {"transactionId", transaction_id},
                    {"notebookId", notebook.GetId()},
                    {"filePath", path},
                    {"sourceId", source_id},
                    {"parentId", config[kJsonKeyId]},
                    {"oldBodyHash", save->old_body_hash_},
                    {"newBodyHash", Hash(body, body_size)},
                    {"oldConfig", save->old_config_},
                    {"newConfig", save->new_config_}};
  if (ConfigManager::IsTestMode() && notebook.GetConfig().metadata.is_object()) {
    save->test_fault_ = notebook.GetConfig().metadata.value("testNoteLinkSaveFault", std::string());
  }
  out_save = std::move(save);
  return VXCORE_OK;
}

VxCoreError NoteLinkSave::Execute() {
  // No Notebook, Buffer, metadata cache, event or consumer callback is consulted.
  // Other source buffers may have prepared against the same folder before a
  // preceding save committed. Rebase only this source's reserved links member;
  // all unrelated records, tags, colors and metadata come from the latest disk.
  std::string notebook_bytes;
  auto error = ReadBytes(directory_.parent_path().parent_path() / "config.json", notebook_bytes);
  if (error != VXCORE_OK) return error;
  const auto notebook_config = nlohmann::json::parse(notebook_bytes, nullptr, false);
  if (!notebook_config.is_object() ||
      notebook_config.value(kJsonKeyId, std::string()) != notebook_id_) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  const auto pending = RecoveryResult([&]() {
    return CheckPendingSave(notebook_id_, directory_.parent_path(), path_,
                            journal_["sourceId"].get<std::string>());
  });
  if (pending != VXCORE_OK) return pending;
  std::string current_hash, current_config;
  error = HashBody(body_path_, current_hash);
  if (error != VXCORE_OK) return error;
  error = ReadBytes(config_path_, current_config);
  if (error != VXCORE_OK) return error;
  if (current_hash != old_body_hash_) {
    return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  if (current_config != old_config_) {
    const auto source_id = journal_["sourceId"].get<std::string>();
    const auto name = SplitPath(path_).second;
    auto latest = nlohmann::json::parse(current_config, nullptr, false);
    auto before = nlohmann::json::parse(old_config_, nullptr, false);
    auto prepared = nlohmann::json::parse(new_config_, nullptr, false);
    auto *latest_record = SourceRecord(latest, name, source_id);
    auto *before_record = SourceRecord(before, name, source_id);
    auto *prepared_record = SourceRecord(prepared, name, source_id);
    if (!latest_record || !before_record || !prepared_record ||
        latest[kJsonKeyId] != journal_["parentId"] ||
        FileRecord::FromJson(*latest_record).CheckProtectionMetadata() != VXCORE_OK) {
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    }
    auto metadata = latest_record->value(kJsonKeyMetadata, nlohmann::json::object());
    std::vector<NoteLinkBinding> current_links, expected_links, replacement_links;
    error = NoteLinks::ReadBindings(metadata, current_links);
    if (error != VXCORE_OK) return error;
    error = NoteLinks::ReadBindings(
        before_record->value(kJsonKeyMetadata, nlohmann::json::object()), expected_links);
    if (error != VXCORE_OK) return error;
    if (BindingMap(current_links) != BindingMap(expected_links))
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
    error = NoteLinks::ReadBindings(
        prepared_record->value(kJsonKeyMetadata, nlohmann::json::object()), replacement_links);
    if (error != VXCORE_OK) return error;
    error = NoteLinks::MergeBindings(metadata, replacement_links);
    if (error != VXCORE_OK) return error;
    (*latest_record)[kJsonKeyMetadata] = std::move(metadata);
    latest[kJsonKeyModifiedUtc] = GetCurrentTimestampMillis();
    old_config_ = std::move(current_config);
    new_config_ = latest.dump(2);
    journal_["oldConfig"] = old_config_;
    journal_["newConfig"] = new_config_;
  }
  error = PublishBody(
      body_path_, config_path_, journal_, body_.data(), body_.size(), [&]() -> VxCoreError {
        private_io::Validate(directory_.parent_path(), true);
        fs::create_directories(directory_.parent_path());
        private_io::Validate(directory_.parent_path());
        if (!fs::create_directory(directory_)) return VXCORE_ERR_ALREADY_EXISTS;
        error = FlushDirectory(directory_.parent_path());
        if (error != VXCORE_OK) return error;
        AtomicFileWriter staged(directory_ / "body.new", FileAccess::kPrivate);
        error = staged.Open();
        if (error == VXCORE_OK) error = staged.Write(body_.data(), body_.size());
        if (error == VXCORE_OK) error = staged.CommitNoReplace();
        if (error != VXCORE_OK) return error;
        if (test_fault_ == "journal") return VXCORE_ERR_IO;
        error =
            WriteFileAtomic(directory_ / "journal.json", journal_.dump(2), FileAccess::kPrivate);
        if (error != VXCORE_OK) return error;
        return test_fault_ == "body" ? VXCORE_ERR_IO : VXCORE_OK;
      });
  if (error != VXCORE_OK) return error;
  body_durable_ = true;
  if (test_fault_ == "config" || test_fault_ == "afterBody") return VXCORE_ERR_IO;
  error = CheckCurrentPair(body_path_, config_path_, journal_);
  if (error != VXCORE_OK) return error;
  error = WriteFileAtomic(config_path_, new_config_, FileAccess::kPrivate);
  if (error != VXCORE_OK) return error;
  metadata_durable_ = true;
  if (test_fault_ == "afterConfig") return VXCORE_ERR_IO;
  journal_["phase"] = "committed";
  error = WriteFileAtomic(directory_ / "journal.json", journal_.dump(2), FileAccess::kPrivate);
  if (error != VXCORE_OK) return error;
  error = CheckCurrentPair(body_path_, config_path_, journal_);
  if (error != VXCORE_OK) {
    body_durable_ = metadata_durable_ = false;
    return error;
  }
  // Both authoritative files and the terminal record are durable. Cleanup
  // failure does not revoke that fact; the committed journal is replayable.
  if (test_fault_ != "cleanup") {
    return RecoveryResult([&]() { return CleanupTerminal(directory_, journal_); });
  }
  return VXCORE_OK;
}

bool NoteLinkSave::MatchesBase(const std::array<uint8_t, 32> &hash) const {
  std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex{};
  sodium_bin2hex(hex.data(), hex.size(), hash.data(), hash.size());
  return old_body_hash_ == hex.data();
}

void NoteLinkSave::PublishCache(Notebook &notebook) const {
  if (!metadata_durable_ || notebook.GetId() != notebook_id_) return;
  auto *folders = dynamic_cast<BundledFolderManager *>(notebook.GetFolderManager());
  if (folders) folders->CompleteNoteLinkSave(path_);
}

VxCoreError NoteLinkSave::ValidateRecovery(Notebook *notebook, const fs::path &directory,
                                           const nlohmann::json &journal) {
  if (!notebook || notebook->GetType() != NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
  return RecoveryResult([&]() {
    const auto error = ValidateJournal(notebook->GetId(),
                                       PathFromUtf8(notebook->GetMetadataFolder()) / "vx_transfer",
                                       directory, journal);
    if (error != VXCORE_OK || journal["phase"] == "committed") return error;
    auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager());
    if (!folders) return VXCORE_ERR_UNSUPPORTED;
    const auto path = journal["filePath"].get<std::string>();
    return CheckCurrentPair(PathFromUtf8(notebook->GetAbsolutePath(path)),
                            PathFromUtf8(folders->TransferGetConfigPath(SplitPath(path).first)),
                            journal);
  });
}

VxCoreError NoteLinkSave::Recover(Notebook *notebook, const fs::path &directory,
                                  const nlohmann::json &journal) {
  auto error = ValidateRecovery(notebook, directory, journal);
  if (error != VXCORE_OK) return error;
  // Notebook open is read-only for terminal receipts, regardless of when the
  // caller applies its runtime read-only flag. Authorized saves clean later.
  if (journal["phase"] == "committed") return VXCORE_OK;
  error = notebook->CheckWritable();
  if (error != VXCORE_OK) return error;
  return RecoveryResult([&]() {
    auto *folders = static_cast<BundledFolderManager *>(notebook->GetFolderManager());
    const auto path = journal["filePath"].get<std::string>();
    const auto body_path = PathFromUtf8(notebook->GetAbsolutePath(path));
    const auto config_path = PathFromUtf8(folders->TransferGetConfigPath(SplitPath(path).first));
    auto committed = journal;
    committed["phase"] = "committed";
    bool body_is_new = false;
    error = CheckCurrentPair(body_path, config_path, journal, &body_is_new);
    if (error != VXCORE_OK) return error;
    if (!body_is_new) {
      std::string staged;
      error = ReadBytes(directory / "body.new", staged);
      if (error != VXCORE_OK) return error;
      if (Hash(staged.data(), staged.size()) != journal["newBodyHash"]) {
        return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
      }
      error = PublishBody(body_path, config_path, journal, staged.data(), staged.size());
      if (error != VXCORE_OK) return error;
    }
    error = CheckCurrentPair(body_path, config_path, journal);
    if (error != VXCORE_OK) return error;
    error =
        WriteFileAtomic(config_path, journal["newConfig"].get<std::string>(), FileAccess::kPrivate);
    if (error != VXCORE_OK) return error;
    error = WriteFileAtomic(directory / "journal.json", committed.dump(2), FileAccess::kPrivate);
    if (error != VXCORE_OK) return error;
    error = CheckCurrentPair(body_path, config_path, committed);
    if (error != VXCORE_OK) return error;
    folders->CompleteNoteLinkSave(path);
    return CleanupTerminal(directory, committed);
  });
}
}  // namespace vxcore
