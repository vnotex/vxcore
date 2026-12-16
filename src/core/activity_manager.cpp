#include "core/activity_manager.h"

#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>

#include <nlohmann/json.hpp>

#include "core/config_manager.h"
#include "core/event_manager.h"
#include "core/event_names.h"
#include "core/metadata_store.h"
#include "core/notebook.h"
#include "core/notebook_manager.h"
#include "db/activity_db.h"
#include "db/db_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "utils/utils.h"
#include "vxcore/notebook_json_keys.h"

namespace vxcore {

namespace {
// Event payload keys for file paths. These literals match the ones emitted by
// BundledFolderManager/BufferManager; they are not part of the shared
// notebook_json_keys.h SSOT set. file.created/file.saved carry "path";
// file.moved carries "oldPath"/"newPath".
constexpr const char* kPayloadKeyPath = "path";
constexpr const char* kPayloadKeyOldPath = "oldPath";
constexpr const char* kPayloadKeyNewPath = "newPath";
constexpr size_t kMaxPendingViews = 1024;
}  // namespace

ActivityManager::ActivityManager(ConfigManager* config_manager, NotebookManager* notebook_manager)
    : config_manager_(config_manager), notebook_manager_(notebook_manager) {}

ActivityManager::~ActivityManager() {
  // Persist anything still pending before teardown (owner thread).
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_ && activity_db_) {
      if (FlushLocked() != VXCORE_OK) VXCORE_LOG_WARN("activity: final flush failed");
    }
  }
  if (event_manager_) {
    for (auto id : event_listener_ids_) {
      event_manager_->Unsubscribe(id);
    }
  }
}

VxCoreError ActivityManager::Initialize() {
  if (initialized_) return VXCORE_OK;
  if (!config_manager_) return VXCORE_ERR_NULL_POINTER;

  const std::string db_path = config_manager_->GetLocalDataPath() + "/activity.db";
  db_manager_ = std::make_unique<db::DbManager>();
  if (!db_manager_->Open(db_path)) {
    VXCORE_LOG_ERROR("activity: failed to open %s", db_path.c_str());
    db_manager_.reset();
    return VXCORE_ERR_DATABASE;
  }

  activity_db_ = std::make_unique<db::ActivityDb>(db_manager_->GetHandle());
  if (!activity_db_->InitializeSchema()) {
    VXCORE_LOG_ERROR("activity: failed to initialize schema");
    activity_db_.reset();
    db_manager_.reset();
    return VXCORE_ERR_DATABASE;
  }

  initialized_ = true;
  owner_thread_ = std::this_thread::get_id();
  VXCORE_LOG_INFO("activity: initialized at %s", db_path.c_str());
  return VXCORE_OK;
}

void ActivityManager::SetEventManager(EventManager* event_manager) {
  event_manager_ = event_manager;
  if (!event_manager_) return;

  auto handler = [this](const std::string& event_name, const nlohmann::json& data) {
    std::string nb_id;
    std::string old_path;
    std::string new_path;
    if (data.contains(kJsonKeyNotebookId) && data[kJsonKeyNotebookId].is_string()) {
      nb_id = data[kJsonKeyNotebookId].get<std::string>();
    }
    // file.moved carries oldPath/newPath; file.created/file.saved carry path.
    if (data.contains(kPayloadKeyNewPath) && data[kPayloadKeyNewPath].is_string()) {
      new_path = data[kPayloadKeyNewPath].get<std::string>();
    }
    if (data.contains(kPayloadKeyOldPath) && data[kPayloadKeyOldPath].is_string()) {
      old_path = data[kPayloadKeyOldPath].get<std::string>();
    }
    if (data.contains(kPayloadKeyPath) && data[kPayloadKeyPath].is_string()) {
      new_path = data[kPayloadKeyPath].get<std::string>();
    }
    OnFileEvent(event_name, nb_id, old_path, new_path);
  };

  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileCreated, handler));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileSaved, handler));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileMoved, handler));
}

void ActivityManager::OnFileEvent(const std::string& event_name, const std::string& notebook_id,
                                  const std::string& old_path, const std::string& new_path) {
  if (!initialized_) return;

  std::lock_guard<std::mutex> lock(mutex_);
  const std::string date = TodayLocalDate();

  if (event_name == events::kFileCreated) {
    pending_daily_[date].notes_created += 1;
    if (!notebook_id.empty() && !new_path.empty()) {
      // Touch the per-file entry so the created file's last-known path is
      // captured even before any read/edit.
      pending_file_[FileKey(date, notebook_id, new_path)];
    }
  } else if (event_name == events::kFileSaved) {
    pending_daily_[date].notes_edited += 1;
    if (!notebook_id.empty() && !new_path.empty()) {
      pending_file_[FileKey(date, notebook_id, new_path)].edits += 1;
    }
  } else if (event_name == events::kFileMoved) {
    if (!notebook_id.empty() && !new_path.empty()) {
      pending_renames_.emplace_back(notebook_id, old_path, new_path);
    }
  }
}

VxCoreError ActivityManager::AddFocusTime(int64_t delta_ms) {
  if (!initialized_) return VXCORE_ERR_INVALID_STATE;
  if (delta_ms <= 0) return VXCORE_OK;
  std::lock_guard<std::mutex> lock(mutex_);
  pending_daily_[TodayLocalDate()].active_ms += delta_ms;
  return VXCORE_OK;
}

VxCoreError ActivityManager::RecordRead(const std::string& notebook_id,
                                        const std::string& rel_path) {
  if (!initialized_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string date = TodayLocalDate();
  pending_daily_[date].notes_read += 1;
  if (!notebook_id.empty() && !rel_path.empty()) {
    pending_file_[FileKey(date, notebook_id, rel_path)].reads += 1;
  }
  return VXCORE_OK;
}

VxCoreError ActivityManager::RecordEdit(const std::string& notebook_id,
                                        const std::string& rel_path) {
  if (!initialized_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string date = TodayLocalDate();
  pending_daily_[date].notes_edited += 1;
  if (!notebook_id.empty() && !rel_path.empty()) {
    pending_file_[FileKey(date, notebook_id, rel_path)].edits += 1;
  }
  return VXCORE_OK;
}

VxCoreError ActivityManager::ResolveViewFileId(const std::string& notebook_id,
                                               const std::string& path,
                                               std::string& file_id) const {
  if (path.empty()) return VXCORE_ERR_INVALID_PARAM;
  auto fs_path = PathFromUtf8(path).lexically_normal();
  if (!fs_path.has_filename() || fs_path == "." || fs_path == "..") return VXCORE_ERR_INVALID_PARAM;
  if (ToLowerString(PathToUtf8(fs_path.extension())) == ".vne") return VXCORE_ERR_UNSUPPORTED;

  const auto clean = PathToGenericUtf8(fs_path);
  if (notebook_id.empty()) {
    if (!fs_path.is_absolute()) return VXCORE_ERR_INVALID_PARAM;
    file_id = NormalizePathForComparison(clean);
  } else {
    if (fs_path.has_root_path() || clean.rfind("../", 0) == 0) return VXCORE_ERR_INVALID_PARAM;
    auto* notebook = notebook_manager_ ? notebook_manager_->GetNotebook(notebook_id) : nullptr;
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    auto* store = notebook->GetMetadataStore();
    if (!store || !store->IsOpen()) return VXCORE_ERR_INVALID_STATE;
    auto record = store->GetFileByPath(clean);
    if (record && !record->metadata.empty()) {
      const auto metadata = nlohmann::json::parse(record->metadata, nullptr, false);
      if (metadata.is_discarded()) return VXCORE_ERR_INVALID_STATE;
      const auto marker = metadata.find(kJsonKeyEncrypted);
      if (marker != metadata.end() && (!marker->is_boolean() || marker->get<bool>())) {
        return VXCORE_ERR_UNSUPPORTED;
      }
    }
    // Raw notebooks and genuinely unindexed files have no durable file UUID.
    file_id = record && !record->id.empty() ? std::move(record->id)
                                           : "path:" + NormalizePathForComparison(clean);
    fs_path = PathFromUtf8(notebook->GetAbsolutePath(clean));
  }

  // Never invent an identity for a stale path after a move. A protected body
  // can also have an ordinary filename (the same signatures as Buffer::Load).
  std::error_code ec;
  if (!std::filesystem::is_regular_file(fs_path, ec)) return VXCORE_ERR_NOT_FOUND;
  std::string head;
  if (ReadFileHead(fs_path, 8, head) != VXCORE_OK) return VXCORE_ERR_IO;
  if (head.size() == 8 && (std::memcmp(head.data(), "VNOTEE1\0", 8) == 0 ||
                           std::memcmp(head.data(), "VNEKEY1\0", 8) == 0)) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  return VXCORE_OK;
}

VxCoreError ActivityManager::SetViewStates(const std::string& notebook_id, const std::string& path,
                                          std::string_view states_json) {
  if (!initialized_ || std::this_thread::get_id() != owner_thread_) return VXCORE_ERR_INVALID_STATE;
  if (states_json.size() > db::ActivityDb::kMaxViewStateBytes) return VXCORE_ERR_INVALID_PARAM;
  const auto states = nlohmann::json::parse(states_json.begin(), states_json.end(), nullptr, false);
  if (states.is_discarded()) return VXCORE_ERR_JSON_PARSE;
  if (!states.is_object() || states.size() > 64) return VXCORE_ERR_INVALID_PARAM;

  std::string file_id;
  auto error = ResolveViewFileId(notebook_id, path, file_id);
  if (error != VXCORE_OK) return error;
  const auto now = GetCurrentTimestampMillis();
  // Validate the complete update before replacing any previously captured state.
  std::map<ViewKey, PendingView> updates;
  for (const auto& [type, value] : states.items()) {
    const auto version = value.find(kJsonKeyVersion);
    const auto state = value.find(kJsonKeyState);
    if (!db::ActivityDb::IsValidViewType(type) || version == value.end() ||
        !version->is_number_integer() || *version <= 0 || *version > std::numeric_limits<int>::max() ||
        state == value.end() || !state->is_object()) return VXCORE_ERR_INVALID_PARAM;
    auto serialized = state->dump();
    if (serialized.size() > db::ActivityDb::kMaxViewStateBytes) return VXCORE_ERR_INVALID_PARAM;
    updates.emplace(ViewKey(notebook_id, file_id, type),
                    PendingView{version->get<int>(), std::move(serialized), now});
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (pending_views_.size() + updates.size() > kMaxPendingViews) {
    error = FlushLocked();
    if (error != VXCORE_OK) return error;
  }
  pending_views_.merge(updates);
  for (auto& [key, replacement] : updates) pending_views_.at(key) = std::move(replacement);
  return VXCORE_OK;
}

VxCoreError ActivityManager::GetViewStates(const std::string& notebook_id, const std::string& path,
                                          std::string& out_json) {
  if (!initialized_ || std::this_thread::get_id() != owner_thread_) return VXCORE_ERR_INVALID_STATE;
  std::string file_id;
  const auto error = ResolveViewFileId(notebook_id, path, file_id);
  if (error != VXCORE_OK) return error;
  std::lock_guard<std::mutex> lock(mutex_);
  nlohmann::json states;
  if (!activity_db_->GetViewStates(notebook_id, file_id, states)) return VXCORE_ERR_DATABASE;
  for (auto it = pending_views_.lower_bound(ViewKey(notebook_id, file_id, ""));
       it != pending_views_.end(); ++it) {
    const auto& [nb, file, type] = it->first;
    if (nb != notebook_id || file != file_id) break;
    auto& entry = states[type];
    entry[kJsonKeyVersion] = it->second.version;
    entry[kJsonKeyState] = nlohmann::json::parse(it->second.state);
  }
  out_json = states.dump();
  return VXCORE_OK;
}

VxCoreError ActivityManager::Flush() {
  if (!initialized_ || !activity_db_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  return FlushLocked();
}

VxCoreError ActivityManager::FlushLocked() {
  if (std::this_thread::get_id() != owner_thread_) return VXCORE_ERR_INVALID_STATE;
  if (pending_daily_.empty() && pending_file_.empty() && pending_renames_.empty() &&
      pending_views_.empty()) {
    return VXCORE_OK;
  }

  db::ActivityDb::Batch batch(*db_manager_);
  if (!batch.IsActive()) return VXCORE_ERR_DATABASE;

  for (const auto& entry : pending_daily_) {
    const std::string& date = entry.first;
    const DailyDelta& d = entry.second;
    if ((d.active_ms && !activity_db_->AddFocusTime(date, d.active_ms)) ||
        (d.notes_created && !activity_db_->IncrementDaily(date, "notes_created", d.notes_created)) ||
        (d.notes_read && !activity_db_->IncrementDaily(date, "notes_read", d.notes_read)) ||
        (d.notes_edited && !activity_db_->IncrementDaily(date, "notes_edited", d.notes_edited))) {
      return VXCORE_ERR_DATABASE;
    }
  }

  for (const auto& entry : pending_file_) {
    const std::string& date = std::get<0>(entry.first);
    const std::string& nb = std::get<1>(entry.first);
    const std::string& path = std::get<2>(entry.first);
    std::string clean;
    const std::string file_id = ResolveFileId(nb, path, &clean);
    if (file_id.empty()) continue;  // best-effort: skip unresolved per-file row
    const std::string& display = clean.empty() ? path : clean;
    if (!activity_db_->UpsertFileActivity(date, nb, file_id, display, entry.second.reads,
                                          entry.second.edits)) return VXCORE_ERR_DATABASE;
  }

  for (const auto& rename : pending_renames_) {
    const std::string& nb = std::get<0>(rename);
    const std::string& old_path = std::get<1>(rename);
    const std::string& new_path = std::get<2>(rename);
    std::string clean;
    std::string file_id = ResolveFileId(nb, new_path, &clean);
    if (file_id.empty() && !old_path.empty()) {
      file_id = ResolveFileId(nb, old_path);
    }
    if (!file_id.empty()) {
      const std::string& display = clean.empty() ? new_path : clean;
      if (!activity_db_->UpdateFilePath(nb, file_id, display)) return VXCORE_ERR_DATABASE;
    }
  }

  for (const auto& [key, view] : pending_views_) {
    const auto& [nb, file, type] = key;
    if (!activity_db_->UpsertViewState(nb, file, type, view.version, view.state,
                                       view.updated_utc)) return VXCORE_ERR_DATABASE;
  }
  if (!pending_views_.empty() && !activity_db_->PruneViewStates()) return VXCORE_ERR_DATABASE;
  if (!batch.Commit()) return VXCORE_ERR_DATABASE;

  pending_daily_.clear();
  pending_file_.clear();
  pending_renames_.clear();
  pending_views_.clear();
  return VXCORE_OK;
}

VxCoreError ActivityManager::GetRange(const std::string& from_date, const std::string& to_date,
                                      std::string& out_json) {
  if (!initialized_ || !activity_db_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  const auto error = FlushLocked();
  if (error != VXCORE_OK) return error;
  out_json = activity_db_->GetRange(from_date, to_date);
  return VXCORE_OK;
}

VxCoreError ActivityManager::GetHotFiles(const std::string& from_date, const std::string& to_date,
                                         int limit, std::string& out_json) {
  if (!initialized_ || !activity_db_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  const auto error = FlushLocked();
  if (error != VXCORE_OK) return error;
  out_json = activity_db_->GetHotFiles(from_date, to_date, limit);
  return VXCORE_OK;
}

VxCoreError ActivityManager::GetFileHistory(const std::string& notebook_id,
                                            const std::string& file_id, std::string& out_json) {
  if (!initialized_ || !activity_db_) return VXCORE_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> lock(mutex_);
  const auto error = FlushLocked();
  if (error != VXCORE_OK) return error;
  out_json = activity_db_->GetFileHistory(notebook_id, file_id);
  return VXCORE_OK;
}

std::string ActivityManager::TodayLocalDate() {
  std::time_t t = std::time(nullptr);
  std::tm tm_buf{};
#if defined(_WIN32)
  localtime_s(&tm_buf, &t);
#else
  localtime_r(&t, &tm_buf);
#endif
  char buf[16];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_buf);
  return std::string(buf);
}

std::string ActivityManager::ResolveFileId(const std::string& notebook_id,
                                           const std::string& rel_path, std::string* out_clean) {
  if (out_clean) out_clean->clear();
  if (!notebook_manager_ || notebook_id.empty() || rel_path.empty()) return "";
  // NotebookManager / MetadataStore are not thread-safe: only resolve on the
  // owner thread. Flush() and the query methods (the only callers) run there.
  if (std::this_thread::get_id() != owner_thread_) return "";
  Notebook* notebook = notebook_manager_->GetNotebook(notebook_id);
  if (!notebook) return "";
  MetadataStore* store = notebook->GetMetadataStore();
  if (!store || !store->IsOpen()) return "";

  // Normalize to a notebook-relative path (file.saved may carry an absolute
  // path; file.created is already relative). GetCleanRelativePath handles both.
  const std::string clean = notebook->GetCleanRelativePath(rel_path);
  if (clean.empty()) return "";
  if (out_clean) *out_clean = clean;

  auto rec = store->GetFileByPath(clean);
  if (!rec.has_value()) return "";
  return rec->id;
}

}  // namespace vxcore
