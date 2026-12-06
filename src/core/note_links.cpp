#include "note_links.h"

#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "bundled_folder_manager.h"
#include "content_processor/markdown_handler.h"
#include "metadata_store.h"
#include "notebook_manager.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/utils.h"
namespace vxcore {
namespace {
namespace fs = std::filesystem;

bool ValidIdentity(const std::string &id) {
  return !id.empty() && id.size() <= 127 && id.find('\0') == std::string::npos;
}
bool ValidUrl(const std::string &url) {
  return !url.empty() && url.find('\0') == std::string::npos;
}
int Hex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// Decoding is only for local path lookup; the original destination remains the key.
bool LocalPath(const std::string &url, std::string &out) {
  auto path = url.substr(0, url.find_first_of("?#"));
  if (path.empty() || path.compare(0, 2, "//") == 0) return false;
  if (path.compare(0, 7, "file://") == 0) {
    path.erase(0, 7);
    if (path.compare(0, 10, "localhost/") == 0) path.erase(0, 9);
    if (path.empty() || path[0] != '/') return false;
#ifdef _WIN32
    if (path.size() > 3 && std::isalpha(static_cast<unsigned char>(path[1])) && path[2] == ':')
      path.erase(0, 1);
#endif
  } else {
    const auto colon = path.find(':');
    if (colon != std::string::npos) {
#ifdef _WIN32
      if (colon != 1 || !std::isalpha(static_cast<unsigned char>(path[0]))) return false;
#else
      return false;
#endif
    }
  }
  out.clear();
  out.reserve(path.size());
  for (size_t i = 0; i < path.size(); ++i) {
    char c = path[i];
    if (c == '%') {
      if (i + 2 >= path.size() || Hex(path[i + 1]) < 0 || Hex(path[i + 2]) < 0) return false;
      c = static_cast<char>(Hex(path[i + 1]) * 16 + Hex(path[i + 2]));
      i += 2;
    }
    if (c == '\0') return false;
    out.push_back(c);
  }
  return !out.empty();
}

VxCoreError Source(const std::vector<NoteLinkNode> &inventory,
                   const NoteLinkExtractorMap &extractors, const std::string &notebook_id,
                   const std::string &path, const std::string &id, const NoteLinkNode *&out) {
  out = nullptr;
  if (!ValidIdentity(id) || path.empty() || path != CleanPath(path))
    return VXCORE_ERR_INVALID_PARAM;
  size_t identities = 0;
  for (const auto &node : inventory) {
    if (node.id == id) ++identities;
    if (node.notebook_id == notebook_id && node.path == path) out = &node;
  }
  if (!out) return VXCORE_ERR_NOT_FOUND;
  if (out->id != id || identities != 1) {
    VXCORE_LOG_WARN("NoteLinks::Source: identity mismatch notebook=%s path=%s expected=%s actual=%s count=%zu",
                    notebook_id.c_str(), path.c_str(), id.c_str(), out->id.c_str(), identities);
    return VXCORE_ERR_INVALID_STATE;
  }
  return NoteLinks::IsTrackableType(extractors, out->file_type_name) &&
                 NoteLinks::IsOrdinarySource(*out)
             ? VXCORE_OK
             : VXCORE_ERR_UNSUPPORTED;
}

// Targeted DB-first, single-folder-fallback lookup for a single file record.
// Never walks unrelated folders or calls CollectNodeInventory().
VxCoreError LoadSourceDirect(NotebookManager &manager, const std::string &notebook_id,
                             const std::string &path, const std::string &expected_id,
                             NoteLinkNode &out) {
  out = {};
  if (!ValidIdentity(expected_id) || path.empty() || path != CleanPath(path))
    return VXCORE_ERR_INVALID_PARAM;
  auto *notebook = manager.GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  if (notebook->GetType() != NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
  auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager());
  if (!folders) return VXCORE_ERR_INVALID_STATE;

  // Always read the single parent folder's vx.json directly for authoritative
  // source metadata (O(1) single-file read, never recursive).
  FileRecord record;
  const auto err = folders->ReadFileRecordDirect(path, record);
  if (err != VXCORE_OK) return err;
  if (record.id != expected_id) {
    VXCORE_LOG_WARN("NoteLinks::LoadSourceDirect: id mismatch notebook=%s path=%s expected=%s actual=%s",
                    notebook_id.c_str(), path.c_str(), expected_id.c_str(), record.id.c_str());
    return VXCORE_ERR_INVALID_STATE;
  }
  out.notebook_id = notebook_id;
  out.id = record.id;
  out.path = path;
  out.is_folder = false;
  out.metadata = std::move(record.metadata);
  out.file_type_name = manager.GetFileTypeName(path);
  return manager.IsLinkTrackableType(out.file_type_name) && NoteLinks::IsOrdinarySource(out)
             ? VXCORE_OK
             : VXCORE_ERR_UNSUPPORTED;
}

// Targeted DB-first, single-folder-fallback lookup of a target file by absolute path.
// Returns empty string if the target is not an existing indexed file in any open bundled notebook.
std::string LookupTargetIdByPath(NotebookManager &manager, const fs::path &absolute_target) {
  const auto normalized = CleanFsPath(absolute_target);
  std::string found_id;
  for (auto *notebook : manager.GetOpenBundledNotebooks()) {
    if (!IsPathWithin(notebook->GetRootFolder(), normalized, false)) continue;
    const auto rel_path =
        CleanPath(PathToGenericUtf8(PathFromUtf8(normalized).lexically_relative(
            PathFromUtf8(notebook->GetRootFolder()))));
    if (rel_path.empty() || rel_path == ".") continue;
    std::string candidate_id;
    // 1. Try SQLite DB first (O(1) indexed lookup).
    if (auto *store = notebook->GetMetadataStore(); store && store->IsOpen()) {
      if (const auto file = store->GetFileByPath(rel_path)) {
        candidate_id = file->id;
      }
    }
    // 2. Fallback to single parent folder's vx.json (non-recursive) on DB miss.
    if (candidate_id.empty()) {
      if (auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager())) {
        FileRecord record;
        if (folders->ReadFileRecordDirect(rel_path, record) == VXCORE_OK && !record.id.empty()) {
          candidate_id = record.id;
          // Publish the single discovered target (and its ancestor chain only) to SQLite
          // so subsequent DB-only ResolveNoteLinkFast() calls find it immediately.
          folders->CompleteNoteLinkSave(rel_path);
        }
      }
    }
    if (candidate_id.empty()) continue;
    std::error_code ec;
    const auto status = fs::symlink_status(PathFromUtf8(notebook->GetAbsolutePath(rel_path)), ec);
    if (ec || !fs::is_regular_file(status)) continue;
    if (!found_id.empty() && found_id != candidate_id) return {};
    found_id = candidate_id;
  }
  return found_id;
}

using Roots = std::map<std::string, std::string>;
using Locations = std::map<std::string, NoteLinkLocation>;
using PathIndex = std::map<std::string, const NoteLinkNode *>;
PathIndex BuildPathIndex(const std::vector<NoteLinkNode> &inventory, const Roots &roots) {
  PathIndex result;
  for (const auto &node : inventory) {
    if (node.is_folder) continue;
    const auto root = roots.find(node.notebook_id);
    if (root == roots.end()) continue;
    const auto path = CleanFsPath(PathFromUtf8(root->second) / PathFromUtf8(node.path));
    const auto inserted = result.emplace(path, &node);
    if (!inserted.second) inserted.first->second = nullptr;
  }
  return result;
}
VxCoreError ReconcileSnapshot(const NoteLinkNode &source, const NoteLinkExtractorMap &extractors,
                              const Roots &roots, const Locations &locations,
                              const PathIndex &by_path, const std::string &utf8,
                              const std::vector<NoteLinkBinding> &draft,
                              std::vector<NoteLinkBinding> &out, size_t *unavailable) {
  out.clear();
  if (unavailable) *unavailable = 0;
  const auto source_location = locations.find(source.id);
  if (source_location == locations.end() ||
      source_location->second.status != NoteLinkStatus::Unique ||
      source_location->second.notebook_id != source.notebook_id ||
      source_location->second.path != source.path)
    return VXCORE_ERR_INVALID_STATE;
  std::unordered_map<std::string, std::string> known;
  for (const auto &binding : draft) {
    if (!ValidUrl(binding.url) || !ValidIdentity(binding.target_id) ||
        !known.emplace(binding.url, binding.target_id).second)
      return VXCORE_ERR_INVALID_STATE;
  }
  // Never silently override a surviving authoritative URL with draft history.
  std::vector<NoteLinkBinding> established;
  auto error = NoteLinks::ReadBindings(source.metadata, established);
  if (error != VXCORE_OK) return error;
  for (const auto &binding : established) {
    const auto inserted = known.emplace(binding.url, binding.target_id);
    if (!inserted.second && inserted.first->second != binding.target_id)
      return VXCORE_ERR_INVALID_STATE;
  }
  const auto root = roots.find(source.notebook_id);
  if (root == roots.end()) return VXCORE_ERR_NOT_FOUND;
  const auto base = (PathFromUtf8(root->second) / PathFromUtf8(source.path)).parent_path();
  std::vector<NoteLinkSpan> spans;
  error = NoteLinks::ExtractSpans(extractors, source.file_type_name, utf8, spans);
  if (error != VXCORE_OK) return error;
  std::unordered_set<std::string> seen;
  for (const auto &span : spans) {
    std::string local;
    if (span.is_image || !LocalPath(span.url, local) || !seen.insert(span.url).second) continue;
    const auto previous = known.find(span.url);
    if (previous != known.end()) {
      out.push_back({span.url, previous->second});
      const auto resolved = locations.find(previous->second);
      if (unavailable &&
          (resolved == locations.end() || resolved->second.status != NoteLinkStatus::Unique))
        ++*unavailable;
      continue;
    }
    const auto destination = PathFromUtf8(local);
    const auto candidate =
        by_path.find(CleanFsPath(destination.is_absolute() ? destination : base / destination));
    if (candidate == by_path.end() || !candidate->second) {
      if (unavailable) ++*unavailable;
      continue;
    }
    const auto location = locations.find(candidate->second->id);
    if (location == locations.end() || location->second.status != NoteLinkStatus::Unique ||
        location->second.is_folder) {
      if (unavailable) ++*unavailable;
      continue;
    }
    out.push_back({span.url, candidate->second->id});
  }
  return VXCORE_OK;
}

bool SameEdges(const std::vector<StoreNoteLink> &a, const std::vector<StoreNoteLink> &b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].source_id != b[i].source_id || a[i].url != b[i].url ||
        a[i].target_id != b[i].target_id)
      return false;
  }
  return true;
}

// No-follow inspection of all components, then exact bytes for admission/commit guards.
VxCoreError SafeEntry(const fs::path &root, const fs::path &path, bool folder) {
  const auto relative = path.lexically_normal().lexically_relative(root.lexically_normal());
  if (relative.empty() || relative.is_absolute()) return VXCORE_ERR_INVALID_PARAM;
  auto current = root;
  FileIdentity identity;
  if (GetFileIdentity(current, identity) != VXCORE_OK || !identity.directory) return VXCORE_ERR_IO;
  for (const auto &part : relative) {
    if (part == "..") return VXCORE_ERR_INVALID_PARAM;
    if (part == ".") continue;
    current /= part;
    if (GetFileIdentity(current, identity) != VXCORE_OK) return VXCORE_ERR_IO;
  }
  return identity.directory == folder && (folder || identity.links == 1) ? VXCORE_OK
                                                                         : VXCORE_ERR_INVALID_STATE;
}

VxCoreError SafeRead(const fs::path &root, const fs::path &path, std::string &bytes) {
  bytes.clear();
  const auto error = SafeEntry(root, path, false);
  if (error != VXCORE_OK) return error;
  // These bytes are also the optimistic publication precondition. Text-mode
  // reads would translate CRLF (and treat Ctrl-Z as EOF) on Windows, causing
  // unchanged configs/bodies to disagree with the binary commit guard.
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) return VXCORE_ERR_IO;
  const auto size = input.tellg();
  if (size < 0 || static_cast<uint64_t>(size) > bytes.max_size()) return VXCORE_ERR_IO;
  bytes.resize(static_cast<size_t>(size));
  input.seekg(0);
  if (!bytes.empty()) input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!input || input.peek() != std::char_traits<char>::eof() || input.bad()) return VXCORE_ERR_IO;
  return VXCORE_OK;
}

VxCoreError SafeMatches(const fs::path &root, const fs::path &path, const std::string &expected) {
  const auto error = SafeEntry(root, path, false);
  if (error != VXCORE_OK) return error;
  std::ifstream input(path, std::ios::binary);
  if (!input) return VXCORE_ERR_IO;
  std::array<char, 65536> chunk;
  size_t offset = 0;
  for (;;) {
    input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    if (input.bad() || (input.fail() && !input.eof())) return VXCORE_ERR_IO;
    const auto count = static_cast<size_t>(input.gcount());
    if (count > expected.size() - offset ||
        (count && std::memcmp(chunk.data(), expected.data() + offset, count) != 0))
      return VXCORE_ERR_INVALID_STATE;
    offset += count;
    if (input.eof()) return offset == expected.size() ? VXCORE_OK : VXCORE_ERR_INVALID_STATE;
  }
}
}  // namespace

bool NoteLinks::IsTrackableType(const NoteLinkExtractorMap &extractors,
                                const std::string &lower_file_type_name) {
  return lower_file_type_name == "markdown" ||
         extractors.find(lower_file_type_name) != extractors.end();
}

VxCoreError NoteLinks::ExtractSpans(const NoteLinkExtractorMap &extractors,
                                    const std::string &lower_file_type_name,
                                    const std::string &utf8, std::vector<NoteLinkSpan> &out) {
  out.clear();
  if (lower_file_type_name == "markdown") {
    out = MarkdownHandler().DiscoverNoteLinks(utf8);
    return VXCORE_OK;
  }
  const auto it = extractors.find(lower_file_type_name);
  if (it == extractors.end() || !it->second.fn) {
    return VXCORE_ERR_UNSUPPORTED;
  }
  auto emit = [](void *emit_ctx, const VxCoreNoteLinkExtractedSpan *span) noexcept -> VxCoreError {
    if (!emit_ctx || !span || !span->url || span->url_size == 0) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    try {
      auto *vec = static_cast<std::vector<NoteLinkSpan> *>(emit_ctx);
      NoteLinkSpan item;
      item.url.assign(span->url, span->url_size);
      item.source_start = span->source_start;
      item.source_end = span->source_end;
      item.destination_start = span->destination_start;
      item.destination_end = span->destination_end;
      item.line_number = span->line_number;
      item.is_image = span->is_image != 0;
      item.is_reference = span->is_reference != 0;
      if (span->node_id && span->node_id_size > 0) {
        item.node_id.assign(span->node_id, span->node_id_size);
      }
      if (span->context && span->context_size > 0) {
        item.context.assign(span->context, span->context_size);
      }
      vec->push_back(std::move(item));
      return VXCORE_OK;
    } catch (const std::bad_alloc &) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    } catch (...) {
      return VXCORE_ERR_INVALID_STATE;
    }
  };
  std::vector<NoteLinkSpan> collected;
  const auto err = it->second.fn(utf8.data(), utf8.size(), emit, &collected, it->second.user_data);
  if (err != VXCORE_OK) {
    return err;
  }
  out = std::move(collected);
  return VXCORE_OK;
}

VxCoreError NoteLinks::GetBindings(NotebookManager &manager, const std::string &notebook_id,
                                   const std::string &path, const std::string &source_id,
                                   std::vector<NoteLinkBinding> &out) {
  out.clear();
  NoteLinkNode source;
  const auto error = LoadSourceDirect(manager, notebook_id, path, source_id, source);
  return error == VXCORE_OK ? ReadBindings(source.metadata, out) : error;
}

VxCoreError NoteLinks::Reconcile(NotebookManager &manager, const std::string &notebook_id,
                                 const std::string &source_path, const std::string &source_id,
                                 const std::string &utf8, const std::vector<NoteLinkBinding> &draft,
                                 std::vector<NoteLinkBinding> &out, size_t *unavailable,
                                 bool draft_is_complete) {
  out.clear();
  if (unavailable) *unavailable = 0;
  NoteLinkNode source;
  auto error = LoadSourceDirect(manager, notebook_id, source_path, source_id, source);
  if (error != VXCORE_OK) return error;
  std::unordered_map<std::string, std::string> known;
  for (const auto &binding : draft) {
    if (!ValidUrl(binding.url) || !ValidIdentity(binding.target_id) ||
        !known.emplace(binding.url, binding.target_id).second) {
      VXCORE_LOG_WARN("NoteLinks::Reconcile: invalid or duplicate draft binding url=%s targetId=%s",
                      binding.url.c_str(), binding.target_id.c_str());
      return VXCORE_ERR_INVALID_STATE;
    }
  }
  if (!draft_is_complete) {
    // Preserve surviving authoritative URLs unless caller supplies a complete draft map.
    std::vector<NoteLinkBinding> established;
    error = NoteLinks::ReadBindings(source.metadata, established);
    if (error != VXCORE_OK) return error;
    for (const auto &binding : established) {
      const auto inserted = known.emplace(binding.url, binding.target_id);
      if (!inserted.second && inserted.first->second != binding.target_id) {
        VXCORE_LOG_WARN("NoteLinks::Reconcile: conflicting binding for url=%s", binding.url.c_str());
        return VXCORE_ERR_INVALID_STATE;
      }
    }
  }
  auto *source_notebook = manager.GetNotebook(notebook_id);
  if (!source_notebook) return VXCORE_ERR_NOT_FOUND;
  const auto base =
      (PathFromUtf8(source_notebook->GetRootFolder()) / PathFromUtf8(source.path)).parent_path();
  std::vector<NoteLinkSpan> spans;
  error = manager.ExtractNoteLinks(source.file_type_name, utf8, spans);
  if (error != VXCORE_OK) return error;
  std::unordered_set<std::string> seen;
  for (const auto &span : spans) {
    std::string local;
    if (span.is_image || !LocalPath(span.url, local) || !seen.insert(span.url).second) continue;
    const auto previous = known.find(span.url);
    if (previous != known.end()) {
      out.push_back({span.url, previous->second});
      if (unavailable) {
        const auto loc = manager.ResolveNoteLinkFast(previous->second);
        if (loc.status != NoteLinkStatus::Unique) ++*unavailable;
      }
      continue;
    }
    const auto destination = PathFromUtf8(local);
    const auto target_id =
        LookupTargetIdByPath(manager, destination.is_absolute() ? destination : base / destination);
    if (target_id.empty()) {
      if (unavailable) ++*unavailable;
      continue;
    }
    out.push_back({span.url, target_id});
  }
  return VXCORE_OK;
}

VxCoreError NoteLinks::SyncFile(NotebookManager &manager, const std::string &notebook_id,
                                const std::string &source_path, const std::string &source_id,
                                const std::string &utf8, const std::vector<NoteLinkBinding> &draft,
                                bool draft_is_complete, bool &out_changed) {
  out_changed = false;
  auto *notebook = manager.GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  if (notebook->GetType() != NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
  auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager());
  if (!folders) return VXCORE_ERR_INVALID_STATE;
  std::vector<NoteLinkBinding> reconciled;
  const auto err = Reconcile(manager, notebook_id, source_path, source_id, utf8, draft, reconciled,
                             nullptr, draft_is_complete);
  if (err != VXCORE_OK) return err;
  return folders->SyncFileLinksAtomic(source_path, source_id, reconciled, out_changed);
}

VxCoreError NoteLinks::Query(NotebookManager &manager, const std::string &node_id, bool incoming,
                             std::vector<NoteLinkEdge> &out) {
  out.clear();
  std::vector<NoteLinkEdge> result;
  Locations locations;
  for (auto *notebook : manager.GetOpenBundledNotebooks()) {
    auto *store = notebook->GetMetadataStore();
    if (!store || !store->IsOpen()) return VXCORE_ERR_DATABASE;
    const auto cache_flag = store->GetNotebookMetadata("note_links_cache_complete");
    if (cache_flag.has_value() && *cache_flag == "0") {
      VXCORE_LOG_WARN("NoteLinks::Query: cache marked incomplete/dirty for notebook=%s; rebuild cache from JSON metadata",
                      notebook->GetId().c_str());
      return VXCORE_ERR_DATABASE;
    }
    std::vector<StoreNoteLink> edges;
    const bool ok = incoming ? store->ReadNoteLinksByTarget(node_id, edges)
                             : store->ReadNoteLinksBySource(node_id, edges);
    if (!ok) {
      VXCORE_LOG_WARN("NoteLinks::Query: DB query failed for notebook=%s; rebuild cache from JSON metadata",
                      notebook->GetId().c_str());
      return VXCORE_ERR_DATABASE;
    }
    for (const auto &edge : edges) {
      const auto source_path = store->GetNodePathById(edge.source_id);
      if (source_path.empty()) continue;
      const auto source_type = manager.GetFileTypeName(source_path);
      if (!manager.IsLinkTrackableType(source_type)) continue;
      const auto source_file = store->GetFile(edge.source_id);
      if (!source_file.has_value()) continue;
      NoteLinkNode source_node{notebook->GetId(), edge.source_id, source_path, false,
                               nlohmann::json::parse(
                                   source_file->metadata.empty() ? "{}" : source_file->metadata,
                                   nullptr, false),
                               source_type};
      if (!IsOrdinarySource(source_node)) continue;
      auto target = locations.find(edge.target_id);
      if (target == locations.end()) {
        target =
            locations.emplace(edge.target_id, manager.ResolveNoteLinkFast(edge.target_id)).first;
      }
      result.push_back(
          {notebook->GetId(), edge.source_id, source_path, edge.url, target->second});
    }
  }
  out = std::move(result);
  return VXCORE_OK;
}

VxCoreError NoteLinkRefresh::Prepare(NotebookManager &manager, const std::string &notebook_id,
                                     const std::vector<std::string> &deferred,
                                     std::unique_ptr<NoteLinkRefresh> &out) {
  out.reset();
  auto *notebook = manager.GetNotebook(notebook_id);
  if (!notebook) return VXCORE_ERR_NOT_FOUND;
  if (notebook->GetType() != NotebookType::Bundled) return VXCORE_ERR_UNSUPPORTED;
  if (notebook->CheckWritable() != VXCORE_OK) return notebook->CheckWritable();
  auto operation = std::make_unique<NoteLinkRefresh>();
  operation->notebook_id_ = notebook_id;
  operation->deferred_ = deferred;
  operation->encodings_ = manager.GetTextEncodings();
  operation->extractors_ = manager.SnapshotNoteLinkExtractors();
  auto error = manager.CollectNodeInventory(operation->inventory_);
  if (error != VXCORE_OK) return error;
  error = manager.ResolveNoteLinks(operation->inventory_, operation->locations_);
  if (error != VXCORE_OK) return error;
  for (auto *open : manager.GetOpenBundledNotebooks()) {
    auto *folders = dynamic_cast<BundledFolderManager *>(open->GetFolderManager());
    operation->roots_.emplace(
        open->GetId(),
        Root{open->GetRootFolder(),
             PathToUtf8(PathFromUtf8(folders->TransferGetConfigPath(".")).parent_path())});
  }
  for (const auto &node : operation->inventory_) {
    if (node.notebook_id != notebook_id || !node.is_folder) continue;
    const auto &root = operation->roots_.at(notebook_id);
    const auto config = PathFromUtf8(root.metadata) / PathFromUtf8(node.path) / "vx.json";
    std::string bytes;
    error = SafeRead(PathFromUtf8(root.content), config, bytes);
    if (error != VXCORE_OK) return error;
    operation->configs_.emplace(node.path, std::move(bytes));
  }
  out = std::move(operation);
  return VXCORE_OK;
}

VxCoreError NoteLinkRefresh::Execute() {
  if (executed_) return VXCORE_ERR_INVALID_STATE;
  executed_ = true;
  // Revalidate the complete captured namespace off-thread, not a partial DB view.
  std::vector<NoteLinkNode> current;
  Roots roots;
  for (const auto &root : roots_) {
    std::vector<NoteLinkNode> nodes;
    const auto error = BundledFolderManager::CollectNodeInventoryAtRoot(
        root.first, root.second.content, root.second.metadata, nodes);
    if (error != VXCORE_OK) return error;
    current.insert(current.end(), std::make_move_iterator(nodes.begin()),
                   std::make_move_iterator(nodes.end()));
    roots.emplace(root.first, root.second.content);
  }
  if (current.size() != inventory_.size()) return VXCORE_ERR_INVALID_STATE;
  for (size_t i = 0; i < current.size(); ++i) {
    const auto &a = current[i];
    const auto &b = inventory_[i];
    if (a.notebook_id != b.notebook_id || a.id != b.id || a.path != b.path ||
        a.is_folder != b.is_folder || a.metadata != b.metadata)
      return VXCORE_ERR_INVALID_STATE;
  }
  // A target body can disappear without changing vx.json. New bindings must
  // still name an existing indexed file at worker admission, never its old path.
  for (auto &entry : locations_) {
    auto &location = entry.second;
    if (location.status != NoteLinkStatus::Unique) continue;
    const auto &location_root = roots_.at(location.notebook_id).content;
    if (SafeEntry(PathFromUtf8(location_root),
                  PathFromUtf8(location_root) / PathFromUtf8(location.path),
                  location.is_folder) != VXCORE_OK)
      location.status = NoteLinkStatus::Unavailable;
  }
  const auto &root = roots_.at(notebook_id_);
  const auto paths = BuildPathIndex(inventory_, roots);
  for (const auto &source : inventory_) {
    if (source.notebook_id != notebook_id_ ||
        !NoteLinks::IsTrackableType(extractors_, source.file_type_name) ||
        !NoteLinks::IsOrdinarySource(source))
      continue;
    entries_.push_back({source.id, source.path});
    auto &entry = entries_.back();
    if (std::find(deferred_.begin(), deferred_.end(), source.id) != deferred_.end()) {
      entry.deferred = true;
      continue;
    }
    const auto source_location = locations_.find(source.id);
    if (source_location == locations_.end() ||
        source_location->second.status != NoteLinkStatus::Unique) {
      entry.error = VXCORE_ERR_INVALID_STATE;
      continue;
    }
    const auto parent = SplitPath(source.path).first;
    const auto config_path = PathFromUtf8(root.metadata) / PathFromUtf8(parent) / "vx.json";
    const auto body_path = PathFromUtf8(root.content) / PathFromUtf8(source.path);
    std::string bytes, body;
    entry.error = SafeRead(PathFromUtf8(root.content), config_path, bytes);
    if (entry.error != VXCORE_OK) continue;
    const auto baseline = configs_.find(parent);
    if (baseline == configs_.end() || bytes != baseline->second) {
      entry.error = VXCORE_ERR_INVALID_STATE;
      continue;
    }
    entry.error = SafeRead(PathFromUtf8(root.content), body_path, body);
    if (entry.error != VXCORE_OK) continue;
    // Ciphertext never reaches the decoder; BOM-aware decoding preserves raw bytes.
    std::string utf8;
    const bool encrypted_magic =
        body.size() >= 8 && (std::memcmp(body.data(), "VNOTEE1\0", 8) == 0 ||
                             std::memcmp(body.data(), "VNEKEY1\0", 8) == 0);
    if (encrypted_magic || !DecodeText(body, encodings_, utf8) ||
        utf8.find('\0') != std::string::npos) {
      entry.error = VXCORE_ERR_UNSUPPORTED;
      continue;
    }
    std::vector<NoteLinkBinding> draft, reconciled;
    entry.error = NoteLinks::ReadBindings(source.metadata, draft);
    if (entry.error != VXCORE_OK) continue;
    entry.error = ReconcileSnapshot(source, extractors_, roots, locations_, paths, utf8, draft,
                                    reconciled, &entry.unavailable_count);
    if (entry.error != VXCORE_OK) continue;
    auto json = nlohmann::json::parse(bytes, nullptr, false);
    if (!json.is_object() || !json.contains(kJsonKeyFiles) || !json[kJsonKeyFiles].is_array()) {
      entry.error = VXCORE_ERR_JSON_PARSE;
      continue;
    }
    nlohmann::json *record = nullptr;
    for (auto &file : json[kJsonKeyFiles]) {
      if (file.value(kJsonKeyId, std::string()) == source.id &&
          file.value(kJsonKeyName, std::string()) == PathFilename(source.path)) {
        if (record) {
          record = nullptr;
          break;
        }
        record = &file;
      }
    }
    if (!record) {
      entry.error = VXCORE_ERR_INVALID_STATE;
      continue;
    }
    if (!record->contains(kJsonKeyMetadata)) (*record)[kJsonKeyMetadata] = nlohmann::json::object();
    if ((*record)[kJsonKeyMetadata] != source.metadata) {
      entry.error = VXCORE_ERR_INVALID_STATE;
      continue;
    }
    entry.error = NoteLinks::MergeBindings((*record)[kJsonKeyMetadata], reconciled);
    if (entry.error != VXCORE_OK) continue;
    if ((*record)[kJsonKeyMetadata] == source.metadata) continue;
    if (SafeMatches(PathFromUtf8(root.content), body_path, body) != VXCORE_OK ||
        SafeMatches(PathFromUtf8(root.content), config_path, bytes) != VXCORE_OK) {
      entry.error = VXCORE_ERR_INVALID_STATE;
      continue;
    }
    const auto replacement = json.dump(2);
    entry.error = WriteFileAtomic(config_path, replacement);
    if (entry.error == VXCORE_OK) {
      entry.changed = true;
      baseline->second = replacement;
      entry.error = FlushDirectory(config_path.parent_path());
    }
  }
  return VXCORE_OK;
}

VxCoreError NoteLinkRefresh::Complete(NotebookManager &manager) {
  if (!executed_ || completed_) return VXCORE_ERR_INVALID_STATE;
  completed_ = true;
  auto *notebook = manager.GetNotebook(notebook_id_);
  if (!notebook || notebook->GetRootFolder() != roots_.at(notebook_id_).content)
    return VXCORE_ERR_INVALID_STATE;
  auto *folders = dynamic_cast<BundledFolderManager *>(notebook->GetFolderManager());
  if (!folders) return VXCORE_ERR_INVALID_STATE;
  for (const auto &entry : entries_) {
    if (entry.changed) folders->CompleteNoteLinkSave(entry.path);
  }
  // Refresh scanned authoritative vx.json files; rebuild cache if marked incomplete
  // or to publish any out-of-band vx.json bindings that were unchanged by refresh.
  if (auto *store = notebook->GetMetadataStore()) {
    const auto flag = store->GetNotebookMetadata("note_links_cache_complete");
    if (!flag.has_value() || *flag != "1") {
      notebook->RebuildCache();
    }
  }
  return VXCORE_OK;
}

VxCoreError NoteLinks::Refresh(NotebookManager &manager, const std::string &notebook_id,
                               const std::vector<std::string> &deferred_source_ids,
                               std::vector<NoteLinkRefreshEntry> &out) {
  out.clear();
  std::unique_ptr<NoteLinkRefresh> operation;
  auto error = NoteLinkRefresh::Prepare(manager, notebook_id, deferred_source_ids, operation);
  if (error != VXCORE_OK) return error;
  error = operation->Execute();
  const auto completed = operation->Complete(manager);
  out = operation->Entries();
  return error != VXCORE_OK ? error : completed;
}
}  // namespace vxcore
