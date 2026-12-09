#include "webdav_sync_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <limits>
#include <optional>
#include <set>
#include <utility>

#include "core/encryptednote.h"
#include "core/notebook.h"
#include "sync/credential_provider.h"
#include "sync/sync_json_keys.h"
#include "utils/file_utils.h"
#include "vxcore/notebook_json_keys.h"
#include "webdav_state.h"
#include "webdav_transport.h"

namespace vxcore {
namespace fs = std::filesystem;
using namespace webdav;
namespace {

const char *Diagnostic(VxCoreError error) {
  switch (error) {
    case VXCORE_OK:
      return "";
    case VXCORE_ERR_CANCELLED:
      return "WebDAV synchronization was cancelled. Recovery data has been retained.";
    case VXCORE_ERR_SYNC_AUTH_FAILED:
      return "WebDAV authentication failed. Check the username and password or app password.";
    case VXCORE_ERR_PERMISSION_DENIED:
      return "The WebDAV account does not have permission for this operation.";
    case VXCORE_ERR_NOT_FOUND:
      return "The dedicated WebDAV notebook collection was not found.";
    case VXCORE_ERR_UNSUPPORTED:
      return "WebDAV requires safe paths, strong ETags and conditional file operations. Check the "
             "server and notebook configuration.";
    case VXCORE_ERR_SYNC_NETWORK:
      return "The WebDAV request failed. Check the connection and trusted TLS certificate, then "
             "retry.";
    case VXCORE_ERR_SYNC_CONFLICT:
      return "WebDAV found conflicting changes. Both revisions have been retained for resolution.";
    case VXCORE_ERR_SYNC_IN_PROGRESS:
      return "The notebook changed or is busy. Retry synchronization when current work finishes.";
    case VXCORE_ERR_IO:
      return "WebDAV could not safely read or publish local recovery data. Check storage and "
             "permissions.";
    case VXCORE_ERR_ENCRYPTION_FORMAT:
      return "The synchronized encryption envelope is invalid. The current revision was preserved.";
    case VXCORE_ERR_INVALID_PARAM:
      return "The WebDAV settings or path are invalid.";
    default:
      return "WebDAV notebook identity, metadata or recovery state is invalid. Existing content "
             "was preserved.";
  }
}

bool IsLocalAction(const Operation &op) {
  return op.action == "upsertLocal" || op.action == "deleteLocal" || op.action == "mkdirLocal" ||
         op.action == "removeLocalCollection";
}
bool IsRemoteAction(const Operation &op) { return !IsLocalAction(op); }

Version BaselineVersion(const Version &version) {
  // A baseline is a durable comparison fact, not an owner of operation snapshots.
  // Keeping a snapshot name here would reuse a removed payload on the next round.
  Version baseline;
  baseline.kind = version.kind;
  baseline.sha256 = version.sha256;
  baseline.etag = version.etag;
  return baseline;
}

int Rank(const Operation &op) {
  if (op.action == "mkdirLocal" || op.action == "mkdirRemote") return 0;
  if (op.action == "deleteLocal" || op.action == "deleteRemote" ||
      op.action == "removeLocalCollection")
    return 4;
  if (op.path == kConfigPath) return 3;
  return IsMetadata(op.path) ? 2 : 1;
}
void SortOperations(std::vector<Operation> &operations) {
  std::stable_sort(operations.begin(), operations.end(),
                   [](const Operation &a, const Operation &b) {
                     const auto ra = Rank(a), rb = Rank(b);
                     if (ra != rb) return ra < rb;
                     if (ra == 4) return a.path.size() > b.path.size();
                     if (ra == 0) return a.path.size() < b.path.size();
                     return a.path < b.path;
                   });
}

bool Protected(const std::string &path, const std::vector<std::string> &protected_paths) {
  for (const auto &p : protected_paths)
    if (path == p || path.compare(0, p.size() + 1, p + "/") == 0 ||
        p.compare(0, path.size() + 1, path + "/") == 0)
      return true;
  return false;
}

std::string UsernameHash(const SyncCredentials &creds) {
  if (!creds.extra.is_object()) return HashBytes("");
  auto it = creds.extra.find(kJsonKeyUsername);
  Require(it == creds.extra.end() || it->is_string(), VXCORE_ERR_INVALID_PARAM);
  return HashBytes(it == creds.extra.end() ? "" : it->get<std::string>());
}

bool HasCredentials(const SyncCredentials &creds) {
  return creds.extra.is_object() && creds.extra.contains(kJsonKeyUsername) &&
         creds.extra.at(kJsonKeyUsername).is_string() &&
         !creds.extra.at(kJsonKeyUsername).get_ref<const std::string &>().empty() &&
         creds.extra.contains(kJsonKeyPassword) && creds.extra.at(kJsonKeyPassword).is_string() &&
         !creds.extra.at(kJsonKeyPassword).get_ref<const std::string &>().empty();
}

}  // namespace

struct WebDavSyncBackend::Impl {
  explicit Impl(const SyncConfig &cfg, std::shared_ptr<ICredentialProvider> creds)
      : config(cfg), provider(std::move(creds)) {}

  SyncConfig config;
  std::shared_ptr<ICredentialProvider> provider;
  std::shared_ptr<ICredentialProvider> active_provider;
  SyncCancellationPtr cancellation;
  mutable std::mutex mutex;
  std::atomic<bool> busy{false};
  std::atomic<bool> initialized{false};
  std::vector<SyncFileInfo> status;
  std::vector<SyncConflictInfo> public_conflicts;
  std::string last_error;
  State state;
  State candidate_baseline;
  SyncConfig candidate_config;
  std::shared_ptr<ICredentialProvider> candidate_provider;
  std::string candidate_baseline_hash;
  std::string candidate_operation_id;
  bool candidate_validated = false;
  bool candidate_bootstrap = false;
  std::atomic<bool> candidate_cleanup_required{false};
  std::atomic<bool> candidate_committed{false};
  Tree local;
  Tree remote;
  Tree common;
  bool prepared = false;
  bool exchanged = false;
  bool bootstrap = false;
  std::string verified_username;
  SyncProgressCallback callback;
  void *userdata = nullptr;
  SyncCancellationPtr token;

  template <typename Function>
  VxCoreError Run(Function function, bool check_cancelled = true) {
    if (busy.exchange(true)) return VXCORE_ERR_SYNC_IN_PROGRESS;
    struct Release {
      std::atomic<bool> &flag;
      ~Release() { flag.store(false); }
    } release{busy};
    VxCoreError result = VXCORE_OK;
    const auto capture = [&](const auto &action) {
      VxCoreError error = VXCORE_OK;
      try {
        action();
      } catch (const Failure &failure) {
        error = failure.error;
      } catch (const fs::filesystem_error &) {
        error = VXCORE_ERR_IO;
      } catch (const std::bad_alloc &) {
        error = VXCORE_ERR_OUT_OF_MEMORY;
      } catch (const std::exception &) {
        error = VXCORE_ERR_INVALID_STATE;
      } catch (...) {
        error = VXCORE_ERR_UNKNOWN;
      }
      // Reporting must not replace an earlier operation error.
      if (result == VXCORE_OK) result = error;
    };
    capture([&] {
      {
        std::lock_guard<std::mutex> lock(mutex);
        last_error.clear();
        token = cancellation;
      }
      state.cancellation = token;
      if (check_cancelled) CheckCancelled(token);
      function();
    });
    capture([&] { PublishConflicts(); });
    capture([&] {
      std::lock_guard<std::mutex> lock(mutex);
      if (last_error.empty()) last_error = Diagnostic(result);
    });
    token.reset();
    state.cancellation.reset();
    active_provider.reset();
    return result;
  }

  void Progress(SyncState phase, const char *message, float percent) {
    if (callback) callback(SyncProgress{message, percent, phase}, userdata);
  }
  void PublishConflicts() {
    std::vector<SyncConflictInfo> snapshot;
    for (const auto &entry : state.conflicts) {
      const auto &c = entry.second;
      snapshot.push_back({entry.first, c.local.modified_utc, c.remote.modified_utc,
                          c.local.binary || c.remote.binary, c.can_keep_both});
    }
    std::lock_guard<std::mutex> lock(mutex);
    public_conflicts.swap(snapshot);
  }
  void Collision() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      last_error = "A file and folder use the same path. Rename one of them, then sync again.";
    }
    throw Failure{VXCORE_ERR_UNSUPPORTED};
  }

  std::unique_ptr<WebDavTransport> Session(std::string &username, bool writable) {
    std::shared_ptr<ICredentialProvider> snapshot;
    {
      std::lock_guard<std::mutex> lock(mutex);
      snapshot = provider;
    }
    return Session(config, snapshot, username, writable);
  }

  std::unique_ptr<WebDavTransport> Session(const SyncConfig &cfg,
                                         const std::shared_ptr<ICredentialProvider> &snapshot,
                                         std::string &username, bool writable) {
    Require(snapshot != nullptr, VXCORE_ERR_INVALID_PARAM);
    active_provider = snapshot;
    SyncCredentials credentials;
    snapshot->GetCredentials(cfg.remote_url, "", &credentials);
    Require(!writable || HasCredentials(credentials), VXCORE_ERR_SYNC_AUTH_FAILED);
    username = UsernameHash(credentials);
    auto transport = std::make_unique<WebDavTransport>(cfg.remote_url, credentials, token,
                                                       cfg.tls_policy);
    const auto error = transport->Initialize();
    if (error != VXCORE_OK) {
      std::lock_guard<std::mutex> lock(mutex);
      last_error = transport->LastError();
      Check(error);
    }
    transport->SetProgressCallback([this](uint64_t bytes, uint64_t total) {
      Progress(SyncState::kFetching, "Transferring WebDAV bytes",
               total ? static_cast<float>(100.0 * static_cast<double>(bytes) / total) : 0.0f);
    });
    return transport;
  }

  Version Download(WebDavTransport &transport, const WebDavResource &resource, State &storage,
                   std::optional<uint64_t> max_bytes = std::nullopt) {
    Require(resource.kind == WebDavResourceKind::kFile);
    Version version;
    version.kind = "file";
    version.etag = resource.etag;
    version.modified_utc = resource.modified_utc;
    version.snapshot = storage.AllocateSnapshot();
    Check(transport.Download(resource.path, resource.etag, storage.directory, version.snapshot,
                             max_bytes, std::nullopt, FileAccess::kPrivate));
    version.sha256 = transport.LastResponse().sha256;
    version.raw_sha256 = version.sha256;
    storage.VerifySnapshot(version.snapshot, version.sha256);
    if (!IsScratch(resource.path)) {
      ValidateMetadata(resource.path, storage.Resolve(version.snapshot), storage.notebook_id,
                       nullptr, FileAccess::kPrivate);
      if (resource.path == kConfigPath) {
        const auto projected =
            ProjectConfig(NotebookJson(storage.Resolve(version.snapshot), storage.notebook_id,
                                       FileAccess::kPrivate));
        Require(!max_bytes || projected.size() <= *max_bytes);
        const auto original = version.snapshot;
        version.sha256 = HashBytes(projected);
        version.snapshot = storage.SnapshotBytes(projected);
        storage.RemoveSnapshot(original);
      }
    }
    const auto snapshot = storage.Resolve(version.snapshot);
    const NativePathArgument native(snapshot, FileAccess::kPrivate);
    std::ifstream input(native.c_str(), std::ios::binary);
    Require(input.good(), VXCORE_ERR_IO);
    char sample[8192];
    input.read(sample, sizeof(sample));
    version.binary = IsEncrypted(resource.path) ||
                     std::find(sample, sample + input.gcount(), '\0') != sample + input.gcount();
    return version;
  }

  Version Inspect(WebDavTransport &transport, const std::string &path, bool body = true,
                  State *storage = nullptr, std::optional<uint64_t> max_bytes = std::nullopt) {
    WebDavResource resource;
    const auto result = transport.Stat(path, resource);
    if (result == VXCORE_ERR_NOT_FOUND) return {};
    Check(result);
    if (resource.kind == WebDavResourceKind::kCollection) {
      Version v;
      v.kind = "collection";
      return v;
    }
    if (body) return Download(transport, resource, storage ? *storage : state, max_bytes);
    Version v;
    v.kind = "file";
    v.etag = resource.etag;
    v.modified_utc = resource.modified_utc;
    return v;
  }

  void ListRemote(WebDavTransport &transport, bool reuse_hashes) {
    std::vector<WebDavResource> resources;
    Check(transport.List(resources));
    Tree next;
    for (const auto &resource : resources) {
      CheckCancelled(token);
      if (resource.path.empty() || IsScratch(resource.path) || IsExcluded(resource.path, config))
        continue;
      fs::path checked;
      Check(WebDavTransport::ResolveLocalPath(state.root, resource.path, checked));
      Version v;
      if (resource.kind == WebDavResourceKind::kCollection)
        v.kind = "collection";
      else {
        const auto base = Lookup(state.entries, resource.path);
        if (reuse_hashes && resource.path != kConfigPath && base.kind == "file" &&
            base.etag == resource.etag) {
          v = base;
          v.modified_utc = resource.modified_utc;
        } else
          v = Download(transport, resource, state);
      }
      next.emplace(resource.path, std::move(v));
    }
    remote.swap(next);
  }

  void EnsureRemoteSnapshot(WebDavTransport &transport, const std::string &path) {
    auto it = remote.find(path);
    if (it == remote.end() || it->second.kind != "file" || !it->second.snapshot.empty()) return;
    const auto expected = it->second;
    auto actual = Inspect(transport, path);
    Require(actual.kind == "file" && actual.etag == expected.etag && Same(actual, expected),
            VXCORE_ERR_SYNC_CONFLICT);
    it->second = std::move(actual);
  }

  // A non-empty collection without vx_notebook/config.json is only adoptable
  // when the caller explicitly opted in and there is no trace of a previous
  // VNote setup. Return an empty string when takeover is safe, otherwise a
  // message that tells the user what to do instead.
  std::string TakeoverRejection(const std::vector<WebDavResource> &resources,
                                const State &baseline, bool takeover_remote_content) const {
    if (!takeover_remote_content)
      return "WebDAV collection is not empty and is not managed by VNote. Use an empty "
             "collection, open an existing VNote notebook, or opt in to taking over the "
             "existing remote content.";
    if (!baseline.entries.empty())
      return "WebDAV takeover requires a notebook without an existing sync baseline.";
    for (const auto &r : resources) {
      if (r.path.empty()) continue;
      if (IsScratch(r.path))
        return "WebDAV collection contains leftover synchronization scratch files; takeover "
               "was refused.";
      if (r.path == "vx_notebook" || r.path.rfind("vx_notebook/", 0) == 0)
        return "WebDAV collection contains VNote metadata without a valid "
               "vx_notebook/config.json; takeover was refused.";
      if (r.path == "state.json" || r.path == "pending.json" || r.path == "retirement.json")
        return "WebDAV collection contains VNote sync state; takeover was refused.";
    }
    return {};
  }

  void RejectWithMessage(const std::string &message) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      last_error = message;
    }
    throw Failure{VXCORE_ERR_INVALID_STATE};
  }

  // During takeover only VNote's own metadata may pre-exist locally. Any
  // other local payload would make the download direction ambiguous.
  bool LocalRootHasOnlyMetadata(const fs::path &root) const {
    std::error_code ec;
    fs::directory_iterator it(root, ec);
    if (ec) return false;
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
      if (ec) return false;
      const auto relative = PathToGenericUtf8(it->path().lexically_relative(root));
      if (relative == "vx_notebook") continue;
      return false;
    }
    return !ec;
  }

  bool VerifyIdentity(WebDavTransport &transport, bool allow_empty, const State &baseline,
                      State &storage, bool takeover_remote_content = false,
                      std::optional<uint64_t> max_bytes = std::nullopt) {
    std::vector<WebDavResource> resources;
    Check(transport.List(resources));
    const WebDavResource *identity = nullptr;
    bool ordinary = false;
    for (const auto &r : resources) {
      if (r.path.empty() || IsScratch(r.path)) continue;
      ordinary = true;
      if (r.path == kConfigPath && r.kind == WebDavResourceKind::kFile) identity = &r;
    }
    if (!identity) {
      // A previous config-first bootstrap may have created only its required parent.
      bool own_parent_only =
          std::any_of(baseline.operations.begin(), baseline.operations.end(),
                      [](const Operation &op) {
                        return op.path == "vx_notebook" && op.action == "mkdirRemote" &&
                               op.expected_remote_kind == "absent";
                      }) &&
          std::any_of(baseline.operations.begin(), baseline.operations.end(), [](const Operation &op) {
            return op.path == kConfigPath && op.action == "upsertRemote" &&
                   op.expected_remote_kind == "absent";
          });
      for (const auto &r : resources)
        if (!r.path.empty() && !IsScratch(r.path) &&
            !(r.path == "vx_notebook" && r.kind == WebDavResourceKind::kCollection))
          own_parent_only = false;
      // Check takeover safety before the empty fast path: a collection that
      // only holds leftover scratch files or partial VNote metadata is not a
      // valid import source even though it has no ordinary resources.
      if (takeover_remote_content && baseline.entries.empty()) {
        const auto rejection = TakeoverRejection(resources, baseline, takeover_remote_content);
        if (!rejection.empty()) RejectWithMessage(rejection);
      }
      if (allow_empty && baseline.entries.empty() && (!ordinary || own_parent_only))
        return true;
      if (allow_empty) {
        const auto rejection = TakeoverRejection(resources, baseline, takeover_remote_content);
        if (rejection.empty()) return true;
        RejectWithMessage(rejection);
      }
      throw Failure{VXCORE_ERR_INVALID_STATE};
    }
    auto downloaded = Download(transport, *identity, storage, max_bytes);
    storage.RemoveSnapshot(downloaded.snapshot);
    return false;
  }

  void VerifyIdentity(WebDavTransport &transport, bool allow_empty) {
    bootstrap = VerifyIdentity(transport, allow_empty, state, state, config.takeover_remote_content);
  }

  void ProbeCleanup(WebDavTransport &transport, State &probe) {
    for (const auto &op : probe.operations) {
      Require(IsScratch(op.path) && op.path.find('/') == std::string::npos);
      uint64_t max_bytes = 0;
      for (const auto &known : probe.operations)
        for (const auto &snapshot : {known.source_snapshot, known.previous_snapshot})
          if (!snapshot.empty())
            max_bytes = std::max(max_bytes, private_io::FileSize(probe.Resolve(snapshot)));
      auto actual = Inspect(transport, op.path, true, &probe, max_bytes);
      if (actual.kind == "absent") continue;
      Require(actual.kind == "file", VXCORE_ERR_UNSUPPORTED);
      bool owned = false;
      for (const auto &known : probe.operations)
        if (actual.sha256 == known.new_sha256 ||
            (!known.old_sha256.empty() && actual.sha256 == known.old_sha256))
          owned = true;
      Require(owned, VXCORE_ERR_INVALID_STATE);
      Check(transport.RemoveFile(op.path, actual.etag));
      Require(Inspect(transport, op.path, false, &probe).kind == "absent", VXCORE_ERR_UNSUPPORTED);
      probe.RemoveSnapshot(actual.snapshot);
    }
    const auto completed = probe.operations;
    probe.ClearPending();
    probe.RemoveUnreferencedSnapshots(completed);
    probe.CleanupTransient();
  }

  void Probe(WebDavTransport &transport, const char *&step) {
    step = "recovering previous capability probe files";
    State probe;
    probe.cancellation = token;
    probe.Open(state.root, state.notebook_id, state.remote_url, state.username_hash,
               std::string(kPrivatePath) + "/probe");
    if (!probe.operations.empty()) ProbeCleanup(transport, probe);
    probe.RotateUsername(state.username_hash);
    probe.Save();
    Probe(transport, probe, step);
  }

  void Probe(WebDavTransport &transport, State &probe, const char *&step) {
    const auto a = std::string(kScratchPrefix) + NewId();
    const auto b = std::string(kScratchPrefix) + NewId();
    const auto c = std::string(kScratchPrefix) + NewId();
    const auto bytes_a = NewId() + NewId();
    const auto bytes_b = NewId() + NewId();
    Operation first;
    first.path = a;
    first.action = "upsertRemote";
    first.new_sha256 = HashBytes(bytes_a);
    first.source_snapshot = probe.SnapshotBytes(bytes_a);
    Operation second;
    second.path = b;
    second.action = "upsertRemote";
    second.new_sha256 = HashBytes(bytes_b);
    second.source_snapshot = probe.SnapshotBytes(bytes_b);
    Operation third = first;
    third.path = c;
    probe.operations = {first, second, third};
    probe.SavePending();
    try {
      step = "creating capability probe files (PUT with If-None-Match: *)";
      Check(transport.Upload(a, probe.directory, first.source_snapshot, "", FileAccess::kPrivate));
      Check(transport.Upload(b, probe.directory, second.source_snapshot, "", FileAccess::kPrivate));
      step = "reading back capability probe files (PROPFIND/GET)";
      auto av = Inspect(transport, a, true, &probe);
      auto bv = Inspect(transport, b, true, &probe);
      step = "verifying capability probe file contents";
      Require(av.sha256 == first.new_sha256 && bv.sha256 == second.new_sha256,
              VXCORE_ERR_UNSUPPORTED);
      probe.operations[0].stage = "remoteConfirmed";
      probe.operations[1].stage = "remoteConfirmed";
      probe.SavePending();
      auto reject = [&](VxCoreError result) {
        if (result == VXCORE_ERR_SYNC_CONFLICT && transport.LastResponse().http_status == 412)
          return;
        std::string detail = "The server must reject this request with HTTP 412";
        const auto status = transport.LastResponse().http_status;
        detail += status ? "; last response was HTTP " + std::to_string(status) + "."
                         : "; no HTTP response was received.";
        if (!transport.LastError().empty()) detail += " " + transport.LastError();
        {
          std::lock_guard<std::mutex> lock(mutex);
          last_error = std::move(detail);
        }
        throw Failure{VXCORE_ERR_UNSUPPORTED};
      };
      step = "checking create-if-absent protection (PUT with If-None-Match: *)";
      reject(transport.Upload(a, probe.directory, second.source_snapshot, "", FileAccess::kPrivate));
      step = "checking destination ETag protection (MOVE with tagged If)";
      reject(transport.Move(a, av.etag, b, "\"vnote-invalid-" + NewId() + "\""));
      Require(Inspect(transport, a, true, &probe).sha256 == av.sha256 &&
                  Inspect(transport, b, true, &probe).sha256 == bv.sha256,
              VXCORE_ERR_UNSUPPORTED);
      step = "checking no-overwrite protection (MOVE with Overwrite: F)";
      reject(transport.Move(a, av.etag, b, ""));
      Require(Inspect(transport, a, true, &probe).sha256 == av.sha256 &&
                  Inspect(transport, b, true, &probe).sha256 == bv.sha256,
              VXCORE_ERR_UNSUPPORTED);
      // All possible destinations and complete payloads were journaled before either MOVE.
      probe.operations[1].previous_snapshot = second.source_snapshot;
      probe.operations[1].old_sha256 = second.new_sha256;
      probe.operations[1].source_snapshot = first.source_snapshot;
      probe.operations[1].new_sha256 = first.new_sha256;
      probe.SavePending();
      step = "replacing a capability probe file (MOVE with matching ETags)";
      Check(transport.Move(a, av.etag, b, bv.etag));
      bv = Inspect(transport, b, true, &probe);
      Require(bv.sha256 == av.sha256 && Inspect(transport, a, false, &probe).kind == "absent",
              VXCORE_ERR_UNSUPPORTED);
      step = "checking deletion protection (DELETE with If-Match)";
      reject(transport.RemoveFile(b, "\"vnote-invalid-" + NewId() + "\""));
      Require(Inspect(transport, b, true, &probe).sha256 == av.sha256, VXCORE_ERR_UNSUPPORTED);
      step = "moving a capability probe file (MOVE with Overwrite: F)";
      Check(transport.Move(b, bv.etag, c, ""));
      auto cv = Inspect(transport, c, true, &probe);
      Require(cv.sha256 == av.sha256 && Inspect(transport, b, false, &probe).kind == "absent",
              VXCORE_ERR_UNSUPPORTED);
      step = "removing capability probe files (DELETE with If-Match)";
      ProbeCleanup(transport, probe);
    } catch (...) {
      // A cancelled or broken connection is not a reason to send more mutations. Its
      // owned probe journal remains recoverable by the next explicit Initialize.
      throw;
    }
  }

  void Initialize(const std::string &root, const SyncConfig &cfg) {
    initialized.store(false);
    prepared = false;
    exchanged = false;
    local.clear();
    remote.clear();
    common.clear();
    state = State{};
    state.cancellation = token;
    {
      std::lock_guard<std::mutex> lock(mutex);
      status.clear();
      public_conflicts.clear();
    }
    config = cfg;
    Require(config.backend == "webdav", VXCORE_ERR_INVALID_PARAM);
    const char *step = "validating local notebook paths";
    std::unique_ptr<WebDavTransport> transport;
    try {
      const auto root_path = fs::absolute(PathFromUtf8(root));
      Require(fs::is_directory(root_path) &&
                  CheckReparsePoint(PathToUtf8(root_path)) == ReparseState::kNo,
              VXCORE_ERR_UNSUPPORTED);
      fs::path config_file;
      Check(WebDavTransport::ResolveLocalPath(root_path, kConfigPath, config_file));
      const auto notebook = NotebookJson(config_file);
      if (config.takeover_remote_content && !LocalRootHasOnlyMetadata(root_path))
        RejectWithMessage("WebDAV takeover requires an empty local notebook root; move your "
                          "local notes away before importing the remote collection.");
      std::string username;
      step = "initializing the HTTP transport";
      transport = Session(username, true);
      step = "opening local sync state";
      state.Open(root_path, notebook.at(kJsonKeyId).get<std::string>(), transport->CanonicalRoot(),
                 username);
      step = "reading remote notebook identity (PROPFIND/GET)";
      VerifyIdentity(*transport, true);
      step = "saving local sync state";
      if (!state.existed) state.Save();
      if (state.operations.empty()) state.RotateUsername(username);
      // Existing recovery is bound to its original authenticated account until it completes.
      Probe(*transport, step);
      initialized.store(true);
    } catch (const Failure &failure) {
      std::lock_guard<std::mutex> lock(mutex);
      if (last_error.empty()) {
        last_error = transport ? transport->LastError() : std::string();
        if (last_error.empty()) last_error = Diagnostic(failure.error);
      }
      last_error = std::string("WebDAV setup failed while ") + step + ": " + last_error;
      throw;
    }
  }

  fs::path CandidateRoot(const std::string &root, const SyncConfig &cfg,
                         const std::string &operation_id, std::string &notebook_id) {
    Require(cfg.backend == "webdav" && EncryptedNote::IsCanonicalUuid(operation_id),
            VXCORE_ERR_INVALID_PARAM);
    const auto path = PathFromUtf8(root);
    private_io::Validate(path);
    Require(private_io::IsDirectory(path), VXCORE_ERR_UNSUPPORTED);
    fs::path notebook;
    Check(WebDavTransport::ResolveLocalPath(path, kConfigPath, notebook, FileAccess::kPrivate));
    notebook_id = NotebookJson(notebook, {}, FileAccess::kPrivate).at(kJsonKeyId).get<std::string>();
    return path;
  }

  void ValidateCandidate(const std::string &root, const SyncConfig &cfg,
                         const std::shared_ptr<ICredentialProvider> &credentials,
                         const std::string &operation_id) {
    candidate_validated = false;
    candidate_committed.store(false);
    candidate_provider.reset();
    CheckCancelled(token);
    Require(!prepared && !exchanged, VXCORE_ERR_SYNC_IN_PROGRESS);
    std::string notebook_id;
    const auto path = CandidateRoot(root, cfg, operation_id, notebook_id);
    if (cfg.takeover_remote_content && !LocalRootHasOnlyMetadata(path))
      RejectWithMessage("WebDAV takeover requires an empty local notebook root; move your "
                        "local notes away before importing the remote collection.");
    fs::path parent;
    Check(WebDavTransport::ResolveLocalPath(
        path, std::string(kPrivatePath) + "/credential-validation", parent, FileAccess::kPrivate));
    if (private_io::Exists(parent)) {
      candidate_cleanup_required.store(!private_io::IsEmpty(parent));
      Require(!candidate_cleanup_required.load(), VXCORE_ERR_SYNC_IN_PROGRESS);
    }
    fs::path pending;
    Check(WebDavTransport::ResolveLocalPath(path, std::string(kPrivatePath) + "/probe/pending.json",
                                            pending, FileAccess::kPrivate));
    Require(!private_io::Exists(pending), VXCORE_ERR_SYNC_IN_PROGRESS);
    std::string username;
    auto transport = Session(cfg, credentials, username, true);
    State baseline;
    baseline.cancellation = token;
    baseline.Open(path, notebook_id, transport->CanonicalRoot(), username);
    Require(baseline.operations.empty(), VXCORE_ERR_SYNC_IN_PROGRESS);
    const auto baseline_hash = baseline.existed
        ? HashFile(baseline.Resolve("state.json"), token, FileAccess::kPrivate) : std::string();
    if (initialized.load())
      Require(state.root == path && state.notebook_id == notebook_id &&
              state.remote_url == transport->CanonicalRoot());
    State probe;
    probe.cancellation = token;
    // Once creation starts even an IO/cancellation failure may retain a recovery directory.
    candidate_cleanup_required.store(true);
    probe.OpenCandidate(path, notebook_id, transport->CanonicalRoot(), username, operation_id, true);
    const bool empty = VerifyIdentity(*transport, true, baseline, probe,
                                      cfg.takeover_remote_content, 16 * 1024 * 1024);
    const char *step = "validating candidate capability";
    Probe(*transport, probe, step);
    probe.RemoveCandidate();
    candidate_cleanup_required.store(false);
    CheckCancelled(token);
    baseline.username_hash = username;
    baseline.cancellation.reset();
    candidate_baseline = std::move(baseline);
    candidate_config = cfg;
    candidate_config.remote_url = transport->CanonicalRoot();
    candidate_baseline_hash = baseline_hash;
    candidate_operation_id = operation_id;
    candidate_provider = credentials;
    candidate_bootstrap = empty;
    candidate_validated = true;
  }

  void RecoverCandidate(const std::string &root, const SyncConfig &cfg,
                        const std::shared_ptr<ICredentialProvider> &credentials,
                        const std::string &operation_id) {
    candidate_validated = false;
    candidate_committed.store(false);
    candidate_provider.reset();
    candidate_cleanup_required.store(true);
    CheckCancelled(token);
    std::string notebook_id;
    const auto path = CandidateRoot(root, cfg, operation_id, notebook_id);
    fs::path directory;
    Check(WebDavTransport::ResolveLocalPath(
        path, std::string(kPrivatePath) + "/credential-validation/" + operation_id, directory,
        FileAccess::kPrivate));
    if (!private_io::Exists(directory)) {
      candidate_cleanup_required.store(false);
      return;
    }
    candidate_cleanup_required.store(true);
    Require(private_io::IsDirectory(directory));
    if (private_io::IsEmpty(directory)) {
      // A crash between removing the last binding and rmdir has no remote cleanup authority.
      Require(private_io::Remove(directory), VXCORE_ERR_IO);
      if (private_io::IsEmpty(directory.parent_path()))
        Require(private_io::Remove(directory.parent_path()), VXCORE_ERR_IO);
      candidate_cleanup_required.store(false);
      return;
    }
    std::string username;
    auto transport = Session(cfg, credentials, username, true);
    State probe;
    probe.cancellation = token;
    probe.OpenCandidate(path, notebook_id, transport->CanonicalRoot(), username, operation_id, false);
    // OpenCandidate proves the exact retained account before the first network request.
    if (!probe.operations.empty()) ProbeCleanup(*transport, probe);
    else if (private_io::Exists(probe.Resolve("pending.json"))) probe.ClearPending();
    probe.RemoveCandidate();
    candidate_cleanup_required.store(false);
  }

  void CommitCandidate(const std::shared_ptr<ICredentialProvider> &credentials) {
    Require(candidate_validated && !candidate_cleanup_required.load() &&
            credentials && credentials == candidate_provider);
    fs::path notebook;
    Check(WebDavTransport::ResolveLocalPath(candidate_baseline.root, kConfigPath, notebook,
                                            FileAccess::kPrivate));
    NotebookJson(notebook, candidate_baseline.notebook_id, FileAccess::kPrivate);
    const auto baseline = candidate_baseline.Resolve("state.json");
    Require(candidate_baseline.existed ? private_io::Exists(baseline) &&
                HashFile(baseline, token, FileAccess::kPrivate) == candidate_baseline_hash
                : !private_io::Exists(baseline), VXCORE_ERR_SYNC_IN_PROGRESS);
    Require(!private_io::Exists(candidate_baseline.Resolve("pending.json")),
            VXCORE_ERR_SYNC_IN_PROGRESS);
    fs::path recovery;
    Check(WebDavTransport::ResolveLocalPath(candidate_baseline.root,
        std::string(kPrivatePath) + "/credential-validation", recovery, FileAccess::kPrivate));
    Require(!private_io::Exists(recovery) || private_io::IsEmpty(recovery),
            VXCORE_ERR_SYNC_IN_PROGRESS);
    CheckCancelled(token);
    // Reuse the operation's account-bound, state-only recovery shape before attempting
    // publication. Even an ambiguous rename/write-through error retains durable evidence;
    // recovery may remove this marker but can never publish or roll back an account.
    State publication;
    candidate_cleanup_required.store(true);
    publication.OpenCandidate(candidate_baseline.root, candidate_baseline.notebook_id,
                              candidate_baseline.remote_url, candidate_baseline.username_hash,
                              candidate_operation_id, true);
    CheckCancelled(token);
    {
      // Acquire the provider lock before the publication boundary: nothing after Save
      // needs allocation or a lock acquisition before the in-memory identity is installed.
      std::lock_guard<std::mutex> lock(mutex);
      candidate_baseline.Save();
      std::swap(state, candidate_baseline);
      std::swap(config, candidate_config);
      provider = std::move(candidate_provider);
      bootstrap = candidate_bootstrap;
      candidate_validated = false;
      initialized.store(true);
      candidate_committed.store(true);
    }
    // Publication is already a fact. Cleanup errors remain actual errors, with the
    // committed flag and operation-owned marker available to owner reconciliation.
    publication.RemoveCandidate();
    candidate_cleanup_required.store(false);
  }

  void ScanLocal() {
    Tree next;
    std::vector<std::string> ids;
    fs::recursive_directory_iterator it(state.root), end;
    for (; it != end; ++it) {
      CheckCancelled(token);
      Require(it.depth() < 256 && next.size() < 250000, VXCORE_ERR_UNSUPPORTED);
      const auto relative = PathToGenericUtf8(it->path().lexically_relative(state.root));
      Check(WebDavTransport::ValidateRelativePath(relative));
      if (IsExcluded(relative, config)) {
        it.disable_recursion_pending();
        continue;
      }
      if (IsScratch(relative)) {
        {
          std::lock_guard<std::mutex> lock(mutex);
          last_error =
              "A local name uses the reserved .vnote-webdav-tmp- prefix. Rename it before "
              "synchronization.";
        }
        throw Failure{VXCORE_ERR_UNSUPPORTED};
      }
      Require(CheckReparsePoint(PathToUtf8(it->path())) == ReparseState::kNo,
              VXCORE_ERR_UNSUPPORTED);
      auto version = ReadLocal(state.root, relative, state.notebook_id, token);
      if (version.kind == "file") {
        const auto base = Lookup(state.entries, relative);
        if (!Same(version, base) || state.conflicts.count(relative)) {
          if (relative == kConfigPath)
            version.snapshot =
                state.SnapshotBytes(ProjectConfig(NotebookJson(it->path(), state.notebook_id)));
          else
            version.snapshot = state.SnapshotFile(it->path(), token);
          Require(HashFile(state.Resolve(version.snapshot), token, FileAccess::kPrivate) == version.sha256,
                  VXCORE_ERR_SYNC_IN_PROGRESS);
        }
        ValidateMetadata(relative, it->path(), state.notebook_id, &ids);
      }
      Require(next.emplace(relative, std::move(version)).second);
    }
    std::set<std::string> unique;
    for (const auto &id : ids) Require(unique.insert(id).second);
    Require(next.count(kConfigPath) && next.at(kConfigPath).kind == "file");
    local.swap(next);
  }

  void Stage() {
    Require(initialized.load(), VXCORE_ERR_INVALID_STATE);
    prepared = false;
    exchanged = false;
    state.CleanupTransient();
    local.clear();
    remote.clear();
    common.clear();
    Progress(SyncState::kStaging, "Preparing local WebDAV snapshot", 0);
    ScanLocal();
    CheckCancelled(token);
    prepared = true;
  }

  void EnsureLocalSnapshot(const std::string &path) {
    auto it = local.find(path);
    if (it == local.end() || it->second.kind != "file" || !it->second.snapshot.empty()) return;
    const auto actual = ReadLocal(state.root, path, state.notebook_id, token, &state);
    Require(actual.raw_sha256 == it->second.raw_sha256 && Same(actual, it->second),
            VXCORE_ERR_SYNC_IN_PROGRESS);
    it->second = actual;
  }

  void ConflictAt(WebDavTransport *transport, const std::string &path, bool current_local = false) {
    if (current_local) {
      auto actual = ReadLocal(state.root, path, state.notebook_id, token, &state);
      if (actual.kind == "absent")
        local.erase(path);
      else
        local[path] = std::move(actual);
    }
    EnsureLocalSnapshot(path);
    if (transport) EnsureRemoteSnapshot(*transport, path);
    const auto l = Lookup(local, path), r = Lookup(remote, path);
    if (l.kind == "collection" || r.kind == "collection") Collision();
    Conflict conflict;
    conflict.local = l;
    conflict.remote = r;
    conflict.can_keep_both = !IsMetadata(path) && !IsEncrypted(path);
    Require(l.kind != "file" || !l.snapshot.empty());
    Require(r.kind != "file" || !r.snapshot.empty());
    state.conflicts[path] = std::move(conflict);
  }

  Operation Plan(const std::string &path, const std::string &action, const Version &l,
                 const Version &r, const Version &desired) {
    Operation op;
    op.path = path;
    op.action = action;
    op.kind = desired.kind == "collection" || l.kind == "collection" || r.kind == "collection"
                  ? "collection"
                  : "file";
    op.expected_local_kind = l.kind;
    op.expected_local_sha256 = l.raw_sha256;
    op.expected_remote_kind = r.kind;
    op.expected_remote_etag = r.etag;
    if (action == "upsertLocal" || action == "upsertRemote") {
      op.new_sha256 = desired.sha256;
      op.source_snapshot = desired.snapshot;
      Require(!op.source_snapshot.empty());
      if (action == "upsertRemote") op.scratch_url = std::string(kScratchPrefix) + NewId();
    }
    const auto &previous = IsLocalAction(op) ? l : r;
    if (previous.kind == "file" && !previous.snapshot.empty()) {
      op.old_sha256 = previous.sha256;
      op.previous_snapshot = previous.snapshot;
      Require(!op.previous_snapshot.empty());
    }
    return op;
  }

  std::string ConflictName(const std::string &path) {
    const auto p = PathFromUtf8(path);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const auto name = PathToUtf8(p.stem()) + ".sync-conflict-" + std::to_string(now) + "-" +
                      NewId() + PathToUtf8(p.extension());
    const auto result = PathToGenericUtf8(p.parent_path() / PathFromUtf8(name));
    Require(!local.count(result) && !remote.count(result) && !state.entries.count(result));
    return result;
  }

  void AddPlan(WebDavTransport &transport, std::vector<Operation> &plan, const std::string &path,
               bool to_remote, Version desired) {
    if (to_remote) EnsureLocalSnapshot(path);
    EnsureRemoteSnapshot(transport, path);
    const auto l = Lookup(local, path), r = Lookup(remote, path);
    if (desired.kind == "file" && desired.snapshot.empty()) {
      desired = to_remote ? l : r;
      Require(!desired.snapshot.empty());
    }
    if (desired.kind == "collection") {
      plan.push_back(Plan(path, to_remote ? "mkdirRemote" : "mkdirLocal", l, r, desired));
    } else if (desired.kind == "absent") {
      plan.push_back(Plan(path, to_remote ? "deleteRemote" : "deleteLocal", l, r, desired));
    } else
      plan.push_back(Plan(path, to_remote ? "upsertRemote" : "upsertLocal", l, r, desired));
  }

  void AddRequiredParents(std::vector<Operation> &plan) {
    std::set<std::pair<std::string, std::string>> existing;
    for (const auto &op : plan) existing.emplace(op.path, op.action);
    const auto count = plan.size();
    for (size_t index = 0; index < count; ++index) {
      const auto original = plan[index];
      if (original.action != "upsertLocal" && original.action != "upsertRemote" &&
          original.action != "mkdirLocal" && original.action != "mkdirRemote")
        continue;
      const bool to_remote = IsRemoteAction(original);
      auto parent = PathFromUtf8(original.path).parent_path();
      while (!parent.empty()) {
        const auto path = PathToGenericUtf8(parent);
        const auto target = Lookup(to_remote ? remote : local, path);
        if (target.kind == "file") Collision();
        if (target.kind == "absent") {
          const std::string action = to_remote ? "mkdirRemote" : "mkdirLocal";
          if (existing.emplace(path, action).second) {
            Version directory;
            directory.kind = "collection";
            plan.push_back(
                Plan(path, action, Lookup(local, path), Lookup(remote, path), directory));
          }
        }
        parent = parent.parent_path();
      }
    }
  }

  void Analyze(WebDavTransport &transport) {
    Progress(SyncState::kAnalyzing, "Comparing WebDAV revisions", 0);
    std::set<std::string> paths;
    for (const auto &entry : local) paths.insert(entry.first);
    for (const auto &entry : remote) paths.insert(entry.first);
    for (const auto &entry : state.entries)
      if (!IsExcluded(entry.first, config)) paths.insert(entry.first);
    for (const auto &entry : state.conflicts) paths.insert(entry.first);
    std::vector<Operation> plan;
    std::vector<SyncFileInfo> view;
    bool conflicts = false;
    common.clear();
    for (const auto &path : paths) {
      CheckCancelled(token);
      const auto l = Lookup(local, path), r = Lookup(remote, path), b = Lookup(state.entries, path);
      if ((l.kind == "file" && r.kind == "collection") ||
          (l.kind == "collection" && r.kind == "file"))
        Collision();
      if (l.kind == "collection" || r.kind == "collection" || b.kind == "collection") {
        // Empty collection retention is intentional: only file deletions propagate remotely.
        if (l.kind == "absent" && r.kind == "collection" && b.kind != "collection")
          AddPlan(transport, plan, path, false, r);
        else if (r.kind == "absent" && l.kind == "collection" && b.kind != "collection")
          AddPlan(transport, plan, path, true, l);
        else if (l.kind == "collection" && r.kind == "absent" && b.kind == "collection")
          plan.push_back(Plan(path, "removeLocalCollection", l, r, {}));
        continue;
      }
      auto incident = state.conflicts.find(path);
      if (incident != state.conflicts.end()) {
        const auto &choice = incident->second;
        const bool valid =
            Same(l, choice.local) && Same(r, choice.remote) && r.etag == choice.remote.etag;
        if (choice.resolution.empty() || !valid) {
          ConflictAt(&transport, path);
          conflicts = true;
          view.push_back({path, SyncFileStatus::kConflicted});
          continue;
        }
        if (choice.resolution == "keep_both" && l.kind == "file" && r.kind == "file" &&
            !Same(l, r)) {
          EnsureLocalSnapshot(path);
          EnsureRemoteSnapshot(transport, path);
          const auto copy_path = ConflictName(path);
          const auto surviving_remote = remote.at(path);
          plan.push_back(Plan(copy_path, "upsertRemote", {}, {}, surviving_remote));
          plan.push_back(Plan(copy_path, "upsertLocal", {}, {}, surviving_remote));
          AddPlan(transport, plan, path, true, Lookup(local, path));
        } else if (choice.resolution == "keep_remote" ||
                   (choice.resolution == "keep_both" && l.kind == "absent")) {
          AddPlan(transport, plan, path, false, r);
        } else
          AddPlan(transport, plan, path, true, l);
        continue;
      }
      if (Same(l, r)) {
        // No payload copies or GETs for unchanged strong ETags. Apply acknowledges only
        // versions still present locally; newer local work keeps its previous baseline.
        if (l.kind == "file") common[path] = r;
        continue;
      }
      if (Same(l, b)) {
        AddPlan(transport, plan, path, false, r);
        view.push_back({path, r.kind == "absent"   ? SyncFileStatus::kDeletedRemote
                              : b.kind == "absent" ? SyncFileStatus::kAddedRemote
                                                   : SyncFileStatus::kModifiedRemote});
      } else if (Same(r, b)) {
        AddPlan(transport, plan, path, true, l);
        view.push_back({path, l.kind == "absent"   ? SyncFileStatus::kDeletedLocal
                              : b.kind == "absent" ? SyncFileStatus::kAddedLocal
                                                   : SyncFileStatus::kModifiedLocal});
      } else {
        ConflictAt(&transport, path);
        conflicts = true;
        view.push_back({path, SyncFileStatus::kConflicted});
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      status = std::move(view);
    }
    state.Save();
    Require(!conflicts, VXCORE_ERR_SYNC_CONFLICT);
    std::set<std::string> retired_scratch;
    for (const auto &previous : state.operations) {
      const auto name = previous.scratch_url.empty() && IsScratch(previous.path)
                            ? previous.path
                            : previous.scratch_url;
      if (name.empty() || !retired_scratch.insert(name).second) continue;
      const auto actual = Inspect(transport, name);
      if (actual.kind == "absent") continue;
      const auto expected_hash =
          previous.scratch_url.empty() ? previous.old_sha256 : previous.new_sha256;
      Require(actual.kind == "file" && actual.sha256 == expected_hash);
      // Carry ownership into the replacement intent, including its verified body. A
      // different resolution must not orphan a previously uploaded complete scratch.
      plan.push_back(Plan(name, "deleteRemote", {}, actual, {}));
    }
    AddRequiredParents(plan);
    SortOperations(plan);
    state.operations = std::move(plan);
    state.Begin();
    state.SavePending();
    // Choices remain durable until both revisions have been confirmed.
  }

  void RecordRace(WebDavTransport &transport, const std::string &path) {
    Require(!IsScratch(path), VXCORE_ERR_INVALID_STATE);
    const auto actual = Inspect(transport, path);
    if (actual.kind == "absent")
      remote.erase(path);
    else
      remote[path] = actual;
    ConflictAt(&transport, path, true);
    state.Save();
    throw Failure{VXCORE_ERR_SYNC_CONFLICT};
  }

  void VerifyRemoteResult(WebDavTransport &transport, Operation &op) {
    auto actual = Inspect(transport, op.path);
    const bool deleted = op.action == "deleteRemote";
    const bool match = deleted ? actual.kind == "absent"
                       : op.kind == "collection"
                           ? actual.kind == "collection"
                           : actual.kind == "file" && actual.sha256 == op.new_sha256;
    if (!match) RecordRace(transport, op.path);
    if (actual.kind == "absent")
      remote.erase(op.path);
    else
      remote[op.path] = std::move(actual);
    op.stage = "remoteConfirmed";
    state.SavePending();
    if (!op.scratch_url.empty()) {
      auto scratch = Inspect(transport, op.scratch_url);
      if (scratch.kind != "absent") {
        // A lost acknowledgement can leave a complete owned scratch beside an already
        // published equal destination. Never delete anything except its journaled bytes.
        Require(scratch.kind == "file" && scratch.sha256 == op.new_sha256);
        Check(transport.RemoveFile(op.scratch_url, scratch.etag));
        Require(Inspect(transport, op.scratch_url, false).kind == "absent");
      }
    }
  }

  void RemoteOperation(WebDavTransport &transport, Operation &op) {
    CheckCancelled(token);
    if (!IsRemoteAction(op)) return;
    auto actual = Inspect(transport, op.path);
    const bool intended = op.action == "deleteRemote" ? actual.kind == "absent"
                          : op.action == "mkdirRemote"
                              ? actual.kind == "collection"
                              : actual.kind == "file" && actual.sha256 == op.new_sha256;
    if (intended) {
      VerifyRemoteResult(transport, op);
      return;
    }
    const bool expected = actual.kind == op.expected_remote_kind &&
                          (actual.kind != "file" || actual.etag == op.expected_remote_etag);
    if (!expected || op.stage != "prepared") RecordRace(transport, op.path);
    if (op.action == "mkdirRemote") {
      Check(transport.MakeCollection(op.path));
      VerifyRemoteResult(transport, op);
      return;
    }
    if (op.action == "deleteRemote") {
      Require(actual.kind == "file");
      state.VerifySnapshot(op.previous_snapshot, op.old_sha256);
      const auto result = transport.RemoveFile(op.path, op.expected_remote_etag);
      if (result == VXCORE_ERR_SYNC_CONFLICT) RecordRace(transport, op.path);
      Check(result);
      VerifyRemoteResult(transport, op);
      return;
    }
    state.VerifySnapshot(op.source_snapshot, op.new_sha256);
    if (!op.previous_snapshot.empty()) state.VerifySnapshot(op.previous_snapshot, op.old_sha256);
    Require(!op.scratch_url.empty());
    auto scratch = Inspect(transport, op.scratch_url);
    if (scratch.kind == "absent") {
      // The complete intent, owned name and payload are durable before PUT.
      Check(transport.Upload(op.scratch_url, state.directory, op.source_snapshot, "",
                             FileAccess::kPrivate));
      scratch = Inspect(transport, op.scratch_url);
    }
    Require(scratch.kind == "file" && scratch.sha256 == op.new_sha256, VXCORE_ERR_INVALID_STATE);
    state.SavePending();
    const auto result =
        transport.Move(op.scratch_url, scratch.etag, op.path, op.expected_remote_etag);
    if (result == VXCORE_ERR_SYNC_CONFLICT) RecordRace(transport, op.path);
    Check(result);
    VerifyRemoteResult(transport, op);
  }

  void ValidateCohort(FileAccess local_access = FileAccess::kDefault) {
    // Validate the final metadata cohort, not merely each JSON document in isolation.
    std::map<std::string, std::pair<fs::path, FileAccess>> metadata;
    for (const auto &entry : local)
      if (entry.second.kind == "file" && IsMetadata(entry.first)) {
        fs::path path;
        Check(WebDavTransport::ResolveLocalPath(state.root, entry.first, path, local_access));
        metadata[entry.first] = {std::move(path), local_access};
      }
    for (const auto &op : state.operations) {
      if (!IsMetadata(op.path) && op.path != "vx_notebook/encryption.vne") continue;
      if (op.action == "upsertLocal" || op.action == "upsertRemote")
        metadata[op.path] = {state.Resolve(op.source_snapshot), FileAccess::kPrivate};
      else if (op.action == "deleteLocal" || op.action == "deleteRemote")
        metadata.erase(op.path);
    }
    Require(metadata.count(kConfigPath));
    std::vector<std::string> ids;
    for (const auto &entry : metadata)
      ValidateMetadata(entry.first, entry.second.first, state.notebook_id, &ids, entry.second.second);
    std::set<std::string> unique;
    for (const auto &id : ids) Require(unique.insert(id).second);
  }

  void Bootstrap(WebDavTransport &transport) {
    if (!bootstrap) return;
    VerifyIdentity(transport, true);
    if (!bootstrap) return;
    auto config_op = std::find_if(
        state.operations.begin(), state.operations.end(),
        [](const Operation &op) { return op.path == kConfigPath && op.action == "upsertRemote"; });
    Require(config_op != state.operations.end());
    auto parent = std::find_if(
        state.operations.begin(), state.operations.end(),
        [](const Operation &op) { return op.path == "vx_notebook" && op.action == "mkdirRemote"; });
    if (parent != state.operations.end()) RemoteOperation(transport, *parent);
    // The existing dedicated root is claimed by config first; no other user payload precedes it.
    RemoteOperation(transport, *config_op);
    bootstrap = false;
  }

  void Recover(WebDavTransport &transport) {
    bool conflict = false;
    for (auto &op : state.operations) {
      CheckCancelled(token);
      Require(!IsScratch(op.path) ||
              (op.action == "deleteRemote" && op.expected_local_kind == "absent" &&
               !op.previous_snapshot.empty()));
      auto l = Lookup(local, op.path), r = Lookup(remote, op.path);
      const bool local_expected = l.kind == op.expected_local_kind &&
                                  (l.kind != "file" || l.raw_sha256 == op.expected_local_sha256);
      const bool local_intended =
          op.action == "deleteLocal" || op.action == "removeLocalCollection" ? l.kind == "absent"
          : op.action == "mkdirLocal"
              ? l.kind == "collection"
              : !op.new_sha256.empty() && l.kind == "file" && l.sha256 == op.new_sha256;
      bool remote_expected = r.kind == op.expected_remote_kind &&
                             (r.kind != "file" || r.etag == op.expected_remote_etag);
      bool remote_intended = op.action == "deleteRemote" || op.action == "deleteLocal" ||
                                     op.action == "removeLocalCollection"
                                 ? r.kind == "absent"
                             : op.kind == "collection"
                                 ? r.kind == "collection"
                                 : r.kind == "file" && r.sha256 == op.new_sha256;
      // A Keep Both duplicate has an ordered upload followed by local installation.
      if (!remote_intended && IsLocalAction(op)) {
        remote_expected = std::any_of(
            state.operations.begin(), state.operations.end(), [&](const Operation &other) {
              return other.path == op.path && other.action == "upsertRemote" &&
                     other.new_sha256 == op.new_sha256 && remote_expected;
            });
      }
      if ((!local_expected && !local_intended) ||
          (IsRemoteAction(op) ? !remote_expected && !remote_intended
                              : !remote_intended && !remote_expected)) {
        ConflictAt(&transport, op.path);
        conflict = true;
      }
    }
    // Continue the full comparison before persisting every discovered conflict.
    std::set<std::string> planned;
    for (const auto &op : state.operations) planned.insert(op.path);
    std::set<std::string> paths;
    for (const auto &entry : local) paths.insert(entry.first);
    for (const auto &entry : remote) paths.insert(entry.first);
    for (const auto &entry : state.entries)
      if (!IsExcluded(entry.first, config)) paths.insert(entry.first);
    std::vector<Operation> additions;
    for (const auto &path : paths) {
      const auto l = Lookup(local, path), r = Lookup(remote, path), b = Lookup(state.entries, path);
      if ((l.kind == "file" && r.kind == "collection") ||
          (l.kind == "collection" && r.kind == "file"))
        Collision();
      if (planned.count(path)) continue;
      if (l.kind == "collection" || r.kind == "collection" || b.kind == "collection") {
        if (l.kind == "absent" && r.kind == "collection" && b.kind != "collection")
          AddPlan(transport, additions, path, false, r);
        else if (r.kind == "absent" && l.kind == "collection" && b.kind != "collection")
          AddPlan(transport, additions, path, true, l);
        else if (l.kind == "collection" && r.kind == "absent" && b.kind == "collection")
          additions.push_back(Plan(path, "removeLocalCollection", l, r, {}));
      } else if (Same(l, r)) {
        if (l.kind == "file") common[path] = r;
      } else if (Same(l, b))
        AddPlan(transport, additions, path, false, r);
      else if (Same(r, b))
        AddPlan(transport, additions, path, true, l);
      else {
        ConflictAt(&transport, path);
        conflict = true;
      }
    }
    if (conflict) {
      state.Save();
      throw Failure{VXCORE_ERR_SYNC_CONFLICT};
    }
    for (auto &op : additions) state.operations.push_back(std::move(op));
    AddRequiredParents(state.operations);
    SortOperations(state.operations);
    state.SavePending();
  }

  bool JournalContainsChoices() const {
    for (const auto &incident : state.conflicts) {
      const auto &choice = incident.second;
      const bool use_remote = choice.resolution == "keep_remote" ||
                              (choice.resolution == "keep_both" && choice.local.kind == "absent");
      const auto &desired = use_remote ? choice.remote : choice.local;
      const auto action = desired.kind == "absent" ? (use_remote ? "deleteLocal" : "deleteRemote")
                                                   : (use_remote ? "upsertLocal" : "upsertRemote");
      const auto match =
          std::find_if(state.operations.begin(), state.operations.end(), [&](const Operation &op) {
            return op.path == incident.first && op.action == action &&
                   op.new_sha256 == desired.sha256 &&
                   op.expected_remote_etag == choice.remote.etag &&
                   op.expected_local_kind == choice.local.kind &&
                   (choice.local.kind != "file" ||
                    op.expected_local_sha256 == choice.local.sha256 ||
                    (incident.first == kConfigPath &&
                     op.expected_local_sha256 == Lookup(local, incident.first).raw_sha256));
          });
      if (match == state.operations.end()) return false;
      if (choice.resolution == "keep_both" && choice.local.kind == "file" &&
          choice.remote.kind == "file" && !Same(choice.local, choice.remote)) {
        const bool duplicate =
            std::any_of(state.operations.begin(), state.operations.end(), [&](const Operation &op) {
              return op.path != incident.first && op.action == "upsertLocal" &&
                     op.new_sha256 == choice.remote.sha256 &&
                     op.path.find(".sync-conflict-") != std::string::npos;
            });
        if (!duplicate) return false;
      }
    }
    return true;
  }

  void Exchange() {
    Require(initialized.load() && prepared, VXCORE_ERR_INVALID_STATE);
    exchanged = false;
    Progress(SyncState::kFetching, "Reading WebDAV notebook", 0);
    std::string username;
    auto transport = Session(username, true);
    Require(transport->CanonicalRoot() == state.remote_url);
    VerifyIdentity(*transport, true);
    verified_username = username;
    ListRemote(*transport, true);
    if (state.operations.empty()) state.RotateUsername(username);
    bool all_resolved = !state.conflicts.empty();
    for (const auto &c : state.conflicts)
      all_resolved = all_resolved && !c.second.resolution.empty();
    if (!state.operations.empty() && all_resolved && !JournalContainsChoices()) {
      // The old intent remains on disk until a fully validated replacement has been written.
      Analyze(*transport);
    } else if (!state.operations.empty()) {
      Require(state.conflicts.empty() || all_resolved, VXCORE_ERR_SYNC_CONFLICT);
      Recover(*transport);
    } else
      Analyze(*transport);
    ValidateCohort();
    CheckCancelled(token);
    Bootstrap(*transport);
    Progress(SyncState::kPushing, "Publishing WebDAV revisions", 0);
    for (auto &op : state.operations) RemoteOperation(*transport, op);
    // Revalidate every deferred remote representation after outgoing mutations. Apply itself
    // is network-free and uses this verified comparison snapshot.
    for (auto &op : state.operations) {
      if (!IsLocalAction(op)) continue;
      auto actual = Inspect(*transport, op.path);
      bool match = op.action == "deleteLocal" || op.action == "removeLocalCollection"
                       ? actual.kind == "absent"
                   : op.kind == "collection"
                       ? actual.kind == "collection"
                       : actual.kind == "file" && actual.sha256 == op.new_sha256;
      if (!match) RecordRace(*transport, op.path);
      if (actual.kind == "absent")
        remote.erase(op.path);
      else
        remote[op.path] = std::move(actual);
      op.stage = "remoteConfirmed";
      state.SavePending();
    }
    exchanged = true;
  }

  void Apply(const std::vector<std::string> &protected_paths, std::vector<std::string> &changed) {
    Require(initialized.load() && prepared && exchanged, VXCORE_ERR_INVALID_STATE);
    for (const auto &path : protected_paths) Check(WebDavTransport::ValidateRelativePath(path));
    CheckCancelled(token);
    Progress(SyncState::kMerging, "Installing WebDAV revisions", 0);
    bool conflict = false;
    // Preflight the ENTIRE cohort before changing a single working file.
    for (const auto &op : state.operations) {
      auto actual = ReadLocal(state.root, op.path, state.notebook_id, token);
      const bool expected =
          actual.kind == op.expected_local_kind &&
          (actual.kind != "file" || actual.raw_sha256 == op.expected_local_sha256);
      const bool intended =
          op.action == "deleteLocal" || op.action == "deleteRemote" ? actual.kind == "absent"
          : op.kind == "collection"                                 ? actual.kind == "collection"
                                    : actual.kind == "file" && actual.sha256 == op.new_sha256;
      const bool modifies = IsLocalAction(op) && !intended;
      if ((!expected && !intended) || (modifies && Protected(op.path, protected_paths))) {
        // Remote snapshots were retained by Exchange; no network occurs under the IO gate.
        ConflictAt(nullptr, op.path, true);
        conflict = true;
      }
    }
    if (conflict) {
      state.Save();
      throw Failure{VXCORE_ERR_SYNC_CONFLICT};
    }
    // A Keep Both path has a remote publication followed by local installation. Do not
    // advance that path's baseline at the earlier remote-only journal row.
    ValidateCohort();
    CheckCancelled(token);
    for (auto &op : state.operations) {
      CheckCancelled(token);
      auto actual = ReadLocal(state.root, op.path, state.notebook_id, token);
      fs::path destination;
      Check(WebDavTransport::ResolveLocalPath(state.root, op.path, destination));
      bool installed = false;
      if (op.action == "upsertLocal" &&
          !(actual.kind == "file" && actual.sha256 == op.new_sha256)) {
        state.VerifySnapshot(op.source_snapshot, op.new_sha256);
        if (actual.kind == "file") {
          // The projected config snapshot is not a backup of routing bytes. Preserve actual
          // on-disk bytes exclusively before a local replacement, and journal that backup.
          op.previous_snapshot = state.SnapshotFile(destination, token);
          op.old_sha256 = actual.raw_sha256;
          state.SavePending();
        }
        if (op.path == kConfigPath) {
          const auto current = NotebookJson(destination, state.notebook_id);
          const auto bytes = RestoreRouting(
              ReadBytes(state.Resolve(op.source_snapshot), 16 * 1024 * 1024, FileAccess::kPrivate),
              current);
          Check(WriteFileAtomic(destination, bytes));
        } else
          CopyAtomic(state.Resolve(op.source_snapshot), destination, token, FileAccess::kPrivate,
                     FileAccess::kDefault);
        installed = true;
      } else if (op.action == "deleteLocal" && actual.kind != "absent") {
        Require(actual.kind == "file");
        op.previous_snapshot = state.SnapshotFile(destination, token);
        op.old_sha256 = actual.raw_sha256;
        state.SavePending();
        state.VerifySnapshot(op.previous_snapshot, op.old_sha256);
        std::error_code error;
        Require(fs::remove(destination, error) && !error, VXCORE_ERR_IO);
        installed = true;
      } else if (op.action == "mkdirLocal" && actual.kind == "absent") {
        std::error_code error;
        Require(fs::create_directory(destination, error) && !error, VXCORE_ERR_IO);
        installed = true;
      } else if (op.action == "removeLocalCollection" && actual.kind == "collection") {
        std::error_code error;
        if (fs::is_empty(destination, error) && !error) {
          Require(fs::remove(destination, error) && !error, VXCORE_ERR_IO);
          installed = true;
        }
      }
      if (installed) changed.push_back(op.path);
      // Once a sibling replacement is committed, acknowledge that bounded step even if
      // cancellation arrived during the commit. The next iteration observes cancellation.
      op.stage = "localConfirmed";
      state.SavePending();
      if (IsRemoteAction(op) && std::any_of(state.operations.begin(), state.operations.end(),
                                            [&](const Operation &other) {
                                              return other.path == op.path && IsLocalAction(other);
                                            }))
        continue;
      const auto confirmed = ReadLocal(state.root, op.path, state.notebook_id, nullptr);
      const auto remote_version = Lookup(remote, op.path);
      if (op.action == "removeLocalCollection" && confirmed.kind == "collection") {
        // A concurrent/excluded child prevents nonrecursive removal; retain the container.
      } else
        Require(Same(confirmed, remote_version), VXCORE_ERR_SYNC_CONFLICT);
      if (remote_version.kind == "absent")
        state.entries.erase(op.path);
      else
        state.entries[op.path] = BaselineVersion(remote_version);
      state.conflicts.erase(op.path);
      state.Save();
      op.stage = "baselineConfirmed";
      state.SavePending();
    }
    for (const auto &entry : common) {
      const auto actual = ReadLocal(state.root, entry.first, state.notebook_id, token);
      if (Same(actual, entry.second)) state.entries[entry.first] = BaselineVersion(entry.second);
    }
    // Collections retained on either side are not file deletion facts.
    for (const auto &entry : remote)
      if (entry.second.kind == "collection")
        state.entries[entry.first] = BaselineVersion(entry.second);
    for (auto it = state.entries.begin(); it != state.entries.end();) {
      if (!IsExcluded(it->first, config) && it->second.kind == "file" && !local.count(it->first) &&
          !remote.count(it->first))
        it = state.entries.erase(it);
      else
        ++it;
    }
    state.Save();
    const auto completed = state.operations;
    state.ClearPending();
    state.RotateUsername(verified_username);
    state.RemoveUnreferencedSnapshots(completed);
    state.CleanupTransient();
    prepared = false;
    exchanged = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      status.clear();
    }
    Progress(SyncState::kIdle, "WebDAV synchronization complete", 100);
  }

  bool BoundedClone() const {
    const auto &limits = config.clone_limits;
    return limits.max_file_bytes || limits.max_total_bytes || limits.max_entries ||
           limits.max_depth || limits.max_path_bytes;
  }

  void ValidateCloneInventory(const fs::path &root,
                              const std::vector<WebDavResource> &resources, FileAccess access) const {
    const auto &limits = config.clone_limits;
    uint64_t entries = 0, bytes = 0;
    for (const auto &resource : resources) {
      CheckCancelled(token);
      if (resource.path.empty()) continue;
      ++entries;
      const uint64_t depth = 1 + std::count(resource.path.begin(), resource.path.end(), '/');
      Require((!limits.max_entries || entries <= limits.max_entries) &&
              (!limits.max_depth || depth <= limits.max_depth) &&
              (!limits.max_path_bytes || resource.path.size() <= limits.max_path_bytes),
              VXCORE_ERR_INVALID_STATE);
      fs::path checked;
      Check(WebDavTransport::ResolveLocalPath(root, resource.path, checked, access));
#if defined(_WIN32)
      // Complete opens vx_import through the unchanged desktop notebook loader.
      // Admit its unknown recovery descendants before creating any clone bytes.
      if (config.private_clone && !IsExcluded(resource.path, config) &&
          (resource.path == "vx_notebook/vx_import" ||
           resource.path.compare(0, 22, "vx_notebook/vx_import/") == 0))
        Require(checked.native().size() < 260, VXCORE_ERR_UNSUPPORTED);
#endif
      if (IsScratch(resource.path) || IsExcluded(resource.path, config) ||
          resource.kind != WebDavResourceKind::kFile) continue;
      Require(!limits.max_file_bytes || resource.size <= limits.max_file_bytes);
      Require(resource.size <= std::numeric_limits<uint64_t>::max() - bytes);
      bytes += resource.size;
      Require(!limits.max_total_bytes || bytes <= limits.max_total_bytes);
    }
  }

  void DownloadClone(WebDavTransport &transport, const WebDavResource &resource,
                     const fs::path &root, uint64_t &downloaded_bytes, FileAccess access) {
    if (!BoundedClone()) {
      Check(transport.Download(resource.path, resource.etag, root, resource.path,
                               std::nullopt, std::nullopt, access));
      return;
    }
    const auto &limits = config.clone_limits;
    uint64_t maximum = resource.size;
    if (limits.max_file_bytes) maximum = std::min(maximum, limits.max_file_bytes);
    if (limits.max_total_bytes) {
      Require(downloaded_bytes <= limits.max_total_bytes);
      maximum = std::min(maximum, limits.max_total_bytes - downloaded_bytes);
    }
    Require(resource.size <= maximum &&
            resource.size <= std::numeric_limits<uint64_t>::max() - downloaded_bytes);
    Check(transport.Download(resource.path, resource.etag, root, resource.path,
                             maximum, resource.size, access));
    downloaded_bytes += transport.LastResponse().bytes;
  }

  void Clone(const std::string &target, const SyncConfig &cfg) {
    initialized.store(false);
    prepared = false;
    exchanged = false;
    config = cfg;
    Require(config.backend == "webdav", VXCORE_ERR_INVALID_PARAM);
    const auto access = config.private_clone ? FileAccess::kPrivate : FileAccess::kDefault;
    const auto root = config.private_clone ? PathFromUtf8(target) : fs::absolute(PathFromUtf8(target));
    if (config.private_clone) {
      private_io::Validate(root);
      Require(private_io::IsDirectory(root) && private_io::IsEmpty(root), VXCORE_ERR_INVALID_PARAM);
    } else {
      Require(fs::is_directory(root) && fs::is_empty(root), VXCORE_ERR_INVALID_PARAM);
      Require(CheckReparsePoint(PathToUtf8(root)) == ReparseState::kNo, VXCORE_ERR_UNSUPPORTED);
    }
    std::string username;
    auto transport = Session(username, false);
    std::vector<WebDavResource> resources;
    Check(transport->List(resources));
    auto identity = std::find_if(resources.begin(), resources.end(), [](const WebDavResource &r) {
      return r.path == kConfigPath && r.kind == WebDavResourceKind::kFile;
    });
    Require(identity != resources.end(), VXCORE_ERR_INVALID_STATE);
    ValidateCloneInventory(root, resources, access);
    uint64_t downloaded_bytes = 0;
    // The staging root is caller-owned and initially empty; downloading config here cannot
    // replace user content. No writable runtime or capability probe is created by Clone.
    EnsureDirectory(root, "vx_notebook", access);
    DownloadClone(*transport, *identity, root, downloaded_bytes, access);
    const auto notebook = NotebookJson(root / PathFromUtf8(kConfigPath), {}, access);
    state.Open(root, notebook.at(kJsonKeyId).get<std::string>(), transport->CanonicalRoot(),
               username);
    Tree downloaded;
    std::sort(resources.begin(), resources.end(),
              [](const WebDavResource &a, const WebDavResource &b) {
                if (a.kind != b.kind) return a.kind == WebDavResourceKind::kCollection;
                return a.path.size() < b.path.size();
              });
    for (const auto &r : resources) {
      CheckCancelled(token);
      if (r.path.empty() || IsScratch(r.path) || IsExcluded(r.path, config)) continue;
      fs::path file;
      Check(WebDavTransport::ResolveLocalPath(root, r.path, file, access));
      Version v;
      if (r.kind == WebDavResourceKind::kCollection) {
        EnsureDirectory(root, r.path, access);
        v.kind = "collection";
      } else {
        if (r.path != kConfigPath) DownloadClone(*transport, r, root, downloaded_bytes, access);
        ValidateMetadata(r.path, file, state.notebook_id, nullptr, access);
        v = ReadLocal(root, r.path, state.notebook_id, token, nullptr, access);
        v.etag = r.etag;
        if (r.path == kConfigPath) {
          // A clone starts with no device routing, even if an external client supplied it.
          const auto projected = ProjectConfig(NotebookJson(file, state.notebook_id, access));
          const auto &limits = config.clone_limits;
          Require(!limits.max_file_bytes || projected.size() <= limits.max_file_bytes);
          // Atomic projection briefly owns both raw and projected config bytes.
          Require(!limits.max_total_bytes ||
                  (downloaded_bytes <= limits.max_total_bytes &&
                   projected.size() <= limits.max_total_bytes - downloaded_bytes));
          Check(WriteFileAtomic(file, projected, access));
          if (BoundedClone()) downloaded_bytes = downloaded_bytes - r.size + projected.size();
        }
      }
      downloaded.emplace(r.path, std::move(v));
    }
    std::vector<WebDavResource> verified;
    Check(transport->List(verified));
    ValidateCloneInventory(root, verified, access);
    Tree final;
    for (const auto &r : verified) {
      if (r.path.empty() || IsScratch(r.path) || IsExcluded(r.path, config)) continue;
      auto before = downloaded.find(r.path);
      Require(before != downloaded.end(), VXCORE_ERR_SYNC_CONFLICT);
      Require(
          (r.kind == WebDavResourceKind::kFile ? "file" : "collection") == before->second.kind &&
              (r.kind != WebDavResourceKind::kFile || r.etag == before->second.etag),
          VXCORE_ERR_SYNC_CONFLICT);
      final.emplace(r.path, before->second);
    }
    Require(final.size() == downloaded.size(), VXCORE_ERR_SYNC_CONFLICT);
    local = downloaded;
    remote = downloaded;
    ValidateCohort(access);
    state.entries.clear();
    for (const auto &entry : downloaded)
      state.entries.emplace(entry.first, BaselineVersion(entry.second));
    std::optional<uint64_t> remaining;
    if (config.clone_limits.max_total_bytes) {
      Require(downloaded_bytes <= config.clone_limits.max_total_bytes);
      remaining = config.clone_limits.max_total_bytes - downloaded_bytes;
    }
    // The first baseline has no predecessor: its atomic sibling consumes the
    // remaining reservation once and becomes state.json by rename, not by copy.
    state.Save(remaining);
  }
};

WebDavSyncBackend::WebDavSyncBackend(const SyncConfig &config,
                                     std::shared_ptr<ICredentialProvider> provider)
    : impl_(std::make_unique<Impl>(config, std::move(provider))) {}
WebDavSyncBackend::~WebDavSyncBackend() = default;
std::string WebDavSyncBackend::GetName() const { return "webdav"; }
SyncCapabilities WebDavSyncBackend::GetCapabilities() const {
  return static_cast<uint32_t>(SyncCapability::ConflictDetection) |
         static_cast<uint32_t>(SyncCapability::ConflictResolution) |
         static_cast<uint32_t>(SyncCapability::IncrementalSync) |
         static_cast<uint32_t>(SyncCapability::AuthRequired) |
         static_cast<uint32_t>(SyncCapability::Cancellation) |
         static_cast<uint32_t>(SyncCapability::ProgressReporting) |
         static_cast<uint32_t>(SyncCapability::Cloneable) |
         static_cast<uint32_t>(SyncCapability::DeferredLocalApply);
}
bool WebDavSyncBackend::IsInitialized() const { return impl_->initialized.load(); }
VxCoreError WebDavSyncBackend::Initialize(const std::string &root, const SyncConfig &config) {
  impl_->initialized.store(false);
  return impl_->Run([&] { impl_->Initialize(root, config); });
}
VxCoreError WebDavSyncBackend::Clone(const std::string &target, const SyncConfig &config) {
  return impl_->Run([&] { impl_->Clone(target, config); });
}
VxCoreError WebDavSyncBackend::ValidateCandidate(
    const std::string &root, const SyncConfig &config,
    std::shared_ptr<ICredentialProvider> provider, const std::string &operation_id) {
  // Invalidate any earlier unpublished proof even when this invocation is already cancelled.
  return impl_->Run([&] { impl_->ValidateCandidate(root, config, provider, operation_id); }, false);
}
VxCoreError WebDavSyncBackend::RecoverCandidate(
    const std::string &root, const SyncConfig &config,
    std::shared_ptr<ICredentialProvider> provider, const std::string &recovery_operation_id) {
  return impl_->Run([&] { impl_->RecoverCandidate(root, config, provider, recovery_operation_id); },
                    false);
}
VxCoreError WebDavSyncBackend::CommitCandidate(std::shared_ptr<ICredentialProvider> provider) {
  return impl_->Run([&] { impl_->CommitCandidate(provider); });
}
bool WebDavSyncBackend::CandidateCleanupRequired() const {
  return impl_->candidate_cleanup_required.load();
}
bool WebDavSyncBackend::CandidateCommitted() const noexcept {
  return impl_->candidate_committed.load();
}
void WebDavSyncBackend::ReplaceCredsProvider(std::shared_ptr<ICredentialProvider> provider) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->provider = std::move(provider);
}
std::shared_ptr<ICredentialProvider> WebDavSyncBackend::GetCredsProviderSnapshot() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->provider;
}
void WebDavSyncBackend::SetCancellation(SyncCancellationPtr token) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->cancellation = std::move(token);
}
VxCoreError WebDavSyncBackend::Sync(SyncProgressCallback callback, void *userdata) {
  return impl_->Run([&] {
    impl_->callback = std::move(callback);
    impl_->userdata = userdata;
    struct ClearCallback {
      Impl &impl;
      ~ClearCallback() {
        impl.callback = {};
        impl.userdata = nullptr;
      }
    } clear{*impl_};
    impl_->Stage();
    impl_->Exchange();
    std::vector<std::string> changed;
    impl_->Apply({}, changed);
  });
}
VxCoreError WebDavSyncBackend::StageAndCommit(bool *out_did_commit) {
  if (out_did_commit) *out_did_commit = false;
  return impl_->Run([&] { impl_->Stage(); });
}
VxCoreError WebDavSyncBackend::FetchRebasePush() {
  return impl_->Run([&] { impl_->Exchange(); });
}
VxCoreError WebDavSyncBackend::ApplySync(const std::vector<std::string> &protected_paths,
                                         std::vector<std::string> &out_changed_paths) {
  out_changed_paths.clear();
  return impl_->Run([&] { impl_->Apply(protected_paths, out_changed_paths); });
}
VxCoreError WebDavSyncBackend::GetStatus(std::vector<SyncFileInfo> &out_files) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  out_files = impl_->status;
  return VXCORE_OK;
}
VxCoreError WebDavSyncBackend::GetConflicts(std::vector<SyncConflictInfo> &out_conflicts) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  out_conflicts = impl_->public_conflicts;
  return VXCORE_OK;
}
VxCoreError WebDavSyncBackend::ResolveConflict(const std::string &path,
                                               SyncConflictResolution resolution) {
  return impl_->Run([&] {
    Require(impl_->initialized.load(), VXCORE_ERR_INVALID_STATE);
    Check(WebDavTransport::ValidateRelativePath(path));
    auto it = impl_->state.conflicts.find(path);
    Require(it != impl_->state.conflicts.end(), VXCORE_ERR_NOT_FOUND);
    Require(resolution == SyncConflictResolution::kKeepLocal ||
                resolution == SyncConflictResolution::kKeepRemote ||
                resolution == SyncConflictResolution::kKeepBoth,
            VXCORE_ERR_INVALID_PARAM);
    Require(resolution != SyncConflictResolution::kKeepBoth || it->second.can_keep_both,
            VXCORE_ERR_UNSUPPORTED);
    const auto previous = it->second.resolution;
    it->second.resolution = resolution == SyncConflictResolution::kKeepLocal    ? "keep_local"
                            : resolution == SyncConflictResolution::kKeepRemote ? "keep_remote"
                                                                                : "keep_both";
    try {
      impl_->state.Save();
    } catch (...) {
      it->second.resolution = previous;
      throw;
    }
  });
}
std::string WebDavSyncBackend::GetLastError() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->last_error;
}

}  // namespace vxcore
