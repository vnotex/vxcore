#include <vxcore/notebook_json_keys.h>

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

#include "note_links.h"
#include "utils/logger.h"
namespace vxcore {
namespace {
bool ValidIdentity(const std::string &id) {
  return !id.empty() && id.size() <= 127 && id.find('\0') == std::string::npos;
}
bool ValidUrl(const std::string &url) {
  return !url.empty() && url.find('\0') == std::string::npos;
}
}  // namespace
VxCoreError NoteLinks::ReadBindings(const nlohmann::json &metadata,
                                    std::vector<NoteLinkBinding> &out) {
  out.clear();
  if (!metadata.is_object()) return VXCORE_ERR_JSON_PARSE;
  const auto member = metadata.find(kJsonKeyLinks);
  if (member == metadata.end()) return VXCORE_OK;
  if (!member->is_array()) return VXCORE_ERR_JSON_PARSE;
  std::unordered_set<std::string> urls;
  std::vector<NoteLinkBinding> result;
  result.reserve(member->size());
  for (const auto &entry : *member) {
    if (!entry.is_object() || !entry.contains(kJsonKeyUrl) || !entry[kJsonKeyUrl].is_string() ||
        !entry.contains(kJsonKeyTargetId) || !entry[kJsonKeyTargetId].is_string())
      return VXCORE_ERR_JSON_PARSE;
    NoteLinkBinding binding{entry[kJsonKeyUrl].get<std::string>(),
                            entry[kJsonKeyTargetId].get<std::string>()};
    if (!ValidUrl(binding.url) || !ValidIdentity(binding.target_id) ||
        !urls.insert(binding.url).second) {
      VXCORE_LOG_WARN("NoteLinks::ReadBindings: invalid or duplicate link binding url=%s targetId=%s",
                      binding.url.c_str(), binding.target_id.c_str());
      return VXCORE_ERR_INVALID_STATE;
    }
    result.push_back(std::move(binding));
  }
  out = std::move(result);
  return VXCORE_OK;
}

VxCoreError NoteLinks::MergeBindings(nlohmann::json &metadata,
                                     const std::vector<NoteLinkBinding> &bindings) {
  std::vector<NoteLinkBinding> existing;
  auto error = ReadBindings(metadata, existing);
  if (error != VXCORE_OK) return error;
  nlohmann::json replacement = nlohmann::json::array();
  std::unordered_set<std::string> urls;
  std::unordered_map<std::string, const nlohmann::json *> old_entries;
  const auto old_links = metadata.find(kJsonKeyLinks);
  if (old_links != metadata.end()) {
    for (const auto &entry : *old_links)
      old_entries.emplace(entry.at(kJsonKeyUrl).get<std::string>(), &entry);
  }
  for (const auto &binding : bindings) {
    if (!ValidUrl(binding.url) || !ValidIdentity(binding.target_id) ||
        !urls.insert(binding.url).second) {
      VXCORE_LOG_WARN("NoteLinks::MergeBindings: invalid or duplicate link binding url=%s targetId=%s",
                      binding.url.c_str(), binding.target_id.c_str());
      return VXCORE_ERR_INVALID_STATE;
    }
    const auto old_entry = old_entries.find(binding.url);
    auto entry = old_entry == old_entries.end() ? nlohmann::json::object() : *old_entry->second;
    entry[kJsonKeyUrl] = binding.url;
    entry[kJsonKeyTargetId] = binding.target_id;
    replacement.push_back(std::move(entry));
  }
  if (replacement.empty())
    metadata.erase(kJsonKeyLinks);
  else
    metadata[kJsonKeyLinks] = std::move(replacement);
  return VXCORE_OK;
}

bool NoteLinks::IsOrdinarySource(const NoteLinkNode &node) {
  if (node.is_folder || !node.metadata.is_object()) return false;
  const auto encrypted = node.metadata.find(kJsonKeyEncrypted);
  if (encrypted != node.metadata.end() && *encrypted != false) return false;
  const auto dot = node.path.find_last_of('.');
  if (dot == std::string::npos) return true;
  auto suffix = node.path.substr(dot);
  std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return suffix != ".vne";
}

}  // namespace vxcore
