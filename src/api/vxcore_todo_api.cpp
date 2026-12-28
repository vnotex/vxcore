#include <cstring>
#include <nlohmann/json.hpp>
#include <string>

#include "api/api_utils.h"
#include "core/todo_document.h"
#include "vxcore/vxcore.h"

namespace {

bool ReadBoundedString(const char *data, size_t len, std::string &out) {
  if (!data) {
    if (len != 0) {
      return false;
    }
    out.clear();
    return true;
  }
  if (std::memchr(data, '\0', len) != nullptr) {
    return false;
  }
  out.assign(data, len);
  return true;
}

}  // namespace

extern "C" {

VXCORE_API VxCoreError vxcore_todo_parse(const char *source, size_t source_len, char **out_json) {
  if (!out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_json = nullptr;
  try {
    std::string src;
    if (!ReadBoundedString(source, source_len, src)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const auto doc = vxcore::TodoDocument::Parse(src);
    const std::string json = doc.ToJson().dump();
    *out_json = vxcore_strdup(json.c_str());
    if (!*out_json) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_todo_apply_operation(const char *source, size_t source_len,
                                                   const char *op_json, size_t op_json_len,
                                                   char **out_result_json) {
  if (!out_result_json) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_result_json = nullptr;
  if (!op_json || op_json_len == 0) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  try {
    std::string src;
    std::string op_str;
    if (!ReadBoundedString(source, source_len, src) ||
        !ReadBoundedString(op_json, op_json_len, op_str)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const auto op = nlohmann::json::parse(op_str);
    const auto result = vxcore::TodoDocument::ApplyOperation(src, op);
    const std::string json = result.ToJson().dump();
    *out_result_json = vxcore_strdup(json.c_str());
    if (!*out_result_json) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::parse_error &) {
    return VXCORE_ERR_INVALID_PARAM;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_todo_build_archive(const char *source, size_t source_len,
                                                 char **out_result_json) {
  if (!out_result_json) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_result_json = nullptr;
  try {
    std::string src;
    if (!ReadBoundedString(source, source_len, src)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const auto result = vxcore::TodoDocument::BuildCompletedTaskArchive(src);
    const std::string json = result.ToJson().dump();
    *out_result_json = vxcore_strdup(json.c_str());
    if (!*out_result_json) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_todo_encode_metadata(const char *kind, const char *properties_json,
                                                   size_t properties_json_len, char **out_comment) {
  if (!out_comment) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_comment = nullptr;
  if (!kind || !*kind || !properties_json || properties_json_len == 0) {
    return VXCORE_ERR_INVALID_PARAM;
  }
  try {
    std::string props_str;
    if (!ReadBoundedString(properties_json, properties_json_len, props_str)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const auto props = nlohmann::json::parse(props_str);
    if (!props.is_object()) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const std::string comment = vxcore::TodoDocument::EncodeMetadata(kind, props);
    *out_comment = vxcore_strdup(comment.c_str());
    if (!*out_comment) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const nlohmann::json::parse_error &) {
    return VXCORE_ERR_INVALID_PARAM;
  } catch (const nlohmann::json::exception &) {
    return VXCORE_ERR_JSON_SERIALIZE;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

VXCORE_API VxCoreError vxcore_todo_quote_markdown(const char *markdown, size_t markdown_len,
                                                  const char *indent, const char *line_ending,
                                                  char **out_quoted) {
  if (!out_quoted) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_quoted = nullptr;
  try {
    std::string md;
    if (!ReadBoundedString(markdown, markdown_len, md)) {
      return VXCORE_ERR_INVALID_PARAM;
    }
    const std::string ind = indent ? std::string(indent) : std::string();
    const std::string le = (line_ending && *line_ending) ? std::string(line_ending) : "\n";
    const std::string quoted = vxcore::TodoDocument::QuoteMarkdown(md, ind, le);
    *out_quoted = vxcore_strdup(quoted.c_str());
    if (!*out_quoted) {
      return VXCORE_ERR_OUT_OF_MEMORY;
    }
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_UNKNOWN;
  }
}

}  // extern "C"
