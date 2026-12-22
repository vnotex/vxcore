#ifndef VXCORE_NOTEBOOK_MANAGER_H
#define VXCORE_NOTEBOOK_MANAGER_H

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "note_links.h"
#include "notebook.h"
#include "vxcore/vxcore.h"

namespace vxcore {

class BufferManager;
class ConfigManager;
class EventManager;

class NotebookManager {
 public:
  NotebookManager(ConfigManager *config_manager, VxCoreNotebookAdmission admission,
                  void *admission_userdata);
  ~NotebookManager();

  void SetEventManager(EventManager *event_manager);

  VxCoreError LoadOpenNotebooks(const char *const *notebook_ids, size_t count);
  VxCoreError AdmitNotebook(const std::string &root_folder) const;
  VxCoreError SetDavUrlNormalizer(VxCoreDavUrlNormalizer normalize) {
    if (!dav_url_normalizer_) dav_url_normalizer_ = normalize;
    return dav_url_normalizer_ == normalize ? VXCORE_OK : VXCORE_ERR_INVALID_STATE;
  }
  VxCoreDavUrlNormalizer DavUrlNormalizer() const { return dav_url_normalizer_; }
  VxCoreError PrepareOfflineWrite(const std::string &notebook_id, std::string source,
                                  std::string target);
  static constexpr size_t kOwnerIdLimit = 128;
  VxCoreError PrepareOwnerMutation(const std::string &id);
  VxCoreError RegisterOwnerNotebook(const std::string &root, const std::string &name,
                                    NotebookType type, bool create, std::string &id, bool &created);
  VxCoreError CheckOwnerClose(const std::string &id);
  VxCoreError CheckTransferState(const std::string &id);

  VxCoreError CreateNotebook(const std::string &root_folder, NotebookType type,
                             const std::string &config_json, std::string &out_notebook_id);

  // A download must acquire a new identity/root binding; ordinary desktop
  // opens retain same-root reopen and session reconciliation semantics.
  VxCoreError OpenNotebook(const std::string &root_folder, std::string &out_notebook_id,
                           const std::string *downloaded_id = nullptr);

  VxCoreError CloseNotebook(const std::string &notebook_id);

  VxCoreError GetNotebookConfig(const std::string &notebook_id, std::string &out_config_json);

  VxCoreError UpdateNotebookConfig(const std::string &notebook_id, const std::string &config_json);

  VxCoreError ListNotebooks(std::string &out_notebooks_json);

  Notebook *GetNotebook(const std::string &notebook_id);

  // Resolve an absolute path to its containing notebook.
  // Returns the notebook ID and relative path within that notebook.
  // Returns VXCORE_ERR_NOT_FOUND if path is not within any open notebook.
  VxCoreError ResolvePathToNotebook(const std::string &absolute_path, std::string &out_notebook_id,
                                    std::string &out_relative_path);

  // Resolve across open notebooks: authoritative bundled inventory and physical raw records.
  // Ambiguous identities and bundled pending/recovery states fail closed.
  VxCoreError ResolveNodeById(const std::string &node_id, std::string &out_notebook_id,
                              std::string &out_relative_path);
  // Note-link inventories and resolution deliberately include bundled notebooks only.
  VxCoreError CollectNodeInventory(std::vector<NoteLinkNode> &out_nodes);
  NoteLinkLocation ResolveNoteLink(const std::string &node_id);
  NoteLinkLocation ResolveNoteLink(const std::string &node_id,
                                   const std::vector<NoteLinkNode> &inventory);
  VxCoreError ResolveNoteLinks(const std::vector<NoteLinkNode> &inventory,
                               std::map<std::string, NoteLinkLocation> &out);
  std::vector<Notebook *> GetOpenBundledNotebooks();
  const std::vector<std::string> &GetTextEncodings() const;
  bool IsMarkdownPath(const std::string &path) const;
  std::string GetFileTypeName(const std::string &path) const;
  VxCoreError RegisterNoteLinkExtractor(const std::string &file_type_name,
                                        VxCoreNoteLinkExtractorFn extractor, void *user_data);
  bool IsLinkTrackableType(const std::string &lower_file_type_name) const;
  bool IsLinkTrackablePath(const std::string &path) const;
  NoteLinkExtractorMap SnapshotNoteLinkExtractors() const;
  VxCoreError ExtractNoteLinks(const std::string &file_type_name, const std::string &utf8,
                               std::vector<NoteLinkSpan> &out) const;
  NoteLinkLocation ResolveNoteLinkFast(const std::string &node_id);
  // T14 of open-notebook-remote-readonly: persist the per-device read-only
  // flag for a notebook into session.json. Updates the matching
  // NotebookRecord.read_only and rewrites session config. No-op if the
  // notebook is unknown. Best-effort -- I/O failures are logged but never
  // propagated (matches the Notebook::SetLastSyncUtc semantics; the
  // runtime flag has already been flipped by SetReadOnly(), so the worst
  // outcome of a write failure is that the next session reverts to the
  // pre-T14 default).
  void RecordNotebookReadOnly(const std::string &notebook_id, bool read_only);

  // Save local trust before publishing it to the live notebook. A failed save
  // leaves both the record and runtime state unchanged, including when read-only.
  VxCoreError SetNotebookTrusted(const std::string &notebook_id, bool trusted);

  // Encryption-only entry points. Lazy state remains null for ordinary use.
  // Existing notebook lifecycle/metadata synchronization remains caller-owned.
  struct EncryptionSetup;
  VxCoreError ReconcileNotebookEncryption(const std::string &notebook_id,
                                          bool confirm_uninitialized);
  VxCoreError PrepareNotebookEncryption(const std::string &notebook_id,
                                        const std::string &source_notebook_id,
                                        const void *password, size_t password_size,
                                        EncryptionSetup *&out_setup);
  VxCoreError CommitNotebookEncryption(EncryptionSetup *setup);
  void FreeEncryptionSetup(EncryptionSetup *setup);
  VxCoreError UnlockNotebookEncryption(const std::string &notebook_id,
                                       const void *password, size_t password_size,
                                       const char *file_path = nullptr);
  // A null path selects explicit legacy-vault unlock; selected notes use their own source.
  // Protected candidates only: reuse an authenticated session MK to unlock this
  // independent NK, with no password/KDF. LOCKED if the vault has no cached MK;
  // AUTH_FAILED on a different password envelope or failed NK authentication.
  VxCoreError UnlockNotebookWithCachedMaster(const std::string &notebook_id,
                                             const char *file_path = nullptr);
  VxCoreError GetEncryptionStatus(const std::string &notebook_id, const char *file_path,
                                  std::string &out_status_json);
  // Caller holds maintenance and notebook IO. Rejects loaded buffers before v1
  // mutation; v2 is a no-op. Keeps an exact NK lease and emits actual saved facts.
  VxCoreError MigrateNoteEncryption(const std::string &notebook_id, const char *file_path,
                                    BufferManager &buffer_manager);
  VxCoreError LockAllEncryption();

  // Private storage consumers retain acquired NK/MK shared_ptr leases for every
  // protected buffer/job/read, including while using a derived DK. An NK lease
  // is also its unlock-generation identity; never cache only a raw Key pointer.
  // Registry mutexes cover only lease/map changes, never KDF, IO or callbacks.
  VxCoreError InstallMasterKey(const EncryptedNote::KeyEnvelope &authenticated_envelope,
                               EncryptedNote::Key &&master_key);
  VxCoreError AcquireMasterKey(const std::string &vault_id,
                              std::shared_ptr<const EncryptedNote::Key> &out_key) const;
  VxCoreError LockMasterKeys();

 private:
  struct EncryptionSession;
  std::shared_ptr<EncryptionSession> GetEncryptionSession(bool create) const;
  VxCoreError RegisterEncryptionOwner(Notebook &notebook, EncryptionSession &session);
  VxCoreError InstallEncryptionKeys(Notebook &notebook, EncryptionSession &session,
                                    const EncryptedNote::KeyEnvelope &envelope,
                                    std::shared_ptr<const EncryptedNote::Key> master_key,
                                    std::shared_ptr<const EncryptedNote::Key> notebook_key,
                                    bool ensure_attributes = false);
  VxCoreError ReserveRoot(const std::string &root_folder) const;
  VxCoreError LoadHeadlessNotebooks(const char *const *notebook_ids, size_t count);
  VxCoreError CheckOwnerBinding(const NotebookRecord &target, const nlohmann::json &session,
                                bool existing) const;
  VxCoreError CheckOwnerState(const Notebook &notebook, bool closing) const;
  VxCoreError CheckMoveReceipts(const std::string &id, const NotebookRecord &peer) const;
  Notebook *FindNotebookByRootFolder(const std::string &root_folder);

  NotebookRecord *FindNotebookRecord(const std::string &id);
  VxCoreError UpdateNotebookRecord(const Notebook &notebook);

  nlohmann::json ToNotebookConfig(const Notebook &notebook) const;

  void DeleteNotebookLocalData(const Notebook &notebook);

  ConfigManager *config_manager_ = nullptr;
  VxCoreNotebookAdmission admission_;
  void *admission_userdata_;
  VxCoreDavUrlNormalizer dav_url_normalizer_ = nullptr;
  EventManager *event_manager_ = nullptr;
  // Atomic shared_ptr access is used only by encryption entry points. The sparse
  // session owns setup tombstones and protected owners, not ordinary notebooks.
  mutable std::shared_ptr<EncryptionSession> encryption_session_;
  std::map<std::string, std::unique_ptr<Notebook>> notebooks_;
  // Admitted but unavailable destinations may hold the only pending move receipt.
  std::vector<NotebookRecord> unavailable_bundles_;
  // For grant-filtered peers, check only the transfer boundary, never journal data.
  std::vector<std::string> excluded_bundle_roots_;
  mutable std::mutex note_link_extractors_mutex_;
  NoteLinkExtractorMap note_link_extractors_;
};

}  // namespace vxcore

#endif
