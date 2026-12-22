#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "test_reparse_utils.h"
#include "test_utils.h"
#include "vxcore/vxcore.h"

namespace {

const char *kCopyOptions =
    R"({"operation":"copy","conflictPolicy":"rename","timestampPolicy":"reset","createMissingTags":true,"preserveRelativeLinks":true})";
const char *kMoveOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true})";
const char *kCopyPostCommitFaultOptions =
    R"({"operation":"copy","conflictPolicy":"rename","timestampPolicy":"reset","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"commitJournal"})";
const char *kMovePostCommitFaultOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"postCommitVerification"})";
const char *kCopyResultBeforeCommitFaultOptions =
    R"({"operation":"copy","conflictPolicy":"rename","timestampPolicy":"reset","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"resultBeforeCommit"})";
const char *kMoveResultAfterCommitFaultOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"resultAfterCommit"})";
const char *kMoveSourceRemovalFaultOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"sourceRemoval"})";
const char *kMoveSourceRollbackContentFaultOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"sourceRollbackContent"})";
const char *kMoveSourceRollbackParentFaultOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"sourceRollbackParent"})";
const char *kMoveSourceQuarantineExceptionOptions =
    R"({"operation":"move","conflictPolicy":"rename","timestampPolicy":"preserve","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"sourceQuarantineException"})";
const char *kCopyDestinationRaceOptions =
    R"({"operation":"copy","conflictPolicy":"rename","timestampPolicy":"reset","createMissingTags":true,"preserveRelativeLinks":true,"testFault":"destinationPublicationRace"})";

struct Fixture {
  std::string source_path;
  std::string destination_path;
  VxCoreContextHandle context = nullptr;
  char *source_id = nullptr;
  char *destination_id = nullptr;

  explicit Fixture(const std::string &name,
                   const char *destination_config = R"({"name":"Destination"})")
      : source_path(get_test_path(name + "_source")),
        destination_path(get_test_path(name + "_destination")) {
    cleanup_test_dir(source_path);
    cleanup_test_dir(destination_path);
    if (vxcore_context_create(nullptr, &context) != VXCORE_OK) {
      return;
    }
    vxcore_notebook_create(context, source_path.c_str(), "{\"name\":\"Source\"}",
                           VXCORE_NOTEBOOK_BUNDLED, &source_id);
    vxcore_notebook_create(context, destination_path.c_str(), destination_config,
                           VXCORE_NOTEBOOK_BUNDLED, &destination_id);
  }

  ~Fixture() {
    vxcore_string_free(source_id);
    vxcore_string_free(destination_id);
    vxcore_context_destroy(context);
    cleanup_test_dir(source_path);
    cleanup_test_dir(destination_path);
  }

  bool valid() const { return context && source_id && destination_id; }
};

nlohmann::json node_config(VxCoreContextHandle context, const char *notebook_id,
                           const std::string &path) {
  char *json = nullptr;
  if (vxcore_node_get_config(context, notebook_id, path.c_str(), &json) != VXCORE_OK || !json) {
    return nlohmann::json();
  }
  nlohmann::json result = nlohmann::json::parse(json);
  vxcore_string_free(json);
  return result;
}

nlohmann::json transfer(Fixture &fixture, const std::string &source_path,
                        const std::string &destination_path, const char *options,
                        VxCoreError *out_error = nullptr) {
  VxCoreNodeTransferHandle handle = nullptr;
  VxCoreError error = vxcore_node_transfer_prepare(
      fixture.context, fixture.source_id, source_path.c_str(), fixture.destination_id,
      destination_path.c_str(), options, nullptr, nullptr, &handle);
  if (error != VXCORE_OK) {
    if (out_error) {
      *out_error = error;
    }
    return nlohmann::json();
  }
  char *result_json = nullptr;
  error = vxcore_node_transfer_commit(fixture.context, handle, &result_json);
  if (out_error) {
    *out_error = error;
  }
  if (error != VXCORE_OK || !result_json) {
    return nlohmann::json();
  }
  nlohmann::json result = nlohmann::json::parse(result_json);
  vxcore_string_free(result_json);
  if (result.contains("eventBatchId")) {
    const std::string batch_id = result["eventBatchId"].get<std::string>();
    if (vxcore_node_transfer_dispatch_events(fixture.context, batch_id.c_str()) != VXCORE_OK) {
      return nlohmann::json();
    }
  }
  return result;
}

int cancel_progress(const char *, uint64_t, uint64_t, void *) { return 1; }

struct EventCapture {
  std::vector<std::string> names;
};

void capture_event(const char *name, const char *, void *userdata) {
  static_cast<EventCapture *>(userdata)->names.emplace_back(name);
}

int count_event(const EventCapture &capture, const std::string &name) {
  return static_cast<int>(std::count(capture.names.begin(), capture.names.end(), name));
}

std::string read_file_bytes(const std::string &path) {
  std::ifstream stream(utf8_to_fs_path(path), std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

bool filesystem_is_case_insensitive(const std::string &parent) {
  const std::string probe = parent + "/.vx-test-case-probe-a";
  const std::string alternate = parent + "/.Vx-test-case-probe-a";
  cleanup_test_dir(probe);
  create_directory(probe);
  const bool insensitive = path_exists(alternate);
  cleanup_test_dir(probe);
  return insensitive;
}

int test_file_copy_move_unicode_and_conflicts() {
  Fixture fixture("node_transfer_file");
  ASSERT(fixture.valid());
  char *folder_id = nullptr;
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.destination_id, "Nested/Target",
                                      &folder_id),
            VXCORE_OK);
  vxcore_string_free(folder_id);

  char *source_file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "笔记.md", &source_file_id),
            VXCORE_OK);
  write_file(fixture.source_path + "/笔记.md", "# UTF-8\n内容\n");
  ASSERT_EQ(
      vxcore_node_update_timestamps(fixture.context, fixture.source_id, "笔记.md", 1001, 1002),
      VXCORE_OK);
  const nlohmann::json source_before = node_config(fixture.context, fixture.source_id, "笔记.md");

  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json copied = transfer(fixture, "笔记.md", "Nested/Target", kCopyOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(copied["status"], "copied");
  ASSERT_EQ(copied["destinationRelativePath"], "Nested/Target/笔记.md");
  ASSERT_NE(copied["destinationNodeId"].get<std::string>(), std::string(source_file_id));
  ASSERT(path_exists(fixture.source_path + "/笔记.md"));
  ASSERT(path_exists(fixture.destination_path + "/Nested/Target/笔记.md"));
  const nlohmann::json destination_copy =
      node_config(fixture.context, fixture.destination_id, "Nested/Target/笔记.md");
  ASSERT_NE(destination_copy["createdUtc"], source_before["createdUtc"]);
  ASSERT_EQ(node_config(fixture.context, fixture.source_id, "笔记.md")["id"], source_before["id"]);

  const nlohmann::json copied_again =
      transfer(fixture, "笔记.md", "Nested/Target", kCopyOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(copied_again["destinationRelativePath"], "Nested/Target/笔记 (2).md");

  char *move_file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "move.md", &move_file_id),
            VXCORE_OK);
  vxcore_string_free(move_file_id);
  write_file(fixture.source_path + "/move.md", "move\n");
  ASSERT_EQ(
      vxcore_node_update_timestamps(fixture.context, fixture.source_id, "move.md", 2001, 2002),
      VXCORE_OK);
  const nlohmann::json move_before = node_config(fixture.context, fixture.source_id, "move.md");
  const nlohmann::json moved = transfer(fixture, "move.md", "Nested", kMoveOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(moved["status"], "moved");
  ASSERT_FALSE(path_exists(fixture.source_path + "/move.md"));
  const nlohmann::json move_after =
      node_config(fixture.context, fixture.destination_id, "Nested/move.md");
  ASSERT_EQ(move_after["createdUtc"], move_before["createdUtc"]);
  ASSERT_EQ(move_after["modifiedUtc"], move_before["modifiedUtc"]);
  ASSERT_EQ(move_after["id"], move_before["id"]);

  vxcore_string_free(source_file_id);
  return 0;
}

int check_recursive_folder_fidelity_and_assets(bool legacy) {
  Fixture fixture("node_transfer_folder");
  ASSERT(fixture.valid());
  char *folder_id = nullptr;
  ASSERT_EQ(
      vxcore_folder_create_path(fixture.context, fixture.source_id, "Project/Sub", &folder_id),
      VXCORE_OK);
  vxcore_string_free(folder_id);
  char *file_id = nullptr;
  ASSERT_EQ(
      vxcore_file_create(fixture.context, fixture.source_id, "Project/Sub", "note.md", &file_id),
      VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create_path(fixture.context, fixture.source_id, "work/project"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_update_tags(fixture.context, fixture.source_id, "Project/Sub/note.md",
                                    "[\"project\"]"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_update_metadata(fixture.context, fixture.source_id, "Project",
                                        "{\"color\":\"blue\",\"custom\":7}"),
            VXCORE_OK);
  const std::string note_path = fixture.source_path + "/Project/Sub/note.md";
  write_file(note_path, "![asset](vx_assets/" + std::string(file_id) +
                            "/image.png)\n[relative](../outside.txt)\n");
  write_file(fixture.source_path + "/Project/.hidden", "hidden\n");
  write_file(fixture.source_path + "/outside.txt", "must not travel\n");
  const std::string asset_root =
      fixture.source_path + "/Project/Sub/vx_assets/" + std::string(file_id);
  create_directory(asset_root);
  write_file(asset_root + "/image.png", "PNG");
  write_file(asset_root + "/comments.json", "{\"comments\":[1]}");
  const std::string attachment_source = fixture.source_path + "/spec.pdf";
  write_file(attachment_source, "PDF");
  char *buffer_id = nullptr;
  ASSERT_EQ(
      vxcore_buffer_open(fixture.context, fixture.source_id, "Project/Sub/note.md", &buffer_id),
      VXCORE_OK);
  char *attachment_name = nullptr;
  ASSERT_EQ(vxcore_buffer_insert_attachment(fixture.context, buffer_id, attachment_source.c_str(),
                                            &attachment_name),
            VXCORE_OK);
  ASSERT_EQ(std::string(attachment_name), "spec.pdf");
  vxcore_string_free(attachment_name);
  ASSERT_EQ(vxcore_buffer_close(fixture.context, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  buffer_id = nullptr;

  if (legacy) {
    ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
    vxcore_string_free(fixture.source_id);
    fixture.source_id = nullptr;
    const std::string config_path =
        fixture.source_path + "/vx_notebook/contents/Project/Sub/vx.json";
    nlohmann::json config = nlohmann::json::parse(read_file_bytes(config_path));
    config.at("files").at(0)["attachments"] =
        nlohmann::json::array({"Project/Sub/vx_assets/" + std::string(file_id) + "/spec.pdf"});
    write_file(config_path, config.dump());
    ASSERT_EQ(
        vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &fixture.source_id),
        VXCORE_OK);
    ASSERT_EQ(node_config(fixture.context, fixture.source_id, "Project/Sub/note.md")["attachments"],
              nlohmann::json::array({"spec.pdf"}));
  }

  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json result = transfer(fixture, "Project", ".", kCopyOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(result["status"], "copied");
  ASSERT_FALSE(result.value("recoveryDeferred", false));
  ASSERT(path_exists(fixture.destination_path + "/Project/.hidden"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/outside.txt"));
  const nlohmann::json folder = node_config(fixture.context, fixture.destination_id, "Project");
  ASSERT_EQ(folder["metadata"]["color"], "blue");
  const nlohmann::json file =
      node_config(fixture.context, fixture.destination_id, "Project/Sub/note.md");
  ASSERT_NE(file["id"].get<std::string>(), std::string(file_id));
  ASSERT_EQ(file["tags"][0], "project");
  ASSERT_EQ(file["attachments"], nlohmann::json::array({"spec.pdf"}));
  const std::string destination_config_path =
      fixture.destination_path + "/vx_notebook/contents/Project/Sub/vx.json";
  ASSERT_EQ(nlohmann::json::parse(read_file_bytes(destination_config_path))
                .at("files")
                .at(0)
                .at("attachments"),
            nlohmann::json::array({"spec.pdf"}));
  const std::string destination_assets =
      fixture.destination_path + "/Project/Sub/vx_assets/" + file["id"].get<std::string>();
  ASSERT(path_exists(destination_assets + "/image.png"));
  ASSERT(path_exists(destination_assets + "/spec.pdf"));
  ASSERT(path_exists(destination_assets + "/comments.json"));
  std::ifstream note(utf8_to_fs_path(fixture.destination_path + "/Project/Sub/note.md"),
                     std::ios::binary);
  const std::string content((std::istreambuf_iterator<char>(note)),
                            std::istreambuf_iterator<char>());
  ASSERT(content.find("vx_assets/" + file["id"].get<std::string>() + "/image.png") !=
         std::string::npos);
  ASSERT(content.find("[relative](../outside.txt)") != std::string::npos);

  ASSERT_EQ(vxcore_buffer_open(fixture.context, fixture.destination_id, "Project/Sub/note.md",
                               &buffer_id),
            VXCORE_OK);
  char *renamed_name = nullptr;
  ASSERT_EQ(vxcore_buffer_rename_attachment(fixture.context, buffer_id, "spec.pdf",
                                            "renamed-spec.pdf", &renamed_name),
            VXCORE_OK);
  ASSERT_EQ(std::string(renamed_name), "renamed-spec.pdf");
  vxcore_string_free(renamed_name);
  ASSERT_FALSE(path_exists(destination_assets + "/spec.pdf"));
  ASSERT_EQ(read_file_bytes(destination_assets + "/renamed-spec.pdf"), "PDF");
  ASSERT_EQ(
      node_config(fixture.context, fixture.destination_id, "Project/Sub/note.md")["attachments"],
      nlohmann::json::array({"renamed-spec.pdf"}));
  ASSERT_EQ(nlohmann::json::parse(read_file_bytes(destination_config_path))
                .at("files")
                .at(0)
                .at("attachments"),
            nlohmann::json::array({"renamed-spec.pdf"}));
  ASSERT_EQ(vxcore_buffer_delete_attachment(fixture.context, buffer_id, "renamed-spec.pdf"),
            VXCORE_OK);
  ASSERT_FALSE(path_exists(destination_assets + "/renamed-spec.pdf"));
  char *attachments_json = nullptr;
  ASSERT_EQ(vxcore_buffer_list_attachments(fixture.context, buffer_id, &attachments_json),
            VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array());
  vxcore_string_free(attachments_json);
  ASSERT_EQ(vxcore_buffer_close(fixture.context, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  ASSERT_EQ(read_file_bytes(asset_root + "/spec.pdf"), "PDF");
  ASSERT_EQ(read_file_bytes(destination_assets + "/image.png"), "PNG");
  ASSERT_EQ(read_file_bytes(destination_assets + "/comments.json"), "{\"comments\":[1]}");
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Project/Sub/note.md"), content);

  char *tags_json = nullptr;
  ASSERT_EQ(vxcore_tag_list(fixture.context, fixture.destination_id, &tags_json), VXCORE_OK);
  const nlohmann::json tags = nlohmann::json::parse(tags_json);
  vxcore_string_free(tags_json);
  ASSERT(std::any_of(tags.begin(), tags.end(), [](const nlohmann::json &tag) {
    return tag.value("name", "") == "project" && tag.value("parent", "") == "work";
  }));
  vxcore_string_free(file_id);
  return 0;
}

int test_recursive_folder_fidelity_and_assets() {
  const int result = check_recursive_folder_fidelity_and_assets(false);
  return result == 0 ? check_recursive_folder_fidelity_and_assets(true) : result;
}

int test_folder_move_asset_ownership() {
  Fixture fixture("node_transfer_asset_ownership",
                  R"({"name":"Destination","assetsFolder":"images"})");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.source_id, "Project/Sub", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, "Project/Sub", "note.md", &id),
            VXCORE_OK);
  const std::string owner(id);
  vxcore_string_free(id);
  const std::string source = fixture.source_path + "/Project/Sub";
  const std::string assets = source + "/vx_assets";
  create_directory(assets + "/" + owner);
  write_file(assets + "/" + owner + "/owned.png", "owned");
  const std::string tail =
      "/owned.png)\nsecond line\r\n\x1a"
      "after EOF\n";
  write_file(source + "/note.md", "![image](vx_assets/" + owner + tail);

  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "Project",
                                         fixture.destination_id, ".", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  write_file(assets + "/loose.png", "unclaimed");
  char *result = nullptr;
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result);
  VxCoreError error = VXCORE_ERR_UNKNOWN;
  transfer(fixture, "Project", ".", kMoveOptions, &error);
  ASSERT_EQ(error, VXCORE_ERR_INVALID_STATE);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Project"));
  ASSERT_EQ(read_file_bytes(assets + "/loose.png"), "unclaimed");
  ASSERT_EQ(read_file_bytes(assets + "/" + owner + "/owned.png"), "owned");

  const auto copy = transfer(fixture, "Project", ".", kCopyOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(copy.at("status"), "copied");
  ASSERT_EQ(read_file_bytes(assets + "/loose.png"), "unclaimed");
  const auto copied_id = node_config(fixture.context, fixture.destination_id, "Project/Sub/note.md")
                             .at("id")
                             .get<std::string>();
  ASSERT_EQ(
      read_file_bytes(fixture.destination_path + "/Project/Sub/images/" + copied_id + "/owned.png"),
      "owned");

  // A destination-named assets directory in the regular content is not ours either.
  create_directory(source + "/images");
  std::filesystem::rename(utf8_to_fs_path(assets + "/loose.png"),
                          utf8_to_fs_path(source + "/images/loose.png"));
  transfer(fixture, "Project", ".", kMoveOptions, &error);
  ASSERT_EQ(error, VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_EQ(read_file_bytes(source + "/images/loose.png"), "unclaimed");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Project (2)"));
  std::filesystem::rename(utf8_to_fs_path(source + "/images"), utf8_to_fs_path(source + "/extra"));

  handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "Project",
                                         fixture.destination_id, ".", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  const auto config_path = fixture.destination_path + "/vx_notebook/config.json";
  const auto original = read_file_bytes(config_path);
  auto changed = nlohmann::json::parse(original);
  changed["assetsFolder"] = "new-images";
  write_file(config_path, changed.dump());
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Project (2)"));
  ASSERT_EQ(read_file_bytes(assets + "/" + owner + "/owned.png"), "owned");
  write_file(config_path, original);

  const auto moved = transfer(fixture, "Project", ".", kMoveOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(moved.at("status"), "moved");
  ASSERT_FALSE(path_exists(fixture.source_path + "/Project"));
  const std::string destination = fixture.destination_path + "/Project (2)/Sub";
  ASSERT_EQ(read_file_bytes(destination + "/images/" + owner + "/owned.png"), "owned");
  ASSERT_EQ(read_file_bytes(destination + "/extra/loose.png"), "unclaimed");
  ASSERT_EQ(read_file_bytes(destination + "/note.md"), "![image](images/" + owner + tail);
  return 0;
}

int test_cancellation_and_rejections() {
  Fixture fixture("node_transfer_rejections");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "cancel.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/cancel.md", std::string(128 * 1024, 'x'));

  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md",
                                         fixture.destination_id, ".", kCopyOptions, cancel_progress,
                                         nullptr, &handle),
            VXCORE_ERR_CANCELLED);
  ASSERT_NULL(handle);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/cancel.md"));

  ASSERT_EQ(
      vxcore_node_transfer_prepare(fixture.context, fixture.source_id, ".", fixture.destination_id,
                                   ".", kCopyOptions, nullptr, nullptr, &handle),
      VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "../cancel.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.context, fixture.destination_id, true),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_ERR_READ_ONLY);

  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.context, fixture.destination_id, false),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.context, fixture.source_id, true), VXCORE_OK);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md",
                                         fixture.destination_id, ".", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  vxcore_node_transfer_free(fixture.context, handle);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/cancel.md"));
  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.context, fixture.source_id, false), VXCORE_OK);
  const nlohmann::json before_invalid_update =
      node_config(fixture.context, fixture.source_id, "cancel.md");
  ASSERT_EQ(vxcore_file_update_attachments(fixture.context, fixture.source_id, "cancel.md",
                                           "[\"../escape.bin\"]"),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(node_config(fixture.context, fixture.source_id, "cancel.md"), before_invalid_update);

  // Persisted unsafe metadata must still reach and fail the transfer validation gate.
  ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
  vxcore_string_free(fixture.source_id);
  fixture.source_id = nullptr;
  const std::string config_path = fixture.source_path + "/vx_notebook/contents/vx.json";
  nlohmann::json config = nlohmann::json::parse(read_file_bytes(config_path));
  config.at("files").at(0)["attachments"] = nlohmann::json::array({"../escape.bin"});
  write_file(config_path, config.dump());
  ASSERT_EQ(vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &fixture.source_id),
            VXCORE_OK);
  ASSERT_EQ(node_config(fixture.context, fixture.source_id, "cancel.md")["attachments"],
            nlohmann::json::array({"../escape.bin"}));
  char *listed = nullptr;
  ASSERT_EQ(vxcore_node_list_attachments(fixture.context, fixture.source_id, "cancel.md", &listed),
            VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(listed), nlohmann::json::array({"escape.bin"}));
  vxcore_string_free(listed);
  handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(handle);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/cancel.md"));

  const std::string raw_path = get_test_path("node_transfer_raw");
  cleanup_test_dir(raw_path);
  char *raw_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(fixture.context, raw_path.c_str(), "{\"name\":\"Raw\"}",
                                   VXCORE_NOTEBOOK_RAW, &raw_id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "cancel.md", raw_id,
                                         ".", kCopyOptions, nullptr, nullptr, &handle),
            VXCORE_ERR_UNSUPPORTED);
  char *raw_file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, raw_id, ".", "raw.md", &raw_file_id), VXCORE_OK);
  vxcore_string_free(raw_file_id);
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, raw_id, "raw.md", fixture.destination_id,
                                         ".", kCopyOptions, nullptr, nullptr, &handle),
            VXCORE_ERR_UNSUPPORTED);
  char *finalize_result = nullptr;
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, "{}", &finalize_result),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(finalize_result);
  vxcore_string_free(raw_id);
  cleanup_test_dir(raw_path);
  return 0;
}

int test_prepare_fingerprint_free_and_events() {
  Fixture fixture("node_transfer_fingerprint");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "change.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/change.md", "before\n");

  EventCapture capture;
  ASSERT_EQ(vxcore_on_event(fixture.context, "file.created", capture_event, &capture), VXCORE_OK);
  ASSERT_EQ(vxcore_on_event(fixture.context, "file.deleted", capture_event, &capture), VXCORE_OK);
  ASSERT_EQ(vxcore_on_event(fixture.context, "folder.config_changed", capture_event, &capture),
            VXCORE_OK);

  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "change.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  write_file(fixture.source_path + "/change.md", "after\n");
  char *result_json = nullptr;
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result_json),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result_json);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/change.md"));
  ASSERT_EQ(count_event(capture, "file.created"), 0);
  ASSERT_EQ(count_event(capture, "file.deleted"), 0);

  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "change.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  vxcore_node_transfer_free(fixture.context, handle);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/change.md"));

  const nlohmann::json moved = transfer(fixture, "change.md", ".", kMoveOptions);
  ASSERT_EQ(moved["status"], "moved");
  ASSERT_EQ(count_event(capture, "file.created"), 1);
  ASSERT_EQ(count_event(capture, "file.deleted"), 1);
  ASSERT_EQ(count_event(capture, "folder.config_changed"), 2);
  return 0;
}

int test_events_are_explicitly_deferred_and_one_shot() {
  Fixture fixture("node_transfer_deferred_events");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "deferred.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/deferred.md", "deferred\n");
  EventCapture capture;
  ASSERT_EQ(vxcore_on_event(fixture.context, "folder.config_changed", capture_event, &capture),
            VXCORE_OK);
  ASSERT_EQ(vxcore_on_event(fixture.context, "file.created", capture_event, &capture), VXCORE_OK);

  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "deferred.md",
                                         fixture.destination_id, ".", kCopyOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  char *result_json = nullptr;
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result_json), VXCORE_OK);
  ASSERT_NOT_NULL(result_json);
  const nlohmann::json result = nlohmann::json::parse(result_json);
  vxcore_string_free(result_json);
  ASSERT(result.contains("eventBatchId"));
  ASSERT(capture.names.empty());
  const std::string batch_id = result["eventBatchId"].get<std::string>();
  ASSERT_EQ(vxcore_node_transfer_dispatch_events(fixture.context, batch_id.c_str()), VXCORE_OK);
  ASSERT_EQ(capture.names.size(), 2u);
  ASSERT_EQ(capture.names[0], "folder.config_changed");
  ASSERT_EQ(capture.names[1], "file.created");
  ASSERT_EQ(vxcore_node_transfer_dispatch_events(fixture.context, batch_id.c_str()),
            VXCORE_ERR_NOT_FOUND);
  return 0;
}

int test_move_finalize_retries_source_only() {
  Fixture fixture("node_transfer_finalize");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "finalize.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/finalize.md", "finalize\n");

  VxCoreError transfer_error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json retained =
      transfer(fixture, "finalize.md", ".", kMovePostCommitFaultOptions, &transfer_error);
  ASSERT_EQ(transfer_error, VXCORE_OK);
  ASSERT_EQ(retained["status"], "moveRecoveryRequired");
  ASSERT(retained.contains("resumeToken"));
  ASSERT(path_exists(fixture.source_path + "/finalize.md"));
  ASSERT(path_exists(fixture.destination_path + "/finalize.md"));

  char *result_json = nullptr;
  const std::string token = retained["resumeToken"].dump();
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.c_str(), &result_json),
            VXCORE_OK);
  ASSERT_NOT_NULL(result_json);
  const nlohmann::json finalized = nlohmann::json::parse(result_json);
  vxcore_string_free(result_json);
  ASSERT_EQ(finalized["status"], "moved");
  ASSERT(finalized.contains("eventBatchId"));
  const std::string event_batch_id = finalized["eventBatchId"].get<std::string>();
  ASSERT_EQ(vxcore_node_transfer_dispatch_events(fixture.context, event_batch_id.c_str()),
            VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.source_path + "/finalize.md"));
  ASSERT(path_exists(fixture.destination_path + "/finalize.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/finalize (2).md"));
  return 0;
}

int test_copy_post_commit_fault_returns_durable_fact() {
  Fixture fixture("node_transfer_copy_post_commit");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "durable.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/durable.md", "durable\n");
  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json result =
      transfer(fixture, "durable.md", ".", kCopyPostCommitFaultOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(result["status"], "copied");
  ASSERT_EQ(result.value("recoveryDeferred", false), true);
  ASSERT(path_exists(fixture.destination_path + "/durable.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/durable (2).md"));
  return 0;
}

int test_result_handoff_faults_publish_none_or_return_durable_fact() {
  Fixture fixture("node_transfer_result_handoff");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "before.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/before.md", "before\n");

  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(
                fixture.context, fixture.source_id, "before.md", fixture.destination_id, ".",
                kCopyResultBeforeCommitFaultOptions, nullptr, nullptr, &handle),
            VXCORE_OK);
  char *result_json = nullptr;
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result_json),
            VXCORE_ERR_OUT_OF_MEMORY);
  ASSERT_NULL(result_json);
  ASSERT_FALSE(path_exists(fixture.destination_path + "/before.md"));

  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "after.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/after.md", "after\n");
  ASSERT_EQ(vxcore_node_transfer_prepare(
                fixture.context, fixture.source_id, "after.md", fixture.destination_id, ".",
                kMoveResultAfterCommitFaultOptions, nullptr, nullptr, &handle),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result_json), VXCORE_OK);
  ASSERT_NOT_NULL(result_json);
  nlohmann::json retained = nlohmann::json::parse(result_json);
  vxcore_string_free(result_json);
  ASSERT(retained.contains("status"));
  ASSERT_EQ(retained["status"], "moveRecoveryRequired");
  ASSERT_EQ(retained.value("recoveryDeferred", false), true);
  ASSERT(retained.contains("resumeToken"));
  ASSERT(path_exists(fixture.source_path + "/after.md"));
  ASSERT(path_exists(fixture.destination_path + "/after.md"));

  const std::string batch_id = retained["eventBatchId"].get<std::string>();
  ASSERT_EQ(vxcore_node_transfer_dispatch_events(fixture.context, batch_id.c_str()), VXCORE_OK);
  const std::string token = retained["resumeToken"].dump();
  result_json = nullptr;
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.c_str(), &result_json),
            VXCORE_OK);
  ASSERT_NOT_NULL(result_json);
  const nlohmann::json finalized = nlohmann::json::parse(result_json);
  vxcore_string_free(result_json);
  ASSERT_EQ(finalized["status"], "moved");
  ASSERT_FALSE(path_exists(fixture.source_path + "/after.md"));
  ASSERT(path_exists(fixture.destination_path + "/after.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/after (2).md"));
  return 0;
}

int test_source_retained_requires_verified_rollback() {
  Fixture fixture("node_transfer_verified_source_rollback");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "retained.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/retained.md", "retained bytes\n");
  const nlohmann::json before = node_config(fixture.context, fixture.source_id, "retained.md");

  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json result =
      transfer(fixture, "retained.md", ".", kMoveSourceRemovalFaultOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(result["status"], "copiedSourceRetained");
  ASSERT(result.contains("resumeToken"));
  ASSERT(path_exists(fixture.source_path + "/retained.md"));
  ASSERT_EQ(node_config(fixture.context, fixture.source_id, "retained.md"), before);
  ASSERT(path_exists(fixture.destination_path + "/retained.md"));
  char *result_json = nullptr;
  const std::string token = result["resumeToken"].dump();
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.c_str(), &result_json),
            VXCORE_OK);
  vxcore_string_free(result_json);
  ASSERT_FALSE(path_exists(fixture.source_path + "/retained.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/retained (2).md"));
  return 0;
}

int test_uncertain_source_rollback_never_reports_retained() {
  const std::vector<std::pair<std::string, const char *>> faults = {
      {"content", kMoveSourceRollbackContentFaultOptions},
      {"parent", kMoveSourceRollbackParentFaultOptions}};
  for (const auto &fault : faults) {
    Fixture fixture("node_transfer_uncertain_source_" + fault.first);
    ASSERT(fixture.valid());
    const std::string name = fault.first + ".md";
    char *file_id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", name.c_str(), &file_id),
              VXCORE_OK);
    vxcore_string_free(file_id);
    write_file(fixture.source_path + "/" + name, "uncertain bytes\n");

    VxCoreError error = VXCORE_ERR_UNKNOWN;
    const nlohmann::json result = transfer(fixture, name, ".", fault.second, &error);
    ASSERT_EQ(error, VXCORE_OK);
    ASSERT_NE(result["status"], "copiedSourceRetained");
    ASSERT_EQ(result["status"], "moveRecoveryRequired");
    ASSERT_EQ(result.value("recoveryRequired", false), true);
    ASSERT(result.contains("resumeToken"));
    ASSERT(result["resumeToken"].contains("sourceRecoveryId"));
    ASSERT(path_exists(fixture.destination_path + "/" + name));

    const std::string transfer_root = fixture.source_path + "/vx_notebook/vx_transfer";
    bool journal_found = false;
    for (const auto &entry : std::filesystem::directory_iterator(utf8_to_fs_path(transfer_root))) {
      if (std::filesystem::exists(entry.path() / "journal.json")) {
        journal_found = true;
        break;
      }
    }
    ASSERT(journal_found);
  }
  return 0;
}

int test_exception_after_source_quarantine_requires_recovery() {
  Fixture fixture("node_transfer_quarantine_exception");
  ASSERT(fixture.valid());
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "quarantine.md", &file_id),
            VXCORE_OK);
  write_file(fixture.source_path + "/quarantine.md", "source bytes\n");
  const std::string attachment_source = fixture.source_path + "/asset.bin";
  write_file(attachment_source, "asset bytes\n");
  char *buffer_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(fixture.context, fixture.source_id, "quarantine.md", &buffer_id),
            VXCORE_OK);
  char *attachment_name = nullptr;
  ASSERT_EQ(vxcore_buffer_insert_attachment(fixture.context, buffer_id, attachment_source.c_str(),
                                            &attachment_name),
            VXCORE_OK);
  ASSERT_EQ(std::string(attachment_name), "asset.bin");
  vxcore_string_free(attachment_name);
  ASSERT_EQ(vxcore_buffer_close(fixture.context, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  const std::string asset_root = fixture.source_path + "/vx_assets/" + std::string(file_id);
  vxcore_string_free(file_id);

  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json result =
      transfer(fixture, "quarantine.md", ".", kMoveSourceQuarantineExceptionOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(result["status"], "moveRecoveryRequired");
  ASSERT_NE(result["status"], "copiedSourceRetained");
  ASSERT(result.contains("resumeToken"));
  ASSERT(path_exists(fixture.destination_path + "/quarantine.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/quarantine (2).md"));
  const std::string transfer_root = fixture.source_path + "/vx_notebook/vx_transfer";
  bool journal_found = false;
  for (const auto &entry : std::filesystem::directory_iterator(utf8_to_fs_path(transfer_root))) {
    if (std::filesystem::exists(entry.path() / "journal.json")) {
      journal_found = true;
      break;
    }
  }
  ASSERT(journal_found);

  ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
  char *reopened_id = nullptr;
  ASSERT_EQ(vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &reopened_id),
            VXCORE_OK);
  vxcore_string_free(reopened_id);
  ASSERT(path_exists(fixture.source_path + "/quarantine.md"));
  ASSERT(path_exists(asset_root + "/asset.bin"));
  ASSERT(path_exists(fixture.destination_path + "/quarantine.md"));
  ASSERT_FALSE(path_exists(fixture.destination_path + "/quarantine (2).md"));
  return 0;
}

int test_destination_case_comparer_and_no_replace_race() {
  Fixture fixture("node_transfer_destination_conflicts");
  ASSERT(fixture.valid());
  const bool case_insensitive = filesystem_is_case_insensitive(fixture.destination_path);

  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.destination_id, ".", "Case.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.destination_path + "/Case.md", "existing case bytes\n");
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "case.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/case.md", "copied case bytes\n");

  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const nlohmann::json case_result = transfer(fixture, "case.md", ".", kCopyOptions, &error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(case_result["destinationRelativePath"], case_insensitive ? "case (2).md" : "case.md");
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Case.md"), "existing case bytes\n");

  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "race.md", &file_id),
            VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(fixture.source_path + "/race.md", "transfer bytes\n");
  const nlohmann::json race_result =
      transfer(fixture, "race.md", ".", kCopyDestinationRaceOptions, &error);
  ASSERT(race_result.is_null());
  ASSERT_EQ(error, VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/race.md"), "external contender\n");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/race (2).md"));
  ASSERT(node_config(fixture.context, fixture.destination_id, "race.md").is_null());
  return 0;
}

int test_transfer_rejects_redirected_staging() {
  Fixture fixture("node_transfer_redirected_staging");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  write_file(fixture.source_path + "/note.md", "keep\n");
  const auto other = utf8_to_fs_path(fixture.destination_path + "/Unrelated");
  const auto staging = utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer");
  std::filesystem::create_directory(other);
  std::filesystem::remove(staging);
  std::error_code ec;
  std::filesystem::create_directory_symlink(other, staging, ec);
#ifdef _WIN32
  if (ec == std::errc::operation_not_permitted || ec.value() == 1314) return 0;
#endif
  ASSERT(!ec);
  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                         fixture.destination_id, ".", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(handle);
  ASSERT(std::filesystem::is_empty(other));
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "keep\n");
  return 0;
}

int test_transfer_rejects_redirected_asset_slots() {
  Fixture fixture("node_transfer_redirected_slots");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  const auto assets = fixture.source_path + "/vx_assets/" + id;
  vxcore_string_free(id);
  create_directory(assets);
  write_file(assets + "/owned.png", "same");
  write_file(fixture.source_path + "/note.md", "body");
  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                         fixture.destination_id, ".", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  const auto root = utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer");
  const auto slots = std::filesystem::directory_iterator(root)->path() / "assets";
  const auto unrelated = utf8_to_fs_path(fixture.destination_path + "/Unrelated");
  std::filesystem::create_directories(unrelated / "0");
  write_file(fs_path_to_utf8(unrelated / "0/owned.png"), "same");
  std::filesystem::remove_all(slots);
  ASSERT(vxcore_test::create_junction(fs_path_to_utf8(unrelated), fs_path_to_utf8(slots)));
  char *result = nullptr;
  const auto error = vxcore_node_transfer_commit(fixture.context, handle, &result);
  vxcore_test::remove_reparse_dir(fs_path_to_utf8(slots));
  ASSERT_EQ(error, VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result);
  ASSERT_EQ(read_file_bytes(fs_path_to_utf8(unrelated / "0/owned.png")), "same");
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "body");
  ASSERT_EQ(read_file_bytes(assets + "/owned.png"), "same");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/note.md"));
  return 0;
}

int test_progress_cannot_redirect_later_writes() {
  Fixture fixture("node_transfer_progress_redirect");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  const auto assets = fixture.source_path + "/vx_assets/" + id;
  vxcore_string_free(id);
  create_directory(assets + "/later");
  write_file(assets + "/first.png", "first");
  write_file(assets + "/later/second.png", "second");
  const auto unrelated = fixture.destination_path + "/Unrelated";
  create_directory(unrelated);
  struct Redirect {
    std::filesystem::path root;
    std::string other, link;
    bool verify;
    bool redirected = false;
  };
  const auto redirect = [](const char *phase, uint64_t, uint64_t, void *data) -> int {
    auto &state = *static_cast<Redirect *>(data);
    if (state.redirected || std::string(phase) != (state.verify ? "verify" : "copy")) return 0;
    const auto dir = std::filesystem::directory_iterator(state.root)->path();
    if (!std::filesystem::exists(dir / "assets/0/first.png")) return 0;
    if (state.verify) {
      std::filesystem::rename(dir, dir.parent_path() / "relocated");
      state.link = fs_path_to_utf8(dir);
    } else {
#ifdef _WIN32
      // Windows holds the currently written file open without delete sharing.
      state.link = fs_path_to_utf8(dir / "assets/0/later");
#else
      std::filesystem::rename(dir / "assets", dir / "original");
      state.link = fs_path_to_utf8(dir / "assets");
#endif
    }
    state.redirected = vxcore_test::create_junction(state.other, state.link);
    return 0;
  };
  for (bool verify : {false, true}) {
    Redirect state{utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer"),
                   unrelated,
                   {},
                   verify};
    VxCoreNodeTransferHandle handle = nullptr;
    const auto error = vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                                    fixture.destination_id, ".", kMoveOptions,
                                                    redirect, &state, &handle);
    if (state.redirected) vxcore_test::remove_reparse_dir(state.link);
    ASSERT(state.redirected);
    ASSERT_EQ(error, VXCORE_ERR_INVALID_STATE);
    ASSERT_NULL(handle);
    ASSERT(std::filesystem::is_empty(utf8_to_fs_path(unrelated)));
    ASSERT_EQ(read_file_bytes(assets + "/later/second.png"), "second");
    ASSERT_FALSE(path_exists(fixture.destination_path + "/note.md"));
  }
  return 0;
}

int test_transfer_rejects_reserved_suffix() {
  for (const auto *field : {"recycleBinFolder", "assetsFolder"}) {
    for (const auto *reserved : {"Tree (2)", "Tree (2)/nested", "TREE (2)/nested"}) {
      const auto config = nlohmann::json{{"name", "Destination"}, {field, reserved}}.dump();
      Fixture fixture("node_transfer_reserved_suffix", config.c_str());
      ASSERT(fixture.valid());
      char *id = nullptr;
      for (auto *book : {fixture.source_id, fixture.destination_id}) {
        ASSERT_EQ(vxcore_folder_create(fixture.context, book, ".", "Tree", &id), VXCORE_OK);
        vxcore_string_free(id);
      }
      write_file(fixture.source_path + "/Tree/keep.txt", "keep");
      VxCoreError error;
      transfer(fixture, "Tree", ".", kMoveOptions, &error);
      ASSERT_EQ(error, VXCORE_ERR_INVALID_STATE);
      ASSERT_EQ(read_file_bytes(fixture.source_path + "/Tree/keep.txt"), "keep");
      ASSERT_FALSE(path_exists(fixture.destination_path + "/Tree (2)"));
    }
    for (const bool nested : {false, true}) {
      const auto reserved = nested && std::string(field) == "recycleBinFolder"
                                ? "inbox/Étage (2)/nested"
                                : "Étage (2)/nested";
      const auto config = nlohmann::json{{"name", "Destination"}, {field, reserved}}.dump();
      Fixture fixture("node_transfer_unicode_suffix", config.c_str());
      ASSERT(fixture.valid());
      if (!filesystem_is_case_insensitive(fixture.destination_path)) continue;
      char *id = nullptr;
      const auto parent = nested ? "Inbox" : ".";
      if (nested) {
        ASSERT_EQ(vxcore_folder_create(fixture.context, fixture.destination_id, ".", parent, &id),
                  VXCORE_OK);
        vxcore_string_free(id);
      }
      ASSERT_EQ(vxcore_folder_create(fixture.context, fixture.source_id, ".", "étage", &id),
                VXCORE_OK);
      vxcore_string_free(id);
      ASSERT_EQ(vxcore_folder_create(fixture.context, fixture.destination_id, parent, "étage", &id),
                VXCORE_OK);
      vxcore_string_free(id);
      write_file(fixture.source_path + "/étage/keep.txt", "keep");
      VxCoreError error;
      transfer(fixture, "étage", parent, kMoveOptions, &error);
      ASSERT_EQ(error, VXCORE_ERR_INVALID_STATE);
      ASSERT_EQ(read_file_bytes(fixture.source_path + "/étage/keep.txt"), "keep");
      ASSERT_FALSE(path_exists(fixture.destination_path + "/" + parent + "/étage (2)"));
    }
  }
  return 0;
}

int test_recovery_fail_closed_and_committed_cleanup() {
  const std::string path = get_test_path("node_transfer_recovery");
  cleanup_test_dir(path);
  VxCoreContextHandle context = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &context), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(context, path.c_str(), "{\"name\":\"Recovery\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(context, notebook_id, ".", "source.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(path + "/source.md", "source\n");
  ASSERT_EQ(vxcore_notebook_close(context, notebook_id), VXCORE_OK);
  vxcore_string_free(notebook_id);

  const std::string bad_dir = path + "/vx_notebook/vx_transfer/bad";
  create_directory(bad_dir);
  write_file(bad_dir + "/journal.json", "not-json");
  ASSERT_EQ(vxcore_notebook_open(context, path.c_str(), &notebook_id), VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(notebook_id);
  ASSERT(path_exists(bad_dir + "/journal.json"));

  cleanup_test_dir(bad_dir);
  std::ifstream parent_file(utf8_to_fs_path(path + "/vx_notebook/contents/vx.json"),
                            std::ios::binary);
  const std::string parent_bytes((std::istreambuf_iterator<char>(parent_file)),
                                 std::istreambuf_iterator<char>());
  parent_file.close();
  std::ifstream config_file(utf8_to_fs_path(path + "/vx_notebook/config.json"), std::ios::binary);
  const std::string config_bytes((std::istreambuf_iterator<char>(config_file)),
                                 std::istreambuf_iterator<char>());
  config_file.close();

  const std::string source_recovery_dir = path + "/vx_notebook/vx_transfer/source-recovery";
  const std::string content_quarantine = source_recovery_dir + "/quarantine/content";
  create_directory(source_recovery_dir + "/quarantine");
  std::error_code rename_error;
  std::filesystem::rename(utf8_to_fs_path(path + "/source.md"), utf8_to_fs_path(content_quarantine),
                          rename_error);
  ASSERT_FALSE(rename_error);
  nlohmann::json source_recovery = {{"kind", "sourceRemoval"},
                                    {"phase", "quarantined"},
                                    {"sourceRelativePath", "source.md"},
                                    {"sourceParentPath", "."},
                                    {"sourceParentConfigBytes", parent_bytes},
                                    {"isFolder", false},
                                    {"contentSource", path + "/source.md"},
                                    {"contentQuarantine", content_quarantine},
                                    {"metadataSource", ""},
                                    {"metadataQuarantine", ""},
                                    {"assets", nlohmann::json::array()},
                                    {"ids", nlohmann::json::array()}};
  write_file(source_recovery_dir + "/journal.json", source_recovery.dump());
  ASSERT_EQ(vxcore_notebook_open(context, path.c_str(), &notebook_id), VXCORE_OK);
  ASSERT(path_exists(path + "/source.md"));
  ASSERT_FALSE(path_exists(source_recovery_dir));
  ASSERT_EQ(vxcore_notebook_close(context, notebook_id), VXCORE_OK);
  vxcore_string_free(notebook_id);
  notebook_id = nullptr;

  const std::string rollback_dir = path + "/vx_notebook/vx_transfer/rollback";
  create_directory(rollback_dir);
  write_file(path + "/partial.md", "partial\n");
  nlohmann::json rollback = {{"kind", "destination"},
                             {"phase", "published"},
                             {"destinationPath", "partial.md"},
                             {"contentTarget", path + "/partial.md"},
                             {"metadataTarget", ""},
                             {"destinationParentPath", "."},
                             {"isFolder", false},
                             {"parentConfigBytes", parent_bytes},
                             {"committedParentConfigBytes", "not-current"},
                             {"notebookConfigBytes", config_bytes},
                             {"assets", nlohmann::json::array()},
                             {"ids", nlohmann::json::array()},
                             {"createdTags", nlohmann::json::array()}};
  write_file(rollback_dir + "/journal.json", rollback.dump());
  ASSERT_EQ(vxcore_notebook_open(context, path.c_str(), &notebook_id), VXCORE_OK);
  ASSERT_FALSE(path_exists(path + "/partial.md"));
  ASSERT_FALSE(path_exists(rollback_dir));
  ASSERT_EQ(vxcore_notebook_close(context, notebook_id), VXCORE_OK);
  vxcore_string_free(notebook_id);
  notebook_id = nullptr;

  const std::string committed_dir = path + "/vx_notebook/vx_transfer/committed";
  create_directory(committed_dir);
  write_file(committed_dir + "/journal.json",
             nlohmann::json({{"kind", "destination"},
                             {"phase", "committed"},
                             {"destinationPath", "committed.md"},
                             {"destinationParentPath", "."},
                             {"contentTarget", path + "/committed.md"},
                             {"metadataTarget", ""},
                             {"isFolder", false},
                             {"parentConfigBytes", parent_bytes},
                             {"committedParentConfigBytes", parent_bytes},
                             {"assets", nlohmann::json::array()}})
                 .dump());
  ASSERT_EQ(vxcore_notebook_open(context, path.c_str(), &notebook_id), VXCORE_OK);
  ASSERT_FALSE(path_exists(committed_dir));

  vxcore_string_free(notebook_id);
  vxcore_context_destroy(context);
  cleanup_test_dir(path);
  return 0;
}

int test_recovery_rejects_malicious_paths_without_mutation() {
  const std::string path = get_test_path("node_transfer_malicious_recovery");
  const std::string outside = get_test_path("node_transfer_malicious_victim");
  cleanup_test_dir(path);
  cleanup_test_dir(outside);
  create_directory(outside);
  write_file(outside + "/victim.md", "untouched\n");
  VxCoreContextHandle context = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &context), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(context, path.c_str(), "{\"name\":\"Recovery\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, notebook_id), VXCORE_OK);
  vxcore_string_free(notebook_id);
  notebook_id = nullptr;

  const std::string journal_dir = path + "/vx_notebook/vx_transfer/crafted";
  create_directory(journal_dir);
  nlohmann::json journal = {{"kind", "destination"},
                            {"phase", "published"},
                            {"destinationPath", "victim.md"},
                            {"destinationParentPath", "."},
                            {"contentTarget", outside + "/victim.md"},
                            {"metadataTarget", ""},
                            {"isFolder", false},
                            {"parentConfigBytes", "{}"},
                            {"committedParentConfigBytes", "{}"},
                            {"notebookConfigBytes", "{}"},
                            {"assets", nlohmann::json::array()},
                            {"ids", nlohmann::json::array()},
                            {"createdTags", nlohmann::json::array()}};
  write_file(journal_dir + "/journal.json", journal.dump());
  ASSERT_EQ(vxcore_notebook_open(context, path.c_str(), &notebook_id), VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(notebook_id);
  ASSERT(path_exists(outside + "/victim.md"));
  ASSERT(path_exists(journal_dir + "/journal.json"));

  vxcore_context_destroy(context);
  cleanup_test_dir(path);
  cleanup_test_dir(outside);
  return 0;
}

int test_context_destruction_discards_prepared_handles() {
  const std::string source_path = get_test_path("node_transfer_context_source");
  const std::string destination_path = get_test_path("node_transfer_context_destination");
  cleanup_test_dir(source_path);
  cleanup_test_dir(destination_path);
  VxCoreContextHandle context = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &context), VXCORE_OK);
  char *source_id = nullptr;
  char *destination_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(context, source_path.c_str(), "{\"name\":\"Source\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &source_id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_create(context, destination_path.c_str(), "{\"name\":\"Destination\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &destination_id),
            VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(context, source_id, ".", "prepared.md", &file_id), VXCORE_OK);
  vxcore_string_free(file_id);
  write_file(source_path + "/prepared.md", "prepared\n");
  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(context, source_id, "prepared.md", destination_id, ".",
                                         kCopyOptions, nullptr, nullptr, &handle),
            VXCORE_OK);
  ASSERT_NOT_NULL(handle);
  const std::string transfer_root = destination_path + "/vx_notebook/vx_transfer";
  ASSERT(path_exists(transfer_root));
  ASSERT_FALSE(std::filesystem::is_empty(utf8_to_fs_path(transfer_root)));

  vxcore_string_free(source_id);
  vxcore_string_free(destination_id);
  vxcore_context_destroy(context);
  ASSERT(std::filesystem::is_empty(utf8_to_fs_path(transfer_root)));
  cleanup_test_dir(source_path);
  cleanup_test_dir(destination_path);
  return 0;
}

nlohmann::json pending_move(Fixture &fixture, const char *notebook, const std::string &id,
                            VxCoreError &error) {
  char *token = nullptr;
  error = vxcore_node_transfer_get_pending(fixture.context, notebook, id.c_str(), &token);
  nlohmann::json result;
  if (error == VXCORE_OK && token) result = nlohmann::json::parse(token);
  vxcore_string_free(token);
  return result;
}

VxCoreError reopen_transfer_notebook(Fixture &fixture, bool source) {
  char *&id = source ? fixture.source_id : fixture.destination_id;
  const auto close_error = vxcore_notebook_close(fixture.context, id);
  if (close_error != VXCORE_OK) return close_error;
  vxcore_string_free(id);
  id = nullptr;
  return vxcore_notebook_open(
      fixture.context, (source ? fixture.source_path : fixture.destination_path).c_str(), &id);
}

int test_folder_move_ids_and_copy_link_mapping() {
  Fixture fixture("node_transfer_link_mapping");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.source_id, "Tree/Sub", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, "Tree", "a.md", &id), VXCORE_OK);
  const std::string a_id = id;
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, "Tree/Sub", "b.md", &id),
            VXCORE_OK);
  const std::string b_id = id;
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "external.md", &id),
            VXCORE_OK);
  const std::string external_id = id;
  vxcore_string_free(id);
  const std::string body = "[inside](Sub/b.md#anchor) [outside](../external.md)\r\n";
  write_file(fixture.source_path + "/Tree/a.md", body);
  write_file(fixture.source_path + "/Tree/Sub/b.md", "[back](../a.md)\n");
  const auto metadata = nlohmann::json{
      {"color", "blue"},
      {"links", nlohmann::json::array({{{"url", "Sub/b.md#anchor"}, {"targetId", b_id}},
                                       {{"url", "../external.md"}, {"targetId", external_id}}})}};
  ASSERT_EQ(vxcore_node_update_metadata(fixture.context, fixture.source_id, "Tree/a.md",
                                        metadata.dump().c_str()),
            VXCORE_OK);
  const auto root_before = node_config(fixture.context, fixture.source_id, "Tree");
  const auto sub_before = node_config(fixture.context, fixture.source_id, "Tree/Sub");
  const auto copied = transfer(fixture, "Tree", ".", kCopyOptions);
  ASSERT_EQ(copied["status"], "copied");
  const auto copied_a = node_config(fixture.context, fixture.destination_id, "Tree/a.md");
  const auto copied_b = node_config(fixture.context, fixture.destination_id, "Tree/Sub/b.md");
  ASSERT_NE(copied_a["id"], a_id);
  ASSERT_NE(copied_b["id"], b_id);
  ASSERT_EQ(copied_a["metadata"]["links"][0]["targetId"], copied_b["id"]);
  ASSERT_EQ(copied_a["metadata"]["links"][1]["targetId"], external_id);
  ASSERT_EQ(copied_a["metadata"]["color"], "blue");
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Tree/a.md"), body);
  const auto moved = transfer(fixture, "Tree", ".", kMoveOptions);
  if (moved.value("status", std::string()) != "moved") {
    const char *message = nullptr;
    vxcore_context_get_last_error(fixture.context, &message);
    std::cerr << "Folder move result: " << moved.dump(2)
              << "\nCore error: " << (message ? message : "") << std::endl;
  }
  ASSERT_EQ(moved["status"], "moved");
  ASSERT_EQ(moved["destinationRelativePath"], "Tree (2)");
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Tree (2)")["id"],
            root_before["id"]);
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Tree (2)/Sub")["id"],
            sub_before["id"]);
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Tree (2)/a.md")["id"], a_id);
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Tree (2)/Sub/b.md")["id"], b_id);
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Tree (2)/a.md")["metadata"],
            metadata);
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Tree (2)/a.md"), body);
  ASSERT_FALSE(path_exists(fixture.source_path + "/Tree"));
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.destination_id, "Other", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  ASSERT_EQ(vxcore_node_move(fixture.context, fixture.destination_id, "Tree (2)", "Other"),
            VXCORE_OK);
  ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "Other/Tree (2)/Sub/b.md")["id"],
            b_id);
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Other/Tree (2)/a.md"), body);
  return 0;
}

int test_transfer_rejects_stale_source_metadata() {
  Fixture fixture("node_transfer_stale_source");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.source_id, "Tree/Sub", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  for (const auto *dir : {".", "Tree/Sub"}) {
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, dir, "note.md", &id),
              VXCORE_OK);
    vxcore_string_free(id);
    ASSERT(!node_config(fixture.context, fixture.source_id, std::string(dir) + "/note.md").empty());
  }
  for (const auto *suffix : {"/vx.json", "/Tree/Sub/vx.json"}) {
    const auto path = fixture.source_path + "/vx_notebook/contents" + suffix;
    const auto before = read_file_bytes(path);
    auto changed = nlohmann::json::parse(before);
    changed["files"][0]["tags"] = {"external"};
    write_file(path, changed.dump());
    VxCoreError error;
    transfer(fixture, "Tree", ".", kMoveOptions, &error);
    ASSERT_EQ(error, VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT_EQ(read_file_bytes(path), changed.dump());
    ASSERT(path_exists(fixture.source_path + "/Tree/Sub/note.md"));
    ASSERT_FALSE(path_exists(fixture.destination_path + "/Tree"));
    write_file(path, before);
  }
  return 0;
}

int test_transfer_rejects_staged_changes() {
  Fixture fixture("node_transfer_staged_change");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  const auto assets = fixture.source_path + "/vx_assets/" + id;
  vxcore_string_free(id);
  create_directory(assets);
  for (bool change_kind : {false, true}) {
    const std::string image = change_kind ? "" : "asset";
    const std::string body = change_kind ? "" : "body";
    write_file(assets + "/a.png", image);
    write_file(fixture.source_path + "/note.md", body);
    for (const auto *entry : {"content", "assets/0/a.png"}) {
      VxCoreNodeTransferHandle handle = nullptr;
      ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                             fixture.destination_id, ".", kMoveOptions, nullptr,
                                             nullptr, &handle),
                VXCORE_OK);
      const auto root = utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer");
      const auto staged =
          fs_path_to_utf8(std::filesystem::directory_iterator(root)->path() / entry);
      ASSERT(path_exists(staged));
      if (change_kind) {
        ASSERT(std::filesystem::remove(utf8_to_fs_path(staged)));
        ASSERT(std::filesystem::create_directory(utf8_to_fs_path(staged)));
      } else {
        write_file(staged, "replaced");
      }
      char *result = nullptr;
      ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result),
                VXCORE_ERR_INVALID_STATE);
      ASSERT_NULL(result);
      ASSERT(std::filesystem::is_regular_file(utf8_to_fs_path(fixture.source_path + "/note.md")));
      ASSERT(std::filesystem::is_regular_file(utf8_to_fs_path(assets + "/a.png")));
      ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), body);
      ASSERT_EQ(read_file_bytes(assets + "/a.png"), image);
      ASSERT_FALSE(path_exists(fixture.destination_path + "/note.md"));
    }
  }
  return 0;
}

int test_transfer_rejects_substitution_during_copy() {
  Fixture fixture("node_transfer_copy_callback");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  const auto assets = fixture.source_path + "/vx_assets/" + id;
  vxcore_string_free(id);
  create_directory(assets);
  write_file(assets + "/a.png", "");
  write_file(assets + "/b.png", "later");
  struct Change {
    std::filesystem::path root;
    const char *entry;
    bool replaced = false;
  };
  const auto replace = [](const char *phase, uint64_t, uint64_t, void *data) -> int {
    auto &change = *static_cast<Change *>(data);
    if (change.replaced || std::string(phase) != "copy") return 0;
    const auto dir = std::filesystem::directory_iterator(change.root)->path();
    if (!std::filesystem::exists(dir / "assets/0/b.png")) return 0;
    const auto path = dir / change.entry;
    change.replaced = std::filesystem::remove(path) && std::filesystem::create_directory(path);
    return 0;
  };
  for (const auto *entry : {"content", "assets/0/a.png"}) {
    Change change{utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer"), entry};
    VxCoreNodeTransferHandle handle = nullptr;
    ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                           fixture.destination_id, ".", kMoveOptions, replace,
                                           &change, &handle),
              VXCORE_ERR_INVALID_STATE);
    ASSERT(change.replaced);
    ASSERT_NULL(handle);
    ASSERT(std::filesystem::is_regular_file(utf8_to_fs_path(fixture.source_path + "/note.md")));
    ASSERT(std::filesystem::is_regular_file(utf8_to_fs_path(assets + "/a.png")));
    ASSERT_EQ(read_file_bytes(assets + "/b.png"), "later");
    ASSERT_FALSE(path_exists(fixture.destination_path + "/note.md"));
    ASSERT(std::filesystem::is_empty(change.root));
  }
  return 0;
}

int test_transfer_rejects_staged_metadata_alias() {
  Fixture fixture("node_transfer_metadata_alias");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create(fixture.context, fixture.source_id, ".", "Tree", &id), VXCORE_OK);
  vxcore_string_free(id);
  for (const auto *name : {"note.md", "second.md"}) {
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, "Tree", name, &id), VXCORE_OK);
    vxcore_string_free(id);
    write_file(fixture.source_path + "/Tree/" + name, name);
  }
  struct Alias {
    std::filesystem::path root;
    bool linked = false;
  } alias{utf8_to_fs_path(fixture.destination_path + "/vx_notebook/vx_transfer")};
  const auto link = [](const char *phase, uint64_t, uint64_t, void *data) -> int {
    auto &state = *static_cast<Alias *>(data);
    if (state.linked || std::string(phase) != "copy") return 0;
    const auto dir = std::filesystem::directory_iterator(state.root)->path();
    if (!std::filesystem::exists(dir / "content/second.md")) return 0;
    std::filesystem::create_directory(dir / "metadata");
    std::filesystem::create_hard_link(dir / "content/note.md", dir / "metadata/vx.json");
    state.linked = true;
    return 0;
  };
  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "Tree",
                                         fixture.destination_id, ".", kMoveOptions, link, &alias,
                                         &handle),
            VXCORE_ERR_INVALID_STATE);
  ASSERT(alias.linked);
  ASSERT_NULL(handle);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/Tree/note.md"), "note.md");
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/Tree/second.md"), "second.md");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Tree"));
  ASSERT(std::filesystem::is_empty(alias.root));
  return 0;
}

int test_move_rejects_replaced_cached_destination() {
  Fixture fixture("node_transfer_replaced_parent");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "keep.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  write_file(fixture.source_path + "/keep.md", "source\n");
  ASSERT_EQ(vxcore_folder_create(fixture.context, fixture.destination_id, ".", "Target", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  VxCoreNodeTransferHandle handle = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "keep.md",
                                         fixture.destination_id, "Target", kMoveOptions, nullptr,
                                         nullptr, &handle),
            VXCORE_OK);
  const auto path = fixture.destination_path + "/vx_notebook/contents/Target/vx.json";
  auto config = nlohmann::json::parse(read_file_bytes(path));
  config["id"] = "300ca3ca-2bdb-445f-9338-02d273704286";
  const auto replacement = config.dump(2);
  write_file(path, replacement);
  char *result = nullptr;
  ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_NULL(result);
  ASSERT_EQ(read_file_bytes(path), replacement);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/keep.md"), "source\n");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Target/keep.md"));
  return 0;
}

int test_authoritative_uuid_collisions_preflight_and_commit() {
  for (bool after_prepare : {false, true}) {
    Fixture fixture(after_prepare ? "node_transfer_commit_uuid_collision"
                                  : "node_transfer_uuid_collision");
    ASSERT(fixture.valid());
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id),
              VXCORE_OK);
    const std::string source_id = id;
    vxcore_string_free(id);
    write_file(fixture.source_path + "/note.md", "source\n");
    ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.destination_id, "Uncached", &id),
              VXCORE_OK);
    vxcore_string_free(id);
    VxCoreNodeTransferHandle handle = nullptr;
    if (after_prepare) {
      ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                             fixture.destination_id, ".", kMoveOptions, nullptr,
                                             nullptr, &handle),
                VXCORE_OK);
    }
    const auto config_path = fixture.destination_path + "/vx_notebook/contents/Uncached/vx.json";
    auto config = nlohmann::json::parse(read_file_bytes(config_path));
    config["id"] = source_id;  // Cross-type collision absent from the stale SQLite/cache inventory.
    write_file(config_path, config.dump(2));
    if (after_prepare) {
      char *result = nullptr;
      ASSERT_EQ(vxcore_node_transfer_commit(fixture.context, handle, &result),
                VXCORE_ERR_ALREADY_EXISTS);
      ASSERT_NULL(result);
    } else {
      ASSERT_EQ(vxcore_node_transfer_prepare(fixture.context, fixture.source_id, "note.md",
                                             fixture.destination_id, ".", kMoveOptions, nullptr,
                                             nullptr, &handle),
                VXCORE_ERR_ALREADY_EXISTS);
      ASSERT_NULL(handle);
    }
    ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "source\n");
    ASSERT_FALSE(path_exists(fixture.destination_path + "/note.md"));
  }
  return 0;
}

int check_move_resolution(Fixture &fixture, const std::string &id, VxCoreNoteLinkStatus expected) {
  VxCoreNoteLinkLocation *location = nullptr;
  ASSERT_EQ(vxcore_note_links_resolve(fixture.context, id.c_str(), &location), VXCORE_OK);
  ASSERT_NOT_NULL(location);
  const auto *view = vxcore_note_link_location_view(location);
  const auto status = view->status;
  const auto pending_size = view->pending_transfer_id.size;
  const std::string notebook = view->notebook_id.size
                                   ? std::string(view->notebook_id.data, view->notebook_id.size)
                                   : std::string();
  vxcore_note_link_location_free(location);
  ASSERT_EQ(status, expected);
  if (expected == VXCORE_NOTE_LINK_PENDING_MOVE) ASSERT(pending_size > 0);
  if (expected == VXCORE_NOTE_LINK_UNIQUE) ASSERT_EQ(notebook, std::string(fixture.destination_id));
  if (expected == VXCORE_NOTE_LINK_PENDING_MOVE || expected == VXCORE_NOTE_LINK_AMBIGUOUS) {
    char *resolved_notebook = nullptr, *resolved_path = nullptr;
    ASSERT_NE(
        vxcore_node_resolve_by_id(fixture.context, id.c_str(), &resolved_notebook, &resolved_path),
        VXCORE_OK);
    ASSERT_NULL(resolved_notebook);
    ASSERT_NULL(resolved_path);
  }
  return 0;
}

int test_pending_destination_restart_without_clipboard() {
  for (const auto &fault : {"sourceRemoval", "commitJournal"}) {
    Fixture fixture(std::string("node_transfer_pending_restart_") + fault);
    ASSERT(fixture.valid());
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id),
              VXCORE_OK);
    const std::string node_id = id;
    vxcore_string_free(id);
    write_file(fixture.source_path + "/note.md", "stable\n");
    auto options = nlohmann::json::parse(kMoveOptions);
    options["testFault"] = fault;
    const auto moved = transfer(fixture, "note.md", ".", options.dump().c_str());
    ASSERT(moved.contains("resumeToken"));
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
    const auto journal_path = fixture.destination_path + "/vx_notebook/vx_transfer/" +
                              moved["resumeToken"]["destinationTransferId"].get<std::string>() +
                              "/journal.json";
    ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
    ASSERT_EQ(reopen_transfer_notebook(fixture, false), VXCORE_OK);
    ASSERT(path_exists(journal_path));
    ASSERT_EQ(nlohmann::json::parse(read_file_bytes(journal_path))["phase"], "moveSourcePending");
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
    VxCoreError error;
    const auto token = pending_move(fixture, fixture.destination_id, node_id, error);
    ASSERT_EQ(error, VXCORE_OK);
    ASSERT_EQ(token, moved["resumeToken"]);
    char *result = nullptr;
    ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &result),
              VXCORE_ERR_NOT_FOUND);
    ASSERT_NULL(result);
    vxcore_string_free(fixture.source_id);
    fixture.source_id = nullptr;
    ASSERT_EQ(
        vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &fixture.source_id),
        VXCORE_OK);
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
    ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &result),
              VXCORE_OK);
    vxcore_string_free(result);
    ASSERT_FALSE(path_exists(fixture.source_path + "/note.md"));
    ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "note.md")["id"], node_id);
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_UNIQUE), 0);
    ASSERT_FALSE(path_exists(journal_path));
    ASSERT_FALSE(path_exists(fixture.destination_path + "/note (2).md"));
  }
  return 0;
}

int test_pending_folder_root_and_descendants_survive_restart() {
  Fixture fixture("node_transfer_pending_folder_root",
                  R"({"name":"Destination","assetsFolder":"resources/images"})");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.source_id, "Tree/Sub", &id),
            VXCORE_OK);
  const std::string sub_id = id;
  vxcore_string_free(id);
  const std::string root_id = node_config(fixture.context, fixture.source_id, "Tree")["id"];
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, "Tree/Sub", "note.md", &id),
            VXCORE_OK);
  const std::string file_id = id;
  vxcore_string_free(id);
  const std::string body = "[ordinary](../../external.md#part)\n";
  write_file(fixture.source_path + "/Tree/Sub/note.md", body);
  const auto assets = fixture.source_path + "/Tree/Sub/vx_assets/" + file_id;
  create_directory(assets);
  write_file(assets + "/owned.png", "image");
  create_directory(fixture.source_path + "/Tree/Sub/Resources");
  write_file(fixture.source_path + "/Tree/Sub/Resources/keep.txt", "ordinary");
  ASSERT_EQ(vxcore_folder_create_path(fixture.context, fixture.destination_id, "Tree", &id),
            VXCORE_OK);
  vxcore_string_free(id);
  const std::string source_config =
      read_file_bytes(fixture.source_path + "/vx_notebook/contents/vx.json");
  const std::string tree_config =
      read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/vx.json");
  const std::string sub_config =
      read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/Sub/vx.json");
  const auto moved = transfer(fixture, "Tree", ".", kMoveSourceRemovalFaultOptions);
  if (moved.value("status", std::string()) != "copiedSourceRetained") {
    const char *message = nullptr;
    vxcore_context_get_last_error(fixture.context, &message);
    std::cerr << "Folder rollback result: " << moved.dump(2)
              << "\nCore error: " << (message ? message : "") << std::endl;
  }
  ASSERT_EQ(moved["status"], "copiedSourceRetained");
  ASSERT_EQ(moved["destinationRelativePath"], "Tree (2)");
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/Tree/Sub/note.md"), body);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/vx.json"), source_config);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/vx.json"),
            tree_config);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/Sub/vx.json"),
            sub_config);
  for (const auto &node_id : {root_id, sub_id, file_id}) {
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
  }
  ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
  ASSERT_EQ(reopen_transfer_notebook(fixture, false), VXCORE_OK);
  VxCoreError error;
  const auto token = pending_move(fixture, fixture.destination_id, root_id, error);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(token, moved["resumeToken"]);
  vxcore_string_free(fixture.source_id);
  fixture.source_id = nullptr;
  ASSERT_EQ(vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &fixture.source_id),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_rebuild_cache(fixture.context, fixture.source_id), VXCORE_OK);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/vx.json"), source_config);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/vx.json"),
            tree_config);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/vx_notebook/contents/Tree/Sub/vx.json"),
            sub_config);
  char *result = nullptr;
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &result),
            VXCORE_OK);
  vxcore_string_free(result);
  for (const auto &node_id : {root_id, sub_id, file_id}) {
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_UNIQUE), 0);
  }
  ASSERT_FALSE(path_exists(fixture.source_path + "/Tree"));
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Tree (2)/Sub/note.md"), body);
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Tree (2)/Sub/resources/images/" + file_id +
                            "/owned.png"),
            "image");
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/Tree (2)/Sub/Resources/keep.txt"),
            "ordinary");
  ASSERT_FALSE(path_exists(fixture.destination_path + "/Tree (3)"));
  return 0;
}

int test_positive_receipts_survive_each_recovery_dispatch() {
  for (const auto &fault : {"sourceReceipt", "moveAck", "moveCleanup"}) {
    Fixture fixture(std::string("node_transfer_receipt_") + fault);
    ASSERT(fixture.valid());
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id),
              VXCORE_OK);
    const std::string node_id = id;
    vxcore_string_free(id);
    write_file(fixture.source_path + "/note.md", "receipt bytes\n");
    auto options = nlohmann::json::parse(kMoveOptions);
    options["testFault"] = fault;
    const auto moved = transfer(fixture, "note.md", ".", options.dump().c_str());
    ASSERT_EQ(moved["status"], "moveRecoveryRequired");
    const auto token = moved["resumeToken"];
    const auto source_journal = fixture.source_path + "/vx_notebook/vx_transfer/" +
                                token["sourceRecoveryId"].get<std::string>() + "/journal.json";
    const auto destination_journal = fixture.destination_path + "/vx_notebook/vx_transfer/" +
                                     token["destinationTransferId"].get<std::string>() +
                                     "/journal.json";
    ASSERT_FALSE(path_exists(fixture.source_path + "/note.md"));
    const auto expected_status = std::string(fault) == "sourceReceipt"
                                     ? VXCORE_NOTE_LINK_PENDING_MOVE
                                     : VXCORE_NOTE_LINK_UNIQUE;
    ASSERT_EQ(check_move_resolution(fixture, node_id, expected_status), 0);
    const bool cleanup_ready = std::string(fault) == "moveCleanup";
    ASSERT_EQ(nlohmann::json::parse(read_file_bytes(source_journal))["phase"],
              cleanup_ready ? "sourceRemovalAcknowledged" : "sourceRemovedAwaitingAck");
    ASSERT_EQ(reopen_transfer_notebook(fixture, true), VXCORE_OK);
    ASSERT_EQ(path_exists(source_journal), !cleanup_ready);
    ASSERT_FALSE(path_exists(fixture.source_path + "/note.md"));
    ASSERT_EQ(check_move_resolution(fixture, node_id, expected_status), 0);
    ASSERT_EQ(vxcore_notebook_close(fixture.context, fixture.source_id), VXCORE_OK);
    ASSERT_EQ(reopen_transfer_notebook(fixture, false), VXCORE_OK);
    ASSERT_EQ(path_exists(destination_journal), !cleanup_ready);
    ASSERT_EQ(node_config(fixture.context, fixture.destination_id, "note.md")["id"], node_id);
    ASSERT_EQ(check_move_resolution(fixture, node_id, expected_status), 0);
    if (cleanup_ready) continue;
    ASSERT_EQ(nlohmann::json::parse(read_file_bytes(destination_journal))["phase"],
              std::string(fault) == "moveAck" ? "moveFinalized" : "moveSourcePending");
    if (std::string(fault) == "moveAck") {
      char *local_result = nullptr;
      ASSERT_EQ(
          vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &local_result),
          VXCORE_OK);
      vxcore_string_free(local_result);
      ASSERT(path_exists(destination_journal));  // Closed peer cannot consume the local receipt.
    }
    vxcore_string_free(fixture.source_id);
    fixture.source_id = nullptr;
    ASSERT_EQ(
        vxcore_notebook_open(fixture.context, fixture.source_path.c_str(), &fixture.source_id),
        VXCORE_OK);
    ASSERT(path_exists(source_journal));
    ASSERT_EQ(check_move_resolution(fixture, node_id, expected_status), 0);
    char *result = nullptr;
    ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &result),
              VXCORE_OK);
    vxcore_string_free(result);
    ASSERT_FALSE(path_exists(source_journal));
    ASSERT_FALSE(path_exists(destination_journal));
    ASSERT_EQ(read_file_bytes(fixture.destination_path + "/note.md"), "receipt bytes\n");
    ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_UNIQUE), 0);
  }
  return 0;
}

int test_missing_source_is_not_move_success_and_changed_destination_is_safe() {
  for (bool remove_source : {false, true}) {
    Fixture fixture(remove_source ? "node_transfer_missing_receipt"
                                  : "node_transfer_changed_destination");
    ASSERT(fixture.valid());
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id),
              VXCORE_OK);
    vxcore_string_free(id);
    write_file(fixture.source_path + "/note.md", "source\n");
    const auto moved = transfer(fixture, "note.md", ".", kMoveSourceRemovalFaultOptions);
    ASSERT_EQ(moved["status"], "copiedSourceRetained");
    if (remove_source) {
      ASSERT_EQ(vxcore_node_delete(fixture.context, fixture.source_id, "note.md"), VXCORE_OK);
    } else {
      write_file(fixture.destination_path + "/note.md", "user modified destination\n");
    }
    char *result = nullptr;
    ASSERT_NE(vxcore_node_finalize_transfer_move(fixture.context,
                                                 moved["resumeToken"].dump().c_str(), &result),
              VXCORE_OK);
    ASSERT_NULL(result);
    ASSERT_EQ(read_file_bytes(fixture.destination_path + "/note.md"),
              remove_source ? "source\n" : "user modified destination\n");
    if (!remove_source) ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "source\n");
  }
  return 0;
}

int test_encrypted_move_keeps_uuid_body_and_plaintext_assets() {
  Fixture fixture("node_transfer_encrypted_identity");
  ASSERT(fixture.valid());
  for (const char *notebook : {fixture.source_id, fixture.destination_id}) {
    VxCoreEncryptionSetupHandle setup = nullptr;
    ASSERT_EQ(
        vxcore_encryption_prepare_notebook(fixture.context, notebook, nullptr, "test", 4, &setup),
        VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_commit_notebook(fixture.context, setup), VXCORE_OK);
  }
  const std::string body = "[ordinary](../other.md#part)\nsecret body\n";
  char *id = nullptr;
  ASSERT_EQ(vxcore_encryption_create_note(fixture.context, fixture.source_id, ".", "secret.md",
                                          "markdown", body.data(), body.size(), &id),
            VXCORE_OK);
  const std::string node_id = id;
  vxcore_string_free(id);
  create_directory(fixture.source_path + "/vx_assets/" + node_id);
  write_file(fixture.source_path + "/vx_assets/" + node_id + "/asset.bin", "asset");
  auto options = nlohmann::json::parse(kMoveOptions);
  options["testFault"] = "sourceReceipt";
  const auto moved = transfer(fixture, "secret.md.vne", ".", options.dump().c_str());
  ASSERT_EQ(moved["status"], "moveRecoveryRequired");
  ASSERT_EQ(reopen_transfer_notebook(fixture, true), VXCORE_OK);
  ASSERT_EQ(reopen_transfer_notebook(fixture, false), VXCORE_OK);
  char *finalized = nullptr;
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, moved["resumeToken"].dump().c_str(),
                                               &finalized),
            VXCORE_OK);
  vxcore_string_free(finalized);
  ASSERT_EQ(vxcore_encryption_unlock_note(fixture.context, fixture.destination_id, "secret.md.vne",
                                          "test", 4),
            VXCORE_OK);
  ASSERT_EQ(moved["destinationNodeId"], node_id);
  ASSERT_FALSE(path_exists(fixture.source_path + "/secret.md.vne"));
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/vx_assets/" + node_id + "/asset.bin"),
            "asset");
  ASSERT(read_file_bytes(fixture.destination_path + "/secret.md.vne").find("secret body") ==
         std::string::npos);
  ASSERT_EQ(vxcore_buffer_open(fixture.context, fixture.destination_id, "secret.md.vne", &id),
            VXCORE_OK);
  const void *bytes = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(fixture.context, id, &bytes, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(bytes), size), body);
  ASSERT_EQ(vxcore_buffer_close(fixture.context, id), VXCORE_OK);
  vxcore_string_free(id);
  return 0;
}

int test_incomplete_source_receipt_is_completed_not_restored() {
  Fixture fixture("node_transfer_receipt_publication_interrupted");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  write_file(fixture.source_path + "/note.md", "receipt gap\n");
  auto options = nlohmann::json::parse(kMoveOptions);
  options["testFault"] = "sourceReceipt";
  const auto moved = transfer(fixture, "note.md", ".", options.dump().c_str());
  const auto token = moved["resumeToken"];
  const auto path = fixture.source_path + "/vx_notebook/vx_transfer/" +
                    token["sourceRecoveryId"].get<std::string>() + "/journal.json";
  auto journal = nlohmann::json::parse(read_file_bytes(path));
  journal["phase"] = "quarantined";
  journal.erase("sourceRemovalReceipt");
  write_file(path, journal.dump(2));  // Crash after parent publication, before receipt advancement.
  ASSERT_EQ(reopen_transfer_notebook(fixture, true), VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.source_path + "/note.md"));
  ASSERT_EQ(nlohmann::json::parse(read_file_bytes(path))["phase"], "sourceRemovedAwaitingAck");
  ASSERT_EQ(reopen_transfer_notebook(fixture, true), VXCORE_OK);
  ASSERT(path_exists(path));
  char *result = nullptr;
  ASSERT_EQ(vxcore_node_finalize_transfer_move(fixture.context, token.dump().c_str(), &result),
            VXCORE_OK);
  vxcore_string_free(result);
  ASSERT_FALSE(path_exists(path));
  return 0;
}

int test_invalid_receipt_and_modified_rollback_tree_fail_closed() {
  for (bool corrupt_receipt : {false, true}) {
    Fixture fixture(corrupt_receipt ? "node_transfer_corrupt_receipt"
                                    : "node_transfer_rollback_wrong_tree");
    ASSERT(fixture.valid());
    char *id = nullptr;
    ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id),
              VXCORE_OK);
    vxcore_string_free(id);
    write_file(fixture.source_path + "/note.md", "source bytes\n");
    auto options = nlohmann::json::parse(kMoveOptions);
    options["testFault"] = corrupt_receipt ? "sourceReceipt" : "sourceRemoval";
    const auto moved = transfer(fixture, "note.md", ".", options.dump().c_str());
    const auto token = moved["resumeToken"];
    const auto root = corrupt_receipt ? fixture.source_path : fixture.destination_path;
    const auto transaction =
        token[corrupt_receipt ? "sourceRecoveryId" : "destinationTransferId"].get<std::string>();
    const auto path = root + "/vx_notebook/vx_transfer/" + transaction + "/journal.json";
    auto journal = nlohmann::json::parse(read_file_bytes(path));
    if (corrupt_receipt) {
      journal["sourceRemovalReceipt"]["receiptId"] = "different-transaction";
    } else {
      journal["phase"] = "published";
      write_file(root + "/vx_notebook/contents/vx.json",
                 journal["parentConfigBytes"].get<std::string>());
      write_file(root + "/note.md", "unrelated replacement bytes\n");
    }
    write_file(path, journal.dump(2));
    ASSERT_EQ(reopen_transfer_notebook(fixture, corrupt_receipt), VXCORE_ERR_INVALID_STATE);
    ASSERT(path_exists(path));
    if (corrupt_receipt) {
      ASSERT_EQ(
          read_file_bytes(root + "/vx_notebook/vx_transfer/" + transaction + "/quarantine/content"),
          "source bytes\n");
      ASSERT_EQ(read_file_bytes(fixture.destination_path + "/note.md"), "source bytes\n");
    } else {
      ASSERT_EQ(read_file_bytes(root + "/note.md"), "unrelated replacement bytes\n");
      ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "source bytes\n");
    }
  }
  return 0;
}

int test_unrelated_third_clone_is_not_hidden_by_pending_move() {
  Fixture fixture("node_transfer_pending_third_clone");
  ASSERT(fixture.valid());
  char *id = nullptr;
  ASSERT_EQ(vxcore_file_create(fixture.context, fixture.source_id, ".", "note.md", &id), VXCORE_OK);
  const std::string node_id = id;
  vxcore_string_free(id);
  write_file(fixture.source_path + "/note.md", "original\n");
  const auto moved = transfer(fixture, "note.md", ".", kMoveSourceRemovalFaultOptions);
  ASSERT_EQ(moved["status"], "copiedSourceRetained");
  ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
  const auto clone_root = fixture.source_path + "/unindexed-clone-notebook";
  char *clone_notebook = nullptr;
  ASSERT_EQ(
      vxcore_notebook_create(fixture.context, clone_root.c_str(), "{\"name\":\"Unrelated clone\"}",
                             VXCORE_NOTEBOOK_BUNDLED, &clone_notebook),
      VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(fixture.context, clone_notebook, ".", "clone.md", &id), VXCORE_OK);
  vxcore_string_free(id);
  write_file(clone_root + "/clone.md", "unrelated clone\n");
  const auto config_path = clone_root + "/vx_notebook/contents/vx.json";
  auto config = nlohmann::json::parse(read_file_bytes(config_path));
  config["files"][0]["id"] = node_id;
  write_file(config_path, config.dump(2));
  ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_AMBIGUOUS), 0);
  ASSERT_EQ(read_file_bytes(fixture.source_path + "/note.md"), "original\n");
  ASSERT_EQ(read_file_bytes(fixture.destination_path + "/note.md"), "original\n");
  ASSERT_EQ(read_file_bytes(clone_root + "/clone.md"), "unrelated clone\n");
  ASSERT_EQ(vxcore_notebook_close(fixture.context, clone_notebook), VXCORE_OK);
  vxcore_string_free(clone_notebook);
  ASSERT_EQ(check_move_resolution(fixture, node_id, VXCORE_NOTE_LINK_PENDING_MOVE), 0);
  return 0;
}

}  // namespace

int main() {
  vxcore_set_test_mode(1);
  std::cout << "Running node transfer tests..." << std::endl;
  RUN_TEST(test_file_copy_move_unicode_and_conflicts);
  RUN_TEST(test_recursive_folder_fidelity_and_assets);
  RUN_TEST(test_folder_move_asset_ownership);
  RUN_TEST(test_cancellation_and_rejections);
  RUN_TEST(test_prepare_fingerprint_free_and_events);
  RUN_TEST(test_events_are_explicitly_deferred_and_one_shot);
  RUN_TEST(test_move_finalize_retries_source_only);
  RUN_TEST(test_copy_post_commit_fault_returns_durable_fact);
  RUN_TEST(test_result_handoff_faults_publish_none_or_return_durable_fact);
  RUN_TEST(test_source_retained_requires_verified_rollback);
  RUN_TEST(test_uncertain_source_rollback_never_reports_retained);
  RUN_TEST(test_exception_after_source_quarantine_requires_recovery);
  RUN_TEST(test_destination_case_comparer_and_no_replace_race);
  RUN_TEST(test_transfer_rejects_redirected_staging);
  RUN_TEST(test_transfer_rejects_redirected_asset_slots);
  RUN_TEST(test_progress_cannot_redirect_later_writes);
  RUN_TEST(test_transfer_rejects_reserved_suffix);
  RUN_TEST(test_move_rejects_replaced_cached_destination);
  RUN_TEST(test_transfer_rejects_stale_source_metadata);
  RUN_TEST(test_transfer_rejects_staged_changes);
  RUN_TEST(test_transfer_rejects_substitution_during_copy);
  RUN_TEST(test_transfer_rejects_staged_metadata_alias);
  RUN_TEST(test_recovery_fail_closed_and_committed_cleanup);
  RUN_TEST(test_recovery_rejects_malicious_paths_without_mutation);
  RUN_TEST(test_context_destruction_discards_prepared_handles);
  RUN_TEST(test_folder_move_ids_and_copy_link_mapping);
  RUN_TEST(test_authoritative_uuid_collisions_preflight_and_commit);
  RUN_TEST(test_pending_destination_restart_without_clipboard);
  RUN_TEST(test_pending_folder_root_and_descendants_survive_restart);
  RUN_TEST(test_positive_receipts_survive_each_recovery_dispatch);
  RUN_TEST(test_missing_source_is_not_move_success_and_changed_destination_is_safe);
  RUN_TEST(test_encrypted_move_keeps_uuid_body_and_plaintext_assets);
  RUN_TEST(test_incomplete_source_receipt_is_completed_not_restored);
  RUN_TEST(test_invalid_receipt_and_modified_rollback_tree_fail_closed);
  RUN_TEST(test_unrelated_third_clone_is_not_hidden_by_pending_move);
  std::cout << "All node transfer tests passed!" << std::endl;
  return 0;
}
