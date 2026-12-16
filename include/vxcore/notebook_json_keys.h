#ifndef VXCORE_NOTEBOOK_JSON_KEYS_H
#define VXCORE_NOTEBOOK_JSON_KEYS_H

// =============================================================================
// PUBLIC vxcore header: SSOT for shared-schema JSON keys.
// =============================================================================
//
// Centralized JSON key constants for notebook-related JSON that vxcore writes
// AND Qt-side code (or other embedders) reads — or vice versa. Both sides MUST
// include THIS header and reference the same `kJsonKey*` constants. Inline
// string literals on either side are forbidden by the `test_json_key_drift`
// gate in the parent project.
//
// Trigger for promoting this header to public:
//   commit 13680f8d ("fix(controllers): use canonical rootFolder JSON key")
//   — Qt-side code read `"root_path"` while vxcore wrote `"rootFolder"`,
//   silently breaking the duplicate-open guard. No exception, no log, no
//   visible error: pure logic drift masked by safe defaults. This header
//   makes that class of bug structurally impossible.
//
// -----------------------------------------------------------------------------
// CONTRACT (READ BEFORE EDITING)
// -----------------------------------------------------------------------------
//
// 1. BACK-COMPAT FOREVER. This is a public vxcore header. The CONSTANTS may
//    grow over time (additive only) but their STRING VALUES are on-disk
//    JSON keys for `session.json`, `vx_notebook/config.json`, hook event
//    payloads, and C-API JSON. NEVER rename an existing constant's string;
//    NEVER delete a constant. To deprecate, mark with a doc-comment and
//    schedule removal in a major-version bump with a migration plan.
//
// 2. SAME STRING, MULTIPLE SCHEMAS — BY DESIGN.
//    Some constants (notably `kJsonKeyId`, `kJsonKeyName`, `kJsonKeyType`,
//    `kJsonKeyMetadata`) represent strings that appear in MULTIPLE schemas:
//      - `"id"` is the notebook id (NotebookRecord), buffer id (Buffer info),
//        workspace id (Workspace JSON), tag id, etc.
//      - `"name"` is notebook name, tag name, file name, folder name, etc.
//      - `"type"` is notebook type ("bundled"/"raw"), node type ("file"/
//        "folder"), event type, etc.
//      - `"metadata"` is notebook metadata, tag metadata, file metadata.
//    ONE constant per string is correct: the constant represents the literal
//    `"id"`, not the SEMANTIC notebook-id. Per-call-site judgment determines
//    which schema is being read/written. Do NOT split into schema-specific
//    variants (`kJsonKeyNotebookRecordId` + `kJsonKeyBufferId`) — that is
//    over-engineering and obscures the SSOT property.
//
// 3. TESTS INTENTIONALLY USE STRING LITERALS.
//    Tests under `libs/vxcore/tests/` and the parent `tests/` directory
//    intentionally still use raw `"rootFolder"`, `"id"`, etc. so they detect
//    drift between THIS header and the actual on-disk format. The
//    `test_json_key_drift` gate in the parent project EXCLUDES test
//    directories. Do not "fix" tests to use the constants.
//
// 4. SYNC KEYS ARE SEPARATE.
//    Sync-related JSON keys (`syncEnabled`, `syncBackend`, `syncRemoteUrl`,
//    `autoSyncEnabled`, `backend`, `remoteUrl`, etc.) live in their own
//    header: `libs/vxcore/src/sync/sync_json_keys.h`. That header is
//    currently internal to vxcore; this notebook header is the first PUBLIC
//    constant header. If sync keys need to be consumed by Qt-side code in
//    the future, promote `sync_json_keys.h` to public the same way this
//    header was promoted.
//
// -----------------------------------------------------------------------------

namespace vxcore {

// ---------- NotebookRecord keys (session.json per-device state) -------------
// Stored in `session.json`. NOT synced across devices.
inline constexpr const char *kJsonKeyId = "id";
inline constexpr const char *kJsonKeyRootFolder = "rootFolder";
inline constexpr const char *kJsonKeyType = "type";
inline constexpr const char *kJsonKeyReadOnly = "readOnly";
inline constexpr const char *kJsonKeyTrusted = "trusted";

// ---------- NotebookConfig keys (vx_notebook/config.json) -------------------
// Stored per-notebook in `vx_notebook/config.json`. Synced across devices.
// `kJsonKeyId` (above) is also the notebook id field in this schema.
inline constexpr const char *kJsonKeyName = "name";
inline constexpr const char *kJsonKeyDescription = "description";
inline constexpr const char *kJsonKeyAssetsFolder = "assetsFolder";
inline constexpr const char *kJsonKeyRecycleBinFolder = "recycleBinFolder";
// Absent means legacy/unknown; true is sticky after key initialization.
inline constexpr const char *kJsonKeyEncryptionInitialized = "encryptionInitialized";
inline constexpr const char *kJsonKeyMetadata = "metadata";
// Optional line-ending override nested in notebook metadata.
inline constexpr const char *kJsonKeyLineEnding = "lineEnding";
inline constexpr const char *kJsonKeyTags = "tags";
inline constexpr const char *kJsonKeyTagsModifiedUtc = "tagsModifiedUtc";
inline constexpr const char *kJsonKeyIgnored = "ignored";
inline constexpr const char *kJsonKeyParent = "parent";  // tag parent within tags[]

// ---------- Buffer info keys (returned by vxcore_buffer_get) ----------------
// Buffer info JSON returned by the C API and consumed by Qt-side BufferService.
// `kJsonKeyId` (above) is also the buffer id field in this schema.
inline constexpr const char *kJsonKeyNotebookId = "notebookId";

// ---------- Workspace keys (runtime API and session records) ----------------
// Preview identity is fixed at creation; preview records are not persisted.
inline constexpr const char *kJsonKeyIsPreview = "isPreview";

// ---------- HookEvent / SyncClone keys --------------------------------------
// Typed event payloads (NotebookCloneEvent, FileBeforeOpenEvent, etc.) sent
// to Qt-side hook subscribers and plugins. These ARE shared-schema in the
// sense that plugins read what hookmanager writes. `kJsonKeyTargetDir` is
// the canonical name; `kJsonKeyCloneTargetDir` is kept as a backwards-
// compatible alias for the same string (preserves existing call sites in
// `vxcore_notebook_api.cpp` without churn).
inline constexpr const char *kJsonKeyTargetDir = "targetDir";
inline constexpr const char *kJsonKeyCloneTargetDir = "targetDir";  // alias
inline constexpr const char *kJsonKeyCloneOptions = "options";
inline constexpr const char *kJsonKeyIsReadOnly = "isReadOnly";

// ---------- FolderConfig / FileRecord keys (vx.json) ------------------------
// Stored per-folder in `vx_notebook/contents/<path>/vx.json`. Written by
// vxcore's FolderConfig/FileRecord serializers and read by consumers that
// validate or transplant a metadata subtree (e.g. VNote's folder-share
// bundle validator). `kJsonKeyId`, `kJsonKeyName`, `kJsonKeyMetadata` and
// `kJsonKeyTags` (above) are also part of this schema.
inline constexpr const char *kJsonKeyCreatedUtc = "createdUtc";
inline constexpr const char *kJsonKeyModifiedUtc = "modifiedUtc";
inline constexpr const char *kJsonKeyFiles = "files";
inline constexpr const char *kJsonKeyFolders = "folders";
inline constexpr const char *kJsonKeyAttachments = "attachments";
// Authoritative per-source standard Markdown URL-to-UUID bindings.
inline constexpr const char *kJsonKeyLinks = "links";
inline constexpr const char *kJsonKeyUrl = "url";
inline constexpr const char *kJsonKeyTargetId = "targetId";

// ---------- Folder listing keys (vxcore_folder_list_children) ---------------
// Transient per-child metadata emitted in folder listing JSON. These keys are
// OUTPUT-ONLY and MUST NOT be persisted to vx.json or any config file.
inline constexpr const char *kJsonKeyNodeExists = "exists";

// ---------- Search query keys (vxcore_search_files) -------------------------
// Transient C-API input shared with consumers that construct search queries.
inline constexpr const char *kJsonKeyMatchTarget = "matchTarget";

// ---------- Encryption storage and explicit API schemas ---------------------
inline constexpr const char *kJsonKeyEncrypted = "encrypted";
inline constexpr const char *kJsonKeyEditorType = "editorType";
inline constexpr const char *kJsonKeyEncryptedSkippedCount = "encryptedSkippedCount";
inline constexpr const char *kJsonKeyInitialized = "initialized";
inline constexpr const char *kJsonKeyUnlocked = "unlocked";
inline constexpr const char *kJsonKeyVaultId = "vaultId";
inline constexpr const char *kJsonKeyVersion = "version";
inline constexpr const char *kJsonKeyNotebookKeyId = "notebookKeyId";
inline constexpr const char *kJsonKeyKdf = "kdf";
inline constexpr const char *kJsonKeyOpslimit = "opslimit";
inline constexpr const char *kJsonKeyMemlimit = "memlimit";
inline constexpr const char *kJsonKeySalt = "salt";
inline constexpr const char *kJsonKeyMasterNonce = "masterNonce";
inline constexpr const char *kJsonKeyWrappedMasterKey = "wrappedMasterKey";
inline constexpr const char *kJsonKeyNotebookNonce = "notebookNonce";
inline constexpr const char *kJsonKeyWrappedNotebookKey = "wrappedNotebookKey";
inline constexpr const char *kJsonKeyKind = "kind";
inline constexpr const char *kJsonKeyDocumentId = "documentId";
inline constexpr const char *kJsonKeyObjectId = "objectId";
inline constexpr const char *kJsonKeyKeyNonce = "keyNonce";
inline constexpr const char *kJsonKeyWrappedNoteKey = "wrappedNoteKey";
// Reader-only compatibility with persisted empty legacy manifests.
inline constexpr const char *kJsonKeyResources = "resources";

// ---------- Runtime buffer source options and facts -------------------------
inline constexpr const char *kJsonKeyIsVirtual = "isVirtual";
inline constexpr const char *kJsonKeyIsMemoryBacked = "isMemoryBacked";
inline constexpr const char *kJsonKeyDisplayName = "displayName";
inline constexpr const char *kJsonKeyResourceBasePath = "resourceBasePath";
inline constexpr const char *kJsonKeyCanSave = "canSave";
inline constexpr const char *kJsonKeyCanReload = "canReload";

// ---------- Per-device editor view state (alongside kJsonKeyVersion) ---------
inline constexpr const char *kJsonKeyState = "state";

}  // namespace vxcore

#endif  // VXCORE_NOTEBOOK_JSON_KEYS_H
