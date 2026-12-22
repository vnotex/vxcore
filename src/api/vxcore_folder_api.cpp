#include <cstdlib>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <utility>

#include "api/api_utils.h"
#include "core/bundled_folder_manager.h"
#include "core/context.h"
#include "core/folder.h"
#include "core/folder_manager.h"
#include "core/metadata_store.h"
#include "core/notebook.h"
#include "core/notebook_manager.h"
#include "utils/file_utils.h"
#include "vxcore/notebook_json_keys.h"
#include "vxcore/vxcore.h"

VXCORE_API VxCoreError vxcore_folder_create(VxCoreContextHandle context, const char *notebook_id,
                                            const char *parent_path, const char *folder_name,
                                            char **out_folder_id) {
  if (!context || !notebook_id || !folder_name || !out_folder_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string folder_id;
    std::string parent = parent_path ? parent_path : ".";

    VxCoreError error = folder_manager->CreateFolder(parent, folder_name, folder_id);
    if (error != VXCORE_OK) {
      return error;
    }

    *out_folder_id = vxcore_strdup(folder_id.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_create_path(VxCoreContextHandle context,
                                                 const char *notebook_id, const char *folder_path,
                                                 char **out_folder_id) {
  if (!context || !notebook_id || !folder_path || !out_folder_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    std::string folder_id;
    VxCoreError error = notebook->GetFolderManager()->CreateFolderPath(folder_path, folder_id);
    if (error != VXCORE_OK) {
      return error;
    }

    *out_folder_id = vxcore_strdup(folder_id.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_create(VxCoreContextHandle context, const char *notebook_id,
                                          const char *folder_path, const char *file_name,
                                          char **out_file_id) {
  if (out_file_id) *out_file_id = nullptr;
  if (!context || !notebook_id || !folder_path || !file_name || !out_file_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  ctx->last_error.clear();

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    std::string file_id;

    VxCoreError error = folder_manager->CreateFile(folder_path, file_name, file_id);
    if (error != VXCORE_OK) {
      ctx->last_error = vxcore_error_message(error);
      return error;
    }

    *out_file_id = vxcore_strdup(file_id.c_str());
    return *out_file_id ? VXCORE_OK : VXCORE_ERR_MUTATION_RECOVERY_REQUIRED;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_update_tags(VxCoreContextHandle context, const char *notebook_id,
                                               const char *file_path, const char *tags_json) {
  if (!context || !notebook_id || !file_path || !tags_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->UpdateFileTags(file_path, tags_json);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_update_attachments(VxCoreContextHandle context,
                                                      const char *notebook_id,
                                                      const char *file_path,
                                                      const char *attachments_json) {
  if (!context || !notebook_id || !file_path || !attachments_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->UpdateFileAttachments(file_path, attachments_json);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_add_attachment(VxCoreContextHandle context,
                                                  const char *notebook_id, const char *file_path,
                                                  const char *attachment) {
  if (!context || !notebook_id || !file_path || !attachment) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->AddFileAttachment(file_path, attachment);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_delete_attachment(VxCoreContextHandle context,
                                                     const char *notebook_id, const char *file_path,
                                                     const char *attachment) {
  if (!context || !notebook_id || !file_path || !attachment) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->DeleteFileAttachment(file_path, attachment);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_tag(VxCoreContextHandle context, const char *notebook_id,
                                       const char *file_path, const char *tag_name) {
  if (!context || !notebook_id || !file_path || !tag_name) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->TagFile(file_path, tag_name);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_untag(VxCoreContextHandle context, const char *notebook_id,
                                         const char *file_path, const char *tag_name) {
  if (!context || !notebook_id || !file_path || !tag_name) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }
    return folder_manager->UntagFile(file_path, tag_name);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

namespace {

struct FolderListingData {
  vxcore::FolderManager::FolderContents contents;
  std::vector<uint8_t> file_exists;
  std::vector<uint8_t> folder_exists;
  bool exists_known = false;
};

VxCoreError AcquireFolderListing(vxcore::VxCoreContext *ctx, const char *notebook_id,
                                 const char *folder_path, FolderListingData &out) {
  auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
  if (!notebook) {
    ctx->last_error = "Notebook not found";
    return VXCORE_ERR_NOT_FOUND;
  }
  auto *manager = notebook->GetFolderManager();
  if (!manager) {
    ctx->last_error = "FolderManager not available";
    return VXCORE_ERR_INVALID_STATE;
  }
  const std::string path = folder_path ? folder_path : ".";
  const auto error = manager->ListFolderContents(path, true, out.contents);
  if (error != VXCORE_OK) {
    return error;
  }
  out.exists_known = notebook->GetType() == vxcore::NotebookType::Bundled;
  if (out.exists_known) {
    // Raw listing already reconciles disk state. Bundled existence is transient,
    // including the missing-parent guard; never persist it into folder metadata.
    if (!manager->NodeContentExistsOnDisk(path, true)) {
      // Reload authoritative parent vx.json before declaring this folder a phantom.
      bool is_folder = false;
      const auto recheck = manager->ReloadAndCheckIndexed(path, &is_folder);
      if (recheck != VXCORE_OK) {
        return recheck;
      }
      if (!is_folder) {
        return VXCORE_ERR_NOT_FOUND;
      }
      if (!manager->NodeContentExistsOnDisk(path, true)) {
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
      const auto reload_list_err = manager->ListFolderContents(path, true, out.contents);
      if (reload_list_err != VXCORE_OK) {
        return reload_list_err;
      }
    }

    auto populate_exists = [&]() {
      bool any_missing = false;
      out.file_exists.clear();
      out.file_exists.reserve(out.contents.files.size());
      for (const auto &file : out.contents.files) {
        const uint8_t exists =
            manager->NodeContentExistsOnDisk(vxcore::ConcatenatePaths(path, file.name), false) ? 1
                                                                                               : 0;
        if (!exists) {
          any_missing = true;
        }
        out.file_exists.push_back(exists);
      }
      out.folder_exists.clear();
      out.folder_exists.reserve(out.contents.folders.size());
      for (const auto &folder : out.contents.folders) {
        const uint8_t exists =
            manager->NodeContentExistsOnDisk(vxcore::ConcatenatePaths(path, folder.name), true) ? 1
                                                                                                : 0;
        if (!exists) {
          any_missing = true;
        }
        out.folder_exists.push_back(exists);
      }
      return any_missing;
    };

    if (populate_exists()) {
      // Reload vx.json from disk before flagging any child as missing, so
      // external index updates (e.g. cloud sync) are absorbed without a false
      // missing-node prompt.
      for (size_t i = 0; i < out.contents.folders.size(); ++i) {
        if (!out.folder_exists[i]) {
          manager->InvalidateFolderCache(
              vxcore::ConcatenatePaths(path, out.contents.folders[i].name));
        }
      }
      const auto reload_err = manager->ReloadFolderFromDisk(path);
      if (reload_err != VXCORE_OK) {
        return reload_err;
      }
      const auto relist_err = manager->ListFolderContents(path, true, out.contents);
      if (relist_err != VXCORE_OK) {
        return relist_err;
      }
      if (!manager->NodeContentExistsOnDisk(path, true)) {
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
      populate_exists();
    }
  }
  return VXCORE_OK;
}

VxCoreUtf8View Utf8View(const std::string &text) { return {text.data(), text.size()}; }

void SetFolderListingException(vxcore::VxCoreContext *ctx, const char *message) noexcept {
  try {
    ctx->last_error = std::string("Exception: ") + message;
  } catch (...) {
    // Even allocation failure while recording an error must stay inside the C ABI.
  }
}

}  // namespace

struct VxCoreFolderListing {
  explicit VxCoreFolderListing(FolderListingData &&data) : data_(std::move(data)) {
    files_.reserve(data_.contents.files.size());
    folders_.reserve(data_.contents.folders.size());
    size_t string_count = 0;
    for (const auto &file : data_.contents.files) {
      string_count += file.tags.size() + file.attachments.size();
    }
    strings_.reserve(string_count);
    for (size_t i = 0; i < data_.contents.files.size(); ++i) {
      auto &file = data_.contents.files[i];
      auto entry = MakeEntry(file, data_.exists_known ? data_.file_exists[i] : 1);
      const auto tag_offset = strings_.size();
      for (const auto &tag : file.tags) {
        strings_.push_back(Utf8View(tag));
      }
      entry.tag_count = file.tags.size();
      entry.tags = entry.tag_count ? strings_.data() + tag_offset : nullptr;
      const auto attachment_offset = strings_.size();
      for (const auto &attachment : file.attachments) {
        strings_.push_back(Utf8View(attachment));
      }
      entry.attachment_count = file.attachments.size();
      entry.attachments = entry.attachment_count ? strings_.data() + attachment_offset : nullptr;
      files_.push_back(entry);
    }
    for (size_t i = 0; i < data_.contents.folders.size(); ++i) {
      folders_.push_back(
          MakeEntry(data_.contents.folders[i], data_.exists_known ? data_.folder_exists[i] : 1));
    }
    // Metadata bytes share one buffer. Publish pointers only after all appends.
    size_t offset = 0;
    for (auto *entries : {&files_, &folders_}) {
      for (auto &entry : *entries) {
        if (entry.metadata_json.size) {
          entry.metadata_json.data = metadata_.data() + offset;
          offset += entry.metadata_json.size;
        }
      }
    }
    view_ = {files_.empty() ? nullptr : files_.data(), files_.size(),
             folders_.empty() ? nullptr : folders_.data(), folders_.size()};
  }

  VxCoreFolderListing(const VxCoreFolderListing &) = delete;
  VxCoreFolderListing &operator=(const VxCoreFolderListing &) = delete;

  const VxCoreFolderListingView *View() const { return &view_; }

 private:
  template <typename Record>
  VxCoreFolderEntryView MakeEntry(Record &record, uint8_t exists) {
    VxCoreFolderEntryView entry{};
    entry.id = Utf8View(record.id);
    entry.name = Utf8View(record.name);
    entry.created_utc = record.created_utc;
    entry.modified_utc = record.modified_utc;
    entry.exists_known = data_.exists_known;
    entry.exists = exists;
    if (!record.metadata.is_object() || !record.metadata.empty()) {
      const auto begin = metadata_.size();
      metadata_ += record.metadata.dump();
      entry.metadata_json.size = metadata_.size() - begin;
    }
    // The view exposes encoded metadata; do not retain a second JSON tree.
    record.metadata = nullptr;
    return entry;
  }

  FolderListingData data_;
  std::vector<VxCoreFolderEntryView> files_;
  std::vector<VxCoreFolderEntryView> folders_;
  std::vector<VxCoreUtf8View> strings_;
  std::string metadata_;
  VxCoreFolderListingView view_{};
};

VXCORE_API const VxCoreFolderListingView *vxcore_folder_listing_view(
    const VxCoreFolderListing *result) {
  return result ? result->View() : nullptr;
}

VXCORE_API void vxcore_folder_listing_free(VxCoreFolderListing *result) { delete result; }

VXCORE_API VxCoreError vxcore_folder_list_children_typed(VxCoreContextHandle context,
                                                         const char *notebook_id,
                                                         const char *folder_path,
                                                         VxCoreFolderListing **out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!context || !notebook_id || !out_result) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    FolderListingData data;
    const auto error = AcquireFolderListing(ctx, notebook_id, folder_path, data);
    if (error != VXCORE_OK) {
      return error;
    }
    *out_result = new VxCoreFolderListing(std::move(data));
    return VXCORE_OK;
  } catch (const std::exception &e) {
    SetFolderListingException(ctx, e.what());
  } catch (...) {
    SetFolderListingException(ctx, "Unknown folder listing failure");
  }
  return VXCORE_ERR_UNKNOWN;
}

VXCORE_API VxCoreError vxcore_folder_list_children(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *folder_path,
                                                   char **out_children_json) {
  if (!context || !notebook_id || !out_children_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    FolderListingData data;
    const auto error = AcquireFolderListing(ctx, notebook_id, folder_path, data);
    if (error != VXCORE_OK) {
      return error;
    }
    nlohmann::json result;
    auto &files = result["files"] = nlohmann::json::array();
    auto &folders = result["folders"] = nlohmann::json::array();
    for (size_t i = 0; i < data.contents.files.size(); ++i) {
      auto item = data.contents.files[i].ToJsonWithType();
      if (data.exists_known) {
        item[vxcore::kJsonKeyNodeExists] = data.file_exists[i] != 0;
      }
      files.push_back(std::move(item));
    }
    for (size_t i = 0; i < data.contents.folders.size(); ++i) {
      auto item = data.contents.folders[i].ToJson();
      if (data.exists_known) {
        item[vxcore::kJsonKeyNodeExists] = data.folder_exists[i] != 0;
      }
      folders.push_back(std::move(item));
    }

    *out_children_json = vxcore_strdup(result.dump().c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    SetFolderListingException(ctx, e.what());
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    SetFolderListingException(ctx, "Unknown folder listing failure");
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_list_external(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *folder_path,
                                                   char **out_external_json) {
  if (!context || !notebook_id || !out_external_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string path = folder_path ? folder_path : ".";
    vxcore::FolderManager::FolderContents contents;

    VxCoreError error = folder_manager->ListExternalNodes(path, contents);
    if (error != VXCORE_OK) {
      return error;
    }

    // Build JSON response
    nlohmann::json result;
    nlohmann::json files_json = nlohmann::json::array();
    nlohmann::json folders_json = nlohmann::json::array();

    for (const auto &file : contents.files) {
      // External files only have name (no ID)
      nlohmann::json file_json;
      file_json["name"] = file.name;
      file_json["type"] = "file";
      files_json.push_back(file_json);
    }

    for (const auto &folder : contents.folders) {
      // External folders only have name (no ID)
      nlohmann::json folder_json;
      folder_json["name"] = folder.name;
      folder_json["type"] = "folder";
      folders_json.push_back(folder_json);
    }

    result["files"] = files_json;
    result["folders"] = folders_json;

    *out_external_json = vxcore_strdup(result.dump().c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_import(VxCoreContextHandle context, const char *notebook_id,
                                          const char *folder_path, const char *external_file_path,
                                          char **out_file_id) {
  if (!context || !notebook_id || !folder_path || !external_file_path || !out_file_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string file_id;
    VxCoreError error = folder_manager->ImportFile(folder_path, external_file_path, file_id);
    if (error != VXCORE_OK) {
      return error;
    }

    *out_file_id = vxcore_strdup(file_id.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_import(VxCoreContextHandle context, const char *notebook_id,
                                            const char *dest_folder_path,
                                            const char *external_folder_path,
                                            const char *suffix_allowlist, char **out_folder_id) {
  if (!context || !notebook_id || !dest_folder_path || !external_folder_path || !out_folder_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string folder_id;
    std::string allowlist = suffix_allowlist ? suffix_allowlist : "";
    VxCoreError error =
        folder_manager->ImportFolder(dest_folder_path, external_folder_path, allowlist, folder_id);
    if (error != VXCORE_OK) {
      return error;
    }

    *out_folder_id = vxcore_strdup(folder_id.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_get_path_by_id(VxCoreContextHandle context,
                                                  const char *notebook_id, const char *node_id,
                                                  char **out_path) {
  if (!context || !notebook_id || !node_id || !out_path) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  *out_path = nullptr;  // Initialize to nullptr

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::MetadataStore *store = notebook->GetMetadataStore();
    if (!store) {
      ctx->last_error = "MetadataStore not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string path = store->GetNodePathById(node_id);
    if (path.empty() && notebook->IsHeadless() &&
        notebook->GetType() == vxcore::NotebookType::Bundled) {
      // The private in-memory index starts empty. A direct UUID lookup can be the first
      // operation, before a listing has lazily populated it from the folder tree.
      std::string metadata;
      const auto error = notebook->GetFolderManager()->GetFolderMetadata(".", metadata);
      if (error != VXCORE_OK) return error;
      path = store->GetNodePathById(node_id);
    }
    if (path.empty() || !notebook->IsHeadlessPathVisible(path)) {
      ctx->last_error = "Node not found: " + std::string(node_id);
      return VXCORE_ERR_NOT_FOUND;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_resolve_by_id(VxCoreContextHandle context, const char *node_id,
                                                 char **out_notebook_id, char **out_relative_path) {
  if (!context || !node_id || !out_notebook_id || !out_relative_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  *out_notebook_id = nullptr;
  *out_relative_path = nullptr;

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    std::string notebook_id;
    std::string relative_path;
    VxCoreError err = ctx->notebook_manager->ResolveNodeById(node_id, notebook_id, relative_path);

    if (err != VXCORE_OK) {
      ctx->last_error = err == VXCORE_ERR_NOT_FOUND ? "Node not found in any open notebook"
                                                    : "Node resolution failed";
      return err;
    }

    char *id_copy = vxcore_strdup(notebook_id.c_str());
    if (!id_copy) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    char *path_copy = vxcore_strdup(relative_path.c_str());
    if (!path_copy) {
      free(id_copy);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    *out_notebook_id = id_copy;
    *out_relative_path = path_copy;
    return VXCORE_OK;
  } catch (...) {
    ctx->last_error = "Unknown error resolving node by ID";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_get_attachments_folder(VxCoreContextHandle context,
                                                          const char *notebook_id,
                                                          const char *file_path, char **out_path) {
  if (!context || !notebook_id || !file_path || !out_path) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  *out_path = nullptr;

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    const vxcore::FileRecord *record = nullptr;
    VxCoreError error = folder_manager->GetFileInfo(file_path, &record);
    if (error != VXCORE_OK) {
      return error;
    }

    if (!record) {
      return VXCORE_ERR_NOT_FOUND;
    }

    std::string path = folder_manager->GetAssetsFolder(file_path);
    if (path.empty()) {
      ctx->last_error = "File not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_list_attachments(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *file_path,
                                                    char **out_attachments_json) {
  if (!context || !notebook_id || !file_path || !out_attachments_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  *out_attachments_json = nullptr;

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string attachments_json;
    VxCoreError error = folder_manager->GetFileAttachments(file_path, attachments_json);
    if (error != VXCORE_OK) {
      return error;
    }

    // Extract just the filenames from relative paths (e.g., "vx_assets/uuid/doc.pdf" -> "doc.pdf")
    try {
      nlohmann::json j = nlohmann::json::parse(attachments_json);
      if (j.is_array()) {
        nlohmann::json filenames = nlohmann::json::array();
        for (const auto &rel_path : j) {
          std::string path_str = rel_path.get<std::string>();
          filenames.push_back(vxcore::PathFilename(path_str));
        }
        *out_attachments_json = vxcore_strdup(filenames.dump().c_str());
      } else {
        *out_attachments_json = vxcore_strdup(attachments_json.c_str());
      }
    } catch (const std::exception &) {
      *out_attachments_json = vxcore_strdup(attachments_json.c_str());
    }
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_get_available_name(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *folder_path,
                                                        const char *new_name,
                                                        char **out_available_name) {
  if (!context || !notebook_id || !new_name || !out_available_name) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  *out_available_name = nullptr;

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string path = folder_path ? folder_path : ".";
    std::string available_name;

    VxCoreError error = folder_manager->GetAvailableName(path, new_name, available_name);
    if (error != VXCORE_OK) {
      return error;
    }

    *out_available_name = vxcore_strdup(available_name.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_set_children_order(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *folder_path,
                                                        const char *ordered_json) {
  if (!context || !notebook_id || !folder_path || !ordered_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    // "" or "." → notebook root, matching vxcore_folder_list_children
    // convention at line 307 above.
    std::string path = std::string(folder_path).empty() ? "." : folder_path;
    return folder_manager->SetChildrenOrder(path, ordered_json);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

namespace {

// A path component is safe iff it is a single, non-traversing name.
bool IsSafePathComponent(const std::string &component) {
  if (component.empty() || component == "." || component == "..") {
    return false;
  }
  return component.find('/') == std::string::npos && component.find('\\') == std::string::npos;
}

// Load and parse a folder's vx.json. Returns VXCORE_ERR_NOT_FOUND when the
// file is absent, VXCORE_ERR_JSON_PARSE when it does not parse into an object.
VxCoreError LoadFolderConfigJson(const std::filesystem::path &config_dir,
                                 nlohmann::json &out_json) {
  const std::filesystem::path config_file = config_dir / "vx.json";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(config_file, ec) || ec) {
    return VXCORE_ERR_NOT_FOUND;
  }
  VxCoreError err = vxcore::LoadJsonFile(config_file, out_json);
  if (err != VXCORE_OK) {
    return VXCORE_ERR_JSON_PARSE;
  }
  if (!out_json.is_object()) {
    return VXCORE_ERR_JSON_PARSE;
  }
  return VXCORE_OK;
}

// Count how many times @name appears in a folder config's "folders" array.
size_t CountFolderChild(const nlohmann::json &config, const std::string &name) {
  if (!config.contains(vxcore::kJsonKeyFolders) || !config[vxcore::kJsonKeyFolders].is_array()) {
    return 0;
  }
  size_t count = 0;
  for (const auto &entry : config[vxcore::kJsonKeyFolders]) {
    if (entry.is_string() && entry.get<std::string>() == name) {
      ++count;
    }
  }
  return count;
}

}  // namespace

VXCORE_API VxCoreError vxcore_folder_get_share_paths(
    VxCoreContextHandle context, const char *notebook_id, const char *folder_path,
    char **out_notebook_root, char **out_content_root, char **out_metadata_root) {
  // Initialize every output before any validation so a failing caller never
  // frees an uninitialized pointer.
  if (out_notebook_root) {
    *out_notebook_root = nullptr;
  }
  if (out_content_root) {
    *out_content_root = nullptr;
  }
  if (out_metadata_root) {
    *out_metadata_root = nullptr;
  }

  if (!context || !notebook_id || !folder_path || !out_notebook_root || !out_content_root ||
      !out_metadata_root) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    if (notebook->GetType() != vxcore::NotebookType::Bundled) {
      ctx->last_error = "Folder sharing requires a bundled notebook";
      return VXCORE_ERR_UNSUPPORTED;
    }

    const std::string raw_path(folder_path);
    if (raw_path.empty()) {
      ctx->last_error = "Cannot share the notebook root";
      return VXCORE_ERR_INVALID_PARAM;
    }
    // Reject anything rooted: drive letters / UNC roots (has_root_name) AND
    // leading separators (has_root_directory). On Windows "/Alpha" is
    // technically "relative" to std::filesystem because it lacks a root NAME,
    // so is_relative() alone is not a sufficient guard.
    {
      const std::filesystem::path requested = vxcore::PathFromUtf8(raw_path);
      if (requested.has_root_name() || requested.has_root_directory() || !requested.is_relative()) {
        ctx->last_error = "Folder path must be relative to the notebook root";
        return VXCORE_ERR_INVALID_PARAM;
      }
    }

    const std::string clean_path = vxcore::CleanPath(raw_path);
    if (clean_path == "." || clean_path.empty()) {
      ctx->last_error = "Cannot share the notebook root";
      return VXCORE_ERR_INVALID_PARAM;
    }

    // Reject "." / ".." as WRITTEN, before normalization. CleanPath() would
    // otherwise collapse "Projects/../Alpha" to "Alpha" and silently accept a
    // request the contract declares invalid.
    {
      std::string normalized_separators = raw_path;
      for (char &ch : normalized_separators) {
        if (ch == '\\') {
          ch = '/';
        }
      }
      for (const auto &component : vxcore::SplitPathComponents(normalized_separators)) {
        if (component == "." || component == "..") {
          ctx->last_error = "Folder path must not contain \".\" or \"..\" components";
          return VXCORE_ERR_INVALID_PARAM;
        }
      }
    }

    const std::vector<std::string> components = vxcore::SplitPathComponents(clean_path);
    if (components.empty()) {
      ctx->last_error = "Cannot share the notebook root";
      return VXCORE_ERR_INVALID_PARAM;
    }
    for (const auto &component : components) {
      if (!IsSafePathComponent(component)) {
        ctx->last_error = "Folder path contains an unsafe component: " + component;
        return VXCORE_ERR_INVALID_PARAM;
      }
    }

    const std::filesystem::path notebook_root = vxcore::PathFromUtf8(notebook->GetRootFolder());
    const std::filesystem::path metadata_contents =
        vxcore::PathFromUtf8(notebook->GetMetadataFolder()) / "contents";

    // Walk every component from the notebook root, proving full index
    // reachability. An orphan subtree (physical + metadata present, but an
    // ancestor edge missing) must be rejected.
    nlohmann::json parent_config;
    VxCoreError err = LoadFolderConfigJson(metadata_contents, parent_config);
    if (err != VXCORE_OK) {
      ctx->last_error = "Notebook root folder metadata is missing or malformed";
      return err;
    }

    std::filesystem::path config_dir = metadata_contents;
    std::filesystem::path content_dir = notebook_root;
    for (const auto &component : components) {
      const size_t occurrences = CountFolderChild(parent_config, component);
      if (occurrences != 1) {
        ctx->last_error = occurrences == 0
                              ? ("Folder is not indexed by its parent: " + component)
                              : ("Folder is listed more than once by its parent: " + component);
        return VXCORE_ERR_NOT_FOUND;
      }

      config_dir /= vxcore::PathFromUtf8(component);
      content_dir /= vxcore::PathFromUtf8(component);

      nlohmann::json child_config;
      err = LoadFolderConfigJson(config_dir, child_config);
      if (err != VXCORE_OK) {
        ctx->last_error = "Folder metadata is missing or malformed: " + component;
        return err;
      }

      if (!child_config.contains(vxcore::kJsonKeyName) ||
          !child_config[vxcore::kJsonKeyName].is_string() ||
          child_config[vxcore::kJsonKeyName].get<std::string>() != component) {
        ctx->last_error = "Folder metadata name does not match its path component: " + component;
        return VXCORE_ERR_INVALID_STATE;
      }

      std::error_code ec;
      // symlink_status does NOT follow the link, so a directory symlink (and,
      // on Windows/MSVC, a junction) is reported as a symlink here rather than
      // as the directory it points at. Following one would let the share walk
      // out of the notebook entirely.
      const auto sym = std::filesystem::symlink_status(content_dir, ec);
      if (ec) {
        ctx->last_error = "Folder content is missing on disk: " + component;
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
      if (std::filesystem::is_symlink(sym)) {
        ctx->last_error = "Folder content is a symbolic link or reparse point: " + component;
        return VXCORE_ERR_UNSUPPORTED;
      }
      if (!std::filesystem::is_directory(content_dir, ec) || ec) {
        ctx->last_error = "Folder content is missing on disk: " + component;
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }

      parent_config = std::move(child_config);
    }

    // All validation passed; allocate the outputs, unwinding on OOM.
    const std::string notebook_root_utf8 = vxcore::PathToUtf8(notebook_root);
    const std::string content_root_utf8 = vxcore::PathToUtf8(content_dir);
    const std::string metadata_root_utf8 = vxcore::PathToUtf8(config_dir);

    char *notebook_root_out = vxcore_strdup(notebook_root_utf8.c_str());
    if (!notebook_root_out) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    char *content_root_out = vxcore_strdup(content_root_utf8.c_str());
    if (!content_root_out) {
      free(notebook_root_out);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    char *metadata_root_out = vxcore_strdup(metadata_root_utf8.c_str());
    if (!metadata_root_out) {
      free(notebook_root_out);
      free(content_root_out);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    *out_notebook_root = notebook_root_out;
    *out_content_root = content_root_out;
    *out_metadata_root = metadata_root_out;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_get_import_paths(
    VxCoreContextHandle context, const char *notebook_id, const char *dest_folder_path,
    char **out_notebook_root, char **out_content_root, char **out_metadata_root) {
  // Initialize every output before any validation so a failing caller never
  // frees an uninitialized pointer.
  if (out_notebook_root) {
    *out_notebook_root = nullptr;
  }
  if (out_content_root) {
    *out_content_root = nullptr;
  }
  if (out_metadata_root) {
    *out_metadata_root = nullptr;
  }

  if (!context || !notebook_id || !dest_folder_path || !out_notebook_root || !out_content_root ||
      !out_metadata_root) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    if (notebook->GetType() != vxcore::NotebookType::Bundled) {
      ctx->last_error = "Folder import requires a bundled notebook";
      return VXCORE_ERR_UNSUPPORTED;
    }
    if (notebook->IsReadOnly()) {
      ctx->last_error = "Notebook is read-only";
      return VXCORE_ERR_READ_ONLY;
    }

    const std::string raw_path(dest_folder_path);
    // Unlike the share variant, the notebook ROOT is a legal destination.
    {
      const std::filesystem::path requested = vxcore::PathFromUtf8(raw_path);
      if (requested.has_root_name() || requested.has_root_directory() ||
          (!raw_path.empty() && !requested.is_relative())) {
        ctx->last_error = "Destination path must be relative to the notebook root";
        return VXCORE_ERR_INVALID_PARAM;
      }
    }

    // Reject "." / ".." as WRITTEN, before normalization, so CleanPath() cannot
    // collapse "Projects/../Alpha" into a request the contract forbids. A bare
    // "." is the documented spelling of the root and is allowed.
    if (raw_path != ".") {
      std::string normalized_separators = raw_path;
      for (char &ch : normalized_separators) {
        if (ch == '\\') {
          ch = '/';
        }
      }
      for (const auto &component : vxcore::SplitPathComponents(normalized_separators)) {
        if (component == "." || component == "..") {
          ctx->last_error = "Destination path must not contain \".\" or \"..\" components";
          return VXCORE_ERR_INVALID_PARAM;
        }
      }
    }

    const std::string clean_path = vxcore::CleanPath(raw_path);
    std::vector<std::string> components;
    if (clean_path != "." && !clean_path.empty()) {
      components = vxcore::SplitPathComponents(clean_path);
    }
    for (const auto &component : components) {
      if (!IsSafePathComponent(component)) {
        ctx->last_error = "Destination path contains an unsafe component: " + component;
        return VXCORE_ERR_INVALID_PARAM;
      }
    }

    const std::filesystem::path notebook_root = vxcore::PathFromUtf8(notebook->GetRootFolder());
    const std::filesystem::path metadata_contents =
        vxcore::PathFromUtf8(notebook->GetMetadataFolder()) / "contents";

    // Walk every component from the notebook root, proving full index
    // reachability exactly as vxcore_folder_get_share_paths does.
    nlohmann::json parent_config;
    VxCoreError err = LoadFolderConfigJson(metadata_contents, parent_config);
    if (err != VXCORE_OK) {
      ctx->last_error = "Notebook root folder metadata is missing or malformed";
      return err;
    }

    std::filesystem::path config_dir = metadata_contents;
    std::filesystem::path content_dir = notebook_root;
    for (const auto &component : components) {
      const size_t occurrences = CountFolderChild(parent_config, component);
      if (occurrences != 1) {
        ctx->last_error = occurrences == 0
                              ? ("Folder is not indexed by its parent: " + component)
                              : ("Folder is listed more than once by its parent: " + component);
        return VXCORE_ERR_NOT_FOUND;
      }

      config_dir /= vxcore::PathFromUtf8(component);
      content_dir /= vxcore::PathFromUtf8(component);

      nlohmann::json child_config;
      err = LoadFolderConfigJson(config_dir, child_config);
      if (err != VXCORE_OK) {
        ctx->last_error = "Folder metadata is missing or malformed: " + component;
        return err;
      }

      if (!child_config.contains(vxcore::kJsonKeyName) ||
          !child_config[vxcore::kJsonKeyName].is_string() ||
          child_config[vxcore::kJsonKeyName].get<std::string>() != component) {
        ctx->last_error = "Folder metadata name does not match its path component: " + component;
        return VXCORE_ERR_INVALID_STATE;
      }

      std::error_code ec;
      // symlink_status does NOT follow the link, so a directory symlink (and,
      // on Windows/MSVC, a junction) is reported as a symlink rather than as
      // the directory it points at. Following one would let the import land
      // outside the notebook entirely.
      const auto sym = std::filesystem::symlink_status(content_dir, ec);
      if (ec) {
        ctx->last_error = "Folder content is missing on disk: " + component;
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
      if (std::filesystem::is_symlink(sym)) {
        ctx->last_error = "Folder content is a symbolic link or reparse point: " + component;
        return VXCORE_ERR_UNSUPPORTED;
      }
      if (!std::filesystem::is_directory(content_dir, ec) || ec) {
        ctx->last_error = "Folder content is missing on disk: " + component;
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }

      parent_config = std::move(child_config);
    }

    const std::string notebook_root_utf8 = vxcore::PathToUtf8(notebook_root);
    const std::string content_root_utf8 = vxcore::PathToUtf8(content_dir);
    const std::string metadata_root_utf8 = vxcore::PathToUtf8(config_dir);

    char *notebook_root_out = vxcore_strdup(notebook_root_utf8.c_str());
    if (!notebook_root_out) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    char *content_root_out = vxcore_strdup(content_root_utf8.c_str());
    if (!content_root_out) {
      free(notebook_root_out);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    char *metadata_root_out = vxcore_strdup(metadata_root_utf8.c_str());
    if (!metadata_root_out) {
      free(notebook_root_out);
      free(content_root_out);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    *out_notebook_root = notebook_root_out;
    *out_content_root = content_root_out;
    *out_metadata_root = metadata_root_out;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_index_children(VxCoreContextHandle context,
                                                    const char *notebook_id,
                                                    const char *parent_path,
                                                    const char *names_json) {
  if (!context || !notebook_id || !parent_path || !names_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  constexpr size_t maximum = 8 * 1024 * 1024;
  size_t size = 0;
  while (size <= maximum && names_json[size] != '\0') ++size;
  if (size > maximum) return VXCORE_ERR_INVALID_PARAM;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->notebook_manager) return VXCORE_ERR_NOT_INITIALIZED;
    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    const auto writable = notebook->CheckWritable();
    if (writable != VXCORE_OK) return writable;
    if (notebook->GetType() != vxcore::NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
    auto *manager = dynamic_cast<vxcore::BundledFolderManager *>(notebook->GetFolderManager());
    if (!manager) return VXCORE_ERR_INVALID_STATE;
    const auto error = manager->IndexChildren(parent_path, std::string(names_json, size));
    if (error != VXCORE_OK) ctx->last_error = "Failed to index the requested existing children";
    return error;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &) {
    ctx->last_error = "Failed to index the requested existing children";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_notebook_collect_node_ids(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        char **out_ids_json) {
  if (out_ids_json) {
    *out_ids_json = nullptr;
  }
  if (!context || !notebook_id || !out_ids_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (notebook->GetType() != vxcore::NotebookType::Bundled) {
      ctx->last_error = "Node id collection requires a bundled notebook";
      return VXCORE_ERR_UNSUPPORTED;
    }

    auto *manager = dynamic_cast<vxcore::BundledFolderManager *>(notebook->GetFolderManager());
    if (!manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::vector<std::string> ids;
    const VxCoreError err = manager->CollectAllNodeIds(ids);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to walk the notebook metadata tree";
      return err;
    }

    *out_ids_json = vxcore_strdup(nlohmann::json(ids).dump().c_str());
    return *out_ids_json ? VXCORE_OK : VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_folder_attach_imported(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     const char *dest_folder_path, const char *name,
                                                     const char *staging_dir,
                                                     char **out_folder_id) {
  if (out_folder_id) {
    *out_folder_id = nullptr;
  }
  if (!context || !notebook_id || !dest_folder_path || !name || !staging_dir || !out_folder_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (notebook->GetType() != vxcore::NotebookType::Bundled) {
      ctx->last_error = "Folder import requires a bundled notebook";
      return VXCORE_ERR_UNSUPPORTED;
    }

    auto *manager = dynamic_cast<vxcore::BundledFolderManager *>(notebook->GetFolderManager());
    if (!manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    std::string folder_id;
    const VxCoreError err =
        manager->AttachImportedFolder(dest_folder_path, name, staging_dir, folder_id);
    if (err != VXCORE_OK) {
      return err;
    }

    *out_folder_id = vxcore_strdup(folder_id.c_str());
    return *out_folder_id ? VXCORE_OK : VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_notebook_recover_imports(VxCoreContextHandle context,
                                                       const char *notebook_id,
                                                       int *out_recovered_count) {
  if (out_recovered_count) {
    *out_recovered_count = 0;
  }
  if (!context || !notebook_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (notebook->GetType() != vxcore::NotebookType::Bundled) {
      ctx->last_error = "Import recovery requires a bundled notebook";
      return VXCORE_ERR_UNSUPPORTED;
    }

    auto *manager = dynamic_cast<vxcore::BundledFolderManager *>(notebook->GetFolderManager());
    if (!manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    return manager->RecoverImports(out_recovered_count);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_file_peek(VxCoreContextHandle context, const char *notebook_id,
                                        const char *file_path, size_t max_bytes,
                                        char **out_content) {
  if (!context || !notebook_id || !file_path || !out_content) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  *out_content = nullptr;

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    std::filesystem::path abs_path =
        vxcore::PathFromUtf8(notebook->GetRootFolder()) / vxcore::PathFromUtf8(file_path);
    if (!std::filesystem::exists(abs_path) || !std::filesystem::is_regular_file(abs_path)) {
      ctx->last_error = "File not found: " + std::string(file_path);
      return VXCORE_ERR_NOT_FOUND;
    }

    std::string content;
    VxCoreError error = vxcore::ReadFileHead(abs_path, max_bytes, content);
    if (error != VXCORE_OK) {
      ctx->last_error = "Failed to read file";
      return error;
    }

    *out_content = vxcore_strdup(content.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_update_timestamps(VxCoreContextHandle context,
                                                     const char *notebook_id, const char *node_path,
                                                     int64_t created_utc, int64_t modified_utc) {
  if (!context || !notebook_id || !node_path) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    return folder_manager->UpdateNodeTimestamps(node_path, created_utc, modified_utc);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}
