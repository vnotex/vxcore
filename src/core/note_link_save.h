#ifndef VXCORE_NOTE_LINK_SAVE_H
#define VXCORE_NOTE_LINK_SAVE_H

#include <array>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "vxcore/vxcore_types.h"

namespace vxcore {
class Notebook;
class NotebookManager;

// One authorized ordinary Markdown body/config pair. Prepare and PublishCache
// run on the notebook owner; Execute owns only values and performs disk IO.
// The consumer serializes notebook IO and drains saves before closing/moving it.
class NoteLinkSave {
 public:
  static VxCoreError Prepare(NotebookManager &manager, Notebook &notebook, const std::string &path,
                             const std::string &source_id, const void *body, size_t body_size,
                             const std::string &utf8, const nlohmann::json &draft,
                             const nlohmann::json &expected,
                             std::unique_ptr<NoteLinkSave> &out_save);
  VxCoreError Execute();
  void PublishCache(Notebook &notebook) const;
  bool BodyDurable() const { return body_durable_; }
  bool MetadataDurable() const { return metadata_durable_; }
  bool MatchesBase(const std::array<uint8_t, 32> &hash) const;
  const std::vector<uint8_t> &GetBody() const { return body_; }
  std::vector<uint8_t> TakeBody() { return std::move(body_); }

  // A distinct journal kind in vx_transfer. Validation is read-only so the
  // transfer dispatcher can validate all entries before recovering any entry.
  // Prepared journals require matching live pairs; committed receipts validate
  // only their owned journal/stage and never restore or inspect current sources.
  // Opening retains terminal receipts unchanged, even on writable notebooks;
  // the next authorized save opportunistically cleans them. Conflicting or
  // unreadable journals report NOTE_LINK_RECOVERY_REQUIRED without deletion.
  static VxCoreError ValidateRecovery(Notebook *notebook, const std::filesystem::path &directory,
                                      const nlohmann::json &journal);
  static VxCoreError Recover(Notebook *notebook, const std::filesystem::path &directory,
                             const nlohmann::json &journal);

 private:
  std::string notebook_id_;
  std::string path_;
  std::filesystem::path body_path_, config_path_, directory_;
  std::vector<uint8_t> body_;
  std::string old_body_hash_, old_config_, new_config_;
  nlohmann::json journal_;
  std::string test_fault_;
  bool body_durable_ = false;
  bool metadata_durable_ = false;
};
}  // namespace vxcore

#endif
