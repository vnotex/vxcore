#include <stdlib.h>

#include <utility>

#include "api_utils.h"
#include "core/activity_manager.h"
#include "core/buffer_manager.h"
#include "core/config_manager.h"
#include "core/context.h"
#include "core/datetime_names.h"
#include "core/event_manager.h"
#include "core/notebook_manager.h"
#include "core/snippet_manager.h"
#include "core/template_manager.h"
#include "core/vxcore_config.h"
#include "core/work_queue.h"
#include "core/workspace_manager.h"
#include "platform/path_provider.h"
#include "search/search_queue_name.h"
#include "sync/sync_backend_registry.h"
#include "sync/sync_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "vxcore/vxcore.h"
#include "vxcore/vxcore_log.h"

VXCORE_API VxCoreVersion vxcore_get_version(void) {
  VxCoreVersion version = {0, 1, 0};
  return version;
}

VXCORE_API const char *vxcore_get_version_string(void) { return "0.1.0"; }

VXCORE_API void vxcore_set_test_mode(int enabled) {
  vxcore::ConfigManager::SetTestMode(enabled != 0);
}

VXCORE_API int vxcore_is_test_mode(void) { return vxcore::ConfigManager::IsTestMode() ? 1 : 0; }

VXCORE_API void vxcore_clear_test_directory(void) { vxcore::ConfigManager::ClearTestDirectory(); }

VXCORE_API void vxcore_set_app_info(const char *org_name, const char *app_name) {
  if (!org_name || !app_name) {
    return;
  }
  vxcore::ConfigManager::SetAppInfo(org_name, app_name);
}

VXCORE_API void vxcore_get_execution_file_path(char **out_path) {
  if (!out_path) {
    return;
  }
  try {
    std::filesystem::path exe_path = vxcore::PathProvider::GetExecutionFilePath();
    *out_path = vxcore_strdup(vxcore::PathToUtf8(exe_path).c_str());
  } catch (...) {
    *out_path = nullptr;
  }
}

VXCORE_API void vxcore_get_execution_folder_path(char **out_path) {
  if (!out_path) {
    return;
  }
  try {
    std::filesystem::path exe_path = vxcore::PathProvider::GetExecutionFolderPath();
    *out_path = vxcore_strdup(vxcore::PathToUtf8(exe_path).c_str());
  } catch (...) {
    *out_path = nullptr;
  }
}

VXCORE_API const char *vxcore_error_message(VxCoreError error) {
  switch (error) {
    case VXCORE_OK:
      return "Success";
    case VXCORE_ERR_INVALID_PARAM:
      return "Invalid parameter";
    case VXCORE_ERR_NULL_POINTER:
      return "Null pointer";
    case VXCORE_ERR_OUT_OF_MEMORY:
      return "Out of memory";
    case VXCORE_ERR_NOT_FOUND:
      return "Not found";
    case VXCORE_ERR_ALREADY_EXISTS:
      return "Already exists";
    case VXCORE_ERR_IO:
      return "I/O error";
    case VXCORE_ERR_DATABASE:
      return "Database error";
    case VXCORE_ERR_JSON_PARSE:
      return "JSON parse error";
    case VXCORE_ERR_JSON_SERIALIZE:
      return "JSON serialize error";
    case VXCORE_ERR_INVALID_STATE:
      return "Invalid state";
    case VXCORE_ERR_NOT_INITIALIZED:
      return "Not initialized";
    case VXCORE_ERR_ALREADY_INITIALIZED:
      return "Already initialized";
    case VXCORE_ERR_PERMISSION_DENIED:
      return "Permission denied";
    case VXCORE_ERR_UNSUPPORTED:
      return "Unsupported operation";
    case VXCORE_ERR_NOT_IMPLEMENTED:
      return "Not implemented";
    case VXCORE_ERR_BUFFER_NOT_FOUND:
      return "Buffer not found";
    case VXCORE_ERR_WORKSPACE_NOT_FOUND:
      return "Workspace not found";
    case VXCORE_ERR_FILE_CHANGED_OUTSIDE:
      return "File changed outside";
    case VXCORE_ERR_BUFFER_ALREADY_OPEN:
      return "Buffer already open";
    case VXCORE_ERR_CANCELLED:
      return "Operation was cancelled";
    case VXCORE_ERR_SYNC_IN_PROGRESS:
      return "Sync operation in progress";
    case VXCORE_ERR_SYNC_CONFLICT:
      return "Unresolved sync conflicts";
    case VXCORE_ERR_SYNC_AUTH_FAILED:
      return "Sync authentication failed";
    case VXCORE_ERR_SYNC_NETWORK:
      return "Sync network error";
    case VXCORE_ERR_SYNC_NOT_ENABLED:
      return "Sync not enabled for this notebook";
    case VXCORE_ERR_READ_ONLY:
      return "Notebook is read-only";
    case VXCORE_ERR_PERMUTATION_MISMATCH:
      return "Submitted order is not an exact permutation of existing children";
    case VXCORE_ERR_NODE_NOT_EXISTS:
      return "Node no longer exists on disk";
    case VXCORE_ERR_ENCRYPTION_LOCKED:
      return "Encrypted content is locked";
    case VXCORE_ERR_ENCRYPTION_AUTH_FAILED:
      return "Unable to unlock: incorrect password or damaged key data";
    case VXCORE_ERR_ENCRYPTION_FORMAT:
      return "Invalid or unsupported encrypted data; legacy encrypted assets are not supported";
    case VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED:
      return "Encryption recovery is required";
    case VXCORE_ERR_ENCRYPTION_SYNC_STATE:
      return "Cannot check encryption key conflicts in the notebook's local Git sync data "
             "(vx_notebook/vx_sync). Check folder permissions and repair the local sync "
             "repository before retrying. Do not delete encryption.vne or Git history.";
    case VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED:
      return "Note-link save recovery is required. Preserve the recovery journal and reopen "
             "the notebook after resolving the file or permission issue.";
    case VXCORE_ERR_BUSY:
      return "Notebook storage is busy";
    case VXCORE_ERR_MUTATION_RECOVERY_REQUIRED:
      return "A published file mutation requires recovery";
    case VXCORE_ERR_INTENT_RECOVERY_REQUIRED:
      return "An offline journal requires recovery. Reopen the notebook in VNote.";
    default:
      return "Unknown error";
  }
}

namespace vxcore {

static VxCoreError FinishStartup(VxCoreContext *ctx, bool headless = false,
                                 const char *const *notebook_ids = nullptr, size_t count = 0,
                                 ConfigManager::OwnerMode owner = ConfigManager::OwnerMode::None) {
  if (ctx->startup != VxCoreContext::Startup::Pending) return VXCORE_ERR_INVALID_STATE;
  ctx->startup = VxCoreContext::Startup::Starting;
  if (owner != ConfigManager::OwnerMode::None && !ctx->admission) return VXCORE_ERR_INVALID_STATE;
  // One-shot explicit registration of built-in sync backends. Idempotent
  // (first-wins inside SyncBackendRegistry::Register) so safe to call on
  // every context_create. Replaces the previous static-init token in
  // git_sync_backend.cpp which MSVC /OPT:REF dead-stripped from vnote.exe.
  vxcore::RegisterBuiltinBackends(vxcore::SyncBackendRegistry::Instance());

  VxCoreError err = ctx->config_manager->LoadConfigs(headless, owner);
  if (err != VXCORE_OK) {
    return err;
  }

  ctx->notebook_manager = std::make_unique<vxcore::NotebookManager>(
      ctx->config_manager.get(), ctx->admission, ctx->admission_userdata);
  err = ctx->notebook_manager->LoadOpenNotebooks(notebook_ids, count);
  if (err != VXCORE_OK) return err;
  ctx->buffer_manager = std::make_unique<vxcore::BufferManager>(ctx->config_manager.get(),
                                                                ctx->notebook_manager.get());
  // A partially initialized context may be destroyed after the startup lock is
  // released. Only a fully operational context may save the session on teardown.
  ctx->buffer_manager->SetShutdownCalled(true);
  ctx->workspace_manager = std::make_unique<vxcore::WorkspaceManager>(ctx->config_manager.get(),
                                                                      ctx->buffer_manager.get());
  ctx->workspace_manager->SetShutdownCalled(true);
  ctx->template_manager = std::make_unique<vxcore::TemplateManager>(ctx->config_manager.get());
  ctx->snippet_manager = std::make_unique<vxcore::SnippetManager>(ctx->config_manager.get());
  ctx->sync_manager = std::make_unique<vxcore::SyncManager>(ctx->notebook_manager.get());
  ctx->work_queue_manager = std::make_unique<vxcore::WorkQueueManager>();
  // Pre-create the content-search queue so caller-helps-drain threads never
  // spin on an absent queue.
  ctx->work_queue_manager->GetOrCreate(vxcore::kSearchQueueName);
  ctx->event_manager = std::make_unique<vxcore::EventManager>();
  ctx->notebook_manager->SetEventManager(ctx->event_manager.get());
  ctx->buffer_manager->SetEventManager(ctx->event_manager.get());
  if (headless) {
    // Keep the destructor save guards armed. Search has its queue; no sync
    // subscriptions or activity database are needed for saved reads.
    ctx->startup = VxCoreContext::Startup::Ready;
    return VXCORE_OK;
  }
  ctx->sync_manager->SetEventManager(ctx->event_manager.get());
  ctx->sync_manager->SetWorkQueueManager(ctx->work_queue_manager.get());

  // Activity tracking: app-global, standalone activity.db under LocalData.
  // Mirror the SyncManager wiring pattern (subscribe to EventManager). A
  // failed Initialize is non-fatal -- activity is a best-effort side feature,
  // so the context is still returned; record/query C API calls will report
  // VXCORE_ERR_INVALID_STATE until a later successful init.
  ctx->activity_manager = std::make_unique<vxcore::ActivityManager>(
      ctx->config_manager.get(), ctx->notebook_manager.get());
  if (ctx->activity_manager->Initialize() == VXCORE_OK) {
    ctx->activity_manager->SetEventManager(ctx->event_manager.get());
  } else {
    VXCORE_LOG_WARN("Activity tracking disabled: failed to initialize activity.db");
  }

  ctx->workspace_manager->SetShutdownCalled(false);
  ctx->buffer_manager->SetShutdownCalled(false);
  ctx->startup = VxCoreContext::Startup::Ready;
  return VXCORE_OK;
}

VxCoreError InitializeContext(std::unique_ptr<vxcore::ConfigManager> config_manager,
                              VxCoreContextHandle *out_context) {
  auto ctx = std::make_unique<VxCoreContext>();
  ctx->config_manager = std::move(config_manager);
  const auto err = FinishStartup(ctx.get());
  if (err != VXCORE_OK) return err;
  *out_context = reinterpret_cast<VxCoreContextHandle>(ctx.release());
  return VXCORE_OK;
}

}  // namespace vxcore

VXCORE_API VxCoreError vxcore_context_create(const char *config_json,
                                             VxCoreContextHandle *out_context) {
  (void)config_json;
  if (!out_context) return VXCORE_ERR_NULL_POINTER;
  try {
    return vxcore::InitializeContext(std::make_unique<vxcore::ConfigManager>(), out_context);
  } catch (...) {
    // Preserve the legacy factory's exception-to-error contract.
    return VXCORE_ERR_OUT_OF_MEMORY;
  }
}

VXCORE_API VxCoreError vxcore_context_begin_startup(VxCoreContextHandle *out_context) {
  if (!out_context) return VXCORE_ERR_NULL_POINTER;
  *out_context = nullptr;
  try {
    auto ctx = std::make_unique<vxcore::VxCoreContext>();
    ctx->config_manager = std::make_unique<vxcore::ConfigManager>();
    *out_context = reinterpret_cast<VxCoreContextHandle>(ctx.release());
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VXCORE_API VxCoreError vxcore_context_set_notebook_admission(VxCoreContextHandle context,
                                                             VxCoreNotebookAdmission admission,
                                                             void *userdata) {
  if (!context || !admission) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (ctx->startup != vxcore::VxCoreContext::Startup::Pending) return VXCORE_ERR_INVALID_STATE;
  ctx->admission = admission;
  ctx->admission_userdata = userdata;
  return VXCORE_OK;
}

static VxCoreError FinishContextStartup(
    VxCoreContextHandle context, bool headless, const char *const *notebook_ids, size_t count,
    vxcore::ConfigManager::OwnerMode owner = vxcore::ConfigManager::OwnerMode::None) {
  if (!context) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!notebook_ids && count) return VXCORE_ERR_NULL_POINTER;
  for (size_t i = 0; i < count; ++i) {
    if (!notebook_ids[i]) return VXCORE_ERR_NULL_POINTER;
    if (!*notebook_ids[i]) return VXCORE_ERR_INVALID_PARAM;
  }
  try {
    return vxcore::FinishStartup(ctx, headless, notebook_ids, count, owner);
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::filesystem::filesystem_error &) {
    return VXCORE_ERR_IO;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_finish_startup(VxCoreContextHandle context) {
  return FinishContextStartup(context, false, nullptr, 0);
}

VXCORE_API VxCoreError vxcore_context_finish_headless_startup(VxCoreContextHandle context,
                                                              const char *const *notebook_ids,
                                                              size_t count) {
  return FinishContextStartup(context, true, notebook_ids, count);
}

VXCORE_API VxCoreError vxcore_context_finish_owner_startup(VxCoreContextHandle context,
                                                           bool registration) {
  using Mode = vxcore::ConfigManager::OwnerMode;
  return FinishContextStartup(context, true, nullptr, 0,
                              registration ? Mode::Registration : Mode::Mutation);
}

VXCORE_API void vxcore_context_destroy(VxCoreContextHandle context) {
  if (context) {
    auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
    delete ctx;
  }
}

VXCORE_API VxCoreError vxcore_prepare_shutdown(VxCoreContextHandle context) {
  if (!context) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  // Idempotency guard: no-op if already shut down
  if (ctx->shutdown_called || ctx->startup != vxcore::VxCoreContext::Startup::Ready ||
      ctx->config_manager->IsHeadless()) {
    return VXCORE_OK;
  }

  try {
    // Update in-memory session config (no disk write yet)
    if (ctx->buffer_manager) {
      ctx->buffer_manager->UpdateSessionBuffers();
      ctx->buffer_manager->SetShutdownCalled(true);
    }

    if (ctx->workspace_manager) {
      ctx->workspace_manager->UpdateSessionWorkspaces();
      ctx->workspace_manager->SetShutdownCalled(true);
    }

    // Single atomic write to disk
    if (ctx->config_manager) {
      ctx->config_manager->SaveSessionConfig();
    }

    ctx->shutdown_called = true;
    VXCORE_LOG_DEBUG("Shutdown complete: session state saved");
    return VXCORE_OK;
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Shutdown failed: %s", e.what());
    ctx->last_error = std::string("Shutdown failed: ") + e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_cancel_shutdown(VxCoreContextHandle context) {
  if (!context) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  // No-op if not in shutdown state.
  if (!ctx->shutdown_called) {
    return VXCORE_OK;
  }

  ctx->shutdown_called = false;

  if (ctx->buffer_manager) {
    ctx->buffer_manager->SetShutdownCalled(false);
  }

  if (ctx->workspace_manager) {
    ctx->workspace_manager->SetShutdownCalled(false);
  }

  VXCORE_LOG_DEBUG("Shutdown cancelled: normal operation resumed");
  return VXCORE_OK;
}

VXCORE_API VxCoreError vxcore_context_get_last_error(VxCoreContextHandle context,
                                                     const char **out_message) {
  if (!context || !out_message) {
    return VXCORE_ERR_NULL_POINTER;
  }
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  *out_message = nullptr;
  try {
    thread_local std::string snapshot;
    ctx->last_error.CopyTo(snapshot);
    *out_message = snapshot.c_str();
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_set_locale(VxCoreContextHandle context,
                                                 const char *locale) {
  if (!context) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    // NULL/empty is valid and means English.
    ctx->locale = vxcore::CanonicalizeLocale(locale ? std::string(locale) : std::string());
    if (ctx->snippet_manager) {
      ctx->snippet_manager->SetLocale(ctx->locale);
    }
    return VXCORE_OK;
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("vxcore_context_set_locale failed: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_locale(VxCoreContextHandle context, char **out_locale) {
  if (!context || !out_locale) {
    return VXCORE_ERR_NULL_POINTER;
  }

  *out_locale = nullptr;

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    *out_locale = vxcore_strdup(ctx->locale.c_str());
    if (!*out_locale) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("vxcore_context_get_locale failed: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_data_path(VxCoreContextHandle context,
                                                    VxCoreDataLocation location, char **out_path) {
  if (!context || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string path = ctx->config_manager->GetDataPath(location);
    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_config_path(VxCoreContextHandle context,
                                                      char **out_path) {
  if (!context || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string path = ctx->config_manager->GetConfigPath();
    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_session_config_path(VxCoreContextHandle context,
                                                              char **out_path) {
  if (!context || !out_path) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string path = ctx->config_manager->GetSessionConfigPath();
    *out_path = vxcore_strdup(path.c_str());
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_config(VxCoreContextHandle context, char **out_json) {
  if (!context || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    nlohmann::json json = ctx->config_manager->GetConfig().ToJson();
    std::string json_str = json.dump(2);
    *out_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_update_config(VxCoreContextHandle context,
                                                    const char *config_json) {
  if (!context || !config_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }
  if (ctx->startup != vxcore::VxCoreContext::Startup::Ready || ctx->config_manager->IsHeadless()) {
    return VXCORE_ERR_READ_ONLY;
  }

  try {
    auto incoming = nlohmann::json::parse(config_json);
    if (!incoming.is_object()) {
      ctx->last_error = "Config JSON must be an object";
      return VXCORE_ERR_INVALID_PARAM;
    }

    auto &config = ctx->config_manager->GetConfig();
    // Merge incoming fields over the current serialized config, then
    // re-deserialize. This updates any recognized top-level keys
    // (version, search, fileTypes, recoverLastSession) the caller
    // supplied while preserving fields the caller did not mention.
    // Unknown keys are ignored by FromJson and therefore dropped.
    nlohmann::json merged = config.ToJson();
    merged.merge_patch(incoming);
    config = vxcore::VxCoreConfig::FromJson(merged);

    return ctx->config_manager->SaveConfig();
  } catch (const nlohmann::json::parse_error &e) {
    ctx->last_error = std::string("JSON parse error: ") + e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (...) {
    ctx->last_error = "Unknown error updating config";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_session_config(VxCoreContextHandle context,
                                                         char **out_json) {
  if (!context || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    nlohmann::json json = ctx->config_manager->GetSessionConfig().ToJson();
    std::string json_str = json.dump(2);
    *out_json = vxcore_strdup(json_str.c_str());
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_config_by_name(VxCoreContextHandle context,
                                                         VxCoreDataLocation location,
                                                         const char *base_name, char **out_json) {
  if (!context || !base_name || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string content;
    VxCoreError err = ctx->config_manager->LoadConfigByName(location, base_name, content);
    if (err != VXCORE_OK) {
      return err;
    }
    *out_json = vxcore_strdup(content.c_str());
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_get_config_by_name_with_defaults(VxCoreContextHandle context,
                                                                       VxCoreDataLocation location,
                                                                       const char *base_name,
                                                                       const char *default_json,
                                                                       char **out_json) {
  if (!context || !base_name || !default_json || !out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    std::string merged;
    VxCoreError err = ctx->config_manager->LoadConfigByNameWithDefaults(location, base_name,
                                                                        default_json, merged);
    if (err != VXCORE_OK) {
      return err;
    }
    *out_json = vxcore_strdup(merged.c_str());
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_context_update_config_by_name(VxCoreContextHandle context,
                                                            VxCoreDataLocation location,
                                                            const char *base_name,
                                                            const char *json) {
  if (!context || !base_name || !json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->config_manager) {
    return VXCORE_ERR_NOT_INITIALIZED;
  }
  if (ctx->startup != vxcore::VxCoreContext::Startup::Ready) return VXCORE_ERR_READ_ONLY;

  try {
    return ctx->config_manager->SaveConfigByName(location, base_name, json);
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API void vxcore_string_free(char *str) {
  if (str) {
    free(str);
  }
}

VXCORE_API VxCoreError vxcore_log_set_level(VxCoreLogLevel level) {
  vxcore::LogLevel cpp_level;
  switch (level) {
    case VXCORE_LOG_LEVEL_TRACE:
      cpp_level = vxcore::LogLevel::kTrace;
      break;
    case VXCORE_LOG_LEVEL_DEBUG:
      cpp_level = vxcore::LogLevel::kDebug;
      break;
    case VXCORE_LOG_LEVEL_INFO:
      cpp_level = vxcore::LogLevel::kInfo;
      break;
    case VXCORE_LOG_LEVEL_WARN:
      cpp_level = vxcore::LogLevel::kWarn;
      break;
    case VXCORE_LOG_LEVEL_ERROR:
      cpp_level = vxcore::LogLevel::kError;
      break;
    case VXCORE_LOG_LEVEL_FATAL:
      cpp_level = vxcore::LogLevel::kFatal;
      break;
    case VXCORE_LOG_LEVEL_OFF:
      cpp_level = vxcore::LogLevel::kOff;
      break;
    default:
      return VXCORE_ERR_INVALID_PARAM;
  }
  vxcore::Logger::GetInstance().SetLevel(cpp_level);
  return VXCORE_OK;
}

VXCORE_API VxCoreError vxcore_log_set_file(const char *path) {
  if (!path) {
    return VXCORE_ERR_NULL_POINTER;
  }
  try {
    vxcore::Logger::GetInstance().SetLogFile(path);
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VXCORE_API VxCoreError vxcore_log_enable_console(int enable) {
  vxcore::Logger::GetInstance().EnableConsole(enable != 0);
  return VXCORE_OK;
}

VXCORE_API VxCoreError vxcore_log_set_handler(VxCoreLogCallback callback, void *userdata) {
  vxcore::Logger::GetInstance().SetHandler(callback, userdata);
  return VXCORE_OK;
}
