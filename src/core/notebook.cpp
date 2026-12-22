#include "notebook.h"

#include <vxcore/notebook_json_keys.h>
#include <vxcore/vxcore_types.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "bundled_folder_manager.h"
#include "content_processor/markdown_handler.h"
#include "db/sqlite_metadata_store.h"
#include "event_manager.h"
#include "event_names.h"
#include "filetype_config.h"
#include "folder_manager.h"
#include "metadata_store.h"
#include "sync/sync_json_keys.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "utils/utils.h"
#include "vxcore_config.h"

namespace vxcore {

VxCoreError NotebookEncryption::InstallNotebookKey(const EncryptedNote::KeyEnvelope &envelope,
                                                   EncryptedNote::Key &&notebook_key) {
  try {
    return InstallNotebookKey(envelope,
                              std::make_shared<EncryptedNote::Key>(std::move(notebook_key)));
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

VxCoreError NotebookEncryption::InstallNotebookKey(
    const EncryptedNote::KeyEnvelope &envelope,
    std::shared_ptr<const EncryptedNote::Key> notebook_key) {
  if (!EncryptedNote::IsCanonicalUuid(envelope.vault_id) ||
      !EncryptedNote::IsCanonicalUuid(envelope.notebook_id) ||
      !EncryptedNote::IsCanonicalUuid(envelope.notebook_key_id)) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  }
  if (!notebook_key || !notebook_key->IsValid()) return VXCORE_ERR_ENCRYPTION_LOCKED;
  try {
    // Allocate before changing the ring; the final default selection cannot throw.
    KeyEntry candidate{envelope, std::move(notebook_key)};
    auto default_id = envelope.notebook_key_id;
    std::lock_guard<std::mutex> lock(mutex_);
    if (locking_) return VXCORE_ERR_INVALID_STATE;
    auto existing = notebook_keys_.find(default_id);
    if (existing != notebook_keys_.end()) {
      if (!EncryptedNote::SameEnvelope(existing->second.envelope, envelope) ||
          !EncryptedNote::KeysEqual(*existing->second.key, *candidate.key)) {
        return VXCORE_ERR_INVALID_STATE;
      }
    } else {
      notebook_keys_.emplace(default_id, std::move(candidate));
    }
    default_key_id_.swap(default_id);
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::length_error &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

VxCoreError NotebookEncryption::AcquireNotebookKey(
    std::shared_ptr<const EncryptedNote::Key> &out_key, EncryptedNote::KeyEnvelope *out_envelope,
    const EncryptedNote::ObjectHeader *header) const {
  out_key.reset();
  try {
    std::lock_guard<std::mutex> lock(mutex_);
    if (locking_) return VXCORE_ERR_ENCRYPTION_LOCKED;
    if (header && (header->version != 1 && header->version != 2)) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
    const auto found = notebook_keys_.find(header ? header->notebook_key_id : default_key_id_);
    if (found == notebook_keys_.end()) return VXCORE_ERR_ENCRYPTION_LOCKED;
    if (header && header->version == 2 &&
        !EncryptedNote::SameEnvelope(found->second.envelope, header->envelope)) {
      return VXCORE_ERR_ENCRYPTION_AUTH_FAILED;
    }
    if (out_envelope) *out_envelope = found->second.envelope;
    out_key = found->second.key;
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::length_error &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

VxCoreError NotebookEncryption::LockNotebookKey() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (locking_) return VXCORE_ERR_INVALID_STATE;
  for (const auto &entry : notebook_keys_) {
    if (entry.second.key.use_count() != 1) return VXCORE_ERR_INVALID_STATE;
  }
  locking_ = true;
  auto keys = std::move(notebook_keys_);
  default_key_id_.clear();
  lock.unlock();
  keys.clear();  // Secure owners wipe outside the mutex while new leases remain excluded.
  lock.lock();
  locking_ = false;
  return VXCORE_OK;
}

VxCoreError Notebook::EnsureEncryption(NotebookEncryption *&out_encryption) {
  out_encryption = nullptr;
  if (type_ != NotebookType::Bundled) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  try {
    auto encryption = std::atomic_load(&encryption_);
    if (!encryption) {
      auto candidate = std::make_shared<NotebookEncryption>();
      if (std::atomic_compare_exchange_strong(&encryption_, &encryption, candidate)) {
        encryption = std::move(candidate);
      }
    }
    out_encryption = encryption.get();
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

const char *Notebook::kConfigFileName = "config.json";

TagNode::TagNode() : metadata(nlohmann::json::object()) {}

TagNode::TagNode(const std::string &name, const std::string &parent)
    : name(name), parent(parent), metadata(nlohmann::json::object()) {}

TagNode TagNode::FromJson(const nlohmann::json &json) {
  TagNode tag;
  if (json.contains(kJsonKeyName) && json[kJsonKeyName].is_string()) {
    tag.name = json[kJsonKeyName].get<std::string>();
  }
  if (json.contains(kJsonKeyParent) && json[kJsonKeyParent].is_string()) {
    tag.parent = json[kJsonKeyParent].get<std::string>();
  }
  if (json.contains(kJsonKeyMetadata) && json[kJsonKeyMetadata].is_object()) {
    tag.metadata = json[kJsonKeyMetadata];
  }
  return tag;
}

nlohmann::json TagNode::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  json[kJsonKeyName] = name;
  json[kJsonKeyParent] = parent;
  json[kJsonKeyMetadata] = metadata;
  return json;
}

NotebookConfig::NotebookConfig()
    : assets_folder("vx_assets"),
      recycle_bin_folder("vx_notebook/recycle_bin"),
      metadata(nlohmann::json::object()),
      tags_modified_utc(0) {}

NotebookConfig NotebookConfig::FromJson(const nlohmann::json &json) {
  NotebookConfig config;
  if (json.contains(kJsonKeyEncryptionInitialized)) {
    // get<bool>() deliberately rejects every nonboolean, including persisted null.
    config.encryption_initialized = json.at(kJsonKeyEncryptionInitialized).get<bool>();
  }
  if (json.contains(kJsonKeyId) && json[kJsonKeyId].is_string()) {
    config.id = json[kJsonKeyId].get<std::string>();
  }
  if (json.contains(kJsonKeyName) && json[kJsonKeyName].is_string()) {
    config.name = json[kJsonKeyName].get<std::string>();
  }
  if (json.contains(kJsonKeyDescription) && json[kJsonKeyDescription].is_string()) {
    config.description = json[kJsonKeyDescription].get<std::string>();
  }
  if (json.contains(kJsonKeyAssetsFolder) && json[kJsonKeyAssetsFolder].is_string()) {
    config.assets_folder = json[kJsonKeyAssetsFolder].get<std::string>();
  }
  if (json.contains(kJsonKeyRecycleBinFolder) && json[kJsonKeyRecycleBinFolder].is_string()) {
    const std::string recycle_bin_folder = json[kJsonKeyRecycleBinFolder].get<std::string>();
    if (!recycle_bin_folder.empty()) {
      config.recycle_bin_folder = recycle_bin_folder;
    }
  }
  // Note: attachmentsFolder is deprecated - attachments are now stored in assets folder
  if (json.contains(kJsonKeyMetadata) && json[kJsonKeyMetadata].is_object()) {
    config.metadata = json[kJsonKeyMetadata];
  }
  if (json.contains(kJsonKeyTags) && json[kJsonKeyTags].is_array()) {
    for (const auto &tag_json : json[kJsonKeyTags]) {
      config.tags.push_back(TagNode::FromJson(tag_json));
    }
  }
  if (json.contains(kJsonKeyTagsModifiedUtc) && json[kJsonKeyTagsModifiedUtc].is_number_integer()) {
    config.tags_modified_utc = json[kJsonKeyTagsModifiedUtc].get<int64_t>();
  }
  if (json.contains(kJsonKeyIgnored) && json[kJsonKeyIgnored].is_array()) {
    for (const auto &item : json[kJsonKeyIgnored]) {
      if (item.is_string()) {
        config.ignored.push_back(item.get<std::string>());
      }
    }
  }
  if (json.contains(kJsonKeySyncEnabled) && json[kJsonKeySyncEnabled].is_boolean()) {
    config.sync_enabled = json[kJsonKeySyncEnabled].get<bool>();
  }
  if (json.contains(kJsonKeySyncBackend) && json[kJsonKeySyncBackend].is_string()) {
    config.sync_backend = json[kJsonKeySyncBackend].get<std::string>();
  }
  if (json.contains(kJsonKeySyncRemoteUrl) && json[kJsonKeySyncRemoteUrl].is_string()) {
    config.sync_remote_url = json[kJsonKeySyncRemoteUrl].get<std::string>();
  }
  if (json.contains(kJsonKeyAutoSyncEnabled) && json[kJsonKeyAutoSyncEnabled].is_boolean()) {
    config.auto_sync_enabled = json[kJsonKeyAutoSyncEnabled].get<bool>();
  }
  if (json.contains(kJsonKeySyncIgnoreTlsErrors) &&
      json[kJsonKeySyncIgnoreTlsErrors].is_boolean()) {
    config.sync_ignore_tls_errors = json[kJsonKeySyncIgnoreTlsErrors].get<bool>();
  }
  return config;
}

nlohmann::json NotebookConfig::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  json[kJsonKeyId] = id;
  json[kJsonKeyName] = name;
  json[kJsonKeyDescription] = description;
  json[kJsonKeyAssetsFolder] = assets_folder;
  json[kJsonKeyRecycleBinFolder] = recycle_bin_folder;
  // Note: attachmentsFolder is deprecated - attachments are now stored in assets folder
  json[kJsonKeyMetadata] = metadata;
  nlohmann::json tags_array = nlohmann::json::array();
  for (const auto &tag : tags) {
    tags_array.push_back(tag.ToJson());
  }
  json[kJsonKeyTags] = std::move(tags_array);
  json[kJsonKeyTagsModifiedUtc] = tags_modified_utc;
  nlohmann::json ignored_array = nlohmann::json::array();
  for (const auto &pattern : ignored) {
    ignored_array.push_back(pattern);
  }
  json[kJsonKeyIgnored] = std::move(ignored_array);
  json[kJsonKeySyncEnabled] = sync_enabled;
  json[kJsonKeySyncBackend] = sync_backend;
  json[kJsonKeySyncRemoteUrl] = sync_remote_url;
  json[kJsonKeyAutoSyncEnabled] = auto_sync_enabled;
  json[kJsonKeySyncIgnoreTlsErrors] = sync_ignore_tls_errors;
  if (encryption_initialized.has_value()) {
    json[kJsonKeyEncryptionInitialized] = *encryption_initialized;
  }
  return json;
}

NotebookRecord::NotebookRecord() : type(NotebookType::Bundled) {}

NotebookRecord NotebookRecord::FromJson(const nlohmann::json &json) {
  NotebookRecord record;
  if (json.contains(kJsonKeyId) && json[kJsonKeyId].is_string()) {
    record.id = json[kJsonKeyId].get<std::string>();
  }
  if (json.contains(kJsonKeyRootFolder) && json[kJsonKeyRootFolder].is_string()) {
    record.root_folder = json[kJsonKeyRootFolder].get<std::string>();
  }
  if (json.contains(kJsonKeyType) && json[kJsonKeyType].is_string()) {
    std::string typeStr = json[kJsonKeyType].get<std::string>();
    record.type = (typeStr == "raw") ? NotebookType::Raw : NotebookType::Bundled;
  }
  if (json.contains(kJsonKeyReadOnly) && json[kJsonKeyReadOnly].is_boolean()) {
    record.read_only = json[kJsonKeyReadOnly].get<bool>();
  }
  if (json.contains(kJsonKeyTrusted) && json[kJsonKeyTrusted].is_boolean()) {
    record.trusted = json[kJsonKeyTrusted].get<bool>();
  }
  return record;
}

nlohmann::json NotebookRecord::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  json[kJsonKeyId] = id;
  json[kJsonKeyRootFolder] = root_folder;
  json[kJsonKeyType] = (type == NotebookType::Raw) ? "raw" : "bundled";
  json[kJsonKeyReadOnly] = read_only;
  json[kJsonKeyTrusted] = trusted;
  return json;
}

Notebook::Notebook(const std::string &local_data_folder, const std::string &root_folder,
                   NotebookType type)
    : local_data_folder_(local_data_folder), root_folder_(root_folder), type_(type) {}

Notebook::~Notebook() { FlushTagInvalidations(); }

void Notebook::EnsureId() {
  if (config_.id.empty()) {
    config_.id = GenerateUUID();
  }
}

std::string Notebook::GetLocalDataFolder() const {
  auto notebooks = ConcatenatePaths(local_data_folder_, "notebooks");
  return ConcatenatePaths(notebooks, config_.id);
}

std::string Notebook::GetDbPath() const {
  return ConcatenatePaths(GetLocalDataFolder(), "metadata.db");
}

VxCoreError Notebook::InitMetadataStore() {
  if (metadata_store_ && metadata_store_->IsOpen()) {
    return VXCORE_OK;  // Already initialized
  }

  auto store = std::make_unique<db::SqliteMetadataStore>();
  // Bundled JSON is authoritative: build its lazy index entirely in memory.
  // Raw metadata (including node IDs) exists only in the registered profile DB.
  const bool existing_only = headless_ && type_ == NotebookType::Raw;
  const auto db_path = headless_ && !existing_only ? std::string(":memory:") : GetDbPath();
  if (existing_only) {
    FileIdentity identity;
    if (GetFileIdentity(PathFromUtf8(db_path), identity, FileAccess::kPrivate) != VXCORE_OK ||
        identity.directory || identity.links != 1)
      return VXCORE_ERR_DATABASE;
    for (const auto *suffix : {"-journal", "-wal", "-shm"}) {
      const auto sidecar = PathFromUtf8(db_path + suffix);
      if (private_io::Exists(sidecar) &&
          (GetFileIdentity(sidecar, identity, FileAccess::kPrivate) != VXCORE_OK ||
           identity.directory || identity.links != 1))
        return VXCORE_ERR_DATABASE;
    }
  }

  VXCORE_LOG_INFO("Initializing MetadataStore: notebook_id=%s, db_path=%s", config_.id.c_str(),
                  db_path.c_str());

  if (!store->Open(db_path, existing_only)) {
    VXCORE_LOG_ERROR("Failed to open MetadataStore: %s", store->GetLastError().c_str());
    return VXCORE_ERR_IO;
  }

  metadata_store_ = std::move(store);
  return VXCORE_OK;
}

VxCoreError Notebook::SyncTagsToMetadataStore(bool force) {
  if (!metadata_store_ || !metadata_store_->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  // 1. Get tags_synced_utc from DB
  int64_t tags_synced_utc = 0;
  auto synced_str = metadata_store_->GetNotebookMetadata("tags_synced_utc");
  if (synced_str.has_value()) {
    try {
      tags_synced_utc = std::stoll(synced_str.value());
    } catch (...) {
      tags_synced_utc = 0;
    }
  }

  // 2. Check if sync needed
  if (!force && config_.tags_modified_utc > 0 && config_.tags_modified_utc <= tags_synced_utc) {
    VXCORE_LOG_DEBUG("Tags already synced: config=%lld, db=%lld", config_.tags_modified_utc,
                     tags_synced_utc);
    return VXCORE_OK;  // No sync needed
  }

  // An unversioned empty config is common. Check for orphan tags rather than assuming
  // an old sync timestamp proves the cache is empty. Retire legacy positive stamps
  // once, so they cannot mask older definitions subsequently restored from disk.
  const bool unversioned_empty = config_.tags_modified_utc == 0 && config_.tags.empty();
  if (unversioned_empty && tags_synced_utc == 0) {
    const auto tags = metadata_store_->ListTags();
    if (std::none_of(tags.begin(), tags.end(), [](const auto &tag) { return tag.is_explicit; })) {
      return VXCORE_OK;
    }
  }

  VXCORE_LOG_INFO("Syncing tags to MetadataStore: config=%lld, db=%lld", config_.tags_modified_utc,
                  tags_synced_utc);

  // 3. Begin transaction
  if (!metadata_store_->BeginTransaction()) {
    VXCORE_LOG_ERROR("Failed to begin transaction for tag sync");
    return VXCORE_ERR_UNKNOWN;
  }

  bool success = true;

  // 4. Sort tags by depth (root tags first, then children)
  // Build a map of tag name -> depth
  std::unordered_map<std::string, int> tag_depth;
  for (const auto &tag : config_.tags) {
    if (tag.parent.empty()) {
      tag_depth[tag.name] = 0;
    }
  }

  // Iteratively compute depths for tags with parents
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &tag : config_.tags) {
      if (tag_depth.find(tag.name) != tag_depth.end()) {
        continue;
      }
      if (!tag.parent.empty() && tag_depth.find(tag.parent) != tag_depth.end()) {
        tag_depth[tag.name] = tag_depth[tag.parent] + 1;
        changed = true;
      }
    }
  }

  // Sort tags by depth
  std::vector<const TagNode *> sorted_tags;
  sorted_tags.reserve(config_.tags.size());
  for (const auto &tag : config_.tags) {
    sorted_tags.push_back(&tag);
  }
  std::sort(sorted_tags.begin(), sorted_tags.end(),
            [&tag_depth](const TagNode *a, const TagNode *b) {
              int da = tag_depth.count(a->name) ? tag_depth[a->name] : 999;
              int db = tag_depth.count(b->name) ? tag_depth[b->name] : 999;
              return da < db;
            });

  // 5. Create/update tags in depth order
  for (const TagNode *tag : sorted_tags) {
    StoreTagRecord store_tag;
    store_tag.name = tag->name;
    store_tag.parent_name = tag->parent;
    store_tag.metadata = tag->metadata.dump();

    if (!metadata_store_->CreateOrUpdateTag(store_tag)) {
      VXCORE_LOG_ERROR("Failed to sync tag: %s", tag->name.c_str());
      success = false;
      break;
    }
  }

  // 6. Delete orphan tags (tags in DB but not in config)
  if (success) {
    auto db_tags = metadata_store_->ListTags();
    for (const auto &db_tag : db_tags) {
      // Only file metadata owns assignments. A delayed definition sync must not
      // discard legacy assignments already republished from a folder's vx.json.
      if (db_tag.is_explicit && tag_depth.find(db_tag.name) == tag_depth.end() &&
          (db_tag.parent_name.empty() || tag_depth.count(db_tag.parent_name))) {
        VXCORE_LOG_INFO("Deleting orphan tag: %s", db_tag.name.c_str());
        if (!metadata_store_->DeleteTag(db_tag.name, /*keep_assignments=*/true)) {
          VXCORE_LOG_ERROR("Failed to delete orphan tag: %s", db_tag.name.c_str());
          success = false;
          break;
        }
      }
    }
  }

  // Publish the stamp atomically with the tag changes, never ahead of a rollback.
  const int64_t sync_time = config_.tags_modified_utc > 0 || unversioned_empty
                                ? config_.tags_modified_utc
                                : GetCurrentTimestampMillis();
  if (success &&
      !metadata_store_->SetNotebookMetadata("tags_synced_utc", std::to_string(sync_time))) {
    VXCORE_LOG_ERROR("Failed to update tag sync timestamp");
    success = false;
  }
  if (success) {
    if (!metadata_store_->CommitTransaction()) {
      VXCORE_LOG_ERROR("Failed to commit tag sync transaction");
      metadata_store_->RollbackTransaction();
      return VXCORE_ERR_UNKNOWN;
    }
  } else {
    metadata_store_->RollbackTransaction();
    return VXCORE_ERR_UNKNOWN;
  }

  // Backfill a missing configuration timestamp only for actual tag definitions.
  if (!headless_ && config_.tags_modified_utc == 0 && !config_.tags.empty()) {
    config_.tags_modified_utc = sync_time;
    // Note: UpdateConfig is virtual, will save to appropriate location
    auto err = UpdateConfig(config_);
    if (err != VXCORE_OK) {
      VXCORE_LOG_WARN("Failed to update config after tag sync: error=%d", err);
      // Don't fail - sync itself succeeded
    }
  }

  VXCORE_LOG_INFO("Tag sync completed successfully");
  return VXCORE_OK;
}

void Notebook::SetLastSyncUtc(int64_t ts_millis) {
  if (!metadata_store_) {
    VXCORE_LOG_WARN(
        "Notebook::SetLastSyncUtc: metadata_store_ is null, "
        "skipping write for notebook=%s",
        config_.id.c_str());
    return;
  }
  const bool ok = metadata_store_->SetNotebookMetadata("last_sync_utc", std::to_string(ts_millis));
  if (!ok) {
    VXCORE_LOG_WARN("Notebook::SetLastSyncUtc: write failed for notebook=%s", config_.id.c_str());
  }
}

int64_t Notebook::GetLastSyncUtc() const {
  if (!metadata_store_) {
    return 0;
  }
  auto value = metadata_store_->GetNotebookMetadata("last_sync_utc");
  if (!value.has_value()) {
    return 0;
  }
  try {
    return std::stoll(value.value());
  } catch (...) {
    return 0;
  }
}

void Notebook::SetReadOnly(bool read_only) noexcept { read_only_ = read_only; }

bool Notebook::IsReadOnly() const noexcept { return headless_ || read_only_; }

std::string Notebook::HeadlessPathKey(const std::string &path) {
#ifdef __APPLE__
  // Default macOS volumes accept case and normalization aliases in both
  // physical registration boundaries and notebook-relative names.
  const auto text = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(path.data()),
                                            path.size(), kCFStringEncodingUTF8, false);
  if (!text) throw std::invalid_argument("Invalid notebook path");
  const auto key = CFStringCreateMutableCopy(nullptr, 0, text);
  CFRelease(text);
  if (!key) throw std::bad_alloc();
  CFStringNormalize(key, kCFStringNormalizationFormD);
  CFStringFold(key, kCFCompareCaseInsensitive, nullptr);
  const auto length = CFStringGetLength(key);
  std::string result(CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8), '\0');
  CFIndex used = 0;
  const auto count =
      CFStringGetBytes(key, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
                       reinterpret_cast<UInt8 *>(result.data()), result.size(), &used);
  CFRelease(key);
  if (count != length) throw std::invalid_argument("Invalid notebook path");
  result.resize(used);
  return result;
#else
  return NormalizePathForComparison(path);
#endif
}

bool Notebook::IsHeadlessControlPath(const std::filesystem::path &path) {
  for (const auto &part : path) {
    if (ToLowerString(PathToUtf8(part)) == "vx_notebook") return true;
  }
  return false;
}

bool Notebook::IsHeadlessAlias(const std::filesystem::path &existing) {
#ifdef _WIN32
  // An 8.3 spelling can miss both the registry and vx_notebook comparisons.
  // Only resolve a spelling after no-follow validation; a literal '~' in a
  // notebook name is not by itself an alias.
  if (existing.native().find(L'~') != std::wstring::npos) {
    std::error_code ec;
    const auto actual = std::filesystem::canonical(existing, ec);
    return ec || HeadlessPathKey(CleanFsPath(actual)) != HeadlessPathKey(CleanFsPath(existing));
  }
#else
  (void)existing;
#endif
  return false;
}

VxCoreError Notebook::CheckHeadlessPath(const std::string &name,
                                        const std::filesystem::path &relative) const {
  if (relative.has_root_path() || name.find_first_of(":\\\0", 0, 3) != std::string::npos)
    return VXCORE_ERR_INVALID_PARAM;
  if (IsHeadlessControlPath(relative)) return VXCORE_ERR_UNSUPPORTED;
  for (const auto &part : relative) {
    const auto &text = part.native();
    if (text.empty() || text.front() == '.' || text.back() == '.' || text.back() == ' ')
      return VXCORE_ERR_INVALID_PARAM;
    if (type_ == NotebookType::Raw && MatchesPatterns(PathToUtf8(part), config_.ignored))
      return VXCORE_ERR_UNSUPPORTED;
  }
  if (!nested_roots_.empty()) {
    const auto key = HeadlessPathKey(name);
    for (const auto &root : nested_roots_) {
      if (key.compare(0, root.size(), root) == 0 &&
          (key.size() == root.size() || key[root.size()] == '/'))
        return VXCORE_ERR_NOT_FOUND;
    }
  }
  return VXCORE_OK;
}

bool Notebook::IsHeadlessPathVisible(const std::string &relative_path, bool *is_folder) const {
  if (!headless_) return true;
  const bool root = relative_path.empty() || relative_path == ".";
  auto path = PathFromUtf8(root_folder_);
  if (!root) {
    const auto relative = PathFromUtf8(relative_path);
    if (CheckHeadlessPath(relative_path, relative) != VXCORE_OK) return false;
    path /= relative;
  }
  FileIdentity identity;
  if (GetFileIdentity(path, identity, FileAccess::kPrivate) != VXCORE_OK ||
      (!identity.directory && identity.links != 1) || IsHeadlessAlias(path))
    return false;
  if (is_folder) *is_folder = identity.directory;
  return true;
}

VxCoreError Notebook::ValidateOfflineFiles(const std::string &source,
                                           const std::string &target) const {
  if (read_only_) return VXCORE_ERR_READ_ONLY;
  if (encryption_recovery_required_) return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  if (IsSyncApplyInProgress()) return VXCORE_ERR_SYNC_IN_PROGRESS;
  if (source.empty() && target.empty()) return VXCORE_ERR_INVALID_PARAM;
  const auto root = PathFromUtf8(root_folder_);
  for (const auto *name : {&source, &target}) {
    if (name->empty()) continue;
    const auto relative = PathFromUtf8(*name);
    const auto check = CheckHeadlessPath(*name, relative);
    if (check != VXCORE_OK) return check;
    if (CleanFsPath(relative) != *name) return VXCORE_ERR_INVALID_PARAM;
    const auto suffix = ToLowerString(PathToUtf8(relative.extension()));
    if (suffix == ".vswp" || suffix == ".vne") return VXCORE_ERR_UNSUPPORTED;
    const auto path = root / relative;
    const auto parent = path.parent_path();
    if (!private_io::IsDirectory(parent) || IsHeadlessAlias(parent)) return VXCORE_ERR_NOT_FOUND;
    if (private_io::Exists(root / PathFromUtf8(*name + ".vswp"))) return VXCORE_ERR_BUSY;
    if (name == &source) {
      FileIdentity identity;
      const auto error = GetFileIdentity(path, identity, FileAccess::kPrivate);
      if (error != VXCORE_OK) return error;
      if (identity.directory || identity.links != 1 || IsHeadlessAlias(path))
        return VXCORE_ERR_UNSUPPORTED;
    } else if (private_io::Exists(path) &&
               NormalizePathForComparison(source) != NormalizePathForComparison(target)) {
      return VXCORE_ERR_ALREADY_EXISTS;
    }
  }
  if (!source.empty() && !target.empty() && SplitPath(source).first != SplitPath(target).first)
    return VXCORE_ERR_INVALID_PARAM;
  return VXCORE_OK;
}

VxCoreError Notebook::CheckFileWrite(const std::string &source, const std::string &target) const {
  if (!headless_) return CheckWritable();
  if (source != offline_source_ || target != offline_target_) return VXCORE_ERR_READ_ONLY;
  // Hooks run after authorization. Recheck physical paths and backup interlocks.
  return ValidateOfflineFiles(source, target);
}

void Notebook::SetTrusted(bool trusted) noexcept { trusted_ = trusted; }

bool Notebook::IsTrusted() const noexcept { return trusted_; }

void Notebook::SetSyncApplyInProgress(bool active) noexcept {
  sync_apply_in_progress_.store(active, std::memory_order_release);
}

bool Notebook::IsSyncApplyInProgress() const noexcept {
  return sync_apply_in_progress_.load(std::memory_order_acquire);
}

void Notebook::Close() {
  VXCORE_LOG_INFO("Closing notebook: id=%s", config_.id.c_str());

  // Close MetadataStore first to release DB file lock
  if (metadata_store_) {
    FlushTagInvalidations();
    metadata_store_->Close();
    metadata_store_.reset();
  }

  // Reset folder manager
  folder_manager_.reset();
  encryption_.reset();
}

TagNode *Notebook::FindTag(const std::string &tag_name) {
  for (auto &tag : config_.tags) {
    if (tag.name == tag_name) {
      return &tag;
    }
  }
  return nullptr;
}

VxCoreError Notebook::CreateTag(const std::string &tag_name, const std::string &parent_tag) {
  return CreateTags({tag_name}, parent_tag);
}

VxCoreError Notebook::CreateTags(const std::vector<std::string> &names, const std::string &parent) {
  if (const auto error = CheckWritable(); error != VXCORE_OK) return error;
  if (type_ != NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
  if (names.empty()) return VXCORE_ERR_INVALID_PARAM;
  if (!parent.empty() && !FindTag(parent)) return VXCORE_ERR_NOT_FOUND;

  std::unordered_set<std::string_view> unique;
  for (const auto &name : names) {
    if (name.empty() || name.find('\0') != std::string::npos) return VXCORE_ERR_INVALID_PARAM;
    if (FindTag(name) || (names.size() > 1 && !unique.insert(name).second)) {
      return VXCORE_ERR_ALREADY_EXISTS;
    }
  }

  // Publish only after the config write succeeds; callers may retry the entire selection.
  auto candidate = config_;
  candidate.tags.reserve(candidate.tags.size() + names.size());
  for (const auto &name : names) candidate.tags.emplace_back(name, parent);
  candidate.tags_modified_utc = GetCurrentTimestampMillis();
  return UpdateConfig(candidate);
}

VxCoreError Notebook::CreateTagPath(const std::string &tag_path) {
  if (CheckWritable() != VXCORE_OK) {
    return CheckWritable();
  }

  if (tag_path.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::vector<std::string> path_components = SplitPathComponents(tag_path);
  if (path_components.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  for (size_t i = 0; i < path_components.size(); ++i) {
    const std::string &tag_name = path_components[i];
    if (tag_name.empty()) {
      return VXCORE_ERR_INVALID_PARAM;
    }

    if (!FindTag(tag_name)) {
      VxCoreError err = CreateTag(tag_name, (i > 0) ? path_components[i - 1] : "");
      if (err != VXCORE_OK && err != VXCORE_ERR_ALREADY_EXISTS) {
        return err;
      }
    }
  }

  return VXCORE_OK;
}

VxCoreError Notebook::DeleteTag(const std::string &tag_name) {
  if (CheckWritable() != VXCORE_OK) {
    return CheckWritable();
  }

  if (tag_name.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  if (!FindTag(tag_name)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::vector<std::string> tags_to_delete;
  tags_to_delete.push_back(tag_name);

  std::vector<std::string> to_process = {tag_name};
  while (!to_process.empty()) {
    std::string current = to_process.back();
    to_process.pop_back();

    for (const auto &tag : config_.tags) {
      if (tag.parent == current) {
        tags_to_delete.push_back(tag.name);
        to_process.push_back(tag.name);
      }
    }
  }

  if (folder_manager_) {
    folder_manager_->IterateAllFiles(
        [this, &tags_to_delete](const std::string &folder_path, const FileRecord &file) {
          auto tags = file.tags;
          bool modified = false;

          for (const auto &tag_to_delete : tags_to_delete) {
            auto tag_it = std::find(tags.begin(), tags.end(), tag_to_delete);
            if (tag_it != tags.end()) {
              tags.erase(tag_it);
              modified = true;
            }
          }

          if (modified) {
            nlohmann::json tags_json = nlohmann::json(tags);
            std::string tags_str = tags_json.dump();
            folder_manager_->UpdateFileTags(ConcatenatePaths(folder_path, file.name), tags_str);
          }
          return true;
        });
  }

  for (const auto &tag_to_delete : tags_to_delete) {
    auto tag_it =
        std::find_if(config_.tags.begin(), config_.tags.end(),
                     [&tag_to_delete](const TagNode &tag) { return tag.name == tag_to_delete; });
    if (tag_it != config_.tags.end()) {
      config_.tags.erase(tag_it);
    }
  }

  config_.tags_modified_utc = GetCurrentTimestampMillis();
  auto err = UpdateConfig(config_);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR(
        "Failed to update notebook config after deleting tag: notebook_id=%s, tag_name=%s, "
        "error=%d",
        config_.id.c_str(), tag_name.c_str(), err);
    return err;
  }

  return VXCORE_OK;
}

VxCoreError Notebook::MoveTag(const std::string &tag_name, const std::string &parent_tag) {
  if (CheckWritable() != VXCORE_OK) {
    return CheckWritable();
  }

  if (tag_name.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  if (parent_tag == tag_name) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  TagNode *tag = FindTag(tag_name);
  if (!tag) {
    return VXCORE_ERR_NOT_FOUND;
  }

  if (!parent_tag.empty() && !FindTag(parent_tag)) {
    return VXCORE_ERR_NOT_FOUND;
  }

  std::string current_parent = parent_tag;
  while (!current_parent.empty()) {
    if (current_parent == tag_name) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    TagNode *parent_node = FindTag(current_parent);
    if (!parent_node) {
      break;
    }
    current_parent = parent_node->parent;
  }

  tag->parent = parent_tag;

  config_.tags_modified_utc = GetCurrentTimestampMillis();
  auto err = UpdateConfig(config_);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR(
        "Failed to update notebook config after moving tag: notebook_id=%s, tag_name=%s, "
        "error=%d",
        config_.id.c_str(), tag_name.c_str(), err);
    return err;
  }

  return VXCORE_OK;
}

const std::vector<TagNode> &Notebook::GetTags() const { return config_.tags; }

std::string Notebook::GetCleanRelativePath(const std::string &path) const {
  const auto clean_path = CleanPath(path);
  if (IsRelativePath(clean_path)) {
    return clean_path;
  }
  return RelativePath(root_folder_, clean_path);
}

std::string Notebook::GetAbsolutePath(const std::string &relative_path) const {
  return ConcatenatePaths(root_folder_, relative_path);
}

namespace {
// Only the on-disk snapshot is indexed. A zero stamp denotes a non-Markdown or
// unavailable body; it must never be interpreted as a valid Markdown cache hit.
class MarkdownTagReader {
 public:
  MarkdownTagReader(const Notebook &notebook, const FileTypesConfig &types)
      : notebook_(notebook), types_(types), markdown_(types.GetByName("Markdown")) {}

  bool Changed(const std::string &path, bool encrypted, std::optional<int64_t> cached) {
    stamp = 0;
    unavailable = false;
    const auto dot = path.rfind('.');
    if (!encrypted && markdown_ && dot != std::string::npos) {
      const auto suffix = path.substr(dot + 1);
      if (types_.GetBySuffix(suffix) == markdown_ && ToLowerString(suffix) != "vne") {
        const auto absolute = notebook_.GetAbsolutePath(path);
        file_ = PathFromUtf8(absolute);
        std::error_code error;
        if (std::filesystem::is_regular_file(file_, error) && !IsReparsePoint(absolute, true) &&
            IsPathWithin(notebook_.GetRootFolder(), absolute, false)) {
          const auto modified = std::filesystem::last_write_time(file_, error);
          if (!error) stamp = modified.time_since_epoch().count();
          unavailable = bool(error);
        } else {
          unavailable = bool(error);
        }
      }
    }
    return cached != stamp;
  }

  VxCoreError Read(const std::vector<std::string> &encodings, MarkdownTags &tags) const {
    if (!stamp) return VXCORE_OK;
    std::string body;
    const auto error = ReadFile(file_, body);
    if (error != VXCORE_OK) return error;
    if (body.size() >= 8 && (std::memcmp(body.data(), "VNOTEE1\0", 8) == 0 ||
                             std::memcmp(body.data(), "VNEKEY1\0", 8) == 0))
      return VXCORE_OK;
    std::string utf8;
    if (DecodeText(body, encodings, utf8) && utf8.find('\0') == std::string::npos) {
      tags = MarkdownHandler().DiscoverTags(utf8);
    }
    return VXCORE_OK;
  }

  int64_t stamp = 0;
  bool unavailable = false;

 private:
  const Notebook &notebook_;
  const FileTypesConfig &types_;
  const FileTypeEntry *markdown_;
  std::filesystem::path file_;
};
}  // namespace

// Workers never touch the database. Persist outstanding invalidations on the
// owner before teardown even when nobody opened the Tags explorer this session.
void Notebook::FlushTagInvalidations() {
  if (!metadata_store_ || tag_index_.dirty.empty()) return;
  for (const auto &id : tag_index_.dirty) {
    if (!metadata_store_->InvalidateMarkdownTags(id)) {
      VXCORE_LOG_WARN("Unable to invalidate cached Markdown tags at shutdown");
    }
  }
}

void Notebook::InvalidateMarkdownTags(std::string file_id) {
  if (file_id.empty() || type_ != NotebookType::Bundled) return;
  std::lock_guard<std::mutex> lock(tag_index_.mutex);
  tag_index_.dirty.insert(std::move(file_id));
}

void Notebook::ResetTagIndex() {
  tag_index_.cursor = 0;
  tag_index_.cold = true;
  tag_index_.folders = {{".", ""}};
  tag_index_.ordinary.clear();
  tag_index_.unavailable.clear();
  tag_index_.encodings.clear();
  tag_index_.retry.clear();
}

VxCoreError Notebook::RefreshMarkdownTags(const VxCoreConfig &config, bool *pending) {
  if (pending) *pending = false;
  if (type_ != NotebookType::Bundled) return VXCORE_OK;
  if (IsEncryptionRecoveryRequired()) return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  if (!metadata_store_ || !folder_manager_) return VXCORE_ERR_INVALID_STATE;
  auto *folders = static_cast<BundledFolderManager *>(folder_manager_.get());
  const auto &types = config.file_types;
  auto &state = tag_index_;
  const auto *markdown = types.GetByName("Markdown");
  if (markdown ? state.suffixes != markdown->suffixes : !state.suffixes.empty()) {
    state.suffixes = markdown ? markdown->suffixes : std::vector<std::string>();
    ResetTagIndex();
  }
  static const SearchConfig defaults;
  const auto &encodings =
      config.search.encodings.empty() ? defaults.encodings : config.search.encodings;
  if (state.encodings != encodings) {
    const auto policy = nlohmann::json(encodings).dump();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (metadata_store_->GetNotebookMetadata("tag_encodings") != policy) {
      // Invalidate before publishing the new policy, including across interrupted scans.
      if (!metadata_store_->BeginTransaction()) return VXCORE_ERR_DATABASE;
      if (!metadata_store_->InvalidateAllMarkdownTags() ||
          !metadata_store_->SetNotebookMetadata("tag_encodings", policy) ||
          !metadata_store_->CommitTransaction()) {
        metadata_store_->RollbackTransaction();
        return VXCORE_ERR_DATABASE;
      }
      ResetTagIndex();
    }
    state.encodings = encodings;
  }

  // Yield between folders and files in interactive callers. Never retain SQL
  // statements, transactions or borrowed file records across an event-loop turn.
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(8);
  auto yield = [&]() {
    if (!pending || Clock::now() < deadline) return false;
    *pending = true;
    return true;
  };
  while (!state.folders.empty()) {
    auto &[path, parent_id] = state.folders.back();
    std::unique_ptr<FolderConfig> folder;
    const auto error = folders->PrepareTagFolder(path, parent_id, folder);
    if (error == VXCORE_ERR_DATABASE) return error;
    auto current = std::move(state.folders.back());
    state.folders.pop_back();
    if (error != VXCORE_OK) {
      state.unavailable.push_back(std::move(current));
    } else {
      // SQLite timestamps may be newer than restored JSON. Only authorize names
      // and identities from the current folder, never from the cache alone.
      for (const auto &file : folder->files) {
        if (file.CheckProtectionMetadata() == VXCORE_OK && IsSingleName(file.name)) {
          state.ordinary.emplace(file.id, current.first == "."
                                              ? file.name
                                              : ConcatenatePaths(current.first, file.name));
        }
      }
      for (const auto &name : folder->folders) {
        if (IsSingleName(name) && name != "." && name != "..") {
          state.folders.emplace_back(
              current.first == "." ? name : ConcatenatePaths(current.first, name), folder->id);
        }
      }
    }
    if (yield()) return VXCORE_OK;
  }
  for (;;) {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.dirty.empty()) break;
    const auto it = state.dirty.begin();
    if (!metadata_store_->InvalidateMarkdownTags(*it)) return VXCORE_ERR_DATABASE;
    state.ordinary.erase(*it);
    state.dirty.erase(it);
    if (yield()) return VXCORE_OK;
  }
  MarkdownTagReader reader(*this, types);
  std::vector<StoreTagFile> files;
  constexpr size_t batch = 64;
  for (;;) {
    if (!metadata_store_->ReadTagFiles(!state.cold, state.cursor, batch, files))
      return VXCORE_ERR_DATABASE;
    for (const auto &file : files) {
      bool blocked = file.encrypted;
      if (!blocked) {
        const auto it = state.ordinary.find(file.id);
        if (it == state.ordinary.end() || it->second != file.path) {
          FileRecord record;
          const auto error = folders->ReadFileRecordDirect(file.path, record);
          if (error != VXCORE_OK) state.retry.insert(file.id);
          blocked = error != VXCORE_OK || record.id != file.id ||
                    record.CheckProtectionMetadata() != VXCORE_OK;
        }
      }
      if (reader.Changed(file.path, blocked, file.mtime)) {
        MarkdownTags tags;
        if (reader.Read(encodings, tags) != VXCORE_OK) {
          // Never let an unreadable body hide other notes or retain stale results.
          reader.stamp = 0;
          state.retry.insert(file.id);
        }
        if (!metadata_store_->SetMarkdownTags(file.id, tags.inline_tags, tags.front_matter,
                                              reader.stamp))
          return VXCORE_ERR_DATABASE;
      }
      if (reader.unavailable) state.retry.insert(file.id);
      if (state.cold) state.cursor = file.row_id;
      if (yield()) return VXCORE_OK;
    }
    if (files.size() == batch) continue;
    if (!state.cold) {
      state.ordinary.clear();
      state.folders.swap(state.unavailable);
      std::lock_guard<std::mutex> lock(state.mutex);
      state.dirty.merge(state.retry);
      state.retry.clear();
      return VXCORE_OK;
    }
    // Changes queued behind the cold cursor must also be consumed.
    state.cold = false;
    state.cursor = 0;
  }
}

bool Notebook::ReadMarkdownTagSnapshot(const std::vector<std::string> &encodings,
                                       std::unordered_map<std::string, StoreMarkdownTags> &out) {
  if (IsEncryptionRecoveryRequired()) return false;
  std::lock_guard<std::mutex> lock(tag_index_.mutex);
  if (!metadata_store_->ReadMarkdownTags(out)) return false;
  if (metadata_store_->GetNotebookMetadata("tag_encodings") != nlohmann::json(encodings).dump()) {
    for (auto &entry : out) entry.second.mtime.reset();
  }
  for (const auto &id : tag_index_.dirty) {
    const auto it = out.find(id);
    if (it != out.end()) it->second.mtime.reset();
  }
  return true;
}

void Notebook::AppendMarkdownTags(const FileTypesConfig &types,
                                  const std::vector<std::string> &encodings,
                                  const std::string &path, const StoreMarkdownTags *cached,
                                  std::vector<std::string> &tags) const {
  if (cached && cached->encrypted) return;
  const auto append = [&tags](const auto &names) {
    for (const auto &name : names) {
      if (std::find(tags.begin(), tags.end(), name) == tags.end()) tags.push_back(name);
    }
  };
  MarkdownTagReader reader(*this, types);
  if (!reader.Changed(path, false, cached ? cached->mtime : std::nullopt)) {
    append(cached->tags);
  } else {
    MarkdownTags parsed;
    if (reader.Read(encodings, parsed) != VXCORE_OK) return;
    append(parsed.inline_tags);
    append(parsed.front_matter);
  }
}

std::vector<TagNode> Notebook::IndexedTags() const {
  auto tags = GetTags();
  if (!metadata_store_ || type_ != NotebookType::Bundled) return tags;
  std::unordered_set<std::string> seen;
  for (const auto &tag : tags) seen.insert(tag.name);
  for (const auto &tag : metadata_store_->ListTags()) {
    if (tag.is_explicit) continue;
    // Implicit paths are identities, not globally unique leaf names. Parents
    // exist for navigation only and do not gain an association or a count.
    auto name = tag.name;
    while (!name.empty() && seen.insert(name).second) {
      const auto slash = name.rfind('/');
      auto parent = slash == std::string::npos ? std::string() : name.substr(0, slash);
      tags.emplace_back(name, parent);
      name = std::move(parent);
    }
  }
  return tags;
}

VxCoreError Notebook::FindFilesByTags(const std::vector<std::string> &tags, bool use_and,
                                      std::vector<StoreTagQueryResult> &out_results) {
  out_results.clear();
  if (!metadata_store_ || !metadata_store_->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  out_results = use_and ? metadata_store_->FindFilesByTagsAnd(tags)
                        : metadata_store_->FindFilesByTagsOr(tags);
  return VXCORE_OK;
}

VxCoreError Notebook::CountFilesByTag(std::vector<std::pair<std::string, int>> &out_counts) {
  out_counts.clear();
  if (!metadata_store_ || !metadata_store_->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  out_counts = metadata_store_->CountFilesByTag();
  return VXCORE_OK;
}

}  // namespace vxcore
