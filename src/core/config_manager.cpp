#include "config_manager.h"

#include <vxcore/notebook_json_keys.h>

#include <fstream>
#include <utility>

#include "platform/path_provider.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

namespace vxcore {

const char *kCoreConfigFileName = "vxcore.json";
const char *kSessionConfigFileName = "vxsession.json";
const char *kPortableConfigFolderName = "config";
// App (roaming-style settings) vs local (regenerable cache/session) subfolders.
// Used by both portable and test modes to keep the VXCORE_DATA_APP/VXCORE_DATA_LOCAL
// namespaces disjoint, mirroring the non-portable platform layout.
const char *kAppSubfolderName = "app";
const char *kLocalSubfolderName = "local";
const char *kTestConfigFolderName = "vxcore_test_config";

bool ConfigManager::test_mode_ = false;
std::string ConfigManager::org_name_ = "VNoteX";
std::string ConfigManager::app_name_ = "vxcore";

ConfigManager::ConfigManager() : config_(), session_config_() {
  if (test_mode_) {
    // Split app/local into subfolders so test mode faithfully mirrors the
    // production App != Local invariant. The parent vxcore_test_config dir is
    // still the wipe root (see ClearTestDirectory / GetDataPathInTestMode).
    auto temp_path = PathFromUtf8(GetDataPathInTestMode());
    app_data_path_ = temp_path / kAppSubfolderName;
    local_data_path_ = temp_path / kLocalSubfolderName;
  } else {
    auto portable_config_path = PathProvider::GetExecutionFolderPath() / kPortableConfigFolderName;
    if (std::filesystem::exists(portable_config_path)) {
      // Portable install: keep everything under the executable's config folder, but
      // still split app (roaming-style settings) and local (regenerable cache/session)
      // into distinct subfolders so the VXCORE_DATA_APP/VXCORE_DATA_LOCAL namespaces
      // stay disjoint (mirrors the non-portable layout).
      app_data_path_ = portable_config_path / kAppSubfolderName;
      local_data_path_ = portable_config_path / kLocalSubfolderName;
    } else {
      app_data_path_ = PathProvider::GetAppDataPath(app_name_);
      local_data_path_ = PathProvider::GetLocalDataPath(app_name_);
    }
  }
}

std::string ConfigManager::GetDataPathInTestMode() {
  return PathToUtf8(std::filesystem::temp_directory_path() / kTestConfigFolderName);
}

VxCoreError ConfigManager::LoadConfigs(bool headless, OwnerMode owner) {
  owner_mode_ = owner;
  headless_ = headless;
  VXCORE_LOG_DEBUG("Loading configs");

  VxCoreError err = headless_ ? VXCORE_OK : EnsureDataFolders();
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to ensure data folders: error=%d", err);
    return err;
  }

  // We do not have a built-in default config file
  auto default_json = config_.ToJson();
  nlohmann::json user_json = nlohmann::json::object();
  auto user_config_path = app_data_path_ / kCoreConfigFileName;
  if (std::filesystem::exists(user_config_path)) {
    VXCORE_LOG_DEBUG("Loading user config: %s", PathToUtf8(user_config_path).c_str());
    err = LoadJsonFile(user_config_path, user_json);
    if (err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to load user config: error=%d", err);
      return err;
    }
  }

  nlohmann::json session_json = nlohmann::json::object();
  auto session_config_path = local_data_path_ / kSessionConfigFileName;
  if (owner != OwnerMode::None) {
    err = ReadRegistrationSession(session_json);
    if (err != VXCORE_OK) return err;
  } else if (load_session_config_ && std::filesystem::exists(session_config_path)) {
    VXCORE_LOG_DEBUG("Loading session config: %s", PathToUtf8(session_config_path).c_str());
    err = LoadJsonFile(session_config_path, session_json);
    if (err != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to load session config: error=%d", err);
      return err;
    }
  }

  default_json.merge_patch(user_json);
  // The registry owns its defaults and migration version. A default schemaVersion
  // must not mask an absent version in an older saved registry.
  if (user_json.contains("fileTypes")) {
    default_json["fileTypes"] = user_json["fileTypes"];
  }
  config_ = VxCoreConfig::FromJson(default_json);
  if (headless_) {
    // Desktop workspace and buffer records are not inputs to discovery.
    if (!session_json.is_object()) return VXCORE_ERR_JSON_PARSE;
    auto records = session_json.find("notebooks");
    if (records != session_json.end()) {
      if (!records->is_array()) return VXCORE_ERR_JSON_PARSE;
      for (const auto &entry : *records) {
        const auto type = entry.find(kJsonKeyType);
        auto record = NotebookRecord::FromJson(entry);
        // Unknown registrations cannot be opened, but their root still belongs to
        // another notebook. Retain it until discovery has established boundaries.
        if (type == entry.end() || (*type != "raw" && *type != "bundled")) record.id.clear();
        session_config_.notebooks.push_back(std::move(record));
      }
    }
  } else {
    session_config_ = VxCoreSessionConfig::FromJson(session_json);
  }

  VXCORE_LOG_DEBUG("Configs loaded successfully");
  return VXCORE_OK;
}

VxCoreError ConfigManager::EnsureDataFolders() {
  try {
    if (!app_data_path_.empty()) {
      std::filesystem::create_directories(app_data_path_);
    }
    if (!local_data_path_.empty()) {
      std::filesystem::create_directories(local_data_path_);
    }
    return VXCORE_OK;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError ConfigManager::SaveConfig() {
  if (headless_) return VXCORE_ERR_READ_ONLY;
  if (app_data_path_.empty()) {
    VXCORE_LOG_ERROR("Cannot save config: app_data_path not initialized");
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto config_path = app_data_path_ / kCoreConfigFileName;
    VXCORE_LOG_DEBUG("Saving config: %s", PathToUtf8(config_path).c_str());
    std::ofstream file(config_path);
    if (!file.is_open()) {
      VXCORE_LOG_ERROR("Failed to open config file for writing");
      return VXCORE_ERR_IO;
    }
    nlohmann::json json = config_.ToJson();
    file << json.dump(2);
    VXCORE_LOG_DEBUG("Config saved successfully");
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    VXCORE_LOG_ERROR("JSON serialization error while saving config: %s", e.what());
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    VXCORE_LOG_ERROR("Unknown error while saving config");
    return VXCORE_ERR_IO;
  }
}

VxCoreError ConfigManager::ReadRegistrationSession(nlohmann::json &session) const {
  if (!load_session_config_ || local_data_path_.empty()) return VXCORE_ERR_INVALID_STATE;
  const auto path = local_data_path_ / kSessionConfigFileName;
  const auto status = private_io::Status(path);
  if (!status.exists) {
    if (!session_config_.notebooks.empty()) return VXCORE_ERR_IO;
    session = nlohmann::json::object();
  } else {
    if (!status.regular) return VXCORE_ERR_IO;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return VXCORE_ERR_IO;
    session = nlohmann::json::parse(stream, nullptr, false);
    if (stream.bad()) return VXCORE_ERR_IO;
    if (!session.is_object()) return VXCORE_ERR_JSON_PARSE;
  }
  if (!session.contains("notebooks")) session["notebooks"] = nlohmann::json::array();
  return session.at("notebooks").is_array() ? VXCORE_OK : VXCORE_ERR_JSON_PARSE;
}

VxCoreError ConfigManager::SaveRegistrationSession(const nlohmann::json &session) {
  if (!CanRegister()) return VXCORE_ERR_READ_ONLY;
  try {
    // Match SaveSessionConfig's atomic replacement contract: an error cannot
    // mean a published registration whose metadata the caller should discard.
    const auto path = local_data_path_ / kSessionConfigFileName;
    private_io::Validate(path, true);
    const auto error = WriteFileAtomic(path, session.dump(2));
    return error == VXCORE_ERR_PERMISSION_DENIED ? VXCORE_ERR_IO : error;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::filesystem::filesystem_error &) {
    return VXCORE_ERR_IO;
  }
}

VxCoreError ConfigManager::SaveSessionConfig() {
  if (headless_) return VXCORE_ERR_READ_ONLY;
  if (local_data_path_.empty()) {
    VXCORE_LOG_ERROR("Cannot save session config: local_data_path not initialized");
    return VXCORE_ERR_NOT_INITIALIZED;
  }

  try {
    auto session_config_path = local_data_path_ / kSessionConfigFileName;
    VXCORE_LOG_DEBUG("Saving session config: %s", PathToUtf8(session_config_path).c_str());
    auto error = WriteFileAtomic(session_config_path, session_config_.ToJson().dump(2));
    if (error != VXCORE_OK) {
      VXCORE_LOG_ERROR("Failed to save session config atomically: error=%d", error);
      return error;
    }
    VXCORE_LOG_DEBUG("Session config saved successfully");
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    VXCORE_LOG_ERROR("JSON serialization error while saving session config: %s", e.what());
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (...) {
    VXCORE_LOG_ERROR("Unknown error while saving session config");
    return VXCORE_ERR_IO;
  }
}

void ConfigManager::SetTestMode(bool enabled) { test_mode_ = enabled; }

bool ConfigManager::IsTestMode() { return test_mode_; }

void ConfigManager::ClearTestDirectory() {
  if (!test_mode_) {
    VXCORE_LOG_WARN("ClearTestDirectory called but test mode is not enabled");
    return;
  }
  auto temp_path = PathFromUtf8(GetDataPathInTestMode());
  std::error_code ec;
  std::filesystem::remove_all(temp_path, ec);
  if (ec) {
    VXCORE_LOG_WARN("Failed to clear test data path: %s", ec.message().c_str());
  }
}

void ConfigManager::SetAppInfo(const std::string &org_name, const std::string &app_name) {
  org_name_ = org_name;
  app_name_ = app_name;
}

std::string ConfigManager::GetDataPath(VxCoreDataLocation location) const {
  switch (location) {
    case VXCORE_DATA_APP:
      return PathToUtf8(app_data_path_);
    case VXCORE_DATA_LOCAL:
      return PathToUtf8(local_data_path_);
    default:
      return std::string();
  }
}

std::string ConfigManager::GetConfigPath() const {
  return PathToUtf8(app_data_path_ / kCoreConfigFileName);
}

std::string ConfigManager::GetSessionConfigPath() const {
  return PathToUtf8(local_data_path_ / kSessionConfigFileName);
}

bool ConfigManager::IsValidConfigBaseName(const std::string &base_name) const {
  if (base_name.empty()) {
    return false;
  }
  // Reject path separators and parent directory references
  if (base_name.find('/') != std::string::npos || base_name.find('\\') != std::string::npos ||
      base_name.find("..") != std::string::npos) {
    return false;
  }
  return true;
}

VxCoreError ConfigManager::LoadConfigByName(VxCoreDataLocation location,
                                            const std::string &base_name,
                                            std::string &out_content) {
  if (!IsValidConfigBaseName(base_name)) {
    VXCORE_LOG_ERROR("Invalid config base name: %s", base_name.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::filesystem::path base_path =
      (location == VXCORE_DATA_APP) ? app_data_path_ : local_data_path_;
  std::filesystem::path config_path = base_path / PathFromUtf8(base_name + ".json");

  std::error_code exists_ec;
  if (!std::filesystem::exists(config_path, exists_ec)) {
    if (exists_ec) {
      // Do NOT report an unreadable config as "absent": callers would silently
      // fall back to defaults and then overwrite the user's real config.
      VXCORE_LOG_ERROR("Cannot stat config file %s: %s", PathToUtf8(config_path).c_str(),
                       exists_ec.message().c_str());
      return VXCORE_ERR_IO;
    }
    VXCORE_LOG_DEBUG("Config file not found: %s", PathToUtf8(config_path).c_str());
    return VXCORE_ERR_NOT_FOUND;
  }

  VXCORE_LOG_DEBUG("Loading config by name: %s", PathToUtf8(config_path).c_str());
  VxCoreError err = ReadFile(config_path, out_content);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to read config file: %s", PathToUtf8(config_path).c_str());
  }
  return err;
}

VxCoreError ConfigManager::SaveConfigByName(VxCoreDataLocation location,
                                            const std::string &base_name,
                                            const std::string &content) {
  if (headless_) return VXCORE_ERR_READ_ONLY;
  if (!IsValidConfigBaseName(base_name)) {
    VXCORE_LOG_ERROR("Invalid config base name: %s", base_name.c_str());
    return VXCORE_ERR_INVALID_PARAM;
  }

  std::filesystem::path base_path =
      (location == VXCORE_DATA_APP) ? app_data_path_ : local_data_path_;

  try {
    std::filesystem::create_directories(base_path);
  } catch (...) {
    VXCORE_LOG_ERROR("Failed to create directory: %s", PathToUtf8(base_path).c_str());
    return VXCORE_ERR_IO;
  }

  std::filesystem::path config_path = base_path / PathFromUtf8(base_name + ".json");
  VXCORE_LOG_DEBUG("Saving config by name: %s", PathToUtf8(config_path).c_str());

  VxCoreError err = WriteFile(config_path, content);
  if (err != VXCORE_OK) {
    VXCORE_LOG_ERROR("Failed to write config file: %s", PathToUtf8(config_path).c_str());
  }
  return err;
}

VxCoreError ConfigManager::LoadConfigByNameWithDefaults(VxCoreDataLocation location,
                                                        const std::string &base_name,
                                                        const std::string &defaults_json,
                                                        std::string &out_merged) {
  std::string content;
  VxCoreError err = LoadConfigByName(location, base_name, content);
  // Order matters: a real I/O failure must NOT be mistaken for "absent" and
  // fall through to defaults, or a caller would happily overwrite a config it
  // simply could not read. Only NOT_FOUND (and a genuinely empty file) is a
  // defaults case.
  if (err == VXCORE_ERR_NOT_FOUND) {
    out_merged = defaults_json;
    return VXCORE_OK;
  }
  if (err != VXCORE_OK) {
    return err;
  }
  if (content.empty()) {
    out_merged = defaults_json;
    return VXCORE_OK;
  }

  try {
    // Parse defaults
    nlohmann::json default_json = nlohmann::json::parse(defaults_json);
    nlohmann::json user_json = nlohmann::json::parse(content);

    // Merge user config on top of defaults using merge_patch
    default_json.merge_patch(user_json);
    out_merged = default_json.dump(2);
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &e) {
    VXCORE_LOG_ERROR("JSON error in LoadConfigByNameWithDefaults: %s", e.what());
    return VXCORE_ERR_JSON_PARSE;
  } catch (...) {
    VXCORE_LOG_ERROR("Unknown error in LoadConfigByNameWithDefaults");
    return VXCORE_ERR_UNKNOWN;
  }
}

}  // namespace vxcore
