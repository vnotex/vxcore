#include "search_manager.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

#include "core/filetype_config.h"
#include "core/folder_manager.h"
#include "core/metadata_store.h"
#include "core/notebook.h"
#include "utils/logger.h"
#include "utils/string_utils.h"
#include "vxcore/notebook_json_keys.h"

namespace vxcore {

SearchManager::SearchManager(Notebook *notebook, const FileTypesConfig *file_types,
                             std::vector<std::string> search_encodings)
    : notebook_(notebook), search_backend_(std::move(search_encodings)), file_types_(file_types) {}

SearchManager::~SearchManager() = default;

void SearchManager::SetWorkQueue(WorkQueue *queue) { search_backend_.SetWorkQueue(queue); }

void SearchManager::SetCancelFlag(const volatile int *flag) {
  cancel_flag_ = flag;
  search_backend_.SetCancelFlag(flag);
}

void SearchManager::SetCancelCallback(VxCoreCancelCallback callback, void *userdata) {
  cancel_cb_ = callback;
  cancel_userdata_ = userdata;
}

bool SearchManager::IsCancelled() const {
  if (cancel_cb_ && cancel_cb_(cancel_userdata_) != 0) {
    return true;
  }
  return cancel_flag_ && *cancel_flag_ != 0;
}

VxCoreError SearchManager::SearchFiles(const std::string &query_json,
                                       const std::string &input_files_json,
                                       FileSearchResult &out_result) {
  try {
    if (IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }

    auto query = SearchFilesQuery::FromJson(notebook_, nlohmann::json::parse(query_json));
    if ((!query.scope.tags.empty() || !query.scope.exclude_tags.empty()) &&
        notebook_->IsEncryptionRecoveryRequired())
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    VXCORE_LOG_DEBUG(
        "SearchManager::SearchFiles: includeFiles=%d includeFolders=%d matchTarget=%d "
        "maxResults=%d",
        query.include_files, query.include_folders, static_cast<int>(query.match_target),
        query.max_results);

    std::vector<SearchFileInfo> matched_files;
    const bool can_early_stop =
        input_files_json.empty() && query.max_results > 0 && query.scope.tags.empty() &&
        query.scope.exclude_tags.empty() && query.scope.date_filter_field.empty() &&
        (query.pattern.empty() || query.match_target == SearchFileMatchTarget::kName);
    if (can_early_stop) {
      std::vector<std::string> lower_path_patterns;
      lower_path_patterns.reserve(query.scope.path_patterns.size());
      for (const auto &pattern : query.scope.path_patterns) {
        lower_path_patterns.push_back(ToLowerString(pattern));
      }
      std::vector<std::string> lower_exclude_path_patterns;
      lower_exclude_path_patterns.reserve(query.scope.exclude_path_patterns.size());
      for (const auto &pattern : query.scope.exclude_path_patterns) {
        lower_exclude_path_patterns.push_back(ToLowerString(pattern));
      }

      FileMatchFilter early_filter;
      early_filter.lower_pattern = ToLowerString(query.pattern);
      early_filter.include_files = query.include_files;
      early_filter.include_folders = query.include_folders;
      early_filter.max_results = query.max_results;

      const std::string start_path =
          query.scope.folder_path.empty() ? "." : query.scope.folder_path;
      const VxCoreError collect_err =
          CollectFilesBfs(start_path, query.scope, lower_path_patterns, lower_exclude_path_patterns,
                          query.include_folders, early_filter, matched_files);
      if (collect_err == VXCORE_ERR_CANCELLED || IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
    } else {
      auto filtered_files =
          FetchFilesToSearch(query.scope, input_files_json, query.include_folders, nullptr, true);
      if (IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
      VXCORE_LOG_DEBUG("SearchManager::SearchFiles: filtered_files count=%zu",
                       filtered_files.size());

      matched_files =
          GetMatchedFilesByPattern(std::move(filtered_files), query.pattern, query.include_files,
                                   query.include_folders, query.match_target, query.max_results);
      if (IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
    }

    auto *folder_mgr = notebook_->GetFolderManager();
    for (auto &file : matched_files) {
      if (IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
      folder_mgr->EnrichSearchMatch(file.path, file.is_folder, file.id, file.created_utc,
                                    file.modified_utc);
    }

    VXCORE_LOG_DEBUG("SearchManager::SearchFiles: matched_files count=%zu", matched_files.size());

    out_result.truncated = static_cast<int>(matched_files.size()) >= query.max_results;
    out_result.files = std::move(matched_files);
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    VXCORE_LOG_ERROR("SearchFiles JSON error");
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("SearchFiles error");
    return VXCORE_ERR_UNKNOWN;
  }
}

void SearchManager::CalculateAbsolutePaths(std::vector<SearchFileInfo> &files) const {
  for (auto &file : files) {
    file.absolute_path = notebook_->GetAbsolutePath(file.path);
  }
}

VxCoreError SearchManager::SearchContent(const std::string &query_json,
                                         const std::string &input_files_json,
                                         ManagedContentSearchResult &out_result) {
  try {
    auto query = SearchContentQuery::FromJson(notebook_, nlohmann::json::parse(query_json));
    if ((!query.scope.tags.empty() || !query.scope.exclude_tags.empty()) &&
        notebook_->IsEncryptionRecoveryRequired())
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    size_t encrypted_skipped = 0;
    std::unordered_set<std::string> encrypted_marked_paths;
    notebook_->GetFolderManager()->GetEncryptedMarkedPaths(encrypted_marked_paths);
    auto filtered_files = FetchFilesToSearch(query.scope, input_files_json, false,
                                             &encrypted_skipped, true, &encrypted_marked_paths);
    FilterDefaultContentFileTypes(filtered_files, query.scope);
    CalculateAbsolutePaths(filtered_files);

    ManagedContentSearchResult result;
    result.encrypted_skipped_count = encrypted_skipped;
    // Keep cancellation checks at the public boundary as well as inside the scan,
    // including empty searches and cancellation after the final chunk completes.
    if (IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }

    ContentSearchResult search_result;
    VxCoreError search_err =
        search_backend_.Search(filtered_files, query.pattern, query.options, query.exclude_patterns,
                               query.max_results, search_result);
    if (search_err == VXCORE_OK && IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    if (search_err == VXCORE_OK) {
      auto *folder_mgr = notebook_->GetFolderManager();
      for (auto &matched : search_result.matched_files) {
        if (matched.id.empty()) {
          int64_t dummy_c = 0;
          int64_t dummy_m = 0;
          folder_mgr->EnrichSearchMatch(matched.path, false, matched.id, dummy_c, dummy_m, false);
        }
      }
      result.content = std::move(search_result);
    } else if (search_err == VXCORE_ERR_CANCELLED) {
      return VXCORE_ERR_CANCELLED;
    } else {
      VXCORE_LOG_WARN("Content search failed with error: %d", search_err);
    }

    out_result = std::move(result);
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    VXCORE_LOG_ERROR("SearchContent JSON error");
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("SearchContent error");
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError SearchManager::SearchContentStreaming(const std::string &query_json,
                                                  const std::string &input_files_json,
                                                  int batch_size,
                                                  const SearchContentBatchFn &on_batch) {
  try {
    auto query = SearchContentQuery::FromJson(notebook_, nlohmann::json::parse(query_json));
    if ((!query.scope.tags.empty() || !query.scope.exclude_tags.empty()) &&
        notebook_->IsEncryptionRecoveryRequired())
      return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    size_t encrypted_skipped = 0;
    std::unordered_set<std::string> encrypted_marked_paths;
    notebook_->GetFolderManager()->GetEncryptedMarkedPaths(encrypted_marked_paths);
    auto filtered_files = FetchFilesToSearch(query.scope, input_files_json, false,
                                             &encrypted_skipped, true, &encrypted_marked_paths);
    FilterDefaultContentFileTypes(filtered_files, query.scope);
    CalculateAbsolutePaths(filtered_files);

    // Guard dispatch, callback delivery and completion in addition to the scan's
    // cancellation checks, so no late batch or success is published after cancel.
    if (IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }

    // Serialize read-only MetadataStore lookups across concurrent drain threads,
    // releasing the lock before invoking on_batch so callbacks can still overlap.
    std::mutex enrich_mutex;

    // Forward native chunk storage without copying occurrence strings. The sink owns
    // representation-specific projection and must finish borrowing before returning.
    SearchBatchEmitFn emit = [&](int batch_index, int total_batches,
                                 std::vector<ContentSearchMatchedFile> &batch_files) {
      if (IsCancelled()) {
        return;
      }
      {
        std::lock_guard<std::mutex> lock(enrich_mutex);
        auto *folder_mgr = notebook_->GetFolderManager();
        for (auto &matched : batch_files) {
          if (matched.id.empty()) {
            int64_t dummy_c = 0;
            int64_t dummy_m = 0;
            folder_mgr->EnrichSearchMatch(matched.path, false, matched.id, dummy_c, dummy_m, false);
          }
        }
      }
      if (IsCancelled()) {
        return;
      }
      on_batch(batch_index, total_batches, batch_files, batch_index == 0 ? encrypted_skipped : 0);
    };

    // No scan chunk exists when every candidate was excluded. Still deliver
    // the exclusion fact; an all-plaintext empty search retains its old shape.
    if (filtered_files.empty() && encrypted_skipped != 0) {
      std::vector<ContentSearchMatchedFile> empty_batch;
      emit(0, 1, empty_batch);
      return IsCancelled() ? VXCORE_ERR_CANCELLED : VXCORE_OK;
    }

    VxCoreError err = search_backend_.SearchStreaming(filtered_files, query.pattern, query.options,
                                                      query.exclude_patterns, batch_size, emit);
    if (err == VXCORE_OK && IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    return err;
  } catch (const nlohmann::json::exception &) {
    VXCORE_LOG_ERROR("SearchContentStreaming JSON error");
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("SearchContentStreaming error");
    return VXCORE_ERR_UNKNOWN;
  }
}

VxCoreError SearchManager::SearchByTags(const std::string &query_json,
                                        const std::string &input_files_json,
                                        FileSearchResult &out_result) {
  try {
    auto query = SearchByTagsQuery::FromJson(notebook_, nlohmann::json::parse(query_json));
    if (notebook_->IsEncryptionRecoveryRequired()) return VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED;
    auto filtered_files =
        FetchFilesToSearch(query.scope, input_files_json, false, nullptr,
                           notebook_->GetType() == NotebookType::Bundled, nullptr, true);

    auto matched_files = GetMatchedFilesByTags(std::move(filtered_files), query.tags,
                                               query.tag_operator, query.max_results);

    out_result.truncated = static_cast<int>(matched_files.size()) >= query.max_results;
    out_result.files = std::move(matched_files);
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    VXCORE_LOG_ERROR("SearchByTags JSON error");
    return VXCORE_ERR_JSON_PARSE;
  } catch (const std::exception &) {
    VXCORE_LOG_ERROR("SearchByTags error");
    return VXCORE_ERR_UNKNOWN;
  }
}

std::vector<SearchFileInfo> SearchManager::GetMatchedFilesByPattern(
    std::vector<SearchFileInfo> filtered_files, const std::string &pattern, bool include_files,
    bool include_folders, SearchFileMatchTarget match_target, int max_results) {
  if (pattern.empty()) {
    std::vector<SearchFileInfo> matched_files;
    for (auto &file : filtered_files) {
      if ((file.is_folder && !include_folders) || (!file.is_folder && !include_files)) {
        continue;
      }
      matched_files.push_back(std::move(file));
      if (static_cast<int>(matched_files.size()) >= max_results) {
        break;
      }
    }
    return matched_files;
  }

  std::vector<SearchFileInfo> name_matches;
  std::vector<SearchFileInfo> path_matches;

  auto lower_pattern = ToLowerString(pattern);

  for (auto &file : filtered_files) {
    if ((file.is_folder && !include_folders) || (!file.is_folder && !include_files)) {
      continue;
    }

    const bool match_name = match_target != SearchFileMatchTarget::kPath;
    const bool match_path = match_target != SearchFileMatchTarget::kName;
    bool name_match = match_name && MatchesPattern(ToLowerString(file.name), lower_pattern);
    bool path_match =
        match_path && !name_match && MatchesPattern(ToLowerString(file.path), lower_pattern);

    if (name_match) {
      name_matches.push_back(std::move(file));
    } else if (path_match) {
      path_matches.push_back(std::move(file));
    }

    if (static_cast<int>(name_matches.size() + path_matches.size()) >= max_results) {
      break;
    }
  }

  std::vector<SearchFileInfo> matched_files;
  matched_files.reserve(
      std::min(static_cast<size_t>(max_results), name_matches.size() + path_matches.size()));
  for (auto &file : name_matches) {
    if (static_cast<int>(matched_files.size()) >= max_results) {
      break;
    }
    matched_files.push_back(std::move(file));
  }
  for (auto &file : path_matches) {
    if (static_cast<int>(matched_files.size()) >= max_results) {
      break;
    }
    matched_files.push_back(std::move(file));
  }

  return matched_files;
}

std::vector<SearchFileInfo> SearchManager::GetMatchedFilesByTags(
    std::vector<SearchFileInfo> filtered_files, const std::vector<std::string> &tags,
    const std::string &tag_operator, int max_results) {
  std::vector<SearchFileInfo> matched_files;
  for (auto &file : filtered_files) {
    if (file.is_folder) {
      continue;
    }

    if (MatchesTags(file.tags, tags, tag_operator)) {
      matched_files.push_back(std::move(file));
      if (static_cast<int>(matched_files.size()) >= max_results) {
        break;
      }
    }
  }
  return matched_files;
}

std::vector<SearchFileInfo> SearchManager::GetAllFiles(
    const SearchScope &scope, const SearchInputFiles *input_files, bool include_folders,
    size_t *encrypted_skipped, bool lightweight_listing,
    const std::unordered_set<std::string> *encrypted_marked_paths) {
  std::vector<SearchFileInfo> result;
  std::vector<std::string> lower_path_patterns;
  lower_path_patterns.reserve(scope.path_patterns.size());
  for (const auto &pattern : scope.path_patterns) {
    lower_path_patterns.push_back(ToLowerString(pattern));
  }

  std::vector<std::string> lower_exclude_path_patterns;
  lower_exclude_path_patterns.reserve(scope.exclude_path_patterns.size());
  for (const auto &pattern : scope.exclude_path_patterns) {
    lower_exclude_path_patterns.push_back(ToLowerString(pattern));
  }

  if (input_files && (!input_files->files.empty() || !input_files->folders.empty())) {
    VXCORE_LOG_DEBUG("SearchManager::GetAllFiles: input_files provided - files=%zu folders=%zu",
                     input_files->files.size(), input_files->folders.size());
    const bool populate_timestamps = !scope.date_filter_field.empty();
    for (const auto &file_path : input_files->files) {
      if (IsCancelled()) {
        return result;
      }
      if (lightweight_listing) {
        FileRecord record;
        VxCoreError err = notebook_->GetFolderManager()->GetFileRecordForSearch(
            file_path, populate_timestamps, record);
        if (err == VXCORE_OK) {
          if (encrypted_skipped &&
              SkipEncryptedCandidate(file_path, record, scope, *encrypted_skipped,
                                     encrypted_marked_paths)) {
            continue;
          }
          result.push_back(SearchFileInfo::FromFileRecord(file_path, record));
        } else {
          VXCORE_LOG_WARN("SearchManager::GetAllFiles: GetFileRecordForSearch failed with error=%d",
                          err);
        }
      } else {
        const FileRecord *record = nullptr;
        VxCoreError err = notebook_->GetFolderManager()->GetFileInfo(file_path, &record);
        if (err == VXCORE_OK) {
          assert(record);
          if (encrypted_skipped &&
              SkipEncryptedCandidate(file_path, *record, scope, *encrypted_skipped,
                                     encrypted_marked_paths)) {
            continue;
          }
          result.push_back(SearchFileInfo::FromFileRecord(file_path, *record));
        } else {
          VXCORE_LOG_WARN("SearchManager::GetAllFiles: GetFileInfo failed with error=%d", err);
        }
      }
    }

    for (const auto &folder_path : input_files->folders) {
      if (CollectFilesInFolder(folder_path, scope, lower_path_patterns, lower_exclude_path_patterns,
                               include_folders, result, encrypted_skipped, nullptr,
                               lightweight_listing,
                               encrypted_marked_paths) == VXCORE_ERR_CANCELLED) {
        return result;
      }
    }
  } else {
    const std::string start_path = scope.folder_path.empty() ? "." : scope.folder_path;
    VXCORE_LOG_DEBUG("SearchManager::GetAllFiles: scanning configured scope");
    CollectFilesInFolder(start_path, scope, lower_path_patterns, lower_exclude_path_patterns,
                         include_folders, result, encrypted_skipped, nullptr, lightweight_listing,
                         encrypted_marked_paths);
  }
  VXCORE_LOG_DEBUG("SearchManager::GetAllFiles: total files collected=%zu", result.size());
  return result;
}

std::vector<SearchFileInfo> SearchManager::FilterFilesByTagsAndDate(
    std::vector<SearchFileInfo> files, const SearchScope &scope) {
  std::vector<SearchFileInfo> result;
  const bool filter_by_created = scope.date_filter_field == "created";
  const bool filter_by_modified = scope.date_filter_field == "modified";
  for (auto &file : files) {
    bool matches = true;

    if (!scope.tags.empty() && !file.is_folder) {
      if (!MatchesTags(file.tags, scope.tags, scope.tag_operator)) {
        matches = false;
      }
    }

    if (matches && !scope.exclude_tags.empty() && !file.is_folder) {
      for (const auto &exclude_tag : scope.exclude_tags) {
        if (std::find(file.tags.begin(), file.tags.end(), exclude_tag) != file.tags.end()) {
          matches = false;
          break;
        }
      }
    }

    if (matches && !scope.date_filter_field.empty()) {
      int64_t timestamp = 0;
      if (filter_by_created) {
        timestamp = file.created_utc;
      } else if (filter_by_modified) {
        timestamp = file.modified_utc;
      }
      if (!MatchesDateFilter(timestamp, scope)) {
        matches = false;
      }
    }

    if (matches) {
      result.push_back(std::move(file));
    }
  }
  return result;
}

VxCoreError SearchManager::CollectFilesInFolder(
    const std::string &folder_path, const SearchScope &scope,
    const std::vector<std::string> &lower_path_patterns,
    const std::vector<std::string> &lower_exclude_path_patterns, bool include_folders,
    std::vector<SearchFileInfo> &out_files, size_t *encrypted_skipped,
    const FileMatchFilter *early_filter, bool lightweight_listing,
    const std::unordered_set<std::string> *encrypted_marked_paths) {
  if (IsCancelled()) {
    return VXCORE_ERR_CANCELLED;
  }
  if (early_filter && static_cast<int>(out_files.size()) >= early_filter->max_results) {
    return VXCORE_OK;
  }
  const auto lower_folder_path = ToLowerString(folder_path);
  if (MatchesPatterns(lower_folder_path, lower_exclude_path_patterns)) {
    return VXCORE_OK;
  }

  const bool populate_timestamps = !scope.date_filter_field.empty();
  FolderManager::FolderContents contents;
  const VxCoreError list_err = lightweight_listing
                                   ? notebook_->GetFolderManager()->ListFolderContentsForSearch(
                                         folder_path, include_folders, populate_timestamps,
                                         contents, [this]() { return IsCancelled(); })
                                   : notebook_->GetFolderManager()->ListFolderContents(
                                         folder_path, include_folders, contents);
  if (list_err == VXCORE_ERR_CANCELLED) {
    return VXCORE_ERR_CANCELLED;
  }
  if (list_err != VXCORE_OK) {
    return VXCORE_OK;
  }

  if (!early_filter || early_filter->include_files) {
    for (const auto &file : contents.files) {
      if (IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
      const auto file_path = ConcatenatePaths(folder_path, file.name);
      const auto lower_file_path = ToLowerString(file_path);
      if (MatchesPatterns(lower_file_path, lower_exclude_path_patterns)) {
        continue;
      }
      if (!lower_path_patterns.empty() && !MatchesPatterns(lower_file_path, lower_path_patterns)) {
        continue;
      }
      if (encrypted_skipped && SkipEncryptedCandidate(file_path, file, scope, *encrypted_skipped,
                                                      encrypted_marked_paths)) {
        continue;
      }
      if (early_filter && !early_filter->lower_pattern.empty() &&
          !MatchesPattern(ToLowerString(file.name), early_filter->lower_pattern)) {
        continue;
      }
      out_files.push_back(SearchFileInfo::FromFileRecord(file_path, file));
      if (early_filter && static_cast<int>(out_files.size()) >= early_filter->max_results) {
        return VXCORE_OK;
      }
    }
  }

  for (const auto &folder : contents.folders) {
    if (IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    if (early_filter && static_cast<int>(out_files.size()) >= early_filter->max_results) {
      return VXCORE_OK;
    }
    std::string subfolder_path = ConcatenatePaths(folder_path, folder.name);
    const auto lower_subfolder_path = ToLowerString(subfolder_path);

    if (MatchesPatterns(lower_subfolder_path, lower_exclude_path_patterns)) {
      continue;
    }

    if (include_folders) {
      const bool matches_early =
          !early_filter ||
          (early_filter->include_folders &&
           (early_filter->lower_pattern.empty() ||
            MatchesPattern(ToLowerString(folder.name), early_filter->lower_pattern)));
      if (matches_early) {
        out_files.push_back(SearchFileInfo::FromFolderRecord(subfolder_path, folder));
        if (early_filter && static_cast<int>(out_files.size()) >= early_filter->max_results) {
          return VXCORE_OK;
        }
      }
    }

    if (scope.recursive) {
      const VxCoreError sub_err = CollectFilesInFolder(
          subfolder_path, scope, lower_path_patterns, lower_exclude_path_patterns, include_folders,
          out_files, encrypted_skipped, early_filter, lightweight_listing, encrypted_marked_paths);
      if (sub_err == VXCORE_ERR_CANCELLED) {
        return VXCORE_ERR_CANCELLED;
      }
      if (early_filter && static_cast<int>(out_files.size()) >= early_filter->max_results) {
        return VXCORE_OK;
      }
    }
  }
  return VXCORE_OK;
}

VxCoreError SearchManager::CollectFilesBfs(
    const std::string &start_folder, const SearchScope &scope,
    const std::vector<std::string> &lower_path_patterns,
    const std::vector<std::string> &lower_exclude_path_patterns, bool include_folders,
    const FileMatchFilter &early_filter, std::vector<SearchFileInfo> &out_files) {
  std::deque<std::string> queue;
  queue.push_back(start_folder);

  while (!queue.empty()) {
    if (IsCancelled()) {
      return VXCORE_ERR_CANCELLED;
    }
    if (static_cast<int>(out_files.size()) >= early_filter.max_results) {
      return VXCORE_OK;
    }

    const std::string folder_path = std::move(queue.front());
    queue.pop_front();

    const auto lower_folder_path = ToLowerString(folder_path);
    if (MatchesPatterns(lower_folder_path, lower_exclude_path_patterns)) {
      continue;
    }

    FolderManager::FolderContents contents;
    const VxCoreError list_err = notebook_->GetFolderManager()->ListFolderContentsForSearch(
        folder_path, include_folders, false, contents, [this]() { return IsCancelled(); });
    if (list_err == VXCORE_ERR_CANCELLED) {
      return VXCORE_ERR_CANCELLED;
    }
    if (list_err != VXCORE_OK) {
      continue;
    }

    if (early_filter.include_files) {
      for (const auto &file : contents.files) {
        if (IsCancelled()) {
          return VXCORE_ERR_CANCELLED;
        }
        const auto file_path = ConcatenatePaths(folder_path, file.name);
        const auto lower_file_path = ToLowerString(file_path);
        if (MatchesPatterns(lower_file_path, lower_exclude_path_patterns)) {
          continue;
        }
        if (!lower_path_patterns.empty() &&
            !MatchesPatterns(lower_file_path, lower_path_patterns)) {
          continue;
        }
        if (!early_filter.lower_pattern.empty() &&
            !MatchesPattern(ToLowerString(file.name), early_filter.lower_pattern)) {
          continue;
        }
        out_files.push_back(SearchFileInfo::FromFileRecord(file_path, file));
        if (static_cast<int>(out_files.size()) >= early_filter.max_results) {
          return VXCORE_OK;
        }
      }
    }

    for (const auto &folder : contents.folders) {
      if (IsCancelled()) {
        return VXCORE_ERR_CANCELLED;
      }
      std::string subfolder_path = ConcatenatePaths(folder_path, folder.name);
      const auto lower_subfolder_path = ToLowerString(subfolder_path);
      if (MatchesPatterns(lower_subfolder_path, lower_exclude_path_patterns)) {
        continue;
      }

      if (include_folders && early_filter.include_folders &&
          (early_filter.lower_pattern.empty() ||
           MatchesPattern(ToLowerString(folder.name), early_filter.lower_pattern))) {
        out_files.push_back(SearchFileInfo::FromFolderRecord(subfolder_path, folder));
        if (static_cast<int>(out_files.size()) >= early_filter.max_results) {
          return VXCORE_OK;
        }
      }

      if (scope.recursive) {
        queue.push_back(std::move(subfolder_path));
      }
    }
  }
  return VXCORE_OK;
}

bool SearchManager::SkipEncryptedCandidate(
    const std::string &path, const FileRecord &record, const SearchScope &scope,
    size_t &encrypted_skipped,
    const std::unordered_set<std::string> *encrypted_marked_paths) const {
  const size_t size = path.size();
  const bool suffix = size >= 4 && path[size - 4] == '.' &&
                      (path[size - 3] == 'v' || path[size - 3] == 'V') &&
                      (path[size - 2] == 'n' || path[size - 2] == 'N') &&
                      (path[size - 1] == 'e' || path[size - 1] == 'E');
  const auto marker = record.metadata.find(kJsonKeyEncrypted);
  bool metadata_marked =
      marker != record.metadata.end() && !(marker->is_boolean() && !marker->get<bool>());
  if (!metadata_marked && encrypted_marked_paths && !encrypted_marked_paths->empty()) {
    const std::string key = NormalizePathForComparison(notebook_->GetCleanRelativePath(path));
    metadata_marked = encrypted_marked_paths->count(key) > 0;
  }
  if (!suffix && !metadata_marked) {
    return false;
  }

  // Count only candidates in the requested tag/date scope. The ordinary
  // traversal and filters remain unchanged, and no protected body is opened.
  if (!MatchesTags(record.tags, scope.tags, scope.tag_operator)) {
    return true;
  }
  for (const auto &tag : scope.exclude_tags) {
    if (std::find(record.tags.begin(), record.tags.end(), tag) != record.tags.end()) {
      return true;
    }
  }
  if (!scope.date_filter_field.empty()) {
    const int64_t timestamp = scope.date_filter_field == "created"    ? record.created_utc
                              : scope.date_filter_field == "modified" ? record.modified_utc
                                                                      : 0;
    if (!MatchesDateFilter(timestamp, scope)) {
      return true;
    }
  }
  ++encrypted_skipped;
  return true;
}

bool SearchManager::MatchesTags(const std::vector<std::string> &file_tags,
                                const std::vector<std::string> &search_tags,
                                const std::string &tag_operator) const {
  if (search_tags.empty()) {
    return true;
  }

  if (tag_operator == "AND") {
    for (const auto &search_tag : search_tags) {
      if (std::find(file_tags.begin(), file_tags.end(), search_tag) == file_tags.end()) {
        return false;
      }
    }
    return true;
  } else {
    for (const auto &search_tag : search_tags) {
      if (std::find(file_tags.begin(), file_tags.end(), search_tag) != file_tags.end()) {
        return true;
      }
    }
    return false;
  }
}

bool SearchManager::MatchesDateFilter(int64_t timestamp, const SearchScope &scope) const {
  if (scope.date_filter_from > 0 && timestamp < scope.date_filter_from) {
    return false;
  }
  if (scope.date_filter_to > 0 && timestamp > scope.date_filter_to) {
    return false;
  }
  return true;
}

void SearchManager::FilterDefaultContentFileTypes(std::vector<SearchFileInfo> &files,
                                                  const SearchScope &scope) const {
  // An explicit pattern is an intentional override, including * or *.* for all types.
  if (!scope.path_patterns.empty() || !file_types_) {
    return;
  }

  files.erase(std::remove_if(files.begin(), files.end(),
                             [this](const SearchFileInfo &file) {
                               const size_t separator = file.path.find_last_of("/\\");
                               const std::string name = file.path.substr(
                                   separator == std::string::npos ? 0 : separator + 1);
                               const size_t dot = name.find_last_of('.');
                               const std::string lookup =
                                   dot == std::string::npos ? name : name.substr(dot + 1);
                               const FileTypeEntry *type = file_types_->GetBySuffix(lookup);
                               return !type || !type->is_searchable;
                             }),
              files.end());
}

std::vector<SearchFileInfo> SearchManager::FetchFilesToSearch(
    const SearchScope &scope, const std::string &input_files_json, bool include_folders,
    size_t *encrypted_skipped, bool lightweight_listing,
    const std::unordered_set<std::string> *encrypted_marked_paths, bool tag_search) {
  SearchInputFiles input_files;
  if (!input_files_json.empty()) {
    auto input_json = nlohmann::json::parse(input_files_json);
    input_files = SearchInputFiles::FromJson(notebook_, input_json);
    VXCORE_LOG_DEBUG(
        "SearchManager::FetchFilesToSearch: parsed input_files - files=%zu folders=%zu",
        input_files.files.size(), input_files.folders.size());
  } else {
    VXCORE_LOG_DEBUG("SearchManager::FetchFilesToSearch: no input_files_json provided");
  }
  auto all_files = GetAllFiles(scope, &input_files, include_folders, encrypted_skipped,
                               lightweight_listing, encrypted_marked_paths);
  if (file_types_ && notebook_->GetType() == NotebookType::Bundled && !all_files.empty() &&
      (tag_search || !scope.tags.empty() || !scope.exclude_tags.empty())) {
    // One read-only snapshot. Search may run on a worker while the explorer
    // hasn't opened yet; parse stale candidates without publishing from here.
    std::unordered_map<std::string, StoreMarkdownTags> cached;
    if (!notebook_->ReadMarkdownTagSnapshot(search_backend_.Encodings(), cached)) {
      throw std::runtime_error("Cannot read Markdown tag index");
    }
    for (auto &file : all_files) {
      if (IsCancelled()) break;
      if (file.is_folder || file.protected_body) continue;
      const auto it = cached.find(file.id);
      notebook_->AppendMarkdownTags(*file_types_, search_backend_.Encodings(), file.path,
                                    it == cached.end() ? nullptr : &it->second, file.tags);
    }
  }
  VXCORE_LOG_DEBUG("SearchManager::FetchFilesToSearch: all_files=%zu before tag/date filter",
                   all_files.size());
  auto result = FilterFilesByTagsAndDate(std::move(all_files), scope);
  VXCORE_LOG_DEBUG("SearchManager::FetchFilesToSearch: after filter=%zu", result.size());
  return result;
}

}  // namespace vxcore
