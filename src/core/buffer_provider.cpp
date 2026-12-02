// Copyright (c) 2025 VNote
#include "buffer_provider.h"

#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <stdexcept>

#include "utils/buffer_read_timing.h"
#include "utils/file_utils.h"

#include "bundled_notebook.h"
#include "external_buffer_provider.h"
#include "notebook.h"
#include "standard_buffer_provider.h"
#include "utils/logger.h"

namespace vxcore {

VxCoreError IBufferProvider::LoadContent(const std::string &full_path,
                                       std::vector<uint8_t> &out_body) {
  return IsEncrypted() ? VXCORE_ERR_UNSUPPORTED : LoadBufferFileContent(full_path, out_body);
}

VxCoreError IBufferProvider::SaveContent(const std::string &full_path,
                                       const std::vector<uint8_t> &body) {
  return IsEncrypted() ? VXCORE_ERR_UNSUPPORTED : SaveBufferFileContent(full_path, body);
}

VxCoreError LoadBufferFileContent(const std::string &full_path, std::vector<uint8_t> &out_body) {
  try {
    using ReadStage = BufferReadTiming::Stage;
    BufferReadTiming::Step step(ReadStage::Path);
    const auto path = PathFromUtf8(full_path);
    step.Next(ReadStage::Exists);
    if (!std::filesystem::exists(path)) return VXCORE_ERR_NOT_FOUND;
    step.Next(ReadStage::Open);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return VXCORE_ERR_IO;
    step.Next(ReadStage::Size);
    const std::streamoff size = file.tellg();
    if (size < 0) return VXCORE_ERR_IO;
    if (static_cast<uintmax_t>(size) > out_body.max_size() ||
        size > std::numeric_limits<std::streamsize>::max())
      return VXCORE_ERR_OUT_OF_MEMORY;
    step.Next(ReadStage::Resize);
    out_body.resize(static_cast<size_t>(size));
    step.Next(ReadStage::Seek);
    file.seekg(0);
    step.Next(ReadStage::Read);
    if (!file || (size > 0 && !file.read(reinterpret_cast<char *>(out_body.data()),
                                         static_cast<std::streamsize>(size)))) {
      out_body.clear();
      return VXCORE_ERR_IO;
    }
    // The stream is destroyed before step, so this includes the implicit close.
    step.Next(ReadStage::Close);
    return VXCORE_OK;
  } catch (const std::bad_alloc &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (const std::length_error &) {
    return VXCORE_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return VXCORE_ERR_IO;
  }
}

std::shared_ptr<IBufferProvider> CreateBufferProvider(Notebook *notebook,
                                                      const std::string &file_path) {
  if (!notebook) {
    VXCORE_LOG_ERROR("Cannot create buffer provider: notebook is null");
    return nullptr;
  }

  try {
    return std::make_shared<StandardBufferProvider>(notebook, file_path);
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Failed to create StandardBufferProvider: %s", e.what());
    return nullptr;
  }
}

std::shared_ptr<IBufferProvider> CreateBufferProviderForExternal(
    const std::string &absolute_file_path) {
  if (absolute_file_path.empty()) {
    VXCORE_LOG_ERROR("Cannot create external buffer provider: path is empty");
    return nullptr;
  }

  try {
    return std::make_shared<ExternalBufferProvider>(absolute_file_path);
  } catch (const std::exception &e) {
    VXCORE_LOG_ERROR("Failed to create ExternalBufferProvider: %s", e.what());
    return nullptr;
  }
}

}  // namespace vxcore
