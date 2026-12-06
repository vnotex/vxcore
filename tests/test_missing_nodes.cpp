// test_missing_nodes: T4 of the missing-files-on-disk plan.
//
// Verifies the reactive missing-content gate on the bundled-notebook
// read/access C-APIs. When an indexed node's CONTENT disappears from disk,
// vxcore_node_get_config / vxcore_node_get_metadata / vxcore_buffer_open must
// return the new VXCORE_ERR_NODE_NOT_EXISTS code, while the removal path
// (vxcore_node_unindex) keeps working on the phantom and raw notebooks are
// unaffected.
//
// All assertions go through the PUBLIC C-API. The bundled storage layout used
// by the on-disk deletions:
//   - content:  <notebook_root>/<relative_path>
//   - metadata: <notebook_root>/vx_notebook/contents/<relative_path>/vx.json
// Deleting ONLY the content (not the metadata) leaves the node indexed, which
// is exactly the "indexed but missing on disk" condition under test.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>

#include "test_utils.h"
#include "vxcore/vxcore.h"

namespace {

// Delete a single on-disk content node (file or directory) by UTF-8 path.
void delete_disk_path(const std::string &utf8_path) {
  std::error_code ec;
  std::filesystem::remove_all(utf8_to_fs_path(utf8_path), ec);
}

std::string content_path(const std::string &notebook_root, const std::string &relative) {
  return notebook_root + "/" + relative;
}

std::string root_config_path(const std::string &notebook_root) {
  return notebook_root + "/vx_notebook/contents/vx.json";
}

// On-disk vx.json for a non-root folder (bundled metadata layout).
std::string folder_config_path(const std::string &notebook_root, const std::string &relative) {
  return notebook_root + "/vx_notebook/contents/" + relative + "/vx.json";
}

}  // namespace

// Scenario 1: bundled indexed FILE deleted on disk.
int test_bundled_file_missing() {
  std::cout << "  Running test_bundled_file_missing..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_file_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Before deletion: all three read/access APIs succeed.
  char *config_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "note.md", &config_json), VXCORE_OK);
  vxcore_string_free(config_json);
  config_json = nullptr;

  char *metadata_json = nullptr;
  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "note.md", &metadata_json), VXCORE_OK);
  vxcore_string_free(metadata_json);
  metadata_json = nullptr;

  char *buffer_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id), VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  buffer_id = nullptr;

  // Delete the on-disk content (keep the metadata -> node stays indexed).
  delete_disk_path(content_path(nb_path, "note.md"));

  // After deletion: all three return the new code.
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "note.md", &config_json),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(config_json);

  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "note.md", &metadata_json),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(metadata_json);

  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id),
            VXCORE_ERR_NODE_NOT_EXISTS);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_bundled_file_missing passed" << std::endl;
  return 0;
}

// Scenario 2: bundled indexed FOLDER deleted on disk.
int test_bundled_folder_missing() {
  std::cout << "  Running test_bundled_folder_missing..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "subfolder", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  // Before deletion: get_config succeeds.
  char *config_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "subfolder", &config_json), VXCORE_OK);
  vxcore_string_free(config_json);
  config_json = nullptr;

  // Delete only the on-disk content dir; folder metadata (vx.json) survives.
  delete_disk_path(content_path(nb_path, "subfolder"));

  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "subfolder", &config_json),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(config_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_bundled_folder_missing passed" << std::endl;
  return 0;
}

// Scenario 3: unindex still works on a phantom (gate did NOT leak into removal).
int test_unindex_phantom() {
  std::cout << "  Running test_unindex_phantom..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_unindex_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "phantom.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Make it a phantom: delete the on-disk content, keep the index entry.
  delete_disk_path(content_path(nb_path, "phantom.md"));

  // Sanity: the gate fires on read while the node is still indexed.
  char *config_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "phantom.md", &config_json),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(config_json);

  // Unindex must STILL succeed on the phantom.
  ASSERT_EQ(vxcore_node_unindex(ctx, notebook_id, "phantom.md"), VXCORE_OK);

  // vx.json no longer lists the phantom.
  {
    std::ifstream f(utf8_to_fs_path(root_config_path(nb_path)));
    ASSERT_TRUE(f.is_open());
    nlohmann::json j;
    f >> j;
    bool listed = false;
    if (j.contains("files") && j["files"].is_array()) {
      for (const auto &entry : j["files"]) {
        if (entry.contains("name") && entry["name"] == "phantom.md") {
          listed = true;
          break;
        }
      }
    }
    ASSERT_FALSE(listed);
  }

  // And it is now genuinely absent from the index (NOT the missing-content code).
  config_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "phantom.md", &config_json),
            VXCORE_ERR_NOT_FOUND);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_unindex_phantom passed" << std::endl;
  return 0;
}

// Scenario 4: raw notebook unchanged (base default true -> no gating).
int test_raw_unchanged() {
  std::cout << "  Running test_raw_unchanged..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_raw_nb");
  cleanup_test_dir(nb_path);
  create_directory(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Raw Notebook\"}",
                                   VXCORE_NOTEBOOK_RAW, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Delete the on-disk content for the raw notebook's file.
  delete_disk_path(content_path(nb_path, "note.md"));

  // Raw notebooks must NOT return the new code (they self-heal on read; the
  // base FolderManager default of "exists = true" leaves them ungated).
  char *config_json = nullptr;
  VxCoreError err = vxcore_node_get_config(ctx, notebook_id, "note.md", &config_json);
  ASSERT_NE(err, VXCORE_ERR_NODE_NOT_EXISTS);
  if (config_json) {
    vxcore_string_free(config_json);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_raw_unchanged passed" << std::endl;
  return 0;
}

// Scenario 5: type mismatch (file replaced by a directory on disk).
int test_type_mismatch() {
  std::cout << "  Running test_type_mismatch..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_type_mismatch_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Replace the file content with a directory of the same name.
  delete_disk_path(content_path(nb_path, "a.md"));
  create_directory(content_path(nb_path, "a.md"));

  // The node is still indexed as a FILE, but its content is a directory ->
  // IsRegularFile is false -> the gate fires.
  char *config_json = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "a.md", &config_json),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(config_json);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_type_mismatch passed" << std::endl;
  return 0;
}

// T5: per-child `exists` flag on vxcore_folder_list_children.
//
// The C-API marks (does NOT filter) bundled children whose on-disk content is
// gone, emitting a transient "exists" bool per child; it also returns
// VXCORE_ERR_NODE_NOT_EXISTS when the listed folder's own content dir is gone.
// The flag is OUTPUT-ONLY and must never reach vx.json.

// Scenario 6: a missing child is marked exists==false but STILL listed; a
// healthy sibling is marked exists==true. (bundled)
int test_list_children_marks_missing() {
  std::cout << "  Running test_list_children_marks_missing..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_list_marks_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "f", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "f", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "f", "b.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  ASSERT_EQ(vxcore_node_update_metadata(ctx, notebook_id, "f/a.md",
                                        R"({"color":"retained","nested":{"n":null}})"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, "f", "missing-folder", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);
  delete_disk_path(content_path(nb_path, "f/missing-folder"));

  // Delete only "f/a.md" content; keep its index entry and keep "f/b.md".
  delete_disk_path(content_path(nb_path, "f/a.md"));

  VxCoreFolderListing *result = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "f", &result), VXCORE_OK);
  ASSERT_NOT_NULL(result);
  const auto *view = vxcore_folder_listing_view(result);
  ASSERT_EQ(view->file_count, size_t(2));
  ASSERT_EQ(view->folder_count, size_t(1));
  ASSERT_TRUE(view->folders[0].exists_known);
  ASSERT_FALSE(view->folders[0].exists);
  bool saw_a = false, saw_b = false;
  for (size_t i = 0; i < view->file_count; ++i) {
    const auto &entry = view->files[i];
    const std::string name(entry.name.data, entry.name.size);
    ASSERT_TRUE(entry.exists_known);
    if (name == "a.md") {
      saw_a = true;
      ASSERT_FALSE(entry.exists);
      const auto metadata =
          nlohmann::json::parse(std::string(entry.metadata_json.data, entry.metadata_json.size));
      ASSERT_EQ(metadata["color"].get<std::string>(), std::string("retained"));
      ASSERT_TRUE(metadata["nested"]["n"].is_null());
    } else if (name == "b.md") {
      saw_b = true;
      ASSERT_TRUE(entry.exists);
    }
  }
  vxcore_folder_listing_free(result);
  // Phantom child is MARKED, not filtered: both still appear.
  ASSERT_TRUE(saw_a);
  ASSERT_TRUE(saw_b);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_list_children_marks_missing passed" << std::endl;
  return 0;
}

// Scenario 7: listing a folder whose own content dir is gone returns
// VXCORE_ERR_NODE_NOT_EXISTS (bundled). Metadata survives, so the failure is
// driven purely by the on-disk content check.
int test_list_children_missing_folder() {
  std::cout << "  Running test_list_children_missing_folder..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_list_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "g", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  // Give "g" an indexed descendant so its metadata is non-trivial.
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "g", "c.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Before deletion: listing succeeds.
  VxCoreFolderListing *result = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "g", &result), VXCORE_OK);
  ASSERT_NOT_NULL(result);
  auto *snapshot = result;

  // Delete "g" content dir (and its descendants' content); metadata survives.
  delete_disk_path(content_path(nb_path, "g"));

  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "g", &result),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(result);
  // Resetting the output must not free its previous owner on failure.
  ASSERT_EQ(vxcore_folder_listing_view(snapshot)->file_count, size_t(1));
  ASSERT_TRUE(vxcore_folder_listing_view(snapshot)->files[0].exists);
  vxcore_folder_listing_free(snapshot);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_list_children_missing_folder passed" << std::endl;
  return 0;
}

// Scenario 8: the transient "exists" flag is NEVER persisted to vx.json.
int test_list_children_no_persist() {
  std::cout << "  Running test_list_children_no_persist..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_list_nopersist_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "f", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "f", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  // Create a phantom child, then list (which computes "exists" on the fly).
  delete_disk_path(content_path(nb_path, "f/a.md"));

  VxCoreFolderListing *result = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "f", &result), VXCORE_OK);
  ASSERT_NOT_NULL(result);
  const auto *view = vxcore_folder_listing_view(result);
  ASSERT_EQ(view->file_count, size_t(1));
  ASSERT_TRUE(view->files[0].exists_known);
  ASSERT_FALSE(view->files[0].exists);
  vxcore_folder_listing_free(result);

  // The on-disk folder vx.json must NOT contain the transient "exists" key.
  {
    std::ifstream f(utf8_to_fs_path(folder_config_path(nb_path, "f")));
    ASSERT_TRUE(f.is_open());
    std::string disk_contents((std::istreambuf_iterator<char>(f)),
                              std::istreambuf_iterator<char>());
    ASSERT_TRUE(disk_contents.find("\"exists\"") == std::string::npos);
  }

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_list_children_no_persist passed" << std::endl;
  return 0;
}

int test_rename_phantom_file_returns_node_not_exists() {
  std::cout << "  Running test_rename_phantom_file_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_rename_phantom_file_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  delete_disk_path(content_path(nb_path, "a.md"));

  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "a.md", "b.md"), VXCORE_ERR_NODE_NOT_EXISTS);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_rename_phantom_file_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_move_phantom_file_returns_node_not_exists() {
  std::cout << "  Running test_move_phantom_file_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_move_phantom_file_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "dst", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  delete_disk_path(content_path(nb_path, "a.md"));

  ASSERT_EQ(vxcore_node_move(ctx, notebook_id, "a.md", "dst"), VXCORE_ERR_NODE_NOT_EXISTS);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_move_phantom_file_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_copy_phantom_file_returns_node_not_exists() {
  std::cout << "  Running test_copy_phantom_file_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_copy_phantom_file_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "dst", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);

  delete_disk_path(content_path(nb_path, "a.md"));

  char *out_id = nullptr;
  ASSERT_EQ(vxcore_node_copy(ctx, notebook_id, "a.md", "dst", "", &out_id),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(out_id);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_copy_phantom_file_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_rename_phantom_folder_returns_node_not_exists() {
  std::cout << "  Running test_rename_phantom_folder_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_rename_phantom_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "f", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  delete_disk_path(content_path(nb_path, "f"));

  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "f", "g"), VXCORE_ERR_NODE_NOT_EXISTS);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_rename_phantom_folder_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_move_phantom_folder_returns_node_not_exists() {
  std::cout << "  Running test_move_phantom_folder_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_move_phantom_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "f", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);
  folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "dst", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  delete_disk_path(content_path(nb_path, "f"));

  ASSERT_EQ(vxcore_node_move(ctx, notebook_id, "f", "dst"), VXCORE_ERR_NODE_NOT_EXISTS);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_move_phantom_folder_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_copy_phantom_folder_returns_node_not_exists() {
  std::cout << "  Running test_copy_phantom_folder_returns_node_not_exists..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_copy_phantom_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "f", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);
  folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "dst", &folder_id), VXCORE_OK);
  vxcore_string_free(folder_id);

  delete_disk_path(content_path(nb_path, "f"));

  char *out_id = nullptr;
  ASSERT_EQ(vxcore_node_copy(ctx, notebook_id, "f", "dst", "", &out_id),
            VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(out_id);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_copy_phantom_folder_returns_node_not_exists passed" << std::endl;
  return 0;
}

int test_rename_unindexed_path_still_not_found() {
  std::cout << "  Running test_rename_unindexed_path_still_not_found..." << std::endl;
  const std::string nb_path = get_test_path("test_missing_rename_unindexed_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "never_indexed", "x"), VXCORE_ERR_NOT_FOUND);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_rename_unindexed_path_still_not_found passed" << std::endl;
  return 0;
}

static std::string read_file_bytes(const std::string &utf8_path) {
  std::ifstream in(utf8_to_fs_path(utf8_path), std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static void write_file_bytes(const std::string &utf8_path, const std::string &bytes) {
  std::ofstream out(utf8_to_fs_path(utf8_path), std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// External cloud sync removes files from both disk and vx.json while cached:
// listing, read APIs, buffer open, and rename must reload vx.json and NOT
// flag the deleted files as missing. Existing unindexed files still open.
int test_external_vxjson_file_removal_reloads_before_flagging() {
  std::cout << "  Running test_external_vxjson_file_removal_reloads_before_flagging..."
            << std::endl;
  const std::string nb_path = get_test_path("test_ext_vxjson_files_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "b.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "sub", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "sub", "c.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "sub", "d.md", &id), VXCORE_OK);
  vxcore_string_free(id);

  // Prime cache via both "" and "." root spellings and nested folder.
  VxCoreFolderListing *listing = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "sub", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);

  // Simulate PC A deleting a.md and sub/c.md (both content and vx.json).
  delete_disk_path(content_path(nb_path, "a.md"));
  {
    auto j = nlohmann::json::parse(read_file_bytes(root_config_path(nb_path)));
    auto &files = j["files"];
    files.erase(std::remove_if(files.begin(), files.end(),
                               [](const nlohmann::json &f) { return f["name"] == "a.md"; }),
                files.end());
    write_file_bytes(root_config_path(nb_path), j.dump(2));
  }
  delete_disk_path(content_path(nb_path, "sub/c.md"));
  {
    auto j = nlohmann::json::parse(read_file_bytes(folder_config_path(nb_path, "sub")));
    auto &files = j["files"];
    files.erase(std::remove_if(files.begin(), files.end(),
                               [](const nlohmann::json &f) { return f["name"] == "c.md"; }),
                files.end());
    write_file_bytes(folder_config_path(nb_path, "sub"), j.dump(2));
  }

  // Listing root (both "" and ".") must reload vx.json and omit a.md with no missing flags.
  for (const char *root_arg : {"", "."}) {
    ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, root_arg, &listing), VXCORE_OK);
    const auto *view = vxcore_folder_listing_view(listing);
    ASSERT_EQ(view->file_count, size_t(1));
    ASSERT_EQ(std::string(view->files[0].name.data, view->files[0].name.size), std::string("b.md"));
    ASSERT_TRUE(view->files[0].exists);
    vxcore_folder_listing_free(listing);
  }

  // Listing sub must reload vx.json and omit c.md.
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "sub", &listing), VXCORE_OK);
  const auto *sub_view = vxcore_folder_listing_view(listing);
  ASSERT_EQ(sub_view->file_count, size_t(1));
  ASSERT_EQ(std::string(sub_view->files[0].name.data, sub_view->files[0].name.size),
            std::string("d.md"));
  ASSERT_TRUE(sub_view->files[0].exists);
  vxcore_folder_listing_free(listing);

  // Read/access/rename APIs must return NOT_FOUND (not NODE_NOT_EXISTS).
  char *out = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "a.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "sub/c.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "a.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "sub/c.md", "c2.md"), VXCORE_ERR_NOT_FOUND);

  // An existing unindexed file on disk still opens cleanly via vxcore_buffer_open.
  write_file_bytes(content_path(nb_path, "external.md"), "hello external");
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "external.md", &out), VXCORE_OK);
  ASSERT_NOT_NULL(out);
  ASSERT_EQ(vxcore_buffer_close(ctx, out), VXCORE_OK);
  vxcore_string_free(out);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_external_vxjson_file_removal_reloads_before_flagging passed" << std::endl;
  return 0;
}

// External sync removes a folder from parent vx.json and deletes its content,
// even if the child's own vx.json temporarily survives on disk.
int test_external_vxjson_folder_removal_with_surviving_child_config() {
  std::cout << "  Running test_external_vxjson_folder_removal_with_surviving_child_config..."
            << std::endl;
  const std::string nb_path = get_test_path("test_ext_vxjson_folder_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "gone", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "gone", "child.md", &id), VXCORE_OK);
  vxcore_string_free(id);

  // Prime cache for both root and gone.
  VxCoreFolderListing *listing = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "gone", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);

  // Delete gone's content and remove "gone" from root vx.json, leaving gone/vx.json on disk.
  delete_disk_path(content_path(nb_path, "gone"));
  {
    auto j = nlohmann::json::parse(read_file_bytes(root_config_path(nb_path)));
    auto &folders = j["folders"];
    folders.erase(std::remove_if(folders.begin(), folders.end(),
                                 [](const nlohmann::json &f) { return f == "gone"; }),
                  folders.end());
    write_file_bytes(root_config_path(nb_path), j.dump(2));
  }

  // Listing "gone", getting its config/metadata, and renaming must all return NOT_FOUND.
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, "gone", &listing),
            VXCORE_ERR_NOT_FOUND);
  char *out = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "gone", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "gone", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "gone", "renamed"), VXCORE_ERR_NOT_FOUND);

  // Listing root omits "gone" cleanly.
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &listing), VXCORE_OK);
  const auto *view = vxcore_folder_listing_view(listing);
  ASSERT_EQ(view->folder_count, size_t(0));
  vxcore_folder_listing_free(listing);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_external_vxjson_folder_removal_with_surviving_child_config passed"
            << std::endl;
  return 0;
}

// UnindexNode reloads vx.json from disk first:
// - Already-removed node returns NOT_FOUND without modifying vx.json bytes.
// - Unindexing a genuinely missing node preserves unrelated external edits in vx.json.
int test_unindex_reloads_vxjson_and_preserves_external_edits() {
  std::cout << "  Running test_unindex_reloads_vxjson_and_preserves_external_edits..." << std::endl;
  const std::string nb_path = get_test_path("test_unindex_reloads_vxjson_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "keep.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "phantom.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "already_gone.md", &id), VXCORE_OK);
  vxcore_string_free(id);

  // Prime cache.
  VxCoreFolderListing *listing = nullptr;
  ASSERT_EQ(vxcore_folder_list_children_typed(ctx, notebook_id, ".", &listing), VXCORE_OK);
  vxcore_folder_listing_free(listing);

  // Delete content for phantom.md and already_gone.md.
  delete_disk_path(content_path(nb_path, "phantom.md"));
  delete_disk_path(content_path(nb_path, "already_gone.md"));

  // Externally edit root vx.json: remove already_gone.md AND annotate keep.md.
  const std::string cfg_path = root_config_path(nb_path);
  {
    auto j = nlohmann::json::parse(read_file_bytes(cfg_path));
    auto &files = j["files"];
    files.erase(
        std::remove_if(files.begin(), files.end(),
                       [](const nlohmann::json &f) { return f["name"] == "already_gone.md"; }),
        files.end());
    for (auto &f : files) {
      if (f["name"] == "keep.md") {
        f["metadata"] = nlohmann::json{{"source", "pc_a"}};
      }
    }
    write_file_bytes(cfg_path, j.dump(2));
  }
  const std::string bytes_before = read_file_bytes(cfg_path);

  // Unindexing already_gone.md must return NOT_FOUND and leave vx.json untouched.
  ASSERT_EQ(vxcore_node_unindex(ctx, notebook_id, "already_gone.md"), VXCORE_ERR_NOT_FOUND);
  ASSERT_EQ(read_file_bytes(cfg_path), bytes_before);

  // Unindexing phantom.md must succeed AND preserve PC A's edit to keep.md.
  ASSERT_EQ(vxcore_node_unindex(ctx, notebook_id, "phantom.md"), VXCORE_OK);
  const auto after_json = nlohmann::json::parse(read_file_bytes(cfg_path));
  ASSERT_EQ(after_json["files"].size(), size_t(1));
  ASSERT_EQ(after_json["files"][0]["name"].get<std::string>(), std::string("keep.md"));
  ASSERT_EQ(after_json["files"][0]["metadata"]["source"].get<std::string>(), std::string("pc_a"));

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_unindex_reloads_vxjson_and_preserves_external_edits passed" << std::endl;
  return 0;
}

// Corrupt vx.json on disk must propagate JSON_PARSE rather than conflating with NOT_FOUND.
int test_corrupt_vxjson_propagates_parse_error_on_buffer_open() {
  std::cout << "  Running test_corrupt_vxjson_propagates_parse_error_on_buffer_open..."
            << std::endl;
  const std::string nb_path = get_test_path("test_corrupt_vxjson_buf_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "a.md", &id), VXCORE_OK);
  vxcore_string_free(id);

  delete_disk_path(content_path(nb_path, "a.md"));
  write_file_bytes(root_config_path(nb_path), "{corrupt json");

  char *buf_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "a.md", &buf_id), VXCORE_ERR_JSON_PARSE);
  ASSERT_NULL(buf_id);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_corrupt_vxjson_propagates_parse_error_on_buffer_open passed" << std::endl;
  return 0;
}

// Independently stale-cache verification for each read/rename API and for
// unindex preservation without a prior refresh masking staleness.
int test_stale_cache_independent_entry_points() {
  std::cout << "  Running test_stale_cache_independent_entry_points..." << std::endl;
  const std::string nb_path = get_test_path("test_stale_independent_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  auto remove_from_root_vxjson = [&](const std::string &name) {
    auto j = nlohmann::json::parse(read_file_bytes(root_config_path(nb_path)));
    auto &files = j["files"];
    files.erase(std::remove_if(files.begin(), files.end(),
                               [&](const nlohmann::json &f) { return f["name"] == name; }),
                files.end());
    write_file_bytes(root_config_path(nb_path), j.dump(2));
  };

  char *id = nullptr;
  for (const char *name :
       {"f_cfg.md", "f_meta.md", "f_buf.md", "f_ren.md", "f_keep.md", "f_unidx.md"}) {
    ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", name, &id), VXCORE_OK);
    vxcore_string_free(id);
  }

  // Each entry point runs against a freshly primed (stale) cache.
  char *out = nullptr;
  // 1. vxcore_node_get_config directly on stale cache.
  delete_disk_path(content_path(nb_path, "f_cfg.md"));
  remove_from_root_vxjson("f_cfg.md");
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "f_cfg.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);

  // 2. vxcore_node_get_metadata directly on stale cache.
  delete_disk_path(content_path(nb_path, "f_meta.md"));
  remove_from_root_vxjson("f_meta.md");
  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "f_meta.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);

  // 3. vxcore_buffer_open directly on stale cache.
  delete_disk_path(content_path(nb_path, "f_buf.md"));
  remove_from_root_vxjson("f_buf.md");
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "f_buf.md", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);

  // 4. vxcore_node_rename directly on stale cache.
  delete_disk_path(content_path(nb_path, "f_ren.md"));
  remove_from_root_vxjson("f_ren.md");
  ASSERT_EQ(vxcore_node_rename(ctx, notebook_id, "f_ren.md", "f_ren2.md"), VXCORE_ERR_NOT_FOUND);

  // 5. vxcore_node_unindex directly on stale cache preserves external metadata edit.
  delete_disk_path(content_path(nb_path, "f_unidx.md"));
  {
    auto j = nlohmann::json::parse(read_file_bytes(root_config_path(nb_path)));
    for (auto &f : j["files"]) {
      if (f["name"] == "f_keep.md") {
        f["metadata"] = nlohmann::json{{"external_edit", "preserved"}};
      }
    }
    write_file_bytes(root_config_path(nb_path), j.dump(2));
  }
  ASSERT_EQ(vxcore_node_unindex(ctx, notebook_id, "f_unidx.md"), VXCORE_OK);
  const auto after = nlohmann::json::parse(read_file_bytes(root_config_path(nb_path)));
  bool saw_keep = false;
  for (const auto &f : after["files"]) {
    ASSERT_TRUE(f["name"] != "f_unidx.md");
    if (f["name"] == "f_keep.md") {
      saw_keep = true;
      ASSERT_EQ(f["metadata"]["external_edit"].get<std::string>(), std::string("preserved"));
    }
  }
  ASSERT_TRUE(saw_keep);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_stale_cache_independent_entry_points passed" << std::endl;
  return 0;
}

// Folder still indexed in parent vx.json, but BOTH its content AND its child
// vx.json are missing on disk: get_config must return NODE_NOT_EXISTS (not
// NOT_FOUND), and unindex must remove it + reconcile MetadataStore via ID fallback.
int test_folder_missing_content_and_child_vxjson_can_be_unindexed() {
  std::cout << "  Running test_folder_missing_content_and_child_vxjson_can_be_unindexed..."
            << std::endl;
  const std::string nb_path = get_test_path("test_missing_child_vxjson_nb");
  cleanup_test_dir(nb_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);

  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, nb_path.c_str(), "{\"name\":\"Test Notebook\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);

  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create(ctx, notebook_id, ".", "broken", &folder_id), VXCORE_OK);
  const std::string saved_folder_id(folder_id);
  vxcore_string_free(folder_id);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, "broken", "inside.md", &file_id), VXCORE_OK);
  const std::string saved_file_id(file_id);
  vxcore_string_free(file_id);

  // Delete BOTH content and child vx.json, while leaving "broken" in root vx.json.
  delete_disk_path(content_path(nb_path, "broken"));
  delete_disk_path(folder_config_path(nb_path, "broken"));

  char *out = nullptr;
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "broken", &out), VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(out);
  // Second get_config runs with child cache invalidated, directly exercising the
  // DetectNodeType == NOT_FOUND fallback in vxcore_node_get_config.
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "broken", &out), VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(out);
  ASSERT_EQ(vxcore_node_get_metadata(ctx, notebook_id, "broken", &out), VXCORE_ERR_NODE_NOT_EXISTS);
  ASSERT_NULL(out);

  // Before unindex, both folder and descendant file still exist in MetadataStore.
  char *path_out = nullptr;
  ASSERT_EQ(vxcore_node_get_path_by_id(ctx, notebook_id, saved_folder_id.c_str(), &path_out),
            VXCORE_OK);
  vxcore_string_free(path_out);
  path_out = nullptr;
  ASSERT_EQ(vxcore_node_get_path_by_id(ctx, notebook_id, saved_file_id.c_str(), &path_out),
            VXCORE_OK);
  vxcore_string_free(path_out);
  path_out = nullptr;

  // Unindexing must succeed and clean up MetadataStore (both folder and descendant file).
  ASSERT_EQ(vxcore_node_unindex(ctx, notebook_id, "broken"), VXCORE_OK);
  ASSERT_EQ(vxcore_node_get_config(ctx, notebook_id, "broken", &out), VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(out);

  ASSERT_EQ(vxcore_node_get_path_by_id(ctx, notebook_id, saved_folder_id.c_str(), &path_out),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(path_out);
  ASSERT_EQ(vxcore_node_get_path_by_id(ctx, notebook_id, saved_file_id.c_str(), &path_out),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(path_out);

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(nb_path);
  std::cout << "  ✓ test_folder_missing_content_and_child_vxjson_can_be_unindexed passed"
            << std::endl;
  return 0;
}

int main() {
  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();

  std::cout << "Running missing-nodes (reactive gate) tests..." << std::endl;

  RUN_TEST(test_bundled_file_missing);
  RUN_TEST(test_bundled_folder_missing);
  RUN_TEST(test_unindex_phantom);
  RUN_TEST(test_raw_unchanged);
  RUN_TEST(test_type_mismatch);
  RUN_TEST(test_list_children_marks_missing);
  RUN_TEST(test_list_children_missing_folder);
  RUN_TEST(test_list_children_no_persist);
  RUN_TEST(test_rename_phantom_file_returns_node_not_exists);
  RUN_TEST(test_move_phantom_file_returns_node_not_exists);
  RUN_TEST(test_copy_phantom_file_returns_node_not_exists);
  RUN_TEST(test_rename_phantom_folder_returns_node_not_exists);
  RUN_TEST(test_move_phantom_folder_returns_node_not_exists);
  RUN_TEST(test_copy_phantom_folder_returns_node_not_exists);
  RUN_TEST(test_rename_unindexed_path_still_not_found);
  RUN_TEST(test_external_vxjson_file_removal_reloads_before_flagging);
  RUN_TEST(test_external_vxjson_folder_removal_with_surviving_child_config);
  RUN_TEST(test_unindex_reloads_vxjson_and_preserves_external_edits);
  RUN_TEST(test_corrupt_vxjson_propagates_parse_error_on_buffer_open);
  RUN_TEST(test_stale_cache_independent_entry_points);
  RUN_TEST(test_folder_missing_content_and_child_vxjson_can_be_unindexed);

  std::cout << "✓ All missing-nodes tests passed!" << std::endl;
  return 0;
}
