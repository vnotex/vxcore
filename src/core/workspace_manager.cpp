#include "workspace_manager.h"

#include <algorithm>
#include <set>

#include "buffer_manager.h"
#include "config_manager.h"
#include "utils/logger.h"
#include "utils/utils.h"

namespace vxcore {

WorkspaceManager::WorkspaceManager(ConfigManager *config_manager, BufferManager *buffer_manager)
    : config_manager_(config_manager), buffer_manager_(buffer_manager) {
  if (!config_manager_->IsHeadless()) LoadWorkspaces();
}

WorkspaceManager::~WorkspaceManager() {
  if (!shutdown_called_) {
    SaveWorkspaces();
  }
}

void WorkspaceManager::LoadWorkspaces() {
  auto &session_config = config_manager_->GetSessionConfig();
  workspaces_.clear();

  // Check if session recovery is disabled
  if (!config_manager_->GetConfig().recover_last_session) {
    session_config.workspaces.clear();
    session_config.current_workspace_id.clear();
    VXCORE_LOG_INFO("Session recovery disabled, skipping workspace restore");
    return;
  }

  for (const auto &record : session_config.workspaces) {
    auto workspace = std::make_unique<WorkspaceConfig>();
    workspace->id = record.id;
    workspace->name = record.name;
    workspace->is_preview = record.is_preview;
    workspace->metadata = record.metadata;
    workspace->buffer_metadata = record.buffer_metadata;

    // Filter buffer_ids to only include IDs that exist in BufferManager
    if (buffer_manager_) {
      for (const auto &buf_id : record.buffer_ids) {
        bool found = (buffer_manager_->GetBuffer(buf_id) != nullptr);
        VXCORE_LOG_DEBUG("LoadWorkspaces: ws='%s' checking buffer '%s': found=%d",
                        record.name.c_str(), buf_id.c_str(), found ? 1 : 0);
        if (found) {
          workspace->buffer_ids.push_back(buf_id);
        } else {
          VXCORE_LOG_WARN("Workspace '%s': skipping missing buffer: %s", record.name.c_str(),
                          buf_id.c_str());
        }
      }
    }

    // Restore current_buffer_id if it exists in the filtered buffer list
    if (!record.current_buffer_id.empty()) {
      auto it = std::find(workspace->buffer_ids.begin(), workspace->buffer_ids.end(),
                          record.current_buffer_id);
      if (it != workspace->buffer_ids.end()) {
        workspace->current_buffer_id = record.current_buffer_id;
      } else if (!workspace->buffer_ids.empty()) {
        workspace->current_buffer_id = workspace->buffer_ids.front();
      }
    }

    size_t loaded_count = workspace->buffer_ids.size();
    size_t original_count = record.buffer_ids.size();
    workspaces_[workspace->id] = std::move(workspace);
    VXCORE_LOG_DEBUG("Loaded workspace: id=%s, name=%s, buffers=%zu (from %zu)", record.id.c_str(),
                     record.name.c_str(), loaded_count, original_count);
  }

  // Restore current_workspace_id if it still exists
  if (!session_config.current_workspace_id.empty() &&
      workspaces_.find(session_config.current_workspace_id) != workspaces_.end()) {
    current_workspace_id_ = session_config.current_workspace_id;
  } else if (!workspaces_.empty()) {
    current_workspace_id_ = workspaces_.begin()->first;
  }

  VXCORE_LOG_INFO("Loaded %zu workspaces, current=%s", workspaces_.size(),
                  current_workspace_id_.c_str());
}

void WorkspaceManager::UpdateSessionWorkspaces() {
  auto &session_config = config_manager_->GetSessionConfig();
  session_config.workspaces.clear();

  for (const auto &pair : workspaces_) {
    WorkspaceRecord record;
    record.id = pair.second->id;
    record.name = pair.second->name;
    record.is_preview = pair.second->is_preview;
    record.buffer_ids = pair.second->buffer_ids;
    record.current_buffer_id = pair.second->current_buffer_id;
    record.metadata = pair.second->metadata;
    record.buffer_metadata = pair.second->buffer_metadata;
    if (buffer_manager_) {
      // Exclude known runtime-only sources from the session copy, not the live workspace.
      // Unknown IDs can have persisted metadata; retain their historical behavior.
      record.buffer_ids.erase(
          std::remove_if(record.buffer_ids.begin(), record.buffer_ids.end(),
                         [this](const auto &id) { return buffer_manager_->IsVirtualBuffer(id); }),
          record.buffer_ids.end());
      if (buffer_manager_->IsVirtualBuffer(record.current_buffer_id)) {
        record.current_buffer_id.clear();
      }
      for (auto it = record.buffer_metadata.begin(); it != record.buffer_metadata.end();) {
        if (buffer_manager_->IsVirtualBuffer(it->first)) it = record.buffer_metadata.erase(it);
        else ++it;
      }
    }
    session_config.workspaces.push_back(record);
  }

  session_config.current_workspace_id = current_workspace_id_;
  VXCORE_LOG_DEBUG("Updated %zu workspace records in session config", workspaces_.size());
}

void WorkspaceManager::SaveWorkspaces() {
  UpdateSessionWorkspaces();
  config_manager_->SaveSessionConfig();
  VXCORE_LOG_DEBUG("Saved %zu workspaces to session", workspaces_.size());
}

std::string WorkspaceManager::CreateWorkspace(const std::string &name, bool is_preview) {
  auto workspace = std::make_unique<WorkspaceConfig>();
  workspace->id = GenerateUUID();
  workspace->name = name;
  workspace->is_preview = is_preview;
  workspace->metadata = nlohmann::json::object();

  std::string id = workspace->id;
  workspaces_[id] = std::move(workspace);

  VXCORE_LOG_INFO("Created workspace: id=%s, name=%s", id.c_str(), name.c_str());
  return id;
}

bool WorkspaceManager::DeleteWorkspace(const std::string &id) {
  auto it = workspaces_.find(id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot delete non-existent workspace: id=%s", id.c_str());
    return false;
  }

  workspaces_.erase(it);

  // If deleting current workspace, switch to another
  if (current_workspace_id_ == id) {
    if (!workspaces_.empty()) {
      current_workspace_id_ = workspaces_.begin()->first;
    } else {
      current_workspace_id_.clear();
    }
  }

  VXCORE_LOG_INFO("Deleted workspace: id=%s", id.c_str());
  return true;
}

WorkspaceConfig *WorkspaceManager::GetWorkspace(const std::string &id) {
  auto it = workspaces_.find(id);
  if (it == workspaces_.end()) {
    return nullptr;
  }
  return it->second.get();
}

std::vector<WorkspaceConfig> WorkspaceManager::ListWorkspaces() {
  std::vector<WorkspaceConfig> result;
  result.reserve(workspaces_.size());

  for (const auto &pair : workspaces_) {
    result.push_back(*pair.second);
  }

  return result;
}

bool WorkspaceManager::RenameWorkspace(const std::string &id, const std::string &name) {
  auto it = workspaces_.find(id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot rename non-existent workspace: id=%s", id.c_str());
    return false;
  }

  it->second->name = name;
  VXCORE_LOG_INFO("Renamed workspace: id=%s, new_name=%s", id.c_str(), name.c_str());
  return true;
}

std::string WorkspaceManager::GetCurrentWorkspaceId() const { return current_workspace_id_; }

bool WorkspaceManager::SetCurrentWorkspaceId(const std::string &id) {
  if (workspaces_.find(id) == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot set current workspace to non-existent id: %s", id.c_str());
    return false;
  }

  current_workspace_id_ = id;
  VXCORE_LOG_INFO("Set current workspace: id=%s", id.c_str());
  return true;
}

bool WorkspaceManager::AddBufferToWorkspace(const std::string &ws_id, const std::string &buf_id) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot add buffer to non-existent workspace: ws_id=%s", ws_id.c_str());
    return false;
  }

  auto &buffer_ids = it->second->buffer_ids;
  // Check if buffer already in workspace
  if (std::find(buffer_ids.begin(), buffer_ids.end(), buf_id) != buffer_ids.end()) {
    VXCORE_LOG_DEBUG("Buffer already in workspace: ws_id=%s, buf_id=%s", ws_id.c_str(),
                     buf_id.c_str());
    return true;
  }

  buffer_ids.push_back(buf_id);
  VXCORE_LOG_INFO("Added buffer to workspace: ws_id=%s, buf_id=%s", ws_id.c_str(), buf_id.c_str());
  return true;
}

bool WorkspaceManager::RemoveBufferFromWorkspace(const std::string &ws_id,
                                                 const std::string &buf_id) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot remove buffer from non-existent workspace: ws_id=%s", ws_id.c_str());
    return false;
  }

  auto &buffer_ids = it->second->buffer_ids;
  auto buf_it = std::find(buffer_ids.begin(), buffer_ids.end(), buf_id);
  if (buf_it == buffer_ids.end()) {
    VXCORE_LOG_DEBUG("Buffer not in workspace: ws_id=%s, buf_id=%s", ws_id.c_str(), buf_id.c_str());
    return false;
  }

  buffer_ids.erase(buf_it);

  // Clean up per-buffer metadata for the removed buffer.
  it->second->buffer_metadata.erase(buf_id);

  // If removing current buffer, clear current buffer
  if (it->second->current_buffer_id == buf_id) {
    it->second->current_buffer_id.clear();
  }

  VXCORE_LOG_INFO("Removed buffer from workspace: ws_id=%s, buf_id=%s", ws_id.c_str(),
                  buf_id.c_str());

  // Auto-close orphaned buffer (not in any workspace).
  // Core-layer CloseBuffer does not persist to disk; the API-layer
  // PersistSession() call after this method returns captures both
  // the removal and the auto-close atomically.
  if (!IsBufferInAnyWorkspace(buf_id) && buffer_manager_) {
    VXCORE_LOG_INFO("Buffer orphaned, auto-closing: buf_id=%s", buf_id.c_str());
    if (!buffer_manager_->CloseBuffer(buf_id)) {
      VXCORE_LOG_WARN("Auto-close failed for orphaned buffer: buf_id=%s", buf_id.c_str());
    }
  }

  return true;
}

bool WorkspaceManager::IsBufferInAnyWorkspace(const std::string &buf_id) const {
  for (const auto &pair : workspaces_) {
    const auto &ids = pair.second->buffer_ids;
    if (std::find(ids.begin(), ids.end(), buf_id) != ids.end()) {
      return true;
    }
  }
  return false;
}

bool WorkspaceManager::SetCurrentBufferInWorkspace(const std::string &ws_id,
                                                   const std::string &buf_id) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot set current buffer in non-existent workspace: ws_id=%s", ws_id.c_str());
    return false;
  }

  // Note: We don't validate buf_id exists - BufferManager responsibility
  // We also don't check if buf_id is in buffer_ids - it might be added later

  it->second->current_buffer_id = buf_id;
  VXCORE_LOG_DEBUG("Set current buffer in workspace: ws_id=%s, buf_id=%s", ws_id.c_str(),
                  buf_id.c_str());
  return true;
}

bool WorkspaceManager::SetBufferOrder(const std::string &ws_id,
                                      const std::vector<std::string> &buffer_ids) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot set buffer order in non-existent workspace: ws_id=%s", ws_id.c_str());
    return false;
  }

  // Build a set of existing buffers for quick lookup.
  auto &existing = it->second->buffer_ids;
  std::set<std::string> existing_set(existing.begin(), existing.end());

  VXCORE_LOG_INFO("SetBufferOrder: ws_id=%s, requested=%zu, existing=%zu", ws_id.c_str(),
                  buffer_ids.size(), existing.size());
  for (size_t i = 0; i < existing.size(); ++i) {
    VXCORE_LOG_INFO("  existing[%zu]=%s", i, existing[i].c_str());
  }
  for (size_t i = 0; i < buffer_ids.size(); ++i) {
    VXCORE_LOG_INFO("  requested[%zu]=%s", i, buffer_ids[i].c_str());
  }

  // Accept only IDs that are already in the workspace, in the new order.
  std::vector<std::string> new_order;
  new_order.reserve(buffer_ids.size());
  std::set<std::string> seen;
  for (const auto &id : buffer_ids) {
    if (existing_set.count(id) && !seen.count(id)) {
      new_order.push_back(id);
      seen.insert(id);
    }
  }

  // Append any existing buffers that were not in the new order (defensive).
  for (const auto &id : existing) {
    if (!seen.count(id)) {
      new_order.push_back(id);
    }
  }

  existing = std::move(new_order);
  VXCORE_LOG_INFO("Set buffer order in workspace: ws_id=%s, count=%zu", ws_id.c_str(),
                  existing.size());
  for (size_t i = 0; i < existing.size(); ++i) {
    VXCORE_LOG_INFO("  result[%zu]=%s", i, existing[i].c_str());
  }
  return true;
}

bool WorkspaceManager::SetWorkspaceMetadata(const std::string &ws_id,
                                            const nlohmann::json &metadata) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot set metadata on non-existent workspace: ws_id=%s", ws_id.c_str());
    return false;
  }

  it->second->metadata = metadata;
  VXCORE_LOG_INFO("Set metadata on workspace: ws_id=%s", ws_id.c_str());
  return true;
}

nlohmann::json WorkspaceManager::GetBufferMetadata(const std::string &ws_id,
                                                    const std::string &buf_id) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot get buffer metadata from non-existent workspace: ws_id=%s",
                    ws_id.c_str());
    return nlohmann::json::object();
  }

  auto bm_it = it->second->buffer_metadata.find(buf_id);
  if (bm_it == it->second->buffer_metadata.end()) {
    return nlohmann::json::object();
  }
  return bm_it->second;
}

bool WorkspaceManager::SetBufferMetadata(const std::string &ws_id, const std::string &buf_id,
                                          const nlohmann::json &metadata) {
  auto it = workspaces_.find(ws_id);
  if (it == workspaces_.end()) {
    VXCORE_LOG_WARN("Cannot set buffer metadata on non-existent workspace: ws_id=%s",
                    ws_id.c_str());
    return false;
  }

  it->second->buffer_metadata[buf_id] = metadata;
  VXCORE_LOG_INFO("Set buffer metadata: ws_id=%s, buf_id=%s", ws_id.c_str(), buf_id.c_str());
  return true;
}

}  // namespace vxcore
