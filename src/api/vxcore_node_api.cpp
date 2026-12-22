#include <algorithm>
#include <cctype>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "api/api_utils.h"
#include "core/buffer_manager.h"
#include "core/bundled_folder_manager.h"
#include "core/content_processor/content_processor.h"
#include "core/context.h"
#include "core/event_manager.h"
#include "core/folder_manager.h"
#include "core/node_transfer.h"
#include "core/notebook_manager.h"
#include "core/raw_folder_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"
#include "vxcore/vxcore.h"
#include "vxcore/vxcore_types.h"

// Helper function to detect whether a path refers to a file or folder
static VxCoreError DetectNodeType(vxcore::Notebook *notebook, const std::string &path,
                                  vxcore::NodeType &out_type) {
  vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
  if (!folder_manager) {
    return VXCORE_ERR_INVALID_STATE;
  }

  // Try file first (files are more common)
  std::string file_info_json;
  VxCoreError err = folder_manager->GetFileInfo(path, file_info_json);
  if (err == VXCORE_OK) {
    out_type = vxcore::NodeType::File;
    return VXCORE_OK;
  }

  // Try folder
  std::string folder_config_json;
  err = folder_manager->GetFolderConfig(path, folder_config_json);
  if (err == VXCORE_OK) {
    out_type = vxcore::NodeType::Folder;
    return VXCORE_OK;
  }

  return VXCORE_ERR_NOT_FOUND;
}

struct VxCoreNodeTransfer_ {
  vxcore::VxCoreContext *context = nullptr;
  std::unique_ptr<vxcore::PreparedNodeTransfer> transfer;
};

namespace {

struct TransferHandleRegistry {
  std::mutex mutex;
  std::unordered_map<vxcore::VxCoreContext *, std::unordered_set<VxCoreNodeTransferHandle>> handles;
  std::unordered_map<vxcore::VxCoreContext *, std::unordered_map<std::string, nlohmann::json>>
      event_batches;
  std::unordered_set<vxcore::VxCoreContext *> cleanup_registered;
};

TransferHandleRegistry &GetTransferHandleRegistry() {
  static auto *registry = new TransferHandleRegistry();
  return *registry;
}

void DiscardRegisteredHandles(vxcore::VxCoreContext *context) {
  std::vector<VxCoreNodeTransferHandle> handles;
  auto &registry = GetTransferHandleRegistry();
  {
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.handles.find(context);
    if (it != registry.handles.end()) {
      handles.assign(it->second.begin(), it->second.end());
      registry.handles.erase(it);
    }
    registry.event_batches.erase(context);
    registry.cleanup_registered.erase(context);
  }
  for (auto *handle : handles) {
    vxcore::NodeTransfer::Discard(std::move(handle->transfer));
    delete handle;
  }
}

struct ContextTransferCleanup {
  explicit ContextTransferCleanup(vxcore::VxCoreContext *context) : context(context) {}
  ~ContextTransferCleanup() { DiscardRegisteredHandles(context); }

  vxcore::VxCoreContext *context;
};

void EnsureContextCleanup(vxcore::VxCoreContext *context) {
  bool first = false;
  auto &registry = GetTransferHandleRegistry();
  {
    std::lock_guard<std::mutex> lock(registry.mutex);
    first = registry.cleanup_registered.insert(context).second;
  }
  if (!first) {
    return;
  }
  try {
    auto cleanup = std::make_shared<ContextTransferCleanup>(context);
    context->event_manager->Subscribe("__vxcore.transfer.context_lifetime",
                                      [cleanup](const std::string &, const nlohmann::json &) {});
  } catch (...) {
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.cleanup_registered.erase(context);
    throw;
  }
}

void RegisterTransferHandle(vxcore::VxCoreContext *context, VxCoreNodeTransferHandle handle) {
  EnsureContextCleanup(context);
  auto &registry = GetTransferHandleRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  registry.handles[context].insert(handle);
}

void UnregisterTransferHandle(vxcore::VxCoreContext *context, VxCoreNodeTransferHandle handle) {
  auto &registry = GetTransferHandleRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  auto it = registry.handles.find(context);
  if (it == registry.handles.end()) {
    return;
  }
  it->second.erase(handle);
  if (it->second.empty()) {
    registry.handles.erase(it);
  }
}

struct ReservedEventBatch {
  std::string id;
  nlohmann::json *events = nullptr;
};

ReservedEventBatch ReserveEventBatch(vxcore::VxCoreContext *context) {
  auto &registry = GetTransferHandleRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  auto &batches = registry.event_batches[context];
  for (;;) {
    const std::string id = vxcore::GenerateUUID();
    auto inserted = batches.emplace(id, nlohmann::json::array());
    if (inserted.second) {
      return {id, &inserted.first->second};
    }
  }
}

void RemoveEventBatch(vxcore::VxCoreContext *context, const std::string &id) {
  if (id.empty()) {
    return;
  }
  auto &registry = GetTransferHandleRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  auto context_it = registry.event_batches.find(context);
  if (context_it == registry.event_batches.end()) {
    return;
  }
  context_it->second.erase(id);
  if (context_it->second.empty()) {
    registry.event_batches.erase(context_it);
  }
}

bool TakeEventBatch(vxcore::VxCoreContext *context, const std::string &id,
                    nlohmann::json &out_events) {
  auto &registry = GetTransferHandleRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  auto context_it = registry.event_batches.find(context);
  if (context_it == registry.event_batches.end()) {
    return false;
  }
  auto batch_it = context_it->second.find(id);
  if (batch_it == context_it->second.end()) {
    return false;
  }
  out_events = std::move(batch_it->second);
  context_it->second.erase(batch_it);
  if (context_it->second.empty()) {
    registry.event_batches.erase(context_it);
  }
  return true;
}

}  // namespace

VXCORE_API VxCoreError vxcore_node_transfer_prepare(
    VxCoreContextHandle context, const char *source_notebook_id, const char *source_relative_path,
    const char *destination_notebook_id, const char *destination_folder_path,
    const char *options_json, VxCoreNodeTransferProgressCallback progress_callback, void *userdata,
    VxCoreNodeTransferHandle *out_transfer) {
  if (out_transfer) {
    *out_transfer = nullptr;
  }
  if (!context || !source_notebook_id || !source_relative_path || !destination_notebook_id ||
      !destination_folder_path || !options_json || !out_transfer) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    const nlohmann::json options = nlohmann::json::parse(options_json);
    std::unique_ptr<vxcore::PreparedNodeTransfer> prepared;
    std::string error_message;
    const vxcore::NodeTransferProgress progress =
        progress_callback
            ? [progress_callback, userdata](const std::string &phase, uint64_t completed,
                                            uint64_t total) {
                return progress_callback(phase.c_str(), completed, total, userdata) == 0;
              }
            : vxcore::NodeTransferProgress();
    VxCoreError error = vxcore::NodeTransfer::Prepare(
        ctx->notebook_manager.get(), source_notebook_id, source_relative_path,
        destination_notebook_id, destination_folder_path, options, progress, prepared,
        error_message);
    if (error != VXCORE_OK) {
      ctx->last_error = error_message;
      return error;
    }
    auto handle = std::make_unique<VxCoreNodeTransfer_>();
    handle->context = ctx;
    handle->transfer = std::move(prepared);
    try {
      RegisterTransferHandle(ctx, handle.get());
    } catch (...) {
      vxcore::NodeTransfer::Discard(std::move(handle->transfer));
      throw;
    }
    *out_transfer = handle.release();
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_transfer_prepare_encrypted_bundle(
    VxCoreContextHandle context, const char *bundle_root, const char *folder_name,
    const char *destination_notebook_id, const char *destination_folder_path, const void *password,
    size_t password_size, VxCoreNodeTransferHandle *out_transfer) {
  if (out_transfer) *out_transfer = nullptr;
  if (!context || !bundle_root || !folder_name || !destination_notebook_id ||
      !destination_folder_path || !password || !password_size || !out_transfer) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    auto handle = std::make_unique<VxCoreNodeTransfer_>();
    handle->context = ctx;
    std::string message;
    const auto error = vxcore::NodeTransfer::PrepareBundle(
        ctx->notebook_manager.get(), bundle_root, folder_name, destination_notebook_id,
        destination_folder_path, password, password_size, {}, handle->transfer, message);
    if (error != VXCORE_OK) {
      ctx->last_error = message;
      return error;
    }
    try {
      RegisterTransferHandle(ctx, handle.get());
    } catch (...) {
      vxcore::NodeTransfer::Discard(std::move(handle->transfer));
      throw;
    }
    *out_transfer = handle.release();
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_ENCRYPTION_FORMAT;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VXCORE_API VxCoreError vxcore_rewrite_plaintext_asset_links(const char *staged_file_path,
                                                            const char *old_assets_path,
                                                            const char *new_assets_path) {
  if (!staged_file_path || !old_assets_path || !new_assets_path) return VXCORE_ERR_INVALID_PARAM;
  try {
    const auto path = vxcore::PathFromUtf8(staged_file_path);
    std::string extension = vxcore::PathToUtf8(path.extension());
    if (!extension.empty()) extension.erase(0, 1);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    if (extension == "vne") return VXCORE_ERR_ENCRYPTION_FORMAT;
    vxcore::ContentProcessor processor;
    auto *handler = processor.GetHandler(extension);
    if (!handler) return VXCORE_OK;
    std::string body;
    auto error = vxcore::ReadFile(path, body);
    if (error != VXCORE_OK) return error;
    if (body.size() >= 8 && body.compare(0, 8, std::string("VNOTEE1\0", 8)) == 0) {
      return VXCORE_ERR_ENCRYPTION_FORMAT;
    }
    const auto rewritten = handler->RewriteAssetLinks(body, old_assets_path, new_assets_path);
    return rewritten == body ? VXCORE_OK : vxcore::WriteFileAtomic(path, rewritten);
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VXCORE_API VxCoreError vxcore_node_transfer_commit(VxCoreContextHandle context,
                                                   VxCoreNodeTransferHandle transfer,
                                                   char **out_result_json) {
  if (out_result_json) {
    *out_result_json = nullptr;
  }
  if (!context || !transfer || !out_result_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (transfer->context != ctx) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  UnregisterTransferHandle(ctx, transfer);
  std::unique_ptr<VxCoreNodeTransfer_> handle(transfer);
  ReservedEventBatch event_batch;
  vxcore::NodeTransferCommitResult commit_result;
  try {
    event_batch = ReserveEventBatch(ctx);
    std::string error_message;
    const VxCoreError error = vxcore::NodeTransfer::Commit(
        ctx->notebook_manager.get(), std::move(handle->transfer), event_batch.id, commit_result,
        *event_batch.events, error_message);
    ctx->last_error = error_message;
    if (error != VXCORE_OK) {
      RemoveEventBatch(ctx, event_batch.id);
      return error;
    }
    *out_result_json = commit_result.ReleaseSelected();
    if (!*out_result_json) {
      RemoveEventBatch(ctx, event_batch.id);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    if (commit_result.HasCommittedDestination()) {
      *out_result_json = commit_result.ReleaseRecovery();
    }
    if (*out_result_json) {
      return VXCORE_OK;
    }
    RemoveEventBatch(ctx, event_batch.id);
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    if (commit_result.HasCommittedDestination()) {
      *out_result_json = commit_result.ReleaseRecovery();
    }
    if (*out_result_json) {
      return VXCORE_OK;
    }
    RemoveEventBatch(ctx, event_batch.id);
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_transfer_dispatch_events(VxCoreContextHandle context,
                                                            const char *event_batch_id) {
  if (!context || !event_batch_id || !*event_batch_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  nlohmann::json events;
  if (!TakeEventBatch(ctx, event_batch_id, events)) {
    return VXCORE_ERR_NOT_FOUND;
  }
  try {
    for (const auto &event : events) {
      if (!event.is_object() || !event.contains("name") || !event["name"].is_string() ||
          !event.contains("data") || !event["data"].is_object()) {
        return VXCORE_ERR_INVALID_STATE;
      }
      ctx->event_manager->Emit(event["name"].get<std::string>(), event["data"]);
    }
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API void vxcore_node_transfer_free(VxCoreContextHandle context,
                                          VxCoreNodeTransferHandle transfer) {
  if (!transfer) {
    return;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx || transfer->context != ctx) {
    return;
  }
  UnregisterTransferHandle(ctx, transfer);
  std::unique_ptr<VxCoreNodeTransfer_> handle(transfer);
  vxcore::NodeTransfer::Discard(std::move(handle->transfer));
}

VXCORE_API VxCoreError vxcore_node_finalize_transfer_move(VxCoreContextHandle context,
                                                          const char *resume_token_json,
                                                          char **out_result_json) {
  if (out_result_json) {
    *out_result_json = nullptr;
  }
  if (!context || !resume_token_json || !out_result_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  ReservedEventBatch event_batch;
  try {
    EnsureContextCleanup(ctx);
    event_batch = ReserveEventBatch(ctx);
    const nlohmann::json token = nlohmann::json::parse(resume_token_json);
    std::string error_message;
    const VxCoreError error =
        vxcore::NodeTransfer::FinalizeMove(ctx->notebook_manager.get(), token, event_batch.id,
                                           out_result_json, *event_batch.events, error_message);
    ctx->last_error = error_message;
    if (error != VXCORE_OK) {
      RemoveEventBatch(ctx, event_batch.id);
      return error;
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    RemoveEventBatch(ctx, event_batch.id);
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::bad_alloc &) {
    if (*out_result_json) {
      return VXCORE_OK;
    }
    RemoveEventBatch(ctx, event_batch.id);
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    if (*out_result_json) {
      return VXCORE_OK;
    }
    RemoveEventBatch(ctx, event_batch.id);
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_get_file_size(VxCoreContextHandle context,
                                                 const char *notebook_id, const char *file_path,
                                                 uint64_t *out_size) {
  if (out_size) {
    *out_size = 0;
  }
  if (!context || !notebook_id || !file_path || !out_size || !*file_path) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    const auto relative = vxcore::PathFromUtf8(file_path).lexically_normal();
    if (relative.has_root_path() || relative.empty() || *relative.begin() == "..") {
      ctx->last_error = "Expected a notebook-relative file path";
      return VXCORE_ERR_INVALID_PARAM;
    }
    const auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (!notebook->IsHeadlessPathVisible(file_path)) return VXCORE_ERR_NOT_FOUND;

    const auto path =
        vxcore::PathFromUtf8(notebook->GetAbsolutePath(vxcore::PathToGenericUtf8(relative)));
    std::error_code error;
    const auto status = std::filesystem::status(path, error);
    if (!error && !std::filesystem::exists(status)) {
      error = std::make_error_code(std::errc::no_such_file_or_directory);
    }
    if (!error && !std::filesystem::is_regular_file(status)) {
      ctx->last_error = "Node is not a regular file";
      return VXCORE_ERR_IO;
    }
    if (!error) {
      const auto size = std::filesystem::file_size(path, error);
      if (!error) {
        *out_size = size;
        return VXCORE_OK;
      }
    }
    ctx->last_error = error.message();
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory) {
      return VXCORE_ERR_NOT_FOUND;
    }
    return error == std::errc::permission_denied ? VXCORE_ERR_PERMISSION_DENIED : VXCORE_ERR_IO;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_get_config(VxCoreContextHandle context, const char *notebook_id,
                                              const char *node_path, char **out_config_json) {
  if (!context || !notebook_id || !node_path || !out_config_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (!notebook->IsHeadlessPathVisible(node_path)) return VXCORE_ERR_NOT_FOUND;

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, node_path, node_type);
    if (err == VXCORE_ERR_NOT_FOUND && notebook->GetType() == vxcore::NotebookType::Bundled) {
      // A folder still indexed in its parent's vx.json whose own child vx.json
      // is missing fails DetectNodeType; check authoritative parent membership
      // so missing-content gates still classify it as NODE_NOT_EXISTS.
      bool is_folder = false;
      VxCoreError idx_err = folder_manager->ReloadAndCheckIndexed(node_path, &is_folder);
      if (idx_err != VXCORE_OK) {
        return idx_err;
      }
      node_type = is_folder ? vxcore::NodeType::Folder : vxcore::NodeType::File;
    } else if (err != VXCORE_OK) {
      return err;
    }

    // Reactive missing-content gate (bundled notebooks only): the node is
    // indexed in metadata but its content is gone from disk. Reload vx.json
    // from disk first so external index removals return NOT_FOUND instead of
    // falsely flagging a phantom.
    if (!folder_manager->NodeContentExistsOnDisk(node_path,
                                                 node_type == vxcore::NodeType::Folder)) {
      bool is_folder = false;
      VxCoreError recheck = folder_manager->ReloadAndCheckIndexed(node_path, &is_folder);
      if (recheck != VXCORE_OK) {
        return recheck;
      }
      node_type = is_folder ? vxcore::NodeType::Folder : vxcore::NodeType::File;
      if (!folder_manager->NodeContentExistsOnDisk(node_path, is_folder)) {
        ctx->last_error = "Node no longer exists on disk";
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
    }
    // Get config with type information
    std::string config_json;
    if (node_type == vxcore::NodeType::File) {
      err = folder_manager->GetFileInfo(node_path, config_json);
      if (err != VXCORE_OK) {
        return err;
      }
      // Parse and add type field
      nlohmann::json j = nlohmann::json::parse(config_json);
      j["type"] = "file";
      config_json = j.dump();
    } else {
      err = folder_manager->GetFolderConfig(node_path, config_json);
      if (err != VXCORE_OK) {
        return err;
      }
      // Parse and add type field
      nlohmann::json j = nlohmann::json::parse(config_json);
      j["type"] = "folder";
      config_json = j.dump();
    }

    *out_config_json = vxcore_strdup(config_json.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_delete(VxCoreContextHandle context, const char *notebook_id,
                                          const char *node_path) {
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

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, node_path, node_type);
    if (err != VXCORE_OK) {
      return err;
    }

    // Delete based on type
    if (node_type == vxcore::NodeType::File) {
      return folder_manager->DeleteFile(node_path);
    } else {
      return folder_manager->DeleteFolder(node_path);
    }
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_trash(VxCoreContextHandle context, const char *notebook_id,
                                         const char *node_path, bool *out_trashed,
                                         bool *out_recovery_required) {
  if (out_trashed) *out_trashed = false;
  if (out_recovery_required) *out_recovery_required = false;
  if (!context || !notebook_id || !node_path || !out_trashed || !out_recovery_required ||
      out_trashed == out_recovery_required) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    const auto writable = notebook->CheckWritable();
    if (writable != VXCORE_OK) return writable;
    auto *manager = notebook->GetFolderManager();
    if (!manager) return VXCORE_ERR_INVALID_STATE;
    // Do not DetectNodeType here: lazy config loading can mutate the store even
    // for an unsupported operation. The opted-in backend validates without it.
    return manager->TrashFile(node_path, *out_trashed, *out_recovery_required);
  } catch (const std::exception &) {
    return VXCORE_ERR_IO;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_rename(VxCoreContextHandle context, const char *notebook_id,
                                          const char *node_path, const char *new_name) {
  if (!context || !notebook_id || !node_path || !new_name) {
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

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, node_path, node_type);
    if (err != VXCORE_OK) {
      ctx->last_error =
          std::string("Node not found: ") + node_path + " (" + vxcore_error_message(err) + ")";
      return err;
    }

    // Rename based on type
    if (node_type == vxcore::NodeType::File) {
      err = folder_manager->RenameFile(node_path, new_name);
    } else {
      err = folder_manager->RenameFolder(node_path, new_name);
    }

    if (err != VXCORE_OK) {
      ctx->last_error = std::string("Rename '") + node_path + "' to '" + new_name +
                        "' failed: " + vxcore_error_message(err);
      return err;
    }

    // Refresh open buffer paths from metadata store.
    if (ctx->buffer_manager) {
      ctx->buffer_manager->UpdatePaths(notebook_id);
    }

    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

static VxCoreError MoveNode(VxCoreContextHandle context, const char *notebook_id,
                            const char *src_path, const char *dest_parent_path, bool managed_file) {
  if (!context || !notebook_id || !src_path || !dest_parent_path) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Convert empty dest_parent_path to "." for root folder
  std::string dest_path = dest_parent_path;
  if (dest_path.empty()) {
    dest_path = ".";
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

    // Detect node type without mutating cache/MetadataStore on bundled notebooks.
    vxcore::NodeType node_type;
    VxCoreError err = VXCORE_OK;
    if (auto *bundled = dynamic_cast<vxcore::BundledFolderManager *>(folder_manager)) {
      err = bundled->DetectNodeTypeDirect(src_path, node_type);
    } else {
      err = DetectNodeType(notebook, src_path, node_type);
    }
    if (err != VXCORE_OK) {
      ctx->last_error =
          std::string("Node not found: ") + src_path + " (" + vxcore_error_message(err) + ")";
      return err;
    }

    // Move based on type
    VxCoreError move_err;
    if (managed_file) {
      if (node_type != vxcore::NodeType::File) return VXCORE_ERR_INVALID_STATE;
      if (auto *bundled = dynamic_cast<vxcore::BundledFolderManager *>(folder_manager)) {
        move_err = bundled->MoveFile(src_path, dest_path, true);
      } else if (auto *raw = dynamic_cast<vxcore::RawFolderManager *>(folder_manager)) {
        move_err = raw->MoveFile(src_path, dest_path, true);
      } else {
        return VXCORE_ERR_UNSUPPORTED;
      }
    } else if (node_type == vxcore::NodeType::File) {
      move_err = folder_manager->MoveFile(src_path, dest_path);
    } else {
      move_err = folder_manager->MoveFolder(src_path, dest_path);
    }

    if (move_err != VXCORE_OK) {
      ctx->last_error = std::string("Move '") + src_path + "' to '" + dest_path +
                        "' failed: " + vxcore_error_message(move_err);
      return move_err;
    }

    // Refresh open buffer paths from metadata store.
    if (ctx->buffer_manager) {
      ctx->buffer_manager->UpdatePaths(notebook_id);
    }

    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_move(VxCoreContextHandle context, const char *notebook_id,
                                        const char *src_path, const char *dest_parent_path) {
  return MoveNode(context, notebook_id, src_path, dest_parent_path, false);
}

VXCORE_API VxCoreError vxcore_node_move_managed(VxCoreContextHandle context,
                                                const char *notebook_id, const char *src_path,
                                                const char *dest_parent_path) {
  return MoveNode(context, notebook_id, src_path, dest_parent_path, true);
}

VXCORE_API VxCoreError vxcore_node_copy(VxCoreContextHandle context, const char *notebook_id,
                                        const char *src_path, const char *dest_parent_path,
                                        const char *new_name, char **out_node_id) {
  if (!context || !notebook_id || !src_path || !dest_parent_path || !out_node_id) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Convert empty dest_parent_path to "." for root folder
  std::string dest_path = dest_parent_path;
  if (dest_path.empty()) {
    dest_path = ".";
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

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, src_path, node_type);
    if (err != VXCORE_OK) {
      ctx->last_error =
          std::string("Node not found: ") + src_path + " (" + vxcore_error_message(err) + ")";
      return err;
    }

    std::string target_name = new_name ? new_name : "";
    std::string node_id;

    // Copy based on type
    if (node_type == vxcore::NodeType::File) {
      err = folder_manager->CopyFile(src_path, dest_path, target_name, node_id);
    } else {
      err = folder_manager->CopyFolder(src_path, dest_path, target_name, node_id);
    }

    if (err != VXCORE_OK) {
      ctx->last_error = std::string("Copy '") + src_path + "' to '" + dest_path +
                        "' failed: " + vxcore_error_message(err);
      return err;
    }

    *out_node_id = vxcore_strdup(node_id.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_get_metadata(VxCoreContextHandle context,
                                                const char *notebook_id, const char *node_path,
                                                char **out_metadata_json) {
  if (!context || !notebook_id || !node_path || !out_metadata_json) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  vxcore::VxCoreContext *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    if (!notebook->IsHeadlessPathVisible(node_path)) return VXCORE_ERR_NOT_FOUND;

    vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
    if (!folder_manager) {
      ctx->last_error = "FolderManager not available";
      return VXCORE_ERR_INVALID_STATE;
    }

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, node_path, node_type);
    if (err == VXCORE_ERR_NOT_FOUND && notebook->GetType() == vxcore::NotebookType::Bundled) {
      bool is_folder = false;
      VxCoreError idx_err = folder_manager->ReloadAndCheckIndexed(node_path, &is_folder);
      if (idx_err != VXCORE_OK) {
        return idx_err;
      }
      node_type = is_folder ? vxcore::NodeType::Folder : vxcore::NodeType::File;
    } else if (err != VXCORE_OK) {
      return err;
    }

    // Reactive missing-content gate (bundled notebooks only): the node is
    // indexed in metadata but its content is gone from disk. Reload vx.json
    // from disk first so external index removals return NOT_FOUND instead of
    // falsely flagging a phantom.
    if (!folder_manager->NodeContentExistsOnDisk(node_path,
                                                 node_type == vxcore::NodeType::Folder)) {
      bool is_folder = false;
      VxCoreError recheck = folder_manager->ReloadAndCheckIndexed(node_path, &is_folder);
      if (recheck != VXCORE_OK) {
        return recheck;
      }
      node_type = is_folder ? vxcore::NodeType::Folder : vxcore::NodeType::File;
      if (!folder_manager->NodeContentExistsOnDisk(node_path, is_folder)) {
        ctx->last_error = "Node no longer exists on disk";
        return VXCORE_ERR_NODE_NOT_EXISTS;
      }
    }
    std::string metadata_json;

    // Get metadata based on type
    if (node_type == vxcore::NodeType::File) {
      err = folder_manager->GetFileMetadata(node_path, metadata_json);
    } else {
      err = folder_manager->GetFolderMetadata(node_path, metadata_json);
    }

    if (err != VXCORE_OK) {
      return err;
    }

    *out_metadata_json = vxcore_strdup(metadata_json.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_update_metadata(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *node_path,
                                                   const char *metadata_json) {
  if (!context || !notebook_id || !node_path || !metadata_json) {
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

    // Detect node type
    vxcore::NodeType node_type;
    VxCoreError err = DetectNodeType(notebook, node_path, node_type);
    if (err != VXCORE_OK) {
      return err;
    }

    // Update metadata based on type
    if (node_type == vxcore::NodeType::File) {
      return folder_manager->UpdateFileMetadata(node_path, metadata_json);
    } else {
      return folder_manager->UpdateFolderMetadata(node_path, metadata_json);
    }
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_index(VxCoreContextHandle context, const char *notebook_id,
                                         const char *node_path) {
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

    return folder_manager->IndexNode(node_path);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_node_unindex(VxCoreContextHandle context, const char *notebook_id,
                                           const char *node_path) {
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

    return folder_manager->UnindexNode(node_path);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    VXCORE_LOG_ERROR("Node API exception: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}
