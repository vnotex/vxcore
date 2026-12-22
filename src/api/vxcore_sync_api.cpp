#include <nlohmann/json.hpp>
#include <string_view>

#include "api/api_utils.h"
#include "core/context.h"
#include "core/notebook.h"
#include "core/notebook_manager.h"
#include "sync/credential_provider.h"
#include "sync/sync_cancellation.h"
#include "sync/sync_encryption_guard.h"
#include "sync/sync_json_keys.h"
#include "sync/sync_manager.h"
#include "sync/sync_lifecycle.h"
#include "sync/sync_provider_retirement.h"
#include "sync/sync_types.h"
#include "utils/logger.h"
#include "vxcore/vxcore.h"

// Wave 12.2 / F5.9: opaque C handle wrapping a shared_ptr<SyncCancellation>.
// Defined here (not in a public header) so the layout stays an implementation
// detail. The C API exposes only a forward-declared typedef.
struct VxCoreSyncCancellation_ {
  vxcore::SyncCancellationPtr ptr;
};

struct VxCoreSyncLifecycle_ {
  std::unique_ptr<vxcore::SyncLifecycle> task;
};

// Backend diagnostics contain no credentials or remote bodies. Keep the existing C error API.
static VxCoreError SyncResult(vxcore::VxCoreContext *ctx, const std::string &operation_key,
                              VxCoreError result) {
  auto message = ctx->sync_manager->TakeLastError(operation_key);
  if (result != VXCORE_OK) {
    ctx->last_error = message.empty() ? vxcore_error_message(result) : std::move(message);
  }
  return result;
}

static const char *SyncStateToString(vxcore::SyncState state) {
  switch (state) {
    case vxcore::SyncState::kIdle: return "idle";
    case vxcore::SyncState::kStaging: return "staging";
    case vxcore::SyncState::kFetching: return "fetching";
    case vxcore::SyncState::kAnalyzing: return "analyzing";
    case vxcore::SyncState::kMerging: return "merging";
    case vxcore::SyncState::kPushing: return "pushing";
    case vxcore::SyncState::kError: return "error";
    case vxcore::SyncState::kConflicted: return "conflicted";
  }
  return "unknown";
}

static const char *SyncFileStatusToString(vxcore::SyncFileStatus status) {
  switch (status) {
    case vxcore::SyncFileStatus::kUnchanged: return "unchanged";
    case vxcore::SyncFileStatus::kModifiedLocal: return "modified_local";
    case vxcore::SyncFileStatus::kModifiedRemote: return "modified_remote";
    case vxcore::SyncFileStatus::kConflicted: return "conflicted";
    case vxcore::SyncFileStatus::kAddedLocal: return "added_local";
    case vxcore::SyncFileStatus::kAddedRemote: return "added_remote";
    case vxcore::SyncFileStatus::kDeletedLocal: return "deleted_local";
    case vxcore::SyncFileStatus::kDeletedRemote: return "deleted_remote";
  }
  return "unknown";
}

// Credential parse errors must never carry input bytes in exception diagnostics.
// Optional field and author semantics are shared by enable, rotation and clone.
static bool ParseCredentials(const char *credentials_json, vxcore::SyncCredentials &creds) {
  auto j = nlohmann::json::parse(credentials_json, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return false;
  if (j.contains(vxcore::kJsonKeyPat) && j[vxcore::kJsonKeyPat].is_string()) {
    creds.personal_access_token = j[vxcore::kJsonKeyPat].get<std::string>();
  }
  if (j.contains(vxcore::kJsonKeyAuthorName) && j[vxcore::kJsonKeyAuthorName].is_string()) {
    creds.author_name = j[vxcore::kJsonKeyAuthorName].get<std::string>();
  }
  if (j.contains(vxcore::kJsonKeyAuthorEmail) && j[vxcore::kJsonKeyAuthorEmail].is_string()) {
    creds.author_email = j[vxcore::kJsonKeyAuthorEmail].get<std::string>();
  }
  if (j.contains(vxcore::kJsonKeyExtra) && j[vxcore::kJsonKeyExtra].is_object()) {
    creds.extra = j[vxcore::kJsonKeyExtra];
  }
  return true;
}

// Paths in this API are decoded UTF-8 filesystem names, never URLs. Do not
// normalize them: aliases such as a/../b must be rejected, not silently changed.
static bool IsSafeSyncRelativePath(const std::string &path) {
  if (path.empty() || path.front() == '/' || path.find('\\') != std::string::npos ||
      path.find(':') != std::string::npos || path.find('\0') != std::string::npos) {
    return false;
  }
  const std::string_view value(path);
  for (size_t begin = 0; begin <= value.size();) {
    const size_t end = value.find('/', begin);
    const auto part = value.substr(begin, end == std::string_view::npos ? end : end - begin);
    if (part.empty() || part == "." || part == "..") return false;
#ifdef _WIN32
    if (part.back() == '.' || part.back() == ' ') return false;
    for (unsigned char ch : part) {
      if (ch < 32 || ch == '<' || ch == '>' || ch == '"' || ch == '|' || ch == '?' || ch == '*') {
        return false;
      }
    }
    const auto stem = part.substr(0, part.find('.'));
    const auto equals_ascii = [stem](std::string_view name) {
      if (stem.size() != name.size()) return false;
      for (size_t i = 0; i < stem.size(); ++i) {
        char ch = stem[i];
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        if (ch != name[i]) return false;
      }
      return true;
    };
    if (equals_ascii("CON") || equals_ascii("PRN") || equals_ascii("AUX") || equals_ascii("NUL") ||
        equals_ascii("CONIN$") || equals_ascii("CONOUT$")) {
      return false;
    }
    // COM/LPT device names also recognize the superscript 1, 2 and 3 digits.
    if (stem.size() >= 4) {
      const auto prefix = stem.substr(0, 3);
      const bool device = (prefix[0] == 'C' || prefix[0] == 'c') &&
                          (prefix[1] == 'O' || prefix[1] == 'o') &&
                          (prefix[2] == 'M' || prefix[2] == 'm');
      const bool printer = (prefix[0] == 'L' || prefix[0] == 'l') &&
                           (prefix[1] == 'P' || prefix[1] == 'p') &&
                           (prefix[2] == 'T' || prefix[2] == 't');
      const auto suffix = stem.substr(3);
      if ((device || printer) &&
          ((suffix.size() == 1 && suffix[0] >= '1' && suffix[0] <= '9') || suffix == "\xc2\xb9" ||
           suffix == "\xc2\xb2" || suffix == "\xc2\xb3")) {
        return false;
      }
    }
#endif
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  return true;
}

VXCORE_API VxCoreError vxcore_sync_enable(VxCoreContextHandle context, const char *notebook_id,
                                          const char *config_json,
                                          const char *credentials_json) {
  // credentials_json is intentionally nullable; only context/notebook_id/config_json are required.
  if (!context || !notebook_id || !config_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    auto j = nlohmann::json::parse(config_json);

    vxcore::SyncConfig config = vxcore::SyncConfig::FromJson(j);

    // Build the credential provider. NEVER log the PAT value itself.
    // Wave 7.1 (sync-backend-phase4): credentials_json == nullptr installs a
    // NoOpCredentialProvider so the AuthRequired guard in SyncManager sees a
    // non-null provider while still declining at the libgit2 callback for
    // backends that genuinely need creds — preserving the legacy creds-less
    // behaviour.
    std::shared_ptr<vxcore::ICredentialProvider> provider;
    if (credentials_json != nullptr) {
      vxcore::SyncCredentials creds;
      if (!ParseCredentials(credentials_json, creds)) {
        ctx->last_error = "Invalid synchronization credentials";
        return VXCORE_ERR_JSON_PARSE;
      }
      provider =
          std::make_shared<vxcore::InMemoryCredentialProvider>(std::move(creds));
    } else {
      provider = std::make_shared<vxcore::NoOpCredentialProvider>();
    }

    return SyncResult(ctx, notebook_id,
                      ctx->sync_manager->EnableSync(notebook_id, config, std::move(provider)));
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error enabling sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_disable(VxCoreContextHandle context, const char *notebook_id) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    return ctx->sync_manager->DisableSync(notebook_id);
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error disabling sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_unregister_notebook(VxCoreContextHandle context,
                                                       const char *notebook_id) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    return ctx->sync_manager->UnregisterBackend(notebook_id);
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error unregistering sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_trigger(VxCoreContextHandle context, const char *notebook_id) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    return SyncResult(ctx, notebook_id, ctx->sync_manager->TriggerSync(notebook_id));
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error triggering sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

// Wave 12.2 / F5.9: cancellation token lifecycle. All three handle
// management fns are null-safe.
VXCORE_API VxCoreSyncCancellation *vxcore_sync_create_cancellation(void) {
  try {
    auto *handle = new VxCoreSyncCancellation_;
    handle->ptr = std::make_shared<vxcore::SyncCancellation>();
    return handle;
  } catch (...) {
    return nullptr;
  }
}

VXCORE_API void vxcore_sync_cancel(VxCoreSyncCancellation *token) {
  if (!token || !token->ptr) {
    return;
  }
  token->ptr->Cancel();
}

VXCORE_API void vxcore_sync_free_cancellation(VxCoreSyncCancellation *token) {
  // Releasing the handle drops the outer shared_ptr ref; the underlying
  // SyncCancellation object stays alive as long as any in-flight pipeline
  // still holds a snapshot of it. No leak — pipelines drop their snapshot
  // when Sync() returns and SyncManager calls backend->SetCancellation(nullptr).
  delete token;
}

VXCORE_API VxCoreError vxcore_sync_trigger_cancellable(VxCoreContextHandle context,
                                                       const char *notebook_id,
                                                       VxCoreSyncCancellation *token) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    // Null token degrades to the legacy non-cancellable path. Non-null:
    // forward the shared_ptr (copy, so the C handle stays free to outlive
    // this call — pipelines snapshot internally).
    vxcore::SyncCancellationPtr ptr = (token != nullptr) ? token->ptr : nullptr;
    return SyncResult(ctx, notebook_id,
                      ctx->sync_manager->TriggerSync(notebook_id, std::move(ptr)));
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error triggering cancellable sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

// vxcore-sync-stage-only V1: stage-only and network-phase C entries.
// Mirror the exception-handling shape of vxcore_sync_trigger_cancellable;
// out_did_commit is optional (may be NULL).
VXCORE_API VxCoreError vxcore_sync_stage_only(VxCoreContextHandle context,
                                              const char *notebook_id,
                                              VxCoreSyncCancellation *token,
                                              int *out_did_commit) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    vxcore::SyncCancellationPtr ptr = (token != nullptr) ? token->ptr : nullptr;
    bool did_commit = false;
    VxCoreError err =
        ctx->sync_manager->StageOnly(notebook_id, std::move(ptr), &did_commit);
    if (out_did_commit != nullptr) {
      *out_did_commit = did_commit ? 1 : 0;
    }
    return SyncResult(ctx, notebook_id, err);
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error running stage-only sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_network_phase(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 VxCoreSyncCancellation *token) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    vxcore::SyncCancellationPtr ptr = (token != nullptr) ? token->ptr : nullptr;
    return SyncResult(ctx, notebook_id,
                      ctx->sync_manager->NetworkPhaseOnly(notebook_id, std::move(ptr)));
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error running network-phase sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_get_capabilities(VxCoreContextHandle context,
                                                    const char *notebook_id,
                                                    uint32_t *out_capabilities) {
  if (out_capabilities) *out_capabilities = 0;
  if (!context || !notebook_id || !out_capabilities) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }
    return SyncResult(ctx, notebook_id,
                      ctx->sync_manager->GetCapabilities(notebook_id, *out_capabilities));
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error getting sync capabilities";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_apply_phase(VxCoreContextHandle context, const char *notebook_id,
                                               VxCoreSyncCancellation *token,
                                               const char *protected_paths_json,
                                               char **out_changed_paths_json) {
  if (out_changed_paths_json) *out_changed_paths_json = nullptr;
  if (!context || !notebook_id || !out_changed_paths_json) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    std::vector<std::string> protected_paths;
    if (protected_paths_json) {
      auto paths = nlohmann::json::parse(protected_paths_json, nullptr, false);
      if (!paths.is_array()) {
        ctx->last_error = "Protected paths must be an array of safe relative UTF-8 paths";
        return VXCORE_ERR_INVALID_PARAM;
      }
      protected_paths.reserve(paths.size());
      for (auto &path : paths) {
        if (!path.is_string() || !IsSafeSyncRelativePath(path.get_ref<const std::string &>())) {
          ctx->last_error = "Protected paths must be an array of safe relative UTF-8 paths";
          return VXCORE_ERR_INVALID_PARAM;
        }
        protected_paths.push_back(std::move(path.get_ref<std::string &>()));
      }
    }
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }
    vxcore::SyncCancellationPtr ptr = token ? token->ptr : nullptr;
    std::vector<std::string> changed_paths;
    VxCoreError err;
    try {
      err = ctx->sync_manager->ApplyPhaseOnly(notebook_id, std::move(ptr), protected_paths,
                                              changed_paths);
      SyncResult(ctx, notebook_id, err);
    } catch (const std::bad_alloc &) {
      ctx->last_error = "Out of memory applying sync";
      err = VXCORE_ERR_OUT_OF_MEMORY;
    } catch (const std::exception &e) {
      ctx->last_error = e.what();
      err = VXCORE_ERR_UNKNOWN;
    } catch (...) {
      ctx->last_error = "Unknown error applying sync";
      err = VXCORE_ERR_UNKNOWN;
    }
    // A failed apply can have installed a bounded prefix of the transaction.
    // Its paths still need to reach the consumer's refresh/cleanup boundary.
    *out_changed_paths_json = vxcore_strdup(nlohmann::json(changed_paths).dump().c_str());
    if (!*out_changed_paths_json) return VXCORE_ERR_OUT_OF_MEMORY;
    return err;
  } catch (const std::bad_alloc &) {
    ctx->last_error = "Out of memory applying sync";
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error applying sync";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_set_apply_in_progress(VxCoreContextHandle context,
                                                         const char *notebook_id, int active) {
  if (!context || !notebook_id) return VXCORE_ERR_NULL_POINTER;
  if (active != 0 && active != 1) return VXCORE_ERR_INVALID_PARAM;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->notebook_manager) return VXCORE_ERR_INVALID_STATE;
    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    if (notebook->GetType() != vxcore::NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
    if (active && !notebook->IsSyncApplyInProgress()) {
      const auto error = notebook->CheckWritable();
      if (error != VXCORE_OK) return error;
    }
    notebook->SetSyncApplyInProgress(active != 0);
    return VXCORE_OK;
  } catch (...) {
    ctx->last_error = "Unable to reserve notebook for sync apply";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_refresh_notebook(VxCoreContextHandle context,
                                                    const char *notebook_id) {
  int32_t refresh = VXCORE_ERR_INVALID_STATE;
  return vxcore_sync_refresh_notebook_result(context, notebook_id, &refresh);
}

VXCORE_API VxCoreError vxcore_sync_refresh_notebook_result(VxCoreContextHandle context,
                                                           const char *notebook_id,
                                                           int32_t *out_refresh_code) {
  if (out_refresh_code) *out_refresh_code = VXCORE_ERR_NULL_POINTER;
  if (!context || !notebook_id || !out_refresh_code) return VXCORE_ERR_NULL_POINTER;
  *out_refresh_code = VXCORE_ERR_INVALID_STATE;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->sync_manager) return VXCORE_ERR_INVALID_STATE;
    VxCoreError refresh = VXCORE_ERR_INVALID_STATE;
    const auto code = ctx->sync_manager->RefreshNotebookAfterSync(notebook_id, refresh);
    *out_refresh_code = static_cast<int32_t>(refresh);
    return SyncResult(ctx, notebook_id, code);
  } catch (const std::bad_alloc &) {
    *out_refresh_code = VXCORE_ERR_OUT_OF_MEMORY;
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    *out_refresh_code = VXCORE_ERR_UNKNOWN;
    ctx->last_error = "Unable to refresh notebook after sync apply";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_check_reconfiguration(VxCoreContextHandle context,
                                                         const char *notebook_id) {
  if (!context || !notebook_id) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->notebook_manager) return VXCORE_ERR_INVALID_STATE;
    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    if (notebook->GetType() != vxcore::NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
    if (notebook->IsSyncApplyInProgress()) return VXCORE_ERR_SYNC_IN_PROGRESS;
    const auto result = vxcore::CheckNotebookSyncReconfiguration(notebook->GetMetadataFolder());
    if (result != VXCORE_OK) {
      ctx->last_error = "Synchronization conflicts or recovery state prevent reconfiguration";
    }
    return result;
  } catch (...) {
    ctx->last_error = "Unable to inspect synchronization recovery state";
    return VXCORE_ERR_INVALID_STATE;
  }
}

VXCORE_API VxCoreError vxcore_sync_get_status(VxCoreContextHandle context, const char *notebook_id,
                                              char **out_status_json) {
  if (!context || !notebook_id || !out_status_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    vxcore::SyncState state;
    std::vector<vxcore::SyncFileInfo> files;
    VxCoreError err = ctx->sync_manager->GetSyncStatus(notebook_id, state, files);
    if (err != VXCORE_OK) {
      return err;
    }

    nlohmann::json j;
    j["state"] = SyncStateToString(state);
    j["files"] = nlohmann::json::array();
    for (const auto &f : files) {
      nlohmann::json fj;
      fj[vxcore::kJsonKeyPath] = f.path;
      fj["status"] = SyncFileStatusToString(f.status);
      j["files"].push_back(fj);
    }

    char *json_copy = vxcore_strdup(j.dump().c_str());
    if (!json_copy) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    *out_status_json = json_copy;
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error getting sync status";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_get_conflicts(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 char **out_conflicts_json) {
  if (!context || !notebook_id || !out_conflicts_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    std::vector<vxcore::SyncConflictInfo> conflicts;
    VxCoreError err = ctx->sync_manager->GetConflicts(notebook_id, conflicts);
    if (err != VXCORE_OK) {
      return err;
    }

    nlohmann::json j;
    j["conflicts"] = nlohmann::json::array();
    for (const auto &c : conflicts) {
      nlohmann::json cj;
      cj[vxcore::kJsonKeyPath] = c.path;
      cj[vxcore::kJsonKeyLocalModifiedUtc] = c.local_modified_utc;
      cj[vxcore::kJsonKeyRemoteModifiedUtc] = c.remote_modified_utc;
      cj[vxcore::kJsonKeyIsBinary] = c.is_binary;
      cj[vxcore::kJsonKeyCanKeepBoth] = c.can_keep_both;
      j["conflicts"].push_back(cj);
    }

    char *json_copy = vxcore_strdup(j.dump().c_str());
    if (!json_copy) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }

    *out_conflicts_json = json_copy;
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error getting sync conflicts";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_resolve_conflict(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *path,
                                                    const char *resolution) {
  if (!context || !notebook_id || !path || !resolution) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    vxcore::SyncConflictResolution res;
    std::string res_str(resolution);
    if (res_str == "keep_both") {
      res = vxcore::SyncConflictResolution::kKeepBoth;
    } else if (res_str == "keep_local") {
      res = vxcore::SyncConflictResolution::kKeepLocal;
    } else if (res_str == "keep_remote") {
      res = vxcore::SyncConflictResolution::kKeepRemote;
    } else {
      ctx->last_error = "Invalid resolution: " + res_str;
      return VXCORE_ERR_INVALID_PARAM;
    }

    return SyncResult(ctx, notebook_id, ctx->sync_manager->ResolveConflict(notebook_id, path, res));
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error resolving sync conflict";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_set_credentials(VxCoreContextHandle context,
                                                   const char *notebook_id,
                                                   const char *credentials_json) {
  if (!context || !notebook_id || !credentials_json) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    vxcore::SyncCredentials creds;
    if (!ParseCredentials(credentials_json, creds)) {
      ctx->last_error = "Invalid synchronization credentials";
      return VXCORE_ERR_JSON_PARSE;
    }
    // NOTE: never log the PAT value itself.
    // Wave 6.3 F4.4: route through UpdateCredentials by wrapping the
    // incoming creds in an InMemoryCredentialProvider. The backend reads
    // credentials via ICredentialProvider exclusively — there is no
    // SetCredentials path anymore.
    auto provider = std::make_shared<vxcore::InMemoryCredentialProvider>(std::move(creds));
    return ctx->sync_manager->UpdateCredentials(notebook_id, std::move(provider));
  } catch (const nlohmann::json::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error setting sync credentials";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_is_ready(VxCoreContextHandle context, const char *notebook_id,
                                            int *out_ready) {
  if (!context || !notebook_id || !out_ready) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    // Task 7.4 (F3.6): route through SyncManager — the single source of truth
    // for "is sync configured & ready". The predicate (sync_enabled +
    // non-empty backend + non-empty remote_url) lives inside
    // SyncManager::IsReady and is mirrored here without modification. We
    // still return NOT_FOUND for missing notebooks (preserves pre-7.4 C ABI
    // semantics) rather than silently reporting not-ready.
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      *out_ready = 0;
      return VXCORE_ERR_UNKNOWN;
    }
    auto *nb = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!nb) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    *out_ready = ctx->sync_manager->IsReady(notebook_id) ? 1 : 0;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    *out_ready = 0;
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error checking sync readiness";
    *out_ready = 0;
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_is_registered(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 int *out_registered) {
  if (!context || !notebook_id || !out_registered) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    // Wave 14: lightweight runtime-registration predicate. Routes through
    // SyncManager::IsRegistered (state_mutex_ only, never touches backend
    // op_mutex_). The previous "is registered?" code path went through
    // vxcore_sync_get_status -> SyncManager::GetSyncStatus ->
    // GitSyncBackend::GetStatus which acquired the per-backend op_mutex_
    // blockingly, racing with worker-thread StageAndCommit/FetchRebasePush
    // and producing persistent VXCORE_ERR_SYNC_IN_PROGRESS on every UI-
    // driven check. This new entry point is safe to spin from the GUI
    // thread at arbitrary frequency.
    if (!ctx->sync_manager) {
      *out_registered = 0;
      return VXCORE_OK;
    }
    *out_registered = ctx->sync_manager->IsRegistered(notebook_id) ? 1 : 0;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    *out_registered = 0;
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error checking sync registration";
    *out_registered = 0;
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_get_last_sync_utc(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     int64_t *out_utc_millis) {
  if (!context || !notebook_id || !out_utc_millis) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    // Task 7.4 (F3.6): route through SyncManager. LastSyncTime delegates to
    // Notebook::GetLastSyncUtc internally — same metadata.db read as before,
    // same units (ms since Unix epoch, UTC). Missing notebook → 0 +
    // NOT_FOUND, mirroring the previous behaviour exactly.
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      *out_utc_millis = 0;
      return VXCORE_ERR_UNKNOWN;
    }
    auto *nb = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!nb) {
      ctx->last_error = "Notebook not found";
      *out_utc_millis = 0;
      return VXCORE_ERR_NOT_FOUND;
    }
    *out_utc_millis = ctx->sync_manager->LastSyncTime(notebook_id);
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    *out_utc_millis = 0;
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error reading last sync timestamp";
    *out_utc_millis = 0;
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_set_last_sync_utc(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     int64_t utc_millis) {
  if (!context || !notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    // Setter mirror of vxcore_sync_get_last_sync_utc. Routes through
    // SyncManager::SetLastSyncTime which delegates to Notebook::SetLastSyncUtc
    // (writes metadata.db). Same units (ms since Unix epoch, UTC). Missing
    // notebook → NOT_FOUND, mirroring the getter's existence check exactly.
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }
    auto *nb = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!nb) {
      ctx->last_error = "Notebook not found";
      return VXCORE_ERR_NOT_FOUND;
    }
    ctx->sync_manager->SetLastSyncTime(notebook_id, utc_millis);
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error writing last sync timestamp";
    return VXCORE_ERR_UNKNOWN;
  }
}


// T19 of open-notebook-remote-readonly: C-ABI translation of
// SyncManager::CloneNotebook. Mirrors the JSON-parsing shape of
// vxcore_sync_enable (above) so callers can build config_json /
// credentials_json with the same helper. See vxcore.h for the full contract.
//
// IMPLEMENTATION NOTE -- JSON parse uses the no-throw overload. The MSVC
// build hits an exception-unwind quirk when a nlohmann::json exception is
// thrown from inside vxcore.dll on the C-ABI boundary; the resulting hang
// wedges the test harness instead of returning an error code. The cousin
// test test_notebook_open_ex.cpp documents the same workaround. We accept
// the slightly more verbose `is_discarded()` plumbing in exchange for a
// predictable error path.
//
// The cancellation overload (introduced for openurl-followups Item 2)
// shares the entire body and forwards a SyncCancellationPtr through to
// SyncManager::CloneNotebook. The legacy entry point is now a 1-line shim
// that forwards a null token, preserving the pre-cancellation contract
// bit-for-bit.
VXCORE_API VxCoreError vxcore_sync_clone(VxCoreContextHandle context, const char *target_dir,
                                          const char *config_json,
                                          const char *credentials_json,
                                          char **out_notebook_id) {
  return vxcore_sync_clone_cancellable(context, target_dir, config_json, credentials_json,
                                       /*token=*/nullptr, out_notebook_id);
}

enum class CloneMode { DownloadOnly, Register };

static VxCoreError CloneImpl(VxCoreContextHandle context, const char *target_dir,
                             const char *config_json, const char *credentials_json,
                             VxCoreSyncCancellation *token, char **out_notebook_id,
                             CloneMode mode) {
  // credentials_json is intentionally nullable (NoOpCredentialProvider
  // fallback for anonymous clones); the cancellation @token is also
  // optional (NULL means "no cancellation wired", identical to the legacy
  // vxcore_sync_clone behavior). All other args are required.
  if (!context || !target_dir || !config_json || !out_notebook_id) {
    return VXCORE_ERR_NULL_POINTER;
  }

  // Defensive: contract says "no notebook registered on failure"; the easiest
  // way to honour that on the OUT pointer is to clear it up front so every
  // early-return path is correct without additional bookkeeping.
  *out_notebook_id = nullptr;

  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);

  try {
    if (!ctx->sync_manager) {
      ctx->last_error = "Sync manager not initialized";
      return VXCORE_ERR_UNKNOWN;
    }

    // No-throw config parse (see implementation note above). Reject anything
    // that isn't a JSON object up front so SyncConfig::FromJson never sees
    // a non-object payload (it would otherwise return defaults silently for
    // a top-level array, hiding the malformed config from the caller).
    auto j = nlohmann::json::parse(config_json, /*cb=*/nullptr,
                                   /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
      ctx->last_error = "vxcore_sync_clone: config_json failed to parse as a JSON object";
      return VXCORE_ERR_JSON_PARSE;
    }
    vxcore::SyncConfig config = vxcore::SyncConfig::FromJson(j);

    // Build the credential provider exactly the way vxcore_sync_enable does
    // -- keeps the two entry points symmetric and lets callers reuse PAT
    // formatting helpers. NEVER log the PAT itself.
    std::shared_ptr<vxcore::ICredentialProvider> provider;
    if (credentials_json != nullptr) {
      vxcore::SyncCredentials creds;
      if (!ParseCredentials(credentials_json, creds)) {
        ctx->last_error = "Invalid synchronization credentials";
        return VXCORE_ERR_JSON_PARSE;
      }
      provider =
          std::make_shared<vxcore::InMemoryCredentialProvider>(std::move(creds));
    } else {
      provider = std::make_shared<vxcore::NoOpCredentialProvider>();
    }

    // Forward the cancellation token (copy, so the C handle stays free to
    // outlive this call — the pipeline snapshots internally). Null token
    // degrades to the legacy non-cancellable path.
    vxcore::SyncCancellationPtr cancellation_ptr =
        (token != nullptr) ? token->ptr : nullptr;

    std::string notebook_id;
    const auto err =
        mode == CloneMode::Register
            ? ctx->sync_manager->CloneNotebook(target_dir, config, std::move(provider),
                                               std::move(cancellation_ptr), notebook_id)
            : ctx->sync_manager->DownloadNotebook(target_dir, config, std::move(provider),
                                                  std::move(cancellation_ptr), notebook_id);
    SyncResult(ctx, target_dir, err);
    if (err != VXCORE_OK) {
      // SyncManager::CloneNotebook leaves notebook_id empty on failure.
      // Keep *out_notebook_id at the nullptr we set above and forward the
      // error code unmodified.
      return err;
    }

    char *id_copy = vxcore_strdup(notebook_id.c_str());
    if (!id_copy) {
      // Only the legacy combined operation may have registered the notebook.
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    *out_notebook_id = id_copy;
    return VXCORE_OK;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  } catch (...) {
    ctx->last_error = "Unknown error cloning notebook";
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_sync_clone_cancellable(
    VxCoreContextHandle context, const char *target_dir, const char *config_json,
    const char *credentials_json, VxCoreSyncCancellation *token, char **out_notebook_id) {
  return CloneImpl(context, target_dir, config_json, credentials_json, token, out_notebook_id,
                   CloneMode::Register);
}

VXCORE_API VxCoreError vxcore_sync_download_cancellable(
    VxCoreContextHandle context, const char *target_dir, const char *config_json,
    const char *credentials_json, VxCoreSyncCancellation *token, char **out_notebook_id) {
  return CloneImpl(context, target_dir, config_json, credentials_json, token, out_notebook_id,
                   CloneMode::DownloadOnly);
}

VXCORE_API VxCoreError vxcore_sync_open_download(VxCoreContextHandle context, const char *root,
                                                 const char *downloaded_id) {
  if (!context || !root || !downloaded_id) return VXCORE_ERR_NULL_POINTER;
  if (!*root || !*downloaded_id) return VXCORE_ERR_INVALID_PARAM;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  if (!ctx->notebook_manager) return VXCORE_ERR_NOT_INITIALIZED;
  try {
    const std::string expected(downloaded_id);
    std::string opened;
    const auto error = ctx->notebook_manager->OpenNotebook(root, opened, &expected);
    if (error != VXCORE_OK) ctx->last_error = vxcore_error_message(error);
    return error;
  } catch (const std::exception &e) {
    ctx->last_error = e.what();
    return VXCORE_ERR_UNKNOWN;
  }
}

namespace {
bool BoundedJson(const char *text, size_t limit, nlohmann::json &out) {
  if (!text) return false;
  size_t size = 0;
  while (size <= limit && text[size]) ++size;
  if (size > limit) return false;
  out = nlohmann::json::parse(text, text + size, nullptr, false);
  return !out.is_discarded() && out.is_object();
}
VxCoreError JsonOutput(const nlohmann::json &json, VxCoreError code, char **out) {
  if (json.is_null()) return code;
  const auto text = json.dump();
  if (text.size() > 64 * 1024) return VXCORE_ERR_INVALID_STATE;
  *out = vxcore_strdup(text.c_str());
  return *out ? code : VXCORE_ERR_OUT_OF_MEMORY;
}
}

VXCORE_API VxCoreError vxcore_sync_set_tls_verifier(VxCoreContextHandle context,
                                                    VxCoreSyncTlsVerifier verifier,
                                                    void *userdata) {
  if (!context) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->sync_manager) return VXCORE_ERR_INVALID_STATE;
    return ctx->sync_manager->SetTlsVerifier(verifier, userdata);
  } catch (...) { return VXCORE_ERR_UNKNOWN; }
}

VXCORE_API VxCoreError vxcore_sync_prepare_lifecycle(
    VxCoreContextHandle context, const char *notebook_id, const char *command_json,
    const char *credentials_json, VxCoreSyncLifecycle **out_lifecycle) {
  if (out_lifecycle) *out_lifecycle = nullptr;
  if (!context || !command_json || !credentials_json || !out_lifecycle)
    return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    nlohmann::json command, secret;
    if (!BoundedJson(command_json, 16 * 1024, command) ||
        !BoundedJson(credentials_json, 64 * 1024, secret)) return VXCORE_ERR_INVALID_PARAM;
    if (secret.size() != 1 || !secret.contains("extra") || !secret["extra"].is_object())
      return VXCORE_ERR_INVALID_PARAM;
    auto &extra = secret["extra"];
    if (extra.size() != 2 || !extra.contains("username") || !extra.contains("password") ||
        !extra["username"].is_string() || !extra["password"].is_string())
      return VXCORE_ERR_INVALID_PARAM;
    const auto &username = extra["username"].get_ref<const std::string &>();
    const auto &password = extra["password"].get_ref<const std::string &>();
    if (username.empty() || username.find('\0') != std::string::npos ||
        password.find('\0') != std::string::npos) return VXCORE_ERR_INVALID_PARAM;
    vxcore::SyncCredentials credentials;
    credentials.extra = std::move(extra);
    auto handle = std::make_unique<VxCoreSyncLifecycle>();
    const auto result = vxcore::SyncLifecycle::Prepare(*ctx, notebook_id, command,
                                                       std::move(credentials), handle->task);
    if (result != VXCORE_OK) {
      ctx->last_error = "Unable to prepare synchronization lifecycle";
      return result;
    }
    *out_lifecycle = handle.release();
    return VXCORE_OK;
  } catch (const std::bad_alloc &) { return VXCORE_ERR_OUT_OF_MEMORY; }
    catch (...) {
      ctx->last_error = "Unable to prepare synchronization lifecycle";
      return VXCORE_ERR_INVALID_PARAM;
    }
}

VXCORE_API VxCoreError vxcore_sync_execute_lifecycle(VxCoreSyncLifecycle *lifecycle,
                                                     VxCoreSyncCancellation *cancellation) {
  if (!lifecycle) return VXCORE_ERR_NULL_POINTER;
  if (!lifecycle->task) return VXCORE_ERR_INVALID_STATE;
  return lifecycle->task->Execute(cancellation ? cancellation->ptr : nullptr);
}

VXCORE_API VxCoreError vxcore_sync_complete_lifecycle(VxCoreContextHandle context,
                                                      VxCoreSyncLifecycle *lifecycle,
                                                      char **out_result_json) {
  if (out_result_json) *out_result_json = nullptr;
  if (!context || !lifecycle || !out_result_json) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!lifecycle->task) return VXCORE_ERR_INVALID_STATE;
    nlohmann::json result;
    const auto code = lifecycle->task->Complete(*ctx, result);
    if (code != VXCORE_OK) ctx->last_error = "Synchronization lifecycle did not complete";
    return JsonOutput(result, code, out_result_json);
  } catch (const std::bad_alloc &) { return VXCORE_ERR_OUT_OF_MEMORY; }
    catch (...) { return VXCORE_ERR_UNKNOWN; }
}

VXCORE_API void vxcore_sync_free_lifecycle(VxCoreSyncLifecycle *lifecycle) {
  delete lifecycle;
}

VXCORE_API VxCoreError vxcore_sync_inspect_storage(const char *notebook_root,
                                                   const char *expected_notebook_id,
                                                   char **out_facts_json) {
  if (out_facts_json) *out_facts_json = nullptr;
  if (!notebook_root || !expected_notebook_id || !out_facts_json) return VXCORE_ERR_NULL_POINTER;
  try {
    nlohmann::json facts;
    const auto code = vxcore::InspectSyncStorage(notebook_root, expected_notebook_id, facts);
    return JsonOutput(facts, code, out_facts_json);
  } catch (const std::bad_alloc &) { return VXCORE_ERR_OUT_OF_MEMORY; }
    catch (...) { return VXCORE_ERR_INVALID_STATE; }
}

VXCORE_API VxCoreError vxcore_sync_provider_transaction(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *command_json,
                                                        char **out_json) {
  if (out_json) *out_json = nullptr;
  if (!context || !notebook_id || !command_json || !out_json) return VXCORE_ERR_NULL_POINTER;
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  try {
    if (!ctx->sync_manager || !ctx->notebook_manager) return VXCORE_ERR_INVALID_STATE;
    nlohmann::json command;
    if (!BoundedJson(command_json, 16 * 1024, command)) return VXCORE_ERR_INVALID_PARAM;
    auto *notebook = ctx->notebook_manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    if (notebook->GetType() != vxcore::NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
    if (ctx->sync_manager->HasLifecycleLease(notebook_id)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    const auto kind = command.value("kind", std::string());
    const auto &config = notebook->GetConfig();
    if (kind != "inspect") {
      if (!config.sync_backend.empty() && config.sync_backend != "webdav")
        return VXCORE_ERR_UNSUPPORTED;
      const auto writable = notebook->CheckWritable();
      if (writable != VXCORE_OK) return writable;
    }
    if (kind == "begin") {
      const auto preflight = vxcore::CheckNotebookSyncReconfiguration(notebook->GetMetadataFolder());
      if (preflight != VXCORE_OK) return preflight;
    }
    vxcore::SyncProviderRuntimeFacts runtime;
    runtime.runtime_registered = ctx->sync_manager->IsRegistered(notebook_id);
    runtime.apply_in_progress = notebook->IsSyncApplyInProgress();
    runtime.persisted_enabled = config.sync_enabled;
    runtime.persisted_routing_cleared = !config.sync_enabled && config.sync_backend.empty() &&
                                        config.sync_remote_url.empty();
    nlohmann::json result;
    const auto code = vxcore::SyncProviderTransaction(notebook->GetRootFolder(), notebook_id,
                                                      command, runtime, result);
    if (code != VXCORE_OK) ctx->last_error = "Synchronization provider transaction refused";
    return JsonOutput(result, code, out_json);
  } catch (const std::bad_alloc &) { return VXCORE_ERR_OUT_OF_MEMORY; }
    catch (...) {
      ctx->last_error = "Unable to inspect synchronization provider storage";
      return VXCORE_ERR_INVALID_STATE;
    }
}
