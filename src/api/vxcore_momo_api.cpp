#include <cstring>
#include <new>
#include <nlohmann/json.hpp>
#include <string>

#include "api/api_utils.h"
#include "core/momo_document.h"
#include "vxcore/vxcore.h"

namespace {

bool ValidateBuffer(const char *data, size_t len) {
  if (len == 0) {
    return true;
  }
  if (!data) {
    return false;
  }
  return std::memchr(data, '\0', len) == nullptr;
}

}  // namespace

VXCORE_API VxCoreError vxcore_momo_parse(const char *source, size_t source_len, char **out_json) {
  if (!out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_json = nullptr;
  if (source_len > 0 && !source) {
    return VXCORE_ERR_NULL_POINTER;
  }
  if (!ValidateBuffer(source, source_len)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  try {
    const std::string src = source_len > 0 ? std::string(source, source_len) : std::string();
    const auto doc = vxcore::MomoDocument::Parse(src);
    const std::string json_str = doc.ToJson().dump();
    *out_json = vxcore_strdup(json_str.c_str());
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

VXCORE_API VxCoreError vxcore_momo_read_draft(const char *source, size_t source_len,
                                              char **out_json) {
  if (!out_json) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_json = nullptr;
  if (source_len > 0 && !source) {
    return VXCORE_ERR_NULL_POINTER;
  }
  if (!ValidateBuffer(source, source_len)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  try {
    const std::string src = source_len > 0 ? std::string(source, source_len) : std::string();
    const auto draft = vxcore::MomoDocument::ReadTrailingDraft(src);
    const std::string json_str = draft.has_value() ? draft->ToJson().dump() : std::string("null");
    *out_json = vxcore_strdup(json_str.c_str());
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

VXCORE_API VxCoreError vxcore_momo_save_draft(const char *source, size_t source_len,
                                              const char *body, size_t body_len,
                                              const char *created_at, const char *id,
                                              char **out_content) {
  if (!out_content) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_content = nullptr;
  if ((source_len > 0 && !source) || (body_len > 0 && !body)) {
    return VXCORE_ERR_NULL_POINTER;
  }
  if (!ValidateBuffer(source, source_len) || !ValidateBuffer(body, body_len)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  try {
    const std::string src = source_len > 0 ? std::string(source, source_len) : std::string();
    const std::string bdy = body_len > 0 ? std::string(body, body_len) : std::string();
    const std::string ts = created_at ? std::string(created_at) : std::string();
    const std::string item_id = id ? std::string(id) : std::string();
    const std::string result = vxcore::MomoDocument::SaveTrailingDraft(src, bdy, ts, item_id);
    *out_content = vxcore_strdup(result.c_str());
    if (!*out_content) {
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

VXCORE_API VxCoreError vxcore_momo_append_memo(const char *source, size_t source_len,
                                               const char *body, size_t body_len,
                                               const char *created_at, const char *id,
                                               char **out_content) {
  if (!out_content) {
    return VXCORE_ERR_NULL_POINTER;
  }
  *out_content = nullptr;
  if ((source_len > 0 && !source) || (body_len > 0 && !body)) {
    return VXCORE_ERR_NULL_POINTER;
  }
  if (!ValidateBuffer(source, source_len) || !ValidateBuffer(body, body_len)) {
    return VXCORE_ERR_INVALID_PARAM;
  }

  try {
    const std::string src = source_len > 0 ? std::string(source, source_len) : std::string();
    const std::string bdy = body_len > 0 ? std::string(body, body_len) : std::string();
    const std::string ts = created_at ? std::string(created_at) : std::string();
    const std::string item_id = id ? std::string(id) : std::string();
    const std::string result = vxcore::MomoDocument::AppendMemo(src, bdy, ts, item_id);
    *out_content = vxcore_strdup(result.c_str());
    if (!*out_content) {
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
