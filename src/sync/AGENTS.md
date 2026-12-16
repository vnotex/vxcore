# Agent Guidelines for src/sync

src/sync contains the pluggable notebook synchronization backend layer.
It provides an abstract `ISyncBackend` interface, a `SyncManager` orchestrator, and all supporting types.
GitSyncBackend, WebDavSyncBackend and JianguoyunSyncBackend are implemented. The application
recognizes exactly `git`, `webdav` and `jianguoyun`; managed Jianguoyun storage never weakens the
strict ordinary-file WebDAV protocol.

## Git HTTP authentication

`MaybeEmbedPatInUrl()` supports HTTP and HTTPS without changing the scheme. Its PAT-bearing
result is transient: use only detached/in-memory libgit2 remotes, never persisted origin or
notebook config, logs, or credential-provider lookup keys. Initial bootstrap fetch reuses the
`MakeRemoteCallbacks()` credential snapshot, just like later pipeline operations.
Reopening an existing repository may rebind username-only HTTP/HTTPS userinfo without losing
history. Password-bearing URLs and changes to scheme, host, port, path, query or fragment
remain distinct endpoints. HTTP provides no transport encryption; clients own disclosure.

## Architecture

```
C API (vxcore_sync_*)
    │
    ▼
SyncManager                         ← Orchestrator (per-notebook backend dispatch)
    │
    ├── backends_  map<id, unique_ptr<ISyncBackend>>   ← Concrete backend instances
    ├── states_    map<id, SyncState>                   ← Per-notebook sync state
    ├── configs_   map<id, SyncConfig>                  ← Per-notebook sync config (runtime)
    └── dirty_tracker_  DirtyTracker                    ← Paths plus per-notebook mutation generations

ISyncBackend                        ← Synchronous backend contract with optional split phases
    │
    ├── GitSyncBackend (libgit2-based)
    ├── WebDavSyncBackend (libcurl + pugixml)
    ├── OneDriveSyncBackend (future)
    ├── DropboxSyncBackend (future)
    └── BaiduNetDiskSyncBackend (future)
```

### Data Flow

```
User Code
    │
    ▼
vxcore_sync_enable(ctx, notebook_id, config_json)
    │
    ▼
VxCoreContext::sync_manager (unique_ptr<SyncManager>)
    │
    ├── ValidateNotebook(notebook_id)
    │     ├── NotebookManager::GetNotebook()
    │     ├── Reject if nullptr → VXCORE_ERR_NOT_FOUND
    │     └── Reject if Raw → VXCORE_ERR_UNSUPPORTED
    │
    └── EnableSync / TriggerSync / GetStatus / ...
          ├── Check states_ map → SYNC_NOT_ENABLED if absent
          └── Check backends_ map → NOT_IMPLEMENTED if no backend registered
```

### Validation Flow (Two-Step)

Every SyncManager method that operates on a notebook follows this pattern:

1. **`ValidateNotebook(notebook_id)`** — Checks notebook exists and is bundled (not raw)
2. **State check** — Verifies sync is enabled for this notebook (`states_` map)
3. **Backend check** — Verifies a concrete backend is registered (`backends_` map)

| Condition | Error Code |
|-----------|------------|
| Notebook not found | `VXCORE_ERR_NOT_FOUND` |
| Notebook is raw type | `VXCORE_ERR_UNSUPPORTED` |
| Sync not enabled | `VXCORE_ERR_SYNC_NOT_ENABLED` |
| No backend registered | `VXCORE_ERR_NOT_IMPLEMENTED` |

## File Reference

| File | Purpose |
|------|---------|
| `sync_types.h` | Enums (`SyncState`, `SyncFileStatus`, `SyncConflictResolution`), structs (`SyncConfig`, `SyncProgress`, `SyncFileInfo`, `SyncConflictInfo`, `SyncCredentials`), `SyncProgressCallback` typedef, `SyncConfig::FromJson()`/`ToJson()` |
| `sync_backend.h` | `ISyncBackend` pure virtual class. Wave 4.5 removed Push/Pull/Shutdown. Wave 6.3 F4.4 removed `SetCredentials` and added `ReplaceCredsProvider`/`GetCredsProviderSnapshot` (default no-op/null). Credentials are now supplied via `ICredentialProvider` at construction time and rotated via `ReplaceCredsProvider`. |
| `sync_manager.h` | `SyncManager` class: per-notebook dispatch, dirty tracking via `EventManager` |
| `sync_manager.cpp` | `SyncManager` implementation (validation, state management, event subscription, dirty tracking) |
| `git/git_sync_backend.h` | `GitSyncBackend` class declaration (inherits `ISyncBackend`) — composition root |
| `git/git_sync_backend.cpp` | Composition root implementation: orchestrates Sync/Push/Pull, retry loop, delegates phases |
| `git/git_handles.h` | `unique_ptr` aliases for libgit2 handle types (used in new extracted code only) |
| `git/git_error_translator.{h,cpp}` | `TranslateGitError(int rc) -> VxCoreError` — libgit2 error class mapping |
| `git/git_defaults.{h,cpp}` | `kDefaultGitignore`, `kDefaultGitattributes`, `WriteIfMissing`, `BuildGitignoreContent` |
| `git/git_config_fixer.{h,cpp}` | `RebindCoreWorktree` — pre-open INI rewriter for stale `core.worktree` paths |
| `git/gitkeep_sweeper.{h,cpp}` | `EnsureGitkeepFiles` + skip-list helpers + `IsOwnedMarker` (data-safety zero-byte rule) |
| `git/git_credential_callback.{h,cpp}` | `GitCredentialPayload` struct + `GitSyncBackendCredentialCb` + `MakeRemoteCallbacks` (payload-based dispatch; no friend) |
| `git/git_repo_bootstrap.{h,cpp}` | `Initialize` state machine: re-open / clone-into-empty / init-and-push helpers |
| `git/git_sync_pipeline.{h,cpp}` | `GitSyncPipeline` class: Stage/Commit/Fetch/Rebase/Push + ApplyDefaultGitConfig + RemoteHasRefs + ContinueRebaseAfterResolution |
| `git/git_conflict_resolver.{h,cpp}` | `GitConflictResolver` class: GetConflicts + ResolveConflict |
| `git/libgit2_init.h` | `LibGit2Init` RAII helper that calls `git_libgit2_init`/`shutdown` |
| `git/libgit2_init.cpp` | Reference-counted `git_libgit2_init` wrapper (thread-safe) |
| `sync_builtin_backends.cpp` | Explicit `RegisterBuiltinBackends` registers `git`, `webdav` and `jianguoyun` once through the registry. No static initializer or linker anchor. |

### Related Files Outside src/sync

| File | What's There |
|------|-------------|
| `include/vxcore/vxcore_types.h` | Error codes 21-25 (`SYNC_IN_PROGRESS`, `CONFLICT`, `AUTH_FAILED`, `NETWORK`, `NOT_ENABLED`), `VxCoreEventCallback` typedef |
| `include/vxcore/vxcore.h` | 9 C API declarations (`vxcore_sync_{enable,disable,trigger,get_status,get_conflicts,resolve_conflict,set_credentials,is_ready,get_last_sync_utc}`) |
| `src/api/vxcore_sync_api.cpp` | C API implementations with JSON serialization and null checks |
| `src/core/context.h` | `VxCoreContext` owns `sync_manager`, `event_manager`, `work_queue_manager` (member order matters — see Thread Safety) |
| `src/core/event_manager.h/.cpp` | `EventManager` subscribe/emit system — SyncManager subscribes to file/folder events |
| `src/core/event_names.h` | Event name constants: `file.created`, `file.saved`, `file.deleted`, `file.moved`, `folder.created`, `folder.deleted`, `notebook.opened`, `notebook.closed` |
| `src/core/notebook.h` | `NotebookConfig` sync fields: `sync_enabled`, `sync_backend`, `sync_remote_url`, `auto_sync_enabled` |
| `src/core/notebook.cpp` | `FromJson()`/`ToJson()` for sync fields |
| `tests/test_sync.cpp` | 14 test cases: error paths, raw rejection, config roundtrip, `backend_options`/`extra` roundtrip |
| `tests/test_event_manager.cpp` | 18 tests including 4 SyncManager dirty-tracking integration tests |

## Types Reference

### Enums

```cpp
enum class SyncState {
  kIdle,          // No sync activity
  kStaging,       // Preparing local changes (e.g., git add)
  kFetching,      // Downloading remote changes
  kAnalyzing,     // Comparing local vs remote
  kMerging,       // Resolving differences
  kPushing,       // Uploading local changes
  kError,         // Sync failed
  kConflicted     // Unresolved conflicts exist
};

enum class SyncFileStatus {
  kUnchanged, kModifiedLocal, kModifiedRemote, kConflicted,
  kAddedLocal, kAddedRemote, kDeletedLocal, kDeletedRemote
};

enum class SyncConflictResolution {
  kKeepBoth,      // Rename conflict copy as file.sync-conflict-{timestamp}.ext
  kKeepLocal,     // Overwrite remote with local
  kKeepRemote     // Overwrite local with remote
};
```

### Structs

| Struct | Fields | Notes |
|--------|--------|-------|
| `SyncConfig` | `enabled`, `backend`, `remote_url`, `auto_sync_enabled`, `exclude_paths`, `backend_options`, `auto_commit_merges` | Has `FromJson()`/`ToJson()`. Default `auto_sync_enabled`: true. Default excludes: `*.vswp`, `vx_notebook/vx_sync/`. `backend_options` is an opaque JSON bag for backend-specific config. `auto_commit_merges` (default true) gates Pull auto-commit behavior — see Pull Auto-Commit Semantics below. |
| `SyncProgress` | `message`, `percentage`, `current_state` | Passed to `SyncProgressCallback` during sync operations |
| `SyncFileInfo` | `path`, `status` | Per-file sync status |
| `SyncConflictInfo` | `path`, `local_modified_utc`, `remote_modified_utc`, `is_binary`, `can_keep_both` | `canKeepBoth` is backend data. Metadata/encrypted WebDAV conflicts and encrypted Git conflicts refuse Keep Both. |
| `SyncCredentials` | `personal_access_token`, `author_name`, `author_email`, `extra` | Runtime only. Git uses `pat`; WebDAV uses `extra.username` and `extra.password`. No credentials enter notebook config or durable sync state. |

### Callback

```cpp
using SyncProgressCallback = std::function<void(const SyncProgress &progress, void *userdata)>;
```

> **Integration note (audit D10)**: backends MUST honour a non-null callback
> when one is supplied, but as of today the orchestrator (`SyncManager::TriggerSync`)
> forwards progress through its dispatcher. Deferred composite triggers use the same guarded
> phases as staged callers; WebDavSyncBackend::Sync also supports standalone callback callers.

## ISyncBackend Interface

`sync_backend.h` is authoritative. Implement identity/capabilities/initialization, composite
`Sync`, network-free status/conflicts, resolution, and any advertised optional features.
Credential providers and cancellation tokens are snapshotted under short mutexes; callbacks
and network work never execute under a state mutex. `GetLastError` returns fixed redacted
operation diagnostics. There are no Push, Pull, Shutdown or SetCredentials virtuals.

The split entry points retain their names: `StageAndCommit`, `FetchRebasePush`, and optional
`ApplySync(protected_paths, changed_paths)`. A backend without `DeferredLocalApply` (bit 7)
has no deferred transaction; its default ApplySync clears output and succeeds. WebDAV overrides
all three phases; Git keeps its existing two-phase behavior. `Clone` uses a caller-owned EMPTY
staging directory and leaves runtime registration to the caller.

## C API Reference

All functions take `VxCoreContextHandle` as first parameter. All return `VxCoreError`.
Output strings must be freed with `vxcore_string_free()`.

| Function | Parameters | Notes |
|----------|-----------|-------|
| `vxcore_sync_enable` | `notebook_id`, `config_json`, `credentials_json` (nullable, see next row) | JSON keys: `backend`, `remoteUrl`, `autoSyncEnabled`, `backendOptions` |
| `vxcore_sync_disable` | `notebook_id` | Clears runtime backend/state/cache only; the consumer owns portable routing and keychain cleanup |
| `vxcore_sync_trigger` | `notebook_id` | Returns `SYNC_NOT_ENABLED` or `NOT_IMPLEMENTED` until backend exists. Clears dirty state on success. |
| `vxcore_sync_get_status` | `notebook_id`, `out_status_json` | Output: `{"state":"idle","files":[{"path":"...","status":"..."}]}` |
| `vxcore_sync_get_conflicts` | `notebook_id`, `out_conflicts_json` | Output: `{"conflicts":[{"path":"...","localModifiedUtc":0,"remoteModifiedUtc":0,"isBinary":false}]}` |
| `vxcore_sync_resolve_conflict` | `notebook_id`, `path`, `resolution` | Resolution strings: `"keep_both"`, `"keep_local"`, `"keep_remote"` |
| `vxcore_sync_set_credentials` | `notebook_id`, `credentials_json` | Rotate credentials on already-enabled notebook. JSON keys: `pat`, `authorName`, `authorEmail`, `extra` |
| `vxcore_sync_enable` (cont.) | `credentials_json` (4th arg, nullable) | When non-NULL: enable + set credentials atomically (needed when Initialize requires auth, e.g., authenticated git clone). When NULL: legacy creds-less path via NoOpCredentialProvider. |
| `vxcore_sync_is_ready` | `notebook_id`, `out_ready` | Returns 1 if `syncEnabled` is true AND `syncBackend` is non-empty AND `syncRemoteUrl` is non-empty. Reads notebook JSON directly; **bypasses `SyncManager`** (no `states_`/`backends_` check). |
| `vxcore_sync_get_last_sync_utc` | `notebook_id`, `out_utc_millis` | Returns the per-device last successful sync timestamp (ms since Unix epoch) from `metadata.db`. **Bypasses `SyncManager`**. Returns 0 if never synced on this device. |
| `vxcore_sync_get_capabilities` | `notebook_id`, required `out_capabilities` | Initialized output bitmask; query before selecting the apply path |
| `vxcore_sync_apply_phase` | `notebook_id`, cancellation, protected-path JSON array, changed-path JSON output | Network-free installation; changed paths also returned after partial failure |
| `vxcore_sync_set_apply_in_progress` | `notebook_id`, `active` (0/1) | Runtime reservation; not persisted read-only state |
| `vxcore_sync_refresh_notebook` | `notebook_id` | Metadata-owner-thread refresh/finalization; no lifecycle pair or success timestamp |
| `vxcore_sync_check_reconfiguration` | `notebook_id` | Offline persisted Git index and current WebDAV recovery check, including disabled runtime |

### JSON Key Mapping (C API ↔ C++ Struct)

| JSON Key (camelCase) | C++ Member (snake_case) | Type |
|---------------------|------------------------|------|
| `backend` | `SyncConfig::backend` | string |
| `remoteUrl` | `SyncConfig::remote_url` | string |
| `autoSyncEnabled` | `SyncConfig::auto_sync_enabled` | bool |
| `backendOptions` | `SyncConfig::backend_options` | object (opaque). For the git backend, parsed into the typed `GitOptions` struct (`src/sync/git/git_options.h`) once during `Initialize()`. Known keys: `sslVerify` (bool, default true), `connectTimeoutMs` (int, default 30000), `proxyUrl` (string, default empty). Unknown keys are ignored; malformed values silently fall back to defaults. |
| `excludePaths` | `SyncConfig::exclude_paths` | string array |
| `extra` | `SyncCredentials::extra` | object (opaque) |
| `syncEnabled` | `NotebookConfig::sync_enabled` | bool |
| `syncBackend` | `NotebookConfig::sync_backend` | string |
| `syncRemoteUrl` | `NotebookConfig::sync_remote_url` | string |
| `autoSyncEnabled` | `NotebookConfig::auto_sync_enabled` | bool |
| `localModifiedUtc` | `SyncConflictInfo::local_modified_utc` | int64 |
| `remoteModifiedUtc` | `SyncConflictInfo::remote_modified_utc` | int64 |
| `isBinary` | `SyncConflictInfo::is_binary` | bool |

## NotebookConfig Sync Fields

Sync configuration is stored in `vx_notebook/config.json` as flat fields on `NotebookConfig`:

```cpp
struct NotebookConfig {
  // ... existing fields ...
  bool sync_enabled = false;
  std::string sync_backend;          // e.g., "git", "webdav"
  std::string sync_remote_url;       // e.g., "https://github.com/user/repo.git"
  bool auto_sync_enabled = true;     // Auto-sync on dirty gate (default true)
};
```

**Design decisions:**
- Flat fields (not a nested `SyncConfig` struct) — keeps `NotebookConfig` simple
- Backend type + remote URL are portable (stored in notebook folder)
- Credentials are NOT stored here (see `SyncCredentials` — PAT lives in the OS keychain via `SyncCredentialsStore` on the Qt side; vxcore itself never persists credentials)
- `metadata.db` is NOT in the notebook folder (lives in `local_data_folder`)

## Design Constraints

| Constraint | Rationale |
|-----------|-----------|
| Bundled notebooks only | Raw notebooks have no `vx_notebook/` folder for sync state |
| No Qt dependencies | vxcore is a pure C/C++ library |
| No network code in skeleton | Backends implement their own transport |
| No credential storage | Credentials are per-device; the Qt layer stores the PAT in the OS keychain via `SyncCredentialsStore`. Wave 6.3 F4.4: vxcore receives credentials at runtime via `ICredentialProvider` (supplied at factory time and rotated via `SyncManager::UpdateCredentials` → `ISyncBackend::ReplaceCredsProvider`) and never persists them. |
| Recycle bin IS synced | `vx_recycle_bin/` is included so deletions propagate across devices |
| Sync state directory: `vx_notebook/vx_sync/` | Backend-specific state (e.g., `.git/`) lives here |
| Conflict naming: `file.sync-conflict-{timestamp}.ext` | Syncthing-style, keeps both versions |

## WebDAV backend

`webdav/webdav_transport.*`, `webdav_state.*`, and `webdav_sync_backend.*` separate synchronous
HTTP/XML, durable state/path validation, and three-way reconciliation.
`http/sync_http_client.*` owns shared synchronous HTTP mechanics; strict DAV validation stays in
the WebDAV adapter. `cmake/webdav_sources.cmake` and `cmake/sync_http_sources.cmake` are the source
inventories. Windows/Linux use pinned static curl 8.22.0; Windows uses
Schannel with the Windows 7 target, Linux uses OpenSSL. Apple uses the active SDK/system libcurl
(minimum API 7.64), never a Homebrew architecture-specific fallback. pugixml 1.16 parses DAV XML.

The URL names one existing dedicated HTTP or HTTPS collection. Initialize validates notebook UUID and
probes strong ETags/create-if-absent/tagged MOVE/conditional file DELETE using journaled owned
scratch resources only. First publication conditionally claims `vx_notebook/config.json` before
other user files. Missing baseline means non-destructive union, never deletion propagation.

Setup errors retain the failed identity/capability-probe step and transport diagnostic. HTTP
failures identify method/status; missing, weak and invalid file ETags remain distinct from
method rejection. Negative probes report expected HTTP 412 and the last response status.
Never append a successful HTTP status to a backend-only validation failure. Diagnostics use
fixed text/protocol names/numeric statuses, never credentials, URLs, paths, server-supplied
header values or response bodies. Do not weaken conditional-operation checks to accommodate
a provider.

Private state is `vx_notebook/vx_sync/webdav/{state,pending}.json` plus immutable snapshots;
probe ownership has a separate same-schema `probe` ledger. Version-1 bindings contain notebook
UUID, canonical URL and username SHA-256, never a password or absolute local root. Validate all
journal paths/hashes/stages before use. Intent precedes mutation; confirmed stages and both-side
verification precede baseline acknowledgement. Lost acknowledgements revalidate old/new/other
state rather than replaying unsafe writes. Conflicts and selected resolutions survive restart;
new local hashes or remote ETags invalidate stale choices.

Remote content remains ordinary editable files: notes, assets, unindexed files, comments, folder
metadata and recycle data. Ciphertext is copied unchanged. Exclude private sync/transfer state,
`.git`, swap files and owned staging artifacts. Local reserved `.vnote-webdav-tmp-` names and
symlinks/reparse points are errors; other clients' scratch is never collected. Project only the
four routing fields out of synchronized notebook config and restore device routing on local
installation. Preserve unknown configuration fields and raw bytes for every other file.

A complete remote scan precedes deletion decisions. File writes use verified scratch PUT plus
conditioned MOVE; file deletes use exact If-Match. Never DELETE a remote collection; retain empty
containers and preserve concurrently added children. File/collection collisions fail before
mutations. Conflicts preserve whole versions, with no text/JSON merge. Keep Both is forbidden for
metadata and encrypted content; ordinary binary files remain supported.

HTTPS certificate and hostname verification are mandatory. HTTP is allowed for any host,
but exposes credentials and notebook data in transit. Auth is challenge Basic/Digest, and PUT uses Expect:100-continue
before streaming. Writes never follow redirects or transparently replay. Read redirects are
bounded and same-origin/root-contained. DAV XML is limited to 16 MiB, traversal to depth 256 and
250,000 resources; invalid/partial responses fail closed. Bodies stream in 64 KiB chunks, with
30 s connect, 60 s no-progress and 30 min request limits; multi-wait cancellation polls within
100 ms. A custom test CA is available only under actual vxcore test mode.

`tests/run_webdav_test.py -- <executable> [args]` owns an isolated authenticated loopback fixture,
uses TLS by default and never installs a host CA. `--http` is direct-core-only. Tests cover real
HTTP, process crash boundaries and durable file state; fixture success does not establish
Nextcloud/Apache or untested platform compatibility.

## Jianguoyun managed storage

`jianguoyun/jianguoyun_{transport,state,sync_backend}.*` implement backend `jianguoyun` separately
from `webdav`. The production URL must be HTTPS at `dav.jianguoyun.com`, default port 443, with a
dedicated collection below `/dav/` (never the account root). No host-based protocol switch or
fallback is permitted. Test endpoints require actual core test mode AND an exact HTTPS-loopback
`VXCORE_WEBDAV_TEST_URL`; setting environment variables alone never disables endpoint/TLS checks.

Remote `.vnote-sync/head.json` is the only mutable publication record. Immutable full-tree commits
live at `commits/<sha256>.json`, payload chunks at `objects/<prefix>/<sha256>`, and journal-owned
uploads at `staging/<operationId>/<objectId>`. Chunk objects are at most 16 MiB, streamed through
64 KiB buffers. Manifests are bounded to 128 MiB, 250,000 entries and depth 256; ancestry traversal
is bounded to 4,096 commits. Local notebooks remain ordinary files; do not edit managed cloud
storage as a notebook. Full config projection and ciphertext preservation match WebDAV.

Stage PUT -> GET/hash verification -> create-only MOVE -> canonical GET/hash verification makes
objects immutable. Never PUT or DELETE canonical objects/commits. Only `head.json` uses PUT with
its exact raw provider ETag. Jianguoyun omits PUT response ETags and ignores GET conditions,
create-if-absent PUT, DELETE conditions and lock tokens; do not substitute those for publication
protection. A MOVE 409 requires validating the existing destination, not assuming success.
Directory MKCOL 201 does not establish ownership. No synchronized DELETE/LOCK or automatic remote
GC: tombstones, prior commits and abandoned uploads remain retained, so remote storage grows.
Normal sync and clone follow hash references, not capped/paginated directory inventories.

Initialize authenticates/probes and binds an existing matching repository without publishing a
production head. Genesis is published only by the first network sync after consumer persistence.
Fresh same-notebook bootstrap losers adopt the winning repository with non-destructive union;
a previously bound missing/recreated/forked repository fails closed. Conflicts retain whole
versions; metadata/ciphertext cannot Keep Both. File/directory collisions require rename before
publication, not recursive subtree overwrite.

State, pending journal, probe ledger and snapshots live under `vx_notebook/vx_sync/jianguoyun/`.
Bind notebook/repository UUIDs, canonical URL and username hash, never secrets or absolute roots.
`stagedUploaded` is not proof of publication: only canonical GET+hash permits `publishedVerified`.
On a lost head acknowledgement, exact intended bytes establish that head; verified descendant
inclusion establishes publication only and requires re-analysis against the current head.
Quota/cancellation preserves progress; bounded Retry-After is diagnostic text, not a backend timer.

The existing deferred apply/GUI reservation contract applies unchanged. Baselines advance only
for installed/revalidated paths; success time remains consumer-owned after metadata refresh.
An interrupted own apply may temporarily mix key/metadata revisions: validate its journaled
completed cohort only when actual fingerprints still match expected/intended operations, then
keep actual fingerprints for subsequent preflight. File IDs and encryption document IDs are
independent. Only incoming envelope replacement requires key locking; outgoing publication and
Keep Local must not revoke existing leases. Offline `InspectRecovery` validates structure and
snapshot types/lengths without hashing attachment contents on hot GUI/protected-read paths.

Retired-only directories are clean inactive bindings. Core/Git/controller guards preserve both
`webdav` and `jianguoyun` siblings and inspect archives with the matching schema. Unknown entries,
malformed recovery and reparse points still fail closed.

Provider fixtures use `tests/run_webdav_test.py --profile jianguoyun -- <executable>`; strict is
the default and reset preserves the selected profile. `webdav_live_smoke` is opt-in, requires
explicitly owned collections/workspaces and transient environment credentials, and is never a
default credentialed CTest. Fixtures do not replace qualification against a real provider.

## Git Sync Backend

`GitSyncBackend` is the first concrete `ISyncBackend` implementation. It uses
[libgit2](https://libgit2.org/) (vendored as a nested submodule under
`libs/vxcore/third_party/libgit2`). The implementation is split across multiple
focused files under `libs/vxcore/src/sync/git/` (21 files: 10 `{name}.h` + 10 `{name}.cpp` pairs plus `git_handles.h` which is header-only). See File Map below.

> **Note**: Earlier revisions of this doc claimed `GitSyncBackend` was built
> "whenever `VXCORE_ENABLE_GIT_SYNC` is `ON` (default)". That option does NOT
> exist in `libs/vxcore/CMakeLists.txt` — git sync is always built. The option
> is tracked as a deferred audit doc-drift fix.

### File Map

| File | Purpose |
|------|---------|
| `git/git_sync_backend.h` | `GitSyncBackend` class declaration (inherits `ISyncBackend`) — composition root |
| `git/git_sync_backend.cpp` | Composition root: Sync/Push/Pull orchestration + retry loop; delegates to extracted classes/helpers |
| `git/git_handles.h` | RAII `unique_ptr` aliases for 14 libgit2 handle types (used in NEW extracted code only — existing manual cleanup blocks unchanged) |
| `git/git_error_translator.{h,cpp}` | `TranslateGitError(int rc)` — collapses libgit2 error classes into `VxCoreError` |
| `git/git_defaults.{h,cpp}` | Default `.gitignore`/`.gitattributes` content + `WriteIfMissing` + `BuildGitignoreContent` |
| `git/git_config_fixer.{h,cpp}` | `RebindCoreWorktree` — pre-open INI rewriter that fixes stale `core.worktree` paths before libgit2 opens the repo |
| `git/gitkeep_sweeper.{h,cpp}` | `EnsureGitkeepFiles` + 5 helpers (skip-list, IsOwnedMarker, IsEffectivelyEmpty); see Gitkeep Injection section below |
| `git/git_credential_callback.{h,cpp}` | `GitCredentialPayload` (PAT-only struct), `GitSyncBackendCredentialCb`, `MakeRemoteCallbacks` (centralized wiring). Friend-free; payload-based dispatch |
| `git/git_repo_bootstrap.{h,cpp}` | `Initialize` state machine: `OpenExistingRepo` / `BootstrapFromEmptyRemote` (clone) / `BootstrapToEmptyRemote` (init+push) / `ScrubGitlink` / `InitEmptyRepoWithRemote` |
| `git/git_sync_pipeline.{h,cpp}` | `GitSyncPipeline` class — single-shot phase methods: `StageAll`, `CommitIndex`, `FetchOrigin`, `RebaseOntoOrigin`, `PushOrigin`, `ApplyDefaultGitConfig`, `RemoteHasRefs`, `ContinueRebaseAfterResolution`. Retry loop stays in `GitSyncBackend::Sync` (composition root). |
| `git/git_conflict_resolver.{h,cpp}` | `GitConflictResolver` class — `GetConflicts` + `ResolveConflict` |
| `git/libgit2_init.{h,cpp}` | `LibGit2Init` RAII helper (reference-counted `git_libgit2_init` wrapper) |

### Repository Layout

The git working tree IS the notebook root, but the gitdir is hidden inside the
`vx_notebook/vx_sync/` metadata folder so it never appears in the user's
notebook listing. This split is created via `git_repository_init_ext` with
`GIT_REPOSITORY_INIT_NO_DOTGIT_DIR` and explicit `workdir_path`/`gitdir_path`
arguments:

```
<notebook_root>/                  ← workdir (notebook content)
├── My Note.md
├── images/
└── vx_notebook/
    └── vx_sync/                  ← gitdir (refs, objects, index, HEAD, config)
        ├── HEAD
        ├── config
        ├── objects/
        └── refs/
```

`SyncConfig::exclude_paths` defaults to `*.vswp` and `vx_notebook/vx_sync/`,
which keeps editor swap files and the gitdir itself out of every commit.

### Authentication

| Method | How |
|--------|-----|
| HTTPS PAT | `SyncCredentials::personal_access_token` is sent as the password with the explicit remote URL username, or `x-access-token` when absent |
| Anonymous | If no PAT is set, libgit2 falls back to no credentials (works for public-read remotes) |
| SSH | NOT SUPPORTED in v1 — libssh2 is intentionally not linked |

Gitee requires the PAT owner's **account login**, not `x-access-token` and not
necessarily the repository owner. VNote's **Git username** field edits the
non-secret username component of the remote URL, for example
`https://contributor@gitee.com/team/notes.git`. The PAT remains separate in the
OS keychain; never put it in a persisted URL.

Both `GitSyncBackendCredentialCb` and the WinHTTP preemptive-auth helper
`MaybeEmbedPatInUrl` (in `git/git_credential_callback.cpp`) must preserve this
username. The helper adds a URL-encoded PAT only to the in-memory remote instance
used by `RemoteHasRefs`, `FetchOrigin`, and `PushOrigin`; it must never change
`remote.origin.url` on disk. Username-less GitHub URLs retain `x-access-token`.

`OpenExistingRepo` accepts an HTTPS username-only change by updating origin's
non-secret URL in place, retaining refs, objects, index and rebase state. A
repository-location change is still rejected; never treat a path, host, query,
fragment or embedded-password change as a username-only rebind.

### Commit Author

Defaults to `"VNote Sync" <sync@vnote.local>`. Callers may override per-sync via
`SyncCredentials::author_name` and `SyncCredentials::author_email`. The commit
author is NOT persisted in `NotebookConfig` (kept session-local).

Create commits with the array form `git_commit_create`, never the variadic
`git_commit_create_v`: MSVC ARM64 (14.44 and 14.52) miscompiles its `va_start`, so the
parent pointer is read from garbage and the call fails or crashes.

### Pull Auto-Commit Semantics (B5)

The `Pull()` method stages all local changes and optionally auto-commits them
before fetch+rebase. This ensures uncommitted edits survive the rebase.

**Behavior controlled by `SyncConfig::auto_commit_merges` (default true):**

| Setting | Behavior | Use Case |
|---------|----------|----------|
| `true` (default) | Pull stages + auto-commits before rebase. Rebase replays on top of the auto-commit. Working tree is clean after Pull. | Preserves current behavior; recommended for most users. |
| `false` | Pull stages but skips the commit. Staged changes remain in the index. Rebase proceeds with clean working tree (staged changes are committed by rebase as part of replay). Caller is responsible for managing staged state. | Advanced: caller wants explicit control over commit messages or timing. |

**JSON field name:** `autoCommitMerges` (camelCase, matches `autoSyncEnabled`, `remoteUrl` style).

**Default preservation:** Setting defaults to `true` so existing notebooks and callers see no behavior change.

### Sync Semantics

`Sync()` performs a single round-trip:

1. **Stage** — `git add -A` on the workdir, honoring `exclude_paths`.
2. **Commit** — Auto-commit with timestamped message if the index has changes.
3. **Fetch** — `git fetch origin` for the tracked branch.
4. **Rebase** — Replay local commits onto `origin/<branch>`.
5. **Push** — `git push origin <branch>` (fast-forward only).

Non-fast-forward push errors trigger up to **3 retries** with exponential
backoff (`100ms`, `500ms`, `2000ms`), each retry refetching and rebasing.
`Sync()` is **synchronous** in v1 — it blocks the calling thread until the
round-trip finishes or a non-recoverable error is returned.

> **Cancellation contract (audit D9, pre-Wave 12)**: there is currently NO
> cooperative cancellation. If `Shutdown()` is invoked while `Sync()` is
> in flight on another thread, `Shutdown()` blocks until the in-flight call
> returns on its own. Wave 12 of `sync-backend-phase4` adds a cancellation
> token honoured by libgit2 progress callbacks.

### Conflict Workflow

If the rebase hits a conflict, libgit2 leaves the rebase **in progress** on
disk and `Sync()` returns `VXCORE_ERR_SYNC_CONFLICT`. The caller then:

1. `GetConflicts()` — reads conflict entries from the libgit2 index and
   returns one `SyncConflictInfo` per conflicted path.
2. `ResolveConflict(path, kKeepBoth)` — writes the local version to
   `<file>.sync-conflict-<unix_ts>.<ext>` (Syncthing-style sidecar) and stages
   the remote version as the resolved file.
   `kKeepLocal` and `kKeepRemote` overwrite without a sidecar.
3. When all conflicts are resolved, `GitSyncBackend` automatically calls
   `git_rebase_continue` until the rebase finishes, then resumes the push
   step. No explicit "commit resolution" call is needed.

### Limitations / Deferred to v2

The following are explicitly **out of scope for v1** and tracked separately:

- SSH transport (libssh2 not linked, no key-based auth)
- Username/password basic auth (only PAT is supported over HTTPS)
- OAuth flows (device code, PKCE, refresh tokens)
- QtKeychain integration (the Qt layer DOES use the OS keychain via `SyncCredentialsStore`; this bullet refers to deeper keychain UX such as biometric unlock, which is deferred)
- Public C API for `Push` / `Pull` (only `Sync` is wired through `vxcore_sync_*`)
- Branch switching / non-default branches per push
- Commit log / history inspection API
- Multiple remotes per notebook
- Git-LFS support
- Persisted custom commit author (override is per-call only)

See `docs/sync-evolution-plan.md` for implementation history and remaining ideas.

## Gitkeep Injection (Git Sync Backend)

`GitSyncBackend::EnsureGitkeepFiles()` is a pre-stage sweep called from `Sync()` and `Push()` immediately before `StageAll()`. It writes `.gitkeep` marker files into empty user folders so git preserves the folder structure on push + clone, and removes those markers when a folder later gains real content. Folders are otherwise dropped silently by git, so without this sweep an empty VNote folder vanishes from the remote.

### Lifecycle

- **Just-in-time at sync.** No event subscriptions, no `QFileSystemWatcher`. The sweep walks the notebook tree once per `Sync()`/`Push()` call, while `op_mutex_` is held by the caller.
- **No-op on idempotent state.** Re-running sync without any tree change makes zero filesystem mutations.
- **Always-on for sync-enabled notebooks.** No per-notebook setting, no user-facing toggle.
- **Exceptions never escape.** All filesystem operations use `std::error_code` overloads; the iterator loop is wrapped in `try/catch`. Marker write/remove failures are logged via `VXCORE_LOG_WARN` and the sweep continues — the next sync retries.

### Marker ownership (CRITICAL for data safety)

| Marker file size | Treated as | Auto-cleanup eligible? |
|---|---|---|
| Exactly 0 bytes | VNote-owned (we wrote it) | YES — removed when folder becomes non-empty |
| Any non-zero size | User-authored | **NEVER** removed, regardless of folder contents |

This protects users who manually create a `.gitkeep` with custom content (e.g., a comment explaining why the folder must exist). The size check lives in `IsOwnedMarker()` inside `git/gitkeep_sweeper.cpp` (anonymous-namespace helper). Do NOT relax this rule without a deliberate plan-level decision.

### Skip-list (folders that NEVER receive `.gitkeep`)

| Pattern | Scope | Reason |
|---|---|---|
| `vx_notebook/...` | **Root-relative** (first path component only) | vxcore metadata; the `vx.json` files inside `vx_notebook/contents/` keep that subtree non-empty already |
| `vx_recycle_bin/...` | **Root-relative** (first path component only) | Recycle-bin policy |
| Notebook root itself (`""` or `"."`) | Always | Adding `.gitkeep` at root would trip the both-non-empty guard in `GitSyncBackend::Initialize()` against fresh remotes |
| Any component starting with `.` | Every depth | Hidden directories — not VNote-managed |
| Any component starting with `_v_` | Every depth | Reserved prefix |

**Root-relative scope** means user folders nested with reserved names (e.g., `MyNotes/vx_notebook/`) ARE eligible for `.gitkeep` — those are legitimate user data. Only the actual top-level `vx_notebook/` and `vx_recycle_bin/` are skipped.

### Effective emptiness

A folder counts as "effectively empty" (and thus eligible for a `.gitkeep` seed) when its single-level `directory_iterator` yields zero entries that satisfy either:

- **(a)** Regular file NOT matching `SyncConfig::exclude_paths` globs AND NOT named `.gitkeep`, OR
- **(b)** Sub-directory whose POSIX relative path is NOT in the skip-list above.

Consequences:
- Folder containing only `*.vswp` (matches default `exclude_paths`) → effectively empty → gets `.gitkeep`.
- Folder containing only `.cache/` (dot-prefix, skipped) → effectively empty → gets `.gitkeep`.
- Folder `A` containing only `A/B/` where `B` itself has a `.gitkeep` → A is NOT effectively empty (B counts as content) → A does NOT get its own marker.

Each folder is its own decision — the recursive walker naturally creates markers at the deepest empty point and the parent inherits "non-empty" status via the marker-bearing child.

### Implementation pointers

- File-local helpers in the anonymous namespace of `git/gitkeep_sweeper.cpp`: `kGitkeepFilename`, `GitkeepSkipPrefixes()`, `ShouldSkipForGitkeep()`, `IsOwnedMarker()`, `IsEffectivelyEmpty()`.
- Public free function: `void EnsureGitkeepFiles(const std::string &root_folder, const SyncConfig &config);` in `git/gitkeep_sweeper.h` — uses the two-pass walker pattern documented in [libs/vxcore/AGENTS.md → Common Patterns → Two-pass directory walker](../../AGENTS.md#two-pass-directory-walker-recursive_directory_iterator).
- Call sites: `Sync()` and `Push()` in `git/git_sync_backend.cpp`, each contains exactly one `EnsureGitkeepFiles(root_folder_, config_);` line immediately before `pipeline.StageAll(...)`. Both methods hold `op_mutex_` at the insertion point, so no extra synchronization is needed.
- The existing staging callback (the one that excludes `vx_notebook/vx_sync/`) does NOT filter `.gitkeep` — verified during T5 of the gitkeep plan; no exemption clause needed.

### Tests

| Test target | Cases | Covers |
|---|---|---|
| `tests/test_gitkeep_basic.cpp` | 10 | Empty folder seeding, nested empty, skip-list (vx_notebook, vx_recycle_bin, dot, `_v_`, root), idempotence, nested reserved names |
| `tests/test_gitkeep_cleanup.cpp` | 7 | Auto-remove on real-file-added, user-authored preservation, owned-preserved-when-still-empty, excluded-only effective emptiness, skipped-subdir effective emptiness, gitkeep-bearing-subdir parent, zero-byte-only cleanup distinction |
| `tests/test_gitkeep_roundtrip.cpp` | 1 | Full push → bare-remote → clone-elsewhere; empty folder survives with `.gitkeep` in clone, no `.gitkeep` at clone root, no `.gitkeep` under `vx_notebook/` or `vx_recycle_bin/` |

All three test targets follow the [standalone test pattern](../../AGENTS.md#standalone-test-pattern-tests-touching-libgit2--gitsyncbackend) documented in `libs/vxcore/AGENTS.md` (direct-compile the git sync sources from `git/`, link `git_sync_test_helpers`, local `vxcore_set_test_mode` shim, `clone_bare_to_workdir` instead of `git_clone()`). The list of sources to direct-compile is centralized in `libs/vxcore/cmake/git_sync_sources.cmake` (`VXCORE_GIT_SYNC_SOURCES_ABS` variant) — both `src/CMakeLists.txt` and `tests/CMakeLists.txt` `include()` this file.

## How to Add a New Sync Backend

- Implement the current `ISyncBackend` contract in focused sources, including every advertised
  capability and the production split-phase path. Never expose a selectable placeholder.
- Register explicitly in `sync_builtin_backends.cpp` through the existing config/provider factory.
  Do not add factory branches to SyncManager or static registration tokens.
- Put backend-private files under an owned subtree and exclude them from transfer. Keep credentials
  exclusively in runtime providers. Use shared sync JSON keys at the C/Qt boundary.
- Add a shared CMake source inventory when direct-compile tests need private symbols; update every
  transitive source closure when adding a core utility dependency.
- Keep scheduling in the consumer. Backends have no worker pool, timer or automatic retry policy
  added on behalf of the GUI. Support cooperative cancellation and call progress outside locks.
- Verify observable data, conditional mutations, failure recovery and credential boundaries through
  the real transport. Update application settings/lifecycle/conflict capability consumers together.

## Existing Tests

Run sync tests:
```bash
ctest --test-dir build -C Debug -R test_sync
ctest --test-dir build -C Debug -R test_event_manager   # includes dirty-tracking tests
```

### test_sync.cpp (14 tests)

| Test | What It Verifies |
|------|-----------------|
| `test_sync_error_codes` | Error code values 21-25 and their error messages exist |
| `test_sync_enable_disable` | Enable/disable roundtrip on bundled notebook returns `VXCORE_OK` |
| `test_sync_status_not_enabled` | `GetStatus` before `EnableSync` returns `SYNC_NOT_ENABLED` |
| `test_sync_trigger_not_implemented` | `TriggerSync` with no backend returns `NOT_IMPLEMENTED` |
| `test_sync_raw_notebook_rejected` | `EnableSync` on raw notebook returns `UNSUPPORTED` |
| `test_sync_nonexistent_notebook` | `EnableSync` on missing notebook returns `NOT_FOUND` |
| `test_notebook_config_sync_fields` | `NotebookConfig` sync fields roundtrip through JSON |
| `test_sync_config_from_json_with_backend_options` | `SyncConfig::FromJson` parses `backendOptions` |
| `test_sync_config_to_json_includes_backend_options` | `SyncConfig::ToJson` includes `backendOptions` when non-empty |
| `test_sync_config_roundtrip_backend_options` | `FromJson`→`ToJson` roundtrip preserves nested `backendOptions` |
| `test_sync_config_from_json_without_backend_options` | `FromJson` without `backendOptions` leaves it null (backward compat) |
| `test_sync_credentials_extra_field` | `SyncCredentials::extra` holds opaque JSON |
| `test_sync_enable_with_backend_options_via_c_api` | C API passes `backendOptions` through to `SyncConfig` |
| `test_sync_config_to_json_omits_empty_backend_options` | `ToJson` omits `backendOptions` when empty |

### test_event_manager.cpp (dirty-tracking subset, 4 tests)

| Test | What It Verifies |
|------|-----------------|
| `test_sync_dirty_on_file_created` | File creation marks sync-enabled notebook as dirty |
| `test_sync_dirty_cleared_after_trigger` | `ClearDirty` removes notebook from dirty set |
| `test_sync_dirty_not_marked_for_non_sync_notebook` | File ops on non-sync notebook do NOT mark dirty |
| `test_sync_dirty_multiple_ops_single_entry` | Multiple file/folder ops produce only one dirty entry |

## Sync Event Catalog

`SyncManager` emits four lifecycle events through `EventManager`. Constants
live in `src/core/event_names.h` (`vxcore::events::kSync*`). All payloads are
JSON objects. Events are emitted OUTSIDE `state_mutex_` per the locking
discipline (rule 3).

| Event | Payload | Fire site | Trigger |
|---|---|---|---|
| `sync.started` | `{"notebookId":"<id>"}` | `SyncManager::TriggerSync` (`sync_manager.cpp`), immediately before `backend->Sync()` after the state-snapshot block releases `state_mutex_`. | Every `TriggerSync` call that passes validation and reaches the backend dispatch. Fires exactly once per call. |
| `sync.finished` | `{"notebookId":"<id>","result":<int>}` | `SyncManager::TriggerSync`, after `backend->Sync()` returns (success OR error). `result` is the raw `VxCoreError` enum value. | Always paired 1:1 with `sync.started`. Fires for both success (`VXCORE_OK`) and failure paths, including `VXCORE_ERR_SYNC_CONFLICT`. |
| `sync.conflict` | `{"notebookId":"<id>","files":["<rel-path>", ...]}` | `SyncManager::TriggerSync`, after `backend->Sync()` returns `VXCORE_ERR_SYNC_CONFLICT` and BEFORE `sync.finished`. File list comes from `backend->GetConflicts()` (called outside the lock). | Only when sync returns the conflict error code. Paths are notebook-relative; never absolute. Caller uses these to drive a resolution UI without re-querying `GetConflicts`. |
| `sync.should_run` | `{"notebookId":"<id>"}` | `SyncManager::MaybeEnqueueSync` (`sync_manager.cpp`), every time `mark_dirty` flags a sync-enabled notebook (no debounce gate; `last_enqueue_time_` is recorded for observability only). | Auto-sync path: a watched file/folder mutation flagged the notebook dirty. Qt's `EventBridge` consumes this and dispatches via `SyncWorkQueueManager` (`coalesceKey="trigger"` collapses concurrent triggers). Non-Qt embedders may subscribe directly or fall back to polling `GetDirtyNotebooks()`. |
| `folder.config_changed` | `{"notebookId":"<id>","path":"<rel-folder-path>"}` | `BundledFolderManager::SaveFolderConfig` (`bundled_folder_manager.cpp:256`), in the success branch of the vx.json write. | Any write to a folder's vx.json, including structural ops (rename, move, copy, import) that have no dedicated event of their own. `SyncManager::mark_dirty` subscribes here for auto-sync wakeup. |
| `notebook.config_changed` | `{"notebookId":"<id>"}` | `BundledNotebook::UpdateConfig` (`bundled_notebook.cpp:193-196`), in the success branch of the vx_notebook/config.json write. Guarded by `event_manager_ != nullptr`. | Any write to the notebook's config.json. The nullptr guard suppresses emission during `NotebookManager::CreateNotebook` before `SetEventManager` is wired (T2 plumbing at `notebook_manager.cpp:125`). `SyncManager::mark_dirty` subscribes here for auto-sync wakeup. |
| `file.tagged` | `{"notebookId":"<id>","path":"<rel-file-path>","tag":"<name>"}` | `BundledFolderManager::TagFile` (`bundled_folder_manager.cpp:1231`), after the tag is appended and SaveFolderConfig succeeds. | Single tag added to a file via the dedicated tag API. UI-only consumer; `mark_dirty` does NOT subscribe (the paired `folder.config_changed` drives auto-sync). |
| `file.untagged` | `{"notebookId":"<id>","path":"<rel-file-path>","tag":"<name>"}` | `BundledFolderManager::UntagFile` (`bundled_folder_manager.cpp:1274`), after the tag is removed and SaveFolderConfig succeeds. | Single tag removed from a file. UI-only consumer. |
| `file.tags_replaced` | `{"notebookId":"<id>","path":"<rel-file-path>","tags":["<tag1>", ...]}` | `BundledFolderManager::UpdateFileTags` (`bundled_folder_manager.cpp:1179`), after the new tags array is written and SaveFolderConfig succeeds. | Full tag-array replacement on a file. UI-only consumer. |
| `file.metadata_updated` | `{"notebookId":"<id>","path":"<rel-file-path>"}` | `BundledFolderManager::UpdateFileMetadata` (`bundled_folder_manager.cpp:1124`), after the metadata patch is merged and SaveFolderConfig succeeds. | Metadata-only file update (no content change, no rename). UI-only consumer. |
| `folder.metadata_updated` | `{"notebookId":"<id>","path":"<rel-folder-path>"}` | `BundledFolderManager::UpdateFolderMetadata` (`bundled_folder_manager.cpp:483`), after the metadata patch is merged and SaveFolderConfig succeeds. | Metadata-only folder update. UI-only consumer. |
| `file.attached` | `{"notebookId":"<id>","path":"<rel-file-path>","attachment":"<name>"}` | `BundledFolderManager::AddFileAttachment` (`bundled_folder_manager.cpp:2777`), after the attachment is appended and SaveFolderConfig succeeds. | Single attachment added to a file. Idempotent on duplicate: no emit if the attachment was already present. UI-only consumer. |
| `file.detached` | `{"notebookId":"<id>","path":"<rel-file-path>","attachment":"<name>"}` | `BundledFolderManager::DeleteFileAttachment` (`bundled_folder_manager.cpp:2823`), after the attachment is removed and SaveFolderConfig succeeds. | Single attachment removed from a file. Idempotent on missing: no emit if the attachment was already absent. UI-only consumer. |
| `file.attachments_replaced` | `{"notebookId":"<id>","path":"<rel-file-path>","attachments":["<name1>", ...]}` | `BundledFolderManager::UpdateFileAttachments` (`bundled_folder_manager.cpp:2728`), after the new attachments array is written and SaveFolderConfig succeeds. | Full attachment-array replacement on a file. UI-only consumer. |

The two persistence events (`folder.config_changed`, `notebook.config_changed`) are subscribed by `SyncManager::mark_dirty` and drive auto-sync wakeup. Any write to a folder's vx.json or to the notebook's config.json flags the notebook dirty regardless of which higher-level mutation triggered it; this is what makes structural ops like RenameFolder / MoveFolder / CopyFolder reach auto-sync without a dedicated structural event of their own (proven by `test_rename_folder_triggers_sync_chain` in `tests/test_sync.cpp`).

The eight semantic events (`file.tagged`, `file.untagged`, `file.tags_replaced`, `file.metadata_updated`, `folder.metadata_updated`, `file.attached`, `file.detached`, `file.attachments_replaced`) are NOT subscribed by `mark_dirty`. They exist as a richer payload surface for UI consumers and future Qt `EventBridge` integration; the `folder.config_changed` fired by the same mutation handles the sync wakeup half of the contract, so adding `mark_dirty` subscriptions to the semantic events would double-fire `sync.should_run`.

Replacement note: `MaybeEnqueueSync` previously enqueued a task into
`work_queue_manager_->GetOrCreate("sync")`. That path is gone; the auto-sync
flow now ends at `sync.should_run` and the consumer owns dispatch. The
`WorkQueue` infrastructure itself remains (tests + future non-Qt embedders).

## Event-Driven Dirty Tracking

`SyncManager::SetEventManager()` subscribes to `file.created`, `file.saved`, `file.deleted`, `file.moved`, `folder.created`, and `folder.deleted`. For each event whose notebook has sync enabled, the ID is marked in `DirtyTracker`.

`MaybeEnqueueSync` emits `sync.should_run` once per dirty mark with no debounce, throttle, or coalescing. It still short-circuits when `event_manager_` is null or when `GetSyncConfig` fails / returns `auto_sync_enabled == false` (these are correctness gates — missing destination or auto-sync disabled for the notebook — not scheduling policy). vxcore is the fact-emitter. The previous in-library debounce was removed in commit `cba4e21` because it dropped legitimate triggers when multiple saves landed within the same window.

### Consumer responsibility

Consumers OWN every scheduling decision: debounce, throttle, coalesce, backpressure, retry, periodic safety net. VNote does this in `SyncService::onSyncShouldRun` → `SyncWorkQueueManager::enqueue`, where the `coalesceKey="trigger"` mechanism collapses concurrent triggers per notebook into a single in-flight sync. See `src/core/services/AGENTS.md` § SyncService.

`SyncConfig::auto_sync_enabled` is a pure on/off gate, NOT a scheduling cadence. vxcore does NOT debounce or throttle. The only place the library consults it is a correctness guard in `MaybeEnqueueSync` that suppresses emission when `auto_sync_enabled == false` (treated as "auto-sync disabled for this notebook"). Consumers own all scheduling policy (debounce, throttle, coalesce) and seed their own windows from app-level config, not from this per-notebook flag.

### Non-Qt embedders (legacy polling path)

`GetDirtyNotebooks()` still returns the dirty set for embedders that cannot subscribe to events (e.g., a periodic timer loop with no event dispatcher). New code should prefer subscribing to `sync.should_run`. The polling API is retained for ABI stability and non-Qt consumers only.

```
file.saved event → SyncManager marks notebook dirty
                 → MaybeEnqueueSync emits sync.should_run (no in-library debounce)
                 → Qt EventBridge → SyncService::onSyncShouldRun
                 → SyncWorkQueueManager::enqueue (coalesces, caps, schedules)
                 → TriggerSync runs on worker
                 → on success, dirty state cleared
```

## Threading & Callback Contract

These rules govern every code path that crosses a thread boundary, fires a callback, or invokes a hook from inside the sync subsystem. They are the landmine rules: violating any of them risks deadlock, use-after-free, or torn state. Treat each rule as load-bearing.

1. `SyncManager` methods serialize via `state_mutex_` (Wave 10 makes this real).
2. NO Qt signal, hook invocation, progress callback, credential callback fired while holding any mutex.
3. Credential callback receives stack-allocated `GitCredentialPayload` snapshot (already true).
4. libgit2 progress callbacks must check cancellation token (Wave 12).
5. Qt cross-thread signals MUST use `Qt::QueuedConnection`.

> **Consumer responsibility (e.g. VNote).** `vxcore_buffer_save` MUST NOT be invoked from a UI / render thread. Consumers are expected to route the call through a worker (in VNote: `BufferSaveQueue`, see `src/core/services/AGENTS.md` § Save / sync I/O serialization). The vxcore-side `mark_dirty` subscriber that runs inside `vxcore_buffer_save` remains synchronous on the caller thread by design; it is the consumer's responsibility to make sure the caller thread is a worker, not the UI thread.

The Qt-side mirror of these rules lives in `src/core/services/AGENTS.md` § Threading rules for SyncService.

### Staged sync API (consumer concurrency seam)

Query capabilities first. `vxcore_sync_stage_only` snapshots/stages with the caller's notebook
IO gate held. `vxcore_sync_network_phase` performs remote exchange without that gate. For
`DeferredLocalApply`, incoming bytes remain private until a GUI buffer reservation/save drain,
`vxcore_sync_set_apply_in_progress`, and gated `vxcore_sync_apply_phase`. The apply flag makes
ordinary core mutations return busy while preserving read-only/encryption-recovery precedence.

After worker publication, the metadata owner calls `vxcore_sync_refresh_notebook` while reserved.
It reloads validated config and folder caches only when needed, rebuilds metadata transactionally,
and preserves the last-sync timestamp. Partial failure retains its original result; failed refresh
remains pending for retry. Successful acknowledgement clears dirty work only if the generation
captured before preparation is unchanged. Duplicate dirty marks advance that generation. Runtime
registration, not config-cache presence, is the mutation subscription predicate.

The Qt consumer owns exactly one start/finish pair and writes the successful timestamp on its GUI
thread. Composite core trigger remains for serialized non-Qt callers; deferred backends use the
same guarded phases so key-envelope replacement cannot bypass the key-lock preflight. Never use
composite trigger on the Qt worker. `CheckNotebookEncryptionSyncState` inspects persisted Git and
WebDAV recovery even when unregistered; a WebDAV child alone is not corrupt Git state.

Sync/encryption preflight permits aliases only above the notebook root. Validate the original
logical metadata spelling before resolving that ancestor; the notebook root, `vx_notebook`,
`vx_sync` and provider descendants remain no-follow boundaries. Keep extended Windows paths
as final OS arguments, never decompose them or persist them as logical paths.

## SyncManager Locking Discipline

Wave 10.1 (F2.4 part 2) made `state_mutex_` real. It is the single coarse mutex that guards the three runtime maps shared between the orchestrator thread, the event-driven dirty-mark thread, and any caller of the public API.

### What it guards

| Member | Why |
|---|---|
| `configs_cache_` | Read-through routing cache; invalidation after metadata refresh must not suppress dirty events. |
| `states_` | Per-notebook state and authoritative runtime-presence predicate for dirty marks. |
| `backends_` | Backend ownership; never invoke methods/destructors while holding the state mutex. |
| `deferred_phases_`, `last_errors_` | Captured generation, apply/refresh/cancellation facts and redacted operation diagnostics. |

### What it does NOT guard

- `DirtyTracker` (`dirty_tracker_`) is self-locking — never lock `state_mutex_` and then call into `DirtyTracker`, the orderings are independent.
- `last_enqueue_time_` — last-emission timestamps (observability only, no longer a debounce gate); intentionally out of contract for `state_mutex_`, best-effort.
- `event_manager_`, `work_queue_manager_`, `notebook_manager_` — set once at startup, not mutated afterwards.
- Notebook config on disk — read via stable `Notebook*` pointer; `GetConfig()` is const.

### Locking rules (NON-NEGOTIABLE)

1. **Single coarse mutex.** Never introduce `configs_mutex_`, `backends_mutex_`, etc. — one `state_mutex_` is sufficient and avoids lock-ordering bugs.
2. **`std::mutex`, NOT `std::recursive_mutex`.** Recursive locking would mask the re-entry bugs that this discipline exists to prevent.
3. **NEVER invoke external code while holding `state_mutex_`.** "External" means any of:
   - Hook invocation
   - Qt signal emission
   - Backend method (`ISyncBackend::Sync`, `Initialize`, `GetStatus`, `GetConflicts`, `ResolveConflict`, `ReplaceCredsProvider`, dtor)
   - libgit2 progress / credential callback
   - `ICredentialProvider::GetCredentials`
   - Work queue `Enqueue` (dispatcher fan-out)
   - `DirtyTracker::MarkDirty` / `Clear` / `ListDirtyNotebooks`
   - Recursive call back into another `SyncManager` public method (e.g. `GetSyncConfig` from inside `MaybeEnqueueSync`)
4. **Standard pattern: copy then release then invoke.**

   ```cpp
   ISyncBackend *backend_ptr = nullptr;
   {
     std::lock_guard<std::mutex> lock(state_mutex_);
     if (states_.find(id) == states_.end()) return VXCORE_ERR_SYNC_NOT_ENABLED;
     auto it = backends_.find(id);
     if (it == backends_.end()) return VXCORE_ERR_NOT_IMPLEMENTED;
     backend_ptr = it->second.get();   // raw pointer copied out under lock
     states_[id] = SyncState::kStaging;
   }
   // Lock released. Safe to call external code.
   VxCoreError err = backend_ptr->Sync(nullptr, nullptr);
   {
     std::lock_guard<std::mutex> lock(state_mutex_);
     states_[id] = (err == VXCORE_OK) ? SyncState::kIdle : SyncState::kError;
   }
   ```

5. **Use scoped blocks `{ std::lock_guard<std::mutex> lock(state_mutex_); ... }`** to make the release point explicit and reviewable. Do not rely on function scope to release the lock when external calls follow.
6. **`DisableSync` MUST destroy the backend outside the lock.** Move the `unique_ptr` out of the map under lock, then let it destruct after release — backend dtors are external (libgit2 shutdown, fd close).
7. **Backend pointer stability.** The raw `ISyncBackend*` copied out under lock remains valid until `DisableSync` finishes destroying its `unique_ptr`. Concurrent `TriggerSync` racing with `DisableSync` may legitimately call into a backend that is about to be torn down — cooperative cancellation is Wave 12 work, not solved by `state_mutex_`.

### Reentrancy is a hard requirement

The event-driven `mark_dirty` path reads `configs_cache_` under `state_mutex_`, releases the lock, then calls `MaybeEnqueueSync`, which calls `GetSyncConfig`, which re-acquires `state_mutex_`. This is INTENTIONAL — it is why we use `std::mutex` (not recursive) and release before every public-method re-entry.

Hook callers (Qt's `SyncService`, future plugins) MAY call back into `SyncManager` from inside a sync operation. The `test_sync_manager_reentrancy` test guarantees this works without deadlock by injecting a backend whose `Sync()` calls `SyncManager::GetSyncConfig`.

## Thread Safety

`SyncManager` methods (`EnableSync`, `TriggerSync`, etc.) are NOT thread-safe.
The caller must serialize access (e.g., via signals/slots or a mutex).

> **Known issue (audit D5 / pre-Wave 10)**: The event-driven dirty path reads
> `configs_` from whatever thread emits the file/folder event. Today that read
> is unsynchronized with mutations from the orchestrator thread, i.e.
> undefined behaviour. Wave 10 of `sync-backend-phase4` introduces
> `state_mutex_` to fix this; until that lands, callers should ensure
> `EnableSync`/`DisableSync` and event emission happen on the same thread.

`SyncManager` dirty tracking (`GetDirtyNotebooks`/`ClearDirty`) IS thread-safe
(protected by its own mutex), since events may fire from any thread.

**`VxCoreContext` member ordering constraint:** In `context.h`, `EventManager`
and `WorkQueueManager` are declared before `SyncManager` so they are destroyed
after it. `SyncManager::~SyncManager()` unsubscribes from `EventManager` during
destruction — if `EventManager` were destroyed first, this would be a
use-after-free.

`Sync()` is **synchronous** in v1 — it blocks the calling thread. The caller
can use `WorkQueue` to run sync on a worker thread:

```cpp
// Qt caller example:
auto *sync_queue = ctx->work_queue_manager->GetOrCreate("sync");

// On timer tick (main thread):
for (const auto &nb_id : ctx->sync_manager->GetDirtyNotebooks()) {
  sync_queue->Enqueue([ctx, nb_id] {
    ctx->sync_manager->TriggerSync(nb_id);  // blocks on worker thread, not UI
  });
}

// Worker thread (QThread):
while (!stopped) {
  vxcore_work_queue_process_next(ctx_handle, "sync", 500);
}
```
