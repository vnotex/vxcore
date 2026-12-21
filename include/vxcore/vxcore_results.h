#ifndef VXCORE_RESULTS_H
#define VXCORE_RESULTS_H

#include "vxcore_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Immutable, in-process C ABI views. Record layouts are frozen: adding fields to
// array elements requires a new versioned type/API, not changing their stride.
// A nonzero size/count requires non-NULL data. Strings are UTF-8 byte views and
// need not be NUL-terminated. All nested pointers share their enclosing lifetime.
typedef struct {
  const char *data;
  size_t size;
} VxCoreUtf8View;

// metadata_json.size == 0 represents {}. Every other JSON value, including null,
// is encoded explicitly. Metadata is the only JSON-bearing result field.
typedef struct {
  VxCoreUtf8View id;
  VxCoreUtf8View name;
  int64_t created_utc;
  int64_t modified_utc;
  VxCoreUtf8View metadata_json;
  const VxCoreUtf8View *tags;
  size_t tag_count;
  const VxCoreUtf8View *attachments;
  size_t attachment_count;
  uint8_t exists_known;
  uint8_t exists;
} VxCoreFolderEntryView;

typedef struct {
  const VxCoreFolderEntryView *files;
  size_t file_count;
  const VxCoreFolderEntryView *folders;
  size_t folder_count;
} VxCoreFolderListingView;

typedef struct {
  VxCoreUtf8View path;
  VxCoreUtf8View absolute_path;
  VxCoreUtf8View id;
  int64_t created_utc;
  int64_t modified_utc;
  const VxCoreUtf8View *tags;
  size_t tag_count;
  uint8_t is_folder;
} VxCoreFileSearchEntryView;

typedef struct {
  const VxCoreFileSearchEntryView *files;
  size_t file_count;
  uint8_t truncated;
} VxCoreFileSearchView;

// One-based lines and zero-based, end-exclusive UTF-16 columns for every content
// search API. line_text contains UTF-8 bytes, not UTF-16 code units.
typedef struct {
  int32_t line_number;
  int32_t column_start;
  int32_t column_end;
  VxCoreUtf8View line_text;
} VxCoreSearchOccurrenceView;

typedef struct {
  VxCoreUtf8View path;
  VxCoreUtf8View id;
  const VxCoreSearchOccurrenceView *matches;
  size_t match_count;
} VxCoreContentSearchFileView;

typedef struct {
  const VxCoreContentSearchFileView *files;
  size_t file_count;
  size_t encrypted_skipped_count;
  uint8_t truncated;
} VxCoreContentSearchView;

typedef struct {
  VxCoreUtf8View name;
  VxCoreUtf8View parent;
  VxCoreUtf8View metadata_json;
} VxCoreTagEntryView;

typedef struct {
  const VxCoreTagEntryView *tags;
  size_t tag_count;
} VxCoreTagListView;

typedef struct {
  VxCoreUtf8View file_path;
  VxCoreUtf8View file_name;
  const VxCoreUtf8View *tags;
  size_t tag_count;
} VxCoreTagFileEntryView;

typedef struct {
  const VxCoreTagFileEntryView *files;
  size_t file_count;
} VxCoreTagFileResultView;

typedef struct {
  VxCoreUtf8View tag;
  int64_t count;
} VxCoreTagCountEntryView;

typedef struct {
  const VxCoreTagCountEntryView *tags;
  size_t tag_count;
} VxCoreTagCountsView;

typedef struct {
  VxCoreUtf8View name;
  int64_t inline_count;
  int64_t yaml_count;
  int64_t markdown_count;
  int64_t manual_overlap;
} VxCoreTagSourceEntryView;

typedef struct {
  const VxCoreTagSourceEntryView *tags;
  size_t tag_count;
} VxCoreTagSourcesView;

typedef struct VxCoreFolderListing VxCoreFolderListing;
typedef struct VxCoreFileSearchResult VxCoreFileSearchResult;
typedef struct VxCoreContentSearchResult VxCoreContentSearchResult;
typedef struct VxCoreTagList VxCoreTagList;
typedef struct VxCoreTagFileResult VxCoreTagFileResult;
typedef struct VxCoreTagCounts VxCoreTagCounts;
typedef struct VxCoreTagSources VxCoreTagSources;

typedef enum {
  VXCORE_NOTE_LINK_UNIQUE = 0,
  VXCORE_NOTE_LINK_UNAVAILABLE = 1,
  VXCORE_NOTE_LINK_AMBIGUOUS = 2,
  VXCORE_NOTE_LINK_PENDING_MOVE = 3,
  VXCORE_NOTE_LINK_RECOVERY_ERROR = 4
} VxCoreNoteLinkStatus;

typedef struct {
  VxCoreUtf8View url;
  size_t source_start, source_end;
  size_t destination_start, destination_end;  // SIZE_MAX means no editable span.
  int32_t line_number;
  uint8_t is_image, is_reference;
  VxCoreUtf8View node_id;  // Nonempty for node-based formats (e.g. MindMap).
  VxCoreUtf8View context;  // Optional display context (e.g. MindMap node topic).
} VxCoreNoteLinkSpanView;

// Pluggable format-specific note link extractor callback (e.g. MindMap, Typst).
// Registered callbacks and their user_data must be safe to invoke concurrently from
// background refresh workers, and must remain valid until unregistered AND every
// prepared refresh handle / in-flight parse or sync call using them has completed
// and been freed. Stateless application-lifetime callbacks with user_data == NULL
// satisfy this unconditionally.
typedef struct {
  const char *url;
  size_t url_size;
  size_t source_start, source_end;            // SIZE_MAX if not text-span based.
  size_t destination_start, destination_end;  // SIZE_MAX if no editable destination span.
  int32_t line_number;                        // 0 if not line-based.
  uint8_t is_image, is_reference;
  const char *node_id;  // NULL/0 if not node-based.
  size_t node_id_size;
  const char *context;  // NULL/0 if derived from text lines.
  size_t context_size;
} VxCoreNoteLinkExtractedSpan;

typedef VxCoreError (*VxCoreNoteLinkEmitFn)(void *emit_ctx,
                                            const VxCoreNoteLinkExtractedSpan *span);
typedef VxCoreError (*VxCoreNoteLinkExtractorFn)(const char *utf8, size_t size,
                                                 VxCoreNoteLinkEmitFn emit, void *emit_ctx,
                                                 void *user_data);
typedef struct {
  const VxCoreNoteLinkSpanView *spans;
  size_t count;
} VxCoreNoteLinkParseView;
typedef struct {
  VxCoreUtf8View url, target_id;
} VxCoreNoteLinkBindingView;
typedef struct {
  const VxCoreNoteLinkBindingView *bindings;
  size_t count;
} VxCoreNoteLinkBindingsView;
typedef struct {
  VxCoreNoteLinkStatus status;
  VxCoreUtf8View notebook_id, path, target_id, pending_transfer_id;
  uint8_t is_folder;
} VxCoreNoteLinkLocationView;
typedef struct {
  VxCoreUtf8View source_notebook_id, source_id, source_path, url;
  VxCoreNoteLinkLocationView target;
} VxCoreNoteLinkEdgeView;
typedef struct {
  const VxCoreNoteLinkEdgeView *edges;
  size_t count;
} VxCoreNoteLinkQueryView;
typedef struct {
  VxCoreUtf8View source_id, path;
  VxCoreError error;
  uint8_t deferred, changed;
  size_t unavailable_count;
} VxCoreNoteLinkRefreshEntryView;
typedef struct {
  const VxCoreNoteLinkRefreshEntryView *entries;
  size_t count;
} VxCoreNoteLinkRefreshView;

typedef struct VxCoreNoteLinkParseResult VxCoreNoteLinkParseResult;
typedef struct VxCoreNoteLinkBindings VxCoreNoteLinkBindings;
typedef struct VxCoreNoteLinkLocation VxCoreNoteLinkLocation;
typedef struct VxCoreNoteLinkQueryResult VxCoreNoteLinkQueryResult;
typedef struct VxCoreNoteLinkRefreshResult VxCoreNoteLinkRefreshResult;
typedef struct VxCoreNoteLinkRefreshOperation *VxCoreNoteLinkRefreshHandle;

VXCORE_API const VxCoreNoteLinkParseView *vxcore_note_link_parse_result_view(
    const VxCoreNoteLinkParseResult *);
VXCORE_API void vxcore_note_link_parse_result_free(VxCoreNoteLinkParseResult *);
VXCORE_API const VxCoreNoteLinkBindingsView *vxcore_note_link_bindings_view(
    const VxCoreNoteLinkBindings *);
VXCORE_API void vxcore_note_link_bindings_free(VxCoreNoteLinkBindings *);
VXCORE_API const VxCoreNoteLinkLocationView *vxcore_note_link_location_view(
    const VxCoreNoteLinkLocation *);
VXCORE_API void vxcore_note_link_location_free(VxCoreNoteLinkLocation *);
VXCORE_API const VxCoreNoteLinkQueryView *vxcore_note_link_query_result_view(
    const VxCoreNoteLinkQueryResult *);
VXCORE_API void vxcore_note_link_query_result_free(VxCoreNoteLinkQueryResult *);
VXCORE_API const VxCoreNoteLinkRefreshView *vxcore_note_link_refresh_result_view(
    const VxCoreNoteLinkRefreshResult *);
VXCORE_API void vxcore_note_link_refresh_result_free(VxCoreNoteLinkRefreshResult *);

// Standard Markdown UTF-8 snapshot only; parsing itself never reads or writes files.
VXCORE_API VxCoreError vxcore_note_links_parse(const char *utf8, size_t size,
                                               VxCoreNoteLinkParseResult **out_result);
// Register (or unregister when extractor == NULL) a link extractor for a file type name
// (case-insensitive, e.g. "MindMap", "Typst"). "Markdown" is always built-in.
VXCORE_API VxCoreError vxcore_note_links_register_extractor(VxCoreContextHandle context,
                                                            const char *file_type_name,
                                                            VxCoreNoteLinkExtractorFn extractor,
                                                            void *user_data);
// Returns 1 if the file path resolves to a file type with a built-in or registered link
// extractor, 0 otherwise.
VXCORE_API int vxcore_note_links_is_trackable_path(VxCoreContextHandle context, const char *path);
// Parse links for a specific file type name using the built-in Markdown parser or a
// registered extractor on this context.
VXCORE_API VxCoreError vxcore_note_links_parse_for_type(VxCoreContextHandle context,
                                                        const char *file_type_name,
                                                        const char *utf8, size_t size,
                                                        VxCoreNoteLinkParseResult **out_result);
VXCORE_API VxCoreError vxcore_note_links_get_bindings(VxCoreContextHandle context,
                                                      const char *notebook_id, const char *path,
                                                      const char *expected_source_id,
                                                      VxCoreNoteLinkBindings **out_result);
// Read-only admission binding: preserve known UUIDs, resolve only genuinely new
// URL keys in this exact snapshot. known_bindings_json is a complete binding array.
VXCORE_API VxCoreError vxcore_note_links_bind_snapshot(VxCoreContextHandle context,
                                                       const char *notebook_id, const char *path,
                                                       const char *expected_source_id,
                                                       const char *utf8, size_t size,
                                                       const char *known_bindings_json,
                                                       VxCoreNoteLinkBindings **out_result);
// Synchronize a single ordinary Markdown note's metadata.links in its parent vx.json
// and SQLite cache using targeted DB-first + single-folder lookups (never walks
// unrelated folders). When draft_is_complete != 0, omitted URLs are treated as removed
// rather than resurrected from persisted bindings.
VXCORE_API VxCoreError vxcore_note_links_sync_file(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *path,
                                                   const char *expected_source_id, const char *utf8,
                                                   size_t size, const char *known_bindings_json,
                                                   int draft_is_complete, int *out_changed);
VXCORE_API VxCoreError vxcore_note_links_resolve(VxCoreContextHandle context, const char *target_id,
                                                 VxCoreNoteLinkLocation **out_result);
VXCORE_API VxCoreError vxcore_note_links_query(VxCoreContextHandle context, const char *node_id,
                                               bool incoming,
                                               VxCoreNoteLinkQueryResult **out_result);
// Explicit metadata-only scan. Caller defers dirty/actively saving sources.
VXCORE_API VxCoreError vxcore_note_links_refresh(VxCoreContextHandle context,
                                                 const char *notebook_id,
                                                 const char *const *deferred_source_ids,
                                                 size_t deferred_count,
                                                 VxCoreNoteLinkRefreshResult **out_result);
// Prepare/complete belong to the context owner. Execute owns its immutable inputs,
// may run on a worker under notebook IO exclusion, and never touches context caches.
// Execute exactly once; complete before free. Never race execution with completion/free.
VXCORE_API VxCoreError vxcore_note_links_prepare_refresh(VxCoreContextHandle context,
                                                         const char *notebook_id,
                                                         const char *const *deferred_source_ids,
                                                         size_t deferred_count,
                                                         VxCoreNoteLinkRefreshHandle *out_handle);
VXCORE_API VxCoreError vxcore_note_links_execute_refresh(VxCoreNoteLinkRefreshHandle handle);
VXCORE_API VxCoreError vxcore_note_links_complete_refresh(VxCoreContextHandle context,
                                                          VxCoreNoteLinkRefreshHandle handle,
                                                          VxCoreNoteLinkRefreshResult **out_result);
VXCORE_API void vxcore_note_links_free_refresh(VxCoreNoteLinkRefreshHandle handle);

// Each successful owning call publishes a valid result, including empty results.
// A valid out_result is reset to NULL before work and stays NULL on every error.
// The incoming *out_result is never freed; previous owners remain caller-owned.
// Views survive notebook changes/closure and context destruction until free().
// Free through the matching vxcore function, never caller free/delete. free(NULL)
// is harmless and view(NULL) returns NULL. Do not free concurrently with readers.
// Acquisition retains existing context/thread/gate restrictions; a snapshot does
// not make acquisition concurrent-safe or filesystem reads transactionally atomic.
VXCORE_API const VxCoreFolderListingView *vxcore_folder_listing_view(
    const VxCoreFolderListing *result);
VXCORE_API void vxcore_folder_listing_free(VxCoreFolderListing *result);
VXCORE_API const VxCoreFileSearchView *vxcore_file_search_result_view(
    const VxCoreFileSearchResult *result);
VXCORE_API void vxcore_file_search_result_free(VxCoreFileSearchResult *result);
VXCORE_API const VxCoreContentSearchView *vxcore_content_search_result_view(
    const VxCoreContentSearchResult *result);
VXCORE_API void vxcore_content_search_result_free(VxCoreContentSearchResult *result);
VXCORE_API const VxCoreTagListView *vxcore_tag_list_view(const VxCoreTagList *result);
VXCORE_API void vxcore_tag_list_free(VxCoreTagList *result);
VXCORE_API const VxCoreTagFileResultView *vxcore_tag_file_result_view(
    const VxCoreTagFileResult *result);
VXCORE_API void vxcore_tag_file_result_free(VxCoreTagFileResult *result);
VXCORE_API const VxCoreTagCountsView *vxcore_tag_counts_view(const VxCoreTagCounts *result);
VXCORE_API void vxcore_tag_counts_free(VxCoreTagCounts *result);
VXCORE_API const VxCoreTagSourcesView *vxcore_tag_sources_view(const VxCoreTagSources *result);
VXCORE_API void vxcore_tag_sources_free(VxCoreTagSources *result);

// Same inputs, ordering, and reported errors as the corresponding JSON C APIs.
// Folder arrays preserve native order. Missing bundled children remain present;
// a missing bundled parent returns VXCORE_ERR_NODE_NOT_EXISTS. Raw existence is
// unknown (exists_known == 0, exists == 1); folder tags/attachments are empty.
VXCORE_API VxCoreError vxcore_folder_list_children_typed(VxCoreContextHandle context,
                                                         const char *notebook_id,
                                                         const char *folder_path,
                                                         VxCoreFolderListing **out_result);
VXCORE_API VxCoreError vxcore_search_files_typed(VxCoreContextHandle context,
                                                 const char *notebook_id, const char *query_json,
                                                 const char *input_files_json,
                                                 VxCoreFileSearchResult **out_result);
// Return non-zero when an operation should stop cooperatively.
// Invoked on the thread running the operation; must not throw or reenter vxcore.
typedef int (*VxCoreCancelCallback)(void *userdata);

VXCORE_API VxCoreError vxcore_search_files_ex_typed(VxCoreContextHandle context,
                                                    const char *notebook_id, const char *query_json,
                                                    const char *input_files_json,
                                                    VxCoreCancelCallback cancel_cb,
                                                    void *cancel_userdata,
                                                    VxCoreFileSearchResult **out_result);
VXCORE_API VxCoreError vxcore_search_by_tags_typed(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *query_json,
                                                   const char *input_files_json,
                                                   VxCoreFileSearchResult **out_result);
VXCORE_API VxCoreError vxcore_search_content_typed(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *query_json,
                                                   const char *input_files_json,
                                                   VxCoreContentSearchResult **out_result);
VXCORE_API VxCoreError vxcore_search_content_ex_typed(VxCoreContextHandle context,
                                                      const char *notebook_id,
                                                      const char *query_json,
                                                      const char *input_files_json,
                                                      volatile int *cancel_flag,
                                                      VxCoreContentSearchResult **out_result);

// Callback-only: no owned output. batch and all nested pointers are borrowed
// until return. Callbacks may overlap and arrive out of order; must not throw or
// reenter vxcore. Copy/convert before retaining data or posting a queued signal.
// Each completed chunk, even an empty one, is emitted once. A plain zero-file
// scan emits none; an all-encrypted scan emits one empty batch with skipped facts.
// encrypted_skipped_count is the scan total ONLY on batch_index == 0; otherwise 0.
// truncated is always 0. Consumers cap raw occurrences before grouping lines.
// The blocking call help-drains the existing queue and returns only after its
// work/callbacks have settled, including cancellation/error. NULL cancel disables
// cancellation; batch_size == 0 selects the default 64 files per chunk.
typedef void (*VxCoreSearchBatchTypedCallback)(int batch_index, int total_batches,
                                               const VxCoreContentSearchView *batch,
                                               void *userdata);
VXCORE_API VxCoreError vxcore_search_content_streaming_typed(
    VxCoreContextHandle context, const char *notebook_id, const char *query_json,
    const char *input_files_json, int batch_size, VxCoreSearchBatchTypedCallback batch_cb,
    void *userdata, volatile int *cancel_flag);

// Tag hierarchy remains flat: name is identity, empty parent means root. Counts
// are direct associations, not subtree sums. Raw notebooks list tags as empty
// but return VXCORE_ERR_UNSUPPORTED for tag-file queries/counts. Query inputs
// remain JSON; empty AND/OR inputs produce no matches on supported notebooks.
VXCORE_API VxCoreError vxcore_tag_list_typed(VxCoreContextHandle context, const char *notebook_id,
                                             VxCoreTagList **out_result);
// Explorer projection: configured tags first, then read-only Markdown paths and
// their navigation parents. If incremental is nonzero, OK with a null result
// means the owner should continue the refresh on a later event-loop turn.
VXCORE_API VxCoreError vxcore_tag_list_indexed_typed(VxCoreContextHandle context,
                                                     const char *notebook_id, uint8_t incremental,
                                                     size_t *out_explicit_count,
                                                     VxCoreTagList **out_result);
// Supplement the configured tag picker for a JSON array of selected file UUIDs.
// Counts refer to selected notes; markdown_count is the inline/YAML union and
// manual_overlap counts notes also assigned manually. Zero-count discoveries
// are suggestions, never synthetic parents. OK with a null result means yield
// and retry on the owner thread, as in incremental indexed listing above.
VXCORE_API VxCoreError vxcore_tag_sources_typed(VxCoreContextHandle context,
                                                const char *notebook_id, const char *file_ids_json,
                                                VxCoreTagSources **out_result);
VXCORE_API VxCoreError vxcore_tag_find_files_typed(VxCoreContextHandle context,
                                                   const char *notebook_id, const char *tags_json,
                                                   const char *op,
                                                   VxCoreTagFileResult **out_result);
VXCORE_API VxCoreError vxcore_tag_count_files_by_tag_typed(VxCoreContextHandle context,
                                                           const char *notebook_id,
                                                           VxCoreTagCounts **out_result);

#ifdef __cplusplus
}
#endif

#endif  // VXCORE_RESULTS_H
