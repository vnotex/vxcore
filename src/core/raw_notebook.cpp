#include "raw_notebook.h"

#include <filesystem>

#include "metadata_store.h"
#include "raw_folder_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace vxcore {

namespace {
const char *kMetaKeyName = "config.name";
const char *kMetaKeyDescription = "config.description";
const char *kMetaKeyAssetsFolder = "config.assetsFolder";
const char *kMetaKeyMetadata = "config.metadata";
const char *kMetaKeyIgnored = "config.ignored";
}  // namespace

RawNotebook::RawNotebook(const std::string &local_data_folder, const std::string &root_folder)
    : Notebook(local_data_folder, root_folder, NotebookType::Raw) {
  folder_manager_ = std::make_unique<RawFolderManager>(this);
}

VxCoreError RawNotebook::Create(const std::string &local_data_folder,
                                const std::string &root_folder,
                                const NotebookConfig *overridden_config,
                                std::unique_ptr<Notebook> &out_notebook) {
  auto notebook = std::unique_ptr<RawNotebook>(new RawNotebook(local_data_folder, root_folder));
  if (overridden_config) {
    notebook->config_ = *overridden_config;
  }
  auto err = notebook->InitOnCreation();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to init raw notebook on creation: root=%s, error=%d",
                     root_folder.c_str(), err);
    return err;
  }
  out_notebook = std::move(notebook);
  return VXCORE_OK;
}

VxCoreError RawNotebook::LoadConfig() {
  if (!metadata_store_ || !metadata_store_->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  auto name = metadata_store_->GetNotebookMetadata(kMetaKeyName);
  auto desc = metadata_store_->GetNotebookMetadata(kMetaKeyDescription);
  auto assets = metadata_store_->GetNotebookMetadata(kMetaKeyAssetsFolder);
  auto meta = metadata_store_->GetNotebookMetadata(kMetaKeyMetadata);
  auto ignored_str = metadata_store_->GetNotebookMetadata(kMetaKeyIgnored);
  // All five entries are written at creation. Never treat a blank or partial
  // database as a raw notebook, or silently discard its ignore policy offline.
  if (headless_ && (!name || !desc || !assets || !meta || !ignored_str)) {
    return VXCORE_ERR_DATABASE;
  }
  if (name) config_.name = std::move(*name);
  if (desc) config_.description = std::move(*desc);
  if (assets) config_.assets_folder = std::move(*assets);

  if (meta.has_value()) {
    try {
      config_.metadata = nlohmann::json::parse(meta.value());
    } catch (const nlohmann::json::exception &) {
      if (headless_) return VXCORE_ERR_DATABASE;
      VXCORE_LOG_WARN("Failed to parse metadata JSON for raw notebook: id=%s", config_.id.c_str());
    }
  }

  if (ignored_str.has_value()) {
    try {
      auto arr = nlohmann::json::parse(ignored_str.value());
      if (arr.is_array()) {
        for (const auto &item : arr) {
          if (item.is_string()) {
            config_.ignored.push_back(item.get<std::string>());
          } else if (headless_) {
            return VXCORE_ERR_DATABASE;
          }
        }
      } else if (headless_) {
        return VXCORE_ERR_DATABASE;
      }
    } catch (const nlohmann::json::exception &) {
      if (headless_) return VXCORE_ERR_DATABASE;
      VXCORE_LOG_WARN("Failed to parse ignored JSON for raw notebook: id=%s", config_.id.c_str());
    }
  }

  return VXCORE_OK;
}

VxCoreError RawNotebook::SaveConfigToDb() {
  if (!metadata_store_ || !metadata_store_->IsOpen()) {
    return VXCORE_ERR_INVALID_STATE;
  }

  if (!metadata_store_->SetNotebookMetadata(kMetaKeyName, config_.name)) {
    return VXCORE_ERR_DATABASE;
  }
  if (!metadata_store_->SetNotebookMetadata(kMetaKeyDescription, config_.description)) {
    return VXCORE_ERR_DATABASE;
  }
  if (!metadata_store_->SetNotebookMetadata(kMetaKeyAssetsFolder, config_.assets_folder)) {
    return VXCORE_ERR_DATABASE;
  }
  if (!metadata_store_->SetNotebookMetadata(kMetaKeyMetadata, config_.metadata.dump())) {
    return VXCORE_ERR_DATABASE;
  }
  if (!metadata_store_->SetNotebookMetadata(kMetaKeyIgnored,
                                            nlohmann::json(config_.ignored).dump())) {
    return VXCORE_ERR_DATABASE;
  }

  return VXCORE_OK;
}

VxCoreError RawNotebook::InitOnCreation() {
  EnsureId();

  try {
    auto localDataPath = PathFromUtf8(GetLocalDataFolder());
    std::filesystem::create_directories(localDataPath);
  } catch (const std::filesystem::filesystem_error &) {
    VXCORE_LOG_ERROR("Failed to create raw notebook meta folders: root=%s", root_folder_.c_str());
    return VXCORE_ERR_IO;
  }

  // Initialize MetadataStore first (needed for DB config writes)
  auto err = InitMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to initialize MetadataStore: root=%s, error=%d", root_folder_.c_str(),
                     err);
    return err;
  }

  // Write config fields to DB
  err = SaveConfigToDb();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to save raw notebook config to DB: root=%s, error=%d",
                     root_folder_.c_str(), err);
    return err;
  }

  return VXCORE_OK;
}

VxCoreError RawNotebook::Open(const std::string &local_data_folder, const std::string &root_folder,
                              const std::string &id, std::unique_ptr<Notebook> &out_notebook,
                              bool headless) {
  auto notebook = std::unique_ptr<RawNotebook>(new RawNotebook(local_data_folder, root_folder));
  notebook->config_.id = id;
  notebook->headless_ = headless;

  // Initialize MetadataStore first (needed to read config from DB)
  auto err = notebook->InitMetadataStore();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to initialize MetadataStore on open: root=%s, id=%s, error=%d",
                     root_folder.c_str(), id.c_str(), err);
    return err;
  }

  // Read config from DB
  err = notebook->LoadConfig();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to load raw notebook config from DB: root=%s, id=%s, error=%d",
                     root_folder.c_str(), id.c_str(), err);
    return err;
  }
  err = notebook->GetFolderManager()->RecoverOfflineChange();
  if (err != VXCORE_OK) return err;

  // Desktop recovery files can contain unsaved editor text. Exclude them from
  // headless reconciliation and search without changing the persisted policy.
  if (headless) notebook->config_.ignored.emplace_back("*.vswp");

  out_notebook = std::move(notebook);
  return VXCORE_OK;
}

std::string RawNotebook::GetMetadataFolder() const { return GetLocalDataFolder(); }

std::string RawNotebook::GetConfigPath() const { return ""; }

VxCoreError RawNotebook::UpdateConfig(const NotebookConfig &config) {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  assert(config_.id == config.id);
  config_ = config;
  return SaveConfigToDb();
}

VxCoreError RawNotebook::RebuildCache() {
  // Raw notebooks don't have vx.json config files to sync from.
  // Metadata is stored only in the database.
  return VXCORE_OK;
}

std::string RawNotebook::GetRecycleBinPath() const {
  // Raw notebooks do not support recycle bin
  return "";
}

VxCoreError RawNotebook::EmptyRecycleBin() {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  // Raw notebooks do not support recycle bin
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawNotebook::CreateTag(const std::string &tag_name, const std::string &parent_tag) {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  (void)tag_name;
  (void)parent_tag;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawNotebook::CreateTagPath(const std::string &tag_path) {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  (void)tag_path;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawNotebook::DeleteTag(const std::string &tag_name) {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  (void)tag_name;
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawNotebook::MoveTag(const std::string &tag_name, const std::string &parent_tag) {
  if (IsReadOnly()) {
    return VXCORE_ERR_READ_ONLY;
  }

  (void)tag_name;
  (void)parent_tag;
  return VXCORE_ERR_UNSUPPORTED;
}

const std::vector<TagNode> &RawNotebook::GetTags() const {
  static const std::vector<TagNode> empty;
  return empty;
}

VxCoreError RawNotebook::FindFilesByTags(const std::vector<std::string> &tags, bool use_and,
                                         std::vector<StoreTagQueryResult> &out_results) {
  (void)tags;
  (void)use_and;
  out_results.clear();
  return VXCORE_ERR_UNSUPPORTED;
}

VxCoreError RawNotebook::CountFilesByTag(std::vector<std::pair<std::string, int>> &out_counts) {
  out_counts.clear();
  return VXCORE_ERR_UNSUPPORTED;
}

}  // namespace vxcore
