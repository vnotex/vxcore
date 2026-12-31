#include "folder_manager.h"

#include <vxcore/notebook_json_keys.h>

#include <filesystem>
#include <optional>
#include <string_view>

#include "core/bundled_folder_manager.h"
#include "core/event_manager.h"
#include "core/metadata_store.h"
#include "sync/webdav/webdav_state.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace vxcore {

// Only the local profile owns the intent. A downloaded notebook must never
// supply recovery instructions for a raw filesystem tree.
std::filesystem::path Notebook::OfflineChangePath() const {
  return PathFromUtf8(GetLocalDataFolder()).parent_path() /
         (".offline-" + webdav::HashBytes(GetId()) + ".txn");
}

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using webdav::Check;
using webdav::Require;
constexpr auto kPrivate = FileAccess::kPrivate;
constexpr auto kIntentRecovery = VXCORE_ERR_INTENT_RECOVERY_REQUIRED;
constexpr size_t kChangeLimit = 1024 * 1024;
constexpr const char *kComments = ".comments.json";

// Only a private note writer's hidden sibling can be retired on interrupted
// create. Never accept a user's similarly named recovery file as staging.
bool IsNoteStage(std::string_view name) {
  constexpr std::string_view prefix = ".vnote-offline-";
  if (name.substr(0, prefix.size()) != prefix) return false;
  const auto dash = name.find_first_not_of("0123456789", prefix.size());
  if (dash == name.npos || dash == prefix.size() || name[dash] != '-') return false;
  const auto dot = name.find_first_not_of("0123456789", dash + 1);
  return dot != name.npos && dot != dash + 1 && name.substr(dot) == ".vswp";
}

Json ObjectId(const FileIdentity &id) { return Json::array({id.device, id.low, id.high}); }

Json ObjectId(const fs::path &path, bool directory = false) {
  FileIdentity id;
  Check(GetFileIdentity(path, id, kPrivate));
  Require(id.directory == directory && (directory || id.links == 1));
  return ObjectId(id);
}

Json FileImage(const fs::path &path) {
  return Json::array({ObjectId(path), webdav::HashFile(path, nullptr, kPrivate)});
}

Json RawRecord(const StoreFileRecord &file) {
  return {{"id", file.id},
          {"folder", file.folder_id},
          {"created", file.created_utc},
          {"modified", file.modified_utc},
          {"metadata", webdav::HashBytes(file.metadata)}};
}

bool ChangeName(const std::string &name) {
  return IsSingleName(name) && name.front() != '.' && name.back() != '.' && name.back() != ' ' &&
         name.find_first_of(":\0", 0, 2) == std::string::npos;
}

// A case-only rename may make both spellings resolve to the very same file.
// Inspect the actual directory entry in that case, never infer publication from
// a case-folded lookup or choose between two distinct occupied names.
bool AtDestination(const fs::path &from, const fs::path &to, const Json &image) {
  bool before = !from.empty() && private_io::Exists(from);
  bool after = private_io::Exists(to);
  if (before && after) {
    Require(NormalizePathForComparison(PathToUtf8(from.filename())) ==
                NormalizePathForComparison(PathToUtf8(to.filename())) &&
            ObjectId(from) == ObjectId(to));
    before = after = false;
    for (const auto &entry : fs::directory_iterator(to.parent_path())) {
      const auto name = entry.path().filename();
      if (name == from.filename()) before = true;
      if (name == to.filename()) after = true;
    }
  }
  if (image.is_null()) {
    Require(!before && !after);
    return false;
  }
  Require(before != after && FileImage(after ? to : from) == image);
  return after;
}

struct StoreTransaction {
  MetadataStore *store;
  ~StoreTransaction() {
    if (store) store->RollbackTransaction();
  }
};

struct OfflineChange {
  explicit OfflineChange(Notebook &notebook) : book(notebook), path(book.OfflineChangePath()) {}

  Notebook &book;
  const fs::path path;
  FileIdentity owner;
  Json plan;
  std::string bytes;
  fs::path old_comments, new_comments;

  Json Binding(const fs::path &parent) const {
    return Json::array(
        {1, book.GetId(), book.GetTypeStr(),
         webdav::HashBytes(NormalizePathForComparison(CleanPath(book.GetRootFolder()))),
         ObjectId(PathFromUtf8(book.GetRootFolder()), true), ObjectId(parent, true)});
  }

  void CommentPaths(const fs::path &parent, const std::string &old_name, const std::string &name) {
    if (!old_name.empty()) old_comments = parent / PathFromUtf8(old_name + kComments);
    new_comments = parent / PathFromUtf8(name + kComments);
  }

  // The SQLite update is staged but not committed. Keep the original object and
  // its byte fingerprint, never a source path alone, as recovery authority.
  void Prepare(const fs::path &destination, const std::string &folder, const std::string &old_name,
               const StoreFileRecord &file, const FileIdentity &source,
               const AtomicFileWriter *create, const fs::path *config, const std::string *before,
               const std::string *after) {
    const auto parent = destination.parent_path();
    plan = {{"binding", Binding(parent)},
            {"folder", folder},
            {"old", old_name},
            {"name", file.name},
            {"id", file.id},
            {"folderId", file.folder_id},
            {"created", file.created_utc},
            {"modified", file.modified_utc}};
    if (create) {
      plan["stage"] = PathToUtf8(create->StagedPath().filename());
      plan["note"] = Json::array({ObjectId(create->StagedIdentity()), webdav::HashBytes({})});
    } else {
      const auto original = parent / PathFromUtf8(old_name);
      plan["note"] = FileImage(original);
      Require(plan.at("note").at(0) == ObjectId(source), VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    }
    if (config) {
      plan["index"] = ObjectId(*config);
      plan["before"] = webdav::HashBytes(*before);
      plan["after"] = webdav::HashBytes(*after);
    } else {
      plan["database"] = ObjectId(PathFromUtf8(book.GetLocalDataFolder()) / "metadata.db");
      plan["record"] = RawRecord(file);
      CommentPaths(parent, old_name, file.name);
      const bool comments = !create && private_io::Exists(old_comments);
      plan["comments"] = comments ? FileImage(old_comments) : Json(nullptr);
      if (private_io::Exists(new_comments)) {
        Require(comments &&
                    NormalizePathForComparison(old_name) == NormalizePathForComparison(file.name) &&
                    ObjectId(old_comments) == ObjectId(new_comments),
                VXCORE_ERR_ALREADY_EXISTS);
      }
      // A raw sidecar can itself have been discovered as a file. Move that row
      // with the note, without manufacturing a row for an unindexed sidecar.
      plan["commentRecord"] = nullptr;
      if (comments) {
        auto *store = book.GetMetadataStore();
        const auto target = ConcatenatePaths(folder, file.name + kComments);
        Require(!store->GetFileByPath(target), VXCORE_ERR_ALREADY_EXISTS);
        const auto previous = store->GetFileByPath(ConcatenatePaths(folder, old_name + kComments));
        if (previous) {
          plan["commentRecord"] = RawRecord(*previous);
          Require(store->UpdateFile(previous->id, file.name + kComments, previous->modified_utc,
                                    previous->metadata) &&
                      store->GetNodePathById(previous->id) == target,
                  VXCORE_ERR_DATABASE);
        }
      }
    }
    plan["checksum"] = webdav::HashBytes(plan.dump());
    bytes = plan.dump();
    Require(bytes.size() <= kChangeLimit, VXCORE_ERR_UNSUPPORTED);
    private_io::MakeDirectory(path.parent_path());
    Check(FlushDirectory(path.parent_path().parent_path(), kPrivate));
    AtomicFileWriter journal(path, kPrivate);
    Check(journal.Open());
    Check(journal.Write(bytes.data(), bytes.size()));
    Check(journal.CommitNoReplace(&owner));
    VXCORE_LOG_DEBUG("Offline change: intent published");
    // Do not install the note if the recovery record was displaced during publication.
    CheckOwner();
  }

  void CheckOwner() const {
    FileIdentity current;
    Check(GetFileIdentity(path, current, kPrivate));
    Require(owner.SameObject(current) && current.links == 1);
  }

  void Clear() const {
    CheckOwner();
    Require(webdav::ReadBytes(path, kChangeLimit, kPrivate) == bytes);
    Require(private_io::Remove(path));
    Check(FlushDirectory(path.parent_path(), kPrivate));
  }

  void MoveComments() const {
    if (new_comments.empty() || AtDestination(old_comments, new_comments, plan.at("comments")) ||
        plan.at("comments").is_null())
      return;
    Check(RenameNoReplace(old_comments, new_comments, kPrivate));
    Check(FlushDirectory(new_comments.parent_path(), kPrivate));
  }

  void RecoverRaw(const fs::path &directory, const std::string &folder, const std::string &old_name,
                  const std::string &name, bool published) {
    Require(plan.at("database") ==
            ObjectId(PathFromUtf8(book.GetLocalDataFolder()) / "metadata.db"));
    CommentPaths(directory, old_name, name);
    const bool moved = AtDestination(old_comments, new_comments, plan.at("comments"));
    auto *store = book.GetMetadataStore();
    Require(store->BeginTransaction());
    StoreTransaction transaction{store};
    const auto target = ConcatenatePaths(folder, name);
    const auto source = ConcatenatePaths(folder, old_name);
    const auto id = plan.at("id").get<std::string>();
    const auto current = store->GetFileByPath(target);
    const bool committed = current.has_value();
    Require((!committed || published) && (!moved || committed));
    const auto previous =
        old_name.empty() ? std::optional<StoreFileRecord>() : store->GetFileByPath(source);
    Require(!previous || !committed);
    if (committed || !old_name.empty()) {
      const auto &record = committed ? current : previous;
      Require(record && record->id == id && RawRecord(*record) == plan.at("record") &&
              store->GetNodePathById(id) == (committed ? target : source));
    } else {
      Require(store->GetNodePathById(id).empty());
    }
    if (!plan.at("comments").is_null()) {
      const auto old_record = store->GetFileByPath(source + kComments);
      const auto new_record = store->GetFileByPath(target + kComments);
      Require(!(committed ? old_record : new_record));
      const auto &record = committed ? new_record : old_record;
      Require((record ? RawRecord(*record) : Json(nullptr)) == plan.at("commentRecord"));
      if (published && !committed && record) {
        Require(store->UpdateFile(record->id, name + kComments, record->modified_utc,
                                  record->metadata) &&
                store->GetNodePathById(record->id) == target + kComments);
      }
    }
    if (published && !committed) {
      if (previous) {
        Require(store->UpdateFile(id, name, previous->modified_utc, previous->metadata));
      } else {
        StoreFileRecord file;
        file.id = id;
        file.folder_id = plan.at("folderId").get<std::string>();
        file.name = name;
        file.created_utc = plan.at("created").get<int64_t>();
        file.modified_utc = plan.at("modified").get<int64_t>();
        file.metadata = "{}";
        Require(RawRecord(file) == plan.at("record"));
        Check(store->InsertFile(file));
      }
      Require(store->GetNodePathById(id) == target);
    }
    Require(store->CommitTransaction());
    transaction.store = nullptr;
    if (published && !moved) MoveComments();
  }

  void RecoverBundled(const std::string &folder, const std::string &old_name,
                      const std::string &name, bool published) const {
    auto *folders = static_cast<BundledFolderManager *>(book.GetFolderManager());
    const auto index = PathFromUtf8(folders->TransferGetConfigPath(folder));
    const auto object = ObjectId(index);
    const auto hash = webdav::HashFile(index, nullptr, kPrivate);
    const auto id = plan.at("id").get<std::string>();
    if (hash != plan.at("after")) {
      Require(object == plan.at("index") && hash == plan.at("before"));
      if (!published) return;
      // Replay only the exact JSON delta whose pre- and post-images were
      // fingerprinted. Unknown fields and sibling ordering stay intact.
      auto config = Json::parse(webdav::ReadBytes(index, private_io::FileSize(index), kPrivate));
      Require(config.at(kJsonKeyId) == plan.at("folderId"));
      auto &files = config[kJsonKeyFiles];
      if (old_name.empty()) {
        FileRecord file;
        file.id = id;
        file.name = name;
        file.created_utc = plan.at("created").get<int64_t>();
        file.modified_utc = plan.at("modified").get<int64_t>();
        file.metadata = Json::object();
        files.push_back(file.ToJson());
      } else {
        for (auto &entry : files) {
          if (entry.at(kJsonKeyId) != id) continue;
          Require(entry.at(kJsonKeyName) == old_name);
          entry[kJsonKeyName] = name;
          entry[kJsonKeyModifiedUtc] = plan.at("modified");
          break;
        }
      }
      config[kJsonKeyModifiedUtc] = plan.at("modified");
      const auto after = config.dump(2);
      Require(webdav::HashBytes(after) == plan.at("after") && ObjectId(index) == object &&
              webdav::HashFile(index, nullptr, kPrivate) == hash);
      Check(WriteFileAtomic(index, after, kPrivate));
    }
    Require(published);
    Check(folders->ReloadFolderFromDisk(folder));
    Require(book.GetMetadataStore()->GetNodePathById(id) == ConcatenatePaths(folder, name));
  }

  void Recover() {
    Check(GetFileIdentity(path, owner, kPrivate));
    Require(!owner.directory && owner.links == 1);
    bytes = webdav::ReadBytes(path, kChangeLimit, kPrivate);
    plan = Json::parse(bytes);
    const auto checksum = plan.at("checksum").get<std::string>();
    plan.erase("checksum");
    Require(checksum == webdav::HashBytes(plan.dump()));
    const auto folder = plan.at("folder").get<std::string>();
    const auto old_name = plan.at("old").get<std::string>();
    const auto name = plan.at("name").get<std::string>();
    const auto relative = PathFromUtf8(folder);
    Require(ChangeName(name) && (old_name.empty() || ChangeName(old_name)) && name != old_name &&
            !relative.has_root_path() && folder == CleanFsPath(relative));
    auto directory = PathFromUtf8(book.GetRootFolder());
    if (folder != ".") {
      for (const auto &part : relative) Require(ChangeName(PathToUtf8(part)));
      directory /= relative;
    }
    Require(plan.at("binding") == Binding(directory));
    const auto destination = directory / PathFromUtf8(name);
    fs::path source;
    if (old_name.empty()) {
      const auto stage = plan.at("stage").get<std::string>();
      Require(IsNoteStage(stage));
      source = directory / PathFromUtf8(stage);
    } else {
      source = directory / PathFromUtf8(old_name);
    }
    // A completed rollback can leave neither the create sibling nor the note.
    const bool rolled_back =
        old_name.empty() && !private_io::Exists(source) && !private_io::Exists(destination);
    const bool published = !rolled_back && AtDestination(source, destination, plan.at("note"));
    if (book.GetType() == NotebookType::Raw)
      RecoverRaw(directory, folder, old_name, name, published);
    else
      RecoverBundled(folder, old_name, name, published);
    if (!published && !rolled_back && old_name.empty()) {
      Require(private_io::FileSize(source) == 0 && FileImage(source) == plan.at("note"));
      Require(private_io::Remove(source));
    }
    Check(FlushDirectory(directory, kPrivate));
    Clear();
  }
};
}  // namespace

VxCoreError FolderManager::RecoverOfflineChange() {
  // Legacy desktop IDs need not be eligible for an offline registration. Do
  // not use an ineligible ID as a path component to locate a private journal.
  const auto &id = notebook_->GetId();
  if (!IsSingleName(id) || id == "." || id == ".." ||
      id.find_first_of(":\0", 0, 2) != std::string::npos)
    return VXCORE_OK;
  try {
    OfflineChange change(*notebook_);
    std::error_code ec;
    if (std::filesystem::symlink_status(change.path, ec).type() ==
        std::filesystem::file_type::not_found)
      return VXCORE_OK;
    if (notebook_->IsHeadless()) return kIntentRecovery;
    change.Recover();
    return VXCORE_OK;
  } catch (const webdav::Failure &) {
    return kIntentRecovery;
  } catch (const std::exception &) {
    return kIntentRecovery;
  }
}

void FolderManager::EmitEvent(const char *event_name, const nlohmann::json &data) {
  if (event_manager_) {
    event_manager_->Emit(event_name, data);
  } else {
    VXCORE_LOG_WARN(
        "FolderManager::EmitEvent: event_manager_ is NULL, dropping event=%s "
        "(notebook_id will not be marked dirty for auto-sync)",
        event_name);
  }
}

VxCoreError FolderManager::CheckFileChange(const std::string &folder, const std::string &old_name,
                                           const std::string &name) const {
  if (OfflineChangePending()) return kIntentRecovery;
  const auto error = notebook_->CheckFileWrite(
      old_name.empty() ? std::string() : ConcatenatePaths(folder, old_name),
      ConcatenatePaths(folder, name));
  if (error != VXCORE_OK) return error;
  const auto valid_name = [](const std::string &value) {
    return IsSingleName(value) && value != "." && value != ".." &&
           value.find_first_of(":\0", 0, 2) == std::string::npos && value.back() != '.' &&
           value.back() != ' ';
  };
  if (!valid_name(name) || (!old_name.empty() && !valid_name(old_name)) || folder.empty() ||
      PathFromUtf8(folder).has_root_path() || folder == ".." || folder.rfind("../", 0) == 0)
    return VXCORE_ERR_INVALID_PARAM;
  if (name == old_name) return VXCORE_ERR_ALREADY_EXISTS;

  // Never create a sibling temporary file through a redirected parent. Headless
  // notebooks additionally require the complete physical path to be ordinary.
  auto directory = PathFromUtf8(notebook_->GetRootFolder());
  if (notebook_->IsHeadless()) {
    if (folder != ".") directory /= PathFromUtf8(folder);
    return CheckReparsePoint(PathToUtf8(directory), FileAccess::kPrivate) == ReparseState::kNo
               ? VXCORE_OK
               : VXCORE_ERR_IO;
  }
  if (CheckReparsePoint(PathToUtf8(directory)) != ReparseState::kNo) return VXCORE_ERR_IO;
  if (folder != ".") {
    for (const auto &part : PathFromUtf8(folder)) {
      directory /= part;
      if (CheckReparsePoint(PathToUtf8(directory)) != ReparseState::kNo) return VXCORE_ERR_IO;
    }
  }
  return VXCORE_OK;
}

VxCoreError FolderManager::CommitFileChange(const std::string &folder, const std::string &old_name,
                                            const StoreFileRecord &file,
                                            const FolderConfigChange *config) {
  namespace fs = std::filesystem;
  const bool create = old_name.empty();
  const auto access = notebook_->IsHeadless() ? FileAccess::kPrivate : FileAccess::kDefault;
  const auto target = ConcatenatePaths(folder, file.name);
  const auto destination = PathFromUtf8(notebook_->GetAbsolutePath(target));
  const auto directory = destination.parent_path();
  const auto source = create ? fs::path() : directory / PathFromUtf8(old_name);
  std::error_code ec;
  const auto occupied = [&]() { return fs::exists(fs::symlink_status(destination, ec)); };
  if (occupied()) {
    // A Windows case-only rename can address the source itself. The OS still
    // performs a non-replacing move on case-sensitive directories.
    if (create || NormalizePathForComparison(old_name) != NormalizePathForComparison(file.name))
      return VXCORE_ERR_ALREADY_EXISTS;
  } else if (ec && ec != std::errc::no_such_file_or_directory) {
    return VXCORE_ERR_IO;
  }

  auto *store = notebook_->GetMetadataStore();
  if (!store || file.id.empty() || file.folder_id.empty()) return VXCORE_ERR_DATABASE;
  FileIdentity owned;
  bool has_owned_identity = false;
  if (!create) {
    const auto probe = ProbeFileIdentity(source, access);
    if (probe.status == FileIdentityProbeStatus::kOk) {
      if (probe.identity.directory || probe.identity.links != 1) return VXCORE_ERR_IO;
      if (probe.rename_stable) {
        owned = probe.identity;
        has_owned_identity = true;
      }
    } else if (probe.status == FileIdentityProbeStatus::kUnavailable) {
      if (probe.directory || probe.links > 1) return VXCORE_ERR_IO;
      has_owned_identity = false;
    } else {
      return probe.error;
    }
    if (store->GetNodePathById(file.id) != ConcatenatePaths(folder, old_name))
      return VXCORE_ERR_FILE_CHANGED_OUTSIDE;
  }
  // SQLite enforces UUID uniqueness but not sibling-name uniqueness. A stale
  // record must not acquire a second identity for the same path.
  if (store->GetFileByPath(target)) return VXCORE_ERR_ALREADY_EXISTS;
  if (!store->BeginTransaction()) return VXCORE_ERR_DATABASE;
  StoreTransaction transaction{store};
  auto error = create ? store->InsertFile(file)
               : store->UpdateFile(file.id, file.name, file.modified_utc, file.metadata)
                   ? VXCORE_OK
                   : VXCORE_ERR_DATABASE;
  if (error != VXCORE_OK) return error;
  if (store->GetNodePathById(file.id) != target) return VXCORE_ERR_DATABASE;

  // Strong ownership verification: required before any destructive rollback
  // (remove or reverse-rename). Never deletes or moves a file without identity proof.
  const auto owns_destination = [&]() {
    if (!has_owned_identity) return false;
    FileIdentity actual;
    return GetFileIdentity(destination, actual, access) == VXCORE_OK && owned.SameObject(actual) &&
           actual.links == 1 && (!create || (fs::file_size(destination, ec) == 0 && !ec));
  };
  // Post-publication verification before committing metadata: uses strict
  // ownership whenever identity is available, and falls back to ordinary entry
  // validation only when Windows FileAccess::kDefault confirmed kUnavailable.
  const auto verify_published_destination = [&]() {
    if (has_owned_identity) return owns_destination();
    if (access != FileAccess::kDefault) return false;
    const auto probe = ProbeFileIdentity(destination, access);
    return probe.status != FileIdentityProbeStatus::kError && !probe.directory &&
           (probe.status == FileIdentityProbeStatus::kOk ? probe.links == 1 : probe.links <= 1) &&
           (!create || (fs::file_size(destination, ec) == 0 && !ec));
  };
  const auto matches_config = [&](const std::string &expected) {
    const auto probe = ProbeFileIdentity(config->path, access);
    if (probe.status == FileIdentityProbeStatus::kError || probe.directory ||
        (probe.status == FileIdentityProbeStatus::kOk ? probe.links != 1 : probe.links > 1)) {
      return false;
    }
    std::string bytes;
    return ReadFileHead(config->path, expected.size() + 1, bytes) == VXCORE_OK && bytes == expected;
  };
  std::optional<AtomicFileWriter> writer;
  if (create) {
    writer.emplace(destination, access);
    error =
        notebook_->IsHeadless() ? writer->Open(AtomicFileWriter::Staging::Note) : writer->Open();
    if (error != VXCORE_OK) return error;
  }
  std::optional<OfflineChange> change;
  if (notebook_->IsHeadless()) {
    try {
      change.emplace(*notebook_);
      change->Prepare(destination, folder, old_name, file, owned, create ? &*writer : nullptr,
                      config ? &config->path : nullptr, config ? &config->before : nullptr,
                      config ? &config->after : nullptr);
      offline_change_pending_ = true;
    } catch (const webdav::Failure &failure) {
      // CommitNoReplace may have installed the journal before a failed directory flush.
      // Neither the create nor the rename has been published at this point.
      offline_change_pending_ = change && change->owner.device != 0;
      return offline_change_pending_ ? kIntentRecovery : failure.error;
    } catch (const std::filesystem::filesystem_error &) {
      return VXCORE_ERR_IO;
    }
  }
  const auto finish = [&](VxCoreError result) {
    if (change) {
      // Error paths reach cleanup only before publication or after a clean rollback.
      const auto recovery =
          result == VXCORE_OK ? VXCORE_ERR_MUTATION_RECOVERY_REQUIRED : kIntentRecovery;
      try {
        change->Clear();
        offline_change_pending_ = false;
      } catch (const webdav::Failure &) {
        return recovery;
      } catch (const std::exception &) {
        return recovery;
      }
    }
    return result;
  };
  if (create) {
    bool published = false;
    error = writer->CommitNoReplace(&owned, &published);
    if (!published) return finish(occupied() ? VXCORE_ERR_ALREADY_EXISTS : error);
    has_owned_identity = owned.device != 0;
  } else {
    error = RenameNoReplace(source, destination, access);
    if (error != VXCORE_OK) return finish(occupied() ? VXCORE_ERR_ALREADY_EXISTS : error);
    error = FlushDirectory(directory, access);
  }

  // After publication an error is a clean failure only if every owned change
  // can be undone. Never delete a replacement file, a new editor's bytes, or
  // another writer's index. No speculative cache state or events escape here.
  bool config_published = false;
  try {
    if (!verify_published_destination()) return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
    if (change) VXCORE_LOG_DEBUG("Offline change: content published");
    if (error == VXCORE_OK && config) {
      const bool unchanged = matches_config(config->before) &&
                             (!change || ObjectId(config->path) == change->plan.at("index"));
      error = unchanged ? WriteFileAtomic(config->path, config->after, access)
                        : VXCORE_ERR_FILE_CHANGED_OUTSIDE;
      // A private atomic write can fail while flushing an already installed
      // config. Leave both sides for recovery rather than undoing just the note.
      if (change && error != VXCORE_OK && !matches_config(config->before))
        return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
      if (error == VXCORE_OK) {
        config_published = true;
        if (!change) error = FlushDirectory(config->path.parent_path());
      }
    }
    if (error == VXCORE_OK) {
      if (store->CommitTransaction()) {
        transaction.store = nullptr;
        if (change) {
          VXCORE_LOG_DEBUG("Offline change: metadata committed");
          change->MoveComments();
        }
        return finish(VXCORE_OK);
      }
      error = VXCORE_ERR_DATABASE;
    }
    transaction.store = nullptr;
    if (!store->RollbackTransaction() || !owns_destination())
      return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
    if (config_published) {
      if (change) return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
      if (!matches_config(config->after) ||
          WriteFileAtomic(config->path, config->before) != VXCORE_OK ||
          FlushDirectory(config->path.parent_path()) != VXCORE_OK || !owns_destination())
        return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
    }
    const bool restored = create ? fs::remove(destination, ec)
                                 : RenameNoReplace(destination, source, access) == VXCORE_OK;
    if (!restored) return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
    if (FlushDirectory(directory, access) != VXCORE_OK)
      return change ? kIntentRecovery : VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
    return finish(error);
  } catch (const webdav::Failure &) {
    return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  } catch (const std::exception &) {
    return VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  }
}

VxCoreError FolderManager::MoveToRecycleBin(const std::filesystem::path &source_path) {
  try {
    if (!std::filesystem::exists(source_path)) {
      return VXCORE_ERR_NOT_FOUND;
    }

    if (std::filesystem::is_directory(source_path)) {
      std::filesystem::remove_all(source_path);
    } else {
      std::filesystem::remove(source_path);
    }

    return VXCORE_OK;
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError FolderManager::CreateFolderPath(const std::string &folder_path,
                                            std::string &out_folder_id) {
  if (folder_path.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::vector<std::string> path_components = SplitPathComponents(folder_path);
  if (path_components.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::string current_parent = ".";
  std::string folder_id;

  for (size_t i = 0; i < path_components.size(); ++i) {
    const std::string &folder_name = path_components[i];
    if (folder_name.empty()) {
      return VXCORE_ERR_INVALID_PARAM;
    }

    std::string component_path = ConcatenatePaths(current_parent, folder_name);

    // Check if this component already exists.
    std::string config_json;
    VxCoreError err = GetFolderConfig(component_path, config_json);
    if (err == VXCORE_OK) {
      // Folder exists — extract its ID from config JSON.
      auto j = nlohmann::json::parse(config_json);
      folder_id = j.value("id", std::string());
    } else if (err == VXCORE_ERR_NOT_FOUND) {
      // Folder does not exist — create it.
      err = CreateFolder(current_parent, folder_name, folder_id);
      if (err != VXCORE_OK) {
        return err;
      }
    } else {
      // Unexpected error — propagate.
      return err;
    }

    current_parent = component_path;
  }

  out_folder_id = folder_id;
  return VXCORE_OK;
}

std::string FolderManager::GetPublicAssetsFolder(const std::string &file_path) const {
  const NotebookConfig &config = notebook_->GetConfig();
  const std::string &assets_folder = config.assets_folder;

  // If absolute path, return as-is
  if (!IsRelativePath(assets_folder)) {
    return CleanPath(assets_folder);
  }

  // Get parent folder of the file
  auto [parent_path, _] = SplitPath(file_path);
  std::string abs_parent = notebook_->GetAbsolutePath(parent_path);

  // Resolve relative to file's parent folder
  return CleanFsPath(PathFromUtf8(abs_parent) / PathFromUtf8(assets_folder));
}

std::string FolderManager::GetAssetsFolder(const std::string &file_path) {
  // Get file's UUID
  const FileRecord *record = nullptr;
  VxCoreError err = GetFileInfo(file_path, &record);
  if (err != VXCORE_OK || !record) {
    return "";
  }

  std::string public_folder = GetPublicAssetsFolder(file_path);
  return ConcatenatePaths(public_folder, record->id);
}

VxCoreError FolderManager::GetAvailableName(const std::string &folder_path,
                                            const std::string &new_name,
                                            std::string &out_available_name) {
  if (new_name.empty()) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  namespace fs = std::filesystem;

  const std::string clean_folder_path = GetCleanRelativePath(folder_path);
  std::string abs_folder_path = notebook_->GetAbsolutePath(clean_folder_path);
  fs::path folder_fs_path = PathFromUtf8(abs_folder_path);

  // Check if the original name is available
  fs::path dest_path = folder_fs_path / PathFromUtf8(new_name);
  if (!fs::exists(dest_path)) {
    out_available_name = new_name;
    return VXCORE_OK;
  }

  // Extract base name and extension
  std::string base_name = new_name;
  std::string extension;
  size_t dot_pos = new_name.find_last_of('.');
  if (dot_pos != std::string::npos && dot_pos > 0) {
    base_name = new_name.substr(0, dot_pos);
    extension = new_name.substr(dot_pos);
  }

  // Try _1, _2, _3, etc. until we find an available name
  int suffix = 1;
  while (true) {
    std::string candidate = base_name + "_" + std::to_string(suffix) + extension;
    dest_path = folder_fs_path / PathFromUtf8(candidate);
    if (!fs::exists(dest_path)) {
      out_available_name = candidate;
      return VXCORE_OK;
    }
    ++suffix;
    if (suffix > 10000) {
      // Safety limit to prevent infinite loop
      return VXCORE_ERR_UNKNOWN;
    }
  }
}

}  // namespace vxcore
