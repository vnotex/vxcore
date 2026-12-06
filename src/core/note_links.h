#ifndef VXCORE_NOTE_LINKS_H
#define VXCORE_NOTE_LINKS_H

#include <vxcore/vxcore_types.h>
#include <vxcore/vxcore_results.h>

#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace vxcore {
class NotebookManager;

struct NoteLinkSpan;

struct NoteLinkExtractor {
  VxCoreNoteLinkExtractorFn fn = nullptr;
  void *user_data = nullptr;
};
using NoteLinkExtractorMap = std::map<std::string, NoteLinkExtractor>;
struct NoteLinkBinding {
  std::string url;
  std::string target_id;
};

// Complete authoritative inventory entries, including folders and missing bodies.
struct NoteLinkNode {
  std::string notebook_id;
  std::string id;
  std::string path;
  bool is_folder = false;
  nlohmann::json metadata;
  // Owner-thread lowercased file-type registry name, never serialized to metadata.
  std::string file_type_name;
};

enum class NoteLinkStatus { Unique, Unavailable, Ambiguous, PendingMove, RecoveryError };
struct NoteLinkLocation {
  NoteLinkStatus status = NoteLinkStatus::Unavailable;
  std::string notebook_id;
  std::string path;
  std::string target_id;
  std::string pending_transfer_id;
  bool is_folder = false;
};
struct NoteLinkEdge {
  std::string source_notebook_id;
  std::string source_id;
  std::string source_path;
  std::string url;
  NoteLinkLocation target;
};
struct NoteLinkRefreshEntry {
  std::string source_id;
  std::string path;
  VxCoreError error = VXCORE_OK;
  bool deferred = false;
  bool changed = false;
  size_t unavailable_count = 0;
};
class NoteLinkRefresh {
 public:
  static VxCoreError Prepare(NotebookManager &manager, const std::string &notebook_id,
                             const std::vector<std::string> &deferred,
                             std::unique_ptr<NoteLinkRefresh> &out);
  VxCoreError Execute();
  VxCoreError Complete(NotebookManager &manager);
  const std::vector<NoteLinkRefreshEntry> &Entries() const { return entries_; }

 private:
  struct Root {
    std::string content, metadata;
  };
  std::string notebook_id_;
  std::vector<NoteLinkNode> inventory_;
  std::map<std::string, Root> roots_;
  std::map<std::string, NoteLinkLocation> locations_;
  std::map<std::string, std::string> configs_;
  std::vector<std::string> deferred_;
  std::vector<std::string> encodings_;
  std::vector<NoteLinkRefreshEntry> entries_;
  NoteLinkExtractorMap extractors_;
  bool executed_ = false, completed_ = false;
};

class NoteLinks {
 public:
  // Invalid/duplicate URL entries are errors, never dropped or rebound.
  static VxCoreError ReadBindings(const nlohmann::json &metadata,
                                  std::vector<NoteLinkBinding> &out);
  static VxCoreError MergeBindings(nlohmann::json &metadata,
                                   const std::vector<NoteLinkBinding> &bindings);
  // Protection-only predicate; file_type_name + registered extractors select source eligibility.
  static bool IsOrdinarySource(const NoteLinkNode &node);
  static bool IsTrackableType(const NoteLinkExtractorMap &extractors,
                              const std::string &lower_file_type_name);
  static VxCoreError ExtractSpans(const NoteLinkExtractorMap &extractors,
                                  const std::string &lower_file_type_name,
                                  const std::string &utf8, std::vector<NoteLinkSpan> &out);
  static VxCoreError GetBindings(NotebookManager &manager, const std::string &notebook_id,
                                 const std::string &path, const std::string &source_id,
                                 std::vector<NoteLinkBinding> &out);
  static VxCoreError Reconcile(NotebookManager &manager, const std::string &notebook_id,
                               const std::string &source_path, const std::string &source_id,
                               const std::string &utf8, const std::vector<NoteLinkBinding> &draft,
                               std::vector<NoteLinkBinding> &out, size_t *unavailable = nullptr,
                               bool draft_is_complete = false);
  static VxCoreError SyncFile(NotebookManager &manager, const std::string &notebook_id,
                              const std::string &source_path, const std::string &source_id,
                              const std::string &utf8, const std::vector<NoteLinkBinding> &draft,
                              bool draft_is_complete, bool &out_changed);
  static VxCoreError Query(NotebookManager &manager, const std::string &node_id, bool incoming,
                           std::vector<NoteLinkEdge> &out);
  // Explicit consent and exclusion of dirty/active-save sources are caller policy.
  // Runs under the same exclusive notebook IO gate as ordinary saves.
  static VxCoreError Refresh(NotebookManager &manager, const std::string &notebook_id,
                             const std::vector<std::string> &deferred_source_ids,
                             std::vector<NoteLinkRefreshEntry> &out);
};
}  // namespace vxcore
#endif
