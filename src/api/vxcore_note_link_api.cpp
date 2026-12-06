#include <vxcore/notebook_json_keys.h>

#include <cstring>
#include <memory>
#include <new>
#include <utility>

#include "api/api_utils.h"
#include "core/content_processor/markdown_handler.h"
#include "core/context.h"
#include "core/node_transfer.h"
#include "core/note_links.h"
#include "core/notebook_manager.h"
#include "vxcore/vxcore.h"

namespace {
VxCoreUtf8View Text(const std::string &value) { return {value.data(), value.size()}; }
VxCoreNoteLinkLocationView Location(const vxcore::NoteLinkLocation &value) {
  return {static_cast<VxCoreNoteLinkStatus>(value.status),
          Text(value.notebook_id),
          Text(value.path),
          Text(value.target_id),
          Text(value.pending_transfer_id),
          static_cast<uint8_t>(value.is_folder)};
}
vxcore::NotebookManager *Manager(VxCoreContextHandle context) {
  auto *ctx = reinterpret_cast<vxcore::VxCoreContext *>(context);
  return ctx ? ctx->notebook_manager.get() : nullptr;
}
template <typename Operation>
VxCoreError Boundary(Operation &&operation) noexcept {
  try {
    return operation();
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_PARSE;
  } catch (...) {
    return VXCORE_ERR_INVALID_STATE;
  }
}
VxCoreError Deferred(const char *const *ids, size_t count, std::vector<std::string> &out) {
  if (count && !ids) return VXCORE_ERR_INVALID_PARAM;
  out.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (!ids[i] || !*ids[i]) return VXCORE_ERR_INVALID_PARAM;
    out.emplace_back(ids[i]);
  }
  return VXCORE_OK;
}
}  // namespace

struct VxCoreNoteLinkParseResult {
  std::vector<vxcore::NoteLinkSpan> storage;
  std::vector<VxCoreNoteLinkSpanView> spans;
  VxCoreNoteLinkParseView view{};
  explicit VxCoreNoteLinkParseResult(std::vector<vxcore::NoteLinkSpan> &&input)
      : storage(std::move(input)) {
    spans.reserve(storage.size());
    for (const auto &span : storage)
      spans.push_back({Text(span.url), span.source_start, span.source_end, span.destination_start,
                       span.destination_end, span.line_number, static_cast<uint8_t>(span.is_image),
                       static_cast<uint8_t>(span.is_reference), Text(span.node_id),
                       Text(span.context)});
    view = {spans.data(), spans.size()};
  }
};
struct VxCoreNoteLinkBindings {
  std::vector<vxcore::NoteLinkBinding> storage;
  std::vector<VxCoreNoteLinkBindingView> bindings;
  VxCoreNoteLinkBindingsView view{};
  explicit VxCoreNoteLinkBindings(std::vector<vxcore::NoteLinkBinding> &&input)
      : storage(std::move(input)) {
    bindings.reserve(storage.size());
    for (const auto &binding : storage)
      bindings.push_back({Text(binding.url), Text(binding.target_id)});
    view = {bindings.data(), bindings.size()};
  }
};
struct VxCoreNoteLinkLocation {
  vxcore::NoteLinkLocation storage;
  VxCoreNoteLinkLocationView view{};
  explicit VxCoreNoteLinkLocation(vxcore::NoteLinkLocation &&input)
      : storage(std::move(input)), view(Location(storage)) {}
};
struct VxCoreNoteLinkQueryResult {
  std::vector<vxcore::NoteLinkEdge> storage;
  std::vector<VxCoreNoteLinkEdgeView> edges;
  VxCoreNoteLinkQueryView view{};
  explicit VxCoreNoteLinkQueryResult(std::vector<vxcore::NoteLinkEdge> &&input)
      : storage(std::move(input)) {
    edges.reserve(storage.size());
    for (const auto &edge : storage)
      edges.push_back({Text(edge.source_notebook_id), Text(edge.source_id), Text(edge.source_path),
                       Text(edge.url), Location(edge.target)});
    view = {edges.data(), edges.size()};
  }
};
struct VxCoreNoteLinkRefreshResult {
  std::vector<vxcore::NoteLinkRefreshEntry> storage;
  std::vector<VxCoreNoteLinkRefreshEntryView> entries;
  VxCoreNoteLinkRefreshView view{};
  explicit VxCoreNoteLinkRefreshResult(std::vector<vxcore::NoteLinkRefreshEntry> input)
      : storage(std::move(input)) {
    entries.reserve(storage.size());
    for (const auto &entry : storage)
      entries.push_back({Text(entry.source_id), Text(entry.path), entry.error,
                         static_cast<uint8_t>(entry.deferred), static_cast<uint8_t>(entry.changed),
                         entry.unavailable_count});
    view = {entries.data(), entries.size()};
  }
};
struct VxCoreNoteLinkRefreshOperation {
  std::unique_ptr<vxcore::NoteLinkRefresh> operation;
  VxCoreContextHandle owner = nullptr;
  bool executed = false, completed = false;
  VxCoreError execution_error = VXCORE_ERR_INVALID_STATE;
};

extern "C" {
const VxCoreNoteLinkParseView *vxcore_note_link_parse_result_view(
    const VxCoreNoteLinkParseResult *result) {
  return result ? &result->view : nullptr;
}
void vxcore_note_link_parse_result_free(VxCoreNoteLinkParseResult *result) { delete result; }
const VxCoreNoteLinkBindingsView *vxcore_note_link_bindings_view(
    const VxCoreNoteLinkBindings *result) {
  return result ? &result->view : nullptr;
}
void vxcore_note_link_bindings_free(VxCoreNoteLinkBindings *result) { delete result; }
const VxCoreNoteLinkLocationView *vxcore_note_link_location_view(
    const VxCoreNoteLinkLocation *result) {
  return result ? &result->view : nullptr;
}
void vxcore_note_link_location_free(VxCoreNoteLinkLocation *result) { delete result; }
const VxCoreNoteLinkQueryView *vxcore_note_link_query_result_view(
    const VxCoreNoteLinkQueryResult *result) {
  return result ? &result->view : nullptr;
}
void vxcore_note_link_query_result_free(VxCoreNoteLinkQueryResult *result) { delete result; }
const VxCoreNoteLinkRefreshView *vxcore_note_link_refresh_result_view(
    const VxCoreNoteLinkRefreshResult *result) {
  return result ? &result->view : nullptr;
}
void vxcore_note_link_refresh_result_free(VxCoreNoteLinkRefreshResult *result) { delete result; }

VxCoreError vxcore_note_links_parse(const char *utf8, size_t size,
                                    VxCoreNoteLinkParseResult **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  if (!utf8 && size) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    auto owner = std::make_unique<VxCoreNoteLinkParseResult>(
        vxcore::MarkdownHandler().DiscoverNoteLinks(std::string(utf8 ? utf8 : "", size)));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_register_extractor(VxCoreContextHandle context,
                                                 const char *file_type_name,
                                                 VxCoreNoteLinkExtractorFn extractor,
                                                 void *user_data) {
  auto *manager = Manager(context);
  if (!manager || !file_type_name || !*file_type_name) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    return manager->RegisterNoteLinkExtractor(file_type_name, extractor, user_data);
  });
}
int vxcore_note_links_is_trackable_path(VxCoreContextHandle context, const char *path) {
  auto *manager = Manager(context);
  if (!manager || !path || !*path) return 0;
  try {
    return manager->IsLinkTrackablePath(path) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
VxCoreError vxcore_note_links_parse_for_type(VxCoreContextHandle context,
                                             const char *file_type_name, const char *utf8,
                                             size_t size, VxCoreNoteLinkParseResult **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !file_type_name || !*file_type_name || (!utf8 && size))
    return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    std::vector<vxcore::NoteLinkSpan> spans;
    const auto error =
        manager->ExtractNoteLinks(file_type_name, std::string(utf8 ? utf8 : "", size), spans);
    if (error != VXCORE_OK) return error;
    auto owner = std::make_unique<VxCoreNoteLinkParseResult>(std::move(spans));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_get_bindings(VxCoreContextHandle context, const char *notebook_id,
                                           const char *path, const char *expected_source_id,
                                           VxCoreNoteLinkBindings **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !notebook_id || !path || !expected_source_id) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    std::vector<vxcore::NoteLinkBinding> bindings;
    auto error =
        vxcore::NoteLinks::GetBindings(*manager, notebook_id, path, expected_source_id, bindings);
    if (error != VXCORE_OK) return error;
    auto owner = std::make_unique<VxCoreNoteLinkBindings>(std::move(bindings));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_bind_snapshot(VxCoreContextHandle context, const char *notebook_id,
                                            const char *path, const char *expected_source_id,
                                            const char *utf8, size_t size,
                                            const char *known_bindings_json,
                                            VxCoreNoteLinkBindings **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !notebook_id || !path || !expected_source_id || (!utf8 && size) ||
      !known_bindings_json)
    return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    const auto metadata =
        nlohmann::json{{vxcore::kJsonKeyLinks, nlohmann::json::parse(known_bindings_json)}};
    std::vector<vxcore::NoteLinkBinding> known, bindings;
    auto error = vxcore::NoteLinks::ReadBindings(metadata, known);
    if (error != VXCORE_OK) return error;
    error = vxcore::NoteLinks::Reconcile(*manager, notebook_id, path, expected_source_id,
                                         std::string(utf8 ? utf8 : "", size), known, bindings);
    if (error != VXCORE_OK) return error;
    auto owner = std::make_unique<VxCoreNoteLinkBindings>(std::move(bindings));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_sync_file(VxCoreContextHandle context, const char *notebook_id,
                                        const char *path, const char *expected_source_id,
                                        const char *utf8, size_t size,
                                        const char *known_bindings_json, int draft_is_complete,
                                        int *out_changed) {
  if (out_changed) *out_changed = 0;
  auto *manager = Manager(context);
  if (!manager || !notebook_id || !path || !expected_source_id || (!utf8 && size) ||
      !known_bindings_json)
    return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    const auto metadata =
        nlohmann::json{{vxcore::kJsonKeyLinks, nlohmann::json::parse(known_bindings_json)}};
    std::vector<vxcore::NoteLinkBinding> known;
    auto error = vxcore::NoteLinks::ReadBindings(metadata, known);
    if (error != VXCORE_OK) return error;
    bool changed = false;
    error = vxcore::NoteLinks::SyncFile(*manager, notebook_id, path, expected_source_id,
                                        std::string(utf8 ? utf8 : "", size), known,
                                        draft_is_complete != 0, changed);
    if (error == VXCORE_OK && out_changed) *out_changed = changed ? 1 : 0;
    return error;
  });
}
VxCoreError vxcore_note_links_resolve(VxCoreContextHandle context, const char *target_id,
                                      VxCoreNoteLinkLocation **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !target_id || !*target_id) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    auto owner = std::make_unique<VxCoreNoteLinkLocation>(manager->ResolveNoteLinkFast(target_id));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_query(VxCoreContextHandle context, const char *node_id, bool incoming,
                                    VxCoreNoteLinkQueryResult **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !node_id || !*node_id) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    std::vector<vxcore::NoteLinkEdge> edges;
    auto error = vxcore::NoteLinks::Query(*manager, node_id, incoming, edges);
    if (error != VXCORE_OK) return error;
    auto owner = std::make_unique<VxCoreNoteLinkQueryResult>(std::move(edges));
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_prepare_refresh(VxCoreContextHandle context, const char *notebook_id,
                                              const char *const *deferred_source_ids,
                                              size_t deferred_count,
                                              VxCoreNoteLinkRefreshHandle *out_handle) {
  if (!out_handle) return VXCORE_ERR_INVALID_PARAM;
  *out_handle = nullptr;
  auto *manager = Manager(context);
  if (!manager || !notebook_id) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    std::vector<std::string> deferred;
    auto error = Deferred(deferred_source_ids, deferred_count, deferred);
    if (error != VXCORE_OK) return error;
    auto owner = std::make_unique<VxCoreNoteLinkRefreshOperation>();
    error = vxcore::NoteLinkRefresh::Prepare(*manager, notebook_id, deferred, owner->operation);
    if (error != VXCORE_OK) return error;
    owner->owner = context;
    *out_handle = owner.release();
    return VXCORE_OK;
  });
}
VxCoreError vxcore_note_links_execute_refresh(VxCoreNoteLinkRefreshHandle handle) {
  if (!handle || handle->executed) return VXCORE_ERR_INVALID_STATE;
  handle->executed = true;
  handle->execution_error = Boundary([&]() { return handle->operation->Execute(); });
  return handle->execution_error;
}
VxCoreError vxcore_note_links_complete_refresh(VxCoreContextHandle context,
                                               VxCoreNoteLinkRefreshHandle handle,
                                               VxCoreNoteLinkRefreshResult **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  auto *manager = Manager(context);
  if (!manager || !handle || handle->owner != context || !handle->executed || handle->completed)
    return VXCORE_ERR_INVALID_STATE;
  return Boundary([&]() {
    // Reserve the owner before publishing cache/events; allocation failure is retryable.
    auto owner = std::make_unique<VxCoreNoteLinkRefreshResult>(handle->operation->Entries());
    handle->completed = true;
    const auto error = handle->operation->Complete(*manager);
    if (handle->execution_error != VXCORE_OK) return handle->execution_error;
    if (error != VXCORE_OK) return error;
    *out_result = owner.release();
    return VXCORE_OK;
  });
}
void vxcore_note_links_free_refresh(VxCoreNoteLinkRefreshHandle handle) { delete handle; }
VxCoreError vxcore_note_links_refresh(VxCoreContextHandle context, const char *notebook_id,
                                      const char *const *deferred_source_ids, size_t deferred_count,
                                      VxCoreNoteLinkRefreshResult **out_result) {
  if (!out_result) return VXCORE_ERR_INVALID_PARAM;
  *out_result = nullptr;
  VxCoreNoteLinkRefreshHandle handle = nullptr;
  auto error = vxcore_note_links_prepare_refresh(context, notebook_id, deferred_source_ids,
                                                 deferred_count, &handle);
  if (error != VXCORE_OK) return error;
  vxcore_note_links_execute_refresh(handle);
  error = vxcore_note_links_complete_refresh(context, handle, out_result);
  vxcore_note_links_free_refresh(handle);
  return error;
}
VxCoreError vxcore_node_transfer_get_pending(VxCoreContextHandle context, const char *notebook_id,
                                             const char *node_id, char **out_resume_token_json) {
  if (!out_resume_token_json) return VXCORE_ERR_INVALID_PARAM;
  *out_resume_token_json = nullptr;
  auto *manager = Manager(context);
  if (!manager || !notebook_id || !node_id) return VXCORE_ERR_INVALID_PARAM;
  return Boundary([&]() {
    auto *notebook = manager->GetNotebook(notebook_id);
    if (!notebook) return VXCORE_ERR_NOT_FOUND;
    nlohmann::json token = nlohmann::json::object();
    const auto error = vxcore::NodeTransfer::FindPendingMove(notebook, node_id, token, manager);
    if (error != VXCORE_OK) return error;
    *out_resume_token_json = vxcore_strdup(token.dump().c_str());
    return *out_resume_token_json ? VXCORE_OK : VXCORE_ERR_OUT_OF_MEMORY;
  });
}
}  // extern "C"
