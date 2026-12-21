#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/context.h"
#include "core/work_queue.h"
#include "nlohmann/json.hpp"
#include "search/simple_search_backend.h"
#include "test_utils.h"
#include "vxcore/vxcore.h"

int test_search_files_basic() {
  std::cout << "  Running test_search_files_basic..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_basic"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_basic").c_str(),
                               "{\"name\":\"Test Search Basic\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.txt", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "subfolder", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(folder_id);

  const char *query_json = R"({
    "pattern": "*.md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);
  ASSERT(json_results["matches"].is_array());
  ASSERT(json_results["matches"].size() == 2);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_basic"));
  std::cout << "  âœ“ test_search_files_basic passed" << std::endl;
  return 0;
}

int test_search_files_include_folders() {
  std::cout << "  Running test_search_files_include_folders..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_folders"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_folders").c_str(),
                               "{\"name\":\"Test Search Folders\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *docs_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &docs_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(docs_id);

  char *images_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "images", &images_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(images_id);

  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": true,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 3);

  int file_count = 0;
  int folder_count = 0;
  for (const auto &item : json_results["matches"]) {
    if (item["type"].get<std::string>() == "folder") {
      folder_count++;
    } else {
      file_count++;
    }
  }
  ASSERT(file_count == 1);
  ASSERT(folder_count == 2);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_folders"));
  std::cout << "  âœ“ test_search_files_include_folders passed" << std::endl;
  return 0;
}

int test_search_files_match_target() {
  std::cout << "  Running test_search_files_match_target..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_match_target"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_match_target").c_str(),
                               "{\"name\":\"Test Search Match Target\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *needle_folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "needle", &needle_folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(needle_folder_id);

  char *nested_file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "needle", "other.md", &nested_file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(nested_file_id);

  char *matching_file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "actual-needle.md", &matching_file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(matching_file_id);

  char *matching_folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "actual-folder", &matching_folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(matching_folder_id);

  const char *name_query = R"({
    "pattern": "actual",
    "includeFiles": true,
    "includeFolders": false,
    "matchTarget": "name",
    "maxResults": 100
  })";
  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, name_query, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);
  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 1);
  ASSERT(json_results["matches"][0]["path"].get<std::string>() == "actual-needle.md");
  vxcore_string_free(results);

  const char *path_query = R"({
    "pattern": "needle/",
    "includeFiles": true,
    "includeFolders": false,
    "matchTarget": "path",
    "maxResults": 100
  })";
  results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, path_query, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);
  json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 1);
  ASSERT(json_results["matches"][0]["path"].get<std::string>() == "needle/other.md");
  vxcore_string_free(results);

  const char *legacy_query = R"({
    "pattern": "needle",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100
  })";
  results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, legacy_query, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);
  json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);
  vxcore_string_free(results);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_match_target"));
  std::cout << "  ✓ test_search_files_match_target passed" << std::endl;
  return 0;
}

int test_search_files_pattern_matching() {
  std::cout << "  Running test_search_files_pattern_matching..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_pattern"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_pattern").c_str(),
                               "{\"name\":\"Test Search Pattern\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *readme_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &readme_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(readme_id);

  char *todo_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "todo.txt", &todo_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(todo_id);

  char *notes_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.md", &notes_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(notes_id);

  char *subfolder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "subfolder", &subfolder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(subfolder_id);

  char *deep_readme_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "subfolder", "deep_readme.md", &deep_readme_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(deep_readme_id);

  const char *query_json = R"({
    "pattern": "readme",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  bool found_readme = false;
  bool found_deep_readme = false;
  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    if (path.find("readme.md") != std::string::npos) {
      found_readme = true;
    }
    if (path.find("deep_readme.md") != std::string::npos) {
      found_deep_readme = true;
    }
  }
  ASSERT(found_readme);
  ASSERT(found_deep_readme);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_pattern"));
  std::cout << "  âœ“ test_search_files_pattern_matching passed" << std::endl;
  return 0;
}

int test_search_files_name_vs_path_ranking() {
  std::cout << "  Running test_search_files_name_vs_path_ranking..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_ranking"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_ranking").c_str(),
                               "{\"name\":\"Test Search Ranking\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *other_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "other.md", &other_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(other_id);

  char *readme_folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "readme", &readme_folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(readme_folder_id);

  char *file_in_readme_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "readme", "file.md", &file_in_readme_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_in_readme_id);

  char *readme_file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &readme_file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(readme_file_id);

  const char *query_json = R"({
    "pattern": "readme",
    "includeFiles": true,
    "includeFolders": true,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() >= 2);

  int first_name_match_index = -1;
  int first_path_match_index = -1;

  for (size_t i = 0; i < json_results["matches"].size(); i++) {
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string name = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);

    bool name_has_readme = (name.find("readme") != std::string::npos);
    bool path_has_readme = (path.find("readme") != std::string::npos);

    if (name_has_readme && first_name_match_index == -1) {
      first_name_match_index = static_cast<int>(i);
    }
    if (!name_has_readme && path_has_readme && first_path_match_index == -1) {
      first_path_match_index = static_cast<int>(i);
    }
  }

  if (first_name_match_index != -1 && first_path_match_index != -1) {
    ASSERT(first_name_match_index < first_path_match_index);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_ranking"));
  std::cout << "  âœ“ test_search_files_name_vs_path_ranking passed" << std::endl;
  return 0;
}

int test_search_files_exclude_patterns() {
  std::cout << "  Running test_search_files_exclude_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_exclude"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_exclude").c_str(),
                               "{\"name\":\"Test Search Exclude\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *node_modules_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "node_modules", &node_modules_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(node_modules_id);

  char *lib_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "node_modules", "lib.js", &lib_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(lib_id);

  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true,
      "excludePatterns": ["node_modules"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    ASSERT(path.find("node_modules") == std::string::npos);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_exclude"));
  std::cout << "  âœ“ test_search_files_exclude_patterns passed" << std::endl;
  return 0;
}

int test_search_files_max_results() {
  std::cout << "  Running test_search_files_max_results..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_max"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_max").c_str(),
                               "{\"name\":\"Test Search Max\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 1; i <= 10; i++) {
    char *file_id = nullptr;
    std::string filename = "file" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", filename.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
  }

  const char *query_json = R"({
    "pattern": "*.md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 5,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 5);
  ASSERT(json_results["matches"].size() == 5);
  ASSERT(json_results["truncated"].get<bool>() == true);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_max"));
  std::cout << "  âœ“ test_search_files_max_results passed" << std::endl;
  return 0;
}

int test_search_by_tags_single_tag() {
  std::cout << "  Running test_search_by_tags_single_tag..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_single"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_single").c_str(),
                               "{\"name\":\"Test Search Tags Single\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file3.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "todo");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file3.md", "todo");
  ASSERT_EQ(err, VXCORE_OK);

  write_file(get_test_path("test_search_tags_single") + "/file3.md",
             "---\ntags: [reading]\n---\n#ideas/new #ideas/new\n");
  char *combined = nullptr;
  ASSERT_EQ(vxcore_search_by_tags(ctx, notebook_id,
                                  R"({"tags":["todo","reading","ideas/new"],"operator":"AND"})",
                                  nullptr, &combined),
            VXCORE_OK);
  const auto combined_result = nlohmann::json::parse(combined);
  vxcore_string_free(combined);
  ASSERT_EQ(combined_result.at("matchCount").get<int>(), 1);
  ASSERT_EQ(combined_result.at("matches")[0].at("tags").size(), 3u);

  const char *query_json = R"({
    "tags": ["important"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);
  ASSERT(json_results["matches"].size() == 2);

  for (const auto &item : json_results["matches"]) {
    ASSERT(item["type"].get<std::string>() == "file");
    auto tags = item["tags"];
    ASSERT(tags.is_array());
    ASSERT(std::find(tags.begin(), tags.end(), "important") != tags.end());
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_single"));
  std::cout << "  âœ“ test_search_by_tags_single_tag passed" << std::endl;
  return 0;
}

int test_search_by_tags_and_operator() {
  std::cout << "  Running test_search_by_tags_and_operator..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_and"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_and").c_str(),
                               "{\"name\":\"Test Search Tags AND\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file3.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "urgent");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "urgent");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file3.md", "urgent");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["important", "urgent"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 1);
  ASSERT(json_results["matches"].size() == 1);

  auto &item = json_results["matches"][0];
  std::string path = item["path"].get<std::string>();
  ASSERT(path.find("file1.md") != std::string::npos);

  auto tags = item["tags"];
  ASSERT(std::find(tags.begin(), tags.end(), "important") != tags.end());
  ASSERT(std::find(tags.begin(), tags.end(), "urgent") != tags.end());

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_and"));
  std::cout << "  âœ“ test_search_by_tags_and_operator passed" << std::endl;
  return 0;
}

int test_search_by_tags_or_operator() {
  std::cout << "  Running test_search_by_tags_or_operator..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_or"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_or").c_str(),
                               "{\"name\":\"Test Search Tags OR\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file3.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "urgent");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "todo");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "urgent");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file3.md", "todo");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["important", "urgent"],
    "operator": "OR",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);
  ASSERT(json_results["matches"].size() == 2);

  bool found_file1 = false;
  bool found_file2 = false;
  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    if (path.find("file1.md") != std::string::npos) {
      found_file1 = true;
    }
    if (path.find("file2.md") != std::string::npos) {
      found_file2 = true;
    }
  }
  ASSERT(found_file1);
  ASSERT(found_file2);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_or"));
  std::cout << "  âœ“ test_search_by_tags_or_operator passed" << std::endl;
  return 0;
}

int test_search_by_tags_recursive() {
  std::cout << "  Running test_search_by_tags_recursive..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_recursive"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_recursive").c_str(),
                               "{\"name\":\"Test Search Tags Recursive\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *subfolder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "subfolder", &subfolder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(subfolder_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "subfolder", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  err = vxcore_tag_create(ctx, notebook_id, "project");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "project");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "subfolder/file2.md", "project");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["project"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_recursive"));
  std::cout << "  âœ“ test_search_by_tags_recursive passed" << std::endl;
  return 0;
}

int test_search_by_tags_with_exclude_patterns() {
  std::cout << "  Running test_search_by_tags_with_exclude_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_exclude"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_exclude").c_str(),
                               "{\"name\":\"Test Search Tags Exclude\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *archive_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "archive", &archive_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(archive_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "archive", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "archive/file2.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["important"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true,
      "excludePatterns": ["archive"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 1);

  auto &item = json_results["matches"][0];
  std::string path = item["path"].get<std::string>();
  ASSERT(path.find("file1.md") != std::string::npos);
  ASSERT(path.find("archive") == std::string::npos);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_exclude"));
  std::cout << "  âœ“ test_search_by_tags_with_exclude_patterns passed" << std::endl;
  return 0;
}

int test_search_by_tags_max_results() {
  std::cout << "  Running test_search_by_tags_max_results..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_max"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_max").c_str(),
                               "{\"name\":\"Test Search Tags Max\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "test");
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 1; i <= 10; i++) {
    char *file_id = nullptr;
    std::string filename = "file" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", filename.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);

    err = vxcore_file_tag(ctx, notebook_id, filename.c_str(), "test");
    ASSERT_EQ(err, VXCORE_OK);
  }

  const char *query_json = R"({
    "tags": ["test"],
    "operator": "AND",
    "maxResults": 5,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 5);
  ASSERT(json_results["matches"].size() == 5);
  ASSERT(json_results["truncated"].get<bool>() == true);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_max"));
  std::cout << "  âœ“ test_search_by_tags_max_results passed" << std::endl;
  return 0;
}

int test_search_by_tags_empty_results() {
  std::cout << "  Running test_search_by_tags_empty_results..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_empty"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_empty").c_str(),
                               "{\"name\":\"Test Search Tags Empty\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  err = vxcore_tag_create(ctx, notebook_id, "existing");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "existing");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["nonexistent"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 0);
  ASSERT(json_results["matches"].size() == 0);
  ASSERT(json_results["truncated"].get<bool>() == false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_empty"));
  std::cout << "  âœ“ test_search_by_tags_empty_results passed" << std::endl;
  return 0;
}

int test_search_files_with_file_patterns() {
  std::cout << "  Running test_search_files_with_file_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_file_patterns"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_file_patterns").c_str(),
                               "{\"name\":\"Test Search File Patterns\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "todo.txt", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  char *file4_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "script.py", &file4_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file4_id);

  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false,
      "filePatterns": ["*.md"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    ASSERT(path.find(".md") != std::string::npos);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_file_patterns"));
  std::cout << "  âœ“ test_search_files_with_file_patterns passed" << std::endl;
  return 0;
}

int test_search_files_file_patterns_recursive() {
  std::cout << "  Running test_search_files_file_patterns_recursive..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_file_patterns_recursive"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_file_patterns_recursive").c_str(),
                               "{\"name\":\"Test Search File Patterns Recursive\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "root.cpp", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "root.h", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  char *subfolder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "src", &subfolder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(subfolder_id);

  char *file4_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "src", "main.cpp", &file4_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file4_id);

  char *file5_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "src", "utils.h", &file5_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file5_id);

  char *file6_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "src", "notes.txt", &file6_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file6_id);

  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true,
      "filePatterns": ["*.cpp", "*.h"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 4);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    bool is_cpp = path.find(".cpp") != std::string::npos;
    bool is_h = path.find(".h") != std::string::npos;
    ASSERT(is_cpp || is_h);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_file_patterns_recursive"));
  std::cout << "  âœ“ test_search_files_file_patterns_recursive passed" << std::endl;
  return 0;
}

int test_search_by_tags_with_file_patterns() {
  std::cout << "  Running test_search_by_tags_with_file_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_tags_file_patterns"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_tags_file_patterns").c_str(),
                               "{\"name\":\"Test Search Tags File Patterns\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "doc1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "doc2.txt", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "doc3.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "doc1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "doc2.txt", "important");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "doc3.md", "important");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["important"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false,
      "filePatterns": ["*.md"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    ASSERT(path.find(".md") != std::string::npos);
    auto tags = item["tags"];
    ASSERT(std::find(tags.begin(), tags.end(), "important") != tags.end());
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_tags_file_patterns"));
  std::cout << "  âœ“ test_search_by_tags_with_file_patterns passed" << std::endl;
  return 0;
}

int test_search_file_and_exclude_patterns() {
  std::cout << "  Running test_search_file_and_exclude_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_include_exclude"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_include_exclude").c_str(),
                               "{\"name\":\"Test Search Include Exclude\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.cpp", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "main.cpp", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "utils.h", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  char *file4_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &file4_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file4_id);

  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false,
      "filePatterns": ["*.cpp", "*.h"],
      "excludePatterns": ["test.cpp"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 2);

  bool found_main = false;
  bool found_utils = false;
  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    ASSERT(path.find("test.cpp") == std::string::npos);
    ASSERT(path.find("readme.md") == std::string::npos);
    if (path.find("main.cpp") != std::string::npos) {
      found_main = true;
    }
    if (path.find("utils.h") != std::string::npos) {
      found_utils = true;
    }
  }
  ASSERT(found_main);
  ASSERT(found_utils);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_include_exclude"));
  std::cout << "  âœ“ test_search_file_and_exclude_patterns passed" << std::endl;
  return 0;
}

int test_search_content_exclude_patterns() {
  std::cout << "  Running test_search_content_exclude_patterns..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_exclude"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_exclude").c_str(),
                               "{\"name\":\"Test Content Exclude\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "compiler.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "tutorial.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  const char *query_json = R"({
    "pattern": "compiler",
    "excludePatterns": ["gcc"],
    "caseSensitive": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_exclude"));
  std::cout << "  âœ“ test_search_content_exclude_patterns passed" << std::endl;
  return 0;
}

// Thread-safe accumulator for vxcore_search_content_streaming C-API callbacks. Batches are
// stored by batch_index (NOT arrival order) so they can be reassembled in input-file order.
struct CApiStreamCollector {
  std::mutex mu;
  std::map<int, nlohmann::json> by_index;  // batch_index -> parsed batch_json
  int total_batches = -1;
  int callback_count = 0;

  // Reassemble every matched file across all batches, in ascending batch_index order.
  std::vector<nlohmann::json> reassembleMatches() {
    std::vector<nlohmann::json> out;
    for (const auto &kv : by_index) {
      for (const auto &mf : kv.second["matches"]) {
        out.push_back(mf);
      }
    }
    return out;
  }
};

static void capi_stream_cb(int batch_index, int total_batches, const char *batch_json,
                           void *userdata) {
  auto *c = static_cast<CApiStreamCollector *>(userdata);
  // batch_json is valid only for the callback's duration — parse/copy before returning.
  nlohmann::json parsed = nlohmann::json::parse(batch_json);
  std::lock_guard<std::mutex> lock(c->mu);
  c->total_batches = total_batches;
  ++c->callback_count;
  c->by_index[batch_index] = std::move(parsed);
}

static std::string typed_string(VxCoreUtf8View text) {
  return std::string(text.data ? text.data : "", text.size);
}

// Test-only projections compare the typed contract with the retained public JSON API.
static nlohmann::json typed_content_json(const VxCoreContentSearchView &view) {
  nlohmann::json result = {{"matchCount", view.file_count},
                           {"truncated", view.truncated != 0},
                           {"matches", nlohmann::json::array()}};
  if (view.encrypted_skipped_count != 0) {
    result["encryptedSkippedCount"] = view.encrypted_skipped_count;
  }
  for (size_t i = 0; i < view.file_count; ++i) {
    const auto &file = view.files[i];
    nlohmann::json item = {{"path", typed_string(file.path)},
                           {"id", typed_string(file.id)},
                           {"matchCount", file.match_count},
                           {"matches", nlohmann::json::array()}};
    for (size_t j = 0; j < file.match_count; ++j) {
      const auto &match = file.matches[j];
      item["matches"].push_back({{"lineNumber", match.line_number},
                                 {"columnStart", match.column_start},
                                 {"columnEnd", match.column_end},
                                 {"lineText", typed_string(match.line_text)}});
    }
    result["matches"].push_back(std::move(item));
  }
  return result;
}

static nlohmann::json typed_file_json(const VxCoreFileSearchView &view) {
  nlohmann::json result = {{"matchCount", view.file_count},
                           {"truncated", view.truncated != 0},
                           {"matches", nlohmann::json::array()}};
  for (size_t i = 0; i < view.file_count; ++i) {
    const auto &file = view.files[i];
    nlohmann::json tags = nlohmann::json::array();
    for (size_t j = 0; j < file.tag_count; ++j) {
      tags.push_back(typed_string(file.tags[j]));
    }
    result["matches"].push_back({{"type", file.is_folder ? "folder" : "file"},
                                 {"path", typed_string(file.path)},
                                 {"absolute_path", typed_string(file.absolute_path)},
                                 {"id", typed_string(file.id)},
                                 {"createdUtc", file.created_utc},
                                 {"modifiedUtc", file.modified_utc},
                                 {"tags", std::move(tags)}});
  }
  return result;
}

static void typed_stream_cb(int index, int total, const VxCoreContentSearchView *view,
                            void *userdata) noexcept {
  auto *collector = static_cast<CApiStreamCollector *>(userdata);
  try {
    auto snapshot = typed_content_json(*view);
    std::lock_guard<std::mutex> guard(collector->mu);
    collector->total_batches = total;
    ++collector->callback_count;
    collector->by_index[index] = std::move(snapshot);
  } catch (...) {
    std::terminate();  // A test collector must not silently lose a callback or cross the C ABI.
  }
}

int test_typed_search_owners_and_errors() {
  const std::string root = get_test_path("typed_search_owners");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Typed owners"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  const std::string name = u8"\u7b14\u8bb0.md";
  const std::string line = u8"\U0001f600needle needle";
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", name.c_str(), &id), VXCORE_OK);
  const std::string file_id = id;
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "folder", &id), VXCORE_OK);
  vxcore_string_free(id);
  write_file(root + "/" + name, line + "\n");
  ASSERT_EQ(vxcore_tag_create(ctx, notebook_id, u8"\u6807\u7b7e"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(ctx, notebook_id, "second"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_tag(ctx, notebook_id, name.c_str(), u8"\u6807\u7b7e"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_tag(ctx, notebook_id, name.c_str(), "second"), VXCORE_OK);

  const char *files_query = R"({"pattern":"*","includeFolders":true,"maxResults":100})";
  VxCoreFileSearchResult *raw_files = nullptr;
  ASSERT_EQ(vxcore_search_files_typed(ctx, notebook_id, files_query, nullptr, &raw_files),
            VXCORE_OK);
  std::unique_ptr<VxCoreFileSearchResult, decltype(&vxcore_file_search_result_free)> files(
      raw_files, vxcore_file_search_result_free);
  const auto *files_view = vxcore_file_search_result_view(files.get());
  ASSERT_NOT_NULL(files_view);
  ASSERT_EQ(files_view->file_count, size_t(2));
  char *json = nullptr;
  ASSERT_EQ(vxcore_search_files(ctx, notebook_id, files_query, nullptr, &json), VXCORE_OK);
  const auto files_expected = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT_TRUE(typed_file_json(*files_view) == files_expected);

  const auto tags_query = nlohmann::json({{"tags", {u8"\u6807\u7b7e"}}, {"maxResults", 1}}).dump();
  VxCoreFileSearchResult *raw_tags = nullptr;
  ASSERT_EQ(vxcore_search_by_tags_typed(ctx, notebook_id, tags_query.c_str(), nullptr, &raw_tags),
            VXCORE_OK);
  std::unique_ptr<VxCoreFileSearchResult, decltype(&vxcore_file_search_result_free)> tags(
      raw_tags, vxcore_file_search_result_free);
  const auto *tags_view = vxcore_file_search_result_view(tags.get());
  ASSERT_EQ(tags_view->file_count, size_t(1));
  ASSERT_EQ(tags_view->files[0].tag_count, size_t(2));
  ASSERT_EQ(typed_string(tags_view->files[0].id), file_id);
  ASSERT_TRUE(tags_view->truncated != 0);
  ASSERT_EQ(vxcore_search_by_tags(ctx, notebook_id, tags_query.c_str(), nullptr, &json), VXCORE_OK);
  const auto tags_expected = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT_TRUE(typed_file_json(*tags_view) == tags_expected);

  const char *content_query = R"({"pattern":"needle","maxResults":0})";
  VxCoreContentSearchResult *raw_content = nullptr;
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, content_query, nullptr, &raw_content),
            VXCORE_OK);
  std::unique_ptr<VxCoreContentSearchResult, decltype(&vxcore_content_search_result_free)> content(
      raw_content, vxcore_content_search_result_free);
  const auto *content_view = vxcore_content_search_result_view(content.get());
  ASSERT_EQ(content_view->file_count, size_t(1));
  ASSERT_EQ(content_view->files[0].match_count, size_t(2));
  ASSERT_EQ(content_view->files[0].matches[0].column_start, 2);
  ASSERT_EQ(content_view->files[0].matches[0].column_end, 8);
  ASSERT_EQ(typed_string(content_view->files[0].matches[0].line_text), line);
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, content_query, nullptr, &json), VXCORE_OK);
  const auto content_expected = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT_TRUE(typed_content_json(*content_view) == content_expected);

  VxCoreContentSearchResult *capped = nullptr;
  ASSERT_EQ(
      vxcore_search_content_ex_typed(ctx, notebook_id, R"({"pattern":"needle","maxResults":1})",
                                     nullptr, nullptr, &capped),
      VXCORE_OK);
  ASSERT_TRUE(vxcore_content_search_result_view(capped)->truncated != 0);
  ASSERT_EQ(vxcore_content_search_result_view(capped)->files[0].match_count, size_t(1));
  vxcore_content_search_result_free(capped);

  // Every valid output is reset without reading/freeing its incoming owner. Existing
  // owners remain readable after errors and after a successful empty replacement.
  for (auto function : {vxcore_search_files_typed, vxcore_search_by_tags_typed}) {
    auto *output = files.get();
    ASSERT_EQ(function(nullptr, notebook_id, "{}", nullptr, &output), VXCORE_ERR_NULL_POINTER);
    ASSERT_NULL(output);
    output = files.get();
    ASSERT_EQ(function(ctx, "missing-notebook", "{}", nullptr, &output), VXCORE_ERR_NOT_FOUND);
    ASSERT_NULL(output);
    output = files.get();
    ASSERT_EQ(function(ctx, notebook_id, "{", nullptr, &output), VXCORE_ERR_JSON_PARSE);
    ASSERT_NULL(output);
    ASSERT_EQ(function(ctx, notebook_id, "{}", nullptr, nullptr), VXCORE_ERR_NULL_POINTER);
    ASSERT_TRUE(typed_file_json(*files_view) == files_expected);
  }
  auto *empty_files = files.get();
  ASSERT_EQ(vxcore_search_files_typed(ctx, notebook_id, R"({"pattern":"no-such-file"})", nullptr,
                                      &empty_files),
            VXCORE_OK);
  ASSERT_NOT_NULL(empty_files);
  ASSERT_EQ(vxcore_file_search_result_view(empty_files)->file_count, size_t(0));
  vxcore_file_search_result_free(empty_files);
  auto *output = content.get();
  ASSERT_EQ(vxcore_search_content_typed(nullptr, notebook_id, content_query, nullptr, &output),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(output);
  output = content.get();
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, "{", nullptr, &output),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_NULL(output);
  output = content.get();
  volatile int cancel = 1;
  ASSERT_EQ(
      vxcore_search_content_ex_typed(ctx, notebook_id, content_query, nullptr, &cancel, &output),
      VXCORE_ERR_CANCELLED);
  ASSERT_NULL(output);
  ASSERT_EQ(
      vxcore_search_content_ex_typed(ctx, notebook_id, content_query, nullptr, nullptr, nullptr),
      VXCORE_ERR_NULL_POINTER);
  output = content.get();
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, R"({"pattern":"no-such-content"})",
                                        nullptr, &output),
            VXCORE_OK);
  ASSERT_NOT_NULL(output);
  ASSERT_EQ(vxcore_content_search_result_view(output)->file_count, size_t(0));
  vxcore_content_search_result_free(output);
  ASSERT_NULL(vxcore_file_search_result_view(nullptr));
  ASSERT_NULL(vxcore_content_search_result_view(nullptr));
  vxcore_file_search_result_free(nullptr);
  vxcore_content_search_result_free(nullptr);

  write_file(root + "/" + name, "changed after acquisition\n");
  ASSERT_EQ(vxcore_file_untag(ctx, notebook_id, name.c_str(), "second"), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  // Owners contain no notebook/config/SQLite/context pointers, including nested strings.
  ASSERT_TRUE(typed_file_json(*files_view) == files_expected);
  ASSERT_TRUE(typed_file_json(*tags_view) == tags_expected);
  ASSERT_TRUE(typed_content_json(*content_view) == content_expected);
  cleanup_test_dir(root);
  return 0;
}

struct TypedInterleavedCollector {
  CApiStreamCollector collected;
  std::condition_variable later;
  bool later_arrived = false;
  bool timed_out = false;
  std::vector<int> arrival_order;
};

static void typed_interleaved_cb(int index, int total, const VxCoreContentSearchView *batch,
                                 void *userdata) noexcept {
  auto *state = static_cast<TypedInterleavedCollector *>(userdata);
  try {
    // Keep batch zero's borrowed text alive across another concurrent callback.
    std::unique_lock<std::mutex> lock(state->collected.mu);
    if (index == 0) {
      state->timed_out = !state->later.wait_for(lock, std::chrono::seconds(5),
                                                [&]() { return state->later_arrived; });
    } else {
      state->later_arrived = true;
      state->later.notify_all();
    }
    state->arrival_order.push_back(index);
    state->collected.by_index[index] = typed_content_json(*batch);
    state->collected.total_batches = total;
    ++state->collected.callback_count;
  } catch (...) {
    std::terminate();
  }
}

int test_typed_streaming_interleaving_and_boundaries() {
  const std::string root = get_test_path("typed_search_streaming");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Typed streaming"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  for (const char *name : {"first.md", "empty.md", "last.md", "protected.md"}) {
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", name, &id), VXCORE_OK);
    vxcore_string_free(id);
    write_file(root + "/" + name,
               std::string(name) == "empty.md" ? "no match\n" : "needle needle\n");
  }
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id, "protected.md", R"({"encrypted":true})"),
            VXCORE_OK);
  const char *input = R"({"files":["first.md","empty.md","last.md","protected.md"]})";
  const char *query = R"({"pattern":"needle","maxResults":1})";

  TypedInterleavedCollector interleaved;
  std::atomic<bool> stop{false};
  std::thread drainer([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      vxcore_work_queue_process_next(ctx, "vxcore.search", 10);
    }
  });
  const auto err = vxcore_search_content_streaming_typed(
      ctx, notebook_id, query, input, 1, typed_interleaved_cb, &interleaved, nullptr);
  stop.store(true, std::memory_order_release);
  drainer.join();
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_FALSE(interleaved.timed_out);
  ASSERT_EQ(interleaved.collected.callback_count, 3);
  ASSERT_EQ(interleaved.collected.total_batches, 3);
  ASSERT_TRUE(interleaved.arrival_order.front() != 0);
  const auto &batches = interleaved.collected.by_index;
  ASSERT_EQ(batches.at(0)["encryptedSkippedCount"].get<int>(), 1);
  ASSERT_FALSE(batches.at(1).contains("encryptedSkippedCount"));
  ASSERT_FALSE(batches.at(2).contains("encryptedSkippedCount"));
  ASSERT_EQ(batches.at(0)["matches"][0]["matches"].size(), size_t(2));
  ASSERT_EQ(batches.at(1)["matchCount"].get<int>(), 0);  // Empty chunk still completes.
  for (const auto &batch : batches) {
    ASSERT_FALSE(batch.second["truncated"].get<bool>());
  }
  char *json = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, R"({"pattern":"needle","maxResults":0})", input,
                                  &json),
            VXCORE_OK);
  const auto baseline = nlohmann::json::parse(json);
  vxcore_string_free(json);
  ASSERT_TRUE(nlohmann::json(interleaved.collected.reassembleMatches()) == baseline["matches"]);

  CApiStreamCollector encrypted;
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, query,
                                                  R"({"files":["protected.md"]})", 1,
                                                  typed_stream_cb, &encrypted, nullptr),
            VXCORE_OK);
  ASSERT_EQ(encrypted.callback_count, 1);
  ASSERT_EQ(encrypted.total_batches, 1);
  ASSERT_EQ(encrypted.by_index.at(0)["matchCount"].get<int>(), 0);
  ASSERT_EQ(encrypted.by_index.at(0)["encryptedSkippedCount"].get<int>(), 1);

  CApiStreamCollector empty;
  ASSERT_EQ(
      vxcore_search_content_streaming_typed(ctx, notebook_id, query, R"({"files":["missing.md"]})",
                                            1, typed_stream_cb, &empty, nullptr),
      VXCORE_OK);
  ASSERT_EQ(empty.callback_count, 0);
  volatile int cancel = 1;
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, query, input, 1,
                                                  typed_stream_cb, &empty, &cancel),
            VXCORE_ERR_CANCELLED);
  ASSERT_EQ(empty.callback_count, 0);
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, "{", input, 1, typed_stream_cb,
                                                  &empty, nullptr),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_EQ(empty.callback_count, 0);
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, query, input, 1, nullptr,
                                                  nullptr, nullptr),
            VXCORE_ERR_NULL_POINTER);

  struct CancelAfterFirst {
    volatile int flag = 0;
    int calls = 0;
  } cancellation;
  const auto cancel_callback = [](int, int, const VxCoreContentSearchView *, void *data) {
    auto *state = static_cast<CancelAfterFirst *>(data);
    ++state->calls;
    state->flag = 1;
  };
  ASSERT_EQ(
      vxcore_search_content_streaming_typed(ctx, notebook_id, query, input, 1, cancel_callback,
                                            &cancellation, &cancellation.flag),
      VXCORE_ERR_CANCELLED);
  ASSERT_EQ(cancellation.calls, 1);
  ASSERT_EQ(vxcore_work_queue_size(ctx, "vxcore.search"), size_t(0));

  // Callback/projection failures take the backend's settled exception path, not a
  // partial success. Existing scan-throw seam also exercises the typed C boundary.
  vxcore::SimpleSearchBackend::TestArmScanThrowOnce();
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, query, input, 1,
                                                  typed_stream_cb, &empty, nullptr),
            VXCORE_ERR_UNKNOWN);
  ASSERT_EQ(vxcore_work_queue_size(ctx, "vxcore.search"), size_t(0));
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

int test_content_search_first_match_per_file() {
  std::cout << "  Running test_content_search_first_match_per_file..." << std::endl;
  const std::string root = get_test_path("test_first_match_capi");
  cleanup_test_dir(root);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *config_json = nullptr;
  ASSERT_EQ(vxcore_context_get_config(ctx, &config_json), VXCORE_OK);
  auto search_config = nlohmann::json::parse(config_json);
  vxcore_string_free(config_json);
  search_config["search"]["encodings"] = {"UTF-8", "GB18030"};
  auto legacy_config = search_config;
  legacy_config["search"]["backends"] = {"rg"};
  ASSERT_EQ(vxcore_context_update_config_by_name(ctx, VXCORE_DATA_APP, "vxcore",
                                                 legacy_config.dump().c_str()),
            VXCORE_OK);
  vxcore_context_destroy(ctx);
  ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_EQ(vxcore_context_get_config_by_name(ctx, VXCORE_DATA_APP, "vxcore", &config_json),
            VXCORE_OK);
  ASSERT_TRUE(nlohmann::json::parse(config_json) == legacy_config);
  vxcore_string_free(config_json);
  ASSERT_EQ(vxcore_context_get_config(ctx, &config_json), VXCORE_OK);
  ASSERT_TRUE(nlohmann::json::parse(config_json) == search_config);
  vxcore_string_free(config_json);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"First match"})",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id), VXCORE_OK);
  const std::string id = file_id;
  vxcore_string_free(file_id);
  const std::string line = u8"\U0001F600needle needle";
  write_file(root + "/note.md", "skip needle\n" + line + "\nneedle later\n");
  const char *input = R"({"files":["note.md"]})";
  nlohmann::json query = {
      {"pattern", "needle"}, {"excludePatterns", {"skip"}}, {"firstMatchPerFile", true}};
  char *results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
            VXCORE_OK);
  const auto bounded = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(bounded["matchCount"].get<int>(), 1);
  ASSERT_EQ(bounded["matches"].size(), 1);
  ASSERT_FALSE(bounded["truncated"].get<bool>());
  const auto &file = bounded["matches"][0];
  ASSERT_EQ(file["id"].get<std::string>(), id);
  ASSERT_EQ(file["path"].get<std::string>(), "note.md");
  ASSERT_EQ(file["matchCount"].get<int>(), 1);
  ASSERT_EQ(file["matches"].size(), 1);
  ASSERT_EQ(file["matches"][0]["lineNumber"].get<int>(), 2);
  ASSERT_EQ(file["matches"][0]["columnStart"].get<int>(), 2);
  ASSERT_EQ(file["matches"][0]["columnEnd"].get<int>(), 8);
  ASSERT_EQ(file["matches"][0]["lineText"].get<std::string>(), line);
  VxCoreContentSearchResult *typed = nullptr;
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, query.dump().c_str(), input, &typed),
            VXCORE_OK);
  ASSERT_TRUE(typed_content_json(*vxcore_content_search_result_view(typed)) == bounded);
  vxcore_content_search_result_free(typed);
  typed = nullptr;
  ASSERT_EQ(vxcore_search_content_ex_typed(ctx, notebook_id, query.dump().c_str(), input, nullptr,
                                           &typed),
            VXCORE_OK);
  ASSERT_TRUE(typed_content_json(*vxcore_content_search_result_view(typed)) == bounded);
  vxcore_content_search_result_free(typed);
  CApiStreamCollector typed_collector;
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, query.dump().c_str(), input, 1,
                                                  typed_stream_cb, &typed_collector, nullptr),
            VXCORE_OK);
  ASSERT_EQ(typed_collector.callback_count, 1);
  ASSERT_TRUE(typed_collector.by_index.at(0) == bounded);

  CApiStreamCollector collector;
  ASSERT_EQ(vxcore_search_content_streaming(ctx, notebook_id, query.dump().c_str(), input, 1,
                                            capi_stream_cb, &collector, nullptr),
            VXCORE_OK);
  ASSERT_EQ(collector.callback_count, 1);
  ASSERT_TRUE(collector.by_index.at(0) == bounded);
  results = nullptr;
  ASSERT_EQ(
      vxcore_search_content_ex(ctx, notebook_id, query.dump().c_str(), input, nullptr, &results),
      VXCORE_OK);
  ASSERT_TRUE(nlohmann::json::parse(results) == bounded);
  vxcore_string_free(results);

  // Explicit false and absent both preserve the ordinary per-occurrence response.
  query["firstMatchPerFile"] = false;
  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
            VXCORE_OK);
  const auto ordinary = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(ordinary["matches"][0]["matches"].size(), 3);
  ASSERT_EQ(ordinary["matches"][0]["matches"][1]["columnStart"].get<int>(), 9);
  ASSERT_EQ(ordinary["matches"][0]["matches"][1]["columnEnd"].get<int>(), 15);
  query.erase("firstMatchPerFile");
  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
            VXCORE_OK);
  ASSERT_TRUE(nlohmann::json::parse(results) == ordinary);
  vxcore_string_free(results);
  CApiStreamCollector ordinary_collector;
  ASSERT_EQ(vxcore_search_content_streaming(ctx, notebook_id, query.dump().c_str(), input, 1,
                                            capi_stream_cb, &ordinary_collector, nullptr),
            VXCORE_OK);
  ASSERT_TRUE(ordinary_collector.by_index.at(0) == ordinary);

  query["firstMatchPerFile"] = "true";
  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_TRUE(results == nullptr);
  CApiStreamCollector invalid_collector;
  ASSERT_EQ(vxcore_search_content_streaming(ctx, notebook_id, query.dump().c_str(), input, 1,
                                            capi_stream_cb, &invalid_collector, nullptr),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_EQ(invalid_collector.callback_count, 0);

  // Retired selection values are inert even when supplied by an older client. Normal
  // persistence and a fresh context must retain the encoding config and real search results.
  const nlohmann::json retired_values[] = {
      {"rg"}, {"rg", "simple"}, {"unknown-engine"}, nlohmann::json::array()};
  for (const auto &retired : retired_values) {
    const nlohmann::json update = {{"search", {{"backends", retired}}}};
    ASSERT_EQ(vxcore_context_update_config(ctx, update.dump().c_str()), VXCORE_OK);
    ASSERT_EQ(vxcore_context_get_config_by_name(ctx, VXCORE_DATA_APP, "vxcore", &config_json),
              VXCORE_OK);
    ASSERT_TRUE(nlohmann::json::parse(config_json) == search_config);
    vxcore_string_free(config_json);
    ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
    vxcore_string_free(notebook_id);
    vxcore_context_destroy(ctx);
    ctx = nullptr;
    notebook_id = nullptr;
    ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
    ASSERT_EQ(vxcore_context_get_config(ctx, &config_json), VXCORE_OK);
    ASSERT_TRUE(nlohmann::json::parse(config_json) == search_config);
    vxcore_string_free(config_json);
    ASSERT_EQ(vxcore_notebook_open(ctx, root.c_str(), &notebook_id), VXCORE_OK);

    query["firstMatchPerFile"] = true;
    results = nullptr;
    ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
              VXCORE_OK);
    ASSERT_TRUE(nlohmann::json::parse(results) == bounded);
    vxcore_string_free(results);
    typed = nullptr;
    ASSERT_EQ(vxcore_search_content_ex_typed(ctx, notebook_id, query.dump().c_str(), input, nullptr,
                                             &typed),
              VXCORE_OK);
    ASSERT_TRUE(typed_content_json(*vxcore_content_search_result_view(typed)) == bounded);
    vxcore_content_search_result_free(typed);

    query.erase("firstMatchPerFile");
    results = nullptr;
    ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query.dump().c_str(), input, &results),
              VXCORE_OK);
    ASSERT_TRUE(nlohmann::json::parse(results) == ordinary);
    vxcore_string_free(results);
  }
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  return 0;
}

// Streaming C-API delivers, across all chunks, the SAME matched-file set as the blob API.
int test_streaming_capi_blob_parity() {
  std::cout << "  Running test_streaming_capi_blob_parity..." << std::endl;
  cleanup_test_dir(get_test_path("test_stream_parity"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_stream_parity").c_str(),
                               "{\"name\":\"Test Stream Parity\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *names[] = {"a.md", "b.md", "c.md", "d.md", "e.md"};
  for (const char *n : names) {
    char *fid = nullptr;
    err = vxcore_file_create(ctx, notebook_id, ".", n, &fid);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(fid);
  }
  // 3 of 5 files contain a match; b.md and d.md do not.
  write_file(get_test_path("test_stream_parity") + "/a.md", "needle here\nplain\n");
  write_file(get_test_path("test_stream_parity") + "/b.md", "nothing to see\n");
  write_file(get_test_path("test_stream_parity") + "/c.md", "line\nneedle again\n");
  write_file(get_test_path("test_stream_parity") + "/d.md", "still nothing\n");
  write_file(get_test_path("test_stream_parity") + "/e.md", "needle\n");

  const char *query_json = R"({
    "pattern": "needle",
    "caseSensitive": true,
    "regex": false,
    "maxResults": 100,
    "scope": { "folderPath": ".", "recursive": false }
  })";

  // Blob baseline.
  char *blob = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &blob);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(blob);
  auto blob_json = nlohmann::json::parse(blob);
  vxcore_string_free(blob);
  const int blob_match_files = blob_json["matchCount"].get<int>();
  ASSERT_EQ(blob_match_files, 3);

  // Streaming with batch_size=1 forces one chunk per file → multiple batches.
  CApiStreamCollector c;
  err = vxcore_search_content_streaming(ctx, notebook_id, query_json, nullptr, /*batch_size=*/1,
                                        capi_stream_cb, &c, nullptr);
  ASSERT_EQ(err, VXCORE_OK);

  // Exactly one callback per chunk, including zero-match chunks. 5 files, batch_size 1 → 5.
  ASSERT_EQ(c.total_batches, 5);
  ASSERT_EQ(c.callback_count, 5);
  // Every streamed batch reports truncated=false (streaming owns no truncation).
  for (const auto &kv : c.by_index) {
    ASSERT_EQ(kv.second["truncated"].get<bool>(), false);
  }
  // Reassembled matched-file set must equal the blob's byte-for-byte, not just in count:
  // same file order, same path/id, same per-occurrence line/column/text payload.
  auto reassembled = c.reassembleMatches();
  ASSERT_EQ(static_cast<int>(reassembled.size()), blob_match_files);
  const auto &blob_matches = blob_json["matches"];
  ASSERT_EQ(static_cast<int>(reassembled.size()), static_cast<int>(blob_matches.size()));
  for (size_t i = 0; i < reassembled.size(); ++i) {
    // nlohmann::json operator== is a deep structural compare of the whole matched-file object.
    ASSERT_TRUE(reassembled[i] == blob_matches[i]);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_stream_parity"));
  std::cout << "  ✓ test_streaming_capi_blob_parity passed" << std::endl;
  return 0;
}

// Preset cancel flag makes the streaming C-API return VXCORE_ERR_CANCELLED.
int test_streaming_capi_cancel() {
  std::cout << "  Running test_streaming_capi_cancel..." << std::endl;
  cleanup_test_dir(get_test_path("test_stream_cancel"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_stream_cancel").c_str(),
                               "{\"name\":\"Test Stream Cancel\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *fid = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "x.md", &fid);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(fid);
  write_file(get_test_path("test_stream_cancel") + "/x.md", "needle\n");

  const char *query_json = R"({
    "pattern": "needle",
    "caseSensitive": true,
    "regex": false,
    "maxResults": 100,
    "scope": { "folderPath": ".", "recursive": false }
  })";

  CApiStreamCollector c;
  volatile int cancel_flag = 1;  // preset: cancel before any work runs.
  err = vxcore_search_content_streaming(ctx, notebook_id, query_json, nullptr, /*batch_size=*/1,
                                        capi_stream_cb, &c, &cancel_flag);
  ASSERT_EQ(err, VXCORE_ERR_CANCELLED);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_stream_cancel"));
  std::cout << "  ✓ test_streaming_capi_cancel passed" << std::endl;
  return 0;
}

int test_content_search_basic() {
  std::cout << "  Running test_content_search_basic..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_basic"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_basic").c_str(),
                               "{\"name\":\"Test Content Basic\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "alpha.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "beta.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  write_file(get_test_path("test_content_basic") + "/alpha.md", "prefix\nhello world\nsuffix\n");
  write_file(get_test_path("test_content_basic") + "/beta.md", "line 1\nHello World\n");

  const char *query_json = R"({
    "pattern": "hello",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 2);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);
  ASSERT(json_results["matches"].is_array());

  bool found_alpha = false;
  bool found_beta = false;
  for (const auto &matched_file : json_results["matches"]) {
    const std::string path = matched_file["path"].get<std::string>();
    if (path.find("alpha.md") != std::string::npos) {
      found_alpha = true;
      ASSERT_EQ(matched_file["matchCount"].get<int>(), 1);
      ASSERT_EQ(matched_file["matches"].size(), 1);
      const auto &m = matched_file["matches"][0];
      ASSERT_EQ(m["lineNumber"].get<int>(), 2);
      ASSERT_EQ(m["columnStart"].get<int>(), 0);
      ASSERT_EQ(m["columnEnd"].get<int>(), 5);
      ASSERT_EQ(m["lineText"].get<std::string>(), "hello world");
    }
    if (path.find("beta.md") != std::string::npos) {
      found_beta = true;
      ASSERT_EQ(matched_file["matchCount"].get<int>(), 1);
      ASSERT_EQ(matched_file["matches"].size(), 1);
      const auto &m = matched_file["matches"][0];
      ASSERT_EQ(m["lineNumber"].get<int>(), 2);
      ASSERT_EQ(m["columnStart"].get<int>(), 0);
      ASSERT_EQ(m["columnEnd"].get<int>(), 5);
      ASSERT_EQ(m["lineText"].get<std::string>(), "Hello World");
    }
  }
  ASSERT(found_alpha);
  ASSERT(found_beta);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_basic"));
  std::cout << "  âœ“ test_content_search_basic passed" << std::endl;
  return 0;
}

int test_content_search_file_type_defaults_and_override() {
  std::cout << "  Running test_content_search_file_type_defaults_and_override..." << std::endl;
  const std::string root = get_test_path("test_content_file_types");
  cleanup_test_dir(root);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Content Types\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  const auto add_file = [&](const char *name) {
    char *file_id = nullptr;
    const VxCoreError create_err = vxcore_file_create(ctx, notebook_id, ".", name, &file_id);
    vxcore_string_free(file_id);
    return create_err;
  };
  ASSERT_EQ(add_file("note.md"), VXCORE_OK);
  ASSERT_EQ(add_file("map.emind"), VXCORE_OK);
  ASSERT_EQ(add_file("document.pdf"), VXCORE_OK);
  ASSERT_EQ(add_file("custom.foo"), VXCORE_OK);

  write_file(root + "/note.md", "shared-marker markdown\n");
  write_file(root + "/map.emind", "{\"text\":\"shared-marker mindmap\"}\n");
  write_file(root + "/document.pdf", "shared-marker pdf\n");
  write_file(root + "/custom.foo", "shared-marker custom\n");

  const char *default_query = R"({
    "pattern": "shared-marker",
    "caseSensitive": true,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {"folderPath": ".", "recursive": false}
  })";
  char *results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, default_query, nullptr, &results), VXCORE_OK);
  ASSERT_NOT_NULL(results);
  auto parsed = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(parsed["matches"].size(), static_cast<size_t>(2));
  bool found_markdown = false;
  bool found_mindmap = false;
  for (const auto &match : parsed["matches"]) {
    const std::string path = match["path"].get<std::string>();
    found_markdown = found_markdown || path == "note.md";
    found_mindmap = found_mindmap || path == "map.emind";
  }
  ASSERT_TRUE(found_markdown);
  ASSERT_TRUE(found_mindmap);
  char *types_json = nullptr;
  ASSERT_EQ(vxcore_filetype_list(ctx, &types_json), VXCORE_OK);
  auto types = nlohmann::json::parse(types_json);
  vxcore_string_free(types_json);
  for (auto &type : types) {
    if (type["name"] == "PDF") {
      type["isSearchable"] = true;
    }
  }
  const std::string searchable_pdf_types = types.dump();
  ASSERT_EQ(vxcore_filetype_set(ctx, searchable_pdf_types.c_str()), VXCORE_OK);

  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, default_query, nullptr, &results), VXCORE_OK);
  ASSERT_NOT_NULL(results);
  parsed = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(parsed["matches"].size(), static_cast<size_t>(3));

  for (auto &type : types) {
    if (type["name"] == "PDF") {
      type["isSearchable"] = false;
    }
  }
  const std::string restored_types = types.dump();
  ASSERT_EQ(vxcore_filetype_set(ctx, restored_types.c_str()), VXCORE_OK);

  const char *override_query = R"({
    "pattern": "shared-marker",
    "caseSensitive": true,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {"folderPath": ".", "recursive": false, "filePatterns": ["*.*"]}
  })";
  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, override_query, nullptr, &results), VXCORE_OK);
  ASSERT_NOT_NULL(results);
  parsed = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(parsed["matches"].size(), static_cast<size_t>(4));

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  std::cout << "  ✓ test_content_search_file_type_defaults_and_override passed" << std::endl;
  return 0;
}

int test_content_search_encoding_config() {
  std::cout << "  Running test_content_search_encoding_config..." << std::endl;
  const std::string root = get_test_path("test_content_encoding_config");
  cleanup_test_dir(root);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Content Encodings\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "utf8.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "gb18030.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(root + "/utf8.md", std::string(u8"你好 UTF-8\n"));
  std::string gb18030;
  gb18030.append("\xC4\xE3\xBA\xC3", 4);  // 你好
  gb18030.append(" GB18030 #legacy\n");
  write_file(root + "/gb18030.md", gb18030);
  const auto verify_tag = [&](int expected) {
    char *matches = nullptr;
    ASSERT_EQ(vxcore_search_by_tags(ctx, notebook_id, R"({"tags":["legacy"]})", nullptr, &matches),
              VXCORE_OK);
    ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), expected);
    vxcore_string_free(matches);
    ASSERT_EQ(vxcore_tag_find_files(ctx, notebook_id, R"(["legacy"])", "AND", &matches), VXCORE_OK);
    ASSERT_EQ(nlohmann::json::parse(matches).at("matchCount").get<int>(), expected);
    vxcore_string_free(matches);
    return 0;
  };
  ASSERT_EQ(verify_tag(1), 0);

  const char *query = R"({
    "pattern": "你好",
    "caseSensitive": true,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {"folderPath": ".", "recursive": false}
  })";
  char *results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query, nullptr, &results), VXCORE_OK);
  ASSERT_NOT_NULL(results);
  auto parsed = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(parsed["matches"].size(), static_cast<size_t>(2));

  ASSERT_EQ(vxcore_context_update_config(ctx, "{\"search\":{\"encodings\":[\"UTF-8\"]}}"),
            VXCORE_OK);
  ASSERT_EQ(verify_tag(0), 0);
  results = nullptr;
  ASSERT_EQ(vxcore_search_content(ctx, notebook_id, query, nullptr, &results), VXCORE_OK);
  ASSERT_NOT_NULL(results);
  parsed = nlohmann::json::parse(results);
  vxcore_string_free(results);
  ASSERT_EQ(parsed["matches"].size(), static_cast<size_t>(1));
  ASSERT_EQ(parsed["matches"][0]["path"], "utf8.md");

  ASSERT_EQ(
      vxcore_context_update_config(ctx, "{\"search\":{\"encodings\":[\"UTF-8\",\"GB18030\"]}}"),
      VXCORE_OK);
  ASSERT_EQ(verify_tag(1), 0);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  std::cout << "  ✓ test_content_search_encoding_config passed" << std::endl;
  return 0;
}

int test_content_search_case_insensitive() {
  std::cout << "  Running test_content_search_case_insensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_case_insensitive"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_case_insensitive").c_str(),
                               "{\"name\":\"Test Content Case Insensitive\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "case.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_case_insensitive") + "/case.md", "hello world\n");

  const char *query_json = R"({
    "pattern": "Hello",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"][0]["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"][0]["matches"][0]["lineText"].get<std::string>(), "hello world");

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_case_insensitive"));
  std::cout << "  âœ“ test_content_search_case_insensitive passed" << std::endl;
  return 0;
}

int test_content_search_case_sensitive() {
  std::cout << "  Running test_content_search_case_sensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_case_sensitive"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_case_sensitive").c_str(),
                               "{\"name\":\"Test Content Case Sensitive\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "case.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_case_sensitive") + "/case.md", "hello world\n");

  const char *query_json = R"({
    "pattern": "Hello",
    "caseSensitive": true,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
  ASSERT_EQ(json_results["matches"].size(), 0);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_case_sensitive"));
  std::cout << "  âœ“ test_content_search_case_sensitive passed" << std::endl;
  return 0;
}

int test_content_search_whole_word() {
  std::cout << "  Running test_content_search_whole_word..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_whole_word"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_whole_word").c_str(),
                               "{\"name\":\"Test Content Whole Word\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "whole.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_whole_word") + "/whole.md", "testing test case tester\n");

  const char *query_json = R"({
    "pattern": "test",
    "caseSensitive": false,
    "wholeWord": true,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  auto file = json_results["matches"][0];
  ASSERT_EQ(file["matchCount"].get<int>(), 1);
  auto match = file["matches"][0];
  ASSERT_EQ(match["lineNumber"].get<int>(), 1);
  ASSERT_EQ(match["columnStart"].get<int>(), 8);
  ASSERT_EQ(match["columnEnd"].get<int>(), 12);
  ASSERT_EQ(match["lineText"].get<std::string>(), "testing test case tester");

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_whole_word"));
  std::cout << "  âœ“ test_content_search_whole_word passed" << std::endl;
  return 0;
}

int test_content_search_regex() {
  std::cout << "  Running test_content_search_regex..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_regex"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_regex").c_str(),
                               "{\"name\":\"Test Content Regex\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "regex.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_regex") + "/regex.md", "id 123\nabc\nline 45 and 678\n");

  const char *query_json = R"({
    "pattern": "\\d+",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": true,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  auto file = json_results["matches"][0];
  ASSERT_EQ(file["matchCount"].get<int>(), 3);

  ASSERT_EQ(file["matches"][0]["lineNumber"].get<int>(), 1);
  ASSERT_EQ(file["matches"][0]["columnStart"].get<int>(), 3);
  ASSERT_EQ(file["matches"][0]["columnEnd"].get<int>(), 6);
  ASSERT_EQ(file["matches"][0]["lineText"].get<std::string>(), "id 123");

  ASSERT_EQ(file["matches"][1]["lineNumber"].get<int>(), 3);
  ASSERT_EQ(file["matches"][1]["columnStart"].get<int>(), 5);
  ASSERT_EQ(file["matches"][1]["columnEnd"].get<int>(), 7);
  ASSERT_EQ(file["matches"][1]["lineText"].get<std::string>(), "line 45 and 678");

  ASSERT_EQ(file["matches"][2]["lineNumber"].get<int>(), 3);
  ASSERT_EQ(file["matches"][2]["columnStart"].get<int>(), 12);
  ASSERT_EQ(file["matches"][2]["columnEnd"].get<int>(), 15);
  ASSERT_EQ(file["matches"][2]["lineText"].get<std::string>(), "line 45 and 678");

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_regex"));
  std::cout << "  âœ“ test_content_search_regex passed" << std::endl;
  return 0;
}

int test_content_search_multi_file() {
  std::cout << "  Running test_content_search_multi_file..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_multi_file"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_multi_file").c_str(),
                               "{\"name\":\"Test Content Multi File\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 1; i <= 5; ++i) {
    char *file_id = nullptr;
    std::string name = "file" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
  }

  write_file(get_test_path("test_content_multi_file") + "/file1.md", "needle here\n");
  write_file(get_test_path("test_content_multi_file") + "/file2.md", "no match\n");
  write_file(get_test_path("test_content_multi_file") + "/file3.md", "another needle\n");
  write_file(get_test_path("test_content_multi_file") + "/file4.md", "nothing\n");
  write_file(get_test_path("test_content_multi_file") + "/file5.md", "needle again\n");

  const char *query_json = R"({
    "pattern": "needle",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 3);
  ASSERT_EQ(json_results["matches"].size(), 3);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_multi_file"));
  std::cout << "  âœ“ test_content_search_multi_file passed" << std::endl;
  return 0;
}

int test_content_search_multiple_matches_per_line() {
  std::cout << "  Running test_content_search_multiple_matches_per_line..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_multi_match_line"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_multi_match_line").c_str(),
                               "{\"name\":\"Test Content Multi Match Line\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "aaa.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_multi_match_line") + "/aaa.md", "aaa\n");

  const char *query_json = R"({
    "pattern": "a",
    "caseSensitive": true,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  auto file = json_results["matches"][0];
  ASSERT_EQ(file["matchCount"].get<int>(), 3);
  ASSERT_EQ(file["matches"][0]["columnStart"].get<int>(), 0);
  ASSERT_EQ(file["matches"][0]["columnEnd"].get<int>(), 1);
  ASSERT_EQ(file["matches"][1]["columnStart"].get<int>(), 1);
  ASSERT_EQ(file["matches"][1]["columnEnd"].get<int>(), 2);
  ASSERT_EQ(file["matches"][2]["columnStart"].get<int>(), 2);
  ASSERT_EQ(file["matches"][2]["columnEnd"].get<int>(), 3);
  ASSERT_EQ(file["matches"][0]["lineNumber"].get<int>(), 1);
  ASSERT_EQ(file["matches"][1]["lineNumber"].get<int>(), 1);
  ASSERT_EQ(file["matches"][2]["lineNumber"].get<int>(), 1);
  ASSERT_EQ(file["matches"][0]["lineText"].get<std::string>(), "aaa");

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_multi_match_line"));
  std::cout << "  âœ“ test_content_search_multiple_matches_per_line passed" << std::endl;
  return 0;
}

int test_content_search_result_ordering() {
  std::cout << "  Running test_content_search_result_ordering..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_ordering"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_ordering").c_str(),
                               "{\"name\":\"Test Content Ordering\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (const char *name : {"a.md", "b.md", "c.md", "d.md"}) {
    char *file_id = nullptr;
    err = vxcore_file_create(ctx, notebook_id, ".", name, &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
  }

  write_file(get_test_path("test_content_ordering") + "/a.md", "hit in a\n");
  write_file(get_test_path("test_content_ordering") + "/b.md", "nope\n");
  write_file(get_test_path("test_content_ordering") + "/c.md", "hit in c\n");
  write_file(get_test_path("test_content_ordering") + "/d.md", "hit in d\n");

  const char *query_json = R"({
    "pattern": "hit",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  nlohmann::json input_files_json;
  input_files_json["files"] = nlohmann::json::array({"b.md", "d.md", "a.md", "c.md"});

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, input_files_json.dump().c_str(),
                              &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 3);
  ASSERT_EQ(json_results["matches"].size(), 3);

  ASSERT(json_results["matches"][0]["path"].get<std::string>().find("d.md") != std::string::npos);
  ASSERT(json_results["matches"][1]["path"].get<std::string>().find("a.md") != std::string::npos);
  ASSERT(json_results["matches"][2]["path"].get<std::string>().find("c.md") != std::string::npos);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_ordering"));
  std::cout << "  âœ“ test_content_search_result_ordering passed" << std::endl;
  return 0;
}

int test_content_search_max_results() {
  std::cout << "  Running test_content_search_max_results..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_max_results"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_max_results").c_str(),
                               "{\"name\":\"Test Content Max Results\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 1; i <= 10; ++i) {
    char *file_id = nullptr;
    std::string file_name = "file" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);

    write_file(get_test_path("test_content_max_results") + "/" + file_name,
               "hit\nhit\nhit\nhit\nhit\n");
  }

  const char *query_json = R"({
    "pattern": "hit",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 10,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["truncated"].get<bool>(), true);
  ASSERT(json_results["matchCount"].get<int>() >= 1);

  int total_match_count = 0;
  for (const auto &matched_file : json_results["matches"]) {
    total_match_count += matched_file["matchCount"].get<int>();
  }
  ASSERT(total_match_count <= 10);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_max_results"));
  std::cout << "  âœ“ test_content_search_max_results passed" << std::endl;
  return 0;
}

int test_content_search_empty_pattern() {
  std::cout << "  Running test_content_search_empty_pattern..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_empty_pattern"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_empty_pattern").c_str(),
                               "{\"name\":\"Test Content Empty Pattern\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "empty.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  write_file(get_test_path("test_content_empty_pattern") + "/empty.md", "some content\n");

  const char *query_json = R"({
    "pattern": "",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
  ASSERT_EQ(json_results["matches"].size(), 0);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_empty_pattern"));
  std::cout << "  âœ“ test_content_search_empty_pattern passed" << std::endl;
  return 0;
}

int test_content_search_no_matches() {
  std::cout << "  Running test_content_search_no_matches..." << std::endl;
  cleanup_test_dir(get_test_path("test_content_no_matches"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_no_matches").c_str(),
                               "{\"name\":\"Test Content No Matches\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "a.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "b.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  write_file(get_test_path("test_content_no_matches") + "/a.md", "alpha beta\n");
  write_file(get_test_path("test_content_no_matches") + "/b.md", "gamma delta\n");

  const char *query_json = R"({
    "pattern": "unmatched-pattern",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
  ASSERT_EQ(json_results["matches"].size(), 0);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_no_matches"));
  std::cout << "  âœ“ test_content_search_no_matches passed" << std::endl;
  return 0;
}

int test_search_content_parallel_100_files() {
  std::cout << "  Running test_search_content_parallel_100_files..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_parallel_100_files"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_parallel_100_files").c_str(),
                               "{\"name\":\"Test Content Parallel 100 Files\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 100; ++i) {
    char *file_id = nullptr;
    std::string file_name = "pfile_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);

    std::string content = "line one\n";
    if (i < 30) {
      content += "findme_parallel in file\n";
    } else {
      content += "no target pattern here\n";
    }
    content += "line three\n";
    write_file(get_test_path("test_content_parallel_100_files") + "/" + file_name, content);
  }

  const char *query_json = R"({
    "pattern": "findme_parallel",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 30);
  ASSERT_EQ(json_results["matches"].size(), 30);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  for (const auto &matched_file : json_results["matches"]) {
    ASSERT_EQ(matched_file["matchCount"].get<int>(), 1);
    ASSERT_EQ(matched_file["matches"].size(), 1);
    const auto &m = matched_file["matches"][0];
    ASSERT_EQ(m["lineNumber"].get<int>(), 2);
    ASSERT_EQ(m["lineText"].get<std::string>(), "findme_parallel in file");
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_parallel_100_files"));
  std::cout << "  âœ“ test_search_content_parallel_100_files passed" << std::endl;
  return 0;
}

int test_search_content_parallel_ordering() {
  std::cout << "  Running test_search_content_parallel_ordering..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_parallel_ordering"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_parallel_ordering").c_str(),
                               "{\"name\":\"Test Content Parallel Ordering\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 60; ++i) {
    char *file_id = nullptr;
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string file_name = "file_" + suffix + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_parallel_ordering") + "/" + file_name, "marker_text\n");
  }

  const char *query_json = R"({
    "pattern": "marker_text",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 60);
  ASSERT_EQ(json_results["matches"].size(), 60);

  // Characterization (b): the parallel path MUST preserve file-enumeration
  // order byte-for-byte. Assert the EXACT basename at each index (not just a
  // substring match) so a reordering refactor cannot slip through undetected.
  for (int i = 0; i < 60; ++i) {
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string expected = "file_" + suffix + ".md";
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string basename = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);
    ASSERT_EQ(basename, expected);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_parallel_ordering"));
  std::cout << "  âœ“ test_search_content_parallel_ordering passed" << std::endl;
  return 0;
}

int test_search_content_parallel_max_results_exact() {
  std::cout << "  Running test_search_content_parallel_max_results_exact..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_parallel_max_exact"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_parallel_max_exact").c_str(),
                               "{\"name\":\"Test Content Parallel Max Exact\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // 60 files (> kParallelSearchThreshold = 50) forces the parallel path. Each
  // file holds exactly ONE matching line so the total match count is
  // deterministic and truncation lands cleanly on a file boundary.
  for (int i = 0; i < 60; ++i) {
    char *file_id = nullptr;
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string file_name = "mfile_" + suffix + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_parallel_max_exact") + "/" + file_name,
               "capped_hit here\n");
  }

  const char *query_json = R"({
    "pattern": "capped_hit",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 10,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);

  // Characterization (c): parallel truncation returns EXACTLY max_results
  // matches (one per file here), in file-enumeration order, truncated=true.
  ASSERT_EQ(json_results["truncated"].get<bool>(), true);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 10);
  ASSERT_EQ(json_results["matches"].size(), 10);

  int total_nested = 0;
  for (int i = 0; i < 10; ++i) {
    std::string suffix = std::string("0") + std::to_string(i);
    std::string expected = "mfile_" + suffix + ".md";
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string basename = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);
    ASSERT_EQ(basename, expected);
    ASSERT_EQ(json_results["matches"][i]["matchCount"].get<int>(), 1);
    total_nested += static_cast<int>(json_results["matches"][i]["matches"].size());
  }
  ASSERT_EQ(total_nested, 10);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_parallel_max_exact"));
  std::cout << "  âœ“ test_search_content_parallel_max_results_exact passed" << std::endl;
  return 0;
}

int test_search_content_cancel_pre_set() {
  std::cout << "  Running test_search_content_cancel_pre_set..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_cancel_pre_set"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_cancel_pre_set").c_str(),
                               "{\"name\":\"Test Content Cancel Pre Set\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 200; ++i) {
    char *file_id = nullptr;
    std::string file_name = "cancel_pre_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_cancel_pre_set") + "/" + file_name,
               "cancel_pre_content\n");
  }

  const char *query_json = R"({
    "pattern": "cancel_pre_content",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  volatile int cancel_flag = 1;
  char *results = nullptr;
  err = vxcore_search_content_ex(ctx, notebook_id, query_json, nullptr, &cancel_flag, &results);
  ASSERT_EQ(err, VXCORE_ERR_CANCELLED);

  // Characterization (d): a pre-set cancel yields NO result payload. The API
  // returns early on VXCORE_ERR_CANCELLED without ever writing out_results_json,
  // so the caller's pointer stays exactly as initialized (nullptr).
  ASSERT(results == nullptr);

  if (results != nullptr) {
    vxcore_string_free(results);
  }
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_cancel_pre_set"));
  std::cout << "  âœ“ test_search_content_cancel_pre_set passed" << std::endl;
  return 0;
}

int test_search_content_cancel_mid_search() {
  std::cout << "  Running test_search_content_cancel_mid_search..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_cancel_mid_search"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_cancel_mid_search").c_str(),
                               "{\"name\":\"Test Content Cancel Mid Search\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 500; ++i) {
    char *file_id = nullptr;
    std::string file_name = "cancel_mid_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_cancel_mid_search") + "/" + file_name,
               "cancellable_data\n");
  }

  const char *query_json = R"({
    "pattern": "cancellable_data",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 5000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  volatile int cancel_flag = 0;
  std::thread cancel_thread([&cancel_flag]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    cancel_flag = 1;
  });

  char *results = nullptr;
  err = vxcore_search_content_ex(ctx, notebook_id, query_json, nullptr, &cancel_flag, &results);
  cancel_thread.join();

  // On fast machines the search may finish before the cancel thread fires.
  // Both outcomes are valid: cancelled early or completed fully.
  ASSERT(err == VXCORE_ERR_CANCELLED || err == VXCORE_OK);

  if (results != nullptr) {
    vxcore_string_free(results);
  }
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_cancel_mid_search"));
  std::cout << "  âœ“ test_search_content_cancel_mid_search passed" << std::endl;
  return 0;
}

int test_search_content_threshold_below() {
  std::cout << "  Running test_search_content_threshold_below..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_threshold_below"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_threshold_below").c_str(),
                               "{\"name\":\"Test Content Threshold Below\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 49; ++i) {
    char *file_id = nullptr;
    std::string file_name = "threshold_below_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_threshold_below") + "/" + file_name, "threshold_test\n");
  }

  const char *query_json = R"({
    "pattern": "threshold_test",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 49);
  ASSERT_EQ(json_results["matches"].size(), 49);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_threshold_below"));
  std::cout << "  âœ“ test_search_content_threshold_below passed" << std::endl;
  return 0;
}

int test_search_content_threshold_at() {
  std::cout << "  Running test_search_content_threshold_at..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_threshold_at"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_threshold_at").c_str(),
                               "{\"name\":\"Test Content Threshold At\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 50; ++i) {
    char *file_id = nullptr;
    std::string file_name = "threshold_at_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_threshold_at") + "/" + file_name, "threshold_test\n");
  }

  const char *query_json = R"({
    "pattern": "threshold_test",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 50);
  ASSERT_EQ(json_results["matches"].size(), 50);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_threshold_at"));
  std::cout << "  âœ“ test_search_content_threshold_at passed" << std::endl;
  return 0;
}

int test_search_content_max_results_parallel() {
  std::cout << "  Running test_search_content_max_results_parallel..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_max_results_parallel"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_max_results_parallel").c_str(),
                               "{\"name\":\"Test Content Max Results Parallel\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 100; ++i) {
    char *file_id = nullptr;
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string file_name = "max_parallel_" + suffix + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_max_results_parallel") + "/" + file_name,
               "multi_match\nmulti_match\nmulti_match\nmulti_match\nmulti_match\n");
  }

  const char *query_json = R"({
    "pattern": "multi_match",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 10,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["truncated"].get<bool>(), true);

  int total_match_count = 0;
  std::string prev_path;
  bool first = true;
  for (const auto &matched_file : json_results["matches"]) {
    total_match_count += matched_file["matchCount"].get<int>();
    std::string path = matched_file["path"].get<std::string>();
    if (!first) {
      ASSERT(prev_path <= path);
    }
    first = false;
    prev_path = path;
  }
  ASSERT(total_match_count <= 10);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_max_results_parallel"));
  std::cout << "  âœ“ test_search_content_max_results_parallel passed" << std::endl;
  return 0;
}

int test_search_content_parallel_no_matches() {
  std::cout << "  Running test_search_content_parallel_no_matches..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_parallel_no_matches"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_parallel_no_matches").c_str(),
                               "{\"name\":\"Test Content Parallel No Matches\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 100; ++i) {
    char *file_id = nullptr;
    std::string file_name = "no_match_parallel_" + std::to_string(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_parallel_no_matches") + "/" + file_name,
               "some_content\n");
  }

  const char *query_json = R"({
    "pattern": "nonexistent_xyz",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
  ASSERT_EQ(json_results["matches"].size(), 0);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_parallel_no_matches"));
  std::cout << "  âœ“ test_search_content_parallel_no_matches passed" << std::endl;
  return 0;
}

int test_search_content_workqueue_multidrain() {
  std::cout << "  Running test_search_content_workqueue_multidrain..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_workqueue_multidrain"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_workqueue_multidrain").c_str(),
                               "{\"name\":\"Test Content WorkQueue Multidrain\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  for (int i = 0; i < 60; ++i) {
    char *file_id = nullptr;
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string file_name = "wq_" + suffix + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_workqueue_multidrain") + "/" + file_name,
               "drain_marker\n");
  }

  const char *query_json = R"({
    "pattern": "drain_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  // Four external drainers hammer the shared search queue concurrently with the
  // initiator's own help-drain, proving correctness under contended draining.
  std::atomic<bool> stop{false};
  std::vector<std::thread> drainers;
  for (int t = 0; t < 4; ++t) {
    drainers.emplace_back([ctx, &stop]() {
      while (!stop.load(std::memory_order_acquire)) {
        vxcore_work_queue_process_next(ctx, "vxcore.search", 100);
      }
    });
  }

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);

  stop.store(true, std::memory_order_release);
  for (auto &d : drainers) {
    d.join();
  }

  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 60);
  ASSERT_EQ(json_results["matches"].size(), 60);
  ASSERT_EQ(json_results["truncated"].get<bool>(), false);

  // Concurrent external draining must not perturb file-enumeration order.
  for (int i = 0; i < 60; ++i) {
    std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
    std::string expected = "wq_" + suffix + ".md";
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string basename = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);
    ASSERT_EQ(basename, expected);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_workqueue_multidrain"));
  std::cout << "  \xE2\x9C\x93 test_search_content_workqueue_multidrain passed" << std::endl;
  return 0;
}

int test_search_queue_precreated() {
  std::cout << "  Running test_search_queue_precreated..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  auto *real_ctx = reinterpret_cast<vxcore::VxCoreContext *>(ctx);
  ASSERT_NOT_NULL(real_ctx->work_queue_manager.get());

  // The search queue must exist BEFORE any search runs (pre-created in
  // vxcore_context_create); an unrelated name must not. Get() distinguishes
  // absent from present, unlike vxcore_work_queue_size (0 for absent AND empty).
  ASSERT_NOT_NULL(real_ctx->work_queue_manager->Get("vxcore.search"));
  ASSERT_NULL(real_ctx->work_queue_manager->Get("bogus.name"));

  vxcore_context_destroy(ctx);
  std::cout << "  \xE2\x9C\x93 test_search_queue_precreated passed" << std::endl;
  return 0;
}

int test_search_by_tags_with_exclude_tags() {
  std::cout << "  Running test_search_by_tags_with_exclude_tags..." << std::endl;
  cleanup_test_dir(get_test_path("test_tags_exclude"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tags_exclude").c_str(),
                               "{\"name\":\"Test Tags Exclude\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file3.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  err = vxcore_tag_create(ctx, notebook_id, "lang");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "php");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_tag_create(ctx, notebook_id, "python");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "lang");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "php");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "lang");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "python");
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_file_tag(ctx, notebook_id, "file3.md", "python");
  ASSERT_EQ(err, VXCORE_OK);

  const char *query_json = R"({
    "tags": ["lang"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false,
      "excludeTags": ["php"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT(json_results["matchCount"].get<int>() == 1);
  ASSERT(json_results["matches"].size() == 1);

  std::string path = json_results["matches"][0]["path"].get<std::string>();
  ASSERT(path.find("file2.md") != std::string::npos);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tags_exclude"));
  std::cout << "  âœ“ test_search_by_tags_with_exclude_tags passed" << std::endl;
  return 0;
}

// ============================================================================
// vxcore_tag_find_files Tests (Direct DB-backed tag queries)
// ============================================================================

int test_tag_find_files_and() {
  std::cout << "  Running test_tag_find_files_and..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_find_and"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_find_and").c_str(),
                               "{\"name\":\"Test Tag Find AND\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create files
  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  char *f3 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file3.md", &f3);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f3);

  // Create tags and assign
  err = vxcore_tag_create(ctx, notebook_id, "important");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_tag_create(ctx, notebook_id, "todo");
  ASSERT_EQ(err, VXCORE_OK);

  // file1: important + todo, file2: important, file3: todo
  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "important");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file1.md", "todo");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file2.md", "important");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "file3.md", "todo");
  ASSERT_EQ(err, VXCORE_OK);

  // AND query: files with BOTH "important" AND "todo" -> only file1
  char *results = nullptr;
  err = vxcore_tag_find_files(ctx, notebook_id, "[\"important\", \"todo\"]", "AND", &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json = nlohmann::json::parse(results);
  ASSERT_EQ(json["matchCount"].get<int>(), 1);
  ASSERT(json["matches"].size() == 1);
  ASSERT(json["matches"][0]["fileName"].get<std::string>() == "file1.md");
  ASSERT(json["matches"][0]["filePath"].is_string());
  ASSERT(json["matches"][0]["tags"].is_array());

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_find_and"));
  std::cout << "  \xE2\x9C\x93 test_tag_find_files_and passed" << std::endl;
  return 0;
}

int test_tag_find_files_or() {
  std::cout << "  Running test_tag_find_files_or..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_find_or"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_find_or").c_str(),
                               "{\"name\":\"Test Tag Find OR\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create files
  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "alpha.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "beta.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  char *f3 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "gamma.md", &f3);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f3);

  // Create tags
  err = vxcore_tag_create(ctx, notebook_id, "work");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_tag_create(ctx, notebook_id, "personal");
  ASSERT_EQ(err, VXCORE_OK);

  // alpha: work, beta: personal, gamma: no tags
  err = vxcore_file_tag(ctx, notebook_id, "alpha.md", "work");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "beta.md", "personal");
  ASSERT_EQ(err, VXCORE_OK);

  // OR query: files with "work" OR "personal" -> alpha + beta
  char *results = nullptr;
  err = vxcore_tag_find_files(ctx, notebook_id, "[\"work\", \"personal\"]", "OR", &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json = nlohmann::json::parse(results);
  ASSERT_EQ(json["matchCount"].get<int>(), 2);
  ASSERT(json["matches"].size() == 2);

  // Verify both files are present
  bool found_alpha = false, found_beta = false;
  for (const auto &match : json["matches"]) {
    std::string name = match["fileName"].get<std::string>();
    if (name == "alpha.md") found_alpha = true;
    if (name == "beta.md") found_beta = true;
  }
  ASSERT(found_alpha);
  ASSERT(found_beta);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_find_or"));
  std::cout << "  \xE2\x9C\x93 test_tag_find_files_or passed" << std::endl;
  return 0;
}

int test_tag_find_files_empty_results() {
  std::cout << "  Running test_tag_find_files_empty_results..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_find_empty"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_find_empty").c_str(),
                               "{\"name\":\"Test Tag Find Empty\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a file with no tags
  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "lonely.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  // Search for non-existent tag
  char *results = nullptr;
  err = vxcore_tag_find_files(ctx, notebook_id, "[\"nonexistent\"]", "AND", &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json = nlohmann::json::parse(results);
  ASSERT_EQ(json["matchCount"].get<int>(), 0);
  ASSERT(json["matches"].size() == 0);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_find_empty"));
  std::cout << "  \xE2\x9C\x93 test_tag_find_files_empty_results passed" << std::endl;
  return 0;
}

int test_tag_find_files_in_subfolder() {
  std::cout << "  Running test_tag_find_files_in_subfolder..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_find_subfolder"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_find_subfolder").c_str(),
                               "{\"name\":\"Test Tag Find Subfolder\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create subfolder and files
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(folder_id);

  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "root_file.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "nested_file.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  // Create tag and assign to both
  err = vxcore_tag_create(ctx, notebook_id, "review");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "root_file.md", "review");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "docs/nested_file.md", "review");
  ASSERT_EQ(err, VXCORE_OK);

  // Find files with "review" tag - should include both root and nested
  char *results = nullptr;
  err = vxcore_tag_find_files(ctx, notebook_id, "[\"review\"]", "OR", &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json = nlohmann::json::parse(results);
  ASSERT_EQ(json["matchCount"].get<int>(), 2);

  // Verify file paths are present and the nested file has proper path
  bool found_root = false, found_nested = false;
  for (const auto &match : json["matches"]) {
    std::string path = match["filePath"].get<std::string>();
    if (path == "root_file.md") found_root = true;
    if (path == "docs/nested_file.md") found_nested = true;
  }
  ASSERT(found_root);
  ASSERT(found_nested);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_find_subfolder"));
  std::cout << "  \xE2\x9C\x93 test_tag_find_files_in_subfolder passed" << std::endl;
  return 0;
}

int test_tag_find_files_invalid_params() {
  std::cout << "  Running test_tag_find_files_invalid_params..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_find_invalid"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_find_invalid").c_str(),
                               "{\"name\":\"Test Tag Find Invalid\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *results = nullptr;

  // Null pointer checks
  err = vxcore_tag_find_files(nullptr, notebook_id, "[\"a\"]", "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_tag_find_files(ctx, nullptr, "[\"a\"]", "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_tag_find_files(ctx, notebook_id, nullptr, "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_tag_find_files(ctx, notebook_id, "[\"a\"]", nullptr, &results);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_tag_find_files(ctx, notebook_id, "[\"a\"]", "AND", nullptr);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  // Invalid JSON
  err = vxcore_tag_find_files(ctx, notebook_id, "not json", "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_JSON_PARSE);

  // Not an array
  err = vxcore_tag_find_files(ctx, notebook_id, "\"single_string\"", "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);

  // Invalid operator
  err = vxcore_tag_find_files(ctx, notebook_id, "[\"a\"]", "XOR", &results);
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);

  // Invalid notebook
  err = vxcore_tag_find_files(ctx, "nonexistent_id", "[\"a\"]", "AND", &results);
  ASSERT_EQ(err, VXCORE_ERR_NOT_FOUND);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_find_invalid"));
  std::cout << "  \xE2\x9C\x93 test_tag_find_files_invalid_params passed" << std::endl;
  return 0;
}

int test_tag_count_files_by_tag() {
  std::cout << "  Running test_tag_count_files_by_tag..." << std::endl;
  cleanup_test_dir(get_test_path("test_tag_count"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tag_count").c_str(),
                               "{\"name\":\"Test Tag Count\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create files
  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "a.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "b.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  char *f3 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "c.md", &f3);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f3);

  // Create tags
  err = vxcore_tag_create(ctx, notebook_id, "urgent");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_tag_create(ctx, notebook_id, "draft");
  ASSERT_EQ(err, VXCORE_OK);

  // a.md: urgent + draft, b.md: urgent, c.md: draft
  err = vxcore_file_tag(ctx, notebook_id, "a.md", "urgent");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "a.md", "draft");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "b.md", "urgent");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "c.md", "draft");
  ASSERT_EQ(err, VXCORE_OK);

  // Count files by tag: urgent=2, draft=2
  char *results = nullptr;
  err = vxcore_tag_count_files_by_tag(ctx, notebook_id, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json = nlohmann::json::parse(results);
  ASSERT(json.is_array());
  ASSERT(json.size() >= 2);

  // Build a map for easier checking
  std::map<std::string, int> counts;
  for (const auto &entry : json) {
    counts[entry["tag"].get<std::string>()] = entry["count"].get<int>();
  }
  ASSERT_EQ(counts["urgent"], 2);
  ASSERT_EQ(counts["draft"], 2);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tag_count"));
  std::cout << "  \xE2\x9C\x93 test_tag_count_files_by_tag passed" << std::endl;
  return 0;
}

int test_search_files_case_insensitive() {
  std::cout << "  Running test_search_files_case_insensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_case_insensitive"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_case_insensitive").c_str(),
                               "{\"name\":\"Test Case Insensitive\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create files with mixed-case names.
  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "WCP DID Metrics.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "UPPER_CASE_NOTE.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  // Search with lowercase pattern "did" — should match "WCP DID Metrics.md".
  {
    const char *query_json = R"({
      "pattern": "did",
      "includeFiles": true,
      "includeFolders": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": false
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
    ASSERT(json_results["matches"][0]["path"].get<std::string>().find("WCP DID Metrics.md") !=
           std::string::npos);

    vxcore_string_free(results);
  }

  // Search with uppercase pattern "DID" — should also match.
  {
    const char *query_json = R"({
      "pattern": "DID",
      "includeFiles": true,
      "includeFolders": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": false
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
    ASSERT(json_results["matches"][0]["path"].get<std::string>().find("WCP DID Metrics.md") !=
           std::string::npos);

    vxcore_string_free(results);
  }

  // Search with wildcard pattern "*.MD" (uppercase extension) — should match all .md files.
  {
    const char *query_json = R"({
      "pattern": "*.MD",
      "includeFiles": true,
      "includeFolders": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": false
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 3);

    vxcore_string_free(results);
  }

  // File pattern filter should also be case-insensitive.
  {
    const char *query_json = R"({
      "pattern": "*",
      "includeFiles": true,
      "includeFolders": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": false,
        "filePatterns": ["*.MD"]
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 3);

    vxcore_string_free(results);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_case_insensitive"));
  std::cout << "  \xE2\x9C\x93 test_search_files_case_insensitive passed" << std::endl;
  return 0;
}

int test_search_files_exclude_patterns_case_insensitive() {
  std::cout << "  Running test_search_files_exclude_patterns_case_insensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_exclude_ci"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_exclude_ci").c_str(),
                               "{\"name\":\"Test Exclude CI\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a file at root level.
  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "keep.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  // Create a folder with mixed-case name.
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "Node_Modules", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(folder_id);

  // Create a file inside the mixed-case folder.
  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "Node_Modules", "lib.js", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  // Exclude with all-lowercase "node_modules" — should still exclude "Node_Modules".
  const char *query_json = R"({
    "pattern": "*",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true,
      "excludePatterns": ["node_modules"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    // The excluded folder's file must not appear.
    ASSERT(path.find("Node_Modules") == std::string::npos);
    ASSERT(path.find("node_modules") == std::string::npos);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_exclude_ci"));
  std::cout << "  \xE2\x9C\x93 test_search_files_exclude_patterns_case_insensitive passed"
            << std::endl;
  return 0;
}

int test_search_by_tags_with_file_patterns_case_insensitive() {
  std::cout << "  Running test_search_by_tags_with_file_patterns_case_insensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_tags_fp_ci"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_tags_fp_ci").c_str(),
                               "{\"name\":\"Test Tags FP CI\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create files with lowercase extensions.
  char *file1_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.md", &file1_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file1_id);

  char *file2_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "data.txt", &file2_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file2_id);

  char *file3_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "draft.md", &file3_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file3_id);

  // Tag all three files.
  err = vxcore_tag_create(ctx, notebook_id, "review");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "notes.md", "review");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "data.txt", "review");
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_tag(ctx, notebook_id, "draft.md", "review");
  ASSERT_EQ(err, VXCORE_OK);

  // Use uppercase filePatterns "*.MD" — should still match lowercase .md files.
  const char *query_json = R"({
    "tags": ["review"],
    "operator": "AND",
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false,
      "filePatterns": ["*.MD"]
    }
  })";

  char *results = nullptr;
  err = vxcore_search_by_tags(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  // Only notes.md and draft.md should match, not data.txt.
  ASSERT_EQ(json_results["matchCount"].get<int>(), 2);

  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    ASSERT(path.find(".md") != std::string::npos);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_tags_fp_ci"));
  std::cout << "  \xE2\x9C\x93 test_search_by_tags_with_file_patterns_case_insensitive passed"
            << std::endl;
  return 0;
}

int test_search_files_path_matching_case_insensitive() {
  std::cout << "  Running test_search_files_path_matching_case_insensitive..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_path_ci"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("test_search_path_ci").c_str(),
                             "{\"name\":\"Test Path CI\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a folder with title-case name.
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "Reports", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(folder_id);

  // Create a file inside it whose basename does NOT contain "reports".
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "Reports", "summary.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  // Search with lowercase "reports" — should match via path even though basename is "summary.md".
  {
    const char *query_json = R"({
      "pattern": "reports",
      "includeFiles": true,
      "includeFolders": true,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": true
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    // Should find at least the "Reports" folder itself and "Reports/summary.md" via path match.
    ASSERT(json_results["matchCount"].get<int>() >= 2);

    bool found_folder = false;
    bool found_file = false;
    for (const auto &item : json_results["matches"]) {
      std::string path = item["path"].get<std::string>();
      if (item.contains("type") && item["type"].get<std::string>() == "folder") {
        found_folder = true;
      }
      if (path.find("summary.md") != std::string::npos) {
        found_file = true;
      }
    }
    ASSERT(found_folder);
    ASSERT(found_file);

    vxcore_string_free(results);
  }

  // Search with all-uppercase "REPORTS" — same expectation.
  {
    const char *query_json = R"({
      "pattern": "REPORTS",
      "includeFiles": true,
      "includeFolders": true,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": true
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT(json_results["matchCount"].get<int>() >= 2);

    bool found_folder = false;
    bool found_file = false;
    for (const auto &item : json_results["matches"]) {
      std::string path = item["path"].get<std::string>();
      if (item.contains("type") && item["type"].get<std::string>() == "folder") {
        found_folder = true;
      }
      if (path.find("summary.md") != std::string::npos) {
        found_file = true;
      }
    }
    ASSERT(found_folder);
    ASSERT(found_file);

    vxcore_string_free(results);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_path_ci"));
  std::cout << "  \xE2\x9C\x93 test_search_files_path_matching_case_insensitive passed"
            << std::endl;
  return 0;
}

// ============================================================================
// Raw Notebook Search Tests
// ============================================================================

int test_raw_search_files_by_name() {
  std::cout << "  Running test_raw_search_files_by_name..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_search_name"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_search_name").c_str(),
                               "{\"name\":\"Raw Search Name\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "todo.txt", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  char *f3 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "readme.md", &f3);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f3);

  const char *query_json = R"({
    "pattern": "*.md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 2);

  bool found_notes = false;
  bool found_readme = false;
  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    if (path.find("notes.md") != std::string::npos) found_notes = true;
    if (path.find("readme.md") != std::string::npos) found_readme = true;
  }
  ASSERT(found_notes);
  ASSERT(found_readme);
  VxCoreFileSearchResult *typed = nullptr;
  ASSERT_EQ(vxcore_search_files_typed(ctx, notebook_id, query_json, nullptr, &typed), VXCORE_OK);
  ASSERT_TRUE(typed_file_json(*vxcore_file_search_result_view(typed)) == json_results);
  vxcore_file_search_result_free(typed);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_search_name"));
  std::cout << "  \xE2\x9C\x93 test_raw_search_files_by_name passed" << std::endl;
  return 0;
}

int test_raw_search_content() {
  std::cout << "  Running test_raw_search_content..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_search_content"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_search_content").c_str(),
                               "{\"name\":\"Raw Search Content\"}", VXCORE_NOTEBOOK_RAW,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "alpha.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "beta.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  write_file(get_test_path("test_raw_search_content") + "/alpha.md",
             "The quick brown fox jumps over the lazy dog\n");
  write_file(get_test_path("test_raw_search_content") + "/beta.md", "Nothing interesting here\n");

  const char *query_json = R"({
    "pattern": "quick brown",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": false
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"].size(), 1);

  std::string path = json_results["matches"][0]["path"].get<std::string>();
  ASSERT(path.find("alpha.md") != std::string::npos);
  ASSERT_EQ(json_results["matches"][0]["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"][0]["matches"][0]["lineNumber"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"][0]["matches"][0]["lineText"].get<std::string>(),
            "The quick brown fox jumps over the lazy dog");
  VxCoreContentSearchResult *typed = nullptr;
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, query_json, nullptr, &typed), VXCORE_OK);
  ASSERT_TRUE(typed_content_json(*vxcore_content_search_result_view(typed)) == json_results);
  vxcore_content_search_result_free(typed);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_search_content"));
  std::cout << "  \xE2\x9C\x93 test_raw_search_content passed" << std::endl;
  return 0;
}

int test_raw_search_empty_notebook() {
  std::cout << "  Running test_raw_search_empty_notebook..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_search_empty"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("test_raw_search_empty").c_str(),
                             "{\"name\":\"Raw Search Empty\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // File name search on empty notebook
  {
    const char *query_json = R"({
      "pattern": "*.md",
      "includeFiles": true,
      "includeFolders": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": true
      }
    })";

    char *results = nullptr;
    err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
    ASSERT_EQ(json_results["matches"].size(), 0);

    vxcore_string_free(results);
  }

  // Content search on empty notebook
  {
    const char *query_json = R"({
      "pattern": "anything",
      "caseSensitive": false,
      "wholeWord": false,
      "regex": false,
      "maxResults": 100,
      "scope": {
        "folderPath": ".",
        "recursive": true
      }
    })";

    char *results = nullptr;
    err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(results);

    auto json_results = nlohmann::json::parse(results);
    ASSERT_EQ(json_results["matchCount"].get<int>(), 0);
    ASSERT_EQ(json_results["matches"].size(), 0);
    ASSERT_EQ(json_results["truncated"].get<bool>(), false);

    vxcore_string_free(results);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_search_empty"));
  std::cout << "  \xE2\x9C\x93 test_raw_search_empty_notebook passed" << std::endl;
  return 0;
}

int test_raw_search_nested_folders() {
  std::cout << "  Running test_raw_search_nested_folders..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_search_nested"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("test_raw_search_nested").c_str(),
                             "{\"name\":\"Raw Search Nested\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create nested structure: root/file1.md, docs/file2.md, docs/deep/file3.md
  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file1.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  char *docs_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &docs_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(docs_id);

  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "file2.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  char *deep_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, "docs", "deep", &deep_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(deep_id);

  char *f3 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs/deep", "file3.md", &f3);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f3);

  // Also create a .txt file to verify pattern filtering
  char *f4 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "notes.txt", &f4);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f4);

  const char *query_json = R"({
    "pattern": "*.md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_files(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 3);

  bool found_file1 = false;
  bool found_file2 = false;
  bool found_file3 = false;
  for (const auto &item : json_results["matches"]) {
    std::string path = item["path"].get<std::string>();
    if (path.find("file1.md") != std::string::npos) found_file1 = true;
    if (path.find("docs/file2.md") != std::string::npos) found_file2 = true;
    if (path.find("docs/deep/file3.md") != std::string::npos) found_file3 = true;
  }
  ASSERT(found_file1);
  ASSERT(found_file2);
  ASSERT(found_file3);

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_search_nested"));
  std::cout << "  \xE2\x9C\x93 test_raw_search_nested_folders passed" << std::endl;
  return 0;
}

int test_raw_search_content_in_subfolder() {
  std::cout << "  Running test_raw_search_content_in_subfolder..." << std::endl;
  cleanup_test_dir(get_test_path("test_raw_search_content_sub"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_raw_search_content_sub").c_str(),
                               "{\"name\":\"Raw Search Content Sub\"}", VXCORE_NOTEBOOK_RAW,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create docs/guide.md with known content
  char *docs_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &docs_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(docs_id);

  char *f1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "guide.md", &f1);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f1);

  // Also create a root file without the target content
  char *f2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "index.md", &f2);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(f2);

  write_file(get_test_path("test_raw_search_content_sub") + "/docs/guide.md",
             "# Getting Started\nThis is the installation guide for vxcore.\n");
  write_file(get_test_path("test_raw_search_content_sub") + "/index.md",
             "# Index\nWelcome to the project.\n");

  const char *query_json = R"({
    "pattern": "installation guide",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 100,
    "scope": {
      "folderPath": ".",
      "recursive": true
    }
  })";

  char *results = nullptr;
  err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"].size(), 1);

  std::string path = json_results["matches"][0]["path"].get<std::string>();
  ASSERT(path.find("docs/guide.md") != std::string::npos);
  ASSERT_EQ(json_results["matches"][0]["matchCount"].get<int>(), 1);
  ASSERT_EQ(json_results["matches"][0]["matches"][0]["lineNumber"].get<int>(), 2);
  ASSERT_EQ(json_results["matches"][0]["matches"][0]["lineText"].get<std::string>(),
            "This is the installation guide for vxcore.");

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_raw_search_content_sub"));
  std::cout << "  \xE2\x9C\x93 test_raw_search_content_in_subfolder passed" << std::endl;
  return 0;
}

// ============================================================================
// T6: Empirical concurrency / exception coverage for the caller-helps-drain
// SearchParallel rewrite. Every hang-capable subtest runs the search on a
// dedicated thread and fails (rather than hanging the suite) if it does not
// finish within a watchdog budget.
// ============================================================================

// Runs `fn` on a worker thread; returns false if it does not finish within
// `timeout_seconds`. A stuck worker is detached so a regression surfaces as a
// failed assertion instead of a frozen ctest run.
template <typename Fn>
static bool run_with_watchdog(Fn fn, int timeout_seconds) {
  std::promise<void> done_promise;
  std::future<void> done = done_promise.get_future();
  std::thread worker([&]() {
    fn();
    done_promise.set_value();
  });
  bool finished = done.wait_for(std::chrono::seconds(timeout_seconds)) == std::future_status::ready;
  if (finished) {
    worker.join();
  } else {
    worker.detach();
  }
  return finished;
}

static std::string pad3(int i) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%03d", i);
  return std::string(buf);
}

int test_search_content_no_external_drain() {
  std::cout << "  Running test_search_content_no_external_drain..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_no_external_drain"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_no_external_drain").c_str(),
                               "{\"name\":\"No External Drain\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  const int kFileCount = 80;
  for (int i = 0; i < kFileCount; ++i) {
    char *file_id = nullptr;
    std::string file_name = "nd_" + pad3(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_no_external_drain") + "/" + file_name,
               "self_drain_marker\n");
  }

  const char *query_json = R"({
    "pattern": "self_drain_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 1000,
    "scope": { "folderPath": ".", "recursive": true }
  })";

  char *results = nullptr;
  VxCoreError search_err = VXCORE_ERR_UNKNOWN;
  bool finished = run_with_watchdog(
      [&]() {
        search_err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
      },
      10);
  ASSERT(finished);
  ASSERT_EQ(search_err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), kFileCount);
  ASSERT_EQ(json_results["matches"].size(), 80);
  for (int i = 0; i < kFileCount; ++i) {
    std::string expected = "nd_" + pad3(i) + ".md";
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string basename = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);
    ASSERT_EQ(basename, expected);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_no_external_drain"));
  std::cout << "  \xE2\x9C\x93 test_search_content_no_external_drain passed" << std::endl;
  return 0;
}

int test_search_content_multidrain_parallelism() {
  std::cout << "  Running test_search_content_multidrain_parallelism..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_multidrain_parallelism"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_multidrain_parallelism").c_str(),
                               "{\"name\":\"Multidrain Parallelism\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  const int kFileCount = 200;
  for (int i = 0; i < kFileCount; ++i) {
    char *file_id = nullptr;
    std::string file_name = "mp_" + pad3(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_multidrain_parallelism") + "/" + file_name,
               "parallel_marker\n");
  }

  const char *query_json = R"({
    "pattern": "parallel_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 5000,
    "scope": { "folderPath": ".", "recursive": true }
  })";

  vxcore::SimpleSearchBackend::TestArmParallelismProbe(
      std::min<size_t>(4, static_cast<size_t>(kFileCount)));

  std::atomic<bool> stop{false};
  std::vector<std::thread> drainers;
  for (int t = 0; t < 4; ++t) {
    drainers.emplace_back([ctx, &stop]() {
      while (!stop.load(std::memory_order_acquire)) {
        vxcore_work_queue_process_next(ctx, "vxcore.search", 100);
      }
    });
  }

  char *results = nullptr;
  VxCoreError search_err = VXCORE_ERR_UNKNOWN;
  bool finished = run_with_watchdog(
      [&]() {
        search_err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
      },
      15);

  stop.store(true, std::memory_order_release);
  for (auto &d : drainers) {
    d.join();
  }

  size_t distinct = vxcore::SimpleSearchBackend::TestDistinctWorkerThreadCount();
  vxcore::SimpleSearchBackend::TestArmParallelismProbe(0);

  ASSERT(finished);
  ASSERT_EQ(search_err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  std::cout << "    observed distinct worker threads = " << distinct << std::endl;
  ASSERT(distinct >= 2);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), kFileCount);
  ASSERT_EQ(json_results["matches"].size(), 200);
  for (int i = 0; i < kFileCount; ++i) {
    std::string expected = "mp_" + pad3(i) + ".md";
    std::string path = json_results["matches"][i]["path"].get<std::string>();
    size_t last_slash = path.find_last_of('/');
    std::string basename = (last_slash == std::string::npos) ? path : path.substr(last_slash + 1);
    ASSERT_EQ(basename, expected);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_multidrain_parallelism"));
  std::cout << "  \xE2\x9C\x93 test_search_content_multidrain_parallelism passed" << std::endl;
  return 0;
}

int test_search_content_concurrent_no_deadlock() {
  std::cout << "  Running test_search_content_concurrent_no_deadlock..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_concurrent_nb1"));
  cleanup_test_dir(get_test_path("test_content_concurrent_nb2"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *nb1 = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_concurrent_nb1").c_str(),
                               "{\"name\":\"Concurrent NB1\"}", VXCORE_NOTEBOOK_BUNDLED, &nb1);
  ASSERT_EQ(err, VXCORE_OK);

  char *nb2 = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_concurrent_nb2").c_str(),
                               "{\"name\":\"Concurrent NB2\"}", VXCORE_NOTEBOOK_BUNDLED, &nb2);
  ASSERT_EQ(err, VXCORE_OK);

  const int kFileCount = 60;
  for (int i = 0; i < kFileCount; ++i) {
    std::string file_name = "cc_" + pad3(i) + ".md";
    char *id1 = nullptr;
    err = vxcore_file_create(ctx, nb1, ".", file_name.c_str(), &id1);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(id1);
    write_file(get_test_path("test_content_concurrent_nb1") + "/" + file_name,
               "concurrent_marker\n");

    char *id2 = nullptr;
    err = vxcore_file_create(ctx, nb2, ".", file_name.c_str(), &id2);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(id2);
    write_file(get_test_path("test_content_concurrent_nb2") + "/" + file_name,
               "concurrent_marker\n");
  }

  const char *query_json = R"({
    "pattern": "concurrent_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 5000,
    "scope": { "folderPath": ".", "recursive": true }
  })";

  VxCoreError e1 = VXCORE_ERR_UNKNOWN;
  VxCoreError e2 = VXCORE_ERR_UNKNOWN;
  char *r1 = nullptr;
  char *r2 = nullptr;
  bool finished = run_with_watchdog(
      [&]() {
        std::thread t1([&]() { e1 = vxcore_search_content(ctx, nb1, query_json, nullptr, &r1); });
        std::thread t2([&]() { e2 = vxcore_search_content(ctx, nb2, query_json, nullptr, &r2); });
        t1.join();
        t2.join();
      },
      20);
  ASSERT(finished);
  ASSERT_EQ(e1, VXCORE_OK);
  ASSERT_EQ(e2, VXCORE_OK);
  ASSERT_NOT_NULL(r1);
  ASSERT_NOT_NULL(r2);

  auto j1 = nlohmann::json::parse(r1);
  auto j2 = nlohmann::json::parse(r2);
  ASSERT_EQ(j1["matchCount"].get<int>(), kFileCount);
  ASSERT_EQ(j2["matchCount"].get<int>(), kFileCount);

  vxcore_string_free(r1);
  vxcore_string_free(r2);
  vxcore_string_free(nb1);
  vxcore_string_free(nb2);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_concurrent_nb1"));
  cleanup_test_dir(get_test_path("test_content_concurrent_nb2"));
  std::cout << "  \xE2\x9C\x93 test_search_content_concurrent_no_deadlock passed" << std::endl;
  return 0;
}

int test_search_content_queue_shutdown_unblocks() {
  std::cout << "  Running test_search_content_queue_shutdown_unblocks..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  std::atomic<bool> returned{false};
  std::thread blocker([ctx, &returned]() {
    vxcore_work_queue_process_next(ctx, "vxcore.search", -1);
    returned.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  vxcore_work_queue_shutdown(ctx, "vxcore.search");

  auto start = std::chrono::steady_clock::now();
  while (!returned.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  bool unblocked = returned.load(std::memory_order_acquire);
  if (unblocked) {
    blocker.join();
  } else {
    blocker.detach();
  }
  ASSERT(unblocked);

  vxcore_context_destroy(ctx);
  std::cout << "  \xE2\x9C\x93 test_search_content_queue_shutdown_unblocks passed" << std::endl;
  return 0;
}

int test_search_content_unreadable_file_no_strand() {
  std::cout << "  Running test_search_content_unreadable_file_no_strand..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_unreadable_file"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_unreadable_file").c_str(),
                               "{\"name\":\"Unreadable File\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  const int kFileCount = 60;
  const int kVictim = 30;
  for (int i = 0; i < kFileCount; ++i) {
    char *file_id = nullptr;
    std::string file_name = "st_" + pad3(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_unreadable_file") + "/" + file_name, "strand_marker\n");
  }

  // Invariant under test: an indexed-but-missing file is still enumerated, so
  // its work item's ifstream open fails yet MUST still decrement `remaining`.
  std::string victim_name = "st_" + pad3(kVictim) + ".md";
  std::string victim_path = get_test_path("test_content_unreadable_file") + "/" + victim_name;
  std::error_code ec;
  std::filesystem::remove(utf8_to_fs_path(victim_path), ec);
  ASSERT(!std::filesystem::exists(utf8_to_fs_path(victim_path)));

  const char *query_json = R"({
    "pattern": "strand_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": false,
    "maxResults": 5000,
    "scope": { "folderPath": ".", "recursive": true }
  })";

  char *results = nullptr;
  VxCoreError search_err = VXCORE_ERR_UNKNOWN;
  bool finished = run_with_watchdog(
      [&]() {
        search_err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
      },
      10);
  ASSERT(finished);
  ASSERT_EQ(search_err, VXCORE_OK);
  ASSERT_NOT_NULL(results);

  auto json_results = nlohmann::json::parse(results);
  ASSERT_EQ(json_results["matchCount"].get<int>(), kFileCount - 1);
  for (const auto &matched_file : json_results["matches"]) {
    std::string path = matched_file["path"].get<std::string>();
    ASSERT(path.find(victim_name) == std::string::npos);
  }

  vxcore_string_free(results);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_unreadable_file"));
  std::cout << "  \xE2\x9C\x93 test_search_content_unreadable_file_no_strand passed" << std::endl;
  return 0;
}

int test_search_content_throwing_match_no_crash() {
  std::cout << "  Running test_search_content_throwing_match_no_crash..." << std::endl;
  vxcore_set_test_mode(1);
  cleanup_test_dir(get_test_path("test_content_throwing_match"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_content_throwing_match").c_str(),
                               "{\"name\":\"Throwing Match\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  const int kFileCount = 60;
  for (int i = 0; i < kFileCount; ++i) {
    char *file_id = nullptr;
    std::string file_name = "tm_" + pad3(i) + ".md";
    err = vxcore_file_create(ctx, notebook_id, ".", file_name.c_str(), &file_id);
    ASSERT_EQ(err, VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(get_test_path("test_content_throwing_match") + "/" + file_name, "scan_marker\n");
  }

  const char *query_json = R"({
    "pattern": "scan_marker",
    "caseSensitive": false,
    "wholeWord": false,
    "regex": true,
    "maxResults": 5000,
    "scope": { "folderPath": ".", "recursive": true }
  })";

  // libstdc++'s std::regex executor cannot throw at match time (its executor
  // has zero __throw_regex_error sites; backtracking hangs and deep nesting
  // segfaults instead). Induce a real scan-path throw via the sanctioned
  // one-shot test seam to exercise the identical work-item -> first_exc ->
  // initiator rethrow -> SearchContent catch -> VXCORE_ERR_UNKNOWN path.
  vxcore::SimpleSearchBackend::TestArmScanThrowOnce();

  char *results = nullptr;
  VxCoreError search_err = VXCORE_OK;
  bool finished = run_with_watchdog(
      [&]() {
        search_err = vxcore_search_content(ctx, notebook_id, query_json, nullptr, &results);
      },
      10);
  ASSERT(finished);
  ASSERT_EQ(search_err, VXCORE_ERR_UNKNOWN);

  if (results != nullptr) {
    vxcore_string_free(results);
  }
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_content_throwing_match"));
  std::cout << "  \xE2\x9C\x93 test_search_content_throwing_match_no_crash passed" << std::endl;
  return 0;
}

int test_content_search_long_unicode_line_columns() {
  std::cout << "  Running test_content_search_long_unicode_line_columns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_long_unicode"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("test_search_long_unicode").c_str(),
                             "{\"name\":\"Long Unicode\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "unicode_many.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  // Mix BMP CJK (1 UTF-16 unit, 3 UTF-8 bytes), non-BMP emoji (2 UTF-16 units, 4 UTF-8 bytes),
  // and ASCII ".png" (4 UTF-16 units) repeated many times on a single line.
  // Each segment "图😀.png " has 1 + 2 + 4 + 1 = 8 UTF-16 code units; ".png" sits at +3..+7.
  constexpr int kRepeats = 200;
  std::string line;
  line.reserve(kRepeats * 16);
  for (int i = 0; i < kRepeats; ++i) {
    line += "\xE5\x9B\xBE\xF0\x9F\x98\x80.png ";
  }
  char *buf_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "unicode_many.md", &buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_set_content_raw(ctx, buf_id, line.data(), line.size());
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_save(ctx, buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_close(ctx, buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(buf_id);

  VxCoreContentSearchResult *result = nullptr;
  err = vxcore_search_content_typed(ctx, notebook_id, R"({"pattern":".png","maxResults":0})",
                                    nullptr, &result);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(result);
  const auto *view = vxcore_content_search_result_view(result);
  ASSERT_EQ(view->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view->files[0].match_count, static_cast<size_t>(kRepeats));
  for (int i = 0; i < kRepeats; ++i) {
    const auto &m = view->files[0].matches[static_cast<size_t>(i)];
    ASSERT_EQ(m.line_number, 1);
    ASSERT_EQ(m.column_start, i * 8 + 3);
    ASSERT_EQ(m.column_end, i * 8 + 7);
  }
  vxcore_content_search_result_free(result);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_long_unicode"));
  std::cout << "  ✓ test_content_search_long_unicode_line_columns passed" << std::endl;
  return 0;
}

int test_content_search_regex_multibyte_columns() {
  std::cout << "  Running test_content_search_regex_multibyte_columns..." << std::endl;
  cleanup_test_dir(get_test_path("test_search_regex_utf8"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_search_regex_utf8").c_str(),
                               "{\"name\":\"Regex UTF8\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "utf8.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);

  // "图X😀Y": BMP CJK (1 UTF-16 unit, 3 UTF-8 bytes), 'X' (col 1..2),
  // non-BMP emoji (2 UTF-16 units, 4 UTF-8 bytes), 'Y' (col 4..5).
  const std::string line =
      "\xE5\x9B\xBE"
      "X"
      "\xF0\x9F\x98\x80"
      "Y";
  char *buf_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "utf8.md", &buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_set_content_raw(ctx, buf_id, line.data(), line.size());
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_save(ctx, buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_close(ctx, buf_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(buf_id);

  // Byte-oriented std::regex "." matches individual UTF-8 bytes inside "图" and "😀",
  // but subsequent ASCII matches 'X' and 'Y' must still report exact UTF-16 columns.
  VxCoreContentSearchResult *result = nullptr;
  err = vxcore_search_content_typed(
      ctx, notebook_id, R"({"pattern":".","regex":true,"maxResults":0})", nullptr, &result);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(result);
  const auto *view = vxcore_content_search_result_view(result);
  ASSERT_EQ(view->file_count, static_cast<size_t>(1));
  // 3 bytes ('图') + 1 ('X') + 4 bytes ('😀') + 1 ('Y') = 9 byte matches.
  ASSERT_EQ(view->files[0].match_count, static_cast<size_t>(9));
  // Match index 3 is 'X' -> UTF-16 columns 1..2.
  ASSERT_EQ(view->files[0].matches[3].column_start, 1);
  ASSERT_EQ(view->files[0].matches[3].column_end, 2);
  // Match index 8 is 'Y' -> UTF-16 columns 4..5.
  ASSERT_EQ(view->files[0].matches[8].column_start, 4);
  ASSERT_EQ(view->files[0].matches[8].column_end, 5);
  vxcore_content_search_result_free(result);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_search_regex_utf8"));
  std::cout << "  ✓ test_content_search_regex_multibyte_columns passed" << std::endl;
  return 0;
}

int test_raw_search_files_readonly_metadata_and_date_filter() {
  std::cout << "  Running test_raw_search_files_readonly_metadata_and_date_filter..." << std::endl;
  const std::string root = get_test_path("test_raw_search_readonly_meta");
  cleanup_test_dir(root);
  const std::string outside = get_test_path("test_raw_search_outside");
  cleanup_test_dir(outside);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Raw Search Readonly\"}",
                                   VXCORE_NOTEBOOK_RAW, &notebook_id),
            VXCORE_OK);

  // 1. Create one file via vxcore_file_create so it has a cached UUID in metadata.db.
  char *indexed_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "indexed.md", &indexed_id_c), VXCORE_OK);
  const std::string indexed_id = indexed_id_c;
  vxcore_string_free(indexed_id_c);
  ASSERT(!indexed_id.empty());

  // 2. Create disk-only files/subfolders, a hidden dir, and (if permitted) a directory symlink.
  std::filesystem::create_directories(std::filesystem::path(root) / "sub");
  std::filesystem::create_directories(std::filesystem::path(root) / ".hidden_dir");
  std::filesystem::create_directories(std::filesystem::path(outside));
  auto write_file = [](const std::filesystem::path &p) {
    FILE *f = std::fopen(p.string().c_str(), "wb");
    ASSERT_NOT_NULL(f);
    std::fputs("# note\n", f);
    std::fclose(f);
    return 0;
  };
  ASSERT_EQ(write_file(std::filesystem::path(root) / "disk_only.md"), 0);
  ASSERT_EQ(write_file(std::filesystem::path(root) / "sub" / "nested.md"), 0);
  ASSERT_EQ(write_file(std::filesystem::path(root) / ".hidden_dir" / "secret.md"), 0);
  ASSERT_EQ(write_file(std::filesystem::path(outside) / "linked.md"), 0);

  std::error_code sym_ec;
  std::filesystem::create_directory_symlink(std::filesystem::path(outside),
                                            std::filesystem::path(root) / "linked_dir", sym_ec);
  const bool symlink_created = !sym_ec;

  const char *query_json = R"({
    "pattern": "",
    "includeFiles": true,
    "includeFolders": true,
    "matchTarget": "name",
    "maxResults": 50
  })";
  VxCoreFileSearchResult *typed = nullptr;
  ASSERT_EQ(
      vxcore_search_files_ex_typed(ctx, notebook_id, query_json, nullptr, nullptr, nullptr, &typed),
      VXCORE_OK);
  ASSERT_NOT_NULL(typed);

  const VxCoreFileSearchView *view = vxcore_file_search_result_view(typed);
  ASSERT_NOT_NULL(view);

  bool saw_indexed = false;
  bool saw_disk_only = false;
  bool saw_nested = false;
  bool saw_sub_folder = false;
  auto view_str = [](const VxCoreUtf8View &v) -> std::string {
    return (v.data && v.size > 0) ? std::string(v.data, v.size) : std::string();
  };
  for (size_t i = 0; i < view->file_count; ++i) {
    const auto &e = view->files[i];
    const std::string path = view_str(e.path);
    const std::string id = view_str(e.id);
    ASSERT(path.find(".hidden_dir") == std::string::npos);
    ASSERT(path.find("secret.md") == std::string::npos);
    if (symlink_created) {
      ASSERT(path.find("linked_dir") == std::string::npos);
      ASSERT(path.find("linked.md") == std::string::npos);
    }
    if (path == "indexed.md") {
      saw_indexed = true;
      ASSERT(!e.is_folder);
      ASSERT_EQ(id, indexed_id);
      ASSERT(e.modified_utc > 0);
    } else if (path == "disk_only.md") {
      saw_disk_only = true;
      ASSERT(!e.is_folder);
      // Must not mutate SQLite to fabricate an ID for disk-only files during search.
      ASSERT(id.empty());
      ASSERT(e.modified_utc > 0);
    } else if (path == "sub/nested.md") {
      saw_nested = true;
      ASSERT(!e.is_folder);
      ASSERT(id.empty());
      ASSERT(e.modified_utc > 0);
    } else if (path == "sub") {
      saw_sub_folder = true;
      ASSERT(e.is_folder);
      ASSERT(e.modified_utc > 0);
    }
  }
  ASSERT(saw_indexed);
  ASSERT(saw_disk_only);
  ASSERT(saw_nested);
  ASSERT(saw_sub_folder);
  vxcore_file_search_result_free(typed);
  typed = nullptr;

  // 3. Verify date filter on raw notebook still populates timestamps before filtering.
  const char *date_match_query = R"({
    "pattern": ".md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 50,
    "scope": {
      "dateFilter": {
        "field": "modified",
        "from": 1,
        "to": 4102444800000
      }
    }
  })";
  ASSERT_EQ(vxcore_search_files_ex_typed(ctx, notebook_id, date_match_query, nullptr, nullptr,
                                         nullptr, &typed),
            VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(typed)->file_count, static_cast<size_t>(3));
  vxcore_file_search_result_free(typed);
  typed = nullptr;

  const char *date_miss_query = R"({
    "pattern": ".md",
    "includeFiles": true,
    "includeFolders": false,
    "maxResults": 50,
    "scope": {
      "dateFilter": {
        "field": "modified",
        "from": 4102444800000
      }
    }
  })";
  ASSERT_EQ(vxcore_search_files_ex_typed(ctx, notebook_id, date_miss_query, nullptr, nullptr,
                                         nullptr, &typed),
            VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(typed)->file_count, static_cast<size_t>(0));
  vxcore_file_search_result_free(typed);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  cleanup_test_dir(outside);
  std::cout << "  \xe2\x9c\x93 test_raw_search_files_readonly_metadata_and_date_filter passed"
            << std::endl;
  return 0;
}

int test_search_files_early_stop_and_cancel() {
  std::cout << "  Running test_search_files_early_stop_and_cancel..." << std::endl;
  const std::string root = get_test_path("test_search_files_early_stop_cancel");
  cleanup_test_dir(root);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Raw Cancel Test\"}",
                                   VXCORE_NOTEBOOK_RAW, &notebook_id),
            VXCORE_OK);

  std::filesystem::create_directories(std::filesystem::path(root) / "a_dir");
  std::filesystem::create_directories(std::filesystem::path(root) / "z_dir");
  auto touch = [](const std::filesystem::path &p) {
    FILE *f = std::fopen(p.string().c_str(), "wb");
    ASSERT_NOT_NULL(f);
    std::fclose(f);
    return 0;
  };
  for (int i = 1; i <= 3; ++i) {
    ASSERT_EQ(touch(std::filesystem::path(root) / "a_dir" / ("hit_" + std::to_string(i) + ".md")),
              0);
  }
  for (int i = 0; i < 200; ++i) {
    ASSERT_EQ(touch(std::filesystem::path(root) / "z_dir" / ("other_" + std::to_string(i) + ".md")),
              0);
  }

  struct CancelCounter {
    int calls = 0;
    int cancel_at = -1;
  };
  auto cb = [](void *userdata) -> int {
    auto *c = static_cast<CancelCounter *>(userdata);
    ++c->calls;
    return (c->cancel_at > 0 && c->calls >= c->cancel_at) ? 1 : 0;
  };

  // 1. Early-stop proof: maxResults=2 in a_dir must stop before walking z_dir's 200 files.
  CancelCounter early_counter;
  const char *early_query = R"({
    "pattern": "hit",
    "includeFiles": true,
    "includeFolders": true,
    "matchTarget": "name",
    "maxResults": 2
  })";
  VxCoreFileSearchResult *typed = nullptr;
  ASSERT_EQ(vxcore_search_files_ex_typed(ctx, notebook_id, early_query, nullptr, cb, &early_counter,
                                         &typed),
            VXCORE_OK);
  ASSERT_NOT_NULL(typed);
  ASSERT_EQ(vxcore_file_search_result_view(typed)->file_count, static_cast<size_t>(2));
  ASSERT_EQ(vxcore_file_search_result_view(typed)->truncated, 1);
  // Walking z_dir's 200 files alone would invoke cancel_cb > 200 times.
  ASSERT(early_counter.calls < 50);
  vxcore_file_search_result_free(typed);
  typed = nullptr;

  // 2. Deterministic in-flight cancellation during large-directory enumeration:
  //    scope directly to z_dir (200 files) so cancel_cb triggers inside the every-64-entry
  //    directory_iterator poll (call 1 = SearchFiles entry, call 2 = CollectFilesInFolder entry,
  //    call 3 = ListFolderContentsForSearch entry, call 4 = entry 64, call 5 = entry 128).
  CancelCounter cancel_counter;
  cancel_counter.cancel_at = 5;
  const char *other_query = R"({
    "pattern": "other",
    "includeFiles": true,
    "includeFolders": false,
    "matchTarget": "name",
    "maxResults": 50,
    "scope": {
      "folderPath": "z_dir",
      "recursive": false
    }
  })";
  ASSERT_EQ(vxcore_search_files_ex_typed(ctx, notebook_id, other_query, nullptr, cb,
                                         &cancel_counter, &typed),
            VXCORE_ERR_CANCELLED);
  ASSERT(typed == nullptr);
  ASSERT_EQ(cancel_counter.calls, 5);

  // 3. Replacement search immediately after cancellation succeeds.
  ASSERT_EQ(vxcore_search_files_ex_typed(ctx, notebook_id, other_query, nullptr, nullptr, nullptr,
                                         &typed),
            VXCORE_OK);
  ASSERT_NOT_NULL(typed);
  ASSERT_EQ(vxcore_file_search_result_view(typed)->file_count, static_cast<size_t>(50));
  ASSERT_EQ(vxcore_file_search_result_view(typed)->truncated, 1);
  vxcore_file_search_result_free(typed);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  std::cout << "  \xe2\x9c\x93 test_search_files_early_stop_and_cancel passed" << std::endl;
  return 0;
}

int test_raw_content_search_readonly_uuid_and_encrypted_parity() {
  std::cout << "  Running test_raw_content_search_readonly_uuid_and_encrypted_parity..."
            << std::endl;
  const std::string root = get_test_path("test_raw_content_readonly_parity");
  cleanup_test_dir(root);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), "{\"name\":\"Raw Content Parity\"}",
                                   VXCORE_NOTEBOOK_RAW, &notebook_id),
            VXCORE_OK);

  auto write_text = [](const std::filesystem::path &p, const char *text) {
    std::ofstream f(p, std::ios::binary);
    ASSERT(f.is_open());
    f << text;
    ASSERT(f.good());
    return 0;
  };
  auto view_str = [](const VxCoreUtf8View &v) -> std::string {
    return (v.data && v.size > 0) ? std::string(v.data, v.size) : std::string();
  };

  // 1. Indexed file with cached UUID.
  char *indexed_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "indexed.md", &indexed_id_c), VXCORE_OK);
  const std::string indexed_id = indexed_id_c;
  vxcore_string_free(indexed_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "indexed.md", "findme indexed\n"), 0);

  // 2. Metadata-marked encrypted file without .vne suffix.
  char *secret_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "secret_marked.md", &secret_id_c), VXCORE_OK);
  vxcore_string_free(secret_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "secret_marked.md", "findme secret\n"), 0);
  ASSERT_EQ(
      vxcore_node_update_metadata(ctx, notebook_id, "secret_marked.md", "{\"encrypted\":true}"),
      VXCORE_OK);
  char *enc_sub_id_c = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "enc_sub", &enc_sub_id_c), VXCORE_OK);
  vxcore_string_free(enc_sub_id_c);
  char *nested_secret_id_c = nullptr;
  ASSERT_EQ(
      vxcore_file_create(ctx, notebook_id, "enc_sub", "nested_secret.md", &nested_secret_id_c),
      VXCORE_OK);
  vxcore_string_free(nested_secret_id_c);
  ASSERT_EQ(
      write_text(std::filesystem::path(root) / "enc_sub" / "nested_secret.md", "findme nested\n"),
      0);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id, "enc_sub/nested_secret.md",
                                        "{\"encrypted\":true}"),
            VXCORE_OK);
  char *unicode_secret_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".",
                               "\xc3\x89"
                               "cole.md",
                               &unicode_secret_id_c),
            VXCORE_OK);
  vxcore_string_free(unicode_secret_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / std::filesystem::u8path("\xc3\x89"
                                                                             "cole.md"),
                       "findme unicode\n"),
            0);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id,
                                        "\xc3\x89"
                                        "cole.md",
                                        "{\"encrypted\":true}"),
            VXCORE_OK);
  char *sigma_secret_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "\xcf\x83.md", &sigma_secret_id_c),
            VXCORE_OK);
  vxcore_string_free(sigma_secret_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / std::filesystem::u8path("\xcf\x83.md"),
                       "findme sigma\n"),
            0);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id, "\xcf\x83.md", "{\"encrypted\":true}"),
            VXCORE_OK);

  // 3. Disk-only files (never synced to SQLite).
  std::filesystem::create_directories(std::filesystem::path(root) / "sub");
  ASSERT_EQ(write_text(std::filesystem::path(root) / "disk_only.md", "findme disk\n"), 0);
  ASSERT_EQ(
      write_text(std::filesystem::path(root) / "sub" / "explicit_target.md", "findme explicit\n"),
      0);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "sub" / "sibling.md", "findme sibling\n"), 0);

  const char *content_query = R"({"pattern":"findme","maxResults":50})";

  // Blob content search: indexed.md keeps cached UUID, disk_only.md stays id-less, secret skipped.
  VxCoreContentSearchResult *blob = nullptr;
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, content_query, nullptr, &blob),
            VXCORE_OK);
  ASSERT_NOT_NULL(blob);
  const VxCoreContentSearchView *blob_view = vxcore_content_search_result_view(blob);
  ASSERT_EQ(blob_view->encrypted_skipped_count, static_cast<size_t>(4));
  ASSERT_EQ(blob_view->file_count, static_cast<size_t>(4));
  bool saw_indexed = false;
  bool saw_disk_only = false;
  for (size_t i = 0; i < blob_view->file_count; ++i) {
    const std::string p = view_str(blob_view->files[i].path);
    const std::string id = view_str(blob_view->files[i].id);
    ASSERT(p != "secret_marked.md" && p != "enc_sub/nested_secret.md" &&
           p != "\xc3\x89"
                "cole.md" &&
           p != "\xcf\x83.md");
    if (p == "indexed.md") {
      saw_indexed = true;
      ASSERT_EQ(id, indexed_id);
    } else if (p == "disk_only.md") {
      saw_disk_only = true;
      ASSERT(id.empty());
    }
  }
  ASSERT(saw_indexed);
  ASSERT(saw_disk_only);
  vxcore_content_search_result_free(blob);
  blob = nullptr;

  // Streaming content search with batch_size=1: same UUID preservation and encrypted skip count.
  struct StreamAccum {
    std::mutex mu;
    std::map<std::string, std::string> ids_by_path;
    size_t encrypted_skipped = 0;
  } accum;
  auto batch_cb = [](int batch_index, int /*total*/, const VxCoreContentSearchView *view,
                     void *ud) {
    auto *a = static_cast<StreamAccum *>(ud);
    std::lock_guard<std::mutex> lock(a->mu);
    if (batch_index == 0) {
      a->encrypted_skipped = view->encrypted_skipped_count;
    }
    for (size_t i = 0; i < view->file_count; ++i) {
      const auto &f = view->files[i];
      std::string p = (f.path.data && f.path.size > 0) ? std::string(f.path.data, f.path.size) : "";
      std::string id = (f.id.data && f.id.size > 0) ? std::string(f.id.data, f.id.size) : "";
      a->ids_by_path[p] = id;
    }
  };
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, content_query, nullptr, 1,
                                                  batch_cb, &accum, nullptr),
            VXCORE_OK);
  ASSERT_EQ(accum.encrypted_skipped, static_cast<size_t>(4));
  ASSERT_EQ(accum.ids_by_path.size(), static_cast<size_t>(4));
  ASSERT_EQ(accum.ids_by_path["indexed.md"], indexed_id);
  ASSERT(accum.ids_by_path["disk_only.md"].empty());
  ASSERT(accum.ids_by_path.find("secret_marked.md") == accum.ids_by_path.end());
  ASSERT(accum.ids_by_path.find("enc_sub/nested_secret.md") == accum.ids_by_path.end());
  ASSERT(accum.ids_by_path.find("\xc3\x89"
                                "cole.md") == accum.ids_by_path.end());
  ASSERT(accum.ids_by_path.find("\xcf\x83.md") == accum.ids_by_path.end());

#ifdef _WIN32
  // Windows case-insensitive path aliases must still hit the encrypted-marker set in both
  // blob and streaming content search (explicit files and folder-scoped queries).
  const std::string upper_explicit =
      std::string(R"({"files":["SECRET_MARKED.md","ENC_SUB/NESTED_SECRET.md",")") +
      "\xc3\xa9"
      "cole.md" +
      R"(",")" + "\xce\xa3.md" + R"("]})";
  ASSERT_EQ(
      vxcore_search_content_typed(ctx, notebook_id, content_query, upper_explicit.c_str(), &blob),
      VXCORE_OK);
  ASSERT_NOT_NULL(blob);
  ASSERT_EQ(vxcore_content_search_result_view(blob)->file_count, static_cast<size_t>(0));
  ASSERT_EQ(vxcore_content_search_result_view(blob)->encrypted_skipped_count,
            static_cast<size_t>(4));
  vxcore_content_search_result_free(blob);
  blob = nullptr;

  StreamAccum alias_accum;
  ASSERT_EQ(
      vxcore_search_content_streaming_typed(ctx, notebook_id, content_query, upper_explicit.c_str(),
                                            1, batch_cb, &alias_accum, nullptr),
      VXCORE_OK);
  ASSERT_EQ(alias_accum.ids_by_path.size(), static_cast<size_t>(0));
  ASSERT_EQ(alias_accum.encrypted_skipped, static_cast<size_t>(4));

  const char *upper_scope_query =
      R"({"pattern":"findme","maxResults":50,"scope":{"folderPath":"ENC_SUB"}})";
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, upper_scope_query, nullptr, &blob),
            VXCORE_OK);
  ASSERT_NOT_NULL(blob);
  ASSERT_EQ(vxcore_content_search_result_view(blob)->file_count, static_cast<size_t>(0));
  ASSERT_EQ(vxcore_content_search_result_view(blob)->encrypted_skipped_count,
            static_cast<size_t>(1));
  vxcore_content_search_result_free(blob);
  blob = nullptr;

  StreamAccum scope_accum;
  ASSERT_EQ(vxcore_search_content_streaming_typed(ctx, notebook_id, upper_scope_query, nullptr, 1,
                                                  batch_cb, &scope_accum, nullptr),
            VXCORE_OK);
  ASSERT_EQ(scope_accum.ids_by_path.size(), static_cast<size_t>(0));
  ASSERT_EQ(scope_accum.encrypted_skipped, static_cast<size_t>(1));
#endif

  // Explicit disk-only input file must NOT sync SQLite for the target or its sibling.
  const char *explicit_input = R"({"files":["sub/explicit_target.md"]})";
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, content_query, explicit_input, &blob),
            VXCORE_OK);
  ASSERT_NOT_NULL(blob);
  const VxCoreContentSearchView *exp_view = vxcore_content_search_result_view(blob);
  ASSERT_EQ(exp_view->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(exp_view->files[0].path), std::string("sub/explicit_target.md"));
  ASSERT(view_str(exp_view->files[0].id).empty());
  vxcore_content_search_result_free(blob);

  // Confirm neither explicit_target.md nor sibling.md gained a SQLite UUID.
  VxCoreFileSearchResult *file_check = nullptr;
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"","includeFiles":true,"includeFolders":false,"scope":{"folderPath":"sub"}})",
          nullptr, nullptr, nullptr, &file_check),
      VXCORE_OK);
  const VxCoreFileSearchView *fc_view = vxcore_file_search_result_view(file_check);
  ASSERT_EQ(fc_view->file_count, static_cast<size_t>(2));
  for (size_t i = 0; i < fc_view->file_count; ++i) {
    ASSERT(view_str(fc_view->files[i].id).empty());
  }
  vxcore_file_search_result_free(file_check);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  std::cout << "  \xe2\x9c\x93 test_raw_content_search_readonly_uuid_and_encrypted_parity passed"
            << std::endl;
  return 0;
}

int test_raw_search_ignored_bfs_and_cache() {
  std::cout << "  Running test_raw_search_ignored_bfs_and_cache..." << std::endl;
  const std::string root = get_test_path("test_raw_search_ignored_bfs_cache");
  cleanup_test_dir(root);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(),
                                   "{\"name\":\"Raw Opt\",\"ignored\":[\"ignored_dir\",\"*.bak\"]}",
                                   VXCORE_NOTEBOOK_RAW, &notebook_id),
            VXCORE_OK);

  auto write_text = [](const std::filesystem::path &p, const char *text) {
    FILE *f = std::fopen(p.string().c_str(), "wb");
    ASSERT_NOT_NULL(f);
    std::fputs(text, f);
    std::fclose(f);
    return 0;
  };
  auto view_str = [](const VxCoreUtf8View &v) -> std::string {
    return (v.data && v.size > 0) ? std::string(v.data, v.size) : std::string();
  };

  std::filesystem::create_directories(std::filesystem::path(root) / "ignored_dir");
  std::filesystem::create_directories(std::filesystem::path(root) / "a_dir" / "d1" / "d2");
  std::filesystem::create_directories(std::filesystem::path(root) / "z_dir");
  ASSERT_EQ(write_text(std::filesystem::path(root) / "ignored_dir" / "skip.md", "tok\n"), 0);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "backup.bak", "tok\n"), 0);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "a_dir" / "d1" / "d2" / "deep.md", "tok\n"),
            0);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "z_dir" / "shallow.md", "tok\n"), 0);

  // 1. config.ignored prunes ignored_dir and *.bak from both SearchFiles and SearchContent.
  VxCoreFileSearchResult *files_res = nullptr;
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"","includeFiles":true,"includeFolders":true,"matchTarget":"name","maxResults":50})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  const VxCoreFileSearchView *fv = vxcore_file_search_result_view(files_res);
  for (size_t i = 0; i < fv->file_count; ++i) {
    const std::string p = view_str(fv->files[i].path);
    ASSERT(p.find("ignored_dir") == std::string::npos);
    ASSERT(p.find("backup.bak") == std::string::npos);
  }
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  // Content search also respects config.ignored.
  VxCoreContentSearchResult *content_res = nullptr;
  ASSERT_EQ(vxcore_search_content_typed(ctx, notebook_id, R"({"pattern":"tok","maxResults":50})",
                                        nullptr, &content_res),
            VXCORE_OK);
  ASSERT_NOT_NULL(content_res);
  const VxCoreContentSearchView *cv = vxcore_content_search_result_view(content_res);
  ASSERT_EQ(cv->file_count, static_cast<size_t>(2));
  for (size_t i = 0; i < cv->file_count; ++i) {
    const std::string p = view_str(cv->files[i].path);
    ASSERT(p.find("ignored_dir") == std::string::npos);
    ASSERT(p.find("backup.bak") == std::string::npos);
  }
  vxcore_content_search_result_free(content_res);
  content_res = nullptr;

  // Ordinary folder listing agrees with search on config.ignored.
  VxCoreFolderListing *root_listing = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &root_listing), VXCORE_OK);
  const auto *rv = vxcore_folder_listing_view(root_listing);
  for (size_t i = 0; i < rv->folder_count; ++i) {
    ASSERT(view_str(rv->folders[i].name) != "ignored_dir");
  }
  for (size_t i = 0; i < rv->file_count; ++i) {
    ASSERT(view_str(rv->files[i].name) != "backup.bak");
  }
  vxcore_folder_listing_free(root_listing);

  // 2. BFS early-stop: shallow z_dir/shallow.md (depth 1) beats a_dir/d1/d2/deep.md (depth 3).
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":".md","includeFiles":true,"includeFolders":false,"matchTarget":"name","maxResults":1})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(files_res)->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(vxcore_file_search_result_view(files_res)->files[0].path),
            std::string("z_dir/shallow.md"));
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  // 3. Cache invalidation on CreateFile / DeleteFile + dateFilter on warmed cache.
  char *created_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "z_dir", "created_via_api.md", &created_id),
            VXCORE_OK);
  vxcore_string_free(created_id);

  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"created_via_api","includeFiles":true,"includeFolders":false,"matchTarget":"name","maxResults":10})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(files_res)->file_count, static_cast<size_t>(1));
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  ASSERT_EQ(vxcore_node_delete(ctx, notebook_id, "z_dir/created_via_api.md"), VXCORE_OK);
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"created_via_api","includeFiles":true,"includeFolders":false,"matchTarget":"name","maxResults":10})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(files_res)->file_count, static_cast<size_t>(0));
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  // Date filter on warmed cache still populates fresh timestamps.
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"shallow","includeFiles":true,"includeFolders":false,"maxResults":10,"scope":{"dateFilter":{"field":"modified","from":1,"to":4102444800000}}})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(files_res)->file_count, static_cast<size_t>(1));
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  // Updating config.ignored immediately invalidates the warmed search cache.
  ASSERT_EQ(vxcore_notebook_update_config(ctx, notebook_id,
                                          "{\"name\":\"Raw Opt\",\"ignored\":[\"*.bak\"]}"),
            VXCORE_OK);
  ASSERT_EQ(
      vxcore_search_files_ex_typed(
          ctx, notebook_id,
          R"({"pattern":"skip","includeFiles":true,"includeFolders":false,"matchTarget":"name","maxResults":10})",
          nullptr, nullptr, nullptr, &files_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_search_result_view(files_res)->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(vxcore_file_search_result_view(files_res)->files[0].path),
            std::string("ignored_dir/skip.md"));
  vxcore_file_search_result_free(files_res);
  files_res = nullptr;

  // Ignore -> list -> unignore preserves SQLite UUIDs and encrypted markers for existing entries.
  char *keep_file_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "keep_meta.md", &keep_file_id_c), VXCORE_OK);
  const std::string keep_file_id = keep_file_id_c;
  vxcore_string_free(keep_file_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "keep_meta.md", "secret_token\n"), 0);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id, "keep_meta.md", "{\"encrypted\":true}"),
            VXCORE_OK);

  char *keep_dir_id_c = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "keep_dir", &keep_dir_id_c), VXCORE_OK);
  vxcore_string_free(keep_dir_id_c);
  char *keep_sub_id_c = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "keep_dir", "child.md", &keep_sub_id_c),
            VXCORE_OK);
  const std::string keep_sub_id = keep_sub_id_c;
  vxcore_string_free(keep_sub_id_c);
  ASSERT_EQ(write_text(std::filesystem::path(root) / "keep_dir" / "child.md", "secret_token\n"), 0);
  ASSERT_EQ(
      vxcore_node_update_metadata(ctx, notebook_id, "keep_dir/child.md", "{\"encrypted\":true}"),
      VXCORE_OK);

  ASSERT_EQ(vxcore_notebook_update_config(
                ctx, notebook_id,
                "{\"name\":\"Raw Opt\",\"ignored\":[\"*.bak\",\"keep_meta.md\",\"keep_dir\"]}"),
            VXCORE_OK);
  VxCoreFolderListing *ignored_listing = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &ignored_listing), VXCORE_OK);
  for (size_t i = 0; i < vxcore_folder_listing_view(ignored_listing)->file_count; ++i) {
    ASSERT(view_str(vxcore_folder_listing_view(ignored_listing)->files[i].name) != "keep_meta.md");
  }
  for (size_t i = 0; i < vxcore_folder_listing_view(ignored_listing)->folder_count; ++i) {
    ASSERT(view_str(vxcore_folder_listing_view(ignored_listing)->folders[i].name) != "keep_dir");
  }
  vxcore_folder_listing_free(ignored_listing);

  // Unignore and confirm UUIDs and encrypted markers survived.
  ASSERT_EQ(vxcore_notebook_update_config(ctx, notebook_id,
                                          "{\"name\":\"Raw Opt\",\"ignored\":[\"*.bak\"]}"),
            VXCORE_OK);
  VxCoreFolderListing *restored_root = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &restored_root), VXCORE_OK);
  bool found_keep_file = false;
  for (size_t i = 0; i < vxcore_folder_listing_view(restored_root)->file_count; ++i) {
    if (view_str(vxcore_folder_listing_view(restored_root)->files[i].name) == "keep_meta.md") {
      found_keep_file = true;
      ASSERT_EQ(view_str(vxcore_folder_listing_view(restored_root)->files[i].id), keep_file_id);
    }
  }
  ASSERT(found_keep_file);
  vxcore_folder_listing_free(restored_root);

  VxCoreFolderListing *restored_sub = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "keep_dir", &restored_sub),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_listing_view(restored_sub)->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(vxcore_folder_listing_view(restored_sub)->files[0].id), keep_sub_id);
  vxcore_folder_listing_free(restored_sub);

  ASSERT_EQ(
      vxcore_search_content_typed(ctx, notebook_id, R"({"pattern":"secret_token","maxResults":50})",
                                  nullptr, &content_res),
      VXCORE_OK);
  ASSERT_EQ(vxcore_content_search_result_view(content_res)->file_count, static_cast<size_t>(0));
  ASSERT_EQ(vxcore_content_search_result_view(content_res)->encrypted_skipped_count,
            static_cast<size_t>(2));
  vxcore_content_search_result_free(content_res);
  content_res = nullptr;

  // 4. No-op SyncFolderFromFilesystem preserves UUIDs, and same-count rename on disk still syncs.
  VxCoreFolderListing *listing1 = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "z_dir", &listing1), VXCORE_OK);
  const auto *v1 = vxcore_folder_listing_view(listing1);
  ASSERT_EQ(v1->file_count, static_cast<size_t>(1));
  const std::string uuid1 = view_str(v1->files[0].id);
  ASSERT(!uuid1.empty());
  vxcore_folder_listing_free(listing1);

  VxCoreFolderListing *listing2 = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "z_dir", &listing2), VXCORE_OK);
  const auto *v2 = vxcore_folder_listing_view(listing2);
  ASSERT_EQ(v2->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(v2->files[0].id), uuid1);
  vxcore_folder_listing_free(listing2);

  std::filesystem::rename(std::filesystem::path(root) / "z_dir" / "shallow.md",
                          std::filesystem::path(root) / "z_dir" / "renamed.md");
  VxCoreFolderListing *listing3 = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "z_dir", &listing3), VXCORE_OK);
  const auto *v3 = vxcore_folder_listing_view(listing3);
  ASSERT_EQ(v3->file_count, static_cast<size_t>(1));
  ASSERT_EQ(view_str(v3->files[0].name), std::string("renamed.md"));
  vxcore_folder_listing_free(listing3);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(root);
  std::cout << "  \xe2\x9c\x93 test_raw_search_ignored_bfs_and_cache passed" << std::endl;
  return 0;
}

int main() {
  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();

  std::cout << "\nRunning search tests..." << std::endl;

  RUN_TEST(test_search_files_basic);
  RUN_TEST(test_search_files_include_folders);
  RUN_TEST(test_search_files_match_target);
  RUN_TEST(test_search_files_pattern_matching);
  RUN_TEST(test_search_files_name_vs_path_ranking);
  RUN_TEST(test_search_files_exclude_patterns);
  RUN_TEST(test_search_files_max_results);
  RUN_TEST(test_search_files_with_file_patterns);
  RUN_TEST(test_search_files_file_patterns_recursive);
  RUN_TEST(test_search_files_case_insensitive);
  RUN_TEST(test_search_files_exclude_patterns_case_insensitive);
  RUN_TEST(test_search_files_path_matching_case_insensitive);

  RUN_TEST(test_search_by_tags_single_tag);
  RUN_TEST(test_search_by_tags_and_operator);
  RUN_TEST(test_search_by_tags_or_operator);
  RUN_TEST(test_search_by_tags_recursive);
  RUN_TEST(test_search_by_tags_with_exclude_patterns);
  RUN_TEST(test_search_by_tags_max_results);
  RUN_TEST(test_search_by_tags_empty_results);
  RUN_TEST(test_search_by_tags_with_file_patterns);
  RUN_TEST(test_search_by_tags_with_file_patterns_case_insensitive);
  RUN_TEST(test_search_file_and_exclude_patterns);

  RUN_TEST(test_search_content_exclude_patterns);
  RUN_TEST(test_content_search_first_match_per_file);
  RUN_TEST(test_streaming_capi_blob_parity);
  RUN_TEST(test_typed_search_owners_and_errors);
  RUN_TEST(test_typed_streaming_interleaving_and_boundaries);
  RUN_TEST(test_streaming_capi_cancel);
  RUN_TEST(test_search_by_tags_with_exclude_tags);

  RUN_TEST(test_tag_find_files_and);
  RUN_TEST(test_tag_find_files_or);
  RUN_TEST(test_tag_find_files_empty_results);
  RUN_TEST(test_tag_find_files_in_subfolder);
  RUN_TEST(test_tag_find_files_invalid_params);
  RUN_TEST(test_tag_count_files_by_tag);

  RUN_TEST(test_content_search_basic);
  RUN_TEST(test_content_search_file_type_defaults_and_override);
  RUN_TEST(test_content_search_encoding_config);
  RUN_TEST(test_content_search_case_insensitive);
  RUN_TEST(test_content_search_case_sensitive);
  RUN_TEST(test_content_search_whole_word);
  RUN_TEST(test_content_search_regex);
  RUN_TEST(test_content_search_multi_file);
  RUN_TEST(test_content_search_multiple_matches_per_line);
  RUN_TEST(test_content_search_result_ordering);
  RUN_TEST(test_content_search_max_results);
  RUN_TEST(test_content_search_empty_pattern);
  RUN_TEST(test_content_search_no_matches);
  RUN_TEST(test_search_content_parallel_100_files);
  RUN_TEST(test_search_content_parallel_ordering);
  RUN_TEST(test_search_content_parallel_max_results_exact);
  RUN_TEST(test_search_content_cancel_pre_set);
  RUN_TEST(test_search_content_cancel_mid_search);
  RUN_TEST(test_search_content_threshold_below);
  RUN_TEST(test_search_content_threshold_at);
  RUN_TEST(test_search_content_max_results_parallel);
  RUN_TEST(test_search_content_parallel_no_matches);
  RUN_TEST(test_search_content_workqueue_multidrain);
  RUN_TEST(test_search_queue_precreated);

  RUN_TEST(test_search_content_no_external_drain);
  RUN_TEST(test_search_content_multidrain_parallelism);
  RUN_TEST(test_search_content_concurrent_no_deadlock);
  RUN_TEST(test_search_content_queue_shutdown_unblocks);
  RUN_TEST(test_search_content_unreadable_file_no_strand);
  RUN_TEST(test_search_content_throwing_match_no_crash);

  RUN_TEST(test_raw_search_files_by_name);
  RUN_TEST(test_raw_search_content);
  RUN_TEST(test_raw_search_empty_notebook);
  RUN_TEST(test_raw_search_nested_folders);
  RUN_TEST(test_raw_search_content_in_subfolder);
  RUN_TEST(test_content_search_long_unicode_line_columns);
  RUN_TEST(test_content_search_regex_multibyte_columns);
  RUN_TEST(test_raw_search_files_readonly_metadata_and_date_filter);
  RUN_TEST(test_search_files_early_stop_and_cancel);
  RUN_TEST(test_raw_content_search_readonly_uuid_and_encrypted_parity);
  RUN_TEST(test_raw_search_ignored_bfs_and_cache);

  std::cout << "All search tests passed!" << std::endl;
  return 0;
}
