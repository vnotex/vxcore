# Agent Guidelines for vxcore

## Project Overview

vxcore is a cross-platform C/C++ library providing notebook management functionality for VNote. It offers a stable C ABI for embedding in desktop (Qt), iOS (Swift), and Android (Kotlin) applications.

**Key Features**: Notebook management, folder/file operations, tag system, full-text search, JSON-based configuration.

## Library Integration Contract

vxcore is an **embedded library**, not an application. It publishes a stable C ABI; consumers (VNote is one) integrate by following the published contract. The library owns *facts*; consumers own *policy*.

### The 4-layer model

| Layer | Owner | Job | Forbidden |
|---|---|---|---|
| 1. Event emission | vxcore (FolderManager, BufferManager, NotebookManager) | Fire faithful, lossless state-change events on every mutation. | Deciding when consumers act. Throttling, debouncing, or filtering events. |
| 2. Dirtiness tracking | vxcore (DirtyTracker, per-notebook flag) | Track outstanding work; deferred apply clears only an unchanged generation after metadata refresh. | Scheduling sync. Applying timing policy. |
| 3. Scheduling policy | CONSUMER (e.g., VNote SyncWorkQueueManager + SyncScheduler) | Decide WHEN sync runs: debounce, throttle, coalesce, backpressure, retry, periodic safety net. | Touching git, libgit2, or backend internals. |
| 4. Sync execution | vxcore (SyncManager + GitSyncBackend/WebDavSyncBackend) | Synchronously execute the round-trip; return a result; fire lifecycle events. | Knowing about scheduling. Embedding timers. |

### Anti-patterns (FORBIDDEN)

Three recent regressions all violated the contract. Do not repeat them.

1. **Static-initializer self-registration of backends.** Use the explicit `RegisterBuiltinBackends(registry)` call from `vxcore_context_create`. Anchor functions, dead-strip workarounds, and cross-TU pointer tricks are forbidden. The MSVC `/OPT:REF` linker silently dropped the old self-registering translation unit out of `vnote.exe`. Fixed in commit `fff4a5f`.
2. **Vxcore-side scheduling decisions** (debounce gates, throttle, deferred timers inside `MaybeEnqueueSync`). Vxcore emits facts; consumers schedule. The previous in-library debounce swallowed legitimate `sync.should_run` events when several saves arrived in the same window. Fixed in commit `cba4e21`.
3. **Implicit propagation in setters.** When a setter alters state that is already wired into sub-objects, it MUST iterate and propagate explicitly. `NotebookManager::SetEventManager` previously stored the pointer but did not push it into already-loaded notebooks, so folder events from those notebooks went nowhere. Fixed in commit `144ca4e`.
4. **Re-introducing filter logic inside emission paths.** No "skip if recent", no "emit every Nth call", no per-listener throttling inside `EmitEvent` / `EventManager::Emit` / `EventManager::EmitAsync`. Consumers own all such policy. The May 2026 audit (A9) verified emission paths are lossless; do not regress this.

### Migration notes for future backends

- New backends register via `RegisterBuiltinBackends`. Never add static initializers, `__attribute__((constructor))`, or file-scope objects with side-effecting constructors.
- Never emit scheduling-policy events from vxcore. If a backend wants to "ask" for a sync, mark dirty and emit `sync.should_run`; let the consumer decide.
- Backends must not own timers, threads, or schedulers. Phase methods are synchronous; the consumer owns the worker.

### Known event-protocol gaps (sync-architecture-audit, May 2026)

The May 2026 sync-architecture-audit (`docs/plans/sync-architecture-audit.md`, A9) confirmed the emission paths themselves are lossless — no debounce/throttle/counter filtering remains inside `EmitEvent` or `EventManager::Emit`. It also surfaced two pre-existing protocol gaps. The `vxcore-metadata-events` plan (June 2026) closed the bulk of the second gap; the remaining items below should still close before event-driven sync becomes the only reliable path for the affected code:

1. **`RawFolderManager` emits no events at all.** The raw-notebook code path is structurally unwired from the event bus: every mutation method returns from its success path without calling `EmitEvent`.

   Affected raw ops cover both the file/folder structural mutations and the metadata-write ops: `CreateFolder`, `DeleteFolder`, `RenameFolder`, `MoveFolder`, `CopyFolder`, `CreateFile`, `DeleteFile`, `RenameFile`, `MoveFile`, `CopyFile`, `ImportFile`, `ImportFolder`, `UpdateFileMetadata`, `UpdateFileTags`, `TagFile`, `UntagFile`. Auto-sync for raw notebooks therefore cannot rely on `sync.should_run` today; the polling fallback `GetDirtyNotebooks()` is the only reliable signal. Wiring raw notebooks into the event bus is deferred to a separate plan (raw notebooks do not participate in sync today, so this is not blocking).

2. **Bundled structural ops without dedicated events.** The following `BundledFolderManager` mutations have no event-name constant of their own: `RenameFolder`, `MoveFolder`, `CopyFolder`, `CopyFile`, `ImportFile`, `ImportFolder`. These ops ARE covered by `folder.config_changed` for auto-sync purposes — every write to a folder's `vx.json` flags the notebook dirty, so `SyncManager::mark_dirty` does wake on them (see `test_rename_folder_triggers_sync_chain` in `tests/test_sync.cpp`). They still lack a dedicated structural event (`folder.moved`, `folder.copied`, `file.copied`, `file.imported`, `folder.imported`) for richer UI dispatch, which is deferred to a follow-up plan.

   The `vxcore-metadata-events` plan (June 2026) closed the nine prior metadata-write items in this lane by adding event-name constants in `src/core/event_names.h` and wiring emit calls into the success branch of each mutation. Newly emitting methods: `BundledFolderManager::TagFile` → `file.tagged`, `UntagFile` → `file.untagged`, `UpdateFileTags` → `file.tags_replaced`, `UpdateFileMetadata` → `file.metadata_updated`, `UpdateFolderMetadata` → `folder.metadata_updated`, `AddFileAttachment` → `file.attached`, `DeleteFileAttachment` → `file.detached`, `UpdateFileAttachments` → `file.attachments_replaced`, and `NotebookManager::UpdateNotebookConfig` (via `BundledNotebook::UpdateConfig`) → `notebook.config_changed`. The plan also added `folder.config_changed` from `SaveFolderConfig`, which is the persistence event that covers the structural ops above for auto-sync.

### ABI versioning (no tags yet)

The vxcore submodule currently has **no git tags**, so there is no formal release baseline. Until that changes:
- Treat the `!` convention in commit subjects (e.g., `refactor(vxcore)!: ...`) as the source of truth for breaking C-ABI changes.
- Enum additions MUST be appended before the `VXCORE_ERR_UNKNOWN = 999` sentinel with an explicit value; never reorder existing enumerators.
- Cut `v0.1.0` at the next stable point and adopt SemVer thereafter (MAJOR for `!` commits, MINOR for pure additions, PATCH for internal fixes).

### Typed result snapshots

`include/vxcore/vxcore_results.h` defines the `_typed` folder-child, search, and tag
read APIs. They expose frozen C record layouts and UTF-8 byte views, never live
notebook/config/SQLite objects or C++ containers. Existing JSON C APIs serialize
the same native producers and remain supported; query and persistence formats do not change.

Eight owning reads clear a valid output pointer before work, never free its incoming
value, and publish an owner only on success (including empty results). Views survive
notebook mutation/closure and context destruction until their matching context-free
`vxcore_*_free()` call. `free(NULL)` is harmless; `view(NULL)` returns NULL. Acquisition
keeps existing thread/gate restrictions; do not free an owner concurrently with readers.
Finalize backing storage before projecting view pointers. Array strides are ABI:
incompatible record additions require a new versioned type/API.

Streaming search is callback-only. Copy borrowed batch data before returning or queueing
it. Callbacks may overlap and arrive out of order; they must not throw or reenter core.
Only batch zero carries the scan's encrypted-skipped count, including the synthetic
all-encrypted empty batch; streaming truncation is always false. Cap occurrences before
grouping same-line results. All occurrence columns are zero-based, end-exclusive UTF-16
offsets; lines are one-based and line text is UTF-8.

Arbitrary metadata alone remains a JSON value: zero bytes mean `{}`, while JSON `null`
is explicitly encoded as `null`. Folder existence stays output-only; raw tag listing
succeeds empty while raw direct tag queries/counts remain unsupported.

## Local notebook trust

`vxcore_notebook_is_trusted` / `vxcore_notebook_set_trusted` expose a consumer-assigned
local fact in `vxsession.json`'s `notebooks[].trusted`, never in shared `NotebookConfig`.
Generic create/open and absent or non-boolean fields are untrusted. Consumers own consent
policy; read-only notebooks may change trust because only local session state changes.

Restore approval only for the same cleaned root, nonempty notebook ID and type. Stale IDs
reset trust; duplicate loadable records combine effective trust with AND. Temporarily
unavailable records retain approval for a later matching open, but copies/new roots do not.
Normal context teardown retains records; successful explicit close removes approval.

The setter publishes runtime trust only after an atomic session save, rolling back its
record boolean on failure. Close saves record removal before runtime/local-data teardown
and restores original record order on failure; previously closed buffers are not reopened.
Coverage: `test_notebook_trust` and `test_notebook_record_reconcile` (run serially).

## Strict ordinary-file trash

`vxcore_node_trash(context, notebook_id, node_path, out_trashed, out_recovery_required)`
is an additive, fail-closed alternative to the legacy UI `vxcore_node_delete`.
Both distinct output pointers are required and reset to false. `VXCORE_OK` means
`trashed=true`: the body relocation, authoritative folder config and metadata-store
transaction all committed. A failure leaves `trashed=false`; `recovery_required=true`
means partial filesystem/metadata/index state needs reconciliation, not a safe retry.
The caller owns editor/save quiescence, fresh UUID/path guards, and exclusive notebook IO.
Callbacks are synchronous; they must not reenter notebook mutation while that gate is held.

`FolderManager::TrashFile` is opt-in and defaults to `VXCORE_ERR_UNSUPPORTED` without
mutation. Only the bundled backend implements it. Raw backends, folders, protected
metadata/suffixes/ciphertext and cross-filesystem relocation are unsupported; notebook
read-only status wins before capability checks. Unindexed/missing files and unsafe
relative paths, symlinks/junctions/reparse paths and identity conflicts are rejected.
The strict implementation must NEVER call `DeleteFile`, legacy `MoveToRecycleBin`, or
their permanent-delete fallbacks. Existing UI deletion behavior remains unchanged.

Each strict recycle entry is an exclusively reserved `<name>.trash-<uuid>` directory
under the configured recycle bin. `contents/<name>` preserves the actual body;
`vx_trash.json` records format version 1, notebook/parent identity, parent path and the
original full file record (UUID/tags/attachments included). Assets/attachments stay at
their existing locations. Moves and rollback never replace an occupied path, never
copy across volumes, and never discard the last body copy. Folder metadata is installed
atomically and store deletion runs in a transaction. Ordinary failures restore the
source and its exact config; failed rollback retains the body/identity manifest for
owner-assisted reconciliation. Do not empty the recycle bin before resolving such a
result. No automatic retry or recovery silently creates a new identity.

Publish `folder.config_changed` / `file.deleted` only for committed or unresolved actual
mutations, not a rejected operation or completely rolled-back attempt. The existing
event payload shape is unchanged; the required C outparameter carries recovery state.
`tests/test_node.cpp` exercises real
recycle obstruction and metadata failures, byte/UUID preservation and exact outputs;
the config-installation permission test is explicitly skipped under POSIX root, where
mode bits cannot force failure (the malformed-metadata regression still runs).

## Logging API

vxcore writes log lines through an internal `Logger` (see `src/utils/logger.h`). By default the logger fans messages out to stderr and, if configured, to a rotating file. Embedders that want to capture those messages and route them through their own logging system (e.g., Qt's `qInstallMessageHandler` pipeline in VNote) can install a custom handler via the C ABI declared in `include/vxcore/vxcore_log.h`.

### Public entry point

```c
typedef void (*VxCoreLogCallback)(VxCoreLogLevel level,
                                  const char *file,
                                  int line,
                                  const char *message,
                                  void *userdata);

VXCORE_API VxCoreError vxcore_log_set_handler(VxCoreLogCallback callback,
                                               void *userdata);
```

Callback parameters:

| Parameter | Meaning |
|---|---|
| `level` | One of `VXCORE_LOG_LEVEL_TRACE`..`VXCORE_LOG_LEVEL_FATAL` (never `OFF`). |
| `file` | Source file of the originating `VXCORE_LOG_*` call (`__FILE__`). Valid only for the call's duration. |
| `line` | Source line number (`__LINE__`) of the originating call. |
| `message` | Null-terminated, already-formatted message text. Valid only for the call's duration. |
| `userdata` | The opaque pointer supplied at `vxcore_log_set_handler` time. |

### Contract

- **Replaces, not adds.** Installing a handler bypasses the default stderr/file sinks for the duration of the install. The library will not also write to its built-in sinks while a custom handler is active.
- **Uninstall with NULL.** Passing `nullptr` as the callback restores the default sinks. `userdata` is ignored in that case.
- **Held under the logger mutex.** The callback runs while vxcore's internal logger mutex is held. It MUST be thread-safe AND MUST NOT call back into any vxcore API synchronously, doing so deadlocks the logger. Queue work onto another thread if you need to invoke vxcore again.
- **Pointer lifetime.** `file` and `message` are stack/temporary buffers from vxcore's perspective. Copy them before storing them past the callback return.

### Example

```c
static void my_log(VxCoreLogLevel level, const char *file, int line,
                   const char *message, void *userdata) {
  (void)userdata;
  fprintf(stderr, "[vxcore %d] %s:%d %s\n", (int)level, file, line, message);
}

vxcore_log_set_handler(my_log, NULL);
/* ... run app ... */
vxcore_log_set_handler(NULL, NULL);  /* restore default sinks */
```

### Environment variables

The logger supports configuration through environment variables:

| Variable | Values | Default | Behavior |
|---|---|---|---|
| `VXCORE_LOG_LEVEL` | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` (case-insensitive) | `info` | Controls minimum log level. Invalid values silently fall back to default. |
| `VXCORE_LOG_CONSOLE` | `0`, `false`, `off` (case-insensitive) for disable; anything else for enable | `1` (enabled) | Controls whether log messages are written to stderr. Release builds should set `=0` when installing a custom callback via `vxcore_log_set_handler`. |
| `VXCORE_LOG_FILE` | File path | (none) | If set, log messages are also written to the specified file (appended). |

**Examples:**
```bash
# Enable debug-level logging to console and stderr
export VXCORE_LOG_LEVEL=debug
export VXCORE_LOG_CONSOLE=1

# Disable console output (useful when using vxcore_log_set_handler in production)
export VXCORE_LOG_CONSOLE=0

# Write logs to a file
export VXCORE_LOG_FILE=/var/log/vxcore.log

# Trace-level logging for troubleshooting (Unix)
VXCORE_LOG_LEVEL=trace VXCORE_LOG_FILE=/tmp/vxcore_debug.log ./myapp

# PowerShell (Windows)
$env:VXCORE_LOG_LEVEL="trace"; $env:VXCORE_LOG_FILE="C:\Temp\vxcore.log"; .\myapp.exe
```

### Raw-content latency diagnostics

Set `VXCORE_PERF_BUFFER_READ=1` before launch to time `vxcore_buffer_get_content_raw`.
It is off by default and sampled once at first use; no saved configuration is involved.
Each completed call emits one `[bufferread]` summary directly to **stderr**, independently
of logger level, console/file settings and installed log callbacks. Redirect stderr to retain it.
This separate sink avoids taking the logger mutex again while diagnosing logger latency.

Records contain process-local `read` and `thread` tags, numeric `result`, `cached` and
`protected` flags (`-1` means unknown), successful unprotected `bytes`, and monotonic
millisecond timings. They contain no buffer IDs, paths, note text, credentials or body hashes.
Protected byte counts are omitted, including when a plaintext-looking file contains encrypted magic.

Ordinary loads separate path conversion, existence, open/initial seek-to-end, size lookup,
resize, seek, read and implicit close, then classification, timestamp lookup, SHA-256,
state publication and the existing final debug-log statement. `logger_ms` includes its
level-check mutex even with DEBUG disabled; when enabled it also includes logging/callback work.
Cached reads omit file-load phases. Memory/virtual/protected loads retain outer timings;
instrumentation does not change API threading, returned ownership, I/O or error handling.

Only entered phases appear. `load_ms`, `provider_ms` and `protected_load_ms` are inclusive:
do not sum them with nested phases. Failed operations include cleanup in their active phase.
Collection is buffered until return. `total_ms` excludes formatting/output; stderr can itself
block, so caller timings include that additional overhead. Disabled collection uses no clocks,
heap allocation or read IDs. Remove the environment flag and restart to disable it.

## Build Commands

Keep vxcore's `find_package(Iconv REQUIRED)` **after** `add_subdirectory(third_party)`
and before `src`/`tests`. Earlier discovery leaks `ICONV_FOUND` into libgit2 and
enables its Unicode precomposition code on Linux, where directory iterator cleanup
can call `iconv_close` on an uninitialized handle. Discovery must remain in the root
scope because both vxcore and the standalone `test_simple_search_backend` use
`Iconv::Iconv`. Clone and search tests cover both sides of this dependency.

Linux standalone and embedded builds require shared system zlib development files
(`zlib1g-dev` on Ubuntu). Discover ZLIB in `third_party/CMakeLists.txt` **before**
libgit2, unlike Iconv above, and keep `ZLIB_USE_STATIC_LIBS` and `USE_BUNDLED_ZLIB`
off there. libgit2's bundled `NO_GZIP` zlib can export symbols into an ELF consumer
and override the full decoder needed by Qt WebEngine. Do not fix this with runtime
preloads or changes to Qt resources.

```bash
# Configure
cmake -B build -DVXCORE_BUILD_TESTS=ON

# Build
cmake --build build

# Run all tests
ctest --test-dir build -C Debug     # Windows
ctest --test-dir build              # Unix

# Run single test module
ctest --test-dir build -C Debug -R test_core
ctest --test-dir build -C Debug -R test_notebook
ctest --test-dir build -C Debug -R test_folder
ctest --test-dir build -C Debug -R test_search
ctest --test-dir build -C Debug -R test_db

# Run with verbose output
ctest --test-dir build -C Debug -V
```

## Test Structure

- Each module has its own test executable: `test_core`, `test_notebook`, `test_folder`, `test_search`, `test_db`, etc.
- Individual test cases tracked within each module's `main()`
- Test macros defined in `tests/test_utils.h`: `ASSERT`, `ASSERT_EQ`, `ASSERT_NE`, `ASSERT_TRUE`, `ASSERT_FALSE`, `ASSERT_NULL`, `ASSERT_NOT_NULL`, `RUN_TEST`
- **Test Mode**: All tests call `vxcore_set_test_mode(1)` to isolate test data
  - Enabled: Uses `%TEMP%\vxcore_test` (Windows) or `/tmp/vxcore_test` (Unix)
  - Disabled: Uses real AppData paths (`%APPDATA%\VNote`, `%LOCALAPPDATA%\VNote`)
  - CLI tools do NOT enable test mode (use production paths)

### Test binary build patterns

Two CMake patterns coexist in `libs/vxcore/tests/CMakeLists.txt`:

| Pattern | Helper | When to use |
|---|---|---|
| **Link via `vxcore.dll`** | `add_vxcore_test(test_name)` | Tests that only exercise the public C API (`vxcore_*` functions). The helper compiles `test_name.cpp`, links `vxcore`, and registers the ctest entry. |
| **Direct-compile** | Manual `add_executable(...)` listing the under-test `.cpp` as a source | Tests that call C++-internal symbols not decorated with `VXCORE_API`. **All `GitSyncBackend` methods fall in this bucket** — `Initialize`, `Sync`, `Push`, etc. are not exported. Using `add_vxcore_test` for these yields `LNK2019` unresolved-external errors. |

**Transitive-utility rule (CRITICAL for direct-compile tests):** when a test compiles `src/sync/git_sync_backend.cpp` (or any other internal .cpp) directly, it MUST also compile every utility `.cpp` that source transitively references. The `git_sync_test_helpers` STATIC library bundles `libgit2_init.cpp` + `logger.cpp` + `file_utils.cpp` — do NOT add those again (ODR violations), but anything else (e.g., `string_utils.cpp` for `vxcore::MatchesPatterns`) must be added explicitly to every affected target.

Whenever you add a new `utils/*.h` call from inside `git_sync_backend.cpp` (or similar shared sources), audit EVERY `add_executable` block in `tests/CMakeLists.txt` that lists that source — each one needs the new utility `.cpp` added or it fails to link with `LNK2019`. The `test_gitkeep_*` plan caught this lesson the hard way: T7 wired `EnsureGitkeepFiles()` into `Sync()`/`Push()` but only updated 3 of 8 affected test targets; the remaining 5 (`test_git_sync_init`/`credentials`/`status`/`conflicts`/`pushpull`) needed a follow-up commit to compile from clean.

### Test isolation on Windows

- All vxcore tests share `%TEMP%\vxcore_test_data` + `%TEMP%\vxcore_test_config`. When run as the full ctest suite, leftover state plus Windows file-locks cascade: tests like `test_notebook`, `test_folder`, `test_history`, `test_template` commonly fail in the full suite but PASS individually after a clean temp dir.
- The full-suite failures are NOT regressions per se — verify by running the failing test alone after `Remove-Item "$env:TEMP\vxcore_test_data" -Recurse -Force` + `Remove-Item "$env:TEMP\vxcore_test_config" -Recurse -Force`.
- **Do NOT wipe the `vxcore_test_data` parent directory inside a QA script.** libgit2's `GIT_REPOSITORY_INIT_MKPATH` does not reliably create grandparent directories on Windows in this environment; libgit2-backed tests (including `test_git_sync_roundtrip` and the `test_gitkeep_*` set) rely on the parent persisting between runs. If you must clean state, only wipe leaf subdirectories.

### Standalone test pattern (tests touching libgit2 / GitSyncBackend)

For tests that drive `GitSyncBackend` end-to-end via libgit2 (e.g., `test_git_sync_*`, `test_gitkeep_*`):

- `main()` must start with `vxcore_set_test_mode(1);` to redirect AppData → `%TEMP%`.
- Tests that do NOT link `vxcore.dll` (because they direct-compile internal sources) must provide a local anonymous-namespace no-op shim for `vxcore_set_test_mode` so the call links — see `test_gitkeep_basic.cpp` for the canonical shim (a `void vxcore_set_test_mode(int) {}` stub in an anonymous namespace).
- Link the `git_sync_test_helpers` STATIC library (defined in `tests/CMakeLists.txt`) for the libgit2 fixture API: `create_bare_repo(path) -> std::string`, `commit_file(...)`, `git_head_sha(...)`, `git_status_clean(...)`.
- **NEVER call libgit2's `git_clone()` for local `file://` remotes on Windows** — it hangs. Use the init+remote+fetch+checkout sequence instead: `git_repository_init_ext` → `git_remote_create("origin", url)` → `git_remote_fetch` → `git_reference_lookup("refs/remotes/origin/main")` → `git_reference_peel` → `git_checkout_tree(FORCE)` → `git_reference_create("refs/heads/main")` → `git_repository_set_head`. See `clone_bare_to_workdir` in `test_gitkeep_roundtrip.cpp` for the canonical implementation; existing comments in `test_git_sync_init.cpp` and `test_git_sync_helpers.cpp` document the rationale.

## Code Style

- **Language**: C++17 with C ABI for public API
- **Formatting**: Use `.clang-format` based on Google style (indent 2 spaces, 100 col limit, pointer alignment right)
- **Headers**: Sort includes; public API in `include/vxcore/`, implementation in `src/`
- **File Format**: Unix line endings

### Naming Conventions (Google C++ Style Guide)

| Element | Convention | Examples |
|---------|------------|----------|
| C API functions | `snake_case` | `vxcore_context_create`, `vxcore_notebook_open` |
| Types (classes/structs/enums) | `PascalCase` | `NotebookManager`, `VxCoreError`, `FolderConfig` |
| Functions/Methods | `PascalCase` | `GetNotebook()`, `CreateFolder()`, `ToJson()` |
| Variables (local/global) | `snake_case` | `notebook_id`, `root_folder`, `out_config_json` |
| Class data members | `snake_case_` (trailing underscore) | `config_`, `notebooks_`, `folder_manager_` |
| Struct data members | `snake_case` (no trailing underscore) | `assets_folder`, `created_utc`, `parent_id` |
| Constants | `kPascalCase` | `kMaxPathLength`, `kConfigFileName` |
| Enumerators | `kPascalCase` | `kSuccess`, `kTrace`, `kDebug` |
| Macros | `UPPER_CASE` | `VXCORE_API`, `RUN_TEST`, `VXCORE_LOG_INFO` |
| Namespaces | `snake_case` | `vxcore`, `vxcore::db` |

### JSON Conventions

- **JSON keys**: Always use `camelCase` (e.g., `createdUtc`, `modifiedUtc`, `assetsFolder`, `rootFolder`)
- **C++ struct members**: Use `snake_case` (e.g., `created_utc`, `modified_utc`, `assets_folder`)
- **Rationale**: User-facing files (config.json, session.json) follow JavaScript conventions

> **⚠ JSON Key Mismatch Warning**
>
> When sending or receiving JSON to/from vxcore, you **must** use the exact camelCase keys defined in the corresponding `FromJson()` / `ToJson()` methods. Do **not** invent similar-sounding names.
>
> **Real-world example**: Qt code sent `pathPatterns` but vxcore parses `filePatterns` — the field was silently ignored and search filters stopped working.
>
> Rules:
> 1. Before writing or changing any JSON key on the Qt/controller side, open the relevant vxcore `FromJson()` / `ToJson()` source and verify the exact key string.
> 2. Never assume a key name from context; always confirm against the parser code.
> 3. When renaming a JSON key in vxcore, update **all** callers (Qt services, CLI, tests) in the same change.
> 4. Update tests alongside any JSON contract change to catch mismatches at build time.

> **SSOT for shared JSON keys (post-2026-06 lift-shared-json-keys plan)**
>
> All JSON keys that cross the vxcore↔consumer boundary now live in a SINGLE
> public header: [`include/vxcore/notebook_json_keys.h`](include/vxcore/notebook_json_keys.h).
> Both vxcore (writer) AND Qt-side / plugin (reader) code include this header
> and reference the SAME `kJsonKey*` constants. Drift between writer and
> reader is structurally impossible.
>
> Sync-related JSON keys live in their own header:
> [`src/sync/sync_json_keys.h`](src/sync/sync_json_keys.h)
> (currently internal — promote to public via the same pattern if a Qt-side
> consumer ever needs them).
>
> **A grep-gate ctest enforces the pattern**: `tests/utils/test_json_key_drift.cpp`
> in the parent VNote project scans `src/` for inline literals from the
> gated set (`"rootFolder"`, `"assetsFolder"`, `"tagsModifiedUtc"`,
> `"notebookId"`, `"isReadOnly"`, `"targetDir"`, `"readOnly"`) and FAILS
> the build if any are found outside the allow-list of Qt-internal-schema
> files (workspace state, sessionconfig, etc.).
>
> **Historical trigger**: commit
> [`13680f8d`](https://github.com/vnotex/vnote) ("fix(controllers): use
> canonical rootFolder JSON key") fixed a SILENT 4-site bug where Qt-side
> controllers read `"root_path"` while vxcore wrote `"rootFolder"`. The
> duplicate-open guards never matched: pure logic drift masked by safe
> defaults. The SSOT lift eliminates the entire bug class.
>
> **Adding a new shared-schema JSON key**:
>
> 1. Add the constant to `include/vxcore/notebook_json_keys.h`
>    (or `src/sync/sync_json_keys.h` for sync keys). Constants
>    are additive only — NEVER rename or delete (public ABI contract).
> 2. Use the constant in both the writer (vxcore C++) and reader (vxcore +
>    Qt-side C++).
> 3. NEVER inline the literal in production code.
> 4. The grep-gate test will catch violations at build time.
>
> **Adding a Qt-internal schema that legitimately uses a gated literal**:
> add the file to the `kAllowedFiles` list in `tests/utils/test_json_key_drift.cpp`
> with a one-line reason. Do NOT use the per-line `// json-key-drift-allow`
> escape hatch as a permanent solution.

### Error Handling

- Return `VxCoreError` codes from C API functions
- Check null pointers; use `(void)param` for unused parameters
- Caller frees strings with `vxcore_string_free()`
- Context owns handles; destroy context to free all resources

### Platform

- Use `VXCORE_API` macro for exports; Windows DLL-safe
- No Qt dependencies in core library
- Namespaces: C++ code in `namespace vxcore`; close with `// namespace vxcore`

## Platform isolation and guards

- MUST distinguish general correctness/portability fixes from platform-specific behavior. Keep genuine shared fixes (for example, C/C++ header compatibility and CMake imported dependency targets) platform-independent; do not hide them behind a mobile guard.
- MUST preserve unaffected platforms' public ABI, default paths, persistence semantics, permissions and dependency selection. A feature for one platform does not authorize changing another platform's defaults.
- SHOULD isolate substantial platform implementations in clearly named directories/files (for example, `src/mobile/`, `include/vxcore/mobile/`, or an `_android`/`_ios` suffix). Select the implementation and its dependencies explicitly in CMake; keep shared callsites and interfaces small rather than duplicating business logic or scattering conditional blocks.
- MUST select by the target platform, not the build host. Android and iOS require explicit target checks; `UNIX` also includes Linux desktops and `APPLE` also includes macOS. Source selection, header availability, compile definitions, installed headers and test registration must agree.
- MUST make desktop-hosted platform-test support explicitly opt-in and separate from production behavior selection. Enabling a mobile API test harness must never silently select mobile persistence or packaging policy for desktop builds.
- MUST verify the intended platform's changed behavior and the unaffected desktop contract when shared boundaries or build selection change. Keep behavior regressions for permission/link/identity and error boundaries; a host build or conditional-compilation check is not device execution evidence. Report platforms not exercised.
- MUST update platform contracts and affected callers/tests together. Remove obsolete platform branches/dependencies after a cutover; do not retain forwarding aliases or claim platform readiness from unexecuted configuration alone.

## Folder Structure

```
vxcore/
├── include/vxcore/          # Public C API headers
│   ├── vxcore.h             # Main API (context, notebook, folder, file, tag, search)
│   ├── vxcore_types.h       # Error codes, handles, version struct
│   └── vxcore_log.h         # Logging API
│
├── src/
│   ├── api/                 # C API implementation layer
│   │   ├── vxcore_api.cpp           # Context, version, test mode
│   │   ├── vxcore_notebook_api.cpp  # Notebook operations
│   │   ├── vxcore_folder_api.cpp    # Folder/file operations
│   │   ├── vxcore_tag_api.cpp       # Tag operations
│   │   ├── vxcore_search_api.cpp    # Search operations
│   │   ├── vxcore_sync_api.cpp      # Sync operations
│   │   ├── vxcore_event_api.cpp     # Event system C API
│   │   ├── vxcore_work_queue_api.cpp # Work queue C API
│   │   ├── api_utils.h              # API helper utilities
│   │   ├── error_handler.h/.cpp     # Error handling utilities
│   │   └── handle_manager.h/.cpp    # Handle management
│   │
│   ├── core/                # Core C++ business logic
│   │   ├── context.h                # VxCoreContext: owns ConfigManager + NotebookManager
│   │   ├── config_manager.h/.cpp    # VxCoreConfig + VxCoreSessionConfig management
│   │   ├── vxcore_config.h/.cpp     # Application config (vxcore.json)
│   │   ├── vxcore_session_config.h/.cpp  # Session config (session.json)
│   │   ├── notebook_manager.h/.cpp  # Notebook lifecycle (create, open, close, list)
│   │   ├── notebook.h/.cpp          # Notebook base class, NotebookConfig, NotebookRecord, TagNode
│   │   ├── bundled_notebook.h/.cpp  # Bundled notebook (config in vx_notebook/config.json)
│   │   ├── raw_notebook.h/.cpp      # Raw notebook (config in session only)
│   │   ├── folder_manager.h         # Abstract folder/file operations interface
│   │   ├── bundled_folder_manager.h/.cpp  # Folder ops for bundled notebooks
│   │   ├── raw_folder_manager.h/.cpp      # Folder ops for raw notebooks
│   │   ├── folder.h/.cpp            # FolderConfig, FolderRecord, FileRecord
│   │   ├── event_manager.h/.cpp     # Event system (subscribe/emit notifications)
│   │   ├── event_names.h            # Event name constants (file.created, etc.)
│   │   └── work_queue.h/.cpp        # Thread-safe work queue + named queue manager
│   │
│   ├── db/                  # SQLite database layer
│   │   ├── db_manager.h/.cpp        # Database lifecycle, schema, transactions
│   │   ├── db_schema.h              # Schema definitions (tables, indexes, FTS5)
│   │   ├── file_db.h/.cpp           # File/folder CRUD operations
│   │   ├── tag_db.h/.cpp            # Tag CRUD and queries
│   │   └── sync_manager.h/.cpp      # Filesystem ↔ database synchronization
│   │
│   ├── search/              # Search subsystem
│   │   ├── search_manager.h/.cpp    # Search orchestration
│   │   ├── search_backend.h         # Shared native result records and batch callback
│   │   ├── simple_search_backend.h/.cpp  # Built-in search implementation
│   │   ├── search_query.h/.cpp      # SearchQuery, SearchScope, SearchOption
│   │   └── search_file_info.h/.cpp  # SearchFileInfo struct
│   │
│   ├── sync/                # Sync backend subsystem (see src/sync/AGENTS.md)
│   │   ├── sync_types.h             # Sync enums, structs, callback typedef
│   │   ├── sync_backend.h           # ISyncBackend pure virtual interface
│   │   ├── sync_manager.h/.cpp      # SyncManager orchestrator (per-notebook dispatch)
│   │   └── AGENTS.md               # Detailed sync module documentation
│   │
│   ├── platform/            # Platform-specific code
│   │   └── path_provider.h/.cpp     # AppData, LocalData paths per platform
│   │
│   └── utils/               # General utilities
│       ├── utils.h/.cpp             # GenerateUUID(), GetCurrentTimestampMillis(), HasFlag()
│       ├── file_utils.h/.cpp        # CleanPath(), ConcatenatePaths(), LoadJsonFile()
│       ├── string_utils.h/.cpp      # ToLowerString(), MatchesPattern(), exclude patterns
│       └── logger.h/.cpp            # VXCORE_LOG_* macros, Logger singleton
│
├── cli/                     # Command-line interface
│   ├── main.cpp             # Entry point, command dispatch
│   ├── args.h/.cpp          # Argument parsing
│   ├── notebook_cmd.h/.cpp  # notebook subcommand
│   ├── tag_cmd.h/.cpp       # tag subcommand
│   ├── config_cmd.h/.cpp    # config subcommand
│   └── json_helpers.h/.cpp  # JSON formatting utilities
│
├── tests/                   # Test executables
│   ├── test_utils.h         # Test macros and helpers
│   ├── test_core.cpp        # Context, config tests
│   ├── test_notebook.cpp    # Notebook CRUD tests
│   ├── test_folder.cpp      # Folder/file operation tests
│   ├── test_search.cpp      # Search tests
│   ├── test_db.cpp          # Database layer tests
│   ├── test_sync.cpp        # Sync backend tests
│   └── ...
│
├── third_party/             # External dependencies (DO NOT MODIFY)
│   ├── nlohmann/json.hpp    # JSON library
│   └── sqlite/              # SQLite amalgamation
│
└── data/
    └── vxcore.json          # Default configuration template
```

## Architecture Notes

### Layered Architecture

```
┌─────────────────────────────────────────────────┐
│  C API Layer (include/vxcore/, src/api/)        │  ← Stable ABI for FFI
├─────────────────────────────────────────────────┤
│  Core Layer (src/core/)                         │  ← Business logic
├─────────────────────────────────────────────────┤
│  Database Layer (src/db/)                       │  ← SQLite metadata
├──────────────────────┬──────────────────────────┤
│  Platform (src/platform/)  │  Utils (src/utils/)│  ← Cross-cutting concerns
└──────────────────────┴──────────────────────────┘
```

### Key Design Patterns

1. **Context-based API**: All operations go through `VxCoreContextHandle`
2. **Opaque handles**: C API uses opaque pointers for type safety
3. **C result boundaries**: JSON APIs remain supported; folder-child, search and tag reads also expose owning typed snapshots with context-free frees.
4. **Two notebook types**:
   - **Bundled**: Config stored in `<root>/vx_notebook/config.json`, metadata in `<root>/vx_notebook/`
   - **Raw**: Config stored in session config only, metadata in local data folder
5. **FolderManager abstraction**: `BundledFolderManager` and `RawFolderManager` implement different storage strategies
6. **Search engine**: `SearchManager` embeds the sole concrete `SimpleSearchBackend`; shared result/callback records live in `search_backend.h`. There is no engine selection, process probe or external-process search path. Content search owns NO thread pool. JSON and typed content APIs enqueue one work item per FILE-CHUNK (default 64 files, tunable via the streaming `batch_size`) onto the pre-created `"vxcore.search"` `WorkQueue`, and the caller's threads drain them (caller-helps-drain: the initiating thread self-drains its own items via `ProcessNext(5ms)` until the batch is done). A search that fits in one chunk (≤ 64 files by default) runs inline sequentially; larger searches fan out one queued item per chunk. Chunking subsumes the former per-file fan-out and the 50-file inline threshold.
7. **Sync backends**: Pluggable via `ISyncBackend` interface (Git, WebDAV, etc. — see `src/sync/AGENTS.md`)
8. **Event system**: `EventManager` provides fire-and-forget notifications (not cancellable). Events are emitted by `FolderManager` and `NotebookManager` on mutations. `SyncManager` subscribes to mark notebooks dirty for auto-sync.
9. **Work queues**: `WorkQueueManager` provides named thread-safe queues. vxcore does NOT create threads; the caller owns worker threads and calls `vxcore_work_queue_process_next()`. This now has ZERO exceptions. The former content-search thread pool (`BS::thread_pool`) was removed, so content search also runs entirely on caller threads via the `"vxcore.search"` queue, with the initiating thread's self-drain as the correctness floor.

Content search preserves literal/regex, case, whole-word, excluded-line and encrypted-skip
semantics. `firstMatchPerFile` defaults false; true emits only the first qualifying
occurrence per file in both JSON and typed APIs. Blob result caps stay deterministic;
streaming has no result cap. `SearchManager` forwards work-queue/cancel settings to its
engine and guards dispatch, callback delivery and completion against cancellation.

`vxcore.json` search settings contain only `encodings`, defaulting to `["UTF-8", "GB18030"]`.
Explicit encoding lists remain authoritative. Retired `search.backends` keys are ordinary
unknown fields: rg-only, ordered, unknown and empty lists are ignored on load and omitted
on normal save, never disabling search. No consumer-config migration is needed. Regression
coverage lives in `test_core` (actual legacy disk load, custom config/encodings, save/restart)
and `test_search` (real Unicode multiple/first occurrences across JSON/typed APIs and restart).
`test_simple_search_backend` covers the concrete matcher and queue implementation;
`test_folder_manager` directly compiles search sources too. Run native tests serially.
The optional `vxsearch-validate` tool uses external ripgrep only as an independent oracle,
not as a library engine; see [tools/AGENTS.md](tools/AGENTS.md).

### Thread Safety

- `NotebookManager` operations are NOT thread-safe; caller must synchronize
- `DbManager`, `FileDb`, `TagDb` are NOT thread-safe; designed for single-threaded use per notebook
- `WorkQueue` is thread-safe (mutex + condvar) — safe cross-thread boundary
- `EventManager::Emit()` is thread-safe (copies listener list under lock, then invokes outside lock)
- `SyncManager` dirty tracking (`GetDirtyNotebooks`/`ClearDirty`) is thread-safe (own mutex)
- `Logger` is thread-safe (uses mutex)

### Data Flow

```
User Code
    │
    ▼
C API (vxcore_*)
    │
    ▼
VxCoreContext
    ├── ConfigManager (VxCoreConfig, VxCoreSessionConfig)
    ├── EventManager (subscribe/emit notifications)
    ├── WorkQueueManager (named thread-safe work queues)
    ├── SyncManager (per-notebook ISyncBackend dispatch, dirty tracking via events)
    └── NotebookManager
            └── Notebook (Bundled/Raw)
                    ├── NotebookConfig (id, name, tags, metadata)
                    ├── FolderManager (folder/file operations, emits events)
                    │       └── DbManager + FileDb + TagDb
                    └── SearchManager (search operations)
                            └── SimpleSearchBackend (embedded built-in engine)
```

Content search fans out one work item per FILE-CHUNK (default 64 files) onto the pre-created `"vxcore.search"` `WorkQueue`; the caller's threads drain it (the initiating thread self-drains too), so `SearchManager` holds NO vxcore-owned thread pool. A search that fits in one chunk (≤ 64 files by default) runs inline sequentially.

Content search without an explicit `scope.filePatterns` value includes only file types whose
`isSearchable` flag is true. The built-in defaults enable Markdown, Text, MindMap, Typst and TODO
and disable PDF and Others. TODO content search reads raw Markdown, including comment JSON/IDs;
it is not the editor's task-aware search. Any explicit file pattern overrides that type filter; `*.*` therefore opts into
all files with a suffix. This filtering applies only to content search, never filename or tag
search.

`SimpleSearchBackend` reads at most 50 MiB per file and decodes it using `search.encodings` in
order (default UTF-8, then GB18030). Every decoder is strict: an invalid byte sequence rejects
that codec, all rejected codecs skip only that file, and the search continues. Successful input
is normalized to UTF-8; reported match columns are UTF-16 code-unit indices because Qt consumers
apply them to `QString`.

## Important Implementation Details

### File-type registry migrations

`FileTypesConfig` is the authority for file associations. Its registry-local `schemaVersion`
is 2; this is independent of the application config version. New profiles include newable,
searchable `TODO` (display name `TODO`, suffix `todo`) immediately before Others. Lookup remains
case-insensitive; `.tod` is not a TODO suffix. Missing `isSearchable` on a TODO row infers true,
while an explicit false remains authoritative.

Missing, invalid, negative and zero input versions are version 0. Explicit nonempty version-0
registries first apply the existing Typst migration, then append TODO; version 1 appends only
TODO. Existing case-insensitive type names retain all suffixes, names, flags and metadata. If
another row already claims a built-in's suffix, the appended row has no suffixes. Explicit empty
arrays stay empty; missing/non-array `fileTypes` retain constructor defaults. Emit
`max(validInputVersion, 2)` and never reinsert deleted rows for schema 2 or future versions.

`ConfigManager::LoadConfigs()` restores the saved `fileTypes` object after the general default
merge. Otherwise a missing registry version inherits the constructor's current version and
skips migration. Partial updates of an already-loaded config keep their normal merge semantics.

Coverage lives in `test_filetype_config`, `test_filetype` and the parent's
`tests/core/test_filetypeservice.cpp`, including actual persisted-profile restart and
delete/save/reload behavior. The consumer owns the TODO editor and planner projections;
vxcore does not build a notebook-wide task index or change encryption support.

### Notebook Types

| Aspect | Bundled | Raw |
|--------|---------|-----|
| Config location | `<root>/vx_notebook/config.json` | Session config only |
| Metadata folder | `<root>/vx_notebook/` | `<local_data>/notebooks/<id>/` |
| Database location | `<local_data_folder>/notebooks/<id>/metadata.db` (see notebook.cpp:167-169) | `<local_data_folder>/notebooks/<id>/metadata.db` (see notebook.cpp:167-169) |
| Portable | Yes (self-contained) | No (external metadata) |

### Path Handling

- Always use `CleanPath()` or `CleanFsPath()` to normalize paths
- Paths use forward slashes internally (even on Windows)
- Relative paths within notebook are relative to notebook root
- Use `ConcatenatePaths()` to join path components

### UTF-8 Path Safety (CRITICAL on Windows)

> **⚠ NEVER pass `std::string` directly to `std::filesystem` functions.**
>
> On Windows, `std::filesystem` interprets `std::string` using the active ANSI code page, NOT UTF-8.
> Paths with non-ASCII characters (Chinese, Japanese, accented, etc.) will silently fail.

**Rules:**

| ❌ WRONG | ✅ CORRECT |
|----------|-----------|
| `std::filesystem::exists(utf8_string)` | `PathExists(utf8_string)` |
| `std::filesystem::is_directory(utf8_string)` | `IsDirectory(utf8_string)` |
| `std::filesystem::is_regular_file(utf8_string)` | `IsRegularFile(utf8_string)` |
| `std::filesystem::path p(utf8_string); p.filename().string()` | `PathFilename(utf8_string)` |
| `std::filesystem::exists(PathFromUtf8(x))` | `PathExists(x)` (preferred) |

**For code inside the DLL** (src/): Use `PathExists()`, `IsDirectory()`, `IsRegularFile()`, `PathFilename()` from `utils/file_utils.h`.

**For code outside the DLL** (cli/, tests/): Must provide a local `Utf8PathExists()` helper using `MultiByteToWideChar` + `#ifdef _WIN32`. See `cli/config_cmd.cpp` for the pattern.

**When you MUST use raw `std::filesystem`** (e.g., `create_directories`, `remove`, `rename`): Always wrap the path argument with `PathFromUtf8()`:
```cpp
std::filesystem::create_directories(PathFromUtf8(utf8_path));
std::filesystem::remove(PathFromUtf8(utf8_path));
std::filesystem::rename(PathFromUtf8(old_path), PathFromUtf8(new_path));
```

**Why this is a CRASH, not a silent wrong answer (issues #2721, #2729).** On MSVC the
narrow→wide conversion inside the `fs::path` constructor **throws** `std::system_error`
(`ERROR_NO_UNICODE_TRANSLATION`, "No mapping for the Unicode character exists in the target
multi-byte code page") when the UTF-8 bytes cannot be encoded in the active ANSI code page.
It does not merely produce a mangled path. Two consequences:

1. **A violation inside a multi-step mutation corrupts notebook state.** In #2729 the raw
   `fs::exists(std::string)` at the top of `MoveAssetsDirectory` threw *after*
   `BundledFolderManager::MoveFile` had already run `fs::rename`, but *before* it saved the
   folder configs. The note was moved on disk while `vx.json` still listed it in the old
   folder; a later reconcile re-indexed it under a NEW file id, losing its tags and history.
   The C API's `catch` turned this into a bare `VXCORE_ERR_UNKNOWN` ("Unknown error").
   **Therefore: any `std::filesystem` call inside a mutation must be either
   `PathFromUtf8`-wrapped AND `std::error_code`-based, or enclosed in a `try` that covers the
   whole transaction.**
2. **Fix the whole call site class, not one function.** #2721 patched only
   `Buffer::GetBackupFilePath`; the identical pattern survived in
   `core/content_processor/asset_utils.cpp` and resurfaced as #2729. When you fix one of
   these, grep the tree for the pattern.

Note also that `PathToUtf8()` / `PathToGenericUtf8()` are mandatory for the REVERSE
direction — `path.string()` / `.generic_string()` / `.u8string()` throw the same way.

**Non-ASCII string literals in tests.** vxcore sources are UTF-8 without a BOM, so MSVC
decodes them with the ANSI code page unless `/utf-8` is passed. `tests/CMakeLists.txt`
therefore applies `/utf-8` **directory-wide** via `add_compile_options`, not per target:
most test targets there are declared with a manual `add_executable()` rather than the
`add_vxcore_test()` helper, and a per-target flag is silently forgotten by the next target
added. Several tests already depend on this (`test_file_utils` and
`test_simple_search_backend` carry CJK fixtures).
`test_asset_utils.cpp` additionally pins one literal against its exact expected UTF-8 bytes
(`test_cjk_fixtures_are_utf8`) as a cheap sanity check — note this is NOT a reliable detector
of a lost `/utf-8`, since a single-byte ACP can round-trip those particular bytes unchanged.
The build-system invariant is the real guarantee.

> **Caveat on regression coverage:** the CJK tests can only *fail* on a Windows host whose
> ANSI code page cannot represent the fixture. On Linux/macOS (native UTF-8) and on Windows
> with ACP 65001 the buggy code passes too, and because they are behavioral tests they do not
> inspect whether `PathFromUtf8()` was used. They are not a code-shape gate — a static
> grep/lint rule would be needed for that. Do not treat a green run on a UTF-8 machine as
> proof the bug class is gone.

### Utility Functions (check before implementing)

- `src/utils/utils.h`: `GenerateUUID()`, `GetCurrentTimestampMillis()`, `HasFlag()`
- `src/utils/file_utils.h`: `CleanPath()`, `LoadJsonFile()`, `ConcatenatePaths()`, `SplitPath()`, `RelativePath()`
- `src/utils/string_utils.h`: `ToLowerString()`, `MatchesPattern()`, `MatchesPatterns()`
- `src/utils/logger.h`: `VXCORE_LOG_TRACE/DEBUG/INFO/WARN/ERROR/FATAL`

### Buffer body persistence and memory sources

`IBufferProvider::LoadContent` / `SaveContent` separate body persistence from the editable
bytes/revision in `Buffer`. Standard providers dispatch protected bodies through private
authenticated encryption operations; ordinary providers and provider-less unindexed files
reuse the shared filesystem body helpers. Missing attachment metadata must not prevent ordinary
body IO or invent attachment identity. Protected classification, wiping and backup checks stay
in their existing guarded paths; no encrypted failure falls back to callbacks/plaintext IO.

`vxcore_buffer_open_memory` creates a new session-only document with explicit display/editor
metadata, initial bytes, and optional owned callbacks. Load appends binary chunks through a
borrowed core sink; sticky sink errors cannot be hidden by the loader. No cross-CRT allocation
ownership is transferred for body data. Callback userdata transfers only on successful unique
open; all duplicate/collision/errors retain caller ownership. Widget virtual opens reject a
memory occupant. Missing load/save and memory backups return `UNSUPPORTED`, not no-op success.
Memory resource reads require an explicit absolute base; absent base is unsupported, not cwd.

Prepared memory saves (`prepare_save`, `execute_save`, `complete_save`, `save_free`) retain an
immutable snapshot and its provider. Prepare/complete are owner-thread operations; execute
touches neither Buffer nor Context and may finish after they close. Execute and completion are
single-use. Completion accepts only the stored execution result and matching buffer/provider;
only an unchanged captured revision becomes clean. Callers serialize saves per source and must
not free a handle during execution. File/encrypted buffers reject prepared-memory operations
and retain their existing consumer-owned IO gates/leases. Core owns no worker or scheduling.

Session workspace copies exclude known runtime buffers without mutating live membership or
unrelated metadata. Runtime callback pointers/bytes are never serialized. `test_buffer` covers
memory ownership/errors/revisions and file/encrypted compatibility; `test_workspace` covers
ordinary session behavior.

### Buffer external-change detection (`Buffer::CheckExternalChanges`)

`Buffer::CheckExternalChanges` (`src/core/buffer.cpp`) decides whether an open buffer's
file was modified on disk by an external tool. It is **content-aware, not mtime-only**:
a bare `last_write_time` change is NOT sufficient to report `VXCORE_BUFFER_FILE_CHANGED`.

Algorithm: if `current_mtime == last_modified_time_` → NORMAL. Otherwise compare on-disk
bytes against the cached `content_` — exact byte match first, then EOL-normalized
(`NormalizeEol`, CRLF/CR → LF) — via `FileContentMatchesBuffer`. On match it is a benign
mtime bump (VNote's own worker-thread save re-stamp, the git sync backend rewriting the
working tree with identical content during checkout/rebase, Windows lazy metadata flush,
AV/cloud-sync touches): refresh `last_modified_time_` to `current_mtime` and stay NORMAL.
Only a real content difference sets `FILE_CHANGED`, and the stamp is refreshed **only** on
confirmed equality so a genuine unresolved external edit keeps flagging on every check.

**Thread-safety contract (consumer-owned):** `content_` is read here without a lock, by
design — vxcore `Buffer` has no per-buffer mutex (adding one was rejected; see
`src/core/services/buffersavequeue.cpp` header). The Qt consumer MUST NOT call this while a
save is mutating the same buffer; VNote enforces this by skipping the check when
`BufferSaveQueue::isBusy(notebookId, bufferId)` (see VNote's
`src/core/services/AGENTS.md` § External-change detection gate). Keep this method free of
scheduling/timing policy — it reports a FACT (changed vs. not), the consumer owns WHEN to
check. Coverage: `tests/test_buffer.cpp` (`test_buffer_external_change_content_aware`,
`test_buffer_mtime_no_jitter`, `test_buffer_check_external_changes`).

### Cross-notebook node transfer

Cross-notebook transfer is a bundled-notebook storage mechanism exposed through the two-phase
`vxcore_node_transfer_prepare()` / `vxcore_node_transfer_commit()` C API. Prepare enumerates and
fingerprints one indexed file or folder, copies it into private `vx_notebook/vx_transfer/` staging,
preserves Move identities or generates fresh Copy identities, and invokes progress/cancellation on the caller's
thread. Commit is callback-free, selects the final `Name (2)` collision-free name, journals
content/metadata/assets/tag publication, emits destination facts only after the parent index commit,
then optionally removes a Move source through a separate quarantine journal. Open-time recovery runs
before tag synchronization; unrecoverable journals fail notebook open. Git ignore, staging, and status
paths must always hard-exclude `vx_notebook/vx_transfer/` independent of user configuration.

Prepared handles are context-owned and single-use. Commit/free unregister and consume the handle;
context destruction discards any remaining prepared handles and their private staging trees.

Permanent rules:

- Move preserves every source file/folder UUID; Copy generates fresh UUIDs and remaps only copied-subtree link targets. Copy resets timestamps; Move preserves them.
- Managed UUID asset directories, attachments, bundled `comments.json`, metadata, tags, child order,
  and hidden/unindexed subtree content travel. Unrelated relative links do not expand the snapshot.
- Unsafe absolute, escaping, symlink, junction, or reparse-point assets paths fail closed.
- A durable destination is never rolled back because source removal is uncertain. Return
  `copiedSourceRetained` plus a fingerprinted resume token; finalization may only retry deletion and
  must never import another destination.
- Events are storage facts: destination create/config after destination commit, source delete/config
  only after successful source removal. Do not add debounce, sync scheduling, or consumer policy.
- vxcore must not know UI, Qt, clipboard state, open buffers, progress dialogs, application IO gates,
  or policy defaults. The embedding application owns those concerns and serializes both notebooks.

Preserved-ID moves use recognized destination/source receipt states. `moveSourcePending` and
`sourceRemovedAwaitingAck` skip both rollback and generic journal cleanup, and permit notebook
open. UUID resolution remains pending until positive source-removal proof is durably copied to
the destination. Missing paths are not completion proof. `moveFinalized`,
`sourceRemovalAcknowledged`, and `moveCleanupReady` provide idempotent acknowledgment/cleanup;
legacy fresh-ID journals retain their original recovery semantics. Durable resume descriptions
replace dependence on an in-memory clipboard token. Source fingerprints must exclude disposable
SQLite rows; rebuilding a cache cannot change the identity or restoration proof.

### Metadata-backed note links

`FileRecord.metadata.links` in `vx.json` owns the per-source `{url,targetId}` relationships;
`file_links` is only a derived cache. Shared keys live in `notebook_json_keys.h`. Preserve
unresolved UUIDs, unknown metadata, tags and attachments; never rebind an established URL by
path or infer authoritative links during DB rebuild. Inventory/UUID lookup must detect ambiguity
and incomplete metadata instead of selecting the first cache hit. Closed notebooks are not
implicitly opened. Raw/external and protected-source content remain outside plaintext tracking.

`note_links` uses the shared cmark extractor with exact raw inline/effective-reference spans.
Reference coordinates include container prefixes and do not depend on `CMARK_OPT_SOURCE_SYNTAX`.
Do not search destination text or guess the effective definition from equal URLs. Both cmark
gitlinks must remain identical when these parser APIs change.

`vxcore_buffer_prepare_note_link_save` captures exact encoded bytes, matching UTF-8 text, full
draft bindings and an authoritative baseline. Execute is immutable disk work under caller IO
exclusion; completion is owner-thread publication. Both body and `vx.json` must be durable before
a successful receipt. The distinct `linkSave` journal kind is dispatched separately from transfer
recovery. Merge into the latest validated config so sibling saves and unrelated metadata survive;
reject changed source identity/bindings/body. Read guarded config/body bytes in binary mode on
Windows: translated CRLF/Ctrl-Z bytes are not valid fingerprints. Cache failures cannot revoke an
authoritative commit, and rebuilding must preserve `last_sync_utc`.

A validated `committed` link-save journal is terminal housekeeping, not another active save.
Notebook open validates and retains it without touching current note/config bytes; a later
authorized writable save cleans it opportunistically. Cleanup IO failure is reported as deferred
but cannot revoke durable success or block another save. Terminal validation must not compare
current files to obsolete after-images, since legitimate later edits/renames are allowed.
Unowned/malformed staging or an incomplete/conflicting prepared transaction remains fail-closed
with `VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED`; preserve the journal and resolve the file issue
before guarded reopening. This is not a general retry scheduler or a change to other recovery kinds.


### Logging

Shared note operations in both raw and bundled backends are also reached by the HTTP API.
Open/save/create/rename, metadata persistence, node resolution and content search must not
log note names, paths, bodies, queries or raw exception text, including at debug level.
Keep existing stable IDs, counts and error codes; never print candidate paths.

```cpp
#include "utils/logger.h"

VXCORE_LOG_INFO("Opened buffer: id=%s", buffer_id.c_str());
VXCORE_LOG_ERROR("Operation failed: error=%d", error);
```

### Context locale

`vxcore_context_set_locale(ctx, "zh_CN")` / `vxcore_context_get_locale(ctx, &out)` set the
app-wide locale used for locale-aware, UTF-8 output. Today the only consumer is
`SnippetManager`'s built-in `%MMM%` / `%MMMM%` / `%ddd%` / `%dddd%` snippets.

- **Runtime-only.** The locale is consumer *policy* pushed in at startup; it is NEVER written
  to `vxcore.json`. (VNote pushes `QLocale().name()` right after `loadTranslators`.)
- **English is the deterministic default.** A context that is never told a locale resolves
  through the English table — output does not depend on the host OS locale, so the CLI, tests
  and other embedders are reproducible.
- **Month/day names never come from `strftime` / `setlocale`.** They come from the
  statically-compiled UTF-8 tables in `src/core/datetime_names.{h,cpp}`. `strftime` would
  return ANSI-code-page bytes on Windows, which become mojibake once they cross the C ABI
  into a UTF-8-decoding consumer. Do not reintroduce a `strftime`-based helper.
- **Non-ASCII table entries are written as explicit UTF-8 byte escapes** (`"\xE5\x9B\x9B..."`).
  The production `vxcore` target does not get MSVC's `/utf-8`, so a raw CJK literal would be
  re-encoded with the active ANSI code page. Do not "clean them up".
- **Adding a locale** means adding a table entry in `datetime_names.cpp` plus a
  `CanonicalizeLocale` mapping — nothing else. Matching is: normalize `-`→`_`, lowercase,
  exact match, then language subtag, else English.
- `SnippetManager` is not thread-safe; `SetLocale` inherits that. Set it before use, from the
  thread that applies snippets. Its copy/move operations are deleted because the built-in
  dynamic callbacks capture `this`.

## Common Patterns

### Adding a New C API Function

1. Declare shared APIs in `include/vxcore/vxcore.h`; platform-only APIs belong in the selected platform header (for example, `include/vxcore/mobile/vxcore_mobile.h`).
2. Implement shared APIs in the appropriate `src/api/vxcore_*_api.cpp`; select platform-only implementation files according to the platform-isolation rules above.
3. Add behavioral tests in `tests/test_*.cpp` and register them only for the supported API/platform configuration.

### Adding a New Core Feature

1. Implement in `src/core/`
2. Expose through existing managers or create new manager
3. Add C API wrapper in `src/api/`
4. Add tests

### Working with JSON

```cpp
#include <nlohmann/json.hpp>

// Parsing
nlohmann::json j = nlohmann::json::parse(json_string);
auto config = NotebookConfig::FromJson(j);

// Serializing
nlohmann::json j = config.ToJson();
std::string json_string = j.dump();
```

### Error Handling Pattern

```cpp
VxCoreError MyFunction(const char* input, char** output) {
  if (!input || !output) {
    return VXCORE_ERR_NULL_POINTER;
  }

  try {
    // ... implementation ...
    *output = strdup(result.c_str());
    return VXCORE_OK;
  } catch (const std::exception& e) {
    VXCORE_LOG_ERROR("MyFunction failed: %s", e.what());
    return VXCORE_ERR_UNKNOWN;
  }
}
```

### Two-pass directory walker (`recursive_directory_iterator`)

When you need to mutate the filesystem during a recursive traversal, **never** mutate during iteration — `std::filesystem::recursive_directory_iterator` can invalidate. Always collect into a `std::vector<fs::path>` first, then mutate in a second pass:

```cpp
std::error_code ec;
std::vector<std::filesystem::path> to_modify;

// Pass 1: collect.
try {
  for (auto it = std::filesystem::recursive_directory_iterator(
           root, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    if (ec) { VXCORE_LOG_WARN("walker: %s", ec.message().c_str()); ec.clear(); continue; }
    if (ShouldSkip(it->path())) {
      it.disable_recursion_pending();  // do NOT descend into skipped dir
      continue;
    }
    if (Matches(it->path())) to_modify.push_back(it->path());
  }
} catch (const std::exception &e) {
  VXCORE_LOG_WARN("walker aborted: %s", e.what());
  return;
}

// Pass 2: mutate.
for (const auto &p : to_modify) {
  std::error_code rm_ec;
  std::filesystem::remove(p, rm_ec);
  if (rm_ec) VXCORE_LOG_WARN("remove %s: %s",
                              PathToUtf8(p).c_str(), rm_ec.message().c_str());
}
```

Rules:
- Use `directory_options::skip_permission_denied` + `std::error_code` overloads — no exceptions out of the walker.
- Default iterator does NOT follow symlinks — leave the option flags alone unless you explicitly want symlink traversal (it's almost never what you want).
- Call `disable_recursion_pending()` immediately after detecting a skip-listed directory so the walker doesn't descend into it (saves work and prevents touching things like `vx_notebook/vx_sync/`).
- Wrap path strings with `PathFromUtf8(...)` at every `std::filesystem` boundary (Windows UTF-8 safety — see [UTF-8 Path Safety](#utf-8-path-safety-critical-on-windows) above).

See `GitSyncBackend::EnsureGitkeepFiles()` in `src/sync/git_sync_backend.cpp` for a real production example.


## Portable encrypted notes

`EncryptedNote` in `src/core/encryptednote.h/.cpp` is the sole authenticated codec. It uses
libsodium Argon2id, independent master/notebook/document keys, XChaCha20-Poly1305 key wrapping
and secretstream payloads. `EncryptionKeySource` selects private legacy-vault or embedded-note
strategies; callers do not duplicate format parsing or vault lookup. `NotebookEncryption` is
only the notebook-owned, multi-context key ring. Keys and authenticated scratch storage are
move-only secure owners; protected buffers/jobs retain exact notebook-key leases. Sodium and
registries are lazy: ordinary notes perform no crypto IO.

The `VNOTEE1` container family has a strict flat header `version`: 1 reads the legacy external
vault; 2 carries the complete wrapped key chain, salt and KDF parameters in the note itself.
All new snapshots, backups and authenticated transfer outputs are v2. The document-key AAD
binds v2 and its complete envelope; the payload AAD stays compatible so migration can rewrap
only the header. Unknown versions, malformed fields and authentication failures fail closed.
Never expose plaintext before validating document identity, manifest, FINAL and exact EOF.
A v2 source never reads or validates an unrelated missing/corrupt/conflicted legacy vault.

The C ABI in `include/vxcore/vxcore.h` owns setup handles per context. Prepare performs KDF
outside the notebook IO gate. Commit rechecks identity/writability under maintenance and the
gate, consumes the handle and installs ephemeral keys plus Git binary attributes. It creates
no vault and writes no initialization marker. Reuse an authenticated active source context;
do not retain passwords or derived KEKs. Exact-path `vxcore_encryption_unlock_note` resolves
one source, authenticates its key chain/document key and revalidates after KDF. The explicit
`unlock_notebook` entry point is legacy-vault-only. Neither opens closed note bodies.
Lock All atomically refuses any live setup/operation/key lease, and wipes every cached key.

`vx_notebook/config.json` retains optional boolean `encryptionInitialized` for legacy recovery:
ordinary config/tag updates preserve it, and nonboolean values remain errors. Explicit legacy
reconciliation may persist false with consent or true after validating the vault. It is never
a prerequisite for v2 status, setup or unlock. Selected-note status uses that exact envelope;
no-file status prefers an active default, otherwise an optional valid legacy vault, and does
not fail merely because that unrelated vault is absent or damaged. Neither scans note trees.

`vxcore_encryption_migrate_note` is an explicit, KDF-free writable-open operation under caller
maintenance/IO exclusion, before loading a buffer. Authenticate the entire legacy note and
optional backup, preserve payload bytes/IDs/editor/revision, recheck fingerprints and publish
backup then note atomically. Each replacement is durable and partial progress is retryable;
invalid backups leave both originals intact. Do not migrate read-only, search, history or
already-loaded buffers. Retain the original vault for other v1 notes and historical copies.

Conversion checks only its hash-checked parent config plus existing cache ownership for UUID
collisions; it does not run the import-only `CollectAllNodeIds` contents audit. Local duplicate
file IDs, file/folder collisions and foreign indexed owners must fail closed, including during
recovery. Unindexed duplicates in unrelated folders remain pre-existing metadata corruption;
never scan or rewrite those folders as part of encrypting/decrypting another note.

Encrypted Markdown, Text and MindMap notes use `.vne` envelopes containing only the
note body and authenticated `editorType`. Document/key identity, stream FINAL and exact
EOF are checked before exposing plaintext. Images, attachments and comment sidecars
remain normal plaintext files, with their ordinary paths, names and attachment metadata.
Generic resource reads/exports never decrypt asset bytes or open a protected body.
The reader accepts an old empty `resources` array only; any nonempty legacy encrypted
resource manifest is an unsupported format, not something to drop or migrate.
Protected backups, recycle/restore and transfer retain note-body protection.

`vxcore_encryption_protect_note` requires the caller's SHA-256 of the selected original
note file, resolves its editor from configured FileTypes, and stages only note ciphertext.
It rechecks the source, selected key source and folder config before publishing, preserves the
FileRecord UUID and attachment metadata, and removes only the replaced note/backup after
publication. The v4 body-conversion journal has no external-key precondition; existing v2/v3
journals retain their original validation. Recovery blocks mutation/sync until complete.
Old asset-conversion journals remain untouched and require recovery; never silently finish
their destructive asset cleanup. New protected notes publish
ciphertext from the first body write. Raw/external notes cannot be protected.

Git and WebDAV synchronize ciphertext without unlocking. Preserve `*.vne -text -diff -merge` in new and initialized existing
repositories and resolve encrypted conflicts as complete binary envelopes, never a text
merge. Asset files continue through the normal plaintext sync/transfer paths. A key-envelope
conflict blocks legacy-source body access, not self-contained v2 reads. Legacy encryption
preflight permits an absent or empty `vx_notebook/vx_sync` directory without creating a repository. WebDAV-only state is not Git
corruption: `CheckNotebookEncryptionSyncState` inspects both backends, even when unregistered.
Pending/conflicting key envelopes block legacy-source operations. Incoming vault or encrypted-note
replacement requires a successful key lock with no live leases and leaves the notebook locked.
Outgoing publication does not revoke leases. A nonempty invalid Git repository
or unreadable index must still fail closed; never ignore all Git `NOT_FOUND` errors.
Inspection failures return `VXCORE_ERR_ENCRYPTION_SYNC_STATE`, distinct from a missing notebook
(`NOT_FOUND`) and a confirmed key conflict (`SYNC_CONFLICT`). Keep the raw Git cause in logs;
Qt adds notebook locations and localized recovery guidance without shared `context.last_error`.
Coverage: `tests/test_buffer.cpp` (empty-directory roundtrip and key-conflict/corruption guards).
Copies get fresh document keys/identity;
cross-notebook moves lease every source descriptor and an unlocked destination default,
then rewrap document keys into v2 outputs. Mixed source contexts use per-file keys. Standard
Markdown link rewrites affect only the protected body when ordinary asset paths change. Locked recycle preserves configured asset prefixes and ancestor paths,
so it does not need to decrypt or rewrite a body. The VNote caller still owns transfer
leases, comment durability and IO-gate ordering.

Security limits: filenames/folders/tags, image files, attachments and comment sidecars
are not encrypted. Warn users before protection; inline Base64 images are protected only
because their bytes are part of the note body. Valid old ciphertext may be replayed.
Existing Git history, remote versions and external backups may retain plaintext.
Backups must include notes, their encrypted backups and ordinary assets. Legacy v1 copies
also require the original `vx_notebook/encryption.vne`; self-contained v2 copies require only
their password cryptographically. Never overwrite a legacy vault as a recovery shortcut.
Old VNote versions cannot read v2 notes; migration does not upgrade historical copies.
