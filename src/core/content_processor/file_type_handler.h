#ifndef VXCORE_FILE_TYPE_HANDLER_H
#define VXCORE_FILE_TYPE_HANDLER_H

#include <string>
#include <vector>

namespace vxcore {

struct LinkInfo {
  std::string url;           // The URL/path in the link
  size_t url_start_offset;   // Byte offset of URL start in original content
  size_t url_end_offset;     // Byte offset of URL end in original content
  bool is_image;             // true for ![](url), false for [](url)
};

// Coordinates refer to the exact UTF-8 parse snapshot and are half-open.
// Reference destinations identify the effective definition shared by all uses.
struct NoteLinkSpan {
  std::string url;
  size_t source_start = std::string::npos;
  size_t source_end = std::string::npos;
  size_t destination_start = std::string::npos;
  size_t destination_end = std::string::npos;
  bool is_image = false;
  bool is_reference = false;
  int line_number = 0;
  std::string node_id;
  std::string context;
};

class IFileTypeHandler {
 public:
  virtual ~IFileTypeHandler() = default;

  virtual std::vector<LinkInfo> DiscoverAssetLinks(
      const std::string &content,
      const std::string &assets_folder_prefix) const = 0;

  virtual std::string RewriteAssetLinks(
      const std::string &content,
      const std::string &old_assets_path,
      const std::string &new_assets_path) const = 0;

  virtual std::vector<std::string> DiscoverRelativeLinks(
      const std::string &content,
      const std::string &assets_folder_prefix) const = 0;
};

}  // namespace vxcore

#endif  // VXCORE_FILE_TYPE_HANDLER_H
