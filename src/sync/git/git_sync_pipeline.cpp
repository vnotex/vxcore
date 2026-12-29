#include "sync/git/git_sync_pipeline.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "sync/credential_provider.h"
#include "sync/git/git_defaults.h"
#include "sync/git/git_error_translator.h"
#include "sync/git/git_handles.h"
#include "sync/git/git_sync_log.h"
#include "utils/file_utils.h"
#include "utils/logger.h"

// ============================================================================
// GitSyncPipeline: Single-shot phase methods for git sync operations.
//
// AUTO-COMMIT BEHAVIOR (B5):
// The Pull() path auto-commits staged changes before fetch+rebase via
// CommitIndex("VNote sync auto-commit before pull"). This ensures uncommitted
// local edits survive the rebase. The auto-commit is GATED by
// SyncConfig::auto_commit_merges (default true to preserve current behavior).
//
// When auto_commit_merges is false:
//   - Pull() stages changes but skips the commit
//   - Staged changes remain in the index for the caller to handle
//   - Rebase proceeds with a clean working tree (staged changes are committed
//     by the rebase itself as part of the replay)
//   - Caller is responsible for managing the staged state
//
// When auto_commit_merges is true (default):
//   - Pull() stages and auto-commits before rebase (current behavior)
//   - Rebase replays on top of the auto-commit
//   - Caller sees a clean working tree after Pull()
//
// CREDENTIAL HANDLING (Wave 6.3 F4.4 of sync-backend-phase4):
// The pipeline holds a non-owning ICredentialProvider* (its lifetime is
// the caller's responsibility; backend keeps a shared_ptr alive on the
// stack across the pipeline's scope). Each phase that touches the network
// invokes MakeRemoteCallbacks(provider, url) which takes a FRESH snapshot
// at callback-build time. The commit-author identity (user.name / user.email)
// is snapshotted ONCE at ctor and reused for ApplyDefaultGitConfig +
// CommitIndex + RebaseOntoOrigin + ContinueRebaseAfterResolution so all
// commits made through one pipeline use a stable signature even if the
// provider is rotated mid-sync.
// ============================================================================

namespace vxcore {

namespace {

VxCoreError EnsureEncryptedAttributes(git_repository *repo) {
  // info/attributes has precedence over user/worktree attributes and survives
  // checkout. A remote revision cannot turn authenticated envelopes into text
  // while .gitattributes itself is being merged.
  const auto path = PathFromUtf8(git_repository_path(repo)) / "info" / "attributes";
  const auto info = path.parent_path();
  std::error_code ec;
  std::filesystem::create_directories(info, ec);
  if (ec || CheckReparsePoint(PathToUtf8(info)) != ReparseState::kNo) {
    return VXCORE_ERR_IO;
  }
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) return VXCORE_ERR_IO;
  std::string bytes;
  if (exists) {
    if (CheckReparsePoint(PathToUtf8(path)) != ReparseState::kNo) return VXCORE_ERR_IO;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return VXCORE_ERR_IO;
    const auto size = input.tellg();
    if (size < 0) return VXCORE_ERR_IO;
    bytes.resize(static_cast<size_t>(size));
    input.seekg(0);
    if (!bytes.empty()) input.read(&bytes[0], static_cast<std::streamsize>(bytes.size()));
    if (!input || input.peek() != std::char_traits<char>::eof() || input.bad()) {
      return VXCORE_ERR_IO;
    }
  }
  const std::string rule = "*.[vV][nN][eE] -text -diff -merge";
  std::string last_line;
  std::istringstream lines(bytes);
  for (std::string line; std::getline(lines, line);) {
    const auto first = line.find_first_not_of(" \t\r");
    if (first != std::string::npos && line[first] != '#') {
      const auto last = line.find_last_not_of(" \t\r");
      last_line = line.substr(first, last - first + 1);
    }
  }
  if (last_line != rule) {
    if (!bytes.empty() && bytes.back() != '\n') bytes.push_back('\n');
    bytes += rule + "\n";
    const auto error = WriteFileAtomic(path, bytes);
    if (error != VXCORE_OK) return error;
  }
  git_attr_cache_flush(repo);
  return VXCORE_OK;
}

// Drive a libgit2 rebase replay loop that has already been initialised
// (`git_rebase_init` performed, `rebase` non-null) and whose signature is
// owned by the caller. Steps repeatedly until either (a) `git_rebase_next`
// returns `GIT_ITEROVER` — at which point the rebase is finished, freed,
// and `*rebase_out` is reset to nullptr, or (b) the index ends up with
// conflicts after a step — at which point the rebase is LEFT in progress
// (caller's contract with ResolveConflict) and the supplied
// `on_conflict_result` value is returned verbatim.
//
// `allow_eapplied` toggles whether `git_rebase_commit` returning
// `GIT_EAPPLIED` (the resolution produced an empty commit, e.g. KeepRemote
// on an exact match) is treated as success. Fresh `RebaseOntoOrigin`
// replays never observe GIT_EAPPLIED so they pass `false`;
// `ContinueRebaseAfterResolution` passes `true`.
//
// NOTE: `rebase_out` is a BORROWED pointer managed by the caller
// (GitSyncBackend's rebase_in_progress_ member). The git_rebase_free()
// calls in this function are part of the borrowed-pointer contract and
// must NOT be replaced with RAII.
//
// Behaviour quirks preserved verbatim from the two pre-refactor call sites:
//   - On any non-iterover/non-conflict error, the rebase IS freed and
//     `*rebase_out` set to nullptr before returning. Caller does NOT need
//     to clean up.
//   - On conflict-hit, the rebase is INTENTIONALLY left in place — both
//     the in-memory handle and the on-disk `.git/rebase-merge/` state —
//     so the conflict resolver can `git_rebase_commit` after resolution.
//   - `git_error_clear()` is called on `GIT_ITEROVER` to match the
//     pre-refactor blocks (libgit2 leaves a non-fatal error string set).
VxCoreError DriveRebaseLoop(git_repository *repo, git_rebase **rebase_out, git_signature *sig,
                            bool allow_eapplied, VxCoreError on_conflict_result) {
  for (;;) {
    git_rebase_operation *op = nullptr;
    int rc = git_rebase_next(&op, *rebase_out);
    if (rc == GIT_ITEROVER) {
      git_error_clear();
      rc = git_rebase_finish(*rebase_out, sig);
      git_rebase_free(*rebase_out);  // BORROWED: keep as-is
      *rebase_out = nullptr;
      if (rc != 0) {
        return TranslateGitError(rc);
      }
      return VXCORE_OK;
    }
    if (rc != 0) {
      VxCoreError err = TranslateGitError(rc);
      git_rebase_free(*rebase_out);  // BORROWED: keep as-is
      *rebase_out = nullptr;
      return err;
    }

    git_index *raw_idx = nullptr;
    int irc = git_repository_index(&raw_idx, repo);
    git_indexPtr idx(raw_idx);
    if (irc != 0) {
      VxCoreError err = TranslateGitError(irc);
      git_rebase_free(*rebase_out);  // BORROWED: keep as-is
      *rebase_out = nullptr;
      return err;
    }
    bool has_conflicts = (git_index_has_conflicts(idx.get()) != 0);
    idx.reset();

    if (has_conflicts) {
      // LEAVE *rebase_out set; caller's ResolveConflict will resume.
      return on_conflict_result;
    }

    git_oid commit_oid;
    rc = git_rebase_commit(&commit_oid, *rebase_out, /*author=*/sig,
                           /*committer=*/sig, /*message_encoding=*/nullptr,
                           /*message=*/nullptr);
    if (rc != 0 && !(allow_eapplied && rc == GIT_EAPPLIED)) {
      VxCoreError err = TranslateGitError(rc);
      git_rebase_free(*rebase_out);  // BORROWED: keep as-is
      *rebase_out = nullptr;
      return err;
    }
    if (allow_eapplied) {
      git_error_clear();
    }
  }
}

// Check whether the repository index currently has any unresolved conflicts.
VxCoreError IndexHasConflicts(git_repository *repo, bool *out_has_conflicts) {
  *out_has_conflicts = false;
  git_index *raw_idx = nullptr;
  int rc = git_repository_index(&raw_idx, repo);
  git_indexPtr idx(raw_idx);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  *out_has_conflicts = (git_index_has_conflicts(idx.get()) != 0);
  return VXCORE_OK;
}

// Check whether tracked workdir files differ from the index (same condition as
// libgit2's rebase_ensure_not_dirty(..., /*check_workdir=*/true, ...)).
VxCoreError WorkdirHasUnstagedChanges(git_repository *repo, bool *out_dirty) {
  *out_dirty = false;
  git_diff_options diff_opts = GIT_DIFF_OPTIONS_INIT;
  diff_opts.ignore_submodules = GIT_SUBMODULE_IGNORE_UNTRACKED;
  git_diff *raw_diff = nullptr;
  int rc = git_diff_index_to_workdir(&raw_diff, repo, /*index=*/nullptr, &diff_opts);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  *out_dirty = (git_diff_num_deltas(raw_diff) > 0);
  git_diff_free(raw_diff);
  return VXCORE_OK;
}

// Check whether the index tree differs from HEAD's tree.
VxCoreError IndexTreeMatchesHead(git_repository *repo, bool *out_matches) {
  *out_matches = false;
  git_index *raw_idx = nullptr;
  int rc = git_repository_index(&raw_idx, repo);
  git_indexPtr idx(raw_idx);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_oid idx_tree_oid;
  rc = git_index_write_tree(&idx_tree_oid, idx.get());
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_object *raw_head_obj = nullptr;
  rc = git_revparse_single(&raw_head_obj, repo, "HEAD");
  git_objectPtr head_obj(raw_head_obj);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_commit *raw_head_commit = nullptr;
  rc = git_commit_lookup(&raw_head_commit, repo, git_object_id(head_obj.get()));
  git_commitPtr head_commit(raw_head_commit);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_tree *raw_head_tree = nullptr;
  rc = git_commit_tree(&raw_head_tree, head_commit.get());
  git_treePtr head_tree(raw_head_tree);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  const git_oid *head_tree_oid = git_tree_id(head_tree.get());
  *out_matches = (head_tree_oid != nullptr && git_oid_equal(head_tree_oid, &idx_tree_oid) != 0);
  return VXCORE_OK;
}

// Open an on-disk merge rebase into `*rebase_out` if `*rebase_out` is null.
VxCoreError EnsureRebaseHandleOpen(git_repository *repo, git_rebase **rebase_out) {
  if (*rebase_out != nullptr) {
    return VXCORE_OK;
  }
  int rc = git_rebase_open(rebase_out, repo, /*opts=*/nullptr);
  if (rc != 0) {
    *rebase_out = nullptr;
    return TranslateGitError(rc);
  }
  return VXCORE_OK;
}

// Free and null a borrowed git_rebase handle (without deleting on-disk state).
void ResetRebaseHandle(git_rebase **rebase_out) {
  if (*rebase_out != nullptr) {
    git_rebase_free(*rebase_out);
    *rebase_out = nullptr;
  }
}

// Build a libgit2 signature using the snapshotted author or VNote defaults.
VxCoreError MakePipelineSignature(const std::string &author_name, const std::string &author_email,
                                  git_signaturePtr *out_sig) {
  const char *user_name = author_name.empty() ? kDefaultAuthorName : author_name.c_str();
  const char *user_email = author_email.empty() ? kDefaultAuthorEmail : author_email.c_str();
  git_signature *raw_sig = nullptr;
  int rc = git_signature_now(&raw_sig, user_name, user_email);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  out_sig->reset(raw_sig);
  return VXCORE_OK;
}

// Validate that an on-disk rebase-merge state has intact identity before
// automatic recovery mutates any refs:
//   - HEAD is detached
//   - orig_head_name is a local branch (refs/heads/*) whose current OID still
//     matches git_rebase_orig_head_id (preserving compare-and-swap safety)
//   - current detached HEAD is equal to or a descendant of git_rebase_onto_id
VxCoreError ValidateRebaseRecoveryIdentity(git_repository *repo, git_rebase *rebase,
                                           git_oid *out_head_oid, git_oid *out_onto_oid) {
  int detached = git_repository_head_detached(repo);
  if (detached < 0) {
    return TranslateGitError(detached);
  }
  if (detached != 1) {
    VXCORE_LOG_ERROR(
        "RecoverUnfinishedRebase: HEAD is not detached during REBASE_MERGE; refusing recovery");
    return VXCORE_ERR_UNKNOWN;
  }

  const char *orig_head_name = git_rebase_orig_head_name(rebase);
  const git_oid *orig_head_id = git_rebase_orig_head_id(rebase);
  const git_oid *onto_id = git_rebase_onto_id(rebase);
  if (orig_head_name == nullptr || orig_head_id == nullptr || onto_id == nullptr ||
      std::strncmp(orig_head_name, "refs/heads/", 11) != 0) {
    VXCORE_LOG_ERROR(
        "RecoverUnfinishedRebase: missing or non-branch orig_head_name; refusing recovery");
    return VXCORE_ERR_UNKNOWN;
  }

  git_reference *raw_orig_ref = nullptr;
  int rc = git_reference_lookup(&raw_orig_ref, repo, orig_head_name);
  git_referencePtr orig_ref(raw_orig_ref);
  if (rc != 0) {
    VXCORE_LOG_ERROR("RecoverUnfinishedRebase: original branch '%s' lookup failed rc=%d",
                     orig_head_name, rc);
    return TranslateGitError(rc);
  }
  const git_oid *actual_orig_oid = git_reference_target(orig_ref.get());
  if (actual_orig_oid == nullptr || git_oid_equal(actual_orig_oid, orig_head_id) == 0) {
    VXCORE_LOG_ERROR(
        "RecoverUnfinishedRebase: original branch '%s' moved since rebase started; refusing "
        "recovery",
        orig_head_name);
    return VXCORE_ERR_UNKNOWN;
  }

  git_reference *raw_head_ref = nullptr;
  rc = git_repository_head(&raw_head_ref, repo);
  git_referencePtr head_ref(raw_head_ref);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  const git_oid *head_oid = git_reference_target(head_ref.get());
  if (head_oid == nullptr) {
    return VXCORE_ERR_UNKNOWN;
  }

  if (git_oid_equal(head_oid, onto_id) == 0) {
    int is_desc = git_graph_descendant_of(repo, head_oid, onto_id);
    if (is_desc < 0) {
      return TranslateGitError(is_desc);
    }
    if (is_desc == 0) {
      VXCORE_LOG_ERROR(
          "RecoverUnfinishedRebase: detached HEAD is not a descendant of onto commit; refusing "
          "recovery");
      return VXCORE_ERR_UNKNOWN;
    }
  }

  *out_head_oid = *head_oid;
  *out_onto_oid = *onto_id;
  return VXCORE_OK;
}

constexpr const char *kResolvedMarkerFile = "rebase-merge/vnote-resolved";

// Record that the user explicitly resolved the current rebase operation (keyed
// by the operation commit OID) inside the rebase-merge directory. Because
// libgit2 cleans up rebase-merge/ in git_rebase_finish(), this marker is
// automatically removed when the rebase finishes and only authorizes skipping
// the exact operation the user resolved (e.g. KeepRemote + deferred dirty
// workdir, even if the unrelated edit is later reverted).
VxCoreError WriteResolvedOperationMarker(const std::string &git_dir, const git_oid &op_oid) {
  char id_str[GIT_OID_MAX_HEXSIZE + 1];
  git_oid_tostr(id_str, sizeof(id_str), &op_oid);
  const std::string marker_path = git_dir + "/" + kResolvedMarkerFile;
  std::ofstream ofs(PathFromUtf8(marker_path), std::ios::binary | std::ios::trunc);
  if (!ofs) {
    return VXCORE_ERR_IO;
  }
  ofs << id_str << "\n";
  ofs.flush();
  ofs.close();
  if (!ofs || ofs.fail()) {
    return VXCORE_ERR_IO;
  }
  return VXCORE_OK;
}

// Check whether `rebase-merge/vnote-resolved` exists and matches `op_oid`.
bool HasResolvedOperationMarker(const std::string &git_dir, const git_oid &op_oid) {
  const std::string marker_path = git_dir + "/" + kResolvedMarkerFile;
  std::ifstream ifs(PathFromUtf8(marker_path), std::ios::binary);
  if (!ifs) {
    return false;
  }
  std::string line;
  if (!std::getline(ifs, line)) {
    return false;
  }
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
    line.pop_back();
  }
  char expected[GIT_OID_MAX_HEXSIZE + 1];
  git_oid_tostr(expected, sizeof(expected), &op_oid);
  return line == expected;
}

// Verify whether `current_op` has positive evidence of having been applied or
// explicitly resolved before advancing an empty (`index == HEAD`) rebase step:
//   1. An explicit `rebase-merge/vnote-resolved` marker matching `op->id`
//      (written when ContinueRebaseAfterResolution deferred a resolved step), OR
//   2. `op_commit` is genuinely empty relative to its first parent, OR
//   3. Every path changed by `op_commit` (relative to its first parent) already
//      matches `op_commit`'s post-image in `head_tree` (e.g. a previously
//      wedged KeepLocal resolution committed onto detached HEAD).
// Fails closed on any ambiguous state so an interrupted git_rebase_next() can
// never be silently dropped via GIT_EAPPLIED.
VxCoreError CurrentOperationHasPositiveEvidence(git_repository *repo, const std::string &git_dir,
                                                git_rebase *rebase, size_t current_op,
                                                const git_oid &head_oid, bool *out_verified) {
  *out_verified = false;
  git_rebase_operation *op = git_rebase_operation_byindex(rebase, current_op);
  if (op == nullptr) {
    return VXCORE_ERR_UNKNOWN;
  }

  if (HasResolvedOperationMarker(git_dir, op->id)) {
    *out_verified = true;
    return VXCORE_OK;
  }
  git_commit *raw_op_commit = nullptr;
  int rc = git_commit_lookup(&raw_op_commit, repo, &op->id);
  git_commitPtr op_commit(raw_op_commit);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_tree *raw_op_tree = nullptr;
  rc = git_commit_tree(&raw_op_tree, op_commit.get());
  git_treePtr op_tree(raw_op_tree);
  if (rc != 0) {
    return TranslateGitError(rc);
  }

  git_treePtr parent_tree;
  if (git_commit_parentcount(op_commit.get()) > 0) {
    git_commit *raw_parent = nullptr;
    rc = git_commit_parent(&raw_parent, op_commit.get(), 0);
    git_commitPtr parent(raw_parent);
    if (rc != 0) {
      return TranslateGitError(rc);
    }
    git_tree *raw_parent_tree = nullptr;
    rc = git_commit_tree(&raw_parent_tree, parent.get());
    parent_tree.reset(raw_parent_tree);
    if (rc != 0) {
      return TranslateGitError(rc);
    }
  }

  git_diff *raw_op_diff = nullptr;
  rc = git_diff_tree_to_tree(&raw_op_diff, repo, parent_tree.get(), op_tree.get(),
                             /*opts=*/nullptr);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  std::unique_ptr<git_diff, decltype(&git_diff_free)> op_diff(raw_op_diff, &git_diff_free);

  const size_t delta_count = git_diff_num_deltas(op_diff.get());
  if (delta_count == 0) {
    *out_verified = true;
    return VXCORE_OK;
  }

  git_commit *raw_head_commit = nullptr;
  rc = git_commit_lookup(&raw_head_commit, repo, &head_oid);
  git_commitPtr head_commit(raw_head_commit);
  if (rc != 0) {
    return TranslateGitError(rc);
  }
  git_tree *raw_head_tree = nullptr;
  rc = git_commit_tree(&raw_head_tree, head_commit.get());
  git_treePtr head_tree(raw_head_tree);
  if (rc != 0) {
    return TranslateGitError(rc);
  }

  auto entry_matches_target = [](git_tree *tree, const char *path, const git_oid &expected_oid,
                                 uint16_t expected_mode, bool expect_deleted) -> bool {
    if (tree == nullptr || path == nullptr) {
      return expect_deleted;
    }
    git_tree_entry *entry = nullptr;
    int lrc = git_tree_entry_bypath(&entry, tree, path);
    if (lrc == GIT_ENOTFOUND) {
      git_error_clear();
      return expect_deleted;
    }
    if (lrc != 0 || entry == nullptr) {
      git_error_clear();
      return false;
    }
    bool same = !expect_deleted && git_oid_equal(git_tree_entry_id(entry), &expected_oid) != 0 &&
                static_cast<uint16_t>(git_tree_entry_filemode(entry)) == expected_mode;
    git_tree_entry_free(entry);
    return same;
  };

  for (size_t i = 0; i < delta_count; ++i) {
    const git_diff_delta *delta = git_diff_get_delta(op_diff.get(), i);
    if (delta == nullptr) {
      continue;
    }
    const bool is_delete = (delta->status == GIT_DELTA_DELETED);
    const char *path = is_delete ? delta->old_file.path : delta->new_file.path;
    if (path == nullptr) {
      continue;
    }
    const git_oid target_oid = is_delete ? delta->old_file.id : delta->new_file.id;
    const uint16_t target_mode = is_delete ? delta->old_file.mode : delta->new_file.mode;

    if (!entry_matches_target(head_tree.get(), path, target_oid, target_mode, is_delete)) {
      return VXCORE_OK;
    }
  }

  *out_verified = true;
  return VXCORE_OK;
}

// Automatically finish a clean in-progress merge rebase at the start of
// RebaseOntoOrigin (after StageAll + CommitIndex have captured local edits).
// Handles:
//   - Deferred continuation when a prior ResolveConflict left unstaged tracked
//     edits in the workdir (now committed by StageAll/CommitIndex).
//   - Repos previously wedged on detached HEAD with leftover rebase-merge/ state
//     and 0+ user commits on detached HEAD.
// Refuses to advance when index == HEAD unless every path changed by the current
// operation has positive evidence of having been applied or resolved, preventing
// silent commit loss from an interrupted git_rebase_next().
VxCoreError RecoverUnfinishedRebaseIfClean(git_repository *repo, const std::string &git_dir,
                                           git_rebase **rebase_out, const std::string &author_name,
                                           const std::string &author_email) {
  if (git_repository_state(repo) != GIT_REPOSITORY_STATE_REBASE_MERGE) {
    ResetRebaseHandle(rebase_out);
    return VXCORE_OK;
  }

  bool has_conflicts = false;
  VxCoreError err = IndexHasConflicts(repo, &has_conflicts);
  if (err != VXCORE_OK) {
    return err;
  }
  if (has_conflicts) {
    return VXCORE_ERR_SYNC_CONFLICT;
  }

  err = EnsureRebaseHandleOpen(repo, rebase_out);
  if (err != VXCORE_OK) {
    return err;
  }

  git_oid head_oid;
  git_oid onto_oid;
  err = ValidateRebaseRecoveryIdentity(repo, *rebase_out, &head_oid, &onto_oid);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_out);
    return err;
  }

  git_signaturePtr sig;
  err = MakePipelineSignature(author_name, author_email, &sig);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_out);
    return err;
  }

  const size_t current_op = git_rebase_operation_current(*rebase_out);
  const size_t op_count = git_rebase_operation_entrycount(*rebase_out);
  if (current_op == GIT_REBASE_NO_OPERATION) {
    // Rebase was initialized on disk before the first git_rebase_next().
    return DriveRebaseLoop(repo, rebase_out, sig.get(),
                           /*allow_eapplied=*/true,
                           /*on_conflict_result=*/VXCORE_ERR_SYNC_CONFLICT);
  }
  if (current_op >= op_count) {
    VXCORE_LOG_ERROR(
        "RecoverUnfinishedRebase: invalid operation index %zu (count=%zu); refusing recovery",
        current_op, op_count);
    ResetRebaseHandle(rebase_out);
    return VXCORE_ERR_UNKNOWN;
  }

  bool index_matches_head = false;
  err = IndexTreeMatchesHead(repo, &index_matches_head);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_out);
    return err;
  }

  if (index_matches_head) {
    bool verified = false;
    err = CurrentOperationHasPositiveEvidence(repo, git_dir, *rebase_out, current_op, head_oid,
                                              &verified);
    if (err != VXCORE_OK) {
      ResetRebaseHandle(rebase_out);
      return err;
    }
    if (!verified) {
      VXCORE_LOG_ERROR(
          "RecoverUnfinishedRebase: pending rebase operation %zu/%zu lacks positive evidence "
          "of application with clean index; refusing to skip it",
          current_op + 1, op_count);
      ResetRebaseHandle(rebase_out);
      return VXCORE_ERR_UNKNOWN;
    }
  }

  git_oid commit_oid;
  int rc = git_rebase_commit(&commit_oid, *rebase_out, /*author=*/sig.get(),
                             /*committer=*/sig.get(), /*message_encoding=*/nullptr,
                             /*message=*/nullptr);
  if (rc != 0 && rc != GIT_EAPPLIED) {
    VxCoreError commit_err = TranslateGitError(rc);
    ResetRebaseHandle(rebase_out);
    return commit_err;
  }
  git_error_clear();

  return DriveRebaseLoop(repo, rebase_out, sig.get(),
                         /*allow_eapplied=*/true,
                         /*on_conflict_result=*/VXCORE_ERR_SYNC_CONFLICT);
}

// Snapshot author identity from a provider at pipeline-construction time.
// If the provider is null or declines, the snapshot fields stay empty
// (the consuming methods then fall back to kDefaultAuthorName/Email).
void SnapshotAuthor(ICredentialProvider *provider, const std::string &remote_url,
                    std::string *out_name, std::string *out_email) {
  if (provider == nullptr) {
    return;
  }
  SyncCredentials snapshot;
  if (provider->GetCredentials(remote_url, /*username_from_url=*/"x-access-token", &snapshot)) {
    *out_name = snapshot.author_name;
    *out_email = snapshot.author_email;
  }
}

}  // namespace

GitSyncPipeline::GitSyncPipeline(git_repository *repo, const std::string &git_dir,
                                 const std::string &root_folder, const SyncConfig &config,
                                 std::shared_ptr<ICredentialProvider> creds_provider,
                                 git_rebase **rebase_in_progress)
    : repo_(repo),
      git_dir_(git_dir),
      root_folder_(root_folder),
      config_(config),
      creds_provider_(std::move(creds_provider)),
      rebase_in_progress_(rebase_in_progress) {
  // Wave 6.3 F4.4: stable per-pipeline author identity snapshot. Defaults
  // to empty (-> built-in VNote defaults at use site) when no provider is
  // supplied or when the provider declines.
  SnapshotAuthor(creds_provider_.get(), config_.remote_url, &author_name_, &author_email_);
}

void GitSyncPipeline::SetCancellation(SyncCancellationPtr token) {
  cancellation_ = std::move(token);
}

// T18: open the repo-level config and force the four invariants. Caller holds
// op_mutex_ and has repo_ open. Returns the first failing translation, or
// VXCORE_OK on full success. RAII frees the cfg handle.
VxCoreError GitSyncPipeline::ApplyDefaultGitConfig() {
  GitSyncLog log("config", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  (void)git_dir_;
  (void)root_folder_;
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }
  git_config *raw_cfg = nullptr;
  int rc = git_repository_config(&raw_cfg, repo_);
  git_configPtr cfg(raw_cfg);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  const char *user_name = author_name_.empty() ? kDefaultAuthorName : author_name_.c_str();
  const char *user_email = author_email_.empty() ? kDefaultAuthorEmail : author_email_.c_str();

  // core.autocrlf is set as a string ("false") to match git's textual config
  // representation; the others are booleans.
  //
  // core.safecrlf MUST be pinned off for the same reason. Our own
  // .gitattributes declares `* text=auto eol=lf`, i.e. we deliberately
  // normalize CRLF -> LF on check-in. safecrlf turns that intended,
  // policy-declared normalization into a hard ERROR whenever the working-tree
  // file actually has CRLF ("CRLF would be replaced by LF in <path>"), which
  // aborts StageAll and fails the whole sync. Git for Windows ships
  // `core.safecrlf = true` in its SYSTEM gitconfig
  // (C:\Program Files\Git\etc\gitconfig), and a user's global `autocrlf=false`
  // does NOT override it — so whether sync works would otherwise depend on
  // which git installer the user happened to run. It is reliably reachable:
  // vx_notebook/config.json is written through a text-mode std::ofstream, so on
  // Windows it lands on disk with CRLF, and any note saved with CRLF endings
  // hits the same wall. safecrlf is a safety net for a human running `git add`
  // by hand; it has no business vetoing VNote's own declared EOL policy.
  rc = git_config_set_bool(cfg.get(), "core.filemode", 0);
  if (rc == 0) rc = git_config_set_string(cfg.get(), "core.autocrlf", "false");
  if (rc == 0) rc = git_config_set_string(cfg.get(), "core.safecrlf", "false");
  if (rc == 0) rc = git_config_set_bool(cfg.get(), "commit.gpgsign", 0);
  if (rc == 0) rc = git_config_set_string(cfg.get(), "user.name", user_name);
  if (rc == 0) rc = git_config_set_string(cfg.get(), "user.email", user_email);
  if (rc == 0) rc = git_ignore_add_rule(repo_, "vx_notebook/vx_sync/\n");
  if (rc == 0) rc = git_ignore_add_rule(repo_, "vx_notebook/vx_transfer/\n");

  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  return log.Finish(EnsureEncryptedAttributes(repo_));
}

// T17 helper: build a detached anonymous remote pointing at config_.remote_url
// (no repo needed), connect for fetch (with our credential callback), and
// ls-remote. Returns true iff at least one ref is advertised. On any libgit2
// failure we log and return false — the caller treats unreachable remotes as
// "no refs" so the both-non-empty guard does not falsely reject network
// hiccups.
bool GitSyncPipeline::RemoteHasRefs() {
  GitSyncLog log("remote-probe", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (config_.remote_url.empty()) {
    return log.FinishProbe(0, false);
  }

  std::string remote_url_for_call = config_.remote_url;
  {
    SyncCredentials cred_snapshot;
    if (creds_provider_ &&
        creds_provider_->GetCredentials(config_.remote_url, "x-access-token", &cred_snapshot) &&
        !cred_snapshot.personal_access_token.empty()) {
      remote_url_for_call =
          MaybeEmbedPatInUrl(config_.remote_url, cred_snapshot.personal_access_token);
    }
  }
  git_remote *raw_remote = nullptr;
  int rc = git_remote_create_detached(&raw_remote, remote_url_for_call.c_str());
  git_remotePtr remote(raw_remote);
  if (rc != 0) {
    const git_error *err = git_error_last();
    VXCORE_LOG_ERROR("RemoteHasRefs: git_remote_create_detached failed rc=%d: %s", rc,
                     (err && err->message) ? err->message : "(no message)");
    return log.FinishProbe(rc, false);
  }

  auto bundle = MakeRemoteCallbacks(creds_provider_.get(), config_.remote_url, cancellation_.get());
  git_remote_callbacks cb = bundle.callbacks;

  rc = git_remote_connect(remote.get(), GIT_DIRECTION_FETCH, &cb,
                          /*proxy_opts=*/nullptr, /*custom_headers=*/nullptr);
  if (rc != 0) {
    const git_error *err = git_error_last();
    VXCORE_LOG_ERROR("RemoteHasRefs: git_remote_connect failed rc=%d: %s", rc,
                     (err && err->message) ? err->message : "(no message)");
    log.CredentialSummary(bundle.payload.callback_attempts, rc);
    return log.FinishProbe(rc, false);
  }

  const git_remote_head **heads = nullptr;
  size_t n_heads = 0;
  rc = git_remote_ls(&heads, &n_heads, remote.get());
  bool has_refs = false;
  if (rc == 0) {
    has_refs = (n_heads > 0);
  } else {
    const git_error *err = git_error_last();
    VXCORE_LOG_ERROR("RemoteHasRefs: git_remote_ls failed rc=%d: %s", rc,
                     (err && err->message) ? err->message : "(no message)");
  }

  git_remote_disconnect(remote.get());
  log.CredentialSummary(bundle.payload.callback_attempts, rc);
  return log.FinishProbe(rc, has_refs);
}

// T21: stage every change under the working tree, then defensively scrub any
// path under vx_notebook/vx_sync/ or vx_notebook/vx_transfer/ from the index
// (the gitignore covers both,
// but we belt-and-brace because users may pass exclude_paths that override).
// Caller holds op_mutex_ and has repo_ open.
//
// libgit2 v1.7.x's git_index_add_all flat-out refuses any path under what it
// recognizes as a gitdir (returns "invalid path" with klass GIT_ERROR_INVALID
// the first time it walks vx_notebook/vx_sync/). To survive a missing or
// corrupted .gitignore we install a matched-path callback that skips those
// paths during the walk; the post-walk index scrub then mops up any stale
// entries (e.g. left over from a previous backend version that did stage
// them before this guard existed).
VxCoreError GitSyncPipeline::StageAll() {
  GitSyncLog log("stage", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  git_index *raw_idx = nullptr;
  int rc = git_repository_index(&raw_idx, repo_);
  git_indexPtr idx(raw_idx);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  // Only explicit conflict resolution may select an envelope. Staging the
  // checkout's copy here would silently turn a pending key conflict into a win.
  if (git_index_has_conflicts(idx.get())) {
    return log.Finish(VXCORE_ERR_SYNC_CONFLICT);
  }

  struct AddCbCtx {};
  auto add_cb = [](const char *path, const char *matched_pathspec, void *payload) -> int {
    (void)matched_pathspec;
    (void)payload;
    static const char *const kPrefixes[] = {"vx_notebook/vx_sync", "vx_notebook/vx_transfer"};
    if (path != nullptr &&
        std::any_of(std::begin(kPrefixes), std::end(kPrefixes), [path](const char *prefix) {
          const size_t size = std::strlen(prefix);
          return std::strncmp(path, prefix, size) == 0 && (path[size] == '\0' || path[size] == '/');
        })) {
      return 1;  // skip
    }
    return 0;  // include
  };

  rc = git_index_add_all(idx.get(), /*pathspec=*/nullptr, GIT_INDEX_ADD_DEFAULT, add_cb,
                         /*payload=*/nullptr);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  {
    size_t staged_count = git_index_entrycount(idx.get());
    VXCORE_LOG_DEBUG("GitSyncBackend::StageAll: index now has %zu entries", staged_count);
  }

  // Defensive removal: collect entry paths under vx_notebook/vx_sync first
  // (avoid mutating while iterating), then drop them by path/stage 0.
  static const std::vector<std::string> kExcludePrefixes = {"vx_notebook/vx_sync",
                                                            "vx_notebook/vx_transfer"};
  std::vector<std::string> to_remove;
  const size_t n = git_index_entrycount(idx.get());
  for (size_t i = 0; i < n; ++i) {
    const git_index_entry *e = git_index_get_byindex(idx.get(), i);
    if (e == nullptr || e->path == nullptr) {
      continue;
    }
    const std::string p(e->path);
    if (std::any_of(kExcludePrefixes.begin(), kExcludePrefixes.end(),
                    [&p](const std::string &prefix) {
                      return p.compare(0, prefix.size(), prefix) == 0 &&
                             (p.size() == prefix.size() || p[prefix.size()] == '/');
                    })) {
      to_remove.push_back(p);
    }
  }
  for (const auto &p : to_remove) {
    int rrc = git_index_remove(idx.get(), p.c_str(), /*stage=*/0);
    if (rrc != 0) {
      return log.Finish(TranslateGitError(rrc));
    }
  }

  rc = git_index_write(idx.get());
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  return log.Finish(VXCORE_OK);
}

// T22: if the index's tree differs from HEAD's tree, create a commit on HEAD
// using author_name_/author_email_ (or the VNote defaults). If HEAD doesn't
// exist yet (initial commit), the new commit becomes the root.
// Returns VXCORE_OK both when a commit was made and when there was nothing
// to commit (empty-commit suppression).
VxCoreError GitSyncPipeline::CommitIndex(const std::string &message, bool *out_did_commit) {
  GitSyncLog log("commit", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (out_did_commit != nullptr) {
    *out_did_commit = false;
  }
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  git_oid tree_oid;
  {
    git_index *raw_idx = nullptr;
    int rc = git_repository_index(&raw_idx, repo_);
    git_indexPtr idx(raw_idx);
    if (rc != 0) {
      return log.Finish(TranslateGitError(rc));
    }

    rc = git_index_write_tree(&tree_oid, idx.get());
    if (rc != 0) {
      return log.Finish(TranslateGitError(rc));
    }
  }

  // Look up parent commit + its tree (if HEAD resolves) so we can suppress
  // empty commits and supply a parent to git_commit_create.
  git_commitPtr parent_commit;
  bool have_parent = false;
  {
    git_object *raw_parent_obj = nullptr;
    int head_rc = git_revparse_single(&raw_parent_obj, repo_, "HEAD");
    git_objectPtr parent_obj(raw_parent_obj);
    if (head_rc == 0) {
      git_commit *raw_parent_commit = nullptr;
      int rc = git_commit_lookup(&raw_parent_commit, repo_, git_object_id(parent_obj.get()));
      parent_commit.reset(raw_parent_commit);
      if (rc != 0) {
        return log.Finish(TranslateGitError(rc));
      }
      have_parent = true;

      // Compare trees; suppress empty commit when identical.
      git_tree *raw_parent_tree = nullptr;
      rc = git_commit_tree(&raw_parent_tree, parent_commit.get());
      git_treePtr parent_tree(raw_parent_tree);
      if (rc != 0) {
        return log.Finish(TranslateGitError(rc));
      }
      const git_oid *parent_tree_oid = git_tree_id(parent_tree.get());
      if (parent_tree_oid != nullptr && git_oid_equal(parent_tree_oid, &tree_oid) != 0) {
        return log.Finish(VXCORE_OK);  // Nothing to commit.
      }
    } else {
      // No HEAD yet — initial commit. Clear the "not found" libgit2 state so
      // a later TranslateGitError doesn't pick it up.
      git_error_clear();
    }
  }

  const char *user_name = author_name_.empty() ? kDefaultAuthorName : author_name_.c_str();
  const char *user_email = author_email_.empty() ? kDefaultAuthorEmail : author_email_.c_str();

  git_signature *raw_sig = nullptr;
  int rc = git_signature_now(&raw_sig, user_name, user_email);
  git_signaturePtr sig(raw_sig);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  git_tree *raw_tree = nullptr;
  rc = git_tree_lookup(&raw_tree, repo_, &tree_oid);
  git_treePtr tree(raw_tree);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  // Use the array form: MSVC ARM64 miscompiles git_commit_create_v's va_start.
  git_oid commit_oid;
  const git_commit *parents[] = {parent_commit.get()};
  rc = git_commit_create(&commit_oid, repo_, "HEAD", sig.get(), sig.get(),
                         /*message_encoding=*/nullptr, message.c_str(), tree.get(),
                         have_parent ? 1 : 0, parents);

  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  if (out_did_commit != nullptr) {
    *out_did_commit = true;
  }
  return log.Finish(VXCORE_OK);
}

// T23: fetch refs from origin with the credential callback wired in so
// PAT-authenticated remotes work. Caller holds op_mutex_ and has repo_ open.
VxCoreError GitSyncPipeline::FetchOrigin() {
  GitSyncLog log("fetch", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  git_remote *raw_remote = nullptr;
  int rc = git_remote_lookup(&raw_remote, repo_, "origin");
  git_remotePtr remote(raw_remote);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  git_fetch_options fopts = GIT_FETCH_OPTIONS_INIT;
  // OPTION C WORKAROUND: override remote URL with PAT-embedded version for
  // this libgit2 operation only. Bypasses credential-callback issues on
  // Windows WinHTTP transport against real GitHub HTTPS. The on-disk
  // remote.origin.url config is UNCHANGED.
  {
    SyncCredentials cred_snapshot;
    if (creds_provider_ &&
        creds_provider_->GetCredentials(config_.remote_url, "x-access-token", &cred_snapshot) &&
        !cred_snapshot.personal_access_token.empty()) {
      const std::string embedded_url =
          MaybeEmbedPatInUrl(config_.remote_url, cred_snapshot.personal_access_token);
      if (embedded_url != config_.remote_url) {
        const int set_rc = git_remote_set_instance_url(remote.get(), embedded_url.c_str());
        if (set_rc != 0) {
          VXCORE_LOG_WARN(
              "FetchOrigin: git_remote_set_instance_url failed rc=%d, falling back to callback "
              "path",
              set_rc);
        }
      }
    }
  }
  auto bundle = MakeRemoteCallbacks(creds_provider_.get(), config_.remote_url, cancellation_.get());
  fopts.callbacks = bundle.callbacks;

  rc = git_remote_fetch(remote.get(), /*refspecs=*/nullptr, &fopts, "vnote sync fetch");
  log.CredentialSummary(bundle.payload.callback_attempts, rc);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  return log.Finish(VXCORE_OK);
}

// T24: rebase the current local branch onto origin/<branch>.
VxCoreError GitSyncPipeline::RebaseOntoOrigin() {
  GitSyncLog log("rebase", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  // Recover any clean unfinished rebase-merge before inspecting HEAD/branch
  // (e.g. deferred continuation after dirty-workdir conflict resolution or a
  // repo previously wedged on detached HEAD with leftover rebase-merge/).
  VxCoreError rec_err = RecoverUnfinishedRebaseIfClean(repo_, git_dir_, rebase_in_progress_,
                                                       author_name_, author_email_);
  if (rec_err != VXCORE_OK) {
    return log.Finish(rec_err);
  }

  int detached = git_repository_head_detached(repo_);
  if (detached < 0) {
    return log.Finish(TranslateGitError(detached));
  }
  if (detached == 1) {
    VXCORE_LOG_ERROR("RebaseOntoOrigin: HEAD is detached; cannot determine target branch");
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  // Resolve current HEAD ref. UNBORNBRANCH means there are no local commits
  // yet (e.g. fresh init+empty remote) — nothing to rebase.
  git_reference *raw_head_ref = nullptr;
  int rc = git_repository_head(&raw_head_ref, repo_);
  if (rc == GIT_EUNBORNBRANCH) {
    git_error_clear();
    return log.Finish(VXCORE_OK);
  }
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  git_referencePtr head_ref(raw_head_ref);

  const char *branch_short = git_reference_shorthand(head_ref.get());
  if (branch_short == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }
  std::string remote_ref_name = std::string("refs/remotes/origin/") + branch_short;

  git_reference *raw_remote_ref = nullptr;
  rc = git_reference_lookup(&raw_remote_ref, repo_, remote_ref_name.c_str());
  if (rc == GIT_ENOTFOUND) {
    // No upstream tracking ref yet — push will publish the branch later.
    git_error_clear();
    return log.Finish(VXCORE_OK);
  }
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  git_referencePtr remote_ref(raw_remote_ref);

  // ===== Pre-check: skip rebase if not needed =====
  // libgit2's git_rebase_init unconditionally resets the working tree to the
  // onto commit BEFORE replaying — even when there's nothing to replay. When
  // it then fails mid-flight (e.g., GIT_ELOCKED on internal HEAD updates),
  // the working tree is left mid-reset with files deleted. Avoid the whole
  // class of failures by detecting trivial cases via merge-base.
  const git_oid *local_oid = git_reference_target(head_ref.get());
  const git_oid *remote_oid = git_reference_target(remote_ref.get());
  if (local_oid == nullptr || remote_oid == nullptr) {
    VXCORE_LOG_WARN("RebaseOntoOrigin: null OID from reference target, falling through");
  } else {
    git_oid merge_base_oid;
    int mb_rc = git_merge_base(&merge_base_oid, repo_, local_oid, remote_oid);
    if (mb_rc == 0) {
      const bool base_eq_local = (git_oid_cmp(&merge_base_oid, local_oid) == 0);
      const bool base_eq_remote = (git_oid_cmp(&merge_base_oid, remote_oid) == 0);

      if (base_eq_local && base_eq_remote) {
        VXCORE_LOG_DEBUG("RebaseOntoOrigin: in sync (local == remote), skipping rebase");
        return log.Finish(VXCORE_OK);
      }
      if (base_eq_remote && !base_eq_local) {
        VXCORE_LOG_DEBUG(
            "RebaseOntoOrigin: local ahead of remote (no rebase needed, push will publish)");
        return log.Finish(VXCORE_OK);
      }
      if (base_eq_local && !base_eq_remote) {
        VXCORE_LOG_DEBUG("RebaseOntoOrigin: remote ahead of local (fast-forward)");
        git_object *raw_remote_obj = nullptr;
        int lookup_rc = git_object_lookup(&raw_remote_obj, repo_, remote_oid, GIT_OBJECT_COMMIT);
        git_objectPtr remote_obj(raw_remote_obj);
        if (lookup_rc != 0) {
          return log.Finish(TranslateGitError(lookup_rc));
        }
        git_checkout_options co_opts = GIT_CHECKOUT_OPTIONS_INIT;
        co_opts.checkout_strategy = GIT_CHECKOUT_FORCE;
        int co_rc = git_checkout_tree(repo_, remote_obj.get(), &co_opts);
        if (co_rc != 0) {
          return log.Finish(TranslateGitError(co_rc));
        }
        git_reference *raw_new_local_ref = nullptr;
        int set_rc = git_reference_set_target(&raw_new_local_ref, head_ref.get(), remote_oid,
                                              "vnote: fast-forward to origin");
        git_referencePtr new_local_ref(raw_new_local_ref);
        if (set_rc != 0) {
          return log.Finish(TranslateGitError(set_rc));
        }
        return log.Finish(VXCORE_OK);
      }
      VXCORE_LOG_DEBUG("RebaseOntoOrigin: true divergence detected, running rebase");
    } else if (mb_rc == GIT_ENOTFOUND) {
      git_error_clear();
      VXCORE_LOG_DEBUG("RebaseOntoOrigin: no merge-base (unrelated histories), running rebase");
    } else {
      VXCORE_LOG_WARN("RebaseOntoOrigin: git_merge_base failed rc=%d, falling through", mb_rc);
    }
  }
  // ===== End pre-check =====

  git_annotated_commit *raw_local_anno = nullptr;
  rc = git_annotated_commit_from_ref(&raw_local_anno, repo_, head_ref.get());
  git_annotated_commitPtr local_anno(raw_local_anno);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  git_annotated_commit *raw_remote_anno = nullptr;
  rc = git_annotated_commit_from_ref(&raw_remote_anno, repo_, remote_ref.get());
  git_annotated_commitPtr remote_anno(raw_remote_anno);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  rc = git_rebase_init(rebase_in_progress_, repo_, local_anno.get(), remote_anno.get(),
                       /*onto=*/nullptr, /*opts=*/nullptr);
  // local_anno / remote_anno / refs RAII-freed at scope exit.
  if (rc != 0) {
    *rebase_in_progress_ = nullptr;
    return log.Finish(TranslateGitError(rc));
  }

  // Default signature for new commits created during rebase replay.
  const char *user_name = author_name_.empty() ? kDefaultAuthorName : author_name_.c_str();
  const char *user_email = author_email_.empty() ? kDefaultAuthorEmail : author_email_.c_str();
  git_signature *raw_sig = nullptr;
  rc = git_signature_now(&raw_sig, user_name, user_email);
  git_signaturePtr sig(raw_sig);
  if (rc != 0) {
    git_rebase_free(*rebase_in_progress_);  // BORROWED: keep as-is
    *rebase_in_progress_ = nullptr;
    return log.Finish(TranslateGitError(rc));
  }

  // Replay each rebase operation. On conflict, leave rebase_in_progress_
  // set so ResolveConflict can resume (the on-disk rebase state under
  // .git/rebase-merge is also preserved).
  return log.Finish(DriveRebaseLoop(repo_, rebase_in_progress_, sig.get(),
                                    /*allow_eapplied=*/false,
                                    /*on_conflict_result=*/VXCORE_ERR_SYNC_CONFLICT));
}

// T25: push the current branch back to origin. Refspec is built explicitly
// from git_repository_head's shorthand to avoid relying on configured
// upstream tracking. Caller must hold op_mutex_ and have repo_ open.
VxCoreError GitSyncPipeline::PushOrigin() {
  GitSyncLog log("push", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  git_remote *raw_remote = nullptr;
  int rc = git_remote_lookup(&raw_remote, repo_, "origin");
  git_remotePtr remote(raw_remote);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }

  git_push_options popts = GIT_PUSH_OPTIONS_INIT;
  // OPTION C WORKAROUND: override remote URL with PAT-embedded version for
  // this libgit2 push only. Same rationale as FetchOrigin above.
  {
    SyncCredentials cred_snapshot;
    if (creds_provider_ &&
        creds_provider_->GetCredentials(config_.remote_url, "x-access-token", &cred_snapshot) &&
        !cred_snapshot.personal_access_token.empty()) {
      const std::string embedded_url =
          MaybeEmbedPatInUrl(config_.remote_url, cred_snapshot.personal_access_token);
      if (embedded_url != config_.remote_url) {
        const int set_rc = git_remote_set_instance_url(remote.get(), embedded_url.c_str());
        if (set_rc != 0) {
          VXCORE_LOG_WARN(
              "PushOrigin: git_remote_set_instance_url failed rc=%d, falling back to callback path",
              set_rc);
        }
      }
    }
  }
  auto bundle = MakeRemoteCallbacks(creds_provider_.get(), config_.remote_url, cancellation_.get());
  popts.callbacks = bundle.callbacks;

  int detached = git_repository_head_detached(repo_);
  if (detached < 0) {
    return log.Finish(TranslateGitError(detached));
  }
  if (detached == 1) {
    VXCORE_LOG_ERROR("PushOrigin: HEAD is detached; refusing to push refs/heads/HEAD");
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  git_reference *raw_head_ref = nullptr;
  rc = git_repository_head(&raw_head_ref, repo_);
  git_referencePtr head_ref(raw_head_ref);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  const char *branch_short = git_reference_shorthand(head_ref.get());
  if (branch_short == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }
  std::string refspec = std::string("refs/heads/") + branch_short + ":refs/heads/" + branch_short;
  head_ref.reset();

  // git_strarray takes a non-const char**; refspec.data() is valid since C++17.
  char *arr[1] = {refspec.data()};
  git_strarray refspecs = {arr, 1};

  rc = git_remote_push(remote.get(), &refspecs, &popts);
  log.CredentialSummary(bundle.payload.callback_attempts, rc);
  if (rc != 0) {
    return log.Finish(TranslateGitError(rc));
  }
  return log.Finish(VXCORE_OK);
}

// T29-T32: continue an in-progress rebase after the caller has staged the
// resolved file and removed the conflict from the index. Returns OK if no
// rebase is in progress (idempotent). On a fresh conflict during replay,
// leaves rebase_in_progress_ set and returns OK so the caller can resolve
// the next conflict (matches RebaseOntoOrigin's "leave it for ResolveConflict
// to resume" contract — but ResolveConflict signals OK because the user's
// requested resolution did succeed; the next GetConflicts call will surface
// the remaining unresolved files).
VxCoreError GitSyncPipeline::ContinueRebaseAfterResolution() {
  GitSyncLog log("continue-rebase", repo_ != nullptr ? static_cast<void *>(repo_) : this);
  if (repo_ == nullptr) {
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }
  if (git_repository_state(repo_) != GIT_REPOSITORY_STATE_REBASE_MERGE) {
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(VXCORE_OK);
  }

  // Multi-file conflict in a single rebase commit: callers resolve files one by
  // one and invoke ContinueRebaseAfterResolution after each. Wait until the
  // final conflict entry is cleared from the index before committing/advancing.
  bool has_conflicts = false;
  VxCoreError err = IndexHasConflicts(repo_, &has_conflicts);
  if (err != VXCORE_OK) {
    return log.Finish(err);
  }
  if (has_conflicts) {
    return log.Finish(VXCORE_OK);
  }

  // Reopen the on-disk rebase session when the in-memory handle was lost across
  // a restart (OpenExistingRepo does not eagerly open rebase_in_progress_).
  err = EnsureRebaseHandleOpen(repo_, rebase_in_progress_);
  if (err != VXCORE_OK) {
    return log.Finish(err);
  }

  // Validate rebase identity and current operation bounds before mutating HEAD
  // (guards against externally moved/reattached branches or corrupt msgnum).
  git_oid head_oid;
  git_oid onto_oid;
  err = ValidateRebaseRecoveryIdentity(repo_, *rebase_in_progress_, &head_oid, &onto_oid);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(err);
  }
  const size_t current_op = git_rebase_operation_current(*rebase_in_progress_);
  const size_t op_count = git_rebase_operation_entrycount(*rebase_in_progress_);
  if (current_op == GIT_REBASE_NO_OPERATION || current_op >= op_count) {
    VXCORE_LOG_ERROR(
        "ContinueRebaseAfterResolution: invalid current operation index %zu (count=%zu)",
        current_op, op_count);
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(VXCORE_ERR_UNKNOWN);
  }

  // If unrelated tracked files have unstaged workdir edits, libgit2's
  // git_rebase_commit fails with GIT_EUNMERGED ("unstaged changes exist in
  // workdir"). Record explicit resolution of this operation in rebase-merge/
  // and defer continuation to the immediately following Sync (StageAll +
  // CommitIndex + RebaseOntoOrigin recovery) instead of failing resolution.
  bool workdir_dirty = false;
  err = WorkdirHasUnstagedChanges(repo_, &workdir_dirty);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(err);
  }
  if (workdir_dirty) {
    git_rebase_operation *op = git_rebase_operation_byindex(*rebase_in_progress_, current_op);
    if (op == nullptr) {
      ResetRebaseHandle(rebase_in_progress_);
      return log.Finish(VXCORE_ERR_UNKNOWN);
    }
    VxCoreError mark_err = WriteResolvedOperationMarker(git_dir_, op->id);
    if (mark_err != VXCORE_OK) {
      ResetRebaseHandle(rebase_in_progress_);
      return log.Finish(mark_err);
    }
    VXCORE_LOG_INFO(
        "ContinueRebaseAfterResolution: unstaged tracked edits in workdir; recorded resolution "
        "marker and deferring rebase continuation to next staged sync");
    return log.Finish(VXCORE_OK);
  }

  git_signaturePtr sig;
  err = MakePipelineSignature(author_name_, author_email_, &sig);
  if (err != VXCORE_OK) {
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(err);
  }
  // Commit the just-resolved operation. GIT_EAPPLIED means the resolution
  // produced an empty commit (e.g. KeepRemote on an exact match) — treat as
  // success and continue.
  git_oid commit_oid;
  int rc = git_rebase_commit(&commit_oid, *rebase_in_progress_, /*author=*/sig.get(),
                             /*committer=*/sig.get(), /*message_encoding=*/nullptr,
                             /*message=*/nullptr);
  if (rc != 0 && rc != GIT_EAPPLIED) {
    VxCoreError commit_err = TranslateGitError(rc);
    ResetRebaseHandle(rebase_in_progress_);
    return log.Finish(commit_err);
  }
  git_error_clear();

  return log.Finish(DriveRebaseLoop(repo_, rebase_in_progress_, sig.get(),
                                    /*allow_eapplied=*/true,
                                    /*on_conflict_result=*/VXCORE_OK));
}

}  // namespace vxcore
