// T29-T32 of git-sync-backend plan: GetConflicts + ResolveConflict variants.
// Setup pattern mirrors test_git_rebase_conflict_surfaces in
// test_git_sync_roundtrip.cpp: clone, modify same line locally + push
// different content via push_follow_up_commit, then FetchOriginForTesting +
// RebaseOntoOriginForTesting -> SYNC_CONFLICT.

#include <git2.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "sync/git/git_conflict_resolver.h"
#include "sync/git/git_handles.h"
#include "sync/git/git_sync_backend.h"
#include "sync/git/git_sync_pipeline.h"
#include "sync/git/libgit2_init.h"
#include "sync/sync_types.h"
#include "test_git_sync_helpers.h"
#include "test_utils.h"
#include "utils/file_utils.h"
#include "vxcore/vxcore_types.h"

namespace {

// This direct-compile target never creates a vxcore context or links vxcore.dll.
void vxcore_set_test_mode(int) {}

void write_file_at(const std::string &abs_path, const std::string &content) {
  std::filesystem::create_directories(vxcore::PathFromUtf8(abs_path).parent_path());
  std::ofstream ofs(vxcore::PathFromUtf8(abs_path), std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file_at(const std::string &abs_path) {
  std::ifstream ifs(vxcore::PathFromUtf8(abs_path), std::ios::binary);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

// Mirror push_follow_up_commit from test_git_sync_roundtrip.cpp so we can
// drive the bare repo onto a divergent line and force a real conflict.
void push_follow_up_commit(const std::string &bare_path, const std::string &rel_file,
                           const std::string &content, const std::string &commit_msg) {
  vxcore::LibGit2Init guard;

  std::filesystem::path tmp_root = std::filesystem::temp_directory_path();
  std::filesystem::path workdir = tmp_root / ("vxcore_followup_" + std::to_string(std::rand()));
  {
    std::error_code ec;
    std::filesystem::remove_all(workdir, ec);
    (void)ec;
  }

  std::error_code ec;
  std::filesystem::path bare_abs =
      std::filesystem::absolute(std::filesystem::u8path(bare_path), ec);
  std::string bare_abs_str = ec ? bare_path : bare_abs.string();
  std::string url = std::string("file:///") + bare_abs_str;
  for (auto &c : url) {
    if (c == '\\') c = '/';
  }
  if (url.compare(0, 9, "file:////") == 0) {
    url.erase(7, 1);
  }

  git_repository *repo = nullptr;
  git_repository_init_options iopts = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  if (git_repository_init_options_init(&iopts, GIT_REPOSITORY_INIT_OPTIONS_VERSION) != 0) {
    throw std::runtime_error("init_options_init");
  }
  iopts.flags = GIT_REPOSITORY_INIT_MKDIR | GIT_REPOSITORY_INIT_MKPATH;
  iopts.initial_head = "main";
  if (git_repository_init_ext(&repo, workdir.string().c_str(), &iopts) != 0) {
    throw std::runtime_error("init_ext(followup workdir)");
  }

  git_remote *origin = nullptr;
  if (git_remote_create(&origin, repo, "origin", url.c_str()) != 0) {
    git_repository_free(repo);
    throw std::runtime_error("remote_create");
  }

  git_fetch_options fopts = GIT_FETCH_OPTIONS_INIT;
  if (git_remote_fetch(origin, nullptr, &fopts, "followup fetch") != 0) {
    const git_error *e = git_error_last();
    std::string msg = std::string("remote_fetch: ") + ((e && e->message) ? e->message : "unknown");
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error(msg);
  }

  git_reference *ref = nullptr;
  if (git_reference_lookup(&ref, repo, "refs/remotes/origin/main") != 0) {
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("ref_lookup origin/main");
  }
  git_object *parent_obj = nullptr;
  if (git_reference_peel(&parent_obj, ref, GIT_OBJECT_COMMIT) != 0) {
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("reference_peel");
  }
  git_commit *parent_commit = nullptr;
  if (git_commit_lookup(&parent_commit, repo, git_object_id(parent_obj)) != 0) {
    git_object_free(parent_obj);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("commit_lookup parent");
  }
  git_object_free(parent_obj);

  git_tree *parent_tree = nullptr;
  if (git_commit_tree(&parent_tree, parent_commit) != 0) {
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("commit_tree(parent)");
  }
  git_checkout_options copts = GIT_CHECKOUT_OPTIONS_INIT;
  copts.checkout_strategy = GIT_CHECKOUT_FORCE;
  if (git_checkout_tree(repo, reinterpret_cast<git_object *>(parent_tree), &copts) != 0) {
    git_tree_free(parent_tree);
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("checkout_tree(parent)");
  }
  git_tree_free(parent_tree);

  std::filesystem::path file_full = workdir / rel_file;
  std::filesystem::create_directories(file_full.parent_path());
  {
    std::ofstream ofs(file_full, std::ios::binary | std::ios::trunc);
    ofs << content;
  }

  git_index *idx = nullptr;
  if (git_repository_index(&idx, repo) != 0) {
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("repository_index");
  }
  std::string rel_norm = rel_file;
  for (auto &c : rel_norm) {
    if (c == '\\') c = '/';
  }
  if (git_index_add_bypath(idx, rel_norm.c_str()) != 0 || git_index_write(idx) != 0) {
    git_index_free(idx);
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("index_add/write");
  }
  git_oid tree_oid;
  if (git_index_write_tree(&tree_oid, idx) != 0) {
    git_index_free(idx);
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("index_write_tree");
  }
  git_index_free(idx);

  git_tree *tree = nullptr;
  if (git_tree_lookup(&tree, repo, &tree_oid) != 0) {
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("tree_lookup");
  }

  git_signature *sig = nullptr;
  if (git_signature_now(&sig, "Followup", "followup@helper.local") != 0) {
    git_tree_free(tree);
    git_commit_free(parent_commit);
    git_reference_free(ref);
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("signature_now");
  }

  git_oid commit_oid;
  const git_commit *parents[1] = {parent_commit};
  int rc = git_commit_create(&commit_oid, repo, "refs/heads/main", sig, sig, nullptr,
                             commit_msg.c_str(), tree, 1, parents);
  git_signature_free(sig);
  git_tree_free(tree);
  git_commit_free(parent_commit);
  git_reference_free(ref);
  if (rc != 0) {
    git_remote_free(origin);
    git_repository_free(repo);
    throw std::runtime_error("commit_create(followup)");
  }

  git_push_options popts = GIT_PUSH_OPTIONS_INIT;
  char refspec_buf[] = "refs/heads/main:refs/heads/main";
  char *refspecs_arr[] = {refspec_buf};
  git_strarray refspecs = {refspecs_arr, 1};
  rc = git_remote_push(origin, &refspecs, &popts);
  git_remote_free(origin);
  git_repository_free(repo);
  {
    std::error_code rec;
    std::filesystem::remove_all(workdir, rec);
    (void)rec;
  }
  if (rc != 0) {
    const git_error *e = git_error_last();
    throw std::runtime_error(std::string("remote_push(followup): ") +
                             ((e && e->message) ? e->message : "unknown"));
  }
}

// Drive a backend into a SYNC_CONFLICT state on note.md.
// On return, GetConflicts will surface "note.md" as the unresolved file.
// |local_content| and |remote_content| are written to the same file with the
// same starting base content so the rebase has a real text conflict.
void setup_conflicted_backend(vxcore::GitSyncBackend &backend, const std::string &bare_path,
                              const std::string &notebook_root, const std::string &local_content,
                              const std::string &remote_content) {
  const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
  vxcore_test::commit_file(bare_path, "note.md", "base line\n", "init");

  vxcore::SyncConfig config;
  config.backend = "git";
  config.remote_url = bare_url;
  config.auto_sync_enabled = true;

  if (backend.Initialize(notebook_root, config) != VXCORE_OK) {
    throw std::runtime_error("setup: Initialize failed");
  }

  write_file_at(notebook_root + "/note.md", local_content);
  if (backend.MakePipeline()->StageAll() != VXCORE_OK) {
    throw std::runtime_error("setup: StageAll failed");
  }
  if (backend.MakePipeline()->CommitIndex("local edit") != VXCORE_OK) {
    throw std::runtime_error("setup: CommitIndex failed");
  }

  push_follow_up_commit(bare_path, "note.md", remote_content, "remote edit");

  if (backend.MakePipeline()->FetchOrigin() != VXCORE_OK) {
    throw std::runtime_error("setup: FetchOrigin failed");
  }
  if (backend.MakePipeline()->RebaseOntoOrigin() != VXCORE_ERR_SYNC_CONFLICT) {
    throw std::runtime_error("setup: rebase did not surface conflict");
  }
}

// T29: GetConflicts after rebase enumerates the unresolved file with
// reasonable metadata.
int test_git_get_conflicts_after_rebase() {
  std::cout << "  Running test_git_get_conflicts_after_rebase..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_get_bare");
  const std::string notebook_root = get_test_path("git_conf_get_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    vxcore::GitSyncBackend backend;
    setup_conflicted_backend(backend, bare_path, notebook_root, "local edit\n", "remote edit\n");

    std::vector<vxcore::SyncConflictInfo> conflicts;
    ASSERT_EQ(backend.GetConflicts(conflicts), VXCORE_OK);
    ASSERT_EQ(conflicts.size(), static_cast<size_t>(1));
    ASSERT_EQ(conflicts[0].path, std::string("note.md"));
    ASSERT_FALSE(conflicts[0].is_binary);
    ASSERT_TRUE(conflicts[0].can_keep_both);
    ASSERT_TRUE(conflicts[0].remote_modified_utc > 0);
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_get_conflicts_after_rebase passed" << std::endl;
  return 0;
}

// T30: kKeepBoth writes the LOCAL content into a file.sync-conflict-<ts>.md
// sibling, overwrites the original with REMOTE content, and clears the
// conflict from the index. After ContinueRebaseAfterResolution the rebase
// finishes (no further conflicts) so HEAD has advanced.
int test_git_resolve_keep_both_creates_conflict_file() {
  std::cout << "  Running test_git_resolve_keep_both_creates_conflict_file..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_kb_bare");
  const std::string notebook_root = get_test_path("git_conf_kb_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    vxcore::GitSyncBackend backend;
    setup_conflicted_backend(backend, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");

    ASSERT_EQ(backend.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepBoth),
              VXCORE_OK);

    // Original file now holds REMOTE content.
    const std::string note_body = read_file_at(notebook_root + "/note.md");
    ASSERT_EQ(note_body, std::string("REMOTE\n"));

    // A sibling note.sync-conflict-<ts>.md exists with LOCAL content.
    bool found_conflict_file = false;
    for (auto &entry : std::filesystem::directory_iterator(vxcore::PathFromUtf8(notebook_root))) {
      const std::string name = entry.path().filename().u8string();
      if (name.rfind("note.sync-conflict-", 0) == 0 &&
          name.size() > std::strlen("note.sync-conflict-")) {
        const std::string body = read_file_at(notebook_root + "/" + name);
        if (body == "LOCAL\n") {
          found_conflict_file = true;
        }
        break;
      }
    }
    ASSERT_TRUE(found_conflict_file);

    // Conflicts list should now be empty.
    std::vector<vxcore::SyncConflictInfo> remaining;
    ASSERT_EQ(backend.GetConflicts(remaining), VXCORE_OK);
    ASSERT_TRUE(remaining.empty());
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_keep_both_creates_conflict_file passed" << std::endl;
  return 0;
}

// T31: kKeepLocal stages the workdir copy and clears the conflict. Original
// file is unchanged on disk.
int test_git_resolve_keep_local() {
  std::cout << "  Running test_git_resolve_keep_local..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_kl_bare");
  const std::string notebook_root = get_test_path("git_conf_kl_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    vxcore::GitSyncBackend backend;
    setup_conflicted_backend(backend, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");

    ASSERT_EQ(backend.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepLocal),
              VXCORE_OK);

    const std::string note_body = read_file_at(notebook_root + "/note.md");
    ASSERT_EQ(note_body, std::string("LOCAL\n"));

    std::vector<vxcore::SyncConflictInfo> remaining;
    ASSERT_EQ(backend.GetConflicts(remaining), VXCORE_OK);
    ASSERT_TRUE(remaining.empty());
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_keep_local passed" << std::endl;
  return 0;
}

// T32: kKeepRemote overwrites workdir with THEIR content and clears the
// conflict.
int test_git_resolve_keep_remote() {
  std::cout << "  Running test_git_resolve_keep_remote..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_kr_bare");
  const std::string notebook_root = get_test_path("git_conf_kr_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    vxcore::GitSyncBackend backend;
    setup_conflicted_backend(backend, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");

    ASSERT_EQ(backend.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepRemote),
              VXCORE_OK);

    const std::string note_body = read_file_at(notebook_root + "/note.md");
    ASSERT_EQ(note_body, std::string("REMOTE\n"));

    std::vector<vxcore::SyncConflictInfo> remaining;
    ASSERT_EQ(backend.GetConflicts(remaining), VXCORE_OK);
    ASSERT_TRUE(remaining.empty());
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_keep_remote passed" << std::endl;
  return 0;
}

int test_encrypted_conflicts_disallow_keep_both() {
  vxcore::LibGit2Init guard;
  const std::string root = get_test_path("git_conf_capabilities");
  cleanup_test_dir(root);
  std::filesystem::create_directories(vxcore::PathFromUtf8(root));
  {
    git_repository *raw_repo = nullptr;
    ASSERT_EQ(git_repository_init(&raw_repo, root.c_str(), 0), 0);
    vxcore::git_repositoryPtr repo(raw_repo);
    git_index *raw_index = nullptr;
    ASSERT_EQ(git_repository_index(&raw_index, repo.get()), 0);
    vxcore::git_indexPtr index(raw_index);
    git_oid text_blob;
    git_oid binary_blob;
    ASSERT_EQ(git_blob_create_frombuffer(&text_blob, repo.get(), "text", 4), 0);
    ASSERT_EQ(git_blob_create_frombuffer(&binary_blob, repo.get(), "\0binary", 7), 0);
    for (const char *path : {"note.md.vne", "vx_notebook/encryption.VNE", "image.png"}) {
      git_index_entry entry{};
      entry.mode = GIT_FILEMODE_BLOB;
      entry.path = path;
      entry.id = std::string(path) == "image.png" ? binary_blob : text_blob;
      ASSERT_EQ(git_index_conflict_add(index.get(), &entry, &entry, &entry), 0);
    }
    ASSERT_EQ(git_index_write(index.get()), 0);
    vxcore::GitConflictResolver resolver(repo.get(), root);
    std::vector<vxcore::SyncConflictInfo> conflicts;
    ASSERT_EQ(resolver.GetConflicts(conflicts), VXCORE_OK);
    ASSERT_EQ(conflicts.size(), size_t(3));
    for (const auto &conflict : conflicts) {
      ASSERT_TRUE(conflict.is_binary);
      // Ordinary binary attachments remain duplicable; the encryption policy
      // must not be inferred from the shared binary-content classification.
      ASSERT_EQ(conflict.can_keep_both, conflict.path == "image.png");
    }
  }
  cleanup_test_dir(root);
  return 0;
}

// Helper: push a commit modifying multiple files to the bare repo.
void push_follow_up_files(const std::string &bare_path,
                          const std::vector<std::pair<std::string, std::string>> &files,
                          const std::string &commit_msg) {
  vxcore::LibGit2Init guard;

  std::filesystem::path tmp_root = std::filesystem::temp_directory_path();
  std::filesystem::path workdir =
      tmp_root / ("vxcore_followup_multi_" + std::to_string(std::rand()));
  {
    std::error_code ec;
    std::filesystem::remove_all(workdir, ec);
    (void)ec;
  }

  std::error_code ec;
  std::filesystem::path bare_abs =
      std::filesystem::absolute(std::filesystem::u8path(bare_path), ec);
  std::string bare_abs_str = ec ? bare_path : bare_abs.string();
  std::string url = std::string("file:///") + bare_abs_str;
  for (auto &c : url) {
    if (c == '\\') c = '/';
  }
  if (url.compare(0, 9, "file:////") == 0) {
    url.erase(7, 1);
  }

  git_repository *raw_repo = nullptr;
  git_repository_init_options iopts = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  if (git_repository_init_options_init(&iopts, GIT_REPOSITORY_INIT_OPTIONS_VERSION) != 0) {
    throw std::runtime_error("init_options_init");
  }
  iopts.flags = GIT_REPOSITORY_INIT_MKDIR | GIT_REPOSITORY_INIT_MKPATH;
  iopts.initial_head = "main";
  if (git_repository_init_ext(&raw_repo, workdir.string().c_str(), &iopts) != 0) {
    throw std::runtime_error("init_ext(followup multi)");
  }
  vxcore::git_repositoryPtr repo(raw_repo);

  git_remote *raw_origin = nullptr;
  if (git_remote_create(&raw_origin, repo.get(), "origin", url.c_str()) != 0) {
    throw std::runtime_error("remote_create");
  }
  vxcore::git_remotePtr origin(raw_origin);

  git_fetch_options fopts = GIT_FETCH_OPTIONS_INIT;
  if (git_remote_fetch(origin.get(), nullptr, &fopts, "followup fetch") != 0) {
    throw std::runtime_error("remote_fetch");
  }

  git_reference *raw_ref = nullptr;
  if (git_reference_lookup(&raw_ref, repo.get(), "refs/remotes/origin/main") != 0) {
    throw std::runtime_error("ref_lookup origin/main");
  }
  vxcore::git_referencePtr ref(raw_ref);

  git_object *raw_parent_obj = nullptr;
  if (git_reference_peel(&raw_parent_obj, ref.get(), GIT_OBJECT_COMMIT) != 0) {
    throw std::runtime_error("reference_peel");
  }
  vxcore::git_objectPtr parent_obj(raw_parent_obj);

  git_commit *raw_parent_commit = nullptr;
  if (git_commit_lookup(&raw_parent_commit, repo.get(), git_object_id(parent_obj.get())) != 0) {
    throw std::runtime_error("commit_lookup parent");
  }
  vxcore::git_commitPtr parent_commit(raw_parent_commit);

  git_tree *raw_parent_tree = nullptr;
  if (git_commit_tree(&raw_parent_tree, parent_commit.get()) != 0) {
    throw std::runtime_error("commit_tree(parent)");
  }
  vxcore::git_treePtr parent_tree(raw_parent_tree);

  git_checkout_options copts = GIT_CHECKOUT_OPTIONS_INIT;
  copts.checkout_strategy = GIT_CHECKOUT_FORCE;
  if (git_checkout_tree(repo.get(), reinterpret_cast<git_object *>(parent_tree.get()), &copts) !=
      0) {
    throw std::runtime_error("checkout_tree(parent)");
  }

  git_index *raw_idx = nullptr;
  if (git_repository_index(&raw_idx, repo.get()) != 0) {
    throw std::runtime_error("repository_index");
  }
  vxcore::git_indexPtr idx(raw_idx);

  for (const auto &kv : files) {
    std::filesystem::path file_full = workdir / kv.first;
    std::filesystem::create_directories(file_full.parent_path());
    std::ofstream ofs(file_full, std::ios::binary | std::ios::trunc);
    ofs << kv.second;
    ofs.close();
    if (git_index_add_bypath(idx.get(), kv.first.c_str()) != 0) {
      throw std::runtime_error("index_add_bypath");
    }
  }
  if (git_index_write(idx.get()) != 0) {
    throw std::runtime_error("index_write");
  }

  git_oid tree_oid;
  if (git_index_write_tree(&tree_oid, idx.get()) != 0) {
    throw std::runtime_error("index_write_tree");
  }
  git_tree *raw_tree = nullptr;
  if (git_tree_lookup(&raw_tree, repo.get(), &tree_oid) != 0) {
    throw std::runtime_error("tree_lookup");
  }
  vxcore::git_treePtr tree(raw_tree);

  git_signature *raw_sig = nullptr;
  if (git_signature_now(&raw_sig, "Test", "test@vnote.local") != 0) {
    throw std::runtime_error("signature_now");
  }
  vxcore::git_signaturePtr sig(raw_sig);

  git_oid commit_oid;
  const git_commit *parents[1] = {parent_commit.get()};
  if (git_commit_create(&commit_oid, repo.get(), "refs/heads/main", sig.get(), sig.get(), nullptr,
                        commit_msg.c_str(), tree.get(), 1, parents) != 0) {
    throw std::runtime_error("commit_create");
  }

  std::string refspec = "refs/heads/main:refs/heads/main";
  char *arr[1] = {refspec.data()};
  git_strarray refspecs = {arr, 1};
  git_push_options popts = GIT_PUSH_OPTIONS_INIT;
  if (git_remote_push(origin.get(), &refspecs, &popts) != 0) {
    throw std::runtime_error("remote_push");
  }

  origin.reset();
  repo.reset();
  std::filesystem::remove_all(workdir, ec);
  (void)ec;
}

// Helper: read a blob's text content at refs/heads/main:<rel_path> from a bare repo.
std::string read_bare_file(const std::string &bare_path, const std::string &rel_path) {
  vxcore::LibGit2Init guard;
  git_repository *raw_repo = nullptr;
  if (git_repository_open_bare(&raw_repo, bare_path.c_str()) != 0) {
    throw std::runtime_error("open_bare failed");
  }
  vxcore::git_repositoryPtr repo(raw_repo);
  git_object *raw_obj = nullptr;
  std::string spec = std::string("refs/heads/main:") + rel_path;
  if (git_revparse_single(&raw_obj, repo.get(), spec.c_str()) != 0) {
    throw std::runtime_error("revparse_single failed for " + spec);
  }
  vxcore::git_objectPtr obj(raw_obj);
  git_blob *raw_blob = nullptr;
  if (git_blob_lookup(&raw_blob, repo.get(), git_object_id(obj.get())) != 0) {
    throw std::runtime_error("blob_lookup failed");
  }
  vxcore::git_blobPtr blob(raw_blob);
  return std::string(static_cast<const char *>(git_blob_rawcontent(blob.get())),
                     static_cast<size_t>(git_blob_rawsize(blob.get())));
}

// Helper: inspect notebook's gitdir state (state, head_detached, head_shorthand, head_oid).
struct RepoHeadState {
  int state = GIT_REPOSITORY_STATE_NONE;
  int detached = 0;
  std::string head_name;
  git_oid head_oid{};
};

RepoHeadState inspect_notebook_git(const std::string &notebook_root) {
  vxcore::LibGit2Init guard;
  const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
  git_repository *raw_repo = nullptr;
  if (git_repository_open(&raw_repo, git_dir.c_str()) != 0) {
    throw std::runtime_error("open gitdir failed");
  }
  vxcore::git_repositoryPtr repo(raw_repo);
  RepoHeadState st;
  st.state = git_repository_state(repo.get());
  st.detached = git_repository_head_detached(repo.get());
  git_reference *raw_head = nullptr;
  if (git_repository_head(&raw_head, repo.get()) == 0) {
    vxcore::git_referencePtr head(raw_head);
    const char *name = git_reference_name(head.get());
    if (name != nullptr) st.head_name = name;
    const git_oid *oid = git_reference_target(head.get());
    if (oid != nullptr) st.head_oid = *oid;
  }
  return st;
}

// Regression: resolving a conflict AFTER restarting VNote (fresh GitSyncBackend
// with null rebase_in_progress_) must reopen the on-disk rebase, finish it,
// reattach HEAD to refs/heads/main, and allow subsequent Sync() to push.
int test_git_resolve_conflict_after_restart() {
  std::cout << "  Running test_git_resolve_conflict_after_restart..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_restart_bare");
  const std::string notebook_root = get_test_path("git_conf_restart_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    std::string bare_url;
    {
      vxcore::GitSyncBackend backend1;
      setup_conflicted_backend(backend1, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");
      // Extract bare_url by constructing it the same way create_bare_repo does.
      std::error_code ec;
      auto bare_abs = std::filesystem::absolute(std::filesystem::u8path(bare_path), ec);
      bare_url = std::string("file:///") + (ec ? bare_path : bare_abs.string());
      for (auto &c : bare_url) {
        if (c == '\\') c = '/';
      }
      if (bare_url.compare(0, 9, "file:////") == 0) {
        bare_url.erase(7, 1);
      }
    }  // backend1 destroyed here — simulates VNote restart before resolution.

    vxcore::GitSyncBackend backend2;
    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);

    ASSERT_EQ(backend2.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepLocal),
              VXCORE_OK);

    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_NONE));
    ASSERT_EQ(st.detached, 0);
    ASSERT_EQ(st.head_name, std::string("refs/heads/main"));

    ASSERT_EQ(backend2.Sync(nullptr, nullptr), VXCORE_OK);
    ASSERT_EQ(read_bare_file(bare_path, "note.md"), std::string("LOCAL\n"));
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_conflict_after_restart passed" << std::endl;
  return 0;
}

// Regression: multi-file conflict in a single rebase commit, resolved one file
// at a time both in-session and after restart.
int test_git_resolve_multi_file_conflict_after_restart() {
  std::cout << "  Running test_git_resolve_multi_file_conflict_after_restart..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_multi_bare");
  const std::string notebook_root = get_test_path("git_conf_multi_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "a.md", "base a\n", "init a");
    push_follow_up_files(bare_path, {{"b.md", "base b\n"}}, "init b");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/a.md", "local a\n");
      write_file_at(notebook_root + "/b.md", "local b\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local both"), VXCORE_OK);

      push_follow_up_files(bare_path, {{"a.md", "remote a\n"}, {"b.md", "remote b\n"}},
                           "remote both");

      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->RebaseOntoOrigin(), VXCORE_ERR_SYNC_CONFLICT);
    }  // Simulate restart.

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);

    std::vector<vxcore::SyncConflictInfo> conflicts;
    ASSERT_EQ(backend2.GetConflicts(conflicts), VXCORE_OK);
    ASSERT_EQ(conflicts.size(), static_cast<size_t>(2));

    // Resolving the first file must succeed without prematurely finishing rebase.
    ASSERT_EQ(backend2.ResolveConflict("a.md", vxcore::SyncConflictResolution::kKeepLocal),
              VXCORE_OK);
    RepoHeadState mid = inspect_notebook_git(notebook_root);
    ASSERT_EQ(mid.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    conflicts.clear();
    ASSERT_EQ(backend2.GetConflicts(conflicts), VXCORE_OK);
    ASSERT_EQ(conflicts.size(), static_cast<size_t>(1));
    ASSERT_EQ(conflicts[0].path, std::string("b.md"));

    // Resolving the second file finishes the rebase and reattaches refs/heads/main.
    ASSERT_EQ(backend2.ResolveConflict("b.md", vxcore::SyncConflictResolution::kKeepRemote),
              VXCORE_OK);
    RepoHeadState done = inspect_notebook_git(notebook_root);
    ASSERT_EQ(done.state, static_cast<int>(GIT_REPOSITORY_STATE_NONE));
    ASSERT_EQ(done.detached, 0);
    ASSERT_EQ(done.head_name, std::string("refs/heads/main"));

    ASSERT_EQ(backend2.Sync(nullptr, nullptr), VXCORE_OK);
    ASSERT_EQ(read_bare_file(bare_path, "a.md"), std::string("local a\n"));
    ASSERT_EQ(read_bare_file(bare_path, "b.md"), std::string("remote b\n"));
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_multi_file_conflict_after_restart passed" << std::endl;
  return 0;
}

// Regression: unrelated unstaged tracked edit present during ResolveConflict
// must not fail resolution; continuation is deferred to the next staged Sync()
// and both the conflict resolution and the unrelated edit reach the remote.
int test_git_resolve_with_dirty_tracked_file_then_sync() {
  std::cout << "  Running test_git_resolve_with_dirty_tracked_file_then_sync..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_dirty_bare");
  const std::string notebook_root = get_test_path("git_conf_dirty_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base note\n", "init note");
    push_follow_up_files(bare_path, {{"other.md", "base other\n"}}, "init other");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    vxcore::GitSyncBackend backend;
    ASSERT_EQ(backend.Initialize(notebook_root, config), VXCORE_OK);
    write_file_at(notebook_root + "/note.md", "local note\n");
    ASSERT_EQ(backend.MakePipeline()->StageAll(), VXCORE_OK);
    ASSERT_EQ(backend.MakePipeline()->CommitIndex("local edit"), VXCORE_OK);

    push_follow_up_commit(bare_path, "note.md", "remote note\n", "remote edit");

    ASSERT_EQ(backend.MakePipeline()->FetchOrigin(), VXCORE_OK);
    ASSERT_EQ(backend.MakePipeline()->RebaseOntoOrigin(), VXCORE_ERR_SYNC_CONFLICT);

    // User edits another tracked note before resolving the conflict.
    write_file_at(notebook_root + "/other.md", "dirty other\n");

    ASSERT_EQ(backend.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepLocal),
              VXCORE_OK);

    // Full Sync() stages+commits other.md, recovers the deferred rebase, and pushes.
    ASSERT_EQ(backend.Sync(nullptr, nullptr), VXCORE_OK);

    RepoHeadState done = inspect_notebook_git(notebook_root);
    ASSERT_EQ(done.state, static_cast<int>(GIT_REPOSITORY_STATE_NONE));
    ASSERT_EQ(done.detached, 0);
    ASSERT_EQ(done.head_name, std::string("refs/heads/main"));
    ASSERT_EQ(read_bare_file(bare_path, "note.md"), std::string("local note\n"));
    ASSERT_EQ(read_bare_file(bare_path, "other.md"), std::string("dirty other\n"));
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_with_dirty_tracked_file_then_sync passed" << std::endl;
  return 0;
}

// Regression: already-wedged repo (conflict cleared in index, rebase-merge/
// left on disk, HEAD detached, extra user commits made on detached HEAD)
// self-heals on Sync(), preserves the detached commit, reattaches main, and pushes.
int test_git_recover_wedged_detached_head_after_conflict() {
  std::cout << "  Running test_git_recover_wedged_detached_head_after_conflict..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_wedged_bare");
  const std::string notebook_root = get_test_path("git_conf_wedged_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    std::string bare_url;
    {
      vxcore::GitSyncBackend backend1;
      setup_conflicted_backend(backend1, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");
      std::error_code ec;
      auto bare_abs = std::filesystem::absolute(std::filesystem::u8path(bare_path), ec);
      bare_url = std::string("file:///") + (ec ? bare_path : bare_abs.string());
      for (auto &c : bare_url) {
        if (c == '\\') c = '/';
      }
      if (bare_url.compare(0, 9, "file:////") == 0) {
        bare_url.erase(7, 1);
      }
    }  // Simulate restart.

    // Reproduce the old bug's wedged state: clear conflict entry in index without
    // calling git_rebase_finish, then make an extra commit on detached HEAD.
    git_oid detached_commit_oid{};
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);
      write_file_at(notebook_root + "/note.md", "LOCAL\n");
      git_index *raw_idx = nullptr;
      ASSERT_EQ(git_repository_index(&raw_idx, repo.get()), 0);
      vxcore::git_indexPtr idx(raw_idx);
      ASSERT_EQ(git_index_add_bypath(idx.get(), "note.md"), 0);
      ASSERT_EQ(git_index_conflict_remove(idx.get(), "note.md"), 0);
      ASSERT_EQ(git_index_write(idx.get()), 0);
    }

    vxcore::GitSyncBackend backend2;
    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);

    // Simulate a user commit made on detached HEAD before the fix existed.
    write_file_at(notebook_root + "/extra.md", "extra on detached\n");
    bool did_commit = false;
    ASSERT_EQ(backend2.StageAndCommit(&did_commit), VXCORE_OK);
    ASSERT_TRUE(did_commit);

    RepoHeadState wedged = inspect_notebook_git(notebook_root);
    ASSERT_EQ(wedged.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(wedged.detached, 1);
    detached_commit_oid = wedged.head_oid;

    // Now run FetchRebasePush — must recover, reattach main, preserve detached commit, and push.
    ASSERT_EQ(backend2.FetchRebasePush(), VXCORE_OK);

    RepoHeadState healed = inspect_notebook_git(notebook_root);
    ASSERT_EQ(healed.state, static_cast<int>(GIT_REPOSITORY_STATE_NONE));
    ASSERT_EQ(healed.detached, 0);
    ASSERT_EQ(healed.head_name, std::string("refs/heads/main"));
    ASSERT_TRUE(git_oid_equal(&healed.head_oid, &detached_commit_oid) != 0);
    ASSERT_EQ(read_bare_file(bare_path, "note.md"), std::string("LOCAL\n"));
    ASSERT_EQ(read_bare_file(bare_path, "extra.md"), std::string("extra on detached\n"));
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_wedged_detached_head_after_conflict passed" << std::endl;
  return 0;
}

// Regression: if rebase-merge has msgnum/current written for a non-empty local
// commit, but index still matches onto HEAD (interrupted before merge/checkout),
// automatic recovery must REFUSE to silently skip the commit via GIT_EAPPLIED.
int test_git_recover_refuses_interrupted_unapplied_operation() {
  std::cout << "  Running test_git_recover_refuses_interrupted_unapplied_operation..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_interrupted_bare");
  const std::string notebook_root = get_test_path("git_conf_interrupted_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base\n", "init");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/local_only.md", "precious local work\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local work"), VXCORE_OK);
      push_follow_up_commit(bare_path, "note.md", "remote change\n", "remote edit");
      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
    }

    // Manually initialize a rebase on disk, write msgnum=1 + current=<op0>,
    // WITHOUT merging/applying op0 to the index (simulating crash mid-git_rebase_next).
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);

      git_reference *raw_local = nullptr;
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_repository_head(&raw_local, repo.get()), 0);
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr local_ref(raw_local);
      vxcore::git_referencePtr remote_ref(raw_remote);

      git_annotated_commit *raw_la = nullptr;
      git_annotated_commit *raw_ra = nullptr;
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_la, repo.get(), local_ref.get()), 0);
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_ra, repo.get(), remote_ref.get()), 0);
      vxcore::git_annotated_commitPtr local_anno(raw_la);
      vxcore::git_annotated_commitPtr remote_anno(raw_ra);

      git_rebase *raw_rebase = nullptr;
      ASSERT_EQ(git_rebase_init(&raw_rebase, repo.get(), local_anno.get(), remote_anno.get(),
                                nullptr, nullptr),
                0);
      vxcore::git_rebasePtr rebase(raw_rebase);
      git_rebase_operation *op = git_rebase_operation_byindex(rebase.get(), 0);
      ASSERT_TRUE(op != nullptr);
      char id_str[GIT_OID_MAX_HEXSIZE + 1];
      git_oid_tostr(id_str, sizeof(id_str), &op->id);
      write_file_at(git_dir + "/rebase-merge/msgnum", "1\n");
      write_file_at(git_dir + "/rebase-merge/current", std::string(id_str) + "\n");
    }

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_TRUE(backend2.MakePipeline()->RebaseOntoOrigin() != VXCORE_OK);

    // Rebase state and original branch must remain intact (not silently dropped).
    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(st.detached, 1);
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_interrupted_unapplied_operation passed" << std::endl;
  return 0;
}

// Regression: if the original branch (refs/heads/main) moved since rebase
// started, automatic recovery must refuse without overwriting either branch or
// detached commits.
int test_git_recover_refuses_moved_orig_branch() {
  std::cout << "  Running test_git_recover_refuses_moved_orig_branch..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_moved_bare");
  const std::string notebook_root = get_test_path("git_conf_moved_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    std::string bare_url;
    {
      vxcore::GitSyncBackend backend1;
      setup_conflicted_backend(backend1, bare_path, notebook_root, "LOCAL\n", "REMOTE\n");
      std::error_code ec;
      auto bare_abs = std::filesystem::absolute(std::filesystem::u8path(bare_path), ec);
      bare_url = std::string("file:///") + (ec ? bare_path : bare_abs.string());
      for (auto &c : bare_url) {
        if (c == '\\') c = '/';
      }
      if (bare_url.compare(0, 9, "file:////") == 0) {
        bare_url.erase(7, 1);
      }
    }

    // Clear conflict, commit on detached HEAD, and externally move refs/heads/main.
    git_oid moved_main_oid{};
    git_oid detached_oid{};
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);
      write_file_at(notebook_root + "/note.md", "LOCAL\n");
      git_index *raw_idx = nullptr;
      ASSERT_EQ(git_repository_index(&raw_idx, repo.get()), 0);
      vxcore::git_indexPtr idx(raw_idx);
      ASSERT_EQ(git_index_add_bypath(idx.get(), "note.md"), 0);
      ASSERT_EQ(git_index_conflict_remove(idx.get(), "note.md"), 0);
      ASSERT_EQ(git_index_write(idx.get()), 0);

      // Point refs/heads/main at refs/remotes/origin/main (simulating moved branch).
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr remote_ref(raw_remote);
      moved_main_oid = *git_reference_target(remote_ref.get());
      git_reference *raw_new_main = nullptr;
      ASSERT_EQ(git_reference_create(&raw_new_main, repo.get(), "refs/heads/main", &moved_main_oid,
                                     1, "test move"),
                0);
      vxcore::git_referencePtr new_main(raw_new_main);
    }

    vxcore::GitSyncBackend backend2;
    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    write_file_at(notebook_root + "/extra.md", "extra\n");
    ASSERT_EQ(backend2.StageAndCommit(nullptr), VXCORE_OK);
    detached_oid = inspect_notebook_git(notebook_root).head_oid;

    ASSERT_TRUE(backend2.FetchRebasePush() != VXCORE_OK);

    // Verify neither refs/heads/main nor detached HEAD was overwritten.
    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.detached, 1);
    ASSERT_TRUE(git_oid_equal(&st.head_oid, &detached_oid) != 0);
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      git_reference *raw_main = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_main, repo.get(), "refs/heads/main"), 0);
      vxcore::git_referencePtr main_ref(raw_main);
      ASSERT_TRUE(git_oid_equal(git_reference_target(main_ref.get()), &moved_main_oid) != 0);
    }
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_moved_orig_branch passed" << std::endl;
  return 0;
}

// Regression: interruption on operation 2 (after op 1 replayed onto detached
// HEAD so HEAD != onto) must NOT silently skip op 2 via GIT_EAPPLIED during
// full Sync(). Original branch OID and local commit content must be preserved.
int test_git_recover_refuses_interrupted_second_operation_full_sync() {
  std::cout << "  Running test_git_recover_refuses_interrupted_second_operation_full_sync..."
            << std::endl;
  const std::string bare_path = get_test_path("git_conf_interrupted2_bare");
  const std::string notebook_root = get_test_path("git_conf_interrupted2_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base\n", "init");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    git_oid orig_main_oid{};
    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/first.md", "first local commit\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local 1"), VXCORE_OK);

      write_file_at(notebook_root + "/second.md", "precious second commit\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local 2"), VXCORE_OK);
      orig_main_oid = inspect_notebook_git(notebook_root).head_oid;

      push_follow_up_commit(bare_path, "note.md", "remote change\n", "remote edit");
      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
    }

    // Initialize rebase, replay & commit op 0 cleanly, then write msgnum=2 +
    // current=<op1> WITHOUT merging/applying op 1 (crash mid-git_rebase_next).
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);

      git_reference *raw_local = nullptr;
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_repository_head(&raw_local, repo.get()), 0);
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr local_ref(raw_local);
      vxcore::git_referencePtr remote_ref(raw_remote);

      git_annotated_commit *raw_la = nullptr;
      git_annotated_commit *raw_ra = nullptr;
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_la, repo.get(), local_ref.get()), 0);
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_ra, repo.get(), remote_ref.get()), 0);
      vxcore::git_annotated_commitPtr local_anno(raw_la);
      vxcore::git_annotated_commitPtr remote_anno(raw_ra);

      git_rebase *raw_rebase = nullptr;
      ASSERT_EQ(git_rebase_init(&raw_rebase, repo.get(), local_anno.get(), remote_anno.get(),
                                nullptr, nullptr),
                0);
      vxcore::git_rebasePtr rebase(raw_rebase);

      git_rebase_operation *op0 = nullptr;
      ASSERT_EQ(git_rebase_next(&op0, rebase.get()), 0);
      git_signature *raw_sig = nullptr;
      ASSERT_EQ(git_signature_now(&raw_sig, "Test", "test@vnote.local"), 0);
      vxcore::git_signaturePtr sig(raw_sig);
      git_oid c0;
      ASSERT_EQ(git_rebase_commit(&c0, rebase.get(), sig.get(), sig.get(), nullptr, nullptr), 0);

      git_rebase_operation *op1 = git_rebase_operation_byindex(rebase.get(), 1);
      ASSERT_TRUE(op1 != nullptr);
      char id_str[GIT_OID_MAX_HEXSIZE + 1];
      git_oid_tostr(id_str, sizeof(id_str), &op1->id);
      write_file_at(git_dir + "/rebase-merge/msgnum", "2\n");
      write_file_at(git_dir + "/rebase-merge/current", std::string(id_str) + "\n");
    }

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_TRUE(backend2.Sync(nullptr, nullptr) != VXCORE_OK);

    // Original branch OID must remain untouched so second.md is never lost.
    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(st.detached, 1);
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      git_reference *raw_main = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_main, repo.get(), "refs/heads/main"), 0);
      vxcore::git_referencePtr main_ref(raw_main);
      ASSERT_TRUE(git_oid_equal(git_reference_target(main_ref.get()), &orig_main_oid) != 0);
    }
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_interrupted_second_operation_full_sync passed"
            << std::endl;
  return 0;
}

// Regression: interruption on op 1 followed by an unrelated workdir edit
// committed during full Sync() (making HEAD != onto) must STILL refuse to skip
// the unapplied op 1 commit.
int test_git_recover_refuses_interrupted_op_after_unrelated_edit_full_sync() {
  std::cout << "  Running test_git_recover_refuses_interrupted_op_after_unrelated_edit_full_sync..."
            << std::endl;
  const std::string bare_path = get_test_path("git_conf_interrupted_edit_bare");
  const std::string notebook_root = get_test_path("git_conf_interrupted_edit_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base\n", "init");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    git_oid orig_main_oid{};
    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/local_only.md", "precious local work\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local work"), VXCORE_OK);
      orig_main_oid = inspect_notebook_git(notebook_root).head_oid;
      push_follow_up_commit(bare_path, "note.md", "remote change\n", "remote edit");
      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
    }

    // Simulate crash mid-git_rebase_next on op 0.
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);

      git_reference *raw_local = nullptr;
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_repository_head(&raw_local, repo.get()), 0);
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr local_ref(raw_local);
      vxcore::git_referencePtr remote_ref(raw_remote);

      git_annotated_commit *raw_la = nullptr;
      git_annotated_commit *raw_ra = nullptr;
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_la, repo.get(), local_ref.get()), 0);
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_ra, repo.get(), remote_ref.get()), 0);
      vxcore::git_annotated_commitPtr local_anno(raw_la);
      vxcore::git_annotated_commitPtr remote_anno(raw_ra);

      git_rebase *raw_rebase = nullptr;
      ASSERT_EQ(git_rebase_init(&raw_rebase, repo.get(), local_anno.get(), remote_anno.get(),
                                nullptr, nullptr),
                0);
      vxcore::git_rebasePtr rebase(raw_rebase);
      git_rebase_operation *op = git_rebase_operation_byindex(rebase.get(), 0);
      ASSERT_TRUE(op != nullptr);
      char id_str[GIT_OID_MAX_HEXSIZE + 1];
      git_oid_tostr(id_str, sizeof(id_str), &op->id);
      write_file_at(git_dir + "/rebase-merge/msgnum", "1\n");
      write_file_at(git_dir + "/rebase-merge/current", std::string(id_str) + "\n");
    }

    // User makes an unrelated edit before Sync(), so StageAll+CommitIndex
    // advances detached HEAD past onto before RebaseOntoOrigin runs.
    write_file_at(notebook_root + "/unrelated.md", "unrelated edit\n");

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_TRUE(backend2.Sync(nullptr, nullptr) != VXCORE_OK);

    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(st.detached, 1);
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      git_reference *raw_main = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_main, repo.get(), "refs/heads/main"), 0);
      vxcore::git_referencePtr main_ref(raw_main);
      ASSERT_TRUE(git_oid_equal(git_reference_target(main_ref.get()), &orig_main_oid) != 0);
    }
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_interrupted_op_after_unrelated_edit_full_sync passed"
            << std::endl;
  return 0;
}

// Regression: consecutive commits modifying the SAME path (commit 1 creates
// same.md="A", commit 2 modifies same.md="B"). Commit 1 replays cleanly onto
// detached HEAD, then rebase crashes after writing msgnum=2/current=<op1>
// before applying op 1. Recovery must refuse to skip commit 2 via GIT_EAPPLIED.
int test_git_recover_refuses_interrupted_same_path_second_op_full_sync() {
  std::cout << "  Running test_git_recover_refuses_interrupted_same_path_second_op_full_sync..."
            << std::endl;
  const std::string bare_path = get_test_path("git_conf_samepath2_bare");
  const std::string notebook_root = get_test_path("git_conf_samepath2_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "remote_other.md", "base\n", "init");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    git_oid orig_main_oid{};
    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/same.md", "A\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local A"), VXCORE_OK);

      write_file_at(notebook_root + "/same.md", "B\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local B"), VXCORE_OK);
      orig_main_oid = inspect_notebook_git(notebook_root).head_oid;

      push_follow_up_commit(bare_path, "remote_other.md", "remote change\n", "remote edit");
      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
    }

    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);

      git_reference *raw_local = nullptr;
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_repository_head(&raw_local, repo.get()), 0);
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr local_ref(raw_local);
      vxcore::git_referencePtr remote_ref(raw_remote);

      git_annotated_commit *raw_la = nullptr;
      git_annotated_commit *raw_ra = nullptr;
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_la, repo.get(), local_ref.get()), 0);
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_ra, repo.get(), remote_ref.get()), 0);
      vxcore::git_annotated_commitPtr local_anno(raw_la);
      vxcore::git_annotated_commitPtr remote_anno(raw_ra);

      git_rebase *raw_rebase = nullptr;
      ASSERT_EQ(git_rebase_init(&raw_rebase, repo.get(), local_anno.get(), remote_anno.get(),
                                nullptr, nullptr),
                0);
      vxcore::git_rebasePtr rebase(raw_rebase);

      git_rebase_operation *op0 = nullptr;
      ASSERT_EQ(git_rebase_next(&op0, rebase.get()), 0);
      git_signature *raw_sig = nullptr;
      ASSERT_EQ(git_signature_now(&raw_sig, "Test", "test@vnote.local"), 0);
      vxcore::git_signaturePtr sig(raw_sig);
      git_oid c0;
      ASSERT_EQ(git_rebase_commit(&c0, rebase.get(), sig.get(), sig.get(), nullptr, nullptr), 0);

      git_rebase_operation *op1 = git_rebase_operation_byindex(rebase.get(), 1);
      ASSERT_TRUE(op1 != nullptr);
      char id_str[GIT_OID_MAX_HEXSIZE + 1];
      git_oid_tostr(id_str, sizeof(id_str), &op1->id);
      write_file_at(git_dir + "/rebase-merge/msgnum", "2\n");
      write_file_at(git_dir + "/rebase-merge/current", std::string(id_str) + "\n");
    }

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_TRUE(backend2.Sync(nullptr, nullptr) != VXCORE_OK);

    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(st.detached, 1);
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      git_reference *raw_main = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_main, repo.get(), "refs/heads/main"), 0);
      vxcore::git_referencePtr main_ref(raw_main);
      ASSERT_TRUE(git_oid_equal(git_reference_target(main_ref.get()), &orig_main_oid) != 0);
    }
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_interrupted_same_path_second_op_full_sync passed"
            << std::endl;
  return 0;
}

// Regression: interrupted first operation where BOTH local and remote modified
// note.md, followed by an unrelated detached commit during Sync(). Must still
// fail closed (no explicit resolution marker, and HEAD lacks local's post-image).
int test_git_recover_refuses_interrupted_overlapping_first_op_full_sync() {
  std::cout << "  Running test_git_recover_refuses_interrupted_overlapping_first_op_full_sync..."
            << std::endl;
  const std::string bare_path = get_test_path("git_conf_overlap1_bare");
  const std::string notebook_root = get_test_path("git_conf_overlap1_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base\n", "init");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    git_oid orig_main_oid{};
    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/note.md", "LOCAL\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local note"), VXCORE_OK);
      orig_main_oid = inspect_notebook_git(notebook_root).head_oid;

      push_follow_up_commit(bare_path, "note.md", "REMOTE\n", "remote note");
      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
    }

    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      ASSERT_EQ(git_repository_set_workdir(repo.get(), notebook_root.c_str(), 0), 0);

      git_reference *raw_local = nullptr;
      git_reference *raw_remote = nullptr;
      ASSERT_EQ(git_repository_head(&raw_local, repo.get()), 0);
      ASSERT_EQ(git_reference_lookup(&raw_remote, repo.get(), "refs/remotes/origin/main"), 0);
      vxcore::git_referencePtr local_ref(raw_local);
      vxcore::git_referencePtr remote_ref(raw_remote);

      git_annotated_commit *raw_la = nullptr;
      git_annotated_commit *raw_ra = nullptr;
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_la, repo.get(), local_ref.get()), 0);
      ASSERT_EQ(git_annotated_commit_from_ref(&raw_ra, repo.get(), remote_ref.get()), 0);
      vxcore::git_annotated_commitPtr local_anno(raw_la);
      vxcore::git_annotated_commitPtr remote_anno(raw_ra);

      git_rebase *raw_rebase = nullptr;
      ASSERT_EQ(git_rebase_init(&raw_rebase, repo.get(), local_anno.get(), remote_anno.get(),
                                nullptr, nullptr),
                0);
      vxcore::git_rebasePtr rebase(raw_rebase);
      git_rebase_operation *op0 = git_rebase_operation_byindex(rebase.get(), 0);
      ASSERT_TRUE(op0 != nullptr);
      char id_str[GIT_OID_MAX_HEXSIZE + 1];
      git_oid_tostr(id_str, sizeof(id_str), &op0->id);
      write_file_at(git_dir + "/rebase-merge/msgnum", "1\n");
      write_file_at(git_dir + "/rebase-merge/current", std::string(id_str) + "\n");
    }

    write_file_at(notebook_root + "/unrelated.md", "unrelated\n");
    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_TRUE(backend2.Sync(nullptr, nullptr) != VXCORE_OK);

    RepoHeadState st = inspect_notebook_git(notebook_root);
    ASSERT_EQ(st.state, static_cast<int>(GIT_REPOSITORY_STATE_REBASE_MERGE));
    ASSERT_EQ(st.detached, 1);
    {
      vxcore::LibGit2Init guard;
      const std::string git_dir = notebook_root + "/vx_notebook/vx_sync";
      git_repository *raw_repo = nullptr;
      ASSERT_EQ(git_repository_open(&raw_repo, git_dir.c_str()), 0);
      vxcore::git_repositoryPtr repo(raw_repo);
      git_reference *raw_main = nullptr;
      ASSERT_EQ(git_reference_lookup(&raw_main, repo.get(), "refs/heads/main"), 0);
      vxcore::git_referencePtr main_ref(raw_main);
      ASSERT_TRUE(git_oid_equal(git_reference_target(main_ref.get()), &orig_main_oid) != 0);
    }
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_recover_refuses_interrupted_overlapping_first_op_full_sync passed"
            << std::endl;
  return 0;
}

// Regression: KeepRemote resolution while another tracked file is dirty defers
// continuation with an explicit marker; even if the unrelated edit is reverted
// (and across a restart) before Sync(), Sync() finishes the rebase and
// reattaches refs/heads/main cleanly.
int test_git_resolve_keep_remote_dirty_then_revert_and_sync() {
  std::cout << "  Running test_git_resolve_keep_remote_dirty_then_revert_and_sync..." << std::endl;
  const std::string bare_path = get_test_path("git_conf_kr_revert_bare");
  const std::string notebook_root = get_test_path("git_conf_kr_revert_nb");
  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);

  try {
    const std::string bare_url = vxcore_test::create_bare_repo(bare_path);
    vxcore_test::commit_file(bare_path, "note.md", "base note\n", "init note");
    push_follow_up_files(bare_path, {{"other.md", "base other\n"}}, "init other");

    vxcore::SyncConfig config;
    config.backend = "git";
    config.remote_url = bare_url;
    config.auto_sync_enabled = true;

    {
      vxcore::GitSyncBackend backend1;
      ASSERT_EQ(backend1.Initialize(notebook_root, config), VXCORE_OK);
      write_file_at(notebook_root + "/note.md", "LOCAL\n");
      ASSERT_EQ(backend1.MakePipeline()->StageAll(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->CommitIndex("local edit"), VXCORE_OK);

      push_follow_up_commit(bare_path, "note.md", "REMOTE\n", "remote edit");

      ASSERT_EQ(backend1.MakePipeline()->FetchOrigin(), VXCORE_OK);
      ASSERT_EQ(backend1.MakePipeline()->RebaseOntoOrigin(), VXCORE_ERR_SYNC_CONFLICT);

      // Dirty an unrelated tracked file, then resolve conflict with KeepRemote.
      write_file_at(notebook_root + "/other.md", "temp dirty\n");
      ASSERT_EQ(backend1.ResolveConflict("note.md", vxcore::SyncConflictResolution::kKeepRemote),
                VXCORE_OK);
    }  // Simulate restart.

    // Revert the unrelated edit before Sync() so CommitIndex creates no commit
    // and HEAD remains equal to onto.
    write_file_at(notebook_root + "/other.md", "base other\n");

    vxcore::GitSyncBackend backend2;
    ASSERT_EQ(backend2.Initialize(notebook_root, config), VXCORE_OK);
    ASSERT_EQ(backend2.Sync(nullptr, nullptr), VXCORE_OK);

    RepoHeadState done = inspect_notebook_git(notebook_root);
    ASSERT_EQ(done.state, static_cast<int>(GIT_REPOSITORY_STATE_NONE));
    ASSERT_EQ(done.detached, 0);
    ASSERT_EQ(done.head_name, std::string("refs/heads/main"));
    ASSERT_EQ(read_file_at(notebook_root + "/note.md"), std::string("REMOTE\n"));
    ASSERT_EQ(read_bare_file(bare_path, "note.md"), std::string("REMOTE\n"));
  } catch (const std::exception &e) {
    std::cerr << "  exception: " << e.what() << std::endl;
    cleanup_test_dir(bare_path);
    cleanup_test_dir(notebook_root);
    return 1;
  }

  cleanup_test_dir(bare_path);
  cleanup_test_dir(notebook_root);
  std::cout << "  test_git_resolve_keep_remote_dirty_then_revert_and_sync passed" << std::endl;
  return 0;
}

}  // namespace

int main() {
  vxcore_set_test_mode(1);
  RUN_TEST(test_git_get_conflicts_after_rebase);
  RUN_TEST(test_git_resolve_keep_both_creates_conflict_file);
  RUN_TEST(test_git_resolve_keep_local);
  RUN_TEST(test_git_resolve_keep_remote);
  RUN_TEST(test_encrypted_conflicts_disallow_keep_both);
  RUN_TEST(test_git_resolve_conflict_after_restart);
  RUN_TEST(test_git_resolve_multi_file_conflict_after_restart);
  RUN_TEST(test_git_resolve_with_dirty_tracked_file_then_sync);
  RUN_TEST(test_git_recover_wedged_detached_head_after_conflict);
  RUN_TEST(test_git_recover_refuses_interrupted_unapplied_operation);
  RUN_TEST(test_git_recover_refuses_moved_orig_branch);
  RUN_TEST(test_git_recover_refuses_interrupted_second_operation_full_sync);
  RUN_TEST(test_git_recover_refuses_interrupted_op_after_unrelated_edit_full_sync);
  RUN_TEST(test_git_recover_refuses_interrupted_same_path_second_op_full_sync);
  RUN_TEST(test_git_recover_refuses_interrupted_overlapping_first_op_full_sync);
  RUN_TEST(test_git_resolve_keep_remote_dirty_then_revert_and_sync);
  std::cout << "All git_sync_conflicts tests passed" << std::endl;
  return 0;
}
