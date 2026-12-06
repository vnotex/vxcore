#include <stdlib.h>
#include <string.h>
#include <vxcore/notebook_json_keys.h>

#include <filesystem>
#include <new>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "api/api_utils.h"
#include "core/buffer.h"
#include "core/buffer_manager.h"
#include "core/buffer_provider.h"
#include "core/context.h"
#include "core/folder_manager.h"
#include "core/memory_buffer_provider.h"
#include "core/metadata_store.h"
#include "core/notebook.h"
#include "core/notebook_manager.h"
#include "sync/git/git_error_translator.h"
#include "sync/git/git_handles.h"
#include "sync/git/libgit2_init.h"
#include "utils/base64.h"
#include "utils/buffer_read_timing.h"
#include "utils/file_utils.h"
#include "vxcore/vxcore.h"

namespace {

// Returns VXCORE_ERR_READ_ONLY if the buffer's owning notebook is read-only,
// VXCORE_OK otherwise (including when the buffer is unknown or has no notebook).
// Used to guard every vxcore_buffer_* function that performs a disk write.
// Defensive: a missing buffer or external (notebook-less) buffer is NOT
// flagged, allowing the downstream call to surface the usual not-found/
// unsupported error or proceed when no notebook is involved.
VxCoreError CheckBufferNotebookReadOnly(vxcore::VxCoreContext *ctx, const char *buffer_id) {
  if (!ctx || !ctx->buffer_manager || !buffer_id) {
    return VXCORE_OK;
  }
  auto *buffer = ctx->buffer_manager->GetBuffer(buffer_id);
  if (!buffer) {
    return VXCORE_OK;
  }
  if (buffer->IsReadOnly()) return VXCORE_ERR_READ_ONLY;
  auto *notebook = buffer->GetNotebook();
  if (notebook) return notebook->CheckWritable();
  return VXCORE_OK;
}

void AddBufferSourceInfo(const vxcore::Buffer &buffer, nlohmann::json &json) {
  json[vxcore::kJsonKeyIsVirtual] = buffer.IsVirtual();
  json[vxcore::kJsonKeyIsMemoryBacked] = buffer.IsMemoryBacked();
  json[vxcore::kJsonKeyCanSave] = buffer.CanSave();
  json[vxcore::kJsonKeyCanReload] = buffer.CanReload();
  if (buffer.IsMemoryBacked()) {
    json[vxcore::kJsonKeyDisplayName] = buffer.GetDisplayName();
    json[vxcore::kJsonKeyEditorType] = buffer.GetEditorType();
    json[vxcore::kJsonKeyReadOnly] = buffer.IsReadOnly();
    std::string base;
    if (buffer.GetProvider()->GetResourceBasePath(base) == VXCORE_OK) {
      json[vxcore::kJsonKeyResourceBasePath] = base;
    }
  }
  if (!buffer.IsEncrypted()) {
    return;
  }
  json[vxcore::kJsonKeyEncrypted] = true;
  const auto editor_type = buffer.GetAuthenticatedEditorType();
  if (!editor_type.empty()) {
    json[vxcore::kJsonKeyEditorType] = editor_type;
  }
}

// Resource calls borrow an existing buffer only, without loading its note body or
// acquiring keys. A session-restored protected note can still use plaintext assets.
VxCoreError GetResourceBuffer(vxcore::VxCoreContext *ctx, const char *buffer_id,
                              vxcore::Buffer *&out_buffer) {
  out_buffer = nullptr;
  if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
  out_buffer = ctx->buffer_manager->GetBuffer(buffer_id);
  if (!out_buffer) return VXCORE_ERR_BUFFER_NOT_FOUND;
  return out_buffer->GetProvider() ? VXCORE_OK : VXCORE_ERR_UNSUPPORTED;
}

// Do not put provider exceptions (which may contain names or content) in logs or
// shared context last_error. Concurrent callers use vxcore_error_message(error).
template <typename Function>
VxCoreError ResourceResult(Function &&function) {
  try {
    return function();
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::length_error &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::filesystem::filesystem_error &) {
    return VXCORE_ERR_IO;
  } catch (const std::ios_base::failure &) {
    return VXCORE_ERR_IO;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError ResolveGitLineEndingOverride(const std::string &full_path,
                                         VxCoreLineEnding &out_ending) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto target = fs::weakly_canonical(vxcore::PathFromUtf8(full_path), ec);
  if (ec) return VXCORE_ERR_IO;

  auto directory = target.parent_path();
  while (!directory.empty()) {
    // symlink_status also sees a dangling marker: never fall through to an outer repo.
    const auto marker = fs::symlink_status(directory / ".git", ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return VXCORE_ERR_IO;
    if (fs::exists(marker)) break;
    const auto parent = directory.parent_path();
    if (parent == directory) return VXCORE_OK;
    directory = parent;
  }
  if (directory.empty()) return VXCORE_OK;

  vxcore::LibGit2Init init;
  if (!vxcore::LibGit2Init::ok()) return VXCORE_ERR_GIT_INIT_FAILED;
  git_repository *raw_repo = nullptr;
  const auto directory_utf8 = vxcore::PathToUtf8(directory);
  int result = git_repository_open_ext(&raw_repo, directory_utf8.c_str(),
                                       GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
  vxcore::git_repositoryPtr repo(raw_repo);
  if (result < 0) return vxcore::TranslateGitError(result);
  const char *workdir = git_repository_workdir(repo.get());
  if (git_repository_is_bare(repo.get()) || !workdir) return VXCORE_ERR_INVALID_PARAM;
  const auto root = fs::weakly_canonical(vxcore::PathFromUtf8(workdir), ec);
  if (ec) return VXCORE_ERR_IO;
  const auto relative = target.lexically_relative(root);
  if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") {
    return VXCORE_ERR_INVALID_PARAM;
  }

  const auto relative_utf8 = vxcore::PathToGenericUtf8(relative);
  const char *names[] = {"text", "eol"};
  const char *values[2] = {};
  result = git_attr_get_many(values, repo.get(), GIT_ATTR_CHECK_FILE_THEN_INDEX,
                             relative_utf8.c_str(), 2, names);
  if (result < 0) return vxcore::TranslateGitError(result);
  if (GIT_ATTR_IS_FALSE(values[0]) || !GIT_ATTR_HAS_VALUE(values[1])) return VXCORE_OK;
  if (strcmp(values[1], "lf") == 0) {
    out_ending = VXCORE_LINE_ENDING_LF;
  } else if (strcmp(values[1], "crlf") == 0) {
    out_ending = VXCORE_LINE_ENDING_CRLF;
  }
  return VXCORE_OK;
}

}  // namespace

VXCORE_API VxCoreError vxcore_buffer_open(VxCoreContextHandle context, const char *notebook_id,
                                          const char *file_path, char **out_id) {
  if (out_id) {
    *out_id = nullptr;
  }
  if (!context || !file_path || !out_id) {
    return VXCORE_ERR_NULL_POINTER;
  }
  // notebook_id can be NULL for external files

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string nb_id = notebook_id ? notebook_id : "";

    // Reactive missing-content gate (bundled notebooks only): refuse to open a
    // buffer for a file that is indexed in metadata but whose content is gone
    // from disk. Only applies when a notebook context is present (external
    // files have an empty notebook_id and resolve their own absolute path).
    // The base FolderManager default returns true, so raw notebooks and any
    // other manager are unaffected without an explicit type branch here. This
    // does NOT change the already-open-buffer VXCORE_BUFFER_FILE_MISSING path.
    if (!nb_id.empty() && ctx->notebook_manager) {
      vxcore::Notebook *notebook = ctx->notebook_manager->GetNotebook(nb_id);
      if (notebook) {
        vxcore::FolderManager *folder_manager = notebook->GetFolderManager();
        if (folder_manager &&
            !folder_manager->NodeContentExistsOnDisk(file_path, /*is_folder=*/false)) {
          bool is_folder = false;
          VxCoreError recheck = folder_manager->ReloadAndCheckIndexed(file_path, &is_folder);
          if (recheck != VXCORE_OK) {
            return recheck;
          }
          if (is_folder) {
            return VXCORE_ERR_NOT_FOUND;
          }
          if (!folder_manager->NodeContentExistsOnDisk(file_path, /*is_folder=*/false)) {
            ctx->last_error = "Node no longer exists on disk";
            return VXCORE_ERR_NODE_NOT_EXISTS;
          }
        }
      }
    }

    std::string id;
    const auto error = ctx->buffer_manager->OpenBuffer(nb_id, file_path, id);
    if (error != VXCORE_OK) {
      return error;
    }
    *out_id = vxcore_strdup(id.c_str());
    if (!*out_id) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    vxcore::PersistSession(ctx);
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_open_virtual(VxCoreContextHandle context, const char *address,
                                                  char **out_id) {
  if (out_id) *out_id = nullptr;
  if (!context || !address || !out_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string id;
    const auto error = ctx->buffer_manager->OpenVirtualBuffer(address, id);
    if (error != VXCORE_OK) return error;
    *out_id = vxcore_strdup(id.c_str());
    return *out_id ? VXCORE_OK : VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_open_memory(VxCoreContextHandle context, const char *address,
                                                 const char *options_json, const void *initial_data,
                                                 size_t initial_size,
                                                 const VxCoreBufferContentCallbacks *callbacks,
                                                 char **out_id) {
  if (out_id) *out_id = nullptr;
  if (!context || !address || !options_json || !out_id || (!initial_data && initial_size)) {
    return VXCORE_ERR_NULL_POINTER;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  return ResourceResult([&]() -> VxCoreError {
    if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
    if (!ctx->buffer_manager->FindBufferByPath("", address).empty())
      return VXCORE_ERR_ALREADY_EXISTS;
    const auto options = nlohmann::json::parse(options_json, nullptr, false);
    if (options.is_discarded()) return VXCORE_ERR_JSON_PARSE;
    std::string id;
    const auto error = ctx->buffer_manager->OpenMemoryBuffer(
        address, options, initial_data, initial_size,
        callbacks ? *callbacks : VxCoreBufferContentCallbacks{}, id);
    if (error != VXCORE_OK) return error;
    *out_id = vxcore_strdup(id.c_str());
    if (!*out_id) {
      ctx->buffer_manager->CloseBuffer(id);
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    static_cast<vxcore::MemoryBufferProvider *>(ctx->buffer_manager->GetProvider(id))
        ->AdoptUserdata();
    return VXCORE_OK;
  });
}

VXCORE_API VxCoreError vxcore_buffer_prepare_save(VxCoreContextHandle context, const char *id,
                                                  VxCoreBufferSaveHandle *out_handle) {
  if (out_handle) *out_handle = nullptr;
  if (!context || !id || !out_handle) return VXCORE_ERR_NULL_POINTER;
  return ResourceResult([&]() -> VxCoreError {
    auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
    if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) return VXCORE_ERR_BUFFER_NOT_FOUND;
    std::unique_ptr<vxcore::BufferSaveSnapshot> snapshot;
    const auto error = buffer->PrepareSave(snapshot);
    if (error == VXCORE_OK) {
      *out_handle = reinterpret_cast<VxCoreBufferSaveHandle>(snapshot.release());
    }
    return error;
  });
}

VXCORE_API VxCoreError vxcore_buffer_prepare_note_link_save(
    VxCoreContextHandle context, const char *id, const void *body, size_t body_size,
    const char *utf8, size_t utf8_size, const char *draft_bindings_json,
    const char *expected_bindings_json, VxCoreBufferSaveHandle *out_handle) {
  if (out_handle) *out_handle = nullptr;
  if (!context || !id || !out_handle || (!body && body_size) || (!utf8 && utf8_size) ||
      !draft_bindings_json || !expected_bindings_json)
    return VXCORE_ERR_NULL_POINTER;
  return ResourceResult([&]() -> VxCoreError {
    auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
    if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
    const auto draft = nlohmann::json::parse(draft_bindings_json, nullptr, false);
    const auto expected = nlohmann::json::parse(expected_bindings_json, nullptr, false);
    if (draft.is_discarded() || expected.is_discarded()) return VXCORE_ERR_JSON_PARSE;
    std::unique_ptr<vxcore::BufferSaveSnapshot> snapshot;
    const auto error = ctx->buffer_manager->PrepareNoteLinkSave(
        id, body, body_size, std::string(utf8 ? utf8 : "", utf8_size), draft, expected, snapshot);
    if (error == VXCORE_OK) {
      *out_handle = reinterpret_cast<VxCoreBufferSaveHandle>(snapshot.release());
    }
    return error;
  });
}

VXCORE_API VxCoreError vxcore_buffer_save_status(VxCoreBufferSaveHandle handle,
                                                 bool *out_content_installed,
                                                 bool *out_body_durable,
                                                 bool *out_metadata_durable) {
  if (out_content_installed) *out_content_installed = false;
  if (out_body_durable) *out_body_durable = false;
  if (out_metadata_durable) *out_metadata_durable = false;
  if (!handle || !out_content_installed || !out_body_durable || !out_metadata_durable) {
    return VXCORE_ERR_NULL_POINTER;
  }
  if (out_content_installed == out_body_durable || out_content_installed == out_metadata_durable ||
      out_body_durable == out_metadata_durable)
    return VXCORE_ERR_INVALID_PARAM;
  return reinterpret_cast<vxcore::BufferSaveSnapshot *>(handle)->GetStatus(
      *out_content_installed, *out_body_durable, *out_metadata_durable);
}

VXCORE_API VxCoreError vxcore_buffer_execute_save(VxCoreBufferSaveHandle handle) {
  if (!handle) return VXCORE_ERR_NULL_POINTER;
  return ResourceResult(
      [&]() { return reinterpret_cast<vxcore::BufferSaveSnapshot *>(handle)->Execute(); });
}

VXCORE_API VxCoreError vxcore_buffer_complete_save(VxCoreContextHandle context, const char *id,
                                                   VxCoreBufferSaveHandle handle) {
  if (!context || !id || !handle) return VXCORE_ERR_NULL_POINTER;
  return ResourceResult([&]() -> VxCoreError {
    auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
    if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
    return ctx->buffer_manager->CompleteSave(
        id, *reinterpret_cast<vxcore::BufferSaveSnapshot *>(handle));
  });
}

VXCORE_API void vxcore_buffer_save_free(VxCoreBufferSaveHandle handle) {
  delete reinterpret_cast<vxcore::BufferSaveSnapshot *>(handle);
}

VXCORE_API VxCoreError vxcore_buffer_open_by_node_id(VxCoreContextHandle context,
                                                     const char *node_id, char **out_id) {
  if (!context || !node_id || !out_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  *out_id = nullptr;

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->notebook_manager || !ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string notebook_id;
    std::string relative_path;
    VxCoreError err = ctx->notebook_manager->ResolveNodeById(node_id, notebook_id, relative_path);
    if (err != VXCORE_OK) {
      ctx->last_error = err == VXCORE_ERR_NOT_FOUND ? "Node not found in any open notebook"
                                                    : "Node resolution failed";
      return err;
    }

    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }

    auto *store = notebook->GetMetadataStore();
    if (!store) {
      ctx->last_error = "Notebook metadata store not initialized";
      return VXCORE_ERR_NOT_INITIALIZED;
    }

    if (!store->GetFileByPath(relative_path)) {
      ctx->last_error = "Node is not a file";
      return VXCORE_ERR_NOT_FOUND;
    }

    std::string id;
    err = ctx->buffer_manager->OpenBuffer(notebook_id, relative_path, id);
    if (err != VXCORE_OK) {
      return err;
    }
    *out_id = vxcore_strdup(id.c_str());
    if (!*out_id) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    vxcore::PersistSession(ctx);
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_close(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    bool success = ctx->buffer_manager->CloseBuffer(id);
    if (!success) {
      ctx->last_error = "Buffer not found";
      return VXCORE_ERR_BUFFER_NOT_FOUND;
    }
    vxcore::PersistSession(ctx);
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get(VxCoreContextHandle context, const char *id,
                                         char **out_json) {
  if (!context || !id || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) {
      ctx->last_error = "Buffer not found";
      return VXCORE_ERR_BUFFER_NOT_FOUND;
    }

    // Build JSON manually (Buffer is now a class, not struct with ToJson)
    nlohmann::json json = nlohmann::json::object();
    json[vxcore::kJsonKeyId] = buffer->GetId();
    json[vxcore::kJsonKeyNotebookId] = buffer->GetNotebookId();
    json["filePath"] = buffer->GetFilePath();
    json["revision"] = buffer->GetRevision();
    json["modified"] = buffer->IsModified();
    json["state"] = static_cast<int>(buffer->GetState());
    json[vxcore::kJsonKeyMetadata] = buffer->GetMetadata();
    json["lastModifiedTime"] = buffer->GetLastModifiedTime();
    json["contentLoaded"] = buffer->IsContentLoaded();
    AddBufferSourceInfo(*buffer, json);
    // Note: content field omitted (retrieved separately via get_content APIs)

    std::string json_str = json.dump();
    *out_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_line_ending_override(VxCoreContextHandle context,
                                                              const char *id,
                                                              VxCoreLineEnding *out_ending) {
  if (out_ending) *out_ending = VXCORE_LINE_ENDING_UNSPECIFIED;
  if (!context || !id || !out_ending) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  return ResourceResult([&]() -> VxCoreError {
    if (!ctx->buffer_manager) return VXCORE_ERR_NOT_INITIALIZED;
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) return VXCORE_ERR_BUFFER_NOT_FOUND;
    if (buffer->IsVirtual()) return VXCORE_OK;
    const auto *notebook = buffer->GetNotebook();
    if (notebook && notebook->GetType() == vxcore::NotebookType::Bundled) {
      const auto &metadata = notebook->GetConfig().metadata;
      const auto ending = metadata.find(vxcore::kJsonKeyLineEnding);
      if (ending != metadata.end() && ending->is_string()) {
        const auto &value = ending->get_ref<const std::string &>();
        if (value == "lf")
          *out_ending = VXCORE_LINE_ENDING_LF;
        else if (value == "crlf")
          *out_ending = VXCORE_LINE_ENDING_CRLF;
        else if (value == "cr")
          *out_ending = VXCORE_LINE_ENDING_CR;
      }
      return VXCORE_OK;
    }
    if (buffer->IsEncrypted()) return VXCORE_OK;
    const auto path = buffer->ResolveFullPath();
    return path.empty() ? VXCORE_OK : ResolveGitLineEndingOverride(path, *out_ending);
  });
}

VXCORE_API VxCoreError vxcore_buffer_list(VxCoreContextHandle context, char **out_json) {
  if (!context || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto buffers = ctx->buffer_manager->ListBuffers();
    nlohmann::json json = nlohmann::json::array();
    for (const auto *buf : buffers) {
      nlohmann::json buf_json = nlohmann::json::object();
      buf_json[vxcore::kJsonKeyId] = buf->GetId();
      buf_json[vxcore::kJsonKeyNotebookId] = buf->GetNotebookId();
      buf_json["filePath"] = buf->GetFilePath();
      buf_json["revision"] = buf->GetRevision();
      buf_json["modified"] = buf->IsModified();
      buf_json["state"] = static_cast<int>(buf->GetState());
      buf_json[vxcore::kJsonKeyMetadata] = buf->GetMetadata();
      buf_json["lastModifiedTime"] = buf->GetLastModifiedTime();
      buf_json["contentLoaded"] = buf->IsContentLoaded();
      AddBufferSourceInfo(*buf, buf_json);
      json.push_back(buf_json);
    }
    std::string json_str = json.dump();
    *out_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_save(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject save if the owning notebook is read-only. Performed AFTER the
    // input/context null-checks above but BEFORE any disk I/O so the on-disk
    // file is byte-for-byte unchanged and the buffer's dirty flag is preserved
    // (caller can re-attempt or surface an error to the UI).
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    VxCoreError err = ctx->buffer_manager->SaveBuffer(id);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to save buffer";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_reload(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    VxCoreError err = ctx->buffer_manager->ReloadBuffer(id);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to reload buffer";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_check_external_changes(VxCoreContextHandle context,
                                                            const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    VxCoreError err = ctx->buffer_manager->CheckExternalChanges(id);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to check external changes";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_content(VxCoreContextHandle context, const char *id,
                                                 char **out_json) {
  if (!context || !id || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    const void *data;
    size_t size;
    VxCoreError err = ctx->buffer_manager->GetBufferContent(id, &data, &size);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get buffer content";
      return err;
    }

    // Convert to base64 string for JSON transport
    std::string encoded = vxcore::Base64Encode(static_cast<const uint8_t *>(data), size);

    nlohmann::json json = nlohmann::json::object();
    json["content"] = encoded;
    json["size"] = size;
    std::string json_str = json.dump();
    *out_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_set_content(VxCoreContextHandle context, const char *id,
                                                 const char *content_json) {
  if (!context || !id || !content_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    nlohmann::json json = nlohmann::json::parse(content_json);
    if (!json.contains("content") || !json["content"].is_string()) {
      ctx->last_error = "Invalid content JSON: missing 'content' field";
      return VXCORE_ERR_JSON_PARSE;
    }

    std::string encoded = json["content"].get<std::string>();
    std::vector<uint8_t> data = vxcore::Base64Decode(encoded);
    if (data.empty() && !encoded.empty()) {
      ctx->last_error = "Invalid base64 content";
      return VXCORE_ERR_JSON_PARSE;
    }

    VxCoreError err = ctx->buffer_manager->SetBufferContent(id, data.data(), data.size());
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to set buffer content";
    }
    return err;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_content_raw(VxCoreContextHandle context, const char *id,
                                                     const void **out_data, size_t *out_size) {
  vxcore::BufferReadTiming timing;
  if (!context || !id || !out_data || !out_size) {
    return timing.Finish(VXCORE_ERR_NULL_POINTER);
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return timing.Finish(VXCORE_ERR_NOT_INITIALIZED);
  }

  try {
    VxCoreError err = ctx->buffer_manager->GetBufferContent(id, out_data, out_size);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get buffer content";
    }
    return timing.Finish(err);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return timing.Finish(VXCORE_ERR_UNKNOWN);
  }
}

VXCORE_API VxCoreError vxcore_buffer_set_content_raw(VxCoreContextHandle context, const char *id,
                                                     const void *data, size_t size) {
  if (!context || !id || (!data && size != 0)) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    VxCoreError err = ctx->buffer_manager->SetBufferContent(id, data, size);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to set buffer content";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_state(VxCoreContextHandle context, const char *id,
                                               VxCoreBufferState *out_state) {
  if (!context || !id || !out_state) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) {
      ctx->last_error = "Buffer not found";
      return VXCORE_ERR_BUFFER_NOT_FOUND;
    }

    *out_state = buffer->GetState();
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_is_modified(VxCoreContextHandle context, const char *id,
                                                 int *out_modified) {
  if (!context || !id || !out_modified) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) {
      ctx->last_error = "Buffer not found";
      return VXCORE_ERR_BUFFER_NOT_FOUND;
    }

    *out_modified = buffer->IsModified() ? 1 : 0;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_revision(VxCoreContextHandle context, const char *id,
                                                  int *out_revision) {
  if (!context || !id || !out_revision) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *buffer = ctx->buffer_manager->GetBuffer(id);
    if (!buffer) {
      ctx->last_error = "Buffer not found";
      return VXCORE_ERR_BUFFER_NOT_FOUND;
    }

    *out_revision = buffer->GetRevision();
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

// ============ Buffer Backup Operations ============

VXCORE_API VxCoreError vxcore_buffer_write_backup(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    return ctx->buffer_manager->WriteBackup(id);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_has_backup(VxCoreContextHandle context, const char *id,
                                                int *out_has_backup) {
  if (!context || !id || !out_has_backup) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    bool has_backup = false;
    VxCoreError err = ctx->buffer_manager->HasBackup(id, has_backup);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to check backup";
      return err;
    }

    *out_has_backup = has_backup ? 1 : 0;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_recover_backup(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    return ctx->buffer_manager->RecoverBackup(id);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_discard_backup(VxCoreContextHandle context, const char *id) {
  if (!context || !id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    return ctx->buffer_manager->DiscardBackup(id);
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_backup_path(VxCoreContextHandle context, const char *id,
                                                     char **out_path) {
  if (!context || !id || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string path;
    VxCoreError err = ctx->buffer_manager->GetBackupPath(id, path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get backup path";
      return err;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

// ============ Buffer Asset Operations (Filesystem Only) ============

VXCORE_API VxCoreError vxcore_buffer_insert_asset_raw(VxCoreContextHandle context,
                                                      const char *buffer_id, const char *asset_name,
                                                      const void *data, size_t data_size,
                                                      char **out_relative_path) {
  if (!context || !buffer_id || !asset_name || !data || !out_relative_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }
    std::vector<uint8_t> data_vec(static_cast<const uint8_t *>(data),
                                  static_cast<const uint8_t *>(data) + data_size);
    std::string relative_path;
    VxCoreError err = provider->InsertAssetRaw(asset_name, data_vec, relative_path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to insert asset";
      return err;
    }

    *out_relative_path = vxcore_strdup(relative_path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_insert_asset(VxCoreContextHandle context,
                                                  const char *buffer_id, const char *source_path,
                                                  char **out_relative_path) {
  if (!context || !buffer_id || !source_path || !out_relative_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string relative_path;
    VxCoreError err = provider->InsertAsset(source_path, relative_path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to insert asset";
      return err;
    }

    *out_relative_path = vxcore_strdup(relative_path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_delete_asset(VxCoreContextHandle context,
                                                  const char *buffer_id,
                                                  const char *relative_path) {
  if (!context || !buffer_id || !relative_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    VxCoreError err = provider->DeleteAsset(relative_path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to delete asset";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_assets_folder(VxCoreContextHandle context,
                                                       const char *buffer_id, char **out_path) {
  if (!context || !buffer_id || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string path;
    VxCoreError err = provider->GetAssetsFolder(path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get assets folder";
      return err;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_resource_base_path(VxCoreContextHandle context,
                                                            const char *buffer_id,
                                                            char **out_path) {
  if (!context || !buffer_id || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string path;
    VxCoreError err = provider->GetResourceBasePath(path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get resource base path";
      return err;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

// ============ Buffer Resources (Plaintext Files) ============

VXCORE_API VxCoreError vxcore_buffer_read_resource(VxCoreContextHandle context,
                                                   const char *buffer_id, const char *resource_url,
                                                   VxCoreResourceReadCallback callback,
                                                   void *userdata) {
  if (!context || !buffer_id || !resource_url || !callback) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  return ResourceResult([&]() -> VxCoreError {
    vxcore::Buffer *buffer = nullptr;
    auto error = GetResourceBuffer(ctx, buffer_id, buffer);
    if (error != VXCORE_OK) return error;
    std::vector<uint8_t> bytes;
    error = buffer->GetProvider()->ReadResource(resource_url, bytes);
    if (error != VXCORE_OK) return error;
    callback(bytes.empty() ? nullptr : bytes.data(), bytes.size(), userdata);
    return VXCORE_OK;
  });
}

VXCORE_API VxCoreError vxcore_buffer_export_resource(VxCoreContextHandle context,
                                                     const char *buffer_id,
                                                     const char *resource_url,
                                                     const char *destination_path) {
  if (!context || !buffer_id || !resource_url || !destination_path) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  return ResourceResult([&]() -> VxCoreError {
    vxcore::Buffer *buffer = nullptr;
    auto error = GetResourceBuffer(ctx, buffer_id, buffer);
    if (error != VXCORE_OK) return error;
    const auto destination = vxcore::PathFromUtf8(destination_path);
    if (!destination.is_absolute()) return VXCORE_ERR_INVALID_PARAM;
    const auto *notebook = buffer->GetNotebook();
    if (notebook && vxcore::IsPathWithin(notebook->GetRootFolder(), destination_path, true)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    std::vector<uint8_t> bytes;
    error = buffer->GetProvider()->ReadResource(resource_url, bytes);
    if (error != VXCORE_OK) return error;
    vxcore::AtomicFileWriter writer(destination);
    error = writer.Open();
    if (error == VXCORE_OK) error = writer.Write(bytes.data(), bytes.size());
    if (error == VXCORE_OK) error = writer.Commit();
    return error;
  });
}

// ============ Buffer Attachment Operations (Filesystem + Metadata) ============

VXCORE_API VxCoreError vxcore_buffer_insert_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id,
                                                       const char *source_path,
                                                       char **out_filename) {
  if (!context || !buffer_id || !source_path || !out_filename) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string filename;
    VxCoreError err = provider->InsertAttachment(source_path, filename);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to insert attachment";
      return err;
    }

    *out_filename = vxcore_strdup(filename.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_delete_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id,
                                                       const char *filename) {
  if (!context || !buffer_id || !filename) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    VxCoreError err = provider->DeleteAttachment(filename);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to delete attachment";
    }
    return err;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_rename_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id,
                                                       const char *old_filename,
                                                       const char *new_filename,
                                                       char **out_new_filename) {
  if (!context || !buffer_id || !old_filename || !new_filename || !out_new_filename) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    // Reject the disk-write if the owning notebook is read-only.
    VxCoreError ro_err = CheckBufferNotebookReadOnly(ctx, buffer_id);
    if (ro_err != VXCORE_OK) {
      return ro_err;
    }

    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string actual_new_filename;
    VxCoreError err = provider->RenameAttachment(old_filename, new_filename, actual_new_filename);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to rename attachment";
      return err;
    }

    *out_new_filename = vxcore_strdup(actual_new_filename.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_list_attachments(VxCoreContextHandle context,
                                                      const char *buffer_id,
                                                      char **out_attachments_json) {
  if (!context || !buffer_id || !out_attachments_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::vector<std::string> filenames;
    VxCoreError err = provider->ListAttachments(filenames);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to list attachments";
      return err;
    }

    nlohmann::json json_array = nlohmann::json::array();
    for (const auto &filename : filenames) {
      json_array.push_back(filename);
    }

    std::string json_str = json_array.dump();
    *out_attachments_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_list_unindexed_attachments(VxCoreContextHandle context,
                                                                const char *buffer_id,
                                                                char **out_attachments_json) {
  if (out_attachments_json) {
    *out_attachments_json = nullptr;
  }
  if (!context || !buffer_id || !out_attachments_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::vector<std::string> filenames;
    VxCoreError err = provider->ListUnindexedAttachments(filenames);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to list unindexed attachments";
      return err;
    }

    nlohmann::json json_array = nlohmann::json::array();
    for (const auto &filename : filenames) {
      json_array.push_back(filename);
    }

    std::string json_str = json_array.dump();
    *out_attachments_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = std::string("JSON error: ") + e.what();
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_buffer_get_attachments_folder(VxCoreContextHandle context,
                                                            const char *buffer_id,
                                                            char **out_path) {
  if (!context || !buffer_id || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->buffer_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto *provider = ctx->buffer_manager->GetProvider(buffer_id);
    if (!provider) {
      ctx->last_error = "Buffer provider not available (unsupported notebook type)";
      return VXCORE_ERR_UNSUPPORTED;
    }

    std::string path;
    VxCoreError err = provider->GetAttachmentsFolder(path);
    if (err != VXCORE_OK) {
      ctx->last_error = "Failed to get attachments folder";
      return err;
    }

    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = std::string("Exception: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}
