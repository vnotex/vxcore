#ifndef VXCORE_BUNDLED_NOTEBOOK_H_
#define VXCORE_BUNDLED_NOTEBOOK_H_

#include <atomic>

#include "notebook.h"
#include "vxcore/vxcore.h"

namespace vxcore {

class BundledNotebook : public Notebook {
 public:
  // @root_folder: does not contain any notebook config.
  static VxCoreError Create(const std::string &local_data_folder, const std::string &root_folder,
                            const NotebookConfig *overridden_config,
                            std::unique_ptr<Notebook> &out_notebook);

  // Headless registrations and new downloads must match the on-disk ID
  // before index or recovery access. Ordinary desktop opens may reconcile.
  static VxCoreError Open(const std::string &local_data_folder, const std::string &root_folder,
                          std::unique_ptr<Notebook> &out_notebook,
                          const std::string *headless_id = nullptr,
                          const std::string *downloaded_id = nullptr);

  VxCoreError UpdateConfig(const NotebookConfig &config) override;
  static std::string SerializeConfig(const nlohmann::json &persisted);
  static bool TransferPending(const std::filesystem::path &metadata);
  VxCoreError RebuildCache() override;
  // Caller owns the apply reservation and metadata DB thread; never rewrites config files.
  VxCoreError ReloadAfterSync();
  VxCoreError PendingOfflineSync(std::string &generation, const char *acknowledge,
                                 const std::string &destination,
                                 VxCoreDavUrlNormalizer normalize) const;

  std::string GetRecycleBinPath() const override;
  VxCoreError EmptyRecycleBin() override;
  static VxCoreError CleanupRecycleBinPath(const std::string &recycle_bin_path,
                                           int64_t cutoff_utc_ms, const std::atomic_bool &cancelled,
                                           int *out_removed_count, bool *out_changed);

  static const char *kMetadataFolderName;

 private:
  friend class NotebookManager;
  VxCoreError PrepareOwnerMutation(VxCoreDavUrlNormalizer normalize);
  VxCoreError CheckOwnerState(bool closing) const;
  VxCoreError ValidateIndex();
  // An empty path denotes a structural change, invalidating the entire derived index.
  VxCoreError RecordOfflineWrite(const std::string &path, VxCoreDavUrlNormalizer normalize);
  VxCoreError RefreshOfflineCache(bool &structural);
  VxCoreError CheckOfflineRoute(const std::string &destination,
                                VxCoreDavUrlNormalizer normalize) const;
  std::filesystem::path OfflineCacheDirectory() const;
  std::filesystem::path OfflineSyncPath() const;

  // Only creation and explicit encryption reconciliation may change the marker.
  VxCoreError PersistConfig(const NotebookConfig &config, bool update_encryption_marker);

  BundledNotebook(const std::string &local_data_folder, const std::string &root_folder);

  std::string GetMetadataFolder() const override;
  std::string GetConfigPath() const override;

  VxCoreError LoadConfig();
  VxCoreError InitOnCreation();
};

}  // namespace vxcore

#endif  // VXCORE_BUNDLED_NOTEBOOK_H_
