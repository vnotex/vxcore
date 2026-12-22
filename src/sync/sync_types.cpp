#include "sync_types.h"

#include <nlohmann/json.hpp>

#include "sync/http/sync_http_client.h"
#include "sync/sync_json_keys.h"

namespace vxcore {

std::string SyncRouteIdentity(const std::string &backend, const std::string &remote_url,
                              VxCoreDavUrlNormalizer normalize) {
  if (backend != "webdav" && backend != "jianguoyun") return remote_url;

  // Use the host application's registration policy (including IDNA and IPv6)
  // before the transport's path encoding. Never forward a userinfo URL.
  std::string text;
  if (normalize) {
    const auto scheme = remote_url.find("://");
    if (scheme == std::string::npos ||
        remote_url.find_first_of("?#\0", 0, 3) != std::string::npos ||
        remote_url.find('@', scheme + 3) < remote_url.find('/', scheme + 3))
      return remote_url;
    normalize(
        backend.c_str(), remote_url.c_str(),
        [](const char *url, void *data) { *static_cast<std::string *>(data) = url; }, &text);
    if (text.empty()) return remote_url;
  } else {
    constexpr auto whitespace = " \t\r\n\f\v";
    const auto first = remote_url.find_first_not_of(whitespace);
    if (first == std::string::npos) return remote_url;
    text = remote_url.substr(first, remote_url.find_last_not_of(whitespace) - first + 1);
    if (backend == "webdav") {
      while (text.size() >= 2 && text.compare(text.size() - 2, 2, "//") == 0) text.pop_back();
    }
  }
  sync_http::Url url;
  if (!sync_http::ParseUrl(text, url)) return remote_url;
  if (url.path.back() != '/') url.path += '/';
  return url.String();
}

SyncConfig SyncConfig::FromJson(const nlohmann::json &json) {
  SyncConfig config;
  if (json.contains(kJsonKeyBackend) && json[kJsonKeyBackend].is_string())
    config.backend = json[kJsonKeyBackend].get<std::string>();
  if (json.contains(kJsonKeyRemoteUrl) && json[kJsonKeyRemoteUrl].is_string())
    config.remote_url = json[kJsonKeyRemoteUrl].get<std::string>();
  if (json.contains(kJsonKeyAutoSyncEnabled) && json[kJsonKeyAutoSyncEnabled].is_boolean())
    config.auto_sync_enabled = json[kJsonKeyAutoSyncEnabled].get<bool>();
  // NOTE (F3.3): the legacy `"enabled"` key is silently ignored for backward
  // compat with on-disk JSON written before the field was dropped. Whether
  // sync is "on" for a notebook is encoded by SyncManager registration.
  if (json.contains(kJsonKeyExcludePaths) && json[kJsonKeyExcludePaths].is_array()) {
    config.exclude_paths.clear();
    for (const auto &p : json[kJsonKeyExcludePaths]) {
      if (p.is_string()) config.exclude_paths.push_back(p.get<std::string>());
    }
  }
  if (json.contains(kJsonKeyBackendOptions) && json[kJsonKeyBackendOptions].is_object())
    config.backend_options = json[kJsonKeyBackendOptions];
  if (json.contains(kJsonKeyAutoCommitMerges) && json[kJsonKeyAutoCommitMerges].is_boolean())
    config.auto_commit_merges = json[kJsonKeyAutoCommitMerges].get<bool>();
  if (json.contains(kJsonKeyTakeoverRemoteContent) &&
      json[kJsonKeyTakeoverRemoteContent].is_boolean())
    config.takeover_remote_content = json[kJsonKeyTakeoverRemoteContent].get<bool>();
  if (json.contains(kJsonKeyIgnoreTlsErrors) && json[kJsonKeyIgnoreTlsErrors].is_boolean())
    config.tls_policy.ignore_errors = json[kJsonKeyIgnoreTlsErrors].get<bool>();
  return config;
}

nlohmann::json SyncConfig::ToJson() const {
  nlohmann::json j;
  j[kJsonKeyBackend] = backend;
  j[kJsonKeyRemoteUrl] = remote_url;
  j[kJsonKeyAutoSyncEnabled] = auto_sync_enabled;
  j[kJsonKeyExcludePaths] = exclude_paths;
  j[kJsonKeyAutoCommitMerges] = auto_commit_merges;
  if (!backend_options.is_null() && !backend_options.empty())
    j[kJsonKeyBackendOptions] = backend_options;
  if (tls_policy.ignore_errors) j[kJsonKeyIgnoreTlsErrors] = true;
  return j;
}

}  // namespace vxcore
