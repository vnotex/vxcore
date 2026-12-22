#ifndef VXCORE_CONFIG_MANAGER_H
#define VXCORE_CONFIG_MANAGER_H

#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>

#include "utils/file_utils.h"
#include "vxcore/vxcore_types.h"
#include "vxcore_config.h"
#include "vxcore_session_config.h"

namespace vxcore {

class ConfigManager {
 public:
  ConfigManager();
#if defined(VXCORE_MOBILE_API) && VXCORE_MOBILE_API
  // Explicit roots are validated before construction and never consult process defaults.
  ConfigManager(std::filesystem::path app_data_path, std::filesystem::path local_data_path);
  static VxCoreError ValidateDataPaths(const char *app_data_path, const char *local_data_path,
                                      std::filesystem::path &out_app,
                                      std::filesystem::path &out_local);
#endif

  enum class OwnerMode { None, Registration, Mutation };
  VxCoreError LoadConfigs(bool headless = false, OwnerMode owner = OwnerMode::None);
  OwnerMode GetOwnerMode() const { return owner_mode_; }
  bool CanRegister() const { return !headless_ || owner_mode_ == OwnerMode::Registration; }
  bool IsHeadless() const { return headless_; }

  const VxCoreConfig &GetConfig() const { return config_; }
  VxCoreConfig &GetConfig() { return config_; }
  const VxCoreSessionConfig &GetSessionConfig() const { return session_config_; }
  VxCoreSessionConfig &GetSessionConfig() { return session_config_; }

  std::string GetDataPath(VxCoreDataLocation location) const;
  std::string GetLocalDataPath() const { return PathToUtf8(local_data_path_); }
  std::string GetAppDataPath() const { return PathToUtf8(app_data_path_); }
  std::string GetConfigPath() const;
  std::string GetSessionConfigPath() const;

  VxCoreError SaveConfig();
  VxCoreError SaveSessionConfig();
  // Use the original document, never the filtered discovery/session projection.
  VxCoreError ReadRegistrationSession(nlohmann::json &session) const;
  VxCoreError SaveRegistrationSession(const nlohmann::json &session);

  VxCoreError LoadConfigByName(VxCoreDataLocation location, const std::string &base_name,
                               std::string &out_content);
  VxCoreError SaveConfigByName(VxCoreDataLocation location, const std::string &base_name,
                               const std::string &content);

  VxCoreError LoadConfigByNameWithDefaults(VxCoreDataLocation location,
                                           const std::string &base_name,
                                           const std::string &defaults_json,
                                           std::string &out_merged);

  static void SetTestMode(bool enabled);
  static bool IsTestMode();
  static void ClearTestDirectory();

  static void SetAppInfo(const std::string &org_name, const std::string &app_name);
  static const std::string &GetOrgName() { return org_name_; }
  static const std::string &GetAppName() { return app_name_; }

 private:
  VxCoreError EnsureDataFolders();

  bool IsValidConfigBaseName(const std::string &base_name) const;

  static std::string GetDataPathInTestMode();

  VxCoreConfig config_;
  VxCoreSessionConfig session_config_;
  std::filesystem::path app_data_path_;
  std::filesystem::path local_data_path_;
  bool load_session_config_ = true; // Legacy contexts restore; explicit-root owners start empty.
  bool headless_ = false;
  OwnerMode owner_mode_ = OwnerMode::None;

  static bool test_mode_;
  static std::string org_name_;
  static std::string app_name_;
};

}  // namespace vxcore

#endif
