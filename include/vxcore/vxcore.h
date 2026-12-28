#ifndef VXCORE_H
#define VXCORE_H

#include "vxcore_results.h"
#include "vxcore_types.h"

#ifdef __cplusplus
extern "C" {
#endif

VXCORE_API VxCoreVersion vxcore_get_version(void);

VXCORE_API const char *vxcore_get_version_string(void);

VXCORE_API const char *vxcore_error_message(VxCoreError error);

VXCORE_API void vxcore_set_test_mode(int enabled);

VXCORE_API int vxcore_is_test_mode(void);

VXCORE_API void vxcore_clear_test_directory(void);

VXCORE_API void vxcore_set_app_info(const char *org_name, const char *app_name);

VXCORE_API void vxcore_get_execution_file_path(char **out_path);

VXCORE_API void vxcore_get_execution_folder_path(char **out_path);

VXCORE_API VxCoreError vxcore_context_create(const char *config_json,
                                             VxCoreContextHandle *out_context);

// Begin resolves paths only. Before finish, only path/config-by-name reads,
// admission registration and destroy are permitted. Finish once, after securing
// profile ownership. On failure destroy the handle.
VXCORE_API VxCoreError vxcore_context_begin_startup(VxCoreContextHandle *out_context);
// Optional for single-owner hosts. A denial aborts startup before any notebook
// is opened, or rejects a later create/open/clone with VXCORE_ERR_BUSY.
VXCORE_API VxCoreError vxcore_context_set_notebook_admission(VxCoreContextHandle context,
                                                             VxCoreNotebookAdmission admission,
                                                             void *userdata);
VXCORE_API VxCoreError vxcore_context_finish_startup(VxCoreContextHandle context);

// Alternative finish for saved notebook reads and search. Initially read-only.
// No desktop restoration, session/config writes, activity tracking or journal recovery.
// NULL + 0 selects all registrations. A non-NULL array restricts discovery to
// those exact registered IDs (zero selects none); borrowed only during startup.
// Unavailable, ambiguous or stale registrations are not opened or repaired.
VXCORE_API VxCoreError vxcore_context_finish_headless_startup(VxCoreContextHandle context,
                                                              const char *const *notebook_ids,
                                                              size_t count);

// Exclusive local owner only. Requires admission and a fresh context per command.
// Discover saved notebooks without restoring tabs, activity, or runtime sync.
// Registration permits only explicit session edits; mutation permits promotion
// of the selected notebook(s) without writing the desktop session.
VXCORE_API VxCoreError vxcore_context_finish_owner_startup(VxCoreContextHandle context,
                                                           bool registration);
// Before opening buffers or invoking hooks, prepare both ends of a transfer.
// On failure discard the context; a conservative pending sync intent may remain.
VXCORE_API VxCoreError vxcore_notebook_prepare_owner_mutation(VxCoreContextHandle context,
                                                              const char *notebook_id);

// Optional DAV destination spelling policy for offline sync. Install the same
// policy on the ready CLI and desktop contexts before any writes or registration.
// The function must outlive the context and be safe on owner and worker threads.
VXCORE_API VxCoreError vxcore_context_set_dav_url_normalizer(VxCoreContextHandle context,
                                                             VxCoreDavUrlNormalizer normalize);

// Requires headless startup with root admission and continued exclusive profile/root
// ownership. Authorizes only this notebook-relative file operation: create (empty
// source), replace/append (empty target), or rename (both). Prepare before hooks;
// serialize operations through completion. Never restores or discards backups.
VXCORE_API VxCoreError vxcore_notebook_prepare_offline_write(VxCoreContextHandle context,
                                                             const char *notebook_id,
                                                             const char *source,
                                                             const char *target);

// Owner thread, serialized with notebook and sync registration changes. Capture
// before sync; OK + NULL means none. Free a returned generation with vxcore_string_free.
// A failed or cancelled write may intentionally leave a harmless pending generation.
VXCORE_API VxCoreError vxcore_notebook_get_pending_offline_sync(VxCoreContextHandle context,
                                                                const char *notebook_id,
                                                                char **out_generation);
// Desktop only. Acknowledge only after full success (including apply/refresh) on
// the same registered route. A stale generation cannot clear a newer intent.
VXCORE_API VxCoreError vxcore_notebook_ack_offline_sync(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *generation);

VXCORE_API void vxcore_context_destroy(VxCoreContextHandle context);

// Set the app-wide locale used for locale-aware, UTF-8 output (currently the
// built-in %MMM%/%MMMM%/%ddd%/%dddd% snippets). |locale| is a Qt/POSIX-style name
// such as "en_US", "zh_CN", "ja". Unknown or NULL/empty resolves to English.
// Runtime-only: NOT persisted to vxcore.json. Not thread-safe; call before use.
VXCORE_API VxCoreError vxcore_context_set_locale(VxCoreContextHandle context, const char *locale);

// Out: canonical locale name ("en" | "zh_CN" | "ja"). Free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_context_get_locale(VxCoreContextHandle context, char **out_locale);

// Snapshot current session state (buffers, workspaces) to disk.
// Sets the shutdown_called flag, preventing destructor double-saves.
// Idempotent: no-op if already called.
VXCORE_API VxCoreError vxcore_prepare_shutdown(VxCoreContextHandle context);

// Reset the shutdown_called flag so normal mutations resume.
// Safe to call in any state (no-op if not in shutdown state).
// Use when the application's close operation is cancelled by the user.
VXCORE_API VxCoreError vxcore_cancel_shutdown(VxCoreContextHandle context);

// Latest context diagnostic, not operation-specific attribution. The pointer is a
// thread-local snapshot valid until the next getter on THIS thread (any context);
// writes/getters on other threads cannot invalidate it. Other APIs retain their
// existing threading contracts.
VXCORE_API VxCoreError vxcore_context_get_last_error(VxCoreContextHandle context,
                                                     const char **out_message);

VXCORE_API VxCoreError vxcore_context_get_data_path(VxCoreContextHandle context,
                                                    VxCoreDataLocation location, char **out_path);

VXCORE_API VxCoreError vxcore_context_get_config_path(VxCoreContextHandle context, char **out_path);

VXCORE_API VxCoreError vxcore_context_get_session_config_path(VxCoreContextHandle context,
                                                              char **out_path);

VXCORE_API VxCoreError vxcore_context_get_config(VxCoreContextHandle context, char **out_json);

// Update main configuration with the provided JSON object.
// Merges the provided top-level fields into the existing in-memory config
// (via JSON merge_patch over the current serialized form), then persists the
// full config to disk. Fields the caller does not include are preserved.
// Recognized top-level keys: "version" (string), "search" (object),
// "fileTypes" (object), "recoverLastSession" (boolean), "autoSyncDebounceSeconds" (integer).
// Search recognizes "encodings" (default ["UTF-8", "GB18030"]); content search always
// uses the built-in engine. Unknown keys, including retired "search.backends", are
// ignored and omitted from the saved config.
// The argument must parse to a JSON object; returns VXCORE_ERR_INVALID_PARAM
// otherwise.
VXCORE_API VxCoreError vxcore_context_update_config(VxCoreContextHandle context,
                                                    const char *config_json);

VXCORE_API VxCoreError vxcore_context_get_session_config(VxCoreContextHandle context,
                                                         char **out_json);

VXCORE_API VxCoreError vxcore_context_get_config_by_name(VxCoreContextHandle context,
                                                         VxCoreDataLocation location,
                                                         const char *base_name, char **out_json);

VXCORE_API VxCoreError vxcore_context_get_config_by_name_with_defaults(VxCoreContextHandle context,
                                                                       VxCoreDataLocation location,
                                                                       const char *base_name,
                                                                       const char *default_json,
                                                                       char **out_json);

VXCORE_API VxCoreError vxcore_context_update_config_by_name(VxCoreContextHandle context,
                                                            VxCoreDataLocation location,
                                                            const char *base_name,
                                                            const char *json);

// Desktop or exclusive registration owner. Never replaces another registration
// or grants trust. A successful ID is freed with vxcore_string_free. On failure
// out_created distinguishes an on-disk creation from durable registration.
VXCORE_API VxCoreError vxcore_notebook_owner_register(VxCoreContextHandle context, const char *root,
                                                      const char *name, VxCoreNotebookType type,
                                                      bool create, char **out_id,
                                                      bool *out_created);
// Non-promoting, owner-thread interlock for automated mutations. Recheck under
// the commit gate: a pending move binds both the source and destination.
VXCORE_API VxCoreError vxcore_notebook_check_transfer_state(VxCoreContextHandle context,
                                                            const char *notebook_id);
// Check under the owner's maintenance / IO lease before notebook_close. Closing
// forgets local metadata (including raw node IDs), never the notebook files.
VXCORE_API VxCoreError vxcore_notebook_check_owner_close(VxCoreContextHandle context,
                                                         const char *notebook_id);

VXCORE_API VxCoreError vxcore_notebook_create(VxCoreContextHandle context, const char *path,
                                              const char *config_json, VxCoreNotebookType type,
                                              char **out_notebook_id);

VXCORE_API VxCoreError vxcore_notebook_open(VxCoreContextHandle context, const char *path,
                                            char **out_notebook_id);

// Extended open accepting JSON options. T14 of open-notebook-remote-readonly:
// generalizes vxcore_notebook_open so a clone-without-PAT path can land
// directly in the read-only state without a follow-up
// vxcore_notebook_set_read_only call (which would still race with session
// persistence). The existing vxcore_notebook_open is preserved as a 1-line
// shim that calls vxcore_notebook_open_ex(ctx, path, "{}", out_notebook_id)
// -- back-compat is achieved by construction.
//
// options_json schema:
//   { "readOnly": bool }  // default false; future keys ignored
//
// options_json semantics:
//   - NULL or empty string -> treated as "{}"
//   - Malformed JSON, top-level non-object (e.g. "[]") -> VXCORE_ERR_JSON_PARSE
//   - Unknown keys are silently ignored (forward-compat)
//
// On VXCORE_OK: *out_notebook_id is set; the underlying Notebook has been
// flipped via SetReadOnly() to the requested state AND the NotebookRecord
// persisted to session.json reflects that state -- so a subsequent app
// restart restores the same RO state (T15 wires the restore side).
//
// On VXCORE_ERR_JSON_PARSE: *out_notebook_id is cleared to nullptr and NO
// notebook is registered (the orchestrator validates the options before
// touching NotebookManager).
VXCORE_API VxCoreError vxcore_notebook_open_ex(VxCoreContextHandle context, const char *path,
                                               const char *options_json, char **out_notebook_id);

VXCORE_API VxCoreError vxcore_notebook_close(VxCoreContextHandle context, const char *notebook_id);

VXCORE_API VxCoreError vxcore_notebook_list(VxCoreContextHandle context, char **out_notebooks_json);

VXCORE_API VxCoreError vxcore_notebook_get_config(VxCoreContextHandle context,
                                                  const char *notebook_id, char **out_config_json);

// Normal config edits preserve the persisted encryption marker. Only explicit
// encryption reconciliation may confirm a legacy notebook as uninitialized.
VXCORE_API VxCoreError vxcore_notebook_update_config(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     const char *config_json);

// Rebuilds the metadata cache for the notebook from ground truth (vx.json files).
// Use this when the cache seems out of sync or corrupted.
// The cache uses lazy sync by default - this forces a full rebuild.
VXCORE_API VxCoreError vxcore_notebook_rebuild_cache(VxCoreContextHandle context,
                                                     const char *notebook_id);

// ============ Portable Notebook Encryption (Bundled Notebooks Only) ============
typedef struct VxCoreEncryptionSetup_ *VxCoreEncryptionSetupHandle;

// Header-only, UNAUTHENTICATED inspection of a supported encrypted note or backup.
// file_path is UTF-8. On success, out_required is true for v1 (requires its legacy
// notebook key file), false for self-contained v2. Malformed/unsupported headers
// return ENCRYPTION_FORMAT.
// No context, password, key authentication or file writes; the caller owns path
// safety and must bind this classification to the bytes it subsequently consumes.
// out_required is false on failure; NULL arguments return NULL_POINTER, an empty
// path returns INVALID_PARAM, and unreadable files return IO.
VXCORE_API VxCoreError vxcore_encryption_requires_notebook_key(const char *file_path,
                                                               bool *out_required);

// Legacy-vault reconciliation only; never a prerequisite for v2 notes or setup.
// Caller holds maintenance then the notebook IO gate. No KDF or contents scan.
// A valid existing key persists encryptionInitialized:true, regardless of consent.
// With no key: unknown requires confirm_uninitialized=true to persist false;
// false is a no-op; true returns ENCRYPTION_RECOVERY_REQUIRED (restore original key).
// Unknown without consent returns INVALID_STATE. Read-only is supported only when
// no write is needed. Writes preserve other config fields and emit config_changed.
// Never creates, replaces or deletes a key; queries and unlock never migrate markers.
VXCORE_API VxCoreError vxcore_encryption_reconcile_notebook(VxCoreContextHandle context,
                                                            const char *notebook_id,
                                                            bool confirm_uninitialized);

// Synchronous worker operation, outside NotebookIoGate: performs KDF/wrapping and
// creates no files. Prepares an ephemeral v2 writing context, independent of the
// legacy key file and encryptionInitialized marker. A NULL source explicitly creates
// a new master-password context (nonempty password required). Otherwise reuse the
// source's active authenticated default and create an independent notebook key.
// The source must already be unlocked (unlock_note, or explicit legacy
// unlock_notebook). An empty password uses its cached MK; a nonempty password
// authenticates that exact active source. Prepare never resolves a legacy vault.
// Password bytes are borrowed verbatim, never retained/logged; the caller erases them.
// The context owns the single-use handle and destroys all outstanding secret state
// on teardown. Outputs are NULL on failure. Serialize notebook open/close/config
// changes with these calls, as for other notebook operations; join workers before
// destroying the context. Prepare/unlock must not run under NotebookIoGate.
VXCORE_API VxCoreError vxcore_encryption_prepare_notebook(
    VxCoreContextHandle context, const char *notebook_id, const char *source_notebook_id,
    const void *password, size_t password_size, VxCoreEncryptionSetupHandle *out_setup);

// Caller holds the notebook maintenance lease and IO gate. No KDF.
// Rechecks notebook/source identities, writability and the prepared source lease.
// Installs the runtime master/notebook keys and ensures binary Git attributes; never
// creates, replaces or deletes encryption.vne, and never writes a legacy marker.
// Attribute failure may retain the ephemeral context but does not publish a note.
// Consumes an owned handle on success AND failure; foreign/stale handles return
// INVALID_PARAM without touching another context's state.
VXCORE_API VxCoreError vxcore_encryption_commit_notebook(VxCoreContextHandle context,
                                                         VxCoreEncryptionSetupHandle setup);

// Discard an uncommitted handle and wipe its keys. NULL/foreign/consumed are no-ops.
VXCORE_API void vxcore_encryption_free_setup(VxCoreContextHandle context,
                                             VxCoreEncryptionSetupHandle setup);

// Explicit legacy-vault unlock only. Reads/authenticates encryption.vne on a worker,
// outside the IO gate. Read-only notebooks are supported; failure changes neither
// files nor existing unlocked state. Use unlock_note for every selected-note open.
VXCORE_API VxCoreError vxcore_encryption_unlock_notebook(VxCoreContextHandle context,
                                                         const char *notebook_id,
                                                         const void *password,
                                                         size_t password_size);

// Exact selected-note unlock on a worker outside the IO gate. v2 uses only the
// embedded envelope; v1 resolves its legacy vault and fails closed on vault errors.
// Validates notebook/path/metadata, authenticates the selected wrapped document key,
// then revalidates the captured source after KDF before installing runtime keys.
// Password bytes are borrowed, never stored. No file or marker writes; read-only OK.
VXCORE_API VxCoreError vxcore_encryption_unlock_note(VxCoreContextHandle context,
                                                     const char *notebook_id, const char *file_path,
                                                     const void *password, size_t password_size);

// Explicit writable-open migration, under caller maintenance then notebook IO.
// No KDF: requires the exact cached NK or its cached master. v2 is a no-op;
// v1 refuses a live loaded buffer for the same file and authenticates note/backup
// before rewriting only wrapped-key headers. Invalid backups leave both unchanged.
// A partial durable rewrite emits file.saved even when a later write fails, so the
// retryable backup-first transition is observable. No generic load/search migration.
VXCORE_API VxCoreError vxcore_encryption_migrate_note(VxCoreContextHandle context,
                                                      const char *notebook_id,
                                                      const char *file_path);

// Atomically refuses while any setup, protected operation or key lease is alive.
// On success all master/notebook keys have been released and wiped. Ordinary
// notebooks/buffers are neither visited nor registered by this operation.
VXCORE_API VxCoreError vxcore_encryption_lock_all(VxCoreContextHandle context);

// Explicit UI/protected-candidate query only; NEVER use on ordinary open/save paths.
// Returns {initialized,encryptionInitialized,unlocked,encrypted,vaultId}, plus
// version:1/2 for a selected protected note. v2 initialized describes its valid
// embedded envelope; unlocked requires the exact cached descriptor. The persisted
// legacy encryptionInitialized boolean/null never gates v2. A NULL file_path (or
// selected plaintext note) reports the runtime default first, else an optional valid
// legacy vault. Missing/corrupt/conflicted legacy state alone returns uninitialized.
// Selected v1 remains fail-closed. Read-only: no migration, writes or contents scan.
// Suffix/metadata/header disagreements and notebook identity errors still fail.
// Output is NULL on failure; free success with vxcore_string_free().
VXCORE_API VxCoreError vxcore_encryption_get_status(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *file_path,
                                                    char **out_status_json);

// Transactional body-only protection of an existing managed Markdown, text or MindMap
// note. The caller captures its current body (which may be dirty), freezes all views
// and drains saves/backups before holding maintenance then notebook IO. Unlock/setup/KDF
// must already be complete. Existing QUIESCED plaintext buffers may remain alive;
// close/recreate them only after success. The UUID is preserved; ".vne" is appended.
// source_sha256 is the required lowercase SHA-256 of the original on-disk note,
// checked before conversion. Core selects the editor from the configured FileType.
// body is preserved byte-for-byte. Assets, attachments and unrelated metadata stay
// unchanged; successful protection erases plaintext outgoing metadata.links/index.
// A failure after preparation returns ENCRYPTION_RECOVERY_REQUIRED and blocks further
// notebook mutation/sync until keyless startup recovery completes. Outputs are NULL
// on failure; successful strings are released with vxcore_string_free().
VXCORE_API VxCoreError vxcore_encryption_protect_note(VxCoreContextHandle context,
                                                      const char *notebook_id,
                                                      const char *file_path, const void *body,
                                                      size_t body_size, const char *source_sha256,
                                                      char **out_encrypted_path);

// Transactionally remove body protection from a managed note, preserving its UUID and
// all assets/metadata except the encryption markers. The target is the current path
// minus its final case-insensitive ".vne" suffix; neither it nor its backup may exist.
// The caller MUST explicitly confirm plaintext storage, freeze views and drain saves
// before holding maintenance then notebook IO. Unlock must already be complete; this
// never initializes or removes notebook keys. Quiesced buffers remain alive until success.
// source_sha256 is the required lowercase SHA-256 of the encrypted on-disk source.
// The source is fully authenticated even with an override: NULL body with size 0 uses
// persisted bytes; non-NULL body with size 0 explicitly writes an empty body. NULL with
// nonzero size is invalid. Bytes are preserved exactly. A pending source backup requires
// an explicit authoritative body. Only the confirmed final body is staged privately.
// After durable preparation, failures return ENCRYPTION_RECOVERY_REQUIRED and block
// mutation/sync until keyless startup recovery completes. Output is NULL on failure;
// free the successful normal-note path with vxcore_string_free().
VXCORE_API VxCoreError vxcore_encryption_unprotect_note(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *file_path, const void *body,
                                                        size_t body_size, const char *source_sha256,
                                                        char **out_plaintext_path);

// Same maintenance/IO/key preconditions. Publishes an encrypted note without ever
// creating an empty/plaintext indexed file. name is the original visible filename
// (without ".vne"); editor_type is "markdown", "text" or "mindmap". Returns its new stable UUID.
VXCORE_API VxCoreError vxcore_encryption_create_note(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     const char *parent_path, const char *name,
                                                     const char *editor_type, const void *body,
                                                     size_t body_size, char **out_file_id);

// ============ Read-Only Flag Operations ============
// Set the notebook's read-only flag. This is a per-device runtime flag,
// persisted in NotebookRecord (session state). Read-only notebooks cannot
// be mutated (no file/folder edits, saves, or sync operations).
// Both bundled and raw notebooks support this flag.
VXCORE_API VxCoreError vxcore_notebook_set_read_only(VxCoreContextHandle context,
                                                     const char *notebook_id, bool read_only);

// Get the notebook's read-only flag.
// Returns the current read-only state in out_read_only.
VXCORE_API VxCoreError vxcore_notebook_is_read_only(VxCoreContextHandle context,
                                                    const char *notebook_id, bool *out_read_only);

// ============ Local Trust Operations ============
// Trust defaults to false and is stored only in this device's opened-notebook
// session record, never in notebook config. It survives restarts until the
// notebook is explicitly closed. Generic create/open do not grant trust.
// Both functions require a live notebook and a nonempty ID. Null arguments
// return VXCORE_ERR_NULL_POINTER; an empty ID returns VXCORE_ERR_INVALID_PARAM;
// an unknown ID returns VXCORE_ERR_NOT_FOUND.
// A non-null out_trusted is reset to false before validation.
VXCORE_API VxCoreError vxcore_notebook_is_trusted(VxCoreContextHandle context,
                                                  const char *notebook_id, bool *out_trusted);

// Persist before publishing runtime trust. Save errors leave trust unchanged
// and are returned to the caller. Allowed for read-only notebooks.
VXCORE_API VxCoreError vxcore_notebook_set_trusted(VxCoreContextHandle context,
                                                   const char *notebook_id, bool trusted);

// ============ Recycle Bin Operations (Bundled Notebooks Only) ============
typedef struct VxCoreRecycleBinCleanup VxCoreRecycleBinCleanup;

// Get the path to the recycle bin folder.
// Returns empty string for raw notebooks (not supported).
VXCORE_API VxCoreError vxcore_notebook_get_recycle_bin_path(VxCoreContextHandle context,
                                                            const char *notebook_id,
                                                            char **out_path);

// Empty the recycle bin by deleting all files and folders in it.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks.
VXCORE_API VxCoreError vxcore_notebook_empty_recycle_bin(VxCoreContextHandle context,
                                                         const char *notebook_id);

// Prepare an age-based cleanup without traversing the recycle bin. The returned
// caller-owned handle snapshots all data needed by worker-safe execution.
// cutoff_utc_ms is milliseconds since the Unix epoch and must be non-negative.
// Returns VXCORE_ERR_READ_ONLY before VXCORE_ERR_UNSUPPORTED for read-only raw notebooks.
VXCORE_API VxCoreError vxcore_notebook_prepare_recycle_bin_cleanup(
    VxCoreContextHandle context, const char *notebook_id, int64_t cutoff_utc_ms,
    VxCoreRecycleBinCleanup **out_cleanup);

// Execute a prepared cleanup once. Worker-safe. A second call on the same handle
// returns VXCORE_ERR_INVALID_PARAM. out_removed_count is optional and counts only
// completely removed top-level recycle-bin entries.
VXCORE_API VxCoreError vxcore_recycle_bin_cleanup_execute(VxCoreRecycleBinCleanup *cleanup,
                                                          int *out_removed_count);

// Request lock-free cancellation. Null-safe; execution stops at the next traversal boundary.
VXCORE_API void vxcore_recycle_bin_cleanup_cancel(VxCoreRecycleBinCleanup *cleanup);

// Free a prepared cleanup. Null-safe, but must not race execution. The caller must
// cancel, join, and free before destroying the context used to prepare the handle.
VXCORE_API void vxcore_recycle_bin_cleanup_free(VxCoreRecycleBinCleanup *cleanup);

// ============ Notebook History Operations ============

// Get the file opening history for a notebook.
// Returns a JSON array of history entries, ordered most-recent first.
// Each entry: {"fileId": "<uuid>", "openedUtc": <millis>}
// Returns empty array "[]" if no history exists.
// Caller must free the result with vxcore_string_free().
VXCORE_API VxCoreError vxcore_notebook_history_get(VxCoreContextHandle context,
                                                   const char *notebook_id,
                                                   char **out_history_json);

// Clear all file opening history for a notebook.
VXCORE_API VxCoreError vxcore_notebook_history_clear(VxCoreContextHandle context,
                                                     const char *notebook_id);

// Get file opening history with resolved paths for a notebook.
// Returns a JSON array of history entries with resolved relative paths, most-recent first.
// Each entry: {"fileId": "<uuid>", "openedUtc": <millis>, "relativePath": "<path>", "name":
// "<filename>"} Entries whose fileId no longer resolves (deleted files) are silently filtered out.
// Caller must free the result with vxcore_string_free().
VXCORE_API VxCoreError vxcore_notebook_history_get_resolved(VxCoreContextHandle context,
                                                            const char *notebook_id,
                                                            char **out_history_json);

// ============ Folder Operations ============
VXCORE_API VxCoreError vxcore_folder_create(VxCoreContextHandle context, const char *notebook_id,
                                            const char *parent_path, const char *folder_name,
                                            char **out_folder_id);

VXCORE_API VxCoreError vxcore_folder_create_path(VxCoreContextHandle context,
                                                 const char *notebook_id, const char *folder_path,
                                                 char **out_folder_id);

// List direct children of a folder (files and subfolders)
// folder_path: Path relative to notebook root ("" or "." for root)
// Output JSON: {"files": [...], "folders": [...]}
VXCORE_API VxCoreError vxcore_folder_list_children(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *folder_path,
                                                   char **out_children_json);

// List external (unindexed) nodes in a folder.
// External nodes exist on filesystem but are not tracked in metadata.
// folder_path: Path relative to notebook root ("" or "." for root)
// Output JSON: {"files": [...], "folders": [...]}
// Each entry contains only "name" field (no ID since not indexed).
VXCORE_API VxCoreError vxcore_folder_list_external(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *folder_path,
                                                   char **out_external_json);

// Get an available name for a new node (file or folder) in a folder.
// If new_name is available, out_available_name will be set to new_name.
// If new_name exists, tries new_name_1, new_name_2, etc. until an available name is found.
// For files with extensions, the suffix is inserted before the extension (e.g., file_1.txt).
// folder_path: Path relative to notebook root ("" or "." for root)
// new_name: Desired name for the new node
// out_available_name: Receives the available name (caller must free with vxcore_string_free)
VXCORE_API VxCoreError vxcore_folder_get_available_name(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *folder_path,
                                                        const char *new_name,
                                                        char **out_available_name);

// Atomically rewrite the order of a folder's children (files / subfolders) in
// its vx.json. The submitted JSON has shape:
//   {"folders":["<name1>", ...], "files":["<name1>", ...]}
// Either key is optional; a missing key means "do NOT touch that sub-array".
// When a key IS present, its array MUST be an EXACT permutation of the
// folder's existing children of that kind (no add / remove / rename — use
// the dedicated APIs for those); a mismatch returns
// VXCORE_ERR_PERMUTATION_MISMATCH and leaves disk untouched.
//
// folder_path: Path relative to notebook root ("" or "." for the notebook root).
// ordered_json: JSON object as described above.
//
// Behaviour:
//   - VXCORE_OK on a successful reorder. The folder's vx.json is rewritten
//     once (atomic from the consumer's perspective: a single SaveFolderConfig
//     call), and a `folder.children_reordered` event is emitted on top of
//     the existing `folder.config_changed` umbrella event.
//   - VXCORE_OK on a no-op (every present sub-array already matches the
//     current order exactly). Disk is NOT touched and NO event fires.
//   - VXCORE_ERR_INVALID_PARAM if any argument is NULL or ordered_json is
//     malformed / non-object.
//   - VXCORE_ERR_NOT_FOUND if the notebook or folder cannot be located.
//   - VXCORE_ERR_PERMUTATION_MISMATCH if the submitted list is not an exact
//     permutation of existing children for the present sub-array(s). Disk
//     is NOT touched and NO event fires.
//   - VXCORE_ERR_NOT_IMPLEMENTED for raw notebooks (bundled only today).
//
// Architectural twin: see vxcore_workspace_set_buffer_order (below) for the
// equivalent ordering API in the workspace layer.
VXCORE_API VxCoreError vxcore_folder_set_children_order(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *folder_path,
                                                        const char *ordered_json);

// Resolve the storage roots needed to transplant a bundled folder's content
// plus its parallel metadata subtree (VNote's "Share Folder" bundle).
//
// This is a SYNCHRONOUS, PATH-ONLY query: it performs no filesystem copy and
// no mutation. It exists so consumers never have to reconstruct vxcore's
// internal `vx_notebook/contents/...` layout themselves.
//
// folder_path: path relative to the notebook root, e.g. "Projects/Alpha".
//              Must denote a REAL, INDEXED, NON-ROOT folder.
//
// Outputs (all UTF-8, allocated by vxcore, freed with vxcore_string_free()):
//   out_notebook_root  absolute notebook root folder
//   out_content_root   absolute physical directory of the selected folder
//   out_metadata_root  absolute directory CONTAINING the selected folder's
//                      vx.json and its descendant metadata directories
//                      (i.e. <root>/vx_notebook/contents/<folder_path>),
//                      NOT the vx.json file itself
//
// All three outputs are initialized to NULL before any validation and are
// assigned only after every check succeeds.
//
// Indexing is proven by walking EVERY path component from the notebook root:
// each parent's vx.json must list the next component exactly once in
// "folders", the child's own vx.json must exist, parse, and carry a matching
// "name", and the child's physical directory must exist. An orphan
// physical/metadata subtree whose ancestor edges are missing is REJECTED.
//
// Errors:
//   VXCORE_ERR_INVALID_PARAM   null argument, or a root / absolute / empty /
//                              "." / ".." / escaping folder_path
//   VXCORE_ERR_UNSUPPORTED     raw (non-bundled) notebook
//   VXCORE_ERR_NOT_FOUND       notebook not found, or a path component is not
//                              indexed by its parent, or its vx.json is absent
//   VXCORE_ERR_JSON_PARSE      a vx.json along the path is malformed
//   VXCORE_ERR_INVALID_STATE   a vx.json's "name" does not match its path
//                              component (corrupt metadata)
//   VXCORE_ERR_NODE_NOT_EXISTS the physical directory is missing on disk
VXCORE_API VxCoreError vxcore_folder_get_share_paths(
    VxCoreContextHandle context, const char *notebook_id, const char *folder_path,
    char **out_notebook_root, char **out_content_root, char **out_metadata_root);

// Resolve the storage roots needed to ATTACH an imported folder bundle as a new
// child of an existing bundled folder. The mirror image of
// vxcore_folder_get_share_paths, with two deliberate differences:
//   - the notebook ROOT is a valid destination (empty or "." folder_path),
//   - the outputs describe the DESTINATION CONTAINER, not a selected folder.
//
// Like the share variant this is a SYNCHRONOUS, PATH-ONLY query performing no
// copy and no mutation, and it proves full index reachability by walking every
// path component from the notebook root.
//
// dest_folder_path: path relative to the notebook root, e.g. "Projects".
//                   Empty or "." denotes the notebook root.
//
// Outputs (all UTF-8, allocated by vxcore, freed with vxcore_string_free()):
//   out_notebook_root  absolute notebook root folder
//   out_content_root   absolute physical directory that will CONTAIN the
//                      imported folder
//   out_metadata_root  absolute metadata directory that will CONTAIN the
//                      imported folder's metadata directory
//                      (i.e. <root>/vx_notebook/contents/<dest_folder_path>)
//
// All three outputs are initialized to NULL before any validation and are
// assigned only after every check succeeds.
//
// Errors:
//   VXCORE_ERR_INVALID_PARAM   null argument, or an absolute / "." / ".."
//                              containing / escaping dest_folder_path
//   VXCORE_ERR_UNSUPPORTED     raw (non-bundled) notebook
//   VXCORE_ERR_READ_ONLY       read-only notebook
//   VXCORE_ERR_NOT_FOUND       notebook not found, or a path component is not
//                              indexed by its parent, or its vx.json is absent
//   VXCORE_ERR_JSON_PARSE      a vx.json along the path is malformed
//   VXCORE_ERR_INVALID_STATE   a vx.json's "name" does not match its path
//                              component (corrupt metadata)
//   VXCORE_ERR_NODE_NOT_EXISTS the physical directory is missing on disk
VXCORE_API VxCoreError vxcore_folder_get_import_paths(
    VxCoreContextHandle context, const char *notebook_id, const char *dest_folder_path,
    char **out_notebook_root, char **out_content_root, char **out_metadata_root);

// Collect EVERY node id reachable in a bundled notebook by walking the
// on-disk metadata tree (<root>/vx_notebook/contents/**/vx.json), starting at
// the root folder's own vx.json.
//
// This is the AUTHORITATIVE id oracle. It deliberately NEVER consults SQLite:
// bundled notebooks populate the metadata store lazily, so the store is an
// incomplete index and cannot prove the absence of an id. Bundle import uses
// this to reject an id collision before writing anything.
//
// Folder ids and file ids are returned in ONE namespace, because a collision
// across kinds is just as fatal as one within a kind. The ROOT folder's id is
// included.
//
// out_ids_json: JSON array of id strings, allocated by vxcore, freed with
//               vxcore_string_free().
//
// Errors:
//   VXCORE_ERR_INVALID_PARAM   null argument
//   VXCORE_ERR_UNSUPPORTED     raw (non-bundled) notebook
//   VXCORE_ERR_NOT_FOUND       notebook not found, or the root vx.json is absent
//   VXCORE_ERR_JSON_PARSE      a vx.json in the tree is malformed
VXCORE_API VxCoreError vxcore_notebook_collect_node_ids(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        char **out_ids_json);

// Attach a STAGED imported folder bundle to its destination parent.
//
// @staging_dir is an ordinary immediate child of this notebook's
// vx_notebook/vx_import directory, on the same filesystem, prepared by the caller
// (VNote's FolderBundleImporter) with exactly two initial children:
//   content/   the physical folder tree to publish as <dest>/<name>
//   metadata/  the parallel metadata tree (vx.json files) to publish as
//              <root>/vx_notebook/contents/<dest_folder_path>/<name>
// The metadata tree's top-level vx.json MUST already carry its final "name"
// (equal to @name) and every id in the subtree MUST be final.
//
// Preconditions the caller establishes while holding its notebook I/O lock:
//   - no id in the staged subtree collides with an existing notebook id
//     (verify with vxcore_notebook_collect_node_ids). This call RE-VERIFIES it
//     itself — the caller's check happens before the lock is re-acquired, and
//     the store cannot detect a cross-kind collision because `uuid UNIQUE` is
//     per-table,
//   - @name is not already listed by the destination parent nor present on
//     disk under either destination.
//
// This call performs the whole COMMIT, journaled for crash recovery under
// <root>/vx_notebook/vx_import/<uuid>/journal.json:
//   1. write the journal,
//   2. rename staged content into place,
//   3. rename staged metadata into place,
//   4. INSERT-ONLY metadata-store transaction (never INSERT OR REPLACE, so a
//      surviving collision fails instead of silently replacing a row and
//      cascade-deleting its associations), including attachments,
//   5. ATOMICALLY replace the destination parent's vx.json with @name added to
//      its "folders" array — THIS IS THE COMMIT POINT,
//   6. invalidate caches, emit ONE `folder.created` for the attached folder,
//      delete the journal.
// Failures are not proof of rollback: a parent replacement/flush error may follow
// publication. Recovery proves the actual parent/cohort state before cleanup;
// unresolved ownership/IO failures retain the journal instead of deleting data.
// The caller must reconcile before retrying or acknowledging a partial outcome.
//
// Descendant creation events are NOT replayed; exactly one `folder.created`
// fires, for the imported root.
//
// out_folder_id: id of the attached top-level folder, read back from its
//                vx.json. Allocated by vxcore, freed with vxcore_string_free().
//
// Errors:
//   VXCORE_ERR_INVALID_PARAM   null argument or an unsafe @name
//   VXCORE_ERR_UNSUPPORTED     raw (non-bundled) notebook
//   VXCORE_ERR_READ_ONLY       read-only notebook
//   VXCORE_ERR_NOT_FOUND       notebook, destination, or staged subtree absent
//   VXCORE_ERR_ALREADY_EXISTS  @name already listed by the parent or present on
//                              disk, or an id in the subtree already exists
//   VXCORE_ERR_JSON_PARSE      a vx.json in the staged subtree is malformed
//   VXCORE_ERR_DATABASE        the store transaction failed
//   VXCORE_ERR_IO              a rename or the parent vx.json replace failed
VXCORE_API VxCoreError vxcore_folder_attach_imported(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     const char *dest_folder_path, const char *name,
                                                     const char *staging_dir, char **out_folder_id);

// Replay or roll back any incomplete folder-import journals left by a crash.
//
// Called automatically on bundled notebook open; safe to call again. Recovery
// repairs affected derived-store rows itself; it must not assume open rebuilds them.
// A notebook without journals is a no-op returning VXCORE_OK.
//
// New bounded schema-2 journals retain binary parent images and directory identities.
// Exact legacy journals are validated before acting. A phase string alone never
// authorizes deleting a visible cohort or restoring old parent bytes.
// Committed proof: a durable committed receipt, or matching owned published roots
// and cohort identity with the after-image/current parent membership/authoritatively
// reachable root ID after rename or edit. Preserve live data and clean only staging.
// Rollback: parent binary bytes still equal the before-image and every target is
// absent or positively owned. Remove only those targets and their inserted store
// rows; never overwrite a newer parent. Unreadable/foreign/ambiguous state is retained
// with an error. Incomplete uncommitted cleanup is an error with the journal retained.
// Proven-committed cleanup failure is safe residue for a later open, not a reason to
// make a healthy notebook unopenable. Later legitimate deletion is not replayed.
//
// out_recovered_count: optional; receives the number of journals processed.
//
// Errors:
//   VXCORE_ERR_INVALID_PARAM   null argument
//   VXCORE_ERR_UNSUPPORTED     raw (non-bundled) notebook
//   VXCORE_ERR_NOT_FOUND       notebook not found
VXCORE_API VxCoreError vxcore_notebook_recover_imports(VxCoreContextHandle context,
                                                       const char *notebook_id,
                                                       int *out_recovered_count);

// ============ File Operations ============
VXCORE_API VxCoreError vxcore_file_create(VxCoreContextHandle context, const char *notebook_id,
                                          const char *folder_path, const char *file_name,
                                          char **out_file_id);

// Import an external file into a notebook folder.
// The file is copied (not moved) to the notebook.
// If a file with the same name exists, a unique name is generated (e.g., file_1.txt).
// out_file_id: receives the ID of the imported file (caller must free with vxcore_string_free)
VXCORE_API VxCoreError vxcore_file_import(VxCoreContextHandle context, const char *notebook_id,
                                          const char *folder_path, const char *external_file_path,
                                          char **out_file_id);

// Import an external folder into a notebook folder recursively.
// The folder and all its contents are copied (not moved) to the notebook.
// All files and subfolders are indexed into the notebook's metadata system.
// If a folder with the same name exists, a unique name is generated (e.g., folder_1).
// out_folder_id: receives the ID of the imported root folder (caller must free with
// vxcore_string_free) external_folder_path: must be an absolute path to a folder outside the
// notebook root suffix_allowlist: semicolon-separated list of file extensions to import (e.g.,
// "txt;md;json"),
//                   or NULL/empty to import all files
VXCORE_API VxCoreError vxcore_folder_import(VxCoreContextHandle context, const char *notebook_id,
                                            const char *dest_folder_path,
                                            const char *external_folder_path,
                                            const char *suffix_allowlist, char **out_folder_id);

// Index an explicit batch of existing immediate children of a bundled folder.
// names_json: UTF-8 JSON array of basenames, <=8 MiB and <=10000 names.
// No bodies are copied, decoded, renamed or rewritten. All names/types/collisions
// are validated before one atomic parent-config publication. Empty input is a no-op.
// Core generates IDs only for the requested unindexed children. Existing IDs and
// unrelated metadata are preserved. No recursive/hidden/suffix filtering occurs.
// This is a private-construction primitive, NOT a multi-folder import transaction:
// errors may follow parent publication/store work. Query actual metadata before
// retrying; final cohort publication uses vxcore_folder_attach_imported.
// READ_ONLY precedes UNSUPPORTED for read-only raw notebooks.
VXCORE_API VxCoreError vxcore_folder_index_children(VxCoreContextHandle context,
                                                    const char *notebook_id,
                                                    const char *parent_path,
                                                    const char *names_json);

// Replace a bundled file's tags with tags_json (an array of names). New names must have
// notebook definitions; existing undefined assignments may be preserved or explicitly removed.
// Once removed, an undefined name cannot be assigned again until its definition exists.
VXCORE_API VxCoreError vxcore_file_update_tags(VxCoreContextHandle context, const char *notebook_id,
                                               const char *file_path, const char *tags_json);

// Update the list of attachments for a file node (bundled notebooks).
// attachments_json: JSON array of basenames, e.g. ["doc.pdf", "data.zip"].
// Legacy relative paths are normalized to basenames; duplicates are collapsed.
// Historical ../.../<this-note-id>/name paths from external assets folders are supported.
// Unrecognized rooted or traversal paths return VXCORE_ERR_INVALID_PARAM.
// Metadata only: no files are copied or removed.
VXCORE_API VxCoreError vxcore_file_update_attachments(VxCoreContextHandle context,
                                                      const char *notebook_id,
                                                      const char *file_path,
                                                      const char *attachments_json);

// Add a single attachment to a file node (bundled notebooks).
// Idempotent: if attachment already exists in the file's list, returns
// VXCORE_OK without modifying the file's metadata or emitting an event.
// attachment: basename, e.g. "doc.pdf"; legacy relative paths are normalized.
// Unrecognized rooted or traversal paths return VXCORE_ERR_INVALID_PARAM.
// Metadata only: no file is copied.
VXCORE_API VxCoreError vxcore_file_add_attachment(VxCoreContextHandle context,
                                                  const char *notebook_id, const char *file_path,
                                                  const char *attachment);

// Remove a single attachment from a file node (bundled notebooks).
// Idempotent: if attachment is not present in the file's list, returns
// VXCORE_OK without modifying the file's metadata or emitting an event.
// attachment: basename to remove; legacy relative paths are normalized.
// Unrecognized rooted or traversal paths return VXCORE_ERR_INVALID_PARAM.
// Metadata only: the physical file is not removed.
VXCORE_API VxCoreError vxcore_file_delete_attachment(VxCoreContextHandle context,
                                                     const char *notebook_id, const char *file_path,
                                                     const char *attachment);

VXCORE_API VxCoreError vxcore_file_tag(VxCoreContextHandle context, const char *notebook_id,
                                       const char *file_path, const char *tag_name);

VXCORE_API VxCoreError vxcore_file_untag(VxCoreContextHandle context, const char *notebook_id,
                                         const char *file_path, const char *tag_name);

// Peek at the first N bytes of a file's content.
// file_path: Path relative to notebook root
// max_bytes: Maximum number of bytes to read
// out_content: receives the content (caller must free with vxcore_string_free)
// Returns VXCORE_ERR_NOT_FOUND if file doesn't exist.
VXCORE_API VxCoreError vxcore_file_peek(VxCoreContextHandle context, const char *notebook_id,
                                        const char *file_path, size_t max_bytes,
                                        char **out_content);

// ============ Node Operations (Unified File/Folder API) ============
// These APIs work with both files and folders using the same (notebook_id, node_path) pair.
// The returned JSON includes a "type" field ("file" or "folder") for caller identification.

// Opaque, context-owned, single-use cross-notebook transfer snapshot.
typedef struct VxCoreNodeTransfer_ *VxCoreNodeTransferHandle;

// Called synchronously on the thread executing vxcore_node_transfer_prepare().
// Return non-zero to cancel. phase and userdata are valid only during the call.
// Commit/finalize never invoke this callback, allowing consumers to hold their
// non-recursive notebook IO gates during those mutation-only calls.
typedef int (*VxCoreNodeTransferProgressCallback)(const char *phase, uint64_t completed_bytes,
                                                  uint64_t total_bytes, void *userdata);

// Stages and verifies one indexed bundled file/folder without publishing it.
// Source and destination must be different, currently open bundled notebooks.
// Copy may read a read-only source; Move requires both notebooks writable.
// options_json schema:
//   {"operation":"copy|move","conflictPolicy":"rename",
//    "timestampPolicy":"reset|preserve","createMissingTags":true,
//    "preserveRelativeLinks":true}
// On success, the handle remains valid until exactly one commit or free call,
// or until context destruction discards it and its private staging tree.
VXCORE_API VxCoreError vxcore_node_transfer_prepare(
    VxCoreContextHandle context, const char *source_notebook_id, const char *source_relative_path,
    const char *destination_notebook_id, const char *destination_folder_path,
    const char *options_json, VxCoreNodeTransferProgressCallback progress_callback, void *userdata,
    VxCoreNodeTransferHandle *out_transfer);

// Prepare an independent rekeyed copy from a portable encrypted folder bundle.
// Source password is exact UTF-8 and borrowed only for this call; caller wipes it.
// Runs KDF outside notebook IO gates. Destination must already be initialized and
// unlocked. Commit/free/event ownership is identical to node_transfer_prepare.
VXCORE_API VxCoreError vxcore_node_transfer_prepare_encrypted_bundle(
    VxCoreContextHandle context, const char *bundle_root, const char *folder_name,
    const char *destination_notebook_id, const char *destination_folder_path, const void *password,
    size_t password_size, VxCoreNodeTransferHandle *out_transfer);

// Normalize managed asset links in an owned plaintext export staging file.
// Uses the built-in file-type parser; ciphertext/magic is rejected, never decoded.
VXCORE_API VxCoreError vxcore_rewrite_plaintext_asset_links(const char *staged_file_path,
                                                            const char *old_assets_path,
                                                            const char *new_assets_path);

// Publishes a prepared destination atomically and optionally removes the
// source for Move. Callback-free: mutation events are retained in a
// context-owned one-shot batch named by result.eventBatchId. The handle is
// consumed on every call.
// out_result_json must be freed with vxcore_string_free(). A successful Move
// whose source-removal rollback is proven byte-identical returns VXCORE_OK with
// status "copiedSourceRetained" and a resumeToken. If source state is uncertain,
// status "moveRecoveryRequired" carries the durable destination identity and the
// same finalize-only token; callers must never retry import. Once destination
// publication commits, exceptions return the separately preallocated
// moveRecoveryRequired durable fact; a non-NULL internal output is never treated
// as proof that the source was retained. Allocation/serialization failures before
// that point publish nothing. Final filesystem publication is atomic no-replace.
VXCORE_API VxCoreError vxcore_node_transfer_commit(VxCoreContextHandle context,
                                                   VxCoreNodeTransferHandle transfer,
                                                   char **out_result_json);

// Retrieves durable pending-move intent without finalizing or opening a notebook.
// Empty object means no pending move. Free JSON with vxcore_string_free().
VXCORE_API VxCoreError vxcore_node_transfer_get_pending(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *node_id,
                                                        char **out_resume_token_json);

// Dispatches one commit/finalize event batch synchronously, in mutation order,
// then consumes it. Call only after releasing notebook IO gates. Subscribers
// run on the calling thread and may re-enter vxcore. Returns NOT_FOUND if the
// batch was already dispatched or does not belong to this context.
VXCORE_API VxCoreError vxcore_node_transfer_dispatch_events(VxCoreContextHandle context,
                                                            const char *event_batch_id);

// Discards an uncommitted snapshot and its private staging tree. No-op for
// NULL. The handle becomes invalid immediately.
VXCORE_API void vxcore_node_transfer_free(VxCoreContextHandle context,
                                          VxCoreNodeTransferHandle transfer);

// Revalidates the already-published destination and exact source fingerprint,
// then retries source removal only. It never creates another destination.
// Callback-free; resume_token_json is the object returned by commit. Successful
// The token is bound to the source recovery journal, so finalization also
// converges after open-time recovery completed deletion. Successful source
// deletion returns an eventBatchId that is dispatched through
// vxcore_node_transfer_dispatch_events().
VXCORE_API VxCoreError vxcore_node_finalize_transfer_move(VxCoreContextHandle context,
                                                          const char *resume_token_json,
                                                          char **out_result_json);

// Get node config (unified version of folder_get_config and file_get_info)
VXCORE_API VxCoreError vxcore_node_get_config(VxCoreContextHandle context, const char *notebook_id,
                                              const char *node_path, char **out_config_json);

// Query the current saved file length in bytes, not allocated disk space or
// unsaved buffer content. Encrypted files include their on-disk envelope.
// Does not read file contents, query metadata, or cache the result. Separate
// from get_config so ordinary metadata queries gain no size-related disk IO.
// file_path is UTF-8, relative to an open notebook; rooted/escaping paths are
// invalid. Filesystem symlinks are followed; metadata indexing is not required.
// *out_size is zero on failure (when non-NULL). Returns INVALID_PARAM for null
// arguments or invalid paths, NOT_FOUND for a missing notebook/file,
// PERMISSION_DENIED for access errors, and IO for non-regular files/other IO errors.
VXCORE_API VxCoreError vxcore_node_get_file_size(VxCoreContextHandle context,
                                                 const char *notebook_id, const char *file_path,
                                                 uint64_t *out_size);

// Delete node (file or folder)
VXCORE_API VxCoreError vxcore_node_delete(VxCoreContextHandle context, const char *notebook_id,
                                          const char *node_path);

// Strictly recycle one indexed ordinary file. Unlike node_delete, this never
// falls back to permanent deletion. Raw backends, folders, protected notes and
// cross-filesystem recycle destinations are unsupported. Read-only wins first.
// node_path must be a normalized notebook-relative path with no links/reparse points.
// Both output pointers are required and initialized false (also on invalid input).
// OK means the body, folder metadata and metadata store committed: trashed=true.
// On failure trashed=false; recovery_required=true means a partial mutation needs
// reconciliation. Recoverable bytes and the original identity remain in the source
// or a recycle directory containing the note and vx_trash.json. Never blindly retry
// a recovery-required result. Attachments/assets are left at their existing paths.
// Caller owns editor/save quiescence, identity guards and exclusive notebook IO;
// events are synchronous, so consumers must not reenter a mutation from callbacks.
VXCORE_API VxCoreError vxcore_node_trash(VxCoreContextHandle context, const char *notebook_id,
                                         const char *node_path, bool *out_trashed,
                                         bool *out_recovery_required);

// Rename node (file or folder)
VXCORE_API VxCoreError vxcore_node_rename(VxCoreContextHandle context, const char *notebook_id,
                                          const char *node_path, const char *new_name);

// Move node to a different parent folder
VXCORE_API VxCoreError vxcore_node_move(VxCoreContextHandle context, const char *notebook_id,
                                        const char *src_path, const char *dest_parent_path);

// Guarded owner moves do not implicitly relocate unrelated relative-linked files.
VXCORE_API VxCoreError vxcore_node_move_managed(VxCoreContextHandle context,
                                                const char *notebook_id, const char *src_path,
                                                const char *dest_parent_path);

// Copy node to a different parent folder with optional new name
VXCORE_API VxCoreError vxcore_node_copy(VxCoreContextHandle context, const char *notebook_id,
                                        const char *src_path, const char *dest_parent_path,
                                        const char *new_name, char **out_node_id);

// Get node metadata
VXCORE_API VxCoreError vxcore_node_get_metadata(VxCoreContextHandle context,
                                                const char *notebook_id, const char *node_path,
                                                char **out_metadata_json);

// Update node metadata
VXCORE_API VxCoreError vxcore_node_update_metadata(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *node_path,
                                                   const char *metadata_json);

// Update timestamps on a node (file or folder).
// Timestamps are millisecond epoch values stored in vx.json metadata.
// If created_utc <= 0, the existing created_utc is preserved.
// If modified_utc <= 0, the existing modified_utc is preserved.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (no vx.json metadata).
VXCORE_API VxCoreError vxcore_node_update_timestamps(VxCoreContextHandle context,
                                                     const char *notebook_id, const char *node_path,
                                                     int64_t created_utc, int64_t modified_utc);

// Index a filesystem node (file or folder) into the metadata store.
// The node must exist on filesystem but not be tracked in metadata.
// node_path: Path relative to notebook root (e.g., "folder/file.md")
// Returns VXCORE_ERR_NOT_FOUND if node doesn't exist on filesystem.
// Returns VXCORE_ERR_ALREADY_EXISTS if node is already indexed.
VXCORE_API VxCoreError vxcore_node_index(VxCoreContextHandle context, const char *notebook_id,
                                         const char *node_path);

// Remove a node (file or folder) from the metadata index.
// The filesystem is NOT modified - only metadata is removed.
// node_path: Path relative to notebook root (e.g., "folder/file.md")
// Returns VXCORE_ERR_NOT_FOUND if node is not in metadata.
VXCORE_API VxCoreError vxcore_node_unindex(VxCoreContextHandle context, const char *notebook_id,
                                           const char *node_path);

// Get relative path of a node (file or folder) by its ID.
// node_id: The UUID of the node
// out_path: receives the relative path (caller must free with vxcore_string_free)
// Returns VXCORE_ERR_NOT_FOUND if node is not found in metadata.
VXCORE_API VxCoreError vxcore_node_get_path_by_id(VxCoreContextHandle context,
                                                  const char *notebook_id, const char *node_id,
                                                  char **out_path);

// Resolve a node UUID to its containing notebook across all open bundled and raw notebooks.
// node_id: The UUID of the node (file or folder)
// out_notebook_id: receives the notebook ID (caller must free with vxcore_string_free)
// out_relative_path: receives the relative path within notebook (caller must free with
// vxcore_string_free); a raw notebook's root folder has an empty relative path.
// Outputs are cleared before resolution. Returns VXCORE_ERR_NOT_FOUND if no available node matches;
// VXCORE_ERR_INVALID_STATE for ambiguous UUIDs or unresolved bundled move/recovery state.
VXCORE_API VxCoreError vxcore_node_resolve_by_id(VxCoreContextHandle context, const char *node_id,
                                                 char **out_notebook_id, char **out_relative_path);

// ============ File Type Operations ============

// Returns JSON array of all file types.
// Caller must free the returned string with vxcore_string_free().
VXCORE_API VxCoreError vxcore_filetype_list(VxCoreContextHandle context, char **out_json);

// Get file type by suffix (case-insensitive).
// Returns Others type if suffix not found.
// Caller must free the returned string with vxcore_string_free().
VXCORE_API VxCoreError vxcore_filetype_get_by_suffix(VxCoreContextHandle context,
                                                     const char *suffix, char **out_json);

// Get file type by exact name match.
// Returns VXCORE_ERR_NOT_FOUND if name not found.
// Caller must free the returned string with vxcore_string_free().
VXCORE_API VxCoreError vxcore_filetype_get_by_name(VxCoreContextHandle context, const char *name,
                                                   char **out_json);

// Set the entire file types configuration.
// Replaces all file types with the provided JSON array.
// filetype_json: JSON array of file type objects, each with:
//   - "name" (string, required, must be unique)
//   - "suffixes" (array of strings)
//   - "isNewable" (boolean)
//   - "displayName" (string)
//   - "metadata" (object, optional)
// Returns VXCORE_ERR_JSON_PARSE if JSON is invalid.
// Returns VXCORE_ERR_INVALID_PARAM if validation fails (empty name, duplicate names).
VXCORE_API VxCoreError vxcore_filetype_set(VxCoreContextHandle context, const char *filetype_json);

// ============ Tag Operations ============

VXCORE_API VxCoreError vxcore_tag_create(VxCoreContextHandle context, const char *notebook_id,
                                         const char *tag_name);

// Create all exact root names in a nonempty JSON string array in one config write.
// Reject empty names, embedded NULs, duplicates and already configured names.
VXCORE_API VxCoreError vxcore_tag_create_many(VxCoreContextHandle context, const char *notebook_id,
                                              const char *tags_json);

VXCORE_API VxCoreError vxcore_tag_create_path(VxCoreContextHandle context, const char *notebook_id,
                                              const char *tag_path);

VXCORE_API VxCoreError vxcore_tag_delete(VxCoreContextHandle context, const char *notebook_id,
                                         const char *tag_name);

// Owner-only checked bundled assignment. With both file_path and file_id null,
// add=1 creates a definition and add=0 deletes the subtree. Busy paths and IDs
// are a JSON string array. MUTATION_RECOVERY_REQUIRED includes committed
// changes whose metadata index could not be refreshed.
VXCORE_API VxCoreError vxcore_tag_edit_checked(VxCoreContextHandle context, const char *notebook_id,
                                               const char *tag_name, const char *file_path,
                                               const char *file_id, int add,
                                               const char *busy_paths_json);

VXCORE_API VxCoreError vxcore_tag_list(VxCoreContextHandle context, const char *notebook_id,
                                       char **out_tags_json);

VXCORE_API VxCoreError vxcore_tag_move(VxCoreContextHandle context, const char *notebook_id,
                                       const char *tag_name, const char *parent_tag);

// Find files by tags using efficient database lookup.
// tags_json: JSON array of tag name strings (e.g., ["important", "todo"])
// op: "AND" to match files with ALL tags, "OR" to match files with ANY tag
// out_results_json: receives JSON with results:
//   {"matchCount": N, "matches": [{"filePath": "...", "fileName": "...", "tags": ["...", ...]},
//   ...]}
// Caller must free out_results_json with vxcore_string_free().
VXCORE_API VxCoreError vxcore_tag_find_files(VxCoreContextHandle context, const char *notebook_id,
                                             const char *tags_json, const char *op,
                                             char **out_results_json);

// Count files per tag using efficient database lookup.
// out_results_json: receives JSON array of {tag, count} objects:
//   [{"tag": "important", "count": 5}, {"tag": "todo", "count": 3}, ...]
// Caller must free out_results_json with vxcore_string_free().
VXCORE_API VxCoreError vxcore_tag_count_files_by_tag(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     char **out_results_json);

VXCORE_API VxCoreError vxcore_search_files(VxCoreContextHandle context, const char *notebook_id,
                                           const char *query_json, const char *input_files_json,
                                           char **out_results_json);

// All content search APIs use the built-in engine, with one-based line numbers and
// zero-based, end-exclusive UTF-16 columns; lineText is UTF-8.
// Content query_json optionally accepts "firstMatchPerFile": true (default false).
// It returns only the first qualifying occurrence in each file after applying ordinary
// options and line exclusions, and stops before allocating another occurrence's lineText.
// This avoids repeated-match quadratic allocation; it is not a file-size cap or filesystem
// snapshot. Applies to all JSON and typed content search APIs; omitted/false preserves
// ordinary multiple-match results and maxResults behavior.
VXCORE_API VxCoreError vxcore_search_content(VxCoreContextHandle context, const char *notebook_id,
                                             const char *query_json, const char *input_files_json,
                                             char **out_results_json);

// Per-chunk callback for streaming content search. See vxcore_search_content_streaming below
// for the full contract (batch_index/total_batches semantics, batch_json shape and lifetime,
// concurrency and re-entrancy rules).
typedef void (*VxCoreSearchBatchCallback)(int batch_index, int total_batches,
                                          const char *batch_json, void *userdata);

// Extended content search with cooperative cancellation support.
// cancel_flag: Pointer to a volatile int that the caller can set to non-zero from another thread
//   to request early cancellation. If NULL, no cancellation support (behaves like
//   vxcore_search_content). Returns VXCORE_ERR_CANCELLED if cancellation was triggered.
// Caller must free out_results_json with vxcore_string_free().
VXCORE_API VxCoreError vxcore_search_content_ex(VxCoreContextHandle context,
                                                const char *notebook_id, const char *query_json,
                                                const char *input_files_json,
                                                volatile int *cancel_flag, char **out_results_json);

// Streaming content search: delivers matches to the consumer in file-chunk batches via a
// callback, instead of one monolithic aggregated blob. This is the underlying primitive;
// vxcore_search_content / vxcore_search_content_ex are thin accumulating wrappers over it.
//
// Callback contract (mirrors VxCoreLogCallback lifetime rules):
//   batch_index:   the chunk's position in input-file order (chunk 0 == files[0..batch_size)).
//                  Carried explicitly because chunks may complete out of order across drain
//                  threads; identity is the index, NOT arrival order.
//   total_batches: ceil(fileCount / effectiveBatchSize), computed up front. Zero-file search
//                  yields total_batches == 0 with no callbacks.
//   batch_json:    a JSON object in the existing content-search shape, scoped to that chunk's
//                  files: {"matchCount":N,"truncated":false,"matches":[{path,id,matchCount,
//                  matches:[{lineNumber,columnStart,columnEnd,lineText}]}]}. "truncated" is
//                  ALWAYS false — the streaming primitive owns no result cap; it emits every
//                  match selected by the query (at most one per file with firstMatchPerFile).
//                  The pointer is valid ONLY for the callback's duration; copy/parse
//                  before returning.
//   userdata:      opaque pointer supplied by the caller; valid for the call's duration.
//
// The callback is fired EXACTLY ONCE per chunk, including zero-match chunks (empty matches
// array). It MAY fire concurrently from multiple drain threads; vxcore does NOT serialize
// callbacks. The callback MUST be thread-safe and MUST NOT re-enter vxcore synchronously.
//
// batch_size: number of files per chunk. 0 selects an internal default
//   (kDefaultSearchChunkSize). fileCount <= effectiveBatchSize runs as a single inline chunk.
// cancel_flag: optional pointer to a volatile int; setting it non-zero from another thread
//   requests early cancellation (drain halts, remaining chunks skipped). Returns
//   VXCORE_ERR_CANCELLED if cancellation was observed. NULL disables cancellation.
//
// The call blocks on the invoking thread (help-draining the "vxcore.search" work queue) and
// returns when the scan completes.
VXCORE_API VxCoreError vxcore_search_content_streaming(VxCoreContextHandle context,
                                                       const char *notebook_id,
                                                       const char *query_json,
                                                       const char *input_files_json, int batch_size,
                                                       VxCoreSearchBatchCallback batch_cb,
                                                       void *userdata, volatile int *cancel_flag);

VXCORE_API VxCoreError vxcore_search_by_tags(VxCoreContextHandle context, const char *notebook_id,
                                             const char *query_json, const char *input_files_json,
                                             char **out_results_json);

// Resolve an absolute path to its containing notebook.
// out_notebook_id: receives the notebook ID (caller must free with vxcore_string_free)
// out_relative_path: receives the relative path within notebook (caller must free with
// vxcore_string_free) Returns VXCORE_ERR_NOT_FOUND if path is not within any open notebook.
VXCORE_API VxCoreError vxcore_path_resolve(VxCoreContextHandle context, const char *absolute_path,
                                           char **out_notebook_id, char **out_relative_path);

// Build an absolute path from a notebook ID and a relative path within that notebook.
// notebook_id: ID of an open notebook.
// relative_path: Path relative to notebook root (e.g., "folder/file.pdf").
// out_absolute_path: receives the absolute path (caller must free with vxcore_string_free).
// Returns VXCORE_ERR_NOT_FOUND if the notebook is not open.
VXCORE_API VxCoreError vxcore_path_build_absolute(VxCoreContextHandle context,
                                                  const char *notebook_id,
                                                  const char *relative_path,
                                                  char **out_absolute_path);

// ============ Workspace Operations ============

// Create a new workspace with the given name.
// Returns the workspace ID in out_id (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_workspace_create(VxCoreContextHandle context, const char *name,
                                               char **out_id);

// Create a transient, editable preview workspace with immutable isPreview=true.
// Runtime get/list include it and its buffers. Sessions omit the workspace and
// buffers owned only by previews; buffers shared with ordinary workspaces remain.
// Returns the workspace ID in out_id (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_workspace_create_preview(VxCoreContextHandle context,
                                                       const char *name, char **out_id);

// Delete a workspace by ID.
// If this is the current workspace, the current workspace is set to another workspace.
VXCORE_API VxCoreError vxcore_workspace_delete(VxCoreContextHandle context, const char *id);

// Get workspace configuration by ID.
// Returns JSON representation (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_workspace_get(VxCoreContextHandle context, const char *id,
                                            char **out_json);

// List all workspaces.
// Returns JSON array of WorkspaceRecord objects (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_workspace_list(VxCoreContextHandle context, char **out_json);

// Rename a workspace.
VXCORE_API VxCoreError vxcore_workspace_rename(VxCoreContextHandle context, const char *id,
                                               const char *name);

// Get the current workspace ID.
// Returns empty string if no current workspace (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_workspace_get_current(VxCoreContextHandle context, char **out_id);

// Set the current workspace by ID.
VXCORE_API VxCoreError vxcore_workspace_set_current(VxCoreContextHandle context, const char *id);

// Add a buffer to a workspace.
// Returns VXCORE_ERR_ALREADY_EXISTS if buffer is already in the workspace.
VXCORE_API VxCoreError vxcore_workspace_add_buffer(VxCoreContextHandle context,
                                                   const char *workspace_id, const char *buffer_id);

// Remove a buffer from a workspace.
VXCORE_API VxCoreError vxcore_workspace_remove_buffer(VxCoreContextHandle context,
                                                      const char *workspace_id,
                                                      const char *buffer_id);

// Set the current buffer in a workspace.
// Pass NULL or empty string to clear the current buffer.
VXCORE_API VxCoreError vxcore_workspace_set_current_buffer(VxCoreContextHandle context,
                                                           const char *workspace_id,
                                                           const char *buffer_id);

// Set the buffer order in a workspace.
// buffer_ids_json: JSON array of buffer ID strings defining the new order.
// Only buffers already in the workspace are kept; unknown IDs are ignored.
// See vxcore_folder_set_children_order for the equivalent ordering API in
// the folder layer (file / subfolder reorder via JSON-string permutation).
VXCORE_API VxCoreError vxcore_workspace_set_buffer_order(VxCoreContextHandle context,
                                                         const char *workspace_id,
                                                         const char *buffer_ids_json);

// Set workspace metadata (arbitrary JSON object).
// metadata_json: JSON object string to replace the workspace's metadata field.
VXCORE_API VxCoreError vxcore_workspace_set_metadata(VxCoreContextHandle context,
                                                     const char *workspace_id,
                                                     const char *metadata_json);

// Get per-buffer metadata within a workspace.
// Returns JSON object string (caller frees with vxcore_string_free).
// Returns empty object "{}" if buffer has no metadata.
VXCORE_API VxCoreError vxcore_workspace_get_buffer_metadata(VxCoreContextHandle context,
                                                            const char *workspace_id,
                                                            const char *buffer_id, char **out_json);

// Set per-buffer metadata within a workspace.
// metadata_json: JSON object string.
VXCORE_API VxCoreError vxcore_workspace_set_buffer_metadata(VxCoreContextHandle context,
                                                            const char *workspace_id,
                                                            const char *buffer_id,
                                                            const char *metadata_json);

// ============ Buffer Operations ============

// Open a file as a buffer.
// notebook_id: ID of the notebook containing the file (or NULL for external files).
// file_path: For notebook files, path relative to notebook root; for external files, absolute
// path. Returns the buffer ID in out_id (caller must free with vxcore_string_free). If the buffer
// is already open, returns the existing buffer ID.
VXCORE_API VxCoreError vxcore_buffer_open(VxCoreContextHandle context, const char *notebook_id,
                                          const char *file_path, char **out_id);

// Open a buffer by resolving a node UUID across all open notebooks.
// Combines vxcore_node_resolve_by_id + vxcore_buffer_open in a single atomic call.
// node_id: UUID of the file node to open.
// Returns the buffer ID in out_id (caller must free with vxcore_string_free).
// If the buffer is already open, returns the existing buffer ID (dedup).
// Returns the same resolution errors as vxcore_node_resolve_by_id, or VXCORE_ERR_NOT_FOUND
// when the resolved node is not a file. The output is cleared before resolution.
VXCORE_API VxCoreError vxcore_buffer_open_by_node_id(VxCoreContextHandle context,
                                                     const char *node_id, char **out_id);

// Open a virtual buffer (no filesystem backing).
// address: Virtual address (e.g., "vx://settings"). Must not be NULL.
// Returns the buffer ID in out_id (caller must free with vxcore_string_free).
// Existing widget addresses deduplicate; memory/file collisions return ALREADY_EXISTS.
VXCORE_API VxCoreError vxcore_buffer_open_virtual(VxCoreContextHandle context, const char *address,
                                                  char **out_id);

// Open a new runtime-only memory document, never a widget virtual buffer.
// address must start with vx:// and contain a nonempty identity. options_json is an object:
// displayName/editorType (required nonempty strings), resourceBasePath (optional absolute
// existing directory), readOnly (optional bool). Loader, when present, supplies initial bytes;
// otherwise initial_data is copied. Missing load/save means reload/save is UNSUPPORTED.
// A NULL callbacks pointer creates scratch content. Descriptor is copied, not retained.
// Ownership of userdata transfers ONLY on VXCORE_OK; destroy is never called on failure.
// Existing addresses return ALREADY_EXISTS (no callback or ownership transfer).
// out_id is NULL on failure; free successful IDs using vxcore_string_free.
VXCORE_API VxCoreError vxcore_buffer_open_memory(VxCoreContextHandle context, const char *address,
                                                 const char *options_json, const void *initial_data,
                                                 size_t initial_size,
                                                 const VxCoreBufferContentCallbacks *callbacks,
                                                 char **out_id);

// Memory-only immutable save snapshots. Ordinary/encrypted buffers return UNSUPPORTED.
// Prepare/complete run on the same owner thread; execute uses only the retained provider
// and bytes, and may run on a worker after the buffer/context closes. Serialize saves per
// source. Execute is single-use; completion accepts only its actual result, once. Success
// clears modified only if the captured revision is still current; it does not advance revision.
// A closed/replaced buffer cannot be completed. Free every handle, including failed saves;
// free must not race execute/complete. Completion does not free the handle.
VXCORE_API VxCoreError vxcore_buffer_prepare_save(VxCoreContextHandle context, const char *id,
                                                  VxCoreBufferSaveHandle *out_handle);
// Ordinary bundled Markdown paired body/metadata snapshot. Both JSON arguments
// are complete arrays of {url,targetId}; expected is the authoritative baseline.
// utf8 is the decoded exact raw body snapshot, never a newer editor revision.
VXCORE_API VxCoreError vxcore_buffer_prepare_note_link_save(
    VxCoreContextHandle context, const char *id, const void *body, size_t body_size,
    const char *utf8, size_t utf8_size, const char *draft_bindings_json,
    const char *expected_bindings_json, VxCoreBufferSaveHandle *out_handle);
VXCORE_API VxCoreError vxcore_buffer_execute_save(VxCoreBufferSaveHandle handle);
VXCORE_API VxCoreError vxcore_buffer_complete_save(VxCoreContextHandle context, const char *id,
                                                   VxCoreBufferSaveHandle handle);
VXCORE_API void vxcore_buffer_save_free(VxCoreBufferSaveHandle handle);
// Read only after execution/completion. All outputs required and reset on error.
VXCORE_API VxCoreError vxcore_buffer_save_status(VxCoreBufferSaveHandle handle,
                                                 bool *out_content_installed,
                                                 bool *out_body_durable,
                                                 bool *out_metadata_durable);

// Close a buffer by ID.
VXCORE_API VxCoreError vxcore_buffer_close(VxCoreContextHandle context, const char *id);

// Get buffer configuration by ID.
// Returns JSON representation (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_buffer_get(VxCoreContextHandle context, const char *id,
                                         char **out_json);

// Query a source-specified text line-ending override without loading the body.
// Bundled notebook metadata takes precedence; raw/external files use Git attributes.
// UNSPECIFIED preserves editor output. Output is initialized even on failure.
VXCORE_API VxCoreError vxcore_buffer_get_line_ending_override(VxCoreContextHandle context,
                                                              const char *id,
                                                              VxCoreLineEnding *out_ending);

// List all open buffers.
// Returns JSON array of BufferRecord objects (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_buffer_list(VxCoreContextHandle context, char **out_json);

// Save buffer content to disk.
VXCORE_API VxCoreError vxcore_buffer_save(VxCoreContextHandle context, const char *id);

// Reload buffer content from disk.
VXCORE_API VxCoreError vxcore_buffer_reload(VxCoreContextHandle context, const char *id);

// Check if a buffer's file has been modified or deleted externally.
// Updates the buffer's internal state. Query the new state with vxcore_buffer_get_state().
// Returns VXCORE_OK on success, VXCORE_ERR_BUFFER_NOT_FOUND if buffer doesn't exist.
VXCORE_API VxCoreError vxcore_buffer_check_external_changes(VxCoreContextHandle context,
                                                            const char *id);

// Get buffer content as JSON.
// Returns JSON: {"content": "<hex-encoded-bytes>"} (caller must free with vxcore_string_free).
VXCORE_API VxCoreError vxcore_buffer_get_content(VxCoreContextHandle context, const char *id,
                                                 char **out_json);

// Set buffer content from JSON.
// content_json: JSON object with "content" field containing hex-encoded bytes.
VXCORE_API VxCoreError vxcore_buffer_set_content(VxCoreContextHandle context, const char *id,
                                                 const char *content_json);

// Get buffer content as raw bytes (direct memory access for large files).
// out_data: receives pointer to internal buffer (DO NOT FREE, valid until buffer is modified or
// closed) out_size: receives size of the content in bytes
VXCORE_API VxCoreError vxcore_buffer_get_content_raw(VxCoreContextHandle context, const char *id,
                                                     const void **out_data, size_t *out_size);

// Set buffer content from raw bytes (direct memory access for large files).
// data: pointer to content bytes
// size: size of the content in bytes
VXCORE_API VxCoreError vxcore_buffer_set_content_raw(VxCoreContextHandle context, const char *id,
                                                     const void *data, size_t size);

// Get buffer state.
// out_state: receives the buffer state (NORMAL, FILE_MISSING, FILE_CHANGED, SAVE_FAILED)
VXCORE_API VxCoreError vxcore_buffer_get_state(VxCoreContextHandle context, const char *id,
                                               VxCoreBufferState *out_state);

// Check if buffer has unsaved modifications.
// out_modified: receives 1 if buffer has unsaved changes, 0 otherwise
VXCORE_API VxCoreError vxcore_buffer_is_modified(VxCoreContextHandle context, const char *id,
                                                 int *out_modified);

// Get buffer content revision number.
// Lightweight — avoids full JSON serialization of vxcore_buffer_get.
// Revision advances on SetContent/Reload and successful file-backed Save.
// Memory saves retain the captured revision so newer editor changes remain distinguishable.
// out_revision: receives current revision counter.
VXCORE_API VxCoreError vxcore_buffer_get_revision(VxCoreContextHandle context, const char *id,
                                                  int *out_revision);

// ============ Buffer Backup Operations ============

// Write buffer's in-memory content to a backup file (.vswp).
// The backup file is created in the same directory as the content file.
// Returns VXCORE_ERR_INVALID_STATE if content has not been loaded.
// Returns VXCORE_ERR_IO on write failure.
VXCORE_API VxCoreError vxcore_buffer_write_backup(VxCoreContextHandle context, const char *id);

// Check if a backup file exists for this buffer.
// out_has_backup: receives 1 if backup exists, 0 otherwise.
VXCORE_API VxCoreError vxcore_buffer_has_backup(VxCoreContextHandle context, const char *id,
                                                int *out_has_backup);

// Recover buffer content from backup file, write to original file, and delete backup.
// Returns VXCORE_ERR_NOT_FOUND if no backup file exists.
VXCORE_API VxCoreError vxcore_buffer_recover_backup(VxCoreContextHandle context, const char *id);

// Discard (delete) the backup file without recovering.
// Returns VXCORE_OK even if no backup file exists (idempotent).
VXCORE_API VxCoreError vxcore_buffer_discard_backup(VxCoreContextHandle context, const char *id);

// Get the backup file path for this buffer.
// out_path: receives the backup file path. Caller must free with vxcore_string_free().
VXCORE_API VxCoreError vxcore_buffer_get_backup_path(VxCoreContextHandle context, const char *id,
                                                     char **out_path);

// ============ Buffer Asset Operations (No Attachment Tracking) ============
// Assets only touch ordinary plaintext files, not attachment metadata.
// Note-body protection never changes asset paths, bytes or metadata.
// Use these for embedding inline content (images, diagrams) that don't need tracking.

// Insert binary data as an asset file (NO attachment tracking).
// Creates assets folder lazily if it doesn't exist.
// If asset_name already exists, a unique name is generated (e.g., image_1.png).
//
// buffer_id: ID of an open buffer
// asset_name: Desired filename (e.g., "screenshot.png")
// data: Binary content to write
// data_size: Size of data in bytes
// out_relative_path: Receives the relative path for embedding in content
//                    (e.g., "vx_assets/<uuid>/screenshot.png" for notebook files,
//                     or "<filename>_assets/screenshot.png" for external files)
//                    Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_BUFFER_NOT_FOUND if buffer doesn't exist.
// Supported for bundled AND raw notebooks (assets are metadata-free file writes
// into the notebook's assets folder). Attachment/tag operations remain
// unsupported for raw notebooks.
// Asset operations never load the owning note body or acquire encryption keys.
// Returns VXCORE_ERR_IO on filesystem error.
VXCORE_API VxCoreError vxcore_buffer_insert_asset_raw(VxCoreContextHandle context,
                                                      const char *buffer_id, const char *asset_name,
                                                      const void *data, size_t data_size,
                                                      char **out_relative_path);

// Copy a file to assets folder (NO attachment tracking).
// Creates assets folder lazily if it doesn't exist.
// If filename already exists, a unique name is generated.
//
// source_path: Absolute path to source file
// out_relative_path: Receives the relative path for embedding in content
//                    Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_buffer_insert_asset(VxCoreContextHandle context,
                                                  const char *buffer_id, const char *source_path,
                                                  char **out_relative_path);

// Delete an asset file from the buffer's assets folder (NO attachment tracking).
// Does NOT touch attachment metadata.
//
// relative_path: Path as returned by vxcore_buffer_insert_asset*
// Returns VXCORE_ERR_NOT_FOUND if asset doesn't exist.
VXCORE_API VxCoreError vxcore_buffer_delete_asset(VxCoreContextHandle context,
                                                  const char *buffer_id, const char *relative_path);

// Get absolute path to the buffer's assets folder.
// Creates folder lazily if it doesn't exist.
//
// out_path: Receives absolute filesystem path.
//           Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_buffer_get_assets_folder(VxCoreContextHandle context,
                                                       const char *buffer_id, char **out_path);

// Get the resource base path for a buffer.
// This is the base path for resolving relative resource URLs (images, etc.) in the file's content.
// For regular files, this is the parent directory of the file.
// out_path: Receives absolute filesystem path.
//           Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_buffer_get_resource_base_path(VxCoreContextHandle context,
                                                            const char *buffer_id, char **out_path);

// ============ Buffer Resources (Plaintext Files) ============
// These synchronous calls borrow an existing buffer; none implicitly opens or loads
// a closed/session-restored note or acquires encryption keys. Keep the buffer/context
// alive and serialize resource calls using the notebook IO gate.

// Receives borrowed ordinary file bytes after the complete resource has been read.
// Called exactly once on success, including (NULL, 0) for a zero-byte resource.
// No callback occurs on lookup/read failure. Bytes are valid only during this call
// and released afterward. Copy bytes needed by the caller. The callback must NOT
// re-enter vxcore, retain the pointer, or throw an exception.
typedef void (*VxCoreResourceReadCallback)(const void *data, size_t size, void *userdata);

// resource_url: A local relative insertion-result path, canonically contained within
// the notebook root or (for external files) the file's parent directory.
// Read-only notebooks and protected notes with unloaded bodies remain readable.
// No network requests, logical resource IDs or decryption of file bytes.
VXCORE_API VxCoreError vxcore_buffer_read_resource(VxCoreContextHandle context,
                                                   const char *buffer_id, const char *resource_url,
                                                   VxCoreResourceReadCallback callback,
                                                   void *userdata);

// Copies an ordinary resource file to the caller's absolute destination outside the
// source notebook (canonical aliases inside it are rejected). The source uses the
// same containment and byte-exact reading as vxcore_buffer_read_resource, independent
// of note-body protection. Read-only source notebooks and external buffers are supported.
// Writes a temporary sibling and publishes atomically; on failure an existing
// destination remains unchanged. Its parent directory must already exist.
VXCORE_API VxCoreError vxcore_buffer_export_resource(VxCoreContextHandle context,
                                                     const char *buffer_id,
                                                     const char *resource_url,
                                                     const char *destination_path);

// ============ Buffer Attachment Operations (Filesystem + Metadata) ============
// Attachment operations modify both filesystem and attachment metadata.
// Note-body protection does not encrypt attachment files, names, paths or metadata.
// Use these for files that need to be tracked (downloadable attachments).

// Copy a file to attachments folder and add to attachment list.
// For notebook files: copies file + adds to FileRecord.attachments
// For external files: copies file only (no metadata tracking available)
//
// source_path: Absolute path to source file
// out_filename: Receives just the filename (not full path)
//               Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (attachments require vx.json
// metadata); no filesystem side effects occur on rejection.
VXCORE_API VxCoreError vxcore_buffer_insert_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id,
                                                       const char *source_path,
                                                       char **out_filename);

// Delete an attachment file and remove from attachment list.
//
// filename: Just the filename (not full path)
// Returns VXCORE_ERR_NOT_FOUND if attachment doesn't exist.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (attachments require vx.json
// metadata); no filesystem side effects occur on rejection.
VXCORE_API VxCoreError vxcore_buffer_delete_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id, const char *filename);

// Rename an attachment file and update attachment list.
// If new_filename already exists, a unique name is generated.
//
// old_filename: Current filename
// new_filename: New filename
// out_new_filename: Receives the actual new filename (may differ if collision)
//                   Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (attachments require vx.json
// metadata); no filesystem side effects occur on rejection.
VXCORE_API VxCoreError vxcore_buffer_rename_attachment(VxCoreContextHandle context,
                                                       const char *buffer_id,
                                                       const char *old_filename,
                                                       const char *new_filename,
                                                       char **out_new_filename);

// List all attachments (from metadata, not filesystem scan).
// For notebook files: returns FileRecord.attachments
// For external files: returns filesystem listing (no metadata)
// Returns JSON array of filenames (not full paths).
//
// out_attachments_json: Receives JSON array (e.g., ["doc.pdf", "data.zip", ...])
//                       Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (attachments require vx.json
// metadata); no filesystem side effects occur on rejection.
VXCORE_API VxCoreError vxcore_buffer_list_attachments(VxCoreContextHandle context,
                                                      const char *buffer_id,
                                                      char **out_attachments_json);

// List immediate regular files not present in the attachment index, sorted by basename.
// Does not create the assets directory; a missing directory returns an empty array.
// Raw notebooks and external buffers return VXCORE_ERR_UNSUPPORTED.
// out_attachments_json receives owned UTF-8 JSON; free with vxcore_string_free.
// A non-null output pointer is set to NULL on failure.
VXCORE_API VxCoreError vxcore_buffer_list_unindexed_attachments(VxCoreContextHandle context,
                                                                const char *buffer_id,
                                                                char **out_attachments_json);

// Get absolute path to the buffer's attachments folder.
// Creates folder lazily if it doesn't exist.
// (Same folder as assets folder - attachments and assets share location)
//
// out_path: Receives absolute filesystem path.
//           Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks (attachments require vx.json
// metadata); no filesystem side effects occur on rejection.
VXCORE_API VxCoreError vxcore_buffer_get_attachments_folder(VxCoreContextHandle context,
                                                            const char *buffer_id, char **out_path);

// Get absolute path to a file node's attachments folder.
// Creates folder lazily if it doesn't exist.
// (Same folder as assets folder - attachments and assets share location)
//
// out_path: Receives absolute filesystem path.
//           Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_node_get_attachments_folder(VxCoreContextHandle context,
                                                          const char *notebook_id,
                                                          const char *file_path, char **out_path);

// List all attachments for a file node (from metadata, not filesystem scan).
// Returns JSON array of filenames (not full paths).
//
// out_attachments_json: Receives JSON array (e.g., ["doc.pdf", "data.zip", ...])
//                       Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_node_list_attachments(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *file_path,
                                                    char **out_attachments_json);

/* ============ Template Operations ============ */

// Get the absolute path to the templates folder.
// Creates the folder if it doesn't exist.
// out_path: Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_template_get_folder_path(VxCoreContextHandle context,
                                                       char **out_path);

// List all templates as a JSON array of filename strings.
// Example: ["report.md", "todo.md", "notes.txt"]
// out_json: Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_template_list(VxCoreContextHandle context, char **out_json);

// List templates matching a file suffix (case-insensitive).
// suffix: Including dot, e.g. ".md", ".txt"
// out_json: JSON array of matching filenames. Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_template_list_by_suffix(VxCoreContextHandle context,
                                                      const char *suffix, char **out_json);

// Get the full content of a template file.
// name: Template filename including extension, e.g. "report.md"
// out_content: Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_template_get_content(VxCoreContextHandle context, const char *name,
                                                   char **out_content);

// Create a new template with the given name and text content.
// name: Template filename including extension, e.g. "report.md"
// content: Text content to write.
// Returns VXCORE_ERR_ALREADY_EXISTS if a template with this name exists.
// Returns VXCORE_ERR_INVALID_PARAM if name contains path separators.
VXCORE_API VxCoreError vxcore_template_create(VxCoreContextHandle context, const char *name,
                                              const char *content);

// Delete a template by name.
// Returns VXCORE_ERR_NOT_FOUND if template doesn't exist.
VXCORE_API VxCoreError vxcore_template_delete(VxCoreContextHandle context, const char *name);

// Rename a template.
// Returns VXCORE_ERR_NOT_FOUND if old_name doesn't exist.
// Returns VXCORE_ERR_ALREADY_EXISTS if new_name already exists.
// Returns VXCORE_ERR_INVALID_PARAM if new_name contains path separators.
VXCORE_API VxCoreError vxcore_template_rename(VxCoreContextHandle context, const char *old_name,
                                              const char *new_name);

/* ============ Snippet Operations ============ */

// Get the absolute path to the snippets folder.
// Creates the folder if it doesn't exist.
// out_path: Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_snippet_get_folder_path(VxCoreContextHandle context, char **out_path);

// List all snippets (built-in + user) as a JSON array of summary objects.
// Each element: {"name":"...", "type":"text"|"dynamic", "description":"...",
// "isBuiltin":true|false} out_json: Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_snippet_list(VxCoreContextHandle context, char **out_json);

// Get a single snippet by name as a JSON object with all fields.
// Fields: name, type, description, content, cursorMark, selectionMark, indentAsFirstLine, isBuiltin
// name: Snippet name (no extension, no path separators).
// out_json: Caller must free with vxcore_string_free.
// Returns VXCORE_ERR_NOT_FOUND if snippet doesn't exist.
VXCORE_API VxCoreError vxcore_snippet_get(VxCoreContextHandle context, const char *name,
                                          char **out_json);

// Create a new user snippet.
// name: Snippet name (no extension, no path separators, no '%' character).
// content_json: JSON object with snippet fields (type, description, content, cursorMark,
//               selectionMark, indentAsFirstLine).
// Returns VXCORE_ERR_ALREADY_EXISTS if name collides with built-in or existing user snippet.
// Returns VXCORE_ERR_INVALID_PARAM if name is invalid.
VXCORE_API VxCoreError vxcore_snippet_create(VxCoreContextHandle context, const char *name,
                                             const char *content_json);

// Delete a user snippet by name.
// Returns VXCORE_ERR_NOT_FOUND if snippet doesn't exist.
// Returns VXCORE_ERR_INVALID_PARAM if attempting to delete a built-in snippet.
VXCORE_API VxCoreError vxcore_snippet_delete(VxCoreContextHandle context, const char *name);

// Rename a user snippet.
// Returns VXCORE_ERR_NOT_FOUND if old_name doesn't exist.
// Returns VXCORE_ERR_ALREADY_EXISTS if new_name already exists.
// Returns VXCORE_ERR_INVALID_PARAM if renaming a built-in or new_name is invalid.
VXCORE_API VxCoreError vxcore_snippet_rename(VxCoreContextHandle context, const char *old_name,
                                             const char *new_name);

// Update a user snippet's content.
// name: Existing user snippet name.
// content_json: JSON object with updated snippet fields.
// Returns VXCORE_ERR_NOT_FOUND if snippet doesn't exist.
// Returns VXCORE_ERR_INVALID_PARAM if attempting to update a built-in snippet.
VXCORE_API VxCoreError vxcore_snippet_update(VxCoreContextHandle context, const char *name,
                                             const char *content_json);

// Apply a snippet: expand content, process cursor/selection marks, expand %name% symbols.
// name: Snippet name to apply.
// selected_text: Currently selected text (replaces selection marks). May be NULL.
// indentation: Indentation string to prepend to lines 2+. May be NULL.
// overrides_json: JSON object {"key":"value",...} for snippet overrides. May be NULL or "{}".
// out_json: Result JSON: {"text":"...","cursorOffset":N}. Caller must free with vxcore_string_free.
VXCORE_API VxCoreError vxcore_snippet_apply(VxCoreContextHandle context, const char *name,
                                            const char *selected_text, const char *indentation,
                                            const char *overrides_json, char **out_json);

// Expand arbitrary inline content (e.g. a note template body): process a top-level
// "@@" cursor mark, "$$" selection mark, and nested %name% symbols (user snippets
// and built-in dynamic variables). Unlike vxcore_snippet_apply, when no "@@" mark
// is present the returned cursorOffset is -1 (the caret is not repositioned).
// content: The raw content to expand. Must NOT be NULL.
// selected_text: Currently selected text (replaces selection marks). May be NULL.
// indentation: Indentation string to prepend to lines 2+. May be NULL.
// overrides_json: JSON object {"key":"value",...} for symbol overrides. May be NULL or "{}".
// out_json: Result JSON: {"text":"...","cursorOffset":N}. cursorOffset is a UTF-8 byte
//           offset into "text", or -1 when no "@@" mark was present. Caller must free
//           with vxcore_string_free.
VXCORE_API VxCoreError vxcore_snippet_expand(VxCoreContextHandle context, const char *content,
                                             const char *selected_text, const char *indentation,
                                             const char *overrides_json, char **out_json);

// ============ Sync Operations ============

// Enable sync for a notebook.
// notebook_id: ID of the notebook.
// config_json: JSON object with sync configuration:
//   {"backend":"git","remoteUrl":"...","autoSyncEnabled":true}
// Default autoSyncEnabled is true (matches SyncConfig::auto_sync_enabled in
// libs/vxcore/src/sync/sync_types.h).
// credentials_json: OPTIONAL JSON object with credentials. May be NULL.
//   When non-NULL, same shape as vxcore_sync_set_credentials (all fields
//   optional): {"pat":"...","authorName":"...","authorEmail":"..."}.
//   When NULL, the C ABI installs a NoOpCredentialProvider, which preserves
//   the legacy creds-less path: backends that declare AuthRequired will be
//   rejected by SyncManager with VXCORE_ERR_MISSING_CREDENTIALS without
//   mutating internal state, while backends that tolerate absent credentials
//   (e.g., public-read git remotes, future local backends) proceed normally.
// Returns VXCORE_ERR_UNSUPPORTED for raw notebooks.
VXCORE_API VxCoreError vxcore_sync_enable(VxCoreContextHandle context, const char *notebook_id,
                                          const char *config_json, const char *credentials_json);

// Disable sync for a notebook.
VXCORE_API VxCoreError vxcore_sync_disable(VxCoreContextHandle context, const char *notebook_id);

// Trigger an immediate sync cycle.
// Returns VXCORE_ERR_SYNC_NOT_ENABLED if sync is not enabled.
// Returns VXCORE_ERR_NOT_IMPLEMENTED if no backend is registered.
VXCORE_API VxCoreError vxcore_sync_trigger(VxCoreContextHandle context, const char *notebook_id);

// Wave 12.2 / F5.9 of sync-backend-phase4: cancellation token C ABI.
//
// Opaque handle wrapping a shared_ptr<SyncCancellation>. Lifetime is
// independent of any vxcore context — callers create a token, optionally
// pass it into vxcore_sync_trigger_cancellable, may call vxcore_sync_cancel
// from any thread at any time, and MUST eventually call
// vxcore_sync_free_cancellation to release the underlying shared_ptr.
//
// Null-safety: every function in this group is null-safe (no-ops on a
// NULL token).
typedef struct VxCoreSyncCancellation_ VxCoreSyncCancellation;
typedef struct VxCoreSyncLifecycle_ VxCoreSyncLifecycle;

// Immutable runtime trust policy. Install on the context owner before any sync
// backend/clone/lifecycle. Userdata must outlive all backends and joined workers.
// A custom policy on an unsupported TLS/backend combination fails explicitly.
VXCORE_API VxCoreError vxcore_sync_set_tls_verifier(VxCoreContextHandle context,
                                                    VxCoreSyncTlsVerifier verifier, void *userdata);

// Prepared WebDAV lifecycle: prepare O (no network), execute W (no metadata
// manager/SQLite), complete O (no network), then free after worker/callback join.
// Context and selected notebook remain caller-pinned through free. Closed v1
// commands: enable/config, credentials, credentialRecovery/config/recoveryOperationId,
// clone/config/target/limits; all include canonical operationId. Credentials are
// separate {extra:{username,password}}. Clone requires transaction-private runtime
// roots beside an empty unpacked target, never a shared library context.
VXCORE_API VxCoreError vxcore_sync_prepare_lifecycle(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     const char *command_json,
                                                     const char *credentials_json,
                                                     VxCoreSyncLifecycle **out_lifecycle);
VXCORE_API VxCoreError vxcore_sync_execute_lifecycle(VxCoreSyncLifecycle *lifecycle,
                                                     VxCoreSyncCancellation *cancellation);
// Exactly once, after execute returns. Output is bounded JSON (vxcore_string_free):
// version,operationId,kind,notebookId,executed,committed,cleanupRequired,code.
// credentialRecovery reports cleanup only: committed is ALWAYS false.
VXCORE_API VxCoreError vxcore_sync_complete_lifecycle(VxCoreContextHandle context,
                                                      VxCoreSyncLifecycle *lifecycle,
                                                      char **out_result_json);
VXCORE_API void vxcore_sync_free_lifecycle(VxCoreSyncLifecycle *lifecycle);

// Closed network-free v1 inspect/begin/commit/restore/recover provider commands.
// Paths derive only from the selected bundled notebook. Historical archives are
// retained; unknown/linked/replaced/recovery material never grants deletion authority.
VXCORE_API VxCoreError vxcore_sync_provider_transaction(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *command_json, char **out_json);
// Context-free read-only storage validation; never registers, repairs or authorizes
// import. cleanCloneBaseline is diagnostic, NOT authority to import a sync cursor.
VXCORE_API VxCoreError vxcore_sync_inspect_storage(const char *notebook_root,
                                                   const char *expected_notebook_id,
                                                   char **out_facts_json);

// Allocate a fresh cancellation token. Returns NULL only on allocation
// failure. The returned token is uncancelled.
VXCORE_API VxCoreSyncCancellation *vxcore_sync_create_cancellation(void);

// Request cancellation. Lock-free; safe to call from any thread, including
// concurrently with vxcore_sync_trigger_cancellable on a worker thread.
// No-op on NULL.
VXCORE_API void vxcore_sync_cancel(VxCoreSyncCancellation *token);

// Release the cancellation token. No-op on NULL. The underlying
// shared_ptr<SyncCancellation> drops one ref count — the SyncCancellation
// object itself stays alive as long as any pipeline still holds a snapshot.
VXCORE_API void vxcore_sync_free_cancellation(VxCoreSyncCancellation *token);

// Trigger an immediate sync cycle, optionally cancellable.
// When @token is NULL, behaviour is identical to vxcore_sync_trigger
// (legacy callers and back-compat). When @token is non-NULL, the token is
// installed on the backend before Sync() runs and cleared afterwards;
// concurrent vxcore_sync_cancel(@token) requests an early abort via the
// libgit2 progress callbacks.
//
// Returns VXCORE_ERR_SYNC_NOT_ENABLED if sync is not enabled.
// Returns VXCORE_ERR_NOT_IMPLEMENTED if no backend is registered.
VXCORE_API VxCoreError vxcore_sync_trigger_cancellable(VxCoreContextHandle context,
                                                       const char *notebook_id,
                                                       VxCoreSyncCancellation *token);

// vxcore-sync-stage-only V1: stage-only and network-phase entries.
//
// vxcore_sync_stage_only runs ONLY the working-tree-touching phase of a
// sync round-trip (stage index + create commit if needed). It does NOT
// contact the network and is safe to call under a per-notebook lock the
// consumer plans to release before invoking vxcore_sync_network_phase.
//
// The cancellation token, when non-NULL, is installed on the backend
// before the phase runs and cleared afterwards regardless of result
// (identical lifecycle to vxcore_sync_trigger_cancellable). Backends that
// do not support cooperative cancellation see no behavioural change.
//
// @param out_did_commit  optional; when non-NULL, set to 1 if a commit
//   object was created and 0 if there was nothing to stage. May be NULL.
//
// Returns:
//   VXCORE_OK                    success (whether or not a commit was made)
//   VXCORE_ERR_SYNC_NOT_ENABLED  sync not enabled for the notebook
//   VXCORE_ERR_NOT_IMPLEMENTED   no backend registered, or the registered
//                                backend does not override StageAndCommit
//   VXCORE_ERR_*                 propagated from the backend
VXCORE_API VxCoreError vxcore_sync_stage_only(VxCoreContextHandle context, const char *notebook_id,
                                              VxCoreSyncCancellation *token, int *out_did_commit);

// vxcore_sync_network_phase runs ONLY the network phases of a sync
// round-trip: fetch + rebase + push, including the existing retry policy.
// Callers MUST have invoked vxcore_sync_stage_only (or equivalently
// vxcore_sync_trigger_cancellable) prior so the local branch contains
// the commits to push. Safe to call WITHOUT holding the per-notebook
// lock the consumer used around vxcore_sync_stage_only.
//
// Cancellation lifecycle is identical to vxcore_sync_stage_only.
//
// Returns:
//   VXCORE_OK                    success
//   VXCORE_ERR_SYNC_NOT_ENABLED  sync not enabled for the notebook
//   VXCORE_ERR_NOT_IMPLEMENTED   no backend registered, or the registered
//                                backend does not override FetchRebasePush
//   VXCORE_ERR_SYNC_CONFLICT     rebase produced unresolved conflicts
//   VXCORE_ERR_SYNC_NETWORK      retries exhausted
VXCORE_API VxCoreError vxcore_sync_network_phase(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 VxCoreSyncCancellation *token);

// Get the registered backend's feature bitmask (SyncCapability in sync_backend.h):
// conflict detection/resolution = bits 0/1, incremental sync = bit 2,
// auth required = bit 3, cancellation = bit 4, progress = bit 5,
// clone = bit 6, deferred local apply = bit 7.
// out_capabilities is required and initialized to zero before validation.
VXCORE_API VxCoreError vxcore_sync_get_capabilities(VxCoreContextHandle context,
                                                    const char *notebook_id,
                                                    uint32_t *out_capabilities);

// Install the deferred local transaction after a successful network phase.
// The caller must serialize local mutations with its notebook IO gate.
// Backends without a deferred transaction return success with an empty array.
// protected_paths_json is an array of notebook-relative UTF-8 paths, or NULL
// for an empty list. Paths use '/' separators and may not contain empty, '.',
// '..', absolute, drive/UNC, backslash, NUL, or native-invalid components.
// Invalid JSON, non-string entries and unsafe paths return INVALID_PARAM.
// out_changed_paths_json is required and initialized to NULL before validation.
// After dispatch it contains a JSON array, including on a failed partial apply.
// Free it with vxcore_string_free(), even when the returned error is nonzero.
// Cancellation lifetime is identical to vxcore_sync_stage_only; a token already
// cancelled before dispatch prevents local installation.
// This phase does not emit lifecycle events or update last-sync metadata.
VXCORE_API VxCoreError vxcore_sync_apply_phase(VxCoreContextHandle context, const char *notebook_id,
                                               VxCoreSyncCancellation *token,
                                               const char *protected_paths_json,
                                               char **out_changed_paths_json);

// Runtime-only reservation for bundled notebooks; active must be 0 or 1.
// Callers first drain already-running writers, then serialize apply with their IO gate.
// Clearing is idempotent and never changes the persisted read-only setting.
VXCORE_API VxCoreError vxcore_sync_set_apply_in_progress(VxCoreContextHandle context,
                                                         const char *notebook_id, int active);

// Network-free metadata refresh/finalization on the metadata DB owner thread, while
// the apply reservation is held. Refreshes partial installs too, preserving their error.
// Does not emit lifecycle events or update the last-sync timestamp.
VXCORE_API VxCoreError vxcore_sync_refresh_notebook(VxCoreContextHandle context,
                                                    const char *notebook_id);

// As above, separately returns the actual metadata refresh result, initialized on
// every path. Original apply failure retains precedence in the function result.
// With no in-memory phase, performs a full owner-thread metadata reload.
VXCORE_API VxCoreError vxcore_sync_refresh_notebook_result(VxCoreContextHandle context,
                                                           const char *notebook_id,
                                                           int32_t *out_refresh_code);

// Local read-only retirement preflight; works with runtime sync disabled.
// Refuses unresolved Git index/rebase state and WebDAV conflicts/pending recovery.
// Caller serializes lifecycle changes and restores an interrupted archive first.
VXCORE_API VxCoreError vxcore_sync_check_reconfiguration(VxCoreContextHandle context,
                                                         const char *notebook_id);

// Get sync status for a notebook.
// out_status_json: JSON output: {"state":"idle","files":[{"path":"...","status":"modified_local"}]}
// Caller must free with vxcore_string_free().
VXCORE_API VxCoreError vxcore_sync_get_status(VxCoreContextHandle context, const char *notebook_id,
                                              char **out_status_json);

// Get unresolved sync conflicts.
// out_conflicts_json: JSON output:
// {"conflicts":[{"path":"...","localModifiedUtc":123,"remoteModifiedUtc":456,
//               "isBinary":false,"canKeepBoth":true}]}
// Caller must free with vxcore_string_free().
VXCORE_API VxCoreError vxcore_sync_get_conflicts(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 char **out_conflicts_json);

// Resolve a sync conflict.
// resolution: One of "keep_both", "keep_local", "keep_remote".
VXCORE_API VxCoreError vxcore_sync_resolve_conflict(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *path,
                                                    const char *resolution);

// Set credentials for an already-enabled sync notebook (rotation path).
// credentials_json shape (all fields optional, missing = empty string):
//   {"pat":"...","authorName":"...","authorEmail":"..."}
// Wave 6.3 F4.4: internally wraps the parsed SyncCredentials in an
// InMemoryCredentialProvider and routes through
// SyncManager::UpdateCredentials. The backend reads credentials via
// ICredentialProvider exclusively — there is no SetCredentials method on
// ISyncBackend anymore. The C ABI signature is unchanged.
// Returns:
//   VXCORE_ERR_NOT_FOUND        - notebook unknown
//   VXCORE_ERR_SYNC_NOT_ENABLED - sync not enabled for notebook
//   VXCORE_ERR_NOT_IMPLEMENTED  - no concrete backend registered
VXCORE_API VxCoreError vxcore_sync_set_credentials(VxCoreContextHandle context,
                                                   const char *notebook_id,
                                                   const char *credentials_json);

// Check whether a notebook's sync configuration is complete and ready to sync.
// Returns VXCORE_OK and sets *out_ready to 1 if syncEnabled is true, syncBackend
// is non-empty, and syncRemoteUrl is non-empty. Sets *out_ready to 0 otherwise.
VXCORE_API VxCoreError vxcore_sync_is_ready(VxCoreContextHandle context, const char *notebook_id,
                                            int *out_ready);

// Check whether a notebook is REGISTERED at runtime (i.e., present in
// SyncManager's states_ map — sync was enabled successfully and the backend
// is alive). LIGHTWEIGHT metadata check: only acquires SyncManager's
// state_mutex_, never touches the backend, never calls libgit2. Safe to
// invoke from the UI thread at high frequency (sidebar repaint, sync button
// state, classify(), etc.) without racing the worker-thread sync work that
// holds the per-backend op_mutex_.
//
// Use this in preference to vxcore_sync_get_status when the caller only
// needs the "registered?" predicate. vxcore_sync_get_status additionally
// acquires the backend op_mutex_ (blocking) to enumerate per-file status,
// which races against in-flight Sync/StageAndCommit/FetchRebasePush calls
// and can starve them into VXCORE_ERR_SYNC_IN_PROGRESS.
//
// Returns VXCORE_OK on success and sets *out_registered to 1 if the
// notebook is registered, 0 otherwise. Returns VXCORE_ERR_NULL_POINTER if
// any required parameter is NULL.
VXCORE_API VxCoreError vxcore_sync_is_registered(VxCoreContextHandle context,
                                                 const char *notebook_id, int *out_registered);

// Enable sync for a notebook with credentials supplied BEFORE backend Initialize().
// REMOVED in Wave 7.1 (sync-backend-phase4): the unified vxcore_sync_enable
// now accepts a nullable credentials_json parameter; call that instead.

// Return the per-device last successful sync timestamp for a notebook, in
// milliseconds since Unix epoch. Sets *out_utc_millis to 0 when the notebook
// has never been successfully synced on this device or when the underlying
// metadata read fails. The timestamp is persisted in metadata.db (which lives
// in the per-machine local data folder), NOT in the notebook's git-synced
// config.json, to avoid a self-sync loop.
//
// Errors:
//   VXCORE_ERR_NULL_POINTER   context, notebook_id, or out_utc_millis is null
//   VXCORE_ERR_NOT_FOUND      notebook is not loaded in NotebookManager
//   VXCORE_OK                 success (*out_utc_millis populated; may be 0)
VXCORE_API VxCoreError vxcore_sync_get_last_sync_utc(VxCoreContextHandle context,
                                                     const char *notebook_id,
                                                     int64_t *out_utc_millis);

// Persist the per-device last successful sync timestamp for a notebook, in
// milliseconds since Unix epoch. Setter mirror of
// vxcore_sync_get_last_sync_utc; writes the same metadata.db value
// (per-machine local data folder, NOT the git-synced config.json). Intended to
// be called by the consumer on its single metadata-owning thread (the GUI
// thread in VNote) right after a successful sync round-trip — the two-phase
// sync path (stage_only + network_phase) does not write this itself.
//
// Errors:
//   VXCORE_ERR_NULL_POINTER   context or notebook_id is null
//   VXCORE_ERR_NOT_FOUND      notebook is not loaded in NotebookManager
//   VXCORE_OK                 success (timestamp persisted)
VXCORE_API VxCoreError vxcore_sync_set_last_sync_utc(VxCoreContextHandle context,
                                                     const char *notebook_id, int64_t utc_millis);

// Clone a remote notebook into target_dir using the backend specified in
// config_json. T19 of open-notebook-remote-readonly: C-ABI translation of
// SyncManager::CloneNotebook (the backend-agnostic clone orchestrator).
// Dispatches via SyncBackendRegistry -- NOT git-hardcoded. After clone the
// .git layout lives at <target_dir>/vx_notebook/vx_sync/ (per
// BootstrapFromEmptyRemote contract); the cloned notebook is registered
// with NotebookManager so subsequent vxcore_notebook_list will include it.
//
// config_json schema (extends the existing vxcore_sync_enable schema so
// callers can build it with the same helper):
//   {
//     "backend": "git",         // required, non-empty
//     "remoteUrl": "...",        // required for git
//     "autoSyncEnabled": true,   // optional, default true
//     "backendOptions": { ... }  // optional, backend-specific
//   }
//
// credentials_json schema (same as vxcore_sync_enable). When NULL the C ABI
// installs a NoOpCredentialProvider; pass "{}" or {"pat":"<token>"} for
// authenticated clones. The PAT (when supplied) is held only in process
// memory for the duration of the clone -- vxcore never persists it.
//
// Preconditions:
//   - target_dir exists, is empty, and is writable. Caller MUST create the
//     directory before calling and MUST clean it up on failure (this C ABI
//     does NOT touch target_dir on its own failure paths).
//
// Postconditions:
//   - On VXCORE_OK: *out_notebook_id is set to the notebook's id (caller
//     frees via vxcore_string_free). The notebook is registered with
//     NotebookManager and the on-disk session.json records the root.
//   - On any error: target_dir contents are UNDEFINED (libgit2 may have
//     populated it partially before the failure). The caller is responsible
//     for cleaning up; no notebook is registered.
//   - Sync is NOT registered in SyncManager's states_/backends_ maps --
//     this entry point is clone-only. Callers that want sync registration
//     must invoke vxcore_sync_enable separately (which will hit the
//     OpenExistingRepo branch since vx_sync/ now exists).
//
// Errors (propagates SyncManager::CloneNotebook + JSON parsing):
//   VXCORE_ERR_NULL_POINTER       context, target_dir, config_json, or
//                                  out_notebook_id is NULL
//   VXCORE_ERR_JSON_PARSE         config_json or credentials_json malformed
//                                  (or top-level non-object)
//   VXCORE_ERR_INVALID_PARAM      config.backend empty
//   VXCORE_ERR_UNKNOWN_BACKEND    config.backend not registered in
//                                  SyncBackendRegistry
//   VXCORE_ERR_NOT_IMPLEMENTED    registered backend has no Cloneable
//                                  capability
//   VXCORE_ERR_NOT_FOUND          clone succeeded but
//                                  <target_dir>/vx_notebook/config.json
//                                  is missing (not a VNote notebook)
//   VXCORE_ERR_INVALID_STATE      vx_notebook/config.json present but its
//                                  "id" field is empty
//   VXCORE_ERR_ALREADY_EXISTS     notebook identity or root already registered
//   VXCORE_ERR_SYNC_NETWORK       network transport failure during fetch
//   VXCORE_ERR_SYNC_AUTH_FAILED   credentials rejected by remote
//   VXCORE_ERR_UNKNOWN            other libgit2/backend error
//
// Synchronous, including registration. Serialize this operation with all
// notebook access. For a shared desktop context, use the split download and
// owner-thread open below instead of invoking this on a worker.
VXCORE_API VxCoreError vxcore_sync_clone(VxCoreContextHandle context, const char *target_dir,
                                         const char *config_json, const char *credentials_json,
                                         char **out_notebook_id);

// Cancellable clone variant. Mirrors vxcore_sync_clone but accepts an
// optional VxCoreSyncCancellation token (created via
// vxcore_sync_create_cancellation, cancellable from any thread via
// vxcore_sync_cancel). When @token is NULL the behavior is identical to
// vxcore_sync_clone (legacy path preserved bit-for-bit).
//
// When @token is non-NULL the token is installed on the backend BEFORE the
// libgit2 fetch+checkout runs and cleared AFTER, regardless of result. A
// concurrent vxcore_sync_cancel(@token) request flips an atomic flag that
// libgit2's transfer_progress callback reads on every chunk, aborting the
// operation with VXCORE_ERR_CANCELLED. Cancellation BEFORE any libgit2
// fetch starts is also honored: the token is checked at every phase
// boundary inside the pipeline.
//
// Cleanup contract: on VXCORE_ERR_CANCELLED, target_dir contents are
// UNDEFINED (libgit2 may have populated it partially before the abort).
// The caller is responsible for removing target_dir — vxcore does NOT
// touch it. Same contract as vxcore_sync_clone's other failure paths.
//
// All other arguments, error codes, threading semantics, and JSON schemas
// match vxcore_sync_clone exactly. See that function's docstring (above)
// for the full contract.
VXCORE_API VxCoreError vxcore_sync_clone_cancellable(
    VxCoreContextHandle context, const char *target_dir, const char *config_json,
    const char *credentials_json, VxCoreSyncCancellation *token, char **out_notebook_id);

// Download and validate only. Same arguments and target cleanup obligations as
// vxcore_sync_clone_cancellable. Safe on a worker with a thread-safe admission
// callback. Does not open metadata, consult the registry, emit notebook events,
// or register anything. On success free the downloaded ID with vxcore_string_free.
VXCORE_API VxCoreError vxcore_sync_download_cancellable(
    VxCoreContextHandle context, const char *target_dir, const char *config_json,
    const char *credentials_json, VxCoreSyncCancellation *token, char **out_notebook_id);

// Owner thread only, after moving the download to its final destination. The
// config must still identify the download. A registered ID or root (including
// an unavailable notebook) returns VXCORE_ERR_ALREADY_EXISTS before metadata
// access. Success registers the final root but does not enable synchronization.
VXCORE_API VxCoreError vxcore_sync_open_download(VxCoreContextHandle context, const char *root,
                                                 const char *downloaded_id);

// Release the in-memory sync backend for one notebook (frees the libgit2
// repo handle; on Windows this unmaps mmapped .pack files and closes
// their file descriptors so the notebook folder becomes deletable from
// the OS file manager).
//
// DOES NOT touch on-disk JSON sync_* fields (syncEnabled / syncBackend /
// syncRemoteUrl remain set).  DOES NOT touch the OS keychain (the
// consumer owns credential lifecycle).  DOES NOT fire sync-disable
// events (this is not the "user turned sync off" path).
//
// Use this from the consumer's notebook-close path to drop runtime sync
// state without tearing down the user's persisted sync configuration.
// A later call to vxcore_sync_enable for the same notebook will re-
// register the backend IF the caller supplies credentials again
// (vxcore does NOT manage credential lifecycle).
//
// Idempotent: returns VXCORE_OK on a notebook that was never registered.
//
// Errors:
//   VXCORE_ERR_NULL_POINTER   context or notebook_id is NULL
//   VXCORE_ERR_UNKNOWN        sync_manager not initialized (matches the
//                             vxcore_sync_disable convention; no
//                             VXCORE_ERR_INTERNAL enumerator exists)
//   VXCORE_OK                 backend released (or no-op)
VXCORE_API VxCoreError vxcore_sync_unregister_notebook(VxCoreContextHandle context,
                                                       const char *notebook_id);

// ============ Event System ============

// Subscribe to a named event. The callback fires when the event is emitted.
// event_name: Event name string (e.g., "file.created", "notebook.opened").
// callback: Function pointer invoked with (event_name, json_data, userdata).
// userdata: Opaque pointer passed through to the callback.
// Returns VXCORE_OK on success.
VXCORE_API VxCoreError vxcore_on_event(VxCoreContextHandle context, const char *event_name,
                                       VxCoreEventCallback callback, void *userdata);

// Unsubscribe a previously registered callback from a named event.
// Removes the first matching callback function pointer.
// Returns VXCORE_ERR_NOT_FOUND if callback was not registered.
VXCORE_API VxCoreError vxcore_off_event(VxCoreContextHandle context, const char *event_name,
                                        VxCoreEventCallback callback);

// ============ Work Queue Operations ============
// Named work queues allow callers to dedicate different worker threads to
// different categories of work (e.g., "sync", "events", "indexing").
// Queues are created on first use by internal code (e.g., EventManager).
// The caller's worker thread drains a queue by calling ProcessNext in a loop.

// Process the next queued work item from the named queue, blocking up to
// timeout_ms milliseconds. Returns 1 if a work item was executed, 0 if
// timeout, shutdown, or queue does not exist.
// Pass timeout_ms <= 0 to block indefinitely until work arrives or shutdown.
VXCORE_API int vxcore_work_queue_process_next(VxCoreContextHandle context, const char *queue_name,
                                              int timeout_ms);

// Process all currently queued work items in the named queue.
// Returns the number of items processed, or 0 if queue does not exist.
VXCORE_API int vxcore_work_queue_process_all(VxCoreContextHandle context, const char *queue_name);

// Get the number of pending work items in the named queue.
// Returns 0 if queue does not exist.
VXCORE_API int vxcore_work_queue_size(VxCoreContextHandle context, const char *queue_name);

// Signal a named work queue to shut down. Unblocks any waiting ProcessNext.
// After shutdown, no new items can be enqueued to this queue. Idempotent.
// No-op if queue does not exist.
VXCORE_API void vxcore_work_queue_shutdown(VxCoreContextHandle context, const char *queue_name);

// Shut down all work queues. Idempotent.
VXCORE_API void vxcore_work_queue_shutdown_all(VxCoreContextHandle context);

// ============ Activity Tracking Operations ============
//
// Activity data is collected into a standalone per-device SQLite database
// (activity.db under LocalData). It is NOT synced/roamed. Global metrics are
// bucketed by local calendar day; week/month/year totals are summed on read.
// Dates passed to query functions are local 'YYYY-MM-DD' strings; ranges are
// inclusive.

// Add focused milliseconds to today's global active-time bucket. delta_ms <= 0
// is a no-op success. Cheap single-row UPSERT.
VXCORE_API VxCoreError vxcore_activity_add_focus_time(VxCoreContextHandle context,
                                                      int64_t delta_ms);

// Record a note "read" for today: +1 global notes_read plus a per-file row.
// The file id is resolved internally from {notebook_id, rel_path}; if it cannot
// be resolved the global metric is still incremented.
VXCORE_API VxCoreError vxcore_activity_record_read(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *rel_path);

// Record a note "edit" for today: +1 global notes_edited plus a per-file row.
// Normally edits are captured via the file.saved event; this is for consumers
// that need to record an edit explicitly (e.g. auto-save paths that bypass the
// event).
VXCORE_API VxCoreError vxcore_activity_record_edit(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *rel_path);

// Owner-thread only. For an open notebook pass its ID and a notebook-relative
// path. For a standalone file pass "" and its absolute filesystem path. Only
// existing ordinary, unprotected files are eligible. Indexed files are keyed by
// UUID immediately, so a subsequent rename cannot misdirect a pending write.
// states_json: {"markdown.edit":{"version":1,"state":{"cursorLine":12}}}.
// Each supplied type replaces only that type. Versions are positive integers,
// states are opaque objects, and type names use ASCII letters, digits, '.', '_'
// or '-' (1-64 bytes). Input is limited to 64 KiB and 64 types per call.
VXCORE_API VxCoreError vxcore_activity_set_view_states(VxCoreContextHandle context,
                                                       const char *notebook_id, const char *path,
                                                       const char *states_json);

// Same identity and thread requirements. Includes pending updates without
// flushing. Returns the same JSON shape ({} if no state); free the result with
// vxcore_string_free. On failure a supplied output pointer is set to NULL.
VXCORE_API VxCoreError vxcore_activity_get_view_states(VxCoreContextHandle context,
                                                       const char *notebook_id, const char *path,
                                                       char **out_json);

// Owner-thread only. Persist pending statistics and editor views in one batched
// transaction. Invoke periodically (e.g. every ~60s) and on shutdown. Statistics
// queries flush implicitly. On failure the batch is retained for the next flush.
VXCORE_API VxCoreError vxcore_activity_flush(VxCoreContextHandle context);

// Summed totals plus a per-day series over [from_date, to_date].
// Output JSON (caller frees with vxcore_string_free):
//   {"from","to","activeMs","notesCreated","notesRead","notesEdited",
//    "daily":[{"date","activeMs","notesCreated","notesRead","notesEdited"}]}
VXCORE_API VxCoreError vxcore_activity_get_range(VxCoreContextHandle context, const char *from_date,
                                                 const char *to_date, char **out_json);

// Top files by (reads + edits) over [from_date, to_date], up to |limit| rows.
// Output JSON (caller frees with vxcore_string_free):
//   {"files":[{"notebookId","fileId","path","reads","edits","score"}]}
VXCORE_API VxCoreError vxcore_activity_get_hot_files(VxCoreContextHandle context,
                                                     const char *from_date, const char *to_date,
                                                     int limit, char **out_json);

// Full per-day history for one file (all dates).
// Output JSON (caller frees with vxcore_string_free):
//   {"notebookId","fileId","totalReads","totalEdits",
//    "daily":[{"date","reads","edits","path"}]}
VXCORE_API VxCoreError vxcore_activity_get_file_history(VxCoreContextHandle context,
                                                        const char *notebook_id,
                                                        const char *file_id, char **out_json);

// Stateless Momo (.momo) Markdown document parser and tail-only draft/append APIs.
// Length-aware UTF-8 inputs reject embedded NUL bytes with VXCORE_ERR_INVALID_PARAM.
// Every output pointer is initialized to NULL on entry and freed via vxcore_string_free.
//
// vxcore_momo_parse output JSON:
//   {"lineEnding":"\n","items":[{"id","createdAt","heading","body","tags":[...],
//    "isDraft":false,"startOffset":0,"endOffset":42}]}
VXCORE_API VxCoreError vxcore_momo_parse(const char *source, size_t source_len, char **out_json);

// Tail-only read of a validated trailing draft entry without parsing historical memos.
// Output JSON is a MomoItem object or "null" when no valid trailing draft exists.
VXCORE_API VxCoreError vxcore_momo_read_draft(const char *source, size_t source_len,
                                              char **out_json);

// Tail-only draft write: updates/appends a trailing draft when |body| has non-whitespace
// content, or removes an existing trailing draft when |body| is blank. Optional |created_at|
// and |id| may be NULL/empty to preserve existing draft identity or generate fresh values.
VXCORE_API VxCoreError vxcore_momo_save_draft(const char *source, size_t source_len,
                                              const char *body, size_t body_len,
                                              const char *created_at, const char *id,
                                              char **out_content);

// Tail-only memo append: finalizes any existing trailing draft in place or appends a new
// memo at EOF. Optional |created_at| and |id| may be NULL/empty.
VXCORE_API VxCoreError vxcore_momo_append_memo(const char *source, size_t source_len,
                                               const char *body, size_t body_len,
                                               const char *created_at, const char *id,
                                               char **out_content);

// Updates a finalized (non-draft) memo identified by unique |id| in place, preserving
// its UTC heading and surrounding memos/trailing draft, and recording |modified_at|
// (or current UTC when NULL/empty). Returns VXCORE_ERR_NOT_FOUND if |id| is absent,
// ambiguous, a draft, or overlaps a trailing draft.
VXCORE_API VxCoreError vxcore_momo_update_memo(const char *source, size_t source_len,
                                               const char *id, size_t id_len, const char *body,
                                               size_t body_len, const char *modified_at,
                                               char **out_content);

// Deletes a finalized (non-draft) memo identified by unique |id| cleanly while
// preserving surrounding memos and any trailing draft.
VXCORE_API VxCoreError vxcore_momo_delete_memo(const char *source, size_t source_len,
                                               const char *id, size_t id_len, char **out_content);

// --- Todo (.todo) Markdown task document API ---
// Stateless UTF-8 parser, semantic mutation engine, and archive builder.
// All output strings must be freed with vxcore_string_free().
// Embedded NUL bytes in bounded inputs are rejected with VXCORE_ERR_INVALID_PARAM.

// Parses a .todo Markdown document into a JSON snapshot containing:
// {lineEnding, properties, diagnostics:[{line,code,message}],
//  groups:[{key,id,title,properties,firstList,listCount,setext,implicit,isDefault,line}],
//  lists:[{key,id,title,description,properties,groupIndex,setext,line,items:[...]}]}.
VXCORE_API VxCoreError vxcore_todo_parse(const char *source, size_t source_len, char **out_json);

// Applies a semantic TODO operation described by |op_json| (e.g. add_group, rename_group,
// ungroup_lists, move_group, add_list, rename_list, set_list_description, set_list_icon,
// remove_list, duplicate_list, move_list, add_task, update_task, set_task_in_my_day,
// remove_task, duplicate_task, move_task, add_step, update_step, remove_step, promote_step,
// move_step) and returns a JSON result:
//   {"ok":true,"changed":bool,"content":"...","createdKey":"...","selectKey":"...",
//    "expandGroupKey":"...","typing":bool,"keyMap":{...},"document":{...}}
// or {"ok":false,"errorCode":"...","error":"...",...}.
VXCORE_API VxCoreError vxcore_todo_apply_operation(const char *source, size_t source_len,
                                                   const char *op_json, size_t op_json_len,
                                                   char **out_result_json);

// Extracts completed root tasks with their containing hierarchy into an archive document
// and computes the remaining source document and keyMap:
//   {"ok":true,"hasCompleted":bool,"archiveContent":"...","remainingContent":"...",
//    "keyMap":{...},"document":{...}}.
VXCORE_API VxCoreError vxcore_todo_build_archive(const char *source, size_t source_len,
                                                 char **out_result_json);

// Encodes a single-line TODO metadata HTML comment ("<!-- <kind>: <escaped-json> -->").
VXCORE_API VxCoreError vxcore_todo_encode_metadata(const char *kind, const char *properties_json,
                                                   size_t properties_json_len, char **out_comment);

// Adds one outer Markdown blockquote level with optional |indent| and |line_ending|.
VXCORE_API VxCoreError vxcore_todo_quote_markdown(const char *markdown, size_t markdown_len,
                                                  const char *indent, const char *line_ending,
                                                  char **out_quoted);
VXCORE_API void vxcore_string_free(char *str);

#ifdef __cplusplus
}
#endif

#endif
