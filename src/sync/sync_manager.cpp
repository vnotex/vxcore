#include "sync_manager.h"

#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <chrono>
#include <mutex>

#include "core/bundled_notebook.h"
#include "core/event_manager.h"
#include "core/event_names.h"
#include "core/notebook.h"
#include "core/notebook_manager.h"
#include "core/work_queue.h"
#include "sync/credential_provider.h"
#include "sync/git/libgit2_init.h"
#include "sync/sync_backend_registry.h"
#include "sync/sync_encryption_guard.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"

namespace vxcore {

SyncManager::SyncManager(NotebookManager *notebook_manager) : notebook_manager_(notebook_manager) {
  VXCORE_LOG_DEBUG("SyncManager initialized");
}

SyncManager::~SyncManager() {
  if (event_manager_) {
    for (auto id : event_listener_ids_) {
      event_manager_->Unsubscribe(id);
    }
  }
  VXCORE_LOG_INFO("SyncManager shutting down");
}

VxCoreError SyncManager::CaptureBackendError(const std::string &operation_key,
                                             const ISyncBackend &backend, VxCoreError result) {
  // Never call backend code with the manager mutex held.
  auto message = result == VXCORE_OK ? std::string() : backend.GetLastError();
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (message.empty()) {
    last_errors_.erase(operation_key);
  } else {
    last_errors_[operation_key] = std::move(message);
  }
  return result;
}

std::string SyncManager::TakeLastError(const std::string &operation_key) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  auto it = last_errors_.find(operation_key);
  if (it == last_errors_.end()) return {};
  auto message = std::move(it->second);
  last_errors_.erase(it);
  return message;
}

VxCoreError SyncManager::SetTlsVerifier(VxCoreSyncTlsVerifier verifier, void *userdata) {
  if (!verifier && userdata) return VXCORE_ERR_INVALID_PARAM;
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (tls_policy_locked_ || tls_policy_installed_ || !backends_.empty() ||
      !lifecycle_leases_.empty() || !registrations_.empty()) return VXCORE_ERR_INVALID_STATE;
  tls_policy_ = {verifier, userdata};
  tls_policy_installed_ = true;
  return VXCORE_OK;
}

bool SyncManager::HasLifecycleLease(const std::string &notebook_id) const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return lifecycle_leases_.count(notebook_id) != 0 || lifecycle_leases_.count("") != 0;
}

bool SyncManager::RegistrationBlockedLocked(const std::string &notebook_id) const {
  if (notebook_id.empty()) return !lifecycle_leases_.empty() || !registrations_.empty();
  return lifecycle_leases_.count(notebook_id) || lifecycle_leases_.count("") ||
         registrations_.count(notebook_id) || registrations_.count("");
}

SyncManager::RegistrationLease::~RegistrationLease() {
  if (!active) return;
  std::lock_guard<std::mutex> lock(manager.state_mutex_);
  manager.registrations_.erase(key);
}

void SyncManager::SetEventManager(EventManager *event_manager) {
  event_manager_ = event_manager;
  if (!event_manager_) return;

  auto mark_dirty = [this](const std::string &event_name, const nlohmann::json &data) {
    auto mark_dirty_start = std::chrono::steady_clock::now();

    if (data.contains(kJsonKeyNotebookId) && data[kJsonKeyNotebookId].is_string()) {
      std::string nb_id = data[kJsonKeyNotebookId].get<std::string>();
      // Runtime registration, not cache presence, controls dirty tracking.
      // Refresh invalidates the read-through config cache without disabling sync.
      // Release the lock before DirtyTracker / MaybeEnqueueSync, which can fan out.
      bool sync_enabled;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        sync_enabled = (states_.count(nb_id) > 0);
      }
      VXCORE_LOG_DEBUG("SyncManager::mark_dirty: event=%s notebookId=%s sync_enabled=%d",
                       event_name.c_str(), nb_id.c_str(), sync_enabled ? 1 : 0);
      if (sync_enabled) {
        // Wave 9.2 (F2.4): delegate to DirtyTracker (self-locking). Empty
        // path placeholder preserves the current per-notebook-only semantics;
        // per-path enrichment is future work.
        dirty_tracker_.MarkDirty(nb_id, "");
        VXCORE_LOG_DEBUG("SyncManager: marked notebook dirty: %s", nb_id.c_str());
        MaybeEnqueueSync(nb_id);
      }
    }

    auto mark_dirty_end = std::chrono::steady_clock::now();
    auto mark_dirty_us =
        std::chrono::duration_cast<std::chrono::microseconds>(mark_dirty_end - mark_dirty_start)
            .count();
    VXCORE_LOG_DEBUG("SyncManager: [perf.mark_dirty] elapsed_us=%ld", mark_dirty_us);
  };

  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileCreated, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileSaved, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileDeleted, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFileMoved, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFolderCreated, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kFolderDeleted, mark_dirty));
  event_listener_ids_.push_back(
      event_manager_->Subscribe(events::kFolderConfigChanged, mark_dirty));
  event_listener_ids_.push_back(
      event_manager_->Subscribe(events::kNotebookConfigChanged, mark_dirty));
  event_listener_ids_.push_back(event_manager_->Subscribe(events::kRecycleBinCleaned, mark_dirty));
}

void SyncManager::SetWorkQueueManager(WorkQueueManager *work_queue_manager) {
  work_queue_manager_ = work_queue_manager;
}

void SyncManager::MaybeEnqueueSync(const std::string &notebook_id) {
  auto maybe_enqueue_start = std::chrono::steady_clock::now();

  // (Debounce removal fix): vxcore no longer applies debounce inside MaybeEnqueueSync.
  // Each call emits sync.should_run exactly once, regardless of cadence. The debounce
  // gate that checked "auto_sync_enabled" and "now - last_enqueue_time_ < interval"
  // has been removed. The Qt-side SyncWorkQueueManager coalesces concurrent triggers via
  // coalesceKey="trigger", which is the correct and only dedup mechanism. Without this
  // fix, the second folder-created event within 60s was silently dropped, leaving the
  // notebook dirty with no timer to wake it up (user-visible bug: second folder never
  // synced).
  //
  // last_enqueue_time_ is preserved (or can be removed entirely if no caller reads it).
  // It now records the timestamp of each sync.should_run emission for potential
  // diagnostic/observability purposes. It is NOT consulted as a gate anywhere.
  //
  // Locking: state_mutex_ is NOT taken here. GetSyncConfig acquires the lock
  // internally; the EventManager::Emit fan-out at the end is external and
  // MUST run outside any SyncManager lock (Wave 0.5 contract).
  VXCORE_LOG_DEBUG("SyncManager::MaybeEnqueueSync: entry notebook_id=%s has_em=%d",
                   notebook_id.c_str(), event_manager_ != nullptr);
  if (!event_manager_) {
    VXCORE_LOG_DEBUG("SyncManager::MaybeEnqueueSync: skipped (missing event_manager)");
    return;
  }

  // Verify notebook has sync config (even though we no longer debounce,
  // we still need a valid SyncConfig to proceed). If config is missing or
  // auto-sync is disabled for the notebook, skip emission.
  SyncConfig effective_cfg;
  if (GetSyncConfig(notebook_id, effective_cfg) != VXCORE_OK || !effective_cfg.auto_sync_enabled) {
    VXCORE_LOG_DEBUG(
        "SyncManager::MaybeEnqueueSync: skipped (no config or auto-sync disabled) "
        "notebook_id=%s",
        notebook_id.c_str());
    return;
  }

  // Record the timestamp for observability (no longer used as a debounce gate).
  last_enqueue_time_[notebook_id] = std::chrono::steady_clock::now();

  // Emit sync.should_run OUTSIDE any SyncManager lock. EventManager listeners
  // may re-enter SyncManager (e.g., the Qt auto-route consumer that calls TriggerSync).
  event_manager_->Emit(events::kSyncShouldRun, {{kJsonKeyNotebookId, notebook_id}});
  VXCORE_LOG_INFO("SyncManager: emitted sync.should_run for notebook: %s", notebook_id.c_str());

  auto maybe_enqueue_end = std::chrono::steady_clock::now();
  auto maybe_enqueue_us =
      std::chrono::duration_cast<std::chrono::microseconds>(maybe_enqueue_end - maybe_enqueue_start)
          .count();
  VXCORE_LOG_DEBUG("SyncManager: [perf.maybe_enqueue] elapsed_us=%ld", maybe_enqueue_us);
}

std::vector<std::string> SyncManager::GetDirtyNotebooks() const {
  // Wave 9.2 (F2.4): delegate to DirtyTracker (self-locking).
  return dirty_tracker_.ListDirtyNotebooks();
}

void SyncManager::ClearDirty(const std::string &notebook_id) {
  // Wave 9.2 (F2.4): delegate to DirtyTracker (self-locking).
  dirty_tracker_.Clear(notebook_id);
}

bool SyncManager::IsReady(const std::string &notebook_id) const {
  // Task 7.4 (F3.6): single source of truth for "sync configured & ready".
  // Replicates the predicate previously inlined in vxcore_sync_is_ready —
  // we deliberately do NOT also require states_.count(notebook_id) so that
  // disk-complete-but-runtime-absent notebooks (S4) still report ready and
  // the reconcile path can lift them into S5. No callbacks fired; no
  // state_mutex_ taken (this reads notebook config only — not the runtime
  // maps).
  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  if (!notebook) {
    return false;
  }
  const auto &cfg = notebook->GetConfig();
  return cfg.sync_enabled && !cfg.sync_backend.empty() && !cfg.sync_remote_url.empty();
}

int64_t SyncManager::LastSyncTime(const std::string &notebook_id) const {
  // Task 7.4 (F3.6): authoritative per-device last-successful-sync timestamp
  // (ms since Unix epoch, UTC). Delegates to Notebook::GetLastSyncUtc which
  // reads metadata.db — the same value SyncManager::TriggerSync writes via
  // Notebook::SetLastSyncUtc(GetCurrentTimestampMillis()) on VXCORE_OK.
  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  if (!notebook) {
    return 0;
  }
  return notebook->GetLastSyncUtc();
}

void SyncManager::SetLastSyncTime(const std::string &notebook_id, int64_t utc_millis) {
  // Mirror of LastSyncTime (the getter). Persists the per-device
  // last-successful-sync timestamp into metadata.db via Notebook::SetLastSyncUtc.
  // Lock-free like the getter: SetLastSyncUtc is not a backend/external call, so
  // it is exempt from the state_mutex_ "no external code under lock" rule. The
  // two-phase production sync path (StageOnly + NetworkPhaseOnly) does NOT write
  // this; VNote drives it from SyncService::onSyncFinished on the GUI thread, the
  // single thread that touches a notebook's metadata.db in production.
  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  if (!notebook) {
    return;
  }
  notebook->SetLastSyncUtc(utc_millis);
}

bool SyncManager::IsRegistered(const std::string &notebook_id) const {
  // Wave 14: lightweight runtime-registration predicate. Only acquires
  // state_mutex_ for the map lookup; NEVER calls into the backend. The
  // previous "is registered?" implementation routed through GetSyncStatus
  // -> GitSyncBackend::GetStatus which acquired the per-backend op_mutex_
  // blockingly — a race against worker-thread StageAndCommit /
  // FetchRebasePush that produced persistent VXCORE_ERR_SYNC_IN_PROGRESS
  // on every UI-driven repaint. This new path is op_mutex_-safe.
  std::lock_guard<std::mutex> lock(state_mutex_);
  return states_.find(notebook_id) != states_.end();
}

bool SyncManager::RegisteredRouteMatches(const std::string &notebook_id, const std::string &backend,
                                         const std::string &destination) const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  const auto it = registered_routes_.find(notebook_id);
  return !RegistrationBlockedLocked(notebook_id) && it != registered_routes_.end() &&
         it->second.first == backend && it->second.second == destination;
}

VxCoreError SyncManager::ValidateNotebook(const std::string &notebook_id) {
  if (HasLifecycleLease(notebook_id)) return VXCORE_ERR_SYNC_IN_PROGRESS;
  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  if (notebook == nullptr) {
    return VXCORE_ERR_NOT_FOUND;
  }
  if (notebook->IsHeadless()) return VXCORE_ERR_READ_ONLY;
  if (notebook->GetType() == NotebookType::Raw) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  if (notebook->IsEncryptionRecoveryRequired()) {
    return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
  }
  return VXCORE_OK;
}

VxCoreError SyncManager::EnableSync(const std::string &notebook_id, const SyncConfig &config) {
  VXCORE_LOG_DEBUG("SyncManager::EnableSync: notebook_id=%s", notebook_id.c_str());
  return EnableSyncImpl(notebook_id, config, nullptr, nullptr);
}

VxCoreError SyncManager::EnableSync(const std::string &notebook_id, const SyncConfig &config,
                                    const SyncCredentials &credentials) {
  VXCORE_LOG_DEBUG("SyncManager::EnableSync(creds): notebook_id=%s", notebook_id.c_str());
  // Wave 6.3 F4.4: legacy SyncCredentials overload is now a thin wrapper —
  // creds get wrapped in an InMemoryCredentialProvider and routed through
  // the provider pipeline. The backend never sees the raw SyncCredentials.
  auto provider = std::make_shared<InMemoryCredentialProvider>(credentials);
  return EnableSyncImpl(notebook_id, config, std::move(provider), nullptr);
}

VxCoreError SyncManager::EnableSync(const std::string &notebook_id, const SyncConfig &config,
                                    std::shared_ptr<ICredentialProvider> creds_provider) {
  VXCORE_LOG_DEBUG("SyncManager::EnableSync(provider): notebook_id=%s", notebook_id.c_str());
  return EnableSyncImpl(notebook_id, config, std::move(creds_provider), nullptr);
}

VxCoreError SyncManager::EnableSyncImpl(const std::string &notebook_id, const SyncConfig &input_config,
                                        std::shared_ptr<ICredentialProvider> provider,
                                        SyncBackendFactory factory_override) {
  SyncConfig config = input_config;
  RegistrationLease registration{*this, notebook_id};
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (RegistrationBlockedLocked(notebook_id)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    registrations_.emplace(notebook_id);
    registration.active = true;
    const bool ignore_tls_errors = config.tls_policy.ignore_errors;
    config.tls_policy = tls_policy_;
    // The notebook-scoped opt-in survives the process-wide trust policy.
    config.tls_policy.ignore_errors = ignore_tls_errors;
    tls_policy_locked_ = true;
  }
  if ((config.tls_policy.verifier || config.tls_policy.ignore_errors) &&
      config.backend != "webdav")
    return VXCORE_ERR_UNSUPPORTED;
  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Production guards apply only to the registry path. When a factory_override
  // is supplied (test path), the factory IS the source of truth — the
  // libgit2 init guard is bypassed so tests can run on hosts where libgit2 init
  // failed (e.g., the mock-only test executable).
  if (!factory_override) {
    if (config.backend == "git" && !LibGit2Init::ok()) {
      VXCORE_LOG_ERROR("SyncManager::EnableSyncImpl: libgit2 init failed for notebook: %s",
                       notebook_id.c_str());
      return VXCORE_ERR_GIT_INIT_FAILED;
    }
  }

  // Preserve the config visible to reentrant Initialize callbacks. Keep the
  // original nodes for nonallocating rollback; admission excludes competing
  // enable/disable/unregister and prepared handles until this scope exits.
  decltype(configs_cache_) configs;
  decltype(states_) states;
  decltype(backends_) backends;
  decltype(registered_routes_) routes;
  routes.try_emplace(
      notebook_id, config.backend,
      SyncRouteIdentity(config.backend, config.remote_url, notebook_manager_->DavUrlNormalizer()));
  auto route_node = routes.extract(notebook_id);
  configs.emplace(notebook_id, config);
  states.emplace(notebook_id, SyncState::kIdle);
  backends.emplace(notebook_id, nullptr);
  auto config_node = configs.extract(notebook_id);
  auto state_node = states.extract(notebook_id);
  auto backend_node = backends.extract(notebook_id);
  decltype(config_node) previous_config;
  decltype(state_node) previous_state;
  bool seeded = false;
  bool published = false;
  auto rollback = [&]() {
    if (!seeded || published) return;
    std::lock_guard<std::mutex> lock(state_mutex_);
    configs_cache_.erase(notebook_id);
    states_.erase(notebook_id);
    if (previous_config) configs_cache_.insert(std::move(previous_config));
    if (previous_state) states_.insert(std::move(previous_state));
  };
  struct Rollback {
    decltype(rollback) &run;
    ~Rollback() { run(); }
  } restore{rollback};
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    // Preserve a slot for every prepared lifecycle's final node insertion.
    const auto reserved = lifecycle_leases_.size() + 1;
    configs_cache_.reserve(configs_cache_.size() + reserved);
    states_.reserve(states_.size() + reserved);
    previous_config = configs_cache_.extract(notebook_id);
    previous_state = states_.extract(notebook_id);
    configs_cache_.insert(std::move(config_node));
    states_.insert(std::move(state_node));
    seeded = true;
  }

  // Factory dispatch (Task 6.2 F4.4). Provider is forwarded to both paths.
  // External: registry / supplied factory may construct a backend whose ctor
  // touches libgit2 — keep it outside state_mutex_.
  std::unique_ptr<ISyncBackend> backend;
  if (factory_override) {
    backend = factory_override(config, provider);
  } else {
    const std::string backend_name = config.backend.empty() ? "git" : config.backend;
    backend = SyncBackendRegistry::Instance().Create(backend_name, config, provider);
  }
  if (!backend) {
    VXCORE_LOG_WARN(
        "SyncManager::EnableSyncImpl: factory returned null for backend '%s' "
        "(notebook: %s)",
        config.backend.c_str(), notebook_id.c_str());
    return VXCORE_ERR_UNKNOWN_BACKEND;
  }

  // Wave 6.3 F4.4: AuthRequired now demands a non-null provider. The legacy
  // SetCredentials escape hatch is gone — callers that have raw SyncCredentials
  // must wrap them in an InMemoryCredentialProvider (the EnableSync(id, cfg,
  // creds) overload does this transparently). Rolls back maps so the caller
  // can retry without leaving the notebook half-enabled.
  if ((backend->GetCapabilities() & static_cast<uint32_t>(SyncCapability::AuthRequired)) &&
      !provider) {
    VXCORE_LOG_WARN(
        "SyncManager::EnableSyncImpl: backend '%s' requires AuthRequired "
        "but no ICredentialProvider was supplied (notebook: %s)",
        config.backend.c_str(), notebook_id.c_str());
    backend.reset();
    return VXCORE_ERR_MISSING_CREDENTIALS;
  }

  // Wave 6.3 F4.4: defense-in-depth — even when the factory's ctor took the
  // provider, we also forward it through ReplaceCredsProvider so backends
  // that ignore the ctor arg (e.g., the legacy MockBackendProxy used in
  // tests) still receive the provider. The base-class default is a no-op,
  // so backends that don't need credentials pay no cost.
  // EXTERNAL CALL — runs outside state_mutex_.
  if (provider) {
    backend->ReplaceCredsProvider(provider);
  }

  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  // EXTERNAL CALL — backend->Initialize may block on network I/O (libgit2
  // clone), fire progress callbacks, or call back into SyncManager.
  // MUST run outside state_mutex_.
  err = CaptureBackendError(notebook_id, *backend,
                            backend->Initialize(notebook->GetRootFolder(), config));
  if (err != VXCORE_OK) {
    return err;
  }

  // Recheck admission with the publication. Move the old backend out before
  // erasing its node so its destructor can reenter the manager after unlock.
  backend_node.mapped() = std::move(backend);
  std::unique_ptr<ISyncBackend> previous;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!registrations_.count(notebook_id) || lifecycle_leases_.count(notebook_id) ||
        lifecycle_leases_.count("")) return VXCORE_ERR_SYNC_IN_PROGRESS;
    backends_.reserve(backends_.size() + lifecycle_leases_.size() + 1);
    registered_routes_.reserve(registered_routes_.size() + lifecycle_leases_.size() + 1);
    const auto old = backends_.find(notebook_id);
    if (old != backends_.end()) previous = std::move(old->second);
    backends_.erase(notebook_id);
    backends_.insert(std::move(backend_node));
    registered_routes_.erase(notebook_id);
    registered_routes_.insert(std::move(route_node));
    deferred_phases_.erase(notebook_id);
    published = true;
  }
  VXCORE_LOG_INFO("Sync enabled for notebook: %s, backend: %s", notebook_id.c_str(),
                  config.backend.c_str());
  return VXCORE_OK;
}

VxCoreError SyncManager::DisableSync(const std::string &notebook_id) {
  VXCORE_LOG_DEBUG("SyncManager::DisableSync: notebook_id=%s", notebook_id.c_str());

  // Wave 10.1 (F2.4 part 2): move the owned backend out of the map under
  // lock, then destroy it OUTSIDE the lock. The backend dtor is external
  // (libgit2 shutdown, fd close) and could in principle re-enter SyncManager
  // — keep it out of the critical section.
  std::unique_ptr<ISyncBackend> doomed_backend;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (RegistrationBlockedLocked(notebook_id)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    auto it = backends_.find(notebook_id);
    if (it != backends_.end()) {
      doomed_backend = std::move(it->second);
      backends_.erase(it);
    }
    states_.erase(notebook_id);
    configs_cache_.erase(notebook_id);
    registered_routes_.erase(notebook_id);
    deferred_phases_.erase(notebook_id);
    last_errors_.erase(notebook_id);
  }
  // doomed_backend destructs here (lock released).

  VXCORE_LOG_INFO("Sync disabled for notebook: %s", notebook_id.c_str());
  return VXCORE_OK;
}

VxCoreError SyncManager::UnregisterBackend(const std::string &notebook_id) {
  VXCORE_LOG_DEBUG("SyncManager::UnregisterBackend: notebook_id=%s", notebook_id.c_str());

  // Mirrors DisableSync's locking discipline (AGENTS rule 6: "DisableSync
  // MUST destroy the backend outside the lock"). The only difference is
  // semantic: UnregisterBackend releases the runtime state for one notebook
  // without ANY persistence side effects (no on-disk JSON clear, no event
  // emission), used by consumers (e.g. VNote's notebook-close path) to
  // unmap libgit2 pack files without telling the user "sync was disabled".
  std::unique_ptr<ISyncBackend> doomed_backend;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (RegistrationBlockedLocked(notebook_id)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    last_errors_.erase(notebook_id);
    auto it = backends_.find(notebook_id);
    if (it == backends_.end()) {
      // Idempotent: notebook was never registered, nothing to release.
      return VXCORE_OK;
    }
    doomed_backend = std::move(it->second);
    backends_.erase(it);
    states_.erase(notebook_id);
    configs_cache_.erase(notebook_id);
    registered_routes_.erase(notebook_id);
    deferred_phases_.erase(notebook_id);
  }
  // doomed_backend destructs here (lock released) → ~GitSyncBackend →
  // git_repository_free → pack-file mmaps unmapped + fds closed.

  VXCORE_LOG_INFO("Sync runtime unregistered for notebook: %s", notebook_id.c_str());
  return VXCORE_OK;
}

VxCoreError SyncManager::CloneNotebook(const std::string &target_dir, const SyncConfig &config,
                                       std::shared_ptr<ICredentialProvider> provider,
                                       std::string &out_notebook_id) {
  // Legacy non-cancellable wrapper. Forward to the cancellable overload
  // with null token — preserves pre-cancellation behavior bit-for-bit.
  return CloneNotebook(target_dir, config, std::move(provider), /*cancellation=*/nullptr,
                       out_notebook_id);
}

VxCoreError SyncManager::CloneNotebook(const std::string &target_dir, const SyncConfig &input_config,
                                       std::shared_ptr<ICredentialProvider> provider,
                                       SyncCancellationPtr cancellation,
                                       std::string &out_notebook_id) {
  out_notebook_id.clear();
  const std::string lease_key;
  RegistrationLease registration{*this, lease_key};
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (RegistrationBlockedLocked(lease_key)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    registrations_.emplace(lease_key);
    registration.active = true;
  }
  std::string downloaded_id;
  const auto error =
      DownloadNotebook(target_dir, input_config, std::move(provider), cancellation, downloaded_id);
  if (error != VXCORE_OK) return error;
  if (cancellation && cancellation->IsCancelled()) return VXCORE_ERR_CANCELLED;
  return notebook_manager_->OpenNotebook(target_dir, out_notebook_id, &downloaded_id);
}

VxCoreError SyncManager::DownloadNotebook(const std::string &target_dir,
                                          const SyncConfig &input_config,
                                          std::shared_ptr<ICredentialProvider> provider,
                                          SyncCancellationPtr cancellation,
                                          std::string &out_notebook_id) {
  out_notebook_id.clear();
  SyncConfig config = input_config;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const bool ignore_tls_errors = config.tls_policy.ignore_errors;
    config.tls_policy = tls_policy_;
    // The notebook-scoped opt-in survives the process-wide trust policy.
    config.tls_policy.ignore_errors = ignore_tls_errors;
    tls_policy_locked_ = true;
  }
  if ((config.tls_policy.verifier || config.tls_policy.ignore_errors) &&
      config.backend != "webdav")
    return VXCORE_ERR_UNSUPPORTED;
  VXCORE_LOG_INFO("SyncManager::CloneNotebook: target_dir=%s backend=%s cancellable=%d",
                  target_dir.c_str(), config.backend.c_str(), cancellation ? 1 : 0);

  // Step 1: validate backend name non-empty. Per the SyncBackendRegistry
  // contract Create() returns nullptr for both unknown AND empty names, so
  // we differentiate the empty case here for a distinct error code that
  // callers can show as "you forgot to set a backend" vs "the backend
  // you asked for isn't built into this binary".
  if (config.backend.empty()) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: empty backend in config");
    return VXCORE_ERR_INVALID_PARAM;
  }

  // Libgit2 init guard for the git backend (mirrors EnableSyncImpl). The
  // registry would happily construct a GitSyncBackend even on a host where
  // libgit2 failed to initialize; the resulting Clone would then crash
  // inside libgit2. Reject explicitly with the existing error code.
  if (config.backend == "git" && !LibGit2Init::ok()) {
    VXCORE_LOG_ERROR("SyncManager::CloneNotebook: libgit2 init failed");
    return VXCORE_ERR_GIT_INIT_FAILED;
  }

  // Step 2: factory dispatch via the registry — external call, no lock.
  std::unique_ptr<ISyncBackend> backend =
      SyncBackendRegistry::Instance().Create(config.backend, config, provider);
  if (!backend) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: unknown backend '%s'", config.backend.c_str());
    return VXCORE_ERR_UNKNOWN_BACKEND;
  }

  // Step 3: capability gate — Clone() default body returns NOT_IMPLEMENTED,
  // but a backend can also opt-out by leaving Cloneable off its capability
  // bitmap. Reject up-front so we don't bother running Clone() just to
  // bounce out of its default implementation.
  if ((backend->GetCapabilities() & static_cast<uint32_t>(SyncCapability::Cloneable)) == 0u) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: backend '%s' does not advertise Cloneable",
                    config.backend.c_str());
    return VXCORE_ERR_NOT_IMPLEMENTED;
  }

  // Step 4: drive the clone. Backend writes the .git layout into
  // target_dir/vx_notebook/vx_sync/ and checks out the working tree. The
  // caller owns target_dir cleanup on failure (T22 staging-dir pattern).
  //
  // Install the cancellation token BEFORE Clone() so an early Cancel()
  // between install and Clone() entry is observed by the in-flight Clone().
  // Mirrors TriggerSync's lifecycle exactly. Clear unconditionally after
  // — the transient backend is about to be destroyed, but clearing keeps
  // the contract explicit and safe for backends that ignore SetCancellation
  // (default no-op base method).
  //
  // Pre-flight cancellation check: file:// fetches with minimal data may
  // legitimately never fire libgit2's transfer_progress callback, leaving
  // the cancellation flag unobserved. Explicit pre-check gives BEFORE-clone
  // cancel a reliable guarantee independent of libgit2's callback cadence.
  if (cancellation && cancellation->IsCancelled()) {
    VXCORE_LOG_INFO("SyncManager::CloneNotebook: cancellation requested before Clone()");
    return VXCORE_ERR_CANCELLED;
  }
  // Clone writes the target before the ordinary OpenNotebook registration.
  const auto admission = notebook_manager_->AdmitNotebook(target_dir);
  if (admission != VXCORE_OK) return admission;
  backend->SetCancellation(cancellation);
  VxCoreError clone_err =
      CaptureBackendError(target_dir, *backend, backend->Clone(target_dir, config));
  backend->SetCancellation(nullptr);
  if (clone_err != VXCORE_OK) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: backend Clone returned %d", clone_err);
    return clone_err;
  }

  // Post-clone cancellation check: even if backend->Clone() returned
  // VXCORE_OK, the user may have requested cancellation just as the libgit2
  // op completed. Honor that intent by NOT registering the notebook (the
  // caller is responsible for target_dir cleanup, matching the
  // "cancellation = no notebook registered" contract).
  if (cancellation && cancellation->IsCancelled()) {
    VXCORE_LOG_INFO("SyncManager::CloneNotebook: cancellation observed after Clone() completed");
    return VXCORE_ERR_CANCELLED;
  }

  // Backend has done its job. The transient backend instance gets destroyed
  // here — Clone is one-shot per T13's contract and we do NOT register it
  // in backends_. A subsequent EnableSync call (for the RW path) will
  // construct a fresh GitSyncBackend that hits OpenExistingRepo on the
  // .git layout we just wrote.
  backend.reset();

  // Step 5: validate the cloned tree IS a VNote notebook. BootstrapFromEmptyRemote
  // populates the working tree from whatever's in the remote — that may or
  // may not include vx_notebook/config.json (e.g., cloning a plain git repo).
  // The "vx_notebook/config.json" path mirrors Notebook::kConfigFileName +
  // BundledNotebook::kMetadataFolderName but those are protected/private —
  // duplicating the literal here is the cheapest fix and any drift would be
  // caught by test_clone_orchestrator_no_config_json.
  const std::string config_json_path =
      ConcatenatePaths(ConcatenatePaths(target_dir, "vx_notebook"), "config.json");
  if (!IsRegularFile(config_json_path)) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: cloned tree missing vx_notebook/config.json");
    return VXCORE_ERR_NOT_FOUND;
  }

  // Step 6: validate the config.json parses and carries a non-empty "id".
  // Empty id means "this might be a structurally-valid notebook but lacks
  // identity" — we refuse it rather than registering a notebook whose id
  // would collide with any other future clone. Use the LoadJsonFile helper
  // (no-throw error code) so a malformed file gives JSON_PARSE rather than
  // an exception escaping into the API layer.
  nlohmann::json config_json;
  VxCoreError load_err = LoadJsonFile(PathFromUtf8(config_json_path), config_json);
  if (load_err != VXCORE_OK) {
    VXCORE_LOG_WARN("SyncManager::CloneNotebook: cloned config.json failed to load (err=%d)",
                    load_err);
    return load_err;
  }
  const auto field = config_json.find(kJsonKeyId);
  if (field == config_json.end() || !field->is_string()) return VXCORE_ERR_INVALID_STATE;
  auto &id = field->get_ref<std::string &>();
  if (id.empty() || id.find('\0') != std::string::npos) return VXCORE_ERR_INVALID_STATE;
  out_notebook_id = std::move(id);
  return VXCORE_OK;
}

VxCoreError SyncManager::GetSyncConfig(const std::string &notebook_id, SyncConfig &out_config) {
  VXCORE_LOG_DEBUG("SyncManager::GetSyncConfig: notebook_id=%s", notebook_id.c_str());

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Task 7.5 (F3.2): configs_cache_ is a read-through cache; the authoritative
  // store is the per-notebook NotebookConfig JSON. Fast path: cache hit
  // returns immediately. Slow path: re-hydrate from notebook JSON and
  // populate the cache for next time. InvalidateConfigCache(id) (called by
  // external mutators) forces the slow path on the next request.
  // Wave 10.1 (F2.4 part 2): fast-path cache hit served entirely under lock.
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (lifecycle_leases_.count(notebook_id) || lifecycle_leases_.count(""))
      return VXCORE_ERR_SYNC_IN_PROGRESS;
    auto it = configs_cache_.find(notebook_id);
    if (it != configs_cache_.end()) {
      out_config = it->second;
      return VXCORE_OK;
    }
  }

  // Slow path: read notebook JSON outside the lock (notebook ptr is stable
  // for the lifetime of the open notebook, and GetConfig is a const accessor
  // on the notebook itself).
  auto *notebook = notebook_manager_->GetNotebook(notebook_id);
  const auto &nc = notebook->GetConfig();
  out_config.backend = nc.sync_backend;
  out_config.remote_url = nc.sync_remote_url;
  out_config.auto_sync_enabled = nc.auto_sync_enabled;
  out_config.tls_policy.ignore_errors = nc.sync_ignore_tls_errors;

  // Do not overwrite a config published while the owner read was in flight,
  // or consume the capacity reserved for a prepared account publication.
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (lifecycle_leases_.count(notebook_id) || lifecycle_leases_.count(""))
      return VXCORE_ERR_SYNC_IN_PROGRESS;
    const auto current = configs_cache_.find(notebook_id);
    if (current != configs_cache_.end()) {
      out_config = current->second;
    } else {
      configs_cache_.reserve(configs_cache_.size() + lifecycle_leases_.size() + 1);
      configs_cache_.emplace(notebook_id, out_config);
    }
  }
  return VXCORE_OK;
}

void SyncManager::InvalidateConfigCache(const std::string &notebook_id) {
  VXCORE_LOG_DEBUG("SyncManager::InvalidateConfigCache: notebook_id=%s", notebook_id.c_str());
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (lifecycle_leases_.count(notebook_id) || lifecycle_leases_.count("")) return;
  configs_cache_.erase(notebook_id);
}

VxCoreError SyncManager::TriggerSync(const std::string &notebook_id) {
  // Wave 12.2 / F5.9: legacy no-token wrapper. Forwards to the cancellable
  // overload with null — preserves pre-W12 behavior bit-for-bit.
  return TriggerSync(notebook_id, nullptr);
}

VxCoreError SyncManager::TriggerSync(const std::string &notebook_id,
                                     SyncCancellationPtr cancellation) {
  VXCORE_LOG_DEBUG("SyncManager::TriggerSync: notebook_id=%s cancellable=%d", notebook_id.c_str(),
                   cancellation ? 1 : 0);

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Wave 10.1 (F2.4 part 2): take a snapshot of the backend raw pointer and
  // perform the SYNC_NOT_ENABLED + NOT_IMPLEMENTED checks under lock, then
  // release before calling backend->Sync() (external — libgit2 network I/O,
  // progress callbacks, re-entry into SyncManager are all permitted).
  // The backend pointer is stable: DisableSync moves the unique_ptr out
  // under the same lock and destroys it after release, so a concurrent
  // DisableSync racing with TriggerSync sees one of two valid orderings.
  // Wave 12.2 (F5.9): in-flight cancellation now works — the caller passes
  // a token, we call backend->SetCancellation(token) BEFORE Sync(), and
  // unconditionally clear it afterwards.
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const size_t states_count = states_.count(notebook_id);
    VXCORE_LOG_DEBUG(
        "SyncManager::TriggerSync: states_ size=%zu count(notebook_id)=%zu "
        "(0 means reconcile-on-open did not populate runtime state)",
        states_.size(), states_count);

    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }

    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      return VXCORE_ERR_NOT_IMPLEMENTED;
    }
    backend_ptr = backend_it->second.get();
    states_[notebook_id] = SyncState::kStaging;
  }

  const bool deferred_apply =
      (backend_ptr->GetCapabilities() &
       static_cast<SyncCapabilities>(SyncCapability::DeferredLocalApply)) != 0;

  // T7 (sync-queue-convergence): emit sync.started OUTSIDE state_mutex_
  // (the lock above was already released by the closing brace). EventManager
  // fan-out is "external" per AGENTS.md § SyncManager Locking Discipline
  // rule 3 — listeners may call back into SyncManager.
  if (event_manager_) {
    event_manager_->Emit(events::kSyncStarted, {{kJsonKeyNotebookId, notebook_id}});
  }

  // EXTERNAL CALLS — outside state_mutex_. SetCancellation runs first so
  // an early Cancel() between install and Sync() entry is still observed
  // by the in-flight Sync().
  backend_ptr->SetCancellation(cancellation);
  // Wave 13.1 (F5.7 part 2): wire progress callback through the dispatcher.
  // The lambda captures only progress_dispatcher_ by reference — NO
  // state_mutex_ touch on the callback hot path. The dispatcher self-locks
  // and copies-before-invoke per Wave 0.5 contract.
  SyncProgressCallback progress_cb = [this](const SyncProgress &progress, void * /*userdata*/) {
    progress_dispatcher_.Dispatch(progress);
  };
  VxCoreError sync_err;
  if (deferred_apply) {
    // The manager's composite entry has the same safe boundary as staged consumers.
    // Its caller owns serialization and the metadata DB thread.
    progress_cb(SyncProgress{"Preparing notebook snapshot", 0.0f, SyncState::kStaging}, nullptr);
    sync_err = StageOnly(notebook_id, cancellation, nullptr);
    if (sync_err == VXCORE_OK) {
      progress_cb(SyncProgress{"Exchanging notebook revisions", 0.0f, SyncState::kFetching},
                  nullptr);
      sync_err = NetworkPhaseOnly(notebook_id, cancellation);
    }
    if (sync_err == VXCORE_OK) {
      progress_cb(SyncProgress{"Installing notebook revisions", 0.0f, SyncState::kMerging},
                  nullptr);
      std::vector<std::string> changed;
      sync_err = ApplyPhaseOnly(notebook_id, cancellation, {}, changed);
      const auto refresh_error = RefreshNotebookAfterSync(notebook_id);
      if (sync_err == VXCORE_OK) sync_err = refresh_error;
      if (sync_err == VXCORE_OK) {
        progress_cb(SyncProgress{"Notebook synchronized", 100.0f, SyncState::kIdle}, nullptr);
      }
    }
  } else {
    sync_err =
        CaptureBackendError(notebook_id, *backend_ptr, backend_ptr->Sync(progress_cb, nullptr));
  }
  // ALWAYS clear the token to avoid stale state on the next Sync() that
  // arrives without one. Safe even when SetCancellation is a no-op (Mock /
  // future non-cancellable backends).
  backend_ptr->SetCancellation(nullptr);

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (sync_err == VXCORE_OK) {
      states_[notebook_id] = SyncState::kIdle;
    } else if (sync_err == VXCORE_ERR_SYNC_CONFLICT) {
      states_[notebook_id] = SyncState::kConflicted;
    } else {
      states_[notebook_id] = SyncState::kError;
    }
  }

  if (sync_err == VXCORE_OK) {
    // DirtyTracker is self-locking and external to state_mutex_.
    if (!deferred_apply) ClearDirty(notebook_id);
    // Persist per-device "last successful sync" timestamp. Best-effort:
    // failure to write is logged inside SetLastSyncUtc but does NOT fail
    // the sync (the sync itself succeeded -- only the UI timestamp suffers).
    auto *notebook = notebook_manager_->GetNotebook(notebook_id);
    if (notebook) {
      notebook->SetLastSyncUtc(GetCurrentTimestampMillis());
    }
  }

  // T8 (sync-queue-convergence): emit sync.conflict BEFORE sync.finished,
  // enriched with the conflict file list. GetConflicts is external and MUST
  // run outside state_mutex_ — the lock above was already released. Backend
  // pointer stability mirrors the Sync() call above.
  if (sync_err == VXCORE_ERR_SYNC_CONFLICT && event_manager_) {
    std::vector<SyncConflictInfo> conflicts;
    backend_ptr->GetConflicts(conflicts);
    nlohmann::json files = nlohmann::json::array();
    for (const auto &c : conflicts) {
      files.push_back(c.path);
    }
    event_manager_->Emit(events::kSyncConflict,
                         {{kJsonKeyNotebookId, notebook_id}, {"files", files}});
  }

  // T7 (sync-queue-convergence): emit sync.finished OUTSIDE state_mutex_.
  // Payload carries the result code so subscribers can distinguish
  // OK / CONFLICT / NETWORK / AUTH_FAILED / ... without a separate event.
  if (event_manager_) {
    event_manager_->Emit(events::kSyncFinished, {{kJsonKeyNotebookId, notebook_id},
                                                 {"result", static_cast<int>(sync_err)}});
  }
  return sync_err;
}

VxCoreError SyncManager::StageOnly(const std::string &notebook_id, SyncCancellationPtr cancellation,
                                   bool *out_did_commit) {
  VXCORE_LOG_DEBUG("SyncManager::StageOnly: notebook_id=%s cancellable=%d", notebook_id.c_str(),
                   cancellation ? 1 : 0);

  if (out_did_commit != nullptr) {
    *out_did_commit = false;
  }

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Snapshot the backend pointer under state_mutex_, then release before
  // any external call. Mirrors TriggerSync. We deliberately do NOT flip
  // states_ nor emit kSyncStarted/Finished — those belong to the
  // higher-level orchestrator (the consumer that pairs StageOnly with
  // NetworkPhaseOnly). Keeps event semantics owned by exactly one layer.
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      return VXCORE_ERR_NOT_IMPLEMENTED;
    }
    backend_ptr = backend_it->second.get();
  }

  const bool deferred_apply =
      (backend_ptr->GetCapabilities() &
       static_cast<SyncCapabilities>(SyncCapability::DeferredLocalApply)) != 0;
  const uint64_t revision = deferred_apply ? dirty_tracker_.Revision(notebook_id) : 0;
  if (deferred_apply) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    // A previous failed metadata refresh still needs to be retried after this round.
    const auto old = deferred_phases_.find(notebook_id);
    const bool refresh_needed = old != deferred_phases_.end() && old->second.metadata_changed;
    auto &phase = deferred_phases_[notebook_id];
    phase = DeferredApplyState{};
    phase.metadata_changed = refresh_needed;
    states_[notebook_id] = SyncState::kStaging;
  }

  // EXTERNAL CALLS — outside state_mutex_. SetCancellation must run before
  // the phase so an early Cancel() between install and entry is observed.
  backend_ptr->SetCancellation(cancellation);
  VxCoreError stage_err =
      CaptureBackendError(notebook_id, *backend_ptr, backend_ptr->StageAndCommit(out_did_commit));
  backend_ptr->SetCancellation(nullptr);
  if (deferred_apply) {
    if (stage_err == VXCORE_OK && dirty_tracker_.Revision(notebook_id) != revision) {
      stage_err = VXCORE_ERR_SYNC_IN_PROGRESS;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (stage_err == VXCORE_OK) {
      auto &phase = deferred_phases_[notebook_id];
      phase.revision = revision;
      phase.has_revision = true;
    } else {
      states_[notebook_id] =
          stage_err == VXCORE_ERR_SYNC_CONFLICT ? SyncState::kConflicted : SyncState::kError;
    }
  }
  return stage_err;
}

VxCoreError SyncManager::NetworkPhaseOnly(const std::string &notebook_id,
                                          SyncCancellationPtr cancellation) {
  VXCORE_LOG_DEBUG("SyncManager::NetworkPhaseOnly: notebook_id=%s cancellable=%d",
                   notebook_id.c_str(), cancellation ? 1 : 0);

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      return VXCORE_ERR_NOT_IMPLEMENTED;
    }
    backend_ptr = backend_it->second.get();
  }

  backend_ptr->SetCancellation(cancellation);
  VxCoreError net_err =
      CaptureBackendError(notebook_id, *backend_ptr, backend_ptr->FetchRebasePush());
  backend_ptr->SetCancellation(nullptr);
  if ((backend_ptr->GetCapabilities() &
       static_cast<SyncCapabilities>(SyncCapability::DeferredLocalApply)) != 0) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    states_[notebook_id] = net_err == VXCORE_OK                  ? SyncState::kMerging
                           : net_err == VXCORE_ERR_SYNC_CONFLICT ? SyncState::kConflicted
                                                                 : SyncState::kError;
  }
  return net_err;
}

VxCoreError SyncManager::GetCapabilities(const std::string &notebook_id,
                                         SyncCapabilities &out_capabilities) {
  out_capabilities = 0;
  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) return err;

  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto it = backends_.find(notebook_id);
    if (it == backends_.end()) return VXCORE_ERR_NOT_IMPLEMENTED;
    backend_ptr = it->second.get();
  }
  out_capabilities = backend_ptr->GetCapabilities();
  return VXCORE_OK;
}

VxCoreError SyncManager::ApplyPhaseOnly(const std::string &notebook_id,
                                        SyncCancellationPtr cancellation,
                                        const std::vector<std::string> &protected_paths,
                                        std::vector<std::string> &out_changed_paths) {
  out_changed_paths.clear();
  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) return err;

  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto it = backends_.find(notebook_id);
    if (it == backends_.end()) return VXCORE_ERR_NOT_IMPLEMENTED;
    backend_ptr = it->second.get();
  }

  const bool deferred = (backend_ptr->GetCapabilities() &
                         static_cast<SyncCapabilities>(SyncCapability::DeferredLocalApply)) != 0;
  // Scope cancellation across exceptions too. No backend call holds state_mutex_.
  struct ResetCancellation {
    ISyncBackend *backend;
    ~ResetCancellation() { backend->SetCancellation(nullptr); }
  } reset{backend_ptr};
  backend_ptr->SetCancellation(cancellation);
  VxCoreError result = VXCORE_OK;
  try {
    if (cancellation && cancellation->IsCancelled()) {
      result = VXCORE_ERR_CANCELLED;
    } else if (deferred) {
      result = PrepareNotebookEncryptionSyncApply(*notebook_manager_->GetNotebook(notebook_id),
                                                  protected_paths);
    }
    if (result == VXCORE_OK) {
      result = CaptureBackendError(notebook_id, *backend_ptr,
                                   backend_ptr->ApplySync(protected_paths, out_changed_paths));
    }
  } catch (const std::bad_alloc &) {
    result = VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    result = VXCORE_ERR_UNKNOWN;
  }
  if (deferred) {
    const bool metadata_changed = std::any_of(
        out_changed_paths.begin(), out_changed_paths.end(), [](const std::string &path) {
          return path == "vx_notebook/config.json" ||
                 (path.compare(0, 21, "vx_notebook/contents/") == 0 &&
                  PathFilename(path) == "vx.json");
        });
    std::lock_guard<std::mutex> lock(state_mutex_);
    auto &phase = deferred_phases_[notebook_id];
    phase.applied = true;
    phase.result = result;
    phase.cancellation = cancellation;
    phase.metadata_changed = phase.metadata_changed || metadata_changed;
    states_[notebook_id] = result == VXCORE_OK                  ? SyncState::kMerging
                           : result == VXCORE_ERR_SYNC_CONFLICT ? SyncState::kConflicted
                                                                : SyncState::kError;
  }
  return result;
}

VxCoreError SyncManager::RefreshNotebookAfterSync(const std::string &notebook_id) {
  VxCoreError refresh = VXCORE_ERR_INVALID_STATE;
  return RefreshNotebookAfterSync(notebook_id, refresh);
}

VxCoreError SyncManager::RefreshNotebookAfterSync(const std::string &notebook_id,
                                                 VxCoreError &out_refresh_code) {
  out_refresh_code = VXCORE_ERR_INVALID_STATE;
  auto error = ValidateNotebook(notebook_id);
  if (error != VXCORE_OK) return out_refresh_code = error;
  DeferredApplyState phase;
  bool has_phase = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = deferred_phases_.find(notebook_id);
    if (it != deferred_phases_.end()) {
      phase = it->second;
      has_phase = true;
    }
  }
  if (has_phase && !phase.applied) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    states_[notebook_id] = SyncState::kError;
    return out_refresh_code = VXCORE_ERR_SYNC_IN_PROGRESS;
  }
  auto *notebook = dynamic_cast<BundledNotebook *>(notebook_manager_->GetNotebook(notebook_id));
  if (!notebook) return out_refresh_code = VXCORE_ERR_UNSUPPORTED;
  try {
    if (!has_phase || phase.metadata_changed) error = notebook->ReloadAfterSync();
  } catch (const std::bad_alloc &) {
    error = VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    error = VXCORE_ERR_UNKNOWN;
  }
  out_refresh_code = error;
  InvalidateConfigCache(notebook_id);
  if (!has_phase) return error;
  // A refresh of a partial publication cannot turn the original apply failure into success.
  const auto result = phase.result != VXCORE_OK ? phase.result
                      : phase.cancellation && phase.cancellation->IsCancelled()
                          ? VXCORE_ERR_CANCELLED
                          : error;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    states_[notebook_id] = result == VXCORE_OK                  ? SyncState::kIdle
                           : result == VXCORE_ERR_SYNC_CONFLICT ? SyncState::kConflicted
                                                                : SyncState::kError;
    if (result == VXCORE_OK) {
      deferred_phases_.erase(notebook_id);
    } else if (error == VXCORE_OK) {
      deferred_phases_[notebook_id].metadata_changed = false;
      deferred_phases_[notebook_id].result = result;
      deferred_phases_[notebook_id].cancellation.reset();
    }
  }
  if (result == VXCORE_OK && phase.has_revision) {
    dirty_tracker_.ClearIfUnchanged(notebook_id, phase.revision);
  }
  return result;
}

VxCoreError SyncManager::GetSyncStatus(const std::string &notebook_id, SyncState &out_state,
                                       std::vector<SyncFileInfo> &out_files) {
  VXCORE_LOG_DEBUG("SyncManager::GetSyncStatus: notebook_id=%s", notebook_id.c_str());

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Wave 10.1 (F2.4 part 2): snapshot state + backend pointer under lock,
  // release before calling backend->GetStatus() (external).
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    out_state = states_[notebook_id];

    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      out_files.clear();
      return VXCORE_OK;
    }
    backend_ptr = backend_it->second.get();
  }

  return backend_ptr->GetStatus(out_files);
}

VxCoreError SyncManager::GetConflicts(const std::string &notebook_id,
                                      std::vector<SyncConflictInfo> &out_conflicts) {
  VXCORE_LOG_DEBUG("SyncManager::GetConflicts: notebook_id=%s", notebook_id.c_str());

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Wave 10.1 (F2.4 part 2): see GetSyncStatus.
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }

    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      out_conflicts.clear();
      return VXCORE_OK;
    }
    backend_ptr = backend_it->second.get();
  }

  return backend_ptr->GetConflicts(out_conflicts);
}

VxCoreError SyncManager::ResolveConflict(const std::string &notebook_id, const std::string &path,
                                         SyncConflictResolution resolution) {
  VXCORE_LOG_DEBUG("SyncManager::ResolveConflict: notebook_id=%s path=%s", notebook_id.c_str(),
                   path.c_str());

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Wave 10.1 (F2.4 part 2): snapshot backend under lock, release before
  // calling external ResolveConflict + GetConflicts. Re-acquire lock to
  // flip states_ entry if the conflict set is now empty.
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      return VXCORE_ERR_NOT_IMPLEMENTED;
    }
    backend_ptr = backend_it->second.get();
  }

  VxCoreError resolve_err = CaptureBackendError(notebook_id, *backend_ptr,
                                                backend_ptr->ResolveConflict(path, resolution));
  if (resolve_err == VXCORE_OK) {
    std::vector<SyncConflictInfo> remaining;
    backend_ptr->GetConflicts(remaining);
    if (remaining.empty()) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      states_[notebook_id] = SyncState::kIdle;
    }
  }
  return resolve_err;
}

VxCoreError SyncManager::UpdateCredentials(const std::string &notebook_id,
                                           std::shared_ptr<ICredentialProvider> provider) {
  VXCORE_LOG_DEBUG("SyncManager::UpdateCredentials: notebook_id=%s", notebook_id.c_str());

  VxCoreError err = ValidateNotebook(notebook_id);
  if (err != VXCORE_OK) {
    return err;
  }

  // Wave 10.1 (F2.4 part 2): snapshot backend pointer under lock, release
  // before calling backend->ReplaceCredsProvider (external — backend has
  // its own creds_provider_mu_).
  ISyncBackend *backend_ptr = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (states_.find(notebook_id) == states_.end()) {
      return VXCORE_ERR_SYNC_NOT_ENABLED;
    }
    auto backend_it = backends_.find(notebook_id);
    if (backend_it == backends_.end()) {
      return VXCORE_ERR_NOT_IMPLEMENTED;
    }
    backend_ptr = backend_it->second.get();
  }

  // Wave 6.3 F4.4: atomic provider swap on the backend. The backend's
  // own creds_provider_mu_ serializes the shared_ptr replacement; any
  // in-flight Sync() uses the snapshot it captured at its own entry point
  // and is unaffected by this rotation.
  backend_ptr->ReplaceCredsProvider(std::move(provider));
  return VXCORE_OK;
}

VxCoreError SyncManager::EnableSyncWithFactoryForTesting(
    const std::string &notebook_id, const SyncConfig &config,
    std::shared_ptr<ICredentialProvider> provider, SyncBackendFactory factory_override) {
  VXCORE_LOG_DEBUG("SyncManager::EnableSyncWithFactoryForTesting: notebook_id=%s",
                   notebook_id.c_str());
  return EnableSyncImpl(notebook_id, config, std::move(provider), std::move(factory_override));
}

// Wave 13.1 (F5.7 part 2): progress dispatcher forwarders.
SyncProgressDispatcher::ObserverId SyncManager::RegisterProgressObserver(
    std::function<void(const SyncProgress &)> observer) {
  return progress_dispatcher_.Register(std::move(observer));
}

void SyncManager::UnregisterProgressObserver(SyncProgressDispatcher::ObserverId id) {
  progress_dispatcher_.Unregister(id);
}

}  // namespace vxcore
